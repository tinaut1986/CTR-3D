#include "platform/native_mp_test.h"

#include <common.h>

/*
 * --mp-test key=value,...   a multiplayer race with scripted pads, to check
 * that the race does not depend on the view that is drawn nor on the speed of
 * the machine (PC, internal builds).
 *
 *   players=2   human players (1-4)
 *   view=0      player to draw, -1 = split screen
 *   level=3     track
 *   seed=1      race seed; also changes the pads
 *   bots=0      1 = arcade race with AI karts, 2 = battle
 *   laps=3      laps
 *   finish=0    race frame that puts everybody at the last lap's end, 0 = never
 *   frames=3000 race frames before closing
 *   shot=600    a picture (OUT-NNNNN.bmp) every so many race frames, 0 = none
 *   out=PATH    prefix for the pictures and the sums (OUT.txt)
 *   turbo=1     do not wait for the vblank
 *   jitter=0    1 = burn a random time each frame
 *   step=1      0 = not in step: the race may run at 60 fps, and so its sums mean nothing
 *   hit=-1      what hits the first player every 300 race frames (include/platform/debug_items.h)
 *   gpu=0       1 = wait for the GPU after each frame, to time it (Vita: framebuffer_flush_ms of --perf-dir)
 *   pause=0     race frame that presses START, and again 60 frames later; 0 = never
 *   track=1     0 = the track by packets (OpenGL resident builds), and with it the models
 *   models=1    0 = the models by packets
 *   sky=1       0 = the sky by packets
 *   net=0       1 = through the network (--net-host / --net-join): frames, shot
 *               and the log count network frames, and the pads go through the
 *               game's own menus: row= picks the mode (0 VS, 1 battle, 2 arcade)
 *   dirty=0     1 = this process comes from another game (settings, unlocks)
 *   break=0     network frame that changes a driver only here: a desync
 *   slow=0      network frame from which this process says, for 64 frames, that it cannot keep up with 60; outside
 *               them it says that it can. 0 = what it measures
 *   bye=0       1 = say goodbye when closing
 *
 * OUT.txt has one line every 30 race frames with the sums of Lockstep_Hash;
 * two runs with the same settings must write the same file.
 */

int g_nativeTurbo = 0;

#if defined(CTR_INTERNAL)
global_variable int s_autoDriveSeed = 1;

internal u32 NativeMpTest_Noise(u32 a, u32 b)
{
	u32 h = (a * 2654435761u) ^ (b * 40503u) ^ ((u32)s_autoDriveSeed * 97u);

	h ^= h >> 15;
	h *= 2246822519u;
	return h ^ (h >> 13);
}

// PSX pad bits, active low: byte 0 = select/start/d-pad, byte 1 = shoulders/shapes.
// Follows the respawn points, with some slides and items. Also the consoles' `netauto`.
void NativeMpTest_Drive(struct GameTracker *gGT, int player, unsigned raceFrame, struct PlatformInputPadSnapshot *pad)
{
	struct Driver *d = gGT->drivers[player];
	struct Level *level = gGT->level1;
	const u32 frame = raceFrame;
	u8 held0 = 0;
	u8 held1 = 0x40; // cross

	if ((d != NULL) && (level != NULL) && (level->ptr_restart_points != NULL) && (level->cnt_restart_points > 0))
	{
		const struct CheckpointNode *nodes = level->ptr_restart_points;
		const int x = d->posCurr.x >> 8;
		const int z = d->posCurr.z >> 8;
		int best = 0;
		s64 bestDist = -1;
		int angle;

		for (int i = 0; i < level->cnt_restart_points; i++)
		{
			const s64 dx = nodes[i].pos.x - x;
			const s64 dz = nodes[i].pos.z - z;
			const s64 dist = (dx * dx) + (dz * dz);

			if ((bestDist < 0) || (dist < bestDist))
			{
				bestDist = dist;
				best = i;
			}
		}
		best = nodes[best].nextIndex_forward;
		best = nodes[best].nextIndex_forward;
		angle = (ratan2(nodes[best].pos.x - x, nodes[best].pos.z - z) - d->rotCurr.y) & 0xfff;
		if (angle > 0x800)
		{
			angle -= 0x1000;
		}
		if (angle > 0x60)
		{
			held0 |= 0x80; // left
		}
		else if (angle < -0x60)
		{
			held0 |= 0x20; // right
		}
	}
	else
	{
		held0 |= (NativeMpTest_Noise(frame / 24u, (u32)player) & 1u) ? 0x80 : 0x20;
	}

	if ((NativeMpTest_Noise(frame / 40u, 100u + (u32)player) & 7u) == 0)
	{
		held1 |= 0x08; // R1: hop, slide
	}
	if (((frame % 50u) < 3u) && ((NativeMpTest_Noise(frame / 50u, 200u + (u32)player) & 3u) == 0))
	{
		held1 |= 0x20; // circle: item
	}

	pad->buttons[0] = (u8)~held0;
	pad->buttons[1] = (u8)~held1;
}
#endif

