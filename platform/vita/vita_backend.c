/* PS Vita system layer: entry point, clocks, vitaGL and the network's start. */

#include "vita_backend.h"

#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/stat.h>
#include <psp2/message_dialog.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/power.h>
#include <psp2/sysmodule.h>
#include <psp2/system_param.h>
#include <vitaGL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The disc image is streamed, not kept in memory; vitaGL takes what is left. */
int _newlib_heap_size_user = 192 * 1024 * 1024;

#define GAME_STACK_SIZE (4 * 1024 * 1024)
#define NET_POOL_SIZE   (1024 * 1024)
#define NET_NOT_STARTED ((int)0x804101C8) /* SCE_NET_ERROR_ENOTINIT */

static int GameThread(SceSize args, void *argp)
{
	static char *argv[16] = {(char *)"ctr3d", NULL};
	int argc = 1;

	(void)args;
	(void)argp;
#if defined(CTR_INTERNAL)
	{
		/* The PC tests' arguments (--mp-test ...), from a file. */
		static char line[512];
		FILE *file = fopen(VITA_DATA_DIR "/args.txt", "r");

		if (file != NULL)
		{
			if (fgets(line, sizeof(line), file) != NULL)
			{
				for (char *word = strtok(line, " \r\n"); (word != NULL) && (argc < 15); word = strtok(NULL, " \r\n"))
				{
					argv[argc++] = word;
				}
			}
			fclose(file);
		}
	}
#endif
	sceKernelExitProcess(CTR_VitaMain(argc, argv));
	return 0;
}

int main(void)
{
	/* The main thread's stack is too small for the game. */
	SceUID thread = sceKernelCreateThread("ctr3d_game", GameThread, 0x10000100, GAME_STACK_SIZE, 0, 0, NULL);

	if (thread < 0)
	{
		sceClibPrintf("[CTR-VITA] no game thread: 0x%08x\n", thread);
		return 1;
	}
	sceKernelStartThread(thread, 0, NULL);
	return sceKernelExitDeleteThread(0);
}

void Vita_DebugLog(const char *line)
{
	sceClibPrintf("%s\n", line);
}

void Vita_EarlyInit(void)
{
	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	sceIoMkdir("ux0:data", 0777);
	sceIoMkdir(VITA_DATA_DIR, 0777);
	sceIoMkdir(VITA_DATA_DIR "/assets", 0777);
}

int Vita_GlInit(void)
{
	static int started;

	if (!started)
	{
		SceGxmMultisampleMode samples = SCE_GXM_MULTISAMPLE_4X;
#ifdef CTR_INTERNAL
		FILE *file = fopen(VITA_DATA_DIR "/msaa.txt", "r"); /* to measure what it costs: 0, 2 or 4 */

		if (file != NULL)
		{
			const int wanted = fgetc(file);

			fclose(file);
			samples = (wanted == '0') ? SCE_GXM_MULTISAMPLE_NONE : ((wanted == '2') ? SCE_GXM_MULTISAMPLE_2X : samples);
		}
#endif
		/* Its result only says whether the resolution had to be changed. */
		vglInitExtended(0, VITA_SCREEN_W, VITA_SCREEN_H, 4 * 1024 * 1024, samples);
		started = 1;
	}
	return started;
}

int Vita_HasShaderCompiler(void)
{
	/* The two places vitaGL looks in. */
	static const char *const paths[] = {"ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx"};
	SceIoStat info;

	return (sceIoGetstat(paths[0], &info) >= 0) || (sceIoGetstat(paths[1], &info) >= 0);
}

void Vita_GlSwap(void)
{
	vglSwapBuffers(GL_FALSE);
}

void Vita_ShowError(const char *text)
{
	SceMsgDialogUserMessageParam message;
	SceMsgDialogParam param;

	Vita_DebugLog(text);
	if (!Vita_GlInit())
	{
		return;
	}
	memset(&message, 0, sizeof(message));
	message.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
	message.msg = (const SceChar8 *)text;
	sceMsgDialogParamInit(&param);
	param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
	param.userMsgParam = &message;
	if (sceMsgDialogInit(&param) < 0)
	{
		return;
	}
	while (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING)
	{
		glClear(GL_COLOR_BUFFER_BIT);
		vglSwapBuffers(GL_TRUE); /* draws the dialog */
	}
	sceMsgDialogTerm();
}

int Vita_NetEnsure(void)
{
	static int state; /* 0 not tried, 1 ready, -1 failed */
	static char pool[NET_POOL_SIZE];
	SceNetInitParam param;

	if (state != 0)
	{
		return state > 0;
	}

	sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
	param.memory = pool;
	param.size = sizeof(pool);
	param.flags = 0;
	/* Something else may have started it already, which is as good. */
	if ((sceNetShowNetstat() == NET_NOT_STARTED) && (sceNetInit(&param) < 0))
	{
		state = -1;
		return 0;
	}
	sceNetCtlInit();
	state = 1;
	return 1;
}

unsigned int Vita_NetBroadcastIp(void)
{
	SceNetCtlInfo info;
	SceNetInAddr addr;
	SceNetInAddr mask;

	if (!Vita_NetEnsure() || (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info) < 0) ||
	    (sceNetInetPton(SCE_NET_AF_INET, info.ip_address, &addr) <= 0))
	{
		return 0;
	}
	if ((sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_NETMASK, &info) < 0) || (sceNetInetPton(SCE_NET_AF_INET, info.netmask, &mask) <= 0))
	{
		return 0;
	}
	return addr.s_addr | ~mask.s_addr;
}

int Vita_UserName(char *out, int size)
{
	SceAppUtilInitParam init;
	SceAppUtilBootParam boot;
	SceChar8 name[SCE_SYSTEM_PARAM_USERNAME_MAXSIZE];
	int length = 0;

	memset(&init, 0, sizeof(init));
	memset(&boot, 0, sizeof(boot));
	memset(name, 0, sizeof(name));
	sceAppUtilInit(&init, &boot); /* an error when it already was: harmless */
	if (sceAppUtilSystemParamGetString(SCE_SYSTEM_PARAM_ID_USERNAME, name, sizeof(name)) < 0)
	{
		return 0;
	}
	for (int i = 0; (i < (int)sizeof(name)) && (name[i] != 0) && (length < (size - 1)); i++)
	{
		if ((name[i] >= 0x20) && (name[i] < 0x7f))
		{
			/* The game's font only has capitals. */
			out[length++] = (char)(((name[i] >= 'a') && (name[i] <= 'z')) ? (name[i] - 32) : name[i]);
		}
	}
	out[length] = '\0';
	return length;
}
