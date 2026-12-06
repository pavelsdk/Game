#version 450

// G-buffer fragment stage: albedo + metallic, view-space normal + roughness,
// the emission color (HDR, for the lighting pass to add after the lights) and
// the M0 motion vector of the draw's raster (the vertex stage's unjittered
// reprojection through the previous frame's view-projection and the draw's
// previous transform, alpha the dynamic-pixel flag: a draw whose transform
// changed - the GI feed never writes those into the static world model, the
// temporal resolve trusts their history less).
// The COLOR_0 vertex color (white without the attribute) multiplies the push
// constant base color, like the glTF base color formula
// baseColor = baseColorFactor * baseColorTexture * COLOR_0.
// SHADER_ALPHA_TEST: cutout transparency against the material's alpha cutoff
// (MaterialParams.w, 0.5 when the material leaves it at zero).
// SHADER_TEXTURES: the base color texture (sRGB view), the normal map (a
// derivative TBN, so the vertex layout needs no tangent attribute),
// the metallic-roughness texture (g roughness, b metallic - the glTF
// packing Blender's exporter writes) and the emission texture (sRGB view,
// the glTF emissive formula emissiveFactor * emissiveTexture) modulate the
// push constant factors.
// SHADER_DOUBLE_SIDED: the pipeline culls nothing and back faces flip the
// normal (Blender's Backface Culling off).

#ifdef SHADER_TEXTURES
layout(set = 1, binding = 0) uniform sampler2D AlbedoTexture;
layout(set = 1, binding = 1) uniform sampler2D NormalTexture;
layout(set = 1, binding = 2) uniform sampler2D MetallicRoughnessTexture;
layout(set = 1, binding = 3) uniform sampler2D EmissiveTexture; // white (1,1,1) when the material has none
#endif

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic, z: normal scale, w: alpha cutoff
        vec4 Emissive; // rgb emission color, w emission strength (Blender's Emission with its Emission Strength)
        vec4 UvTransforms[8]; // the Mapping node (KHR_texture_transform) affine uv matrix per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0)
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;
layout(location = 2) in vec4 InColor; // glTF COLOR_0, white without the attribute
#ifdef SHADER_TEXTURES
layout(location = 3) in vec3 InViewPosition;
#endif
layout(location = 4) in vec3 InVelocity; // xy the motion vector, z the dynamic-pixel flag

layout(location = 0) out vec4 OutAlbedo; // rgb albedo, a metallic
layout(location = 1) out vec4 OutNormalRoughness; // xyz normal, w roughness
layout(location = 2) out vec4 OutEmissive; // rgb emission color * strength, a unused
layout(location = 3) out vec4 OutVelocity; // xy the motion vector (uv per frame), z the dynamic-pixel flag

// The Mapping node's uv transform of one texture slot (KHR_texture_transform,
// Blender's Mapping node: Offset / Rotation / Scale): two vec4s carry the
// affine matrix rows (a, b, offset.x) and (c, d, offset.y). Identity when
// the view carries no transform.
vec2 TransformUv(vec2 Uv, int Slot)
{
        vec4 Row0 = Push.UvTransforms[Slot * 2];
        vec4 Row1 = Push.UvTransforms[Slot * 2 + 1];
        return vec2(dot(Row0.xy, Uv) + Row0.z, dot(Row1.xy, Uv) + Row1.z);
}

void main()
{
        vec4 BaseColor = Push.BaseColor * InColor; // factor * texture * vertex color (the glTF order)
        vec3 Normal = normalize(InNormal);
        float Roughness = Push.MaterialParams.x;
        float Metallic = Push.MaterialParams.y;

#ifdef SHADER_TEXTURES
        // glTF metallic-roughness packing: g roughness, b metallic (r is
        // occlusion, unused by the deferred lighting pass).
        vec2 SampledMetallicRoughness = texture(MetallicRoughnessTexture, TransformUv(InUv, 1)).gb;
        Roughness *= SampledMetallicRoughness.x;
        Metallic *= SampledMetallicRoughness.y;
        BaseColor *= texture(AlbedoTexture, TransformUv(InUv, 0));
        vec3 Emission = Push.Emissive.rgb * texture(EmissiveTexture, TransformUv(InUv, 3)).rgb; // the glTF emissive formula

        // Tangent space from the screen-space derivatives of the position
        // and the UVs (no tangent vertex attribute, handles mirrored UVs).
        vec2 UvNormal = TransformUv(InUv, 2); // the normal map's own parametrization
        vec3 DeltaPositionX = dFdx(InViewPosition);
        vec3 DeltaPositionY = dFdy(InViewPosition);
        vec2 DeltaUvX = dFdx(UvNormal);
        vec2 DeltaUvY = dFdy(UvNormal);
        vec3 PositionPerpX = cross(DeltaPositionY, Normal);
        vec3 PositionPerpY = cross(Normal, DeltaPositionX);
        vec3 Tangent = PositionPerpX * DeltaUvX.x + PositionPerpY * DeltaUvY.x;
        vec3 Bitangent = PositionPerpX * DeltaUvX.y + PositionPerpY * DeltaUvY.y;
        float InverseSquare = inversesqrt(max(dot(Tangent, Tangent), dot(Bitangent, Bitangent)));
        vec3 TangentNormal = texture(NormalTexture, UvNormal).xyz * 2.0 - 1.0;

        TangentNormal.xy *= Push.MaterialParams.z;
        Normal = normalize(mat3(Tangent * InverseSquare, Bitangent * InverseSquare, Normal) * normalize(TangentNormal));
#else
        vec3 Emission = Push.Emissive.rgb;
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
        OutEmissive = vec4(Emission * Push.Emissive.w, 1.0); // HDR: the strength may push it past 1 for the tone map
        OutVelocity = vec4(InVelocity, 0.0);
}
