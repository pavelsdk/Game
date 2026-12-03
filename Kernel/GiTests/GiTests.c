/*
        GiTests.c - the PhosphorGI clip math tests (see Kernel\Gi\GiClip.h):
        the pure functions only, no Kernel dependency, so the suite compiles
        and runs anywhere. The state machine of Kernel\Gi\Gi.c follows the
        same formulas through the module API.
*/

#include "../Gi/GiClip.h"
#include "../ThirdParty/Utest/utest.h"

#include <math.h>
#include <string.h>

// A tiny deterministic generator: the nesting sweep must cover arbitrary
// camera positions without depending on the platform's rand.
static U32 GiTestsRandom(U32* State)
{
        *State = *State * 1664525u + 1013904223u;
        return *State >> 8;
}

static F32 GiTestsRandomPosition(U32* State)
{
        return ((F32)GiTestsRandom(State) / (F32)0x00FFFFFFu - 0.5f) * 2000.0f;
}

UTEST(GiClip, VoxelSizeDoublesPerLevel)
{
        ASSERT_EQ(0.15f, GiClipVoxelSize(0.15f, 0));
        ASSERT_EQ(0.3f, GiClipVoxelSize(0.15f, 1));
        ASSERT_EQ(0.6f, GiClipVoxelSize(0.15f, 2));
        ASSERT_EQ(2.4f, GiClipVoxelSize(0.15f, 4));
}

UTEST(GiClip, HalfExtent)
{
        ASSERT_EQ(9.6f, GiClipHalfExtent(128, 0.15f)); // 128 * 0.15 / 2
        ASSERT_EQ(19.2f, GiClipHalfExtent(128, 0.3f));
}

UTEST(GiClip, SnapOriginLandsOnTheVoxelGrid)
{
        F32 Origin[3];
        const F32 Camera[3] = { 12.37f, -8.91f, 0.04f };

        GiClipSnapOrigin(Origin, Camera, 0.15f);
        ASSERT_NEAR(floorf(Origin[0] / 0.15f) * 0.15f, Origin[0], 1e-4f);
        ASSERT_NEAR(floorf(Origin[1] / 0.15f) * 0.15f, Origin[1], 1e-4f);
        ASSERT_NEAR(floorf(Origin[2] / 0.15f) * 0.15f, Origin[2], 1e-4f);
        ASSERT_TRUE(Origin[0] <= Camera[0] && Camera[0] - Origin[0] < 0.15f);
        ASSERT_TRUE(Origin[1] <= Camera[1] && Camera[1] - Origin[1] < 0.15f);
}

UTEST(GiClip, NestedHoldsForEveryCameraPosition)
{
        // the snapping policy makes the design document's nesting invariant
        // structural: any width of at least 4 texels nests unconditionally
        const U32 Widths[] = { 4, 8, 32, 128 };
        U32 W;
        U32 I;

        for (W = 0; W < sizeof(Widths) / sizeof(Widths[0]); ++W)
        {
                for (I = 0; I < 4096; ++I)
                {
                        U32 State = I * 7919u + W;
                        F32 Camera[3] = { GiTestsRandomPosition(&State), GiTestsRandomPosition(&State), GiTestsRandomPosition(&State) };
                        F32 Fine[3];
                        F32 Coarse[3];

                        GiClipSnapOrigin(Fine, Camera, 0.15f);
                        GiClipSnapOrigin(Coarse, Camera, 0.3f);
                        ASSERT_TRUE(GiClipNested(Fine, 0.15f, Coarse, 0.3f, Widths[W]));

                        GiClipSnapOrigin(Coarse, Camera, 2.4f);
                        ASSERT_TRUE(GiClipNested(Fine, 0.15f, Coarse, 2.4f, Widths[W]));
                }
        }
}

UTEST(GiClip, NestedRejectsAFallenOutClip)
{
        F32 Fine[3] = { 0.0f, 0.0f, 0.0f };
        F32 Coarse[3] = { 100.0f, 0.0f, 0.0f };

        ASSERT_FALSE(GiClipNested(Fine, 0.15f, Coarse, 0.3f, 128)); // the coarse clip is 100 m away
}

UTEST(GiClip, WrapTexelAddressesTheCoverage)
{
        const F32 Origin[3] = { 0.0f, 0.0f, 0.0f };

        ASSERT_EQ(64, GiClipWrapTexel(0.0f, Origin[0], 0.15f, 128)); // the centre texel
        ASSERT_EQ(65, GiClipWrapTexel(0.15f, Origin[0], 0.15f, 128)); // one voxel towards +x
        ASSERT_EQ(63, GiClipWrapTexel(-0.15f, Origin[0], 0.15f, 128)); // one voxel towards -x
        ASSERT_EQ(0, GiClipWrapTexel(-9.6f, Origin[0], 0.15f, 128)); // the negative edge
        ASSERT_EQ(127, GiClipWrapTexel(9.599f, Origin[0], 0.15f, 128)); // the positive edge
        ASSERT_EQ(127, GiClipWrapTexel(-9.75f, Origin[0], 0.15f, 128)); // below the coverage wraps to the ring's far side
        ASSERT_EQ(64, GiClipWrapTexel(19.2f, Origin[0], 0.15f, 128)); // a full lap wraps to the centre
}

