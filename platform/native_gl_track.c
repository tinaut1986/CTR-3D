/*
 * The resident track mesh (native_track_mesh.c) drawn with OpenGL / vitaGL.
 *
 * The 3DS has the same thing in n3ds_backend.c and ctr_track.v.pica: the level's geometry stays in a GPU buffer in
 * model space and the GPU projects it, instead of the game building a PlayStation packet for every polygon. Here there
 * is no atlas: the fragment shaders of the packets sample PS1 VRAM, so a vertex carries its texture page and palette
 * and the leaves on screen go out in one draw per texture format and blend mode.
 *
 * Packets keep their order; the depth buffer sorts them against the track. Both use the 3DS' axis: 32 / view.z, with
 * the UI in front of everything (NativeRenderer's packet vertex shader).
 */
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT

/*
 * format (4, 8, 16 bit) * 4 + PS1 blend mode (3 = opaque), 12 = untextured. The first ones take one pass and no discard:
 * every texel shows or, with a blend mode, none is opaque. From GLTRACK_MIXED on, the same for the textures that do;
 * their shader discards, and the Vita's GPU then has to paint what is behind them too.
 */
#define GLTRACK_UNTEXTURED 12
#define GLTRACK_MIXED      13
#define GLTRACK_KEYS       26
#define GLTRACK_ANIMATED   8
#define GLTRACK_TIE        1.0f /* view.z units per draw order step, as N3DS_TRACK_DRAWORDER_WEIGHT_DEFAULT */

typedef struct
{
	s16 x, y, z, drawOrder;
	s16 page, clut;
	u8 u, v, bright, dither;
	u8 r, g, b, a;
} GlTrackVertex;

typedef struct
{
	u32 first, count;
	int key;
} GlTrackSpan;

global_variable struct
{
	GLuint vertexArray, vertexBuffer, indexBuffer;
	GlTrackVertex *verts; /* PC: a copy, sent when it changes. Vita: the buffer itself */
	u32 vertCount, dirtyLo, dirtyHi;
	u16 *indices; /* the leaves' triangles, grouped by key */
	u16 *frame;   /* this frame's: the visible ones, by key */
	u32 indexCount;
	GlTrackSpan *spans;
	u32 *leafSpan; /* first span of a leaf; [leafCount] = the end */
	u32 leafCount;
	u32 keyFirst[GLTRACK_KEYS], keyCount[GLTRACK_KEYS];
	float qx[4], qy[4], qw[4], h;
	u8 *animated; /* by vertex: GLTRACK_ANIMATED and what the textures it has had are, NATIVE_TEXELS_* */
	u8 *triKey;   /* by triangle of s_trackMesh.indices */
	int spansStale;
	int logged;
	int opaquePending, mixedPending, blendPending; /* still to draw in this walk */
	int modelsPending;               /* with see-through faces */
	int atlas;                       /* its textures are in the atlas */
	u32 atlasVersion;                /* NativeRenderer_VRAMVersion when that was last looked at */
	u32 rectVersion[TRACK_ATLAS_MAX_RECTS];
} s_glTrack;

internal const struct NativeTrackAtlasRect *GlTrack_Rect(u16 texRef)
{
	const s16 rect = (texRef < (sizeof(s_trackMesh.texRectIndex) / sizeof(s_trackMesh.texRectIndex[0]))) ? s_trackMesh.texRectIndex[texRef] : -1;

	return ((rect >= 0) && (rect < s_trackMesh.atlas.rectCount)) ? &s_trackMesh.atlas.rects[rect] : NULL;
}

#if NATIVE_TRACK_ATLAS
#define GLTRACK_UNITS_WIDE (NATIVE_TRACK_ATLAS_W / TRACK_ATLAS_DIM)

