/*
        AssetGltf.c - the glTF 2.0 importer behind the asset module: parses the
        JSON scene, reads the external buffers, decodes the accessors and
        converts meshes, materials, node instances and point lights into a map
        builder written as the engine .pmap beside the source.
*/

#include "AssetInternal.h"
#include "../ThirdParty/Json/json.h"

#include <stdarg.h>

// glTF accessor component types (spec 2.0).
enum
{
        AssetGltfComponentByte = 5120,
        AssetGltfComponentUnsignedByte = 5121,
        AssetGltfComponentShort = 5122,
        AssetGltfComponentUnsignedShort = 5123,
        AssetGltfComponentUnsignedInt = 5125,
        AssetGltfComponentFloat = 5126
};

// Node graph depth guard (a malformed graph must not overflow the stack).
#define ASSET_GLTF_MAX_DEPTH 64

// Radius of a KHR_lights_punctual point light that carries no range.
#define ASSET_GLTF_LIGHT_RANGE 16.0f

/* Import context of one AssetGltfImport call: the parsed JSON, the loaded
* buffers, the builder and the glTF index to builder index tables. */

typedef struct AssetGltfContext
{
        C8 Directory[ASSET_MAX_STRING]; // source directory with the trailing separator, "" when none
        C8* Json; // the .gltf / .glb file image
        ISize JsonSize;
        C8* GlbJson; // the NUL-terminated JSON chunk copy of a .glb, NULL for .gltf
        U8* GlbBin; // the BIN chunk of a .glb, points into Json (not owned), NULL when none
        ISize GlbBinSize;
        struct json_value_s* Root; // the parsed DOM, one module gp allocation
        C8* Error; // the caller's error buffer
        ISize ErrorCap;
        MapBuilder* Builder;
        struct json_value_s* Accessors;
        struct json_value_s* BufferViews;
        struct json_value_s* Meshes;
        struct json_value_s* Materials;
        struct json_value_s* Textures;
        struct json_value_s* Images;
        Bool* ImageExtracted; // per image: the embedded image was already written to a cache file
        U32 ImageExtractedCount;
        C8 ImageCacheRoot[ASSET_MAX_STRING]; // the "<cache>.img<n>.<ext>" root of extracted embedded images
        struct json_value_s* Nodes;
        struct json_value_s* Lights; // KHR_lights_punctual lights array
        U8** Buffers; // loaded buffer file images
        Bool* BufferEmbedded; // per buffer: points into GlbBin, not owned by the import
        ISize* BufferSizes; // the glTF byteLength of each buffer
        U32 BufferCount;
        U32* MaterialMap; // glTF material index to builder material index
        U32 MaterialMapCount;
        U32 DefaultMaterial; // builder material of primitives without one
        U32* PrimitiveIds; // builder mesh index per primitive, mesh major
        U32 PrimitiveIdCount;
        U32 PrimitiveIdCapacity;
        U32* MeshFirst; // first PrimitiveIds entry per glTF mesh
        U32* MeshPrimitives; // primitive count per glTF mesh
        U32 MeshTotal;
} AssetGltfContext;

// URI helpers

/* One hex nibble of an ascii character, -1 when it is not one. */
static I32 AssetGltfHexNibble(C8 C)
{
        if (C >= '0' && C <= '9')
        {
                return C - '0';
        }
        if (C >= 'a' && C <= 'f')
        {
                return C - 'a' + 10;
        }
        if (C >= 'A' && C <= 'F')
        {
                return C - 'A' + 10;
        }
        return -1;
}

/* Percent-decode a glTF uri in place ("My%20Tex.png" becomes "My Tex.png",
* '+' stays '+': only %XX escapes are defined by the glTF spec). Returns the
* decoded length. */
static ISize AssetGltfDecodePercent(C8* Text)
{
        ISize Read = 0;
        ISize Write = 0;

        while (Text[Read] != '\0')
        {
                if (Text[Read] == '%')
                {
                        I32 High = AssetGltfHexNibble(Text[Read + 1]);
                        I32 Low = High >= 0 ? AssetGltfHexNibble(Text[Read + 2]) : -1;

                        if (High >= 0 && Low >= 0)
                        {
                                Text[Write] = (C8)(High * 16 + Low);
                                Read += 3;
                                ++Write;
                                continue;
                        }
                }
                Text[Write] = Text[Read];
                ++Read;
                ++Write;
        }
        Text[Write] = '\0';
        return Write;
}

/* One base64 digit, -1 when the character is not one. */
static I32 AssetGltfBase64Nibble(C8 C)
{
        if (C >= 'A' && C <= 'Z')
        {
                return C - 'A';
        }
        if (C >= 'a' && C <= 'z')
        {
                return C - 'a' + 26;
        }
        if (C >= '0' && C <= '9')
        {
                return C - '0' + 52;
        }
        if (C == '+')
        {
                return 62;
        }
        if (C == '/')
        {
                return 63;
        }
        return -1;
}

/* Decode a base64 payload into one module gp allocation. Returns NULL on a
* bad character or when the allocation fails; the trailing '=' padding is
* optional. */
static U8* AssetGltfDecodeBase64(const C8* Text, ISize* OutSize)
{
        ISize Length = 0;
        ISize Size;
        U8* Out;
        ISize Read = 0;
        ISize Write = 0;
        U32 Accumulated = 0;
        U32 Bits = 0;

        while (Text[Length] != '\0')
        {
                ++Length;
        }
        while (Length > 0 && Text[Length - 1] == '=')
        {
                --Length; // the padding is not part of the payload
        }
        Size = Length / 4 * 3 + (Length % 4 == 2 ? 1 : (Length % 4 == 3 ? 2 : 0));
        if (Size == 0)
        {
                *OutSize = 0;
                return NULL;
        }
        Out = (U8*)MemoryGp_Alloc(AssetInternal_Gp(), Size, MemoryTagAssets);
        if (Out == NULL)
        {
                return NULL;
        }
        while (Read < Length)
        {
                I32 Nibble = AssetGltfBase64Nibble(Text[Read]);

                if (Nibble < 0)
                {
                        MemoryGp_Free(AssetInternal_Gp(), Out);
                        return NULL;
                }
                Accumulated = (Accumulated << 6) | (U32)Nibble;
                Bits += 6;
                ++Read;
                while (Bits >= 8)
                {
                        Out[Write] = (U8)(Accumulated >> (Bits - 8));
                        Bits -= 8;
                        Accumulated &= (1u << Bits) - 1;
                        ++Write;
                }
        }
        *OutSize = Write;
        return Out;
}

// Error and JSON helpers

/* Format into the caller's error buffer; only the first error of an import
* is kept (later ones are usually just cascades of the first). */

static void AssetGltfError(AssetGltfContext* Import, const C8* Format, ...)
{
        va_list Arguments;

        if (Import->Error == NULL || Import->ErrorCap <= 0 || Import->Error[0] != '\0')
        {
                return;
        }
        va_start(Arguments, Format);
        vsnprintf(Import->Error, (USize)Import->ErrorCap, Format, Arguments);
        va_end(Arguments);
}

static struct json_value_s* AssetGltfField(struct json_value_s* Object, const C8* Name)
{
        struct json_object_s* JsonObject;
        struct json_object_element_s* Element;

        if (Object == NULL)
        {
                return NULL;
        }
        JsonObject = json_value_as_object(Object);
        if (JsonObject == NULL)
        {
                return NULL;
        }
        for (Element = JsonObject->start; Element != NULL; Element = Element->next)
        {
                if (strcmp(Element->name->string, Name) == 0)
                {
                        return Element->value;
                }
        }
        return NULL;
}

static U32 AssetGltfArrayLength(struct json_value_s* Array)
{
        struct json_array_s* JsonArray;

        if (Array == NULL)
        {
                return 0;
        }
        JsonArray = json_value_as_array(Array);
        return JsonArray != NULL ? (U32)JsonArray->length : 0;
}

static struct json_value_s* AssetGltfArrayAt(struct json_value_s* Array, U32 Index)
{
        struct json_array_s* JsonArray;
        struct json_array_element_s* Element;

        if (Array == NULL)
        {
                return NULL;
        }
        JsonArray = json_value_as_array(Array);
        if (JsonArray == NULL || Index >= (U32)JsonArray->length)
        {
                return NULL;
        }
        Element = JsonArray->start;
        while (Index > 0 && Element != NULL)
        {
                Element = Element->next;
                --Index;
        }
        return Element != NULL ? Element->value : NULL;
}

static Bool AssetGltfNumber(struct json_value_s* Value, F64* Out)
{
        struct json_number_s* Number;

        if (Value == NULL)
        {
                return false;
        }
        Number = json_value_as_number(Value);
        if (Number == NULL)
        {
                return false;
        }
        *Out = strtod(Number->number, NULL);
        return isfinite(*Out); // NaN / inf coordinates poison every transform
}

/* Element Index of an integer array value (a node index list); -1 when the
* entry is missing or not a number. */

static I64 AssetGltfElementInteger(struct json_value_s* Array, U32 Index)
{
        F64 Value;

        if (!AssetGltfNumber(AssetGltfArrayAt(Array, Index), &Value))
        {
                return -1;
        }
        return (I64)Value;
}

