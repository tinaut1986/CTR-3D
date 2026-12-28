#ifndef NATIVE_MODEL_GATE_H
#define NATIVE_MODEL_GATE_H

#include <macros.h>

// The native-model projection gate: RenderBucket_DrawFunc_Normal's per-triangle
// accept test (FLAG, NCLIP, screen window) for an instance the native model path
// REPLACES (g_dbg_modelRender state 1), without running the software GTE.
//
// Why it exists. In state 1 the GPU already transforms every model vertex
// (shaders/ctr_model.v.pica takes the model-space vertex and the instance
// matrix); the CPU still projected every vertex through the software GTE only to
// decide WHICH triangles to hand it. That projection was the full RTPS/RTPT
// emulation -- every FLAG bound, the IR/MAC/SZ register traffic, the capture
// table's matrix probe and its cache-missing Store -- plus an NCLIP and an AVSZ3
// op per triangle whose results nothing reads once the packet write is skipped.
//
// What it is. A copy of exactly the part of RTPS/RTPT the gate consumes: the
// SXY0-2 / SZ0-3 FIFO and FLAG bit 18 (SZ3 saturation), computed with the GTE's
// own integer arithmetic (the same MAC sums, the same UNR divide, the same
// clamps), so the accepted set is the retail set triangle for triangle -- the
// host parity harness (platform/n3ds/tests/perf-parity) compares the captured
// triangles of both paths. Nothing else of the GTE is written: MAC/IR/FLAG/
// MAC0/OTZ keep whatever they held, and the capture table gets no Stores (no
// packet of a claimed triangle ever looks one up).
//
// A triangle the capture DECLINES (snapshot full, an untextured face of a
// writer that draws nothing for it) still needs its retail packet: the caller
// loads the FIFO as it stood before this triangle into the GTE
// (NativeModelGate_ToGte), runs the retail projection and writer, and reads the
// FIFO back (NativeModelGate_FromGte) -- so the GTE sees the register state the
// retail walk would have had, and the gate continues from whatever the writer
// left.
//
// Runtime toggle g_dbg_modelGate (dumpreq `mdlgate`): 1 = this gate (default),
// 0 = the software GTE for every triangle, as before. Off while the [MDLDEPTH]
// check runs (it reads SZ1-3 back from the GTE).

struct NativeModelGateFifo
{
	u32 sxy[3]; // SXY0, SXY1, SXY2 -- packed as the GTE registers (sy << 16 | (u16)sx)
	u16 sz[4];  // SZ0..SZ3
};

struct NativeModelGate
{
	struct NativeModelGateFifo fifo;
	// The instance's GTE control state, read once at Begin: R11..R33, TRX/Y/Z,
	// OFX/OFY (16.16) and H. DrawFunc_Normal never reloads them mid-instance.
	s32 r11, r12, r13, r21, r22, r23, r31, r32, r33;
	s32 trx, try_, trz;
	s32 ofx, ofy;
	u16 h;
	s32 dqa, dqb; // depth-cue coefficients: RTPT's final MAC0 (FLAG bit 16)
};

extern int g_dbg_modelGate;

// Reads the control state and the current FIFO out of the GTE. Returns 0 when
// the gate is off (toggle, [MDLDEPTH]); the caller then uses the GTE as before.
int NativeModelGate_Begin(struct NativeModelGate *g);
// The same read, unconditionally (a producer with its own toggle).
void NativeModelGate_Load(struct NativeModelGate *g);

// RTPT / RTPS on the gate's FIFO. Vertices are the packed GTE V-register pairs
// the walk would MTC2 (VX | VY << 16, VZ). reuseFirstVertex is the strip's
// bit-30 continuation (SXY0 -> SXY1, SZ1 -> SZ2 before the RTPS). Return the
// op's FLAG, of which only bit 18 is computed -- the only bit the gate tests.
u32 NativeModelGate_Rtpt(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2);
u32 NativeModelGate_Rtps(struct NativeModelGate *g, int reuseFirstVertex, u32 xy, u32 z);
// RTPT whose FLAG carries every bit a sky face test reads (DrawSky_IsVisible:
// bits 16-18): 18 SZ3 saturation, 17 divide overflow, 16 MAC0 positive overflow
// (the screen sums and the DQA/DQB depth cue of the last vertex). Same SXY/SZ
// FIFO as NativeModelGate_Rtpt. dumpreq `skyfast` (game/DrawSky.c).
u32 NativeModelGate_RtptFlags(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2);
extern int g_dbg_skyFast;
// RTPT with the GTE's capture side effects as well (the matrix note and one
// GTECapture_Store per on-screen vertex, same condition and arguments as
// GTE_RotTransPers): for a producer whose packets still resolve their depth
// through the capture table -- the menu flag (RaceFlag_DrawSelf).
u32 NativeModelGate_RtptStore(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2);
#define NATIVE_MODEL_GATE_HAS_RTPT_STORE 1 /* feature test for the host parity harness */