UTEST(GiClip, RefillExposesNothingWithoutAMove)
{
        GiClipRefillBox Boxes[GI_CLIP_MAX_REFILL_BOXES];
        const F32 Origin[3] = { 3.0f, -6.0f, 1.2f };

        ASSERT_EQ(0, GiClipRefillBoxes(Origin, Origin, 0.15f, 128, Boxes));
}

UTEST(GiClip, RefillExposesTheFarSideOnAPlusMove)
{
        GiClipRefillBox Boxes[GI_CLIP_MAX_REFILL_BOXES];
        const F32 OldOrigin[3] = { 0.0f, 0.0f, 0.0f };
        const F32 NewOrigin[3] = { 0.3f, 0.0f, 0.0f }; // two voxels towards +x
        F32 Half = GiClipHalfExtent(128, 0.15f);
        U32 Count;

        Count = GiClipRefillBoxes(OldOrigin, NewOrigin, 0.15f, 128, Boxes);
        ASSERT_EQ(1, Count);
        ASSERT_NEAR(OldOrigin[0] + Half, Boxes[0].Min[0], 1e-4f); // the new far side strip
        ASSERT_NEAR(NewOrigin[0] + Half, Boxes[0].Max[0], 1e-4f);
        ASSERT_NEAR(NewOrigin[1] - Half, Boxes[0].Min[1], 1e-4f); // the full cross section
        ASSERT_NEAR(NewOrigin[1] + Half, Boxes[0].Max[1], 1e-4f);
        ASSERT_NEAR(NewOrigin[2] - Half, Boxes[0].Min[2], 1e-4f);
        ASSERT_NEAR(NewOrigin[2] + Half, Boxes[0].Max[2], 1e-4f);
}

UTEST(GiClip, RefillExposesTheNearSideOnAMinusMove)
{
        GiClipRefillBox Boxes[GI_CLIP_MAX_REFILL_BOXES];
        const F32 OldOrigin[3] = { 0.0f, 0.6f, 0.0f };
        const F32 NewOrigin[3] = { 0.0f, 0.0f, 0.0f }; // four voxels towards -y
        F32 Half = GiClipHalfExtent(128, 0.15f);
        U32 Count;

        Count = GiClipRefillBoxes(OldOrigin, NewOrigin, 0.15f, 128, Boxes);
        ASSERT_EQ(1, Count);
        ASSERT_NEAR(NewOrigin[1] - Half, Boxes[0].Min[1], 1e-4f); // the new near side strip
        ASSERT_NEAR(OldOrigin[1] - Half, Boxes[0].Max[1], 1e-4f);
}

UTEST(GiClip, RefillExposesOneBoxPerMovedAxis)
{
        GiClipRefillBox Boxes[GI_CLIP_MAX_REFILL_BOXES];
        const F32 OldOrigin[3] = { 0.0f, 0.0f, 0.0f };
        const F32 NewOrigin[3] = { 0.3f, -0.45f, 0.6f }; // a diagonal walk
        U32 Count;

        Count = GiClipRefillBoxes(OldOrigin, NewOrigin, 0.15f, 128, Boxes);
        ASSERT_EQ(3, Count);
}

UTEST(GiClip, CoverageBoxSpansTheWholeClip)
{
        GiClipRefillBox Box;
        const F32 Origin[3] = { 1.0f, 2.0f, 3.0f };
        F32 Half = GiClipHalfExtent(128, 0.15f);

        GiClipCoverageBox(Origin, 0.15f, 128, &Box);
        ASSERT_NEAR(Origin[0] - Half, Box.Min[0], 1e-4f);
        ASSERT_NEAR(Origin[0] + Half, Box.Max[0], 1e-4f);
        ASSERT_NEAR(Origin[2] - Half, Box.Min[2], 1e-4f);
        ASSERT_NEAR(Origin[2] + Half, Box.Max[2], 1e-4f);
}

UTEST(GiClip, ClampLevelStaysInsideTheLadder)
{
        ASSERT_EQ(0, GiClipClampLevel(0, 5));
        ASSERT_EQ(4, GiClipClampLevel(4, 5));
        ASSERT_EQ(4, GiClipClampLevel(9, 5));
}

UTEST(GiClip, LevelForDistanceFollowsTheHalfExtents)
{
        // a 16 wide, 1 m voxel ladder: the half extents are 8, 16, 32 m
        ASSERT_EQ(0, GiClipLevelForDistance(0.0f, 16, 1.0f, 3));
        ASSERT_EQ(0, GiClipLevelForDistance(8.0f, 16, 1.0f, 3));
        ASSERT_EQ(1, GiClipLevelForDistance(8.01f, 16, 1.0f, 3));
        ASSERT_EQ(1, GiClipLevelForDistance(16.0f, 16, 1.0f, 3));
        ASSERT_EQ(2, GiClipLevelForDistance(16.01f, 16, 1.0f, 3));
        ASSERT_EQ(2, GiClipLevelForDistance(100.0f, 16, 1.0f, 3)); // clamped into the ladder
        // a 0 ladder never runs (the guard)
        ASSERT_EQ(0, GiClipLevelForDistance(100.0f, 16, 1.0f, 0));
}

UTEST_MAIN()
