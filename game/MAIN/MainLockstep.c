#include <common.h>

/*
 * Lockstep: several consoles run the same game from the same pads. Not retail
 * code; see include/ctr_own_view.h.
 *
 * With g_lockstep on, a race must be a pure function of (settings, seed, pads):
 *  - Lockstep_RaceStart puts every random generator and frame counter the game
 *    logic reads at a known value, before the level's first init code runs.
 *  - the frame time is fixed (Lockstep_ElapsedMS) instead of measured.
 *  - the 60 fps logic follows the round's pace (g_lockstep60, the same on every
 *    console in the same frame) and not the console's own speed. A console that
 *    cannot draw that often skips pictures (n3ds_framepace.c).
 * Lockstep_Hash sums the state that must match between consoles.
 */

int g_lockstep = 0;
u32 g_lockstepSeed = 1;
int g_lockstep60 = 0;

void Lockstep_RaceStart(struct GameTracker *gGT)
{
	NetPlay_RaceStart();
	if (!g_lockstep)
	{
		return;
	}

	srand(g_lockstepSeed);
	sdata->randomNumber = (int)(g_lockstepSeed & 0xffff);
	sdata->advRng.state0 = 0x30215400 ^ g_lockstepSeed;
	sdata->advRng.state1 = 0x493583fe;
	sdata->frameCounter = 0;
	gGT->timer = 0;
	Fps60_Reset();
	// Left where the frames spent loading took them.
	gGT->trafficLightsTimer = -960;
	gGT->elapsedEventTime = 0;
}

int Lockstep_ElapsedMS(int measured)
{
	return !g_lockstep ? measured : (g_fps60 ? 0x10 : 0x20);
}

static u32 Lockstep_Mix(u32 hash, const void *data, u32 size)
{
	const u8 *bytes = (const u8 *)data;

	for (u32 i = 0; i < size; i++)
	{
		hash = (hash ^ bytes[i]) * 16777619u;
	}
	return hash;
}

#define LOCKSTEP_MIX(hash, field) hash = Lockstep_Mix(hash, &(field), sizeof(field))

// One sum per part, so a mismatch says where to look: 0 random generators and
// clocks, 1 drivers, 2 instances, 3 pools, 4 cameras.
void Lockstep_Hash(struct GameTracker *gGT, u32 out[LOCKSTEP_HASH_PARTS])
{
	u32 h = 2166136261u;
	u32 seed = PSX_BIOS_GetRandSeed();
	const u32 gameMode1 = gGT->gameMode1 & ~GAME_MODE_VIBRATION_MASK; // each console's own option
	const u32 gameMode2 = gGT->gameMode2 & ~LNG_CHANGE;
	int count;

	LOCKSTEP_MIX(h, seed);
	LOCKSTEP_MIX(h, sdata->randomNumber);
	LOCKSTEP_MIX(h, sdata->advRng);
	LOCKSTEP_MIX(h, gGT->deadcoed_struct);
	LOCKSTEP_MIX(h, gGT->timer);
	LOCKSTEP_MIX(h, gGT->elapsedEventTime);
	LOCKSTEP_MIX(h, gGT->trafficLightsTimer);
	h = Lockstep_Mix(h, &gameMode1, sizeof(gameMode1));
	h = Lockstep_Mix(h, &gameMode2, sizeof(gameMode2));
	out[0] = h;

	h = 2166136261u;
	for (int i = 0; i < 8; i++)
	{
		struct Driver *d = gGT->drivers[i];

		if (d == NULL)
		{
			continue;
		}
		LOCKSTEP_MIX(h, d->posCurr);
		LOCKSTEP_MIX(h, d->rotCurr);
		LOCKSTEP_MIX(h, d->velocity);
		LOCKSTEP_MIX(h, d->speedApprox);
		LOCKSTEP_MIX(h, d->numWumpas);
		LOCKSTEP_MIX(h, d->heldItemID);
		LOCKSTEP_MIX(h, d->kartState);
		LOCKSTEP_MIX(h, d->lapIndex);
		LOCKSTEP_MIX(h, d->driverRank);
		LOCKSTEP_MIX(h, d->actionsFlagSet);
		LOCKSTEP_MIX(h, d->reserves);
	}
	out[1] = h;

	h = 2166136261u;
	for (struct Item *item = gGT->JitPools.instance.taken.first; item != NULL; item = item->next)
	{
		struct Instance *inst = (struct Instance *)item;

		h = Lockstep_Mix(h, &inst->matrix, sizeof(inst->matrix));
		LOCKSTEP_MIX(h, inst->flags);
		LOCKSTEP_MIX(h, inst->animFrame);
	}
	out[2] = h;

	h = 2166136261u;
	count = gGT->JitPools.thread.taken.count;
	LOCKSTEP_MIX(h, count);
	count = gGT->JitPools.instance.taken.count;
	LOCKSTEP_MIX(h, count);
	count = gGT->JitPools.particle.taken.count;
	LOCKSTEP_MIX(h, count);
	count = gGT->JitPools.oscillator.taken.count;
	LOCKSTEP_MIX(h, count);
	out[3] = h;

	h = 2166136261u;
	for (int i = 0; i < gGT->numPlyrCurrGame; i++)
	{
		LOCKSTEP_MIX(h, gGT->pushBuffer[i].pos);
		LOCKSTEP_MIX(h, gGT->pushBuffer[i].rot);
	}
	out[4] = h;
}
