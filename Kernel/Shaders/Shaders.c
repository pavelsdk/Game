/*
        Shaders.c - module lifetime, table validation and the variant lookups
        over the generated SPIR-V database (ShadersGeneratedData.h).
*/

#include "Shaders.h"

#include <string.h>
#include <stdio.h>

#include "ShadersGeneratedData.h"

#define SHADERS_ARRAY_COUNT(A) (sizeof(A) / sizeof((A)[0]))

typedef struct ShadersState
{
        Bool Initialized;
        C8 Error[192];
} ShadersState;

static ShadersState GlobalShaders;

static void Shaders_SetError(const C8* Text)
{
        snprintf(GlobalShaders.Error, sizeof(GlobalShaders.Error), "%s", Text);
}

// Lifetime

Bool Shaders_Initialize()
{
        U32 PerShaderCounts[ShaderCount];
        U64 PreviousKey;
        U32 I;

        if (GlobalShaders.Initialized)
        {
                return true;
        }
        GlobalShaders.Error[0] = '\0';
        memset(PerShaderCounts, 0, sizeof(PerShaderCounts));
        PreviousKey = 0;
        for (I = 0; I < SHADERS_ARRAY_COUNT(ShaderVariantRecords); ++I)
        {
                const ShaderVariantRecord* Record = &ShaderVariantRecords[I];
                U64 Key = ((U64)Record->Shader << 32) | Record->Flags;
                U32 S;

                if (Record->Shader >= ShaderCount)
                {
                        Shaders_SetError("a variant record references a shader id out of range");
                        return false;
                }
                if (I > 0 && Key <= PreviousKey)
                {
                        Shaders_SetError("the variant records are not sorted by (shader, flags)");
                        return false;
                }
                if (Record->StageMask == 0
                        || (Record->StageMask & ~(((U32)1 << ShaderStageCount) - 1)) != 0
                        || (Record->StageMask != (((U32)1 << ShaderStageVertex) | ((U32)1 << ShaderStageFragment))
                                && Record->StageMask != ((U32)1 << ShaderStageCompute)))
                {
                        Shaders_SetError("a variant record has an invalid stage mask");
                        return false;
                }
                for (S = 0; S < ShaderStageCount; ++S)
                {
                        const ShaderBinary* Binary = &Record->Stages[S];

                        if ((Record->StageMask & ((U32)1 << S)) == 0)
                        {
                                continue;
                        }
                        if (Binary->Code == NULL || Binary->Size <= 0 || (Binary->Size % 4) != 0
                                || Binary->Code[0] != 0x07230203u)
                        {
                                Shaders_SetError("a variant record has a corrupt SPIR-V binary");
                                return false;
                        }
                }
                ++PerShaderCounts[Record->Shader];
                if (PerShaderCounts[Record->Shader] > SHADER_MAX_VARIANTS)
                {
                        Shaders_SetError("a shader exceeds SHADER_MAX_VARIANTS compiled variants");
                        return false;
                }
                PreviousKey = Key;
        }
        for (I = 0; I < ShaderCount; ++I)
        {
                if (PerShaderCounts[I] == 0)
                {
                        Shaders_SetError("a declared shader has no compiled variant");
                        return false;
                }
        }
        GlobalShaders.Initialized = true;
        return true;
}

void Shaders_Shutdown()
{
        GlobalShaders.Initialized = false;
        GlobalShaders.Error[0] = '\0';
}

Bool Shaders_IsInitialized()
{
        return GlobalShaders.Initialized;
}

const C8* Shaders_GetLastError()
{
        return GlobalShaders.Error;
}

// Lookups

/* Find the record of (Shader, Flags) in the table sorted by (shader, flags).
 * OutIndex receives the position inside the shader's variant run. */
static const ShaderVariantRecord* Shaders_FindRecord(U32 Shader, ShaderFlags Flags, U32* OutIndex)
{
        U32 I;
        U32 Index = 0;

        for (I = 0; I < SHADERS_ARRAY_COUNT(ShaderVariantRecords); ++I)
        {
                const ShaderVariantRecord* Record = &ShaderVariantRecords[I];

                if (Record->Shader < Shader)
                {
                        continue;
                }
                if (Record->Shader > Shader)
                {
                        break;
                }
                if (Record->Flags == Flags)
                {
                        *OutIndex = Index;
                        return Record;
                }
                ++Index;
        }
        return NULL;
}

static void Shaders_FillInfo(const ShaderVariantRecord* Record, ShaderVariantInfo* Out)
{
        U32 S;

        Out->Flags = Record->Flags;
        Out->Supported = ShaderRecordSupportedFlags[Record->Shader];
        for (S = 0; S < ShaderStageCount; ++S)
        {
                Out->Stages[S] = (Record->StageMask & ((U32)1 << S)) != 0 ? &Record->Stages[S] : NULL;
        }
}

U32 Shaders_GetShaderCount()
{
        return ShaderCount;
}

STR Shaders_GetShaderName(U32 Shader)
{
        if (Shader >= ShaderCount)
        {
                return NULL;
        }
        return ShaderRecordNames[Shader];
}

U32 Shaders_GetVariantCount(U32 Shader)
{
        U32 I;
        U32 Count = 0;

        if (Shader >= ShaderCount)
        {
                return 0;
        }
        for (I = 0; I < SHADERS_ARRAY_COUNT(ShaderVariantRecords); ++I)
        {
                if (ShaderVariantRecords[I].Shader == Shader)
                {
                        ++Count;
                }
        }
        return Count;
}

Bool Shaders_GetVariantByIndex(U32 Shader, U32 Index, ShaderVariantInfo* Out)
{
        U32 I;
        U32 Position = 0;

        if (!GlobalShaders.Initialized || Shader >= ShaderCount || Out == NULL)
        {
                return false;
        }
        for (I = 0; I < SHADERS_ARRAY_COUNT(ShaderVariantRecords); ++I)
        {
                const ShaderVariantRecord* Record = &ShaderVariantRecords[I];

                if (Record->Shader < Shader)
                {
                        continue;
                }
                if (Record->Shader > Shader)
                {
                        break;
                }
                if (Position == Index)
                {
                        Shaders_FillInfo(Record, Out);
                        return true;
                }
                ++Position;
        }
        return false;
}

Bool Shaders_GetVariant(U32 Shader, ShaderFlags Flags, ShaderVariantInfo* Out)
{
        const ShaderVariantRecord* Record;
        U32 Index = 0;

        if (!GlobalShaders.Initialized || Shader >= ShaderCount || Out == NULL)
        {
                return false;
        }
        Record = Shaders_FindRecord(Shader, Flags & ShaderRecordSupportedFlags[Shader], &Index);
        if (Record == NULL)
        {
                return false;
        }
        Shaders_FillInfo(Record, Out);
        return true;
}

U32 Shaders_ResolveVariantIndex(U32 Shader, ShaderFlags Flags)
{
        const ShaderVariantRecord* Record;
        U32 Index = 0;

        if (!GlobalShaders.Initialized || Shader >= ShaderCount)
        {
                return (U32)-1;
        }
        Record = Shaders_FindRecord(Shader, Flags & ShaderRecordSupportedFlags[Shader], &Index);
        return Record != NULL ? Index : (U32)-1;
}
