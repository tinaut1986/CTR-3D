#include <macros.h>
#include <platform/native_assets.h>
#include <platform/native_disc_image.h>
#include <platform/native_perf.h>
#include <platform/native_renderer.h>
#include <platform/native_str.h>
#include <psx/libgpu.h>

#include <stdio.h>
#include <string.h>

#ifdef __3DS__
void NativeRenderer3DS_SetVideoRect(int x, int y, int w, int h);
#define NATIVE_STR_SET_VIDEO_RECT(x, y, w, h) NativeRenderer3DS_SetVideoRect((x), (y), (w), (h))
#else
#define NATIVE_STR_SET_VIDEO_RECT(x, y, w, h) ((void)0)
#endif

#define NATIVE_STR_EXTRACTED_SECTOR_SIZE    0x800
#define NATIVE_STR_CD_SECTOR_SIZE           0x920
#define NATIVE_STR_CD_SUBHEADER_SIZE        0x8
#define NATIVE_STR_SECTOR_HEADER            0x20
#define NATIVE_STR_EXTRACTED_SECTOR_PAYLOAD (NATIVE_STR_EXTRACTED_SECTOR_SIZE - NATIVE_STR_SECTOR_HEADER)
#define NATIVE_STR_CD_SECTOR_PAYLOAD        NATIVE_STR_EXTRACTED_SECTOR_PAYLOAD
#define NATIVE_STR_MAX_RECORD_SIZE          NATIVE_STR_CD_SECTOR_SIZE
#define NATIVE_STR_MAX_FRAME_SECTORS        10
#define NATIVE_STR_MAX_FRAME_BYTES          (NATIVE_STR_MAX_FRAME_SECTORS * NATIVE_STR_CD_SECTOR_PAYLOAD)
#define NATIVE_STR_MAX_WIDTH                512
#define NATIVE_STR_MAX_HEIGHT               240
#define NATIVE_STR_ID                       0x80010160u
#define NATIVE_STR_BS_ID                    0x3800u
#define NATIVE_STR_END_OF_BLOCK             0xfe00u
#define NATIVE_STR_IDCT_SHIFT               14
#define NATIVE_STR_IDCT_SCALE               (1 << NATIVE_STR_IDCT_SHIFT)
#define NATIVE_STR_SCRAPBOOK_PATH           "TEST.STR"
#define NATIVE_STR_SCRAPBOOK_FRAME_COUNT    0x1148
/*
 * Disc-source read-ahead depth. STR consumption is strictly sequential single
 * sectors, but on 3DS a disc-image read costs ~26ms per CALL almost
 * regardless of size, so a ~190-sector FMV consumed as singles paid ~5s of
 * main-thread disc time. Refilling a full chunk at a time turns that into a
 * handful of calls; sized to the chunk so one refill is exactly one disc
 * call, which keeps the str= site tally equal to actual disc calls.
 */
#define NATIVE_STR_READAHEAD_SECTORS        NATIVE_DISC_IMAGE_CHUNK_SECTORS

enum NativeSTRFormat
{
	NATIVE_STR_FORMAT_EXTRACTED,
	NATIVE_STR_FORMAT_CD_STREAM,
};

enum NativeSTRSource
{
	NATIVE_STR_SOURCE_NONE,
	NATIVE_STR_SOURCE_HOST_FILE,
	NATIVE_STR_SOURCE_DISC,
};

struct NativeSTRState
{
	FILE *file;
	struct NativeDiscImageFile discFile;
	s32 active;
	s32 format;
	s32 source;
	s32 loop;
	s32 bigfileSector;
	u32 fileBaseOffset;
	u32 fileBaseSector;
	u32 currentSector;
	s32 frameIndex;
	s32 frameLimit;
	s32 frameSize;
	s32 width;
	s32 height;
	u32 readAheadStart;
	u32 readAheadCount;
	/*
	 * Caller-owned scratch, main-thread role: every STR reader (track preview,
	 * scrapbook) runs on the main thread, and on 3DS the owner picks which
	 * per-role fd the read goes through -- tagging it AUDIO would put FMV reads
	 * on the XA worker's fd and reintroduce the shared-position race the
	 * per-role fds exist to delete. readAhead is sized for the wider CD-record
	 * stride; extracted-format sectors (0x800) pack into it at their own stride.
	 */
	struct NativeDiscImageScratch discScratch;
	u8 readAhead[NATIVE_STR_READAHEAD_SECTORS * NATIVE_STR_CD_SECTOR_SIZE];
	u8 frameData[NATIVE_STR_MAX_FRAME_BYTES];
	u16 rgb555[NATIVE_STR_MAX_WIDTH * NATIVE_STR_MAX_HEIGHT];
};

struct NativeSTRSectorHeader
{
	u32 id;
	u16 chunkIndex;
	u16 chunkCount;
	u32 frameIndex;
	u32 frameSize;
	u16 width;
	u16 height;
};

struct NativeSTRBitReader
{
	const u8 *data;
	s32 size;
	s32 nextByte; /* next 16-bit word to load into buf */
	u32 buf;      /* the next bufBits bits of the stream, MSB-aligned */
	s32 bufBits;  /* 17..32 between calls (NativeSTR_FillBits) */
};

struct NativeSTRAcGroup
{
	u16 prefix;
	u8 prefixBits;
	u8 indexBits;
	u8 valueCount;
	u16 values[16];
};

global_variable struct NativeSTRState s_str;