/* Where a rectangle's (minU, minV) goes in the atlas: one texel in, where there is room for a border. */
internal void GlTrack_AtlasPlace(const struct NativeTrackAtlasRect *rect, int *x, int *y)
{
	*x = ((rect->atlasUnit % GLTRACK_UNITS_WIDE) * TRACK_ATLAS_DIM) + rect->atlasX + (((rect->maxU - rect->minU) + 3) <= rect->allocW);
	*y = ((rect->atlasUnit / GLTRACK_UNITS_WIDE) * TRACK_ATLAS_DIM) + rect->atlasY + (((rect->maxV - rect->minV) + 3) <= rect->allocH);
}

/* A rectangle of VRAM as colours, its edges once more around it. */
internal void GlTrack_AtlasWrite(const struct NativeTrackAtlasRect *rect)
{
	local_persist u16 s_texels[256 * 256];
	const int format = (int)GetTPageFormat(rect->tpage);
	const int bits = (format < 2) ? (4 << format) : 16;
	const int pageX = (rect->tpage & 0xf) << 6, pageY = (rect->tpage & 0x10) << 4;
	const u16 *palette = &vram[(((rect->clut >> 6) & 0x1ff) * VRAM_WIDTH) + ((rect->clut & 0x3f) << 4)];
	const int left = ((rect->maxU - rect->minU) + 3) <= rect->allocW, top = ((rect->maxV - rect->minV) + 3) <= rect->allocH;
	u16 *out = s_texels;
	int x, y, i, j;

	for (j = 0; j < rect->allocH; j++)
	{
		const int v = TRKMESH_MIN(TRKMESH_MAX(rect->minV + j - top, rect->minV), rect->maxV);
		const u16 *row = &vram[((pageY + v) % VRAM_HEIGHT) * VRAM_WIDTH];

		for (i = 0; i < rect->allocW; i++)
		{
			const int u = TRKMESH_MIN(TRKMESH_MAX(rect->minU + i - left, rect->minU), rect->maxU);
			const u16 texel = row[(pageX + ((u * bits) >> 4)) % VRAM_WIDTH];

			*out++ = (format < 2) ? palette[(texel >> ((u * bits) & 15)) & ((1 << bits) - 1)] : texel;
		}
	}
	GlTrack_AtlasPlace(rect, &x, &y);
	NativeRenderer_WriteTrackAtlas(x - left, y - top, rect->allocW, rect->allocH, s_texels);
}

/* What the game has changed in VRAM since the last time. */
internal void GlTrack_AtlasUpdate(void)
{
	int i;

	if (!s_glTrack.atlas || (s_glTrack.atlasVersion == NativeRenderer_VRAMVersion()))
	{
		return;
	}
	s_glTrack.atlasVersion = NativeRenderer_VRAMVersion();
	for (i = 0; i < s_trackMesh.atlas.rectCount; i++)
	{
		const struct NativeTrackAtlasRect *rect = &s_trackMesh.atlas.rects[i];
		const u32 version = NativeRenderer_TextureVersion(rect->tpage, rect->clut, rect->minU, rect->minV, rect->maxU, rect->maxV);

		if (version > s_glTrack.rectVersion[i])
		{
			s_glTrack.rectVersion[i] = version;
			GlTrack_AtlasWrite(rect);
		}
	}
}

/* All of the track's textures fit, or none is taken from there. */
internal void GlTrack_AtlasBuild(void)
{
	const struct NativeTrackAtlasLayout *atlas = &s_trackMesh.atlas;

	s_glTrack.atlas = (atlas->rectsDropped == 0) && (atlas->unitsUsed > 0) && (NativeRenderer_GetTrackAtlas() != 0);
	s_glTrack.atlasVersion = 0;
	memset(s_glTrack.rectVersion, 0, sizeof(s_glTrack.rectVersion));
	GlTrack_AtlasUpdate();
}
CTR_STATIC_ASSERT((GLTRACK_UNITS_WIDE * (NATIVE_TRACK_ATLAS_H / TRACK_ATLAS_DIM)) >= TRACK_ATLAS_MAX_UNITS);
#endif

/* The same tile is all over a track. Emptied for each one. */
global_variable struct
{
	u32 texture, box;
	int kinds; /* 0 = free */
} s_glTrackKnown[512];

