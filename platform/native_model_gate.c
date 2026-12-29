/*
 * native_model_gate.c -- the projection gate of a native-model instance, without
 * the software GTE. include/platform/native_model_gate.h has the design; this file
 * is the arithmetic.
 *
 * Must follow native_gte_core.c in the unity TU (main.c, and the parity
 * harness's rb_tu.c): it uses that file's gte_divide, so the divide is the
 * GTE's UNR table, not a second approximation of it.
 */

#include "platform/native_model_gate.h"

#if defined(CTR_NATIVE)

int g_dbg_modelGate = 1;
/* The menu flag's projection through NativeModelGate_RtptStore (RaceFlag.c). */
int g_dbg_flagLean = 1;
/* Its stereo depth through the capture's flag parallax table instead of Stores.
 * Off by default in a de-snapping build: there the walk also reads the flag's
 * sub-pixel fractions out of the Stores. */
#if defined(CTR_NATIVE_VERTEX_DESNAP) && CTR_NATIVE_VERTEX_DESNAP
int g_dbg_flagPar = 0;
#else
int g_dbg_flagPar = 1;
#endif

/* native_model_emit.c, later in the unity TU. */
extern int g_dbg_modelDepthCheck;

int NativeModelGate_Begin(struct NativeModelGate *g)
{
	if (!g_dbg_modelGate || g_dbg_modelDepthCheck)
	{
		return 0;
	}

	NativeModelGate_Load(g);
	return 1;
}

void NativeModelGate_Load(struct NativeModelGate *g)
{
	g->r11 = C2_R11;
	g->r12 = C2_R12;
	g->r13 = C2_R13;
	g->r21 = C2_R21;
	g->r22 = C2_R22;
	g->r23 = C2_R23;
	g->r31 = C2_R31;
	g->r32 = C2_R32;
	g->r33 = C2_R33;
	g->trx = C2_TRX;
	g->try_ = C2_TRY;
	g->trz = C2_TRZ;
	g->ofx = C2_OFX;
	g->ofy = C2_OFY;
	/* C2_H is the s16 view of the register; gte_divide takes it as u16, the
	 * same conversion the RTPS call site makes. */
	g->h = (u16)C2_H;
	g->dqa = C2_DQA;
	g->dqb = C2_DQB;
	NativeModelGate_FromGte(&g->fifo);
}

/*
 * One vertex of RTPS/RTPT (native_gte_core.c's GTE_RotTransPers with sf=1,
 * lm=0), reduced to its SXY2 and SZ3. Same expressions in the same types: the
 * three MAC sums in s64 with int products, MAC1/MAC2 as the >>12 int and IR1/IR2
 * as their s16 clamp, SZ3 as the [0, 0xffff] clamp of MAC3 >> 12 (the one FLAG
 * bit the gate reads, bit 18), h/SZ3 through the UNR divide and Lm_E's 0x1ffff
 * ceiling, then OFX/OFY + IR*q >> 16 clamped to [-0x400, 0x3ff].
 */
