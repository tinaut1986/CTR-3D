#include <common.h>

// One player per console. See include/ctr_own_view.h. Not retail code.

int g_ownView = -1;
int g_ownViewDrawn = 0;
int g_ownViewHudHidden = 0;

static int s_ownViewShow = -1;
static uint32_t s_ownViewHiddenOT[8];
static uint32_t *s_ownViewSavedUI;
static uint32_t *s_ownViewSavedMemUI;

int OwnView_ActiveFor(int numPlyr)
{
	return (g_ownView >= 0) && (numPlyr > 1) && (g_ownView < numPlyr) && ((sdata->gGT->gameMode1 & MAIN_MENU) == 0);
}

int OwnView_Active(void)
{
	return OwnView_ActiveFor(sdata->gGT->numPlyrCurrGame);
}

int OwnView_Num(void)
{
	return OwnView_Active() ? 1 : sdata->gGT->numPlyrCurrGame;
}

int OwnView_Index(void)
{
	return OwnView_First(sdata->gGT->numPlyrCurrGame);
}

void OwnView_Show(int playerIndex)
{
	s_ownViewShow = playerIndex;
}

// Before the frame's ordering tables are handed out: the drawn view cannot
// change halfway through a frame.
void OwnView_BeginFrame(void)
{
	int numPlyr = sdata->gGT->numPlyrCurrGame;

	g_ownViewDrawn = ((s_ownViewShow >= 0) && (s_ownViewShow < numPlyr)) ? s_ownViewShow : g_ownView;
	if (g_ownViewDrawn < 0)
	{
		g_ownViewDrawn = 0;
	}
}

void OwnView_HudBegin(int playerIndex)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!OwnView_Active() || (playerIndex == g_ownView))
	{
		return;
	}

	g_ownViewHudHidden = 1;
	s_ownViewSavedUI = gGT->pushBuffer_UI.ptrOT;
	s_ownViewSavedMemUI = gGT->backBuffer->otMem.uiOT;
	gGT->pushBuffer_UI.ptrOT = &s_ownViewHiddenOT[0];
	gGT->backBuffer->otMem.uiOT = &s_ownViewHiddenOT[0];
}

void OwnView_HudEnd(void)
{
	struct GameTracker *gGT = sdata->gGT;

	if (!g_ownViewHudHidden)
	{
		return;
	}

	g_ownViewHudHidden = 0;
	gGT->pushBuffer_UI.ptrOT = s_ownViewSavedUI;
	gGT->backBuffer->otMem.uiOT = s_ownViewSavedMemUI;
}

int OwnView_InstanceIndex(struct Instance *inst)
{
	struct GameTracker *gGT = sdata->gGT;
	struct InstDrawPerPlayer *idpp = INST_GETIDPP(inst);

	if (idpp[0].pushBuffer != &gGT->pushBuffer_UI)
	{
		return g_ownViewDrawn;
	}

	// A 2D instance: only slot 0 has a push buffer.
	for (int i = 0; i < gGT->numPlyrCurrGame; i++)
	{
		struct Driver *d = gGT->drivers[i];

		if (d == NULL)
		{
			continue;
		}

		// the fruit counter goes away at the finish line, and its model with it
		if ((d->instFruitDisp == inst) && ((d->actionsFlagSet & ACTION_RACE_FINISHED) != 0))
		{
			return -1;
		}

		if ((i != g_ownView) && ((d->instBigNum == inst) || (d->instFruitDisp == inst)))
		{
			return -1;
		}
	}

	return 0;
}