internal int GlTrack_KeyOf(const struct NativeTrackAtlasRect *rect, int kinds)
{
	const int format = (s_glTrack.atlas ? (int)TF_16_BIT : (int)GetTPageFormat(rect->tpage)) * 4;
	int blend = TRACK_RECT_ABR(rect);

	if (!(kinds & NATIVE_TEXELS_STP))
	{
		blend = TRACK_ABR_OPAQUE; /* no texel of it blends */
	}
	/* The blending shader leaves the clear ones out without discarding. */
	if (kinds & ((blend != TRACK_ABR_OPAQUE) ? NATIVE_TEXELS_PLAIN : NATIVE_TEXELS_CLEAR))
	{
		return GLTRACK_MIXED + format + blend;
	}
	return format + blend;
}

internal int GlTrack_RectKinds(const struct NativeTrackAtlasRect *rect)
{
	return NativeRenderer_TexelKindsNow(rect->tpage, rect->clut, rect->minU, rect->minV, rect->maxU, rect->maxV);
}

/* A triangle's. */
internal int GlTrack_Key(const u16 *tri)
{
	const struct NativeTrackAtlasRect *rect = GlTrack_Rect(s_trackMesh.verts[tri[0]].texRef);
	int u0 = 255, v0 = 255, u1 = 0, v1 = 0, i;
	u32 texture, box, slot;

	if (rect == NULL)
	{
		return GLTRACK_UNTEXTURED;
	}
	for (i = 0; i < 3; i++)
	{
		const struct NativeTrackVert *v = &s_trackMesh.verts[tri[i]];

		u0 = (v->u < u0) ? v->u : u0;
		u1 = (v->u > u1) ? v->u : u1;
		v0 = (v->v < v0) ? v->v : v0;
		v1 = (v->v > v1) ? v->v : v1;
	}
	texture = ((u32)(u16)rect->tpage << 16) | (u16)rect->clut;
	box = ((u32)u0 << 24) | ((u32)v0 << 16) | ((u32)u1 << 8) | (u32)v1;
	slot = (((texture * 31u) + box) * 2654435761u) >> 23;
	if ((s_glTrackKnown[slot].kinds == 0) || (s_glTrackKnown[slot].texture != texture) || (s_glTrackKnown[slot].box != box))
	{
		s_glTrackKnown[slot].kinds = NativeRenderer_TexelKinds(rect->tpage, rect->clut, u0, v0, u1, v1);
		s_glTrackKnown[slot].texture = texture;
		s_glTrackKnown[slot].box = box;
	}
	return GlTrack_KeyOf(rect, s_glTrackKnown[slot].kinds);
}

internal int GlTrack_Blend(int key)
{
	return (key == GLTRACK_UNTEXTURED) ? TRACK_ABR_OPAQUE : ((key % GLTRACK_MIXED) & 3);
}

/* A vertex as s_trackMesh has it now, with the texture page of `rect` (NULL = untextured). */
internal void GlTrack_WriteVertex(u32 i, const struct NativeTrackAtlasRect *rect)
{
	const struct NativeTrackVert *src = &s_trackMesh.verts[i];
	GlTrackVertex v;

	v.x = src->x;
	v.y = src->y;
	v.z = src->z;
	v.drawOrder = src->drawOrder;
	v.page = (rect != NULL) ? GetTPageBase(rect->tpage) : 0;
	v.clut = (rect != NULL) ? (s16)rect->clut : 0;
#if NATIVE_TRACK_ATLAS
	if (s_glTrack.atlas && (rect != NULL))
	{
		int x, y;

		GlTrack_AtlasPlace(rect, &x, &y);
		v.page = (s16)(x - rect->minU);
		v.clut = (s16)(y - rect->minV);
	}
#endif
	v.u = src->u;
	v.v = src->v;
	v.bright = (rect != NULL) ? 2 : 1;
	v.dither = 0;
	v.r = src->r;
	v.g = src->g;
	v.b = src->b;
	v.a = 255;
	s_glTrack.verts[i] = v;
	if (i < s_glTrack.dirtyLo)
	{
		s_glTrack.dirtyLo = i;
	}
	if (i >= s_glTrack.dirtyHi)
	{
		s_glTrack.dirtyHi = i + 1;
	}
}