static F64 AssetGltfNumberOr(struct json_value_s* Object, const C8* Name, F64 Default)
{
        F64 Value;

        if (AssetGltfNumber(AssetGltfField(Object, Name), &Value))
        {
                return Value;
        }
        return Default;
}

static I64 AssetGltfIntegerOr(struct json_value_s* Object, const C8* Name, I64 Default)
{
        F64 Value;

        if (AssetGltfNumber(AssetGltfField(Object, Name), &Value))
        {
                return (I64)Value;
        }
        return Default;
}

static const C8* AssetGltfTextOr(struct json_value_s* Object, const C8* Name, const C8* Default)
{
        struct json_value_s* Value;
        struct json_string_s* String;

        Value = AssetGltfField(Object, Name);
        String = Value != NULL ? json_value_as_string(Value) : NULL;
        return String != NULL ? String->string : Default;
}

static Bool AssetGltfBooleanOr(struct json_value_s* Object, const C8* Name, Bool Default)
{
        struct json_value_s* Value;

        Value = AssetGltfField(Object, Name);
        if (Value == NULL)
        {
                return Default;
        }
        if (json_value_is_true(Value) != 0)
        {
                return true;
        }
        if (json_value_is_false(Value) != 0)
        {
                return false;
        }
        return Default;
}

/* Read exactly Count numbers of an array value into Out. */

static Bool AssetGltfNumberArray(struct json_value_s* Array, F64* Out, U32 Count)
{
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (!AssetGltfNumber(AssetGltfArrayAt(Array, I), &Out[I]))
                {
                        return false;
                }
        }
        return true;
}

static void* AssetGltfJsonAlloc(void* User, size_t Size)
{
        return MemoryGp_Alloc((MemoryGp*)User, (ISize)Size, MemoryTagAssets);
}

// Column major math (the engine matrix layout)

static void AssetGltfMultiply(F32 Out[16], const F32 A[16], const F32 B[16])
{
        F32 Result[16];
        U32 Column;
        U32 Row;
        U32 K;

        for (Column = 0; Column < 4; ++Column)
        {
                for (Row = 0; Row < 4; ++Row)
                {
                        F32 Sum = 0.0f;

                        for (K = 0; K < 4; ++K)
                        {
                                Sum += A[K * 4 + Row] * B[Column * 4 + K];
                        }
                        Result[Column * 4 + Row] = Sum;
                }
        }
        memcpy(Out, Result, sizeof(Result));
}

/* Rotation of a glTF xyzw quaternion as the three column vectors of the
* right handed column major matrix. */

static void AssetGltfQuaternion(F32 Out[16], F32 X, F32 Y, F32 Z, F32 W)
{
        F64 XX = (F64)X * (F64)X;
        F64 YY = (F64)Y * (F64)Y;
        F64 ZZ = (F64)Z * (F64)Z;
        F64 XY = (F64)X * (F64)Y;
        F64 XZ = (F64)X * (F64)Z;
        F64 YZ = (F64)Y * (F64)Z;
        F64 XW = (F64)X * (F64)W;
        F64 YW = (F64)Y * (F64)W;
        F64 ZW = (F64)Z * (F64)W;

        memset(Out, 0, 16 * sizeof(F32));
        Out[0] = (F32)(1.0 - 2.0 * (YY + ZZ));
        Out[1] = (F32)(2.0 * (XY + ZW));
        Out[2] = (F32)(2.0 * (XZ - YW));
        Out[4] = (F32)(2.0 * (XY - ZW));
        Out[5] = (F32)(1.0 - 2.0 * (XX + ZZ));
        Out[6] = (F32)(2.0 * (YZ + XW));
        Out[8] = (F32)(2.0 * (XZ + YW));
        Out[9] = (F32)(2.0 * (YZ - XW));
        Out[10] = (F32)(1.0 - 2.0 * (XX + YY));
        Out[15] = 1.0f;
}

// Buffers and accessors

/* Load every buffer of the glTF: external files, data: uris (base64) and the
* BIN chunk of a .glb (buffer 0 without a uri). */

static Bool AssetGltfLoadBuffers(AssetGltfContext* Import, struct json_value_s* Buffers)
{
        U32 Count = AssetGltfArrayLength(Buffers);
        U32 I;

        if (Count == 0)
        {
                return true;
        }
        Import->Buffers = (U8**)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Count * sizeof(U8*), MemoryTagAssets);
        Import->BufferSizes = (ISize*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Count * sizeof(ISize), MemoryTagAssets);
        Import->BufferEmbedded = (Bool*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Count * sizeof(Bool), MemoryTagAssets);
        if (Import->Buffers == NULL || Import->BufferSizes == NULL || Import->BufferEmbedded == NULL)
        {
                return false;
        }
        memset(Import->Buffers, 0, (USize)Count * sizeof(U8*));
        memset(Import->BufferEmbedded, 0, (USize)Count * sizeof(Bool));
        Import->BufferCount = Count;
        for (I = 0; I < Count; ++I)
        {
                struct json_value_s* Buffer = AssetGltfArrayAt(Buffers, I);
                const C8* Uri = AssetGltfTextOr(Buffer, "uri", NULL);
                I64 ByteLength = AssetGltfIntegerOr(Buffer, "byteLength", 0);
                C8 Path[ASSET_MAX_STRING];
                ISize Size = 0;
                void* Data = NULL;

                if (ByteLength < 0)
                {
                        AssetGltfError(Import, "buffer %u has a negative byteLength", I);
                        return false;
                }
                if (Uri == NULL || Uri[0] == '\0')
                {
                        if (I == 0 && Import->GlbBin != NULL)
                        {
                                // the BIN chunk of the .glb container is buffer 0
                                Import->Buffers[0] = Import->GlbBin;
                                Import->BufferSizes[0] = Import->GlbBinSize < (ISize)ByteLength ? Import->GlbBinSize : (ISize)ByteLength;
                                Import->BufferEmbedded[0] = true;
                                continue;
                        }
                        AssetGltfError(Import, "buffer %u has no uri (only the embedded .glb buffer is supported)", I);
                        return false;
                }
                if (Uri[0] == 'd' && Uri[1] == 'a' && Uri[2] == 't' && Uri[3] == 'a' && Uri[4] == ':')
                {
                        const C8* Comma = Uri;

                        while (*Comma != '\0' && *Comma != ',')
                        {
                                ++Comma;
                        }
                        if (*Comma != ',')
                        {
                                AssetGltfError(Import, "buffer %u has a malformed data: uri", I);
                                return false;
                        }
                        Data = AssetGltfDecodeBase64(Comma + 1, &Size);
                        if (Data == NULL)
                        {
                                AssetGltfError(Import, "buffer %u has a malformed base64 data: uri", I);
                                return false;
                        }
                }
                else
                {
                        C8 Decoded[ASSET_MAX_STRING];

                        snprintf(Decoded, sizeof(Decoded), "%s", Uri);
                        AssetGltfDecodePercent(Decoded);
                        if (Decoded[0] == '\0')
                        {
                                AssetGltfError(Import, "buffer %u has an empty uri", I);
                                return false;
                        }
                        if (FileSystem_PathJoin(Path, sizeof(Path), Import->Directory, Decoded) < 0)
                        {
                                AssetGltfError(Import, "buffer %u path is too long", I);
                                return false;
                        }
                        if (!FileSystem_ReadFile(AssetInternal_Gp(), Path, &Size, &Data, MemoryTagAssets) || Data == NULL)
                        {
                                AssetGltfError(Import, "buffer file '%s' is missing or unreadable", Path);
                                return false;
                        }
                }
                if (Size < (ISize)ByteLength)
                {
                        AssetGltfError(Import, "buffer %u is %lld bytes, the glTF needs %lld", I, (long long)Size, (long long)ByteLength);
                        MemoryGp_Free(AssetInternal_Gp(), Data);
                        return false;
                }
                Import->Buffers[I] = (U8*)Data;
                Import->BufferSizes[I] = (ISize)ByteLength;
        }
        return true;
}

/* One decoded accessor: element 0 pointer plus layout, bounds checked against
* the buffer file image. */

typedef struct AssetGltfAccessor
{
        const U8* Data;
        U32 Count;
        U32 Components;
        U32 ComponentType;
        U32 ComponentSize;
        U32 Stride;
        Bool Normalized;
} AssetGltfAccessor;

