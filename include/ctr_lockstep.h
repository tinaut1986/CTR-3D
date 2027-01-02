#pragma once

// Several consoles running the same game from the same pads: game/MAIN/MainLockstep.c.

#include <macros.h>

#define LOCKSTEP_HASH_PARTS 5

struct GameTracker;

extern int g_lockstep;
extern u32 g_lockstepSeed;
extern int g_lockstep60; /* the round's pace: 60 Hz logic wherever the context allows it */

void Lockstep_RaceStart(struct GameTracker *gGT);
int Lockstep_ElapsedMS(int measured);
void Lockstep_Hash(struct GameTracker *gGT, u32 out[LOCKSTEP_HASH_PARTS]);
