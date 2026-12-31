/*
 * Derived from REDRIVER2/PsyCross MIT source:
 * externals/PsyCross/src/render/PsyX_render.cpp
 * See THIRD_PARTY_NOTICES.md for copyright and license details.
 */

#include <macros.h>
#include "platform/native_renderer_types.h"
#include <SDL3/SDL.h>

#include "platform/native_gpu.h"
#include "platform/native_glad.h"
#include "platform/native_log.h"
#include "platform/native_perf.h"
#include "platform/native_renderer.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include "platform/native_win32.h"

__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

#endif // def WIN32

#ifdef __vita__
#define FRAG_OUT "gl_FragColor"

// Set when the shaders could not be compiled (no libshacccg.suprx): the game
// runs without a picture instead of crashing in the first draw, which also
// lets an emulator without that file check the game's logic.
global_variable int s_noShaders;

#define glDrawArrays(...)      do { if (!s_noShaders) glDrawArrays(__VA_ARGS__); } while (0)
#define glClear(...)           do { if (!s_noShaders) glClear(__VA_ARGS__); } while (0)
#define glBlitFramebuffer(...) do { if (!s_noShaders) glBlitFramebuffer(__VA_ARGS__); } while (0)
#define glUseProgram(...)      do { if (!s_noShaders) glUseProgram(__VA_ARGS__); } while (0)
// Nor uploads: vitaGL only recycles their memory in the swap.
#define glBufferData(...)      do { if (!s_noShaders) glBufferData(__VA_ARGS__); } while (0)
#define glTexSubImage2D(...)   do { if (!s_noShaders) glTexSubImage2D(__VA_ARGS__); } while (0)
#else
#define FRAG_OUT "fragColor"
#endif

#define VRAM_FORMAT          GL_RG
#ifdef __vita__
#define VRAM_INTERNAL_FORMAT GL_RG
#else
#define VRAM_INTERNAL_FORMAT GL_RG32F
#endif

extern SDL_Window *g_window;

#define NATIVE_RENDERER_LOG(fmt, ...)   Platform_Log("[CTR Renderer] " fmt, ##__VA_ARGS__)
#define NATIVE_RENDERER_ERROR(fmt, ...) Platform_LogError("[CTR Renderer] [%s] - " fmt, __func__, ##__VA_ARGS__)

#define MAX_NUM_VERTEX_BUFFERS          (2)
#define PSX_SCREEN_ASPECT               (240.0f / 320.0f) // PSX screen is mapped always to this aspect

global_variable BlendMode s_previousBlendMode = BM_NONE;
global_variable int s_previousDepthMode = 0;
global_variable int s_previousStencilMode = 0;
global_variable int s_previousScissorState = 0;
global_variable int s_previousOffscreenState = 0;
global_variable RECT16 s_previousOffscreen = {0, 0, 0, 0};

global_variable ShaderID s_previousShader = (ShaderID)-1;

#ifdef __vita__
#define VRAM_TEXTURE_COUNT (4) // the GPU can be two frames behind
#else
#define VRAM_TEXTURE_COUNT (2)
#endif
global_variable TextureID s_vramTexturesDouble[VRAM_TEXTURE_COUNT];
global_variable TextureID s_vramTexture;

#if NATIVE_VRAM_COLOURS
global_variable TextureID s_vramColours[VRAM_TEXTURE_COUNT];
global_variable TextureID s_trackAtlas;
#endif
global_variable TextureID s_rgLutTexture = (TextureID)-1;
global_variable int s_vramTextureIndex = 0;

/* The screen as the PS1 has it in VRAM: the game swaps between two places, and the pause reads the older one. */
#define FRAME_COPY_COUNT  (2)
#define FRAME_COPY_CLEARS (4)
struct FrameCopy
{
	TextureID texture;
	GLuint framebuffer;
	RECT16 rect;
	int lazy; /* the VRAM does not have it yet */
	int inPicture; /* s_feedbackTexture has it */
	/* Cleared since, for when the VRAM gets it: the game clears its next picture's floor in here every frame. */
	int clearCount;
	struct
	{
		RECT16 rect;
		u16 color;
	} clears[FRAME_COPY_CLEARS];
};
global_variable struct FrameCopy s_frameCopies[FRAME_COPY_COUNT];
global_variable int s_lastFrameCopy;
global_variable TextureID s_offscreenRenderTexture = (TextureID)-1;
#if NATIVE_VRAM_COLOURS
/* The picture so far at its place in a VRAM of its own, for what is drawn with it (torches, heat). */
global_variable TextureID s_feedbackTexture;
global_variable GLuint s_feedbackFramebuffer;
#endif

global_variable TextureID s_whiteTexture = (TextureID)-1;
global_variable TextureID s_lastBoundTexture = (TextureID)-1;

TextureID NativeRenderer_GetVRAMTexture(void)
{
	return s_vramTexture;
}

TextureID NativeRenderer_GetWhiteTexture(void)
{
	return s_whiteTexture;
}

int g_windowWidth = 0;
int g_windowHeight = 0;

global_variable int s_presentAspectW = 4;
global_variable int s_presentAspectH = 3;
global_variable SDL_Rect s_presentViewport = {0, 0, 0, 0};

int g_dbg_wireframeMode = 0;
int g_dbg_texturelessMode = 0;

int g_cfg_bilinearFiltering = 0;

global_variable int s_vramNeedsUpdate = 1;

/*
 * What each of the VRAM's textures lacks, in cells of 64x16 pixels: a bit per column, a word per row of cells. The game
 * changes a few palettes and small pictures a frame; sending the whole megabyte each time cost the Vita 3 ms.
 */
#define VRAM_CELL_W    (64)
#define VRAM_CELL_H    (16)
#define VRAM_CELL_ROWS (VRAM_HEIGHT / VRAM_CELL_H)
global_variable u16 s_vramDirty[VRAM_TEXTURE_COUNT][VRAM_CELL_ROWS];
global_variable u32 s_vramTextureUsed[VRAM_TEXTURE_COUNT]; // last swap it could be drawn with
global_variable u32 s_swapCount;
global_variable u32 s_vramVersion = 1;                                           // one more with every change
global_variable u32 s_vramCellVersion[VRAM_CELL_ROWS][VRAM_WIDTH / VRAM_CELL_W]; // that of a cell's last one

internal void NativeRenderer_MarkVRAM(int x, int y, int w, int h)
{
	const int right = MIN(x + w, VRAM_WIDTH);
	const int bottom = MIN(y + h, VRAM_HEIGHT);
	u32 columns;

	x = MAX(x, 0);
	y = MAX(y, 0);
	if ((x >= right) || (y >= bottom))
	{
		return;
	}
	columns = (2u << ((right - 1) / VRAM_CELL_W)) - (1u << (x / VRAM_CELL_W));
	s_vramVersion++;
	for (int row = y / VRAM_CELL_H; row <= ((bottom - 1) / VRAM_CELL_H); row++)
	{
		for (int column = x / VRAM_CELL_W; column <= ((right - 1) / VRAM_CELL_W); column++)
		{
			s_vramCellVersion[row][column] = s_vramVersion;
		}
		for (int i = 0; i < VRAM_TEXTURE_COUNT; i++)
		{
			s_vramDirty[i][row] |= (u16)columns;
		}
	}
}
global_variable int s_framebufferNeedsUpdate = 0;

internal int NativeRenderer_InitialiseGLContext(char *windowName, int fullscreen);
internal int NativeRenderer_InitialiseGLExt(void);
#if NATIVE_VRAM_COLOURS
internal void NativeRenderer_UpdateVRAMColours(int index);
#endif
internal void NativeRenderer_DestroyTexture(TextureID texture);
internal void NativeRenderer_SetScissorState(int enable);
internal void NativeRenderer_EnableDepth(int enable);
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
internal void NativeRenderer_ApplyDepth(void);
global_variable int s_residentDepth;    // this scene has resident geometry: packets are depth-tested against it
global_variable int s_depthState = -1;  // 0 = no test, 1 = test, 2 = test and write
#endif
internal void NativeRenderer_SetViewPort(int x, int y, int width, int height);
internal void NativeRenderer_SetPresentationAspect(int width, int height);
internal void NativeRenderer_UpdatePresentationViewport(void);
internal void NativeRenderer_ClearPresentationBars(void);
internal void NativeRenderer_SetWireframe(int enable);
internal void NativeRenderer_BindVertexBuffer(void);

#ifndef __vita__
global_variable GLuint s_glVertexArray[2];
#endif
global_variable GLuint s_glVertexBuffer[2];
global_variable int s_curVertexBuffer = 0;


global_variable GLuint s_glVramFramebuffer;

global_variable GLuint s_glOffscreenFramebuffer;


internal int NativeRenderer_InitialiseGLContext(char *windowName, int fullscreen)
{
#ifdef __vita__
	// vitaGL owns the screen; SDL's window is only there for its events.
	(void)fullscreen;
	g_window = SDL_CreateWindow(windowName, g_windowWidth, g_windowHeight, 0);
	if (!Vita_HasShaderCompiler())
	{
		s_noShaders = 1;
		NATIVE_RENDERER_ERROR("No ur0:data/libshacccg.suprx: no picture\n");
	}
	return Vita_GlInit();
#else
	SDL_WindowFlags windowFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;

	if (fullscreen)
	{
		windowFlags |= SDL_WINDOW_FULLSCREEN;
	}

	g_window = SDL_CreateWindow(windowName, g_windowWidth, g_windowHeight, windowFlags);

	if (g_window == NULL)
	{
		NATIVE_RENDERER_ERROR("Failed to initialise SDL window!\n");
		return 0;
	}

	int major_version = 3;
	int minor_version = 3;
	int profile = SDL_GL_CONTEXT_PROFILE_CORE;

	// find best OpenGL version
	do
	{
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major_version);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor_version);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, profile);

		if (SDL_GL_CreateContext(g_window))
		{
			break;
		}

		minor_version--;

	} while (minor_version >= 0);

	if (minor_version == -1)
	{
		NATIVE_RENDERER_ERROR("Failed to initialise - OpenGL 3.x is not supported. Please update video drivers.\n");
		return 0;
	}

	return 1;
#endif
}

internal int NativeRenderer_InitialiseGLExt(void)
{
#ifndef __vita__
	GLenum err = gladLoadGL();

	if (err == 0)
	{
		return 0;
	}
#endif

	const char *rend = (const char *)glGetString(GL_RENDERER);
	const char *vendor = (const char *)glGetString(GL_VENDOR);
	NATIVE_RENDERER_LOG("*Video adapter: %s by %s\n", rend, vendor);

	const char *versionStr = (const char *)glGetString(GL_VERSION);
	NATIVE_RENDERER_LOG("*OpenGL version: %s\n", versionStr);

	const char *glslVersionStr = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
	NATIVE_RENDERER_LOG("*GLSL version: %s\n", glslVersionStr);

	return 1;
}

int NativeRenderer_InitialiseRender(char *windowName, int width, int height, int fullscreen)
{
	g_windowWidth = width;
	g_windowHeight = height;
	NativeRenderer_SetPresentationAspect(width, height);

	// Due to debugging in fullscreen
	SDL_SetHint(SDL_HINT_WINDOW_ALLOW_TOPMOST, "0");
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

	SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 1);

	if (!NativeRenderer_InitialiseGLContext(windowName, fullscreen))
	{
		NATIVE_RENDERER_ERROR("Failed to Initialise GL Context!\n");
		return 0;
	}

	if (!NativeRenderer_InitialiseGLExt())
	{
		NATIVE_RENDERER_ERROR("Failed to Intialise GL extensions\n");
		return 0;
	}

	return 1;
}

void NativeRenderer_Shutdown(void)
{
#ifndef __vita__
	glDeleteVertexArrays(2, s_glVertexArray);
#endif
	glDeleteBuffers(2, s_glVertexBuffer);

	glDeleteFramebuffers(1, &s_glOffscreenFramebuffer);
	glDeleteFramebuffers(1, &s_glVramFramebuffer);

	for (int i = 0; i < VRAM_TEXTURE_COUNT; i++)
	{
		NativeRenderer_DestroyTexture(s_vramTexturesDouble[i]);
#if NATIVE_VRAM_COLOURS
		NativeRenderer_DestroyTexture(s_vramColours[i]);
#endif
	}

	NativeRenderer_DestroyTexture(s_whiteTexture);
	NativeRenderer_DestroyTexture(s_rgLutTexture);
#if NATIVE_VRAM_COLOURS
	if (s_trackAtlas != 0)
	{
		NativeRenderer_DestroyTexture(s_trackAtlas);
		s_trackAtlas = 0;
	}
#endif
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		glDeleteFramebuffers(1, &s_frameCopies[i].framebuffer);
		NativeRenderer_DestroyTexture(s_frameCopies[i].texture);
	}
	NativeRenderer_DestroyTexture(s_offscreenRenderTexture);
#if NATIVE_VRAM_COLOURS
	if (s_feedbackTexture != 0)
	{
		glDeleteFramebuffers(1, &s_feedbackFramebuffer);
		NativeRenderer_DestroyTexture(s_feedbackTexture);
		s_feedbackTexture = 0;
	}
#endif
}

void NativeRenderer_UpdateSwapIntervalState(int swapInterval)
{
#ifdef __vita__
	eglSwapInterval(0, swapInterval);
#else
	SDL_GL_SetSwapInterval(swapInterval);
#endif
}

void NativeRenderer_BeginScene(void)
{
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_RENDERER_BEGIN_SCENE);
	/* PC consumes no depth from emitOrdinal; resetting per frame just keeps
	 * its semantics identical to the 3DS renderer's (and off the clamp). */
	NativeGpu_ResetEmitOrdinal();
	s_lastBoundTexture = 0;

	NativeRenderer_UpdatePresentationViewport();
	NativeRenderer_ClearPresentationBars();
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	s_residentDepth = 0;
	s_depthState = -1;
	glDepthMask(GL_TRUE);
	glClear(GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
#else
	glClear(GL_STENCIL_BUFFER_BIT);
#endif

	NativeRenderer_UpdateVRAM();
	NativeRenderer_SetViewPort(s_presentViewport.x, s_presentViewport.y, s_presentViewport.w, s_presentViewport.h);

	if (g_dbg_wireframeMode)
	{
		NativeRenderer_SetWireframe(1);

		glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	NativePerf_EndScope(NATIVE_PERF_BUCKET_RENDERER_BEGIN_SCENE);
}

void NativeRenderer_EndScene(void)
{
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	s_residentDepth = 0;
	NativeRenderer_ApplyDepth();
#endif
	s_framebufferNeedsUpdate = 1;

	if (g_dbg_wireframeMode)
	{
		NativeRenderer_SetWireframe(0);
	}

#ifndef __vita__
	glBindVertexArray(0);
#endif
}

//----------------------------------------------------------------------------------------

u16 vram[VRAM_WIDTH * VRAM_HEIGHT];
global_variable u8 rgLUT[LUT_WIDTH * LUT_HEIGHT * sizeof(u32)];

internal int NativeRenderer_IntAbs(int value)
{
	return value < 0 ? -value : value;
}

internal int NativeRenderer_GCD(int a, int b)
{
	a = NativeRenderer_IntAbs(a);
	b = NativeRenderer_IntAbs(b);

	while (b != 0)
	{
		int t = a % b;
		a = b;
		b = t;
	}

	return a;
}

internal void NativeRenderer_SetPresentationAspect(int width, int height)
{
	const int divisor = NativeRenderer_GCD(width, height);

	if ((width <= 0) || (height <= 0) || (divisor <= 0))
	{
		return;
	}

	s_presentAspectW = width / divisor;
	s_presentAspectH = height / divisor;
}

internal void NativeRenderer_UpdatePresentationViewport(void)
{
	int viewportW;
	int viewportH;

	if ((g_windowWidth <= 0) || (g_windowHeight <= 0) || (s_presentAspectW <= 0) || (s_presentAspectH <= 0))
	{
		s_presentViewport.x = 0;
		s_presentViewport.y = 0;
		s_presentViewport.w = g_windowWidth;
		s_presentViewport.h = g_windowHeight;
		return;
	}

	viewportW = g_windowWidth;
	viewportH = (viewportW * s_presentAspectH) / s_presentAspectW;

	if (viewportH > g_windowHeight)
	{
		viewportH = g_windowHeight;
		viewportW = (viewportH * s_presentAspectW) / s_presentAspectH;
	}

	if (viewportW < 1)
	{
		viewportW = 1;
	}
	if (viewportH < 1)
	{
		viewportH = 1;
	}

	s_presentViewport.w = viewportW;
	s_presentViewport.h = viewportH;
	s_presentViewport.x = (g_windowWidth - viewportW) / 2;
	s_presentViewport.y = (g_windowHeight - viewportH) / 2;
}

internal void NativeRenderer_ClearHostRect(int x, int y, int width, int height)
{
	if ((width <= 0) || (height <= 0))
	{
		return;
	}

	glScissor(x, y, width, height);
	glClear(GL_COLOR_BUFFER_BIT);
}

internal void NativeRenderer_ClearPresentationBars(void)
{
	GLint previousScissorBox[4];
	GLfloat previousClearColor[4];
	const GLboolean previousScissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
	const int viewportRight = s_presentViewport.x + s_presentViewport.w;
	const int viewportTop = s_presentViewport.y + s_presentViewport.h;

	if ((g_windowWidth <= 0) || (g_windowHeight <= 0))
	{
		return;
	}

	if ((s_presentViewport.x == 0) && (s_presentViewport.y == 0) && (s_presentViewport.w == g_windowWidth) && (s_presentViewport.h == g_windowHeight))
	{
		return;
	}

	glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, previousClearColor);

	glEnable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

	NativeRenderer_ClearHostRect(0, 0, s_presentViewport.x, g_windowHeight);
	NativeRenderer_ClearHostRect(viewportRight, 0, g_windowWidth - viewportRight, g_windowHeight);
	NativeRenderer_ClearHostRect(s_presentViewport.x, 0, s_presentViewport.w, s_presentViewport.y);
	NativeRenderer_ClearHostRect(s_presentViewport.x, viewportTop, s_presentViewport.w, g_windowHeight - viewportTop);

	if (previousScissorEnabled)
	{
		glEnable(GL_SCISSOR_TEST);
		glScissor(previousScissorBox[0], previousScissorBox[1], previousScissorBox[2], previousScissorBox[3]);
	}
	else
	{
		glDisable(GL_SCISSOR_TEST);
	}

	glClearColor(previousClearColor[0], previousClearColor[1], previousClearColor[2], previousClearColor[3]);
	s_previousScissorState = previousScissorEnabled ? 1 : 0;
}

