#version 450

// G-buffer vertex stage: world-space model, view-space normal. The normal
// matrix (the inverse transpose of the model's 3x3) is computed once per
// draw on the CPU and pushed as a constant: the per-vertex inverse was a
// matrix inversion per vertex and pushed NaNs through degenerate (zero
// scale) model matrices. The SHADER_TEXTURED variant also feeds the fragment
// stage the view-space position, the screen-space derivative frame the
// normal mapping builds its tangents from.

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
        mat4 SunViewProj; // world to the sun shadow clip volume
} Frame;

// Push constant budget: the model matrix (64) plus the packed 3x3 normal
// matrix (36) end at byte 100, and the fragment block (GBuffer.frag) takes
// another 24 - 124 total, inside the 128 byte minimum of
// maxPushConstantsSize. std430 packs the normal matrix as a float array
// (no vec3 padding); the shadow pass reuses the model matrix alone.
layout(std430, push_constant) uniform PushData
{
        layout(offset = 0) mat4 Model;
        layout(offset = 64) float Normal[9]; // the 3x3 inverse transpose, 3 packed column vectors
} Push;

layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUv;

layout(location = 0) out vec3 OutNormal;
layout(location = 1) out vec2 OutUv;
#ifdef SHADER_TEXTURED
layout(location = 2) out vec3 OutViewPosition;
#endif

void main()
{
        vec4 World = Push.Model * vec4(InPosition, 1.0);
        mat3 NormalMatrix = mat3(vec3(Push.Normal[0], Push.Normal[1], Push.Normal[2]),
                vec3(Push.Normal[3], Push.Normal[4], Push.Normal[5]),
                vec3(Push.Normal[6], Push.Normal[7], Push.Normal[8]));

        gl_Position = Frame.ViewProj * World;
        OutNormal = mat3(Frame.View) * (NormalMatrix * InNormal);
        OutUv = InUv;
#ifdef SHADER_TEXTURED
        OutViewPosition = (Frame.View * World).xyz;
#endif
}
