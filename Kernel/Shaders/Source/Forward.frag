#version 450

// Forward fragment stage of the alpha blended materials (Blender's Alpha
// Blend): the full material evaluation and the same clustered lighting the
// deferred pass resolves (ambient, sun and the cluster lights, GGX +
// Oren-Nayar), alpha blended into the HDR target after the deferred lighting
// and before the temporal resolve, against the G-buffer's depth (test
// without writes, the draws run back to front). The exposure applies here
// exactly like the deferred pass, so a blended surface matches the
// brightness of the opaque ones around it. SHADER_TEXTURES: the material
// textures (sRGB base color, derivative TBN normal map, the glTF
// metallic-roughness packing, sRGB emission) modulate the push constant
// factors exactly like the G-buffer variants. SHADER_DOUBLE_SIDED: the
// pipeline culls nothing and back faces flip the normal.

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

struct Light
{
        vec4 PositionRadius; // view-space xyz, radius
        vec4 ColorIntensity; // rgb, intensity
        vec4 SpotDirection; // view-space xyz (normalized), w: cos(outer half angle)
        vec4 SpotParams; // x: cos(inner half angle), y: 1 spot / 0 point, z: the local shadow page index (0xFFFFFFFF: unshadowed)
};

layout(std430, set = 1, binding = 0) readonly buffer LightsBuffer
{
        Light LightsData[];
};
// Layout: the per-cluster counts are one contiguous array (ClusterIndex),
// the per-cluster light indices another (ClusterCount + ClusterIndex * 32).
layout(std430, set = 1, binding = 1) readonly buffer ClusterLightsBuffer
{
        uint ClusterLightData[];
};
layout(set = 1, binding = 2) uniform sampler2DArrayShadow ShadowMap; // the sun shadow cascades (comparison sampled: hardware PCF)
layout(set = 1, binding = 3) uniform sampler3D GiProbesA; // the probe grid's A term + age
layout(set = 1, binding = 4) uniform sampler3D GiProbesB; // the probe grid's B term (the linear direction)
layout(std140, set = 1, binding = 5) uniform GiData // keep in sync with Gi.h's GiGpuUniform
{
        vec4 Origin[3]; // per level: xyz = the min corner (world, snapped), w = the voxel size
        vec4 Params; // x: active, y: the update level, z: the sample count, w: the frame seed
        vec4 Gather; // x: the gather intensity (1 neutral), y: the walked levels' bitmask, z: the feed sample budget
        vec4 Feed; // xyz: the punctual feed bound (the update pass's outlier clamp reads it), w unused
        vec4 SdfOrigin[5]; // the SDF clip ladder: xyz = the min corner, w = the voxel size
        vec4 World; // x: the frame stamp (u32 bits), y: the trace distance, z: the cache entries, w: the relaxation sweeps
        vec4 Clear[8]; // xyz: the box min, w: the clip level (-1: every level, -2: the empty sentinel)
        vec4 ClearMax[8]; // xyz: the box max
        vec4 Scroll[3]; // per probe level: the accumulated origin snap in probe cells since the pair this pass reads was written
} Gi;
layout(set = 1, binding = 6) uniform sampler2DArrayShadow LocalShadowMap; // the local light pages of PhosphorShadows (comparison sampled: hardware PCF)
layout(std430, set = 1, binding = 7) readonly buffer ClusterShadowMasksBuffer // the PhosphorShadows cluster visibility masks (the cheap tier below full quality)
{
        uint ClusterShadowMasks[];
};
layout(std140, set = 0, binding = 1) uniform LocalShadowData // the page table of the frame set
{
        vec4 LocalParams; // x: the local pages shade, y: the page count, z: the cluster visibility tier (the cheap mode of the quality presets), w unused
        mat4 PageWorldToPage[16]; // world space -> the page's clip space
        vec4 PageParams[16]; // x: the page layer, y: the page range, z: the PCF kernel radius (texels), w: the fade-in
        vec4 PageParams2[16]; // x: the texel angular scale (the normal offset), y: 1 spot / 0 point, z,w unused
} Local;

// the material set rides set 3: the shared vertex stage's draw-transform
// buffer (the M0 motion vectors) owns set 2 of both pipelines that bind it
#ifdef SHADER_TEXTURES
layout(set = 3, binding = 0) uniform sampler2D AlbedoTexture;
layout(set = 3, binding = 1) uniform sampler2D NormalTexture;
layout(set = 3, binding = 2) uniform sampler2D MetallicRoughnessTexture;
layout(set = 3, binding = 3) uniform sampler2D EmissiveTexture; // white (1,1,1) when the material has none
#endif

