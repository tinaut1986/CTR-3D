/*
 * Direct-emit fast path (retained-geometry campaign, transitional form). For an OT node whose payload is
 * nothing but opaque poly prims, emits packet -> merge bin directly, skipping
 * the GrVertex/split path. Byte-parity with the normal path is the design
 * invariant (see DirectEmit_WalkNode). A node with any draw-env prim,
 * non-poly prim or malformed tiling stays on the normal path, and so do the
 * marked screen-copy tiles. Semi-transparent polys of the 3D view have their
 * own walker (FxDirect_*, below). PC: count-only,
 * TryNode always returns 0.
 *
 * This file is part of the main.c unity TU and is included AFTER
 * native_gpu.c and platform/n3ds/native_renderer_3ds.c so it can see their
 * file-scope state (s_gpu, activeDrawEnv, merge bins, the decode-cache
 * resolve).
 */

#ifndef CTR_NATIVE_DIRECT_EMIT
#define CTR_NATIVE_DIRECT_EMIT 0
#endif

#if defined(CTR_NATIVE) && CTR_NATIVE_DIRECT_EMIT

/*
 * Runtime A/B toggle: dumpreq 'directemit'. Read live per node rather than
 * latched at BeginScene: unlike 'drawmerge' (whose flip changes barrier
 * semantics), both legs here produce byte-identical bins, so a mid-frame
 * flip just splits one frame's content between two equivalent paths.
 *
 * PC defaults 0: with the gate promoted to a default-ON build option,
 * a PC default of 1 would put the count-only
 * scan and a [DEMIT] line in every PC user's run for no benefit -- the win
 * is 3DS-only. Flip to 1 in source when a PC replay needs the eligibility
 * counts (edit-and-build diagnostic, same convention as
 * g_dbg_disableSubPage).
 */
#ifdef __3DS__
int g_dbg_directEmit = 1;
#else
int g_dbg_directEmit = 0;
#endif

#ifdef __3DS__
/* Effects of the 3D view (smoke, sparks, shadows, tyres, skid marks, the heat
 * warp) straight to their vertex lists. dumpreq `fxdirect`. */
int g_dbg_fxDirect = 1;
global_variable u32 s_fxDirectNodes;
#endif

/* Node-skip reasons, one per node (first disqualifier wins). */
enum
{
	DEMIT_OK = 0,
	DEMIT_SKIP_ENV,
	DEMIT_SKIP_NONPOLY,
	DEMIT_SKIP_BLEND,
	DEMIT_SKIP_FMT16,
	DEMIT_SKIP_MALFORMED,
	DEMIT_SKIP_COUNT
};

typedef struct
{
	/* per-frame, reset by DirectEmit_FoldFrame */
	u32 frameNodes;
	u32 frameElig;
	u32 framePrims;
	u32 frameTris;
	u32 frameNullPrims;
	u32 frameEmitTris;
	u32 frameSkip[DEMIT_SKIP_COUNT];

	/* window accumulators, printed every 64 content frames */
	u32 winFrames;
	u32 winNodes;
	u32 winElig;
	u32 winPrims;
	u32 winTris;
	u32 winNullPrims;
	u32 winEmitTris;
	u32 winSkip[DEMIT_SKIP_COUNT];
} DirectEmitStats;

global_variable DirectEmitStats s_demit;

#define DEMIT_WINDOW_FRAMES 64

/* DirectEmit_WalkNode's `emit` argument. */
enum
{
	DEMIT_PASS_DRY = 0,           /* validate + count, no side effects */
	DEMIT_PASS_EMIT = 1,          /* emit only: the dry pass already ran */
	DEMIT_PASS_COUNT_AND_EMIT = 2 /* single-prim node: validate, count, emit */
};

/*
 * One walker, two passes: emit=0 validates the whole node and counts content
 * (pure -- no state touched), emit=1 re-walks and emits. A node holding ONE
 * prim takes a single pass instead (DEMIT_PASS_COUNT_AND_EMIT): every
 * disqualifier is tested before that prim's first side effect, so there is
 * nothing for a dry pass to protect -- see NativeDirectEmit_TryNode. Sharing the walk
 * keeps the layout tables single-copy; the dry pass guarantees the emit pass
 * cannot encounter a disqualifier after side effects have started.
 * Word layouts mirror ProcessFlatPoly/ProcessGouraudPoly exactly; a node
 * whose prim lengths do not tile tagLength is rejected, same guard as the
 * [OTPROF] shape walker.
 */
/*
 * knownCode: -1 for the generic walker; otherwise the caller guarantees the
 * node is exactly one prim with this command byte, and the constant lets the
 * compiler fold the shape decode and every branch that depends on it into a
 * walker specialised for that one prim type (DirectEmit_WalkNodeG4). Same
 * source, so the same bytes by construction.
 */
#ifdef __3DS__
/* What the last emitted prim's depth resolve returned (set in the emit below,
 * read by NativeDirectEmit_G4Run to seed the flag run's cached depth). */
global_variable int s_g4LastResolved;
global_variable u16 s_g4LastStamp;
global_variable u16 s_g4LastPerV[4];
#endif

