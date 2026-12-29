#pragma once

/*
 * One player per console: a 2P-4P game that draws ONE player's view, full
 * screen, instead of retail's split screen.
 *
 * Every console runs the whole game for every player (same logic, same pads);
 * the only thing that differs between consoles is which view it draws. So:
 *
 *  - gGT->numPlyrCurrGame stays the number of human players. It keeps deciding
 *    the RULES (item sets, bots, ranks, pools...).
 *  - OwnView_Num() is the number of views ON SCREEN. It decides the LAYOUT:
 *    viewport size, camera zoom, HUD positions. It is the same on every
 *    console, because cameras are part of the shared state.
 *  - OwnView_First()/OwnView_End() bound the loops that only DRAW. They differ
 *    between consoles, so nothing under them may touch shared state (RNG,
 *    animation frames, timers).
 *
 * MainFrame_ResetDB leaves the ordering tables of the other players' push
 * buffers out of the chain that is drawn, so a loop that still covers every
 * player costs time but shows nothing.
 *
 * g_ownView < 0 (the default) is retail's split screen, bit for bit.
 */

// The player this console draws (0-3), or -1 for retail's split screen.
extern int g_ownView;

// The end-of-race screen shows the winner on every console: ask for another
// player's view from the next frame on, or -1 for this console's own.
void OwnView_Show(int playerIndex);
void OwnView_BeginFrame(void);
extern int g_ownViewDrawn;

struct GameTracker;
struct Instance;

int OwnView_ActiveFor(int numPlyr);
int OwnView_Active(void);
int OwnView_Num(void);

// Index of the drawn player; 0 when the split screen is on.
int OwnView_Index(void);

static inline int OwnView_First(int numPlyr)
{
	return OwnView_ActiveFor(numPlyr) ? g_ownViewDrawn : 0;
}

static inline int OwnView_End(int numPlyr)
{
	return OwnView_ActiveFor(numPlyr) ? (g_ownViewDrawn + 1) : numPlyr;
}

// The HUD code of a player this console does not draw still has to run: it
// counts the fruit, the score and their timers. Between these two calls its
// primitives go to an ordering table that is never drawn.
void OwnView_HudBegin(int playerIndex);
void OwnView_HudEnd(void);
extern int g_ownViewHudHidden;

// The queue index of an instance (2D ones only exist in slot 0), or -1 when it
// belongs to the HUD of a player this console does not draw.
int OwnView_InstanceIndex(struct Instance *inst);