static inline __attribute__((always_inline)) u32 NativeModelGate_VertexQ(struct NativeModelGate *g, u32 xy, u32 z, u32 *outSxy, int store, u32 *outQ)
{
	const s32 vx = (s16)(xy & 0xffffu);
	const s32 vy = (s16)(xy >> 16);
	const s32 vz = (s16)(z & 0xffffu);
	const s64 mac1 = (s64)((s64)g->trx << 12) + (g->r11 * vx) + (g->r12 * vy) + (g->r13 * vz);
	const s64 mac2 = (s64)((s64)g->try_ << 12) + (g->r21 * vx) + (g->r22 * vy) + (g->r23 * vz);
	const s64 mac3 = (s64)((s64)g->trz << 12) + (g->r31 * vx) + (g->r32 * vy) + (g->r33 * vz);
	s32 ir1 = (s32)(mac1 >> 12);
	s32 ir2 = (s32)(mac2 >> 12);
	s32 sz = (s32)(mac3 >> 12);
	u32 flag = 0;
	u32 q;
	s32 sx;
	s32 sy;

	ir1 = (ir1 > 0x7fff) ? 0x7fff : (ir1 < -0x8000) ? -0x8000 : ir1;
	ir2 = (ir2 > 0x7fff) ? 0x7fff : (ir2 < -0x8000) ? -0x8000 : ir2;
	if (sz > 0xffff)
	{
		sz = 0xffff;
		flag = 1u << 18;
	}
	else if (sz < 0)
	{
		sz = 0;
		flag = 1u << 18;
	}

	q = gte_divide(g->h, (u16)sz);
	if (q == 0xffffffffu)
	{
		flag |= 1u << 17; /* Lm_E: divide overflow */
	}
	q = (q > 0x1ffffu) ? 0x1ffffu : q; /* Lm_E: the overflow value 0xffffffff lands on the same ceiling */

	{
		const s64 sxFull = (s64)g->ofx + ((s64)ir1 * (s64)q);
		const s64 syFull = (s64)g->ofy + ((s64)ir2 * (s64)q);

		sx = (s32)(sxFull >> 16);
		sy = (s32)(syFull >> 16);
		if ((sxFull > 0x7fffffffLL) || (syFull > 0x7fffffffLL))
		{
			flag |= 1u << 16; /* F() on the screen sums */
		}
#if CTR_NATIVE_GTE_CAPTURE
		/* The capture side effect of GTE_RotTransPers, same condition, same
		 * arguments: only for a producer whose packets still resolve depth
		 * through the capture table (NativeModelGate_RtptStore). */
		if (store && g_dbg_gteCapture && (sx >= -0x400) && (sx <= 0x3ff) && (sy >= -0x400) && (sy <= 0x3ff))
		{
			GTECapture_Store((s16)sx, (s16)sy, sxFull, syFull, (u16)sz, (s32)q, (s16)vx, (s16)vy, (s16)vz);
		}
#else
		(void)store;
#endif
	}
	sx = (sx > 0x3ff) ? 0x3ff : (sx < -0x400) ? -0x400 : sx;
	sy = (sy > 0x3ff) ? 0x3ff : (sy < -0x400) ? -0x400 : sy;

	g->fifo.sz[0] = g->fifo.sz[1];
	g->fifo.sz[1] = g->fifo.sz[2];
	g->fifo.sz[2] = g->fifo.sz[3];
	g->fifo.sz[3] = (u16)sz;
	*outSxy = ((u32)(u16)sy << 16) | (u32)(u16)sx;
	*outQ = q;
	return flag;
}

static inline __attribute__((always_inline)) u32 NativeModelGate_Vertex(struct NativeModelGate *g, u32 xy, u32 z, u32 *outSxy, int store)
{
	u32 q;

	return NativeModelGate_VertexQ(g, xy, z, outSxy, store, &q);
}

int g_dbg_skyFast = 1;

u32 NativeModelGate_RtptFlags(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2)
{
	u32 flag;
	u32 q;

	flag = NativeModelGate_VertexQ(g, xy0, z0, &g->fifo.sxy[0], 0, &q);
	flag |= NativeModelGate_VertexQ(g, xy1, z1, &g->fifo.sxy[1], 0, &q);
	flag |= NativeModelGate_VertexQ(g, xy2, z2, &g->fifo.sxy[2], 0, &q);
	/* RTPT's MAC0 = DQB + DQA * (h / SZ3) of the last vertex, through F(). */
	if (((s64)g->dqb + ((s64)g->dqa * (s64)q)) > 0x7fffffffLL)
	{
		flag |= 1u << 16;
	}
	return flag;
}

u32 NativeModelGate_Rtpt(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2)
{
	u32 flag;

	/* RTPT is three RTPS-shaped vertices pushed through the same FIFO; FLAG
	 * accumulates over the op. */
	flag = NativeModelGate_Vertex(g, xy0, z0, &g->fifo.sxy[0], 0);
	flag |= NativeModelGate_Vertex(g, xy1, z1, &g->fifo.sxy[1], 0);
	flag |= NativeModelGate_Vertex(g, xy2, z2, &g->fifo.sxy[2], 0);
	return flag;
}

