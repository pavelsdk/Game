#version 450

// G-buffer fragment stage: albedo + metallic, view-space normal + roughness.
// The COLOR_0 vertex color (white without the attribute) multiplies the push
// constant base color, like the glTF base color formula
// baseColor = baseColorFactor * baseColorTexture * COLOR_0.
// SHADER_ALPHA_TEST: cutout transparency against the material's alpha cutoff
// (MaterialParams.w, 0.5 when the material leaves it at zero).
// SHADER_TEXTURES: the base color texture (sRGB view), the normal map (a
// derivative TBN, so the vertex layout needs no tangent attribute)
// and the metallic-roughness texture (g roughness, b metallic - the glTF
// packing Blender's exporter writes) modulate the push constant factors.
// SHADER_DOUBLE_SIDED: the pipeline culls nothing and back faces flip the
// normal (Blender's Backface Culling off).

#ifdef SHADER_TEXTURES
layout(set = 1, binding = 0) uniform sampler2D AlbedoTexture;
layout(set = 1, binding = 1) uniform sampler2D NormalTexture;
layout(set = 1, binding = 2) uniform sampler2D MetallicRoughnessTexture;
#endif

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic, z: normal scale, w: alpha cutoff
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;
layout(location = 2) in vec4 InColor; // glTF COLOR_0, white without the attribute
#ifdef SHADER_TEXTURES
layout(location = 3) in vec3 InViewPosition;
#endif

layout(location = 0) out vec4 OutAlbedo; // rgb albedo, a metallic
layout(location = 1) out vec4 OutNormalRoughness; // xyz normal, w roughness

void main()
{
        vec4 BaseColor = Push.BaseColor * InColor; // factor * texture * vertex color (the glTF order)
        vec3 Normal = normalize(InNormal);
        float Roughness = Push.MaterialParams.x;
        float Metallic = Push.MaterialParams.y;

#ifdef SHADER_TEXTURES
        // glTF metallic-roughness packing: g roughness, b metallic (r is
        // occlusion, unused by the deferred lighting pass).
        vec2 SampledMetallicRoughness = texture(MetallicRoughnessTexture, InUv).gb;
        Roughness *= SampledMetallicRoughness.x;
        Metallic *= SampledMetallicRoughness.y;
        BaseColor *= texture(AlbedoTexture, InUv);

        // Tangent space from the screen-space derivatives of the position
        // and the UVs (no tangent vertex attribute, handles mirrored UVs).
        vec3 DeltaPositionX = dFdx(InViewPosition);
        vec3 DeltaPositionY = dFdy(InViewPosition);
        vec2 DeltaUvX = dFdx(InUv);
        vec2 DeltaUvY = dFdy(InUv);
        vec3 PositionPerpX = cross(DeltaPositionY, Normal);
        vec3 PositionPerpY = cross(Normal, DeltaPositionX);
        vec3 Tangent = PositionPerpX * DeltaUvX.x + PositionPerpY * DeltaUvY.x;
        vec3 Bitangent = PositionPerpX * DeltaUvX.y + PositionPerpY * DeltaUvY.y;
        float InverseSquare = inversesqrt(max(dot(Tangent, Tangent), dot(Bitangent, Bitangent)));
        vec3 TangentNormal = texture(NormalTexture, InUv).xyz * 2.0 - 1.0;

        TangentNormal.xy *= Push.MaterialParams.z;
        Normal = normalize(mat3(Tangent * InverseSquare, Bitangent * InverseSquare, Normal) * normalize(TangentNormal));
#endif

#ifdef SHADER_ALPHA_TEST
        if (BaseColor.a < Push.MaterialParams.w)
        {
                discard;
        }
#endif

#ifdef SHADER_DOUBLE_SIDED
        if (!gl_FrontFacing)
        {
                Normal = -Normal;
        }
#endif

        OutAlbedo = vec4(BaseColor.rgb, Metallic);
        OutNormalRoughness = vec4(Normal, Roughness);
}