static Bool AssetGltfDescribeAccessor(AssetGltfContext* Import, I64 Index, AssetGltfAccessor* Out)
{
        struct json_value_s* Accessor;
        struct json_value_s* BufferView;
        const C8* Type;
        I64 BufferIndex;
        I64 ViewBuffer;
        I64 ByteOffset;
        I64 ViewOffset;
        I64 ViewLength;
        I64 ByteStride;
        U32 ComponentSize;
        U32 TightBytes;
        U64 Start;
        U64 Total;

        memset(Out, 0, sizeof(*Out));
        if (Index < 0)
        {
                return false;
        }
        Accessor = AssetGltfArrayAt(Import->Accessors, (U32)Index);
        if (Accessor == NULL)
        {
                AssetGltfError(Import, "accessor %lld is out of range", (long long)Index);
                return false;
        }
        if (AssetGltfField(Accessor, "sparse") != NULL)
        {
                AssetGltfError(Import, "accessor %lld is sparse (sparse accessors are not supported)", (long long)Index);
                return false;
        }
        Type = AssetGltfTextOr(Accessor, "type", NULL);
        if (Type == NULL)
        {
                AssetGltfError(Import, "accessor %lld has no type", (long long)Index);
                return false;
        }
        if (strcmp(Type, "SCALAR") == 0)
        {
                Out->Components = 1;
        }
        else if (strcmp(Type, "VEC2") == 0)
        {
                Out->Components = 2;
        }
        else if (strcmp(Type, "VEC3") == 0)
        {
                Out->Components = 3;
        }
        else if (strcmp(Type, "VEC4") == 0)
        {
                Out->Components = 4;
        }
        else
        {
                AssetGltfError(Import, "accessor %lld has type '%s' (matrix accessors are not supported)", (long long)Index, Type);
                return false;
        }
        Out->ComponentType = (U32)AssetGltfIntegerOr(Accessor, "componentType", 0);
        switch (Out->ComponentType)
        {
        case AssetGltfComponentByte:
        case AssetGltfComponentUnsignedByte:
                ComponentSize = 1;
                break;
        case AssetGltfComponentShort:
        case AssetGltfComponentUnsignedShort:
                ComponentSize = 2;
                break;
        case AssetGltfComponentUnsignedInt:
        case AssetGltfComponentFloat:
                ComponentSize = 4;
                break;
        default:
                AssetGltfError(Import, "accessor %lld has unknown componentType %u", (long long)Index, Out->ComponentType);
                return false;
        }
        Out->ComponentSize = ComponentSize;
        Out->Count = (U32)AssetGltfIntegerOr(Accessor, "count", 0);
        Out->Normalized = AssetGltfBooleanOr(Accessor, "normalized", false);
        TightBytes = Out->Components * ComponentSize;
        BufferIndex = AssetGltfIntegerOr(Accessor, "bufferView", -1);
        ByteOffset = AssetGltfIntegerOr(Accessor, "byteOffset", 0);
        if (BufferIndex < 0)
        {
                // only sparse accessors may omit the buffer view; rejected above
                AssetGltfError(Import, "accessor %lld has no bufferView", (long long)Index);
                return false;
        }
        BufferView = AssetGltfArrayAt(Import->BufferViews, (U32)BufferIndex);
        if (BufferView == NULL)
        {
                AssetGltfError(Import, "accessor %lld references bufferView %lld out of range", (long long)Index, (long long)BufferIndex);
                return false;
        }
        ViewBuffer = AssetGltfIntegerOr(BufferView, "buffer", -1);
        if (ViewBuffer < 0 || (U32)ViewBuffer >= Import->BufferCount || Import->Buffers[ViewBuffer] == NULL)
        {
                AssetGltfError(Import, "accessor %lld references bufferView %lld of buffer %lld out of range",
                        (long long)Index, (long long)BufferIndex, (long long)ViewBuffer);
                return false;
        }
        ViewOffset = AssetGltfIntegerOr(BufferView, "byteOffset", 0);
        ViewLength = AssetGltfIntegerOr(BufferView, "byteLength", 0);
        ByteStride = AssetGltfIntegerOr(BufferView, "byteStride", 0);
        if (ViewOffset < 0 || ViewLength < 0 || ByteOffset < 0 || ByteStride < 0)
        {
                AssetGltfError(Import, "accessor %lld has negative buffer view values", (long long)Index);
                return false;
        }
        Out->Stride = ByteStride > 0 ? (U32)ByteStride : TightBytes;
        if (Out->Stride < TightBytes)
        {
                AssetGltfError(Import, "accessor %lld bufferView stride %lld is below the element size", (long long)Index, (long long)ByteStride);
                return false;
        }
        Start = (U64)ViewOffset + (U64)ByteOffset;
        if (Start > (U64)Import->BufferSizes[ViewBuffer])
        {
                AssetGltfError(Import, "accessor %lld starts past the end of the buffer", (long long)Index);
                return false;
        }
        if (Out->Count == 0)
        {
                Out->Data = Import->Buffers[ViewBuffer] + Start;
                return true;
        }
        Total = (U64)(Out->Count - 1) * (U64)Out->Stride + TightBytes;
        if (Total > (U64)Import->BufferSizes[ViewBuffer] - Start)
        {
                AssetGltfError(Import, "accessor %lld runs past the end of the buffer", (long long)Index);
                return false;
        }
        Out->Data = Import->Buffers[ViewBuffer] + Start;
        return true;
}

/* One scalar of an accessor element (normalized when the accessor says so). */

static F32 AssetGltfMax(F64 A, F64 B)
{
        return (F32)(A > B ? A : B);
}

static F32 AssetGltfScalar(const AssetGltfAccessor* Accessor, U32 Element, U32 Component)
{
        const U8* At = Accessor->Data + (U64)Element * Accessor->Stride + (U64)Component * Accessor->ComponentSize;
        F32 Value = 0.0f;

        switch (Accessor->ComponentType)
        {
        case AssetGltfComponentFloat:
                memcpy(&Value, At, sizeof(Value));
                return Value;
        case AssetGltfComponentUnsignedInt:
        {
                U32 Raw;

                memcpy(&Raw, At, sizeof(Raw));
                return Accessor->Normalized ? (F32)((F64)Raw / 4294967295.0) : (F32)Raw;
        }
        case AssetGltfComponentUnsignedShort:
        {
                U16 Raw;

                memcpy(&Raw, At, sizeof(Raw));
                return Accessor->Normalized ? (F32)((F64)Raw / 65535.0) : (F32)Raw;
        }
        case AssetGltfComponentShort:
        {
                I16 Raw;

                memcpy(&Raw, At, sizeof(Raw));
                return Accessor->Normalized ? (F32)AssetGltfMax((F64)Raw / 32767.0, -1.0) : (F32)Raw;
        }
        case AssetGltfComponentUnsignedByte:
        {
                U8 Raw;

                memcpy(&Raw, At, sizeof(Raw));
                return Accessor->Normalized ? (F32)((F64)Raw / 255.0) : (F32)Raw;
        }
        case AssetGltfComponentByte:
        {
                I8 Raw;

                memcpy(&Raw, At, sizeof(Raw));
                return Accessor->Normalized ? (F32)AssetGltfMax((F64)Raw / 127.0, -1.0) : (F32)Raw;
        }
        default:
                return 0.0f;
        }
}

// Materials

static F64 AssetGltfClamp01(F64 Value)
{
        if (Value < 0.0)
        {
                return 0.0;
        }
        if (Value > 1.0)
        {
                return 1.0;
        }
        return Value;
}

/* File extension of a glTF image mimeType ("png" / "jpg"), "" when unknown. */
static const C8* AssetGltfImageExtension(const C8* MimeType)
{
        if (MimeType == NULL)
        {
                return "";
        }
        if (strcmp(MimeType, "image/png") == 0)
        {
                return "png";
        }
        if (strcmp(MimeType, "image/jpeg") == 0)
        {
                return "jpg";
        }
        return "";
}

/* Build the "<cache>.img<n>.<ext>" path of one extracted image. Returns
 * false when it does not fit. */
static Bool AssetGltfImagePath(AssetGltfContext* Import, U32 ImageIndex, const C8* Extension, C8* Out, U32 Cap)
{
        if (snprintf(Out, Cap, "%s.img%u%s%s", Import->ImageCacheRoot, ImageIndex,
                        Extension[0] != '\0' ? "." : "", Extension) < 0 || (ISize)strlen(Out) >= (ISize)Cap)
        {
                AssetGltfError(Import, "image %u cache path is too long", ImageIndex);
                return false;
        }
        return true;
}

/* Write one embedded image (a data: uri payload or a buffer view slice) to
 * the "<cache>.img<n>.<ext>" file beside the engine map, so the material
 * texture paths of the .pmap point at real files and the streaming system
 * can decode them like any other. Returns false on a bad slice or an I/O
 * error. */
static Bool AssetGltfExtractImage(AssetGltfContext* Import, U32 ImageIndex, const U8* Data, ISize Size, const C8* Extension, C8* Out, U32 Cap)
{
        if (!AssetGltfImagePath(Import, ImageIndex, Extension, Out, Cap))
        {
                return false;
        }
        if (!FileSystem_WriteFile(Out, Data, Size))
        {
                AssetGltfError(Import, "image %u could not be written to '%s'", ImageIndex, Out);
                return false;
        }
        return true;
}

/* Texture file path of one glTF texture reference (the object that carries the
* "index" of a texture, e.g. baseColorTexture) resolved through the textures
* and images tables. File uris are percent-decoded; embedded images (data:
* uris and buffer view slices) are extracted to cache files beside the engine
* map. Returns false with an error when the chain is broken. */