void NativeRenderer_ResetDevice(void)
{
	NativeRenderer_UpdatePresentationViewport();
	NativeRenderer_UpdateSwapIntervalState(0);
}

typedef struct
{
	// shader itself
	ShaderID shader;

	GLint projectionLoc;
	GLint bilinearFilterLoc;
	GLint texelSizeLoc;
	GLint texLoc;
	GLint lutLoc;
	GLint psxSemiTransPassLoc;
	GLint psxDrawMaskSetLoc;
	GLint psxTextureOutputStpLoc;
	GLint psxBlendLoc;
	GLint psxKeptLoc;
	GLint screenLoc;
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	GLint cameraLoc[5];
#endif
} GTEShader;

internal int NativeRenderer_Shader_CheckShaderStatus(GLuint shader);
internal int NativeRenderer_Shader_CheckProgramStatus(GLuint program);
internal ShaderID NativeRenderer_Shader_Compile(const char *source, const char *psxVertexShader);
internal void NativeRenderer_GenerateCommonTextures(void);
internal TextureID NativeRenderer_CreateRGBATexture(int width, int height, u8 *data);
internal void NativeRenderer_CompilePSXShader(GTEShader *sh, const char *source, const char *vertexShader);
internal void NativeRenderer_InitialisePSXShaders(void);
internal void NativeRenderer_InitRG8LUT(void);
internal void NativeRenderer_Ortho2D(float left, float right, float bottom, float top, float znear, float zfar);
internal void NativeRenderer_SetShader(const ShaderID shader);
internal void NativeRenderer_CopyRGBAFramebufferToVRAM(u32 *src, int x, int y, int w, int h, int update_vram, int flip_y);

// By vertices (packets, resident), NATIVE_SHADER_* and TexFormat.
global_variable GTEShader s_gteShaders[3][3][4];
global_variable const GTEShader *s_gteShaderSet = s_gteShaders[0][0];
global_variable int s_shaderTrack, s_shaderKind;

GLint u_projectionLoc;
GLint u_bilinearFilterLoc;
GLint u_texelSizeLoc;
GLint u_psxSemiTransPassLoc;
GLint u_psxDrawMaskSetLoc;
GLint u_psxTextureOutputStpLoc;
global_variable GLint s_psxBlendLoc;
global_variable GLint s_psxKeptLoc = -1;
global_variable GLint s_screenLoc = -1;

// No integers: the Vita's compiler makes "precision lowp int" a fraction, and 1 / 2 is not 0.
// texelPSX: the colour of texel tc, whose VRAM word is `comp`.
// GPU_TEXEL: a VRAM word, or with NATIVE_VRAM_COLOURS its colour already.
#if NATIVE_VRAM_COLOURS
#define GPU_TEXEL         "vec4"
#define GPU_COLOUR_AT(at) "texture2D(s_rgLut, " at ")"
#define GPU_COLOUR_16     "texture2D(s_rgLut, v_uv)"
#else
#define GPU_TEXEL         "vec2"
#define GPU_COLOUR_AT(at) "VRAM(" at ")"
#define GPU_COLOUR_16     "comp"
#endif

// GTE_BIAS: VRAM words right and lines down, so that a coordinate that falls short at a face's edge stays in its texture.
// The Vita's fall shorter than a PC's.
#ifdef __vita__
#define GTE_BIAS_X "0.004"
#define GTE_BIAS_Y "0.016"
#else
#define GTE_BIAS_X "0.00025"
#define GTE_BIAS_Y "0.00025"
#endif
#define GPU_SAMPLE_TEXTURE_4BIT_FUNC                                             \
	"	// returns 16 bit colour\n"                                                \
	"	" GPU_TEXEL " texelPSX(vec2 tc, vec2 comp) {\n"                                     \
	"		float index = floor(fract(tc.x / 4.0 + " GTE_BIAS_X ") * 4.0);\n" \
	"		float high = step(1.5, index);\n"                                         \
	"		float v = mix(comp.x, comp.y, high) * (255.0 / 16.0);\n"                  \
	"		float f = floor(v + 0.001);\n"                                            \
	"		vec2 c = vec2((v - f) * 16.0, f);\n"                                      \
	"		vec2 clut_pos = v_page_clut.zw;\n"                                        \
	"		clut_pos.x += mix(c.x, c.y, index - 2.0 * high) * c_VRAMTexel.x;\n"      \
	"		return " GPU_COLOUR_AT("clut_pos") ";\n"                                                 \
	"	}\n"

#define GPU_SAMPLE_TEXTURE_8BIT_FUNC                                      \
	"	// returns 16 bit colour\n"                                         \
	"	" GPU_TEXEL " texelPSX(vec2 tc, vec2 comp) {\n"                              \
	"		vec2 clut_pos = v_page_clut.zw;\n"                                 \
	"		float high = step(1.0, mod(tc.x + 2.0 * " GTE_BIAS_X ", 2.0));\n" \
	"		clut_pos.x += mix(comp.x, comp.y, high) * 255.0 * c_VRAMTexel.x;\n" \
	"		return " GPU_COLOUR_AT("clut_pos") ";\n"                                          \
	"	}\n"

#define GPU_SAMPLE_TEXTURE_16BIT_FUNC                    \
	"	" GPU_TEXEL " texelPSX(vec2 tc, vec2 comp) { return " GPU_COLOUR_16 "; }\n"

#define GPU_FETCH_VRAM_FUNC                                        \
	"	const vec2 c_VRAMTexel = vec2(1.0 / 1024.0, 1.0 / 512.0);\n" \
	"	uniform sampler2D s_texture;\n"                              \
	"	uniform sampler2D s_rgLut;\n"                               \
	"	vec2 VRAM(vec2 uv) { return texture2D(s_texture, uv).rg; }\n"

#define GPU_STP_PASS_FUNC                                                                     \
	"	float texelVisible(vec2 rg) { return float(rg.x + rg.y > 0.0); }\n"                     \
	"	float stpWeight(vec2 rg) { return step(0.5, rg.y); }\n"                                 \
	"	bool discardForSemiTransPass(float visible, float stpVisible, float nonStpVisible) {\n" \
	"		if(visible < 0.5) { return true; }\n"                                                  \
	"		if(psxSemiTransPass == 1 && nonStpVisible < 0.5) { return true; }\n"                   \
	"		if(psxSemiTransPass == 2 && stpVisible < 0.5) { return true; }\n"                      \
	"		return false;\n"                                                                       \
	"	}\n"

#define GPU_DITHERING                                             \
	"	const mat4 c_dither = mat4(\n"                              \
	"		-4.0,  +0.0,  -3.0,  +1.0,\n"                              \
	"		+2.0,  -2.0,  +3.0,  -1.0,\n"                              \
	"		-3.0,  +1.0,  -4.0,  +0.0,\n"                              \
	"		+3.0,  -1.0,  +2.0,  -2.0) / 255.0;\n"                     \
	"	vec4 dither(vec4 color) {\n"                                \
	"		ivec2 dc = ivec2(mod(floor(v_ditherCoord), 4.0));\n"       \
	"		color.xyz += vec3(c_dither[dc.x][dc.y] * v_texcoord.w);\n" \
	"		return color;\n"                                           \
	"	}\n"

#define GPU_SAMPLERS \
	    "	vec2 samplePSX(vec2 tc) { return texelPSX(tc, VRAM((tc * vec2(TEXEL_WORDS, 1.0) + v_page_clut.xy) * c_VRAMTexel)); }\n" \
	    "	const vec2 c_LUTTexel = vec2(1.0 / 256.0, 1.0 / 256.0);\n" \
	    "	vec4 lut(vec2 rg) { return texture2D(s_rgLut, rg - c_LUTTexel * 0.0001); }\n" \
	    "	vec4 bilinearTextureSample(vec2 P) {\n" \
	    "		vec2 fr = fract(P);\n" \
	    "		vec2 pixel = floor(P);\n" \
	    "		vec2 C11 = samplePSX(pixel);\n" \
	    "		vec2 C21 = samplePSX(pixel + vec2(1.0, 0.0));\n" \
	    "		vec2 C12 = samplePSX(pixel + vec2(0.0, 1.0));\n" \
	    "		vec2 C22 = samplePSX(pixel + vec2(1.0, 1.0));\n" \
	    "		float v11 = texelVisible(C11);\n" \
	    "		float v21 = texelVisible(C21);\n" \
	    "		float v12 = texelVisible(C12);\n" \
	    "		float v22 = texelVisible(C22);\n" \
	    "		float s11 = v11 * stpWeight(C11);\n" \
	    "		float s21 = v21 * stpWeight(C21);\n" \
	    "		float s12 = v12 * stpWeight(C12);\n" \
	    "		float s22 = v22 * stpWeight(C22);\n" \
	    "		float n11 = v11 - s11;\n" \
	    "		float n21 = v21 - s21;\n" \
	    "		float n12 = v12 - s12;\n" \
	    "		float n22 = v22 - s22;\n" \
	    "		float ax1 = mix(v11, v21, fr.x);\n" \
	    "		float ax2 = mix(v12, v22, fr.x);\n" \
	    "		float axm = mix(ax1, ax2, fr.y);\n" \
	    "		float sx1 = mix(s11, s21, fr.x);\n" \
	    "		float sx2 = mix(s12, s22, fr.x);\n" \
	    "		float stp = mix(sx1, sx2, fr.y);\n" \
	    "		float nx1 = mix(n11, n21, fr.x);\n" \
	    "		float nx2 = mix(n12, n22, fr.x);\n" \
	    "		float nonStp = mix(nx1, nx2, fr.y);\n" \
	    "		vec2 rg = mix(mix(C11, C21, fr.x), mix(C12, C22, fr.x), fr.y);\n" \
	    "		sampledStp = stp;\n" \
	    "		if(discardForSemiTransPass(axm, stp, nonStp)) { discard; }\n" \
	    "		vec4 x1 = mix(lut(C11), lut(C21), fr.x);\n" \
	    "		vec4 x2 = mix(lut(C12), lut(C22), fr.x);\n" \
	    "		vec4 t = mix(x1, x2, fr.y);\n" \
	    "		t.w = 1.0 - t.w;\n" \
	    "		return t;\n" \
	    "	}\n" \
	    "	vec4 nearestTextureSample(vec2 P) {\n" \
	    "		vec2 rg = texelPSX(P, VRAM(v_uv));\n" \
	    "		float visible = texelVisible(rg);\n" \
	    "		sampledStp = visible * stpWeight(rg);\n" \
	    "		if(discardForSemiTransPass(visible, sampledStp, visible - sampledStp)) { discard; }\n" \
	    "		vec4 t = lut(rg);\n" \
	    "		t.w = 1.0 - t.w;\n" \
	    "		return t;\n" \
	    "	}\n"

#define GPU_FRAGMENT_SAMPLE_SHADER(bit)                                                                                                               \
	GPU_FETCH_VRAM_FUNC                                                                                                                               \
	GPU_SAMPLE_TEXTURE_##bit##BIT_FUNC                                                                                                                \
	    "	uniform int bilinearFilter;\n"                                                                                                              \
	    "	uniform int psxSemiTransPass;\n"                                                                                                            \
	    "	uniform int psxDrawMaskSet;\n"                                                                                                              \
	    "	uniform int psxTextureOutputStp;\n"                                                                                                         \
	    "	float sampledStp = 0.0;\n"                                                                                                                  \
	GPU_STP_PASS_FUNC GPU_SAMPLERS \
	    "	void main() {\n"                                                                                                                            \
	    "		vec4 color = (bilinearFilter > 0) ? bilinearTextureSample(v_texcoord.xy) : nearestTextureSample(v_texcoord.xy);\n"                                                                       \
	    "		" FRAG_OUT " = dither(color * v_color);\n"                                                                                                    \
	    "		" FRAG_OUT ".a = (psxDrawMaskSet != 0 || (psxTextureOutputStp != 0 && sampledStp >= 0.5)) ? 1.0 : 0.0;\n"                                     \
	    "	}\n"

// The Vita has four samples a pixel: a pixel with only a part of it covered is painted from there, not from its centre,
// where the face's texels and colours no longer are.
#ifdef __vita__
#define PSX_VARYING "	centroid varying "
#else
#define PSX_VARYING "	varying "
#endif

// v_uv: where the texel's word is. Not worked out per pixel, so that the Vita reads it ahead.
global_variable const char *gpu_shader_common = PSX_VARYING "vec4 v_texcoord;\n"
                                                PSX_VARYING "vec4 v_color;\n"
                                                "	varying vec4 v_page_clut;\n"
                                                PSX_VARYING "vec2 v_uv;\n"
                                                "	varying vec2 v_ditherCoord;\n"
                                                "	varying float v_z;\n";

#if NATIVE_VRAM_COLOURS
/*
 * Palettes and texels are colours already, and each kind of shader (NATIVE_SHADER_*) has only its own work. The smoke of
 * eight karts is more than a screen of blended pixels: with the other shaders' tests and dither it was 18 ms of the Vita.
 * There is no dither: the screen has 8 bits a colour.
 * psxKept: which texels are drawn, by whether they show and by their STP bit (NativeRenderer_SetPSXTextureSemiTransPass).
 */
#define GPU_COLOUR_TEXEL \
	"		vec4 t = texelPSX(v_texcoord.xy, VRAM(v_uv));\n" \
	"		float stp = step(0.5, t.a);\n"
#define GPU_COLOUR_KEPT "dot(vec2(step(0.001, dot(t, vec4(1.0))), stp), psxKept)"
#define GPU_COLOUR_OUT \
	"		" FRAG_OUT " = vec4(t.rgb * v_color.rgb, max(float(psxDrawMaskSet), float(psxTextureOutputStp) * stp));\n"
