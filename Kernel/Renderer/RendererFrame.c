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
        Output->Stats.GpuGiMs = (F32)Diff[6] * Scale; // the GI batch's own start-to-end span, whichever queue wrote it
        // the resolve's span: right after the forward pass on the async path
        // (the GI batch overlaps it on the compute queue, its end timestamp
        // may land after the resolve's), right after the GI batch inline
        Output->Stats.GpuTaaMs = (F32)(GlobalRenderer.AsyncQueue != VK_NULL_HANDLE ? Ticks[8] - Ticks[5] : Diff[7]) * Scale;
        Output->Stats.GpuCompositionMs = (F32)Diff[8] * Scale;
        Output->Stats.LastGpuFrameMs = (F32)(Ticks[9] - Ticks[0]) * Scale; // the wall span (the async overlap included)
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

/* The light's sphere against an axis-aligned box (the point pages' culling:
 * the page covers the full sphere of directions, so every caster inside the
 * light's range matters): the closest point of the box to the center stays
 * inside the radius. An inverted box carries no bounds: always visible. */
static Bool RendererFrame_SphereVisible(const F32 Center[3], F32 Radius, const F32 Min[3], const F32 Max[3])
{
        F32 Squared = 0.0f;
        U32 K;

        if (Min[0] > Max[0] || Min[1] > Max[1] || Min[2] > Max[2])
        {
                return true;
        }
        for (K = 0; K < 3; ++K)
        {
                F32 Delta = Center[K] < Min[K] ? Min[K] - Center[K] : (Center[K] > Max[K] ? Center[K] - Max[K] : 0.0f);

                Squared += Delta * Delta;
        }
        return Squared <= Radius * Radius;
}

/* The PhosphorShadows page assignment of the frame (the design document's
 * sections 6.1 and 6.2): every light earns one score - the screen tile
 * rectangle its sphere covers times its peak shade contribution at the
 * camera, with a bonus for a spot aimed at the viewer - and the fixed page
 * count goes to the winners. A page survives while its light stays above
 * the (pages + 4)-th best score (the hysteresis that stops two nearby
 * lights from swapping a page every frame), a moved light refreshes every
 * frame while ranked, and the refresh itself staggers by rank - the top
 * light's page every frame, the second every second frame, and so on under
 * the bounded per-frame budget. The page table lands in the frame's mapped
 * buffer (set 0 binding 1 of the frame set) and the light records carry
 * their page index in SpotParams.z. */
