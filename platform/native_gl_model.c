/*
 * The resident models (native_model_resident.c) drawn with OpenGL / vitaGL: karts, drivers, crates, weapons.
 *
 * The meshes and one set of positions per animation frame live in GPU buffers; an instance is its matrix and one draw
 * per texture format and blend mode. They go out with the resident track (native_gl_track.c), with its shaders and its
 * depth axis. What has no mesh (lit tokens, models cut by water, the HUD's) stays a packet.
 */
#if defined(CTR_NATIVE_GL_RESIDENT) && CTR_NATIVE_GL_RESIDENT

#define GLMODEL_BUFFERS 32

global_variable struct
{
	GLuint buffer; /* 0 = free */
	u8 *mem;       /* PC: a copy, sent when it changes. Vita: the buffer itself */
	u32 bytes, dirtyLo, dirtyHi;
} s_glModelBuffers[GLMODEL_BUFFERS];

global_variable struct
{
	GLuint vertexArray;
	const void *positions, *consts; /* the streams bound */
	GLuint indexBuffer;
	int side;
	int kind; /* NativeRenderer_SetTrackCamera's model */
} s_glModel;

void *NativeGlModel_Alloc(u32 bytes)
{
	int i;

	for (i = 0; (i < GLMODEL_BUFFERS) && (s_glModelBuffers[i].buffer != 0); i++)
	{
	}
	if (i == GLMODEL_BUFFERS)
	{
		return NULL;
	}
	glGenBuffers(1, &s_glModelBuffers[i].buffer);
	glBindBuffer(GL_ARRAY_BUFFER, s_glModelBuffers[i].buffer);
	glBufferData(GL_ARRAY_BUFFER, bytes, NULL, GL_DYNAMIC_DRAW);
#ifdef __vita__
	s_glModelBuffers[i].mem = glMapBuffer(GL_ARRAY_BUFFER, GL_READ_WRITE);
#else
	s_glModelBuffers[i].mem = malloc(bytes);
#endif
	NativeRenderer_RebindVertexBuffer();
	if (s_glModelBuffers[i].mem == NULL)
	{
		glDeleteBuffers(1, &s_glModelBuffers[i].buffer);
		s_glModelBuffers[i].buffer = 0;
		return NULL;
	}
	s_glModelBuffers[i].bytes = bytes;
	s_glModelBuffers[i].dirtyLo = bytes;
	s_glModelBuffers[i].dirtyHi = 0;
	return s_glModelBuffers[i].mem;
}

/* Index of the buffer that holds p. */
internal int GlModel_Find(const void *p)
{
	int i;

	for (i = 0; i < GLMODEL_BUFFERS; i++)
	{
		if ((s_glModelBuffers[i].buffer != 0) && ((const u8 *)p >= s_glModelBuffers[i].mem) && ((const u8 *)p < (s_glModelBuffers[i].mem + s_glModelBuffers[i].bytes)))
		{
			return i;
		}
	}
	return -1;
}

void NativeGlModel_Free(void *mem)
{
	const int i = GlModel_Find(mem);

	if (i < 0)
	{
		return;
	}
#ifndef __vita__
	free(s_glModelBuffers[i].mem);
#endif
	glDeleteBuffers(1, &s_glModelBuffers[i].buffer);
	memset(&s_glModelBuffers[i], 0, sizeof(s_glModelBuffers[i]));
}

void NativeGlModel_Written(const void *p, u32 bytes)
{
	const int i = GlModel_Find(p);
	u32 at;

	if (i < 0)
	{
		return;
	}
	at = (u32)((const u8 *)p - s_glModelBuffers[i].mem);
	if (at < s_glModelBuffers[i].dirtyLo)
	{
		s_glModelBuffers[i].dirtyLo = at;
	}
	if ((at + bytes) > s_glModelBuffers[i].dirtyHi)
	{
		s_glModelBuffers[i].dirtyHi = at + bytes;
	}
}

internal void GlTrack_Unbind(void); /* native_gl_track.c */

internal void GlModel_Upload(void)
{
#ifndef __vita__
	int i;

	for (i = 0; i < GLMODEL_BUFFERS; i++)
	{
		if ((s_glModelBuffers[i].buffer != 0) && (s_glModelBuffers[i].dirtyLo < s_glModelBuffers[i].dirtyHi))
		{
			glBindBuffer(GL_ARRAY_BUFFER, s_glModelBuffers[i].buffer);
			glBufferSubData(GL_ARRAY_BUFFER, s_glModelBuffers[i].dirtyLo, s_glModelBuffers[i].dirtyHi - s_glModelBuffers[i].dirtyLo,
			                s_glModelBuffers[i].mem + s_glModelBuffers[i].dirtyLo);
			s_glModelBuffers[i].dirtyLo = s_glModelBuffers[i].bytes;
			s_glModelBuffers[i].dirtyHi = 0;
		}
	}
#endif
}