/* The per-frame animation (NativeTrackAnim_PatchFrame) moved vertex i, or gave it another texture (`rect`). */
internal void NativeGlTrack_Patch(u32 i, const struct NativeTrackAtlasRect *rect)
{
	if ((s_glTrack.verts == NULL) || (i >= s_glTrack.vertCount))
	{
		return;
	}
	if (rect == NULL)
	{
		/* Same texture as it has. */
		const s16 page = s_glTrack.verts[i].page, clut = s_glTrack.verts[i].clut;
		const u8 bright = s_glTrack.verts[i].bright;

		GlTrack_WriteVertex(i, NULL);
		s_glTrack.verts[i].page = page;
		s_glTrack.verts[i].clut = clut;
		s_glTrack.verts[i].bright = bright;
		return;
	}
	{
		const u8 seen = (u8)(s_glTrack.animated[i] | GLTRACK_ANIMATED | GlTrack_RectKinds(rect));

		if (seen != s_glTrack.animated[i])
		{
			s_glTrack.animated[i] = seen;
			s_glTrack.spansStale = 1;
		}
	}
	GlTrack_WriteVertex(i, rect);
}

internal void NativeGlTrack_Free(void)
{
#ifndef __vita__
	free(s_glTrack.verts);
#endif
	free(s_glTrack.indices);
	free(s_glTrack.frame);
	free(s_glTrack.spans);
	free(s_glTrack.leafSpan);
	free(s_glTrack.animated);
	free(s_glTrack.triKey);
	s_glTrack.animated = NULL;
	s_glTrack.triKey = NULL;
	s_glTrack.verts = NULL;
	s_glTrack.indices = NULL;
	s_glTrack.frame = NULL;
	s_glTrack.spans = NULL;
	s_glTrack.leafSpan = NULL;
	s_glTrack.logged = 0;
	s_glTrack.vertCount = 0;
	s_glTrack.leafCount = 0;
	s_glTrack.opaquePending = 0;
	s_glTrack.blendPending = 0;
}

/* Each leaf's triangles, by key. Again when more of the track turns out to be animated. */
internal void GlTrack_BuildSpans(void)
{
	u32 leaf, i, spans = 0, out = 0;
	int key;

	s_glTrack.spansStale = 0;
	for (leaf = 0; leaf < s_trackMesh.leafCount; leaf++)
	{
		const struct NativeTrackLeafRange *range = &s_trackMesh.leafRanges[leaf];
		const u16 *src = &s_trackMesh.indices[range->firstIndex];
		u32 count[GLTRACK_KEYS] = {0}, at[GLTRACK_KEYS];

		for (i = 0; i + 2 < range->indexCount; i += 3)
		{
			u8 *triKey = &s_glTrack.triKey[(range->firstIndex + i) / 3];

			const int seen = s_glTrack.animated[src[i]] | s_glTrack.animated[src[i + 1]] | s_glTrack.animated[src[i + 2]];

			if ((*triKey != GLTRACK_UNTEXTURED) && (seen != 0))
			{
				const struct NativeTrackAtlasRect *rect = GlTrack_Rect(s_trackMesh.verts[src[i]].texRef);

				if (rect != NULL)
				{
					*triKey = (u8)GlTrack_KeyOf(rect, seen | GlTrack_RectKinds(rect));
				}
			}
			count[*triKey] += 3;
		}
		s_glTrack.leafSpan[leaf] = spans;
		for (key = 0; key < GLTRACK_KEYS; key++)
		{
			at[key] = out;
			if (count[key] != 0)
			{
				s_glTrack.spans[spans].first = out;
				s_glTrack.spans[spans].count = count[key];
				s_glTrack.spans[spans].key = key;
				spans++;
				out += count[key];
			}
		}
		for (i = 0; i + 2 < range->indexCount; i += 3)
		{
			u32 *to = &at[s_glTrack.triKey[(range->firstIndex + i) / 3]];

			memcpy(&s_glTrack.indices[*to], &src[i], 3 * sizeof(u16));
			*to += 3;
		}
	}
	s_glTrack.leafSpan[s_trackMesh.leafCount] = spans;
	s_glTrack.leafCount = s_trackMesh.leafCount;
	s_glTrack.indexCount = out;
#ifdef CTR_INTERNAL
	if (!s_glTrack.logged)
	{
		u32 perKey[GLTRACK_KEYS] = {0};

		s_glTrack.logged = 1;

		Platform_Log("[GLTRACK] verts=%u idx=%u leaves=%u spans=%u KB=%u\n", s_glTrack.vertCount, out, s_glTrack.leafCount, spans,
		             (u32)(s_glTrack.vertCount * sizeof(GlTrackVertex) / 1024));
		for (i = 0; i < spans; i++)
		{
			perKey[s_glTrack.spans[i].key] += s_glTrack.spans[i].count / 3;
		}
		for (key = 0; key < GLTRACK_KEYS; key++)
		{
			if (perKey[key] != 0)
			{
				Platform_Log("[GLTRACK] format=%d blend=%d mixed=%d triangles=%u\n", (key % GLTRACK_MIXED) / 4, GlTrack_Blend(key), key >= GLTRACK_MIXED,
				             perKey[key]);
			}
		}
	}
#endif
}

