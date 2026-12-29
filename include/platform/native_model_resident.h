#ifndef NATIVE_MODEL_RESIDENT_H
#define NATIVE_MODEL_RESIDENT_H

#include <macros.h>

// Resident models: the model renderer's fast path (platform/native_model_resident.c).
//
// The capture path (native_model_emit.c) walks a model's command list every frame,
// decodes every vertex, tests and copies every triangle and resolves its texture.
// None of that changes from frame to frame except the vertex positions, and those
// are one of a few dozen animation frames. So here each part is converted once and
// kept in linear memory, in the layout the PICA reads:
//
//   mesh    one per (command list, colours, texture table and, where the game cycles
//           the table, what it holds): the unique vertices'
//           UV + colour, and the triangles as indices, grouped by GPU state.
//   frame   one per animation frame of a mesh: the vertices' positions, exactly as
//           the walk hands them to the GTE.
//   cell    one per texture rectangle a mesh samples, in the models' own atlas.
//
// Drawing an instance is then its matrix and a few indexed draws.

struct Instance;
struct InstDrawPerPlayer;
struct GameTracker;
struct Level;
struct TextureLayout;

enum
{
	MODELRES_MAX_GROUPS = 16,
};

// Which primitive writer the mesh is for: it decides the faces' blending.
enum
{
	MODELRES_WRITER_NORMAL = 0,     // by texture page
	MODELRES_WRITER_DEPTH_FADE = 1, // every face blended, untextured ones not drawn
	MODELRES_WRITER_GHOST = 2,      // every face blended
};

// One indexed draw.
struct NativeModelResGroup
{
	u32 firstIndex;
	u32 indexCount;
	s8 unit;     // model atlas unit, -1 = untextured
	u8 blend;    // BlendMode, 0 = opaque
	u8 cullable; // single-sided: wound so that NCLIP > 0 is the visible side
	u8 pass;     // 0 = opaque pass, 1 = blended pass
};

// GPU layout of the constant stream: 8 bytes.
struct NativeModelResConst
{
	s16 u, v;
	u8 r, g, b, _pad;
};

struct NativeModelResMesh
{
	const u32 *commands;
	const u32 *colors;
	struct TextureLayout *const *textures;
	u32 variant; // which textures the table holds now, for a model whose textures cycle; 0 = they do not
	u8 writer; // MODELRES_WRITER_*
	s8 state;  // 1 = usable, -1 = this model stays on the capture path
	u8 groupCount;
	u16 vertCount;   // unique vertices
	u16 streamCount; // vertices in one animation frame's stream
	u32 triCount;
	const u16 *streamIndex; // unique vertex -> stream vertex
	const struct NativeModelResConst *consts;
	const u16 *indices;
	struct NativeModelResGroup groups[MODELRES_MAX_GROUPS];
};

// dumpreq `mdlres`: 0 = off (capture path only), 1 = on.
extern int g_dbg_modelResident;

// Game thread. The mesh and the positions (s16 x, y, z, w per unique vertex) for
// this instance's current frame, built on first use. 0 = draw it the old way.
int NativeModelRes_Get(const struct Instance *inst, const struct InstDrawPerPlayer *idpp, int writer, const struct NativeModelResMesh **meshOut, const s16 **positionsOut);

// Game thread, once per frame, before the frame's instances.
void NativeModelRes_FrameEdge(void);

// Model data was loaded or moved: forget everything (once the GPU is done with it).
void NativeModelRes_Invalidate(void);

// End of a level load: build every loaded model's mesh and textures behind the
// loading screen instead of on the first frame that shows them.
void NativeModelRes_OnLevelLoad(struct GameTracker *gGT, struct Level *level);

// Draw side, once per frame before the first resident draw: decode new cells and
// the ones whose VRAM changed.
void NativeModelRes_UpdateTextures(void);

#endif
