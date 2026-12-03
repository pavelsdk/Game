#version 450

// G-buffer vertex stage: world-space model, view-space normal. The normal
// goes through the inverse transpose of the model matrix, so non-uniform
// scales keep it perpendicular to the surface; the position transform
// applies the model first (two vector-matrix products, no matrix-matrix
// product per vertex). SHADER_TEXTURES additionally feeds the fragment
// stage the view-space position (the derivative TBN of the normal map).
// The COLOR_0 vertex color passes through untouched: the fragment stage
// multiplies it into the base color (glTF: factor * texture * vertex color).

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
        mat4 Reproject; // view space to the previous frame's unjittered clip space
        vec4 Jitter; // x,y: current jitter, z,w: previous jitter (texels)
        vec4 TaaParams; // x: feedback (0 disables), y: history valid, z,w unused
        mat4 ShadowViewProj[4]; // view space -> cascade light clip (the sun shadow cascades)
        vec4 ShadowSplit; // view-space far distance of each cascade
        vec4 ShadowTexel; // world texel size of each cascade (the normal offset scale)
        vec4 ShadowKernel; // PCF kernel radius of each cascade, in texels (the sun penumbra)
        vec4 ShadowParams; // x: shadows on, y: normal offset strength, z,w unused
} Frame;

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic, z: normal scale, w: alpha cutoff
        vec4 Emissive; // rgb emission color, w emission strength (the fragment stage writes the emissive target)
        vec4 UvTransforms[8]; // the Mapping node (KHR_texture_transform) affine uv matrix per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0)
} Push;

layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUv;
layout(location = 3) in vec4 InColor; // glTF COLOR_0, white (1,1,1,1) without the attribute

layout(location = 0) out vec3 OutNormal;
layout(location = 1) out vec2 OutUv;
layout(location = 2) out vec4 OutColor;
#ifdef SHADER_TEXTURES
layout(location = 3) out vec3 OutViewPosition;
#endif

void main()
{
        mat3 NormalMatrix = transpose(inverse(mat3(Push.Model)));

#ifdef SHADER_TEXTURES
        vec4 ViewPosition = Frame.View * (Push.Model * vec4(InPosition, 1.0));

        gl_Position = Frame.Proj * ViewPosition;
        OutViewPosition = ViewPosition.xyz;
#else
        gl_Position = Frame.ViewProj * (Push.Model * vec4(InPosition, 1.0));
#endif
        OutNormal = mat3(Frame.View) * (NormalMatrix * InNormal);
        OutUv = InUv;
        OutColor = InColor;
}
