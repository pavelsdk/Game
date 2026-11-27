#version 450

// Sun shadow fragment stage: depth only, no color attachments. The
// SHADER_TEXTURED variant samples the base color alpha so cutout materials
// (plants, flags, decals) cast perforated shadows; the push constant
// opacity multiplies it the same way the G-buffer alpha test does.

#ifdef SHADER_TEXTURED
layout(location = 0) in vec2 InUv;
layout(set = 1, binding = 0) uniform sampler2D BaseColorTexture;
layout(push_constant) uniform PushData
{
        layout(offset = 112) vec4 BaseColor; // rgb albedo, a opacity
} Push;
#endif

void main()
{
#ifdef SHADER_TEXTURED
        if (texture(BaseColorTexture, InUv).a * Push.BaseColor.a < 0.5)
        {
                discard;
        }
#endif
}
