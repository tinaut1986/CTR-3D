/* Resident sky dome. Included after native_model_resident.c, whose memory it uses. */
#include <common.h>
#include "platform/native_model_resident.h"

#if defined(CTR_NATIVE) && defined(CTR_NATIVE_MODEL_RENDERER) && CTR_NATIVE_MODEL_RENDERER && (defined(__3DS__) || (defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT))

/*
 * The sky dome (game/DrawSky.c) as one resident mesh. Retail projects four of
 * its eight yaw sectors every frame (six with the wide window) and links one
 * POLY_G3 per visible face, all into the farthest OT slot, so the walk meets
 * them last face first. That order is baked here, once per sector the camera
 * can face, and the frame is one draw with the camera's rotation.
 */
#define SKYMESH_SECTORS 8
#define SKYMESH_WINDOW  6 /* +0, +1, -1, -2, +2, -3: DrawSky_Full's emission order */
#define SKYMESH_SCALE   1024.0f
#define SKYMESH_LAYERS  16 /* distinct ordering table slots (SkyboxFace.D) of one dome */
global_variable struct
{
	const struct Skybox *source;
	u32 generation; /* s_mresGeneration of the memory below */
	int farSlot; /* byte offset of the farthest slot its faces use */
	int usable; /* 0: the source cannot be represented, stay on the packets */
	const s16 *positions;
	const struct NativeModelResConst *consts;
	const u16 *indices[SKYMESH_SECTORS];
	u32 indexCount[SKYMESH_SECTORS];
} s_skyMesh;

/* One frame's draw, double-buffered on the sky range's own indices
 * (NativeGpu_ClearSkyRange / NativeGpu_PublishSkyRange). */
global_variable struct
{
	int pending; /* recorded and not drawn yet */
	int sector;
	float qx[4], qy[4], qw[4], h;
} s_skyDraw[2];

int g_dbg_skyResident = 1; /* dumpreq `skyres` */

