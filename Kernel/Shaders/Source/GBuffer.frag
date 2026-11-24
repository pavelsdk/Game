#version 450

// G-buffer fragment stage: albedo + metallic, view-space normal + roughness.
// SHADER_ALPHA_TEST (ShaderFlagAlphaTest): cutout transparency from the push
// constant alpha below 0.5.

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;

layout(location = 0) out vec4 OutAlbedo; // rgb albedo, a metallic
layout(location = 1) out vec4 OutNormalRoughness; // xyz normal, w roughness

void main()
{
#ifdef SHADER_ALPHA_TEST
        if (Push.BaseColor.a < 0.5)
        {
                discard;
        }
#endif
        vec3 Normal = normalize(InNormal);
        OutAlbedo = vec4(Push.BaseColor.rgb, Push.MaterialParams.y);
        OutNormalRoughness = vec4(Normal, Push.MaterialParams.x);
}
