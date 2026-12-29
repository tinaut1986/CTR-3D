#include <common.h>

// One player per console. See include/ctr_own_view.h. Not retail code.

int g_ownView = -1;
int g_ownViewHudHidden = 0;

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
		return g_ownView;
	}

	// A 2D instance: only slot 0 has a push buffer.
	for (int i = 0; i < gGT->numPlyrCurrGame; i++)
	{
		struct Driver *d = gGT->drivers[i];

		if ((i != g_ownView) && (d != NULL) && ((d->instBigNum == inst) || (d->instFruitDisp == inst)))
		{
			return -1;
		}
	}

	return 0;
}
