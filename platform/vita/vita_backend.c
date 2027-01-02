/* PS Vita system layer: entry point, clocks, vitaGL and the network's start. */

#include "vita_backend.h"

#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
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

#define LOG_RING_SIZE (64u * 1024u)

static struct
{
	char ring[LOG_RING_SIZE];
	unsigned int put, got; /* bytes ever put in and written; got only moves in the thread */
	unsigned int dropped;
	SceUID file, thread, mutex, wake;
	int on, closing;
} s_log;

static int LogThread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	for (;;)
	{
		const unsigned int put = __atomic_load_n(&s_log.put, __ATOMIC_ACQUIRE);
		const unsigned int at = s_log.got % LOG_RING_SIZE;
		unsigned int size = put - s_log.got;

		if (size == 0)
		{
			if (__atomic_load_n(&s_log.closing, __ATOMIC_ACQUIRE))
			{
				return 0;
			}
			sceKernelWaitSema(s_log.wake, 1, NULL);
			continue;
		}
		size = (size > (LOG_RING_SIZE - at)) ? (LOG_RING_SIZE - at) : size;
		sceIoWrite(s_log.file, &s_log.ring[at], size);
		__atomic_store_n(&s_log.got, s_log.got + size, __ATOMIC_RELEASE);
	}
}

int Vita_LogOpen(const char *path)
{
	char full[256];

	snprintf(full, sizeof(full), "%s%s", (strchr(path, ':') != NULL) ? "" : VITA_DATA_DIR "/", path);
	s_log.file = sceIoOpen(full, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (s_log.file < 0)
	{
		return 0;
	}
	s_log.put = 0;
	s_log.got = 0;
	s_log.closing = 0;
	s_log.mutex = sceKernelCreateMutex("ctr3d_log", 0, 0, NULL);
	s_log.wake = sceKernelCreateSema("ctr3d_log", 0, 0, 0x7FFFFFFF, NULL);
	s_log.thread = sceKernelCreateThread("ctr3d_log", LogThread, 0x10000100 + 20, 16 * 1024, 0, 0, NULL);
	s_log.on = (s_log.mutex >= 0) && (s_log.wake >= 0) && (s_log.thread >= 0) && (sceKernelStartThread(s_log.thread, 0, NULL) >= 0);
	if (!s_log.on)
	{
		sceIoClose(s_log.file);
	}
	return s_log.on;
}

int Vita_LogLine(const char *text, int urgent)
{
	const unsigned int size = (unsigned int)strlen(text);

	if (!s_log.on)
	{
		return 0;
	}
	sceKernelLockMutex(s_log.mutex, 1, NULL);
	if ((s_log.put - __atomic_load_n(&s_log.got, __ATOMIC_ACQUIRE)) + size > LOG_RING_SIZE)
	{
		s_log.dropped++;
	}
	else
	{
		for (unsigned int i = 0; i < size; i++)
		{
			s_log.ring[(s_log.put + i) % LOG_RING_SIZE] = text[i];
		}
		__atomic_store_n(&s_log.put, s_log.put + size, __ATOMIC_RELEASE);
	}
	sceKernelUnlockMutex(s_log.mutex, 1);
	sceKernelSignalSema(s_log.wake, 1);

	/* An error may be the last thing the game says. */
	for (int i = 0; urgent && (i < 500) && (__atomic_load_n(&s_log.got, __ATOMIC_ACQUIRE) != s_log.put); i++)
	{
		sceKernelDelayThread(1000);
	}
	return 1;
}

void Vita_LogClose(void)
{
	if (!s_log.on)
	{
		return;
	}
	s_log.on = 0;
	__atomic_store_n(&s_log.closing, 1, __ATOMIC_RELEASE);
	sceKernelSignalSema(s_log.wake, 1);
	sceKernelWaitThreadEnd(s_log.thread, NULL, NULL);
	sceIoClose(s_log.file);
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

void Vita_GlShareAsColours(unsigned int from, unsigned int to)
{
	static const unsigned int blank;
	SceGxmTexture *texture;
	SceGxmTexture shared;

	glBindTexture(GL_TEXTURE_2D, from);
	shared = *vglGetGxmTexture(GL_TEXTURE_2D);
	sceGxmTextureSetFormat(&shared, SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR);

	glBindTexture(GL_TEXTURE_2D, to);
	texture = vglGetGxmTexture(GL_TEXTURE_2D);
	if ((texture == NULL) || (sceGxmTextureGetWidth(texture) != sceGxmTextureGetWidth(&shared)))
	{
		/* vitaGL's own memory for it: only so that it counts as a texture. */
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &blank);
		texture = vglGetGxmTexture(GL_TEXTURE_2D);
	}
	*texture = shared;
}

int Vita_GlAsColours(void)
{
	SceGxmTexture *texture = vglGetGxmTexture(GL_TEXTURE_2D);

	if ((texture == NULL) || (sceGxmTextureGetData(texture) == NULL))
	{
		return 0;
	}
	return sceGxmTextureSetFormat(texture, SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR) >= 0;
}

void Vita_GlAlphaIsOne(int one)
{
	SceGxmTexture *texture = vglGetGxmTexture(GL_TEXTURE_2D);

	if (texture != NULL)
	{
		sceGxmTextureSetFormat(texture, one ? SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1BGR : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
	}
}

void Vita_GlWriteTexels(int x, int y, int w, int h, const unsigned short *texels)
{
	const SceGxmTexture *texture = vglGetGxmTexture(GL_TEXTURE_2D);
	const int stride = (sceGxmTextureGetWidth(texture) + 7) & ~7;
	unsigned short *to = (unsigned short *)sceGxmTextureGetData(texture) + (y * stride) + x;

	for (; h > 0; h--, to += stride, texels += w)
	{
		memcpy(to, texels, w * sizeof(*to));
	}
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
