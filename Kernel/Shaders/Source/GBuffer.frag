#version 450

// G-buffer fragment stage: albedo + metallic, the view-space normal encoded
// octahedrally plus roughness (and a metallic copy). The normal target is
// RGBA8 - half the RGBA16F it replaced - with xy the octahedral normal, z
// roughness and w metallic (the same 8-bit precision the Source engines
// shipped for years; bump the format to RGBA16 if banding ever shows).
// SHADER_ALPHA_TEST (ShaderFlagAlphaTest): cutout transparency from the push
// constant alpha below 0.5.

// The whole declared block, not just the members read, must sit inside the
// fragment range [112, 144): explicit offsets place it after the vertex
// block (model plus normal matrix) instead of mirroring those members.
layout(push_constant) uniform PushData
{
        layout(offset = 112) vec4 BaseColor; // rgb albedo, a opacity
        layout(offset = 128) vec4 MaterialParams; // x: roughness, y: metallic
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;

layout(location = 0) out vec4 OutAlbedo; // rgb albedo, a metallic
layout(location = 1) out vec4 OutNormalRoughness; // xy octahedral normal, z roughness, w metallic

vec2 OctWrap(vec2 V)
{
        vec2 Sign = vec2(V.x >= 0.0 ? 1.0 : -1.0, V.y >= 0.0 ? 1.0 : -1.0);
        return (1.0 - abs(V.yx)) * Sign;
}

void main()
{
#ifdef SHADER_ALPHA_TEST
        if (Push.BaseColor.a < 0.5)
        {
                discard;
        }
#endif
        vec3 Normal = normalize(InNormal);
        Normal /= abs(Normal.x) + abs(Normal.y) + abs(Normal.z);
        vec2 Oct = Normal.z >= 0.0 ? Normal.xy : OctWrap(Normal.xy);
        OutAlbedo = vec4(Push.BaseColor.rgb, Push.MaterialParams.y);
        OutNormalRoughness = vec4(Oct * 0.5 + 0.5, Push.MaterialParams.x, Push.MaterialParams.y);
}
