#version 450

// G-buffer vertex stage: world-space model, view-space normal. The normal
// goes through the inverse transpose of the model matrix, so non-uniform
// scales keep it perpendicular to the surface; the position transform
// applies the model first (two vector-matrix products, no matrix-matrix
// product per vertex). SHADER_TEXTURES additionally feeds the fragment
// stage the view-space position (the derivative TBN of the normal map).
// The COLOR_0 vertex color passes through untouched: the fragment stage
// multiplies it into the base color (glTF: factor * texture * vertex color).
// Every variant also evaluates the M0 motion vector: the unjittered current
// clip position against the previous frame's unjittered clip through the
// draw's previous transform (a per-frame buffer of previous model matrices,
// indexed by the push constant's draw index; -1 marks a draw without
// history, a zero vector flagged dynamic), written into the velocity target
// for the temporal resolve and the dynamic-pixel flag the GI feed reads. The
// flag rides the velocity's z (an unused scalar output trips the interface
// validation on the shared forward pipelines; a vector component does not):
// 1 marks a dynamic draw, 2 marks a point the previous frame put behind its
// camera (no trustworthy history sample - the resolve keeps the current
// color, the feed still feeds the still surface).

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
        vec4 ShadowParams; // x: shadows on, y: normal offset strength, z: the fitted range's end, w unused
        mat4 PrevViewProj; // world space -> the previous frame's unjittered clip space (the motion vectors)
} Frame;

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic, z: normal scale, w: alpha cutoff
        vec4 Emissive; // rgb emission color, w emission strength (the fragment stage writes the emissive target)
        vec4 UvTransforms[8]; // the Mapping node (KHR_texture_transform) affine uv matrix per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0)
        float DrawIndex; // the frame's draw list index into the previous-transform buffer, -1: no history
} Push;

// The previous model transforms of the frame's draws: five vec4s per draw -
// the previous model matrix and the dynamic flag (a draw whose transform
// changed or whose history is missing), the renderer pairs the lists at
// record time.
layout(std430, set = 2, binding = 0) readonly buffer DrawTransformsBuffer
{
        vec4 DrawTransforms[];
};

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
layout(location = 4) out vec3 OutVelocity; // xy the unjittered motion (uv units per frame), z the pixel's flag (1: the draw's transform changed or it has no history, 2: the previous frame put the point behind its camera)

void main()
{
        mat3 NormalMatrix = transpose(inverse(mat3(Push.Model)));
        vec4 World = Push.Model * vec4(InPosition, 1.0);

#ifdef SHADER_TEXTURES
        vec4 ViewPosition = Frame.View * World;

        gl_Position = Frame.Proj * ViewPosition;
        OutViewPosition = ViewPosition.xyz;
#else
        gl_Position = Frame.ViewProj * World;
#endif
        OutNormal = mat3(Frame.View) * (NormalMatrix * InNormal);
        OutUv = InUv;
        OutColor = InColor;

        // the motion vector: the previous model transform comes from the draw
        // buffer; without one (a draw without history) the current model
        // stands in, so the vector is zero and the pixel flags dynamic
        mat4 PrevModel = Push.Model;
        float Dynamic = 1.0;
        if (Push.DrawIndex > -0.5)
        {
                int DrawIndex = int(Push.DrawIndex + 0.5);
                vec4 E0 = DrawTransforms[DrawIndex * 5];
                vec4 E1 = DrawTransforms[DrawIndex * 5 + 1];
                vec4 E2 = DrawTransforms[DrawIndex * 5 + 2];
                vec4 E3 = DrawTransforms[DrawIndex * 5 + 3];

                PrevModel = mat4(E0, E1, E2, E3);
                Dynamic = DrawTransforms[DrawIndex * 5 + 4].x;
        }
        vec2 CurUv = gl_Position.xy / gl_Position.w * 0.5 + 0.5 - Frame.Jitter.xy / vec2(Frame.Params.z, Frame.Params.w); // the unjittered position (the raster carries the subpixel offset)
        vec4 PrevClip = Frame.PrevViewProj * (PrevModel * vec4(InPosition, 1.0));
        if (PrevClip.w > 0.0)
        {
                OutVelocity = vec3(CurUv - (PrevClip.xy / PrevClip.w * 0.5 + 0.5), Dynamic);
        }
        else
        {
                // the previous frame put the point behind its camera: a zero
                // vector would claim "no motion" and the resolve would blend
                // the history of THIS screen position - the view from before
                // the turn - into the freshly revealed one. The distinct
                // no-history flag (2) tells the resolve to keep the current
                // color whole; the feed still treats the pixel as static (a
                // still surface that just entered the view feeds the world
                // model like any other)
                OutVelocity = vec3(0.0, 0.0, 2.0);
        }
}