static Bool AssetGltfTexturePath(AssetGltfContext* Import, struct json_value_s* TextureReference, C8* Out, U32 Cap)
{
        struct json_value_s* Texture;
        struct json_value_s* Image;
        I64 TextureIndex;
        I64 ImageIndex;
        const C8* Uri;

        Out[0] = '\0';
        if (TextureReference == NULL)
        {
                return true;
        }
        TextureIndex = AssetGltfIntegerOr(TextureReference, "index", -1);
        if (TextureIndex < 0)
        {
                // a texture reference without an index leaves the path empty
                return true;
        }
        Texture = AssetGltfArrayAt(Import->Textures, (U32)TextureIndex);
        if (Texture == NULL)
        {
                AssetGltfError(Import, "texture %lld is out of range", (long long)TextureIndex);
                return false;
        }
        ImageIndex = AssetGltfIntegerOr(Texture, "source", -1);
        Image = AssetGltfArrayAt(Import->Images, (U32)(ImageIndex >= 0 ? ImageIndex : 0));
        if (ImageIndex < 0 || Image == NULL)
        {
                AssetGltfError(Import, "texture %lld has no image", (long long)TextureIndex);
                return false;
        }
        if (AssetGltfField(Image, "bufferView") != NULL)
        {
                // the image bytes live in a buffer view slice
                I64 ViewIndex = AssetGltfIntegerOr(Image, "bufferView", -1);
                struct json_value_s* BufferView = AssetGltfArrayAt(Import->BufferViews, (U32)(ViewIndex >= 0 ? ViewIndex : 0));
                const C8* Extension = AssetGltfImageExtension(AssetGltfTextOr(Image, "mimeType", NULL));
                I64 ViewBuffer;
                I64 ViewOffset;
                I64 ViewLength;

                if (ViewIndex < 0 || BufferView == NULL)
                {
                        AssetGltfError(Import, "image of texture %lld references a bufferView out of range", (long long)TextureIndex);
                        return false;
                }
                ViewBuffer = AssetGltfIntegerOr(BufferView, "buffer", -1);
                ViewOffset = AssetGltfIntegerOr(BufferView, "byteOffset", 0);
                ViewLength = AssetGltfIntegerOr(BufferView, "byteLength", 0);
                if (ViewBuffer < 0 || (U32)ViewBuffer >= Import->BufferCount || Import->Buffers[ViewBuffer] == NULL
                        || ViewOffset < 0 || ViewLength < 0
                        || (U64)ViewOffset + (U64)ViewLength > (U64)Import->BufferSizes[ViewBuffer])
                {
                        AssetGltfError(Import, "image of texture %lld has an invalid bufferView", (long long)TextureIndex);
                        return false;
                }
                if ((U32)ImageIndex < Import->ImageExtractedCount && Import->ImageExtracted[ImageIndex])
                {
                        return AssetGltfImagePath(Import, (U32)ImageIndex, Extension, Out, Cap); // already extracted: the same path
                }
                if (!AssetGltfExtractImage(Import, (U32)ImageIndex, Import->Buffers[ViewBuffer] + ViewOffset, (ISize)ViewLength, Extension, Out, Cap))
                {
                        return false;
                }
                if ((U32)ImageIndex < Import->ImageExtractedCount)
                {
                        Import->ImageExtracted[ImageIndex] = true;
                }
                return true;
        }
        Uri = AssetGltfTextOr(Image, "uri", NULL);
        if (Uri == NULL || Uri[0] == '\0')
        {
                AssetGltfError(Import, "image of texture %lld has no uri", (long long)TextureIndex);
                return false;
        }
        if (Uri[0] == 'd' && Uri[1] == 'a' && Uri[2] == 't' && Uri[3] == 'a' && Uri[4] == ':')
        {
                // the image bytes ride inside the uri as base64
                const C8* Comma = Uri;
                ISize Size = 0;
                U8* Data;
                const C8* Extension;

                while (*Comma != '\0' && *Comma != ',')
                {
                        ++Comma;
                }
                if (*Comma != ',')
                {
                        AssetGltfError(Import, "image of texture %lld has a malformed data: uri", (long long)TextureIndex);
                        return false;
                }
                Data = AssetGltfDecodeBase64(Comma + 1, &Size);
                if (Data == NULL)
                {
                        AssetGltfError(Import, "image of texture %lld has a malformed base64 data: uri", (long long)TextureIndex);
                        return false;
                }
                Extension = AssetGltfImageExtension(strncmp(Uri, "data:image/png;", 15) == 0 ? "image/png"
                        : (strncmp(Uri, "data:image/jpeg;", 16) == 0 ? "image/jpeg" : NULL));
                if (!AssetGltfExtractImage(Import, (U32)ImageIndex, Data, Size, Extension, Out, Cap))
                {
                        MemoryGp_Free(AssetInternal_Gp(), Data);
                        return false;
                }
                MemoryGp_Free(AssetInternal_Gp(), Data);
                return true;
        }
        {
                C8 Decoded[ASSET_MAX_STRING];

                snprintf(Decoded, sizeof(Decoded), "%s", Uri);
                AssetGltfDecodePercent(Decoded);
                if (Decoded[0] == '\0')
                {
                        AssetGltfError(Import, "image of texture %lld has an empty uri", (long long)TextureIndex);
                        return false;
                }
                if (FileSystem_PathJoin(Out, Cap, Import->Directory, Decoded) < 0)
                {
                        AssetGltfError(Import, "image path of texture %lld is too long", (long long)TextureIndex);
                        return false;
                }
        }
        return true;
}

/* One glTF material into a builder material; IndexOut receives the builder
* material index. */

static Bool AssetGltfImportMaterial(AssetGltfContext* Import, U32 Index)
{
        struct json_value_s* Material = AssetGltfArrayAt(Import->Materials, Index);
        struct json_value_s* Pbr;
        struct json_value_s* SpecularGlossiness;
        MapMaterialDefinition Definition;
        F64 Factors[4];
        C8 Diffuse[ASSET_MAX_STRING];
        C8 Normal[ASSET_MAX_STRING];
        C8 RoughnessMetallic[ASSET_MAX_STRING];

        memset(&Definition, 0, sizeof(Definition));
        Definition.Name = AssetGltfTextOr(Material, "name", NULL);
        Definition.Roughness = 0.5f;
        Definition.BaseColor[0] = 1.0f;
        Definition.BaseColor[1] = 1.0f;
        Definition.BaseColor[2] = 1.0f;
        // the specular-glossiness extension wins when it is present (the
        // glTF fallback rules); it maps onto roughness = 1 - glossiness and a
        // dielectric metallic of 0, and its diffuseTexture is the base color
        SpecularGlossiness = AssetGltfField(AssetGltfField(Material, "extensions"), "KHR_materials_pbrSpecularGlossiness");
        if (SpecularGlossiness != NULL)
        {
                if (AssetGltfNumberArray(AssetGltfField(SpecularGlossiness, "diffuseFactor"), Factors, 4))
                {
                        Definition.BaseColor[0] = (F32)AssetGltfClamp01(Factors[0]);
                        Definition.BaseColor[1] = (F32)AssetGltfClamp01(Factors[1]);
                        Definition.BaseColor[2] = (F32)AssetGltfClamp01(Factors[2]);
                }
                Definition.Roughness = (F32)AssetGltfClamp01(1.0 - AssetGltfNumberOr(SpecularGlossiness, "glossinessFactor", 1.0));
                if (!AssetGltfTexturePath(Import, AssetGltfField(SpecularGlossiness, "diffuseTexture"), Diffuse, sizeof(Diffuse)))
                {
                        return false;
                }
        }
        else
        {
                Pbr = AssetGltfField(Material, "pbrMetallicRoughness");
                if (Pbr != NULL)
                {
                        if (AssetGltfNumberArray(AssetGltfField(Pbr, "baseColorFactor"), Factors, 4))
                        {
                                Definition.BaseColor[0] = (F32)AssetGltfClamp01(Factors[0]);
                                Definition.BaseColor[1] = (F32)AssetGltfClamp01(Factors[1]);
                                Definition.BaseColor[2] = (F32)AssetGltfClamp01(Factors[2]);
                        }
                        Definition.Metallic = (F32)AssetGltfClamp01(AssetGltfNumberOr(Pbr, "metallicFactor", 1.0));
                        Definition.Roughness = (F32)AssetGltfClamp01(AssetGltfNumberOr(Pbr, "roughnessFactor", 1.0));
                }
                // the metal-rough textures live inside pbrMetallicRoughness,
                // not on the material root (the root lookup never found them
                // and left every textured material gray with default factors)
                if (!AssetGltfTexturePath(Import, AssetGltfField(Pbr, "baseColorTexture"), Diffuse, sizeof(Diffuse)))
                {
                        return false;
                }
                if (!AssetGltfTexturePath(Import, AssetGltfField(Pbr, "metallicRoughnessTexture"), RoughnessMetallic, sizeof(RoughnessMetallic)))
                {
                        return false;
                }
        }
        if (!AssetGltfTexturePath(Import, AssetGltfField(Material, "normalTexture"), Normal, sizeof(Normal)))
        {
                return false;
        }
        if (SpecularGlossiness == NULL)
        {
                Definition.Diffuse = Diffuse[0] != '\0' ? Diffuse : NULL;
                Definition.RoughnessMetallic = RoughnessMetallic[0] != '\0' ? RoughnessMetallic : NULL;
        }
        else
        {
                Definition.Diffuse = Diffuse[0] != '\0' ? Diffuse : NULL;
                // a specular-glossiness texture (rgb specular, a glossiness)
                // cannot be expressed in the packed roughness-metallic format,
                // so only the factors map; the material shades dielectric
                Definition.RoughnessMetallic = NULL;
        }
        Definition.Normal = Normal[0] != '\0' ? Normal : NULL;
        if (strcmp(AssetGltfTextOr(Material, "alphaMode", "OPAQUE"), "MASK") == 0)
        {
                // the renderer discards below the cutoff (the alpha tested
                // variant), the texture alpha provides the value
                Definition.Flags |= ShaderFlagAlphaTest;
                Definition.Alpha = (F32)AssetGltfClamp01(AssetGltfNumberOr(Material, "alphaCutoff", 0.5));
        }
        else if (strcmp(AssetGltfTextOr(Material, "alphaMode", "OPAQUE"), "BLEND") == 0)
        {
                // the deferred pipeline has no per pixel blend, approximate it
                // with the alpha tested variant at the 0.5 cutoff
                Definition.Flags |= ShaderFlagAlphaTest;
                Definition.Alpha = 0.5f;
        }
        if (!MapBuilder_AddMaterial(Import->Builder, &Definition, &Import->MaterialMap[Index]))
        {
                AssetGltfError(Import, "material %u ('%s') could not be added", Index, Definition.Name ? Definition.Name : "");
                return false;
        }
        return true;
}