void NativeModelGate_BoxBounds(s32 x0, s32 x1, s32 y0, s32 y1, s32 z0, s32 z1, struct NativeModelGateBounds *out)
{
	const u16 h = (u16)C2_H;
	const s64 ofx = C2_OFX;
	const s64 ofy = C2_OFY;
	/* Per row: translation + the x and y products of the four (x, y) columns,
	 * and the two z products. */
	const s64 t1 = (s64)C2_TRX << 12, t2 = (s64)C2_TRY << 12, t3 = (s64)C2_TRZ << 12;
	const s32 zp1[2] = {C2_R13 * z0, C2_R13 * z1};
	const s32 zp2[2] = {C2_R23 * z0, C2_R23 * z1};
	const s32 zp3[2] = {C2_R33 * z0, C2_R33 * z1};
	const s32 xp1[2] = {C2_R11 * x0, C2_R11 * x1}, yp1[2] = {C2_R12 * y0, C2_R12 * y1};
	const s32 xp2[2] = {C2_R21 * x0, C2_R21 * x1}, yp2[2] = {C2_R22 * y0, C2_R22 * y1};
	const s32 xp3[2] = {C2_R31 * x0, C2_R31 * x1}, yp3[2] = {C2_R32 * y0, C2_R32 * y1};
	s32 minX = 0x7fffffff, maxX = -0x7fffffff, minY = 0x7fffffff, maxY = -0x7fffffff, minZ = 0x7fffffff, maxZ = -0x7fffffff;
	int c, k;

	for (c = 0; c < 4; c++)
	{
		const s64 a1 = t1 + xp1[c & 1] + yp1[c >> 1];
		const s64 a2 = t2 + xp2[c & 1] + yp2[c >> 1];
		const s64 a3 = t3 + xp3[c & 1] + yp3[c >> 1];

		for (k = 0; k < 2; k++)
		{
			s32 ir1 = (s32)((a1 + zp1[k]) >> 12);
			s32 ir2 = (s32)((a2 + zp2[k]) >> 12);
			s32 sz = (s32)((a3 + zp3[k]) >> 12);
			s32 sx, sy;
			u32 q;

			ir1 = (ir1 > 0x7fff) ? 0x7fff : (ir1 < -0x8000) ? -0x8000 : ir1;
			ir2 = (ir2 > 0x7fff) ? 0x7fff : (ir2 < -0x8000) ? -0x8000 : ir2;
			sz = (sz > 0xffff) ? 0xffff : (sz < 0) ? 0 : sz;
			q = gte_divide(h, (u16)sz);
			q = (q > 0x1ffffu) ? 0x1ffffu : q;
			sx = (s32)((ofx + ((s64)ir1 * (s64)q)) >> 16);
			sy = (s32)((ofy + ((s64)ir2 * (s64)q)) >> 16);
			sx = (sx > 0x3ff) ? 0x3ff : (sx < -0x400) ? -0x400 : sx;
			sy = (sy > 0x3ff) ? 0x3ff : (sy < -0x400) ? -0x400 : sy;

			minX = (sx < minX) ? sx : minX;
			maxX = (sx > maxX) ? sx : maxX;
			minY = (sy < minY) ? sy : minY;
			maxY = (sy > maxY) ? sy : maxY;
			minZ = (sz < minZ) ? sz : minZ;
			maxZ = (sz > maxZ) ? sz : maxZ;
		}
	}
	out->minX = minX;
	out->maxX = maxX;
	out->minY = minY;
	out->maxY = maxY;
	out->minZ = minZ;
	out->maxZ = maxZ;
}

u32 NativeModelGate_RtptStore(struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2)
{
	u32 flag;

#if CTR_NATIVE_GTE_CAPTURE
	/* GTE_NoteMatrixForOp: once per projecting op, on the GTE's own control
	 * words (the producer loaded its matrix there as before). */
	if (g_dbg_gteCapture == 1)
	{
		GTECapture_NoteMatrix(&gteRegs.CP2C.p[0]);
	}
#endif
	flag = NativeModelGate_Vertex(g, xy0, z0, &g->fifo.sxy[0], 1);
	flag |= NativeModelGate_Vertex(g, xy1, z1, &g->fifo.sxy[1], 1);
	flag |= NativeModelGate_Vertex(g, xy2, z2, &g->fifo.sxy[2], 1);
	return flag;
}

