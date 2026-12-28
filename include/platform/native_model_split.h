#ifndef NATIVE_MODEL_SPLIT_H
#define NATIVE_MODEL_SPLIT_H

#include <macros.h>

// A model cut at a height, on the GPU: karts in water or mud (two halves, the lower
// one darker) and karts on ice (the upper half and its mirror image). The walk
// (RenderBucket_DrawFunc_Split / _Reflection) cuts every triangle on the CPU; here
// each half is the whole resident mesh with a clip plane.
//
// Pure arithmetic, shared with the host test (platform/n3ds/tests/perf-parity).

enum
{
	NATIVE_MODEL_SPLIT_NONE = 0,
	NATIVE_MODEL_SPLIT_WATER = 1,   // above the line as is, below it darkened
	NATIVE_MODEL_SPLIT_REFLECT = 2, // above the line as is, and mirrored below it, darkened
};

struct NativeModelSplit
{
	u8 mode;     // NATIVE_MODEL_SPLIT_*
	u8 shade;    // the darkened part's colour is colour >> shade
	u8 pre;      // positions go through `preRot` before the split and the view
	s16 line;    // height of the cut, in the space the view matrix takes
	s16 preRot[3][3];
};

// Part 0 is the untouched upper half, part 1 the darkened one.
//
// rot/trans/h/ofx/ofy: the instance's own (model or, with `pre`, world to view).
// qx, qy, qw: the model shader's rows for the raw positions (w * screenX,
// w * screenY, w = view.z / h). plane: a vertex is kept when
// plane[0] * qx.v + plane[1] * qy.v + plane[2] * qw.v + plane[3] >= 0.
// Returns 0 when the view matrix cannot be inverted.
static inline int NativeModelSplit_Compose(const struct NativeModelSplit *split, int part, const s16 rot[3][3], const s32 trans[3], s32 h, s32 ofx, s32 ofy,
                                           float qx[4], float qy[4], float qw[4], float plane[4])
{
	const float k = 1.0f / 4096.0f;
	const int mirrored = (part == 1) && (split->mode == NATIVE_MODEL_SPLIT_REFLECT);
	const float side = (part == 0) ? 1.0f : -1.0f;
	float r[3][3], m[3][3], t[3], g[3], det;
	int i, j;

	if (h == 0)
	{
		return 0;
	}
	for (i = 0; i < 3; i++)
	{
		for (j = 0; j < 3; j++)
		{
			r[i][j] = (float)rot[i][j] * k;
		}
		t[i] = (float)trans[i];
	}

	// Row 1 of the inverse: the height a view position comes from.
	g[0] = (r[1][2] * r[2][0]) - (r[1][0] * r[2][2]);
	g[1] = (r[0][0] * r[2][2]) - (r[0][2] * r[2][0]);
	g[2] = (r[0][2] * r[1][0]) - (r[0][0] * r[1][2]);
	det = (r[0][1] * g[0]) + (r[1][1] * g[1]) + (r[2][1] * g[2]);
	if ((det > -1e-9f) && (det < 1e-9f))
	{
		return 0;
	}
	det = side / det;
	for (i = 0; i < 3; i++)
	{
		g[i] *= det;
	}
	plane[0] = g[0];
	plane[1] = g[1];
	plane[2] = (g[2] * (float)h) - (g[0] * (float)ofx) - (g[1] * (float)ofy);
	plane[3] = -((g[0] * t[0]) + (g[1] * t[1]) + (g[2] * t[2])) - (side * (float)split->line);

	// y -> 2 * line - y, applied between the two matrices.
	for (i = 0; i < 3; i++)
	{
		if (mirrored)
		{
			t[i] += r[i][1] * 2.0f * (float)split->line;
			r[i][1] = -r[i][1];
		}
		for (j = 0; j < 3; j++)
		{
			m[i][j] = split->pre ? (((r[i][0] * (float)split->preRot[0][j]) + (r[i][1] * (float)split->preRot[1][j]) + (r[i][2] * (float)split->preRot[2][j])) * k)
			                     : r[i][j];
		}
	}

	for (j = 0; j < 4; j++)
	{
		const float vx = (j < 3) ? m[0][j] : t[0];
		const float vy = (j < 3) ? m[1][j] : t[1];
		const float vz = (j < 3) ? m[2][j] : t[2];

		qw[j] = vz / (float)h;
		qx[j] = vx + ((float)ofx * qw[j]);
		qy[j] = vy + ((float)ofy * qw[j]);
	}
	return 1;
}

#endif
