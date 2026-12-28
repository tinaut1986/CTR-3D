/* Host check (run.sh): the render lists' frustum and distance tests against the same
 * tests through the software GTE. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common.h>
#include <psx/inline_c.h>

int g_dbg_gteCapture;
void GTECapture_NoteMatrix(const void *words8) { (void)words8; }
void GTECapture_Store(s16 sx, s16 sy, s64 sxFull, s64 syFull, u16 sz3, s32 hOverSz3, s16 vx, s16 vy, s16 vz) {}
int g_dbg_modelDepthCheck;
struct sData sdata_static;
u8 *gCTRNativeScratchpadBase;

#include "platform/native_gte_core.c"
#include "platform/native_inline_c.c"
#include "game/RenderLevel/RenderLists.c"

static unsigned long long s = 88172645463325252ull;
static u32 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (u32)s; }
static s32 pick(int bits) { return (s32)(rnd() & ((1u << bits) - 1)) - (s32)(1u << (bits - 1)); }

int main(int argc, char **argv)
{
	const long trials = (argc > 1) ? atol(argv[1]) : 1000000;
	long rejected = 0, edge = 0;

	for (long t = 0; t < trials; t++)
	{
		struct PushBufferFrustumPlane plane;
		struct PushBuffer pb;
		struct BoundingBox box;
		s16 p[3];
		const int wild = rnd() & 1;
		int a, b, sz;

		for (int k = 0; k < 3; k++) p[k] = (s16)pick(16);
		plane.normal.x = (s16)pick(wild ? 16 : 13); plane.normal.y = (s16)pick(wild ? 16 : 13); plane.normal.z = (s16)pick(wild ? 16 : 13);
		plane.halfDistance = (s16)pick(16);
		if ((rnd() & 3) == 0)
		{
			/* On the edge of the plane. */
			const s64 d = ((s64)plane.normal.x * p[0]) + ((s64)plane.normal.y * p[1]) + ((s64)plane.normal.z * p[2]);
			const s64 h = (d >> 13) + pick(2);
			if ((h >= -32768) && (h <= 32767)) { plane.halfDistance = (s16)h; edge++; }
		}
		a = RenderLists_FrustumRejectsCorner(&plane, p);
		b = RenderLists_FrustumRejectsCornerFast(&plane, p);
		rejected += a;
		if (a != b) { printf("MISMATCH plane %d %d %d %d point %d %d %d: %d %d\n", plane.normal.x, plane.normal.y, plane.normal.z, plane.halfDistance, p[0], p[1], p[2], a, b); return 1; }

		memset(&pb, 0, sizeof(pb));
		for (int k = 0; k < 9; k++) pb.matrix_ViewProj.m[k / 3][k % 3] = (s16)pick(wild ? 16 : 13);
		for (int k = 0; k < 3; k++) pb.matrix_ViewProj.t[k] = pick(17);
		pb.rect.w = 512; pb.rect.h = 216; pb.distanceToScreen_PREV = 0x100;
		pb.RenderListJmpIndex[5] = rnd() & 7;
		box.min.x = (s16)pick(16); box.min.y = (s16)pick(16); box.min.z = (s16)pick(16);
		box.max.x = (s16)pick(16); box.max.y = (s16)pick(16); box.max.z = (s16)pick(16);
		RenderLists_Load1P2PGteState(&pb);
		RenderLists_SelectBoxCorner(&box, pb.RenderListJmpIndex[5] & 7, p);
		CTR_GteLoadS16TripletV0(p);
		gte_rtps();
		gte_stsz(&sz);
		a = RenderLists_ProjectDistance(&pb, &box);
		if (a != sz) { printf("MISMATCH distance %d %d\n", a, sz); return 1; }
	}
	printf("render lists: %ld corners and distances equal, %ld rejected, %ld on an edge: OK\n", trials, rejected, edge);
	return 0;
}