#define GPU_COLOUR_BLEND_OUT(colour, kept) \
	"		" FRAG_OUT " = vec4(clamp(" colour ", 0.0, 1.0) * (psxBlend.x * " kept "), psxBlend.y * " kept ");\n"

#define GPU_COLOUR_SHADERS(bit)                                                                                     \
	{GPU_FETCH_VRAM_FUNC GPU_SAMPLE_TEXTURE_##bit##BIT_FUNC                                                         \
	 "	uniform int psxDrawMaskSet;\n"                                                                              \
	 "	uniform int psxTextureOutputStp;\n"                                                                         \
	 "	uniform vec2 psxKept;\n"                                                                                    \
	 "	void main() {\n" GPU_COLOUR_TEXEL "		if(" GPU_COLOUR_KEPT " < 0.5) { discard; }\n" GPU_COLOUR_OUT "	}\n", \
	 GPU_FETCH_VRAM_FUNC GPU_SAMPLE_TEXTURE_##bit##BIT_FUNC                                                         \
	 "	uniform int psxDrawMaskSet;\n"                                                                              \
	 "	uniform int psxTextureOutputStp;\n"                                                                         \
	 "	void main() {\n" GPU_COLOUR_TEXEL GPU_COLOUR_OUT "	}\n",                                                   \
	 GPU_FETCH_VRAM_FUNC GPU_SAMPLE_TEXTURE_##bit##BIT_FUNC                                                         \
	 "	uniform vec2 psxBlend;\n"                                                                                   \
	 "	uniform vec2 psxKept;\n"                                                                                    \
	 "	void main() {\n" GPU_COLOUR_TEXEL "		float kept = " GPU_COLOUR_KEPT ";\n"                                  \
	 GPU_COLOUR_BLEND_OUT("t.rgb * v_color.rgb", "kept") "	}\n"}

#define GPU_COLOUR_RGBA                                     \
	"	uniform sampler2D s_texture;\n"                      \
	"	uniform vec2 texelSize;\n"                           \
	"	vec3 colour() { return texture2D(s_texture, v_texcoord.xy * texelSize + texelSize * 0.5).rgb * v_color.rgb; }\n"
#define GPU_COLOUR_RGBA_SOLID \
	GPU_COLOUR_RGBA "	uniform int psxDrawMaskSet;\n	void main() { " FRAG_OUT " = vec4(colour(), float(psxDrawMaskSet)); }\n"

// By TexFormat and by kind: any, solid, blend.
global_variable const char *const s_colourShaders[4][3] = {
    GPU_COLOUR_SHADERS(4),
    GPU_COLOUR_SHADERS(8),
    GPU_COLOUR_SHADERS(16),
    {GPU_COLOUR_RGBA_SOLID, GPU_COLOUR_RGBA_SOLID,
     GPU_COLOUR_RGBA "	uniform vec2 psxBlend;\n	void main() {\n" GPU_COLOUR_BLEND_OUT("colour()", "1.0") "	}\n"},
};
#else
const char *gte_shader_4 = GPU_FRAGMENT_SAMPLE_SHADER(4);
const char *gte_shader_8 = GPU_FRAGMENT_SAMPLE_SHADER(8);
const char *gte_shader_16 = GPU_FRAGMENT_SAMPLE_SHADER(16);
const char *gte_shader_32_rgba = "	uniform sampler2D s_texture;\n"
                                 "	uniform int psxDrawMaskSet;\n"
                                 "	uniform vec2 texelSize;\n"
                                 "	void main() {\n"
                                 "		vec2 tc = v_texcoord.xy * texelSize + texelSize * 0.5;\n"
                                 "		vec4 color = texture2D(s_texture, tc);\n"
                                 "		" FRAG_OUT " = dither(color * v_color);\n"
                                 "		" FRAG_OUT ".a = float(psxDrawMaskSet);\n"
                                 "	}\n";
#endif

// De-snapped variant reconstructs the GTE's discarded sub-pixel fraction from
// a_extra.zw (GrVertex._p0/_p1, carried unnormalized -- see MakeVertexTriangle
// /Quad in native_gpu.c) and adds it to
// a_position.xy, in the same pixel-space units, before the Projection
// multiply. _p0/_p1 hold a u8 fraction bit-reinterpreted into a signed byte;
// mod(...,256) undoes that reinterpretation losslessly (e.g. a shader-side
// -1.0 unwraps back to 255.0) before scaling to a [0,1) pixel offset.
// Vertices with no capture (miss, or built by MakeVertexRect/MakeLineArray,
// which never write _p0/_p1) get a_extra.zw == 0, i.e. no offset -- today's
// exact snapped position.
#ifndef CTR_NATIVE_VERTEX_DESNAP
#define CTR_NATIVE_VERTEX_DESNAP 0
#endif

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
// The packet's depth stamp (GrVertex.emitOrdinal, 65535 - view.z) on the axis of the resident track:
// 1 - 32 / view.z, which the GPU interpolates exactly; nearer than 16 units is all the same. The UI's stamp is 0.
#define GTE_DEPTH_ATTRIBUTE "	attribute float a_depth;\n"
#define GTE_PACKET_DEPTH    "	gl_Position.z = 1.0 - 32.0 / max(65535.0 - a_depth, 16.0);\n"
#else
#define GTE_DEPTH_ATTRIBUTE ""
#define GTE_PACKET_DEPTH    ""
#endif

#ifdef __vita__
// The UI's corners on whole pixels of the screen (`screen` = half its size, 0 = leave them). With several samples a pixel
// is painted from its centre though only its edge is covered, and a picture's edges showed the texels next to it.
#define GTE_SNAP_UNIFORM "	uniform vec2 screen;\n"
#define GTE_SNAP_UI                                    \
	"	if (a_depth > 65471.0 && screen.x > 0.0) {\n" \
	"		gl_Position.xy = floor(gl_Position.xy * screen + 0.5) / screen;\n" \
	"	}\n"
#else
#define GTE_SNAP_UNIFORM ""
#define GTE_SNAP_UI      ""
#endif

#if defined(CTR_NATIVE) && CTR_NATIVE_VERTEX_DESNAP
#define GTE_PERSPECTIVE_CORRECTION                                                                     \
	"	vec2 desnapFrac = mod(a_extra.zw, 256.0) * (1.0 / 256.0);\n"                                        \
	"	gl_Position = Projection * vec4(a_position.xy + desnapFrac, 0.0, 1.0);\n" GTE_PACKET_DEPTH GTE_SNAP_UI
#else
#define GTE_PERSPECTIVE_CORRECTION "	gl_Position = Projection * vec4(a_position.xy, 0.0, 1.0);\n" GTE_PACKET_DEPTH GTE_SNAP_UI
#endif

// The table has a colour's 31 as 248 / 255, the texture of colours as 1.
#if NATIVE_VRAM_COLOURS
#define GTE_COLOUR_SCALE "		v_color.xyz *= TEXEL_LIGHT;\n"
#else
#define GTE_COLOUR_SCALE ""
#endif

// With an atlas, a_extra is what takes a coordinate from its page to there.
#define GTE_TRACK_PAGE \
	"		v_page_clut.x = fract(a_extra.x / 16.0) * 1024.0;\n" \
	"		v_page_clut.y = floor(a_extra.x / 16.0) * 256.0;\n" \
	"		v_page_clut.z = fract(a_extra.y / 64.0);\n" \
	"		v_page_clut.w = floor(a_extra.y / 64.0) / 512.0;\n" \
	"		v_page_clut += vec4(" GTE_BIAS_X ", " GTE_BIAS_Y ", c_UVFudge);\n" GTE_WORD_UV
#define GTE_ATLAS_PAGE \
	"		v_page_clut = vec4(0.0, 0.0, 0.0, 0.0);\n" \
	"		v_uv = (a_texcoord.xy + a_extra + vec2(" GTE_BIAS_Y ", " GTE_BIAS_Y ")) * vec2(1.0 / 1024.0, 1.0 / 2048.0);\n"

#define GTE_WORD_UV "		v_uv = (v_texcoord.xy * vec2(TEXEL_WORDS, 1.0) + v_page_clut.xy) * vec2(1.0 / 1024.0, 1.0 / 512.0);\n"

#define GTE_VERTEX_SHADER                                                                                          \
	"	attribute vec4 a_position;\n"                                                                                \
	"	attribute vec4 a_texcoord; // uv, color multiplier, dither\n"                                                \
	"	attribute vec4 a_color;\n"                                                                                   \
	"	attribute vec4 a_extra; // texcoord.xy ofs, unused.xy\n"                                                     \
	GTE_DEPTH_ATTRIBUTE GTE_SNAP_UNIFORM                                                                          \
	"	uniform mat4 Projection;\n"                                                                                  \
	"	const vec2 c_UVFudge = vec2(0.00025, 0.00025);\n"                                                            \
	"	void main() {\n"                                                                                             \
	"		v_ditherCoord = a_position.xy;\n"                                                                           \
	"		v_texcoord = a_texcoord;\n"                                                                                 \
	"		v_texcoord.xy += a_extra.xy * 0.5;\n"                                                                       \
	"		v_color = a_color;\n" GTE_COLOUR_SCALE                                                                      \
	"		v_color.xyz *= a_texcoord.z;\n"                                                                             \
	"		v_page_clut.x = fract(a_position.z / 16.0) * 1024.0;\n"                                                     \
	"		v_page_clut.y = floor(a_position.z / 16.0) * 256.0;\n"                                                      \
	"		v_page_clut.z = fract(a_position.w / 64.0);\n"                                                              \
	"		v_page_clut.w = floor(a_position.w / 64.0) / 512.0;\n"                                                      \
	"		v_page_clut.xy += vec2(" GTE_BIAS_X ", " GTE_BIAS_Y ");\n"                                                                             \
	"		v_page_clut.zw += c_UVFudge;\n" GTE_WORD_UV GTE_PERSPECTIVE_CORRECTION "		v_z = (gl_Position.z - 40.0) * 0.005;\n" \
	"	}\n"

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
// The resident track (native_gl_track.c): model space in, projected here. Everything is times w = view.z / H until the
// GPU divides; the draw order of a face moves it a little, as in ctr_track.v.pica.
#define GTE_TRACK_VERTEX_SHADER(PAGE)                                                                     \
	"	attribute vec4 a_position; // x, y, z, draw order\n"                                             \
	"	attribute vec4 a_texcoord; // uv, color multiplier, dither\n"                                    \
	"	attribute vec4 a_color;\n"                                                                       \
	"	attribute vec2 a_extra; // page, clut\n"                                                         \
	"	uniform mat4 Projection;\n"                                                                      \
	"	uniform vec4 cameraX;\n"                                                                         \
	"	uniform vec4 cameraY;\n"                                                                         \
	"	uniform vec4 cameraW;\n"                                                                         \
	"	uniform vec4 cameraH; // H, view.z units per draw order step, 1 = a model 2 = the sky, units nearer\n"       \
	"	uniform vec4 cameraFade; // added to the colour, its scale\n"                                    \
	"	const vec2 c_UVFudge = vec2(0.00025, 0.00025);\n"                                                \
	"	void main() {\n"                                                                                 \
	"		vec4 p = vec4(a_position.xyz, 1.0);\n"                                                          \
	"		float w = dot(cameraW, p);\n"                                                                   \
	"		float tie = a_position.w * cameraH.y;\n"                                                        \
	"		gl_Position = Projection * vec4(dot(cameraX, p), dot(cameraY, p), 0.0, w);\n"                   \
	"		float d = max(w * cameraH.x, 16.0);\n"                                                          \
	"		float zn = 32.0 / cameraH.x * (1.0 + cameraH.w / d);\n"                                         \
	"		zn = (cameraH.z > 0.5) ? min(zn, w * 1.999) : zn;\n"                                            \
	"		zn = (cameraH.z > 1.5) ? w * (32.0 / 60000.0) : zn;\n"                                          \
	"		gl_Position.z = w - zn + w * tie * (2.0 / 32735.0) + 32.0 * tie / (d * cameraH.x);\n"           \
	"		gl_Position.z = min(gl_Position.z, w - 0.02 * zn); // a large draw order: not past the far plane\n" \
	"		v_ditherCoord = vec2(0.0, 0.0);\n"                                                              \
	"		v_texcoord = a_texcoord;\n"                                                                     \
	"		v_color = a_color;\n"                                                                           \
	"		v_color.xyz = (a_color.xyz * cameraFade.w + cameraFade.xyz) * a_texcoord.z;\n" GTE_COLOUR_SCALE \
	PAGE \
	"		v_z = 0.0;\n"                                                                                   \
	"	}\n"
#endif

internal int NativeRenderer_Shader_CheckShaderStatus(GLuint shader)
{
	char info[1024];
	GLint result;

	glGetShaderiv(shader, GL_COMPILE_STATUS, &result);

	if (result == GL_TRUE)
	{
		return 1;
	}

#ifdef __vita__
	if (!s_noShaders)
	{
		s_noShaders = 1;
		NATIVE_RENDERER_ERROR("No shaders: is ur0:data/libshacccg.suprx there? No picture from here on.\n");
	}
#endif

	info[0] = '\0';
	glGetShaderInfoLog(shader, sizeof(info), NULL, info);
	if (info[0] && strlen(info) > 8)
	{
		NATIVE_RENDERER_ERROR("%s\n", info);
#ifndef __vita__
		assert(0);
#endif
	}

	return 0;
}

internal int NativeRenderer_Shader_CheckProgramStatus(GLuint program)
{
	char info[1024];
	GLint result;

	glGetProgramiv(program, GL_LINK_STATUS, &result);

	if (result == GL_TRUE)
	{
		return 1;
	}

	glGetProgramInfoLog(program, sizeof(info), NULL, info);
	if (info[0] && strlen(info) > 8)
	{
		NATIVE_RENDERER_ERROR("%s\n", info);
#ifndef __vita__
		assert(0);
#endif
	}

	return 0;
}

// psxVertexShader: the one for a PSX fragment shader; NULL = `source` has both.
#if defined(__vita__) && defined(CTR_INTERNAL)
internal const char *NativeRenderer_ShaderFromFile(const char *source, int index, char kind)
{
	char path[64];
	FILE *file;
	char *text;
	size_t size;

	snprintf(path, sizeof(path), VITA_DATA_DIR "/sh/%d%c.txt", index, kind);
	file = fopen(path, "wb");
	if (file == NULL)
	{
		return source;
	}
	fputs(source, file);
	fclose(file);
	snprintf(path, sizeof(path), VITA_DATA_DIR "/sh/%d%c.glsl", index, kind);
	file = fopen(path, "rb");
	if (file == NULL)
	{
		return source;
	}
	text = calloc(1, 16384);
	size = fread(text, 1, 16383, file);
	fclose(file);
	Platform_Log("[SHADER] %s: %u bytes\n", path, (unsigned)size);
	return text; // kept
}
#endif

// Of the PSX shader being compiled: its TexFormat, and whether it is for resident geometry (none of which is dithered).
global_variable int s_compileFormat, s_compileTrack;

