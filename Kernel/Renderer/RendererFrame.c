/*
        RendererFrame.c - the frame API (BeginFrame / DrawMesh / EndFrame) and
        the per-frame command recording: G-buffer pass, cluster light binning,
        clustered deferred lighting and the tone-mapped composition.
*/

#include "RendererInternal.h"
#include "../Gi/Gi.h" // the probe update pass records between the lighting and the resolve
#include "../Utils/Math.h"
#include "../Time/Time.h"

// Helpers

// Exponential smoothing for the frame time stats: the first sample seeds it.

static F32 RendererFrame_Smooth(F32 Current, F32 Value)
{
        return Current <= 0.0f ? Value : Current * 0.9f + Value * 0.1f;
}

// GPU pass times of the frame that just finished on this slot, into the stats.

static void RendererFrame_ReadTimestamps(RendererOutput* Output)
{
        U64 Ticks[RENDERER_TIMESTAMP_QUERIES];
        U64 Diff[RENDERER_TIMESTAMP_QUERIES - 1];
        U32 First = Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES;
        F32 Scale;
        U32 I;

        if (Output->TimestampPool == VK_NULL_HANDLE)
        {
                return;
        }
        // The frame fences start out signaled, so the first use of a slot
        // passes the fence wait before any of its command buffers has
        // executed and its queries are still uninitialized (a host-side
        // vkResetQueryPool would need the hostQueryReset feature). Instead
        // the slot is only read after its command buffer - which resets and
        // writes its queries - has completed a submission.
        if (!Output->Frames[Output->FrameIndex].TimestampsWritten)
        {
                return; // keep the previous stats
        }
        if (Vk.GetQueryPoolResults(GlobalRenderer.Device, Output->TimestampPool, First, RENDERER_TIMESTAMP_QUERIES,
                sizeof(Ticks), Ticks, sizeof(U64), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        {
                return; // never written or not ready yet: keep the previous values
        }
        // Subtract first and mask the difference afterwards: masking each
        // tick separately breaks the deltas whenever the counter wrapped
        // between two queries of one frame.
        for (I = 0; I + 1 < RENDERER_TIMESTAMP_QUERIES; ++I)
        {
                Diff[I] = Ticks[I + 1] - Ticks[I];
        }
        if (GlobalRenderer.TimestampValidBits > 0 && GlobalRenderer.TimestampValidBits < 64)
        {
                U64 Mask = ((U64)1 << GlobalRenderer.TimestampValidBits) - 1;

                for (I = 0; I < UTILS_ARRAY_COUNT(Diff); ++I)
                {
                        Diff[I] &= Mask;
                }
        }
        Scale = GlobalRenderer.TimestampPeriod / 1000000.0f; // timestamp ticks to milliseconds
        Output->Stats.GpuShadowsMs = (F32)Diff[0] * Scale;
        Output->Stats.GpuGBufferMs = (F32)Diff[1] * Scale;
        Output->Stats.GpuBinningMs = (F32)Diff[2] * Scale;
        Output->Stats.GpuLightingMs = (F32)Diff[3] * Scale;
        Output->Stats.GpuForwardMs = (F32)Diff[4] * Scale;
        Output->Stats.GpuGiMs = (F32)Diff[5] * Scale;
        Output->Stats.GpuTaaMs = (F32)Diff[6] * Scale;
        Output->Stats.GpuCompositionMs = (F32)Diff[7] * Scale;
        Output->Stats.LastGpuFrameMs = (F32)(Diff[0] + Diff[1] + Diff[2] + Diff[3] + Diff[4] + Diff[5] + Diff[6] + Diff[7]) * Scale;
        Output->Stats.SmoothedGpuFrameMs = RendererFrame_Smooth(Output->Stats.SmoothedGpuFrameMs, Output->Stats.LastGpuFrameMs);
}

// Radical inverse of Index in Base (the Halton sequence the TAA jitter walks:
// the low-discrepancy phases spread the subpixel offsets over 8 frames).

static F32 RendererFrame_Halton(U32 Index, U32 Base)
{
        F32 Fraction = 1.0f;
        F32 Result = 0.0f;

        while (Index > 0)
        {
                Fraction /= (F32)Base;
                Result += Fraction * (F32)(Index % Base);
                Index /= Base;
        }
        return Result;
}

/* The six boundary planes of a clip matrix (world to clip): the four side
 * frustum planes, near and far. The rows of the combined matrix (column
 * major storage) carry them directly; every plane normalizes, so the box
 * test below compares apples to apples. */
static void RendererFrame_ClipPlanes(F32 Planes[6][4], const F32 Matrix[16])
{
        // the row pairs: [row3+row0, row3-row0, row3+row1, row3-row1, row2, row3-row2]
        static const U32 RowIndices[6][2] = {
                { 3, 0 }, { 3, 0 }, { 3, 1 }, { 3, 1 }, { 2, 2 }, { 3, 2 }
        };
        static const F32 Signs[6] = { 1.0f, -1.0f, 1.0f, -1.0f, 1.0f, -1.0f };
        U32 P;

        for (P = 0; P < 6; ++P)
        {
                F32 Plane[4];
                F32 Length;
                U32 K;

                for (K = 0; K < 4; ++K)
                {
                        Plane[K] = Matrix[RowIndices[P][0] + K * 4] + Signs[P] * Matrix[RowIndices[P][1] + K * 4];
                }
                Length = sqrtf(Plane[0] * Plane[0] + Plane[1] * Plane[1] + Plane[2] * Plane[2]);
                if (Length > 1e-12f)
                {
                        for (K = 0; K < 4; ++K)
                        {
                                Planes[P][K] = Plane[K] / Length;
                        }
                }
                else
                {
                        memset(Planes[P], 0, sizeof(Planes[P])); // a degenerate plane rejects nothing
                }
        }
}

/* The axis-aligned box against the clip planes: the positive vertex (the
 * box corner furthest along each plane normal) must stay inside every
 * plane. An inverted box (Min > Max on an axis) carries no bounds: always
 * visible, the caller's shape for unbounded draws. */
static Bool RendererFrame_BoxVisible(const F32 Planes[6][4], const F32 Min[3], const F32 Max[3])
{
        U32 P;

        if (Min[0] > Max[0] || Min[1] > Max[1] || Min[2] > Max[2])
        {
                return true;
        }
        for (P = 0; P < 6; ++P)
        {
                const F32* Plane = Planes[P];
                F32 Positive[3];
                U32 K;

                for (K = 0; K < 3; ++K)
                {
                        Positive[K] = Plane[K] > 0.0f ? Max[K] : Min[K];
                }
                if (Plane[0] * Positive[0] + Plane[1] * Positive[1] + Plane[2] * Positive[2] + Plane[3] < 0.0f)
                {
                        return false;
                }
        }
        return true;
}

/* The sun shadow cascades (the shadow term of the GI design document: one
 * orthographic box per frustum slice, fitted in light space and snapped onto
 * its own texel grid). The light basis depends only on the sun direction and
 * the world up, the anchor the boxes snap around is itself snapped onto the
 * same grid, so a still sun keeps the world-space texel boundaries still -
 * the map only shimmers when the texel size itself changes (a resize). */
static void RendererFrame_WriteShadows(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, RendererGpuFrame* Uniform, const F32 InverseView[16])
{
        F32 SunDirection[3];
        F32 Up[3];
        F32 Basis[16]; // the light basis at an arbitrary fixed eye: only its axes are used
        F32 Right[3];
        F32 LightUp[3];
        F32 Forward[3];
        F32 Split[RENDERER_SHADOW_CASCADES];
        F32 Texel[RENDERER_SHADOW_CASCADES];
        F32 ShadowFar;
        F32 TanHalf;
        F32 Aspect;
        F32 AngularDiameter;
        F32 Length;
        U32 C;
        U32 K;

        Uniform->ShadowParams[0] = 0.0f; // off unless everything below lands
        Uniform->ShadowParams[1] = 1.0f; // the normal offset strength
        if (Environment == NULL || !Output->Shadows)
        {
                return; // no sun, or the shadows are switched off
        }
        Length = sqrtf(Environment->SunDirection[0] * Environment->SunDirection[0]
                + Environment->SunDirection[1] * Environment->SunDirection[1]
                + Environment->SunDirection[2] * Environment->SunDirection[2]);
        if (Length < 1e-6f)
        {
                return; // no sun: no shadows
        }
        for (K = 0; K < 3; ++K)
        {
                SunDirection[K] = Environment->SunDirection[K] / Length; // the light travel direction
        }
        // the basis up degenerates when the sun sits on the world up axis
        if (fabsf(SunDirection[1]) > 0.99f)
        {
                Up[0] = 0.0f;
                Up[1] = 0.0f;
                Up[2] = 1.0f;
        }
        else
        {
                Up[0] = 0.0f;
                Up[1] = 1.0f;
                Up[2] = 0.0f;
        }
        {
                F32 Origin[3] = { 0.0f, 0.0f, 0.0f };

                MathLookAt(Basis, Origin, SunDirection, Up); // forward = the sun travel direction
        }
        Right[0] = Basis[0];
        Right[1] = Basis[4];
        Right[2] = Basis[8];
        LightUp[0] = Basis[1];
        LightUp[1] = Basis[5];
        LightUp[2] = Basis[9];
        Forward[0] = -Basis[2];
        Forward[1] = -Basis[6];
        Forward[2] = -Basis[10];

        TanHalf = tanf(Camera->FovYRadians * 0.5f);
        Aspect = (F32)Output->Width / (F32)Output->Height;
        // Blender's default sun disc: 0.526 degrees
        AngularDiameter = Environment->SunAngularDiameter > 0.0f ? Environment->SunAngularDiameter : 0.0091829f;
        // the fitting range: a kilometres far plane must not blow the first
        // cascade to hundreds of metres and smear every penumbra, so the
        // cascades cover the bounded distance and the shadow term fades out
        // over its last tenth (the shaders read it from ShadowParams.z)
        ShadowFar = Camera->FarZ > RENDERER_SHADOW_DISTANCE ? RENDERER_SHADOW_DISTANCE : Camera->FarZ;
        Uniform->ShadowParams[2] = ShadowFar;
        for (C = 0; C < RENDERER_SHADOW_CASCADES; ++C)
        {
                F32 Blend = (F32)(C + 1) / (F32)RENDERER_SHADOW_CASCADES;
                F32 HalfExtent;

                // the practical split blend: geometric near the camera, uniform far
                Split[C] = 0.8f * Camera->NearZ * powf(ShadowFar / Camera->NearZ, Blend)
                        + 0.2f * (Camera->NearZ + (ShadowFar - Camera->NearZ) * Blend);
                // the texel size depends only on the cascade depth, the fov and the
                // resolution: never on the camera pose, so the grid stays put
                HalfExtent = Split[C] * TanHalf * (Aspect > 1.0f ? Aspect : 1.0f);
                Texel[C] = HalfExtent / (F32)(RENDERER_SHADOW_SIZE / 2);
        }
        for (C = 0; C < RENDERER_SHADOW_CASCADES; ++C)
        {
                F32 Near = C == 0 ? Camera->NearZ : Split[C - 1];
                F32 Far = Split[C];
                F32 CenterView[3];
                F32 Center[3];
                F32 Anchor[3];
                F32 Eye[3];
                F32 LightView[16];
                F32 Ortho[16];
                F32 LightClip[16];
                F32 MinR;
                F32 MaxR;
                F32 MinU;
                F32 MaxU;
                F32 MinD;
                F32 MaxD;
                F32 Margin;
                F32 Kernel;
                U32 Corner;

                // the slice center in world space, its anchor projection onto the
                // light axes snapped onto the texel grid (a still anchor keeps the
                // light-space origin on the grid, so the box snapping below is
                // world stable)
                CenterView[0] = 0.0f;
                CenterView[1] = 0.0f;
                CenterView[2] = -(Near + Far) * 0.5f;
                MathTransformPoint(InverseView, CenterView, Center);
                {
                        F32 R = Center[0] * Right[0] + Center[1] * Right[1] + Center[2] * Right[2];
                        F32 U = Center[0] * LightUp[0] + Center[1] * LightUp[1] + Center[2] * LightUp[2];
                        F32 D = Center[0] * Forward[0] + Center[1] * Forward[1] + Center[2] * Forward[2];

                        R = floorf(R / Texel[C] + 0.5f) * Texel[C];
                        U = floorf(U / Texel[C] + 0.5f) * Texel[C];
                        Anchor[0] = Right[0] * R + LightUp[0] * U + Forward[0] * D;
                        Anchor[1] = Right[1] * R + LightUp[1] * U + Forward[1] * D;
                        Anchor[2] = Right[2] * R + LightUp[2] * U + Forward[2] * D;
                }
                for (K = 0; K < 3; ++K)
                {
                        Eye[K] = Anchor[K] - SunDirection[K]; // one meter behind the anchor on the sun axis
                }
                MathLookAt(LightView, Eye, Anchor, Up);

                // the frustum slice corners (unjittered: the shadow map must not
                // swim with the TAA sample offsets), fitted in light space
                MinR = MinU = MinD = 1e30f;
                MaxR = MaxU = MaxD = -1e30f;
                for (Corner = 0; Corner < 8; ++Corner)
                {
                        F32 ViewCorner[3];
                        F32 WorldCorner[3];
                        F32 LightCorner[3];
                        F32 Z = (Corner & 4) != 0 ? Far : Near;

                        ViewCorner[0] = ((Corner & 1) != 0 ? TanHalf * Aspect : -TanHalf * Aspect) * Z;
                        ViewCorner[1] = (Corner & 2) != 0 ? TanHalf * Z : -TanHalf * Z;
                        ViewCorner[2] = -Z;
                        MathTransformPoint(InverseView, ViewCorner, WorldCorner);
                        MathTransformPoint(LightView, WorldCorner, LightCorner);
                        if (LightCorner[0] < MinR)
                        {
                                MinR = LightCorner[0];
                        }
                        if (LightCorner[0] > MaxR)
                        {
                                MaxR = LightCorner[0];
                        }
                        if (LightCorner[1] < MinU)
                        {
                                MinU = LightCorner[1];
                        }
                        if (LightCorner[1] > MaxU)
                        {
                                MaxU = LightCorner[1];
                        }
                        if (LightCorner[2] < MinD)
                        {
                                MinD = LightCorner[2];
                        }
                        if (LightCorner[2] > MaxD)
                        {
                                MaxD = LightCorner[2];
                        }
                }
                MinR = floorf(MinR / Texel[C]) * Texel[C];
                MaxR = ceilf(MaxR / Texel[C]) * Texel[C];
                MinU = floorf(MinU / Texel[C]) * Texel[C];
                MaxU = ceilf(MaxU / Texel[C]) * Texel[C];
                Margin = (MaxD - MinD) * 0.05f + 0.5f; // the box breathes past the geometry both ways
                MathOrtho(Ortho, MinR, MaxR, MinU, MaxU, MaxD + Margin, MinD - Margin);
                MathMultiply(LightClip, Ortho, LightView); // world space -> light clip
                MathMultiply(Uniform->ShadowViewProj[C], LightClip, InverseView); // view space -> light clip (the shaders work in view space)
                Uniform->ShadowSplit[C] = Far;
                Uniform->ShadowTexel[C] = Texel[C];
                Kernel = tanf(AngularDiameter * 0.5f) * Far / Texel[C]; // the sun disc's penumbra in texels
                Uniform->ShadowKernel[C] = Kernel < 0.75f ? 0.75f : (Kernel > 8.0f ? 8.0f : Kernel);
        }
        Uniform->ShadowParams[0] = 1.0f;
}

// Fill the frame uniform and the per-frame light buffer (view space)

static void RendererFrame_WriteUniforms(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, const RendererLight* Lights, U32 LightCount)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        RendererGpuFrame* Uniform = (RendererGpuFrame*)Frame->FrameUniform.Mapped;
        RendererGpuLight* GpuLights = (RendererGpuLight*)Frame->LightBuffer.Mapped;
        F32 UnjitteredViewProj[16];
        F32 InverseView[16];
        F32 Jitter[2] = { 0.0f, 0.0f };
        F32 Up[3] = { 0.0f, 1.0f, 0.0f };
        U32 I;

        MathLookAt(Uniform->View, Camera->Position, Camera->Target, Up);
        MathPerspective(Uniform->Proj, Camera->FovYRadians, (F32)Output->Width / (F32)Output->Height, Camera->NearZ, Camera->FarZ);
        // ViewProj must be Proj * View: GBuffer.vert evaluates
        // ViewProj * Model * pos, so the view transform has to be applied to
        // world space first and the projection last. The previous
        // View * Proj order projected world coordinates directly and pushed
        // every vertex outside the clip volume (0/216 vertices inside), so
        // the G-buffer stayed at its clear value and the screen was black.
        // UnjitteredViewProj is the TAA reprojection base of the NEXT frame.
        MathMultiply(UnjitteredViewProj, Uniform->Proj, Uniform->View);
        if (MathInverse(InverseView, Uniform->View))
        {
                // view space to the previous frame's clip space: the TAA pass
                // reprojects the reconstructed view position with it
                MathMultiply(Uniform->Reproject, Output->PrevViewProj, InverseView);
        }
        else
        {
                memset(Uniform->Reproject, 0, sizeof(Uniform->Reproject)); // unreachable for a valid camera
        }
        // the TAA subpixel jitter: an 8 phase Halton(2,3) walk, applied as a
        // clip space translation. The offset is baked into the z column
        // (Proj[8] / Proj[9], column-major) on purpose: the perspective
        // divide is by clip.w = -z_view, so a z-proportional clip offset
        // becomes a constant NDC offset (adding at [12]/[13] would multiply
        // the input w = 1 instead and the offset would vary with depth).
        // Adding +k at [8] shifts the raster by -k texels (clip.x gains
        // k*z, divided by -z), so the jitter is SUBTRACTED: the raster
        // moves by +Jitter texels, the direction the resolve pass assumes
        // when it offsets the history lookup by +Jitter.zw. The previous
        // sign sampled the history up to a texel away from where the
        // points actually landed, and the feedback never converged: edges
        // and geometry visibly shook. Without antialiasing the jitter
        // stays zero.
        if (Output->AntiAliasing)
        {
                U32 Phase = Output->Stats.FrameCount % 8 + 1;

                Jitter[0] = RendererFrame_Halton(Phase, 2) - 0.5f;
                Jitter[1] = RendererFrame_Halton(Phase, 3) - 0.5f;
        }
        Uniform->Proj[8] -= 2.0f * Jitter[0] / (F32)Output->Width;
        Uniform->Proj[9] -= 2.0f * Jitter[1] / (F32)Output->Height;
        MathMultiply(Uniform->ViewProj, Uniform->Proj, Uniform->View);
        if (!MathInverse(Uniform->InvProj, Uniform->Proj))
        {
                memset(Uniform->InvProj, 0, sizeof(Uniform->InvProj)); // unreachable for a valid camera
        }
        Uniform->Jitter[0] = Jitter[0];
        Uniform->Jitter[1] = Jitter[1];
        Uniform->Jitter[2] = Output->PrevJitter[0];
        Uniform->Jitter[3] = Output->PrevJitter[1];
        Uniform->TaaParams[0] = Output->AntiAliasing ? 0.9f : 0.0f; // history feedback (0: the resolve copies)
        Uniform->TaaParams[1] = Output->HistoryValid ? 1.0f : 0.0f;
        Uniform->TaaParams[2] = 0.0f;
        Uniform->TaaParams[3] = 0.0f;
        Uniform->ClusterGrid[0] = (F32)Output->Cluster.GridX;
        Uniform->ClusterGrid[1] = (F32)Output->Cluster.GridY;
        Uniform->ClusterGrid[2] = (F32)Output->Cluster.GridZ;
        Uniform->ClusterGrid[3] = (F32)Output->Cluster.ClusterCount;
        Uniform->ClusterParams[0] = Camera->NearZ;
        Uniform->ClusterParams[1] = Camera->FarZ;
        Uniform->ClusterParams[2] = (F32)Output->Cluster.GridZ / logf(Camera->FarZ / Camera->NearZ); // slice scale
        Uniform->ClusterParams[3] = 0.0f;
        Uniform->ViewPosition[0] = Camera->Position[0];
        Uniform->ViewPosition[1] = Camera->Position[1];
        Uniform->ViewPosition[2] = Camera->Position[2];
        Uniform->ViewPosition[3] = 0.0f;

        if (Environment)
        {
                F32* View = Uniform->View;

                Uniform->Ambient[0] = Environment->AmbientColor[0];
                Uniform->Ambient[1] = Environment->AmbientColor[1];
                Uniform->Ambient[2] = Environment->AmbientColor[2];
                Uniform->Ambient[3] = 0.0f;
                // rotate the sun direction into view space (w = 0)
                Uniform->SunDirection[0] = View[0] * Environment->SunDirection[0] + View[4] * Environment->SunDirection[1] + View[8] * Environment->SunDirection[2];
                Uniform->SunDirection[1] = View[1] * Environment->SunDirection[0] + View[5] * Environment->SunDirection[1] + View[9] * Environment->SunDirection[2];
                Uniform->SunDirection[2] = View[2] * Environment->SunDirection[0] + View[6] * Environment->SunDirection[1] + View[10] * Environment->SunDirection[2];
                Uniform->SunDirection[3] = 0.0f;
                Uniform->SunColor[0] = Environment->SunColor[0];
                Uniform->SunColor[1] = Environment->SunColor[1];
                Uniform->SunColor[2] = Environment->SunColor[2];
                Uniform->SunColor[3] = 0.0f;
                Uniform->Params[1] = Environment->Exposure;
                Frame->ToneMap = Environment->ToneMapping <= RendererToneMapLinear ? Environment->ToneMapping : RendererToneMapAgX;
        }
        else
        {
                Uniform->Ambient[0] = 0.0f;
                Uniform->Ambient[1] = 0.0f;
                Uniform->Ambient[2] = 0.0f;
                Uniform->Ambient[3] = 0.0f;
                memset(Uniform->SunDirection, 0, sizeof(Uniform->SunDirection));
                memset(Uniform->SunColor, 0, sizeof(Uniform->SunColor));
                Uniform->Params[1] = 1.0f;
                Frame->ToneMap = RendererToneMapAgX;
        }
        Uniform->Params[0] = (F32)LightCount;
        Uniform->Params[2] = (F32)Output->Width; // the binning shader clips the last tile to the screen
        Uniform->Params[3] = (F32)Output->Height;
        RendererFrame_WriteShadows(Output, Camera, Environment, Uniform, InverseView); // no sun or shadows off leaves ShadowParams.x at 0

        for (I = 0; I < LightCount; ++I)
        {
                RendererGpuLight* Gpu = &GpuLights[I];
                F32 ViewPosition[3];

                MathTransformPoint(Uniform->View, Lights[I].Position, ViewPosition);
                Gpu->PositionRadius[0] = ViewPosition[0];
                Gpu->PositionRadius[1] = ViewPosition[1];
                Gpu->PositionRadius[2] = ViewPosition[2];
                Gpu->PositionRadius[3] = Lights[I].Radius > 0.0f ? Lights[I].Radius : 0.1f;
                Gpu->ColorIntensity[0] = Lights[I].Color[0];
                Gpu->ColorIntensity[1] = Lights[I].Color[1];
                Gpu->ColorIntensity[2] = Lights[I].Color[2];
                Gpu->ColorIntensity[3] = Lights[I].Intensity;
                // the spot cone (Blender's Spot Size and Blend): the aim rotates
                // into view space (a rigid transform keeps the unit length), the w
                // pair carries the outer and inner half-angle cosines; a point
                // light carries the neutral cone, where the shader's mix stays 1
                if (Lights[I].OuterCone > 0.0f && Lights[I].OuterCone < 3.14159265f)
                {
                        F32 Direction[3];
                        F32 Length;
                        U32 K;

                        Length = 0.0f;
                        for (K = 0; K < 3; ++K)
                        {
                                Length += Lights[I].Direction[K] * Lights[I].Direction[K];
                        }
                        Length = sqrtf(Length);
                        if (Length > 1e-6f)
                        {
                                for (K = 0; K < 3; ++K)
                                {
                                        Direction[K] = Lights[I].Direction[K] / Length;
                                }
                                Gpu->SpotDirection[0] = Uniform->View[0] * Direction[0] + Uniform->View[4] * Direction[1] + Uniform->View[8] * Direction[2];
                                Gpu->SpotDirection[1] = Uniform->View[1] * Direction[0] + Uniform->View[5] * Direction[1] + Uniform->View[9] * Direction[2];
                                Gpu->SpotDirection[2] = Uniform->View[2] * Direction[0] + Uniform->View[6] * Direction[1] + Uniform->View[10] * Direction[2];
                        }
                        else
                        {
                                Gpu->SpotDirection[0] = 0.0f;
                                Gpu->SpotDirection[1] = 0.0f;
                                Gpu->SpotDirection[2] = -1.0f; // no aim in the data: straight down the view axis
                        }
                        Gpu->SpotDirection[3] = cosf(Lights[I].OuterCone);
                        Gpu->SpotParams[0] = cosf(Lights[I].InnerCone > 0.0f && Lights[I].InnerCone < Lights[I].OuterCone * 0.995f
                                ? Lights[I].InnerCone : Lights[I].OuterCone * 0.85f); // Blender's default Blend: a 15 percent penumbra
                        Gpu->SpotParams[1] = 1.0f;
                }
                else
                {
                        Gpu->SpotDirection[0] = 0.0f;
                        Gpu->SpotDirection[1] = 0.0f;
                        Gpu->SpotDirection[2] = -1.0f;
                        Gpu->SpotDirection[3] = -2.0f;
                        Gpu->SpotParams[0] = -1.0f; // the neutral cone: the smoothstep never ramps, the mix stays 1
                        Gpu->SpotParams[1] = 0.0f;
                }
        }

        // this frame's unjittered state becomes the next frame's reprojection
        memcpy(Output->PrevViewProj, UnjitteredViewProj, sizeof(UnjitteredViewProj));
        Output->PrevJitter[0] = Jitter[0];
        Output->PrevJitter[1] = Jitter[1];
}

// Rebuild the swapchain and the render targets for the current window size.
// The new objects are created before the old ones are retired (the old
// swapchain is passed as oldSwapchain), so a transient failure - one
// OUT_OF_DEVICE_MEMORY or a lost surface notification - leaves the previous
// targets in place and the next BeginFrame simply retries instead of failing
// forever.

static Bool RendererFrame_RecreateTargets(RendererOutput* Output)
{
        VkSwapchainKHR OldSwapchain;
        VkImage OldImages[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkImageView OldViews[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkSemaphore OldSemaphores[RENDERER_MAX_SWAPCHAIN_IMAGES];
        RendererImage OldAlbedo;
        RendererImage OldNormal;
        RendererImage OldEmissive;
        RendererImage OldDepth;
        RendererImage OldHdr;
        RendererImage OldResolve[2];
        RendererClusterGrid OldCluster;
        U32 OldImageCount;
        U32 OldWidth;
        U32 OldHeight;
        VkFormat OldFormat;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        U32 I;

        if (Vk.DeviceWaitIdle(GlobalRenderer.Device) != VK_SUCCESS)
        {
                return false; // device lost: destroying and recreating cannot succeed either
        }
        UiWindow_GetFramebufferSize(Output->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                return false; // minimized or gone: skipped until the window is back
        }
        OldFormat = Output->SwapchainFormat; // captured before the format query overwrites it
        if (!RendererSwapchain_ChooseSurfaceFormat(Output))
        {
                Output->SwapchainFormat = OldFormat; // the old swapchain still uses it
                return false;
        }

        // Snapshot the previous targets: restored untouched if anything below
        // fails, so the module never ends up without a working swapchain.
        OldSwapchain = Output->Swapchain;
        OldImageCount = Output->ImageCount;
        OldWidth = Output->Width;
        OldHeight = Output->Height;
        memcpy(OldImages, Output->SwapchainImages, sizeof(OldImages));
        memcpy(OldViews, Output->SwapchainViews, sizeof(OldViews));
        memcpy(OldSemaphores, Output->RenderSemaphores, sizeof(OldSemaphores));
        OldAlbedo = Output->Albedo;
        OldNormal = Output->Normal;
        OldEmissive = Output->Emissive;
        OldDepth = Output->Depth;
        OldHdr = Output->Hdr;
        OldResolve[0] = Output->Resolve[0];
        OldResolve[1] = Output->Resolve[1];
        OldCluster = Output->Cluster;

        memset(Output->SwapchainImages, 0, sizeof(Output->SwapchainImages));
        memset(Output->SwapchainViews, 0, sizeof(Output->SwapchainViews));
        memset(Output->RenderSemaphores, 0, sizeof(Output->RenderSemaphores));
        memset(&Output->Albedo, 0, sizeof(Output->Albedo));
        memset(&Output->Normal, 0, sizeof(Output->Normal));
        memset(&Output->Emissive, 0, sizeof(Output->Emissive));
        memset(&Output->Depth, 0, sizeof(Output->Depth));
        memset(&Output->Hdr, 0, sizeof(Output->Hdr));
        memset(&Output->Resolve, 0, sizeof(Output->Resolve));
        memset(&Output->Cluster, 0, sizeof(Output->Cluster));
        Output->Swapchain = VK_NULL_HANDLE;
        Output->ImageCount = 0;
        Output->Width = (U32)WindowWidth;
        Output->Height = (U32)WindowHeight;

        if (!RendererSwapchain_CreateTargets(Output, OldSwapchain)
                || (Output->SwapchainFormat != Output->PipelineFormat
                && !RendererPipeline_RecreateCompositionPipeline(Output, Output->SwapchainFormat)))
        {
                // Drop the half-created new objects and put the snapshot back.
                RendererSwapchain_DestroyTargets(Output);
                Output->Swapchain = OldSwapchain;
                Output->ImageCount = OldImageCount;
                Output->Width = OldWidth;
                Output->Height = OldHeight;
                Output->SwapchainFormat = OldFormat;
                memcpy(Output->SwapchainImages, OldImages, sizeof(OldImages));
                memcpy(Output->SwapchainViews, OldViews, sizeof(OldViews));
                memcpy(Output->RenderSemaphores, OldSemaphores, sizeof(OldSemaphores));
                Output->Albedo = OldAlbedo;
                Output->Normal = OldNormal;
                Output->Emissive = OldEmissive;
                Output->Depth = OldDepth;
                Output->Hdr = OldHdr;
                Output->Resolve[0] = OldResolve[0];
                Output->Resolve[1] = OldResolve[1];
                Output->Cluster = OldCluster;
                RendererPipeline_UpdateDescriptors(Output);
                Output->Stats.ClusterCount = Output->Cluster.ClusterCount;
                Output->Stats.Width = Output->Width;
                Output->Stats.Height = Output->Height;
                return false; // the old swapchain was retired by the create attempt: the acquire below reports out of date and the next frame retries
        }

        // Retire the snapshot: everything was idle since the wait above.
        RendererMemory_DestroyBuffer(&OldCluster.Lights);
        RendererMemory_DestroyImage(&OldResolve[1]);
        RendererMemory_DestroyImage(&OldResolve[0]);
        RendererMemory_DestroyImage(&OldHdr);
        RendererMemory_DestroyImage(&OldDepth);
        RendererMemory_DestroyImage(&OldEmissive);
        RendererMemory_DestroyImage(&OldNormal);
        RendererMemory_DestroyImage(&OldAlbedo);
        for (I = 0; I < OldImageCount; ++I)
        {
                if (OldViews[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroyImageView(GlobalRenderer.Device, OldViews[I], NULL);
                }
                if (OldSemaphores[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroySemaphore(GlobalRenderer.Device, OldSemaphores[I], NULL);
                }
        }
        if (OldSwapchain != VK_NULL_HANDLE)
        {
                Vk.DestroySwapchainKHR(GlobalRenderer.Device, OldSwapchain, NULL);
        }
        return true;
}

// Frame API

Bool RendererOutput_BeginFrame(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, const RendererLight* Lights, U32 LightCount)
{
        RendererFrame* Frame;
        VkResult Result;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        F64 WaitStart;

        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE || Camera == NULL
                || Camera->NearZ <= 0.0f || Camera->FarZ <= Camera->NearZ || Camera->FovYRadians <= 0.0f)
        {
                return false;
        }
        if (Output->FrameBegun)
        {
                return false;
        }
        if (LightCount > RENDERER_MAX_LIGHTS)
        {
                LightCount = RENDERER_MAX_LIGHTS; // the rest is silently dropped
        }
        if (LightCount > 0 && Lights == NULL)
        {
                LightCount = 0; // a NULL array with a nonzero count must not reach WriteUniforms
        }
        Output->Stats.LightCount = LightCount;
        Output->LastFrameStart = Time_NowSeconds(); // before the waits, so the CPU time includes frame pacing

        UiWindow_GetFramebufferSize(Output->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                // minimized: frame skipped, nothing submitted, no fence state touched
                Output->FrameBegun = true;
                Output->FrameValid = false;
                return true;
        }
        if (Output->Recreate || (U32)WindowWidth != Output->Width || (U32)WindowHeight != Output->Height)
        {
                if (!RendererFrame_RecreateTargets(Output))
                {
                        return false; // the previous targets were restored: the next BeginFrame retries
                }
                Output->Recreate = false;
        }

        Frame = &Output->Frames[Output->FrameIndex];
        WaitStart = Time_NowSeconds();
        if (!RendererCore_WaitFenceBounded(Frame->Fence))
        {
                return false;
        }
        Output->Stats.LastCpuFenceWaitMs = Time_ElapsedMilliseconds(WaitStart);
        Output->Stats.SmoothedCpuFenceWaitMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuFenceWaitMs, Output->Stats.LastCpuFenceWaitMs);
        // One queue, submissions execute in order: the slot fence that just
        // signaled was last used by the submission FrameSlotCount frames ago,
        // so everything up to that one has finished. The deferred deletions
        // key off this serial (RendererMemory.c).
        if (Output->SubmissionSerial >= Output->FrameSlotCount)
        {
                U32 Completed = Output->SubmissionSerial + 1 - Output->FrameSlotCount;

                if (Completed > Output->CompletedSerial)
                {
                        Output->CompletedSerial = Completed;
                }
        }
        RendererFrame_ReadTimestamps(Output); // the fence wait above guarantees the slot's submitted command buffer has completed
        Vk.ResetFences(GlobalRenderer.Device, 1, &Frame->Fence);
        RendererFrame_WriteUniforms(Output, Camera, Environment, Lights, LightCount);

        WaitStart = Time_NowSeconds();
        Result = Vk.AcquireNextImageKHR(GlobalRenderer.Device, Output->Swapchain, UINT64_MAX, Frame->AcquireSemaphore, VK_NULL_HANDLE, &Output->ImageIndex);
        if (Result == VK_ERROR_OUT_OF_DATE_KHR)
        {
                if (!RendererFrame_RecreateTargets(Output))
                {
                        RendererCore_SignalFenceBounded(Frame->Fence, VK_NULL_HANDLE); // keep the fence invariant: it was reset above
                        return false;
                }
                Result = Vk.AcquireNextImageKHR(GlobalRenderer.Device, Output->Swapchain, UINT64_MAX, Frame->AcquireSemaphore, VK_NULL_HANDLE, &Output->ImageIndex);
        }
        Output->Stats.LastCpuAcquireWaitMs = Time_ElapsedMilliseconds(WaitStart);
        Output->Stats.SmoothedCpuAcquireWaitMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuAcquireWaitMs, Output->Stats.LastCpuAcquireWaitMs);
        if (Result != VK_SUCCESS && Result != VK_SUBOPTIMAL_KHR)
        {
                RendererCore_SignalFenceBounded(Frame->Fence, VK_NULL_HANDLE);
                return false;
        }
        if (Result == VK_SUBOPTIMAL_KHR)
        {
                Output->Recreate = true;
        }
        // a mid-frame recreate (the out-of-date acquire above) invalidated the
        // history after the uniforms were written: patch the TAA flag so the
        // resolve copies instead of reading the fresh, empty image
        ((RendererGpuFrame*)Frame->FrameUniform.Mapped)->TaaParams[1] = Output->HistoryValid ? 1.0f : 0.0f;
        ContainerArray_Clear(Output->Draws); // the buffers and the capacities stay
        ContainerArray_Clear(Output->ForwardDraws);
        Output->FrameBegun = true;
        Output->FrameValid = true;
        return true;
}

Bool RendererOutput_DrawMesh(RendererOutput* Output, RendererMeshHandle Mesh, const F32 Transform[16])
{
        RendererDraw Draw;
        const RendererMesh* Record;

        if (!GlobalRenderer.Initialized || Output == NULL || Mesh == RENDERER_MESH_INVALID || Transform == NULL
                || !Output->FrameBegun || !Output->FrameValid
                || (Record = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Mesh)) == NULL) // a stale handle draws nothing
        {
                return false;
        }
        Draw.Mesh = Mesh;
        memcpy(Draw.Model, Transform, sizeof(F32) * 16);
        // the world box: the mesh's local box through the model transform
        // (the eight corners, axis aligned again); a mesh without bounds
        // keeps the inverted sentinel and never culls
        if (Record->BoundsMin[0] > Record->BoundsMax[0] || Record->BoundsMin[1] > Record->BoundsMax[1]
                || Record->BoundsMin[2] > Record->BoundsMax[2])
        {
                Draw.BoundsMin[0] = 1.0f;
                Draw.BoundsMax[0] = -1.0f;
                Draw.BoundsMin[1] = Draw.BoundsMin[2] = Draw.BoundsMax[1] = Draw.BoundsMax[2] = 0.0f;
        }
        else
        {
                F32 Corner[3];
                U32 CornerIndex;

                Draw.BoundsMin[0] = Draw.BoundsMin[1] = Draw.BoundsMin[2] = 1e30f;
                Draw.BoundsMax[0] = Draw.BoundsMax[1] = Draw.BoundsMax[2] = -1e30f;
                for (CornerIndex = 0; CornerIndex < 8; ++CornerIndex)
                {
                        F32 World[3];
                        U32 K;

                        for (K = 0; K < 3; ++K)
                        {
                                Corner[K] = (CornerIndex & (1 << K)) != 0 ? Record->BoundsMax[K] : Record->BoundsMin[K];
                        }
                        MathTransformPoint(Draw.Model, Corner, World);
                        for (K = 0; K < 3; ++K)
                        {
                                if (World[K] < Draw.BoundsMin[K])
                                {
                                        Draw.BoundsMin[K] = World[K];
                                }
                                if (World[K] > Draw.BoundsMax[K])
                                {
                                        Draw.BoundsMax[K] = World[K];
                                }
                        }
                }
        }
        if (ContainerArray_Push(Output->Draws, &Draw) == NULL) // the array keeps its state, the draw is skipped
        {
                return false;
        }
        return true;
}

Bool RendererOutput_EndFrame(RendererOutput* Output)
{
        Bool Success;

        if (!GlobalRenderer.Initialized || Output == NULL || !Output->FrameBegun)
        {
                return false;
        }
        Output->FrameBegun = false;
        if (!Output->FrameValid)
        {
                return true; // minimized frame: nothing recorded, nothing submitted
        }
        Output->Stats.CulledDraws = 0;
        Success = RendererFrame_Record(Output) && RendererFrame_RecordComposition(Output);
        if (Success)
        {
                Success = RendererFrame_Submit(Output);
        }
        else
        {
                RendererFrame* Frame = &Output->Frames[Output->FrameIndex];

                RendererCore_SignalFenceBounded(Frame->Fence, Frame->AcquireSemaphore); // keep the fence invariant and retire the acquire
        }
        if (Success)
        {
                // the resolve just written becomes the next frame's history
                Output->ResolveIndex = 1 - Output->ResolveIndex;
                Output->HistoryValid = true;
        }
        else
        {
                Output->HistoryValid = false; // a failed frame left the history unreliable: the next resolve copies
        }
        Output->Stats.DrawCalls = ContainerArray_GetCount(Output->Draws);
        Output->Stats.FrameCount = Success ? Output->Stats.FrameCount + 1 : Output->Stats.FrameCount;
        Output->Stats.ClusterCount = Output->Cluster.ClusterCount;
        Output->Stats.LastCpuFrameMs = Time_ElapsedMilliseconds(Output->LastFrameStart);
        Output->Stats.SmoothedCpuFrameMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuFrameMs, Output->Stats.LastCpuFrameMs);
        Output->FrameIndex = (Output->FrameIndex + 1) % Output->FrameSlotCount;
        return Success;
}