layout(push_constant) uniform PushData
{
        mat4 Model;
        vec4 BaseColor;
        vec4 MaterialParams; // x: roughness, y: metallic, z: normal scale, w: alpha cutoff
        vec4 Emissive; // rgb emission color, w emission strength (Blender's Emission with its Emission Strength)
        vec4 UvTransforms[8]; // the Mapping node (KHR_texture_transform) affine uv matrix per texture slot: two vec4s each, (a, b, offset.x, 0) and (c, d, offset.y, 0)
} Push;

layout(location = 0) in vec3 InNormal;
layout(location = 1) in vec2 InUv;
layout(location = 2) in vec4 InColor; // glTF COLOR_0, white without the attribute
#ifdef SHADER_TEXTURES
layout(location = 3) in vec3 InViewPosition;
#endif

layout(location = 0) out vec4 OutColor; // rgb HDR color, a the material opacity (the blend source alpha)

// Keep in sync with RENDERER_MAX_CLUSTER_LIGHTS / RENDERER_CLUSTER_TILE.
const uint MaxLightsPerCluster = 32;
const uint TileSize = 16;

// The Oren-Nayar diffuse (the 1994 interreflectance fit): the roughness is
// the surface's slope sigma, the A/B pair carries the masked
// interreflection, and the tangent term T = max(L.V - N.L * N.V, 0) /
// max(N.L, N.V) is the cos(azimuth) sin(alpha) tan(beta) product of the
// original paper. Sigma 0 collapses to the Lambertian.
vec3 Shade(vec3 Albedo, float Metallic, float Roughness, vec3 Normal, vec3 View, vec3 LightDirection, vec3 LightColor)
{
        vec3 F0 = mix(vec3(0.04), Albedo, Metallic);
        float NdotL = max(dot(Normal, LightDirection), 0.0);
        vec3 Half = normalize(View + LightDirection);
        float NdotV = max(dot(Normal, View), 1e-4);
        float NdotH = max(dot(Normal, Half), 0.0);
        float VdotH = max(dot(View, Half), 0.0);
        float Alpha = Roughness * Roughness;
        float Alpha2 = Alpha * Alpha;
        float Denominator = NdotH * NdotH * (Alpha2 - 1.0) + 1.0;
        float D = Alpha2 / (3.14159265 * Denominator * Denominator);
        float K = (Roughness + 1.0);
        K = K * K / 8.0;
        float Gv = NdotV / (NdotV * (1.0 - K) + K);
        float Gl = NdotL / (NdotL * (1.0 - K) + K);
        vec3 F = F0 + (1.0 - F0) * pow(1.0 - VdotH, 5.0);
        vec3 Specular = D * Gv * Gl * F / max(4.0 * NdotV * NdotL, 1e-4);
        float Sigma2 = Roughness * Roughness;
        float A = 1.0 - 0.5 * Sigma2 / (Sigma2 + 0.33);
        float B = 0.45 * Sigma2 / (Sigma2 + 0.09);
        float LdotV = max(dot(View, LightDirection), 0.0);
        float T = max(LdotV - NdotL * NdotV, 0.0) / max(NdotL, NdotV);
        vec3 Diffuse = Albedo * (1.0 - Metallic) * (A + B * T) * (1.0 / 3.14159265);
        return (Diffuse + Specular) * NdotL * LightColor;
}

// The Mapping node's uv transform of one texture slot (KHR_texture_transform,
// Blender's Mapping node: Offset / Rotation / Scale): two vec4s carry the
// affine matrix rows (a, b, offset.x) and (c, d, offset.y). Identity when
// the view carries no transform.
vec2 TransformUv(vec2 Uv, int Slot)
{
        vec4 Row0 = Push.UvTransforms[Slot * 2];
        vec4 Row1 = Push.UvTransforms[Slot * 2 + 1];
        return vec2(dot(Row0.xy, Uv) + Row0.z, dot(Row1.xy, Uv) + Row1.z);
}