#if defined(CTR_INTERNAL) && !defined(__3DS__)

struct NativeMpTest
{
	int on, players, view, level, seed, bots, laps, finish, frames, shot, turbo, jitter, net, row, dirty, breakAt, slow, bye, close, pause, hit;
	int state, menuFrames, raceFrames;
	char out[200];
	FILE *log;
};

global_variable struct NativeMpTest s_mpTest;

internal int NativeMpTest_Value(const char *spec, const char *key, int fallback)
{
	const char *p = strstr(spec, key);

	return (p != NULL) ? atoi(p + strlen(key)) : fallback;
}

void NativeMpTest_ConfigureFromArgs(int argc, char **argv)
{
	for (int i = 1; (i + 1) < argc; i++)
	{
		const char *spec = argv[i + 1];
		const char *out;

		if (strcmp(argv[i], "--mp-test") != 0)
		{
			continue;
		}
		s_mpTest.on = 1;
		s_mpTest.players = NativeMpTest_Value(spec, "players=", 2);
		s_mpTest.view = NativeMpTest_Value(spec, "view=", 0);
		s_mpTest.level = NativeMpTest_Value(spec, "level=", 3);
		s_mpTest.seed = NativeMpTest_Value(spec, "seed=", 1);
		s_autoDriveSeed = s_mpTest.seed;
		s_mpTest.bots = NativeMpTest_Value(spec, "bots=", 0);
		s_mpTest.laps = NativeMpTest_Value(spec, "laps=", 3);
		s_mpTest.finish = NativeMpTest_Value(spec, "finish=", 0);
		s_mpTest.frames = NativeMpTest_Value(spec, "frames=", 3000);
		s_mpTest.shot = NativeMpTest_Value(spec, "shot=", 600);
		s_mpTest.turbo = NativeMpTest_Value(spec, "turbo=", 1);
		s_mpTest.jitter = NativeMpTest_Value(spec, "jitter=", 0);
		s_mpTest.net = NativeMpTest_Value(spec, "net=", 0);
		s_mpTest.row = NativeMpTest_Value(spec, "row=", 0);
		s_mpTest.dirty = NativeMpTest_Value(spec, "dirty=", 0);
		s_mpTest.breakAt = NativeMpTest_Value(spec, "break=", 0);
		s_mpTest.slow = NativeMpTest_Value(spec, "slow=", 0);
		s_mpTest.bye = NativeMpTest_Value(spec, "bye=", 0);
		s_mpTest.pause = NativeMpTest_Value(spec, "pause=", 0);
		s_mpTest.hit = NativeMpTest_Value(spec, "hit=", -1);
		{
			extern int g_dbg_gpuTime;

			g_dbg_gpuTime = NativeMpTest_Value(spec, "gpu=", 0);
		}
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
		{
			extern int g_dbg_trackRender;

			extern int g_dbg_modelRender;
			extern int g_dbg_skyResident;

			g_dbg_trackRender = NativeMpTest_Value(spec, "track=", 1);
			g_dbg_modelRender = NativeMpTest_Value(spec, "models=", 1);
			g_dbg_skyResident = NativeMpTest_Value(spec, "sky=", 1);
		}
#endif
		out = strstr(spec, "out=");
		snprintf(s_mpTest.out, sizeof(s_mpTest.out), "%s", (out != NULL) ? (out + 4) : "mptest");
		s_mpTest.out[strcspn(s_mpTest.out, ",")] = '\0';

		{
			char path[220];

			snprintf(path, sizeof(path), "%s.txt", s_mpTest.out);
			s_mpTest.log = fopen(path, "w");
		}
		g_nativeTurbo = s_mpTest.turbo;
		if (s_mpTest.net)
		{
			continue;
		}
		g_lockstep = NativeMpTest_Value(spec, "step=", 1);
		g_lockstepSeed = (u32)s_mpTest.seed;
		g_ownView = s_mpTest.view;
	}
}

