/*
 * The port's own menu, for the machines without a second screen (PS Vita, PC).
 * The 3DS has these things on its bottom screen instead
 * (platform/n3ds/n3ds_bottomui.c).
 *
 * SELECT opens and closes it. It is one of the game's own menu boxes
 * (game/RECTMENU.c) with our texts, and a race stops behind it exactly as it
 * does with START: same frozen picture, same silence. The main menu waits too.
 * Two places go on while it is open: cutscenes and the end of a race, where the
 * game has no pause either, and a round of several consoles, which cannot stop
 * for one of them. There the game sees a pad at rest.
 */

#include <platform/debug_items.h>
#include <platform/native_input.h>
#include <platform/native_menu.h>
#include <platform/native_netplay.h>

#define MENU_CFG_FILE "menu.cfg"
#define MENU_MAX_ROWS 16
#define MENU_TEXT_SIZE 48
#define MENU_FPS_WINDOW_US 500000u

/* The pad's own bits (a pressed button reads 0 in the packet). */
enum
{
	MENUPAD_SELECT = 0x0001,
	MENUPAD_START = 0x0008,
	MENUPAD_UP = 0x0010,
	MENUPAD_RIGHT = 0x0020,
	MENUPAD_DOWN = 0x0040,
	MENUPAD_LEFT = 0x0080,
	MENUPAD_TRIANGLE = 0x1000,
	MENUPAD_CIRCLE = 0x2000,
	MENUPAD_CROSS = 0x4000,
	MENUPAD_SQUARE = 0x8000
};

enum
{
	MENUPAGE_MAIN = 0,
	MENUPAGE_NET,
	MENUPAGE_DEBUG
};

enum
{
	MENUROW_INFO = 0, /* a text, not to be chosen */
	MENUROW_RESUME,
	MENUROW_NET,
	MENUROW_FPS,
	MENUROW_SIXTY,
	MENUROW_DEBUG,
	MENUROW_BACK,
	MENUROW_HOST,
	MENUROW_SEARCH,
	MENUROW_START,
	MENUROW_LEAVE,
	MENUROW_FRAMETIME,
	MENUROW_GIVE,
	MENUROW_HIT,
	MENUROW_TRACK,
	MENUROW_MODELS,
	MENUROW_EFFECTS,
	MENUROW_HUD,
	MENUROW_ROOM /* + room; the last one */
};

/* The game's sounds for its menus (RECTMENU_ProcessInput). */
enum
{
	MENUSOUND_MOVE = 0,
	MENUSOUND_CHOOSE = 1,
	MENUSOUND_BACK = 2
};

#define MENU_TR(en, es) (s_menuSpanish ? (es) : (en))

global_variable int s_menuOpen;
global_variable int s_menuHold; /* closed, but a button is still down */
global_variable int s_menuPaused; /* the race is stopped by us */
global_variable int s_menuDemoTimer;
global_variable int s_menuInRound; /* on the last frame */
global_variable int s_menuPage;
global_variable int s_menuRow;
global_variable int s_menuConfirm;
global_variable int s_menuInstalled;
global_variable u16 s_menuHeld;
global_variable int s_menuSpanish;
global_variable int s_menuShowFps;

global_variable int s_menuFpsX10;
global_variable int s_menuWorkUs;

/* The page being shown: what each row does, and the box the game draws. */
global_variable int s_menuCount;
global_variable int s_menuAction[MENU_MAX_ROWS];
global_variable char s_menuText[MENU_MAX_ROWS + 2][MENU_TEXT_SIZE]; /* 0 empty, 1 the title */
global_variable struct MenuRow s_menuRows[MENU_MAX_ROWS + 1];
global_variable struct RectMenu s_menuBox;

#if defined(CTR_INTERNAL)
int g_dbg_giveItem = -1;
int g_dbg_hitItem = -1;
global_variable int s_menuShowTime;
global_variable int s_menuGive;
global_variable int s_menuHit;

