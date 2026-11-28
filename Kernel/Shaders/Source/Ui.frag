#version 450

// UI overlay fragment stage: the batch texture times the vertex color,
// discarded outside the pushed clip rect (gl_FragCoord has a top-left
// origin, the same corner the Ui geometry is authored against). The
// attachment is the sRGB swapchain image, which encodes every written
// color, so the display-space vertex color is linearized here first; the
// alpha and the UNORM atlas coverage are data, not color, and pass
// through untouched.

layout(push_constant) uniform PushData
{
        vec4 Screen;
        vec4 Clip; // x0, y0, x1, y1, fragment pixel coordinates
} Push;

layout(set = 0, binding = 0) uniform sampler2D Texture;

layout(location = 0) in vec2 InUv;
layout(location = 1) in vec4 InColor;

layout(location = 0) out vec4 OutColor;

void main()
{
        vec4 Sample;
        vec3 Linear;

        if (gl_FragCoord.x < Push.Clip.x || gl_FragCoord.y < Push.Clip.y
                || gl_FragCoord.x > Push.Clip.z || gl_FragCoord.y > Push.Clip.w)
        {
                discard;
        }
        Sample = texture(Texture, InUv);
        Linear = mix(pow((InColor.rgb + vec3(0.055)) / 1.055, vec3(2.4)), InColor.rgb / 12.92,
                lessThanEqual(InColor.rgb, vec3(0.04045)));
        OutColor = vec4(Linear * Sample.rgb, InColor.a * Sample.a);
}
