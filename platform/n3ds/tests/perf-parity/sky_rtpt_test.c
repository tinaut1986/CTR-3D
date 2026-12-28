/* Host check (run.sh): NativeModelGate_RtptFlags, game/DrawSky.c's fast path
 * (dumpreq `skyfast`), vs the software GTE's RTPT (op 0x0280030, sf=1 lm=0) on
 * random register files: SXY0-2, SZ1-3 and FLAG bits 16-18 must match. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <macros.h>
#include <psx/gtereg.h>
#include <psx/libgte.h>
#include <psx/inline_c.h>

int g_dbg_gteCapture;
void GTECapture_NoteMatrix(const void *words8) { (void)words8; }
void GTECapture_Store(s16 sx, s16 sy, s64 sxFull, s64 syFull, u16 sz3, s32 hOverSz3, s16 vx, s16 vy, s16 vz) {}
int g_dbg_modelDepthCheck;

#include "platform/native_gte_core.c"
#include "platform/native_inline_c.c"
#include "platform/native_model_gate.c"

static unsigned long long s = 88172645463325252ull;
static u32 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (u32)s; }
static s32 pick(int bits) { return (s32)(rnd() & ((1u << bits) - 1)) - (s32)(1u << (bits - 1)); }

int main(int argc, char **argv)
{
	long n = (argc > 1) ? atol(argv[1]) : 1000000, bad = 0, flagged = 0, clean = 0, i;
	for (i = 0; i < n; i++)
	{
		struct NativeModelGate g;
		u32 xy[3], z[3], f1, f2;
		int k, mode = rnd() % 6;
		/* rotation: 4.12 fixed, sky-like matrices plus wild ones */
		if (mode >= 4)
		{
			for (k = 0; k < 5; k++) CTC2(((u32)(u16)pick(14) << 16) | (u16)pick(14), k);
		}
		else
		{
			for (k = 0; k < 5; k++) CTC2(rnd(), k);
		}
		CTC2(0, 5); CTC2(0, 6); CTC2(0, 7);
		if (mode == 3) { CTC2(pick(20), 5); CTC2(pick(20), 6); CTC2(pick(24), 7); }
		CTC2(pick(27), 24); CTC2(pick(27), 25);           /* OFX OFY 16.16 */
		CTC2(rnd() & ((mode == 0) ? 0xffff : 0x3ff), 26); /* H */
		if (mode >= 4) { CTC2(256 << 16, 24); CTC2(120 << 16, 25); CTC2(256 + (rnd() & 255), 26); }
		CTC2(pick(16), 27); CTC2(pick(mode == 1 ? 32 : 26), 28); /* DQA DQB */
		for (k = 0; k < 3; k++)
		{
			int b = (mode == 2) ? 8 : (mode >= 4) ? 12 : 15;
			xy[k] = ((u32)(u16)pick(b + 1) << 16) | (u16)pick(b + 1);
			z[k] = (u16)pick(b + 1);
		}
		for (k = 12; k < 20; k++) MTC2(rnd(), k);
		NativeModelGate_Load(&g);
		f2 = NativeModelGate_RtptFlags(&g, xy[0], z[0], xy[1], z[1], xy[2], z[2]);
		MTC2(xy[0], 0); MTC2(z[0], 1); MTC2(xy[1], 2); MTC2(z[1], 3); MTC2(xy[2], 4); MTC2(z[2], 5);
		GTE_operator(0x0280030);
		f1 = CFC2(31);
		if ((f1 & 0x70000u) != 0) flagged++; else if (mode >= 4) clean++;
		if (((f1 & 0x70000u) != (f2 & 0x70000u)) || (MFC2(12) != g.fifo.sxy[0]) || (MFC2(13) != g.fifo.sxy[1]) || (MFC2(14) != g.fifo.sxy[2]) ||
		    ((u16)MFC2(17) != g.fifo.sz[1]) || ((u16)MFC2(18) != g.fifo.sz[2]) || ((u16)MFC2(19) != g.fifo.sz[3]))
		{
			if (bad < 5)
				printf("mismatch %ld mode %d: flag %08x vs %08x sxy %08x/%08x %08x/%08x %08x/%08x\n", i, mode, f1, f2, MFC2(12), g.fifo.sxy[0], MFC2(13),
				       g.fifo.sxy[1], MFC2(14), g.fifo.sxy[2]);
			bad++;
		}
	}
	/* The frame bbox (QueueDraw): the lean box against the corners one by one. */
	for (i = 0; i < n / 4; i++)
	{
		struct NativeModelGateBounds b;
		s32 lo[3] = {0x7fffffff, 0x7fffffff, 0x7fffffff}, hi[3] = {-0x7fffffff, -0x7fffffff, -0x7fffffff};
		s32 c[3][2];
		int k, a, wild = rnd() & 1;

		for (k = 0; k < 5; k++) CTC2(wild ? rnd() : (((u32)(u16)pick(14) << 16) | (u16)pick(14)), k);
		CTC2(pick(wild ? 30 : 16), 5); CTC2(pick(wild ? 30 : 16), 6); CTC2(pick(wild ? 30 : 18), 7);
		CTC2(256 << 16, 24); CTC2((rnd() & 0xff) << 16, 25); CTC2(rnd() & (wild ? 0xffff : 0x3ff), 26);
		for (k = 0; k < 3; k++)
		{
			c[k][0] = (s16)pick(wild ? 16 : 13);
			c[k][1] = (s16)(c[k][0] + 0x3fc);
		}
		for (k = 0; k < 8; k++)
		{
			MTC2(((u32)(u16)c[1][(k >> 1) & 1] << 16) | (u16)c[0][k & 1], 0);
			MTC2((u16)c[2][k >> 2], 1);
			GTE_operator(0x0180001);
			for (a = 0; a < 3; a++)
			{
				const s32 v = (a == 0) ? (s16)MFC2(14) : (a == 1) ? (s16)(MFC2(14) >> 16) : (s32)(u16)MFC2(19);

				lo[a] = (v < lo[a]) ? v : lo[a];
				hi[a] = (v > hi[a]) ? v : hi[a];
			}
		}
		NativeModelGate_BoxBounds(c[0][0], c[0][1], c[1][0], c[1][1], c[2][0], c[2][1], &b);
		if ((b.minX != lo[0]) || (b.maxX != hi[0]) || (b.minY != lo[1]) || (b.maxY != hi[1]) || (b.minZ != lo[2]) || (b.maxZ != hi[2]))
		{
			if (bad < 5) printf("box mismatch %ld: %d %d %d %d %d %d vs %d %d %d %d %d %d\n", i, b.minX, b.maxX, b.minY, b.maxY, b.minZ, b.maxZ, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
			bad++;
		}
	}
	printf("box bounds: trials=%ld\n", n / 4);
	printf("sky RTPT: trials=%ld flagged(16-18)=%ld realistic-unflagged=%ld mismatches=%ld\n", n, flagged, clean, bad);
	/* Rain drops: the lean line against RTPT with the second point repeated. */
	for (i = 0; i < n / 4; i++)
	{
		struct NativeModelGate g;
		struct NativeModelGateLine l;
		u32 xy[2], z[2];
		int k, ok, wild = rnd() & 1, over;

		for (k = 0; k < 5; k++) CTC2(wild ? rnd() : (((u32)(u16)pick(14) << 16) | (u16)pick(14)), k);
		CTC2(wild ? pick(24) : 0, 5); CTC2(wild ? pick(24) : 0, 6); CTC2(wild ? pick(24) : 0, 7);
		CTC2(256 << 16, 24); CTC2((rnd() & 0xff) << 16, 25); CTC2(rnd() & (wild ? 0xffff : 0x3ff), 26);
		for (k = 0; k < 2; k++)
		{
			xy[k] = ((u32)(u16)pick(wild ? 16 : 12) << 16) | (u16)pick(wild ? 16 : 12);
			z[k] = (u32)pick(wild ? 16 : 12);
		}
		NativeModelGate_Load(&g);
		ok = NativeModelGate_Line(&g, xy[0], z[0], xy[1], z[1], &l);
		MTC2(xy[0], 0); MTC2(z[0], 1); MTC2(xy[1], 2); MTC2(z[1], 3); MTC2(xy[1], 4); MTC2(z[1], 5);
		GTE_operator(0x0280030);
		over = (CFC2(31) >> 17) & 1;
		if ((ok == over) || (ok && (((u32)MFC2(12) != l.sxy[0]) || ((u32)MFC2(13) != l.sxy[1]))))
		{
			if (bad < 5) printf("line mismatch %ld: ok %d over %d %08x %08x vs %08x %08x\n", i, ok, over, l.sxy[0], l.sxy[1], MFC2(12), MFC2(13));
			bad++;
		}
	}
	printf("rain lines: trials=%ld\n", n / 4);
	return bad != 0;
}