/* After the mesh build. 0 = no memory: the packets draw the track. */
internal int NativeGlTrack_Build(void)
{
	u32 i;

	NativeGlTrack_Free();
	if ((s_trackMesh.vertCount == 0) || (s_trackMesh.indexCount == 0) || (s_trackMesh.vertCount > 0x10000u))
	{
		return 0;
	}
	s_glTrack.indices = malloc(s_trackMesh.indexCount * sizeof(u16));
	/* The snapshot never lists a leaf twice, so a frame's indices fit too. */
	s_glTrack.frame = malloc(s_trackMesh.indexCount * sizeof(u16));
	s_glTrack.spans = malloc((size_t)s_trackMesh.leafCount * GLTRACK_KEYS * sizeof(GlTrackSpan));
	s_glTrack.leafSpan = malloc((s_trackMesh.leafCount + 1) * sizeof(u32));
	s_glTrack.animated = calloc(s_trackMesh.vertCount, 1);
	s_glTrack.triKey = malloc((s_trackMesh.indexCount / 3) + 1);
	if ((s_glTrack.triKey == NULL) || (s_glTrack.animated == NULL) || (s_glTrack.indices == NULL) || (s_glTrack.frame == NULL) || (s_glTrack.spans == NULL) || (s_glTrack.leafSpan == NULL))
	{
		NativeGlTrack_Free();
		return 0;
	}

	if (s_glTrack.vertexBuffer == 0)
	{
		glGenBuffers(1, &s_glTrack.vertexBuffer);
		glGenBuffers(1, &s_glTrack.indexBuffer);
#ifndef __vita__
		glGenVertexArrays(1, &s_glTrack.vertexArray);
#endif
	}
#ifndef __vita__
	glBindVertexArray(0);
#endif
	glBindBuffer(GL_ARRAY_BUFFER, s_glTrack.vertexBuffer);
	glBufferData(GL_ARRAY_BUFFER, s_trackMesh.vertCount * sizeof(GlTrackVertex), NULL, GL_DYNAMIC_DRAW);
#ifdef __vita__
	s_glTrack.verts = glMapBuffer(GL_ARRAY_BUFFER, GL_READ_WRITE);
#else
	s_glTrack.verts = malloc(s_trackMesh.vertCount * sizeof(GlTrackVertex));
#endif
	if (s_glTrack.verts == NULL)
	{
		NativeGlTrack_Free();
		return 0;
	}
#if NATIVE_TRACK_ATLAS
	GlTrack_AtlasBuild();
#endif
	s_glTrack.vertCount = s_trackMesh.vertCount;
	s_glTrack.dirtyLo = s_glTrack.vertCount;
	s_glTrack.dirtyHi = 0;
	for (i = 0; i < s_glTrack.vertCount; i++)
	{
		GlTrack_WriteVertex(i, GlTrack_Rect(s_trackMesh.verts[i].texRef));
	}

	memset(s_glTrackKnown, 0, sizeof(s_glTrackKnown));
	for (i = 0; i + 2 < s_trackMesh.indexCount; i += 3)
	{
		s_glTrack.triKey[i / 3] = (u8)GlTrack_Key(&s_trackMesh.indices[i]);
	}
	GlTrack_BuildSpans();
	return 1;
}

