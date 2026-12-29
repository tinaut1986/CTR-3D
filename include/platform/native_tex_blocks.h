#ifndef NATIVE_TEX_BLOCKS_H
#define NATIVE_TEX_BLOCKS_H

#include <macros.h>

/*
 * Which parts of a decoded texture cell can show anything. A cell (64x64 or
 * 256x256 texels, RGBA5551, PICA 8x8 tiles in Morton order, alpha in bit 0) is
 * split into 8x8 blocks and each gets one bit: set when any of its texels has
 * alpha. The PASS1 / PASS2 views of a semi-transparent texture
 * (N3DS_TexView) are often empty over a whole sprite, and such a triangle draws
 * nothing in that pass.
 */
#define NATIVE_TEX_BLOCKS_ALL 0xFFFFFFFFFFFFFFFFull

/* `tiles`: the cell's side in 8x8 tiles, 8 or 32. */
force_inline u64 NativeTexBlocks_Build(const u16 *tiled, int tiles)
{
	const int shift = (tiles == 32) ? 2 : 0;
	const u16 *t = tiled;
	u64 mask = 0;
	int tx, ty, i;

	for (ty = 0; ty < tiles; ty++)
	{
		for (tx = 0; tx < tiles; tx++, t += 64)
		{
			u32 any = 0;

			for (i = 0; i < 64; i += 4)
			{
				any |= (u32)t[i] | t[i + 1] | t[i + 2] | t[i + 3];
			}
			if ((any & 1u) != 0)
			{
				mask |= 1ull << (((ty >> shift) * 8) + (tx >> shift));
			}
		}
	}
	return mask;
}

/* The blocks under the texels [minU, maxU] x [minV, maxV] of the cell, with one
 * texel around them for the rasteriser's rounding. */
force_inline u64 NativeTexBlocks_Footprint(int minU, int minV, int maxU, int maxV, int tiles)
{
	const int shift = (tiles == 32) ? 5 : 3;
	const int last = (tiles * 8) - 1;
	const int x0 = ((minU > 1) ? (minU - 1) : 0) >> shift;
	const int y0 = ((minV > 1) ? (minV - 1) : 0) >> shift;
	const int x1 = (((maxU + 1) < last) ? (maxU + 1) : last) >> shift;
	const int y1 = (((maxV + 1) < last) ? (maxV + 1) : last) >> shift;
	const u32 row = (0xFFu >> (7 - x1)) & (0xFFu << x0);
	u64 mask = 0;
	int y;

	for (y = y0; y <= y1; y++)
	{
		mask |= (u64)row << (y * 8);
	}
	return mask;
}

#endif
