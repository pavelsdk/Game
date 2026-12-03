#version 450

// The sun shadow cascade fragment stage: nothing to shade, the pass writes
// depth only. SHADER_TEXTURES punches the cutout holes - Blender's Alpha
// Hashed foliage (the exporter's alpha tested materials) must not cast solid
// quads - by discarding on the base color's alpha against the cutoff.

#ifdef SHADER_TEXTURES
layout(set = 0, binding = 0) uniform sampler2D AlbedoTexture;
layout(location = 0) in vec2 InUv;
layout(push_constant) uniform PushData
{
        mat4 LightViewProj;
        vec4 Params; // x: alpha cutoff
        vec4 UvTransforms[2];
} Push;
#endif

void main()
{
#ifdef SHADER_TEXTURES
        if (texture(AlbedoTexture, InUv).a < Push.Params.x)
        {
                discard;
        }
#endif
}
