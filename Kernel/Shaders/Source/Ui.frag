#version 450

// UI overlay fragment stage: the batch texture times the vertex color,
// discarded outside the pushed clip rect (gl_FragCoord has a bottom-left
// origin, the renderer converts the top-left rect before pushing).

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
        if (gl_FragCoord.x < Push.Clip.x || gl_FragCoord.y < Push.Clip.y
                || gl_FragCoord.x > Push.Clip.z || gl_FragCoord.y > Push.Clip.w)
        {
                discard;
        }
        OutColor = texture(Texture, InUv) * InColor;
}