// The screen/depth bounds of an axis-aligned box (QueueDraw's frame bbox, eight
// RTPT vertices): same SXY and SZ3 as the GTE for each corner, but the matrix
// products are shared (six per row instead of 24). Reads the control registers,
// leaves the data registers and the capture table alone.
struct NativeModelGateBounds
{
	s32 minX, maxX, minY, maxY, minZ, maxZ;
};
void NativeModelGate_BoxBounds(s32 x0, s32 x1, s32 y0, s32 y1, s32 z0, s32 z1, struct NativeModelGateBounds *out);

// NCLIP's MAC0 on the FIFO: the GTE's own expression, in int (|SX|,|SY| <= 1024).
static inline s32 NativeModelGate_Nclip(const struct NativeModelGateFifo *f)
{
	const s32 sx0 = (s16)(f->sxy[0] & 0xffffu), sy0 = (s16)(f->sxy[0] >> 16);
	const s32 sx1 = (s16)(f->sxy[1] & 0xffffu), sy1 = (s16)(f->sxy[1] >> 16);
	const s32 sx2 = (s16)(f->sxy[2] & 0xffffu), sy2 = (s16)(f->sxy[2] >> 16);

	return (sx0 * sy1) + (sx1 * sy2) + (sx2 * sy0) - (sx0 * sy2) - (sx1 * sy0) - (sx2 * sy1);
}

// A two-point line (RenderWeather's rain drops): retail projects it with an RTPT
// whose third vertex repeats the second, then tests FLAG bit 17 (divide
// overflow). Same SXY for both points; returns 0 where that bit would be set.
// Nothing goes to the capture table until the caller has seen that the line is on
// the screen: NativeModelGate_LineStore does the op's stores then.
struct NativeModelGateLine
{
	u32 sxy[2];
	s64 full[2][2];
	s32 q[2];
	u32 xy[2], z[2];
	u16 sz[2];
};
void NativeModelGate_LineBegin(void);
int NativeModelGate_Line(const struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, struct NativeModelGateLine *out);
void NativeModelGate_LineStore(const struct NativeModelGateLine *line);

// A line packet may carry its own depth in the word BEFORE its tag, so it needs no
// trip through the capture table: this signature over the farther point's SZ3.
// NativeGpu_LineRun reads it on lines whose r1 word has NATIVE_LINE_DEPTH_PAD in its
// unused top byte; any other walker just sees an ordinary LINE_G2.
#define NATIVE_LINE_DEPTH_SIG 0x5D3A0000u
#define NATIVE_LINE_DEPTH_PAD 0xA7000000u
extern int g_dbg_lineRun;

// One star (game/RenderStars.c), whose position never changes: RTPS with no
// translation, for the ones the frame can show.
struct NativeModelGateStar
{
	s16 x, y, z;
	u8 grey, _pad;
};
#define NATIVE_STAR_MARGIN 64
extern int g_dbg_starFast; // dumpreq `starfast`: 0 = the retail loop and the generic walk

// Projects the stars [0, count) and writes one TILE_1 (tag word left alone) for each
// visible one from prim on. Returns how many it wrote.
int NativeModelGate_Stars(const struct NativeModelGate *g, const struct NativeModelGateStar *stars, int count, u32 *prim);

// The fast accept test (g_dbg_modelFast, dumpreq `mdlfast`, default on) for a
// gated instance: the triangle's three vertices in camera space (the gate's
// MAC sums, no divide, no screen coordinates), rejected when a depth leaves
// (0, 0xffff] (RTPS/RTPT's FLAG bit 18 range), and its facing as the sign of
// det[c0; c1; c2]. With every z > 0 that sign IS the sign of NCLIP: screen
// x/y are the camera x/y over z times one positive scale, and the 2D cross
// product of the projected points is det / (z0 z1 z2). Not done: the screen
// window test (the GPU clips what lies outside) and the GTE's screen rounding
// (a sliver within a pixel of edge-on may flip). Returns 0 = reject; else
// *sideOut = +/-0x10000 (0 for a degenerate triangle) for the NCLIP-signed tests.
extern int g_dbg_modelFast;
int NativeModelGate_CameraTest(const struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2, s32 *sideOut);

// The same test on a strip: a FIFO of camera-space vertices mirroring the walk's
// tempPacked[0..3], so an RTPS-shaped command transforms only its new vertex.
struct NativeModelGateCamFifo
{
	s32 c[4][3];
	u8 ok[4];
};
// useRtps / reuseFirstVertex as for NativeModelGate_Rtps; xy/z = the walk's
// tempPacked[1..3] (all three for RTPT, only [2] i.e. the new one for RTPS).
int NativeModelGate_CameraTestFifo(const struct NativeModelGate *g, struct NativeModelGateCamFifo *f, int useRtps, int reuseFirstVertex, const u32 *xy3, const u32 *z3,
                                   s32 *sideOut);

// FIFO <-> GTE data registers 12-14 and 16-19.
void NativeModelGate_ToGte(const struct NativeModelGateFifo *f);
void NativeModelGate_FromGte(struct NativeModelGateFifo *f);

#endif
