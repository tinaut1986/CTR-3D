/*
 * The multiplayer room as a panel over the game, for the machines without a
 * second screen (PS Vita, PC). The 3DS has it on its bottom screen instead
 * (platform/n3ds/n3ds_bottomui.c); both only talk to native_netplay.h.
 *
 * SELECT opens and closes it. While it is open this machine's pad moves the
 * panel and the game sees a pad at rest; a race of several consoles goes on.
 */

#include <platform/native_input.h>
#include <platform/native_netmenu.h>
#include <platform/native_netplay.h>

#define NETMENU_X 48
#define NETMENU_Y 36
#define NETMENU_W 416
#define NETMENU_H 144
#define NETMENU_CX (NETMENU_X + (NETMENU_W / 2))
#define NETMENU_LINE 12
#define NETMENU_MAX_ROWS (NETPLAY_MAX_ROOMS + 1)

/* The pad's own bits (a pressed button reads 0 in the packet). */
enum
{
	NETPAD_SELECT = 0x0001,
	NETPAD_UP = 0x0010,
	NETPAD_DOWN = 0x0040,
	NETPAD_TRIANGLE = 0x1000,
	NETPAD_CIRCLE = 0x2000,
	NETPAD_CROSS = 0x4000
};

enum
{
	NETROW_HOST = 0,
	NETROW_SEARCH,
	NETROW_START,
	NETROW_LEAVE,
	NETROW_ROOM /* + room */
};

global_variable int s_netMenuOpen;
global_variable int s_netMenuHold; /* closed, but a button is still down */
global_variable int s_netMenuRow;
global_variable int s_netMenuConfirm;
global_variable int s_netMenuInstalled;
global_variable u16 s_netMenuHeld;
global_variable int s_netMenuFrame;

internal void NativeNetMenu_Neutral(struct PlatformInputPadSnapshot *pad)
{
	pad->buttons[0] = 0xff;
	pad->buttons[1] = 0xff;
	memset(pad->analog, 0x80, sizeof(pad->analog));
}

#if defined(CTR_INTERNAL)
/*
 * Presses from a file, to test without hands: pad-script.txt in the folder the
 * game runs from, one "FRAME BITS" (hexadecimal, held for 4 frames) or
 * "FRAME shot" (a picture, pad-FRAME.bmp) per line, frames in order.
 */
internal u16 NativeNetMenu_Script(void)
{
	static struct { int frame; int bits; } s_step[128];
	static int s_steps = -1;
	static int s_frame;
	u16 held = 0;

	if (s_steps < 0)
	{
		FILE *file = fopen("pad-script.txt", "r");
		char what[16];

		s_steps = 0;
		while ((file != NULL) && (s_steps < (int)len(s_step)) && (fscanf(file, "%d %15s", &s_step[s_steps].frame, what) == 2))
		{
			s_step[s_steps].bits = (what[0] == 's') ? -1 : (int)strtol(what, NULL, 16);
			s_steps++;
		}
		if (file != NULL)
		{
			fclose(file);
		}
	}
	if (s_steps == 0)
	{
		return 0;
	}
	s_frame++;
	for (int i = 0; i < s_steps; i++)
	{
		if ((s_step[i].bits < 0) && (s_step[i].frame == s_frame))
		{
			char path[32];

			snprintf(path, sizeof(path), "pad-%05d.bmp", s_frame);
			Platform_SaveScreenshot(path);
		}
		else if ((s_step[i].bits >= 0) && (s_frame >= s_step[i].frame) && (s_frame < (s_step[i].frame + 4)))
		{
			held |= (u16)s_step[i].bits;
		}
	}
	return held;
}
#endif

internal int NativeNetMenu_Rows(const struct NetPlayStatus *status, int *rows)
{
	int count = 0;

	switch (status->state)
	{
	case NETPLAY_OFF:
		rows[count++] = NETROW_HOST;
		rows[count++] = NETROW_SEARCH;
		break;
	case NETPLAY_SEARCHING:
		for (int i = 0; (i < status->rooms) && (i < NETPLAY_MAX_ROOMS); i++)
		{
			rows[count++] = NETROW_ROOM + i;
		}
		rows[count++] = NETROW_LEAVE;
		break;
	case NETPLAY_LOBBY:
		if (status->isHost && (status->players >= 2))
		{
			rows[count++] = NETROW_START;
		}
		rows[count++] = NETROW_LEAVE;
		break;
	default:
		rows[count++] = NETROW_LEAVE;
		break;
	}
	return count;
}

internal void NativeNetMenu_Close(void)
{
	s_netMenuOpen = 0;
	s_netMenuHold = 1;
	s_netMenuConfirm = 0;
}

