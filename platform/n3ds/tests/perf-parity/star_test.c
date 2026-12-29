/* Host check (run.sh): RenderStars with its kept table against the retail loop, on
 * random cameras: the same tiles in the same order, but for the ones beyond the left
 * and top margin, which cannot be seen (NativeModelGate_Stars). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common.h>
#include <psx/inline_c.h>

int g_dbg_gteCapture;
void GTECapture_NoteMatrix(const void *words8) { (void)words8; }
void GTECapture_Store(s16 sx, s16 sy, s64 sxFull, s64 syFull, u16 sz3, s32 hOverSz3, s16 vx, s16 vy, s16 vz) {}
int g_dbg_modelDepthCheck;
void NativeGpu_MarkStarRange(uintptr_t start, uintptr_t end) { (void)start; (void)end; }
uint32_t NativeGpuLinks_FromHostPointer(const void *p) { return (uint32_t)(uintptr_t)p & 0xffffffu; }
struct sData sdata_static;

#include "platform/native_gte_core.c"
#include "platform/native_inline_c.c"
#include "platform/native_model_gate.c"
#include "game/RenderStars.c"

static unsigned long long s = 88172645463325252ull;
static u32 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (u32)s; }
static double rf(void) { return (rnd() % 200001) / 100000.0 - 1.0; }

static u32 bufs[2][3 * 4096 + 16];
static int run(int fast, struct PushBuffer *pb, struct Stars *stars)
{
	static uint32_t ot[1024];
	struct PrimMem pm;

	memset(&pm, 0, sizeof(pm));
	pm.cursor = bufs[fast];
	pb->ptrOT = ot;
	g_dbg_starFast = fast;
	RenderStars(pb, &pm, stars, 1);
	return (int)(((u32 *)pm.cursor - bufs[fast]) / 3); /* the draw mode packet too */
}

int main(int argc, char **argv)
{
	const int trials = (argc > 1) ? atoi(argv[1]) : 1000;
	long tiles = 0, dropped = 0;

	for (int t = 0; t < trials; t++)
	{
		struct PushBuffer pb;
		struct Stars stars;
		double a[3][3];
		int nr, nf, i, k = 0;

		memset(&pb, 0, sizeof(pb));
		memset(&stars, 0, sizeof(stars));
		stars.numStars = 1 + rnd() % 2000;
		stars.spread = rnd() & 1;
		stars.seed = rnd() % 5;
		stars.distance = 1022;
		/* A random orthonormal basis, its rows scaled like the game's camera. */
		for (int r = 0; r < 3; r++)
		{
			double n;
			for (int c = 0; c < 3; c++) a[r][c] = rf();
			for (int q = 0; q < r; q++)
			{
				const double d = a[r][0] * a[q][0] + a[r][1] * a[q][1] + a[r][2] * a[q][2];
				for (int c = 0; c < 3; c++) a[r][c] -= d * a[q][c];
			}
			n = __builtin_sqrt(a[r][0] * a[r][0] + a[r][1] * a[r][1] + a[r][2] * a[r][2]) + 1e-6;
			for (int c = 0; c < 3; c++) { a[r][c] /= n; pb.matrix_ViewProj.m[r][c] = (s16)(a[r][c] * ((r == 1) ? 3500 : 4095)); }
		}
		pb.rect.w = 512; pb.rect.h = 216;
		pb.distanceToScreen_PREV = 0x80 + rnd() % 0x280;
		nr = run(0, &pb, &stars);
		nf = run(1, &pb, &stars);
		for (i = 0; i < nr - 1; i++)
		{
			const u32 *r = &bufs[0][i * 3], *f = &bufs[1][k * 3];
			const int x = (s16)r[2], y = (s16)(r[2] >> 16);

			if ((x < -NATIVE_STAR_MARGIN) || (y < -NATIVE_STAR_MARGIN)) { dropped++; continue; }
			if ((k >= nf - 1) || (r[1] != f[1]) || (r[2] != f[2]))
			{
				printf("MISMATCH trial %d star %d: %08x %08x vs %08x %08x\n", t, i, (unsigned)r[1], (unsigned)r[2], (unsigned)f[1], (unsigned)f[2]);
				return 1;
			}
			k++;
		}
		if (k != nf - 1) { printf("MISMATCH trial %d: %d extra\n", t, nf - 1 - k); return 1; }
		tiles += k;
	}
	printf("stars: %d cameras, %ld tiles equal, %ld out of sight left out: OK\n", trials, tiles, dropped);
	return 0;
}