static void RendererFrame_WriteLocalShadows(RendererOutput* Output, const RendererCamera* Camera, const RendererLight* Lights, U32 LightCount)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        RendererGpuLocalShadows* Uniform = (RendererGpuLocalShadows*)Frame->LocalShadowBuffer.Mapped;
        RendererGpuLight* GpuLights = (RendererGpuLight*)Frame->LightBuffer.Mapped;
        const RendererGpuFrame* FrameUniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
        F32 Scores[RENDERER_MAX_LIGHTS];
        F32 RankScore[RENDERER_LOCAL_SHADOW_PAGES + 8];
        U32 RankIndex[RENDERER_LOCAL_SHADOW_PAGES + 8];
        Bool Moved[RENDERER_LOCAL_SHADOW_PAGES];
        F32 Quality;
        Bool Tier;
        U32 Budget;
        F32 TanHalf;
        F32 Aspect;
        F32 Threshold;
        U32 RankCount = 0;
        U32 BoundPages = 0;
        U32 Refreshes = 0;
        U32 RankCapacity = RENDERER_LOCAL_SHADOW_PAGES + 8;
        U32 I;
        U32 P;
        U32 K;

        // the quality presets of the design's section 8, joined to PhosphorGI's
        // single quality value: below full quality the cluster visibility tier
        // shades the pages (one mask fetch per light instead of the per-pixel
        // PCF) and the refresh budget halves, the way the GI's own presets
        // scale its feed and filters
        Quality = Gi_GetQuality();
        Tier = Quality < 0.999f;
        Budget = Tier ? RENDERER_LOCAL_SHADOW_REFRESH / 2 : RENDERER_LOCAL_SHADOW_REFRESH;

        memset(Uniform, 0, sizeof(RendererGpuLocalShadows));
        // every light starts unshadowed until a page binds (the bit pattern the
        // shaders test with floatBitsToUint)
        {
                U32 Free = 0xFFFFFFFFu;
                F32 Bits = 0.0f;

                memcpy(&Bits, &Free, sizeof(F32));
                for (I = 0; I < LightCount; ++I)
                {
                        GpuLights[I].SpotParams[2] = Bits;
                }
        }
        // the bound pages age (the refresh schedule and the fade-in read the ages)
        for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
        {
                Moved[P] = false;
                if (Output->LocalPages[P].LightIndex != 0xFFFFFFFF
                        && Output->LocalPages[P].RefreshAge != 0xFFFFFFFF)
                {
                        Output->LocalPages[P].RefreshAge += 1;
                }
                if (Output->LocalPages[P].LightIndex != 0xFFFFFFFF)
                {
                        Output->LocalPages[P].AssignAge += 1;
                }
        }
        Output->LocalRefreshCount = 0;
        Output->Stats.LocalShadowPages = 0;
        Output->Stats.LocalShadowRefreshes = 0;
        if (!Output->LocalShadows || LightCount == 0)
        {
                for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
                {
                        Output->LocalPages[P].LightIndex = 0xFFFFFFFF; // off (or nothing to shade): the pages free, a switch-on assigns fresh
                }
                return;
        }

        // the scores: the light's screen tile rectangle times its peak shade
        // at the camera, only from the camera and the light list (no readback,
        // no sync - the same bounded, camera-centred reasoning as the probe
        // clipmap origins)
        TanHalf = tanf(Camera->FovYRadians * 0.5f);
        Aspect = (F32)Output->Width / (F32)Output->Height;
        for (I = 0; I < LightCount; ++I)
        {
                const RendererLight* Light = &Lights[I];
                F32 Delta[3];
                F32 Distance;
                F32 Radius;
                F32 ClipX;
                F32 ClipY;
                F32 ClipW;
                F32 NdcX;
                F32 NdcY;
                F32 NdcRadiusY;
                F32 NdcRadiusX;
                F32 MinX;
                F32 MaxX;
                F32 MinY;
                F32 MaxY;
                F32 Peak;
                F32 Brightest;

                Scores[I] = 0.0f;
                if (Light->Intensity <= 0.0f)
                {
                        continue; // nothing to shade, nothing to shadow
                }
                Delta[0] = Light->Position[0] - Camera->Position[0];
                Delta[1] = Light->Position[1] - Camera->Position[1];
                Delta[2] = Light->Position[2] - Camera->Position[2];
                Distance = sqrtf(Delta[0] * Delta[0] + Delta[1] * Delta[1] + Delta[2] * Delta[2]);
                if (Distance < 1e-4f)
                {
                        Distance = 1e-4f; // the camera sits inside the emitter: the whole screen is its rect
                }
                Radius = Light->Radius > 0.0f ? Light->Radius : 0.1f;
                ClipW = FrameUniform->ViewProj[3] * Light->Position[0] + FrameUniform->ViewProj[7] * Light->Position[1]
                        + FrameUniform->ViewProj[11] * Light->Position[2] + FrameUniform->ViewProj[15];
                if (ClipW <= 0.0f)
                {
                        continue; // behind the camera: the tile rectangle is empty
                }
                ClipX = FrameUniform->ViewProj[0] * Light->Position[0] + FrameUniform->ViewProj[4] * Light->Position[1]
                        + FrameUniform->ViewProj[8] * Light->Position[2] + FrameUniform->ViewProj[12];
                ClipY = FrameUniform->ViewProj[1] * Light->Position[0] + FrameUniform->ViewProj[5] * Light->Position[1]
                        + FrameUniform->ViewProj[9] * Light->Position[2] + FrameUniform->ViewProj[13];
                NdcX = ClipX / ClipW;
                NdcY = ClipY / ClipW;
                // the sphere's angular half extent through the projection (the
                // small-angle form: the rect inflates with the radius, never the
                // perspective exactly - a score only)
                NdcRadiusY = (Radius / Distance) / TanHalf;
                NdcRadiusX = NdcRadiusY / Aspect;
                MinX = (NdcX - NdcRadiusX) * 0.5f + 0.5f;
                MaxX = (NdcX + NdcRadiusX) * 0.5f + 0.5f;
                MinY = (NdcY - NdcRadiusY) * 0.5f + 0.5f;
                MaxY = (NdcY + NdcRadiusY) * 0.5f + 0.5f;
                if (MaxX < 0.0f || MinX > 1.0f || MaxY < 0.0f || MinY > 1.0f)
                {
                        continue; // the rect misses the screen entirely
                }
                MinX = MinX < 0.0f ? 0.0f : MinX;
                MaxX = MaxX > 1.0f ? 1.0f : MaxX;
                MinY = MinY < 0.0f ? 0.0f : MinY;
                MaxY = MaxY > 1.0f ? 1.0f : MaxY;
                Brightest = Light->Color[0] > Light->Color[1] ? Light->Color[0] : Light->Color[1];
                Brightest = Brightest > Light->Color[2] ? Brightest : Light->Color[2];
                Peak = Light->Intensity * Brightest / (Distance > Radius ? Distance : Radius) / (Distance > Radius ? Distance : Radius);
                Scores[I] = (MaxX - MinX) * (MaxY - MinY) * Peak;
                // a spot aimed at the viewer shades the whole view: the bonus
                if (Light->OuterCone > 0.0f)
                {
                        F32 Aim[3];
                        F32 AimLength = sqrtf(Light->Direction[0] * Light->Direction[0]
                                + Light->Direction[1] * Light->Direction[1] + Light->Direction[2] * Light->Direction[2]);

                        if (AimLength > 1e-6f)
                        {
                                for (K = 0; K < 3; ++K)
                                {
                                        Aim[K] = Light->Direction[K] / AimLength;
                                }
                                if (-(Aim[0] * Delta[0] + Aim[1] * Delta[1] + Aim[2] * Delta[2]) / Distance > 0.8f)
                                {
                                        Scores[I] *= 4.0f;
                                }
                        }
                }
        }

        // the top ranks (a bounded insertion sort over the winners' capacity)
        for (I = 0; I < LightCount; ++I)
        {
                U32 J;

                if (Scores[I] <= 0.0f)
                {
                        continue;
                }
                if (RankCount < RankCapacity)
                {
                        RankScore[RankCount] = Scores[I];
                        RankIndex[RankCount] = I;
                        RankCount += 1;
                }
                else if (Scores[I] <= RankScore[RankCapacity - 1])
                {
                        continue;
                }
                else
                {
                        RankScore[RankCapacity - 1] = Scores[I];
                        RankIndex[RankCapacity - 1] = I;
                }
                J = RankCount - 1;
                while (J > 0 && RankScore[J - 1] < RankScore[J])
                {
                        F32 SwapScore = RankScore[J - 1];
                        U32 SwapIndex = RankIndex[J - 1];

                        RankScore[J - 1] = RankScore[J];
                        RankIndex[J - 1] = RankIndex[J];
                        RankScore[J] = SwapScore;
                        RankIndex[J] = SwapIndex;
                        J -= 1;
                }
        }
        // the eviction threshold: the (pages + 4)-th best score
        Threshold = RankCount > RENDERER_LOCAL_SHADOW_PAGES + 4 ? RankScore[RENDERER_LOCAL_SHADOW_PAGES + 4] : 0.0f;

        // the hysteresis: a bound page survives while its light's score stays
        // above the threshold (a dead light - a scene switch - frees the page)
        for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
        {
                U32 LightIndex = Output->LocalPages[P].LightIndex;

                if (LightIndex == 0xFFFFFFFF)
                {
                        continue;
                }
                if (LightIndex >= LightCount || Scores[LightIndex] < Threshold)
                {
                        Output->LocalPages[P].LightIndex = 0xFFFFFFFF;
                }
        }

        // the winners' pages: a light without a page takes a free one
        for (I = 0; I < RankCount; ++I)
        {
                U32 LightIndex = RankIndex[I];
                Bool Held = false;

                for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
                {
                        if (Output->LocalPages[P].LightIndex == LightIndex)
                        {
                                Held = true;
                                break;
                        }
                }
                if (Held)
                {
                        continue;
                }
                for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
                {
                        if (Output->LocalPages[P].LightIndex == 0xFFFFFFFF)
                        {
                                Output->LocalPages[P].LightIndex = LightIndex;
                                Output->LocalPages[P].RefreshAge = 0xFFFFFFFF; // never rendered: the first refresh lands immediately
                                Output->LocalPages[P].AssignAge = 0; // the fade-in starts at zero
                                break;
                        }
                }
        }

        // the page records of every bound page (the light may have moved: the
        // matrix tracks it and the moved pages refresh every frame while
        // ranked, so a stale depth never meets a fresh matrix)
        for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
        {
                RendererLocalPage* Page = &Output->LocalPages[P];
                const RendererLight* Light;
                F32 Aim[3];
                F32 Range;
                F32 Emitter;
                F32 TexelAngular;
                F32 Kernel;

                Aim[0] = 0.0f;
                Aim[1] = 0.0f;
                Aim[2] = 0.0f; // a point light carries no aim for the detector
                if (Page->LightIndex == 0xFFFFFFFF || Page->LightIndex >= LightCount)
                {
                        continue;
                }
                Light = &Lights[Page->LightIndex];
                Range = (Light->Radius > 0.0f ? Light->Radius : 0.1f);
                if (Range > RENDERER_SHADOW_DISTANCE)
                {
                        Range = RENDERER_SHADOW_DISTANCE; // the page's depth normalizer stays precise; beyond it the falloff has ended the light anyway
                }
                if (Light->OuterCone > 0.0f && Light->OuterCone < 3.14159265f)
                {
                        F32 Up[3];
                        F32 AimLength;
                        F32 Target[3];
                        F32 LightView[16];
                        F32 Persp[16];
                        F32 Outer;
                        F32 Near;

                        // the spot page: the light's view and a perspective that
                        // covers the cone exactly (fov = twice the outer half
                        // angle, aspect one, far at the range - the falloff's
                        // quartic window ends the light's contribution there)
                        AimLength = sqrtf(Light->Direction[0] * Light->Direction[0]
                                + Light->Direction[1] * Light->Direction[1] + Light->Direction[2] * Light->Direction[2]);
                        if (AimLength > 1e-6f)
                        {
                                for (K = 0; K < 3; ++K)
                                {
                                        Aim[K] = Light->Direction[K] / AimLength;
                                }
                        }
                        else
                        {
                                Aim[0] = 0.0f;
                                Aim[1] = -1.0f; // no aim in the data: straight down
                                Aim[2] = 0.0f;
                        }
                        if (fabsf(Aim[1]) > 0.99f)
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
                        Target[0] = Light->Position[0] + Aim[0];
                        Target[1] = Light->Position[1] + Aim[1];
                        Target[2] = Light->Position[2] + Aim[2];
                        MathLookAt(LightView, Light->Position, Target, Up);
                        Outer = Light->OuterCone < 1.5359f ? Light->OuterCone : 1.5359f; // a degenerate 180 degree cone fits no perspective
                        Near = Range > 0.5f ? 0.05f : Range * 0.1f;
                        MathPerspective(Persp, Outer * 2.0f, 1.0f, Near, Range);
                        MathMultiply(Uniform->PageWorldToPage[P], Persp, LightView);
                        TexelAngular = 2.0f * tanf(Outer) / (F32)RENDERER_LOCAL_SHADOW_SIZE;
                        Emitter = Light->EmitterRadius > 0.0f ? Light->EmitterRadius : 0.05f; // the design document's per-type default
                        Kernel = Emitter / TexelAngular;
                        Kernel = Kernel < 0.75f ? 0.75f : (Kernel > 8.0f ? 8.0f : Kernel);
                        Uniform->PageParams[P][0] = (F32)P;
                        Uniform->PageParams[P][1] = Range;
                        Uniform->PageParams[P][2] = Kernel;
                        Uniform->PageParams[P][3] = (Page->AssignAge < 8 ? (F32)Page->AssignAge : 8.0f) / 8.0f; // the fade-in over the first frames
                        Uniform->PageParams2[P][0] = TexelAngular;
                        Uniform->PageParams2[P][1] = 1.0f;
                        Uniform->PageParams2[P][2] = 0.0f;
                        Uniform->PageParams2[P][3] = 0.0f;
                        // the moved-light detector: the page refreshes every frame while its light moves (the matrix would otherwise race a stale depth)
                        Moved[P] = fabsf(Page->LightPosition[0] - Light->Position[0]) > 1e-4f
                                || fabsf(Page->LightPosition[1] - Light->Position[1]) > 1e-4f
                                || fabsf(Page->LightPosition[2] - Light->Position[2]) > 1e-4f
                                || fabsf(Page->LightRange - Range) > 1e-4f
                                || fabsf(Page->LightDirection[0] - Aim[0]) > 1e-4f
                                || fabsf(Page->LightDirection[1] - Aim[1]) > 1e-4f
                                || fabsf(Page->LightDirection[2] - Aim[2]) > 1e-4f;
                }
                else
                {
                        // the point page: the octahedral warp lives in the vertex
                        // stage, the record stays the identity (the shader's
                        // point path never reads the matrix)
                        memset(Uniform->PageWorldToPage[P], 0, sizeof(Uniform->PageWorldToPage[P]));
                        Uniform->PageWorldToPage[P][0] = 1.0f;
                        Uniform->PageWorldToPage[P][5] = 1.0f;
                        Uniform->PageWorldToPage[P][10] = 1.0f;
                        Uniform->PageWorldToPage[P][15] = 1.0f;
                        TexelAngular = 1.5707963f * 2.0f / (F32)RENDERER_LOCAL_SHADOW_SIZE; // the sphere over the square: one texel's angular footprint
                        Emitter = Light->EmitterRadius > 0.0f ? Light->EmitterRadius : 0.1f;
                        Kernel = Emitter / TexelAngular;
                        Kernel = Kernel < 0.75f ? 0.75f : (Kernel > 8.0f ? 8.0f : Kernel);
                        Uniform->PageParams[P][0] = (F32)P;
                        Uniform->PageParams[P][1] = Range;
                        Uniform->PageParams[P][2] = Kernel;
                        Uniform->PageParams[P][3] = (Page->AssignAge < 8 ? (F32)Page->AssignAge : 8.0f) / 8.0f;
                        Uniform->PageParams2[P][0] = TexelAngular;
                        Uniform->PageParams2[P][1] = 0.0f;
                        Uniform->PageParams2[P][2] = 0.0f;
                        Uniform->PageParams2[P][3] = 0.0f;
                        Moved[P] = fabsf(Page->LightPosition[0] - Light->Position[0]) > 1e-4f
                                || fabsf(Page->LightPosition[1] - Light->Position[1]) > 1e-4f
                                || fabsf(Page->LightPosition[2] - Light->Position[2]) > 1e-4f
                                || fabsf(Page->LightRange - Range) > 1e-4f;
                }
                // the snapshot the next frame's moved-light detector reads
                for (K = 0; K < 3; ++K)
                {
                        Page->LightPosition[K] = Light->Position[K];
                        Page->LightDirection[K] = Aim[K];
                }
                Page->LightRange = Range;
                {
                        U32 PageIndex = P;
                        F32 Bits = 0.0f;

                        memcpy(&Bits, &PageIndex, sizeof(F32));
                        GpuLights[Page->LightIndex].SpotParams[2] = Bits;
                }
                BoundPages += 1;
        }

        // the refresh schedule: rank r's page refreshes when its age reached
        // r + 1 (the top light every frame, the second every second frame, ...)
        // under the bounded budget; a moved or never-rendered page refreshes
        // immediately
        for (I = 0; I < RankCount; ++I)
        {
                U32 LightIndex = RankIndex[I];

                for (P = 0; P < RENDERER_LOCAL_SHADOW_PAGES; ++P)
                {
                        if (Output->LocalPages[P].LightIndex == LightIndex)
                        {
                                U32 Interval = I + 1;

                                if (Moved[P] || Output->LocalPages[P].RefreshAge == 0xFFFFFFFF
                                        || Output->LocalPages[P].RefreshAge >= Interval)
                                {
                                        if (Refreshes < Budget)
                                        {
                                                Output->LocalRefreshList[Refreshes] = P;
                                                Refreshes += 1;
                                                Output->LocalPages[P].RefreshAge = 0;
                                        }
                                }
                                break;
                        }
                }
        }
        Output->LocalRefreshCount = Refreshes;
        Uniform->Params[0] = 1.0f; // the pages shade
        Uniform->Params[1] = (F32)BoundPages;
        Uniform->Params[2] = Tier ? 1.0f : 0.0f; // the cluster visibility tier: the lighting and forward passes read the masks instead of the per-pixel PCF
        Output->Stats.LocalShadowPages = BoundPages;
        Output->Stats.LocalShadowRefreshes = Refreshes;
}