internal ShaderID NativeRenderer_Shader_Compile(const char *source, const char *psxVertexShader)
{
	const bool isPsxShader = psxVertexShader != NULL;
	const char *GLSL_HEADER_VERT = "	#version 140\n"
	                               "	precision lowp  int;\n"
	                               "	precision highp float;\n"
#ifndef __vita__								   
	                               "	#define varying   out\n"
	                               "	#define attribute in\n"
	                               "	#define texture2D texture\n"
#endif
								   ;

	const char *GLSL_HEADER_FRAG = "	#version 140\n"
	                               "	precision lowp  int;\n"
	                               "	precision highp float;\n"
#ifndef __vita__
	                               "	#define varying     in\n"
	                               "	#define texture2D   texture\n"
	                               "	out vec4 fragColor;\n"
#endif
								   ;

	char extra_vs_defines[1024];
	char extra_fs_defines[1024];
	extra_vs_defines[0] = 0;
	extra_fs_defines[0] = 0;

	if (isPsxShader)
	{
		static const char *const words[] = {"#define TEXEL_LIGHT (248.0 / 255.0)\n#define TEXEL_WORDS 0.25\n", "#define TEXEL_LIGHT (248.0 / 255.0)\n#define TEXEL_WORDS 0.5\n", "#define TEXEL_LIGHT (248.0 / 255.0)\n#define TEXEL_WORDS 1.0\n", "#define TEXEL_LIGHT 1.0\n#define TEXEL_WORDS 1.0\n"};

		strcat(extra_vs_defines, words[s_compileFormat]);
		strcat(extra_fs_defines, words[s_compileFormat]);
	}
	strcat(extra_vs_defines, "#define VERTEX\n");
	strcat(extra_fs_defines, "#define FRAGMENT\n");
	if (g_cfg_bilinearFiltering)
	{
		strcat(extra_fs_defines, "#define BILINEAR_FILTER\n");
	}

#if defined(__vita__) && defined(CTR_INTERNAL)
	// ux0:data/ctr3d/sh/Nv.glsl, Nf.glsl: other shaders to try on the console without building. The folder gets ours.
	{
		local_persist int s_shaderIndex;
		const int index = s_shaderIndex++;

		if (isPsxShader)
		{
			psxVertexShader = NativeRenderer_ShaderFromFile(psxVertexShader, index, 'v');
			source = NativeRenderer_ShaderFromFile(source, index, 'f');
		}
	}
#endif
	const char *vs_list_psx[] = {GLSL_HEADER_VERT, extra_vs_defines, gpu_shader_common, psxVertexShader};
	const char *fs_list_psx[] = {GLSL_HEADER_FRAG, extra_fs_defines, gpu_shader_common, (!s_compileTrack && !NATIVE_VRAM_COLOURS) ? GPU_DITHERING : "	#define dither(color) (color)\n", source};
	const char *vs_list_src[] = {
	    GLSL_HEADER_VERT,
	    extra_vs_defines,
	    source,
	};
	const char *fs_list_src[] = {GLSL_HEADER_FRAG, extra_fs_defines, source};

	const char **vs_list = isPsxShader ? vs_list_psx : vs_list_src;
	const char **fs_list = isPsxShader ? fs_list_psx : fs_list_src;
	const int vs_list_cnt = isPsxShader ? 4 : 3;
	const int fs_list_cnt = isPsxShader ? 5 : 3;

	GLuint program = glCreateProgram();

	{
		GLuint vertexShader = glCreateShader(GL_VERTEX_SHADER);
		glShaderSource(vertexShader, vs_list_cnt, vs_list, NULL);
		glCompileShader(vertexShader);

		if (NativeRenderer_Shader_CheckShaderStatus(vertexShader) == 0)
		{
			NATIVE_RENDERER_ERROR("Failed to compile Vertex Shader!\n");
		}

		glAttachShader(program, vertexShader);
		glDeleteShader(vertexShader);
	}

	{
		GLuint fragmentShader = glCreateShader(GL_FRAGMENT_SHADER);
		glShaderSource(fragmentShader, fs_list_cnt, fs_list, NULL);
		glCompileShader(fragmentShader);

		if (NativeRenderer_Shader_CheckShaderStatus(fragmentShader) == 0)
		{
			NATIVE_RENDERER_ERROR("Failed to compile Fragment Shader!\n");
		}

		glAttachShader(program, fragmentShader);
		glDeleteShader(fragmentShader);
	}

#ifdef __vita__
	if (s_noShaders)
	{
		return program;
	}
#endif

	glBindAttribLocation(program, a_position, "a_position");
	glBindAttribLocation(program, a_texcoord, "a_texcoord");
	glBindAttribLocation(program, a_color, "a_color");
	glBindAttribLocation(program, a_extra, "a_extra");
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	glBindAttribLocation(program, a_depth, "a_depth");
#endif

	glLinkProgram(program);
	if (NativeRenderer_Shader_CheckProgramStatus(program) == 0)
	{
		NATIVE_RENDERER_ERROR("Failed to link Shader!\n");
	}

	GLint textureSampler = 0;
	GLint lutSampler = 1;
	glUseProgram(program);
	glUniform1iv(glGetUniformLocation(program, "s_texture"), 1, &textureSampler);
	glUniform1iv(glGetUniformLocation(program, "s_rgLut"), 1, &lutSampler);
	glUseProgram(0);

	return program;
}

//--------------------------------------------------------------------------------------------

internal void NativeRenderer_GenerateCommonTextures(void)
{
	u32 whitePixelData = 0xFFFFFFFF;

	glGenTextures(1, &s_whiteTexture);
	{
		glBindTexture(GL_TEXTURE_2D, s_whiteTexture);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &whitePixelData);

		glBindTexture(GL_TEXTURE_2D, 0);
	}

	glGenTextures(1, &s_rgLutTexture);
	{
		glBindTexture(GL_TEXTURE_2D, s_rgLutTexture);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, LUT_WIDTH, LUT_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, &rgLUT);

		glBindTexture(GL_TEXTURE_2D, 0);
	}
}

internal TextureID NativeRenderer_CreateRGBATexture(int width, int height, u8 *data)
{
	TextureID newTexture;
	glGenTextures(1, &newTexture);

	glBindTexture(GL_TEXTURE_2D, newTexture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g_cfg_bilinearFiltering ? GL_LINEAR : GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, g_cfg_bilinearFiltering ? GL_LINEAR : GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);

	glBindTexture(GL_TEXTURE_2D, 0);

	return newTexture;
}

internal void NativeRenderer_CompilePSXShader(GTEShader *sh, const char *source, const char *vertexShader)
{
	s_compileFormat = (int)((sh - &s_gteShaders[0][0][0]) % 4);
	s_compileTrack = sh >= &s_gteShaders[1][0][0];
	sh->shader = NativeRenderer_Shader_Compile(source, vertexShader);

	sh->bilinearFilterLoc = glGetUniformLocation(sh->shader, "bilinearFilter");
	sh->projectionLoc = glGetUniformLocation(sh->shader, "Projection");
	sh->texelSizeLoc = glGetUniformLocation(sh->shader, "texelSize");
	sh->texLoc = glGetUniformLocation(sh->shader, "s_texture");
	sh->lutLoc = glGetUniformLocation(sh->shader, "s_rgLut");
	sh->psxSemiTransPassLoc = glGetUniformLocation(sh->shader, "psxSemiTransPass");
	sh->psxDrawMaskSetLoc = glGetUniformLocation(sh->shader, "psxDrawMaskSet");
	sh->psxTextureOutputStpLoc = glGetUniformLocation(sh->shader, "psxTextureOutputStp");
	sh->psxBlendLoc = glGetUniformLocation(sh->shader, "psxBlend");
	sh->psxKeptLoc = glGetUniformLocation(sh->shader, "psxKept");
	sh->screenLoc = glGetUniformLocation(sh->shader, "screen");
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	sh->cameraLoc[0] = glGetUniformLocation(sh->shader, "cameraX");
	sh->cameraLoc[1] = glGetUniformLocation(sh->shader, "cameraY");
	sh->cameraLoc[2] = glGetUniformLocation(sh->shader, "cameraW");
	sh->cameraLoc[3] = glGetUniformLocation(sh->shader, "cameraH");
	sh->cameraLoc[4] = glGetUniformLocation(sh->shader, "cameraFade");
#endif
}

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT && !NATIVE_VRAM_COLOURS
// A copy of a fragment shader with its "if(discardFor...) { discard; }" blanked.
internal char *NativeRenderer_WithoutDiscard(const char *source)
{
	const size_t size = strlen(source) + 1;
	char *copy = malloc(size);
	char *at;

	if (copy == NULL)
	{
		return NULL;
	}
	memcpy(copy, source, size);
	while ((at = strstr(copy, "if(discardFor")) != NULL)
	{
		memset(at, ' ', strcspn(at, "}") + 1);
	}
	return copy;
}

// A copy for blending: what the other leaves out adds nothing here, and the blend mode's factors are in it.
internal char *NativeRenderer_ForBlending(const char *source)
{
	static const char head[] = "	uniform vec2 psxBlend;\n	float kept = 1.0;\n";
	static const char tail[] = "		" FRAG_OUT " = vec4(clamp(" FRAG_OUT ".rgb, 0.0, 1.0) * (psxBlend.x * kept), psxBlend.y * kept);\n	}\n";
	const size_t size = strlen(source) + sizeof(head) + sizeof(tail);
	char *copy = malloc(size);
	char *at;

	if (copy == NULL)
	{
		return NULL;
	}
	strcpy(copy, head);
	strcat(copy, source);
	while ((at = strstr(copy, "discard; }")) != NULL)
	{
		memcpy(at, "kept=0.;", 8);
	}
	strcpy(strrchr(copy, '}'), tail);
	return copy;
}
#endif

internal void NativeRenderer_InitialisePSXShaders(void)
{
	const char *sources[4];

#if NATIVE_VRAM_COLOURS
	for (int i = 0; i < 4; i++)
	{
		sources[i] = s_colourShaders[i][NATIVE_SHADER_ANY];
	}
#else
	sources[TF_4_BIT] = gte_shader_4;
	sources[TF_8_BIT] = gte_shader_8;
	sources[TF_16_BIT] = gte_shader_16;
	sources[TF_32_BIT_RGBA] = gte_shader_32_rgba;
#endif
	for (int i = 0; i < 4; i++)
	{
		NativeRenderer_CompilePSXShader(&s_gteShaders[0][0][i], sources[i], GTE_VERTEX_SHADER);
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
		NativeRenderer_CompilePSXShader(&s_gteShaders[1][0][i], sources[i], GTE_TRACK_VERTEX_SHADER(GTE_TRACK_PAGE));
#endif
	}
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	for (int i = 0; i < 4; i++)
	{
#if NATIVE_VRAM_COLOURS
		const char *solid = s_colourShaders[i][NATIVE_SHADER_SOLID];
		const char *blend = s_colourShaders[i][NATIVE_SHADER_BLEND];
#else
		char *solid = NativeRenderer_WithoutDiscard(sources[i]);
		char *blend = NativeRenderer_ForBlending(sources[i]);
#endif

		for (int track = 0; track < 2; track++)
		{
			const char *vertexShader = track ? GTE_TRACK_VERTEX_SHADER(GTE_TRACK_PAGE) : GTE_VERTEX_SHADER;

			NativeRenderer_CompilePSXShader(&s_gteShaders[track][NATIVE_SHADER_SOLID][i], (solid != NULL) ? solid : sources[i], vertexShader);
			NativeRenderer_CompilePSXShader(&s_gteShaders[track][NATIVE_SHADER_BLEND][i], (blend != NULL) ? blend : sources[i], vertexShader);
		}
#if NATIVE_TRACK_ATLAS
		if (i == TF_16_BIT)
		{
			const char *vertexShader = GTE_TRACK_VERTEX_SHADER(GTE_ATLAS_PAGE);
			GTEShader(*shaders)[4] = s_gteShaders[NATIVE_SHADERS_ATLAS];

			NativeRenderer_CompilePSXShader(&shaders[NATIVE_SHADER_ANY][i], sources[i], vertexShader);
			NativeRenderer_CompilePSXShader(&shaders[NATIVE_SHADER_SOLID][i], (solid != NULL) ? solid : sources[i], vertexShader);
			NativeRenderer_CompilePSXShader(&shaders[NATIVE_SHADER_BLEND][i], (blend != NULL) ? blend : sources[i], vertexShader);
		}
#endif
#if !NATIVE_VRAM_COLOURS
		free(solid);
		free(blend);
#endif
	}
#endif
}

internal void NativeRenderer_InitRG8LUT(void)
{
	for (u16 y = 0; y < LUT_HEIGHT; y++)
	{
		u8 *row = rgLUT + y * (LUT_WIDTH * 4);
		for (u16 x = 0; x < LUT_WIDTH; x++)
		{
			const u16 c = (y << 8) | x;
			u8 *pixel = row + x * 4;
			pixel[0] = (u8)((c & 31) << 3);
			pixel[1] = (u8)(((c >> 5) & 31) << 3);
			pixel[2] = (u8)(((c >> 10) & 31) << 3);
			pixel[3] = (u8)(((c >> 15) & 1) << 7);
		}
	}
}

int NativeRenderer_InitialisePSX(void)
{
	SDL_memset(vram, 0, VRAM_WIDTH * VRAM_HEIGHT * sizeof(u16));
	NativeRenderer_InitRG8LUT();
	NativeRenderer_GenerateCommonTextures();
	NativeRenderer_InitialisePSXShaders();

	glDepthFunc(GL_LEQUAL);
	glEnable(GL_STENCIL_TEST);
#ifndef __vita__
	glBlendColor(0.5f, 0.5f, 0.5f, 0.25f);
#endif

	// gen framebuffer
	{
#ifdef __vita__
		GLuint depthstencil = 0;
#endif
		for (int n = 0; n < FRAME_COPY_COUNT; n++)
		{
			// make a special texture
			// it will be resized later
			glGenTextures(1, &s_frameCopies[n].texture);
			{
				glBindTexture(GL_TEXTURE_2D, s_frameCopies[n].texture);

				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

				// default to VRAM size
				glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

				glBindTexture(GL_TEXTURE_2D, 0);
			}

			glGenFramebuffers(1, &s_frameCopies[n].framebuffer);
			{
				glBindFramebuffer(GL_FRAMEBUFFER, s_frameCopies[n].framebuffer);

				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_frameCopies[n].texture, 0);
#ifndef __vita__
				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
#else
				if (n == 0)
				{
					glGenRenderbuffers(1, &depthstencil);
					glBindRenderbuffer(GL_RENDERBUFFER, depthstencil);
					glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, VRAM_WIDTH, VRAM_HEIGHT);
				}
				glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil);
#endif

				glBindFramebuffer(GL_FRAMEBUFFER, 0);
			}
		}
	}

	// gen offscreen RT
	{
		// offscreen texture render target
		glGenTextures(1, &s_offscreenRenderTexture);
		{
			glBindTexture(GL_TEXTURE_2D, s_offscreenRenderTexture);

			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

			// default to VRAM size
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

			glBindTexture(GL_TEXTURE_2D, 0);
		}

		glGenFramebuffers(1, &s_glOffscreenFramebuffer);
		{
			glBindFramebuffer(GL_FRAMEBUFFER, s_glOffscreenFramebuffer);

			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_offscreenRenderTexture, 0);
#ifndef __vita__
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
#else
			GLuint depthstencil;
			glGenRenderbuffers(1, &depthstencil);
			glBindRenderbuffer(GL_RENDERBUFFER, depthstencil);
			glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, VRAM_WIDTH, VRAM_HEIGHT);
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil);
#endif

			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	// gen VRAM textures.
	// double-buffered
	{
		int i;

		glGenTextures(VRAM_TEXTURE_COUNT, s_vramTexturesDouble);
		NativeRenderer_MarkVRAM(0, 0, VRAM_WIDTH, VRAM_HEIGHT);

		for (i = 0; i < VRAM_TEXTURE_COUNT; i++)
		{
			glBindTexture(GL_TEXTURE_2D, s_vramTexturesDouble[i]);

			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

			// set storage size
			glTexImage2D(GL_TEXTURE_2D, 0, VRAM_INTERNAL_FORMAT, VRAM_WIDTH, VRAM_HEIGHT, 0, VRAM_FORMAT, GL_UNSIGNED_BYTE, NULL);
		}

#if NATIVE_VRAM_COLOURS
		glGenTextures(VRAM_TEXTURE_COUNT, s_vramColours);
		for (i = 0; i < VRAM_TEXTURE_COUNT; i++)
		{
			glBindTexture(GL_TEXTURE_2D, s_vramColours[i]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			NativeRenderer_UpdateVRAMColours(i);
		}
#endif

		s_vramTexture = s_vramTexturesDouble[0];

		glBindTexture(GL_TEXTURE_2D, 0);

		// VRAM framebuffer for offscreen blitting to VRAM
		glGenFramebuffers(1, &s_glVramFramebuffer);
		{
			glBindFramebuffer(GL_FRAMEBUFFER, s_glVramFramebuffer);

			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_vramTexture, 0);
#ifndef __vita__
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
#else
			GLuint depthstencil;
			glGenRenderbuffers(1, &depthstencil);
			glBindRenderbuffer(GL_RENDERBUFFER, depthstencil);
			glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, VRAM_WIDTH, VRAM_HEIGHT);
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil);
#endif

			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	// gen vertex buffer and index buffer
	{
		int i;

		glGenBuffers(MAX_NUM_VERTEX_BUFFERS, s_glVertexBuffer);
#ifndef __vita__
		glGenVertexArrays(MAX_NUM_VERTEX_BUFFERS, s_glVertexArray);
#endif
		for (i = 0; i < MAX_NUM_VERTEX_BUFFERS; i++)
		{
#ifndef __vita__
			glBindVertexArray(s_glVertexArray[i]);
#endif
			glBindBuffer(GL_ARRAY_BUFFER, s_glVertexBuffer[i]);
#ifndef __vita__
			glBufferData(GL_ARRAY_BUFFER, sizeof(GrVertex) * MAX_VERTEX_BUFFER_SIZE, NULL, GL_DYNAMIC_DRAW);
#endif
		}
#ifndef __vita__
		glBindVertexArray(0);
#endif
	}

	NativeRenderer_ResetDevice();

	return 1;
}