// NOTE(aalhendi): MDEC tables and BS v1/v2/v3 Huffman groups are transcribed
// from psx-spx's documented PS1 MDEC/STR format.
global_variable const u8 s_mdecZagzig[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// NOTE(aalhendi): PSX MDEC default quantization table: MPEG-1 intra matrix
// with the first value changed from 8 to 2.
global_variable const u8 s_mdecQuantTable[64] = {
    2,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

// NOTE(aalhendi): Q14 fixed-point form of the standard 8x8 IDCT cosine
// basis. Native decodes track-preview STR frames on CPU; retail sends this
// work to PS1 MDEC hardware.
// clang-format off
global_variable const s16 s_idctBasis[8][8] = {
    { 11585,  16069,  15137,  13623,  11585,   9102,   6270,   3196},
    { 11585,  13623,   6270,  -3196, -11585, -16069, -15137,  -9102},
    { 11585,   9102,  -6270, -16069, -11585,   3196,  15137,  13623},
    { 11585,   3196, -15137,  -9102,  11585,  13623,  -6270, -16069},
    { 11585,  -3196, -15137,   9102,  11585, -13623,  -6270,  16069},
    { 11585,  -9102,  -6270,  16069, -11585,  -3196,  15137, -13623},
    { 11585, -13623,   6270,   3196, -11585,  16069, -15137,   9102},
    { 11585, -16069,  15137, -13623,  11585,  -9102,   6270,  -3196},
};
// clang-format on

// NOTE(aalhendi): BS v1/v2/v3 AC Huffman groups, expressed from the documented
// PS1 MDEC bit patterns. CTR track previews use BS v2.
global_variable const struct NativeSTRAcGroup s_acGroups[] = {
    {0x2, 2, 0, 1, {NATIVE_STR_END_OF_BLOCK}},
    {0x3, 2, 0, 1, {0x0001}},
    {0x3, 3, 0, 1, {0x0401}},
    {0x2, 3, 1, 2, {0x0002, 0x0801}},
    {0x3, 4, 1, 2, {0x1001, 0x0c01}},
    {0x5, 5, 0, 1, {0x0003}},
    {0x4, 5, 3, 8, {0x3401, 0x0006, 0x3001, 0x2c01, 0x0c02, 0x0403, 0x0005, 0x2801}},
    {0x1, 4, 2, 4, {0x1c01, 0x1801, 0x0402, 0x1401}},
    {0x1, 5, 2, 4, {0x0802, 0x2401, 0x0004, 0x2001}},
    {0x1, 7, 3, 8, {0x4001, 0x1402, 0x0007, 0x0803, 0x0404, 0x3c01, 0x3801, 0x1002}},
    {0x1, 8, 4, 16, {0x000b, 0x2002, 0x1003, 0x000a, 0x0804, 0x1c02, 0x5401, 0x5001, 0x0009, 0x4c01, 0x4801, 0x0405, 0x0c03, 0x0008, 0x1802, 0x4401}},
    {0x1, 9, 4, 16, {0x2802, 0x2402, 0x1403, 0x0c04, 0x0805, 0x0407, 0x0406, 0x000f, 0x000e, 0x000d, 0x000c, 0x6801, 0x6401, 0x6001, 0x5c01, 0x5801}},
    {0x1, 10, 4, 16, {0x001f, 0x001e, 0x001d, 0x001c, 0x001b, 0x001a, 0x0019, 0x0018, 0x0017, 0x0016, 0x0015, 0x0014, 0x0013, 0x0012, 0x0011, 0x0010}},
    {0x1, 11, 4, 16, {0x0028, 0x0027, 0x0026, 0x0025, 0x0024, 0x0023, 0x0022, 0x0021, 0x0020, 0x040e, 0x040d, 0x040c, 0x040b, 0x040a, 0x0409, 0x0408}},
    {0x1, 12, 4, 16, {0x0412, 0x0411, 0x0410, 0x040f, 0x1803, 0x4002, 0x3c02, 0x3802, 0x3402, 0x3002, 0x2c02, 0x7c01, 0x7801, 0x7401, 0x7001, 0x6c01}},
};

internal u16 NativeSTR_ReadLE16(const u8 *p)
{
	return (u16)(p[0] | (p[1] << 8));
}

internal u32 NativeSTR_ReadLE32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

internal s32 NativeSTR_Sign10(u32 value)
{
	value &= 0x3ff;
	return (value & 0x200) ? (s32)value - 0x400 : (s32)value;
}

/* Clamp to 0..255; one instruction on the ARM11 (USAT). */
static inline __attribute__((always_inline)) s32 NativeSTR_Sat8(s32 value)
{
#if defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 6)
	s32 r;

	__asm__("usat %0, #8, %1" : "=r"(r) : "r"(value));
	return r;
#else
	return (value < 0) ? 0 : ((value > 255) ? 255 : value);
#endif
}

internal u16 NativeSTR_NegateMdecCode(u16 code)
{
	return (u16)((code & 0xfc00) | ((u32)-NativeSTR_Sign10(code) & 0x3ff));
}

/* Stream = little-endian 16-bit words, most significant bit first, zero past the end (a word
 * counts only if both its bytes are inside). The reader keeps the next 17..32 bits in buf,
 * MSB-aligned, so a peek is one shift and the decoder touches memory once per 16 bits. (The
 * first version rebuilt a 48-bit window from memory on every peek, and the AC decoder peeked
 * once per Huffman group: up to 17 rebuilds for one long code, most of the preview's ~48 ms a
 * frame on an Old 3DS, #3.) */
static inline __attribute__((always_inline)) void NativeSTR_FillBits(struct NativeSTRBitReader *br)
{
	while (br->bufBits <= 16)
	{
		u32 word = 0;

		if (br->nextByte + 1 < br->size)
		{
			word = NativeSTR_ReadLE16(&br->data[br->nextByte]);
		}
		br->buf |= word << (16 - br->bufBits);
		br->bufBits += 16;
		br->nextByte += 2;
	}
}

/* Start at a 16-bit word boundary (byteOffset even). */
internal void NativeSTR_InitBits(struct NativeSTRBitReader *br, const u8 *data, s32 size, s32 byteOffset)
{
	br->data = data;
	br->size = size;
	br->nextByte = byteOffset;
	br->buf = 0;
	br->bufBits = 0;
	NativeSTR_FillBits(br);
}

/* 1..17 bits (17 are always buffered). */
static inline __attribute__((always_inline)) u32 NativeSTR_PeekBits(struct NativeSTRBitReader *br, s32 count)
{
	return br->buf >> (32 - count);
}

/* 1..17 bits. */
static inline __attribute__((always_inline)) void NativeSTR_SkipBits(struct NativeSTRBitReader *br, s32 count)
{
	br->buf <<= count;
	br->bufBits -= count;
	NativeSTR_FillBits(br);
}

static inline __attribute__((always_inline)) u32 NativeSTR_ReadBits(struct NativeSTRBitReader *br, s32 count)
{
	u32 value = NativeSTR_PeekBits(br, count);

	NativeSTR_SkipBits(br, count);
	return value;
}

/* Every AC code is identified by its leading zeros (and, for the short ones, the one or two
 * bits after the first 1): one peek picks the group the old group-by-group search found, then
 * the same prefix/index/sign reads follow, so the decode is bit-identical. Prefixes, in
 * s_acGroups order: 10 11 011 010 0011 00101 00100 0001 00001, escape 000001, then 0000001 ..
 * 000000000001 (groups 9..14); twelve zeros = end of block. */
internal s32 NativeSTR_ReadAcCode(struct NativeSTRBitReader *br, u16 *outCode)
{
	const u32 w = NativeSTR_PeekBits(br, 16);
	const s32 lz = (w == 0) ? 16 : (__builtin_clz(w) - 16);
	const struct NativeSTRAcGroup *group;
	u16 code;
	u32 index = 0;
	u32 sign = 0;
	s32 g;

	if (lz == 5)
	{
		NativeSTR_SkipBits(br, 6);
		*outCode = (u16)NativeSTR_ReadBits(br, 16);
		return 1;
	}
	if (lz >= 12)
	{
		NativeSTR_SkipBits(br, 12);
		*outCode = NATIVE_STR_END_OF_BLOCK;
		return 1;
	}

	switch (lz)
	{
	case 0:
		g = ((w >> 14) & 1) ? 1 : 0; /* 11 : 10 */
		break;
	case 1:
		g = ((w >> 13) & 1) ? 2 : 3; /* 011 : 010 */
		break;
	case 2:
		g = ((w >> 12) & 1) ? 4 : (((w >> 11) & 1) ? 5 : 6); /* 0011 : 00101 : 00100 */
		break;
	case 3:
		g = 7;
		break;
	case 4:
		g = 8;
		break;
	default:
		g = lz + 3; /* 6 -> group 9 ... 11 -> group 14 */
		break;
	}

	/* prefix + index + sign is at most 12 + 4 + 1 = 17 bits, all in one peek and one skip. */
	group = &s_acGroups[g];
	{
		const u32 w17 = NativeSTR_PeekBits(br, 17);
		const s32 hasSign = (group->values[0] != NATIVE_STR_END_OF_BLOCK) ? 1 : 0;
		const s32 used = group->prefixBits + group->indexBits;

		if (group->indexBits != 0)
		{
			index = (w17 >> (17 - used)) & ((1u << group->indexBits) - 1u);
		}
		if (hasSign)
		{
			sign = (w17 >> (16 - used)) & 1u;
		}
		NativeSTR_SkipBits(br, used + hasSign);
	}

	if (index >= group->valueCount)
	{
		return 0;
	}

	code = group->values[index];
	*outCode = (sign != 0) ? NativeSTR_NegateMdecCode(code) : code;
	return 1;
}

/* Wide form of NativeSTR_IDCT below: 64-bit intermediates, for blocks with a coefficient of
 * 16384 or more in magnitude (the narrow path would overflow). */
internal void NativeSTR_IDCTWide(const s32 *coefficients, s32 *out)
{
	/* Separable form of the 4-way sum: the integer sums are exact, so the result
	 * (and its single final rounding) is bit-identical to the direct version,
	 * for ~1/8 of the multiplications; rows of zero coefficients are skipped. */
	s64 tmp[8][8];
	u32 rowMask = 0;
	s32 x;
	s32 y;
	s32 u;
	s32 v;

	/* DC only (flat blocks, common): every output is the same value. */
	if ((coefficients[1] | coefficients[2] | coefficients[3] | coefficients[4] | coefficients[5] | coefficients[6] | coefficients[7]) == 0)
	{
		s32 rest = 0;

		for (u = 8; u < 64; u++)
		{
			rest |= coefficients[u];
		}
		if (rest == 0)
		{
			const s64 sum = (s64)s_idctBasis[0][0] * ((s64)s_idctBasis[0][0] * coefficients[0]);
			const s32 value = (sum >= 0) ? (s32)((sum + ((s64)1 << 29)) >> 30) : -(s32)(((-sum) + ((s64)1 << 29)) >> 30);

			for (u = 0; u < 64; u++)
			{
				out[u] = value;
			}
			return;
		}
	}

	for (v = 0; v < 8; v++)
	{
		const s32 *row = &coefficients[v * 8];
		s32 last = 7;

		while ((last >= 0) && (row[last] == 0))
		{
			last--;
		}
		if (last < 0)
		{
			continue;
		}

		rowMask |= 1u << v;
		for (x = 0; x < 8; x++)
		{
			s64 sum = 0;

			for (u = 0; u <= last; u++)
			{
				sum += (s64)s_idctBasis[x][u] * row[u];
			}
			tmp[v][x] = sum;
		}
	}

	for (y = 0; y < 8; y++)
	{
		for (x = 0; x < 8; x++)
		{
			s64 sum = 0;

			for (v = 0; v < 8; v++)
			{
				if (rowMask & (1u << v))
				{
					sum += (s64)s_idctBasis[y][v] * tmp[v][x];
				}
			}

			/* Round half away from zero, divide by 2^30 (SCALE^2 * 4). The division by a
			 * power of two is a shift: a 64-bit '/' was a libgcc call per output sample. */
			if (sum >= 0)
			{
				out[y * 8 + x] = (s32)((sum + ((s64)NATIVE_STR_IDCT_SCALE * NATIVE_STR_IDCT_SCALE * 2)) >> (2 * NATIVE_STR_IDCT_SHIFT + 2));
			}
			else
			{
				out[y * 8 + x] = -(s32)(((-sum) + ((s64)NATIVE_STR_IDCT_SCALE * NATIVE_STR_IDCT_SCALE * 2)) >> (2 * NATIVE_STR_IDCT_SHIFT + 2));
			}
		}
	}
}

/*
 * The IDCT the decoder calls. Bit-identical to the wide form: the same integer sums (in a
 * different grouping) and the same final rounding.
 *
 * - The Q14 basis is exactly symmetric: output 7-x takes the even-index terms of output x with
 *   the same sign and the odd-index ones negated, and the even part has the same symmetry
 *   again. Grouping by it (E +/- O) makes an 8-point transform 22 multiplies instead of 64.
 * - The row pass runs in 32 bits and the column pass as 32x32->64 multiplies (SMULL/SMLAL on
 *   the ARM11); the wide form's 64x64 multiplies were software routines. Exact while every
 *   |coefficient| < 16384: a row sum (and each of its partial sums) is then below
 *   8 * 16069 * 16383 < 2^31. Anything larger (no real video gets close) takes the wide form.
 * The direct form cost 21 ms of the track preview's 30 ms decode on an Old 3DS (#3).
 */
#define NATIVE_STR_C1 16069
#define NATIVE_STR_C2 15137
#define NATIVE_STR_C3 13623
#define NATIVE_STR_C4 11585
#define NATIVE_STR_C5 9102
#define NATIVE_STR_C6 6270
#define NATIVE_STR_C7 3196

/* One row: out[x] = sum over u of s_idctBasis[x][u] * in[u], in 32 bits. */
internal void NativeSTR_IDCTRow(const s32 *in, s32 *out)
{
	const s32 ee0 = NATIVE_STR_C4 * (in[0] + in[4]);
	const s32 ee1 = NATIVE_STR_C4 * (in[0] - in[4]);
	const s32 eo0 = (NATIVE_STR_C2 * in[2]) + (NATIVE_STR_C6 * in[6]);
	const s32 eo1 = (NATIVE_STR_C6 * in[2]) - (NATIVE_STR_C2 * in[6]);
	const s32 e0 = ee0 + eo0;
	const s32 e3 = ee0 - eo0;
	const s32 e1 = ee1 + eo1;
	const s32 e2 = ee1 - eo1;
	const s32 o0 = (NATIVE_STR_C1 * in[1]) + (NATIVE_STR_C3 * in[3]) + (NATIVE_STR_C5 * in[5]) + (NATIVE_STR_C7 * in[7]);
	const s32 o1 = (NATIVE_STR_C3 * in[1]) - (NATIVE_STR_C7 * in[3]) - (NATIVE_STR_C1 * in[5]) - (NATIVE_STR_C5 * in[7]);
	const s32 o2 = (NATIVE_STR_C5 * in[1]) - (NATIVE_STR_C1 * in[3]) + (NATIVE_STR_C7 * in[5]) + (NATIVE_STR_C3 * in[7]);
	const s32 o3 = (NATIVE_STR_C7 * in[1]) - (NATIVE_STR_C5 * in[3]) + (NATIVE_STR_C3 * in[5]) - (NATIVE_STR_C1 * in[7]);

	out[0] = e0 + o0;
	out[7] = e0 - o0;
	out[1] = e1 + o1;
	out[6] = e1 - o1;
	out[2] = e2 + o2;
	out[5] = e2 - o2;
	out[3] = e3 + o3;
	out[4] = e3 - o3;
}

/* Round half away from zero, divide by 2^30 (SCALE^2 * 4), exactly as the wide form. */
internal s32 NativeSTR_IDCTRound(s64 sum)
{
	return (sum >= 0) ? (s32)((sum + ((s64)1 << 29)) >> 30) : -(s32)(((-sum) + ((s64)1 << 29)) >> 30);
}

/* One column of the row results (stride 8): 64-bit sums of 32x32 products. */
internal void NativeSTR_IDCTColumn(const s32 *t, s32 *out)
{
	const s64 ee0 = ((s64)NATIVE_STR_C4 * t[0]) + ((s64)NATIVE_STR_C4 * t[32]);
	const s64 ee1 = ((s64)NATIVE_STR_C4 * t[0]) - ((s64)NATIVE_STR_C4 * t[32]);
	const s64 eo0 = ((s64)NATIVE_STR_C2 * t[16]) + ((s64)NATIVE_STR_C6 * t[48]);
	const s64 eo1 = ((s64)NATIVE_STR_C6 * t[16]) - ((s64)NATIVE_STR_C2 * t[48]);
	const s64 e0 = ee0 + eo0;
	const s64 e3 = ee0 - eo0;
	const s64 e1 = ee1 + eo1;
	const s64 e2 = ee1 - eo1;
	const s64 o0 = ((s64)NATIVE_STR_C1 * t[8]) + ((s64)NATIVE_STR_C3 * t[24]) + ((s64)NATIVE_STR_C5 * t[40]) + ((s64)NATIVE_STR_C7 * t[56]);
	const s64 o1 = ((s64)NATIVE_STR_C3 * t[8]) - ((s64)NATIVE_STR_C7 * t[24]) - ((s64)NATIVE_STR_C1 * t[40]) - ((s64)NATIVE_STR_C5 * t[56]);
	const s64 o2 = ((s64)NATIVE_STR_C5 * t[8]) - ((s64)NATIVE_STR_C1 * t[24]) + ((s64)NATIVE_STR_C7 * t[40]) + ((s64)NATIVE_STR_C3 * t[56]);
	const s64 o3 = ((s64)NATIVE_STR_C7 * t[8]) - ((s64)NATIVE_STR_C5 * t[24]) + ((s64)NATIVE_STR_C3 * t[40]) - ((s64)NATIVE_STR_C1 * t[56]);

	out[0] = NativeSTR_IDCTRound(e0 + o0);
	out[56] = NativeSTR_IDCTRound(e0 - o0);
	out[8] = NativeSTR_IDCTRound(e1 + o1);
	out[48] = NativeSTR_IDCTRound(e1 - o1);
	out[16] = NativeSTR_IDCTRound(e2 + o2);
	out[40] = NativeSTR_IDCTRound(e2 - o2);
	out[24] = NativeSTR_IDCTRound(e3 + o3);
	out[32] = NativeSTR_IDCTRound(e3 - o3);
}

internal void NativeSTR_IDCT(const s32 *coefficients, s32 *out)
{
	s32 tmp[64];
	u32 magnitudes = 0;
	s32 acOr = 0;
	s32 i;

	for (i = 0; i < 64; i++)
	{
		const s32 c = coefficients[i];

		magnitudes |= (u32)((c < 0) ? -c : c);
		if (i != 0)
		{
			acOr |= c;
		}
	}
	if ((magnitudes & ~16383u) != 0)
	{
		NativeSTR_IDCTWide(coefficients, out);
		return;
	}

	/* DC only (flat blocks, common): every output is the same value. */
	if (acOr == 0)
	{
		const s32 value = NativeSTR_IDCTRound((s64)NATIVE_STR_C4 * ((s64)NATIVE_STR_C4 * coefficients[0]));

		for (i = 0; i < 64; i++)
		{
			out[i] = value;
		}
		return;
	}

	for (i = 0; i < 8; i++)
	{
		const s32 *row = &coefficients[i * 8];

		if ((row[0] | row[1] | row[2] | row[3] | row[4] | row[5] | row[6] | row[7]) == 0)
		{
			memset(&tmp[i * 8], 0, 8 * sizeof(s32));
		}
		else
		{
			NativeSTR_IDCTRow(row, &tmp[i * 8]);
		}
	}
	for (i = 0; i < 8; i++)
	{
		NativeSTR_IDCTColumn(&tmp[i], &out[i]);
	}
}

/*
 * The IDCT of nearly every block: 16-bit operands, two products per instruction
 * (SMUAD/SMUSD on the ARM11), and only for the rows that have coefficients.
 *
 * Coefficients and row results are kept in the order s_idctOrder gives (0 4 2 6 1 3 5 7),
 * so each pair the butterfly multiplies lies in one word; one kernel does both passes. The
 * row results keep 3 fractional bits: the output is within one of the exact form's, of
 * which the picture keeps the top 5 bits. Only while the coefficients add up to less than
 * NATIVE_STR_FAST_SUM: past that they would not fit, and the exact form is used.
 */
#define NATIVE_STR_FAST_SUM 4000
#define NATIVE_STR_PAIR(lo, hi) (((u32)(hi) << 16) | (u32)(lo))

/* Position of coefficient or row k in its group of eight. */
global_variable const u8 s_idctOrder[8] = {0, 4, 2, 5, 1, 6, 3, 7};

#if defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 6)
#define NATIVE_STR_DUAL(name, op)                                         \
	static inline __attribute__((always_inline)) s32 name(u32 a, u32 b)   \
	{                                                                     \
		s32 r;                                                            \
		__asm__(op " %0, %1, %2" : "=r"(r) : "r"(a), "r"(b) : "cc");      \
		return r;                                                         \
	}
NATIVE_STR_DUAL(NativeSTR_MulAdd2, "smuad")
NATIVE_STR_DUAL(NativeSTR_MulSub2, "smusd")
#else
static inline s32 NativeSTR_MulAdd2(u32 a, u32 b)
{
	return ((s32)(s16)a * (s16)b) + ((s32)(s16)(a >> 16) * (s16)(b >> 16));
}
static inline s32 NativeSTR_MulSub2(u32 a, u32 b)
{
	return ((s32)(s16)a * (s16)b) - ((s32)(s16)(a >> 16) * (s16)(b >> 16));
}
#endif

/* Eight points from `in` (s_idctOrder order) to every `stride`-th of `out`. */
static inline __attribute__((always_inline)) void NativeSTR_IDCT8(const s16 *in, s16 *out, s32 stride, s32 shift)
{
	const s32 half = 1 << (shift - 1);
	u32 w[4];
	s32 ee0, ee1, eo0, eo1, e0, e1, e2, e3, o0, o1, o2, o3;

	memcpy(w, in, sizeof(w)); /* 0 4 | 2 6 | 1 3 | 5 7 */
	ee0 = NativeSTR_MulAdd2(w[0], NATIVE_STR_PAIR(NATIVE_STR_C4, NATIVE_STR_C4)) + half;
	ee1 = NativeSTR_MulSub2(w[0], NATIVE_STR_PAIR(NATIVE_STR_C4, NATIVE_STR_C4)) + half;
	eo0 = NativeSTR_MulAdd2(w[1], NATIVE_STR_PAIR(NATIVE_STR_C2, NATIVE_STR_C6));
	eo1 = NativeSTR_MulSub2(w[1], NATIVE_STR_PAIR(NATIVE_STR_C6, NATIVE_STR_C2));
	e0 = ee0 + eo0;
	e3 = ee0 - eo0;
	e1 = ee1 + eo1;
	e2 = ee1 - eo1;
	o0 = NativeSTR_MulAdd2(w[2], NATIVE_STR_PAIR(NATIVE_STR_C1, NATIVE_STR_C3)) + NativeSTR_MulAdd2(w[3], NATIVE_STR_PAIR(NATIVE_STR_C5, NATIVE_STR_C7));
	o1 = NativeSTR_MulSub2(w[2], NATIVE_STR_PAIR(NATIVE_STR_C3, NATIVE_STR_C7)) - NativeSTR_MulAdd2(w[3], NATIVE_STR_PAIR(NATIVE_STR_C1, NATIVE_STR_C5));
	o2 = NativeSTR_MulSub2(w[2], NATIVE_STR_PAIR(NATIVE_STR_C5, NATIVE_STR_C1)) + NativeSTR_MulAdd2(w[3], NATIVE_STR_PAIR(NATIVE_STR_C7, NATIVE_STR_C3));
	o3 = NativeSTR_MulSub2(w[2], NATIVE_STR_PAIR(NATIVE_STR_C7, NATIVE_STR_C5)) + NativeSTR_MulSub2(w[3], NATIVE_STR_PAIR(NATIVE_STR_C3, NATIVE_STR_C1));

	out[0] = (s16)((e0 + o0) >> shift);
	out[7 * stride] = (s16)((e0 - o0) >> shift);
	out[1 * stride] = (s16)((e1 + o1) >> shift);
	out[6 * stride] = (s16)((e1 - o1) >> shift);
	out[2 * stride] = (s16)((e2 + o2) >> shift);
	out[5 * stride] = (s16)((e2 - o2) >> shift);
	out[3 * stride] = (s16)((e3 + o3) >> shift);
	out[4 * stride] = (s16)((e3 - o3) >> shift);
}

/* rowMask: the rows with a coefficient (bit = row). The rows of `coefficients` are in plain
 * order, each one's columns in s_idctOrder's. */
internal void NativeSTR_IDCTFast(const s16 *coefficients, u32 rowMask, s16 *out)
{
	s16 tmp[64] __attribute__((aligned(4)));
	s32 v, x;

	if (rowMask == 1u) /* the same row eight times */
	{
		s16 row[8];

		NativeSTR_IDCT8(coefficients, row, 1, 11);
		for (x = 0; x < 8; x++)
		{
			out[x] = (s16)(((row[x] * NATIVE_STR_C4) + (1 << 18)) >> 19);
		}
		for (v = 1; v < 8; v++)
		{
			memcpy(&out[v * 8], out, 8 * sizeof(*out));
		}
		return;
	}
	memset(tmp, 0, sizeof(tmp));
	for (v = 0; v < 8; v++)
	{
		if ((rowMask >> v) & 1u)
		{
			NativeSTR_IDCT8(&coefficients[v * 8], &tmp[s_idctOrder[v]], 8, 11);
		}
	}
	for (x = 0; x < 8; x++)
	{
		NativeSTR_IDCT8(&tmp[x * 8], &out[x], 8, 19);
	}
}

/* AC codes of up to 9 bits, sign included, by the next 9 bits: code | length << 16; 0 = a
 * longer one (NativeSTR_ReadAcCode). Filled from NativeSTR_ReadAcCode itself. */
global_variable u32 s_acShort[512];

internal void NativeSTR_InitAcShort(void)
{
	s32 i;

	if (s_acShort[511] != 0)
	{
		return;
	}
	for (i = 0; i < 512; i++)
	{
		const u32 bits = (u32)i << 7;
		const u8 data[8] = {(u8)bits, (u8)(bits >> 8), 0, 0, 0, 0, 0, 0};
		struct NativeSTRBitReader br;
		u16 code;
		s32 used;

		if (i < 8) /* six zeros or more: long codes and the escape's neighbours */
		{
			continue;
		}
		if ((i >> 3) == 1) /* 000001: the escape */
		{
			continue;
		}
		NativeSTR_InitBits(&br, data, 8, 0);
		if (NativeSTR_ReadAcCode(&br, &code) == 0)
		{
			continue;
		}
		used = (br.nextByte * 8) - br.bufBits;
		if (used <= 9)
		{
			s_acShort[i] = code | ((u32)used << 16);
		}
	}
}

internal s32 NativeSTR_DecodeBlock(struct NativeSTRBitReader *stream, s32 quant, s16 *out)
{
	struct NativeSTRBitReader br = *stream;
	s16 coefficients[64] __attribute__((aligned(4)));
	s32 k = 0;
	s32 value;
	s32 sum;
	u32 rowMask = 1;
	u16 code;

	value = NativeSTR_Sign10(NativeSTR_ReadBits(&br, 10)) * s_mdecQuantTable[0];
	memset(coefficients, 0, sizeof(coefficients));
	coefficients[0] = (s16)value;
	sum = (value < 0) ? -value : value;

	for (;;)
	{
		const u32 entry = s_acShort[NativeSTR_PeekBits(&br, 9)];
		s32 target;

		if (entry != 0)
		{
			code = (u16)entry;
			NativeSTR_SkipBits(&br, (s32)(entry >> 16));
		}
		else if (NativeSTR_ReadAcCode(&br, &code) == 0)
		{
			return 0;
		}

		if (code == NATIVE_STR_END_OF_BLOCK)
		{
			break;
		}

		k += ((code >> 10) & 0x3f) + 1;
		if (k > 63)
		{
			break;
		}

		target = s_mdecZagzig[k];
		value = (NativeSTR_Sign10(code) * s_mdecQuantTable[target] * quant + 4) / 8;
		sum += (value < 0) ? -value : value;
		rowMask |= 1u << (target >> 3);
		if ((value < -32768) || (value > 32767))
		{
			value = (value < 0) ? -32768 : 32767; /* no real stream has one */
		}
		coefficients[(target & ~7) | s_idctOrder[target & 7]] = (s16)value;
	}
	*stream = br;

	if (k == 0) /* DC only (flat blocks, common) */
	{
		const s16 flat = (s16)NativeSTR_IDCTRound((s64)NATIVE_STR_C4 * ((s64)NATIVE_STR_C4 * coefficients[0]));
		s32 i;

		for (i = 0; i < 64; i++)
		{
			out[i] = flat;
		}
	}
	else if (sum < NATIVE_STR_FAST_SUM)
	{
		NativeSTR_IDCTFast(coefficients, rowMask, out);
	}
	else
	{
		s32 wide[64], result[64];
		s32 i;

		for (i = 0; i < 64; i++)
		{
			wide[i] = coefficients[(i & ~7) | s_idctOrder[i & 7]];
		}
		NativeSTR_IDCT(wide, result);
		for (i = 0; i < 64; i++)
		{
			out[i] = (s16)((result[i] < -32768) ? -32768 : ((result[i] > 32767) ? 32767 : result[i]));
		}
	}
	return 1;
}

/* The top 5 bits of value clamped to 0..255; one instruction on the ARM11. */
static inline __attribute__((always_inline)) u32 NativeSTR_Sat8Top5(s32 value)
{
#if defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 6)
	u32 r;

	__asm__("usat %0, #5, %1, asr #3" : "=r"(r) : "r"(value));
	return r;
#else
	return (u32)NativeSTR_Sat8(value) >> 3;
#endif
}

internal s32 NativeSTR_DecodeMacroblock(struct NativeSTRBitReader *br, s32 quant, s32 baseX, s32 baseY)
{
	s16 blocks[6][64] __attribute__((aligned(4)));
	u16 edge[16 * 16];
	const s32 width = s_str.width;
	const s32 inside = ((baseX + 16) <= width) && ((baseY + 16) <= s_str.height);
	u16 *const pixels = inside ? &s_str.rgb555[(baseY * width) + baseX] : edge;
	const s32 stride = inside ? width : 16;
	s32 i;
	s32 x;
	s32 y;

	for (i = 0; i < 6; i++)
	{
		if (NativeSTR_DecodeBlock(br, quant, blocks[i]) == 0)
		{
			return 0;
		}
	}

	/* The original per-pixel YCbCr -> RGB555 arithmetic (r = y + (91881 cr + 32768) >> 16 + 128, etc.), with the chroma terms (shared by
	 * each 2x2 group) computed once per group. */
	for (y = 0; y < 16; y += 2)
	{
		for (x = 0; x < 16; x += 2)
		{
			const s32 cr = blocks[0][(y >> 1) * 8 + (x >> 1)];
			const s32 cb = blocks[1][(y >> 1) * 8 + (x >> 1)];
			const s32 rAdd = ((91881 * cr + 32768) >> 16) + 128;
			const s32 gSub = ((22554 * cb + 46802 * cr + 32768) >> 16) - 128;
			const s32 bAdd = ((116130 * cb + 32768) >> 16) + 128;
			const s16 *luma = &blocks[2 + ((y >> 3) * 2) + (x >> 3)][((y & 7) * 8) + (x & 7)];
			u16 *dst = &pixels[(y * stride) + x];
			s32 row;

			for (row = 0; row < 2; row++)
			{
				const s32 a = luma[0];
				const s32 b = luma[1];

				dst[0] = (u16)(NativeSTR_Sat8Top5(a + rAdd) | (NativeSTR_Sat8Top5(a - gSub) << 5) | (NativeSTR_Sat8Top5(a + bAdd) << 10));
				dst[1] = (u16)(NativeSTR_Sat8Top5(b + rAdd) | (NativeSTR_Sat8Top5(b - gSub) << 5) | (NativeSTR_Sat8Top5(b + bAdd) << 10));
				luma += 8;
				dst += stride;
			}
		}
	}

	if (!inside)
	{
		for (y = 0; (y < 16) && ((baseY + y) < s_str.height); y++)
		{
			for (x = 0; (x < 16) && ((baseX + x) < width); x++)
			{
				s_str.rgb555[((baseY + y) * width) + baseX + x] = edge[(y * 16) + x];
			}
		}
	}

	return 1;
}

internal s32 NativeSTR_DecodeFrame(void)
{
	u16 mdecSize;
	u16 bsId;
	u16 quant;
	u16 version;
	struct NativeSTRBitReader br;
	s32 codedWidth;
	s32 codedHeight;
	s32 baseX;
	s32 baseY;

	mdecSize = NativeSTR_ReadLE16(&s_str.frameData[0]);
	bsId = NativeSTR_ReadLE16(&s_str.frameData[2]);
	quant = NativeSTR_ReadLE16(&s_str.frameData[4]);
	version = NativeSTR_ReadLE16(&s_str.frameData[6]);

	(void)mdecSize;

	if ((bsId != NATIVE_STR_BS_ID) || (quant > 0x3f) || ((version != 1) && (version != 2)))
	{
		return 0;
	}

	NativeSTR_InitAcShort();
	NativeSTR_InitBits(&br, s_str.frameData, s_str.frameSize, 8);

	codedWidth = (s_str.width + 15) & ~15;
	codedHeight = (s_str.height + 15) & ~15;

	for (baseX = 0; baseX < codedWidth; baseX += 16)
	{
		for (baseY = 0; baseY < codedHeight; baseY += 16)
		{
			if (NativeSTR_DecodeMacroblock(&br, quant, baseX, baseY) == 0)
			{
				return 0;
			}
		}
	}

	return 1;
}

internal s32 NativeSTR_ParseSectorHeader(const u8 *sector, s32 headerOffset, struct NativeSTRSectorHeader *header)
{
	const u8 *src = &sector[headerOffset];

	header->id = NativeSTR_ReadLE32(&src[0]);
	header->chunkIndex = NativeSTR_ReadLE16(&src[4]);
	header->chunkCount = NativeSTR_ReadLE16(&src[6]);
	header->frameIndex = NativeSTR_ReadLE32(&src[8]);
	header->frameSize = NativeSTR_ReadLE32(&src[12]);
	header->width = NativeSTR_ReadLE16(&src[16]);
	header->height = NativeSTR_ReadLE16(&src[18]);

	return (header->id == NATIVE_STR_ID) && (header->chunkCount > 0) && (header->chunkCount <= NATIVE_STR_MAX_FRAME_SECTORS) &&
	       (header->frameSize <= NATIVE_STR_MAX_FRAME_BYTES) && (header->width > 0) && (header->width <= NATIVE_STR_MAX_WIDTH) && (header->height > 0) &&
	       (header->height <= NATIVE_STR_MAX_HEIGHT);
}

internal void NativeSTR_CopySectorPayload(const u8 *sector, s32 headerOffset, const struct NativeSTRSectorHeader *header, s32 payloadSize, s32 *copied)
{
	s32 remaining = (s32)header->frameSize - *copied;
	s32 copyBytes = (remaining < payloadSize) ? remaining : payloadSize;

	if (copyBytes <= 0)
	{
		return;
	}

	memcpy(&s_str.frameData[*copied], &sector[headerOffset + NATIVE_STR_SECTOR_HEADER], (size_t)copyBytes);
	*copied += copyBytes;
}

/*
 * All disc-source STR reads come through here: one sector out of the
 * read-ahead buffer, refilled a chunk at a time. Only the read granularity
 * changes -- consumption stays strictly sequential and byte-identical, so FMV
 * behavior cannot move. A loop rewind that lands inside the buffered window
 * (track previews rewind to fileBaseSector) is served from the buffer; the
 * image is read-only for the process lifetime, so the cached bytes cannot be
 * stale.
 */
internal s32 NativeSTR_ReadDiscSectorBuffered(u8 *sector, s32 rawRecord)
{
	u32 stride = rawRecord ? NATIVE_STR_CD_SECTOR_SIZE : NATIVE_STR_EXTRACTED_SECTOR_SIZE;

	if ((s_str.readAheadCount == 0) || (s_str.currentSector < s_str.readAheadStart) || (s_str.currentSector - s_str.readAheadStart >= s_str.readAheadCount))
	{
		/* Same-TU calls into native_disc_image.c's internal sector-count
		 * helpers (it precedes this file in the unity include order), so the
		 * EOF clamp cannot drift from the bounds check inside the Scratch
		 * readers -- an unclamped final refill would fail that check and turn
		 * a normal end-of-stream into a read error. */
		u32 fileSectors = rawRecord ? NativeDiscImage_RawSectorCount(s_str.discFile.size) : NativeDiscImage_DataSectorCount(s_str.discFile.size);
		u32 run;
		s32 ok;

		if (s_str.currentSector >= fileSectors)
		{
			return 0;
		}

		run = fileSectors - s_str.currentSector;
		if (run > NATIVE_STR_READAHEAD_SECTORS)
		{
			run = NATIVE_STR_READAHEAD_SECTORS;
		}

#if CTR_NATIVE_DISC_IO_PROFILE
		s_nativeDiscIoSiteStr++;
#endif
		if (rawRecord)
		{
			ok = NativeDiscImage_ReadRawSectorsScratch(&s_str.discFile, s_str.currentSector, run, s_str.readAhead, &s_str.discScratch);
		}
		else
		{
			ok = NativeDiscImage_ReadDataSectorsScratch(&s_str.discFile, s_str.currentSector, run, s_str.readAhead, &s_str.discScratch);
		}

		if (!ok)
		{
			return 0;
		}

		s_str.readAheadStart = s_str.currentSector;
		s_str.readAheadCount = run;
	}

	memcpy(sector, &s_str.readAhead[(size_t)(s_str.currentSector - s_str.readAheadStart) * stride], stride);
	s_str.currentSector++;
	return 1;
}

internal s32 NativeSTR_ReadExtractedSector(u8 *sector)
{
	if (s_str.source == NATIVE_STR_SOURCE_HOST_FILE)
	{
		return fread(sector, 1, NATIVE_STR_EXTRACTED_SECTOR_SIZE, s_str.file) == NATIVE_STR_EXTRACTED_SECTOR_SIZE;
	}

	if (s_str.source == NATIVE_STR_SOURCE_DISC)
	{
		return NativeSTR_ReadDiscSectorBuffered(sector, 0);
	}

	return 0;
}

internal s32 NativeSTR_ReadCdRecord(u8 *sector)
{
	if (s_str.source == NATIVE_STR_SOURCE_HOST_FILE)
	{
		return fread(sector, 1, NATIVE_STR_CD_SECTOR_SIZE, s_str.file) == NATIVE_STR_CD_SECTOR_SIZE;
	}

	if (s_str.source == NATIVE_STR_SOURCE_DISC)
	{
		return NativeSTR_ReadDiscSectorBuffered(sector, 1);
	}

	return 0;
}

internal s32 NativeSTR_ReadNextFrameFromFile(void)
{
	u8 sector[NATIVE_STR_EXTRACTED_SECTOR_SIZE];
	struct NativeSTRSectorHeader firstHeader;
	s32 copied = 0;
	s32 chunk;

	if (!NativeSTR_ReadExtractedSector(sector))
	{
		return 0;
	}

	if ((NativeSTR_ParseSectorHeader(sector, 0, &firstHeader) == 0) || (firstHeader.chunkIndex != 0))
	{
		return 0;
	}

	s_str.width = firstHeader.width;
	s_str.height = firstHeader.height;
	s_str.frameSize = (s32)firstHeader.frameSize;

	for (chunk = 0; chunk < firstHeader.chunkCount; chunk++)
	{
		struct NativeSTRSectorHeader header;
		if (chunk != 0)
		{
			if (!NativeSTR_ReadExtractedSector(sector))
			{
				return 0;
			}
		}

		if ((NativeSTR_ParseSectorHeader(sector, 0, &header) == 0) || (header.chunkIndex != chunk) || (header.frameIndex != firstHeader.frameIndex) ||
		    (header.frameSize != firstHeader.frameSize))
		{
			return 0;
		}

		NativeSTR_CopySectorPayload(sector, 0, &header, NATIVE_STR_EXTRACTED_SECTOR_PAYLOAD, &copied);
	}

	return copied == (s32)firstHeader.frameSize;
}

internal s32 NativeSTR_ReadNextCdRecord(u8 *sector, struct NativeSTRSectorHeader *header)
{
	while (NativeSTR_ReadCdRecord(sector))
	{
		// NOTE(aalhendi): TEST.STR is the raw CD/XA scrapbook stream. Each
		// 0x920-byte record has an XA subheader before the STR chunk header,
		// unlike extracted track-preview STR files. The video chunk still only
		// carries the logical 0x800-byte STR sector, so payload copies stay at
		// 0x7e0 after that header.
		if (NativeSTR_ParseSectorHeader(sector, NATIVE_STR_CD_SUBHEADER_SIZE, header) != 0)
		{
			return 1;
		}
	}

	return 0;
}

internal s32 NativeSTR_ReadNextFrameFromCdStream(void)
{
	u8 sector[NATIVE_STR_MAX_RECORD_SIZE];
	struct NativeSTRSectorHeader firstHeader;
	s32 copied = 0;
	s32 expectedChunk;

	do
	{
		if (NativeSTR_ReadNextCdRecord(sector, &firstHeader) == 0)
		{
			return 0;
		}
	} while (firstHeader.chunkIndex != 0);

	s_str.width = firstHeader.width;
	s_str.height = firstHeader.height;
	s_str.frameSize = (s32)firstHeader.frameSize;
	NativeSTR_CopySectorPayload(sector, NATIVE_STR_CD_SUBHEADER_SIZE, &firstHeader, NATIVE_STR_CD_SECTOR_PAYLOAD, &copied);

	for (expectedChunk = 1; expectedChunk < firstHeader.chunkCount; expectedChunk++)
	{
		struct NativeSTRSectorHeader header;

		for (;;)
		{
			if (NativeSTR_ReadNextCdRecord(sector, &header) == 0)
			{
				return 0;
			}

			if ((header.frameIndex == firstHeader.frameIndex) && (header.frameSize == firstHeader.frameSize) && (header.chunkIndex == expectedChunk))
			{
				NativeSTR_CopySectorPayload(sector, NATIVE_STR_CD_SUBHEADER_SIZE, &header, NATIVE_STR_CD_SECTOR_PAYLOAD, &copied);
				break;
			}

			if ((header.chunkIndex == 0) && (header.frameIndex != firstHeader.frameIndex))
			{
				return 0;
			}
		}
	}

	return copied == (s32)firstHeader.frameSize;
}

internal s32 NativeSTR_RewindFrameSource(void)
{
	if (s_str.source == NATIVE_STR_SOURCE_DISC)
	{
		s_str.currentSector = s_str.fileBaseSector;
		s_str.frameIndex = 0;
		return 1;
	}

	if ((s_str.file == NULL) || (fseek(s_str.file, (long)s_str.fileBaseOffset, SEEK_SET) != 0))
	{
		return 0;
	}

	s_str.frameIndex = 0;
	return 1;
}

internal s32 NativeSTR_ReadNextFrame(void)
{
	s32 tries;
	s32 maxTries = (s_str.loop != 0) ? 2 : 1;

	for (tries = 0; tries < maxTries; tries++)
	{
		if ((s_str.frameLimit > 0) && (s_str.frameIndex >= s_str.frameLimit))
		{
			if (s_str.loop == 0)
			{
				return 0;
			}

			if (NativeSTR_RewindFrameSource() == 0)
			{
				return 0;
			}
		}

		if (((s_str.format == NATIVE_STR_FORMAT_CD_STREAM) ? NativeSTR_ReadNextFrameFromCdStream() : NativeSTR_ReadNextFrameFromFile()) != 0)
		{
			s_str.frameIndex++;
			return 1;
		}

		if (s_str.loop == 0)
		{
			return 0;
		}

		if (NativeSTR_RewindFrameSource() == 0)
		{
			return 0;
		}
	}

	return 0;
}

s32 NativeSTR_StartTrackPreviewFromBigfileSector(s32 bigfileSector, s32 frameCount)
{
	struct NativeDiscImageFile discFile;

	if (bigfileSector < 0)
	{
		return 0;
	}

	if ((s_str.active != 0) && (s_str.bigfileSector == bigfileSector))
	{
		return 1;
	}

	NativeSTR_Stop();

	s_str.file = NativeAssets_OpenHostBigfile("rb");
	if (s_str.file != NULL)
	{
		s_str.source = NATIVE_STR_SOURCE_HOST_FILE;
		s_str.fileBaseOffset = (u32)bigfileSector * NATIVE_STR_EXTRACTED_SECTOR_SIZE;
	}
	else if (NativeDiscImage_FindFile("BIGFILE.BIG", &discFile))
	{
		s_str.source = NATIVE_STR_SOURCE_DISC;
		s_str.discFile = discFile;
		s_str.fileBaseSector = (u32)bigfileSector;
		s_str.discScratch.owner = NATIVE_DISC_IMAGE_OWNER_MAIN;
	}
	else
	{
		return 0;
	}

	if (NativeSTR_RewindFrameSource() == 0)
	{
		NativeSTR_Stop();
		return 0;
	}

	s_str.active = 1;
	s_str.format = NATIVE_STR_FORMAT_EXTRACTED;
	s_str.loop = 1;
	s_str.bigfileSector = bigfileSector;
	s_str.frameIndex = 0;
	s_str.frameLimit = frameCount;
	return 1;
}

s32 NativeSTR_StartScrapbook(void)
{
	struct NativeDiscImageFile discFile;

	if ((s_str.active != 0) && (s_str.format == NATIVE_STR_FORMAT_CD_STREAM))
	{
		return 1;
	}

	NativeSTR_Stop();

	s_str.file = NativeAssets_OpenHost(NATIVE_STR_SCRAPBOOK_PATH, "rb");
	if (s_str.file != NULL)
	{
		s_str.source = NATIVE_STR_SOURCE_HOST_FILE;
	}
	else if (NativeDiscImage_FindFile(NATIVE_STR_SCRAPBOOK_PATH, &discFile))
	{
		s_str.source = NATIVE_STR_SOURCE_DISC;
		s_str.discFile = discFile;
		s_str.discScratch.owner = NATIVE_DISC_IMAGE_OWNER_MAIN;
	}
	else
	{
		return 0;
	}

	s_str.active = 1;
	s_str.format = NATIVE_STR_FORMAT_CD_STREAM;
	s_str.loop = 0;
	s_str.bigfileSector = -1;
	s_str.frameIndex = 0;
	s_str.frameLimit = NATIVE_STR_SCRAPBOOK_FRAME_COUNT;
	s_str.fileBaseOffset = 0;
	s_str.fileBaseSector = 0;
	s_str.currentSector = 0;
	return 1;
}

void NativeSTR_Stop(void)
{
	if (s_str.file != NULL)
	{
		fclose(s_str.file);
		s_str.file = NULL;
	}

	NATIVE_STR_SET_VIDEO_RECT(0, 0, 0, 0);
	s_str.active = 0;
	s_str.format = NATIVE_STR_FORMAT_EXTRACTED;
	s_str.source = NATIVE_STR_SOURCE_NONE;
	s_str.loop = 0;
	s_str.bigfileSector = -1;
	s_str.fileBaseOffset = 0;
	s_str.fileBaseSector = 0;
	s_str.currentSector = 0;
	s_str.readAheadStart = 0;
	s_str.readAheadCount = 0;
	s_str.frameIndex = 0;
	s_str.frameLimit = 0;
	s_str.width = 0;
	s_str.height = 0;
	s_str.frameSize = 0;
}

s32 NativeSTR_UploadNextFrame(s32 dstX, s32 dstY)
{
	RECT16 rect;

	if ((s_str.active == 0) || (s_str.source == NATIVE_STR_SOURCE_NONE))
	{
		return 0;
	}

	NativePerf_BeginScope(NATIVE_PERF_BUCKET_STR_READ);
	s32 readOk = NativeSTR_ReadNextFrame();
	NativePerf_EndScope(NATIVE_PERF_BUCKET_STR_READ);
	if (readOk == 0)
	{
		return 0;
	}
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_STR_DECODE);
	s32 decOk = NativeSTR_DecodeFrame();
	NativePerf_EndScope(NATIVE_PERF_BUCKET_STR_DECODE);
	if (decOk == 0)
	{
		return 0;
	}

	rect.x = dstX;
	rect.y = dstY;
	rect.w = s_str.width;
	rect.h = s_str.height;
	NativePerf_BeginScope(NATIVE_PERF_BUCKET_STR_UPLOAD);
	NATIVE_STR_SET_VIDEO_RECT(rect.x, rect.y, rect.w, rect.h);
	LoadImage(&rect, s_str.rgb555);
	// NOTE(aalhendi): Track-preview STR draws these uploaded pixels as same-pass
	// textured primitives. Retail LoadImage is GPU-visible immediately; refresh
	// the host VRAM texture at that boundary.
	NativeRenderer_UpdateVRAM();
	NativePerf_EndScope(NATIVE_PERF_BUCKET_STR_UPLOAD);
	return 1;
}