// From race frame `finish` on, one player a second is put at the end of the
// last lap; the pads then answer the "press X" of each player in turn.
internal void NativeMpTest_Finish(struct GameTracker *gGT, struct PlatformInputPadSnapshot *pads)
{
	for (int i = 0; i < s_mpTest.players; i++)
	{
		struct Driver *d = gGT->drivers[i];

		if ((d != NULL) && ((d->actionsFlagSet & ACTION_RACE_FINISHED) == 0) && (s_mpTest.raceFrames >= (s_mpTest.finish + (i * 30))))
		{
			d->actionsFlagSet &= ~ACTION_BEHIND_START_LINE;
			d->lapIndex = (u8)(gGT->numLaps - 1);
			d->distanceToFinish_curr = 100;
		}
	}

	if ((gGT->gameMode1 & END_OF_RACE) == 0)
	{
		return;
	}
	for (int i = 0; i < s_mpTest.players; i++)
	{
		const int start = 115 - (i * 25);
		const int timer = gGT->timerEndOfRaceVS;

		pads[i].buttons[0] = 0xff;
		pads[i].buttons[1] = ((timer <= start) && (timer > (start - 3)) && (timer != 0)) ? (u8)~0x40 : 0xff;
	}
}

internal void NativeMpTest_Screenshot(void)
{
	char path[230];
	u8 *pixels = (u8 *)malloc((size_t)g_windowWidth * (size_t)g_windowHeight * 4u);
	SDL_Surface *surface;

	if (pixels == NULL)
	{
		return;
	}
	glReadPixels(0, 0, g_windowWidth, g_windowHeight, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
	surface = SDL_CreateSurfaceFrom(g_windowWidth, g_windowHeight, SDL_PIXELFORMAT_BGRX32, pixels, g_windowWidth * 4);
	SDL_FlipSurface(surface, SDL_FLIP_VERTICAL);
	snprintf(path, sizeof(path), "%s-%05d.bmp", s_mpTest.out, s_mpTest.raceFrames);
	SDL_SaveBMP(surface, path);
	SDL_DestroySurface(surface);
	free(pixels);
}

// Once per game frame, right before the pads are read. Nonzero = close.
int NativeMpTest_BeginFrame(void)
{
	struct GameTracker *gGT = sdata->gGT;
	struct PlatformInputPadSnapshot pads[PLATFORM_INPUT_PAD_COUNT];

	if (!s_mpTest.on)
	{
		return 0;
	}

	memset(pads, 0, sizeof(pads));
	for (int i = 0; i < PLATFORM_INPUT_PAD_COUNT; i++)
	{
		pads[i].connected = 1;
		pads[i].id = 0x41;
		pads[i].buttons[0] = 0xff;
		pads[i].buttons[1] = 0xff;
		memset(pads[i].analog, 0x80, sizeof(pads[i].analog));
	}

	if (s_mpTest.jitter)
	{
		SDL_Delay((u32)(SDL_GetPerformanceCounter() % 23u));
	}

	if (s_mpTest.net)
	{
		if (s_mpTest.close)
		{
			if (s_mpTest.bye)
			{
				NetPlay_Leave();
			}
			return 1;
		}
		if (NetPlay_InRound())
		{
			static int s_swapAsked;

			if (s_mpTest.dirty && !s_swapAsked && (sdata->Loading.stage != LOAD_IDLE))
			{
				/* as the title's cutscene leaves it */
				s_swapAsked = 1;
				gGT->bool_AdvHub_NeedToSwapLEV = 1;
			}
			return 0;
		}
		if ((gGT->levelID == MAIN_MENU_LEVEL) && (sdata->Loading.stage == LOAD_IDLE))
		{
			if (++s_mpTest.menuFrames == 30 && s_mpTest.dirty)
			{
				gGT->numLaps = 7;
				gGT->arcadeDifficulty = 0x140;
				gGT->battleLifeLimit = 3;
				gGT->battleSetup.enabledWeapons = 1;
				gGT->gameMode1 |= ARCADE_MODE;
				gGT->gameMode2 |= CHEAT_TURBO | CUP_ANY_KIND;
				sdata->gameProgress.unlocks[0] = 0xffffffffu;
				data.characterIDs[0] = 6;
				data.characterIDs[1] = 5;
				rand();
			}
			if (s_mpTest.menuFrames > 60)
			{
				NetPlay_AutoTest();
			}
		}
		else if ((sdata->frameCounter & 15) == 0)
		{
			pads[0].buttons[0] = (u8)~0x08;
		}
		Platform_InputInstallPadSnapshots(pads, PLATFORM_INPUT_PAD_COUNT);
		return 0;
	}

	if (s_mpTest.state == 0)
	{
		// Boot: START skips the logos and the intro until the menu is up.
		if ((gGT->levelID == MAIN_MENU_LEVEL) && (sdata->Loading.stage == LOAD_IDLE) && (++s_mpTest.menuFrames > 60))
		{
			static const u8 racers[4] = {0, 1, 2, 3};

			for (int i = 0; i < 4; i++)
			{
				data.characterIDs[i] = racers[i];
			}
			gGT->numPlyrNextGame = (u8)s_mpTest.players;
			gGT->numLaps = (u8)s_mpTest.laps;
			gGT->gameMode1 &= ~(BATTLE_MODE | ADVENTURE_MODE | TIME_TRIAL | RELIC_RACE | ARCADE_MODE);
			if (s_mpTest.bots == 1)
			{
				gGT->gameMode1 |= ARCADE_MODE;
			}
			if (s_mpTest.bots == 2)
			{
				gGT->gameMode1 |= BATTLE_MODE;
			}
			gGT->boolDemoMode = 0;
			MainRaceTrack_RequestLoad((s16)s_mpTest.level);
			s_mpTest.state = 1;
		}
		else if ((sdata->frameCounter & 15) == 0)
		{
			pads[0].buttons[0] = (u8)~0x08;
		}
	}
	else if ((s_mpTest.state == 1) && (gGT->levelID == s_mpTest.level) && (sdata->Loading.stage == LOAD_IDLE) && (sdata->mainGameState == 3))
	{
		s_mpTest.state = 2;
		if (!g_lockstep)
		{
			sdata->ptrActiveMenu = NULL; // the main menu's, that this race did not go through: it keeps the game at 30
		}
	}

	if (s_mpTest.state == 2)
	{
		if ((s_mpTest.log != NULL) && ((s_mpTest.raceFrames % 30) == 0))
		{
			u32 sums[LOCKSTEP_HASH_PARTS];

			Lockstep_Hash(gGT, sums);
			fprintf(s_mpTest.log, "%d", s_mpTest.raceFrames);
			for (int i = 0; i < LOCKSTEP_HASH_PARTS; i++)
			{
				fprintf(s_mpTest.log, " %08x", (unsigned)sums[i]);
			}
			for (int i = 0; i < s_mpTest.players; i++)
			{
				const struct Driver *d = gGT->drivers[i];

				fprintf(s_mpTest.log, " | %d,%d,%d lap%d fruit%d item%d rank%d", d->posCurr.x, d->posCurr.y, d->posCurr.z, d->lapIndex, d->numWumpas,
				        d->heldItemID, d->driverRank);
			}
			fprintf(s_mpTest.log, "\n");
#ifndef __3DS__
			int soundMs, mixMs, worstUs, late;

			NativeAudio_TakeMixStats(&soundMs, &mixMs, &worstUs, &late);
			Platform_Log("[AUDIO] frame=%d sound=%dms mix=%dms worst=%dus late=%d\n", s_mpTest.raceFrames, soundMs, mixMs, worstUs, late);
#endif
#ifndef __vita__ /* a write to the card can stop the game for a tenth of a second */
			fflush(s_mpTest.log);
#endif
		}
		if ((s_mpTest.hit >= 0) && ((s_mpTest.raceFrames % 300) == 299))
		{
			extern int g_dbg_hitItem;

			g_dbg_hitItem = s_mpTest.hit;
		}
		if ((s_mpTest.shot > 0) && (s_mpTest.raceFrames > 0) && ((s_mpTest.raceFrames % s_mpTest.shot) == 0))
		{
			NativeMpTest_Screenshot();
		}
		for (int i = 0; i < s_mpTest.players; i++)
		{
			NativeMpTest_Drive(gGT, i, (unsigned)s_mpTest.raceFrames, &pads[i]);
		}
		if ((s_mpTest.finish > 0) && (s_mpTest.raceFrames >= s_mpTest.finish))
		{
			NativeMpTest_Finish(gGT, pads);
		}
		if ((s_mpTest.pause > 0) && (s_mpTest.raceFrames >= s_mpTest.pause) && (s_mpTest.raceFrames <= (s_mpTest.pause + 62)))
		{
			const int since = s_mpTest.raceFrames - s_mpTest.pause;

			if (since == 0)
			{
				sdata->ptrActiveMenu = NULL; // the main menu's, that this race did not go through
			}
			pads[0].buttons[0] = ((since < 2) || (since >= 60)) ? (u8)~0x08 : 0xff;
			pads[0].buttons[1] = 0xff;
		}
		if (s_mpTest.raceFrames++ >= s_mpTest.frames)
		{
			return 1;
		}
	}

	Platform_InputInstallPadSnapshots(pads, PLATFORM_INPUT_PAD_COUNT);
	return 0;
}

// One player's pad, from what this process sees: the menus by pressing X, the
// race with the usual driver.
void NativeMpTest_NetPad(unsigned frame, int player, struct PlatformInputPadSnapshot *pad)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!s_mpTest.net)
	{
		return;
	}
	memset(pad, 0, sizeof(*pad));
	pad->connected = 1;
	pad->id = 0x41;
	pad->buttons[0] = 0xff;
	pad->buttons[1] = 0xff;
	memset(pad->analog, 0x80, sizeof(pad->analog));

	if ((gGT->levelID == MAIN_MENU_LEVEL) || ((gGT->gameMode1 & END_OF_RACE) != 0))
	{
		if ((gGT->levelID == MAIN_MENU_LEVEL) && (frame < 500u))
		{
			if ((player == 0) && (frame >= 400u) && (frame < (400u + ((unsigned)s_mpTest.row * 20u))) && ((frame % 20u) < 2u))
			{
				pad->buttons[0] = (u8)~0x40; // down
			}
		}
		else if (((frame + ((unsigned)player * 17u)) % 50u) < 2u)
		{
			pad->buttons[1] = (u8)~0x40; // cross
		}
	}
	else if (sdata->Loading.stage == LOAD_IDLE)
	{
		s_mpTest.raceFrames = sdata->frameCounter;
		NativeMpTest_Drive(gGT, player, (unsigned)s_mpTest.raceFrames, pad);
	}
}

