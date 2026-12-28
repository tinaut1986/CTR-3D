/* Host check (run.sh): NativeModelSplit_Compose, the matrices and clip plane of a
 * kart in water or on ice, vs the walk's own integer steps (split transform, side
 * test, mirror, RTPS) on random instances. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <macros.h>
#include <platform/native_model_split.h>

static unsigned long long s = 88172645463325252ull;
static u32 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (u32)s; }
static int range(int lo, int hi) { return lo + (int)(rnd() % (u32)(hi - lo + 1)); }

/* A rotation about two axes, 4.12, times a scale per row. */
static void rotation(s16 m[3][3], double sx, double sy, double sz)
{
	const double a = range(0, 6283) / 1000.0, b = range(-900, 900) / 1000.0;
	const double r[3][3] = {{cos(a), 0, sin(a)}, {sin(b) * sin(a), cos(b), -sin(b) * cos(a)}, {-cos(b) * sin(a), sin(b), cos(b) * cos(a)}};
	const double sc[3] = {sx, sy, sz};
	int i, j;

	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++) m[i][j] = (s16)lrint(r[i][j] * sc[i] * 4096.0);
}

int main(int argc, char **argv)
{
	const long n = (argc > 1) ? atol(argv[1]) : 200000;
	long i, tested = 0, badSide = 0, badPos = 0;
	double worst = 0.0;

	for (i = 0; i < n; i++)
	{
		struct NativeModelSplit sp;
		s16 rot[3][3];
		s32 t[3] = {range(-2000, 2000), range(-1000, 1000), range(1500, 16000)};
		const s32 h = range(200, 400), ofx = 256, ofy = 120;
		int v;

		memset(&sp, 0, sizeof(sp));
		sp.mode = (rnd() & 1) ? NATIVE_MODEL_SPLIT_WATER : NATIVE_MODEL_SPLIT_REFLECT;
		sp.pre = (rnd() & 3) != 0;
		sp.line = (s16)range(-300, 300);
		rotation(rot, 1.0, 0.85, 1.0);
		rotation(sp.preRot, 0.8, 0.8, 0.8);
		for (v = 0; v < 8; v++)
		{
			const int p[3] = {range(-600, 600), range(-600, 600), range(-600, 600)};
			int part;

			for (part = 0; part < 2; part++)
			{
				float qx[4], qy[4], qw[4], plane[4];
				int q[3], k;
				double view[3], a, b, w, keep, sx, sy, err;
				int walkKeeps;

				for (k = 0; k < 3; k++)
					q[k] = sp.pre ? (((sp.preRot[k][0] * p[0]) + (sp.preRot[k][1] * p[1]) + (sp.preRot[k][2] * p[2])) >> 12) : p[k];
				/* splitDist = line - y; the mirror draws the upper half too. */
				walkKeeps = ((sp.line - q[1]) < 0);
				if ((part == 1) && (sp.mode == NATIVE_MODEL_SPLIT_WATER)) walkKeeps = !walkKeeps;
				if (abs(sp.line - q[1]) <= 2) continue; /* rounding at the line itself */
				if ((part == 1) && (sp.mode == NATIVE_MODEL_SPLIT_REFLECT)) q[1] = (2 * sp.line) - q[1];
				for (k = 0; k < 3; k++)
					view[k] = (double)(((s64)rot[k][0] * q[0] + (s64)rot[k][1] * q[1] + (s64)rot[k][2] * q[2]) >> 12) + t[k];
				if (!NativeModelSplit_Compose(&sp, part, rot, t, h, ofx, ofy, qx, qy, qw, plane)) { badPos++; continue; }
				a = qx[0] * p[0] + qx[1] * p[1] + qx[2] * p[2] + qx[3];
				b = qy[0] * p[0] + qy[1] * p[1] + qy[2] * p[2] + qy[3];
				w = qw[0] * p[0] + qw[1] * p[1] + qw[2] * p[2] + qw[3];
				keep = plane[0] * a + plane[1] * b + plane[2] * w + plane[3];
				tested++;
				if ((keep >= 0.0) != walkKeeps) badSide++;
				if (view[2] < 200.0) continue;
				sx = ofx + h * view[0] / view[2];
				sy = ofy + h * view[1] / view[2];
				err = fmax(fabs((a / w) - sx), fabs((b / w) - sy));
				if (err > worst) worst = err;
				/* Four units of rounding, in depth too. */
				if (err > 4.0 * (h + fabs(sx - ofx) + fabs(sy - ofy)) / view[2]) badPos++;
			}
		}
	}
	printf("split: %ld vertices, %ld on the wrong side, %ld out of place, worst %.2f px\n", tested, badSide, badPos, worst);
	return (badSide != 0) || (badPos != 0);
}
