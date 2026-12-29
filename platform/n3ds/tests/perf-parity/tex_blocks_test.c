/* native_tex_blocks.h against the texels themselves: a footprint reported empty
 * has no visible texel, and one reported visible has one in a block it touches. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <platform/native_tex_blocks.h>

static u16 s_cell[256 * 256];

static int Visible(int u, int v, int tiles)
{
	const int morton = (u & 1) | ((v & 1) << 1) | ((u & 2) << 1) | ((v & 2) << 2) | ((u & 4) << 2) | ((v & 4) << 3);

	return s_cell[((((v >> 3) * tiles) + (u >> 3)) * 64) + morton] & 1;
}

int main(int argc, char **argv)
{
	const long trials = (argc > 1) ? atol(argv[1]) : 100000;
	long n, empty = 0;
	int tiles = 8, dim = 64, i, u, v;
	u64 blocks = 0;

	srand(1);
	for (n = 0; n < trials; n++)
	{
		if ((n % 200) == 0)
		{
			const int dots = rand() % 40;

			tiles = ((n / 200) & 1) ? 32 : 8;
			dim = tiles * 8;
			for (i = 0; i < dim * dim; i++)
			{
				s_cell[i] = (u16)(rand() << 1); /* colour without alpha */
			}
			for (i = 0; i < dots; i++)
			{
				s_cell[rand() % (dim * dim)] |= 1;
			}
			blocks = NativeTexBlocks_Build(s_cell, tiles);
		}
		{
			const int u0 = rand() % dim, v0 = rand() % dim;
			const int u1 = u0 + (rand() % (dim - u0)), v1 = v0 + (rand() % (dim - v0));
			const int hit = (blocks & NativeTexBlocks_Footprint(u0, v0, u1, v1, tiles)) != 0;
			const int size = (tiles == 32) ? 32 : 8;
			int near = 0, inside = 0;

			for (v = 0; v < dim; v++)
			{
				for (u = 0; u < dim; u++)
				{
					if (!Visible(u, v, tiles))
					{
						continue;
					}
					inside |= (u >= u0 - 1) && (u <= u1 + 1) && (v >= v0 - 1) && (v <= v1 + 1);
					near |= (u / size >= (u0 > 0 ? u0 - 1 : 0) / size) && (u / size <= (u1 + 1) / size) && (v / size >= (v0 > 0 ? v0 - 1 : 0) / size) && (v / size <= (v1 + 1) / size);
				}
			}
			if ((inside && !hit) || (hit != near))
			{
				printf("MISMATCH trial %ld: tiles %d rect %d,%d-%d,%d hit %d inside %d near %d\n", n, tiles, u0, v0, u1, v1, hit, inside, near);
				return 1;
			}
			empty += !hit;
		}
	}
	printf("%ld footprints, %ld empty, all as their texels\n", trials, empty);
	return 0;
}