/* The buffer of p, bound as `target`, and p's place in it. */
internal const void *GlModel_Bind(GLenum target, const void *p)
{
	const int i = GlModel_Find(p);

	if ((target != GL_ELEMENT_ARRAY_BUFFER) || (s_glModel.indexBuffer != s_glModelBuffers[i].buffer))
	{
		glBindBuffer(target, s_glModelBuffers[i].buffer);
		if (target == GL_ELEMENT_ARRAY_BUFFER)
		{
			s_glModel.indexBuffer = s_glModelBuffers[i].buffer;
		}
	}
	return (const void *)((const u8 *)p - s_glModelBuffers[i].mem);
}

/* One group. blend: BlendMode. flat: every face in the instance's fade colour (the ghost's mask). */
internal void GlModel_DrawGroup(const struct NativeModelEmitInstance *inst, const struct NativeModelResGroup *grp, int blend, int flat, const float *qx, const float *qy,
                                const float *qw, float h, const float *fade)
{
	const struct NativeModelResMesh *mesh = inst->res;
	const int textured = (grp->unit >= 0) && !flat;
	const int side = grp->cullable ? (inst->sideFlip ? 2 : 1) : 0;
	const void *indices;

	NativeRenderer_UseTrackShaders(1);
	NativeRenderer_SetShaderKind((blend != BM_NONE) ? NATIVE_SHADER_BLEND
	                                                : ((!textured || (grp->unit & MODELRES_UNIT_SOLID)) ? NATIVE_SHADER_SOLID : NATIVE_SHADER_ANY));
	NativeRenderer_SetTexture(textured ? NativeRenderer_GetVRAMTexture() : NativeRenderer_GetWhiteTexture(),
	                          textured ? (TexFormat)(grp->unit & (MODELRES_UNIT_OPAQUE_TEXELS - 1)) : TF_32_BIT_RGBA);
	/* As near as the shadows, skid marks and tyres are moved (native_gte_capture.c): they come later, and a kart's own
	 * shadow must stay under it. */
	NativeRenderer_SetTrackCamera(qx, qy, qw, h, 0.0f, s_glModel.kind, (float)g_dbg_decalNearBias, fade);
	NativeRenderer_SetPSXDrawMaskSet(0);
	NativeRenderer_SetPSXTextureOutputSTP(textured);
	NativeRenderer_SetOffscreenState(&activeDrawEnv.clip, &activeDispEnv, 0);
	NativeRenderer_SetBlendMode((BlendMode)blend);
	NativeRenderer_SetPSXTextureSemiTransPass(!textured ? 0 : ((blend != BM_NONE) ? 2 : ((grp->unit & MODELRES_UNIT_OPAQUE_TEXELS) ? 1 : 0)));

	if (s_glModel.side != side)
	{
		if (side == 0)
		{
			glDisable(GL_CULL_FACE);
		}
		else
		{
			glEnable(GL_CULL_FACE);
			glFrontFace((side == 1) ? GL_CW : GL_CCW);
		}
		s_glModel.side = side;
	}
	if (s_glModel.positions != inst->resPositions)
	{
		s_glModel.positions = inst->resPositions;
		glVertexAttribPointer(a_position, 4, GL_SHORT, GL_FALSE, 8, GlModel_Bind(GL_ARRAY_BUFFER, inst->resPositions));
	}
	if (s_glModel.consts != mesh->consts)
	{
		const u8 *at = GlModel_Bind(GL_ARRAY_BUFFER, mesh->consts);

		s_glModel.consts = mesh->consts;
		glVertexAttribPointer(a_texcoord, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(struct NativeModelResConst), at + offsetof(struct NativeModelResConst, u));
		glVertexAttribPointer(a_color, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct NativeModelResConst), at + offsetof(struct NativeModelResConst, r));
		glVertexAttribPointer(a_extra, 2, GL_SHORT, GL_FALSE, sizeof(struct NativeModelResConst), at + offsetof(struct NativeModelResConst, page));
	}
	indices = GlModel_Bind(GL_ELEMENT_ARRAY_BUFFER, &mesh->indices[grp->firstIndex]);
	glDrawElements(GL_TRIANGLES, (GLsizei)grp->indexCount, GL_UNSIGNED_SHORT, indices);
}

/* Instances of the frame being walked. */
int NativeGlModel_Count(void)
{
	return (g_dbg_modelRender != 0) ? (int)s_modelEmitBuf[s_modelEmitReadIdx].instCount : 0;
}

