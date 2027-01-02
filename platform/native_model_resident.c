/*
 * native_model_resident.c -- models as resident GPU meshes.
 * include/platform/native_model_resident.h has the design.
 *
 * The rules for what a triangle looks like (which command keys its texture, which
 * side is visible, how a position is packed) are RenderBucket_DrawFunc_Normal's.
 * platform/n3ds/tests/perf-parity/resident_main.c holds the two against each other.
 *
 * Must follow platform/n3ds/native_renderer_3ds.c and native_gpu.c in the unity
 * TU: it decodes textures with their functions.
 */

#include "platform/native_model_resident.h"

#if defined(CTR_NATIVE) && defined(CTR_NATIVE_MODEL_RENDERER) && CTR_NATIVE_MODEL_RENDERER && (defined(__3DS__) || (defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT))

#if !defined(__3DS__)
#define N3DS_ModelRes_Alloc(bytes) NativeGlModel_Alloc(bytes)
#define N3DS_ModelRes_Free(p)      NativeGlModel_Free(p)
#define N3DS_FlushDcache(p, bytes) NativeGlModel_Written(p, bytes)
#define N3DS_LinearFreeBytes()     0x7ffffffful
#define N3DS_GetTickCount()        0ull
#define N3DS_GetTickFrequency()    1ull
#endif

int g_dbg_modelResident = 1;

#define MODELRES_MAX_MESHES   512
#define MODELRES_MESH_HASH    1024 /* power of two */
#define MODELRES_MAX_FRAMES   6144
#define MODELRES_FRAME_HASH   8192 /* power of two */
#define MODELRES_MAX_CELLS    1024
#define MODELRES_MAX_SHELVES  128
#define MODELRES_ATLAS_UNITS  2
#define MODELRES_ATLAS_DIM    512
#define MODELRES_MAX_VERTS    2048
#define MODELRES_MAX_TRIS     2048
#define MODELRES_VERT_HASH    4096 /* power of two */
#define MODELRES_MAX_RECTS    256
#define MODELRES_CHUNK_BYTES  (256u * 1024u)
#define MODELRES_MAX_CHUNKS   20
/* Linear memory left to everybody else (the next level's track atlas and mesh). */
#define MODELRES_LINEAR_RESERVE (4u * 1024u * 1024u)
/* Texture cycles of one level. */
#define MODELRES_MAX_CYCLES    32
/* How far a model's texture cycle is followed when its meshes are built. */
#define MODELRES_WARM_TIMER    256
#define MODELRES_WARM_VARIANTS 32
/* Frames without a resident draw before memory the GPU may be reading is reused. */
#define MODELRES_IDLE_FRAMES  3

struct ModelResFrame
{
	const struct ModelFrame *curr;
	const struct ModelFrame *next;
	const s16 *positions;
	u16 mesh;
};

struct ModelResCell
{
	u16 tpage, clut;
	u8 view, unit, decoded, _pad;
	s16 srcU, srcV, w, h;
	s16 x, y;
	u32 vramGen; /* sum of the source's VRAM cell generations when last checked */
	u32 hash;    /* of the source texels and CLUT */
};

struct ModelResShelf
{
	s16 unit, y, h, x;
};

global_variable struct NativeModelResMesh s_mresMeshes[MODELRES_MAX_MESHES];
global_variable int s_mresMeshCount;
global_variable u16 s_mresMeshHash[MODELRES_MESH_HASH]; /* index + 1 */
global_variable struct ModelResFrame s_mresFrames[MODELRES_MAX_FRAMES];
global_variable int s_mresFrameCount;
global_variable u16 s_mresFrameHash[MODELRES_FRAME_HASH]; /* index + 1 */
global_variable struct ModelResCell s_mresCells[MODELRES_MAX_CELLS];
global_variable int s_mresCellCount;
global_variable struct ModelResShelf s_mresShelves[MODELRES_MAX_SHELVES];
global_variable int s_mresShelfCount;
global_variable int s_mresUnitY[MODELRES_ATLAS_UNITS];

global_variable u8 *s_mresChunks[MODELRES_MAX_CHUNKS];
global_variable int s_mresChunkCount;
global_variable u32 s_mresChunkUsed;
global_variable const struct AnimTex *s_mresCycles[MODELRES_MAX_CYCLES]; /* the chains the game steps every frame */
global_variable int s_mresCycleCount;
global_variable int s_mresFull; /* out of memory or table room: logged once per level */

global_variable int s_mresResetPending;
global_variable u32 s_mresGeneration; /* counts resets: memory taken under an older one is gone */
global_variable u32 s_mresFrameNo;
global_variable u32 s_mresLastUse;
global_variable u32 s_mresCheckedBumps;
global_variable int s_mresCheckedCells;

/* 64 frames of counters, for the [MDLRES] line. */
global_variable u32 s_mresStatDrawn, s_mresStatDeclined, s_mresStatBaked, s_mresStatDecoded, s_mresStatFrames;

/* ------------------------------------------------------------------ memory */

internal void *ModelRes_Alloc(u32 bytes)
{
	void *p;

	bytes = (bytes + 15u) & ~15u;
	if (bytes > MODELRES_CHUNK_BYTES)
	{
		return NULL;
	}
	if ((s_mresChunkCount == 0) || ((s_mresChunkUsed + bytes) > MODELRES_CHUNK_BYTES))
	{
		if ((s_mresChunkCount >= MODELRES_MAX_CHUNKS) || (N3DS_LinearFreeBytes() < (MODELRES_LINEAR_RESERVE + MODELRES_CHUNK_BYTES)))
		{
			return NULL;
		}
		s_mresChunks[s_mresChunkCount] = (u8 *)N3DS_ModelRes_Alloc(MODELRES_CHUNK_BYTES);
		if (s_mresChunks[s_mresChunkCount] == NULL)
		{
			return NULL;
		}
		s_mresChunkCount++;
		s_mresChunkUsed = 0;
	}
	p = s_mresChunks[s_mresChunkCount - 1] + s_mresChunkUsed;
	s_mresChunkUsed += bytes;
	return p;
}