/* In the order of include/platform/debug_items.h. */
internal const char *const s_menuGiveName[DEBUG_GIVE_COUNT][2] = {
    {"RANDOM", "AL AZAR"},   {"TURBO", "TURBO"},   {"BOMB", "BOMBA"},     {"BOMB X3", "BOMBA X3"},      {"MISSILE", "MISIL"},
    {"MISSILE X3", "MISIL X3"}, {"TNT", "TNT"},    {"POTION", "POCION"},  {"SHIELD", "ESCUDO"},         {"MASK", "MASCARA"},
    {"CLOCK", "RELOJ"},      {"WARPBALL", "BOLA WARP"}, {"INVISIBLE", "INVISIBLE"}, {"10 WUMPA", "10 WUMPAS"}};
internal const char *const s_menuHitName[DEBUG_HIT_COUNT][2] = {
    {"BOMB", "BOMBA"},       {"MISSILE", "MISIL"}, {"TNT", "TNT"},        {"NITRO", "NITRO"},           {"GREEN POTION", "POCION VERDE"},
    {"RED POTION", "POCION ROJA"}, {"CLOCK", "RELOJ"}, {"WARPBALL", "BOLA WARP"}, {"SQUISH", "APLASTADO"}, {"BURN", "QUEMADO"},
    {"SPIN", "TROMPO"}};
#endif

internal void NativeMenu_Neutral(struct PlatformInputPadSnapshot *pad)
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
global_variable u16 s_menuScripted; /* what the file holds down this frame */

internal u16 NativeMenu_Script(void)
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

/* ---- what is kept between games ------------------------------------------ */

/* The pacer's FRAME SKIP: 0 = 60 where the game allows it and the machine can, 1 = 30, as the original. */
internal int NativeMenu_Sixty(void)
{
	return g_dbg_frameCap != 1;
}

internal void NativeMenu_SetSixty(int on)
{
	g_dbg_frameCap = on ? 0 : 1;
}

internal void NativeMenu_LoadOnce(void)
{
	static int s_loaded;
	SDL_Locale **locales;
	char path[1100];
	char name[24];
	FILE *file;
	int value;

	if (s_loaded)
	{
		return;
	}
	s_loaded = 1;

	locales = SDL_GetPreferredLocales(NULL);
	if (locales != NULL)
	{
		s_menuSpanish = (locales[0] != NULL) && (locales[0]->language != NULL) && (strncmp(locales[0]->language, "es", 2) == 0);
		SDL_free(locales);
	}

	snprintf(path, sizeof(path), "%s/" MENU_CFG_FILE, NativeAssets_GetBaseDir());
	file = fopen(path, "r");
	if (file == NULL)
	{
		return;
	}
	while (fscanf(file, "%23s %d", name, &value) == 2)
	{
		if (strcmp(name, "showfps") == 0)
		{
			s_menuShowFps = value != 0;
		}
		else if (strcmp(name, "fps60") == 0)
		{
			NativeMenu_SetSixty(value != 0);
		}
	}
	fclose(file);
}

internal void NativeMenu_Save(void)
{
	char path[1100];
	FILE *file;

	snprintf(path, sizeof(path), "%s/" MENU_CFG_FILE, NativeAssets_GetBaseDir());
	file = fopen(path, "w");
	if (file != NULL)
	{
		fprintf(file, "showfps %d\nfps60 %d\n", s_menuShowFps, NativeMenu_Sixty());
		fclose(file);
	}
}

/* ---- the frame rate ------------------------------------------------------ */

void NativeMenu_NoteFrame(uint64_t periodUs, uint64_t idleUs, int drawn)
{
	static uint64_t s_period;
	static uint64_t s_work;
	static int s_frames;
	static int s_drawn;

	s_period += periodUs;
	s_work += (periodUs > idleUs) ? (periodUs - idleUs) : 0;
	s_frames++;
	s_drawn += drawn != 0;
	if (s_period < MENU_FPS_WINDOW_US)
	{
		return;
	}
	s_menuFpsX10 = (int)((((uint64_t)s_drawn * 10000000u) + (s_period / 2)) / s_period);
	s_menuWorkUs = (int)(s_work / (uint64_t)s_frames);
	s_period = 0;
	s_work = 0;
	s_frames = 0;
	s_drawn = 0;
}

