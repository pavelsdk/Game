/*
	RendererShaders.c - exposes the embedded SPIR-V binaries of Shaders\
	through RendererShaderBinaries (see RendererInternal.h).
*/

#include "RendererInternal.h"

#include "RendererShaders.h"

const RendererShaderBinary RendererShaderBinaries[6] =
{
	{ RendererShaderGBufferVertexCode, (ISize)sizeof(RendererShaderGBufferVertexCode) },
	{ RendererShaderGBufferFragmentCode, (ISize)sizeof(RendererShaderGBufferFragmentCode) },
	{ RendererShaderClusterBinningCode, (ISize)sizeof(RendererShaderClusterBinningCode) },
	{ RendererShaderLightingCode, (ISize)sizeof(RendererShaderLightingCode) },
	{ RendererShaderCompositionVertexCode, (ISize)sizeof(RendererShaderCompositionVertexCode) },
	{ RendererShaderCompositionFragmentCode, (ISize)sizeof(RendererShaderCompositionFragmentCode) },
};