internal void ModelRes_NoteFull(const char *what)
{
	if (!s_mresFull)
	{
		s_mresFull = 1;
		Platform_LogInstrument("[MDLRES] no room for %s: meshes=%d frames=%d cells=%d chunks=%d, the rest stays on the capture path\n", what, s_mresMeshCount,
		                       s_mresFrameCount, s_mresCellCount, s_mresChunkCount);
	}
}

internal void ModelRes_Reset(void)
{
	int i;

	for (i = 0; i < s_mresChunkCount; i++)
	{
		N3DS_ModelRes_Free(s_mresChunks[i]);
		s_mresChunks[i] = NULL;
	}
	s_mresChunkCount = 0;
	s_mresChunkUsed = 0;
	s_mresMeshCount = 0;
	s_mresFrameCount = 0;
	s_mresCellCount = 0;
	s_mresShelfCount = 0;
	s_mresCycleCount = 0;
	s_mresCheckedCells = 0;
	s_mresFull = 0;
	memset(s_mresMeshHash, 0, sizeof(s_mresMeshHash));
	memset(s_mresFrameHash, 0, sizeof(s_mresFrameHash));
	memset(s_mresUnitY, 0, sizeof(s_mresUnitY));
	s_mresGeneration++;
	s_mresResetPending = 0;
}

void NativeModelRes_Invalidate(void)
{
	s_mresResetPending = 1;
}

/* Reuse the memory only when no frame the GPU may still be drawing refers to it. */
internal int ModelRes_Ready(void)
{
	if (!s_mresResetPending)
	{
		return 1;
	}
	if ((s_mresChunkCount != 0) && ((s_mresFrameNo - s_mresLastUse) < MODELRES_IDLE_FRAMES))
	{
		return 0;
	}
	ModelRes_Reset();
	return 1;
}

void NativeModelRes_FrameEdge(void)
{
	s_mresFrameNo++;
	if (++s_mresStatFrames >= 64)
	{
		if ((s_mresStatDrawn + s_mresStatDeclined) != 0)
		{
			Platform_LogInstrument("[MDLRES] f=64 drawn=%lu declined=%lu baked=%lu decoded=%lu | meshes=%d frames=%d cells=%d chunks=%d atlasY=%d,%d linFree=%lu KiB\n",
			                       (unsigned long)s_mresStatDrawn, (unsigned long)s_mresStatDeclined, (unsigned long)s_mresStatBaked, (unsigned long)s_mresStatDecoded,
			                       s_mresMeshCount, s_mresFrameCount, s_mresCellCount, s_mresChunkCount, s_mresUnitY[0], s_mresUnitY[1], N3DS_LinearFreeBytes() / 1024ul);
		}
		s_mresStatDrawn = s_mresStatDeclined = s_mresStatBaked = s_mresStatDecoded = s_mresStatFrames = 0;
	}
}

/* ---------------------------------------------------------------- textures */

struct ModelResRect
{
	u16 tpage, clut;
	s16 u0, v0, u1, v1; /* half open */
	s16 cell, cellBlend; /* the opaque (or PASS1) cell and the PASS2 one */
};

static inline int ModelRes_Min(int a, int b)
{
	return (a < b) ? a : b;
}

static inline int ModelRes_Max(int a, int b)
{
	return (a > b) ? a : b;
}

internal int ModelRes_RoundedArea(int u0, int v0, int u1, int v1)
{
	return ((u1 - u0 + 7) & ~7) * ((v1 - v0 + 7) & ~7);
}

#if defined(__3DS__)
internal int ModelRes_PlaceCell(int w, int h, int *unitOut, int *xOut, int *yOut)
{
	int i, best = -1, unit;

	for (i = 0; i < s_mresShelfCount; i++)
	{
		const struct ModelResShelf *s = &s_mresShelves[i];

		if ((s->h >= h) && ((s->x + w) <= MODELRES_ATLAS_DIM) && ((best < 0) || (s->h < s_mresShelves[best].h)))
		{
			best = i;
		}
	}
	/* A shelf much taller than the cell wastes more than a new one, while there is room. */
	if ((best < 0) || (s_mresShelves[best].h > (h * 2)))
	{
		for (unit = 0; unit < MODELRES_ATLAS_UNITS; unit++)
		{
			if (((s_mresUnitY[unit] + h) <= MODELRES_ATLAS_DIM) && (s_mresShelfCount < MODELRES_MAX_SHELVES) && N3DS_ModelAtlas_Ensure(unit))
			{
				best = s_mresShelfCount++;
				s_mresShelves[best].unit = (s16)unit;
				s_mresShelves[best].y = (s16)s_mresUnitY[unit];
				s_mresShelves[best].h = (s16)h;
				s_mresShelves[best].x = 0;
				s_mresUnitY[unit] += h;
				break;
			}
		}
	}
	if (best < 0)
	{
		return 0;
	}
	*unitOut = s_mresShelves[best].unit;
	*xOut = s_mresShelves[best].x;
	*yOut = s_mresShelves[best].y;
	s_mresShelves[best].x += (s16)w;
	return 1;
}

internal int ModelRes_FindOrAddCell(const struct ModelResRect *r, int view)
{
	struct ModelResCell *c;
	int i, w, h, unit, x, y;

	for (i = 0; i < s_mresCellCount; i++)
	{
		c = &s_mresCells[i];
		if ((c->tpage == r->tpage) && (c->clut == r->clut) && (c->view == view) && (r->u0 >= c->srcU) && (r->v0 >= c->srcV) && (r->u1 <= (c->srcU + c->w)) &&
		    (r->v1 <= (c->srcV + c->h)))
		{
			return i;
		}
	}

	w = (r->u1 - r->u0 + 7) & ~7;
	h = (r->v1 - r->v0 + 7) & ~7;
	if ((s_mresCellCount >= MODELRES_MAX_CELLS) || !ModelRes_PlaceCell(w, h, &unit, &x, &y))
	{
		return -1;
	}
	c = &s_mresCells[s_mresCellCount];
	memset(c, 0, sizeof(*c));
	c->tpage = r->tpage;
	c->clut = r->clut;
	c->view = (u8)view;
	c->unit = (u8)unit;
	/* The rounded-up rectangle must stay inside the 256x256 page. */
	c->srcU = (s16)(((r->u0 + w) > 256) ? (256 - w) : r->u0);
	c->srcV = (s16)(((r->v0 + h) > 256) ? (256 - h) : r->v0);
	c->w = (s16)w;
	c->h = (s16)h;
	c->x = (s16)x;
	c->y = (s16)y;
	return s_mresCellCount++;
}