internal void NativeRenderer_Ortho2D(float left, float right, float bottom, float top, float znear, float zfar)
{
	float a = 2.0f / (right - left);
	float b = 2.0f / (top - bottom);
	float c = 2.0f / (znear - zfar);

	float x = (left + right) / (left - right);
	float y = (bottom + top) / (bottom - top);

	// -1..1
	float z = (znear + zfar) / (znear - zfar);

	float ortho[16] = {a, 0, 0, 0, 0, b, 0, 0, 0, 0, c, 0, x, y, z, 1};

	glUniformMatrix4fv(u_projectionLoc, 1, GL_FALSE, ortho);
}

void NativeRenderer_SetupClipMode(const RECT16 *rect, const DISPENV *displayEnv, int enable)
{
	if ((displayEnv->disp.w <= 0) || (displayEnv->disp.h <= 0))
	{
		NativeRenderer_SetScissorState(0);
		return;
	}

	if ((rect->w <= 0) || (rect->h <= 0))
	{
		// NOTE(aalhendi): Retail draw-area commands define inclusive corners.
		// Collapsed areas clip all pixels; GL scissor rejects negative sizes.
		NativeRenderer_SetScissorState(enable != 0);
		if (enable)
		{
			glScissor(0, 0, 0, 0);
		}
		return;
	}

	// [A] isinterlaced dirty hack for widescreen
	const bool scissorOn = enable && (displayEnv->isinter || (rect->x - displayEnv->disp.x > 0 || rect->y - displayEnv->disp.y > 0 ||
	                                                          rect->w < displayEnv->disp.w || rect->h < displayEnv->disp.h));

	NativeRenderer_SetScissorState(scissorOn);

	if (!scissorOn)
	{
		return;
	}

	const float emuScreenAspect = 1.0f;

	const float psxScreenWInv = 1.0f / (float)displayEnv->disp.w;
	const float psxScreenHInv = 1.0f / (float)displayEnv->disp.h;

	// first map to 0..1
	float clipRectX = (float)(rect->x - displayEnv->disp.x) * psxScreenWInv;
	float clipRectY = (float)(rect->y - displayEnv->disp.y) * psxScreenHInv;
	float clipRectW = (float)(rect->w) * psxScreenWInv;
	float clipRectH = (float)(rect->h) * psxScreenHInv;

	// then map to screen
	{
		clipRectX -= 0.5f;

		clipRectX *= emuScreenAspect;
		clipRectW *= emuScreenAspect;

		clipRectX += 0.5f;
	}

	// adjust scissor rectangle by the backbuffer size (window dimensions)
	const float viewportX = (float)s_presentViewport.x;
	const float viewportY = (float)s_presentViewport.y;
	const float viewportW = (float)s_presentViewport.w;
	const float viewportH = (float)s_presentViewport.h;
	const float flipOffset = viewportY + viewportH - clipRectH * viewportH;
	const float crx = viewportX + clipRectX * viewportW;
	const float cry = clipRectY * viewportH;
	const float crw = clipRectW * viewportW;
	const float crh = clipRectH * viewportH;

	glScissor(crx, flipOffset - cry, crw, crh);
}

internal void NativeRenderer_SetShader(const ShaderID shader)
{
	if (s_previousShader != shader)
	{
		glUseProgram(shader);

		s_previousShader = shader;
	}
}


void NativeRenderer_SetTexture(TextureID texture, TexFormat texFormat)
{
	const GTEShader *sh = &s_gteShaderSet[texFormat];
	const GLint texLoc = sh->texLoc;
	const GLint lutLoc = sh->lutLoc;

	NativeRenderer_SetShader(sh->shader);
	u_bilinearFilterLoc = sh->bilinearFilterLoc;
	u_projectionLoc = sh->projectionLoc;
	u_texelSizeLoc = (texFormat == TF_32_BIT_RGBA) ? sh->texelSizeLoc : -1;
	u_psxSemiTransPassLoc = sh->psxSemiTransPassLoc;
	u_psxDrawMaskSetLoc = sh->psxDrawMaskSetLoc;
	u_psxTextureOutputStpLoc = sh->psxTextureOutputStpLoc;
	s_psxBlendLoc = sh->psxBlendLoc;
	s_psxKeptLoc = sh->psxKeptLoc;
	s_screenLoc = sh->screenLoc;

	if (g_dbg_texturelessMode)
	{
		texture = s_whiteTexture;
	}

	if (texLoc >= 0)
	{
		glUniform1i(texLoc, 0);
	}
	if (lutLoc >= 0)
	{
		glUniform1i(lutLoc, 1);
	}
	if (u_bilinearFilterLoc >= 0)
	{
		glUniform1i(u_bilinearFilterLoc, g_cfg_bilinearFiltering);
	}
	NativeRenderer_SetPSXTextureSemiTransPass(0);

	if (s_lastBoundTexture == texture)
	{
		return;
	}

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);

	glActiveTexture(GL_TEXTURE1);
#if NATIVE_VRAM_COLOURS
	// What has no texture is drawn with the white one.
	// A picture of the screen is only read as colours.
	glBindTexture(GL_TEXTURE_2D, (texture == s_feedbackTexture) ? texture : (texture == s_vramTexture) ? s_vramColours[s_vramTextureIndex] : ((texture == s_trackAtlas) ? texture : s_whiteTexture));
#else
	glBindTexture(GL_TEXTURE_2D, s_rgLutTexture);
#endif

	glActiveTexture(GL_TEXTURE0);

	s_lastBoundTexture = texture;
}

void NativeRenderer_SetOverrideTextureSize(int width, int height)
{
	if (u_texelSizeLoc == -1)
	{
		return;
	}

	float vec[] = {1.0f / (float)width, 1.0f / (float)height};
	glUniform2fv(u_texelSizeLoc, 1, vec);
}

void NativeRenderer_SetPSXTextureSemiTransPass(int pass)
{
	if (u_psxSemiTransPassLoc >= 0)
	{
		glUniform1i(u_psxSemiTransPassLoc, pass);
	}
	if (s_psxKeptLoc >= 0)
	{
		// All that show, those without the STP bit, those with it.
		glUniform2f(s_psxKeptLoc, (pass == 2) ? 0.0f : 1.0f, (pass == 0) ? 0.0f : ((pass == 1) ? -1.0f : 1.0f));
	}
}

void NativeRenderer_SetPSXTextureOutputSTP(int enabled)
{
	if (u_psxTextureOutputStpLoc >= 0)
	{
		glUniform1i(u_psxTextureOutputStpLoc, enabled);
	}
}

void NativeRenderer_SetPSXDrawMaskSet(int maskSet)
{
	if (u_psxDrawMaskSetLoc >= 0)
	{
		glUniform1i(u_psxDrawMaskSetLoc, maskSet);
	}
}

internal void NativeRenderer_DestroyTexture(TextureID texture)
{
	if (texture == (TextureID)-1)
	{
		return;
	}

	glDeleteTextures(1, &texture);
}

internal u16 NativeRenderer_PackRGB24ToPSX15(u8 r, u8 g, u8 b)
{
	return (u16)(((r >> 3) & 0x1f) | (((g >> 3) & 0x1f) << 5) | (((b >> 3) & 0x1f) << 10));
}

internal float NativeRenderer_PSXColorComponentFloat(u8 value)
{
	const u8 psx8 = (u8)((value >> 3) << 3);
	return (float)psx8 / 255.0f;
}

void NativeRenderer_ClearVRAM(int x, int y, int w, int h, u8 r, u8 g, u8 b)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		const RECT16 *fb = &s_frameCopies[i].rect;

		if ((x <= fb->x) && (y <= fb->y) && ((x + w) >= (fb->x + fb->w)) && ((y + h) >= (fb->y + fb->h)))
		{
			s_frameCopies[i].lazy = 0; // all of it goes
		}
		else if (s_frameCopies[i].lazy && (s_frameCopies[i].clearCount < FRAME_COPY_CLEARS) && (x >= fb->x) && (y >= fb->y) &&
		         ((x + w) <= (fb->x + fb->w)) && ((y + h) <= (fb->y + fb->h)))
		{
			const int n = s_frameCopies[i].clearCount++;

			s_frameCopies[i].clears[n].rect.x = x;
			s_frameCopies[i].clears[n].rect.y = y;
			s_frameCopies[i].clears[n].rect.w = w;
			s_frameCopies[i].clears[n].rect.h = h;
			s_frameCopies[i].clears[n].color = NativeRenderer_PackRGB24ToPSX15(r, g, b);
			return;
		}
	}
	NativeRenderer_NeedFrameCopies(x, y, w, h);
	s_vramNeedsUpdate = 1;
	NativeRenderer_MarkVRAM(x, y, w, h);

	u16 *dst = vram + x + y * VRAM_WIDTH;
	const u16 color = NativeRenderer_PackRGB24ToPSX15(r, g, b);

	if (x + w > VRAM_WIDTH)
	{
		w = VRAM_WIDTH - x;
	}

	if (y + h > VRAM_HEIGHT)
	{
		h = VRAM_HEIGHT - y;
	}

	// clear VRAM region with given color
	for (int i = 0; i < h; i++)
	{
		u16 *tmp = dst;

		for (int j = 0; j < w; j++)
		{
			*tmp++ = color;
		}

		dst += VRAM_WIDTH;
	}
}

void NativeRenderer_Clear(int x, int y, int w, int h, u8 r, u8 g, u8 b)
{
	if ((w <= 0) || (h <= 0) || (g_windowWidth <= 0) || (g_windowHeight <= 0))
	{
		return;
	}

	int displayX = activeDispEnv.disp.x;
	int displayY = activeDispEnv.disp.y;
	int displayW = activeDispEnv.disp.w;
	int displayH = activeDispEnv.disp.h;

	if ((displayW <= 0) || (displayH <= 0))
	{
		displayX = activeDrawEnv.clip.x;
		displayY = activeDrawEnv.clip.y;
		displayW = activeDrawEnv.clip.w;
		displayH = activeDrawEnv.clip.h;
	}

	if ((displayW <= 0) || (displayH <= 0))
	{
		return;
	}

	const int clearRight = x + w;
	const int clearBottom = y + h;
	const int displayRight = displayX + displayW;
	const int displayBottom = displayY + displayH;

	const int overlapX = x > displayX ? x : displayX;
	const int overlapY = y > displayY ? y : displayY;
	const int overlapRight = clearRight < displayRight ? clearRight : displayRight;
	const int overlapBottom = clearBottom < displayBottom ? clearBottom : displayBottom;

	if ((overlapRight <= overlapX) || (overlapBottom <= overlapY))
	{
		return;
	}

	const int relX = overlapX - displayX;
	const int relY = overlapY - displayY;
	const int relRight = overlapRight - displayX;
	const int relBottom = overlapBottom - displayY;

	const int scissorX = s_presentViewport.x + (relX * s_presentViewport.w) / displayW;
	const int scissorRight = s_presentViewport.x + (relRight * s_presentViewport.w + displayW - 1) / displayW;
	const int scissorTop = (relY * s_presentViewport.h) / displayH;
	const int scissorBottom = (relBottom * s_presentViewport.h + displayH - 1) / displayH;
	const int scissorW = scissorRight - scissorX;
	const int scissorH = scissorBottom - scissorTop;

	if ((scissorW <= 0) || (scissorH <= 0))
	{
		return;
	}

	GLint previousScissorBox[4];
	const GLboolean previousScissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);

	s_framebufferNeedsUpdate = 1;

	glEnable(GL_SCISSOR_TEST);
	glScissor(scissorX, s_presentViewport.y + s_presentViewport.h - scissorBottom, scissorW, scissorH);
	glClearColor(NativeRenderer_PSXColorComponentFloat(r), NativeRenderer_PSXColorComponentFloat(g), NativeRenderer_PSXColorComponentFloat(b), 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	if (previousScissorEnabled)
	{
		glEnable(GL_SCISSOR_TEST);
		glScissor(previousScissorBox[0], previousScissorBox[1], previousScissorBox[2], previousScissorBox[3]);
	}
	else
	{
		glDisable(GL_SCISSOR_TEST);
	}

	s_previousScissorState = previousScissorEnabled ? 1 : 0;
}

void NativeRenderer_SaveVRAM(const char *outputFileName, int x, int y, int width, int height, int bReadFromFrameBuffer)
{
#define FLIP_Y (VRAM_HEIGHT - i - 1)

	(void)x;
	(void)y;
	(void)bReadFromFrameBuffer;

	FILE *fp = fopen(outputFileName, "wb");
	if (fp == NULL)
	{
		return;
	}

	u8 TGAheader[12] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	u8 header[6];
	header[0] = (width % 256);
	header[1] = (width / 256);
	header[2] = (height % 256);
	header[3] = (height / 256);
	header[4] = 16;
	header[5] = 0;

	fwrite(TGAheader, sizeof(u8), 12, fp);
	fwrite(header, sizeof(u8), 6, fp);

	for (int i = 0; i < VRAM_HEIGHT; i++)
	{
		fwrite(vram + VRAM_WIDTH * FLIP_Y, sizeof(u16), VRAM_WIDTH, fp);
	}

	fclose(fp);

#undef FLIP_Y
}

internal void NativeRenderer_CopyRGBAFramebufferToVRAM(u32 *src, int x, int y, int w, int h, int update_vram, int flip_y)
{
	assert(x >= 0);
	assert(y >= 0);
	assert(x + w <= VRAM_WIDTH);
	assert(y + h <= VRAM_HEIGHT);

	u16 *fb = (u16 *)malloc(w * h * sizeof(u16));
	u32 *data_src = (u32 *)src;
	u16 *data_dst = (u16 *)fb;

	for (int i = 0; i < h; i++)
	{
		for (int j = 0; j < w; j++)
		{
			u32 c = *data_src++;

			u8 r = ((c >> 3) & 0x1F);
			u8 g = ((c >> 11) & 0x1F);
			u8 b = ((c >> 19) & 0x1F);
			// NOTE(aalhendi): framebuffer alpha carries the PS1 E6 mask/STP bit.
			u8 a = (c >> 31) & 1;

			*data_dst++ = r | (g << 5) | (b << 10) | (a << 15);
		}
	}

	u16 *ptr = (u16 *)vram + VRAM_WIDTH * y + x;

	for (int fy = 0; fy < h; fy++)
	{
		int py = flip_y ? (h - fy - 1) : fy;
		u16 *fb_ptr = fb + (h * py / h) * w;

		for (int fx = 0; fx < w; fx++)
		{
			ptr[fx] = fb_ptr[w * fx / w];
		}

		ptr += VRAM_WIDTH;
	}

	free(fb);
	NativeRenderer_MarkVRAM(x, y, w, h);

	if (update_vram)
	{
		s_vramNeedsUpdate = 1;
	}
}