/* Is there a track to draw for this frame's snapshot? */
int NativeGlTrack_Ready(void)
{
	return s_glTrack.verts != NULL;
}

internal void GlTrack_Bind(void)
{
#ifdef __vita__
	glBindBuffer(GL_ARRAY_BUFFER, s_glTrack.vertexBuffer);
#else
	glBindVertexArray(s_glTrack.vertexArray);
	glBindBuffer(GL_ARRAY_BUFFER, s_glTrack.vertexBuffer);
#endif
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_glTrack.indexBuffer);
	glEnableVertexAttribArray(a_position);
	glEnableVertexAttribArray(a_texcoord);
	glEnableVertexAttribArray(a_color);
	glEnableVertexAttribArray(a_extra);
	glDisableVertexAttribArray(a_depth);
	glVertexAttribPointer(a_position, 4, GL_SHORT, GL_FALSE, sizeof(GlTrackVertex), (void *)offsetof(GlTrackVertex, x));
	glVertexAttribPointer(a_extra, 2, GL_SHORT, GL_FALSE, sizeof(GlTrackVertex), (void *)offsetof(GlTrackVertex, page));
	glVertexAttribPointer(a_texcoord, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GlTrackVertex), (void *)offsetof(GlTrackVertex, u));
	glVertexAttribPointer(a_color, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlTrackVertex), (void *)offsetof(GlTrackVertex, r));
	glEnable(GL_CULL_FACE);
}

internal void GlTrack_Unbind(void)
{
	glDisable(GL_CULL_FACE);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	NativeRenderer_UseTrackShaders(0);
	NativeRenderer_RebindVertexBuffer();
}

/* One key of this frame's indices. pass: PS1 semi-transparency is per texel, 1 = the opaque ones, 2 = the blended. */
internal void GlTrack_Draw(int key, int pass)
{
	static const float s_noFade[4] = {0.0f, 0.0f, 0.0f, 1.0f};
	const TexFormat format = (key == GLTRACK_UNTEXTURED) ? TF_32_BIT_RGBA : (TexFormat)((key % GLTRACK_MIXED) / 4);
	const int atlas = s_glTrack.atlas && (key != GLTRACK_UNTEXTURED);
	TextureID texture = (key == GLTRACK_UNTEXTURED) ? NativeRenderer_GetWhiteTexture() : NativeRenderer_GetVRAMTexture();

	if (s_glTrack.keyCount[key] == 0)
	{
		return;
	}
#if NATIVE_TRACK_ATLAS
	if (atlas)
	{
		texture = NativeRenderer_GetTrackAtlas();
	}
#endif
	NativeRenderer_UseTrackShaders(atlas ? NATIVE_SHADERS_ATLAS : NATIVE_SHADERS_TRACK);
	NativeRenderer_SetShaderKind((pass == 2) ? NATIVE_SHADER_BLEND : ((key <= GLTRACK_UNTEXTURED) ? NATIVE_SHADER_SOLID : NATIVE_SHADER_ANY));
	NativeRenderer_SetTexture(texture, format);
	NativeRenderer_SetTrackCamera(s_glTrack.qx, s_glTrack.qy, s_glTrack.qw, s_glTrack.h, GLTRACK_TIE, 0, 0.0f, s_noFade);
	NativeRenderer_SetPSXDrawMaskSet(0);
	NativeRenderer_SetPSXTextureOutputSTP(key != GLTRACK_UNTEXTURED);
	NativeRenderer_SetOffscreenState(&activeDrawEnv.clip, &activeDispEnv, 0);
	NativeRenderer_SetBlendMode((pass == 2) ? (BlendMode)(BM_AVERAGE + GlTrack_Blend(key)) : BM_NONE);
	NativeRenderer_SetPSXTextureSemiTransPass(pass);
	glDrawElements(GL_TRIANGLES, (GLsizei)s_glTrack.keyCount[key], GL_UNSIGNED_SHORT, (void *)(uintptr_t)(s_glTrack.keyFirst[key] * sizeof(u16)));
}