force_inline int DirectEmit_WalkNodeImpl(const u32 *words, u32 len, int emit, int knownCode)
{
	u32 w = 0;

#ifdef __3DS__
	float ofsX = 0.0f, ofsY = 0.0f;
	bool feedback = false; /* the last prim samples the page being drawn */

	if (emit)
	{
		/* Once per node: env prims are excluded, so the offset cannot
		 * change mid-node. Float on purpose -- MakeVertexTriangle/Quad add
		 * this exact float to the s16 packet coordinate, and byte-parity
		 * beats saving two VFP converts per vertex. */
		DrawEnvOffset(&ofsX, &ofsY);
	}
#else
	(void)emit;
#endif

	while (w < len)
	{
		const u32 cmd = words[w];
		const u32 code = (knownCode >= 0) ? (u32)knownCode : (cmd >> 24);

		if ((code < 0x20u) || (code > 0x3Fu))
		{
			return ((code >= 0xE0u) && (code <= 0xE7u)) ? DEMIT_SKIP_ENV : DEMIT_SKIP_NONPOLY;
		}
		if (code & 0x02u)
		{
			return DEMIT_SKIP_BLEND;
		}

		{
			const int gouraud = (code & 0x10u) != 0;
			const int quadPrim = (code & 0x08u) != 0;
			const int textured = (code & 0x04u) != 0;
			const int numVerts = quadPrim ? 4 : 3;
			const u32 primLen = 1u + (u32)numVerts * (textured ? 2u : 1u) + (gouraud ? (u32)(numVerts - 1) : 0u);
			u32 xy[4], uvw[4], rgb[4];
			u32 c = w + 1;
			int v;

			if (w + primLen > len)
			{
				return DEMIT_SKIP_MALFORMED;
			}

			uvw[0] = uvw[1] = uvw[2] = uvw[3] = 0;
			rgb[0] = cmd & 0x00FFFFFFu;
			for (v = 0; v < numVerts; v++)
			{
				if (v > 0)
				{
					rgb[v] = gouraud ? (words[c++] & 0x00FFFFFFu) : rgb[0];
				}
				xy[v] = words[c++];
				if (textured)
				{
					uvw[v] = words[c++];
				}
			}

			/* tpage rides the second vertex's UV word, clut the first --
			 * the POLY_FT/GT struct layout. */
			if (textured && (GetTPageFormat((int)(s16)(uvw[1] >> 16)) == TF_16_BIT))
			{
#ifdef __3DS__
				/* The heat warp (game/Torch.c): the picture it samples is the
				 * renderer's capture of the last frame, so the only thing the
				 * packet path adds is the barrier, made below. The marked tiles
				 * (clock blur, pause picture) are not plain polys. */
				const u32 pads = quadPrim ? ((uvw[2] >> 16) | (uvw[3] & 0xFFFF0000u)) : 0;

				if (!g_dbg_fxDirect || (quadPrim && !gouraud && ((pads == ((u32)NATIVE_FBBLUR_MARK1 | ((u32)NATIVE_FBBLUR_MARK2 << 16))) ||
				                                                 (pads == ((u32)NATIVE_PAUSEBG_MARK1 | ((u32)NATIVE_PAUSEBG_MARK2 << 16))))))
#endif
				return DEMIT_SKIP_FMT16;
			}

			/* Counting runs on the dry pass (0) and on the single-pass form
			 * (DEMIT_PASS_COUNT_AND_EMIT), never on a second, emit-only pass. */
			if (emit != DEMIT_PASS_EMIT)
			{
				s_demit.framePrims++;
				if (!gouraud && textured && !quadPrim && (xy[0] == 0xFFFFFFFFu) && (xy[1] == 0xFFFFFFFFu) && (xy[2] == 0xFFFFFFFFu))
				{
					s_demit.frameNullPrims++;
				}
				else
				{
					s_demit.frameTris += quadPrim ? 2u : 1u;
				}
			}
#ifdef __3DS__
			if (emit)
			{
				const s16 rawTPage = (s16)(uvw[1] >> 16);
				const int isNullFT3 =
				    (!gouraud && textured && !quadPrim && (xy[0] == 0xFFFFFFFFu) && (xy[1] == 0xFFFFFFFFu) && (xy[2] == 0xFFFFFFFFu));
				u16 ordinal;
				s16 z;
				s16 zPerVert[4];
				/* Parallax channel twin:
				 * same indices, same validity flag -- the resolver fills both
				 * or neither. */
				s16 wPerVert[4];
				int zPerVertValid;

				/* Side effect order matches ProcessFlat/GouraudPoly: the
				 * tpage write happens before anything else, null or not. */
				if (textured)
				{
					activeDrawEnv.tpage = rawTPage;
				}
				if (!isNullFT3)
				{
					feedback = textured && NativeGpu_TPageOverlapsActiveDrawPage((int)rawTPage);
					if (feedback)
					{
						NativeGpu_PrepareFramebufferFeedback((int)rawTPage);
					}
				}

				/* One stamp per prim, unconditionally -- the normal path's
				 * StampEmitOrdinal advances even for the null-FT3 DR_TPAGE
				 * hack (it stamps zero vertices, then increments). Same
				 * shared stamp source as the parse path, so the ordinal
				 * widening scheme (dumpreq 'otz') covers direct emit too. */
				ordinal = NativeGpu_NextDepthStamp();
				s_gpu.emitOrdinal++;
				/* Depth-compose fix (native_gpu.c's NativeGpu_RecordContentAdvance
				 * comment): this fast path advances the emit ordinal exactly
				 * like the normal parse path's two NativeGpu_StampEmitOrdinal
				 * call sites, so it must feed minContentBucket the same way --
				 * otherwise every direct-emitted node (most of a heavy track's
				 * opaque content) would be invisible to the depth-compose
				 * floor, and the fix would only work when direct emit happens
				 * to be off. */
				NativeGpu_RecordContentAdvance();
				z = (s16)((int)ordinal - 32768);
				/* Per-vertex depth. Stays invalid -- and every vertex
				 * keeps the flat z above -- unless the resolver below fills it,
				 * so the feature-off and fallback paths are byte-unchanged. */
				zPerVertValid = 0;
				s_g4LastResolved = 0;

#if defined(CTR_NATIVE) && CTR_NATIVE_GTE_CAPTURE
				/* Depth model. This path
				 * writes its own z and handles most of a heavy track's opaque
				 * content, so it MUST resolve depth exactly as the parse path
				 * does -- if only one of the two moves onto the true-depth
				 * axis, the halves of the same frame end up on different
				 * scales. Returns 0 with the feature off, leaving the ordinal
				 * above untouched. */
				{
					u16 depthStamp;
					u16 depthPerVert[4];
					u16 depthPerVertPar[4];

#if defined(CTR_INTERNAL)
					const u64 profResolveStart = (s_parseProfSampleNode || s_parseProfG4Sample) ? PARSEPROF_TICK() : 0;
					const int resolved = PacketDepth_ResolvePacked(xy, numVerts, &depthStamp, depthPerVert, depthPerVertPar);

					if (s_parseProfG4Sample)
					{
						s_parseProf.g4ResolveTicks += PARSEPROF_TICK() - profResolveStart;
					}
					else if (s_parseProfSampleNode)
					{
						s_parseProf.demitResolveTicks += PARSEPROF_TICK() - profResolveStart;
					}
					if (resolved)
#else
					if (PacketDepth_ResolvePacked(xy, numVerts, &depthStamp, depthPerVert, depthPerVertPar))
#endif
					{
						int v;

						s_g4LastResolved = 1;
						s_g4LastStamp = depthStamp;
						s_g4LastPerV[0] = depthPerVert[0];
						s_g4LastPerV[1] = depthPerVert[1];
						s_g4LastPerV[2] = depthPerVert[2];
						s_g4LastPerV[3] = depthPerVert[3];
						z = (s16)((int)depthStamp - 32768);
						/* Per-vertex depth: keep each corner's own depth so
						 * the GPU interpolates across the polygon, instead of
						 * flattening the whole primitive onto its FARTHEST
						 * corner (retail's OT-bucket convention, which loses to
						 * the resident track's real interpolated depth wherever
						 * the two meet -- the road drawing over Crash). Indexed
						 * by SOURCE vertex below via idx[], so triangulation
						 * order cannot pair a vertex with a stranger's depth. */
						for (v = 0; v < numVerts && v < 4; v++)
						{
							zPerVert[v] = (s16)((int)depthPerVert[v] - 32768);
							wPerVert[v] = (s16)((int)depthPerVertPar[v] - 32768);
						}
						zPerVertValid = 1;
					}
				}
#endif

				if (!isNullFT3)
				{
					const int noShade = (!gouraud && (code & 0x01u));
					const s16 texPage = textured ? GetTPageBase((int)rawTPage) : 0;
					const s16 clut = textured ? (s16)(uvw[0] >> 16) : 0;
					const TexFormat fmt = textured ? GetTPageFormat((int)rawTPage) : TF_4_BIT;
					const int numTris = quadPrim ? 2 : 1;
					/* Each SOURCE vertex converted once: a quad's two
					 * triangles share vertices 1 and 2, which the per-triangle
					 * form converted twice (6 conversions for 4 vertices). Every
					 * field but u/v depends only on the source vertex and this
					 * prim's node flags, so the triangles copy these and only
					 * u/v are written per triangle (they depend on the
					 * triangle's own texture resolve). Same bytes as before. */
					N3DS_Vertex srcVert[4];
					int t;

					for (v = 0; v < numVerts; v++)
					{
						const u32 xyWord = xy[v];
						const u32 col = rgb[v];
						s16 dx = (s16)((float)(s16)(xyWord & 0xFFFFu) + ofsX);
						const s16 dz = zPerVertValid ? zPerVert[v] : z;
						N3DS_Vertex *sv = &srcVert[v];

						/* Widescreen UI relocation -- same rule as N3DS_ConvertTriangleVerts's:
						 * UI-band stamps (biased z >= 32704 = raw 0xFFC0) get the X ramp
						 * (NativeWide_UiShiftX). zPerVertValid doubles as the packet-depth-live
						 * gate: an ordinal z cannot reach the band. No-op with wide off, so
						 * PC/[DEMIT] goldens are untouched. */
						if (zPerVertValid && (dz >= 32704))
						{
							extern int NativeWide_UiShiftX(int x);

							dx = (s16)NativeWide_UiShiftX((int)dx);
						}
						/* s46: the horizon gradient is screen-space geometry hardcoded
						 * to the retail 512-wide rect; stretch it to the wide ortho
						 * window (identity with wide off). Glow slice only -- see
						 * NativeWide_GlowStretchX for why the dome must not take this.
						 * Mutually exclusive with the UI ramp above by depth: glow is
						 * far-pinned. */
						if (s_glowNodeActive)
						{
							extern int NativeWide_GlowStretchX(int x);

							dx = (s16)NativeWide_GlowStretchX((int)dx);
						}
						/* Menu backdrop: same ramp as the window border these
						 * strips sit inside, which is UI and already takes it --
						 * see MakeVertexQuad's copy. Mutually exclusive with the
						 * UI branch above by depth (the backdrop is midband). */
						if (s_menubdNodeActive)
						{
							extern int NativeWide_UiShiftX(int x);

							dx = (s16)NativeWide_UiShiftX((int)dx);
						}
						sv->x = dx;
						sv->y = (s16)((float)(s16)(xyWord >> 16) + ofsY);
						sv->z = dz;
						/* Parallax channel: the resolver's second
						 * output where it exists, otherwise the same value
						 * as z -- an ordinal-stamped or unresolved prim has
						 * no separate stereo depth to carry. */
						sv->w = zPerVertValid ? wPerVert[v] : dz;
						/* Untextured: the white cell, per vertex constant.
						 * Textured: written per triangle below. */
						sv->u = (s16)(((N3DS_WHITE_CELL_X * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1) + 1);
						sv->v = (s16)(2047 - ((N3DS_WHITE_CELL_Y * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1));
						if (noShade)
						{
							sv->r = 128;
							sv->g = 128;
							sv->b = 128;
						}
						else
						{
							sv->r = (u8)(col & 0xFFu);
							sv->g = (u8)((col >> 8) & 0xFFu);
							sv->b = (u8)((col >> 16) & 0xFFu);
						}
						sv->_pad = 0;
					}

					/* Packet-index triangles (0,1,2) and (1,2,3): what
					 * MakeVertexQuad's x0,x1,x3,x2 argument order and
					 * TriangulateQuad's element swaps net out to. */
					for (t = 0; t < numTris; t++)
					{
						int bin, atlasIdx = 0, pbU = 0, pbV = 0, oU = 0, oV = 0;
						N3DS_Vertex *dst;
						int k;

						if (textured)
						{
							/* Resolve runs per frame per triangle exactly as
							 * the normal path's DrawTriangles loop does --
							 * decode-on-miss, LRU touch, fb-mirror refresh,
							 * sub-page/full-page routing all preserved. Only
							 * .u/.v of these are read (see
							 * N3DS_ResolveTriangleTexture). */
							GrVertex tv[3];

							for (k = 0; k < 3; k++)
							{
								tv[k].u = (u8)(uvw[t + k] & 0xFFu);
								tv[k].v = (u8)((uvw[t + k] >> 8) & 0xFFu);
							}
							N3DS_ResolveTriangleTexture(&tv[0], &tv[1], &tv[2], texPage, clut, fmt, N3DS_TEXVIEW_OPAQUE, &atlasIdx, &pbU, &pbV, &oU,
							                            &oV);
							bin = atlasIdx;
						}
						else
						{
							bin = N3DS_MERGE_UNTEX_BIN;
						}

						/* Sky-first: the skybox (tagged by s_skyNodeActive during the walk,
						 * native_gpu.c) accumulates into its own buffer so N3DS_DrawSkyPass can
						 * draw it before the track pass -- otherwise, binned as ordinary opaque,
						 * it flushes after the track and paints over the depth-less waterfall. */
						if (g_dbg_skyFirst && s_skyNodeActive)
						{
							if ((s_skyVertUsed + 3) > N3DS_SKY_VERT_CAP)
							{
								continue;
							}
							dst = &s_skyVerts[s_skyVertUsed];
						}
						else
						{
							if ((s_mergeBinUsed[bin] + 3) > N3DS_MERGE_BIN_CAP_VERTS)
							{
								N3DS_MergeSpillBin(bin);
							}
							dst = &s_mergeBinVerts[bin][s_mergeBinUsed[bin]];
						}

						/* Triangle t is source vertices t, t+1, t+2. */
						dst[0] = srcVert[t];
						dst[1] = srcVert[t + 1];
						dst[2] = srcVert[t + 2];
						if (textured)
						{
							for (k = 0; k < 3; k++)
							{
								const int srcU = (int)(uvw[t + k] & 0xFFu);
								const int srcV = (int)((uvw[t + k] >> 8) & 0xFFu);

								dst[k].u = (s16)(((pbU + (srcU - oU)) << 1) + 1);
								dst[k].v = (s16)(2047 - ((pbV + (srcV - oV)) << 1));
							}
						}
						/* Advance whichever buffer this tri went to. */
						if (g_dbg_skyFirst && s_skyNodeActive)
						{
							s_skyVertUsed += 3;
						}
						else
						{
							s_mergeBinUsed[bin] += 3;
						}
						s_demit.frameEmitTris++;
					}
				}
			}
#endif /* __3DS__ */

			w += primLen;
		}
	}

#ifdef __3DS__
	if (emit)
	{
		/* AddSplit clears this flag for every prim that is not feedback -- keep
		 * the feedback-run state machine seeing the same sequence. */
		if (!feedback)
		{
			s_gpu.framebufferFeedbackRunActive = false;
		}
	}
#endif

	return DEMIT_OK;
}

internal int DirectEmit_WalkNode(const u32 *words, u32 len, int emit)
{
	return DirectEmit_WalkNodeImpl(words, len, emit, -1);
}

/* Single-pass walker for a one-prim POLY_G4 node (code 0x38: gouraud quad,
 * untextured, opaque, shaded) -- the shape of every menu/loading flag quad
 * (RaceFlag_DrawSelf). */
#define DEMIT_CODE_POLY_G4 0x38u
#define DEMIT_LEN_POLY_G4  8u

internal int DirectEmit_WalkNodeG4(const u32 *words)
{
	return DirectEmit_WalkNodeImpl(words, DEMIT_LEN_POLY_G4, DEMIT_PASS_COUNT_AND_EMIT, (int)DEMIT_CODE_POLY_G4);
}

/*
 * Whether the fast path may emit the node the walk is on (per node: the UI
 * band latch and the hud-shine tag change during a walk). PC: never.
 */
internal int DirectEmit_NodeActive(void)
{
	int active;

#ifdef __3DS__
	active = s_mergeActive && (s_gpu.overrideTexture == 0) && !s_gpu.drawPrimMode && !g_dbg_texturelessMode && !g_dbg_forceSingleTexture &&
	         (g_dbg_atlasView == 0);
#ifdef CTR_INTERNAL
	/* An armed triangle dump observes the normal path's DrawTriangles loop;
	 * fall back for that frame so its record set stays complete. */
	active = active && (s_triDumpFile == NULL);
#endif
#if defined(CTR_NATIVE_VERTEX_DESNAP) && CTR_NATIVE_VERTEX_DESNAP
	/* Desnap carries sub-pixel fractions in GrVertex padding; the fast path
	 * has no GrVertex to carry them in. */
	active = 0;
#endif
#if defined(CTR_NATIVE) && CTR_NATIVE_GTE_CAPTURE
	/*
	 * Stand aside for 2D/UI nodes so UI has exactly one producer. The ordered UI
	 * list is only correct if appends arrive in OT-walk order, and the two
	 * producing paths do not interleave: direct emit writes vertices DURING the
	 * parse, while the packet path's prims replay later from splits (DrawOTag
	 * parses, then DrawAllSplits runs) -- so a list fed by both is ordered
	 * [all direct-emit UI][all packet UI], not walk order. Declining the node
	 * routes it through the packet path instead, which preserves walk order
	 * within itself. Unconditional (not gated on g_dbg_uiOrder): the same
	 * two-producer defect breaks UI either way. s_gteCaptureSuppress is the same
	 * predicate PacketDepth_ResolveXY uses for the UI band, so the two paths
	 * cannot disagree about what counts as UI. The sky is not caught here
	 * because the suppress flag latches only once the walk enters the UI
	 * pushbuffer address band, and the sky walks before it.
	 */
	/* The HUD shine span joins the predicate here exactly as it does in the
	 * resolver, so the two paths keep agreeing about what counts as UI. */
	if (GTECapture_LookupSuppressed() || (g_dbg_hudShine && s_hudshineNodeActive))
	{
		active = 0;
	}
#endif
#else
	/* PC: the renderer consumes splits, not bins -- measure, never emit. */
	active = 0;
#endif

	return active;
}

#ifdef __3DS__
/*
 * The bottom screen's race HUD and map, packet -> their own vertex lists.
 *
 * Those pieces (~300 one-prim nodes on a full bottom frame) used to go through
 * GrVertex, a split each when semi-transparent, and DrawTriangles twice
 * (PASS1, PASS2) before reaching N3DS_BtmHudAppend / N3DS_BtmMapAppend. Here a
 * poly node is appended to its list directly, with the vertices
 * N3DS_ConvertTriangleVerts would write. A semi-transparent textured one only
 * gets the passes that have something to show (native_tex_blocks.h); one of
 * them always stays, because the panel is laid out from the vertices' box.
 *
 * Order inside a list matters, and packets reach it later than this does
 * (DrawAllSplits): after the first prim of a list that has to go by packet, the
 * rest of that frame's do too (s_hudDirectOff). dumpreq `huddirect` toggles it.
 */
int g_dbg_hudDirect = 1;
#define HUDDIRECT_HUD 1
#define HUDDIRECT_MAP 2
global_variable int s_hudDirectOff;

/*
 * HUD nodes repeat: from one frame to the next only a few digits, the needle and the
 * map's dots change. A node that was emitted before with the same words and the same
 * state gets the triangles it got then, as long as the texture cells they read still
 * hold the same texels (HudMemo_CellsFresh: the checks N3DS_FindOrDecode* make).
 * dumpreq `hudmemo` toggles it; `hudmemo 2` does the work anyway and compares.
 */
int g_dbg_hudMemo = 1;
#define HUDMEMO_ENTRIES 224
#define HUDMEMO_BUCKETS 1024
#define HUDMEMO_WORDS 16
#define HUDMEMO_TRIS 6
#define HUDMEMO_CELLS 4

typedef struct
{
	s16 page, clut;
	s16 cell;
	s16 pageCell, clutCellA, clutCellB; /* VRAM cells whose writes make it stale */
	u8 sub, view, format, tileX, tileY;
} HudMemoCell;

/* Triangles in a row of one state. */
typedef struct
{
	s16 box[4];
	u8 blend, textured, atlas, tris;
} HudMemoRun;

typedef struct
{
	u32 words[HUDMEMO_WORDS];
	u32 lastFrame;
	u32 stateGen;
	u32 stamp;     /* evictions + VRAM writes when the cells were last checked */
	u16 bucket;
	s16 tpageOut;
	u8 len;        /* 0 = free */
	u8 group, topCopy, blendIn;
	u8 tpageSet;   /* it leaves a texture page of its own */
	u8 dtdSet, dtdOut; /* a draw-mode word was in it */
	u8 prims;      /* depth stamps it takes */
	u8 uiPrims;    /* of them, drawn ones */
	u8 numTris, numCells, numRuns;
	HudMemoRun runs[HUDMEMO_TRIS];
	HudMemoCell cells[HUDMEMO_CELLS];
	N3DS_Vertex tris[HUDMEMO_TRIS][3];
} HudMemoEntry;

global_variable HudMemoEntry s_hudMemo[HUDMEMO_ENTRIES];
global_variable u8 s_hudMemoIdx[HUDMEMO_BUCKETS]; /* entry + 1, 0 = none */
global_variable int s_hudMemoNext;
global_variable HudMemoEntry *s_hudMemoRec; /* being recorded */
global_variable int s_hudMemoRecOk;
global_variable struct
{
	float edge[3], ofsX, ofsY;
	int margin;
} s_hudMemoState;
global_variable u32 s_hudMemoStateGen = 1;

/* The bottom lists were drawn and emptied (N3DS_DrawBottomPass). */
internal void NativeHudDirect_NextFrame(void)
{
	s_hudDirectOff = 0;
}

/* The state, beside a node's words, that its vertices depend on: one number for it. */
internal u32 HudMemo_StateGen(void)
{
	extern void N3DS_UiEdgeState(float state[3]);
	extern int NativeWide_CullMarginX(int rectW);
	float edge[3], ofsX, ofsY;
	const int margin = NativeWide_CullMarginX(512);

	N3DS_UiEdgeState(edge);
	DrawEnvOffset(&ofsX, &ofsY);
	if ((edge[0] != s_hudMemoState.edge[0]) || (edge[1] != s_hudMemoState.edge[1]) || (edge[2] != s_hudMemoState.edge[2]) || (ofsX != s_hudMemoState.ofsX) ||
	    (ofsY != s_hudMemoState.ofsY) || (margin != s_hudMemoState.margin))
	{
		s_hudMemoState.edge[0] = edge[0];
		s_hudMemoState.edge[1] = edge[1];
		s_hudMemoState.edge[2] = edge[2];
		s_hudMemoState.ofsX = ofsX;
		s_hudMemoState.ofsY = ofsY;
		s_hudMemoState.margin = margin;
		s_hudMemoStateGen++;
	}
	return s_hudMemoStateGen;
}

force_inline u32 HudMemo_Stamp(void)
{
	return s_decodeCacheEvictions + s_subPageCacheEvictions + s_vramDirtyBumps;
}

/* Every cell of the entry still holds what it held: mark them used this frame. */
internal int HudMemo_CellsFresh(HudMemoEntry *e)
{
	const u32 stamp = HudMemo_Stamp();
	int i;

	if (e->stamp != stamp)
	{
		for (i = 0; i < e->numCells; i++)
		{
			const HudMemoCell *m = &e->cells[i];
			const u32 pageGen = s_vramCellGen[m->pageCell], genA = s_vramCellGen[m->clutCellA], genB = s_vramCellGen[m->clutCellB];

			if (m->sub)
			{
				const N3DS_SubPageCacheEntry *c = &s_subPageCache[m->cell];

				if (!c->used || (c->page != m->page) || (c->clut != m->clut) || (c->format != (TexFormat)m->format) || (c->view != m->view) ||
				    (c->tileX != m->tileX) || (c->tileY != m->tileY) || (c->pageGen != pageGen) || (c->clutGenA != genA) || (c->clutGenB != genB))
				{
					return 0;
				}
			}
			else
			{
				const N3DS_DecodeCacheEntry *c = &s_decodeCache[m->cell];

				if (!c->used || (c->page != m->page) || (c->clut != m->clut) || (c->format != (TexFormat)m->format) || (c->view != m->view) ||
				    (c->pageGen != pageGen) || (c->clutGenA != genA) || (c->clutGenB != genB))
				{
					return 0;
				}
			}
		}
		e->stamp = stamp;
	}
	for (i = 0; i < e->numCells; i++)
	{
		if (e->cells[i].sub)
		{
			N3DS_SubPageCacheEntry *c = &s_subPageCache[e->cells[i].cell];

			s_subPageFrameTouchedCells += (c->lastUsedFrame != s_frameCounter);
			c->lastUsedFrame = s_frameCounter;
		}
		else
		{
			N3DS_DecodeCacheEntry *c = &s_decodeCache[e->cells[i].cell];

			s_frameTouchedCells += (c->lastUsedFrame != s_frameCounter);
			c->lastUsedFrame = s_frameCounter;
		}
	}
	return 1;
}

/* While a node is recorded: the cell the last N3DS_ResolveTriangleTexture answered with. */
internal void HudMemo_NoteCell(s16 page, s16 clut, TexFormat format, N3DS_TexView view, int minU, int minV)
{
	HudMemoEntry *e = s_hudMemoRec;
	const int sub = (s_resolveTiles == (N3DS_SUBPAGE_DIM / 8));
	const int pageX = (page & 0xF) * 64, pageY = (page & 0x10) ? 256 : 0;
	const int clutX = (clut & 0x3F) * 16, clutY = clut >> 6;
	const int tileX = sub ? (minU / N3DS_SUBPAGE_DIM) : 0;
	const int pageCell = N3DS_VRAMCellIndex(pageX + (tileX * 64), pageY + minV);
	HudMemoCell *m;
	int i;

	if (e == NULL)
	{
		return;
	}
	for (i = 0; i < e->numCells; i++)
	{
		if ((e->cells[i].cell == s_resolveCell) && (e->cells[i].sub == sub) && (e->cells[i].pageCell == pageCell))
		{
			return;
		}
	}
	if (e->numCells >= HUDMEMO_CELLS)
	{
		s_hudMemoRecOk = 0;
		return;
	}
	m = &e->cells[e->numCells++];
	m->page = page;
	m->clut = clut;
	m->cell = (s16)s_resolveCell;
	m->pageCell = (s16)pageCell;
	m->clutCellA = (s16)N3DS_VRAMCellIndex(clutX, clutY);
	m->clutCellB = (s16)N3DS_VRAMCellIndex(clutX + 255, clutY);
	m->sub = (u8)sub;
	m->view = (u8)view;
	m->format = (u8)format;
	m->tileX = (u8)tileX;
	m->tileY = (u8)(sub ? (minV / N3DS_SUBPAGE_DIM) : 0);
}

/* While a node is recorded: a triangle it draws. */
internal void HudMemo_NoteTri(int blend, int textured, int atlas, const N3DS_Vertex *tri, const s16 *box)
{
	HudMemoEntry *e = s_hudMemoRec;
	HudMemoRun *run = &e->runs[e->numRuns - 1];

	if (e->numTris >= HUDMEMO_TRIS)
	{
		s_hudMemoRecOk = 0;
		return;
	}
	if ((e->numRuns == 0) || (run->blend != blend) || (run->textured != textured) || (run->atlas != atlas))
	{
		run = &e->runs[e->numRuns++];
		memcpy(run->box, box, sizeof(run->box));
		run->blend = (u8)blend;
		run->textured = (u8)textured;
		run->atlas = (u8)atlas;
		run->tris = 0;
	}
	run->box[0] = MIN(run->box[0], box[0]);
	run->box[1] = MIN(run->box[1], box[1]);
	run->box[2] = MAX(run->box[2], box[2]);
	run->box[3] = MAX(run->box[3], box[3]);
	run->tris++;
	memcpy(e->tris[e->numTris++], tri, sizeof(e->tris[0]));
}

force_inline u32 HudMemo_Bucket(const u32 *words, u32 len, int group)
{
	u32 h = (len << 8) | (u32)group;
	u32 i;

	for (i = 0; i < len; i++)
	{
		h = ((h << 5) | (h >> 27)) ^ words[i];
		h *= 0x9E3779B1u;
	}
	return h >> 22; /* HUDMEMO_BUCKETS */
}

/* A free entry, or the oldest-placed one that this frame and the last did not use. */
internal HudMemoEntry *HudMemo_Take(u32 bucket)
{
	int tries;

	for (tries = 0; tries < 32; tries++)
	{
		HudMemoEntry *e = &s_hudMemo[s_hudMemoNext];
		const int idx = s_hudMemoNext;

		s_hudMemoNext = (s_hudMemoNext + 1) % HUDMEMO_ENTRIES;
		if ((e->len != 0) && ((s_frameCounter - e->lastFrame) <= 1u))
		{
			continue;
		}
		if ((e->len != 0) && (s_hudMemoIdx[e->bucket] == (u8)(idx + 1)))
		{
			s_hudMemoIdx[e->bucket] = 0;
		}
		e->len = 0;
		e->bucket = (u16)bucket;
		return e;
	}
	return NULL;
}

/* What the parse path advances for one primitive of the UI band. */
force_inline void HudDirect_CountPrim(void)
{
	s_gpu.framebufferFeedbackRunActive = false;
	(void)NativeGpu_NextDepthStamp();
	s_gpu.emitOrdinal++;
	NativeGpu_RecordContentAdvance();
	s_pktUiOrdinal++;
	s_pktDepth.suppressed2d++;
	if (s_hudMemoRec != NULL)
	{
		s_hudMemoRec->prims++;
		s_hudMemoRec->uiPrims++;
	}
}

force_inline s16 HudDirect_Z(int group)
{
	return (s16)((int)((group != 0) ? (PKTDEPTH_UI_STAMP_BTMHUD_BASE + (u32)group) : PKTDEPTH_UI_STAMP_BTMMAP) - 32768);
}

/* The widescreen UI ramp and edge push of N3DS_ConvertTriangleVerts. */
force_inline s16 HudDirect_X(int x)
{
	extern int NativeWide_UiShiftX(int x);
	extern int N3DS_UiEdgeExtend(int x);

	return (s16)N3DS_UiEdgeExtend((int)(s16)NativeWide_UiShiftX(x));
}

/*
 * The top screen keeps its own copy of the HUD while it is not only below (AUTO-HIDE
 * off, or another tab up), and of retail's map: the same rules as
 * NativeRenderer_DrawTriangles. The list's rows 5..8 and its highlight bar exist
 * below only.
 */
internal int HudDirect_TopCopy(void)
{
	const int group = s_uihudNodeGroup;

	if (group != 0)
	{
		return (group != N3DS_BTMH_G_LISTX) && (group != N3DS_BTMH_G_LISTBAR) && !N3DS_BottomUi_HudBelowWanted();
	}
	return g_dbg_mapBoth && ((g_dbg_mapBoth >= 2) || NativeGpu_UiMapRetailTop());
}

/* `count` vertices of one state (whole triangles) to the bottom list of their group,
 * and to the top screen's ordered UI list (at the UI's pinned depth) when it keeps a
 * copy. box: theirs. */
internal void HudDirect_AppendRun(int group, int blend, int textured, int atlas, const N3DS_Vertex *verts, int count, const s16 *box, int topCopy)
{
	N3DS_Vertex *dst;
	int k;

	if (group != 0)
	{
		if ((dst = N3DS_LaneAdd(&s_btmhLanes, group, blend, textured, atlas, box, count)) != NULL)
		{
			memcpy(dst, verts, (size_t)count * sizeof(*dst));
		}
	}
	else
	{
		for (k = 0; k < count; k += 3)
		{
			if ((dst = N3DS_BtmMapAppend(blend, textured, atlas)) != NULL)
			{
				memcpy(dst, &verts[k], 3 * sizeof(*dst));
			}
		}
	}
	if (topCopy && ((dst = N3DS_LaneAdd(&s_uiLanes, 0, blend, textured, atlas, box, count)) != NULL))
	{
		for (k = 0; k < count; k++)
		{
			dst[k] = verts[k];
			dst[k].z = (s16)(0xFFFFu - 32768);
			dst[k].w = (s16)(0xFFFFu - 32768);
		}
	}
}

internal void HudDirect_Append(int group, int blend, int textured, int atlas, const N3DS_Vertex *tri, int topCopy)
{
	const s16 box[4] = {(s16)MIN3(tri[0].x, tri[1].x, tri[2].x), (s16)MIN3(tri[0].y, tri[1].y, tri[2].y), (s16)MAX3(tri[0].x, tri[1].x, tri[2].x),
	                    (s16)MAX3(tri[0].y, tri[1].y, tri[2].y)};

	if (s_hudMemoRec != NULL)
	{
		HudMemo_NoteTri(blend, textured, atlas, tri, box);
	}
	HudDirect_AppendRun(group, blend, textured, atlas, tri, 3, box, topCopy);
}

/* LINE_F2 / F3 / F4 / G2 (the speedometer): the one-pixel-wide quads of
 * LineSwapSourceVerts + MakeLineArray. */
internal u32 HudDirect_EmitLine(const u32 *words, u32 len, int emit)
{
	const u32 code = words[0] >> 24;
	const int gouraud = (code & 0x10u) != 0;
	const int shape = (int)(code & 0x0Cu);
	const int lines = (shape == 0) ? 1 : ((shape == 8) ? 2 : 3);
	const int group = s_uihudNodeGroup;
	const int blend = (code & 2u) ? (int)GET_TPAGE_BLEND(activeDrawEnv.tpage) : 0;
	const s16 z = HudDirect_Z(group);
	const u32 primLen = gouraud ? 4u : ((lines == 1) ? 3u : (u32)(lines + 3));
	const int topCopy = emit && HudDirect_TopCopy();
	float ofsX, ofsY;
	int i, k;

	if ((shape == 4) || (gouraud && (shape != 0)) || (primLen > len))
	{
		return 0;
	}
	if (!emit)
	{
		return primLen;
	}
	HudDirect_CountPrim();
	DrawEnvOffset(&ofsX, &ofsY);
	for (i = 0; i < lines; i++)
	{
		u32 a = words[1 + i], b = words[gouraud ? 3 : (2 + i)];
		u32 ca = words[0], cb = gouraud ? words[2] : words[0];
		int x0 = (int)(s16)a, y0 = (int)(s16)(a >> 16), x1 = (int)(s16)b, y1 = (int)(s16)(b >> 16);
		N3DS_Vertex q[4]; /* the corners in triangle order: 0,1,2 and 1,2,3 */

		if ((x0 > x1) || ((y0 > y1) && (x0 == x1)))
		{
			const int tx = x0, ty = y0;
			const u32 tc = ca;

			x0 = x1;
			y0 = y1;
			x1 = tx;
			y1 = ty;
			ca = cb;
			cb = tc;
		}
		{
			const int flat = (int)(s16)(x1 - x0) > abs((int)(s16)(y1 - y0));
			const int sx0 = (int)(s16)((float)x0 + ofsX), sy0 = (int)(s16)((float)y0 + ofsY);
			const int sx1 = (int)(s16)((float)x1 + ofsX), sy1 = (int)(s16)((float)y1 + ofsY);

			q[0].x = HudDirect_X(sx0);
			q[0].y = (s16)sy0;
			q[1].x = HudDirect_X(flat ? (sx1 + 1) : sx1);
			q[1].y = (s16)(flat ? sy1 : (sy1 + 1));
			q[2].x = HudDirect_X(flat ? sx0 : (sx0 + 1));
			q[2].y = (s16)(flat ? (sy0 + 1) : sy0);
			q[3].x = HudDirect_X(sx1 + 1);
			q[3].y = (s16)(sy1 + 1);
		}
		for (k = 0; k < 4; k++)
		{
			const u32 col = (k & 1) ? cb : ca;

			q[k].z = z;
			q[k].w = z;
			q[k].u = (s16)(((N3DS_WHITE_CELL_X * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1) + 1);
			q[k].v = (s16)(2047 - ((N3DS_WHITE_CELL_Y * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1));
			q[k].r = (u8)col;
			q[k].g = (u8)(col >> 8);
			q[k].b = (u8)(col >> 16);
			q[k]._pad = 0;
		}
		for (k = 0; k < 2; k++)
		{
			HudDirect_Append(group, blend, 0, N3DS_WHITE_ATLAS, &q[k], topCopy);
		}
	}
	return primLen;
}

/* One poly at words[0]: its length, or 0 (nothing done) when it is not one this
 * path draws. Checks only without `emit`. */
internal u32 HudDirect_EmitPoly(const u32 *words, u32 len, int emit)
{
	const int group = s_uihudNodeGroup;
	const u32 code = words[0] >> 24;
	const int gouraud = (code & 0x10u) != 0;
	const int quad = (code & 0x08u) != 0;
	const int textured = (code & 0x04u) != 0;
	const int semi = (code & 0x02u) != 0;
	const int numVerts = quad ? 4 : 3;
	const int numTris = quad ? 2 : 1;
	const u32 primLen = 1u + ((u32)numVerts * (textured ? 2u : 1u)) + (gouraud ? (u32)(numVerts - 1) : 0u);
	const int topCopy = emit && HudDirect_TopCopy();
	u32 xy[4], rgb[4];
	u32 uvw[4] = {0, 0, 0, 0};
	N3DS_Vertex sv[4];
	GrVertex tv[4];
	float ofsX, ofsY;
	u32 c = 1;
	int v, t, pass, tpage, blend, drawn = 0, oneTile = 0;
	TexFormat fmt = TF_4_BIT;
	s16 z;

	if ((code < 0x20u) || (code > 0x3Fu) || (primLen > len))
	{
		return 0;
	}
	rgb[0] = words[0];
	for (v = 0; v < numVerts; v++)
	{
		if (v > 0)
		{
			rgb[v] = gouraud ? words[c++] : rgb[0];
		}
		xy[v] = words[c++];
		if (textured)
		{
			uvw[v] = words[c++];
		}
	}
	if (!textured && !gouraud && quad)
	{
		/* Half a screen or more may be a fill, which the wide window stretches
		 * (NativeWide_ExtendFlatFill): left to the parser. */
		const int dx = (int)(s16)xy[3] - (int)(s16)xy[0], dy = (int)(s16)(xy[3] >> 16) - (int)(s16)(xy[0] >> 16);
		const int ex = (int)(s16)xy[2] - (int)(s16)xy[1], ey = (int)(s16)(xy[2] >> 16) - (int)(s16)(xy[1] >> 16);

		if ((abs(dx) >= 128) || (abs(ex) >= 128) || (abs(dy) >= 54) || (abs(ey) >= 54))
		{
			return 0;
		}
	}
	tpage = textured ? (int)(s16)(uvw[1] >> 16) : activeDrawEnv.tpage;
	if (textured)
	{
		const u16 pad1 = (u16)(uvw[2] >> 16), pad2 = (u16)(uvw[3] >> 16);

		fmt = GetTPageFormat(tpage);
		if ((fmt == TF_16_BIT) || (!quad && !gouraud && (xy[0] == 0xFFFFFFFFu) && (xy[1] == 0xFFFFFFFFu) && (xy[2] == 0xFFFFFFFFu)) ||
		    (quad && !gouraud && (((pad1 == NATIVE_FBBLUR_MARK1) && (pad2 == NATIVE_FBBLUR_MARK2)) || ((pad1 == NATIVE_PAUSEBG_MARK1) && (pad2 == NATIVE_PAUSEBG_MARK2)))))
		{
			return 0;
		}
	}

	if (!emit)
	{
		return primLen;
	}
	if (textured)
	{
		activeDrawEnv.tpage = (s16)tpage;
		if (s_hudMemoRec != NULL)
		{
			s_hudMemoRec->tpageSet = 1;
		}
	}
	HudDirect_CountPrim();
	z = HudDirect_Z(group);
	DrawEnvOffset(&ofsX, &ofsY);
	for (v = 0; v < numVerts; v++)
	{
		const int x = (int)(s16)((float)(s16)(xy[v] & 0xFFFFu) + ofsX);

		sv[v].x = HudDirect_X(x);
		sv[v].y = (s16)((float)(s16)(xy[v] >> 16) + ofsY);
		sv[v].z = z;
		sv[v].w = z;
		sv[v].u = (s16)(((N3DS_WHITE_CELL_X * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1) + 1);
		sv[v].v = (s16)(2047 - ((N3DS_WHITE_CELL_Y * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1));
		if (!gouraud && ((code & 1u) != 0))
		{
			sv[v].r = sv[v].g = sv[v].b = 128;
		}
		else
		{
			sv[v].r = (u8)rgb[v];
			sv[v].g = (u8)(rgb[v] >> 8);
			sv[v].b = (u8)(rgb[v] >> 16);
		}
		sv[v]._pad = 0;
		tv[v].u = (u8)uvw[v];
		tv[v].v = (u8)(uvw[v] >> 8);
	}

	if (textured && quad)
	{
		const u32 tile = ((uvw[0] ^ uvw[1]) | (uvw[0] ^ uvw[2]) | (uvw[0] ^ uvw[3])) & 0xC0C0u;

		oneTile = (tile == 0) && !g_dbg_disableSubPage;
	}
	blend = semi ? (int)GET_TPAGE_BLEND(tpage) : 0;
	for (pass = (textured && semi) ? 1 : 0; pass <= ((textured && semi) ? 2 : 0); pass++)
	{
		const N3DS_TexView view = (pass == 1) ? N3DS_TEXVIEW_PASS1 : ((pass == 2) ? N3DS_TEXVIEW_PASS2 : N3DS_TEXVIEW_OPAQUE);
		const int passBlend = (pass == 1) ? 0 : blend;
		int atlas = N3DS_WHITE_ATLAS, pbU = 0, pbV = 0, oU = 0, oV = 0;

		for (t = 0; t < numTris; t++)
		{
			const GrVertex *tri = &tv[t];
			N3DS_Vertex dst[3];
			int k;

			if (textured)
			{
				/* A quad inside one 64x64 tile has one cell for both triangles. */
				if ((t == 0) || !oneTile)
				{
					N3DS_ResolveTriangleTexture(&tri[0], &tri[1], &tri[2], GetTPageBase(tpage), (s16)(uvw[0] >> 16), fmt, view, &atlas, &pbU, &pbV, &oU, &oV);
					HudMemo_NoteCell(GetTPageBase(tpage), (s16)(uvw[0] >> 16), fmt, view, MIN3(tri[0].u, tri[1].u, tri[2].u),
					                 MIN3(tri[0].v, tri[1].v, tri[2].v));
				}
				if (pass != 0)
				{
					const int minU = MIN3(tri[0].u, tri[1].u, tri[2].u), maxU = MAX3(tri[0].u, tri[1].u, tri[2].u);
					const int minV = MIN3(tri[0].v, tri[1].v, tri[2].v), maxV = MAX3(tri[0].v, tri[1].v, tri[2].v);
					const int empty =
					    (s_resolveBlocks & NativeTexBlocks_Footprint(minU - oU, minV - oV, maxU - oU, maxV - oV, s_resolveTiles)) == 0;

					if (empty && ((pass == 1) || ((drawn >> t) & 1)))
					{
						continue;
					}
				}
			}
			drawn |= 1 << t;
			dst[0] = sv[t];
			dst[1] = sv[t + 1];
			dst[2] = sv[t + 2];
			if (textured)
			{
				int insetU = -1, insetV = -1;

				if (group == 0)
				{
					/* The map sheet's far edges: see N3DS_ConvertTriangleVerts. */
					const int maxU = MAX3(tri[0].u, tri[1].u, tri[2].u), maxV = MAX3(tri[0].v, tri[1].v, tri[2].v);

					insetU = (maxU > MIN3(tri[0].u, tri[1].u, tri[2].u)) ? maxU : -1;
					insetV = (maxV > MIN3(tri[0].v, tri[1].v, tri[2].v)) ? maxV : -1;
				}
				for (k = 0; k < 3; k++)
				{
					dst[k].u = (s16)((((pbU + ((int)tri[k].u - oU)) << 1) + 1) - (((int)tri[k].u == insetU) ? 2 : 0));
					dst[k].v = (s16)((2047 - ((pbV + ((int)tri[k].v - oV)) << 1)) + (((int)tri[k].v == insetV) ? 2 : 0));
				}
			}
			HudDirect_Append(group, passBlend, textured, atlas, dst, topCopy);
		}
	}
	return primLen;
}

/* A node's primitives: polys, lines, draw-mode (E1) words, and the zero words
 * between them (the tag of a primitive packed into the node, or padding). */
internal int HudDirect_Walk(const u32 *words, u32 len, int emit)
{
	u32 w = 0;

	while (w < len)
	{
		const u32 code = words[w] >> 24;
		u32 n;

		if (code == 0xE1u)
		{
			/* Consecutive draw-mode words are one primitive to the parser. */
			if (((w + 1) < len) && ((words[w + 1] >> 28) == 0xEu))
			{
				s_hudPacketCode = 0xEE;
				return 0;
			}
			if (emit)
			{
				(void)NativeGpu_NextDepthStamp();
				s_gpu.emitOrdinal++;
				NativeGpu_RecordContentAdvance();
				activeDrawEnv.tpage = (words[w] & 0x1FF);
				activeDrawEnv.dtd = (words[w] >> 9) & 1;
				if (s_hudMemoRec != NULL)
				{
					s_hudMemoRec->prims++;
					s_hudMemoRec->tpageSet = 1;
					s_hudMemoRec->dtdSet = 1;
				}
			}
			n = 1;
		}
		else if ((words[w] == 0) && (w > 0))
		{
			/* Closing a node that opens with a draw-mode word, it is part of it. */
			if (emit && !((w == 1) && (len == 2) && ((words[0] >> 24) == 0xE1u)))
			{
				(void)NativeGpu_NextDepthStamp();
				s_gpu.emitOrdinal++;
				NativeGpu_RecordContentAdvance();
				if (s_hudMemoRec != NULL)
				{
					s_hudMemoRec->prims++;
				}
			}
			n = 1;
		}
		else
		{
			n = ((code & 0xE0u) == 0x40u) ? HudDirect_EmitLine(&words[w], len - w, emit) : HudDirect_EmitPoly(&words[w], len - w, emit);
		}
		if (n == 0)
		{
			s_hudPacketCode = (u8)code;
			return 0;
		}
		w += n;
	}
	return 1;
}

/* The node as it was emitted before, or NULL. `bucket` out: where to keep it. */
internal HudMemoEntry *HudMemo_Find(const u32 *words, u32 len, int topCopy, u32 stateGen, u32 *bucket)
{
	HudMemoEntry *e;
	u32 i;

	*bucket = HudMemo_Bucket(words, len, s_uihudNodeGroup);
	if (s_hudMemoIdx[*bucket] == 0)
	{
		return NULL;
	}
	e = &s_hudMemo[s_hudMemoIdx[*bucket] - 1];
	if ((e->len != len) || (e->stateGen != stateGen) || (e->group != (u8)s_uihudNodeGroup) || (e->topCopy != (u8)topCopy) ||
	    (e->blendIn != (u8)GET_TPAGE_BLEND(activeDrawEnv.tpage)))
	{
		return NULL;
	}
	for (i = 0; i < len; i++)
	{
		if (e->words[i] != words[i])
		{
			return NULL;
		}
	}
	if (!HudMemo_CellsFresh(e))
	{
		s_hudMemoStale++;
		return NULL;
	}
	return e;
}

/* What HudDirect_Walk did for it, again. */
internal void HudMemo_Replay(HudMemoEntry *e)
{
	const N3DS_Vertex *verts = e->tris[0];
	int i;

	e->lastFrame = s_frameCounter;
	if (e->prims > 0)
	{
		s_gpu.emitOrdinal += (u32)(e->prims - 1);
		(void)NativeGpu_NextDepthStamp();
		s_pktDepthStamps += (u32)(e->prims - 1);
		s_gpu.emitOrdinal++;
		NativeGpu_RecordContentAdvance();
	}
	if (e->uiPrims > 0)
	{
		s_gpu.framebufferFeedbackRunActive = false;
		s_pktUiOrdinal += e->uiPrims;
		s_pktDepth.suppressed2d += e->uiPrims;
	}
	if (e->tpageSet)
	{
		activeDrawEnv.tpage = e->tpageOut;
	}
	if (e->dtdSet)
	{
		activeDrawEnv.dtd = e->dtdOut;
	}
	for (i = 0; i < e->numRuns; i++)
	{
		const HudMemoRun *run = &e->runs[i];

		HudDirect_AppendRun(e->group, run->blend, run->textured, run->atlas, verts, run->tris * 3, run->box, e->topCopy);
		verts += run->tris * 3;
	}
	s_hudMemoHits++;
}

/* A node of the bottom lists: 1 when it was emitted here. */
internal int HudDirect_TryNode(const u32 *words, u32 len)
{
	const int list = ((s_uihudNodeGroup != 0) || s_hudshineNodeActive) ? HUDDIRECT_HUD : HUDDIRECT_MAP;

	/* The shine joins its fruit's or weapon's group by packet, behind what follows it. */
	if (g_dbg_hudDirect && ((s_hudDirectOff & list) == 0) && !((s_uihudNodeGroup == 0) && s_hudshineNodeActive) && NativeUiMap_RouteActive() &&
	    ((s_uihudNodeGroup != 0) || GTECapture_LookupSuppressed()) && s_mergeActive && (s_gpu.overrideTexture == 0) && !s_gpu.drawPrimMode &&
	    !g_dbg_texturelessMode && !g_dbg_forceSingleTexture && (g_dbg_atlasView == 0) && g_dbg_stPass1 && g_dbg_stPass2 && activeDrawEnv.dfe &&
	    (activeDrawEnv.clip.w > 0) && (activeDrawEnv.clip.h > 0) && !GTECapture_NodeExempt() && !GTECapture_NodePaintNear()
#ifdef CTR_INTERNAL
	    && (s_triDumpFile == NULL)
#endif
	)
	{
		const int topCopy = HudDirect_TopCopy();
		const int memo = g_dbg_hudMemo && (len <= HUDMEMO_WORDS);
		const u32 stateGen = memo ? HudMemo_StateGen() : 0;
		const u32 blendIn = GET_TPAGE_BLEND(activeDrawEnv.tpage);
		u32 bucket = 0;
		HudMemoEntry *e = memo ? HudMemo_Find(words, len, topCopy, stateGen, &bucket) : NULL;

		if ((e != NULL) || HudDirect_Walk(words, len, 0))
		{
			/* The top screen's list is shared with the UI that goes by packet: what is
			 * waiting goes in first, or this would land under it. */
			if (topCopy && NativeGpu_HasPendingSplits())
			{
				DrawAllSplits();
			}
			s_hudDirectNodes++;
#ifdef CTR_INTERNAL
			if ((e != NULL) && (g_dbg_hudMemo == 2))
			{
				static HudMemoEntry chk;

				chk = *e;
				chk.prims = chk.uiPrims = chk.tpageSet = chk.dtdSet = chk.numTris = chk.numCells = chk.numRuns = 0;
				s_hudMemoRecOk = 1;
				s_hudMemoRec = &chk;
				(void)HudDirect_Walk(words, len, 1);
				s_hudMemoRec = NULL;
				e->lastFrame = s_frameCounter;
				s_hudMemoHits++;
				if (!s_hudMemoRecOk || (chk.prims != e->prims) || (chk.uiPrims != e->uiPrims) || (chk.numTris != e->numTris) || (chk.tpageSet != e->tpageSet) ||
				    (chk.dtdSet != e->dtdSet) || (e->tpageSet && ((s16)activeDrawEnv.tpage != e->tpageOut)) ||
				    (e->dtdSet && (activeDrawEnv.dtd != e->dtdOut)) || (chk.numRuns != e->numRuns) ||
				    (memcmp(chk.runs, e->runs, e->numRuns * sizeof(e->runs[0])) != 0) || (memcmp(chk.tris, e->tris, e->numTris * sizeof(e->tris[0])) != 0))
				{
					s_hudMemoWrong++;
				}
				return 1;
			}
#endif
			if (e != NULL)
			{
				HudMemo_Replay(e);
				return 1;
			}
			e = memo ? HudMemo_Take(bucket) : NULL;
			if (e != NULL)
			{
				e->prims = e->uiPrims = e->tpageSet = e->dtdSet = e->numTris = e->numCells = e->numRuns = 0;
				s_hudMemoRecOk = 1;
				s_hudMemoRec = e;
			}
			(void)HudDirect_Walk(words, len, 1);
			s_hudMemoRec = NULL;
			if ((e != NULL) && s_hudMemoRecOk)
			{
				memcpy(e->words, words, len * sizeof(u32));
				e->len = (u8)len;
				e->group = (u8)s_uihudNodeGroup;
				e->topCopy = (u8)topCopy;
				e->blendIn = (u8)blendIn;
				e->tpageOut = (s16)activeDrawEnv.tpage;
				e->dtdOut = (u8)activeDrawEnv.dtd;
				e->stateGen = stateGen;
				e->stamp = HudMemo_Stamp();
				e->lastFrame = s_frameCounter;
				s_hudMemoIdx[bucket] = (u8)((e - s_hudMemo) + 1);
				s_hudMemoStores++;
			}
			return 1;
		}
	}
	s_hudDirectOff |= list;
	s_hudPacketNodes++;
	return 0;
}
#endif

#ifdef __3DS__
/*
 * Semi-transparent polys of the 3D view -> the open blend run.
 *
 * By packet each one is a split of its own, converted to GrVertex and walked by
 * DrawTriangles twice (PS1 semi-transparency is per texel: PASS1 the opaque ones,
 * PASS2 the blended ones). Here its vertices are written once, and only to the
 * passes with something to show. The blend run is ordered: packets waiting in the
 * splits are drawn first, so both paths land in walk order.
 *
 * The player's own exhaust is held for after the model pass, as its splits are
 * (NativeGpu_CaptureDeferredSmoke).
 */
#define FXDIRECT_SMOKE_TRIS 256
typedef struct
{
	N3DS_Vertex v[3];
	u8 blend, untextured, atlas;
} FxDirectTri;
global_variable FxDirectTri s_fxSmoke[FXDIRECT_SMOKE_TRIS];
global_variable int s_fxSmokeCount;

/* One triangle where NativeRenderer_DrawTriangles would put it in a merged frame. */
internal void FxDirect_Append(const N3DS_Vertex *tri, int blend, int untextured, int atlas)
{
	N3DS_Vertex *dst;

	if (blend == 0)
	{
		const int bin = untextured ? N3DS_MERGE_UNTEX_BIN : atlas;

		if ((s_mergeBinUsed[bin] + 3) > N3DS_MERGE_BIN_CAP_VERTS)
		{
			N3DS_MergeSpillBin(bin);
		}
		dst = &s_mergeBinVerts[bin][s_mergeBinUsed[bin]];
		s_mergeBinUsed[bin] += 3;
	}
	else
	{
		if ((s_runVertCount > 0) && ((untextured != s_runUntextured) || (blend != s_runBlendMode)))
		{
			N3DS_MergeCloseBlendRun(N3DS_BLEND_CLOSE_STATE);
		}
		s_runUntextured = untextured;
		s_runBlendMode = blend;
		if ((atlas != s_runAtlas) || ((s_runVertCount + 3) > N3DS_MAX_RUN_VERTICES))
		{
			if ((atlas != s_runAtlas) && (s_runVertCount > 0))
			{
				s_atlasSwitchFlushes++;
			}
			N3DS_MergeCloseBlendRun(N3DS_BLEND_CLOSE_ATLAS);
			s_runAtlas = atlas;
		}
		dst = &s_convertScratch[s_runVertCount];
		s_runVertCount += 3;
	}
	dst[0] = tri[0];
	dst[1] = tri[1];
	dst[2] = tri[2];
}

/* Before NativeGpu_DrawDeferredSmoke, which draws what went by packet. */
internal void NativeFxDirect_DrawSmoke(void)
{
	int i;

	for (i = 0; i < s_fxSmokeCount; i++)
	{
		FxDirect_Append(s_fxSmoke[i].v, s_fxSmoke[i].blend, s_fxSmoke[i].untextured, s_fxSmoke[i].atlas);
	}
	s_fxSmokeCount = 0;
}

/* One poly at words[0]: its length, or 0 (nothing done) when it is not one this
 * path draws. Checks only without `emit`. */
internal u32 FxDirect_EmitPoly(const u32 *words, u32 len, int emit)
{
	const u32 code = words[0] >> 24;
	const int gouraud = (code & 0x10u) != 0;
	const int quad = (code & 0x08u) != 0;
	const int textured = (code & 0x04u) != 0;
	const int numVerts = quad ? 4 : 3;
	const int numTris = quad ? 2 : 1;
	const u32 primLen = 1u + ((u32)numVerts * (textured ? 2u : 1u)) + (gouraud ? (u32)(numVerts - 1) : 0u);
	u32 xy[4], rgb[4];
	u32 uvw[4] = {0, 0, 0, 0};
	N3DS_Vertex sv[4];
	GrVertex tv[4];
	u16 stamp, depth[4], par[4];
	float ofsX, ofsY;
	u32 c = 1;
	int v, t, pass, tpage, blend, smoke, oneTile = 0;
	TexFormat fmt = TF_4_BIT;

	if ((code < 0x20u) || (code > 0x3Fu) || ((code & 2u) == 0) || (primLen > len))
	{
		return 0;
	}
	rgb[0] = words[0];
	for (v = 0; v < numVerts; v++)
	{
		if (v > 0)
		{
			rgb[v] = gouraud ? words[c++] : rgb[0];
		}
		xy[v] = words[c++];
		if (textured)
		{
			uvw[v] = words[c++];
		}
	}
	tpage = textured ? (int)(s16)(uvw[1] >> 16) : activeDrawEnv.tpage;
	if (!emit)
	{
		if (textured)
		{
			return (GetTPageFormat(tpage) == TF_16_BIT) || (!quad && !gouraud && (xy[0] == 0xFFFFFFFFu) && (xy[1] == 0xFFFFFFFFu) && (xy[2] == 0xFFFFFFFFu))
			           ? 0
			           : primLen;
		}
		if (!gouraud && quad)
		{
			/* May be a fill of the view (a fade), which the wide window stretches
			 * (NativeWide_ExtendFlatFill): left to the parser. */
			const int dx = (int)(s16)xy[3] - (int)(s16)xy[0], dy = (int)(s16)(xy[3] >> 16) - (int)(s16)(xy[0] >> 16);
			const int ex = (int)(s16)xy[2] - (int)(s16)xy[1], ey = (int)(s16)(xy[2] >> 16) - (int)(s16)(xy[1] >> 16);

			if ((abs(dx) >= 128) || (abs(ex) >= 128) || (abs(dy) >= 54) || (abs(ey) >= 54))
			{
				return 0;
			}
		}
		return primLen;
	}

	if (textured)
	{
		activeDrawEnv.tpage = (s16)tpage;
		fmt = GetTPageFormat(tpage);
	}
	/* Quads only, as the parser: address-keyed, by the packet's own tag. */
	smoke = quad && !gouraud && g_dbg_smokeDefer && NativeGpu_IsSmokePacket((uintptr_t)(words - P_LEN));
	s_gpu.framebufferFeedbackRunActive = false;
	{
		const int resolved = PacketDepth_ResolvePacked(xy, numVerts, &stamp, depth, par);
		const u16 ordinal = NativeGpu_NextDepthStamp();

		s_gpu.emitOrdinal++;
		NativeGpu_RecordContentAdvance();
		if (!resolved)
		{
			for (v = 0; v < numVerts; v++)
			{
				depth[v] = ordinal;
				par[v] = ordinal;
			}
		}
	}
	DrawEnvOffset(&ofsX, &ofsY);
	for (v = 0; v < numVerts; v++)
	{
		sv[v].x = (s16)((float)(s16)(xy[v] & 0xFFFFu) + ofsX);
		sv[v].y = (s16)((float)(s16)(xy[v] >> 16) + ofsY);
		sv[v].z = (s16)((int)depth[v] - 32768);
		sv[v].w = (s16)((int)par[v] - 32768);
		sv[v].u = (s16)(((N3DS_WHITE_CELL_X * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1) + 1);
		sv[v].v = (s16)(2047 - ((N3DS_WHITE_CELL_Y * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1));
		if (!gouraud && ((code & 1u) != 0))
		{
			sv[v].r = sv[v].g = sv[v].b = 128;
		}
		else
		{
			sv[v].r = (u8)rgb[v];
			sv[v].g = (u8)(rgb[v] >> 8);
			sv[v].b = (u8)(rgb[v] >> 16);
		}
		sv[v]._pad = 0;
		tv[v].u = (u8)uvw[v];
		tv[v].v = (u8)(uvw[v] >> 8);
	}

	if (textured && quad)
	{
		const u32 tile = ((uvw[0] ^ uvw[1]) | (uvw[0] ^ uvw[2]) | (uvw[0] ^ uvw[3])) & 0xC0C0u;

		oneTile = (tile == 0) && !g_dbg_disableSubPage;
	}
	blend = (int)GET_TPAGE_BLEND(tpage);
	for (pass = textured ? 1 : 2; pass <= 2; pass++)
	{
		const int passBlend = (pass == 1) ? 0 : blend;
		int atlas = N3DS_WHITE_ATLAS, pbU = 0, pbV = 0, oU = 0, oV = 0;

		for (t = 0; t < numTris; t++)
		{
			const GrVertex *tri = &tv[t];
			N3DS_Vertex out[3];
			int k;

			if (textured)
			{
				/* A quad inside one 64x64 tile has one cell for both triangles. */
				if ((t == 0) || !oneTile)
				{
					N3DS_ResolveTriangleTexture(&tri[0], &tri[1], &tri[2], GetTPageBase(tpage), (s16)(uvw[0] >> 16), fmt,
					                            (pass == 1) ? N3DS_TEXVIEW_PASS1 : N3DS_TEXVIEW_PASS2, &atlas, &pbU, &pbV, &oU, &oV);
				}
				if (g_dbg_skipEmptyPass)
				{
					const int minU = MIN3(tri[0].u, tri[1].u, tri[2].u), maxU = MAX3(tri[0].u, tri[1].u, tri[2].u);
					const int minV = MIN3(tri[0].v, tri[1].v, tri[2].v), maxV = MAX3(tri[0].v, tri[1].v, tri[2].v);

					if ((s_resolveBlocks & NativeTexBlocks_Footprint(minU - oU, minV - oV, maxU - oU, maxV - oV, s_resolveTiles)) == 0)
					{
						continue;
					}
				}
			}
			for (k = 0; k < 3; k++)
			{
				out[k] = sv[t + k];
				if (textured)
				{
					out[k].u = (s16)(((pbU + ((int)tri[k].u - oU)) << 1) + 1);
					out[k].v = (s16)(2047 - ((pbV + ((int)tri[k].v - oV)) << 1));
				}
			}
			if (!smoke)
			{
				FxDirect_Append(out, passBlend, !textured, atlas);
			}
			else if (s_fxSmokeCount < FXDIRECT_SMOKE_TRIS)
			{
				FxDirectTri *held = &s_fxSmoke[s_fxSmokeCount++];

				held->v[0] = out[0];
				held->v[1] = out[1];
				held->v[2] = out[2];
				held->blend = (u8)passBlend;
				held->untextured = (u8)!textured;
				held->atlas = (u8)atlas;
			}
		}
	}
	return primLen;
}

/* A node of semi-transparent polys: 1 when it was emitted here. `active` is
 * DirectEmit_NodeActive's (merged frame, not UI). */
internal int FxDirect_TryNode(const u32 *words, u32 len)
{
	u32 w, n;

	if (!g_dbg_fxDirect || !g_dbg_stPass1 || !g_dbg_stPass2 || !activeDrawEnv.dfe || (activeDrawEnv.clip.w <= 0) || (activeDrawEnv.clip.h <= 0) ||
	    s_skyNodeActive || s_glowNodeActive || s_menubdNodeActive || GTECapture_NodeExempt() || (GTECapture_NodePaintNear() != 0))
	{
		return 0;
	}
	for (w = 0; w < len; w += n)
	{
		if ((n = FxDirect_EmitPoly(&words[w], len - w, 0)) == 0)
		{
			return 0;
		}
	}
	if (NativeGpu_HasPendingSplits())
	{
		DrawAllSplits();
	}
	for (w = 0; w < len; w += FxDirect_EmitPoly(&words[w], len - w, 1))
	{
	}
	s_fxDirectNodes++;
	return 1;
}
#endif

/*
 * Called from ParsePrimitivesLinkedList per OT node (after the tagLength
 * validity checks, before the parse loop). Returns 1 when the node was fully
 * emitted here and the parse loop must be skipped; 0 means parse normally
 * (ineligible node, fast path inactive, or PC count-only build).
 */
internal int NativeDirectEmit_TryNode(const u8 *packet, u32 tagLength)
{
	const u32 *words = (const u32 *)packet + P_LEN;
	int active;
	int scan;

	/* OFF leg of the A/B (and the PC default) stays truly zero-cost: no
	 * scan, no counters. */
	if (!g_dbg_directEmit)
	{
		return 0;
	}

#ifdef __3DS__
	if ((s_uihudNodeGroup != 0) || s_uimapNodeActive || s_hudshineNodeActive)
	{
		return HudDirect_TryNode(words, tagLength);
	}
#endif

	active = DirectEmit_NodeActive();

#ifdef __3DS__
	/*
	 * Single-prim node (the menu flag's ~1000 quads are one POLY_G4 each, and
	 * most race nodes hold one prim): one pass validates, counts and emits.
	 * The dry pass exists so a LATER prim's disqualifier cannot surface after
	 * an earlier prim's side effects; with one prim every test runs before
	 * its first side effect, and a rejected node returns having touched
	 * nothing, exactly as the dry pass would. Counters and bins come out
	 * identical; the saving is the second decode of the packet.
	 */
	if (active)
	{
		const u32 code = words[0] >> 24;

		if (((code & 0xE2u) == 0x22u) && FxDirect_TryNode(words, tagLength))
		{
			return 1;
		}
		if ((code >= 0x20u) && (code <= 0x3Fu))
		{
			const int numVerts = (code & 0x08u) ? 4 : 3;
			const u32 primLen = 1u + (u32)numVerts * ((code & 0x04u) ? 2u : 1u) + ((code & 0x10u) ? (u32)(numVerts - 1) : 0u);

			if (primLen == tagLength)
			{
				s_demit.frameNodes++;
				if (g_dbg_perfTriScopes)
				{
					NativePerf_BeginScope(NATIVE_PERF_BUCKET_DIRECT_EMIT);
				}
				scan = ((code == DEMIT_CODE_POLY_G4) && (tagLength == DEMIT_LEN_POLY_G4)) ? DirectEmit_WalkNodeG4(words)
				                                                                          : DirectEmit_WalkNode(words, tagLength, DEMIT_PASS_COUNT_AND_EMIT);
				if (g_dbg_perfTriScopes)
				{
					NativePerf_EndScope(NATIVE_PERF_BUCKET_DIRECT_EMIT);
				}
				if (scan != DEMIT_OK)
				{
					s_demit.frameSkip[scan]++;
					return 0;
				}
				s_demit.frameElig++;
				return 1;
			}
		}
	}
#endif

#if defined(CTR_INTERNAL) && defined(__3DS__)
	{
		const u64 profScanStart = s_parseProfSampleNode ? PARSEPROF_TICK() : 0;

		scan = DirectEmit_WalkNode(words, tagLength, DEMIT_PASS_DRY);
		if (s_parseProfSampleNode)
		{
			s_parseProf.demitScanTicks += PARSEPROF_TICK() - profScanStart;
		}
	}
#else
	scan = DirectEmit_WalkNode(words, tagLength, DEMIT_PASS_DRY);
#endif
	s_demit.frameNodes++;
	if (scan != DEMIT_OK)
	{
		s_demit.frameSkip[scan]++;
		return 0;
	}
	s_demit.frameElig++;

	if (!active)
	{
		return 0;
	}

#ifdef __3DS__
	/* One scope per handled node (~1-1.5k/frame in a race) under the same
	 * runtime flag as the other per-call scopes: splits the moved emit work
	 * out of draw_otag_parse_ms (the finding this bucket exists for). */
	if (g_dbg_perfTriScopes)
	{
		NativePerf_BeginScope(NATIVE_PERF_BUCKET_DIRECT_EMIT);
		DirectEmit_WalkNode(words, tagLength, DEMIT_PASS_EMIT);
		NativePerf_EndScope(NATIVE_PERF_BUCKET_DIRECT_EMIT);
		return 1;
	}
#endif

	DirectEmit_WalkNode(words, tagLength, DEMIT_PASS_EMIT);
	return 1;
}

#ifdef __3DS__
/*
 * Flag-quad fast path inside the G4 run (dumpreq 'g4fast' A/Bs it, 'g4check'
 * verifies it on the console).
 *
 * Every quad of the menu/loading flag is a POLY_G4 of the same exempt range, in
 * one OT bucket, one UI-latch state, one draw env: the depth resolve gives all
 * of them the SAME occlusion stamp (the sheet's UI stamp, or the bucket-derived
 * one), flat across the quad, and only the parallax channel differs, read from
 * the quad's own table slot. So the first node of a run (emitted by the generic
 * walker) seeds a context, and the rest skip the resolve, the float vertex
 * conversion and the per-prim decode, producing the same N3DS_Vertex bytes. A
 * quad whose state differs from the seed goes through the generic walker.
 */
int g_dbg_g4Fast = 1;
int g_dbg_g4Check = 0;

typedef struct G4FastCtx
{
	int valid;
	int suppressed;
	int slotIdx;
	int ofsX, ofsY;
	int uiShift;
	u16 stamp;
	s16 z;
	s16 u, v;
} G4FastCtx;

global_variable u32 s_g4CheckQuads;
global_variable u32 s_g4CheckBad;

internal void DirectEmit_G4FastSeed(G4FastCtx *c)
{
	float ofsX = 0.0f, ofsY = 0.0f;

	c->valid = 0;
	if (!g_dbg_g4Fast || !s_g4LastResolved || !GTECapture_NodeExempt() || (GTECapture_NodeFlagSlot() == NULL) || GTECapture_NodePaintNear() ||
	    s_skyNodeActive || s_glowNodeActive || s_menubdNodeActive || s_hudshineNodeActive || s_uimapNodeActive || s_uifpsNodeActive || s_uipicNodeActive ||
	    (s_g4LastPerV[0] != s_g4LastStamp) || (s_g4LastPerV[1] != s_g4LastStamp) || (s_g4LastPerV[2] != s_g4LastStamp) ||
	    (s_g4LastPerV[3] != s_g4LastStamp))
	{
		return;
	}
	DrawEnvOffset(&ofsX, &ofsY);
	/* The generic path adds the float offset to the s16 coordinate; with a
	 * whole-number offset an integer add is the same value. */
	if ((ofsX != (float)(int)ofsX) || (ofsY != (float)(int)ofsY))
	{
		return;
	}
	c->ofsX = (int)ofsX;
	c->ofsY = (int)ofsY;
	c->suppressed = GTECapture_LookupSuppressed();
	c->slotIdx = s_gpu.otCurrentSlotIdx;
	c->stamp = s_g4LastStamp;
	c->z = (s16)((int)s_g4LastStamp - 32768);
	c->uiShift = (c->z >= 32704);
	c->u = (s16)(((N3DS_WHITE_CELL_X * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1) + 1);
	c->v = (s16)(2047 - ((N3DS_WHITE_CELL_Y * N3DS_DECODE_TEXTURE_DIM + (N3DS_DECODE_TEXTURE_DIM / 2)) << 1));
	c->valid = 1;
}

/* Whether the node the walk just marked is still in the seed's state. */
internal int DirectEmit_G4FastOk(const G4FastCtx *c)
{
	return c->valid && GTECapture_NodeExempt() && (GTECapture_NodeFlagSlot() != NULL) && (GTECapture_LookupSuppressed() == c->suppressed) &&
	       !GTECapture_NodePaintNear() && (s_gpu.otCurrentSlotIdx == c->slotIdx);
}

/* One flag quad: the generic walker's emit for a POLY_G4 with this context's
 * resolved depth. Same counters, ordinal advance and bytes. */
internal void DirectEmit_G4FastQuad(const u32 *words, const G4FastCtx *c)
{
	const u16 *slot = GTECapture_NodeFlagSlot();
	u32 xy[4], rgb[4];
	u16 par[4];
	N3DS_Vertex sv[4];
	int v, t;

	rgb[0] = words[0] & 0x00FFFFFFu;
	xy[0] = words[1];
	rgb[1] = words[2] & 0x00FFFFFFu;
	xy[1] = words[3];
	rgb[2] = words[4] & 0x00FFFFFFu;
	xy[2] = words[5];
	rgb[3] = words[6] & 0x00FFFFFFu;
	xy[3] = words[7];

	s_demit.framePrims++;
	s_demit.frameTris += 2u;
	(void)NativeGpu_NextDepthStamp();
	s_gpu.emitOrdinal++;
	NativeGpu_RecordContentAdvance();

	/* Parallax: the quad's own table depth for each vertex, matched by
	 * coordinate like GTECapture_NodeFlagDepth (first match wins); a vertex
	 * with none keeps the occlusion stamp. */
	for (v = 0; v < 4; v++)
	{
		int j;

		par[v] = c->stamp;
		for (j = 0; j < 4; j++)
		{
			if (xy[v] == xy[j])
			{
				par[v] = PacketDepth_ClampWorld(0xFFFFu - slot[j]);
				break;
			}
		}
	}

	for (v = 0; v < 4; v++)
	{
		s16 dx = (s16)((int)(s16)(xy[v] & 0xFFFFu) + c->ofsX);

		if (c->uiShift)
		{
			extern int NativeWide_UiShiftX(int x);

			dx = (s16)NativeWide_UiShiftX((int)dx);
		}
		sv[v].x = dx;
		sv[v].y = (s16)((int)(s16)(xy[v] >> 16) + c->ofsY);
		sv[v].z = c->z;
		sv[v].w = (s16)((int)par[v] - 32768);
		sv[v].u = c->u;
		sv[v].v = c->v;
		sv[v].r = (u8)(rgb[v] & 0xFFu);
		sv[v].g = (u8)((rgb[v] >> 8) & 0xFFu);
		sv[v].b = (u8)((rgb[v] >> 16) & 0xFFu);
		sv[v]._pad = 0;
	}

	for (t = 0; t < 2; t++)
	{
		N3DS_Vertex *dst;

		if ((s_mergeBinUsed[N3DS_MERGE_UNTEX_BIN] + 3) > N3DS_MERGE_BIN_CAP_VERTS)
		{
			N3DS_MergeSpillBin(N3DS_MERGE_UNTEX_BIN);
		}
		dst = &s_mergeBinVerts[N3DS_MERGE_UNTEX_BIN][s_mergeBinUsed[N3DS_MERGE_UNTEX_BIN]];
		dst[0] = sv[t];
		dst[1] = sv[t + 1];
		dst[2] = sv[t + 2];
		s_mergeBinUsed[N3DS_MERGE_UNTEX_BIN] += 3;
		s_demit.frameEmitTris++;
	}
	s_gpu.framebufferFeedbackRunActive = false;
}

#if defined(CTR_INTERNAL)
/* dumpreq 'g4check': every 8th flag quad is emitted by BOTH paths from the
 * same state and the six vertices compared; the generic walker's result is the
 * one kept (the fast path's side effects are rewound first). A line per 256
 * checks reports quads and mismatches. Skipped when the bin could spill. */
internal void DirectEmit_G4CheckQuad(const u32 *w, const G4FastCtx *c)
{
	const int bin = N3DS_MERGE_UNTEX_BIN;
	static u32 s_checked;

	if (((s_g4CheckQuads++ & 7u) != 0u) || ((s_mergeBinUsed[bin] + 6) > N3DS_MERGE_BIN_CAP_VERTS))
	{
		DirectEmit_G4FastQuad(w, c);
		return;
	}
	{
		const int used0 = (int)s_mergeBinUsed[bin];
		const __typeof__(s_gpu.emitOrdinal) ord0 = s_gpu.emitOrdinal;
		const __typeof__(s_gpu.lastStampedZ) lastZ0 = s_gpu.lastStampedZ;
		const u32 stamps0 = s_pktDepthStamps;
		const DirectEmitStats stats0 = s_demit;
		N3DS_Vertex ref[6];
		__typeof__(s_gpu.emitOrdinal) ordSlow;
		int bad;

		(void)DirectEmit_WalkNodeG4(w);
		memcpy(ref, &s_mergeBinVerts[bin][used0], sizeof(ref));
		ordSlow = s_gpu.emitOrdinal;

		s_mergeBinUsed[bin] = used0;
		s_gpu.emitOrdinal = ord0;
		s_gpu.lastStampedZ = lastZ0;
		s_pktDepthStamps = stamps0;
		s_demit = stats0;

		DirectEmit_G4FastQuad(w, c);
		bad = (memcmp(ref, &s_mergeBinVerts[bin][used0], sizeof(ref)) != 0) || (ordSlow != s_gpu.emitOrdinal);
		s_g4CheckBad += (u32)bad;
		if ((++s_checked & 255u) == 0u)
		{
			char line[96];

			snprintf(line, sizeof(line), "[G4CHECK] checked=%lu bad=%lu", (unsigned long)s_checked, (unsigned long)s_g4CheckBad);
			N3DS_DebugLog(line);
		}
	}
}
#endif

/*
 * Runtime A/B for the G4 run below (dumpreq 'g4run'); both legs produce the
 * same bins, so a flip mid-frame only splits that frame between them.
 */
int g_dbg_g4Run = 1;
/* Why a G4Run entry/run ended: [0] entered, [1] tagLength != 8, [2] code != G4, [3] in tag envelope (first node),
 * [4] run ended: next not G4, [5] run ended: next in envelope/inactive, [6] g4 nodes with run length 1. */
u32 g_dbg_g4Why[8];

/*
 * POLY_G4 run. The menu/loading flag (RaceFlag_DrawSelf) links its ~1000
 * quads one per OT node, back to back, so the walk's generic per-node work --
 * tag tests, the fast-path predicate, the shape decode, three function
 * frames -- costs more than the quad itself. Called by the walk right after
 * NativeDirectEmit_TryNode emitted `packet`: while the next node is another
 * one-prim POLY_G4 node the generic loop would hand to the same single-pass
 * walker, this does for it exactly what one generic iteration does -- link
 * validation, GTECapture_MarkOTNode, the tag test, the fast-path predicate,
 * the counters, DirectEmit_WalkNodeG4 -- and moves on. It stops BEFORE the
 * first node that needs anything else (tag range, UI band latch, another
 * shape, the end of the OT, a bad link, the cycle guard) and returns the last
 * node it emitted, so the walk's own tail and next iteration take over there
 * unchanged (MarkOTNode is idempotent for the node it re-marks). The node the
 * walk handed in must itself be outside every tag range, so the walk's tag
 * flags are all zero and stay zero across the run.
 */
internal u8 *NativeDirectEmit_G4Run(u8 *packet, u32 tagLength, u32 *walkIterations, u32 *runNodes)
{
	u8 *node = packet;
	G4FastCtx fctx;

	*runNodes = 0;
	fctx.valid = 0;
	g_dbg_g4Why[0]++;
	if (tagLength != DEMIT_LEN_POLY_G4)
	{
		g_dbg_g4Why[1]++;
	}
	else if ((((const u32 *)packet)[P_LEN] >> 24) != DEMIT_CODE_POLY_G4)
	{
		g_dbg_g4Why[2]++;
	}
	else if (NativeGpu_InAnyTagRange((uintptr_t)packet))
	{
		g_dbg_g4Why[3]++;
	}
	if (!g_dbg_g4Run || g_dbg_perfTriScopes || (tagLength != DEMIT_LEN_POLY_G4) ||
	    ((((const u32 *)packet)[P_LEN] >> 24) != DEMIT_CODE_POLY_G4) || NativeGpu_InAnyTagRange((uintptr_t)packet))
	{
		return node;
	}

	DirectEmit_G4FastSeed(&fctx);
	for (;;)
	{
		u8 *next;
		int scan;

		if (isendprim(node))
		{
			return node;
		}
		next = nextPrim(node);
		if (!NativeGpu_IsValidOTLink((uintptr_t)next))
		{
			return node; /* the walk's tail logs it */
		}
		if ((getlen(next) != DEMIT_LEN_POLY_G4) || ((((const u32 *)next)[P_LEN] >> 24) != DEMIT_CODE_POLY_G4))
		{
			g_dbg_g4Why[4]++;
			return node;
		}
		if (*walkIterations >= 65536)
		{
			return node; /* the walk's cycle guard reports it */
		}

		GTECapture_MarkOTNode(next);
		if (NativeGpu_InAnyTagRange((uintptr_t)next) || !g_dbg_directEmit || !DirectEmit_NodeActive())
		{
			g_dbg_g4Why[5]++;
			return node;
		}

		(*walkIterations)++;
		node = next;
		s_demit.frameNodes++;
		{
#if defined(CTR_INTERNAL)
			const int g4Sampled = g_dbg_deepProf && ((((*runNodes) % PARSEPROF_G4_SAMPLE_EVERY) == 0u));
			const u64 g4Start = g4Sampled ? PARSEPROF_TICK() : 0;
#endif
			if (DirectEmit_G4FastOk(&fctx))
			{
				const u32 *fw = (const u32 *)node + P_LEN;

#if defined(CTR_INTERNAL)
				if (g_dbg_g4Check)
				{
					DirectEmit_G4CheckQuad(fw, &fctx);
				}
				else
#endif
				{
					DirectEmit_G4FastQuad(fw, &fctx);
				}
				/* The resolve's own counters, as the generic walker leaves them. */
				if (fctx.suppressed)
				{
					s_pktDepth.suppressed2d++;
				}
				else
				{
					s_pktDepth.fellBack++;
					s_pktDepth2.unkFellBack++;
				}
				scan = DEMIT_OK;
			}
			else
			{
#if defined(CTR_INTERNAL)
				s_parseProfG4Sample = g4Sampled;
#endif
				scan = DirectEmit_WalkNodeG4((const u32 *)node + P_LEN);
#if defined(CTR_INTERNAL)
				s_parseProfG4Sample = 0;
#endif
			}
#if defined(CTR_INTERNAL)
			if (g4Sampled)
			{
				s_parseProf.g4NodeTicks += PARSEPROF_TICK() - g4Start;
				s_parseProf.g4Samples++;
			}
#endif
		}
		if (scan != DEMIT_OK)
		{
			/* Unreachable for an opaque untextured G4 of the right length;
			 * counted the way TryNode would, and the node is still handled
			 * here rather than parsed twice. */
			s_demit.frameSkip[scan]++;
		}
		else
		{
			s_demit.frameElig++;
		}
		(*runNodes)++;
	}
}
#endif

/*
 * Per content-frame fold + 64-frame window report, called from ClearSplits
 * (same cadence as [OTPROF]). Printed via Platform_Log so it reaches the 3DS
 * SD log -- the [OTPROF] console-only gap is exactly what this
 * line must not repeat, PC replays and hardware need the same instrument.
 */
internal void DirectEmit_FoldFrame(void)
{
	int i;

	if (s_demit.frameNodes == 0)
	{
		return;
	}

	s_demit.winFrames++;
	s_demit.winNodes += s_demit.frameNodes;
	s_demit.winElig += s_demit.frameElig;
	s_demit.winPrims += s_demit.framePrims;
	s_demit.winTris += s_demit.frameTris;
	s_demit.winNullPrims += s_demit.frameNullPrims;
	s_demit.winEmitTris += s_demit.frameEmitTris;
	for (i = 0; i < DEMIT_SKIP_COUNT; i++)
	{
		s_demit.winSkip[i] += s_demit.frameSkip[i];
	}

	s_demit.frameNodes = 0;
	s_demit.frameElig = 0;
	s_demit.framePrims = 0;
	s_demit.frameTris = 0;
	s_demit.frameNullPrims = 0;
	s_demit.frameEmitTris = 0;
	for (i = 0; i < DEMIT_SKIP_COUNT; i++)
	{
		s_demit.frameSkip[i] = 0;
	}

	if (s_demit.winFrames < DEMIT_WINDOW_FRAMES)
	{
		return;
	}

#ifdef __3DS__
	/* N3DS_DebugLog, NOT Platform_Log: on real hardware the Platform_Log app
	 * log file never gets created (netloaded runs have no writable cwd for
	 * the relative fopen), so its lines exist nowhere pullable -- measured on
	 * first netload: Azahar had the [DEMIT] stream, the console had
	 * none. Same gap class as [OTPROF]; ctr3ds.log is the sink that works. */
	{
		char line[224];

		snprintf(line, sizeof(line), "[DEMIT] f=%lu nodes=%lu elig=%lu (%lu%%) prims=%lu tris=%lu null=%lu emit=%lu skip env=%lu poly=%lu blend=%lu fmt16=%lu mal=%lu",
		         (unsigned long)s_demit.winFrames, (unsigned long)s_demit.winNodes, (unsigned long)s_demit.winElig,
		         (unsigned long)((s_demit.winNodes != 0) ? ((s_demit.winElig * 100u) / s_demit.winNodes) : 0u), (unsigned long)s_demit.winPrims,
		         (unsigned long)s_demit.winTris, (unsigned long)s_demit.winNullPrims, (unsigned long)s_demit.winEmitTris,
		         (unsigned long)s_demit.winSkip[DEMIT_SKIP_ENV], (unsigned long)s_demit.winSkip[DEMIT_SKIP_NONPOLY],
		         (unsigned long)s_demit.winSkip[DEMIT_SKIP_BLEND], (unsigned long)s_demit.winSkip[DEMIT_SKIP_FMT16],
		         (unsigned long)s_demit.winSkip[DEMIT_SKIP_MALFORMED]);
		N3DS_DebugLog(line);
	}
#else
	Platform_LogInstrument("[DEMIT] f=%lu nodes=%lu elig=%lu (%lu%%) prims=%lu tris=%lu null=%lu emit=%lu skip env=%lu poly=%lu blend=%lu fmt16=%lu mal=%lu\n",
	             (unsigned long)s_demit.winFrames, (unsigned long)s_demit.winNodes, (unsigned long)s_demit.winElig,
	             (unsigned long)((s_demit.winNodes != 0) ? ((s_demit.winElig * 100u) / s_demit.winNodes) : 0u), (unsigned long)s_demit.winPrims,
	             (unsigned long)s_demit.winTris, (unsigned long)s_demit.winNullPrims, (unsigned long)s_demit.winEmitTris,
	             (unsigned long)s_demit.winSkip[DEMIT_SKIP_ENV], (unsigned long)s_demit.winSkip[DEMIT_SKIP_NONPOLY],
	             (unsigned long)s_demit.winSkip[DEMIT_SKIP_BLEND], (unsigned long)s_demit.winSkip[DEMIT_SKIP_FMT16],
	             (unsigned long)s_demit.winSkip[DEMIT_SKIP_MALFORMED]);
#endif

	memset(&s_demit, 0, sizeof(s_demit));
}

#endif /* defined(CTR_NATIVE) && CTR_NATIVE_DIRECT_EMIT */