u32 NativeModelGate_Rtps(struct NativeModelGate *g, int reuseFirstVertex, u32 xy, u32 z)
{
	u32 sxy2;
	u32 flag;

	/* RenderBucket_LoadPrimRTPS's bit-30 continuation: SXY0 -> SXY1 and
	 * SZ1 -> SZ2 before the op shifts the FIFO. */
	if (reuseFirstVertex)
	{
		g->fifo.sxy[1] = g->fifo.sxy[0];
		g->fifo.sz[2] = g->fifo.sz[1];
	}

	flag = NativeModelGate_Vertex(g, xy, z, &sxy2, 0);
	g->fifo.sxy[0] = g->fifo.sxy[1];
	g->fifo.sxy[1] = g->fifo.sxy[2];
	g->fifo.sxy[2] = sxy2;
	return flag;
}

void NativeModelGate_LineBegin(void)
{
#if CTR_NATIVE_GTE_CAPTURE
	/* GTE_NoteMatrixForOp, once: every line shares the control words. */
	if (g_dbg_gteCapture == 1)
	{
		GTECapture_NoteMatrix(&gteRegs.CP2C.p[0]);
	}
#endif
}

int NativeModelGate_Line(const struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, struct NativeModelGateLine *out)
{
	int i;

	out->xy[0] = xy0;
	out->xy[1] = xy1;
	out->z[0] = z0;
	out->z[1] = z1;
	/* The depths of both points first: about half the drops end here. */
	for (i = 0; i < 2; i++)
	{
		const s32 vx = (s16)(out->xy[i] & 0xffffu), vy = (s16)(out->xy[i] >> 16), vz = (s16)(out->z[i] & 0xffffu);
		const s64 mac3 = (s64)((s64)g->trz << 12) + (g->r31 * vx) + (g->r32 * vy) + (g->r33 * vz);
		s32 sz = (s32)(mac3 >> 12);

		sz = (sz > 0xffff) ? 0xffff : (sz < 0) ? 0 : sz;
		if ((s32)g->h >= (sz * 2))
		{
			return 0; /* gte_divide's overflow */
		}
		out->sz[i] = (u16)sz;
	}
	for (i = 0; i < 2; i++)
	{
		const s32 vx = (s16)(out->xy[i] & 0xffffu), vy = (s16)(out->xy[i] >> 16), vz = (s16)(out->z[i] & 0xffffu);
		const s64 mac1 = (s64)((s64)g->trx << 12) + (g->r11 * vx) + (g->r12 * vy) + (g->r13 * vz);
		const s64 mac2 = (s64)((s64)g->try_ << 12) + (g->r21 * vx) + (g->r22 * vy) + (g->r23 * vz);
		s32 ir1 = (s32)(mac1 >> 12), ir2 = (s32)(mac2 >> 12);
		u32 q = gte_divide(g->h, out->sz[i]);
		s32 sx, sy;

		ir1 = (ir1 > 0x7fff) ? 0x7fff : (ir1 < -0x8000) ? -0x8000 : ir1;
		ir2 = (ir2 > 0x7fff) ? 0x7fff : (ir2 < -0x8000) ? -0x8000 : ir2;
		q = (q > 0x1ffffu) ? 0x1ffffu : q;
		out->q[i] = (s32)q;
		out->full[i][0] = (s64)g->ofx + ((s64)ir1 * (s64)q);
		out->full[i][1] = (s64)g->ofy + ((s64)ir2 * (s64)q);
		sx = (s32)(out->full[i][0] >> 16);
		sy = (s32)(out->full[i][1] >> 16);
		sx = (sx > 0x3ff) ? 0x3ff : (sx < -0x400) ? -0x400 : sx;
		sy = (sy > 0x3ff) ? 0x3ff : (sy < -0x400) ? -0x400 : sy;
		out->sxy[i] = ((u32)(u16)sy << 16) | (u32)(u16)sx;
	}
	return 1;
}

int g_dbg_starFast = 1;