int NativeMenu_FpsText(char *buf, int bufSize)
{
	if (!s_menuShowFps || (s_menuFpsX10 == 0))
	{
		return 0;
	}
#if defined(CTR_INTERNAL)
	if (s_menuShowTime)
	{
		snprintf(buf, (size_t)bufSize, "FPS %d.%d  %d.%dMS", s_menuFpsX10 / 10, s_menuFpsX10 % 10, s_menuWorkUs / 1000, (s_menuWorkUs / 100) % 10);
		return 1;
	}
#endif
	snprintf(buf, (size_t)bufSize, "FPS %d.%d", s_menuFpsX10 / 10, s_menuFpsX10 % 10);
	return 1;
}

/* ---- the pause ----------------------------------------------------------- */

/* Where START would pause (MainFrame_GameLogic, MainFreeze_IfPressStart), and
 * in the demo races too. */
internal int NativeMenu_CanPause(void)
{
	const struct GameTracker *gGT = sdata->gGT;

	return !NetPlay_InRound() && (sdata->Loading.stage == LOAD_IDLE) && (sdata->load_inProgress == 0) && (sdata->pause_state == 0) &&
	       ((gGT->gameMode1 & (PAUSE_ALL | GAME_CUTSCENE | END_OF_RACE | MAIN_MENU | LOADING)) == 0) && (gGT->levelID != MAIN_MENU_LEVEL) &&
	       (gGT->overlayIndex_Threads != OVERLAY_INDEX_NONE) && (sdata->ptrActiveMenu == NULL) && (sdata->AkuAkuHintState == 0) &&
	       !RaceFlag_IsFullyOnScreen() && ((gGT->renderFlags & RENDER_FLAG_CHECKERED_FLAG) == 0) && ((u32)(gGT->levelID - OXIDE_ENDING) >= 2) &&
	       ((gGT->gameMode2 & VEH_FREEZE_PODIUM) == 0);
}

internal void NativeMenu_Pause(void)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!NativeMenu_CanPause())
	{
		return;
	}
	s_menuPaused = 1;
	s_menuDemoTimer = gGT->demoCountdownTimer;
	/* The game's own menus fill these; none is open, and an old START there
	 * would end the pause. */
	RECTMENU_ClearInput();
	gGT->gameModeEnd = (gGT->gameMode1 & GAME_MODE_END_RETAINED_MODE_MASK) | PAUSE_1;
	gGT->gameMode1 |= PAUSE_1;
	MainFrame_TogglePauseAudio(1);
	ElimBG_Activate(gGT);
}

internal void NativeMenu_Unpause(void)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!s_menuPaused)
	{
		return;
	}
	s_menuPaused = 0;
	ElimBG_Deactivate(gGT);
	gGT->gameMode1 &= ~PAUSE_1;
	MainFrame_TogglePauseAudio(0);
	gGT->cooldownFromUnpauseUntilPause = 5;
}

/* A round's consoles must do the same: there our menu makes no sound. */
internal void NativeMenu_Sound(int sound)
{
	if (!NetPlay_InRound() && (sdata->Loading.stage == LOAD_IDLE))
	{
		OtherFX_Play(sound, 1);
	}
}

/* ---- the pages ----------------------------------------------------------- */

internal void NativeMenu_AddText(int action, const char *text)
{
	char *to;
	int i;

	if (s_menuCount >= MENU_MAX_ROWS)
	{
		return;
	}
	/* The game's font has capitals only; a 3DS player's name can have others. */
	to = s_menuText[s_menuCount + 2];
	for (i = 0; (i < (MENU_TEXT_SIZE - 1)) && (text[i] != '\0'); i++)
	{
		to[i] = (char)(((text[i] >= 'a') && (text[i] <= 'z')) ? (text[i] - 32) : text[i]);
	}
	to[i] = '\0';
	s_menuAction[s_menuCount++] = action;
}

/* "NAME      VALUE". The font's letters are all as wide, so the rows line up. */
internal void NativeMenu_AddValue(int action, const char *name, const char *value)
{
	const int width = (s_menuPage == MENUPAGE_MAIN) ? 16 : 28;
	char line[MENU_TEXT_SIZE];

	snprintf(line, sizeof(line), "%s%*s", name, width - (int)strlen(name), value);
	NativeMenu_AddText(action, line);
}