Bool RendererOutput_SetVsync(RendererOutput* Output, Bool Vsync)
{
        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE)
        {
                return false;
        }
        if (Output->PresentModeHasVsync != Vsync)
        {
                Output->PresentModeHasVsync = Vsync;
                Output->Recreate = true; // the swapchain is rebuilt with the new present mode at the next BeginFrame (the pipelines stay)
        }
        return true;
}

Bool RendererOutput_SetAntiAliasing(RendererOutput* Output, Bool Enabled)
{
        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE)
        {
                return false;
        }
        Output->AntiAliasing = Enabled; // the resolve runs either way: off stops the jitter and the history blend (a copy), on resumes them
        return true;
}

Bool RendererOutput_SetShadows(RendererOutput* Output, Bool Enabled)
{
        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE)
        {
                return false;
        }
        Output->Shadows = Enabled; // off stops the cascade passes and the shadow term of the light passes
        return true;
}

Bool RendererOutput_GetStats(const RendererOutput* Output, RendererStats* Out)
{
        if (Output == NULL || Out == NULL)
        {
                return false;
        }
        *Out = Output->Stats;
        return true;
}

// Command recording

Bool RendererFrame_Record(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkCommandBuffer Command = Frame->Command;
        VkCommandBufferBeginInfo BeginInfo;
        VkImageMemoryBarrier2 ImageBarriers[7];
        VkBufferMemoryBarrier2 BufferBarriers[1];
        VkDependencyInfo Dependency;
        VkClearValue ClearValues[4];
        VkRenderingAttachmentInfo ColorAttachments[3];
        VkRenderingAttachmentInfo DepthAttachment;
        VkRenderingInfo RenderingInfo;
        VkViewport Viewport;
        VkRect2D Scissor;

        Vk.ResetCommandBuffer(Command, 0);
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }

        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                U32 First = Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES;

                Vk.CmdResetQueryPool(Command, Output->TimestampPool, First, RENDERER_TIMESTAMP_QUERIES);
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, Output->TimestampPool, First + 0);
        }

        // (1) transition the render targets into their write layouts. The src
        // stages cover the previous (still in flight) frame's accesses of the
        // shared targets; the swapchain image is ordered by the acquire
        // semaphore / present chain instead and transitions in the composition
        // command buffer.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].image = Output->Albedo.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        ImageBarriers[1] = ImageBarriers[0];
        ImageBarriers[1].image = Output->Normal.Image;
        ImageBarriers[2] = ImageBarriers[0];
        ImageBarriers[2].image = Output->Emissive.Image;
        ImageBarriers[3].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[3].srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[3].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[3].dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[3].dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[3].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[3].newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[3].image = Output->Depth.Image;
        ImageBarriers[3].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[3].subresourceRange.levelCount = 1;
        ImageBarriers[3].subresourceRange.layerCount = 1;
        ImageBarriers[4].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[4].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ImageBarriers[4].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[4].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[4].dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[4].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[4].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[4].image = Output->Hdr.Image;
        ImageBarriers[4].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[4].subresourceRange.levelCount = 1;
        ImageBarriers[4].subresourceRange.layerCount = 1;
        // The resolve pair: the image this frame writes is fully overwritten
        // (the UNDEFINED old layout discards the stale contents), while the
        // history image keeps its contents - both barriers also order the
        // previous, still in flight frames' TAA writes, history reads and
        // composition reads of the ping-pong pair.
        ImageBarriers[5] = ImageBarriers[4];
        ImageBarriers[5].image = Output->Resolve[Output->ResolveIndex].Image;
        ImageBarriers[6].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[6].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[6].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[6].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[6].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[6].oldLayout = Output->HistoryValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[6].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[6].image = Output->Resolve[1 - Output->ResolveIndex].Image;
        ImageBarriers[6].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[6].subresourceRange.levelCount = 1;
        ImageBarriers[6].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 7;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        // The host writes (uniforms, lights) stay in host-coherent mapped
        // memory: the queue submit makes them available, no barrier needed.

        // (2) the sun shadow cascades: every cascade renders through its own
        // layer view with its own ortho matrix (the matrix rides the push
        // constants per draw), the whole map discards every frame. Nothing
        // casts (shadows off, no sun): the timestamp still lands so the
        // pass's span reads as zero.
        if (((const RendererGpuFrame*)Frame->FrameUniform.Mapped)->ShadowParams[0] > 0.5f)
        {
                const RendererDraw* ShadowDraws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                const RendererGpuFrame* ShadowUniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
                U32 ShadowDrawCount = ContainerArray_GetCount(Output->Draws);
                F32 CascadePlanes[RENDERER_SHADOW_CASCADES][6][4]; // each cascade's fitted light box in world space
                VkImageMemoryBarrier2 ShadowBarrier;
                VkRenderingAttachmentInfo ShadowAttachment;
                VkRenderingInfo ShadowInfo;
                VkViewport ShadowViewport;
                VkRect2D ShadowScissor;
                U32 C;
                U32 D;
                U32 BoundVariant = (U32)-1;

                for (C = 0; C < RENDERER_SHADOW_CASCADES; ++C)
                {
                        F32 ClipWorld[16];

                        MathMultiply(ClipWorld, ShadowUniform->ShadowViewProj[C], ShadowUniform->View); // world -> light clip
                        RendererFrame_ClipPlanes(CascadePlanes[C], ClipWorld);
                }

                memset(&ShadowBarrier, 0, sizeof(ShadowBarrier));
                ShadowBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                ShadowBarrier.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; // the previous frame's light passes sampled it
                ShadowBarrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                ShadowBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ShadowBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                ShadowBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // discard: every cascade clears
                ShadowBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowBarrier.image = Output->Shadow.Image;
                ShadowBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                ShadowBarrier.subresourceRange.levelCount = 1;
                ShadowBarrier.subresourceRange.layerCount = RENDERER_SHADOW_CASCADES;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &ShadowBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);

                ShadowViewport.x = 0.0f;
                ShadowViewport.y = 0.0f;
                ShadowViewport.width = (F32)RENDERER_SHADOW_SIZE;
                ShadowViewport.height = (F32)RENDERER_SHADOW_SIZE;
                ShadowViewport.minDepth = 0.0f;
                ShadowViewport.maxDepth = 1.0f;
                ShadowScissor.offset.x = 0;
                ShadowScissor.offset.y = 0;
                ShadowScissor.extent.width = RENDERER_SHADOW_SIZE;
                ShadowScissor.extent.height = RENDERER_SHADOW_SIZE;
                memset(&ShadowAttachment, 0, sizeof(ShadowAttachment));
                ShadowAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                ShadowAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                ShadowAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                ShadowAttachment.clearValue.depthStencil.depth = 1.0f;
                ShadowAttachment.clearValue.depthStencil.stencil = 0;
                memset(&ShadowInfo, 0, sizeof(ShadowInfo));
                ShadowInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                ShadowInfo.renderArea.extent.width = RENDERER_SHADOW_SIZE;
                ShadowInfo.renderArea.extent.height = RENDERER_SHADOW_SIZE;
                ShadowInfo.layerCount = 1;
                ShadowInfo.pDepthAttachment = &ShadowAttachment;
                for (C = 0; C < RENDERER_SHADOW_CASCADES; ++C)
                {
                        ShadowAttachment.imageView = Output->ShadowLayerViews[C];
                        Vk.CmdBeginRendering(Command, &ShadowInfo);
                        Vk.CmdSetViewport(Command, 0, 1, &ShadowViewport);
                        Vk.CmdSetScissor(Command, 0, 1, &ShadowScissor);
                        // local -> light clip, per cascade the world transform of the
                        // fitted light box composed ahead of the draws (the cascade's
                        // ShadowViewProj maps view space; the vertex stage feeds it
                        // local positions, so each draw rides View * Model through it)
                        F32 LightClip[16];

                        MathMultiply(LightClip, ShadowUniform->ShadowViewProj[C], ShadowUniform->View);
                        for (D = 0; D < ShadowDrawCount; ++D)
                        {
                                const RendererDraw* Draw = &ShadowDraws[D];
                                const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                                F32 ShadowPush[28]; // cascade light view-projection, alpha cutoff, the base color Mapping node transform
                                VkDeviceSize Offset = 0;

                                if (!RendererFrame_BoxVisible(CascadePlanes[C], Draw->BoundsMin, Draw->BoundsMax))
                                {
                                        continue; // outside this cascade's fitted light box: it cannot shadow the slice
                                }
                                if (Mesh == NULL || Mesh->ShadowVariant == (U32)-1)
                                {
                                        continue; // a stale handle, or a mesh that never casts (the blended glass)
                                }
                                if (Mesh->ShadowVariant != BoundVariant)
                                {
                                        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ShadowPipelines[Mesh->ShadowVariant]);
                                        BoundVariant = Mesh->ShadowVariant;
                                }
                                MathMultiply(ShadowPush, LightClip, Draw->Model);
                                ShadowPush[16] = Mesh->AlphaCutoff;
                                ShadowPush[17] = 0.0f;
                                ShadowPush[18] = 0.0f;
                                ShadowPush[19] = 0.0f;
                                memcpy(&ShadowPush[20], Mesh->UvTransforms[0], sizeof(F32) * 8); // the base color slot (the cutout alpha)
                                Vk.CmdPushConstants(Command, Output->ShadowPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 28, ShadowPush);
                                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ShadowPipelineLayout, 0, 1, &Mesh->MaterialSet, 0, NULL);
                                Vk.CmdBindVertexBuffers(Command, 0, 1, &Mesh->VertexBuffer.Buffer, &Offset);
                                Vk.CmdBindIndexBuffer(Command, Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                                Vk.CmdDrawIndexed(Command, Mesh->IndexCount, 1, 0, 0, 0);
                        }
                        Vk.CmdEndRendering(Command);
                }
                if (Output->TimestampPool != VK_NULL_HANDLE)
                {
                        Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 1);
                }
                // hand the map to the light passes: the lighting compute and
                // the forward fragment stage sample it
                memset(&ShadowBarrier, 0, sizeof(ShadowBarrier));
                ShadowBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                ShadowBarrier.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ShadowBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                ShadowBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ShadowBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                ShadowBarrier.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ShadowBarrier.image = Output->Shadow.Image;
                ShadowBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                ShadowBarrier.subresourceRange.levelCount = 1;
                ShadowBarrier.subresourceRange.layerCount = RENDERER_SHADOW_CASCADES;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &ShadowBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }
        else if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                // no shadows this frame: the timestamp still lands so the
                // pass's span reads as zero (an unwritten query would
                // corrupt the following deltas)
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 1);
        }

        // (3) G-buffer pass
        ClearValues[0].color.float32[0] = 0.0f;
        ClearValues[0].color.float32[1] = 0.0f;
        ClearValues[0].color.float32[2] = 0.0f;
        ClearValues[0].color.float32[3] = 0.0f;
        ClearValues[1] = ClearValues[0];
        ClearValues[1].color.float32[2] = 1.0f; // normal fallback (0, 0, 1)
        ClearValues[2] = ClearValues[0]; // emission clears to black (no emission)
        ClearValues[3].depthStencil.depth = 1.0f;
        ClearValues[3].depthStencil.stencil = 0;
        memset(ColorAttachments, 0, sizeof(ColorAttachments));
        ColorAttachments[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[0].imageView = Output->Albedo.View;
        ColorAttachments[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[0].clearValue = ClearValues[0];
        ColorAttachments[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[1].imageView = Output->Normal.View;
        ColorAttachments[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[1].clearValue = ClearValues[1];
        ColorAttachments[2].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[2].imageView = Output->Emissive.View;
        ColorAttachments[2].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[2].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[2].clearValue = ClearValues[2];
        memset(&DepthAttachment, 0, sizeof(DepthAttachment));
        DepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        DepthAttachment.imageView = Output->Depth.View;
        DepthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        DepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        DepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        DepthAttachment.clearValue = ClearValues[3];
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        RenderingInfo.renderArea.extent.width = Output->Width;
        RenderingInfo.renderArea.extent.height = Output->Height;
        RenderingInfo.layerCount = 1;
        RenderingInfo.colorAttachmentCount = 3;
        RenderingInfo.pColorAttachments = ColorAttachments;
        RenderingInfo.pDepthAttachment = &DepthAttachment;
        Vk.CmdBeginRendering(Command, &RenderingInfo);

        Viewport.x = 0.0f;
        Viewport.y = 0.0f;
        Viewport.width = (F32)Output->Width;
        Viewport.height = (F32)Output->Height;
        Viewport.minDepth = 0.0f;
        Viewport.maxDepth = 1.0f;
        Scissor.offset.x = 0;
        Scissor.offset.y = 0;
        Scissor.extent.width = Output->Width;
        Scissor.extent.height = Output->Height;
        Vk.CmdSetViewport(Command, 0, 1, &Viewport);
        Vk.CmdSetScissor(Command, 0, 1, &Scissor);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        {
                const RendererDraw* Draws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                const RendererGpuFrame* FrameUniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
                U32 DrawCount = ContainerArray_GetCount(Output->Draws);
                F32 FrustumPlanes[6][4]; // the main camera's frustum in world space
                U32 I;
                U32 BoundVariant = (U32)-1;

                RendererFrame_ClipPlanes(FrustumPlanes, FrameUniform->ViewProj);
                for (I = 0; I < DrawCount; ++I)
                {
                        const RendererDraw* Draw = &Draws[I];
                        const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                        F32 PushConstants[60]; // model matrix, base color, material params (roughness, metallic, normal scale, alpha cutoff), emission (rgb color, w strength), the four Mapping node uv transforms
                        VkDeviceSize Offset = 0;

                        if (!RendererFrame_BoxVisible(FrustumPlanes, Draw->BoundsMin, Draw->BoundsMax))
                        {
                                ++Output->Stats.CulledDraws; // outside the frustum: neither the deferred nor the forward pass records it
                                continue;
                        }
                        if (Mesh == NULL)
                        {
                                continue; // the handle went stale (a destroy after the draw was queued): skip the draw
                        }
                        if ((Mesh->Flags & ShaderFlagAlphaBlend) != 0)
                        {
                                // the blended materials never write the G-buffer: they render in the forward pass (the model translation's view depth is their sort key)
                                RendererForwardDraw Forward;

                                Forward.DrawIndex = I;
                                Forward.Depth = FrameUniform->View[2] * Draw->Model[12] + FrameUniform->View[6] * Draw->Model[13]
                                        + FrameUniform->View[10] * Draw->Model[14] + FrameUniform->View[14];
                                ContainerArray_Push(Output->ForwardDraws, &Forward);
                                continue;
                        }
                        if ((Mesh->Flags & ShaderFlagAlphaTest) != 0 && Mesh->Alpha < Mesh->AlphaCutoff)
                        {
                                continue; // the per-mesh alpha test would discard every fragment: skip the whole draw
                        }
                        if (Mesh->GBufferVariant != BoundVariant)
                        {
                                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelines[Mesh->GBufferVariant]);
                                BoundVariant = Mesh->GBufferVariant;
                        }
                        memcpy(PushConstants, Draw->Model, sizeof(F32) * 16);
                        PushConstants[16] = Mesh->BaseColor[0];
                        PushConstants[17] = Mesh->BaseColor[1];
                        PushConstants[18] = Mesh->BaseColor[2];
                        PushConstants[19] = Mesh->Alpha;
                        PushConstants[20] = Mesh->Roughness;
                        PushConstants[21] = Mesh->Metallic;
                        PushConstants[22] = Mesh->NormalScale;
                        PushConstants[23] = Mesh->AlphaCutoff;
                        PushConstants[24] = Mesh->Emissive[0];
                        PushConstants[25] = Mesh->Emissive[1];
                        PushConstants[26] = Mesh->Emissive[2];
                        PushConstants[27] = Mesh->EmissiveStrength;
                        memcpy(&PushConstants[28], Mesh->UvTransforms, sizeof(Mesh->UvTransforms));
                        Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 60, PushConstants);
                        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 1, 1, &Mesh->MaterialSet, 0, NULL);
                        Vk.CmdBindVertexBuffers(Command, 0, 1, &Mesh->VertexBuffer.Buffer, &Offset);
                        Vk.CmdBindIndexBuffer(Command, Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                        Vk.CmdDrawIndexed(Command, Mesh->IndexCount, 1, 0, 0, 0);
                }
        }
        Vk.CmdEndRendering(Command);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 2);
        }

        // (4) hand the G-buffer to compute. The cluster light lists need no
        // clearing pass: every binning invocation overwrites its cluster's
        // count and the lighting pass never reads past that count. The
        // buffer barrier orders the previous (still in flight) frame's
        // binning writes and lighting reads against this frame's binning
        // writes of the shared list.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[0].image = Output->Albedo.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        ImageBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[1].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[1].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[1].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[1].image = Output->Normal.Image;
        ImageBarriers[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[1].subresourceRange.levelCount = 1;
        ImageBarriers[1].subresourceRange.layerCount = 1;
        ImageBarriers[2] = ImageBarriers[1];
        ImageBarriers[2].image = Output->Emissive.Image;
        ImageBarriers[3].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[3].srcStageMask = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[3].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[3].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[3].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[3].oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[3].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[3].image = Output->Depth.Image;
        ImageBarriers[3].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[3].subresourceRange.levelCount = 1;
        ImageBarriers[3].subresourceRange.layerCount = 1;
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 4;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (5) light binning: one workgroup covers two tile columns (32
        // invocations, a full warp), so half as many workgroups as tiles.
        // The shader's local invocations are the covered tiles' depth
        // slices: it loads each light once per workgroup, keeps the ones
        // whose depth range reaches a slice, and runs the sphere-vs-AABB
        // test (the boxes are derived from the projection) only for those.
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->BinningPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 1, 1, &Output->ComputeSets[Output->FrameIndex], 0, NULL);
        Vk.CmdDispatch(Command, (Output->Cluster.GridX * Output->Cluster.GridY + 1) / 2, 1, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 3);
        }

        // (6) binning results are read by the lighting pass
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (7) clustered deferred lighting
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipeline);
        Vk.CmdDispatch(Command, (Output->Width + 7) / 8, (Output->Height + 7) / 8, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 4);
        }

        // (8) the forward alpha pass of the blended draws. Nothing blended
        // was queued: the pass is skipped entirely and the layouts stay as
        // the lighting pass left them. Otherwise the HDR target becomes a
        // blendable color attachment (loaded, not cleared) and the depth is
        // handed over read only: the blended surfaces test against the
        // G-buffer's depth but never write it. The draws run back to front
        // (an insertion sort by the view depth of the model translation: far
        // surfaces blend first, near ones land on top).
        if (ContainerArray_GetCount(Output->ForwardDraws) > 0)
        {
                RendererForwardDraw* ForwardDraws = (RendererForwardDraw*)ContainerArray_GetBuffer(Output->ForwardDraws);
                U32 ForwardCount = ContainerArray_GetCount(Output->ForwardDraws);
                const RendererDraw* Draws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                U32 I;
                U32 J;
                U32 BoundVariant = (U32)-1;
                VkImageMemoryBarrier2 HandoffBarriers[2];

                for (I = 1; I < ForwardCount; ++I) // far to near: descending view depth
                {
                        RendererForwardDraw Key = ForwardDraws[I];

                        for (J = I; J > 0 && ForwardDraws[J - 1].Depth < Key.Depth; --J)
                        {
                                ForwardDraws[J] = ForwardDraws[J - 1];
                        }
                        ForwardDraws[J] = Key;
                }

                memset(HandoffBarriers, 0, sizeof(HandoffBarriers));
                HandoffBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                HandoffBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                HandoffBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
                HandoffBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                HandoffBarriers[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                HandoffBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                HandoffBarriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                HandoffBarriers[0].image = Output->Hdr.Image;
                HandoffBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                HandoffBarriers[0].subresourceRange.levelCount = 1;
                HandoffBarriers[0].subresourceRange.layerCount = 1;
                HandoffBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                HandoffBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                HandoffBarriers[1].srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                HandoffBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                HandoffBarriers[1].dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
                HandoffBarriers[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                HandoffBarriers[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
                HandoffBarriers[1].image = Output->Depth.Image;
                HandoffBarriers[1].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect();
                HandoffBarriers[1].subresourceRange.levelCount = 1;
                HandoffBarriers[1].subresourceRange.layerCount = 1;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 2;
                Dependency.pImageMemoryBarriers = HandoffBarriers;
                Vk.CmdPipelineBarrier2(Command, &Dependency);

                memset(&ColorAttachments[0], 0, sizeof(ColorAttachments[0]));
                ColorAttachments[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                ColorAttachments[0].imageView = Output->Hdr.View;
                ColorAttachments[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                ColorAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; // the deferred result blends in
                ColorAttachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                memset(&DepthAttachment, 0, sizeof(DepthAttachment));
                DepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                DepthAttachment.imageView = Output->Depth.View;
                DepthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
                DepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; // test against the G-buffer's depth
                DepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                memset(&RenderingInfo, 0, sizeof(RenderingInfo));
                RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                RenderingInfo.renderArea.extent.width = Output->Width;
                RenderingInfo.renderArea.extent.height = Output->Height;
                RenderingInfo.layerCount = 1;
                RenderingInfo.colorAttachmentCount = 1;
                RenderingInfo.pColorAttachments = ColorAttachments;
                RenderingInfo.pDepthAttachment = &DepthAttachment;
                Vk.CmdBeginRendering(Command, &RenderingInfo);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 1, 1, &Output->ForwardSets[Output->FrameIndex], 0, NULL);
                for (I = 0; I < ForwardCount; ++I)
                {
                        const RendererDraw* Draw = &Draws[ForwardDraws[I].DrawIndex];
                        const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                        F32 PushConstants[60]; // model matrix, base color, material params (roughness, metallic, normal scale, alpha cutoff), emission (rgb color, w strength), the four Mapping node uv transforms
                        VkDeviceSize Offset = 0;

                        if (Mesh == NULL)
                        {
                                continue; // the handle went stale between the queue and the record
                        }
                        if (Mesh->ForwardVariant == (U32)-1)
                        {
                                continue; // a blended flag without a forward variant (a stale flag combination): skip the draw
                        }
                        if (Mesh->ForwardVariant != BoundVariant)
                        {
                                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelines[Mesh->ForwardVariant]);
                                BoundVariant = Mesh->ForwardVariant;
                        }
                        memcpy(PushConstants, Draw->Model, sizeof(F32) * 16);
                        PushConstants[16] = Mesh->BaseColor[0];
                        PushConstants[17] = Mesh->BaseColor[1];
                        PushConstants[18] = Mesh->BaseColor[2];
                        PushConstants[19] = Mesh->Alpha; // the blend source alpha
                        PushConstants[20] = Mesh->Roughness;
                        PushConstants[21] = Mesh->Metallic;
                        PushConstants[22] = Mesh->NormalScale;
                        PushConstants[23] = Mesh->AlphaCutoff;
                        PushConstants[24] = Mesh->Emissive[0];
                        PushConstants[25] = Mesh->Emissive[1];
                        PushConstants[26] = Mesh->Emissive[2];
                        PushConstants[27] = Mesh->EmissiveStrength;
                        memcpy(&PushConstants[28], Mesh->UvTransforms, sizeof(Mesh->UvTransforms));
                        Vk.CmdPushConstants(Command, Output->ForwardPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 60, PushConstants);
                        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 2, 1, &Mesh->MaterialSet, 0, NULL);
                        Vk.CmdBindVertexBuffers(Command, 0, 1, &Mesh->VertexBuffer.Buffer, &Offset);
                        Vk.CmdBindIndexBuffer(Command, Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                        Vk.CmdDrawIndexed(Command, Mesh->IndexCount, 1, 0, 0, 0);
                }
                Vk.CmdEndRendering(Command);
                if (Output->TimestampPool != VK_NULL_HANDLE)
                {
                        Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 6);
                }

                // back to the layouts the resolve pass expects (the same state
                // the frame would be in without a forward pass)
                memset(HandoffBarriers, 0, sizeof(HandoffBarriers));
                HandoffBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                HandoffBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                HandoffBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                HandoffBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                HandoffBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                HandoffBarriers[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                HandoffBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                HandoffBarriers[0].image = Output->Hdr.Image;
                HandoffBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                HandoffBarriers[0].subresourceRange.levelCount = 1;
                HandoffBarriers[0].subresourceRange.layerCount = 1;
                HandoffBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                HandoffBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                HandoffBarriers[1].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
                HandoffBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                HandoffBarriers[1].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                HandoffBarriers[1].oldLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
                HandoffBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                HandoffBarriers[1].image = Output->Depth.Image;
                HandoffBarriers[1].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect();
                HandoffBarriers[1].subresourceRange.levelCount = 1;
                HandoffBarriers[1].subresourceRange.layerCount = 1;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 2;
                Dependency.pImageMemoryBarriers = HandoffBarriers;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }

        else if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                // no blended draws this frame: the timestamp still lands so
                // the pass's span reads as zero (an unwritten query would
                // corrupt the following deltas)
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 6);
        }

        // (9) HDR to the compute readers (the jittered samples, read back with
        // the matching jittered InvProj so the reconstructed view position is
        // exact): the GI probe update reads the lit frame here, the TAA
        // resolve follows it
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[0].image = Output->Hdr.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (10) the PhosphorGI probe update: every probe of the rotating level
        // gathers a stochastic subset of the lit pixels (the finished HDR
        // carries the direct light, the emissive surfaces and the previous
        // frames' indirect light) and blends its directional irradiance
        // toward them. The frame's own gathers already ran (the lighting and
        // forward passes read the previous updates); the written probes hand
        // off to the next frame's shading passes.
        {
                GiGpuFrame GiFrame;

                memset(&GiFrame, 0, sizeof(GiFrame));
                GiFrame.HdrView = Output->Hdr.View;
                GiFrame.AlbedoView = Output->Albedo.View;
                GiFrame.NormalView = Output->Normal.View;
                GiFrame.DepthView = Output->Depth.View;
                GiFrame.Width = Output->Width;
                GiFrame.Height = Output->Height;
                GiFrame.FrameSlot = Output->FrameIndex;
                GiFrame.FrameSet = Frame->FrameSet;
                Gi_RecordUpdate(Command, &GiFrame);
        }
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 5);
        }

        // (11) temporal antialiasing resolve: blends the reprojected history
        // into the current HDR image (a copy while the antialiasing is off or
        // the history is invalid)
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipelineLayout, 1, 1, &Output->TaaSets[Output->ResolveIndex], 0, NULL);
        Vk.CmdDispatch(Command, (Output->Width + 7) / 8, (Output->Height + 7) / 8, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 7);
        }

        // (12) the resolved image to the composition pass
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[0].image = Output->Resolve[Output->ResolveIndex].Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        return Vk.EndCommandBuffer(Command) == VK_SUCCESS;
}

