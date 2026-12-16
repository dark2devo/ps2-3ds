/*
 * c3d_draw.c -- citro3d 1.7.1's uniforms.c and drawElements.c, ALTERED:
 * this is not the original software. The objects here take the place of
 * the library's (every symbol of the two is defined).
 *
 * Changed, for the cost of a draw (docs/ygo/perf.md):
 *   - C3D_UpdateUniforms, run for both shader stages at every draw, looks
 *     at the 96 + 4 dirty flags four at a time;
 *   - C3D_DrawElements writes its registers into the command buffer
 *     itself instead of by 15 calls of GPUCMD_Add.
 * The commands are the same.
 *
 * citro3d: Copyright (C) 2014-2018 fincs. This software is provided
 * 'as-is', without any express or implied warranty. In no event will the
 * authors be held liable for any damages arising from the use of this
 * software. Permission is granted to anyone to use this software for any
 * purpose, including commercial applications, and to alter it and
 * redistribute it freely, subject to the following restrictions:
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgment in the product documentation would be
 *    appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not
 *    be misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source
 *    distribution.
 */
#include <3ds.h>
#include <citro3d.h>
#include <stddef.h>

/* the start of the library's C3D_Context (source/internal.h) */
typedef struct {
	gxCmdQueue_s gxQueue;
	u32* cmdBuf;
	size_t cmdBufSize;
	float cmdBufUsage;
	u32 flags;
	shaderProgram_s* program;
	C3D_AttrInfo attrInfo;
	C3D_BufInfo bufInfo;
} CtxHead;
#define C3DiF_DrawUsed BIT(1)
extern u8 __C3D_Context[];
void C3Di_UpdateContext(void);

C3D_FVec C3D_FVUnif[2][C3D_FVUNIF_COUNT];
C3D_IVec C3D_IVUnif[2][C3D_IVUNIF_COUNT];
u16      C3D_BoolUnifs[2];

bool C3D_FVUnifDirty[2][C3D_FVUNIF_COUNT] __attribute__((aligned(4)));
bool C3D_IVUnifDirty[2][C3D_IVUNIF_COUNT] __attribute__((aligned(4)));
_Static_assert(sizeof(bool) == 1 && C3D_FVUNIF_COUNT % 4 == 0 && C3D_IVUNIF_COUNT == 4, "flags by words");
typedef u32 __attribute__((may_alias)) u32a;
bool C3D_BoolUnifsDirty[2];

static struct
{
	bool dirty;
	int count;
	float24Uniform_s* data;
} C3Di_ShaderFVecData[2];

static bool C3Di_FVUnifEverDirty[2][C3D_FVUNIF_COUNT];
static bool C3Di_IVUnifEverDirty[2][C3D_IVUNIF_COUNT];

void C3D_UpdateUniforms(GPU_SHADER_TYPE type)
{
	int offset = type == GPU_GEOMETRY_SHADER ? (GPUREG_GSH_BOOLUNIFORM-GPUREG_VSH_BOOLUNIFORM) : 0;
	int i = 0;

	// Update FVec uniforms that come from shader constants
	if (C3Di_ShaderFVecData[type].dirty)
	{
		while (i < C3Di_ShaderFVecData[type].count)
		{
			float24Uniform_s* u = &C3Di_ShaderFVecData[type].data[i++];
			GPUCMD_AddIncrementalWrites(GPUREG_VSH_FLOATUNIFORM_CONFIG+offset, (u32*)u, 4);
			C3D_FVUnifDirty[type][u->id] = false;
		}
		C3Di_ShaderFVecData[type].dirty = false;
		i = 0;
	}

	// Update FVec uniforms
	while (i < C3D_FVUNIF_COUNT)
	{
		if (!(i & 3) && !*(const u32a*)&C3D_FVUnifDirty[type][i])
		{
			i += 4;
			continue;
		}
		if (!C3D_FVUnifDirty[type][i])
		{
			i ++;
			continue;
		}

		// Find the number of consecutive dirty uniforms
		int j;
		for (j = i; j < C3D_FVUNIF_COUNT && C3D_FVUnifDirty[type][j]; j ++);

		// Upload the uniforms
		GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG+offset, 0x80000000|i);
		GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA+offset, (u32*)&C3D_FVUnif[type][i], (j-i)*4);

		// Clear the dirty flag
		int k;
		for (k = i; k < j; k ++)
		{
			C3D_FVUnifDirty[type][k] = false;
			C3Di_FVUnifEverDirty[type][k] = true;
		}

		// Advance
		i = j;
	}

	// Update IVec uniforms
	if (*(const u32a*)C3D_IVUnifDirty[type])
	for (i = 0; i < C3D_IVUNIF_COUNT; i ++)
	{
		if (!C3D_IVUnifDirty[type][i]) continue;

		GPUCMD_AddWrite(GPUREG_VSH_INTUNIFORM_I0+offset+i, C3D_IVUnif[type][i]);
		C3D_IVUnifDirty[type][i] = false;
		C3Di_IVUnifEverDirty[type][i] = false;
	}

	// Update bool uniforms
	if (C3D_BoolUnifsDirty[type])
	{
		GPUCMD_AddWrite(GPUREG_VSH_BOOLUNIFORM+offset, 0x7FFF0000 | C3D_BoolUnifs[type]);
		C3D_BoolUnifsDirty[type] = false;
	}
}