internal const char *NativeMenu_OnOff(int on)
{
	return on ? MENU_TR("ON", "SI") : MENU_TR("OFF", "NO");
}

internal const char *NativeMenu_EndText(int reason)
{
	switch (reason)
	{
	case NETPLAY_END_LEFT:
		return MENU_TR("THE OTHER PLAYER LEFT", "EL OTRO JUGADOR SE HA IDO");
	case NETPLAY_END_TIMEOUT:
		return MENU_TR("CONNECTION LOST", "CONEXION PERDIDA");
	case NETPLAY_END_FULL:
		return MENU_TR("THAT GAME IS FULL OR RUNNING", "PARTIDA LLENA O EN MARCHA");
	case NETPLAY_END_VERSION:
		return MENU_TR("THE VERSIONS ARE NOT THE SAME", "LAS VERSIONES NO COINCIDEN");
	case NETPLAY_END_NETWORK:
		return MENU_TR("NO WI-FI CONNECTION", "NO HAY CONEXION WI-FI");
	case NETPLAY_END_DESYNC:
		return MENU_TR("THE GAMES WENT OUT OF STEP", "LAS PARTIDAS YA NO COINCIDEN");
	default:
		return NULL;
	}
}

internal void NativeMenu_BuildNet(const struct NetPlayStatus *status)
{
	const char *text;
	char line[MENU_TEXT_SIZE];

	switch (status->state)
	{
	case NETPLAY_OFF:
		text = MENU_TR("ONE CONSOLE FOR EACH PLAYER", "UNA CONSOLA POR JUGADOR");
		break;
	case NETPLAY_SEARCHING:
		text = (status->rooms > 0) ? MENU_TR("CHOOSE A GAME", "ELIGE UNA PARTIDA") : MENU_TR("LOOKING FOR GAMES...", "BUSCANDO PARTIDAS...");
		break;
	case NETPLAY_JOINING:
		text = MENU_TR("CONNECTING...", "CONECTANDO...");
		break;
	case NETPLAY_LOBBY:
		text = !status->isHost ? MENU_TR("WAITING FOR THE HOST TO START", "ESPERANDO A QUE EMPIECE")
		                       : ((status->players < 2) ? MENU_TR("WAITING FOR PLAYERS...", "ESPERANDO JUGADORES...")
		                                                : MENU_TR("START WHEN EVERYBODY IS HERE", "EMPIEZA CUANDO ESTEN TODOS"));
		break;
	default:
		snprintf(line, sizeof(line), MENU_TR("CONNECTED, %d MS", "CONECTADO, %d MS"), status->pingMs);
		text = line;
		break;
	}
	NativeMenu_AddText(MENUROW_INFO, text);

	if (status->state >= NETPLAY_LOBBY)
	{
		for (int i = 0; (i < status->players) && (i < NETPLAY_MAX_PLAYERS); i++)
		{
			snprintf(line, sizeof(line), "%d %s%s", i + 1, status->name[i], (i == status->self) ? MENU_TR(" - YOU", " - TU") : "");
			NativeMenu_AddText(MENUROW_INFO, line);
		}
	}
	text = NativeMenu_EndText(status->endReason);
	if (text != NULL)
	{
		NativeMenu_AddText(MENUROW_INFO, text);
	}
	NativeMenu_AddText(MENUROW_INFO, "");

	switch (status->state)
	{
	case NETPLAY_OFF:
		NativeMenu_AddText(MENUROW_HOST, MENU_TR("CREATE GAME", "CREAR PARTIDA"));
		NativeMenu_AddText(MENUROW_SEARCH, MENU_TR("JOIN A GAME", "UNIRSE A UNA PARTIDA"));
		break;
	case NETPLAY_SEARCHING:
		for (int i = 0; (i < status->rooms) && (i < NETPLAY_MAX_ROOMS); i++)
		{
			snprintf(line, sizeof(line), "%s  %d/%d", status->roomName[i], status->roomPlayers[i], NETPLAY_MAX_PLAYERS);
			NativeMenu_AddText(MENUROW_ROOM + i, line);
		}
		NativeMenu_AddText(MENUROW_LEAVE, MENU_TR("STOP LOOKING", "DEJAR DE BUSCAR"));
		break;
	case NETPLAY_LOBBY:
		if (status->isHost && (status->players >= 2))
		{
			NativeMenu_AddText(MENUROW_START, MENU_TR("START", "EMPEZAR"));
		}
		/* fall through */
	default:
		NativeMenu_AddText(MENUROW_LEAVE, s_menuConfirm ? MENU_TR("SURE? PRESS AGAIN", "SEGURO? PULSA OTRA VEZ") : MENU_TR("LEAVE THE GAME", "SALIR DE LA PARTIDA"));
		break;
	}
	NativeMenu_AddText(MENUROW_BACK, MENU_TR("BACK", "VOLVER"));
}

