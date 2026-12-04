#version 450

// The local light page vertex stage (PhosphorShadows): the octahedral point
// page - every vertex warps into the light's frame, maps its direction from
// the light onto the octahedral square (the fold rides the world up axis,
// where a Blender-authored scene's geometry is least dense) and writes the
// light-space distance over the page's range as depth, so one drawing loop
// covers the full sphere of directions with no cube faces and no six
// passes. The page pipeline never culls: the warp is not orientation
// preserving, a triangle's winding says nothing about its facing in the
// page. The spot pages do not come through here - a spot's cone is a
// perspective map the sun cascade pass's own shader renders. Keep the octa
// mapping in sync with Lighting.comp / Forward.frag / GiProbeUpdate.comp
// (OctaDirToUv). SHADER_TEXTURES additionally feeds the fragment stage the
// base color's uv, with the affine Mapping node transform applied here (an
// affine transform of an interpolated uv is exact), for the cutout alpha
// test.

layout(push_constant) uniform PushData
{
        mat4 Model; // the draw's model matrix (the warp needs the world position)
        vec4 LightPositionRange; // xyz: the light's world position, w: the page's range (the depth's normalizer)
        vec4 Params; // x: alpha cutoff
        vec4 UvTransforms[2]; // the base color slot's Mapping node transform
} Push;

layout(location = 0) in vec3 InPosition;
#ifdef SHADER_TEXTURES
layout(location = 2) in vec2 InUv; // the renderer's fixed vertex layout: location 2 is the uv
layout(location = 0) out vec2 OutUv;
#endif

void main()
{
        vec4 World = Push.Model * vec4(InPosition, 1.0);
        vec3 Delta = World.xyz - Push.LightPositionRange.xyz;
        float Distance = length(Delta);
        vec3 N = Delta / max(Distance, 1e-4);
        N /= abs(N.x) + abs(N.y) + abs(N.z);
        vec2 P = N.yz; // the wrap hemisphere is x < 0, the fold rides the up axis
        if (N.x < 0.0)
        {
                P = (1.0 - abs(P.yx)) * vec2(P.x >= 0.0 ? 1.0 : -1.0, P.y >= 0.0 ? 1.0 : -1.0);
        }
        // the clamped depth keeps a caster beyond the page's range from
        // clipping away (it cannot shadow a receiver inside the range - its
        // page depth lands at the lit boundary)
        gl_Position = vec4(P, clamp(Distance / Push.LightPositionRange.w, 0.0, 1.0), 1.0);
#ifdef SHADER_TEXTURES
        vec4 Row0 = Push.UvTransforms[0];
        vec4 Row1 = Push.UvTransforms[1];

        OutUv = vec2(dot(Row0.xy, InUv) + Row0.z, dot(Row1.xy, InUv) + Row1.z);
#endif
}