internal void SkyMesh_Build(const struct Skybox *sky)
{
	static const s8 window[SKYMESH_WINDOW] = {0, 1, -1, -2, 2, -3};
	struct NativeModelResConst *consts;
	s16 *positions;
	u16 *out;
	u8 *block;
	u32 bytes, faces = 0, vertBytes, constBytes;
	s16 layers[SKYMESH_LAYERS];
	int layerCount = 0;
	int i, k, l, s, w;

	s_skyMesh.source = sky;
	s_skyMesh.generation = s_mresGeneration;
	s_skyMesh.usable = 0;
	if ((sky->numVertex <= 0) || (sky->numVertex > 0xFFFF / (int)sizeof(struct ShortVertex)))
	{
		return;
	}
	for (s = 0; s < SKYMESH_SECTORS; s++)
	{
		const struct SkyboxFace *face = sky->ptrFaces[s];
		const int n = (u16)sky->numFaces[s];

		for (i = 0; i < n; i++)
		{
			const u32 limit = (u32)sky->numVertex * (u32)sizeof(struct ShortVertex);

			if ((face[i].A >= limit) || (face[i].B >= limit) || (face[i].C >= limit) || ((face[i].A % sizeof(struct ShortVertex)) != 0) ||
			    ((face[i].B % sizeof(struct ShortVertex)) != 0) || ((face[i].C % sizeof(struct ShortVertex)) != 0))
			{
				Platform_LogInstrument("[SKYRES] face %d of sector %d cannot be a mesh: %d %d %d\n", i, s, face[i].A, face[i].B, face[i].C);
				return;
			}
			/* The slots, farthest first: the order the walk meets them. */
			for (l = 0; (l < layerCount) && (layers[l] > (s16)face[i].D); l++)
			{
			}
			if ((l == layerCount) || (layers[l] != (s16)face[i].D))
			{
				if (layerCount == SKYMESH_LAYERS)
				{
					Platform_LogInstrument("[SKYRES] too many layers\n");
					return;
				}
				for (k = layerCount; k > l; k--)
				{
					layers[k] = layers[k - 1];
				}
				layers[l] = (s16)face[i].D;
				layerCount++;
			}
		}
		faces += (u32)n;
	}
	vertBytes = (u32)sky->numVertex * 8u;
	constBytes = (u32)sky->numVertex * (u32)sizeof(struct NativeModelResConst);
	bytes = vertBytes + constBytes + (faces * SKYMESH_WINDOW * 6u);
	block = (u8 *)ModelRes_Alloc(bytes);
	if ((block == NULL) || (faces == 0))
	{
		return;
	}
	positions = (s16 *)block;
	consts = (struct NativeModelResConst *)(block + vertBytes);
	out = (u16 *)(block + vertBytes + constBytes);
	memset(consts, 0, constBytes);
	for (i = 0; i < sky->numVertex; i++)
	{
		const struct ShortVertex *v = &sky->ptrVertex[i];

		positions[(i * 4) + 0] = v->Position.vx;
		positions[(i * 4) + 1] = v->Position.vy;
		positions[(i * 4) + 2] = v->Position.vz;
		positions[(i * 4) + 3] = 1;
		consts[i].r = v->Color.r;
		consts[i].g = v->Color.g;
		consts[i].b = v->Color.b;
#if !defined(__3DS__)
		consts[i].bright = 1;
		consts[i]._pad = 255;
#endif
	}
	for (s = 0; s < SKYMESH_SECTORS; s++)
	{
		s_skyMesh.indices[s] = out;
		for (l = 0; l < layerCount; l++)
		{
			for (w = SKYMESH_WINDOW - 1; w >= 0; w--)
			{
				const int sector = (s + window[w]) & (SKYMESH_SECTORS - 1);
				const struct SkyboxFace *face = sky->ptrFaces[sector];

				for (i = (int)(u16)sky->numFaces[sector] - 1; i >= 0; i--)
				{
					if ((s16)face[i].D != layers[l])
					{
						continue;
					}
					*out++ = (u16)(face[i].A / sizeof(struct ShortVertex));
					*out++ = (u16)(face[i].B / sizeof(struct ShortVertex));
					*out++ = (u16)(face[i].C / sizeof(struct ShortVertex));
				}
			}
		}
		s_skyMesh.indexCount[s] = (u32)(out - s_skyMesh.indices[s]);
	}
	N3DS_FlushDcache(block, bytes);
	s_skyMesh.positions = positions;
	s_skyMesh.consts = consts;
	s_skyMesh.farSlot = layers[0];
	s_skyMesh.usable = 1;
	Platform_LogInstrument("[SKYRES] %d vertices, %lu faces, %d layers, %lu bytes\n", sky->numVertex, (unsigned long)faces, layerCount, (unsigned long)bytes);
}

/*
 * Takes this frame's dome over from the packets. The GTE holds the camera's
 * rotation, a zero translation, OFX/OFY and H (DrawSky_Full loaded them).
 * 0 = not taken, emit the packets.
 */