/* Generation sum and content hash of a cell's source. */
internal u32 ModelRes_CellSource(const struct ModelResCell *c, u32 *hashOut)
{
	const TexFormat format = GetTPageFormat((int)(s16)c->tpage);
	const int shift = (format == TF_4_BIT) ? 2 : (format == TF_8_BIT) ? 1 : 0;
	const int x0 = ((c->tpage & 0xF) * 64) + (c->srcU >> shift);
	const int x1 = ((c->tpage & 0xF) * 64) + ((c->srcU + c->w - 1) >> shift);
	const int y0 = ((c->tpage & 0x10) ? 256 : 0) + c->srcV;
	const int y1 = y0 + c->h - 1;
	const int clutX = (c->clut & 0x3F) * 16;
	const int clutY = c->clut >> 6;
	const int clutN = (format == TF_4_BIT) ? 16 : (format == TF_8_BIT) ? 256 : 0;
	u32 gen = 0;
	int x, y;

	if (hashOut == NULL)
	{
		for (y = y0 / N3DS_VRAM_CELL_DIM_Y; y <= y1 / N3DS_VRAM_CELL_DIM_Y; y++)
		{
			for (x = x0 / N3DS_VRAM_CELL_DIM_X; x <= x1 / N3DS_VRAM_CELL_DIM_X; x++)
			{
				gen += s_vramCellGen[N3DS_VRAMCellIndex((x * N3DS_VRAM_CELL_DIM_X) & (VRAM_WIDTH - 1), y * N3DS_VRAM_CELL_DIM_Y)];
			}
		}
		if (clutN != 0)
		{
			for (x = clutX / N3DS_VRAM_CELL_DIM_X; x <= (clutX + clutN - 1) / N3DS_VRAM_CELL_DIM_X; x++)
			{
				gen += s_vramCellGen[N3DS_VRAMCellIndex((x * N3DS_VRAM_CELL_DIM_X) & (VRAM_WIDTH - 1), clutY)];
			}
		}
	}
	else
	{
		u32 hash = 2166136261u;

		for (y = y0; y <= y1; y++)
		{
			for (x = x0; x <= x1; x++)
			{
				hash = (hash ^ vram[(y * VRAM_WIDTH) + (x & (VRAM_WIDTH - 1))]) * 16777619u;
			}
		}
		for (x = 0; x < clutN; x++)
		{
			hash = (hash ^ vram[(clutY * VRAM_WIDTH) + ((clutX + x) & (VRAM_WIDTH - 1))]) * 16777619u;
		}
		*hashOut = hash;
	}
	return gen;
}

void NativeModelRes_UpdateTextures(void)
{
	static u16 s_tiled[256 * 256];
	const u32 bumps = s_vramDirtyBumps;
	const int count = s_mresCellCount;
	/* Nothing written to VRAM since the last check: only the new cells. */
	int i = (bumps == s_mresCheckedBumps) ? s_mresCheckedCells : 0;

	for (; i < count; i++)
	{
		struct ModelResCell *c = &s_mresCells[i];
		const u32 gen = ModelRes_CellSource(c, NULL);
		u32 hash;

		if (c->decoded && (c->vramGen == gen))
		{
			continue;
		}
		c->vramGen = gen;
		/* The dirty cells are coarser than a texture: most writes near one leave it as it was. */
		ModelRes_CellSource(c, &hash);
		if (c->decoded && (c->hash == hash))
		{
			continue;
		}
		c->hash = hash;
		c->decoded = 1;
		N3DS_DecodeAndTilePage((s16)c->tpage, (s16)c->clut, GetTPageFormat((int)(s16)c->tpage), (N3DS_TexView)c->view, c->srcU, c->srcV, c->w, c->h, c->w / 8, s_tiled);
		N3DS_ModelAtlas_UploadRect(c->unit, c->x, c->y, c->w, c->h, s_tiled);
		s_mresStatDecoded++;
	}
	s_mresCheckedBumps = bumps;
	s_mresCheckedCells = count;
}

#else

/* The shaders read PS1 VRAM: nothing to decode. */
void NativeModelRes_UpdateTextures(void)
{
}

#endif

/* ------------------------------------------------------------------ meshes */

struct ModelResTri
{
	u16 stream[3];
	u32 color[3];
	const struct TextureLayout *tex; /* NULL = untextured */
	s16 rect;
	u8 cullable;
};

/* Build-time scratch (game thread only). */
global_variable struct ModelResTri s_mresTris[MODELRES_MAX_TRIS];
global_variable struct NativeModelResConst s_mresVerts[MODELRES_MAX_VERTS];
global_variable u16 s_mresVertStream[MODELRES_MAX_VERTS];
global_variable u16 s_mresVertHash[MODELRES_VERT_HASH]; /* index + 1 */
global_variable u16 s_mresIndices[MODELRES_MAX_TRIS * 3 * 2]; /* a blended face is there twice */
global_variable u8 s_mresIndexGroup[MODELRES_MAX_TRIS * 2];

/* RenderBucket_DrawFunc_Normal's walk, keeping the triangles instead of drawing
 * them. Returns their number, or -1 for a list it cannot represent. */