int NativeMpTest_NetSlow(unsigned frame, int slow)
{
	if (!s_mpTest.net || (s_mpTest.slow <= 0))
	{
		return slow;
	}
	return (frame >= (unsigned)s_mpTest.slow) && (frame < ((unsigned)s_mpTest.slow + 64u));
}

// After the pads of a network frame are known, on every process alike.
void NativeMpTest_NetFrame(unsigned frame)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!s_mpTest.net)
	{
		return;
	}
	if ((gGT->levelID != MAIN_MENU_LEVEL) && (sdata->Loading.stage == LOAD_IDLE) && (s_mpTest.finish > 0) && (sdata->frameCounter >= s_mpTest.finish) &&
	    ((gGT->gameMode1 & (END_OF_RACE | BATTLE_MODE)) == 0))
	{
		s_mpTest.players = gGT->numPlyrCurrGame;
		for (int i = 0; i < s_mpTest.players; i++)
		{
			struct Driver *d = gGT->drivers[i];

			if ((d != NULL) && ((d->actionsFlagSet & ACTION_RACE_FINISHED) == 0) && (sdata->frameCounter >= (s_mpTest.finish + (i * 30))))
			{
				d->actionsFlagSet &= ~ACTION_BEHIND_START_LINE;
				d->lapIndex = (u8)(gGT->numLaps - 1);
				d->distanceToFinish_curr = 100;
			}
		}
	}
	if ((s_mpTest.breakAt > 0) && (frame == (unsigned)s_mpTest.breakAt) && (gGT->drivers[0] != NULL))
	{
		gGT->drivers[0]->posCurr.x += 0x100;
		s_mpTest.breakAt = 0;
	}
	if ((s_mpTest.log != NULL) && ((frame % 30u) == 0))
	{
		u32 sums[LOCKSTEP_HASH_PARTS];

		Lockstep_Hash(gGT, sums);
		fprintf(s_mpTest.log, "%u lev%d %x pl%d laps%d", frame, gGT->levelID, (unsigned)(gGT->gameMode1 & ~GAME_MODE_VIBRATION_MASK), gGT->numPlyrCurrGame,
		        gGT->numLaps);
		for (int i = 0; i < LOCKSTEP_HASH_PARTS; i++)
		{
			fprintf(s_mpTest.log, " %08x", (unsigned)sums[i]);
		}
		fprintf(s_mpTest.log, "\n");
		fflush(s_mpTest.log);
	}
	if ((s_mpTest.shot > 0) && (frame > 0) && ((frame % (unsigned)s_mpTest.shot) == 0))
	{
		s_mpTest.raceFrames = (int)frame;
		NativeMpTest_Screenshot();
	}
	if (frame >= (unsigned)s_mpTest.frames)
	{
		s_mpTest.close = 1;
	}
}

#else

void NativeMpTest_ConfigureFromArgs(int argc, char **argv)
{
	(void)argc;
	(void)argv;
}

int NativeMpTest_BeginFrame(void)
{
	return 0;
}

#endif