/* The attributes on, no stream bound yet. */
internal void GlModel_Begin(void)
{
#ifndef __vita__
	if (s_glModel.vertexArray == 0)
	{
		glGenVertexArrays(1, &s_glModel.vertexArray);
	}
	glBindVertexArray(s_glModel.vertexArray);
#endif
	GlModel_Upload();
	glEnableVertexAttribArray(a_position);
	glEnableVertexAttribArray(a_texcoord);
	glEnableVertexAttribArray(a_color);
	glEnableVertexAttribArray(a_extra);
	glDisableVertexAttribArray(a_depth);
	s_glModel.positions = NULL;
	s_glModel.consts = NULL;
	s_glModel.indexBuffer = 0;
	s_glModel.side = -1;
	s_glModel.kind = 1;
}

/*
 * Every instance's opaque faces (pass 0) or see-through ones (pass 1). Inside the resident track's bracket: its
 * shaders, its attributes enabled, culling on; the caller restores the packets' state. Returns 1 if there is
 * something for pass 1.
 */
int NativeGlModel_Draw(int pass)
{
	const struct NativeModelEmitSnapshot *snap = &s_modelEmitBuf[s_modelEmitReadIdx];
	float ofsX, ofsY;
	int more = 0, g, c;
	u32 i;

	DrawEnvOffset(&ofsX, &ofsY);
	GlModel_Begin();

	for (i = 0; i < snap->instCount; i++)
	{
		const struct NativeModelEmitInstance *inst = &snap->insts[i];
		float qx[4], qy[4], qw[4], h, fade[4];

		if ((inst->res == NULL) || (inst->h == 0))
		{
			continue;
		}
		NativeModelDraw_ComposeRows(inst, qx, qy, qw, &h);
		for (c = 0; c < 4; c++)
		{
			qx[c] += ofsX * qw[c];
			qy[c] += ofsY * qw[c];
		}
		NativeModelDraw_Fade(inst, fade);

		/* The ghost darkens what is behind it before it adds itself. */
		for (g = 0; (pass == 1) && inst->ghostComposite && (g < inst->res->groupCount); g++)
		{
			const struct NativeModelResGroup *grp = &inst->res->groups[g];
			const float scale = 1.0f / (255.0f * ((grp->unit >= 0) ? 2.0f : 1.0f)); /* a textured vertex doubles its colour */
			const float mask[4] = {(float)inst->fadeR * scale, (float)inst->fadeG * scale, (float)inst->fadeB * scale, 0.0f};

			if (grp->pass == 1)
			{
				GlModel_DrawGroup(inst, grp, BM_SUBTRACT, 1, qx, qy, qw, h, mask);
			}
		}
		for (g = 0; g < inst->res->groupCount; g++)
		{
			const struct NativeModelResGroup *grp = &inst->res->groups[g];

			if (grp->pass == pass)
			{
				GlModel_DrawGroup(inst, grp, grp->blend, 0, qx, qy, qw, h, fade);
			}
			else
			{
				more |= grp->pass;
			}
		}
	}
	glFrontFace(GL_CCW);
	return more;
}

/* The sky dome: untextured, tested against the track and leaving no depth, so that what comes after it (the glow) shows. */
void NativeGlModel_DrawSky(const s16 *positions, const struct NativeModelResConst *consts, const u16 *indices, u32 indexCount, const float *qx, const float *qy,
                           const float *qw, float h)
{
	static const float s_noFade[4] = {0.0f, 0.0f, 0.0f, 1.0f};
	struct NativeModelResMesh mesh;
	struct NativeModelEmitInstance inst;
	struct NativeModelResGroup group;
	float x[4], y[4], ofsX, ofsY;
	int c;

	memset(&mesh, 0, sizeof(mesh));
	memset(&inst, 0, sizeof(inst));
	memset(&group, 0, sizeof(group));
	mesh.consts = consts;
	mesh.indices = indices;
	inst.res = &mesh;
	inst.resPositions = positions;
	group.unit = -1;
	group.indexCount = indexCount;
	DrawEnvOffset(&ofsX, &ofsY);
	for (c = 0; c < 4; c++)
	{
		x[c] = qx[c] + (ofsX * qw[c]);
		y[c] = qy[c] + (ofsY * qw[c]);
	}
	NativeRenderer_BeginResidentDepth();
	NativeRenderer_UseTrackShaders(1);
	NativeRenderer_SetStencilMode(0);
	NativeRenderer_SetupClipMode(&activeDrawEnv.clip, &activeDispEnv, 1);
	GlModel_Begin();
	s_glModel.kind = 2;
	NativeRenderer_SetBlendMode(BM_NONE);
	glDepthMask(GL_FALSE);
	GlModel_DrawGroup(&inst, &group, BM_NONE, 0, x, y, qw, h, s_noFade);
	glDepthMask(GL_TRUE);
	GlTrack_Unbind();
}

#endif