internal int ModelRes_Walk(const u32 *commands, const u32 *colors, struct TextureLayout *const *textures, int *streamCountOut)
{
	const u32 *cmd = commands + 1;
	s32 cached[256];
	s32 stream[4] = {-1, -1, -1, -1};
	u32 color[4] = {0, 0, 0, 0};
	u32 primCommand = 0;
	u32 stripLength = 0;
	int streamCount = 0, tris = 0;

	memset(cached, 0xff, sizeof(cached));
	for (; *cmd != 0xffffffffu; cmd++)
	{
		const u32 command = *cmd;
		const u32 flags = command >> 24;
		const u32 slot = (command >> 16) & 0xff;
		u32 draw;
		struct ModelResTri *tri;
		const struct TextureLayout *tex = NULL;
		int k;

		if ((command >> 16) == 0)
		{
			color[1] = color[2] = colors[((command >> 7) & 0x1fc) / 4];
			color[3] = colors[(command & 0x1fc) / 4];
			continue;
		}

		stream[0] = stream[1];
		stream[1] = stream[2];
		stream[2] = stream[3];
		color[0] = color[1];
		color[1] = color[2];
		color[2] = color[3];
		if ((flags & 4) == 0)
		{
			cached[slot] = streamCount++;
		}
		stream[3] = cached[slot];
		color[3] = colors[((command >> 7) & 0x1fc) / 4];

		if (((flags & 0x80) != 0) || (stripLength == 0))
		{
			primCommand = command;
		}
		if ((flags & 0x80) != 0)
		{
			stripLength = 0;
		}
		if ((stripLength > 2) && ((flags & 0x40) != 0))
		{
			stream[1] = stream[0];
			color[1] = color[0];
		}
		if (stripLength < 2)
		{
			stripLength++;
			continue;
		}
		draw = (stripLength == 2) ? primCommand : command;
		stripLength++;

		if ((draw & 0x1ff) != 0)
		{
			if (textures == NULL)
			{
				continue; /* RenderBucket_GetCommandTexture: not valid, not drawn */
			}
			tex = textures[(draw & 0x1ff) - 1];
		}
		if ((stream[1] < 0) || (stream[2] < 0) || (stream[3] < 0) || (tris >= MODELRES_MAX_TRIS) || (streamCount > 0xffff))
		{
			return -1;
		}
		tri = &s_mresTris[tris++];
		for (k = 0; k < 3; k++)
		{
			tri->stream[k] = (u16)stream[k + 1];
			tri->color[k] = color[k + 1] & 0xffffffu;
		}
		tri->tex = tex;
		tri->rect = -1;
		/* Bit 28: one side only. Bit 29 picks which; it is folded into the winding
		 * when the indices are written (cullable 2 = swap). */
		tri->cullable = (u8)(((draw >> 28) & 1) ? (((draw >> 29) & 1) ? 2 : 1) : 0);
	}
	*streamCountOut = streamCount;
	return tris;
}

#if defined(__3DS__)
internal int ModelRes_CollectRects(struct ModelResRect *rects, int triCount, int forceBlend)
{
	int count = 0, merged, i, j, t;

	for (t = 0; t < triCount; t++)
	{
		const struct TextureLayout *tex = s_mresTris[t].tex;
		struct ModelResRect r;

		if (tex == NULL)
		{
			continue;
		}
		r.tpage = tex->tpage;
		r.clut = tex->clut;
		r.u0 = (s16)ModelRes_Min(tex->u0, ModelRes_Min(tex->u1, tex->u2));
		r.v0 = (s16)ModelRes_Min(tex->v0, ModelRes_Min(tex->v1, tex->v2));
		r.u1 = (s16)(ModelRes_Max(tex->u0, ModelRes_Max(tex->u1, tex->u2)) + 1);
		r.v1 = (s16)(ModelRes_Max(tex->v0, ModelRes_Max(tex->v1, tex->v2)) + 1);
		r.cell = r.cellBlend = -1;
		for (i = 0; i < count; i++)
		{
			const struct ModelResRect *q = &rects[i];

			if ((q->tpage == r.tpage) && (q->clut == r.clut) && (r.u0 >= q->u0) && (r.v0 >= q->v0) && (r.u1 <= q->u1) && (r.v1 <= q->v1))
			{
				break;
			}
		}
		if (i == count)
		{
			if (count >= MODELRES_MAX_RECTS)
			{
				return -1;
			}
			rects[count++] = r;
		}
	}

	/* Join two rectangles whenever one cell for both is no larger than two. */
	do
	{
		merged = 0;
		for (i = 0; i < count; i++)
		{
			for (j = i + 1; j < count; j++)
			{
				struct ModelResRect *a = &rects[i];
				const struct ModelResRect *b = &rects[j];
				const int u0 = ModelRes_Min(a->u0, b->u0), v0 = ModelRes_Min(a->v0, b->v0), u1 = ModelRes_Max(a->u1, b->u1), v1 = ModelRes_Max(a->v1, b->v1);

				if ((a->tpage == b->tpage) && (a->clut == b->clut) &&
				    (ModelRes_RoundedArea(u0, v0, u1, v1) <= (ModelRes_RoundedArea(a->u0, a->v0, a->u1, a->v1) + ModelRes_RoundedArea(b->u0, b->v0, b->u1, b->v1))))
				{
					a->u0 = (s16)u0;
					a->v0 = (s16)v0;
					a->u1 = (s16)u1;
					a->v1 = (s16)v1;
					rects[j--] = rects[--count];
					merged = 1;
				}
			}
		}
	} while (merged);

	for (i = 0; i < count; i++)
	{
		const int blended = forceBlend || (((rects[i].tpage >> 5) & 3) != 3);

		rects[i].cell = (s16)ModelRes_FindOrAddCell(&rects[i], blended ? N3DS_TEXVIEW_PASS1 : N3DS_TEXVIEW_OPAQUE);
		if (blended)
		{
			rects[i].cellBlend = (s16)ModelRes_FindOrAddCell(&rects[i], N3DS_TEXVIEW_PASS2);
		}
		if ((rects[i].cell < 0) || (blended && (rects[i].cellBlend < 0)))
		{
			return -1;
		}
	}

	for (t = 0; t < triCount; t++)
	{
		struct ModelResTri *tri = &s_mresTris[t];
		const struct TextureLayout *tex = tri->tex;

		if (tex == NULL)
		{
			continue;
		}
		for (i = 0; i < count; i++)
		{
			const struct ModelResRect *q = &rects[i];

			if ((q->tpage == tex->tpage) && (q->clut == tex->clut) && (ModelRes_Min(tex->u0, ModelRes_Min(tex->u1, tex->u2)) >= q->u0) && (ModelRes_Max(tex->u0, ModelRes_Max(tex->u1, tex->u2)) < q->u1) &&
			    (ModelRes_Min(tex->v0, ModelRes_Min(tex->v1, tex->v2)) >= q->v0) && (ModelRes_Max(tex->v0, ModelRes_Max(tex->v1, tex->v2)) < q->v1))
			{
				tri->rect = (s16)i;
				break;
			}
		}
	}
	return count;
}

