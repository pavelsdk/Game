#version 450

// Fullscreen triangle over the swapchain, no vertex buffer.

layout(location = 0) out vec2 OutUv;

void main()
{
	vec2 Positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	vec2 Uvs[3] = vec2[3](vec2(0.0, 0.0), vec2(2.0, 0.0), vec2(0.0, 2.0));
	OutUv = Uvs[gl_VertexIndex];
	gl_Position = vec4(Positions[gl_VertexIndex], 0.0, 1.0);
}
