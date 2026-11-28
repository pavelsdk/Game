#version 450

// Tone mapping (ACES filmic approximation, Narkowicz) into the sRGB
// swapchain image (the sRGB format does the gamma encoding).

layout(set = 0, binding = 0) uniform sampler2D HdrSampler;

layout(location = 0) in vec2 InUv;

layout(location = 0) out vec4 OutColor;

void main()
{
	vec3 Color = max(texture(HdrSampler, InUv).rgb, vec3(0.0)); // negative HDR (numerical noise) must not wrap the tone map
	Color = (Color * (2.51 * Color + 0.03)) / (Color * (2.43 * Color + 0.59) + 0.14);
	OutColor = vec4(clamp(Color, 0.0, 1.0), 1.0);
}