void C3Di_DirtyUniforms(GPU_SHADER_TYPE type)
{
	int i;
	C3D_BoolUnifsDirty[type] = true;
	if (C3Di_ShaderFVecData[type].count)
		C3Di_ShaderFVecData[type].dirty = true;
	for (i = 0; i < C3D_FVUNIF_COUNT; i ++)
		C3D_FVUnifDirty[type][i] = C3D_FVUnifDirty[type][i] || C3Di_FVUnifEverDirty[type][i];
	for (i = 0; i < C3D_IVUNIF_COUNT; i ++)
		C3D_IVUnifDirty[type][i] = C3D_IVUnifDirty[type][i] || C3Di_IVUnifEverDirty[type][i];
}

void C3Di_LoadShaderUniforms(shaderInstance_s* si)
{
	GPU_SHADER_TYPE type = si->dvle->type;
	if (si->boolUniformMask)
	{
		C3D_BoolUnifs[type] &= ~si->boolUniformMask;
		C3D_BoolUnifs[type] |= si->boolUniforms;
	}

	if (type == GPU_GEOMETRY_SHADER)
		C3D_BoolUnifs[type] &= ~BIT(15);
	C3D_BoolUnifsDirty[type] = true;

	if (si->intUniformMask)
	{
		int i;
		for (i = 0; i < 4; i ++)
		{
			if (si->intUniformMask & BIT(i))
			{
				C3D_IVUnif[type][i] = si->intUniforms[i];
				C3D_IVUnifDirty[type][i] = true;
			}
		}
	}
	C3Di_ShaderFVecData[type].dirty = true;
	C3Di_ShaderFVecData[type].count = si->numFloat24Uniforms;
	C3Di_ShaderFVecData[type].data = si->float24Uniforms;
}

void C3Di_ClearShaderUniforms(GPU_SHADER_TYPE type)
{
	C3Di_ShaderFVecData[type].dirty = false;
	C3Di_ShaderFVecData[type].count = 0;
	C3Di_ShaderFVecData[type].data = NULL;
}

void C3D_DrawElements(GPU_Primitive_t primitive, int count, int type, const void* indices)
{
	CtxHead* ctx = (CtxHead*)(void*)__C3D_Context;
	u32 pa = osConvertVirtToPhys(indices);
	u32 base = ctx->bufInfo.base_paddr;
	if (pa < base) return;

	C3Di_UpdateContext();

	if (!gpuCmdBuf || gpuCmdBufOffset + 2 * 15 > gpuCmdBufSize)
		svcBreak(USERBREAK_PANIC); /* as GPUCMD_Add */
	u32* p = gpuCmdBuf + gpuCmdBufOffset;
#define W(reg, mask, val) (p[0] = (u32)(val), p[1] = GPUCMD_HEADER(0, mask, reg), p += 2)

	// Set primitive type
	W(GPUREG_PRIMITIVE_CONFIG, 2, primitive != GPU_TRIANGLES ? primitive : GPU_GEOMETRY_PRIM);
	// Start a new primitive (breaks off a triangle strip/fan)
	W(GPUREG_RESTART_PRIMITIVE, 0xF, 1);
	// Configure the index buffer
	W(GPUREG_INDEXBUFFER_CONFIG, 0xF, (pa - base) | (type << 31));
	// Number of vertices
	W(GPUREG_NUMVERTICES, 0xF, count);
	// First vertex
	W(GPUREG_VERTEX_OFFSET, 0xF, 0);
	// Enable triangle element drawing mode if necessary
	if (primitive == GPU_TRIANGLES)
	{
		W(GPUREG_GEOSTAGE_CONFIG, 2, 0x100);
		W(GPUREG_GEOSTAGE_CONFIG2, 2, 0x100);
	}
	// Enable drawing mode
	W(GPUREG_START_DRAW_FUNC0, 1, 0);
	// Trigger element drawing
	W(GPUREG_DRAWELEMENTS, 0xF, 1);
	// Go back to configuration mode
	W(GPUREG_START_DRAW_FUNC0, 1, 1);
	// Disable triangle element drawing mode if necessary
	if (primitive == GPU_TRIANGLES)
	{
		W(GPUREG_GEOSTAGE_CONFIG, 2, 0);
		W(GPUREG_GEOSTAGE_CONFIG2, 2, 0);
	}
	// Clear the post-vertex cache
	W(GPUREG_VTX_FUNC, 0xF, 1);
	W(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);
	W(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);

	gpuCmdBufOffset = (u32)(p - gpuCmdBuf);
	ctx->flags |= C3DiF_DrawUsed;
}
