#ifndef NATIVE_RENDERER_H
#define NATIVE_RENDERER_H

#include <platform/native_renderer_types.h>

// VRAM a second time, read as the colours that it holds: a palette's entry is its colour, with no table to look it up in.
// Desktop: only to check the Vita's shaders (-DNATIVE_VRAM_COLOURS=1).
#ifndef NATIVE_VRAM_COLOURS
#ifdef __vita__
#define NATIVE_VRAM_COLOURS 1
#else
#define NATIVE_VRAM_COLOURS 0
#endif
#endif

// The resident track's textures as colours already (native_gl_track.c): a pixel is one read.
#define NATIVE_TRACK_ATLAS   NATIVE_VRAM_COLOURS
#define NATIVE_TRACK_ATLAS_W 1024
#define NATIVE_TRACK_ATLAS_H 2048
TextureID NativeRenderer_GetTrackAtlas(void); // 0 = no memory for it
void NativeRenderer_WriteTrackAtlas(int x, int y, int w, int h, const u16 *texels);
#define NATIVE_SHADERS_PACKETS 0
#define NATIVE_SHADERS_TRACK   1
#define NATIVE_SHADERS_ATLAS   2 // the track's, from its atlas: TF_16_BIT only

int NativeRenderer_InitialiseRender(char *windowName, int width, int height, int fullscreen);
int NativeRenderer_InitialisePSX(void);
void NativeRenderer_Shutdown(void);
void NativeRenderer_ResetDevice(void);
void NativeRenderer_BeginScene(void);
void NativeRenderer_EndScene(void);
void NativeRenderer_UpdateSwapIntervalState(int swapInterval);
void NativeRenderer_SwapWindow(void);
void NativeRenderer_StoreFrameBuffer(int x, int y, int w, int h);
// The picture so far, to be read by 16-bit faces that are drawn on the page they read.
TextureID NativeRenderer_FeedbackTexture(int x, int y, int w, int h);
void NativeRenderer_StoreFinishedFrame(int x, int y, int w, int h);
// This part of VRAM is about to be read or written: finished frames that it lacks go into it now.
void NativeRenderer_NeedFrameCopies(int x, int y, int w, int h);
void NativeRenderer_NeedFrameCopiesMasked(int x, int y, int w, int h, int masked);
int NativeRenderer_WaitingFrameCopies(int x, int y, int w, int h);
#if NATIVE_VRAM_COLOURS
TextureID NativeRenderer_FinishedFrameTexture(int x, int y, int w, int h);
#endif

// Kinds of texels in a rectangle of a texture page.
#define NATIVE_TEXELS_CLEAR 1 // left out
#define NATIVE_TEXELS_STP   2 // what a see-through face blends
#define NATIVE_TEXELS_PLAIN 4
int NativeRenderer_TexelKinds(int tpage, int clut, int u0, int v0, int u1, int v1);
u32 NativeRenderer_VRAMVersion(void); // another one after each change
u32 NativeRenderer_TextureVersion(int tpage, int clut, int u0, int v0, int u1, int v1); // VRAMVersion of its last change
int NativeRenderer_TexelKindsNow(int tpage, int clut, int u0, int v0, int u1, int v1);

