#version 450

// UI overlay vertex stage: screen-space quads in pixels. The push constant
// carries the pixel -> NDC scale and translate (Vulkan y-down, depth 0..1)
// and the clip rect the fragment stage discards outside of.

layout(push_constant) uniform PushData
{
        vec4 Screen; // xy: pixel -> NDC scale, zw: translate
        vec4 Clip; // x0, y0, x1, y1, fragment pixel coordinates
} Push;

layout(location = 0) in vec2 InPosition; // pixels, top-left origin
layout(location = 1) in vec2 InUv;
layout(location = 2) in vec4 InColor; // straight alpha, display-space rgb bytes

layout(location = 0) out vec2 OutUv;
layout(location = 1) out vec4 OutColor;

void main()
{
        gl_Position = vec4(InPosition * Push.Screen.xy + Push.Screen.zw, 0.0, 1.0);
        OutUv = InUv;
        OutColor = InColor;
}