void NativeRenderer_ReadFramebufferDataToVRAM(void)
{
	int x, y, w, h;
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	// The finished frame waits for whoever needs it (NativeRenderer_NeedFrameCopies).
	s_framebufferNeedsUpdate = 0;
#endif
	if (!s_framebufferNeedsUpdate)
	{
		return;
	}

	s_framebufferNeedsUpdate = 0;

	x = s_frameCopies[s_lastFrameCopy].rect.x;
	y = s_frameCopies[s_lastFrameCopy].rect.y;
	w = s_frameCopies[s_lastFrameCopy].rect.w;
	h = s_frameCopies[s_lastFrameCopy].rect.h;

	if (w <= 0 || h <= 0)
	{
		return;
	}

	u32 *pixels = (u32 *)malloc((size_t)w * (size_t)h * sizeof(u32));
	if (pixels != NULL)
	{
		glBindTexture(GL_TEXTURE_2D, s_frameCopies[s_lastFrameCopy].texture);
		// NOTE(aalhendi): DrawSync can be called immediately before screen-copy
		// effects sample PS1 VRAM. A delayed readback replays an older frame
		// into VRAM and turns clock/idle blur into flicker; use the latest
		// framebuffer texture here.
#ifndef __vita__
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
#else
		void *tex_data = vglGetTexDataPointer(GL_TEXTURE_2D);
		memcpy(pixels, tex_data, w * h * sizeof(u32));
#endif
		glBindTexture(GL_TEXTURE_2D, 0);
		// NOTE(aalhendi): Keep the CPU-side VRAM mirror packed like PS1 VRAM.
		// Host texture bindings are invalid after this direct GL texture read.
		NativeRenderer_CopyRGBAFramebufferToVRAM(pixels, x, y, w, h, 1, 0);
#ifdef CTR_INTERNAL
		// Rendered-frame content entering the mirror: the PC-only writer the
		// 3DS lacks entirely (its renderer never reads the PICA target back).
		NativeVramTrace_Op("FBREAD", x, y, w, h, -1, -1);
#endif
		s_lastBoundTexture = (TextureID)-1;

		free(pixels);
	}
}

void NativeRenderer_DiscardFramebufferReadback(void)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		s_frameCopies[i].lazy = 0;
	}
	s_framebufferNeedsUpdate = 0;
}

internal int NativeRenderer_RectEquals(const RECT16 *a, const RECT16 *b)
{
	return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
}

internal void NativeRenderer_FlushOffscreenToVRAM(void)
{
	if (s_previousOffscreen.w <= 0 || s_previousOffscreen.h <= 0)
	{
		return;
	}

	glBindFramebuffer(GL_FRAMEBUFFER, s_glVramFramebuffer);

	// rebind texture
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_vramTexture, 0);

	// setup draw and read framebuffers
	glBindFramebuffer(GL_READ_FRAMEBUFFER, s_glOffscreenFramebuffer); // source is offscreen render target
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_glVramFramebuffer);

	glBlitFramebuffer(0, 0, s_previousOffscreen.w, s_previousOffscreen.h, s_previousOffscreen.x, s_previousOffscreen.y + s_previousOffscreen.h,
	                  s_previousOffscreen.x + s_previousOffscreen.w, s_previousOffscreen.y, GL_COLOR_BUFFER_BIT, GL_NEAREST);

	// done, unbind
	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	// copy rendering results to the CPU-side PSX VRAM mirror
	{
		u32 *pixels = (u32 *)malloc((size_t)s_previousOffscreen.w * (size_t)s_previousOffscreen.h * sizeof(u32));
		if (pixels == NULL)
		{
			return;
		}

		glBindTexture(GL_TEXTURE_2D, s_offscreenRenderTexture);
#ifndef __vita__
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
#else
		void *tex_data = vglGetTexDataPointer(GL_TEXTURE_2D);
		memcpy(pixels, tex_data, (size_t)s_previousOffscreen.w * (size_t)s_previousOffscreen.h * sizeof(u32));
#endif
		glBindTexture(GL_TEXTURE_2D, s_lastBoundTexture != (TextureID)-1 ? s_lastBoundTexture : 0);

		NativeRenderer_CopyRGBAFramebufferToVRAM(pixels, s_previousOffscreen.x, s_previousOffscreen.y, s_previousOffscreen.w, s_previousOffscreen.h, 0, 1);
		free(pixels);
	}
}

internal void NativeRenderer_SetScissorState(int enable)
{
	if (s_previousScissorState == enable)
	{
		return;
	}

	if (s_previousScissorState)
	{
		glDisable(GL_SCISSOR_TEST);
	}
	else
	{
		glEnable(GL_SCISSOR_TEST);
	}
	s_previousScissorState = enable;
}

void NativeRenderer_SetOffscreenState(const RECT16 *offscreenRect, const DISPENV *displayEnv, int enable)
{
	const int sameOffscreenRect = NativeRenderer_RectEquals(&s_previousOffscreen, offscreenRect);

	if (enable)
	{
		// setup render target viewport
		NativeRenderer_Ortho2D(0, offscreenRect->w, offscreenRect->h, 0, -1.0f, 1.0f);
		if (s_screenLoc >= 0)
		{
			glUniform2f(s_screenLoc, 0.0f, 0.0f);
		}
	}
	else
	{
		// setup default viewport
		const int displayW = displayEnv->disp.w > 0 ? displayEnv->disp.w : 1;
		const int displayH = displayEnv->disp.h > 0 ? displayEnv->disp.h : 1;
		NativeRenderer_Ortho2D(0, displayW, displayH, 0, -1.0f, 1.0f);
		if (s_screenLoc >= 0)
		{
			glUniform2f(s_screenLoc, (float)s_presentViewport.w * 0.5f, (float)s_presentViewport.h * 0.5f);
		}
	}

	if (enable && s_previousOffscreenState && sameOffscreenRect)
	{
		return;
	}

	if (enable)
	{
		if (s_previousOffscreenState)
		{
			NativeRenderer_FlushOffscreenToVRAM();
#ifdef CTR_INTERNAL
			// Rect changed while offscreen: the flush above ended the prior
			// accumulation (s_previousOffscreen still holds its rect here).
			NativeOffscreenCapture_OnFlush(&s_previousOffscreen);
#endif
		}

		s_previousOffscreenState = 1;
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
		NativeRenderer_ApplyDepth();
#endif

		// set storage size first
		if (s_previousOffscreen.w != offscreenRect->w || s_previousOffscreen.h != offscreenRect->h)
		{
			glBindTexture(GL_TEXTURE_2D, s_offscreenRenderTexture);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, offscreenRect->w, offscreenRect->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glBindTexture(GL_TEXTURE_2D, 0);
		}

		s_previousOffscreen = *offscreenRect;

		NativeRenderer_SetViewPort(0, 0, offscreenRect->w, offscreenRect->h);
		glBindFramebuffer(GL_FRAMEBUFFER, s_glOffscreenFramebuffer);

		// clear it out
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);

#ifdef CTR_INTERNAL
		// New accumulation begins; the mirror still holds pre-session bytes
		// (this FBO flushes back only at disable/rect-change).
		NativeOffscreenCapture_OnBegin(offscreenRect);
#endif
	}
	else
	{
		if (!s_previousOffscreenState)
		{
			return;
		}

		s_previousOffscreenState = 0;
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
		NativeRenderer_ApplyDepth();
#endif

		NativeRenderer_FlushOffscreenToVRAM();
		NativeRenderer_SetViewPort(s_presentViewport.x, s_presentViewport.y, s_presentViewport.w, s_presentViewport.h);
#ifdef CTR_INTERNAL
		NativeOffscreenCapture_OnFlush(&s_previousOffscreen);
#endif
	}
}

internal void NativeRenderer_FrameCopyToVRAM(const struct FrameCopy *copy, int masked);
internal struct FrameCopy *NativeRenderer_CopyFrame(int x, int y, int w, int h);

internal int NativeRenderer_FrameCopyWaits(const struct FrameCopy *copy, int x, int y, int w, int h)
{
	return copy->lazy && (x < (copy->rect.x + copy->rect.w)) && (copy->rect.x < (x + w)) && (y < (copy->rect.y + copy->rect.h)) &&
	       (copy->rect.y < (y + h));
}

int NativeRenderer_WaitingFrameCopies(int x, int y, int w, int h)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		if (NativeRenderer_FrameCopyWaits(&s_frameCopies[i], x, y, w, h))
		{
			return 1;
		}
	}
	return 0;
}

/*
 * The finished frames go back into the PS1 VRAM only when something wants them from there: reading each one back and
 * sending the whole VRAM again took half of a frame on the Vita. The copy on the GPU is made each frame.
 */
void NativeRenderer_NeedFrameCopies(int x, int y, int w, int h)
{
	NativeRenderer_NeedFrameCopiesMasked(x, y, w, h, 0);
}

// Masked: with the mask bit of each pixel set (NativeRenderer_FinishedFrameTexture).
void NativeRenderer_NeedFrameCopiesMasked(int x, int y, int w, int h, int masked)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		struct FrameCopy *copy = &s_frameCopies[i];

		if (NativeRenderer_FrameCopyWaits(copy, x, y, w, h))
		{
			copy->lazy = 0;
#ifdef __vita__
			glFinish();
#endif
			NativeRenderer_FrameCopyToVRAM(copy, masked);
		}
	}
}

void NativeRenderer_StoreFrameBuffer(int x, int y, int w, int h)
{
	struct FrameCopy *copy = NativeRenderer_CopyFrame(x, y, w, h);

	NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_STORE);
#ifdef __vita__
	glFinish();
#endif
	NativeRenderer_FrameCopyToVRAM(copy, 0);
	NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_STORE);
}

#if NATIVE_VRAM_COLOURS
/*
 * The picture so far as a texture with the VRAM's layout, for 16-bit faces that read the page they are drawn on. Nothing
 * leaves the GPU: through the VRAM each of them took the Vita some 30 ms.
 */
internal void NativeRenderer_BlitFeedback(GLuint from, int x0, int y0, int x1, int y1, int x, int y, int w, int h, int masked)
{
	if (s_feedbackTexture == 0)
	{
		glGenTextures(1, &s_feedbackTexture);
		glBindTexture(GL_TEXTURE_2D, s_feedbackTexture);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glGenFramebuffers(1, &s_feedbackFramebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, s_feedbackFramebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_feedbackTexture, 0);
	}
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_BLIT);
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_feedbackFramebuffer);
	glBlitFramebuffer(x0, y0, x1, y1, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, s_feedbackTexture);
#ifdef __vita__
	{
		extern void Vita_GlAlphaIsOne(int one);
		Vita_GlAlphaIsOne(masked);
	}
#else
	glTexParameteri(GL_TEXTURE_2D, 0x8E45 /* GL_TEXTURE_SWIZZLE_A, not in every header */, masked ? GL_ONE : GL_ALPHA);
#endif
	s_previousScissorState = 0;
	s_lastBoundTexture = (TextureID)-1;
	NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_BLIT);
}

TextureID NativeRenderer_FeedbackTexture(int x, int y, int w, int h)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		if ((s_frameCopies[i].rect.x == x) && (s_frameCopies[i].rect.y == y))
		{
			s_frameCopies[i].inPicture = 0;
		}
	}
	// GL's rows go up, the VRAM's down.
	NativeRenderer_BlitFeedback(0, s_presentViewport.x, s_presentViewport.y + s_presentViewport.h, s_presentViewport.x + s_presentViewport.w,
	                            s_presentViewport.y, x, y, w, h, 0);
	return s_feedbackTexture;
}

/*
 * The same for a finished frame that the VRAM does not have yet (the clock's blur). 0 = it is not one, or not all of it.
 * Its mask bits are all set, as the PS1 has them: the white flash sets them and each blurred frame hands them on. The
 * screen here does not keep them (NATIVE_SHADER_BLEND), and without them a pixel would be the old one, not half of it.
 */
TextureID NativeRenderer_FinishedFrameTexture(int x, int y, int w, int h)
{
	for (int i = 0; i < FRAME_COPY_COUNT; i++)
	{
		struct FrameCopy *copy = &s_frameCopies[i];

		if (copy->lazy && (copy->clearCount == 0) && (x >= copy->rect.x) && (y >= copy->rect.y) && ((x + w) <= (copy->rect.x + copy->rect.w)) &&
		    ((y + h) <= (copy->rect.y + copy->rect.h)))
		{
			if (!copy->inPicture)
			{
				NativeRenderer_BlitFeedback(copy->framebuffer, 0, 0, copy->rect.w, copy->rect.h, copy->rect.x, copy->rect.y, copy->rect.w,
				                            copy->rect.h, 1);
				copy->inPicture = 1;
			}
			return s_feedbackTexture;
		}
	}
	return 0;
}
#else
TextureID NativeRenderer_FeedbackTexture(int x, int y, int w, int h)
{
	NativeRenderer_StoreFrameBuffer(x, y, w, h);
	return NativeRenderer_GetVRAMTexture();
}
#endif

// The end of a frame.
void NativeRenderer_StoreFinishedFrame(int x, int y, int w, int h)
{
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	NativeRenderer_CopyFrame(x, y, w, h)->lazy = 1;
#else
	NativeRenderer_StoreFrameBuffer(x, y, w, h);
#endif
}

// The screen into the texture of its place in VRAM.
internal struct FrameCopy *NativeRenderer_CopyFrame(int x, int y, int w, int h)
{
	struct FrameCopy *copy;

	if ((s_frameCopies[s_lastFrameCopy].rect.x != x) || (s_frameCopies[s_lastFrameCopy].rect.y != y))
	{
		s_lastFrameCopy = (s_lastFrameCopy + 1) % FRAME_COPY_COUNT;
	}
	copy = &s_frameCopies[s_lastFrameCopy];
	if ((copy->rect.x != x) || (copy->rect.y != y))
	{
		// a third place
		NativeRenderer_NeedFrameCopies(copy->rect.x, copy->rect.y, copy->rect.w, copy->rect.h);
	}
	copy->lazy = 0;
	copy->inPicture = 0;
	copy->clearCount = 0;

	NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_STORE);
	// set storage size first
	if (copy->rect.w != w || copy->rect.h != h)
	{
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_RESIZE);
		glBindTexture(GL_TEXTURE_2D, copy->texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glBindTexture(GL_TEXTURE_2D, 0);
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_RESIZE);
	}

	copy->rect.x = x;
	copy->rect.y = y;
	copy->rect.w = w;
	copy->rect.h = h;

	glBindFramebuffer(GL_FRAMEBUFFER, copy->framebuffer);

	// before drawing set source and target
	{
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_BLIT);
		// setup draw and read framebuffers
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0); // source is backbuffer
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy->framebuffer);

		glBlitFramebuffer(s_presentViewport.x, s_presentViewport.y, s_presentViewport.x + s_presentViewport.w, s_presentViewport.y + s_presentViewport.h, 0,
		                  h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);

		// done, unbind
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_BLIT);
	}

	// after drawing
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_FLUSH);
#ifndef __vita__
	glFlush();
#endif
	NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_FLUSH);
	NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_STORE);
	return copy;
}

// Into the CPU's VRAM and its texture.
internal void NativeRenderer_FrameCopyToVRAM(const struct FrameCopy *copy, int masked)
{
	const int x = copy->rect.x, y = copy->rect.y, w = copy->rect.w, h = copy->rect.h;

	NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_ALLOC);
	u32 *pixels = (u32 *)malloc((size_t)w * (size_t)h * sizeof(u32));
	NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_ALLOC);
	if (pixels != NULL)
	{
		// NOTE(aalhendi): Screen-feedback effects sample PS1 VRAM as packed
		// 16-bit pixels. Do not leave the VRAM texture in host RGBA form here;
		// pack the copied framebuffer synchronously before the next primitive
		// can sample it.
		glBindTexture(GL_TEXTURE_2D, copy->texture);
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_READBACK);
#ifndef __vita__
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
#else
		void *tex_data = vglGetTexDataPointer(GL_TEXTURE_2D);
		memcpy(pixels, tex_data, (size_t)w * (size_t)h * sizeof(u32));