#if defined(CTR_INTERNAL)
internal void NativeMenu_BuildDebug(void)
{
	NativeMenu_AddValue(MENUROW_FRAMETIME, MENU_TR("FRAME TIME", "TIEMPO POR FRAME"), NativeMenu_OnOff(s_menuShowTime));
	if (!NetPlay_InRound())
	{
		NativeMenu_AddValue(MENUROW_GIVE, MENU_TR("GIVE ME", "DARME"), s_menuGiveName[s_menuGive][s_menuSpanish]);
		NativeMenu_AddValue(MENUROW_HIT, MENU_TR("HIT ME WITH", "GOLPEARME CON"), s_menuHitName[s_menuHit][s_menuSpanish]);
	}
	NativeMenu_AddValue(MENUROW_TRACK, MENU_TR("DRAW TRACK", "DIBUJAR PISTA"), NativeMenu_OnOff(!gCtrDebugSkipLevelGeometry));
	NativeMenu_AddValue(MENUROW_MODELS, MENU_TR("DRAW MODELS", "DIBUJAR MODELOS"), NativeMenu_OnOff(!gCtrDebugSkipInstances));
	NativeMenu_AddValue(MENUROW_EFFECTS, MENU_TR("DRAW EFFECTS", "DIBUJAR EFECTOS"), NativeMenu_OnOff(!gCtrDebugSkipEffects));
	NativeMenu_AddValue(MENUROW_HUD, MENU_TR("DRAW HUD", "DIBUJAR HUD"), NativeMenu_OnOff(!gCtrDebugSkipHUD));
	NativeMenu_AddText(MENUROW_BACK, MENU_TR("BACK", "VOLVER"));
	NativeMenu_AddText(MENUROW_INFO, "");
	NativeMenu_AddText(MENUROW_INFO, CTR_NATIVE_VERSION);
}
#endif

/* Fills the page's rows, and leaves the cursor on one that can be chosen. */
internal void NativeMenu_Build(const struct NetPlayStatus *status)
{
	const char *title = "MENU";

	s_menuCount = 0;
	switch (s_menuPage)
	{
	case MENUPAGE_NET:
		title = MENU_TR("MULTIPLAYER", "MULTIJUGADOR");
		NativeMenu_BuildNet(status);
		break;
#if defined(CTR_INTERNAL)
	case MENUPAGE_DEBUG:
		title = MENU_TR("DEBUG", "DEPURACION");
		NativeMenu_BuildDebug();
		break;
#endif
	default:
		NativeMenu_AddText(MENUROW_RESUME, MENU_TR("RESUME", "CONTINUAR"));
		NativeMenu_AddText(MENUROW_NET, MENU_TR("MULTIPLAYER", "MULTIJUGADOR"));
		NativeMenu_AddValue(MENUROW_SIXTY, "60 FPS", NativeMenu_OnOff(NativeMenu_Sixty()));
		NativeMenu_AddValue(MENUROW_FPS, MENU_TR("SHOW FPS", "MOSTRAR FPS"), NativeMenu_OnOff(s_menuShowFps));
#if defined(CTR_INTERNAL)
		NativeMenu_AddText(MENUROW_DEBUG, MENU_TR("DEBUG", "DEPURACION"));
#endif
		break;
	}
	snprintf(s_menuText[1], sizeof(s_menuText[1]), "%s", title);

	s_menuRow = (s_menuRow >= s_menuCount) ? (s_menuCount - 1) : s_menuRow;
	for (int i = 0; (i < s_menuCount) && (s_menuAction[s_menuRow] == MENUROW_INFO); i++)
	{
		s_menuRow = (s_menuRow + 1) % s_menuCount;
	}
}