/* The leaves of the frame's snapshot: index lists and camera. 0 = nothing to draw. */
internal int GlTrack_Prepare(void)
{
	const struct NativeTrackFrameSnapshot *snap = NativeTrackFrame_ForWalk();
	const float h = (float)snap->h;
	float ofsX, ofsY;
	u32 out = 0, i, s;
	int key, c;

	if ((g_dbg_trackRender == 0) || (s_glTrack.verts == NULL) || (snap->valid == 0) || (snap->degraded != 0) || (h == 0.0f))
	{
		return 0;
	}
	if (s_glTrack.spansStale)
	{
		GlTrack_BuildSpans();
	}
#if NATIVE_TRACK_ATLAS
	GlTrack_AtlasUpdate();
#endif
	for (key = 0; key < GLTRACK_KEYS; key++)
	{
		s_glTrack.keyFirst[key] = out;
		for (i = 0; i < snap->leafCount; i++)
		{
			const u32 leaf = snap->leafSlot[i];

			if (leaf >= s_glTrack.leafCount)
			{
				continue;
			}
			for (s = s_glTrack.leafSpan[leaf]; s < s_glTrack.leafSpan[leaf + 1]; s++)
			{
				const GlTrackSpan *span = &s_glTrack.spans[s];

				if ((span->key == key) && (out + span->count <= s_glTrack.indexCount))
				{
					memcpy(&s_glTrack.frame[out], &s_glTrack.indices[span->first], span->count * sizeof(u16));
					out += span->count;
				}
			}
		}
		s_glTrack.keyCount[key] = out - s_glTrack.keyFirst[key];
	}
	if (out == 0)
	{
		return 0;
	}

	/* w = view.z / H, x = w * screen X, y = w * screen Y (the derivation is in ctr_track.v.pica). */
	DrawEnvOffset(&ofsX, &ofsY);
	for (c = 0; c < 4; c++)
	{
		const float x = (c < 3) ? (float)snap->rot[0][c] / 4096.0f : (float)snap->trans[0];
		const float y = (c < 3) ? (float)snap->rot[1][c] / 4096.0f : (float)snap->trans[1];
		const float z = (c < 3) ? (float)snap->rot[2][c] / 4096.0f : (float)snap->trans[2];

		s_glTrack.qw[c] = z / h;
		s_glTrack.qx[c] = x + (((float)snap->ofx + ofsX) * s_glTrack.qw[c]);
		s_glTrack.qy[c] = y + (((float)snap->ofy + ofsY) * s_glTrack.qw[c]);
	}
	s_glTrack.h = h;

	/* Bound with no vertex array, so that the packets' own are left alone. */
#ifndef __vita__
	glBindVertexArray(s_glTrack.vertexArray);
#endif
	if (s_glTrack.dirtyLo < s_glTrack.dirtyHi)
	{
#ifndef __vita__
		glBindBuffer(GL_ARRAY_BUFFER, s_glTrack.vertexBuffer);
		glBufferSubData(GL_ARRAY_BUFFER, s_glTrack.dirtyLo * sizeof(GlTrackVertex), (s_glTrack.dirtyHi - s_glTrack.dirtyLo) * sizeof(GlTrackVertex),
		                &s_glTrack.verts[s_glTrack.dirtyLo]);
#endif
		s_glTrack.dirtyLo = s_glTrack.vertCount;
		s_glTrack.dirtyHi = 0;
	}
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_glTrack.indexBuffer);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, out * sizeof(u16), s_glTrack.frame, GL_STREAM_DRAW);
	return 1;
}