internal void NativeNetMenu_Choose(const struct NetPlayStatus *status, int row)
{
	switch (row)
	{
	case NETROW_HOST:
		NetPlay_Host();
		break;
	case NETROW_SEARCH:
		NetPlay_Search();
		break;
	case NETROW_START:
		NetPlay_Start();
		NativeNetMenu_Close();
		break;
	case NETROW_LEAVE:
		if ((status->state == NETPLAY_PLAYING) && !s_netMenuConfirm)
		{
			s_netMenuConfirm = 1;
			return;
		}
		NetPlay_Leave();
		break;
	default:
		NetPlay_Join(row - NETROW_ROOM);
		break;
	}
	s_netMenuConfirm = 0;
	s_netMenuRow = 0;
}

int NativeNetMenu_OwnsPad(void)
{
	return s_netMenuOpen || s_netMenuHold;
}

/* Once per game frame, before NetPlay_BeginFrame reads this machine's pad. */
void NativeNetMenu_Update(void)
{
	struct PlatformInputPadSnapshot pad;
	struct NetPlayStatus status;
	int rows[NETMENU_MAX_ROWS];
	int count;
	u16 held;
	u16 tapped;

	Platform_InputReadOwnPad(&pad);
	held = (u16)~(pad.buttons[0] | (pad.buttons[1] << 8));
#if defined(CTR_INTERNAL)
	held |= NativeNetMenu_Script();
#endif
	tapped = held & (u16)~s_netMenuHeld;
	s_netMenuHeld = held;
	s_netMenuFrame++;

	NetPlay_GetStatus(&status);
	if (s_netMenuHold && (held == 0))
	{
		s_netMenuHold = 0;
	}
	if (!s_netMenuOpen)
	{
		if ((tapped & NETPAD_SELECT) != 0)
		{
			s_netMenuOpen = 1;
			s_netMenuHold = 0;
			s_netMenuRow = 0;
			s_netMenuConfirm = 0;
		}
	}
	else
	{
		count = NativeNetMenu_Rows(&status, rows);
		if (s_netMenuRow >= count)
		{
			s_netMenuRow = count - 1;
		}
		if ((tapped & (NETPAD_UP | NETPAD_DOWN)) != 0)
		{
			s_netMenuRow = (s_netMenuRow + (((tapped & NETPAD_UP) != 0) ? (count - 1) : 1)) % count;
			s_netMenuConfirm = 0;
		}
		else if ((tapped & (NETPAD_SELECT | NETPAD_TRIANGLE)) != 0)
		{
			NativeNetMenu_Close();
		}
		else if ((tapped & (NETPAD_CROSS | NETPAD_CIRCLE)) != 0)
		{
			NativeNetMenu_Choose(&status, rows[s_netMenuRow]);
		}
	}

	/* In a round native_netplay.c installs everybody's pads itself. */
	if (NativeNetMenu_OwnsPad() && !NetPlay_InRound())
	{
		struct PlatformInputPadSnapshot out[PLATFORM_INPUT_PAD_COUNT];

		Platform_InputCapturePadSnapshots(out, PLATFORM_INPUT_PAD_COUNT);
		for (int i = 0; i < PLATFORM_INPUT_PAD_COUNT; i++)
		{
			NativeNetMenu_Neutral(&out[i]);
		}
		Platform_InputInstallPadSnapshots(out, PLATFORM_INPUT_PAD_COUNT);
		s_netMenuInstalled = 1;
	}
	else if (s_netMenuInstalled)
	{
		s_netMenuInstalled = 0;
		if (!NetPlay_InRound())
		{
			Platform_InputClearInstalledPadSnapshots();
		}
	}
}

/* What this machine sends to the others while the panel is open. */
void NativeNetMenu_FilterPad(struct PlatformInputPadSnapshot *pad)
{
	if (NativeNetMenu_OwnsPad())
	{
		NativeNetMenu_Neutral(pad);
	}
}

internal const char *NativeNetMenu_EndText(int reason)
{
	switch (reason)
	{
	case NETPLAY_END_LEFT:
		return "THE OTHER PLAYER LEFT";
	case NETPLAY_END_TIMEOUT:
		return "CONNECTION LOST";
	case NETPLAY_END_FULL:
		return "THAT GAME IS FULL OR RUNNING";
	case NETPLAY_END_VERSION:
		return "THE VERSIONS ARE NOT THE SAME";
	case NETPLAY_END_NETWORK:
		return "NO WI-FI CONNECTION";
	case NETPLAY_END_DESYNC:
		return "THE GAMES WENT OUT OF STEP";
	default:
		return NULL;
	}
}