// `discard` alone is two thirds of a frame on the Vita's GPU: only the first kind has it.
#define NATIVE_SHADER_ANY   0
#define NATIVE_SHADER_SOLID 1 // no texel of the picture is left out
#define NATIVE_SHADER_BLEND 2 // what is left out blends as nothing; its depth is written, if any is
void NativeRenderer_SetShaderKind(int kind);
void NativeRenderer_PresentVRAMDisplay(void);
void NativeRenderer_PresentVRAMRect(int x, int y, int w, int h);
void NativeRenderer_SaveVRAM(const char *outputFileName, int x, int y, int width, int height, int readFromFramebuffer);
void NativeRenderer_Clear(int x, int y, int w, int h, u8 r, u8 g, u8 b);
void NativeRenderer_ClearVRAM(int x, int y, int w, int h, u8 r, u8 g, u8 b);
void NativeRenderer_CopyVRAM(u16 *src, int x, int y, int w, int h, int dstX, int dstY);
void NativeRenderer_ReadVRAM(u16 *dst, int x, int y, int dstW, int dstH);
void NativeRenderer_UpdateVRAM(void);
void NativeRenderer_ReadFramebufferDataToVRAM(void);
void NativeRenderer_DiscardFramebufferReadback(void);
int NativeRenderer_GetVRAMStateSize(void);
int NativeRenderer_CaptureVRAMState(void *dst, int dstSize);
int NativeRenderer_RestoreVRAMState(const void *src, int srcSize);
TextureID NativeRenderer_GetVRAMTexture(void);
TextureID NativeRenderer_GetWhiteTexture(void);
void NativeRenderer_SetBlendMode(BlendMode blendMode);
void NativeRenderer_SetStencilMode(int drawPrim);
void NativeRenderer_SetOffscreenState(const RECT16 *offscreenRect, const DISPENV *displayEnv, int enable);
void NativeRenderer_SetupClipMode(const RECT16 *clipRect, const DISPENV *displayEnv, int enable);
void NativeRenderer_SetTexture(TextureID texture, TexFormat texFormat);
void NativeRenderer_SetOverrideTextureSize(int width, int height);
void NativeRenderer_SetPSXTextureSemiTransPass(int pass);
void NativeRenderer_SetPSXTextureOutputSTP(int enabled);
void NativeRenderer_SetPSXDrawMaskSet(int maskSet);
void NativeRenderer_UpdateVertexBuffer(const GrVertex *vertices, int count);
void NativeRenderer_DrawTriangles(int startVertex, int triangles);
void NativeRenderer_PushDebugLabel(const char *label);
void NativeRenderer_PopDebugLabel(void);

/*
 * Clock-item feedback blur (game/Display.c DISPLAY_Blur_Main). On the 3DS its
 * POLY_FT4 tiles carry this pair in pad1/pad2, halfwords the PS1 GPU ignores,
 * and the OT walk hands them to NativeRenderer_FeedbackBlurTile instead of
 * resolving their framebuffer texture on the CPU: the 3DS renderer copies the
 * previous frame on the GPU and draws the tiles from that copy.
 */
#define NATIVE_FBBLUR_MARK1 0xB10Cu
#define NATIVE_FBBLUR_MARK2 0xC10Cu
/* One tile: destination rect in display-relative PSX coordinates (as the
 * walk's own vertices), source rect in absolute PSX VRAM coordinates. */
void NativeRenderer_FeedbackBlurTile(float dstX0, float dstY0, float dstX1, float dstY1, int srcX0, int srcY0, int srcX1, int srcY1);

/*
 * Pause screenshot tiles (game/ElimBG.c ElimBG_HandleState), same pad1/pad2
 * idiom. The screenshot is the whole presented frame drawn back as 512-wide
 * tiles in the UI OT, so in REAL widescreen it would take the UI X ramp a
 * second time; the walk pre-inverts the ramp for these tiles
 * (NativeWide_UiShiftInverseX) so the picture lands 1:1 on the panel.
 */
#define NATIVE_PAUSEBG_MARK1 0xE1B0u
#define NATIVE_PAUSEBG_MARK2 0x6B60u

/*
 * Font glyphs (game/DecalFont.c), same idiom on a POLY_GT4's pad2/pad3: the
 * quad is one character of the game's own font. The 3DS renderer may draw it
 * from a copy of the glyph resampled to its exact on-screen size and sampled
 * 1:1 (OPTIONS > CRISP TEXT, native_renderer_3ds.c N3DS_Glyph*), instead of
 * point-sampling the PSX texels at the 0.625 px/unit the top screen gives
 * them. DecalHUD_DrawPolyGT4 clears both fields, so only DecalFont sets them.
 */
#define NATIVE_FONTGLYPH_MARK1 0xF0A7u
#define NATIVE_FONTGLYPH_MARK2 0x6C1Fu
/* What the OT walk (native_gpu.c, POLY_GT4) writes into GrVertex._p0/_p1 of a
 * marked glyph's vertices, 3DS builds only. */
#define NATIVE_GLYPH_VERTEX_TAG0 ((s8)0x5A)
#define NATIVE_GLYPH_VERTEX_TAG1 ((s8)0x3C)

#endif