// The sun shadow term: the cascade of the pixel's view depth, the receiver
// offset along its normal (in the cascade's texels) before the projection so
// grazing surfaces leave their acne behind, and a 3x3 PCF kernel whose radius
// is the sun penumbra of the cascade (Blender's Sun Angle). Keep the 2048 in
// sync with RENDERER_SHADOW_SIZE.
float ShadowFactor(vec3 ViewPosition, vec3 Normal, float NdotL)
{
        if (Frame.ShadowParams.x < 0.5)
        {
                return 1.0;
        }
        float Depth = -ViewPosition.z;
        int Cascade = 3;
        for (int I = 0; I < 4; ++I)
        {
                if (Depth <= Frame.ShadowSplit[I])
                {
                        Cascade = I;
                        break;
                }
        }
        mat4 LightViewProj = Frame.ShadowViewProj[Cascade];
        vec3 OffsetPosition = ViewPosition + Normal * Frame.ShadowTexel[Cascade]
                * Frame.ShadowParams.y * (1.0 + 2.0 * (1.0 - clamp(NdotL, 0.0, 1.0)));
        vec4 Clip = LightViewProj * vec4(OffsetPosition, 1.0);
        // x/y flip the [-1,1] clip window into [0,1]; z does not - the ortho
        // writes Vulkan depth directly ([0,1], no viewport remap), so the
        // reference must meet the rasterized depth as-is (a half-and-add on
        // z compresses every reference into [0.5,1] and shadows the world)
        vec3 Uvd = vec3(Clip.xy * 0.5 + 0.5, Clip.z);
        if (Uvd.x < 0.0 || Uvd.x > 1.0 || Uvd.y < 0.0 || Uvd.y > 1.0 || Uvd.z > 1.0)
        {
                return 1.0; // outside the fitted box: lit
        }
        float Radius = max(Frame.ShadowKernel[Cascade], 0.75);
        float Shadow = 0.0;
        for (int Y = -1; Y <= 1; ++Y)
        {
                for (int X = -1; X <= 1; ++X)
                {
                        Shadow += texture(ShadowMap, vec4(Uvd.xy + vec2(X, Y) * Radius / 2048.0, float(Cascade), Uvd.z));
                }
        }
        // the fitting range ends at ShadowParams.z: the SHADOW fades out
        // over the last tenth toward fully lit, so the boxes' far edge never
        // pops shadows off and the sun never dies with the map's coverage
        float Fade = clamp((Frame.ShadowParams.z - Depth) / max(Frame.ShadowParams.z * 0.1, 1e-3), 0.0, 1.0);
        return mix(1.0, Shadow / 9.0, Fade);
}

// The local light shadow term (PhosphorShadows): the page of the light's
// binding - a spot's cone exactly covered by a perspective page, a point
// light's full sphere by one octahedral page. The receiver offsets along
// its normal in page texels like the sun's cascades, a 3x3 PCF kernel whose
// radius is the light's emitter radius penumbra (clamped like the sun's
// kernel), and a fresh page fades in over its first frames so a page
// hand-over never pops. Keep the 16 in sync with
// RENDERER_LOCAL_SHADOW_PAGES, the 256 with RENDERER_LOCAL_SHADOW_SIZE and
// the octa mapping with LocalShadow.vert.

vec2 OctaDirToUv(vec3 N)
{
        N /= abs(N.x) + abs(N.y) + abs(N.z);
        vec2 P = N.yz; // the wrap hemisphere is x < 0, the fold rides the world up axis
        if (N.x < 0.0)
        {
                P = (1.0 - abs(P.yx)) * vec2(P.x >= 0.0 ? 1.0 : -1.0, P.y >= 0.0 ? 1.0 : -1.0);
        }
        return P * 0.5 + 0.5;
}