internal void NativeMenu_SetPage(int page, int action)
{
	struct NetPlayStatus status;

	s_menuPage = page;
	s_menuRow = 0;
	s_menuConfirm = 0;
	NetPlay_GetStatus(&status);
	NativeMenu_Build(&status);
	for (int i = 0; i < s_menuCount; i++)
	{
		if (s_menuAction[i] == action)
		{
			s_menuRow = i;
		}
	}
}

internal void NativeMenu_Close(void)
{
	s_menuOpen = 0;
	s_menuHold = 1;
	s_menuConfirm = 0;
	NativeMenu_Unpause();
}

internal void NativeMenu_Back(void)
{
	if (s_menuPage == MENUPAGE_MAIN)
	{
		NativeMenu_Close();
	}
	else
	{
		NativeMenu_SetPage(MENUPAGE_MAIN, (s_menuPage == MENUPAGE_NET) ? MENUROW_NET : MENUROW_DEBUG);
	}
}

/* step: -1 or 1 from left and right, 0 from the button. 0 = that row has no value. */
internal int NativeMenu_Change(int action, int step)
{
	switch (action)
	{
	case MENUROW_FPS:
		s_menuShowFps ^= 1;
		NativeMenu_Save();
		return 1;
	case MENUROW_SIXTY:
		NativeMenu_SetSixty(!NativeMenu_Sixty());
		NativeMenu_Save();
		return 1;
#if defined(CTR_INTERNAL)
	case MENUROW_FRAMETIME:
		s_menuShowTime ^= 1;
		if (s_menuShowTime && !s_menuShowFps)
		{
			s_menuShowFps = 1; /* it goes in the same line */
			NativeMenu_Save();
		}
		return 1;
	case MENUROW_TRACK:
		gCtrDebugSkipLevelGeometry ^= 1;
		return 1;
	case MENUROW_MODELS:
		gCtrDebugSkipInstances ^= 1;
		return 1;
	case MENUROW_EFFECTS:
		gCtrDebugSkipEffects ^= 1;
		return 1;
	case MENUROW_HUD:
		gCtrDebugSkipHUD ^= 1;
		return 1;
	case MENUROW_GIVE:
		s_menuGive = (s_menuGive + step + DEBUG_GIVE_COUNT) % DEBUG_GIVE_COUNT;
		return step != 0;
	case MENUROW_HIT:
		s_menuHit = (s_menuHit + step + DEBUG_HIT_COUNT) % DEBUG_HIT_COUNT;
		return step != 0;
#endif
	default:
		return 0;
	}
}

internal void NativeMenu_Choose(const struct NetPlayStatus *status, int action)
{
	const int confirmed = s_menuConfirm;

	s_menuConfirm = 0;
	if (NativeMenu_Change(action, 0))
	{
		return;
	}
	switch (action)
	{
	case MENUROW_RESUME:
		NativeMenu_Close();
		break;
	case MENUROW_NET:
		NativeMenu_SetPage(MENUPAGE_NET, MENUROW_INFO);
		break;
	case MENUROW_DEBUG:
		NativeMenu_SetPage(MENUPAGE_DEBUG, MENUROW_FRAMETIME);
		break;
	case MENUROW_BACK:
		NativeMenu_Back();
		break;
	case MENUROW_HOST:
		NetPlay_Host();
		s_menuRow = 0;
		break;
	case MENUROW_SEARCH:
		NetPlay_Search();
		s_menuRow = 0;
		break;
	case MENUROW_START:
		NativeMenu_Close();
		NetPlay_Start();
		break;
	case MENUROW_LEAVE:
		if ((status->state == NETPLAY_PLAYING) && !confirmed)
		{
			s_menuConfirm = 1;
			break;
		}
		NetPlay_Leave();
		s_menuRow = 0;
		break;
#if defined(CTR_INTERNAL)
	case MENUROW_GIVE:
		g_dbg_giveItem = s_menuGive;
		NativeMenu_Close(); /* it is given on the next frame of the race */
		break;
	case MENUROW_HIT:
		g_dbg_hitItem = s_menuHit;
		NativeMenu_Close();
		break;
#endif
	default:
		if (action >= MENUROW_ROOM)
		{
			NetPlay_Join(action - MENUROW_ROOM);
			s_menuRow = 0;
		}
		break;
	}
}