#endif

/* Index of the unique vertex with this content, or -1 when there is no room.
 * tex: OpenGL only, NULL = untextured. */
internal int ModelRes_AddVertex(int *countInOut, u16 stream, u32 color, int u, int v, const struct TextureLayout *tex)
{
	struct NativeModelResConst c;
	u32 h;

#if defined(__3DS__)
	(void)tex;
	c.u = (s16)u;
	c.v = (s16)v;
#else
	c.u = (u8)u;
	c.v = (u8)v;
	c.bright = (tex != NULL) ? 2 : 1;
	c.dither = 0;
	c.page = (tex != NULL) ? GetTPageBase(tex->tpage) : 0;
	c.clut = (tex != NULL) ? (s16)tex->clut : 0;
#endif
	c.r = (u8)color;
	c.g = (u8)(color >> 8);
	c.b = (u8)(color >> 16);
#if defined(__3DS__)
	c._pad = 0;
#else
	c._pad = 255;
#endif
	h = (stream * 2654435761u) ^ (color * 2246822519u) ^ (((u32)(u16)u << 16 | (u16)v) * 3266489917u);
	h ^= h >> 15;
	for (;; h++)
	{
		u16 *slot = &s_mresVertHash[h & (MODELRES_VERT_HASH - 1)];

		if (*slot == 0)
		{
			if (*countInOut >= MODELRES_MAX_VERTS)
			{
				return -1;
			}
			s_mresVerts[*countInOut] = c;
			s_mresVertStream[*countInOut] = stream;
			*slot = (u16)(++*countInOut);
			return *slot - 1;
		}
		if ((s_mresVertStream[*slot - 1] == stream) && (memcmp(&s_mresVerts[*slot - 1], &c, sizeof(c)) == 0))
		{
			return *slot - 1;
		}
	}
}

/* Append a triangle to the group with its state, making one if needed.
 * cellIndex: the texture's atlas cell; OpenGL: the group's unit. -1 = untextured. */
internal int ModelRes_AddTriangle(struct NativeModelResMesh *mesh, const struct ModelResTri *tri, int cellIndex, int blend, int *vertCount, int *refCount)
{
#if defined(__3DS__)
	const struct ModelResCell *cell = (cellIndex >= 0) ? &s_mresCells[cellIndex] : NULL;
	const int unit = (cell != NULL) ? cell->unit : -1;
#else
	const int unit = cellIndex;
#endif
	const int pass = (blend != 0) ? 1 : 0;
	int g, k;

	for (g = 0; g < mesh->groupCount; g++)
	{
		const struct NativeModelResGroup *grp = &mesh->groups[g];

		if ((grp->unit == unit) && (grp->blend == blend) && (grp->cullable == (tri->cullable != 0)))
		{
			break;
		}
	}
	if (g == mesh->groupCount)
	{
		if (g >= MODELRES_MAX_GROUPS)
		{
			return 0;
		}
		memset(&mesh->groups[g], 0, sizeof(mesh->groups[g]));
		mesh->groups[g].unit = (s8)unit;
		mesh->groups[g].blend = (u8)blend;
		mesh->groups[g].cullable = (u8)(tri->cullable != 0);
		mesh->groups[g].pass = (u8)pass;
		mesh->groupCount++;
	}

	for (k = 0; k < 3; k++)
	{
		/* The hidden-side test's direction, folded into the winding. */
		const int src = ((tri->cullable == 2) && (k != 0)) ? (3 - k) : k;
		int u = 0, v = 0, index;

		if (cellIndex >= 0)
		{
			const struct TextureLayout *tex = tri->tex;
			const int tu = (src == 0) ? tex->u0 : (src == 1) ? tex->u1 : tex->u2;
			const int tv = (src == 0) ? tex->v0 : (src == 1) ? tex->v1 : tex->v2;

#if defined(__3DS__)
			/* Texel centres in the shader's 1/2048 units: 4 per texel of a 512
			 * atlas, V counted from the bottom. */
			u = (4 * (cell->x + tu - cell->srcU)) + 2;
			v = 2046 - (4 * (cell->y + tv - cell->srcV));
#else
			u = tu;
			v = tv;
#endif
		}
		index = ModelRes_AddVertex(vertCount, tri->stream[src], tri->color[src], u, v, (cellIndex >= 0) ? tri->tex : NULL);
		if (index < 0)
		{
			return 0;
		}
		s_mresIndices[(*refCount * 3) + k] = (u16)index;
	}
	s_mresIndexGroup[*refCount] = (u8)g;
	(*refCount)++;
	mesh->groups[g].indexCount += 3;
	return 1;
}