float LocalShadowFactor(vec3 ViewPosition, vec3 Normal, float NdotL, vec3 ToLight, float Distance, uint PageIndex)
{
        if (Local.LocalParams.x < 0.5 || PageIndex == 0xFFFFFFFFu)
        {
                return 1.0;
        }
        mat4 WorldToPage = Local.PageWorldToPage[PageIndex];
        vec4 Params = Local.PageParams[PageIndex];
        vec4 Params2 = Local.PageParams2[PageIndex];
        mat3 InvRotation = transpose(mat3(Frame.View));
        vec3 WorldPosition = Frame.ViewPosition.xyz + InvRotation * ViewPosition;
        vec3 WorldNormal = normalize(InvRotation * Normal);
        vec3 OffsetWorld = WorldPosition + WorldNormal * Distance * Params2.x
                * (1.0 + 2.0 * (1.0 - clamp(NdotL, 0.0, 1.0)));
        vec3 Uvd;
        if (Params2.y > 0.5)
        {
                vec4 Clip = WorldToPage * vec4(OffsetWorld, 1.0);
                Uvd = vec3(Clip.xy * 0.5 + 0.5, Clip.z / Clip.w); // the perspective page divides
        }
        else
        {
                vec3 LightWorld = Frame.ViewPosition.xyz + InvRotation * (ViewPosition + ToLight);
                Uvd = vec3(OctaDirToUv(normalize(OffsetWorld - LightWorld)), Distance / Params.y);
        }
        if (Uvd.x < 0.0 || Uvd.x > 1.0 || Uvd.y < 0.0 || Uvd.y > 1.0 || Uvd.z > 1.0)
        {
                return 1.0; // outside the page: unshadowed (the cone or the falloff ends there)
        }
        float Radius = max(Params.z, 0.75);
        float Shadow = 0.0;
        for (int Y = -1; Y <= 1; ++Y)
        {
                for (int X = -1; X <= 1; ++X)
                {
                        Shadow += texture(LocalShadowMap, vec4(Uvd.xy + vec2(X, Y) * Radius / 256.0, Params.x, Uvd.z));
                }
        }
        return mix(1.0, Shadow / 9.0, Params.w); // a fresh page fades in, so a hand-over never pops
}

// The indirect diffuse irradiance of PhosphorGI's probe clipmap at a shaded
// point: the covering level's eight nearest probes blended trilinearly
// (weighted by their convergence age), each probe's directional irradiance
// E(n) = A + B*n clamped at zero. Returns the flat ambient's mean
// irradiance when no probe has converged yet, so the shading never sees a
// hole. Keep the level ladder in sync with GiClipLevelForDistance.
vec3 GiIrradiance(vec3 ViewPosition, vec3 Normal)
{
        mat3 InvRotation = transpose(mat3(Frame.View)); // view -> world for the rigid view
        vec3 WorldPosition = Frame.ViewPosition.xyz + InvRotation * ViewPosition;
        vec3 WorldNormal = normalize(InvRotation * Normal);
        int Width = textureSize(GiProbesA, 0).x; // the probe count per axis
        int Levels = max(textureSize(GiProbesA, 0).z / Width, 1); // the levels stack along the depth
        float Dist = distance(WorldPosition, Frame.ViewPosition.xyz);
        float Reach = float(Width) * Gi.Origin[0].w * 0.5; // level 0's half extent
        int Level = 0;
        while (Level + 1 < Levels && Dist > Reach)
        {
                ++Level;
                Reach *= 2.0;
        }
        if (Dist > Reach)
        {
                return Frame.Ambient.rgb * 3.14159265; // beyond the outermost clip: the miss term is the flat ambient, not the edge probes smeared to infinity
        }
        float Voxel = Gi.Origin[Level].w;
        // the gather bias: the trilinear cell of a surface parallel to a thin
        // wall reaches through it into the lit space beyond (the probe grid
        // knows no occlusion), so the lookup shifts along the normal like the
        // shadow terms' receiver offset - a grazing gather leans half a probe
        // voxel into the lit side, a facing one a quarter
        vec3 ToPoint = WorldPosition - Frame.ViewPosition.xyz;
        vec3 ToCamera = ToPoint / max(length(ToPoint), 1e-4);
        float Facing = clamp(dot(WorldNormal, -ToCamera), 0.0, 1.0);
        vec3 Biased = WorldPosition + WorldNormal * Voxel * mix(0.5, 0.25, Facing);
        vec3 T = (Biased - Gi.Origin[Level].xyz) / Voxel - 0.5;
        ivec3 Base = ivec3(floor(T));
        vec3 Frac = T - vec3(Base);
        // the probe scroll: the stored grid walks with the camera, so the cell
        // this gather reads sits where the clipmap's origin snaps displaced it
        ivec3 Shift = ivec3(floor(Gi.Scroll[Level].xyz + vec3(0.5)));
        vec3 E = vec3(0.0);
        float Weight = 0.0;
        for (int Corner = 0; Corner < 8; ++Corner)
        {
                ivec3 Cell = Base + ivec3(Corner & 1, (Corner >> 1) & 1, Corner >> 2) + Shift;
                if (any(lessThan(Cell, ivec3(0))) || any(greaterThanEqual(Cell, ivec3(Width))))
                {
                        continue; // the pair never covered this cell (the walk's exposed slab)
                }
                vec3 W = vec3((Corner & 1) != 0 ? Frac.x : 1.0 - Frac.x,
                        (Corner >> 1 & 1) != 0 ? Frac.y : 1.0 - Frac.y,
                        (Corner >> 2) != 0 ? Frac.z : 1.0 - Frac.z);
                ivec3 Texel = ivec3(Cell.x, Cell.y, Cell.z + Level * Width);
                vec4 A = texelFetch(GiProbesA, Texel, 0);
                vec3 B = texelFetch(GiProbesB, Texel, 0).rgb;
                float Wt = W.x * W.y * W.z * clamp(A.a / 8.0, 0.0, 1.0); // the convergence fade-in
                E += max(A.rgb + vec3(dot(B, WorldNormal)), vec3(0.0)) * Wt;
                Weight += Wt;
        }
        if (Weight < 0.001)
        {
                return Frame.Ambient.rgb * 3.14159265; // no converged probe: the flat ambient as the mean irradiance
        }
        return E / Weight * Gi.Gather.x;
}

