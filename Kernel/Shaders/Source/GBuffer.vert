#version 450

// G-buffer vertex stage: world-space model, view-space normal. The normal
// goes through the inverse transpose of the model matrix, so non-uniform
// scales keep it perpendicular to the surface; the position transform
// applies the model first (two vector-matrix products, no matrix-matrix
// product per vertex).

layout(std140, set = 0, binding = 0) uniform FrameData
{
        mat4 View;
        mat4 Proj;
        mat4 ViewProj;
        mat4 InvProj;
        vec4 ClusterGrid; // x,y,z: grid dims, w: cluster count
        vec4 ClusterParams; // x: near, y: far, z: slice scale, w: unused
        vec4 ViewPosition; // xyz in world space
        vec4 Ambient; // rgb ambient color, w unused
        vec4 SunDirection; // xyz view space, w unused
        vec4 SunColor; // rgb, w unused
        vec4 Params; // x: light count, y: exposure, z: width, w: height
} Frame;

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic
} Push;

layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUv;

layout(location = 0) out vec3 OutNormal;
layout(location = 1) out vec2 OutUv;

void main()
{
        // A degenerate (zero scale) model matrix would push NaNs through the
        // inverse; fall back to the identity normal matrix so the collapsed
        // geometry keeps defined, if wrong, normals.
        mat3 Model3 = mat3(Push.Model);
        float Determinant = dot(cross(Model3[0], Model3[1]), Model3[2]);
        mat3 NormalMatrix = Determinant != 0.0 ? transpose(inverse(Model3)) : mat3(1.0);

        gl_Position = Frame.ViewProj * (Push.Model * vec4(InPosition, 1.0));
        OutNormal = mat3(Frame.View) * (NormalMatrix * InNormal);
        OutUv = InUv;
}