/* A new walk: its first packet on the screen draws the track before itself. */
void NativeGlTrack_BeginWalk(void)
{
	s_glTrack.opaquePending = 1;
	s_glTrack.mixedPending = 0;
	s_glTrack.blendPending = 0;
}

/* Everything opaque, the models' too. Not at the start of the walk: the packets that clear the screen run while it is parsed. */
void NativeGlTrack_DrawOpaque(void)
{
	int key;

	if (!s_glTrack.opaquePending)
	{
		return;
	}
	s_glTrack.opaquePending = 0;
	s_glTrack.modelsPending = NativeGlModel_Count() != 0;
	if (!GlTrack_Prepare())
	{
		memset(s_glTrack.keyCount, 0, sizeof(s_glTrack.keyCount));
		if (!s_glTrack.modelsPending)
		{
			return;
		}
	}
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_NATIVE_TRACK_DRAW);
	NativeRenderer_BeginResidentDepth();
	NativeRenderer_UseTrackShaders(1);
	GlTrack_Bind();
	NativeRenderer_SetStencilMode(0);
	NativeRenderer_SetupClipMode(&activeDrawEnv.clip, &activeDispEnv, 1);
	for (key = 0; key < GLTRACK_KEYS; key++)
	{
		const int blended = GlTrack_Blend(key) != TRACK_ABR_OPAQUE;

		if (key <= GLTRACK_UNTEXTURED)
		{
			if (!blended)
			{
				GlTrack_Draw(key, 0);
			}
		}
		else
		{
			s_glTrack.mixedPending |= s_glTrack.keyCount[key] != 0;
		}
		s_glTrack.blendPending |= blended && (s_glTrack.keyCount[key] != 0);
	}
	if (s_glTrack.modelsPending)
	{
		s_glTrack.modelsPending = NativeGlModel_Draw(0);
		s_glTrack.blendPending |= s_glTrack.modelsPending;
	}
	GlTrack_Unbind();
	NativePerf_EndScope(NATIVE_PERF_BUCKET_NATIVE_TRACK_DRAW);
}

/*
 * The opaque texels of its faces with see-through ones. After the sky: where a face discards, the Vita's GPU has to paint
 * all it has so far, and what comes later over the same place is painted twice.
 */
void NativeGlTrack_DrawMixed(void)
{
	int key;

	if (!s_glTrack.mixedPending)
	{
		return;
	}
	s_glTrack.mixedPending = 0;
	NativeRenderer_UseTrackShaders(1);
	GlTrack_Bind();
	NativeRenderer_SetStencilMode(0);
	NativeRenderer_SetupClipMode(&activeDrawEnv.clip, &activeDispEnv, 1);
	for (key = GLTRACK_MIXED; key < GLTRACK_KEYS; key++)
	{
		GlTrack_Draw(key, (GlTrack_Blend(key) != TRACK_ABR_OPAQUE) ? 1 : 0);
	}
	GlTrack_Unbind();
}

/* Its water, falls and glass, and the models': over the sky, under the first see-through packet. Once per walk. */
void NativeGlTrack_DrawBlended(void)
{
	int key;

	if (!s_glTrack.blendPending)
	{
		return;
	}
	s_glTrack.blendPending = 0;
	NativeRenderer_UseTrackShaders(1);
	GlTrack_Bind();
	NativeRenderer_SetStencilMode(0);
	NativeRenderer_SetupClipMode(&activeDrawEnv.clip, &activeDispEnv, 1);
	for (key = 0; key < GLTRACK_KEYS; key++)
	{
		if (GlTrack_Blend(key) != TRACK_ABR_OPAQUE)
		{
			GlTrack_Draw(key, 2);
		}
	}
	if (s_glTrack.modelsPending)
	{
		s_glTrack.modelsPending = 0;
		NativeGlModel_Draw(1);
	}
	GlTrack_Unbind();
}

#endif