#endif
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_READBACK);
		glBindTexture(GL_TEXTURE_2D, 0);

		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_PACK);
		if (masked)
		{
			for (int i = 0; i < (w * h); i++)
			{
				pixels[i] |= 0xFF000000u;
			}
		}
		NativeRenderer_CopyRGBAFramebufferToVRAM(pixels, x, y, w, h, 1, 0);
		for (int i = 0; i < copy->clearCount; i++)
		{
			const RECT16 *rect = &copy->clears[i].rect;

			for (int row = rect->y; row < (rect->y + rect->h); row++)
			{
				for (int column = rect->x; column < (rect->x + rect->w); column++)
				{
					vram[(row * VRAM_WIDTH) + column] = copy->clears[i].color;
				}
			}
		}
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_PACK);
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_VRAM_UPLOAD);
		NativeRenderer_UpdateVRAM();
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_VRAM_UPLOAD);
		s_lastBoundTexture = -1;

		free(pixels);
	}
}

void NativeRenderer_CopyVRAM(u16 *src, int x, int y, int w, int h, int dst_x, int dst_y)
{
	NativeRenderer_NeedFrameCopies(dst_x, dst_y, w, h);
	if (!src)
	{
		NativeRenderer_NeedFrameCopies(x, y, w, h);
	}
	s_vramNeedsUpdate = 1;
	NativeRenderer_MarkVRAM(dst_x, dst_y, w, h);

	int stride = w;

	if (!src)
	{
		// NOTE(aalhendi): MoveImage copies from PS1 VRAM. If native has a pending
		// host framebuffer readback, pull it into the CPU VRAM mirror before the
		// copy. Do not schedule a later readback here; boot TIM display moves are
		// immediately followed by DrawSync, and a deferred black backbuffer read can
		// wipe the copied splash page.
		NativeRenderer_ReadFramebufferDataToVRAM();
		src = vram;
		stride = VRAM_WIDTH;
	}

	src += x + y * stride;

	u16 *dst = vram + dst_x + dst_y * VRAM_WIDTH;

	for (int i = 0; i < h; i++)
	{
		SDL_memcpy(dst, src, w * sizeof(u16));
		dst += VRAM_WIDTH;
		src += stride;
	}
}

void NativeRenderer_ReadVRAM(u16 *dst, int x, int y, int dst_w, int dst_h)
{
	NativeRenderer_NeedFrameCopies(x, y, dst_w, dst_h);
	u16 *src = vram + x + VRAM_WIDTH * y;

	for (int i = 0; i < dst_h; i++)
	{
		SDL_memcpy(dst, src, dst_w * sizeof(u16));
		dst += dst_w;
		src += VRAM_WIDTH;
	}
}

int NativeRenderer_GetVRAMStateSize(void)
{
	return (int)sizeof(vram);
}

int NativeRenderer_CaptureVRAMState(void *dst, int dstSize)
{
	if ((dst == NULL) || (dstSize < (int)sizeof(vram)))
	{
		return 0;
	}

	// NOTE(aalhendi): Save-states own the CPU-side PSX VRAM mirror, not GL
	// textures. Pull pending framebuffer copies into the mirror first.
	NativeRenderer_NeedFrameCopies(0, 0, VRAM_WIDTH, VRAM_HEIGHT);
	NativeRenderer_ReadFramebufferDataToVRAM();
	SDL_memcpy(dst, vram, sizeof(vram));
	return 1;
}

#ifdef CTR_INTERNAL
/*
 * --vram-capture <file> [--vram-capture-vblank N]: dump the CPU-side PSX VRAM
 * mirror (via CaptureVRAMState) to a raw 1024x512xu16-LE file at vblank N,
 * then exit. Same format as the 3DS debug capture's vramdump.bin (dumpreq `capture`), so
 * one host-side reader handles both -- built for PC-vs-3DS same-scene VRAM diffs,
 * since texture mapping is established at load time and reshuffles per
 * reload.
 */
#define VRAM_CAPTURE_MAX_VBLANKS 8

global_variable char s_vramCapturePath[260];
global_variable int s_vramCaptureVblankList[VRAM_CAPTURE_MAX_VBLANKS];
global_variable int s_vramCaptureVblankCount = 0;
global_variable int s_vramCaptureVblankIndex = 0;
global_variable int s_vramCaptureVblanks = 0;

int NativeRenderer_VramCaptureConfigureFromArgs(int argc, char **argv)
{
	const char *path = NULL;
	const char *vblank = NULL;

	for (int i = 1; (i + 1) < argc; i++)
	{
		if (strcmp(argv[i], "--vram-capture") == 0)
		{
			path = argv[i + 1];
		}
		else if (strcmp(argv[i], "--vram-capture-vblank") == 0)
		{
			vblank = argv[i + 1];
		}
	}

	if (path == NULL)
	{
		return 0;
	}

	snprintf(s_vramCapturePath, sizeof(s_vramCapturePath), "%s", path);

	// Comma-separated ascending vblank list ("3000,3060"): several dumps from
	// ONE run. Cross-run capture pairs lean on boot determinism; a same-run
	// pair does not, which is what the static-cell subtraction method wants.
	if (vblank == NULL)
	{
		s_vramCaptureVblankList[s_vramCaptureVblankCount++] = 1800;
	}
	else
	{
		const char *cursor = vblank;

		while ((s_vramCaptureVblankCount < VRAM_CAPTURE_MAX_VBLANKS) && (*cursor != '\0'))
		{
			int value = atoi(cursor);

			if (value < 1)
			{
				value = 1;
			}
			if ((s_vramCaptureVblankCount > 0) && (value <= s_vramCaptureVblankList[s_vramCaptureVblankCount - 1]))
			{
				Platform_LogWarn("[CTR VramCapture] vblank list must ascend, ignoring %d\n", value);
			}
			else
			{
				s_vramCaptureVblankList[s_vramCaptureVblankCount++] = value;
			}

			cursor = strchr(cursor, ',');
			if (cursor == NULL)
			{
				break;
			}
			cursor++;
		}
	}

	for (int i = 0; i < s_vramCaptureVblankCount; i++)
	{
		Platform_Log("[CTR VramCapture] will dump VRAM to %s at vblank %d\n", s_vramCapturePath, s_vramCaptureVblankList[i]);
	}
	return 0;
}

void NativeRenderer_VramCaptureTick(void)
{
	void *blob;
	FILE *f;
	char path[300];
	const int size = (int)sizeof(vram);

	if (s_vramCaptureVblankIndex >= s_vramCaptureVblankCount)
	{
		return;
	}

	s_vramCaptureVblanks++;
	if (s_vramCaptureVblanks < s_vramCaptureVblankList[s_vramCaptureVblankIndex])
	{
		return;
	}

	// One target vblank: exact requested path (existing tooling). Several:
	// suffix each with its vblank so the set self-identifies.
	if (s_vramCaptureVblankCount == 1)
	{
		snprintf(path, sizeof(path), "%s", s_vramCapturePath);
	}
	else
	{
		snprintf(path, sizeof(path), "%s.%d", s_vramCapturePath, s_vramCaptureVblankList[s_vramCaptureVblankIndex]);
	}
	s_vramCaptureVblankIndex++;

	blob = malloc((size_t)size);
	if (blob == NULL)
	{
		return;
	}
	NativeRenderer_CaptureVRAMState(blob, size);
	f = fopen(path, "wb");
	if (f != NULL)
	{
		fwrite(blob, 1, (size_t)size, f);
		fclose(f);
		Platform_Log("[CTR VramCapture] dumped %d bytes to %s\n", size, path);
	}
	else
	{
		Platform_LogWarn("[CTR VramCapture] FAILED to open %s\n", path);
	}
	free(blob);

	if (s_vramCaptureVblankIndex >= s_vramCaptureVblankCount)
	{
		Platform_LogFlush();
		exit(0);
	}
}
#endif /* CTR_INTERNAL */

int NativeRenderer_RestoreVRAMState(const void *src, int srcSize)
{
	local_persist const RECT16 zeroRect = {0, 0, 0, 0};

	if ((src == NULL) || (srcSize < (int)sizeof(vram)))
	{
		return 0;
	}

	SDL_memcpy(vram, src, sizeof(vram));
	// NOTE(aalhendi): Restored VRAM is authoritative PSX state. Host GL caches
	// are rebuildable, so mark the texture dirty and drop stale bindings.
	s_vramNeedsUpdate = 1;
	NativeRenderer_MarkVRAM(0, 0, VRAM_WIDTH, VRAM_HEIGHT);
	s_framebufferNeedsUpdate = 0;
	NativeRenderer_DiscardFramebufferReadback();
	s_previousOffscreen = zeroRect;
	s_previousOffscreenState = 0;
	s_previousShader = (ShaderID)-1;
	s_lastBoundTexture = (TextureID)-1;
	return 1;
}

// The cells that the bound texture (number `index`) lacks.
internal void NativeRenderer_UploadVRAM(int index)
{
	u16 *dirty = s_vramDirty[index];
#ifdef __vita__
	// Straight into the texture's memory, unless the GPU may still be reading it.
	u8 *texture = ((s_swapCount - s_vramTextureUsed[index]) >= 3u) ? (u8 *)vglGetTexDataPointer(GL_TEXTURE_2D) : NULL;

	if (texture == NULL)
	{
		glTexImage2D(GL_TEXTURE_2D, 0, VRAM_INTERNAL_FORMAT, VRAM_WIDTH, VRAM_HEIGHT, 0, VRAM_FORMAT, GL_UNSIGNED_BYTE, vram);
		memset(dirty, 0, sizeof(s_vramDirty[index]));
		return;
	}
#else
	glPixelStorei(GL_UNPACK_ROW_LENGTH, VRAM_WIDTH);
#endif
	for (int row = 0; row < VRAM_CELL_ROWS; row++)
	{
		for (int column = 0; dirty[row] != 0;)
		{
			int count = 0;

			while ((dirty[row] & (1u << column)) == 0)
			{
				column++;
			}
			while (((column + count) < (VRAM_WIDTH / VRAM_CELL_W)) && ((dirty[row] & (1u << (column + count))) != 0))
			{
				dirty[row] &= (u16)~(1u << (column + count));
				count++;
			}
			{
				const int x = column * VRAM_CELL_W, y = row * VRAM_CELL_H, w = count * VRAM_CELL_W;
#ifdef __vita__
				for (int line = y; line < (y + VRAM_CELL_H); line++)
				{
					memcpy(texture + (((line * VRAM_WIDTH) + x) * 2), vram + (line * VRAM_WIDTH) + x, (size_t)w * 2u);
				}
#else
				glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, VRAM_CELL_H, VRAM_FORMAT, GL_UNSIGNED_BYTE, vram + (y * VRAM_WIDTH) + x);
#endif
			}
			column += count;
		}
	}
#ifndef __vita__
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
#endif
}

#if NATIVE_VRAM_COLOURS
internal void NativeRenderer_UpdateVRAMColours(int index)
{
#ifdef __vita__
	Vita_GlShareAsColours(s_vramTexturesDouble[index], s_vramColours[index]);
#else
	glBindTexture(GL_TEXTURE_2D, s_vramColours[index]);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB5_A1, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, vram);
#endif
	glBindTexture(GL_TEXTURE_2D, s_vramTexturesDouble[index]);
}
#endif

void NativeRenderer_UpdateVRAM(void)
{
	if (!s_vramNeedsUpdate)
	{
		return;
	}

	NativePerf_BeginScope(NATIVE_PERF_BUCKET_RENDERER_UPDATE_VRAM);
	s_vramNeedsUpdate = 0;

	s_vramTextureUsed[s_vramTextureIndex] = s_swapCount;
	s_vramTextureIndex = (s_vramTextureIndex + 1) % VRAM_TEXTURE_COUNT;
	s_vramTexture = s_vramTexturesDouble[s_vramTextureIndex];

	glBindTexture(GL_TEXTURE_2D, s_vramTexture);
#ifdef __vita__
	// Without shaders there are no swaps, and vitaGL only frees its copies there: it would wait four seconds.
	if (!s_noShaders)
#endif
	{
		NativeRenderer_UploadVRAM(s_vramTextureIndex);
#if NATIVE_VRAM_COLOURS
		NativeRenderer_UpdateVRAMColours(s_vramTextureIndex);
#endif
	}
	NativePerf_EndScope(NATIVE_PERF_BUCKET_RENDERER_UPDATE_VRAM);
}

internal u8 NativeRenderer_Expand5To8(u16 value)
{
	value &= 0x1f;
	return (u8)((value << 3) | (value >> 2));
}

internal void NativeRenderer_BuildDisplayChunkRGBA(u8 *dst, int srcX, int srcY, int w, int h)
{
	for (int y = 0; y < h; y++)
	{
		u16 *src = vram + srcX + (srcY + y) * VRAM_WIDTH;

		for (int x = 0; x < w; x++)
		{
			u16 pixel = src[x];

			*dst++ = NativeRenderer_Expand5To8(pixel);
			*dst++ = NativeRenderer_Expand5To8(pixel >> 5);
			*dst++ = NativeRenderer_Expand5To8(pixel >> 10);
			*dst++ = 0xff;
		}
	}
}

internal void NativeRenderer_FillDisplayChunkVerts(GrVertex *verts, int dstX, int dstY, int w, int h)
{
	const int maxU = w > 0 ? w - 1 : 0;
	const int maxV = h > 0 ? h - 1 : 0;

	memset(verts, 0, sizeof(GrVertex) * 6);

	verts[0].x = dstX;
	verts[0].y = dstY;
	verts[0].u = 0;
	verts[0].v = 0;

	verts[1].x = dstX;
	verts[1].y = dstY + h;
	verts[1].u = 0;
	verts[1].v = maxV;

	verts[2].x = dstX + w;
	verts[2].y = dstY + h;
	verts[2].u = maxU;
	verts[2].v = maxV;

	verts[3] = verts[0];
	verts[4] = verts[2];

	verts[5].x = dstX + w;
	verts[5].y = dstY;
	verts[5].u = maxU;
	verts[5].v = 0;

	for (int i = 0; i < 6; i++)
	{
		verts[i].bright = 1;
		verts[i].r = 0xff;
		verts[i].g = 0xff;
		verts[i].b = 0xff;
		verts[i].a = 0xff;
	}
}

void NativeRenderer_PresentVRAMRect(int displayX, int displayY, int displayW, int displayH)
{
	const int maxChunkW = 0x100;
	const int maxChunkH = 0x100;
	const int maxChunkBytes = maxChunkW * maxChunkH * 4;

	local_persist TextureID displayTexture = (TextureID)-1;
	local_persist u8 *rgba = NULL;

	if (displayW <= 0 || displayH <= 0)
	{
		return;
	}

	if (rgba == NULL)
	{
		rgba = (u8 *)malloc(maxChunkBytes);
	}

	if (rgba == NULL)
	{
		return;
	}

	if (displayTexture == (TextureID)-1)
	{
		displayTexture = NativeRenderer_CreateRGBATexture(maxChunkW, maxChunkH, NULL);
	}

	NativeRenderer_SetViewPort(s_presentViewport.x, s_presentViewport.y, s_presentViewport.w, s_presentViewport.h);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	NativeRenderer_SetScissorState(0);
	NativeRenderer_EnableDepth(0);
	NativeRenderer_SetBlendMode(BM_NONE);
	NativeRenderer_SetTexture(displayTexture, TF_32_BIT_RGBA);
	NativeRenderer_SetPSXDrawMaskSet(0);
	NativeRenderer_Ortho2D(0, displayW, displayH, 0, -1.0f, 1.0f);

	for (int y = 0; y < displayH; y += maxChunkH)
	{
		const int chunkH = (displayH - y) > maxChunkH ? maxChunkH : displayH - y;

		for (int x = 0; x < displayW; x += maxChunkW)
		{
			GrVertex verts[6];
			const int chunkW = (displayW - x) > maxChunkW ? maxChunkW : displayW - x;

			NativeRenderer_BuildDisplayChunkRGBA(rgba, displayX + x, displayY + y, chunkW, chunkH);

			glBindTexture(GL_TEXTURE_2D, displayTexture);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, chunkW, chunkH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

			NativeRenderer_SetOverrideTextureSize(maxChunkW, maxChunkH);
			NativeRenderer_FillDisplayChunkVerts(verts, x, y, chunkW, chunkH);
			NativeRenderer_UpdateVertexBuffer(verts, 6);
			NativeRenderer_DrawTriangles(0, 2);
		}
	}
}

