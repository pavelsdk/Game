#version 450

// The sun shadow cascade vertex stage: the position alone, transformed by
// the cascade's light view-projection (the matrix rides the push constants
// per draw, so one pipeline serves every cascade). SHADER_TEXTURES
// additionally feeds the fragment stage the base color's uv, with the affine
// Mapping node transform applied here (an affine transform of an
// interpolated uv is exact), for the cutout alpha test.

layout(push_constant) uniform PushData
{
        mat4 LightViewProj;
        vec4 Params; // x: alpha cutoff
        vec4 UvTransforms[2]; // the base color slot's Mapping node transform
} Push;

layout(location = 0) in vec3 InPosition;
#ifdef SHADER_TEXTURES
layout(location = 2) in vec2 InUv; // the renderer's fixed vertex layout: location 2 is the uv
layout(location = 0) out vec2 OutUv;
#endif

void main()
{
        gl_Position = Push.LightViewProj * vec4(InPosition, 1.0);
#ifdef SHADER_TEXTURES
        vec4 Row0 = Push.UvTransforms[0];
        vec4 Row1 = Push.UvTransforms[1];

        OutUv = vec2(dot(Row0.xy, InUv) + Row0.z, dot(Row1.xy, InUv) + Row1.z);
#endif
}