int NativeModelGate_Stars(const struct NativeModelGate *g, const struct NativeModelGateStar *stars, int count, u32 *prim)
{
	const struct NativeModelGateStar *s = stars, *end = stars + count;
	const s32 r11 = g->r11, r12 = g->r12, r13 = g->r13, r21 = g->r21, r22 = g->r22, r23 = g->r23, r31 = g->r31, r32 = g->r32, r33 = g->r33;
	int written = 0;

	for (; s < end; s++)
	{
		/* A star is a direction of length ~4096 and the entries are s16, so the
		 * sums fit in 32 bits. */
		s32 ir1, ir2, sz = ((r31 * s->x) + (r32 * s->y) + (r33 * s->z)) >> 12;
		s32 sx, sy;
		u32 q;

		if ((u32)sz > 0xffffu)
		{
			continue; /* FLAG bit 18: behind the camera */
		}
		ir1 = ((r11 * s->x) + (r12 * s->y) + (r13 * s->z)) >> 12;
		ir1 = (ir1 > 0x7fff) ? 0x7fff : (ir1 < -0x8000) ? -0x8000 : ir1;
		ir2 = ((r21 * s->x) + (r22 * s->y) + (r23 * s->z)) >> 12;
		ir2 = (ir2 > 0x7fff) ? 0x7fff : (ir2 < -0x8000) ? -0x8000 : ir2;
		q = gte_divide(g->h, (u16)sz);
		q = (q > 0x1ffffu) ? 0x1ffffu : q;
		sx = (s32)(((s64)g->ofx + ((s64)ir1 * (s64)q)) >> 16);
		/* RenderStars_IsVisible: x < 0x200 and y < 0xd9, plus the row its borrow
		 * lets through. It keeps every negative coordinate too; those are drawn
		 * only this far out, for whatever a stereo shift may bring in. */
		if ((u32)(sx + NATIVE_STAR_MARGIN) >= (0x200u + NATIVE_STAR_MARGIN))
		{
			continue;
		}
		sy = (s32)(((s64)g->ofy + ((s64)ir2 * (s64)q)) >> 16);
		if ((u32)(sy + NATIVE_STAR_MARGIN) >= (0xd9u + (sx >= 0) + NATIVE_STAR_MARGIN))
		{
			continue;
		}
		prim[1] = 0x68000000u | ((u32)s->grey * 0x010101u);
		prim[2] = ((u32)sy << 16) | ((u32)sx & 0xffffu);
		prim += 3;
		written++;
	}
	return written;
}

void NativeModelGate_LineStore(const struct NativeModelGateLine *line)
{
#if CTR_NATIVE_GTE_CAPTURE
	int i;

	for (i = 0; g_dbg_gteCapture && (i < 2); i++)
	{
		const s32 sx = (s32)(line->full[i][0] >> 16), sy = (s32)(line->full[i][1] >> 16);

		if ((sx >= -0x400) && (sx <= 0x3ff) && (sy >= -0x400) && (sy <= 0x3ff))
		{
			GTECapture_Store((s16)sx, (s16)sy, line->full[i][0], line->full[i][1], line->sz[i], line->q[i], (s16)(line->xy[i] & 0xffffu),
			                 (s16)(line->xy[i] >> 16), (s16)(line->z[i] & 0xffffu));
		}
	}
#else
	(void)line;
#endif
}

int g_dbg_modelFast = 1;

/* Camera-space x/y clamped to +/-2^30 so they stay s32 (only a vertex absurdly
 * far off to the side reaches it, where the facing of its triangle is moot). */
static inline __attribute__((always_inline)) s32 NativeModelGate_Clamp30(s64 v)
{
	return (v > 0x3fffffffLL) ? 0x3fffffff : (v < -0x3fffffffLL) ? -0x3fffffff : (s32)v;
}

/* det[a; b; c]'s sign. The 2x2 minors are exact s64 (one smull each); only the
 * outer three products go through double (VFP), because an s64 x s64 multiply
 * is a library call on the ARM11. |det| < 2^58 and the double keeps 53 bits, so
 * the sign can only differ for a triangle within rounding of edge-on. */
static inline __attribute__((always_inline)) s32 NativeModelGate_DetSide(const s32 *a, const s32 *b, const s32 *c)
{
	const s64 m0 = ((s64)b[1] * c[2]) - ((s64)b[2] * c[1]);
	const s64 m1 = ((s64)b[0] * c[2]) - ((s64)b[2] * c[0]);
	const s64 m2 = ((s64)b[0] * c[1]) - ((s64)b[1] * c[0]);
	const double det = ((double)a[0] * (double)m0) - ((double)a[1] * (double)m1) + ((double)a[2] * (double)m2);

	return (det > 0.0) ? 0x10000 : (det < 0.0) ? -0x10000 : 0;
}

