/*
 * Resident models vs the walk: every triangle RenderBucket_DrawFunc_Normal hands to
 * the native capture must be in the instance's resident mesh with the same three
 * vertices (GTE positions, colours, texels), and nothing else may be visible there.
 * The GPU's part (one-sided faces) is played here with the walk's own facing test.
 *
 *   resident N              N random models
 *   resident N ctr-u.bin    and every model, frame and half frame of the arcade,
 *                           adventure and level packs of a disc image
 *
 * One tree only (the working one), one translation unit, 32-bit like the game.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common.h>
#include <platform/native_renderer_types.h>
#include "platform/native_model_resident.h"

void Platform_LogInstrument(const char *f, ...) { (void)f; }
int g_dbg_modelDepthCheck;
struct sData sdata_static;
u8 *gCTRNativeScratchpadBase;
int g_dbg_bboxDepthStores;

/* ---- the capture, as a list */
struct Vtx { s16 x, y, z; u32 c; u16 u, v; };
struct Tri { struct Vtx v[3]; u16 textured, tpage, clut, pad; };
static struct Tri s_ref[8192], s_res[8192];
static int s_refN, s_resN;

int NativeModelEmit_BeginInstance(const struct InstDrawPerPlayer *idpp, const struct PushBuffer *pb, int forceSemiTrans, int specularLit,
                                  const struct Instance *inst, int ghostComposite, u32 fadeColorWord)
{
	(void)idpp; (void)pb; (void)forceSemiTrans; (void)specularLit; (void)inst; (void)ghostComposite; (void)fadeColorWord;
	return 1;
}
int NativeModelEmit_Triangle(const u32 *xy, const u32 *z, const int *c, const struct TextureLayout *tex, int blend)
{
	struct Tri *t = &s_ref[s_refN++];
	const u8 uv[3][2] = {{tex ? tex->u0 : 0, tex ? tex->v0 : 0}, {tex ? tex->u1 : 0, tex ? tex->v1 : 0}, {tex ? tex->u2 : 0, tex ? tex->v2 : 0}};
	(void)blend;
	memset(t, 0, sizeof(*t));
	for (int i = 0; i < 3; i++)
	{
		t->v[i].x = (s16)xy[i]; t->v[i].y = (s16)(xy[i] >> 16); t->v[i].z = (s16)z[i];
		t->v[i].c = (u32)c[i] & 0xffffff; t->v[i].u = uv[i][0]; t->v[i].v = uv[i][1];
	}
	if (tex) { t->textured = 1; t->tpage = tex->tpage; t->clut = tex->clut; }
	return 1;
}
int NativeModelEmit_Resident(const struct Instance *inst, const struct InstDrawPerPlayer *idpp, int depthFade) { (void)depthFade; (void)inst; (void)idpp; return 0; }
int NativeModelEmit_ResidentSplit(const struct Instance *inst, const struct InstDrawPerPlayer *idpp, int mode, int preTransform, int shade) { (void)inst; (void)idpp; (void)mode; (void)preTransform; (void)shade; return 0; }
#include "game/CTR/CTR_CycleTex.c"
void NativeModelEmit_EndInstance(void) {}
int NativeModelEmit_SkipRetailDraw(void) { return 1; }
int NativeModelEmit_SpecularEnabled(void) { return 1; }
void NativeModelFrame_Sample(const struct Instance *inst, const struct ModelHeader *mh, int lodIndex) { (void)inst; (void)mh; (void)lodIndex; }
int NativeWide_CullMarginX(int rectW) { (void)rectW; return 0; }
int NativeWide_MarginClassOn(int bit) { (void)bit; return 1; }
void NativeGpu_MarkUiHudRange(uintptr_t start, uintptr_t end, int group) { (void)start; (void)end; (void)group; }
void Unknown_8006c49c(u32 *a, u32 *b, u32 *c, u32 *d, u32 *e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
void Unknown_8006c558(u32 *a, u32 *b, u32 *c, u32 *d, u32 *e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
void Unknown_8006c600(u32 a, u32 b, u32 c, u32 d, u32 e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
void MATRIX_SET_r11r12r13r14r15(u32 a, u32 b, u32 c, u32 d, u32 e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
int NativeUiHud_LeanBuild(void) { return 0; } /* game/RenderBucket: the lean HUD frames */
s32 SquareRoot0_stub(s32 v) { return v >> 1; }
u32 NativeGpuLinks_FromHostPointer(const void *p) { return (u32)(uintptr_t)p & 0xffffff; }
#include "platform/native_gte_capture.c"
#include "platform/native_gte_core.c"
#include "platform/native_inline_c.c"
#include "platform/native_model_gate.c"
#include "game/OwnView.c"
#include "game/RenderBucket/RenderBucket_QueueExecute.c"

/* ---- what the resident file takes from the renderer and the backend */
#define N3DS_VRAM_CELL_DIM_X 64
#define N3DS_VRAM_CELL_DIM_Y 8
#ifndef VRAM_WIDTH
#define VRAM_WIDTH 1024
#endif
typedef enum { N3DS_TEXVIEW_OPAQUE, N3DS_TEXVIEW_PASS1, N3DS_TEXVIEW_PASS2 } N3DS_TexView;
static u16 vram[1024 * 512];
static u32 s_vramCellGen[1024], s_vramDirtyBumps;
static int N3DS_VRAMCellIndex(int x, int y) { return ((y / 8) * 16) + (x / 64); }
static TexFormat GetTPageFormat(int tpage) { return (TexFormat)((tpage >> 7) & 3); }
static void N3DS_DecodeAndTilePage(s16 p, s16 c, TexFormat f, N3DS_TexView v, int u0, int v0, int w, int h, int s, u16 *o)
{
	(void)p; (void)c; (void)f; (void)v; (void)s; (void)o;
	if ((u0 < 0) || (v0 < 0) || ((u0 + w) > 256) || ((v0 + h) > 256)) { printf("cell outside its page\n"); exit(1); }
}
static long s_allocated;
static void *N3DS_ModelRes_Alloc(unsigned n) { s_allocated += n; return aligned_alloc(16, n); }
static void N3DS_ModelRes_Free(void *p) { free(p); }
static int N3DS_ModelAtlas_Ensure(int unit) { return unit < 2; }
static void N3DS_ModelAtlas_UploadRect(int unit, int x, int y, int w, int h, const void *t)
{
	(void)t;
	if ((unit > 1) || ((x | y | w | h) & 7) || ((x + w) > 512) || ((y + h) > 512)) { printf("cell outside the atlas\n"); exit(1); }
}
static unsigned long N3DS_LinearFreeBytes(void) { return 32ul << 20; }
static void N3DS_FlushDcache(const void *p, unsigned n) { (void)p; (void)n; }
static unsigned long long N3DS_GetTickCount(void) { return 0; }
static unsigned long long N3DS_GetTickFrequency(void) { return 1; }
#include "platform/native_model_resident.c"

/* ---- comparison */
static int vcmp(const void *a, const void *b) { return memcmp(a, b, sizeof(struct Vtx)); }
static int tcmp(const void *a, const void *b) { return memcmp(a, b, sizeof(struct Tri)); }
static void canon(struct Tri *t, int n)
{
	for (int i = 0; i < n; i++) qsort(t[i].v, 3, sizeof(struct Vtx), vcmp);
	qsort(t, n, sizeof(*t), tcmp);
}

/* The visible triangles of one pass, in the walk's terms. */
static void expand(const struct NativeModelResMesh *m, const s16 *pos, const struct NativeModelGate *g, int flip, int pass)
{
	s_resN = 0;
	for (int gi = 0; gi < m->groupCount; gi++)
	{
		const struct NativeModelResGroup *grp = &m->groups[gi];
		if (grp->pass != pass) continue;
		for (u32 i = 0; i < grp->indexCount; i += 3)
		{
			struct Tri *t = &s_res[s_resN];
			u32 xy[3], z[3];
			s32 side;
			memset(t, 0, sizeof(*t));
			for (int k = 0; k < 3; k++)
			{
				const int vi = m->indices[grp->firstIndex + i + k];
				const struct NativeModelResConst *c = &m->consts[vi];
				t->v[k].x = pos[vi * 4]; t->v[k].y = pos[vi * 4 + 1]; t->v[k].z = pos[vi * 4 + 2];
				t->v[k].c = c->r | (c->g << 8) | (c->b << 16);
				xy[k] = (u16)t->v[k].x | ((u32)(u16)t->v[k].y << 16);
				z[k] = (u16)t->v[k].z;
				if (grp->unit >= 0)
				{
					const int ax = (c->u - 2) / 4, ay = (2046 - c->v) / 4;
					int ci;
					for (ci = 0; ci < s_mresCellCount; ci++)
					{
						const struct ModelResCell *q = &s_mresCells[ci];
						if ((q->unit == grp->unit) && (ax >= q->x) && (ax < q->x + q->w) && (ay >= q->y) && (ay < q->y + q->h)) break;
					}
					if (ci == s_mresCellCount) { printf("UV outside every cell\n"); exit(1); }
					t->textured = 1; t->tpage = s_mresCells[ci].tpage; t->clut = s_mresCells[ci].clut;
					t->v[k].u = (u16)(ax - s_mresCells[ci].x + s_mresCells[ci].srcU);
					t->v[k].v = (u16)(ay - s_mresCells[ci].y + s_mresCells[ci].srcV);
				}
			}
			if (!NativeModelGate_CameraTest(g, xy[0], z[0], xy[1], z[1], xy[2], z[2], &side)) continue;
			if (grp->cullable && (flip ? (side >= 0) : (side <= 0))) continue;
			s_resN++;
		}
	}
}

static u64 g_rng = 0x9E3779B97F4A7C15ull;
static u32 rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (u32)g_rng; }
static long s_tris, s_draws, s_unsupported;

static struct { struct Instance inst; struct InstDrawPerPlayer idpp; } s_blk;
static struct PushBuffer s_pb;

static void check(struct Model *model, struct ModelHeader *mh, struct ModelFrame *curr, struct ModelFrame *next, u32 *deltas, const char *what)
{
	/* The forced-blend writers are all in the blended pass. */
	static const u32 prims[4] = {RB_RETAIL_INST_PRIM_NORMAL, RB_RETAIL_INST_PRIM_DEPTH_FADE, RB_RETAIL_INST_PRIM_GHOST, RB_RETAIL_INST_PRIM_NORMAL};
	const int writer = (rnd() & 7) ? MODELRES_WRITER_NORMAL : (int)(1 + (rnd() & 1));
	static u32 ot[4096];
	static u8 prim[1 << 20];
	struct PrimMem pm;
	struct RenderBucketEntry entries[2];
	const struct NativeModelResMesh *mesh;
	const s16 *pos;
	struct NativeModelGate gate;
	struct InstDrawPerPlayer *idpp = &s_blk.idpp;
	const int s = 0x200 + (rnd() & 0xfff);

	memset(&s_blk, 0, sizeof(s_blk));
	memset(entries, 0, sizeof(entries));
	pm.start = prim; pm.cursor = prim; pm.end = prim + sizeof(prim); pm.guardEnd = pm.end - 4096;
	s_pb.rect.w = 512; s_pb.rect.h = 216; s_pb.distanceToScreen_PREV = 0x100 + (rnd() & 0xff);
	s_blk.inst.model = model;
	s_blk.inst.funcPtr[0] = (void *)(uintptr_t)0x8006c948U;
	s_blk.inst.funcPtr[1] = (void *)(uintptr_t)prims[writer];
	idpp->pushBuffer = &s_pb;
	for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) idpp->mvp.m[r][c] = (s16)((r == c ? s : 0) + (int)(rnd() & 0x7ff) - 0x400);
	idpp->mvp.t[0] = (int)(rnd() & 0x3ff) - 0x200; idpp->mvp.t[1] = (int)(rnd() & 0x3ff) - 0x200; idpp->mvp.t[2] = (int)(rnd() & 0xfff);
	idpp->instFlags = 0x40 | ((rnd() & 1) << 15);
	idpp->mh = mh; idpp->ptrCurrFrame = curr; idpp->ptrNextFrame = next; idpp->ptrDeltaArray = (int)(uintptr_t)deltas;
	idpp->ptrCommandList = mh->ptrCommandList; idpp->ptrTexLayout = mh->ptrTexLayout; idpp->ptrColorLayout = (u32)(uintptr_t)mh->ptrColors;
	idpp->depthOffset[0] = 0; idpp->depthOffset[1] = 64;
	idpp->otRangeNormal = (int)(uintptr_t)(ot + 512); idpp->otRangeSecondary = (int)(uintptr_t)(ot + 2048);
	idpp->unkEC = (int)RB_RETAIL_DRAWFUNC_NORMAL;
	idpp->unkF0 = next ? (int)0x8006b24cU : 0;
	entries[0].inst = &s_blk.inst; entries[0].instPlayerBase = &s_blk.inst;

	s_refN = 0;
	RenderBucket_Execute(entries, &pm);
	NativeModelGate_Load(&gate);
	NativeModelRes_FrameEdge();
	if (!NativeModelRes_Get(&s_blk.inst, idpp, writer, &mesh, &pos)) { s_unsupported++; return; }
	NativeModelRes_UpdateTextures();
	expand(mesh, pos, &gate, (idpp->instFlags >> 15) & 1, writer != MODELRES_WRITER_NORMAL);
	canon(s_ref, s_refN); canon(s_res, s_resN);
	if ((s_refN != s_resN) || (memcmp(s_ref, s_res, (size_t)s_refN * sizeof(struct Tri)) != 0))
	{
		printf("MISMATCH %s: walk %d triangles, resident %d\n", what, s_refN, s_resN);
		for (int i = 0, shown = 0; (i < s_refN) && (i < s_resN) && (shown < 3); i++)
		{
			if (memcmp(&s_ref[i], &s_res[i], sizeof(struct Tri)) == 0) continue;
			shown++;
			for (int w = 0; w < 2; w++)
			{
				const struct Tri *t = w ? &s_res[i] : &s_ref[i];
				printf("  %s tex=%d tpage=%x clut=%x", w ? "resident" : "walk    ", t->textured, t->tpage, t->clut);
				for (int k = 0; k < 3; k++) printf(" | %d %d %d c=%06x uv=%d,%d", t->v[k].x, t->v[k].y, t->v[k].z, (unsigned)t->v[k].c, t->v[k].u, t->v[k].v);
				printf("\n");
			}
		}
		exit(1);
	}
	s_tris += s_refN; s_draws++;
}

static void randomModel(void)
{
	static u32 cmd[512], colors[128], delta[512];
	static u8 frames[2][4096];
	static struct TextureLayout tl[64];
	static struct TextureLayout *tlp[64];
	struct Model model; struct ModelHeader mh;
	struct ModelFrame *f[2] = {(struct ModelFrame *)frames[0], (struct ModelFrame *)frames[1]};
	u8 seen[256] = {0};
	int n = 20 + rnd() % 400;

	memset(&model, 0, sizeof(model)); memset(&mh, 0, sizeof(mh));
	for (int i = 0; i < 128; i++) colors[i] = rnd() & 0xffffff;
	for (unsigned k = 0; k < sizeof(delta) / 4; k++) delta[k] = rnd();
	for (int i = 0; i < 64; i++)
	{
		const int u = rnd() % 200, v = rnd() % 200, sz = 1 + rnd() % 24;
		tl[i].u0 = u + rnd() % sz; tl[i].v0 = v + rnd() % sz; tl[i].u1 = u + rnd() % sz; tl[i].v1 = v + rnd() % sz; tl[i].u2 = u + rnd() % sz; tl[i].v2 = v + rnd() % sz;
		tl[i].clut = rnd() % 6; tl[i].tpage = (rnd() % 4) | ((rnd() % 4) << 5);
		tlp[i] = (rnd() % 16) ? &tl[i] : 0;
	}
	for (int s = 0; s < 2; s++)
	{
		for (int k = 0; k < 4096; k++) frames[s][k] = (u8)rnd();
		f[s]->pos.x = (s16)(rnd() & 0x3ff) - 0x200; f[s]->pos.y = (s16)(rnd() & 0x3ff) - 0x200; f[s]->pos.z = (s16)(rnd() & 0x3ff) - 0x200;
		f[s]->vertexOffset = 0x1c;
	}
	cmd[0] = 64;
	for (int i = 1; i <= n; i++)
	{
		/* Vertex cache slots share the scratchpad with the colours (8 against 4
		 * bytes each); real models start them past their palette. */
		u32 fl = 0, slot = 32 + rnd() % 200, c;
		if (rnd() % 8 == 0) fl |= 0x80;
		if (rnd() % 6 == 0) fl |= 0x40;
		if ((rnd() % 5 == 0) && seen[slot]) fl |= 4;
		fl |= rnd() & 0x38;
		c = (fl << 24) | (slot << 16) | ((rnd() % 64) << 9) | (rnd() % 65);
		if (rnd() % 40 == 0) c &= 0x7fff & ~0x100u;
		else if ((c >> 16) == 0) c |= 0x10000;
		if ((c >> 16) != 0) seen[(c >> 16) & 0xff] = 1;
		cmd[i] = c;
	}
	cmd[n + 1] = 0xffffffff;
	mh.ptrCommandList = (u32)(uintptr_t)cmd; mh.ptrColors = colors; mh.ptrTexLayout = (rnd() % 8) ? tlp : 0; mh.ptrFrameData = f[0];
	model.numHeaders = 1; model.headers = &mh;
	NativeModelRes_Invalidate();
	for (int k = 0; k < MODELRES_IDLE_FRAMES; k++) NativeModelRes_FrameEdge();
	if ((mh.ptrTexLayout != 0) && (rnd() % 3 == 0))
	{
		/* Entries that cycle, unusable until the first cycle as in a level just loaded.
		 * Flag 2: the game leaves the chain alone, and it may not even end. */
		static u32 chain[256];
		u32 *w = chain;
		const int links = 1 + rnd() % 4;
		for (int i = 0; i < links; i++)
		{
			struct AnimTex *at = (struct AnimTex *)w;
			const int slot = rnd() % 64, frames4 = 1 + rnd() % 5;
			at->ptrActiveTex = (int *)&tlp[slot]; at->numFrames = frames4; at->frameOffset = rnd() % 8; at->frameSkip = rnd() % 3; at->frameCurr = 0;
			w = (u32 *)(at + 1);
			for (int k = 0; k < frames4; k++) *w++ = (u32)(uintptr_t)&tl[rnd() % 64];
			tlp[slot] = (struct TextureLayout *)4;
		}
		*w = (u32)(uintptr_t)chain;
		mh.animtex = (struct AnimTex *)chain;
		ModelRes_Ready();
		ModelRes_WarmModel(&model);
		for (int k = 0; k < 6; k++)
		{
			const int before = s_mresMeshCount;
			CTR_CycleTex_Model(mh.animtex, rnd() % 200);
			check(&model, &mh, f[k & 1], 0, 0, "random, cycling textures");
			if ((k == 0) && (before < MODELRES_WARM_VARIANTS) && (s_mresMeshCount != before) && (s_mresMeshes[before].writer == MODELRES_WRITER_NORMAL)) { printf("a set of textures was not built ahead\n"); exit(1); }
		}
		mh.flags = 2; chain[0] = 1; s_mresCycleCount = 0;
		ModelRes_WarmModel(&model);
		if (!ModelRes_IsRewritten(&model, &mh)) { printf("flag 2 not left alone\n"); exit(1); }
		mh.flags = 0; mh.animtex = 0;
		return;
	}
	{
		u32 *d = (rnd() & 1) ? delta : 0;
		check(&model, &mh, f[0], 0, d, "random");
		check(&model, &mh, f[0], f[1], d, "random, half frame");
		check(&model, &mh, f[1], 0, d, "random");
	}
}

/* ---- disc image */
static u8 *readFile(FILE *f, int lba, int size)
{
	u8 *b = aligned_alloc(16, (size + 4095) & ~2047);
	for (int o = 0; o < size; o += 2048, lba++) { fseek(f, (long)lba * 2352 + 24, SEEK_SET); if (fread(b + o, 1, 2048, f) != 2048) { printf("short read\n"); exit(1); } }
	return b;
}
static void checkModel(struct Model *m)
{
	char what[64];
	for (int h = 0; h < m->numHeaders; h++)
	{
		struct ModelHeader *mh = &m->headers[h];
		if (!mh->ptrCommandList || !mh->ptrColors) continue;
		snprintf(what, sizeof(what), "%.16s", mh->name);
		if (mh->ptrFrameData && !mh->numAnimations) check(m, mh, mh->ptrFrameData, 0, 0, what);
		for (u32 a = 0; a < mh->numAnimations; a++)
		{
			struct ModelAnim *an = mh->ptrAnimations[a];
			const int half = an->numFrames >> 15, n = an->numFrames & 0x7fff;
			const int stored = half ? (n + 1) / 2 : n;
			for (int k = 0; k < stored; k++)
			{
				struct ModelFrame *c = (struct ModelFrame *)((u8 *)(an + 1) + k * an->frameSize);
				check(m, mh, c, 0, an->ptrDeltaArray, what);
				if (half && (k + 1 < stored)) check(m, mh, c, (struct ModelFrame *)((u8 *)c + an->frameSize), an->ptrDeltaArray, what);
			}
		}
	}
}
static void checkPack(FILE *f, const u32 *big, int index, int isLevel)
{
	u8 *b = readFile(f, 276 + big[2 + index * 2], big[3 + index * 2]), *d = b + 4;
	int map = *(int *)b, n;
	struct Model **list;
	if ((map < 0) || (map > (int)big[3 + index * 2])) { free(b); return; }
	n = *(int *)(d + map) / 4;
	for (int i = 0; i < n; i++) { u32 o = ((u32 *)(d + map + 4))[i] & ~3u; *(u32 *)(d + o) += (u32)(uintptr_t)d; }
	NativeModelRes_Invalidate();
	for (int k = 0; k < MODELRES_IDLE_FRAMES; k++) NativeModelRes_FrameEdge();
	s_allocated = 0;
	list = isLevel ? ((struct Level *)d)->ptrModelsPtrArray : (struct Model **)(d + 4);
	n = isLevel ? (int)((struct Level *)d)->numModels : 1000;
	/* As a level load does: every mesh ahead, then the game's cycle before each frame. */
	ModelRes_Ready();
	for (int i = 0; (i < n) && list[i]; i++) ModelRes_WarmModel(list[i]);
	for (int i = 0; (i < n) && list[i]; i++)
	{
		int cycles = 0;
		for (int h = 0; h < list[i]->numHeaders; h++)
		{
			const struct ModelHeader *mh = &list[i]->headers[h];
			if (mh->animtex == 0) continue;
			cycles = 1;
			printf("  cycling: %.16s flags %d\n", mh->name, mh->flags);
		}
		for (int timer = 0; timer < (cycles ? 24 : 1); timer += 5)
		{
			struct Model *one[2] = {list[i], 0};
			CTR_CycleTex_AllModels(1, one, timer);
			checkModel(list[i]);
		}
	}
	printf("file %3d: meshes %3d frames %4d cells %3d atlas %3d+%3d lines, %4ld KiB%s\n", index, s_mresMeshCount, s_mresFrameCount, s_mresCellCount, s_mresUnitY[0], s_mresUnitY[1],
	       s_allocated >> 10, s_mresFull ? "  FULL" : "");
	free(b);
}

int main(int argc, char **argv)
{
	int trials = argc > 1 ? atoi(argv[1]) : 2000;
	gCTRNativeScratchpadBase = aligned_alloc(64, 0x4000);
	memset(gCTRNativeScratchpadBase, 0, 0x4000);
	for (int i = 0; i < trials; i++) randomModel();
	printf("random: %d models, %ld draws, %ld triangles, %ld not representable: OK\n", trials, s_draws, s_tris, s_unsupported);
	if (argc > 2)
	{
		FILE *f = fopen(argv[2], "rb");
		const u32 *big;
		if (!f) { perror(argv[2]); return 1; }
		big = (const u32 *)readFile(f, 276, 8 + 608 * 8);
		s_draws = s_tris = s_unsupported = 0;
		for (int i = 260; i < 292; i++) checkPack(f, big, i, 0);
		for (int i = 324; i < 332; i++) checkPack(f, big, i, 0);
		for (int i = 1; i < 144; i += 8) checkPack(f, big, i, 1);
		printf("disc: %ld draws, %ld triangles, %ld not representable: OK\n", s_draws, s_tris, s_unsupported);
	}
	return 0;
}