internal int ModelRes_BuildMesh(struct NativeModelResMesh *mesh)
{
#if defined(__3DS__)
	static struct ModelResRect s_rects[MODELRES_MAX_RECTS];
#endif
	struct NativeModelResConst *consts;
	u16 *indices, *streamIndex;
	u32 bytes, cursor[MODELRES_MAX_GROUPS], next = 0;
	int streamCount = 0, vertCount = 0, refCount = 0, tris, t, g;
	u8 *block;

	tris = ModelRes_Walk(mesh->commands, mesh->colors, mesh->textures, &streamCount);
	if ((tris <= 0) || (streamCount > MODELRES_MAX_VERTS))
	{
		return 0;
	}
#if defined(__3DS__)
	if (ModelRes_CollectRects(s_rects, tris, mesh->writer != MODELRES_WRITER_NORMAL) < 0)
	{
		ModelRes_NoteFull("textures");
		return 0;
	}
#endif

	memset(s_mresVertHash, 0, sizeof(s_mresVertHash));
	for (t = 0; t < tris; t++)
	{
		const struct ModelResTri *tri = &s_mresTris[t];
#if defined(__3DS__)
		const struct ModelResRect *r = (tri->tex != NULL) ? &s_rects[tri->rect] : NULL;
#else
		struct ModelResRect texRect;
		const struct ModelResRect *r = NULL;

		if (tri->tex != NULL)
		{
			const int format = (int)GetTPageFormat(tri->tex->tpage);
			const int blended = (mesh->writer != MODELRES_WRITER_NORMAL) || (((tri->tex->tpage >> 5) & 3) != 3);

			texRect.tpage = tri->tex->tpage;
			texRect.cell = (s16)(format + (blended ? MODELRES_UNIT_OPAQUE_TEXELS : 0));
			texRect.cellBlend = (s16)(blended ? format : -1);
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT
			if (mesh->writer == MODELRES_WRITER_NORMAL)
			{
				/* Only the halves that have texels, and without a discard where every texel shows. */
				const struct TextureLayout *tex = tri->tex;
				const int kinds = NativeRenderer_TexelKinds(tex->tpage, tex->clut, MIN(tex->u0, MIN(tex->u1, tex->u2)), MIN(tex->v0, MIN(tex->v1, tex->v2)),
				                                            MAX(tex->u0, MAX(tex->u1, tex->u2)), MAX(tex->v0, MAX(tex->v1, tex->v2)));

				if (!blended || !(kinds & NATIVE_TEXELS_STP))
				{
					texRect.cell = (s16)(format + ((kinds & NATIVE_TEXELS_CLEAR) ? 0 : MODELRES_UNIT_SOLID));
					texRect.cellBlend = -1;
				}
				else if (kinds == NATIVE_TEXELS_STP)
				{
					texRect.cellBlend = (s16)(format + MODELRES_UNIT_SOLID);
				}
			}
#endif
			r = &texRect;
		}
#endif

		if ((r == NULL) && (mesh->writer != MODELRES_WRITER_NORMAL))
		{
			/* No texels, so no opaque half: the ghost writer's body is the blend
			 * alone, the depth-fade writer draws nothing. */
			if ((mesh->writer == MODELRES_WRITER_GHOST) && !ModelRes_AddTriangle(mesh, tri, -1, BM_ADD, &vertCount, &refCount))
			{
				return 0;
			}
			continue;
		}
		if (!ModelRes_AddTriangle(mesh, tri, (r != NULL) ? r->cell : -1, 0, &vertCount, &refCount) ||
		    ((r != NULL) && (r->cellBlend >= 0) && !ModelRes_AddTriangle(mesh, tri, r->cellBlend, (mesh->writer == MODELRES_WRITER_GHOST) ? BM_ADD : (((r->tpage >> 5) & 3) + 1), &vertCount, &refCount)))
		{
			return 0;
		}
	}

	bytes = ((u32)vertCount * sizeof(*consts)) + ((((u32)vertCount * 2u) + 7u) & ~7u) + ((u32)refCount * 6u);
	block = (u8 *)ModelRes_Alloc(bytes);
	if (block == NULL)
	{
		ModelRes_NoteFull("a mesh");
		return 0;
	}
	consts = (struct NativeModelResConst *)block;
	streamIndex = (u16 *)(block + ((u32)vertCount * sizeof(*consts)));
	indices = (u16 *)((u8 *)streamIndex + ((((u32)vertCount * 2u) + 7u) & ~7u));
	memcpy(consts, s_mresVerts, (u32)vertCount * sizeof(*consts));
	memcpy(streamIndex, s_mresVertStream, (u32)vertCount * 2u);
	for (g = 0; g < mesh->groupCount; g++)
	{
		mesh->groups[g].firstIndex = next;
		cursor[g] = next;
		next += mesh->groups[g].indexCount;
	}
	for (t = 0; t < refCount; t++)
	{
		u32 *at = &cursor[s_mresIndexGroup[t]];

		memcpy(&indices[*at], &s_mresIndices[t * 3], 6);
		*at += 3;
	}
	N3DS_FlushDcache(block, bytes);

	mesh->consts = consts;
	mesh->streamIndex = streamIndex;
	mesh->indices = indices;
	mesh->vertCount = (u16)vertCount;
	mesh->streamCount = (u16)streamCount;
	mesh->triCount = (u32)tris;
	return 1;
}

internal struct NativeModelResMesh *ModelRes_FindMesh(const u32 *commands, const u32 *colors, struct TextureLayout *const *textures, u32 variant, int writer)
{
	u32 h = (((u32)(uintptr_t)commands >> 2) + (u32)writer + variant) * 2654435761u;
	struct NativeModelResMesh *mesh;

	for (h >>= 16;; h++)
	{
		u16 *slot = &s_mresMeshHash[h & (MODELRES_MESH_HASH - 1)];

		if (*slot == 0)
		{
			if (s_mresMeshCount >= MODELRES_MAX_MESHES)
			{
				ModelRes_NoteFull("another model");
				return NULL;
			}
			mesh = &s_mresMeshes[s_mresMeshCount++];
			*slot = (u16)s_mresMeshCount;
			memset(mesh, 0, sizeof(*mesh));
			mesh->commands = commands;
			mesh->colors = colors;
			mesh->textures = textures;
			mesh->variant = variant;
			mesh->writer = (u8)writer;
			mesh->state = ModelRes_BuildMesh(mesh) ? 1 : -1;
			return mesh;
		}
		mesh = &s_mresMeshes[*slot - 1];
		if ((mesh->commands == commands) && (mesh->colors == colors) && (mesh->textures == textures) && (mesh->variant == variant) && (mesh->writer == writer))
		{
			return mesh;
		}
	}
}

/* --------------------------------------------------------------- positions */

/* RenderBucket_GetSignedBits / _ReadDeltaComponentFromStream over one stream. */
struct ModelResBits
{
	const u8 *data;
	int bit;
	int acc[3];
};