int NativeMenu_OwnsPad(void)
{
	return s_menuOpen || s_menuHold;
}

int NativeMenu_HoldsGameMenu(void)
{
	return s_menuOpen && !NetPlay_InRound();
}

internal u16 NativeMenu_ReadPad(void)
{
	struct PlatformInputPadSnapshot pad;
	u16 held;

	Platform_InputReadOwnPad(&pad);
	held = (u16)~(pad.buttons[0] | (pad.buttons[1] << 8));
	/* The left stick moves the game's menus too. */
	held |= (pad.analog[3] < 0x40) ? MENUPAD_UP : 0;
	held |= (pad.analog[3] > 0xc0) ? MENUPAD_DOWN : 0;
	held |= (pad.analog[2] < 0x40) ? MENUPAD_LEFT : 0;
	held |= (pad.analog[2] > 0xc0) ? MENUPAD_RIGHT : 0;
#if defined(CTR_INTERNAL)
	s_menuScripted = NativeMenu_Script();
	held |= s_menuScripted;
#endif
	return held;
}

/* Once per game frame, before NetPlay_BeginFrame reads this machine's pad. */
void NativeMenu_Update(void)
{
	struct NetPlayStatus status;
	u16 tapped;
	u16 held;

	NativeMenu_LoadOnce();
	held = NativeMenu_ReadPad();
	tapped = held & (u16)~s_menuHeld;
	s_menuHeld = held;

	if (s_menuHold && (held == 0))
	{
		s_menuHold = 0;
	}
	if (s_menuOpen && ((NetPlay_InRound() && !s_menuInRound) || (s_menuPaused && (sdata->Loading.stage != LOAD_IDLE))))
	{
		/* A round that begins, or a level that loads, is not stopped by us. */
		NativeMenu_Close();
	}
	s_menuInRound = NetPlay_InRound();
	if (s_menuPaused)
	{
		sdata->gGT->demoCountdownTimer = s_menuDemoTimer;
	}
	NetPlay_GetStatus(&status);
	if (!s_menuOpen)
	{
		if (((tapped & MENUPAD_SELECT) != 0) && (sdata->Loading.stage == LOAD_IDLE))
		{
			s_menuOpen = 1;
			s_menuHold = 0;
			NativeMenu_SetPage((status.state != NETPLAY_OFF) ? MENUPAGE_NET : MENUPAGE_MAIN, MENUROW_INFO);
			NativeMenu_Pause();
			NativeMenu_Sound(MENUSOUND_CHOOSE);
		}
	}
	else
	{
		NativeMenu_Build(&status);
		if ((tapped & (MENUPAD_UP | MENUPAD_DOWN)) != 0)
		{
			do
			{
				s_menuRow = (s_menuRow + (((tapped & MENUPAD_UP) != 0) ? (s_menuCount - 1) : 1)) % s_menuCount;
			} while (s_menuAction[s_menuRow] == MENUROW_INFO);
			s_menuConfirm = 0;
			NativeMenu_Sound(MENUSOUND_MOVE);
		}
		else if ((tapped & (MENUPAD_LEFT | MENUPAD_RIGHT)) != 0)
		{
			if (NativeMenu_Change(s_menuAction[s_menuRow], ((tapped & MENUPAD_LEFT) != 0) ? -1 : 1))
			{
				NativeMenu_Sound(MENUSOUND_MOVE);
			}
		}
		else if ((tapped & (MENUPAD_SELECT | MENUPAD_START)) != 0)
		{
			NativeMenu_Close();
			NativeMenu_Sound(MENUSOUND_CHOOSE);
		}
		else if ((tapped & (MENUPAD_TRIANGLE | MENUPAD_SQUARE)) != 0)
		{
			NativeMenu_Back();
			NativeMenu_Sound(MENUSOUND_BACK);
		}
		else if ((tapped & (MENUPAD_CROSS | MENUPAD_CIRCLE)) != 0)
		{
			NativeMenu_Choose(&status, s_menuAction[s_menuRow]);
			NativeMenu_Sound(MENUSOUND_CHOOSE);
		}
		NetPlay_GetStatus(&status);
		NativeMenu_Build(&status);
	}

	/* In a round native_netplay.c installs everybody's pads itself. */
#if defined(CTR_INTERNAL)
	const int scripted = s_menuScripted != 0;
#else
	const int scripted = 0;
#endif
	if ((NativeMenu_OwnsPad() || scripted) && !NetPlay_InRound())
	{
		struct PlatformInputPadSnapshot out[PLATFORM_INPUT_PAD_COUNT];

		Platform_InputCapturePadSnapshots(out, PLATFORM_INPUT_PAD_COUNT);
		for (int i = 0; i < PLATFORM_INPUT_PAD_COUNT; i++)
		{
			NativeMenu_Neutral(&out[i]);
		}
#if defined(CTR_INTERNAL)
		if (!NativeMenu_OwnsPad())
		{
			out[0].buttons[0] = (u8)~s_menuScripted;
			out[0].buttons[1] = (u8)(~s_menuScripted >> 8);
		}
#endif
		Platform_InputInstallPadSnapshots(out, PLATFORM_INPUT_PAD_COUNT);
		s_menuInstalled = 1;
	}
	else if (s_menuInstalled)
	{
		s_menuInstalled = 0;
		if (!NetPlay_InRound())
		{
			Platform_InputClearInstalledPadSnapshots();
		}
	}
}