void NativeRenderer_PresentVRAMDisplay(void)
{
	// NOTE(aalhendi): ctr-native local divergence. Retail presents this boot
	// splash path by displaying VRAM directly after DR_MOVE packets; the native
	// OpenGL backend otherwise swaps the current framebuffer and never shows
	// those VRAM-only copies.
	NativeRenderer_PresentVRAMRect(activeDispEnv.disp.x, activeDispEnv.disp.y, activeDispEnv.disp.w, activeDispEnv.disp.h);
}

int g_dbg_gpuTime = 0;

void NativeRenderer_SwapWindow(void)
{
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_SWAP_WINDOW);
	s_swapCount++;
#ifdef __vita__
	if (!s_noShaders)
	{
		Vita_GlSwap();
	}
#ifdef CTR_INTERNAL
	if (g_dbg_gpuTime)
	{
		// the frame's time in the GPU, which has nothing else left
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_FLUSH);
		glFinish();
		NativePerf_EndScope(NATIVE_PERF_BUCKET_FRAMEBUFFER_FLUSH);
	}
#endif
#else
	SDL_GL_SwapWindow(g_window);
#endif
	NativePerf_EndScope(NATIVE_PERF_BUCKET_SWAP_WINDOW);
}

internal void NativeRenderer_EnableDepth(int enable)
{
	if (s_previousDepthMode == enable)
	{
		return;
	}

	s_previousDepthMode = enable;

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	NativeRenderer_ApplyDepth();
#else
	glDisable(GL_DEPTH_TEST);
#endif
}

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
// Opaque geometry writes depth, blended only tests it; none of it off the screen or with no resident geometry.
internal void NativeRenderer_ApplyDepth(void)
{
	const int state = (!s_residentDepth || s_previousOffscreenState) ? 0 : (s_previousDepthMode ? 2 : 1);

	if (state == s_depthState)
	{
		return;
	}
	s_depthState = state;
	if (state == 0)
	{
		glDisable(GL_DEPTH_TEST);
	}
	else
	{
		glEnable(GL_DEPTH_TEST);
	}
	glDepthMask((state == 1) ? GL_FALSE : GL_TRUE);
}

void NativeRenderer_BeginResidentDepth(void)
{
	s_residentDepth = 1;
	NativeRenderer_ApplyDepth();
}

void NativeRenderer_UseTrackShaders(int set)
{
	s_shaderTrack = set;
	NativeRenderer_SetShaderKind(NATIVE_SHADER_ANY);
}

// NATIVE_SHADER_*, for the next NativeRenderer_SetTexture and SetBlendMode.
void NativeRenderer_SetShaderKind(int kind)
{
	if ((kind == NATIVE_SHADER_SOLID) && g_cfg_bilinearFiltering)
	{
		kind = NATIVE_SHADER_ANY; // a texel's neighbours show too
	}
	s_shaderKind = kind;
	s_gteShaderSet = s_gteShaders[s_shaderTrack][kind];
}

internal u32 NativeRenderer_VersionOf(int x, int y, int w, int h)
{
	u32 version = 0;

	for (int row = y / VRAM_CELL_H; row <= ((y + h - 1) / VRAM_CELL_H); row++)
	{
		for (int column = x / VRAM_CELL_W; column <= ((x + w - 1) / VRAM_CELL_W); column++)
		{
			version = MAX(version, s_vramCellVersion[row % VRAM_CELL_ROWS][column % (VRAM_WIDTH / VRAM_CELL_W)]);
		}
	}
	return version;
}

u32 NativeRenderer_VRAMVersion(void)
{
	return s_vramVersion;
}

u32 NativeRenderer_TextureVersion(int tpage, int clut, int u0, int v0, int u1, int v1)
{
	const int format = (tpage >> 7) & 3;
	const int bits = (format < 2) ? (4 << format) : 16;
	const int left = ((tpage & 0xf) << 6) + ((u0 * bits) >> 4);
	const int right = ((tpage & 0xf) << 6) + ((u1 * bits) >> 4);
	u32 version = NativeRenderer_VersionOf(left, ((tpage & 0x10) << 4) + v0, right - left + 1, v1 - v0 + 1);

	if (format < 2)
	{
		version = MAX(version, NativeRenderer_VersionOf((clut & 0x3f) << 4, (clut >> 6) & 0x1ff, 1 << bits, 1));
	}
	return version;
}

#if NATIVE_TRACK_ATLAS
TextureID NativeRenderer_GetTrackAtlas(void)
{
	if (s_trackAtlas == 0)
	{
		glGenTextures(1, &s_trackAtlas);
		glBindTexture(GL_TEXTURE_2D, s_trackAtlas);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
#ifdef __vita__
		glTexImage2D(GL_TEXTURE_2D, 0, VRAM_INTERNAL_FORMAT, NATIVE_TRACK_ATLAS_W, NATIVE_TRACK_ATLAS_H, 0, VRAM_FORMAT, GL_UNSIGNED_BYTE, NULL);
		if (!Vita_GlAsColours())
		{
			NativeRenderer_DestroyTexture(s_trackAtlas);
			s_trackAtlas = 0;
		}
#else
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB5_A1, NATIVE_TRACK_ATLAS_W, NATIVE_TRACK_ATLAS_H, 0, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, NULL);
#endif
		s_lastBoundTexture = (TextureID)-1;
	}
	return s_trackAtlas;
}

void NativeRenderer_WriteTrackAtlas(int x, int y, int w, int h, const u16 *texels)
{
	glBindTexture(GL_TEXTURE_2D, s_trackAtlas);
#ifdef __vita__
	Vita_GlWriteTexels(x, y, w, h, texels);
#else
	glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
	glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, texels);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
#endif
	s_lastBoundTexture = (TextureID)-1;
}
#endif

// Remembered until that part of the VRAM changes.
int NativeRenderer_TexelKindsNow(int tpage, int clut, int u0, int v0, int u1, int v1)
{
	static struct
	{
		u32 texture, box, version; // 0 = free
		int kinds;
	} s_known[1024];
	const u32 texture = ((u32)(u16)tpage << 16) | (u16)clut;
	const u32 box = ((u32)u0 << 24) | ((u32)v0 << 16) | ((u32)u1 << 8) | (u32)v1;
	const u32 slot = (((texture * 31u) + box) * 2654435761u) >> 22;

	if ((s_known[slot].version != 0) && (s_known[slot].texture == texture) && (s_known[slot].box == box))
	{
		if (s_known[slot].version != s_vramVersion)
		{
			if (NativeRenderer_TextureVersion(tpage, clut, u0, v0, u1, v1) > s_known[slot].version)
			{
				s_known[slot].version = 0;
			}
		}
	}
	else
	{
		s_known[slot].version = 0;
	}
	if (s_known[slot].version == 0)
	{
		s_known[slot].kinds = NativeRenderer_TexelKinds(tpage, clut, u0, v0, u1, v1);
		s_known[slot].texture = texture;
		s_known[slot].box = box;
	}
	s_known[slot].version = s_vramVersion;
	return s_known[slot].kinds;
}

// What the texels of a rectangle of a texture page are: NATIVE_TEXELS_* bits.
int NativeRenderer_TexelKinds(int tpage, int clut, int u0, int v0, int u1, int v1)
{
	const int format = (tpage >> 7) & 3;
	const int bits = (format < 2) ? (4 << format) : 16;
	const int pageX = (tpage & 0xf) << 6, pageY = (tpage & 0x10) << 4;
	const u16 *palette = &vram[(((clut >> 6) & 0x1ff) * VRAM_WIDTH) + ((clut & 0x3f) << 4)];
	int kinds = 0;

	for (int v = v0; v <= v1; v++)
	{
		const u16 *row = &vram[((pageY + v) % VRAM_HEIGHT) * VRAM_WIDTH];

		for (int u = u0; u <= u1; u++)
		{
			u16 texel = row[(pageX + ((u * bits) >> 4)) % VRAM_WIDTH];

			if (format < 2)
			{
				texel = palette[(texel >> ((u * bits) & 15)) & ((1 << bits) - 1)];
			}
			kinds |= (texel == 0) ? NATIVE_TEXELS_CLEAR : ((texel & 0x8000) ? NATIVE_TEXELS_STP : NATIVE_TEXELS_PLAIN);
		}
	}
	return kinds;
}

// Of the shader NativeRenderer_SetTexture chose. model: 1 = nothing of it is too near to be drawn, 2 = all of it just in
// front of the farthest packets (the sky). nearer: view.z units its
// depth is moved towards the camera.
void NativeRenderer_SetTrackCamera(const float *x, const float *y, const float *w, float h, float tie, int model, float nearer, const float *fade)
{
	const float params[4] = {h, tie, (float)model, nearer};
	int i;

	for (i = 0; i < 24; i++)
	{
		const GTEShader *sh = &s_gteShaders[1 + (i / 12)][(i / 4) % 3][i % 4];

		if (sh->shader == s_previousShader)
		{
			glUniform4fv(sh->cameraLoc[0], 1, x);
			glUniform4fv(sh->cameraLoc[1], 1, y);
			glUniform4fv(sh->cameraLoc[2], 1, w);
			glUniform4fv(sh->cameraLoc[3], 1, params);
			glUniform4fv(sh->cameraLoc[4], 1, fade);
			return;
		}
	}
}
#endif

void NativeRenderer_SetStencilMode(int drawPrim)
{
	if (s_previousStencilMode == drawPrim)
	{
		return;
	}

	s_previousStencilMode = drawPrim;

	if (drawPrim)
	{
		glStencilFunc(GL_ALWAYS, 1, 0x10);
		glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
	}
	else
	{
		glStencilFunc(GL_NOTEQUAL, 1, 0xFF);
		glStencilOp(GL_REPLACE, GL_KEEP, GL_KEEP);
	}
}

void NativeRenderer_SetBlendMode(BlendMode blendMode)
{
	local_persist int s_previousInShader;
	const int inShader = s_shaderKind == NATIVE_SHADER_BLEND;

	if (inShader)
	{
		const float weight = (blendMode == BM_AVERAGE) ? 0.5f : ((blendMode == BM_ADD_QUATER_SOURCE) ? 0.25f : 1.0f);

		glUniform2f(s_psxBlendLoc, weight, (blendMode == BM_NONE) ? 1.0f : ((blendMode == BM_AVERAGE) ? 0.5f : 0.0f));
	}
	if ((s_previousBlendMode == blendMode) && (s_previousInShader == inShader))
	{
		return;
	}

	if (blendMode != BM_NONE)
	{
#ifndef __vita__
		glBlendColor(0.25f, 0.25f, 0.25f, 0.5f);
#endif
		glEnable(GL_BLEND);

		NativeRenderer_EnableDepth(0);
	}

	if (inShader)
	{
		glEnable(GL_BLEND);
	}
	else if (s_previousInShader && (blendMode == BM_NONE))
	{
		glDisable(GL_BLEND);
	}
	s_previousInShader = inShader;
	if (inShader)
	{
		NativeRenderer_EnableDepth(blendMode == BM_NONE);
		// The factors are in the colour. The mask bit under it stays.
		glBlendEquationSeparate((blendMode == BM_SUBTRACT) ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD, GL_FUNC_ADD);
		glBlendFuncSeparate(GL_ONE, ((blendMode == BM_AVERAGE) || (blendMode == BM_NONE)) ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE, GL_ZERO, GL_ONE);
		s_previousBlendMode = blendMode;
		return;
	}

	switch (blendMode)
	{
	case BM_NONE:
		if (s_previousBlendMode != BM_NONE)
		{
#ifndef __vita__
			glBlendColor(1.f, 1.f, 1.f, 1.f);
#endif
			glDisable(GL_BLEND);
		}

		NativeRenderer_EnableDepth(1);
		break;
	case BM_AVERAGE:
		glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
#ifdef __vita__
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
#else
		// NOTE(aalhendi): keep RGB blend weight constant so alpha can carry the PS1 mask bit.
		glBlendFuncSeparate(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA, GL_ONE, GL_ZERO);
#endif
		break;
	case BM_ADD:
		glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
		glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
		break;
	case BM_SUBTRACT:
		glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD);
		glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
		break;
	case BM_ADD_QUATER_SOURCE:
		glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
#ifdef __vita__
		glBlendFuncSeparate(GL_SRC_COLOR, GL_ONE, GL_ONE, GL_ZERO);
#else
		glBlendFuncSeparate(GL_CONSTANT_COLOR, GL_ONE, GL_ONE, GL_ZERO);
#endif
		break;
	}

	s_previousBlendMode = blendMode;
}

internal void NativeRenderer_SetViewPort(int x, int y, int width, int height)
{
	glViewport(x, y, width, height);
}

internal void NativeRenderer_SetWireframe(int enable)
{
	glPolygonMode(GL_FRONT_AND_BACK, enable ? GL_LINE : GL_FILL);
}

#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
// The packets' vertex buffer again, after a resident draw.
void NativeRenderer_RebindVertexBuffer(void)
{
	s_curVertexBuffer ^= 1;
	NativeRenderer_BindVertexBuffer();
}
#endif

internal void NativeRenderer_BindVertexBuffer(void)
{
#ifndef __vita__
	glBindVertexArray(s_glVertexArray[s_curVertexBuffer]);
#endif
	glBindBuffer(GL_ARRAY_BUFFER, s_glVertexBuffer[s_curVertexBuffer]);

	glEnableVertexAttribArray(a_position);
	glEnableVertexAttribArray(a_texcoord);
	glEnableVertexAttribArray(a_color);
	glEnableVertexAttribArray(a_extra);

	glVertexAttribPointer(a_position, 4, GL_SHORT, GL_FALSE, sizeof(GrVertex), &((GrVertex *)NULL)->x);
	glVertexAttribPointer(a_texcoord, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GrVertex), &((GrVertex *)NULL)->u);
	glVertexAttribPointer(a_color, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GrVertex), &((GrVertex *)NULL)->r);
	glVertexAttribPointer(a_extra, 4, GL_BYTE, GL_FALSE, sizeof(GrVertex), &((GrVertex *)NULL)->tcx);
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
	glEnableVertexAttribArray(a_depth);
	glVertexAttribPointer(a_depth, 1, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(GrVertex), &((GrVertex *)NULL)->emitOrdinal);
#endif

	s_curVertexBuffer++;
	s_curVertexBuffer &= 1;
}

void NativeRenderer_UpdateVertexBuffer(const GrVertex *vertices, int num_vertices)
{
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_RENDERER_VERTEX_UPLOAD);
	if ((u32)num_vertices >= MAX_VERTEX_BUFFER_SIZE)
	{
		NATIVE_RENDERER_ERROR("MAX_VERTEX_BUFFER_SIZE reached, expect rendering errors\n");
		num_vertices = MAX_VERTEX_BUFFER_SIZE;
	}

	// assert(num_vertices <= MAX_VERTEX_BUFFER_SIZE);
	NativeRenderer_BindVertexBuffer();
#ifdef __vita__
	if (num_vertices)
		glBufferData(GL_ARRAY_BUFFER, num_vertices * sizeof(GrVertex), vertices, GL_DYNAMIC_DRAW);
#else
	glBufferSubData(GL_ARRAY_BUFFER, 0, num_vertices * sizeof(GrVertex), vertices);
#endif
	NativePerf_EndScope(NATIVE_PERF_BUCKET_RENDERER_VERTEX_UPLOAD);
}

void NativeRenderer_DrawTriangles(int start_vertex, int triangles)
{
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_RENDERER_DRAW_TRIANGLES);
	glDrawArrays(GL_TRIANGLES, start_vertex, triangles * 3);
	NativePerf_EndScope(NATIVE_PERF_BUCKET_RENDERER_DRAW_TRIANGLES);
}

void NativeRenderer_PushDebugLabel(const char *label)
{
#ifndef __vita__
	if (!GLAD_GL_KHR_debug)
	{
		return;
	}
	glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0x8000, strlen(label), label);
#endif
}

void NativeRenderer_PopDebugLabel(void)
{
#ifndef __vita__
	if (!GLAD_GL_KHR_debug)
	{
		return;
	}
	glPopDebugGroup();
#endif
}