Bool RendererFrame_RecordComposition(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkCommandBuffer Command = Frame->CompositionCommand;
        VkCommandBufferBeginInfo BeginInfo;
        VkImageMemoryBarrier2 ImageBarriers[1];
        VkDependencyInfo Dependency;
        VkRenderingAttachmentInfo ColorAttachments[1];
        VkRenderingInfo RenderingInfo;
        VkViewport Viewport;
        VkRect2D Scissor;
        VkClearValue ClearValue;

        Vk.ResetCommandBuffer(Command, 0);
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }

        // (10) transition the swapchain image into its write layout, next to
        // the only pass that touches it (src none, contents discarded): the
        // acquire semaphore wait of this submission orders it.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].image = Output->SwapchainImages[Output->ImageIndex];
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (11) composition: fullscreen triangle, the tone map selected by a
        // push constant, into the swapchain image
        ClearValue.color.float32[0] = 0.0f;
        ClearValue.color.float32[1] = 0.0f;
        ClearValue.color.float32[2] = 0.0f;
        ClearValue.color.float32[3] = 0.0f;
        memset(&ColorAttachments[0], 0, sizeof(ColorAttachments[0]));
        ColorAttachments[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[0].imageView = Output->SwapchainViews[Output->ImageIndex];
        ColorAttachments[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[0].clearValue = ClearValue;
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        RenderingInfo.renderArea.extent.width = Output->Width;
        RenderingInfo.renderArea.extent.height = Output->Height;
        RenderingInfo.layerCount = 1;
        RenderingInfo.colorAttachmentCount = 1;
        RenderingInfo.pColorAttachments = ColorAttachments;
        Vk.CmdBeginRendering(Command, &RenderingInfo);
        Viewport.x = 0.0f;
        Viewport.y = 0.0f;
        Viewport.width = (F32)Output->Width;
        Viewport.height = (F32)Output->Height;
        Viewport.minDepth = 0.0f;
        Viewport.maxDepth = 1.0f;
        Scissor.offset.x = 0;
        Scissor.offset.y = 0;
        Scissor.extent.width = Output->Width;
        Scissor.extent.height = Output->Height;
        Vk.CmdSetViewport(Command, 0, 1, &Viewport);
        Vk.CmdSetScissor(Command, 0, 1, &Scissor);
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->CompositionPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->CompositionPipelineLayout, 0, 1, &Output->CompositionSets[Output->ResolveIndex], 0, NULL); // the image the resolve just wrote
        Vk.CmdPushConstants(Command, Output->CompositionPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(U32), &Frame->ToneMap);
        Vk.CmdDraw(Command, 3, 1, 0, 0);
        Vk.CmdEndRendering(Command);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 8);
        }

        // (12) hand the swapchain image to the presentation engine
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        ImageBarriers[0].image = Output->SwapchainImages[Output->ImageIndex];
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        return Vk.EndCommandBuffer(Command) == VK_SUCCESS;
}

