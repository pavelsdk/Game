#version 450

// G-buffer fragment stage: albedo + metallic, the view-space normal encoded
// octahedrally plus roughness (and a metallic copy). The normal target is
// RGBA8 - half the RGBA16F it replaced - with xy the octahedral normal, z
// roughness and w metallic (the same 8-bit precision the Source engines
// shipped for years; bump the format to RGBA16 if banding ever shows).
// SHADER_ALPHA_TEST (ShaderFlagAlphaTest): cutout transparency below the
// material's alpha cutoff (the push constant alpha, the glTF alphaCutoff).
// SHADER_TEXTURED (ShaderFlagTextured): the material set (set 1) binds the
// base color (sRGB), normal (tangent space, glTF +Y up) and packed
// roughness/metallic (g roughness, b metallic) textures; the flat factors
// multiply the samples, and the module defaults (white, flat normal, unit
// roughness/metallic) fill the slots a material leaves empty.

// The fragment block sits at push constant offset 100, after the vertex
// block (model matrix plus the packed normal matrix, see GBuffer.vert),
// inside the 128 byte minimum of maxPushConstants. std430 packs the
// material params as a float array: rgb base color, roughness, metallic
// and the alpha cutoff.
layout(std430, push_constant) uniform PushData
{
        layout(offset = 100) float Params[6];
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;
#ifdef SHADER_TEXTURED
layout(location = 2) in vec3 InViewPosition;
layout(set = 1, binding = 0) uniform sampler2D BaseColorTexture;
layout(set = 1, binding = 1) uniform sampler2D NormalTexture;
layout(set = 1, binding = 2) uniform sampler2D RoughnessMetallicTexture;
#endif

layout(location = 0) out vec4 OutAlbedo; // rgb albedo, a metallic
layout(location = 1) out vec4 OutNormalRoughness; // xy octahedral normal, z roughness, w metallic

vec2 OctWrap(vec2 V)
{
        vec2 Sign = vec2(V.x >= 0.0 ? 1.0 : -1.0, V.y >= 0.0 ? 1.0 : -1.0);
        return (1.0 - abs(V.yx)) * Sign;
}

#ifdef SHADER_TEXTURED
/* Tangent space from the screen space derivatives of the view position and
* the uv (the vertex format carries no tangents): the classic derivative
* frame, so normal maps shade every mesh without imported tangents. */
vec3 PerturbNormal(vec3 Normal, vec3 ViewPosition, vec2 Uv, vec3 MapNormal)
{
        vec3 PositionX = dFdx(ViewPosition);
        vec3 PositionY = dFdy(ViewPosition);
        vec2 UvX = dFdx(Uv);
        vec2 UvY = dFdy(Uv);
        vec3 PerpendicularY = cross(PositionY, Normal);
        vec3 PerpendicularX = cross(Normal, PositionX);
        vec3 Tangent = PerpendicularY * UvX.x + PerpendicularX * UvY.x;
        vec3 Bitangent = PerpendicularY * UvX.y + PerpendicularX * UvY.y;
        float Det = max(dot(Tangent, Tangent), dot(Bitangent, Bitangent));
        float Scale = Det == 0.0 ? 0.0 : (gl_FrontFacing ? 1.0 : -1.0) * inversesqrt(Det);

        return normalize(Tangent * (MapNormal.x * Scale) + Bitangent * (MapNormal.y * Scale) + Normal * MapNormal.z);
}
#endif

void main()
{
        vec3 Normal = InNormal;
        float NormalLength = length(Normal);
        Normal = NormalLength > 0.0000001 ? Normal / NormalLength : vec3(0.0, 0.0, 1.0); // a zero vertex normal must not encode NaN
        vec3 Albedo = vec3(Push.Params[0], Push.Params[1], Push.Params[2]);
        vec2 RoughnessMetallic = vec2(Push.Params[3], Push.Params[4]);
        float Cutoff = Push.Params[5];
        float Opacity = 1.0;
#ifdef SHADER_TEXTURED
        vec4 BaseColorSample = texture(BaseColorTexture, InUv);
        vec2 PackedSample = texture(RoughnessMetallicTexture, InUv).gb;
        vec3 MapNormal = normalize(texture(NormalTexture, InUv).xyz * 2.0 - 1.0);

        Albedo *= BaseColorSample.rgb;
        Opacity = BaseColorSample.a;
        RoughnessMetallic *= PackedSample;
        Normal = PerturbNormal(Normal, InViewPosition, InUv, MapNormal);
#endif
#ifdef SHADER_ALPHA_TEST
        if (Opacity < Cutoff)
        {
                discard;
        }
#endif
        Normal /= abs(Normal.x) + abs(Normal.y) + abs(Normal.z);
        vec2 Oct = Normal.z >= 0.0 ? Normal.xy : OctWrap(Normal.xy);
        OutAlbedo = vec4(Albedo, RoughnessMetallic.y);
        OutNormalRoughness = vec4(Oct * 0.5 + 0.5, RoughnessMetallic.x, RoughnessMetallic.y);
}