/* The shared default material of primitives without one plus one builder
* material per glTF material. */

static Bool AssetGltfImportMaterials(AssetGltfContext* Import)
{
        MapMaterialDefinition Definition;
        U32 I;

        memset(&Definition, 0, sizeof(Definition));
        Definition.Name = "gltf/default";
        Definition.BaseColor[0] = 1.0f;
        Definition.BaseColor[1] = 1.0f;
        Definition.BaseColor[2] = 1.0f;
        Definition.Roughness = 0.5f;
        if (!MapBuilder_AddMaterial(Import->Builder, &Definition, &Import->DefaultMaterial))
        {
                AssetGltfError(Import, "the default material could not be added");
                return false;
        }
        Import->MaterialMapCount = AssetGltfArrayLength(Import->Materials);
        if (Import->MaterialMapCount == 0)
        {
                return true;
        }
        Import->MaterialMap = (U32*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Import->MaterialMapCount * sizeof(U32), MemoryTagAssets);
        if (Import->MaterialMap == NULL)
        {
                return false;
        }
        for (I = 0; I < Import->MaterialMapCount; ++I)
        {
                if (!AssetGltfImportMaterial(Import, I))
                {
                        return false;
                }
        }
        return true;
}

// Meshes

/* Record one builder mesh id of a primitive in the flat mesh major table. */

static Bool AssetGltfRecordPrimitive(AssetGltfContext* Import, U32 BuilderMesh)
{
        if (Import->PrimitiveIdCount == Import->PrimitiveIdCapacity)
        {
                U32* Grown = (U32*)AssetInternal_GrowArray(Import->PrimitiveIds, &Import->PrimitiveIdCapacity, (ISize)sizeof(U32));

                if (Grown == NULL)
                {
                        return false;
                }
                Import->PrimitiveIds = Grown;
        }
        Import->PrimitiveIds[Import->PrimitiveIdCount] = BuilderMesh;
        ++Import->PrimitiveIdCount;
        return true;
}

/* One glTF primitive into one builder mesh. Missing normals are generated
* smooth from the triangles; missing indices become sequential. */

static Bool AssetGltfImportPrimitive(AssetGltfContext* Import, struct json_value_s* Primitive, STR Name, U32 MeshIndex, U32 PrimitiveIndex)
{
        struct json_value_s* Attributes;
        AssetGltfAccessor Position;
        AssetGltfAccessor Normal;
        AssetGltfAccessor Uv;
        AssetGltfAccessor Indices;
        MapMeshDefinition Definition;
        RendererVertex* Vertices;
        U32* IndexData;
        I64 PositionAccessor;
        I64 NormalAccessor;
        I64 UvAccessor;
        I64 IndicesAccessor;
        I64 MaterialAccessor;
        U32 IndexCount;
        U32 I;
        U32 BuilderMesh;

        if (AssetGltfIntegerOr(Primitive, "mode", 4) != 4)
        {
                AssetGltfError(Import, "mesh %u primitive %u is not triangles", MeshIndex, PrimitiveIndex);
                return false;
        }
        Attributes = AssetGltfField(Primitive, "attributes");
        PositionAccessor = AssetGltfIntegerOr(Attributes, "POSITION", -1);
        if (!AssetGltfDescribeAccessor(Import, PositionAccessor, &Position))
        {
                return false;
        }
        if (PositionAccessor < 0 || Position.Count == 0)
        {
                // a primitive without geometry is nothing, not a failure
                return true;
        }
        if (Position.ComponentType != AssetGltfComponentFloat || Position.Components != 3)
        {
                AssetGltfError(Import, "mesh %u primitive %u POSITION is not FLOAT VEC3", MeshIndex, PrimitiveIndex);
                return false;
        }
        NormalAccessor = AssetGltfIntegerOr(Attributes, "NORMAL", -1);
        if (NormalAccessor >= 0)
        {
                if (!AssetGltfDescribeAccessor(Import, NormalAccessor, &Normal))
                {
                        return false;
                }
                if (Normal.ComponentType != AssetGltfComponentFloat || Normal.Components != 3 || Normal.Count != Position.Count)
                {
                        AssetGltfError(Import, "mesh %u primitive %u NORMAL is not FLOAT VEC3 of the POSITION count", MeshIndex, PrimitiveIndex);
                        return false;
                }
        }
        UvAccessor = AssetGltfIntegerOr(Attributes, "TEXCOORD_0", -1);
        if (UvAccessor >= 0)
        {
                if (!AssetGltfDescribeAccessor(Import, UvAccessor, &Uv))
                {
                        return false;
                }
                if (Uv.Components != 2 || Uv.Count != Position.Count)
                {
                        AssetGltfError(Import, "mesh %u primitive %u TEXCOORD_0 is not VEC2 of the POSITION count", MeshIndex, PrimitiveIndex);
                        return false;
                }
        }
        IndicesAccessor = AssetGltfIntegerOr(Primitive, "indices", -1);
        if (IndicesAccessor >= 0)
        {
                if (!AssetGltfDescribeAccessor(Import, IndicesAccessor, &Indices))
                {
                        return false;
                }
                if (Indices.Components != 1
                        || (Indices.ComponentType != AssetGltfComponentUnsignedInt
                                && Indices.ComponentType != AssetGltfComponentUnsignedShort
                                && Indices.ComponentType != AssetGltfComponentUnsignedByte))
                {
                        AssetGltfError(Import, "mesh %u primitive %u indices are not UNSIGNED_INT, UNSIGNED_SHORT or UNSIGNED_BYTE scalars", MeshIndex, PrimitiveIndex);
                        return false;
                }
                IndexCount = Indices.Count;
        }
        else
        {
                IndexCount = Position.Count;
        }
        Vertices = (RendererVertex*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Position.Count * (ISize)sizeof(RendererVertex), MemoryTagAssets);
        IndexData = (U32*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)IndexCount * (ISize)sizeof(U32), MemoryTagAssets);
        if (Vertices == NULL || IndexData == NULL)
        {
                AssetGltfError(Import, "mesh %u primitive %u allocation failed", MeshIndex, PrimitiveIndex);
                if (Vertices)
                {
                        MemoryGp_Free(AssetInternal_Gp(), Vertices);
                }
                if (IndexData)
                {
                        MemoryGp_Free(AssetInternal_Gp(), IndexData);
                }
                return false;
        }
        memset(Vertices, 0, (USize)Position.Count * sizeof(RendererVertex));
        for (I = 0; I < Position.Count; ++I)
        {
                Vertices[I].Position[0] = AssetGltfScalar(&Position, I, 0);
                Vertices[I].Position[1] = AssetGltfScalar(&Position, I, 1);
                Vertices[I].Position[2] = AssetGltfScalar(&Position, I, 2);
                if (NormalAccessor >= 0)
                {
                        Vertices[I].Normal[0] = AssetGltfScalar(&Normal, I, 0);
                        Vertices[I].Normal[1] = AssetGltfScalar(&Normal, I, 1);
                        Vertices[I].Normal[2] = AssetGltfScalar(&Normal, I, 2);
                }
                if (UvAccessor >= 0)
                {
                        Vertices[I].Uv[0] = AssetGltfScalar(&Uv, I, 0);
                        Vertices[I].Uv[1] = AssetGltfScalar(&Uv, I, 1);
                }
        }
        if (IndicesAccessor >= 0)
        {
                for (I = 0; I < IndexCount; ++I)
                {
                        IndexData[I] = (U32)AssetGltfScalar(&Indices, I, 0);
                }
        }
        else
        {
                for (I = 0; I < IndexCount; ++I)
                {
                        IndexData[I] = I;
                }
        }
        if (NormalAccessor < 0)
        {
                // smooth normals from the triangles, accumulated per vertex
                for (I = 0; I + 2 < IndexCount; I += 3)
                {
                        RendererVertex* A = &Vertices[IndexData[I]];
                        RendererVertex* B = &Vertices[IndexData[I + 1]];
                        RendererVertex* C = &Vertices[IndexData[I + 2]];
                        F32 Ux = B->Position[0] - A->Position[0];
                        F32 Uy = B->Position[1] - A->Position[1];
                        F32 Uz = B->Position[2] - A->Position[2];
                        F32 Vx = C->Position[0] - A->Position[0];
                        F32 Vy = C->Position[1] - A->Position[1];
                        F32 Vz = C->Position[2] - A->Position[2];
                        F32 Nx = Uy * Vz - Uz * Vy;
                        F32 Ny = Uz * Vx - Ux * Vz;
                        F32 Nz = Ux * Vy - Uy * Vx;

                        A->Normal[0] += Nx;
                        A->Normal[1] += Ny;
                        A->Normal[2] += Nz;
                        B->Normal[0] += Nx;
                        B->Normal[1] += Ny;
                        B->Normal[2] += Nz;
                        C->Normal[0] += Nx;
                        C->Normal[1] += Ny;
                        C->Normal[2] += Nz;
                }
                for (I = 0; I < Position.Count; ++I)
                {
                        F32 X = Vertices[I].Normal[0];
                        F32 Y = Vertices[I].Normal[1];
                        F32 Z = Vertices[I].Normal[2];
                        F32 Length = sqrtf(X * X + Y * Y + Z * Z);

                        if (Length > 0.0000001f)
                        {
                                Vertices[I].Normal[0] = X / Length;
                                Vertices[I].Normal[1] = Y / Length;
                                Vertices[I].Normal[2] = Z / Length;
                        }
                        else
                        {
                                Vertices[I].Normal[0] = 0.0f;
                                Vertices[I].Normal[1] = 1.0f;
                                Vertices[I].Normal[2] = 0.0f;
                        }
                }
        }
        MaterialAccessor = AssetGltfIntegerOr(Primitive, "material", -1);
        memset(&Definition, 0, sizeof(Definition));
        Definition.Name = Name;
        Definition.Material = MaterialAccessor >= 0 && (U32)MaterialAccessor < Import->MaterialMapCount
                ? Import->MaterialMap[MaterialAccessor]
                : Import->DefaultMaterial;
        Definition.Vertices = Vertices;
        Definition.VertexCount = Position.Count;
        Definition.Indices = IndexData;
        Definition.IndexCount = IndexCount;
        if (!MapBuilder_AddMesh(Import->Builder, &Definition, &BuilderMesh))
        {
                AssetGltfError(Import, "mesh %u primitive %u could not be added", MeshIndex, PrimitiveIndex);
                MemoryGp_Free(AssetInternal_Gp(), Vertices);
                MemoryGp_Free(AssetInternal_Gp(), IndexData);
                return false;
        }
        MemoryGp_Free(AssetInternal_Gp(), Vertices);
        MemoryGp_Free(AssetInternal_Gp(), IndexData);
        if (!AssetGltfRecordPrimitive(Import, BuilderMesh))
        {
                AssetGltfError(Import, "mesh %u primitive %u could not be recorded", MeshIndex, PrimitiveIndex);
                return false;
        }
        return true;
}

