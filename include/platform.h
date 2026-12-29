#ifndef PLATFORM_H
#define PLATFORM_H

struct PlatformMempackArena
{
	void *base;
	void *start;
	void *endOfMemory;
	int size;
	int backingSize;
};

void Platform_Init(const char *title, int width, int height);
void Platform_Shutdown(void);
#if defined(CTR_INTERNAL)
void Platform_SaveScreenshot(const char *path); /* a BMP; nothing on the 3DS */
#endif
void Platform_InitScratchpad(void);
const struct PlatformMempackArena *Platform_InitMempackArena(void);
const struct PlatformMempackArena *Platform_GetMempackArena(void);
void Platform_BeginFrame(void);
int Platform_BeginScene(void);
void Platform_EndScene(void);
void Platform_EndFrame(void);
void Platform_PresentVRAMDisplay(void);
void Platform_PinVRAMDisplayFrames(int frameCount);
void Platform_PinVRAMDisplayRect(int x, int y, int w, int h, int frameCount);
int Platform_GetVBlankCount(void);
/* Emulated vblanks the next flip waits for: 2 (30 fps, retail) or 3 (20 fps,
 * the 3DS frame cap: n3ds_backend.h's frame-pace block). Called once per
 * submit; also measures the frame just finished for the cap's AUTO mode. */
int Platform_FlipVBlanks(void);
/* Emulated vblanks between the last two flips (1 = the last frame was shown
 * at 60 fps). The 60 fps game logic (game/MAIN/MainFps60.c) keys off it. */
int Platform_LastFrameVBlanks(void);
/* The frame being submitted skips its DrawOTag (3DS FRAME SKIP AUTO / 30 when
 * the console falls behind its deadline); the screen keeps the last picture.
 * Valid after Platform_FlipVBlanks, which decides it. 0 off-3DS. */
int Platform_SkipDraw(void);
void Platform_WaitUntilVBlank(int targetVBlank);
void Platform_PollHostEvents(void);
int Platform_PollInput(void);

#if defined(CTR_NATIVE)
int NikoGetEnterKey(void);
#endif

#endif