static inline int ModelRes_ReadDelta(struct ModelResBits *b, int bits, int temporalBase, int which)
{
	const int n = bits + 1;
	const int s = (32 - n) - (b->bit & 31);
	const u8 *p = b->data + ((b->bit >> 5) * 4);
	const u32 word = CTR_ReadU32LE(p);
	const u32 raw = (s < 0) ? ((word << -s) | (CTR_ReadU32LE(p + 4) >> (s & 31))) : (word >> s);
	const int value = (s32)(raw << (32 - n)) >> (32 - n);

	b->bit += n;
	b->acc[which] = (bits == 7) ? (s8)value : (s8)(b->acc[which] + value + temporalBase);
	return b->acc[which];
}

/* Every vertex of a frame's stream, as the walk stores them (u8 x, y, z). */
internal void ModelRes_DecodeStream(const u8 *data, const u32 *deltas, int count, u8 (*out)[3])
{
	int i;

	if (deltas != NULL)
	{
		struct ModelResBits b = {data, 0, {0, 0, 0}};

		for (i = 0; i < count; i++)
		{
			const u32 t = deltas[i];

			out[i][0] = (u8)ModelRes_ReadDelta(&b, (t >> 6) & 7, ((s32)t >> 25) * 2, 0);
			out[i][2] = (u8)ModelRes_ReadDelta(&b, (t >> 3) & 7, (s32)(t << 7) >> 24, 1);
			out[i][1] = (u8)ModelRes_ReadDelta(&b, t & 7, (s32)(t << 15) >> 24, 2);
		}
	}
	else
	{
		memcpy(out, data, (size_t)count * 3u);
	}
}

/* The GTE's V registers for every unique vertex: RenderBucket_PackModelVertexXY and
 * _ModelVertexZ, or the interpolated pair. */
internal const s16 *ModelRes_BakeFrame(const struct NativeModelResMesh *mesh, const struct ModelFrame *curr, const struct ModelFrame *next, const u32 *deltas)
{
	static u8 s_currVerts[MODELRES_MAX_VERTS][3];
	static u8 s_nextVerts[MODELRES_MAX_VERTS][3];
	const u32 bytes = (u32)mesh->vertCount * 8u;
	s16 *out = (s16 *)ModelRes_Alloc(bytes);
	int i;

	if (out == NULL)
	{
		return NULL;
	}
	ModelRes_DecodeStream((const u8 *)curr + curr->vertexOffset, deltas, mesh->streamCount, s_currVerts);
	if (next != NULL)
	{
		ModelRes_DecodeStream((const u8 *)next + curr->vertexOffset, deltas, mesh->streamCount, s_nextVerts);
	}
	for (i = 0; i < mesh->vertCount; i++)
	{
		const u8 *c = s_currVerts[mesh->streamIndex[i]];

		u32 xy, z;

		/* The packed 32-bit add is retail's: X can carry into Y. */
		if (next != NULL)
		{
			const u8 *n = s_nextVerts[mesh->streamIndex[i]];
			const u32 origin = (u32)(u16)(curr->pos.x + next->pos.x) | ((u32)(u16)(curr->pos.y + next->pos.y) << 16);

			xy = (((u32)c[0] | ((u32)c[2] << 16)) + ((u32)n[0] | ((u32)n[2] << 16)) + origin) << 1;
			z = (u32)(c[1] + n[1] + curr->pos.z + next->pos.z) << 1;
		}
		else
		{
			const u32 origin = (u32)(u16)(curr->pos.x & 0x7fff) | ((u32)(u16)curr->pos.y << 16);

			xy = (((u32)c[0] | ((u32)c[2] << 16)) + origin) << 2;
			z = (u32)(c[1] + curr->pos.z) << 2;
		}
		xy &= 0xfff8ffffu;
		out[(i * 4) + 0] = (s16)(u16)xy;
		out[(i * 4) + 1] = (s16)(xy >> 16);
		out[(i * 4) + 2] = (s16)(u16)z;
		out[(i * 4) + 3] = 1;
	}
	N3DS_FlushDcache(out, bytes);
	s_mresStatBaked++;
	return out;
}

internal const s16 *ModelRes_FindFrame(const struct NativeModelResMesh *mesh, const struct ModelFrame *curr, const struct ModelFrame *next, const u32 *deltas)
{
	const u16 meshIndex = (u16)(mesh - s_mresMeshes);
	u32 h = (((u32)(uintptr_t)curr >> 2) * 2654435761u) ^ (((u32)(uintptr_t)next >> 2) * 2246822519u) ^ (meshIndex * 3266489917u);
	struct ModelResFrame *f;

	for (h ^= h >> 15;; h++)
	{
		u16 *slot = &s_mresFrameHash[h & (MODELRES_FRAME_HASH - 1)];

		if (*slot == 0)
		{
			const s16 *positions = (s_mresFrameCount < MODELRES_MAX_FRAMES) ? ModelRes_BakeFrame(mesh, curr, next, deltas) : NULL;

			if (positions == NULL)
			{
				ModelRes_NoteFull("another animation frame");
				return NULL;
			}
			f = &s_mresFrames[s_mresFrameCount++];
			f->curr = curr;
			f->next = next;
			f->mesh = meshIndex;
			f->positions = positions;
			*slot = (u16)s_mresFrameCount;
			return positions;
		}
		f = &s_mresFrames[*slot - 1];
		if ((f->curr == curr) && (f->next == next) && (f->mesh == meshIndex))
		{
			return f->positions;
		}
	}
}

/* -------------------------------------------------------------- game side */

/* Models whose data the game rewrites while they are on screen. */
internal int ModelRes_IsRewritten(const struct Model *model, const struct ModelHeader *mh)
{
	int i;

	/* RB_Banner.c moves the start banner's vertices and colours. */
	if (model->id == STATIC_STARTBANNERWAVE)
	{
		return 1;
	}
	/* A chain is followed only if it belongs to a model of the level or of its
	 * player pack, seen whole when they were loaded. */
	for (i = 0; (mh->animtex != NULL) && (i < s_mresCycleCount) && (s_mresCycles[i] != mh->animtex); i++)
	{
	}
	return (mh->animtex != NULL) && (i == s_mresCycleCount);
}