/* Every glTF mesh: one builder mesh per primitive, recorded mesh major in
* Import->PrimitiveIds for the node walk. */

static Bool AssetGltfImportMeshes(AssetGltfContext* Import)
{
        U32 MeshCount = AssetGltfArrayLength(Import->Meshes);
        U32 I;
        U32 J;

        Import->MeshTotal = MeshCount;
        if (MeshCount == 0)
        {
                return true;
        }
        Import->MeshFirst = (U32*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)MeshCount * sizeof(U32), MemoryTagAssets);
        Import->MeshPrimitives = (U32*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)MeshCount * sizeof(U32), MemoryTagAssets);
        if (Import->MeshFirst == NULL || Import->MeshPrimitives == NULL)
        {
                return false;
        }
        for (I = 0; I < MeshCount; ++I)
        {
                struct json_value_s* Mesh = AssetGltfArrayAt(Import->Meshes, I);
                struct json_value_s* Primitives = AssetGltfField(Mesh, "primitives");
                U32 PrimitiveCount = AssetGltfArrayLength(Primitives);
                STR Name = AssetGltfTextOr(Mesh, "name", NULL);

                Import->MeshFirst[I] = Import->PrimitiveIdCount;
                Import->MeshPrimitives[I] = 0;
                for (J = 0; J < PrimitiveCount; ++J)
                {
                        struct json_value_s* Primitive = AssetGltfArrayAt(Primitives, J);

                        if (!AssetGltfImportPrimitive(Import, Primitive, Name, I, J))
                        {
                                return false;
                        }
                }
                Import->MeshPrimitives[I] = Import->PrimitiveIdCount - Import->MeshFirst[I];
        }
        return true;
}

// Nodes and lights

/* Local transform of one node (matrix, or translation * rotation * scale)
* into Out, finite and column major. */

static Bool AssetGltfNodeLocal(AssetGltfContext* Import, U32 Index, F32 Out[16])
{
        struct json_value_s* Node = AssetGltfArrayAt(Import->Nodes, Index);
        struct json_value_s* Matrix;
        F64 Values[16];
        F32 Translation[3];
        F32 Rotation[4];
        F32 Scale[3];
        U32 I;
        F64 Length;

        for (I = 0; I < 16; ++I)
        {
                Out[I] = I % 5 == 0 ? 1.0f : 0.0f;
        }
        if (Node == NULL)
        {
                return true;
        }
        Matrix = AssetGltfField(Node, "matrix");
        if (Matrix != NULL)
        {
                if (!AssetGltfNumberArray(Matrix, Values, 16))
                {
                        AssetGltfError(Import, "node %u matrix is not 16 numbers", Index);
                        return false;
                }
                for (I = 0; I < 16; ++I)
                {
                        if (!isfinite((F32)Values[I]))
                        {
                                AssetGltfError(Import, "node %u matrix is not finite", Index);
                                return false;
                        }
                        Out[I] = (F32)Values[I];
                }
                return true;
        }
        if (!AssetGltfNumberArray(AssetGltfField(Node, "translation"), Values, 3))
        {
                Values[0] = 0.0;
                Values[1] = 0.0;
                Values[2] = 0.0;
        }
        Translation[0] = (F32)Values[0];
        Translation[1] = (F32)Values[1];
        Translation[2] = (F32)Values[2];
        if (!AssetGltfNumberArray(AssetGltfField(Node, "rotation"), Values, 4))
        {
                Values[0] = 0.0;
                Values[1] = 0.0;
                Values[2] = 0.0;
                Values[3] = 1.0;
        }
        Length = Values[0] * Values[0] + Values[1] * Values[1] + Values[2] * Values[2] + Values[3] * Values[3];
        if (Length <= 0.0)
        {
                AssetGltfError(Import, "node %u rotation is not a quaternion", Index);
                return false;
        }
        if (fabs(Length - 1.0) > 0.000001)
        {
                F64 S = 1.0 / sqrt(Length);

                Values[0] *= S;
                Values[1] *= S;
                Values[2] *= S;
                Values[3] *= S;
        }
        Rotation[0] = (F32)Values[0];
        Rotation[1] = (F32)Values[1];
        Rotation[2] = (F32)Values[2];
        Rotation[3] = (F32)Values[3];
        if (!AssetGltfNumberArray(AssetGltfField(Node, "scale"), Values, 3))
        {
                Values[0] = 1.0;
                Values[1] = 1.0;
                Values[2] = 1.0;
        }
        Scale[0] = (F32)Values[0];
        Scale[1] = (F32)Values[1];
        Scale[2] = (F32)Values[2];
        if (!isfinite(Translation[0]) || !isfinite(Translation[1]) || !isfinite(Translation[2])
                || !isfinite(Scale[0]) || !isfinite(Scale[1]) || !isfinite(Scale[2]))
        {
                AssetGltfError(Import, "node %u transform is not finite", Index);
                return false;
        }
        AssetGltfQuaternion(Out, Rotation[0], Rotation[1], Rotation[2], Rotation[3]);
        for (I = 0; I < 3; ++I)
        {
                Out[I * 4 + 0] *= Scale[I];
                Out[I * 4 + 1] *= Scale[I];
                Out[I * 4 + 2] *= Scale[I];
        }
        Out[12] = Translation[0];
        Out[13] = Translation[1];
        Out[14] = Translation[2];
        return true;
}

/* One KHR_lights_punctual light placed by its node, point lights only. */

