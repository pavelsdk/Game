#version 450

// Sun shadow fragment stage: depth only, no color attachments. The
// SHADER_TEXTURED variant samples the base color alpha so cutout materials
// (plants, flags, decals) cast perforated shadows; the discard compares
// against the same alpha cutoff the G-buffer alpha test uses.

#ifdef SHADER_TEXTURED
layout(location = 0) in vec2 InUv;
layout(set = 1, binding = 0) uniform sampler2D BaseColorTexture;
layout(std430, push_constant) uniform PushData
{
        layout(offset = 100) float Params[6]; // [5] is the alpha cutoff, like GBuffer.frag
} Push;
#endif

void main()
{
#ifdef SHADER_TEXTURED
        if (texture(BaseColorTexture, InUv).a < Push.Params[5])
        {
                discard;
        }
#endif
}