internal void NativeNetMenu_Text(const char *text, int x, int y, int flags, uint32_t *ot)
{
	char line[48];
	int i;

	/* The game's font has capitals only; a 3DS player's name can have others. */
	for (i = 0; (i < ((int)sizeof(line) - 1)) && (text[i] != '\0'); i++)
	{
		line[i] = (char)(((text[i] >= 'a') && (text[i] <= 'z')) ? (text[i] - 32) : text[i]);
	}
	line[i] = '\0';
	DecalFont_DrawLineOT(line, x, y, FONT_SMALL, flags, ot);
}

/* ot: the slot drawn last. In it, what is added first ends up on top. */
void NativeNetMenu_Draw(uint32_t *ot)
{
	struct GameTracker *gGT = sdata->gGT;
	struct NetPlayStatus status;
	int rows[NETMENU_MAX_ROWS];
	const char *text;
	char line[48];
	int count;
	int y = NETMENU_Y + 8;

	NetPlay_GetStatus(&status);
	if (!s_netMenuOpen)
	{
		if ((gGT->levelID == MAIN_MENU_LEVEL) && !NetPlay_InRound() && (sdata->Loading.stage == LOAD_IDLE))
		{
			NativeNetMenu_Text((status.state == NETPLAY_LOBBY) ? "SELECT: ROOM" : "SELECT: MULTIPLAYER", 0x100, 204, JUSTIFY_CENTER | WHITE, ot);
		}
		return;
	}

	NativeNetMenu_Text("MULTIPLAYER", NETMENU_CX, y, JUSTIFY_CENTER | ORANGE, ot);
	y += NETMENU_LINE + 6;

	text = NULL;
	switch (status.state)
	{
	case NETPLAY_OFF:
		text = "ONE CONSOLE FOR EACH PLAYER";
		break;
	case NETPLAY_SEARCHING:
		text = (status.rooms > 0) ? "CHOOSE A GAME" : "LOOKING FOR GAMES...";
		break;
	case NETPLAY_JOINING:
		text = "CONNECTING...";
		break;
	case NETPLAY_LOBBY:
		text = !status.isHost ? "WAITING FOR THE GAME TO START" : ((status.players < 2) ? "WAITING FOR PLAYERS..." : "START WHEN EVERYBODY IS HERE");
		break;
	default:
		snprintf(line, sizeof(line), "CONNECTED, %d MS", status.pingMs);
		text = line;
		break;
	}
	NativeNetMenu_Text(text, NETMENU_CX, y, JUSTIFY_CENTER | WHITE, ot);
	y += NETMENU_LINE + 2;

	if (status.state >= NETPLAY_LOBBY)
	{
		for (int i = 0; (i < status.players) && (i < NETPLAY_MAX_PLAYERS); i++)
		{
			snprintf(line, sizeof(line), "%d  %s%s", i + 1, status.name[i], (i == status.self) ? "  (YOU)" : "");
			NativeNetMenu_Text(line, NETMENU_X + 108, y, WHITE, ot);
			y += NETMENU_LINE;
		}
	}
	text = NativeNetMenu_EndText(status.endReason);
	if (text != NULL)
	{
		NativeNetMenu_Text(text, NETMENU_CX, y, JUSTIFY_CENTER | RED, ot);
	}
	y += NETMENU_LINE;

	count = NativeNetMenu_Rows(&status, rows);
	for (int i = 0; i < count; i++)
	{
		const int row = rows[i];
		int flags = JUSTIFY_CENTER | ORANGE;

		switch (row)
		{
		case NETROW_HOST:
			text = "CREATE GAME";
			break;
		case NETROW_SEARCH:
			text = "JOIN A GAME";
			break;
		case NETROW_START:
			text = "START";
			break;
		case NETROW_LEAVE:
			text = s_netMenuConfirm ? "SURE? PRESS AGAIN" : ((status.state <= NETPLAY_JOINING) ? "CANCEL" : "LEAVE");
			break;
		default:
			snprintf(line, sizeof(line), "%s  %d/%d", status.roomName[row - NETROW_ROOM], status.roomPlayers[row - NETROW_ROOM], NETPLAY_MAX_PLAYERS);
			text = line;
			break;
		}
		if ((i == s_netMenuRow) && ((s_netMenuFrame & 8) != 0))
		{
			flags = JUSTIFY_CENTER | WHITE;
		}
		NativeNetMenu_Text(text, NETMENU_CX, y, flags, ot);
		y += NETMENU_LINE;
	}

	{
		RECT16 box = {NETMENU_X, NETMENU_Y, NETMENU_W, NETMENU_H};
		Color color = {0};

		color.r = 16;
		color.g = 24;
		color.b = 64;
		CTR_Box_DrawSolidBox(&box, color, ot);
	}
}