int NativeSkyMesh_Record(const struct Skybox *sky, int sector)
{
	const int idx = s_skyRangeWriteIdx;
	const float h = (float)(u16)C2_H;
	const float k = SKYMESH_SCALE / 4096.0f;
	float ox, oy;

#if defined(__3DS__)
	const int can = g_dbg_skyFirst && (g_dbg_modelRender != 0) && g_dbg_drawMerge;
#else
	/* Drawn with the resident track, and one camera per frame. */
	const int can = (g_dbg_modelRender != 0) && (g_dbg_trackRender == 1) && NativeGlTrack_Ready() && (OwnView_Num() == 1) && !s_skyDraw[idx].pending;
#endif

	if (!g_dbg_skyResident || !can || (h <= 0.0f) || !ModelRes_Ready())
	{
		return 0;
	}
	if ((s_skyMesh.source != sky) || (s_skyMesh.generation != s_mresGeneration))
	{
		SkyMesh_Build(sky);
	}
	if (!s_skyMesh.usable)
	{
		return 0;
	}
	s_mresLastUse = s_mresFrameNo;

	/* The model shader's rows (NativeModelDraw_ComposeRows), all three scaled:
	 * the screen position does not change, and the depth it derives from w goes
	 * past every other surface's, which is where a dome with no translation of
	 * its own belongs. */
	ox = ((float)C2_OFX / 65536.0f) / h;
	oy = ((float)C2_OFY / 65536.0f) / h;
	s_skyDraw[idx].qx[0] = ((float)C2_R11 + (ox * (float)C2_R31)) * k;
	s_skyDraw[idx].qx[1] = ((float)C2_R12 + (ox * (float)C2_R32)) * k;
	s_skyDraw[idx].qx[2] = ((float)C2_R13 + (ox * (float)C2_R33)) * k;
	s_skyDraw[idx].qx[3] = 0.0f;
	s_skyDraw[idx].qy[0] = ((float)C2_R21 + (oy * (float)C2_R31)) * k;
	s_skyDraw[idx].qy[1] = ((float)C2_R22 + (oy * (float)C2_R32)) * k;
	s_skyDraw[idx].qy[2] = ((float)C2_R23 + (oy * (float)C2_R33)) * k;
	s_skyDraw[idx].qy[3] = 0.0f;
	s_skyDraw[idx].qw[0] = ((float)C2_R31 * k) / h;
	s_skyDraw[idx].qw[1] = ((float)C2_R32 * k) / h;
	s_skyDraw[idx].qw[2] = ((float)C2_R33 * k) / h;
	s_skyDraw[idx].qw[3] = 0.0f;
	s_skyDraw[idx].h = h;
	s_skyDraw[idx].sector = sector & (SKYMESH_SECTORS - 1);
	s_skyDraw[idx].pending = 1;
	return 1;
}

void NativeSkyMesh_ClearFrame(int writeIdx)
{
	s_skyDraw[writeIdx].pending = 0;
}

#if !defined(__3DS__)
/* The dome's place among the packets: one marker (ParsePrimitive's 0xB3) where its farthest faces were. */
u32 *NativeSkyMesh_EmitMarker(void *farOt, u32 *prim)
{
	uint32_t *ot = (uint32_t *)(void *)((char *)farOt + s_skyMesh.farSlot);

	prim[1] = 0xB3000000u;
	prim[2] = 0;
	CtrGpu_LinkPacket24(ot, prim, prim, 0x02000000);
	return prim + 3;
}

/* At its marker. */
void NativeSkyMesh_Issue(void)
{
	const int idx = s_skyRangeReadIdx;
	const int sector = s_skyDraw[idx].sector;

	if (!s_skyDraw[idx].pending || !s_skyMesh.usable || (s_skyMesh.generation != s_mresGeneration))
	{
		return;
	}
	s_skyDraw[idx].pending = 0;
	NativeGlModel_DrawSky(s_skyMesh.positions, s_skyMesh.consts, s_skyMesh.indices[sector], s_skyMesh.indexCount[sector], s_skyDraw[idx].qx, s_skyDraw[idx].qy,
	                      s_skyDraw[idx].qw, s_skyDraw[idx].h);
}
#else
/* From the sky pass, over the backdrop and the glow. */
void NativeSkyMesh_Issue(void)
{
	static const float noFade[4] = {0.0f, 0.0f, 0.0f, 1.0f};
	const int idx = s_skyRangeReadIdx;
	const int sector = s_skyDraw[idx].sector;

	if (!s_skyDraw[idx].pending || !s_skyMesh.usable || (s_skyMesh.generation != s_mresGeneration))
	{
		return;
	}
	s_skyDraw[idx].pending = 0;
	N3DS_ModelDraw_Begin();
	N3DS_ModelDraw_Instance(s_skyDraw[idx].qx, s_skyDraw[idx].qy, s_skyDraw[idx].qw, s_skyDraw[idx].h, noFade);
	N3DS_ModelDraw_Resident(s_skyMesh.positions, s_skyMesh.consts, s_skyMesh.indices[sector], (int)s_skyMesh.indexCount[sector], -1, 0, 0);
	N3DS_ModelDraw_End();
	/* The bracket left the packet path's texture and combiner memos stale. */
	s_runAtlas = -1;
	s_runUntextured = -1;
}
#endif

#else

int NativeSkyMesh_Record(const struct Skybox *sky, int sector)
{
	(void)sky;
	(void)sector;
	return 0;
}

void NativeSkyMesh_ClearFrame(int writeIdx)
{
	(void)writeIdx;
}

#endif