/* The sun shadow cascades (the shadow term of the GI design document: one
 * orthographic box per frustum slice, fitted in light space and snapped onto
 * its own texel grid). The light basis depends only on the sun direction and
 * the world up, the anchor the boxes snap around is itself snapped onto the
 * same grid, so a still sun keeps the world-space texel boundaries still -
 * the map only shimmers when the texel size itself changes (a resize). The
 * near plane of every box reaches past the slice toward the sun up to the
 * scene's own extent (the previous frame's draws), bounded by the shadow
 * distance: a caster between the sun and the receivers must stay inside the
 * ortho volume or the map clips its shadow away - the sun's parallel rays
 * keep a caster's light-space footprint exactly where its shadow lands, so
 * the lateral extents stay fitted to the slice. */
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
        F32 SceneSunD; // the scene bounds' minimal sun-axis projection (the sun-most caster)
        F32 ShadowFar;
        F32 TanHalf;
        F32 Aspect;
        F32 AngularDiameter;
        F32 Length;
        Bool SceneBounded;
        U32 C;
        U32 K;

        Uniform->ShadowParams[0] = 0.0f; // off unless everything below lands
        Uniform->ShadowParams[1] = 1.0f; // the normal offset strength
        if (Environment == NULL || !Output->Shadows)
        {
                return; // no sun, or the shadows are switched off
        }
        // a black sun is no sun (a scene without a directional light is an
        // interior): the shadow pass, the sun shading and the sky's aureole
        // all skip it, so nothing of the sun is paid for either
        if (Environment->SunColor[0] <= 0.0f && Environment->SunColor[1] <= 0.0f && Environment->SunColor[2] <= 0.0f)
        {
                return;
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
        // the scene's extent along the sun axis, from the previous frame's
        // draws (this frame's are not submitted yet - the list clears after
        // the uniforms are written): the near plane of every cascade must
        // reach the scene's sun-most geometry or the map clips its shadows
        SceneSunD = 1e30f;
        SceneBounded = false;
        {
                const RendererDraw* PrevDraws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                U32 PrevCount = ContainerArray_GetCount(Output->Draws);
                U32 I;

                for (I = 0; I < PrevCount; ++I)
                {
                        const RendererDraw* Draw = &PrevDraws[I];
                        U32 Corner;

                        if (Draw->BoundsMin[0] > Draw->BoundsMax[0] || Draw->BoundsMin[1] > Draw->BoundsMax[1]
                                || Draw->BoundsMin[2] > Draw->BoundsMax[2])
                        {
                                SceneSunD = 1e30f; // an unbounded draw can sit anywhere: no reliable extent
                                SceneBounded = false;
                                break;
                        }
                        SceneBounded = true;
                        for (Corner = 0; Corner < 8; ++Corner)
                        {
                                F32 D = ((Corner & 1) != 0 ? Draw->BoundsMax[0] : Draw->BoundsMin[0]) * Forward[0]
                                        + ((Corner & 2) != 0 ? Draw->BoundsMax[1] : Draw->BoundsMin[1]) * Forward[1]
                                        + ((Corner & 4) != 0 ? Draw->BoundsMax[2] : Draw->BoundsMin[2]) * Forward[2];

                                if (D < SceneSunD)
                                {
                                        SceneSunD = D;
                                }
                        }
                }
        }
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
                F32 NearBound;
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
                // the near plane reaches toward the sun: past the slice's own
                // sun-most corner, up to the scene's extent, never past the
                // shadow distance (the depth range must stay bounded for the
                // 32-bit float depth's precision)
                NearBound = MaxD + Margin + RENDERER_SHADOW_DISTANCE;
                if (SceneBounded)
                {
                        F32 SceneNear = Eye[0] * Forward[0] + Eye[1] * Forward[1] + Eye[2] * Forward[2] - SceneSunD + Margin;

                        if (SceneNear < NearBound)
                        {
                                NearBound = SceneNear;
                        }
                }
                if (NearBound < MaxD + Margin)
                {
                        NearBound = MaxD + Margin; // the scene sits sun-ward inside the slice: the slice's extent stands
                }
                MathOrtho(Ortho, MinR, MaxR, MinU, MaxU, NearBound, MinD - Margin);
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
        memcpy(Uniform->PrevViewProj, Output->PrevViewProj, sizeof(Uniform->PrevViewProj)); // the world-space base of the M0 motion vectors
        Uniform->TaaParams[0] = Output->AntiAliasing ? 0.85f : 0.0f; // history feedback (0: the resolve copies; 0.85 with the variance clip - higher smeared the probe grid's slow changes)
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
        RendererFrame_WriteLocalShadows(Output, Camera, Lights, LightCount); // the PhosphorShadows page assignment of the frame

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
        RendererImage OldVelocity;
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
        OldVelocity = Output->Velocity;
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
        memset(&Output->Velocity, 0, sizeof(Output->Velocity));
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
                Output->Velocity = OldVelocity;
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
        RendererMemory_DestroyImage(&OldVelocity);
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
        // the async GI batch of this slot (the compute queue's submission)
        // must finish beside the main one: its passes read the frame uniform
        // and the lights the record below rewrites, and its per-slot GI sets
        // get rewritten at record time
        if (Frame->GiSubmitted && !RendererCore_WaitFenceBounded(Frame->GiFence))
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
        // the frame's draw list becomes the motion vectors' history: the
        // scene's stable draw order pairs the two lists index by index at
        // record time (a reordered list flags a frame dynamic - the world
        // model skips a frame, nothing breaks)
        {
                const RendererDraw* Draws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                U32 Count = ContainerArray_GetCount(Output->Draws);
                U32 I;

                ContainerArray_Clear(Output->PrevDraws);
                for (I = 0; I < Count; ++I)
                {
                        ContainerArray_Push(Output->PrevDraws, &Draws[I]);
                }
        }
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

Bool RendererOutput_SetLocalShadows(RendererOutput* Output, Bool Enabled)
{
        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE)
        {
                return false;
        }
        Output->LocalShadows = Enabled; // off stops the page refresh and frees the pages at the next BeginFrame, the lights shade unshadowed until then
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

/* The PhosphorGI batch of the frame (the world passes and the probe update):
 * fills the module's frame struct from the renderer's targets and records the
 * passes into the given command buffer - the main one while the adapter has
 * no async compute family, the batch's own one on the async path. Returns
 * false when the module recorded nothing (off, or its objects failed): the
 * frame then runs without GI. */
static Bool RendererFrame_RecordGi(VkCommandBuffer Command, RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        const RendererGpuFrame* FrameUniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
        const RendererGpuLight* GpuLights = (const RendererGpuLight*)Frame->LightBuffer.Mapped;
        GiGpuFrame GiFrame;
        U32 LightCount = (U32)FrameUniform->Params[0];
        U32 LightIndex;
        U32 K;

        // the feed clamp's punctual bound: the peak diffuse radiance a
        // punctual light can put on a surface half a meter away
        // (color * intensity * 4 / pi), the per-channel maximum of
        // this frame's lights
        if (LightCount > RENDERER_MAX_LIGHTS)
        {
                LightCount = RENDERER_MAX_LIGHTS;
        }
        memset(&GiFrame, 0, sizeof(GiFrame));
        GiFrame.SunShadowView = Output->Shadow.View;
        GiFrame.ShadowSampler = Output->ShadowSampler;
        GiFrame.LocalShadowView = Output->LocalShadow.View;
        GiFrame.LightBuffer = Frame->LightBuffer.Buffer;
        GiFrame.ClusterLights = Output->Cluster.Lights.Buffer;
        GiFrame.AlbedoView = Output->Albedo.View;
        GiFrame.NormalView = Output->Normal.View;
        GiFrame.VelocityView = Output->Velocity.View;
        GiFrame.DepthView = Output->Depth.View;
        GiFrame.EmissiveView = Output->Emissive.View;
        GiFrame.Width = Output->Width;
        GiFrame.Height = Output->Height;
        GiFrame.FrameSlot = Output->FrameIndex;
        GiFrame.FrameSet = Frame->FrameSet;
        GiFrame.Async = GlobalRenderer.AsyncQueue != VK_NULL_HANDLE; // the batch's own barriers scope the queue's stages
        for (LightIndex = 0; LightIndex < LightCount; ++LightIndex)
        {
                for (K = 0; K < 3; ++K)
                {
                        F32 Peak = GpuLights[LightIndex].ColorIntensity[K] * GpuLights[LightIndex].ColorIntensity[3] * 1.2732395f;

                        if (Peak > GiFrame.PunctualPeak[K])
                        {
                                GiFrame.PunctualPeak[K] = Peak;
                        }
                }
        }
        return Gi_RecordWorld(Command, &GiFrame) && Gi_RecordUpdate(Command, &GiFrame);
}

Bool RendererFrame_Record(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkCommandBuffer Command = Frame->Command;
        VkCommandBufferBeginInfo BeginInfo;
        VkImageMemoryBarrier2 ImageBarriers[8];
        VkBufferMemoryBarrier2 BufferBarriers[2];
        VkDependencyInfo Dependency;
        VkClearValue ClearValues[5];
        VkRenderingAttachmentInfo ColorAttachments[4];
        VkRenderingAttachmentInfo DepthAttachment;
        VkRenderingInfo RenderingInfo;
        VkViewport Viewport;
        VkRect2D Scissor;
        Bool AsyncGi;

        AsyncGi = GlobalRenderer.AsyncQueue != VK_NULL_HANDLE;
        Output->FrameGiRecorded = false;
        // The async GI batch records before the graphics command buffers and
        // the probe bindings are written before any of them records: the
        // record's parity flip feeds the gather views, and a descriptor set
        // updated after a command buffer ended recording invalidates it (the
        // sets must not change between the record and the submit)
        if (AsyncGi)
        {
                Vk.ResetCommandBuffer(Frame->GiCommand, 0);
                memset(&BeginInfo, 0, sizeof(BeginInfo));
                BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (Vk.BeginCommandBuffer(Frame->GiCommand, &BeginInfo) != VK_SUCCESS)
                {
                        return false;
                }
                if (Output->TimestampPool != VK_NULL_HANDLE && GlobalRenderer.AsyncTimestampValidBits != 0)
                {
                        Vk.CmdWriteTimestamp2(Frame->GiCommand, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 6);
                }
                Output->FrameGiRecorded = RendererFrame_RecordGi(Frame->GiCommand, Output);
                if (Output->TimestampPool != VK_NULL_HANDLE && GlobalRenderer.AsyncTimestampValidBits != 0)
                {
                        Vk.CmdWriteTimestamp2(Frame->GiCommand, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 7);
                }
                if (Vk.EndCommandBuffer(Frame->GiCommand) != VK_SUCCESS)
                {
                        return false;
                }
        }
        // the frame's probe bindings: the ping-pong parity the last completed
        // update wrote (the async batch rewrites the fresh pair beside this
        // frame's tail - the gathers and the update never share a buffer),
        // rewritten every frame because the parity rotates with the updates
        {
                VkWriteDescriptorSet ProbeWrites[4];
                VkDescriptorImageInfo ProbeInfos[4];
                VkImageView GiViews[2];
                U32 W;

                if (!Gi_GetGatherViews(AsyncGi, GiViews))
                {
                        GiViews[0] = Output->GiDummyA.View;
                        GiViews[1] = Output->GiDummyB.View;
                }
                memset(ProbeInfos, 0, sizeof(ProbeInfos));
                for (W = 0; W < 4; ++W)
                {
                        ProbeInfos[W].sampler = Output->PointSampler; // the gathers fetch texels only
                        ProbeInfos[W].imageView = GiViews[W & 1];
                        ProbeInfos[W].imageLayout = VK_IMAGE_LAYOUT_GENERAL; // the probe grids live and die in GENERAL
                }
                memset(ProbeWrites, 0, sizeof(ProbeWrites));
                for (W = 0; W < 2; ++W)
                {
                        ProbeWrites[W * 2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        ProbeWrites[W * 2].dstSet = Output->ComputeSets[Output->FrameIndex];
                        ProbeWrites[W * 2].dstBinding = 8 + W;
                        ProbeWrites[W * 2].descriptorCount = 1;
                        ProbeWrites[W * 2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        ProbeWrites[W * 2].pImageInfo = &ProbeInfos[W * 2];
                        ProbeWrites[W * 2 + 1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        ProbeWrites[W * 2 + 1].dstSet = Output->ForwardSets[Output->FrameIndex];
                        ProbeWrites[W * 2 + 1].dstBinding = 3 + W;
                        ProbeWrites[W * 2 + 1].descriptorCount = 1;
                        ProbeWrites[W * 2 + 1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        ProbeWrites[W * 2 + 1].pImageInfo = &ProbeInfos[W * 2 + 1];
                }
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 4, ProbeWrites, 0, NULL);
        }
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
        ImageBarriers[3] = ImageBarriers[0];
        ImageBarriers[3].image = Output->Velocity.Image;
        ImageBarriers[4].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[4].srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[4].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[4].dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[4].dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[4].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[4].newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[4].image = Output->Depth.Image;
        ImageBarriers[4].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[4].subresourceRange.levelCount = 1;
        ImageBarriers[4].subresourceRange.layerCount = 1;
        ImageBarriers[5].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[5].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ImageBarriers[5].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[5].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[5].dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[5].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[5].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[5].image = Output->Hdr.Image;
        ImageBarriers[5].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[5].subresourceRange.levelCount = 1;
        ImageBarriers[5].subresourceRange.layerCount = 1;
        // The resolve pair: the image this frame writes is fully overwritten
        // (the UNDEFINED old layout discards the stale contents), while the
        // history image keeps its contents - both barriers also order the
        // previous, still in flight frames' TAA writes, history reads and
        // composition reads of the ping-pong pair.
        ImageBarriers[6] = ImageBarriers[5];
        ImageBarriers[6].image = Output->Resolve[Output->ResolveIndex].Image;
        ImageBarriers[7].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[7].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[7].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[7].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[7].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[7].oldLayout = Output->HistoryValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[7].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[7].image = Output->Resolve[1 - Output->ResolveIndex].Image;
        ImageBarriers[7].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[7].subresourceRange.levelCount = 1;
        ImageBarriers[7].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 8;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        // The host writes (uniforms, lights) stay in host-coherent mapped
        // memory: the queue submit makes them available, no barrier needed.

        // (2) the sun shadow cascades: every cascade renders through its own
        // layer view with its own ortho matrix (the matrix rides the push
        // constants per draw), the whole map discards every frame. The local
        // light pages of PhosphorShadows follow at (2b); nothing casts at all
        // (shadows off, no sun, no pages due): the timestamp still lands so
        // the pass's span reads as zero.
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
        }

        // (2b) the PhosphorShadows local light pages: the frame's refresh list
        // (the bounded budget of the ranking's stagger) redraws whole pages -
        // a spot's cone through the sun cascade pipelines with the page's own
        // perspective matrix, a point light's full sphere through the
        // octahedral page pipelines in one drawing loop. The atlas's barrier
        // preserves the layers (only a refreshed page's clear rewrites one,
        // the staggered pages keep their depth), the casters cull tighter than
        // a cascade (the cone's six clip planes, the light's radius sphere).
        // A frame with no page to refresh still enters once: until the first
        // refresh the atlas sits UNDEFINED while the light passes already
        // bind its sampler (the page table keeps every light unshadowed, so
        // nothing samples a page - the descriptors must still be valid).
        if ((Output->LocalShadows && Output->LocalRefreshCount > 0) || !Output->LocalShadowLayoutRead)
        {
                const RendererDraw* LocalDraws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                const RendererGpuLocalShadows* LocalUniform = (const RendererGpuLocalShadows*)Frame->LocalShadowBuffer.Mapped;
                U32 LocalDrawCount = ContainerArray_GetCount(Output->Draws);
                VkImageMemoryBarrier2 LocalBarrier;
                VkRenderingAttachmentInfo LocalAttachment;
                VkRenderingInfo LocalInfo;
                VkViewport LocalViewport;
                VkRect2D LocalScissor;
                U32 R;
                U32 D;
                U32 BoundShadowVariant = (U32)-1; // the spot pages share the sun's pipelines
                U32 BoundLocalVariant = (U32)-1; // the point pages run the octahedral pipelines

                // the whole atlas flips to the attachment layout; the first use
                // discards (nothing samples a page before its first refresh)
                memset(&LocalBarrier, 0, sizeof(LocalBarrier));
                LocalBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                LocalBarrier.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; // the previous frame's light passes sampled it
                LocalBarrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                LocalBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                LocalBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                LocalBarrier.oldLayout = Output->LocalShadowLayoutRead ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
                LocalBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                LocalBarrier.image = Output->LocalShadow.Image;
                LocalBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                LocalBarrier.subresourceRange.levelCount = 1;
                LocalBarrier.subresourceRange.layerCount = RENDERER_LOCAL_SHADOW_PAGES;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &LocalBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);

                LocalViewport.x = 0.0f;
                LocalViewport.y = 0.0f;
                LocalViewport.width = (F32)RENDERER_LOCAL_SHADOW_SIZE;
                LocalViewport.height = (F32)RENDERER_LOCAL_SHADOW_SIZE;
                LocalViewport.minDepth = 0.0f;
                LocalViewport.maxDepth = 1.0f;
                LocalScissor.offset.x = 0;
                LocalScissor.offset.y = 0;
                LocalScissor.extent.width = RENDERER_LOCAL_SHADOW_SIZE;
                LocalScissor.extent.height = RENDERER_LOCAL_SHADOW_SIZE;
                memset(&LocalAttachment, 0, sizeof(LocalAttachment));
                LocalAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                LocalAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                LocalAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                LocalAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                LocalAttachment.clearValue.depthStencil.depth = 1.0f;
                LocalAttachment.clearValue.depthStencil.stencil = 0;
                memset(&LocalInfo, 0, sizeof(LocalInfo));
                LocalInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                LocalInfo.renderArea.extent.width = RENDERER_LOCAL_SHADOW_SIZE;
                LocalInfo.renderArea.extent.height = RENDERER_LOCAL_SHADOW_SIZE;
                LocalInfo.layerCount = 1;
                LocalInfo.pDepthAttachment = &LocalAttachment;
                for (R = 0; R < Output->LocalRefreshCount; ++R)
                {
                        U32 Page = Output->LocalRefreshList[R];
                        const RendererLocalPage* State = &Output->LocalPages[Page];
                        Bool Spot = LocalUniform->PageParams2[Page][1] > 0.5f;
                        // the page's culling shape and push data, hoisted out of the
                        // draw loop: the cone's six clip planes were extracted per
                        // draw before (pages x draws plane normalizations per frame)
                        F32 SpotPlanes[6][4];
                        const F32* PageMatrix = LocalUniform->PageWorldToPage[Page];
                        F32 PageRange = LocalUniform->PageParams[Page][1];

                        if (Spot)
                        {
                                RendererFrame_ClipPlanes(SpotPlanes, PageMatrix);
                        }
                        LocalAttachment.imageView = Output->LocalShadowLayerViews[Page];
                        Vk.CmdBeginRendering(Command, &LocalInfo);
                        Vk.CmdSetViewport(Command, 0, 1, &LocalViewport);
                        Vk.CmdSetScissor(Command, 0, 1, &LocalScissor);
                        for (D = 0; D < LocalDrawCount; ++D)
                        {
                                const RendererDraw* Draw = &LocalDraws[D];
                                const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                                VkDeviceSize Offset = 0;

                                if (Mesh == NULL || Mesh->ShadowVariant == (U32)-1)
                                {
                                        continue; // a stale handle, or a mesh that never casts (the blended glass)
                                }
                                if (Spot)
                                {
                                        F32 PagePush[28]; // page light view-projection, alpha cutoff, the base color Mapping node transform

                                        if (!RendererFrame_BoxVisible(SpotPlanes, Draw->BoundsMin, Draw->BoundsMax))
                                        {
                                                continue; // outside the page's cone frustum: it cannot shadow the cone
                                        }
                                        if (Mesh->ShadowVariant != BoundShadowVariant)
                                        {
                                                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ShadowPipelines[Mesh->ShadowVariant]);
                                                BoundShadowVariant = Mesh->ShadowVariant;
                                        }
                                        MathMultiply(PagePush, PageMatrix, Draw->Model);
                                        PagePush[16] = Mesh->AlphaCutoff;
                                        PagePush[17] = 0.0f;
                                        PagePush[18] = 0.0f;
                                        PagePush[19] = 0.0f;
                                        memcpy(&PagePush[20], Mesh->UvTransforms[0], sizeof(F32) * 8); // the base color slot (the cutout alpha)
                                        Vk.CmdPushConstants(Command, Output->ShadowPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 28, PagePush);
                                }
                                else
                                {
                                        F32 PagePush[32]; // model matrix, the light's world position and range, alpha cutoff, the base color Mapping node transform
                                        U32 Variant = Mesh->LocalShadowVariant; // resolved at mesh creation: a textured opaque mesh casts solid, its raw flags match no compiled octahedral variant

                                        if (Variant == (U32)-1)
                                        {
                                                continue; // no octahedral page variant for the mesh's cutout shape
                                        }
                                        if (!RendererFrame_SphereVisible(State->LightPosition, PageRange, Draw->BoundsMin, Draw->BoundsMax))
                                        {
                                                continue; // outside the light's range: the page's sphere never sees it
                                        }
                                        if (Variant != BoundLocalVariant)
                                        {
                                                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->LocalShadowPipelines[Variant]);
                                                BoundLocalVariant = Variant;
                                        }
                                        memcpy(PagePush, Draw->Model, sizeof(F32) * 16);
                                        PagePush[16] = State->LightPosition[0];
                                        PagePush[17] = State->LightPosition[1];
                                        PagePush[18] = State->LightPosition[2];
                                        PagePush[19] = PageRange; // the page's range (the depth normalizer)
                                        PagePush[20] = Mesh->AlphaCutoff;
                                        PagePush[21] = 0.0f;
                                        PagePush[22] = 0.0f;
                                        PagePush[23] = 0.0f;
                                        memcpy(&PagePush[24], Mesh->UvTransforms[0], sizeof(F32) * 8);
                                        Vk.CmdPushConstants(Command, Output->LocalShadowPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 32, PagePush);
                                }
                                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Spot ? Output->ShadowPipelineLayout : Output->LocalShadowPipelineLayout, 0, 1, &Mesh->MaterialSet, 0, NULL);
                                Vk.CmdBindVertexBuffers(Command, 0, 1, &Mesh->VertexBuffer.Buffer, &Offset);
                                Vk.CmdBindIndexBuffer(Command, Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                                Vk.CmdDrawIndexed(Command, Mesh->IndexCount, 1, 0, 0, 0);
                        }
                        Vk.CmdEndRendering(Command);
                }
                // hand the atlas to the light passes and the GI relight: the
                // lighting compute, the forward fragment stage and the probe
                // update sample it
                memset(&LocalBarrier, 0, sizeof(LocalBarrier));
                LocalBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                LocalBarrier.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                LocalBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                LocalBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                LocalBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                LocalBarrier.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                LocalBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                LocalBarrier.image = Output->LocalShadow.Image;
                LocalBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                LocalBarrier.subresourceRange.levelCount = 1;
                LocalBarrier.subresourceRange.layerCount = RENDERER_LOCAL_SHADOW_PAGES;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &LocalBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
                Output->LocalShadowLayoutRead = true;
        }

        // hand the map to the light passes: the lighting compute and
        // the forward fragment stage sample it
        if (((const RendererGpuFrame*)Frame->FrameUniform.Mapped)->ShadowParams[0] > 0.5f)
        {
                VkImageMemoryBarrier2 SunHandoff;

                memset(&SunHandoff, 0, sizeof(SunHandoff));
                SunHandoff.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                SunHandoff.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                SunHandoff.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                SunHandoff.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                SunHandoff.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                SunHandoff.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                SunHandoff.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                SunHandoff.image = Output->Shadow.Image;
                SunHandoff.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                SunHandoff.subresourceRange.levelCount = 1;
                SunHandoff.subresourceRange.layerCount = RENDERER_SHADOW_CASCADES;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &SunHandoff;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }
        // the shadow span's timestamp: the sun cascades and the local light
        // pages share it (the pages render between the cascades and this
        // point of the command stream), so whichever ran leaves it at the
        // last depth write - a sunless frame with pages due still reports
        // their span, and a frame with neither shadow pass reads as zero (an
        // unwritten query would corrupt the following deltas)
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Bool ShadowWork = ((const RendererGpuFrame*)Frame->FrameUniform.Mapped)->ShadowParams[0] > 0.5f
                        || (Output->LocalShadows && Output->LocalRefreshCount > 0) || !Output->LocalShadowLayoutRead;

                Vk.CmdWriteTimestamp2(Command, ShadowWork ? VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                        Output->TimestampPool, Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 1);
        }

        // (3) G-buffer pass
        ClearValues[0].color.float32[0] = 0.0f;
        ClearValues[0].color.float32[1] = 0.0f;
        ClearValues[0].color.float32[2] = 0.0f;
        ClearValues[0].color.float32[3] = 0.0f;
        ClearValues[1] = ClearValues[0];
        ClearValues[1].color.float32[2] = 1.0f; // normal fallback (0, 0, 1)
        ClearValues[2] = ClearValues[0]; // emission clears to black (no emission)
        ClearValues[3] = ClearValues[0]; // the motion vector clears to zero (no history sample)
        ClearValues[4].depthStencil.depth = 1.0f;
        ClearValues[4].depthStencil.stencil = 0;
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
        ColorAttachments[3].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[3].imageView = Output->Velocity.View;
        ColorAttachments[3].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[3].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[3].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[3].clearValue = ClearValues[3];
        memset(&DepthAttachment, 0, sizeof(DepthAttachment));
        DepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        DepthAttachment.imageView = Output->Depth.View;
        DepthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        DepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        DepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        DepthAttachment.clearValue = ClearValues[4];
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        RenderingInfo.renderArea.extent.width = Output->Width;
        RenderingInfo.renderArea.extent.height = Output->Height;
        RenderingInfo.layerCount = 1;
        RenderingInfo.colorAttachmentCount = 4;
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
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 2, 1, &Output->DrawSets[Output->FrameIndex], 0, NULL); // the per-draw previous transforms (the M0 motion vectors)
        {
                const RendererDraw* Draws = (const RendererDraw*)ContainerArray_GetBuffer(Output->Draws);
                const RendererDraw* PrevDraws = (const RendererDraw*)ContainerArray_GetBuffer(Output->PrevDraws);
                const RendererGpuFrame* FrameUniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
                U32 DrawCount = ContainerArray_GetCount(Output->Draws);
                U32 PrevCount = ContainerArray_GetCount(Output->PrevDraws);
                F32 FrustumPlanes[6][4]; // the main camera's frustum in world space
                U32 I;
                U32 BoundVariant = (U32)-1;

                RendererFrame_ClipPlanes(FrustumPlanes, FrameUniform->ViewProj);
                for (I = 0; I < DrawCount; ++I)
                {
                        const RendererDraw* Draw = &Draws[I];
                        const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                        F32 PushConstants[61]; // model matrix, base color, material params (roughness, metallic, normal scale, alpha cutoff), emission (rgb color, w strength), the four Mapping node uv transforms, the draw index of the motion vectors
                        VkDeviceSize Offset = 0;
                        U32 K;

                        // the motion-vector pairing (the M0 prerequisite): the
                        // draw's previous transform - the same mesh at the same
                        // list index of the previous frame. A changed transform
                        // rides its true motion flagged dynamic; a missing
                        // history or a draw past the buffer's capacity renders
                        // with a zero motion vector flagged dynamic (the vertex
                        // stage falls back onto the current model)
                        if (I < RENDERER_MAX_DRAWS)
                        {
                                F32* Entry = (F32*)Frame->DrawTransforms.Mapped + I * 20;

                                if (I < PrevCount && PrevDraws[I].Mesh == Draw->Mesh)
                                {
                                        Bool Moved = false;

                                        for (K = 0; K < 16; ++K)
                                        {
                                                if (fabsf(PrevDraws[I].Model[K] - Draw->Model[K]) > 1e-6f)
                                                {
                                                        Moved = true;
                                                        break;
                                                }
                                        }
                                        memcpy(Entry, PrevDraws[I].Model, sizeof(Draw->Model));
                                        Entry[16] = Moved ? 1.0f : 0.0f;
                                }
                                else
                                {
                                        memcpy(Entry, Draw->Model, sizeof(Draw->Model)); // no history: a zero motion vector
                                        Entry[16] = 1.0f;
                                }
                                Entry[17] = 0.0f;
                                Entry[18] = 0.0f;
                                Entry[19] = 0.0f;
                        }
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
                        PushConstants[60] = I < RENDERER_MAX_DRAWS ? (F32)I : -1.0f; // the previous-transform buffer's index, -1: no history this frame
                        Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 61, PushConstants);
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
        ImageBarriers[3] = ImageBarriers[1];
        ImageBarriers[3].image = Output->Velocity.Image; // the resolve's motion vectors and the GI feed's dynamic flag
        ImageBarriers[4].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[4].srcStageMask = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[4].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[4].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[4].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[4].oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[4].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[4].image = Output->Depth.Image;
        ImageBarriers[4].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[4].subresourceRange.levelCount = 1;
        ImageBarriers[4].subresourceRange.layerCount = 1;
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
        Dependency.imageMemoryBarrierCount = 5;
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
        // Every light that lands in a cluster's list also feeds the
        // PhosphorShadows cluster visibility mask of its page: one
        // comparison sample of the page at the cluster's box center, the
        // cheap tier the light loop reads below full quality.
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->BinningPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 1, 1, &Output->ComputeSets[Output->FrameIndex], 0, NULL);
        Vk.CmdDispatch(Command, (Output->Cluster.GridX * Output->Cluster.GridY + 1) / 2, 1, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 3);
        }

        // (6) binning results are read by the lighting pass: the cluster light
        // lists and the PhosphorShadows visibility masks the same pass baked
        // (the lighting and forward passes read the masks below full quality)
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        BufferBarriers[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[1].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[1].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[1].buffer = Output->Cluster.Visibility.Buffer;
        BufferBarriers[1].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.bufferMemoryBarrierCount = 2;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // the async compute split (the design document's section 10, "optional:
        // a dedicated async compute queue"): the graphics head ends after the
        // light binning - everything the PhosphorGI batch reads is done - and
        // the GI batch (recorded at the top of the frame, before the graphics
        // command buffers) submits onto the compute queue as its own batch,
        // overlapping the lighting, the forward pass and the resolve below.
        // Without an async family the GI records inline between the forward
        // pass and the resolve, exactly as before
        if (AsyncGi)
        {
                if (Vk.EndCommandBuffer(Command) != VK_SUCCESS)
                {
                        return false;
                }
                Command = Frame->Command2; // the graphics tail: lighting, forward, resolve
                Vk.ResetCommandBuffer(Command, 0);
                memset(&BeginInfo, 0, sizeof(BeginInfo));
                BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
                {
                        return false;
                }
        }

        // (7) clustered deferred lighting. The async split gave this dispatch a
        // fresh command buffer: bind the sets again (the inline path rebinds
        // what the binning pass left bound, harmless and identical)
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 1, 1, &Output->ComputeSets[Output->FrameIndex], 0, NULL);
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
                // the async split hands the graphics tail a fresh command
                // buffer and dynamic state never crosses that boundary: the
                // pass sets its own viewport and scissor before the first
                // draw (the inline path inherits the G-buffer's, the same
                // values - the set is a no-op there)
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
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 1, 1, &Output->ForwardSets[Output->FrameIndex], 0, NULL);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 2, 1, &Output->DrawSets[Output->FrameIndex], 0, NULL); // the same M0 motion-vector set the G-buffer pass binds (the shared vertex stage reads it)
                for (I = 0; I < ForwardCount; ++I)
                {
                        const RendererDraw* Draw = &Draws[ForwardDraws[I].DrawIndex];
                        const RendererMesh* Mesh = (const RendererMesh*)HandlePool_Resolve(GlobalRenderer.MeshPool, Draw->Mesh);
                        F32 PushConstants[61]; // model matrix, base color, material params (roughness, metallic, normal scale, alpha cutoff), emission (rgb color, w strength), the four Mapping node uv transforms, the draw index of the motion vectors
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
                        PushConstants[60] = -1.0f; // no history: a zero motion vector flagged dynamic (a blended surface never feeds the world model anyway)
                        Vk.CmdPushConstants(Command, Output->ForwardPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 61, PushConstants);
                        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ForwardPipelineLayout, 3, 1, &Mesh->MaterialSet, 0, NULL);
                        Vk.CmdBindVertexBuffers(Command, 0, 1, &Mesh->VertexBuffer.Buffer, &Offset);
                        Vk.CmdBindIndexBuffer(Command, Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                        Vk.CmdDrawIndexed(Command, Mesh->IndexCount, 1, 0, 0, 0);
                }
                Vk.CmdEndRendering(Command);
                if (Output->TimestampPool != VK_NULL_HANDLE)
                {
                        Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 5);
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
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 5);
        }

        // (9) HDR to the compute readers (the jittered samples, read back with
        // the matching jittered InvProj so the reconstructed view position is
        // exact): the TAA resolve reads the lit frame here. The probe update's
        // relight reads the cluster light lists the binning pass wrote, so the
        // same dependency carries the lists to it.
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
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT; // the binning pass wrote the lists, the lighting pass read them
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (10) the PhosphorGI world passes and the probe update, inline on the
        // graphics queue (the no-async-family fallback: with one the batch
        // already recorded onto the compute queue between the graphics head
        // and this tail). The frame's own gathers already ran (the lighting
        // and forward passes read the previous updates); the written probes
        // hand off to the next frame's shading passes
        if (!AsyncGi)
        {
                if (Output->TimestampPool != VK_NULL_HANDLE)
                {
                        Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 6);
                }
                Output->FrameGiRecorded = RendererFrame_RecordGi(Command, Output);
                if (Output->TimestampPool != VK_NULL_HANDLE)
                {
                        Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                                Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 7);
                }
        }

        // (11) temporal antialiasing resolve: blends the motion-reprojected
        // history into the current HDR image (a copy while the antialiasing is
        // off or the history is invalid)
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->TaaPipelineLayout, 1, 1, &Output->TaaSets[Output->ResolveIndex], 0, NULL);
        Vk.CmdDispatch(Command, (Output->Width + 7) / 8, (Output->Height + 7) / 8, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 8);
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
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 9);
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
        VkPipelineStageFlags HeadWaitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; // the head batch starts with shadow depth writes, nothing later
        VkSubmitInfo Submits[2];
        VkPipelineStageFlags ComputeWaitStages[2];
        VkTimelineSemaphoreSubmitInfo TimelineInfo;
        VkPresentInfoKHR PresentInfo;
        VkResult Result;

        if (GlobalRenderer.AsyncQueue != VK_NULL_HANDLE)
        {
                // The async frame, three submissions over two queues: [A] the
                // graphics head (shadows, G-buffer, binning) waits the previous
                // frame's GI batch - it rewrites the shadow maps, the G-buffer
                // and the cluster lists the batch reads - and signals where
                // the world passes may start; [G] the GI batch on the compute
                // queue waits the graphics head and the previous frame's
                // graphics tail (its lighting gathers read the probe pair this
                // update rewrites - the probes ping-pong, so the batch writes
                // the buffer nobody reads); [B] the graphics tail (lighting,
                // forward, resolve) and the composition - the GI overlaps the
                // whole tail, the frame's critical path drops the GI's span.
                // Two timeline semaphores, one per queue ([A] and [B] signal
                // the frame timeline, [G] the GI one): the tail and the batch
                // run concurrent, and a timeline's signal values must strictly
                // increase in execution order, so neither may share one with
                // the other. A frame whose GI recorded nothing signals no G
                // value and the next frame's head waits nothing.
                U64 AValue = GlobalRenderer.TimelineNext++;
                U64 BValue = GlobalRenderer.TimelineNext++;
                U64 GValue = Output->FrameGiRecorded ? GlobalRenderer.TimelineNext++ : 0;
                VkSemaphore WaitSemaphores[2];
                U64 WaitValues[2];
                U32 WaitCount = 0;
                Bool GiSubmitted = false;
                Bool TailSubmitted = false;

                // [A] the graphics head
                memset(&Submits[0], 0, sizeof(Submits[0]));
                Submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                if (Output->PrevGiValue != 0)
                {
                        WaitSemaphores[WaitCount] = GlobalRenderer.GiTimeline;
                        WaitValues[WaitCount] = Output->PrevGiValue;
                        ++WaitCount;
                }
                Submits[0].waitSemaphoreCount = WaitCount;
                Submits[0].pWaitSemaphores = WaitSemaphores;
                Submits[0].pWaitDstStageMask = &HeadWaitStage;
                memset(&TimelineInfo, 0, sizeof(TimelineInfo));
                TimelineInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
                TimelineInfo.waitSemaphoreValueCount = WaitCount;
                TimelineInfo.pWaitSemaphoreValues = WaitValues;
                TimelineInfo.signalSemaphoreValueCount = 1;
                TimelineInfo.pSignalSemaphoreValues = &AValue;
                Submits[0].pNext = &TimelineInfo;
                Submits[0].signalSemaphoreCount = 1; // the timeline value rides the semaphore, not the info alone
                Submits[0].pSignalSemaphores = &GlobalRenderer.FrameTimeline;
                Submits[0].commandBufferCount = 1;
                Submits[0].pCommandBuffers = &Frame->Command;
                if (Vk.QueueSubmit(GlobalRenderer.Queue, 1, &Submits[0], VK_NULL_HANDLE) == VK_SUCCESS)
                {
                        // [G] the GI batch on the compute queue
                        if (Output->FrameGiRecorded)
                        {
                                VkSemaphore GiWaits[2];
                                U64 GiWaitValues[2];

                                GiWaits[0] = GlobalRenderer.FrameTimeline; // the head's signal and the tail's ride the frame timeline
                                GiWaitValues[0] = AValue;
                                ComputeWaitStages[0] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                                WaitCount = 1;
                                if (Output->PrevBValue != 0)
                                {
                                        GiWaits[1] = GlobalRenderer.FrameTimeline;
                                        GiWaitValues[1] = Output->PrevBValue;
                                        ComputeWaitStages[1] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                                        WaitCount = 2;
                                }
                                Vk.ResetFences(GlobalRenderer.Device, 1, &Frame->GiFence);
                                memset(&Submits[0], 0, sizeof(Submits[0]));
                                Submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                                Submits[0].pNext = &TimelineInfo;
                                Submits[0].waitSemaphoreCount = WaitCount;
                                Submits[0].pWaitSemaphores = GiWaits;
                                Submits[0].pWaitDstStageMask = ComputeWaitStages;
                                Submits[0].signalSemaphoreCount = 1;
                                Submits[0].pSignalSemaphores = &GlobalRenderer.GiTimeline;
                                TimelineInfo.waitSemaphoreValueCount = WaitCount;
                                TimelineInfo.pWaitSemaphoreValues = GiWaitValues;
                                TimelineInfo.signalSemaphoreValueCount = 1;
                                TimelineInfo.pSignalSemaphoreValues = &GValue;
                                Submits[0].commandBufferCount = 1;
                                Submits[0].pCommandBuffers = &Frame->GiCommand;
                                if (Vk.QueueSubmit(GlobalRenderer.AsyncQueue, 1, &Submits[0], Frame->GiFence) == VK_SUCCESS)
                                {
                                        GiSubmitted = true;
                                        Frame->GiSubmitted = true;
                                }
                        }
                        if (GiSubmitted || !Output->FrameGiRecorded)
                        {
                                // [B] the graphics tail and the composition:
                                // the tail signals where the next frame's GI
                                // batch may start (its probes), the composition
                                // waits the acquire like always
                                memset(&Submits[0], 0, sizeof(Submits[0]));
                                Submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                                Submits[0].pNext = &TimelineInfo;
                                Submits[0].signalSemaphoreCount = 1;
                                Submits[0].pSignalSemaphores = &GlobalRenderer.FrameTimeline; // the tail joins the head's timeline
                                TimelineInfo.waitSemaphoreValueCount = 0;
                                TimelineInfo.pWaitSemaphoreValues = NULL;
                                TimelineInfo.signalSemaphoreValueCount = 1;
                                TimelineInfo.pSignalSemaphoreValues = &BValue;
                                Submits[0].commandBufferCount = 1;
                                Submits[0].pCommandBuffers = &Frame->Command2;
                                memset(&Submits[1], 0, sizeof(Submits[1]));
                                Submits[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                                Submits[1].waitSemaphoreCount = 1;
                                Submits[1].pWaitSemaphores = &Frame->AcquireSemaphore;
                                Submits[1].pWaitDstStageMask = &WaitStage;
                                Submits[1].commandBufferCount = 1;
                                Submits[1].pCommandBuffers = &Frame->CompositionCommand;
                                Submits[1].signalSemaphoreCount = 1;
                                Submits[1].pSignalSemaphores = &RenderSemaphore;
                                if (Vk.QueueSubmit(GlobalRenderer.Queue, 2, Submits, Frame->Fence) == VK_SUCCESS)
                                {
                                        TailSubmitted = true;
                                }
                        }
                }
                // only the values something actually signaled survive the frame
                // (a failed submission's waits would hang the next frame)
                Output->PrevGiValue = GiSubmitted ? GValue : 0;
                Output->PrevBValue = TailSubmitted ? BValue : 0;
                if (!TailSubmitted)
                {
                        RendererCore_SignalFenceBounded(Frame->Fence, Frame->AcquireSemaphore); // keep the fence invariant
                        return false;
                }
                Frame->TimestampsWritten = true; // this submission resets and writes the slot's queries
                Output->SubmissionSerial += 1;
        }
        else
        {
                // Two batches in one submission: the G-buffer, binning, the
                // lighting, the inline GI and the resolve run without any wait,
                // and only the composition batch waits on the acquire at the
                // color attachment stage - a late image availability stalls the
                // tone map alone, not the G-buffer pass.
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
        }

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