// Submit and present

Bool RendererFrame_Submit(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkSemaphore RenderSemaphore = Output->RenderSemaphores[Output->ImageIndex];
        VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo Submits[2];
        VkPresentInfoKHR PresentInfo;
        VkResult Result;

        // Two batches in one submission: the G-buffer, binning and lighting
        // run without any wait, and only the composition batch waits on the
        // acquire at the color attachment stage - a late image availability
        // stalls the tone map alone, not the G-buffer pass.
        memset(&Submits[0], 0, sizeof(Submits[0]));
        Submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        Submits[0].commandBufferCount = 1;
        Submits[0].pCommandBuffers = &Frame->Command;
        memset(&Submits[1], 0, sizeof(Submits[1]));
        Submits[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        Submits[1].waitSemaphoreCount = 1;
        Submits[1].pWaitSemaphores = &Frame->AcquireSemaphore;
        Submits[1].pWaitDstStageMask = &WaitStage;
        Submits[1].commandBufferCount = 1;
        Submits[1].pCommandBuffers = &Frame->CompositionCommand;
        Submits[1].signalSemaphoreCount = 1;
        Submits[1].pSignalSemaphores = &RenderSemaphore;
        if (Vk.QueueSubmit(GlobalRenderer.Queue, 2, Submits, Frame->Fence) != VK_SUCCESS)
        {
                RendererCore_SignalFenceBounded(Frame->Fence, Frame->AcquireSemaphore); // keep the fence invariant
                return false;
        }
        Frame->TimestampsWritten = true; // this submission resets and writes the slot's queries
        Output->SubmissionSerial += 1;

        memset(&PresentInfo, 0, sizeof(PresentInfo));
        PresentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        PresentInfo.waitSemaphoreCount = 1;
        PresentInfo.pWaitSemaphores = &RenderSemaphore;
        PresentInfo.swapchainCount = 1;
        PresentInfo.pSwapchains = &Output->Swapchain;
        PresentInfo.pImageIndices = &Output->ImageIndex;
        Result = Vk.QueuePresentKHR(GlobalRenderer.Queue, &PresentInfo);
        if (Result == VK_SUCCESS)
        {
                RendererMemory_FlushDeferred(); // some queued mesh deletions may have retired now
                return true;
        }
        if (Result == VK_SUBOPTIMAL_KHR || Result == VK_ERROR_OUT_OF_DATE_KHR)
        {
                Output->Recreate = true;
                RendererMemory_FlushDeferred();
                return true;
        }
        RendererMemory_FlushDeferred();
        // the render semaphore of this image stays signaled (the present never
        // waited on it): rebuild the swapchain and its semaphores at the next begin
        Output->Recreate = true;
        return false;
}