/* CTR_CycleTex_Model swaps entries of the texture table while the model is on
 * screen: a mesh is good for one set of them. A hash of the set, never 0; or 0 for
 * a model without such textures. */
internal u32 ModelRes_Variant(const struct ModelHeader *mh)
{
	const struct AnimTex *at = mh->animtex;
	u32 h = 2166136261u;

	if (at == NULL)
	{
		return 0;
	}
	/* The chain ends with a pointer to its head. */
	while (*(const u32 *)at != (u32)(uintptr_t)mh->animtex)
	{
		h = (h ^ (u32)*at->ptrActiveTex) * 16777619u;
		h ^= h >> 13;
		at = (const struct AnimTex *)&(ANIMTEX_GETARRAY(at))[at->numFrames];
	}
	return (h != 0) ? h : 1;
}

int NativeModelRes_Get(const struct Instance *inst, const struct InstDrawPerPlayer *idpp, int writer, const struct NativeModelResMesh **meshOut, const s16 **positionsOut)
{
	const struct NativeModelResMesh *mesh;
	const s16 *positions;

	if (!g_dbg_modelResident || (inst == NULL) || (inst->model == NULL) || (idpp->mh == NULL) || ModelRes_IsRewritten(inst->model, idpp->mh) || !ModelRes_Ready())
	{
		s_mresStatDeclined++;
		return 0;
	}
	mesh = ModelRes_FindMesh((const u32 *)(uintptr_t)idpp->ptrCommandList, (const u32 *)(uintptr_t)idpp->ptrColorLayout, idpp->ptrTexLayout, ModelRes_Variant(idpp->mh), writer);
	if ((mesh == NULL) || (mesh->state != 1))
	{
		s_mresStatDeclined++;
		return 0;
	}
	positions = ModelRes_FindFrame(mesh, idpp->ptrCurrFrame, idpp->ptrNextFrame, (const u32 *)(uintptr_t)idpp->ptrDeltaArray);
	if (positions == NULL)
	{
		s_mresStatDeclined++;
		return 0;
	}
	s_mresLastUse = s_mresFrameNo;
	s_mresStatDrawn++;
	*meshOut = mesh;
	*positionsOut = positions;
	return 1;
}

internal void ModelRes_WarmModel(const struct Model *model)
{
	int i;

	if ((model == NULL) || (model->headers == NULL) || (model->numHeaders <= 0) || (model->numHeaders > 64))
	{
		return;
	}
	for (i = 0; i < model->numHeaders; i++)
	{
		const struct ModelHeader *mh = &model->headers[i];

		/* Flag 2: CTR_CycleTex_AllModels leaves the header alone. */
		if ((mh->animtex != NULL) && ((mh->flags & 2) == 0) && (s_mresCycleCount < MODELRES_MAX_CYCLES))
		{
			s_mresCycles[s_mresCycleCount++] = mh->animtex;
		}
		if ((mh->ptrCommandList != 0) && (mh->ptrColors != NULL) && !ModelRes_IsRewritten(model, mh))
		{
			if (mh->animtex == NULL)
			{
				ModelRes_FindMesh((const u32 *)(uintptr_t)mh->ptrCommandList, mh->ptrColors, mh->ptrTexLayout, 0, MODELRES_WRITER_NORMAL);
			}
			else
			{
				/* Every set its cycle goes through, and only those: the table's entries
				 * mean nothing until the first cycle. The game sets them again before
				 * the next frame is drawn. */
				const int first = s_mresMeshCount;
				int timer;

				for (timer = 0; (timer < MODELRES_WARM_TIMER) && ((s_mresMeshCount - first) < MODELRES_WARM_VARIANTS); timer++)
				{
					CTR_CycleTex_Model(mh->animtex, timer);
					ModelRes_FindMesh((const u32 *)(uintptr_t)mh->ptrCommandList, mh->ptrColors, mh->ptrTexLayout, ModelRes_Variant(mh), MODELRES_WRITER_NORMAL);
				}
			}
		}
	}
}

void NativeModelRes_OnLevelLoad(struct GameTracker *gGT, struct Level *level)
{
	unsigned long long t0;
	u32 i;

	if (!g_dbg_modelResident || (gGT == NULL) || !ModelRes_Ready())
	{
		return;
	}
	t0 = N3DS_GetTickCount();
	for (i = 0; i < (u32)(sizeof(gGT->modelPtr) / sizeof(gGT->modelPtr[0])); i++)
	{
		ModelRes_WarmModel(gGT->modelPtr[i]);
	}
	if ((level != NULL) && (level->ptrModelsPtrArray != NULL) && (level->numModels <= 1024))
	{
		for (i = 0; i < level->numModels; i++)
		{
			ModelRes_WarmModel(level->ptrModelsPtrArray[i]);
		}
	}
	NativeModelRes_UpdateTextures();
	Platform_LogInstrument("[MDLRES] level %d: meshes=%d cells=%d atlasY=%d,%d chunks=%d in %lu us, linear free %lu KiB\n", gGT->levelID, s_mresMeshCount, s_mresCellCount,
	                       s_mresUnitY[0], s_mresUnitY[1], s_mresChunkCount, (unsigned long)(((N3DS_GetTickCount() - t0) * 1000000ull) / N3DS_GetTickFrequency()),
	                       N3DS_LinearFreeBytes() / 1024ul);
}

#else

int g_dbg_modelResident = 0;

int NativeModelRes_Get(const struct Instance *inst, const struct InstDrawPerPlayer *idpp, int writer, const struct NativeModelResMesh **meshOut, const s16 **positionsOut)
{
	(void)inst;
	(void)idpp;
	(void)writer;
	(void)meshOut;
	(void)positionsOut;
	return 0;
}

void NativeModelRes_FrameEdge(void)
{
}

void NativeModelRes_Invalidate(void)
{
}

void NativeModelRes_OnLevelLoad(struct GameTracker *gGT, struct Level *level)
{
	(void)gGT;
	(void)level;
}

void NativeModelRes_UpdateTextures(void)
{
}

#endif