static Bool AssetGltfImportLight(AssetGltfContext* Import, U32 Index, const F32 World[16])
{
        struct json_value_s* Light = AssetGltfArrayAt(Import->Lights, Index);
        RendererLight Value;
        F64 Factors[3];

        if (Light == NULL)
        {
                return true;
        }
        if (strcmp(AssetGltfTextOr(Light, "type", "point"), "point") != 0)
        {
                // directional and spot lights have no engine light yet
                return true;
        }
        memset(&Value, 0, sizeof(Value));
        Value.Position[0] = World[12];
        Value.Position[1] = World[13];
        Value.Position[2] = World[14];
        Value.Color[0] = 1.0f;
        Value.Color[1] = 1.0f;
        Value.Color[2] = 1.0f;
        if (AssetGltfNumberArray(AssetGltfField(Light, "color"), Factors, 3))
        {
                Value.Color[0] = (F32)AssetGltfClamp01(Factors[0]);
                Value.Color[1] = (F32)AssetGltfClamp01(Factors[1]);
                Value.Color[2] = (F32)AssetGltfClamp01(Factors[2]);
        }
        Value.Intensity = (F32)AssetGltfNumberOr(Light, "intensity", 1.0);
        Value.Radius = (F32)AssetGltfNumberOr(Light, "range", ASSET_GLTF_LIGHT_RANGE);
        if (Value.Radius <= 0.01f)
        {
                Value.Radius = ASSET_GLTF_LIGHT_RANGE;
        }
        if (!MapBuilder_AddLight(Import->Builder, &Value, NULL))
        {
                AssetGltfError(Import, "light %u could not be added", Index);
                return false;
        }
        return true;
}

/* One node instance: entities of every primitive mesh of the node, the light
* of the node, then the children with the accumulated world transform. */

static Bool AssetGltfWalkNode(AssetGltfContext* Import, U32 Index, const F32 Parent[16], U32 Depth)
{
        struct json_value_s* Node = AssetGltfArrayAt(Import->Nodes, Index);
        struct json_value_s* Children;
        F32 World[16];
        F32 Local[16];
        I64 MeshIndex;
        I64 LightIndex;
        U32 I;

        if (Depth > ASSET_GLTF_MAX_DEPTH)
        {
                AssetGltfError(Import, "the node graph is deeper than %u", ASSET_GLTF_MAX_DEPTH);
                return false;
        }
        if (!AssetGltfNodeLocal(Import, Index, Local))
        {
                return false;
        }
        AssetGltfMultiply(World, Parent, Local);
        if (Node != NULL)
        {
                MeshIndex = AssetGltfIntegerOr(Node, "mesh", -1);
                if (MeshIndex >= 0)
                {
                        STR Name = AssetGltfTextOr(Node, "name", NULL);

                        if ((U32)MeshIndex >= Import->MeshTotal)
                        {
                                AssetGltfError(Import, "node %u references mesh %lld of %u", Index, (long long)MeshIndex, Import->MeshTotal);
                                return false;
                        }
                        for (I = 0; I < Import->MeshPrimitives[MeshIndex]; ++I)
                        {
                                MapEntityDefinition Definition;

                                memset(&Definition, 0, sizeof(Definition));
                                Definition.Name = Name;
                                Definition.Mesh = Import->PrimitiveIds[Import->MeshFirst[MeshIndex] + I];
                                memcpy(Definition.Transform, World, sizeof(World));
                                if (!MapBuilder_AddEntity(Import->Builder, &Definition, NULL))
                                {
                                        AssetGltfError(Import, "node %u ('%s') could not be added", Index, Name ? Name : "");
                                        return false;
                                }
                        }
                }
                LightIndex = AssetGltfIntegerOr(AssetGltfField(AssetGltfField(Node, "extensions"), "KHR_lights_punctual"), "light", -1);
                if (LightIndex >= 0)
                {
                        if ((U32)LightIndex >= AssetGltfArrayLength(Import->Lights))
                        {
                                AssetGltfError(Import, "node %u references light %lld of %u", Index, (long long)LightIndex, AssetGltfArrayLength(Import->Lights));
                                return false;
                        }
                        if (!AssetGltfImportLight(Import, (U32)LightIndex, World))
                        {
                                return false;
                        }
                }
        }
        Children = AssetGltfField(Node, "children");
        for (I = 0; I < AssetGltfArrayLength(Children); ++I)
        {
                I64 Child = AssetGltfElementInteger(Children, I);

                if (Child < 0)
                {
                        AssetGltfError(Import, "node %u child %u is not a number", Index, I);
                        return false;
                }
                if (AssetGltfArrayAt(Import->Nodes, (U32)Child) == NULL)
                {
                        AssetGltfError(Import, "node %u child %lld is out of range", Index, (long long)Child);
                        return false;
                }
                if (!AssetGltfWalkNode(Import, (U32)Child, World, Depth + 1))
                {
                        return false;
                }
        }
        return true;
}

/* Root node indices of the default scene, or every unreferenced node when the
* file has no scene. */

static F32* AssetGltfIdentity(F32 Out[16])
{
        memset(Out, 0, 16 * sizeof(F32));
        Out[0] = 1.0f;
        Out[5] = 1.0f;
        Out[10] = 1.0f;
        Out[15] = 1.0f;
        return Out;
}

static Bool AssetGltfWalkScene(AssetGltfContext* Import)
{
        struct json_value_s* Scenes = AssetGltfField(Import->Root, "scenes");
        struct json_value_s* Scene = NULL;
        struct json_value_s* Nodes = NULL;
        I64 SceneIndex;
        U32 SceneLength;
        U32 Count;
        U32 I;
        U32 J;
        Bool* Visited = NULL;
        F32 Identity[16];
        Bool Ok = true;

        SceneIndex = AssetGltfIntegerOr(Import->Root, "scene", 0);
        if (Scenes != NULL && SceneIndex >= 0)
        {
                Scene = AssetGltfArrayAt(Scenes, (U32)SceneIndex);
                if (Scene == NULL)
                {
                        AssetGltfError(Import, "scene index %lld is out of range", (long long)SceneIndex);
                        return false;
                }
        }
        if (Scene != NULL)
        {
                Nodes = AssetGltfField(Scene, "nodes");
        }
        SceneLength = AssetGltfArrayLength(Nodes);
        Count = AssetGltfArrayLength(Import->Nodes);
        if (SceneLength > 0)
        {
                for (I = 0; I < SceneLength; ++I)
                {
                        I64 Root = AssetGltfElementInteger(Nodes, I);

                        if (Root < 0 || (U32)Root >= Count)
                        {
                                AssetGltfError(Import, "scene node %u is out of range", I);
                                return false;
                        }
                        if (!AssetGltfWalkNode(Import, (U32)Root, AssetGltfIdentity(Identity), 0))
                        {
                                return false;
                        }
                }
                return true;
        }
        if (Count == 0)
        {
                return true;
        }
        Visited = (Bool*)MemoryGp_Alloc(AssetInternal_Gp(), (ISize)Count * sizeof(Bool), MemoryTagAssets);
        if (Visited == NULL)
        {
                return false;
        }
        memset(Visited, 0, (USize)Count * sizeof(Bool));
        for (I = 0; I < Count; ++I)
        {
                struct json_value_s* Node = AssetGltfArrayAt(Import->Nodes, I);
                struct json_value_s* Children = AssetGltfField(Node, "children");

                for (J = 0; J < AssetGltfArrayLength(Children); ++J)
                {
                        I64 Child = AssetGltfElementInteger(Children, J);

                        if (Child >= 0 && (U32)Child < Count)
                        {
                                Visited[Child] = true;
                        }
                }
        }
        for (I = 0; I < Count; ++I)
        {
                if (!Visited[I])
                {
                        Ok = AssetGltfWalkNode(Import, I, AssetGltfIdentity(Identity), 0) && Ok;
                }
        }
        MemoryGp_Free(AssetInternal_Gp(), Visited);
        return Ok;
}

// Import