/* What this machine sends to the others while the menu is open. */
void NativeMenu_FilterPad(struct PlatformInputPadSnapshot *pad)
{
	if (NativeMenu_OwnsPad())
	{
		NativeMenu_Neutral(pad);
	}
}

/* ---- drawing ------------------------------------------------------------- */

/* Where the game draws its own menus: before them and the HUD, which leaves it
 * on top (in one slot of the ordering table, the first one added). */
void NativeMenu_Draw(void)
{
	char *strings[MENU_MAX_ROWS + 2];
	char **gameStrings = sdata->lngStrings;
	s16 width = 0;

	if (!s_menuOpen || (s_menuCount == 0))
	{
		return;
	}
	for (int i = 0; i < (s_menuCount + 2); i++)
	{
		strings[i] = s_menuText[i];
	}
	for (int i = 0; i < s_menuCount; i++)
	{
		s_menuRows[i].stringIndex = (s16)((i + 2) | ((s_menuAction[i] == MENUROW_INFO) ? MENU_ROW_LOCKED : 0));
	}
	s_menuRows[s_menuCount].stringIndex = RECTMENU_STRING_NONE;

	s_menuBox.stringIndexTitle = 1;
	s_menuBox.posX_curr = 0x100;
	s_menuBox.posY_curr = 0x6c;
	s_menuBox.state = CENTER_ON_COORDS | BIG_TEXT_IN_TITLE | ((s_menuPage == MENUPAGE_MAIN) ? 0 : USE_SMALL_FONT);
	s_menuBox.rows = s_menuRows;
	s_menuBox.drawStyle = 4;
	s_menuBox.rowSelected = (s16)s_menuRow;

	/* The game's boxes take their texts from its table by number. */
	sdata->lngStrings = strings;
	RECTMENU_GetWidth(&s_menuBox, &width, 0);
	RECTMENU_DrawSelf(&s_menuBox, 0, 0, width);
	sdata->lngStrings = gameStrings;
}

void NativeMenu_DrawHint(uint32_t *ot)
{
	struct NetPlayStatus status;

	if (s_menuOpen || NetPlay_InRound() || (sdata->gGT->levelID != MAIN_MENU_LEVEL) || (sdata->ptrActiveMenu != &D230.menuMainMenu) ||
	    (sdata->Loading.stage != LOAD_IDLE))
	{
		return;
	}
	NetPlay_GetStatus(&status);
	DecalFont_DrawLineOT((char *)((status.state == NETPLAY_LOBBY) ? MENU_TR("SELECT: ROOM", "SELECT: SALA") : "SELECT: MENU"), 0x100, 194, FONT_SMALL,
	                     JUSTIFY_CENTER | WHITE, ot);
}