void main()
{
        vec4 BaseColor = Push.BaseColor * InColor; // factor * texture * vertex color (the glTF order)
        vec3 Normal = normalize(InNormal);
        float Roughness = Push.MaterialParams.x;
        float Metallic = Push.MaterialParams.y;
        vec3 Emission;
        vec3 ViewPosition;

#ifdef SHADER_TEXTURES
        // glTF metallic-roughness packing: g roughness, b metallic (r is
        // occlusion, unused by the deferred lighting pass).
        vec2 SampledMetallicRoughness = texture(MetallicRoughnessTexture, TransformUv(InUv, 1)).gb;
        Roughness *= SampledMetallicRoughness.x;
        Metallic *= SampledMetallicRoughness.y;
        BaseColor *= texture(AlbedoTexture, TransformUv(InUv, 0));
        Emission = Push.Emissive.rgb * texture(EmissiveTexture, TransformUv(InUv, 3)).rgb; // the glTF emissive formula

        // Tangent space from the screen-space derivatives of the position
        // and the UVs (no tangent vertex attribute, handles mirrored UVs).
        vec2 UvNormal = TransformUv(InUv, 2); // the normal map's own parametrization
        vec3 DeltaPositionX = dFdx(InViewPosition);
        vec3 DeltaPositionY = dFdy(InViewPosition);
        vec2 DeltaUvX = dFdx(UvNormal);
        vec2 DeltaUvY = dFdy(UvNormal);
        vec3 PositionPerpX = cross(DeltaPositionY, Normal);
        vec3 PositionPerpY = cross(Normal, DeltaPositionX);
        vec3 Tangent = PositionPerpX * DeltaUvX.x + PositionPerpY * DeltaUvY.x;
        vec3 Bitangent = PositionPerpX * DeltaUvX.y + PositionPerpY * DeltaUvY.y;
        float InverseSquare = inversesqrt(max(dot(Tangent, Tangent), dot(Bitangent, Bitangent)));
        vec3 TangentNormal = texture(NormalTexture, UvNormal).xyz * 2.0 - 1.0;

        TangentNormal.xy *= Push.MaterialParams.z;
        Normal = normalize(mat3(Tangent * InverseSquare, Bitangent * InverseSquare, Normal) * normalize(TangentNormal));
        ViewPosition = InViewPosition;
#else
        Emission = Push.Emissive.rgb;
        // reconstruct the view position from the fragment's own depth through
        // the inverse projection (the same reconstruction the deferred pass
        // applies to its pixels)
        vec4 Clip = vec4(gl_FragCoord.xy / Frame.Params.zw * 2.0 - 1.0, gl_FragCoord.z, 1.0);
        vec4 Reconstructed = Frame.InvProj * Clip;
        ViewPosition = Reconstructed.xyz / Reconstructed.w;
#endif

#ifdef SHADER_DOUBLE_SIDED
        if (!gl_FrontFacing)
        {
                Normal = -Normal;
        }
#endif

        uint GridX = uint(Frame.ClusterGrid.x);
        uint GridY = uint(Frame.ClusterGrid.y);
        uint SliceCount = uint(Frame.ClusterGrid.z);
        uint ClusterCount = uint(Frame.ClusterGrid.w);
        uint ClusterX = min(uint(gl_FragCoord.x) / TileSize, GridX - 1u);
        uint ClusterY = min(uint(gl_FragCoord.y) / TileSize, GridY - 1u);
        float Near = Frame.ClusterParams.x;
        float SliceScale = Frame.ClusterParams.z;
        uint Slice = uint(clamp(floor(SliceScale * log(-ViewPosition.z / Near)), 0.0, float(SliceCount) - 1.0));
        uint ClusterIndex = (ClusterX + ClusterY * GridX) * SliceCount + Slice; // tile major, like the binning pass

        vec3 View = normalize(-ViewPosition);
        // the ambient term turns into the gathered indirect irradiance while
        // the GI is active (a Lambertian: albedo / pi times the irradiance)
        vec3 Ambient = Frame.Ambient.rgb;
        if (Gi.Params.x > 0.5)
        {
                Ambient = GiIrradiance(ViewPosition, Normal) * (1.0 / 3.14159265);
        }
        vec3 Color = Ambient * BaseColor.rgb;
        if (dot(Frame.SunColor.rgb, Frame.SunColor.rgb) > 0.0)
        {
                vec3 Direction = normalize(-Frame.SunDirection.xyz);
                float NdotL = max(dot(Normal, Direction), 0.0);
                vec3 SunColor = Frame.SunColor.rgb * ShadowFactor(ViewPosition, Normal, NdotL); // the sun shadow term
                Color += Shade(BaseColor.rgb, Metallic, clamp(Roughness, 0.05, 1.0), Normal, View, Direction, SunColor);
        }

        uint Count = min(ClusterLightData[ClusterIndex], MaxLightsPerCluster);
        for (uint Light = 0u; Light < Count; ++Light)
        {
                uint LightIndex = ClusterLightData[ClusterCount + ClusterIndex * MaxLightsPerCluster + Light];
                vec4 PositionRadius = LightsData[LightIndex].PositionRadius;
                vec4 ColorIntensity = LightsData[LightIndex].ColorIntensity;
                vec3 ToLight = PositionRadius.xyz - ViewPosition;
                float Distance = length(ToLight);
                if (Distance < PositionRadius.w && Distance > 1e-4)
                {
                        vec3 Direction = ToLight / Distance;
                        // the falloff window: the smooth inverse-square reach
                        // ((1 - (d/R)^4)^2) keeps within a rounding of 1/d^2
                        // across the reach's inner half and eases to zero with
                        // a zero slope at the reach itself - no midpoint sag
                        // darkening the falloff, no last-tenth drop drawing the
                        // reach as a circle on the walls of a dark interior
                        float Reach = Distance / PositionRadius.w;
                        float ReachWindow = 1.0 - Reach * Reach * Reach * Reach;
                        float Window = ReachWindow * ReachWindow;
                        float Attenuation = Window / (Distance * Distance);
                        // the spot cone: the axis dot ramps over the penumbra between the
                        // outer and inner half-angle cosines (Blender's Spot Size and
                        // Blend); a point light keeps the neutral cone (SpotParams.y is 0,
                        // the mix stays 1)
                        vec4 SpotDirection = LightsData[LightIndex].SpotDirection;
                        vec4 SpotParams = LightsData[LightIndex].SpotParams;
                        float ConeDot = -dot(Direction, SpotDirection.xyz); // Direction points at the light, the axis away from it
                        float ConeFactor = mix(1.0, smoothstep(SpotDirection.w, SpotParams.x, ConeDot), SpotParams.y);
                        // the local light page of this light: the loop only reaches here
                        // when the light contributes, so a page-less light never samples.
                        // Below full quality the cluster visibility tier replaces the
                        // per-pixel PCF with the page's bit of the fragment's cluster - one
                        // buffer fetch, the binning pass baked it (no branching per pixel)
                        float LightNdotL = max(dot(Normal, Direction), 0.0);
                        uint PageIndex = floatBitsToUint(SpotParams.z);
                        float Shadow;
                        if (Local.LocalParams.z > 0.5 && PageIndex != 0xFFFFFFFFu)
                        {
                                Shadow = (ClusterShadowMasks[ClusterIndex] & (1u << PageIndex)) != 0u ? 0.0 : 1.0;
                        }
                        else
                        {
                                Shadow = LocalShadowFactor(ViewPosition, Normal, LightNdotL, ToLight, Distance, PageIndex);
                        }
                        Color += Shade(BaseColor.rgb, Metallic, clamp(Roughness, 0.05, 1.0), Normal, View, Direction,
                                ColorIntensity.rgb * ColorIntensity.w * Attenuation * ConeFactor * Shadow);
                }
        }

        Color += Emission * Push.Emissive.w;
        Color *= Frame.Params.y; // exposure, exactly like the deferred pass
        OutColor = vec4(Color, clamp(BaseColor.a, 0.0, 1.0));
}
