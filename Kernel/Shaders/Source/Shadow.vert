#version 450

// Sun shadow vertex stage (depth only, one cascade): positions the draw with
// the model matrix of the shared push constants and projects with the sun
// matrix of the frame uniform. The push block reads only the first 64 bytes
// of the G-buffer vertex range (the model matrix); the frame set is the same
// set 0 the G-buffer pass binds. The SHADER_TEXTURED variant also passes the
// uv to the fragment stage, whose cutout discard samples the base color
// alpha.

layout(std140, set = 0, binding = 0) uniform FrameData
{
        mat4 View;
        mat4 Proj;
        mat4 ViewProj;
        mat4 InvProj;
        mat4 InvView;
        vec4 ClusterGrid; // x,y,z: grid dims, w: cluster count
        vec4 ClusterParams; // x: near, y: far, z: slice scale, w: unused
        vec4 ViewPosition; // xyz in world space
        vec4 Ambient; // rgb ambient color, w unused
        vec4 SunDirection; // xyz view space, w unused
        vec4 SunColor; // rgb, w unused
        vec4 Params; // x: light count, y: exposure, z: width, w: height
        mat4 SunViewProj; // world to this shadow clip volume
} Frame;

layout(std430, push_constant) uniform PushData
{
        layout(offset = 0) mat4 Model;
} Push;

layout(location = 0) in vec3 InPosition;
#ifdef SHADER_TEXTURED
layout(location = 2) in vec2 InUv;
layout(location = 0) out vec2 OutUv;
#endif

void main()
{
        gl_Position = Frame.SunViewProj * (Push.Model * vec4(InPosition, 1.0));
#ifdef SHADER_TEXTURED
        OutUv = InUv;
#endif
}