Bool AssetGltfImport(STR Path, C8* Error, ISize ErrorCap)
{
        AssetGltfContext Import;
        struct json_parse_result_s Result;
        struct json_value_s* Buffers;
        MapBuilder* Builder = NULL; // every goto Cleanup path must see a NULL builder
        C8 CachePath[ASSET_MAX_STRING];
        const C8* Version;
        ISize Last = -1;
        ISize I;
        Bool Ok = false;

        if (Error != NULL && ErrorCap > 0)
        {
                Error[0] = '\0';
        }
        memset(&Import, 0, sizeof(Import));
        Import.Error = Error;
        Import.ErrorCap = ErrorCap;
        if (AssetInternal_Gp() == NULL)
        {
                AssetGltfError(&Import, "asset module is not initialized");
                return false;
        }
        if (!FileSystem_IsInitialized() || !Map_IsInitialized())
        {
                AssetGltfError(&Import, "file system and map modules must be initialized");
                return false;
        }
        if (Path == NULL || Path[0] == '\0')
        {
                AssetGltfError(&Import, "invalid path");
                return false;
        }
        for (I = 0; Path[I] != '\0'; ++I)
        {
                if (Path[I] == '\\' || Path[I] == '/')
                {
                        Last = I;
                }
        }
        if (Last >= 0 && Last + 1 < (ISize)sizeof(Import.Directory))
        {
                memcpy(Import.Directory, Path, (USize)Last + 1);
        }
        else if (Last >= 0)
        {
                AssetGltfError(&Import, "'%s' directory part is too long", Path);
                goto Cleanup;
        }
        if (!FileSystem_ReadFile(AssetInternal_Gp(), Path, &Import.JsonSize, (void**)&Import.Json, MemoryTagAssets)
                || Import.Json == NULL || Import.JsonSize <= 0)
        {
                AssetGltfError(&Import, "'%s' is missing, unreadable or empty", Path);
                goto Cleanup;
        }
        // the engine-format cache path is needed up front: embedded images
        // (buffer views, data: uris) are extracted to "<cache>.img<n>.<ext>"
        // files beside it, and the material paths point at those
        if (!Asset_GetCachePath(Path, CachePath, sizeof(CachePath)))
        {
                AssetGltfError(&Import, "'%s' has no valid cache path", Path);
                goto Cleanup;
        }
        snprintf(Import.ImageCacheRoot, sizeof(Import.ImageCacheRoot), "%s", CachePath);
        // a .glb is a binary container: a 12 byte header, then the JSON chunk
        // (parsing below) and an optional BIN chunk (buffer 0)
        if (Import.JsonSize >= 12 && Import.Json[0] == 'g' && Import.Json[1] == 'l' && Import.Json[2] == 'T' && Import.Json[3] == 'F')
        {
                U32 Header[3];
                ISize Offset = 12;

                if (Import.JsonSize < 20)
                {
                        AssetGltfError(&Import, "'%s' is a truncated .glb", Path);
                        goto Cleanup;
                }
                memcpy(Header, Import.Json, sizeof(Header));
                if (Header[1] != 2)
                {
                        AssetGltfError(&Import, "'%s' is a .glb version %u, only 2 is supported", Path, (unsigned)Header[1]);
                        goto Cleanup;
                }
                if ((U64)Header[2] > (U64)Import.JsonSize)
                {
                        AssetGltfError(&Import, "'%s' declares %u bytes but holds %lld", Path, (unsigned)Header[2], (long long)Import.JsonSize);
                        goto Cleanup;
                }
                while (Offset + 8 <= (ISize)Header[2] && (Import.GlbJson == NULL || Import.GlbBin == NULL))
                {
                        U32 ChunkHeader[2];
                        ISize ChunkLength;

                        memcpy(ChunkHeader, Import.Json + Offset, sizeof(ChunkHeader));
                        Offset += 8;
                        ChunkLength = (ISize)ChunkHeader[0];
                        if (ChunkLength < 0 || Offset + ChunkLength > (ISize)Header[2])
                        {
                                break;
                        }
                        if (ChunkHeader[1] == 0x4E4F534Au) // "JSON"
                        {
                                if (Import.GlbJson == NULL)
                                {
                                        Import.GlbJson = (C8*)MemoryGp_Alloc(AssetInternal_Gp(), ChunkLength + 1, MemoryTagAssets);
                                        if (Import.GlbJson == NULL)
                                        {
                                                AssetGltfError(&Import, "the JSON chunk of '%s' could not be buffered", Path);
                                                goto Cleanup;
                                        }
                                        memcpy(Import.GlbJson, Import.Json + Offset, (USize)ChunkLength);
                                        Import.GlbJson[ChunkLength] = '\0'; // json_parse_ex reads a size, the NUL guards the tail
                                        Import.JsonSize = ChunkLength;
                                }
                        }
                        else if (ChunkHeader[1] == 0x004E4942u) // "BIN\0"
                        {
                                if (Import.GlbBin == NULL)
                                {
                                        Import.GlbBin = (U8*)(Import.Json + Offset);
                                        Import.GlbBinSize = ChunkLength;
                                }
                        }
                        Offset += ChunkLength;
                }
                if (Import.GlbJson == NULL)
                {
                        AssetGltfError(&Import, "'%s' has no JSON chunk", Path);
                        goto Cleanup;
                }
        }
        Import.Root = json_parse_ex(Import.GlbJson != NULL ? Import.GlbJson : Import.Json,
                (USize)Import.JsonSize, 0, AssetGltfJsonAlloc, AssetInternal_Gp(), &Result);
        if (Import.Root == NULL)
        {
                AssetGltfError(&Import, "'%s' is not valid JSON (line %llu)", Path, (unsigned long long)Result.error_line_no);
                goto Cleanup;
        }
        if (json_value_as_object(Import.Root) == NULL)
        {
                AssetGltfError(&Import, "'%s' is not a glTF object", Path);
                goto Cleanup;
        }
        Version = AssetGltfTextOr(AssetGltfField(Import.Root, "asset"), "version", NULL);
        if (Version == NULL || Version[0] != '2' || (Version[1] != '\0' && Version[1] != '.'))
        {
                AssetGltfError(&Import, "'%s' is glTF '%s', only 2.0 is supported", Path, Version ? Version : "?");
                goto Cleanup;
        }
        Builder = MapBuilder_Create();
        if (Builder == NULL)
        {
                AssetGltfError(&Import, "map builder creation failed (map module initialized?)");
                goto Cleanup;
        }
        Import.Builder = Builder;
        Import.Accessors = AssetGltfField(Import.Root, "accessors");
        Import.BufferViews = AssetGltfField(Import.Root, "bufferViews");
        Import.Meshes = AssetGltfField(Import.Root, "meshes");
        Import.Materials = AssetGltfField(Import.Root, "materials");
        Import.Textures = AssetGltfField(Import.Root, "textures");
        Import.Images = AssetGltfField(Import.Root, "images");
        Import.Nodes = AssetGltfField(Import.Root, "nodes");
        Import.Lights = AssetGltfField(AssetGltfField(AssetGltfField(Import.Root, "extensions"), "KHR_lights_punctual"), "lights");
        Import.ImageExtractedCount = AssetGltfArrayLength(Import.Images);
        if (Import.ImageExtractedCount > 0)
        {
                Import.ImageExtracted = (Bool*)MemoryGp_Alloc(AssetInternal_Gp(),
                        (ISize)Import.ImageExtractedCount * sizeof(Bool), MemoryTagAssets);
                if (Import.ImageExtracted == NULL)
                {
                        AssetGltfError(&Import, "the image table of '%s' could not be buffered", Path);
                        goto Cleanup;
                }
                memset(Import.ImageExtracted, 0, (USize)Import.ImageExtractedCount * sizeof(Bool));
        }
        if (Import.Meshes != NULL && Import.Accessors == NULL)
        {
                AssetGltfError(&Import, "'%s' has meshes but no accessors", Path);
                goto Cleanup;
        }
        Buffers = AssetGltfField(Import.Root, "buffers");
        if (!AssetGltfLoadBuffers(&Import, Buffers))
        {
                if (Import.Error != NULL && Import.Error[0] == '\0')
                {
                        AssetGltfError(&Import, "reading the buffers of '%s' failed", Path);
                }
                goto Cleanup;
        }
        if (!AssetGltfImportMaterials(&Import))
        {
                goto Cleanup;
        }
        if (!AssetGltfImportMeshes(&Import))
        {
                goto Cleanup;
        }
        if (!AssetGltfWalkScene(&Import))
        {
                goto Cleanup;
        }
        if (!MapBuilder_Save(Builder, CachePath))
        {
                AssetGltfError(&Import, "writing '%s' failed: %s", CachePath, Map_GetLastError());
                goto Cleanup;
        }
        Ok = true;

Cleanup:
        if (Builder != NULL)
        {
                MapBuilder_Destroy(Builder);
        }
        if (Import.Root != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.Root);
        }
        if (Import.GlbJson != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.GlbJson);
        }
        if (Import.Json != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.Json);
        }
        if (Import.ImageExtracted != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.ImageExtracted);
        }
        if (Import.Buffers != NULL)
        {
                U32 B;

                for (B = 0; B < Import.BufferCount; ++B)
                {
                        if (Import.Buffers[B] != NULL && !Import.BufferEmbedded[B])
                        {
                                MemoryGp_Free(AssetInternal_Gp(), Import.Buffers[B]);
                        }
                }
                MemoryGp_Free(AssetInternal_Gp(), Import.Buffers);
                if (Import.BufferSizes != NULL)
                {
                        MemoryGp_Free(AssetInternal_Gp(), Import.BufferSizes);
                }
                if (Import.BufferEmbedded != NULL)
                {
                        MemoryGp_Free(AssetInternal_Gp(), Import.BufferEmbedded);
                }
        }
        if (Import.MaterialMap != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.MaterialMap);
        }
        if (Import.PrimitiveIds != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.PrimitiveIds);
        }
        if (Import.MeshFirst != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.MeshFirst);
        }
        if (Import.MeshPrimitives != NULL)
        {
                MemoryGp_Free(AssetInternal_Gp(), Import.MeshPrimitives);
        }
        return Ok;
}