static inline __attribute__((always_inline)) int NativeModelGate_Camera(const struct NativeModelGate *g, u32 xy, u32 z, s32 *c)
{
	const s32 vx = (s16)(xy & 0xffffu);
	const s32 vy = (s16)(xy >> 16);
	const s32 vz = (s16)(z & 0xffffu);
	const s64 mac3 = (s64)((s64)g->trz << 12) + (g->r31 * vx) + (g->r32 * vy) + (g->r33 * vz);
	const s32 cz = (s32)(mac3 >> 12);

	if ((cz <= 0) || (cz > 0xffff))
	{
		return 0;
	}
	c[0] = NativeModelGate_Clamp30(((s64)((s64)g->trx << 12) + (g->r11 * vx) + (g->r12 * vy) + (g->r13 * vz)) >> 12);
	c[1] = NativeModelGate_Clamp30(((s64)((s64)g->try_ << 12) + (g->r21 * vx) + (g->r22 * vy) + (g->r23 * vz)) >> 12);
	c[2] = cz;
	return 1;
}

int NativeModelGate_CameraTest(const struct NativeModelGate *g, u32 xy0, u32 z0, u32 xy1, u32 z1, u32 xy2, u32 z2, s32 *sideOut)
{
	s32 a[3];
	s32 b[3];
	s32 c[3];

	if (!NativeModelGate_Camera(g, xy0, z0, a) || !NativeModelGate_Camera(g, xy1, z1, b) || !NativeModelGate_Camera(g, xy2, z2, c))
	{
		return 0;
	}
	*sideOut = NativeModelGate_DetSide(a, b, c);
	return 1;
}

int NativeModelGate_CameraTestFifo(const struct NativeModelGate *g, struct NativeModelGateCamFifo *f, int useRtps, int reuseFirstVertex, const u32 *xy3, const u32 *z3,
                                   s32 *sideOut)
{
	if (useRtps)
	{
		/* The walk shifted tempPacked by one since the last projection (and
		 * copied [0] into [1] on a bit-30 continuation): do the same here. */
		memcpy(f->c[0], f->c[1], sizeof(f->c[0]));
		memcpy(f->c[1], f->c[2], sizeof(f->c[0]));
		memcpy(f->c[2], f->c[3], sizeof(f->c[0]));
		f->ok[0] = f->ok[1];
		f->ok[1] = f->ok[2];
		f->ok[2] = f->ok[3];
		if (reuseFirstVertex)
		{
			memcpy(f->c[1], f->c[0], sizeof(f->c[0]));
			f->ok[1] = f->ok[0];
		}
		f->ok[3] = (u8)NativeModelGate_Camera(g, xy3[2], z3[2], f->c[3]);
	}
	else
	{
		f->ok[1] = (u8)NativeModelGate_Camera(g, xy3[0], z3[0], f->c[1]);
		f->ok[2] = (u8)NativeModelGate_Camera(g, xy3[1], z3[1], f->c[2]);
		f->ok[3] = (u8)NativeModelGate_Camera(g, xy3[2], z3[2], f->c[3]);
	}
	if (!f->ok[1] || !f->ok[2] || !f->ok[3])
	{
		return 0;
	}
	*sideOut = NativeModelGate_DetSide(f->c[1], f->c[2], f->c[3]);
	return 1;
}

void NativeModelGate_ToGte(const struct NativeModelGateFifo *f)
{
	MTC2(f->sxy[0], 12);
	MTC2(f->sxy[1], 13);
	MTC2(f->sxy[2], 14);
	MTC2(f->sz[0], 16);
	MTC2(f->sz[1], 17);
	MTC2(f->sz[2], 18);
	MTC2(f->sz[3], 19);
}

void NativeModelGate_FromGte(struct NativeModelGateFifo *f)
{
	f->sxy[0] = MFC2(12);
	f->sxy[1] = MFC2(13);
	f->sxy[2] = MFC2(14);
	f->sz[0] = (u16)MFC2(16);
	f->sz[1] = (u16)MFC2(17);
	f->sz[2] = (u16)MFC2(18);
	f->sz[3] = (u16)MFC2(19);
}

#endif
