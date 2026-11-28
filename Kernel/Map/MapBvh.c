/*
        MapBvh.c - median-split BVH over the entity bounds, box, frustum and
        ray queries.
*/

#include "MapInternal.h"

typedef struct MapBvhBuild
{
        MapBvhNode* Nodes;
        U32 NodeCount;
        U32 NodeCapacity;
        const MapEntityData* Entities;
        U32* Order;
} MapBvhBuild;

static Bool MapBvhPushNode(MapBvhBuild* Build, U32* IndexOut)
{
        if (Build->NodeCount == Build->NodeCapacity)
        {
                U32 NewCapacity = Build->NodeCapacity ? Build->NodeCapacity * 2 : 64;
                MapBvhNode* Nodes = (MapBvhNode*)MemoryGp_Alloc(MapInternal_Gp(),
                        (ISize)NewCapacity * (ISize)sizeof(MapBvhNode), MemoryTagAssets);
                if (Nodes == NULL)
                {
                        return false;
                }
                if (Build->Nodes)
                {
                        memcpy(Nodes, Build->Nodes, (ISize)Build->NodeCount * (ISize)sizeof(MapBvhNode));
                        MemoryGp_Free(MapInternal_Gp(), Build->Nodes);
                }
                Build->Nodes = Nodes;
                Build->NodeCapacity = NewCapacity;
        }
        *IndexOut = Build->NodeCount++;
        return true;
}

static void MapBvhRangeBounds(const MapBvhBuild* Build, U32 First, U32 Count, F32 Min[3], F32 Max[3])
{
        const MapEntityData* Entity = &Build->Entities[Build->Order[First]];
        U32 Axis;
        U32 I;

        Min[0] = Entity->Min[0];
        Min[1] = Entity->Min[1];
        Min[2] = Entity->Min[2];
        Max[0] = Entity->Max[0];
        Max[1] = Entity->Max[1];
        Max[2] = Entity->Max[2];
        for (I = 1; I < Count; ++I)
        {
                Entity = &Build->Entities[Build->Order[First + I]];
                for (Axis = 0; Axis < 3; ++Axis)
                {
                        if (Entity->Min[Axis] < Min[Axis])
                        {
                                Min[Axis] = Entity->Min[Axis];
                        }
                        if (Entity->Max[Axis] > Max[Axis])
                        {
                                Max[Axis] = Entity->Max[Axis];
                        }
                }
        }
}

// Sort Order[Lo..Hi] by the Axis centroid component of the entity bounds.

static F32 MapBvhCentroid(const MapBvhBuild* Build, U32 Entity, U32 Axis)
{
        const MapEntityData* Data = &Build->Entities[Entity];

        return (Data->Min[Axis] + Data->Max[Axis]) * 0.5f;
}

static void MapBvhSortRange(MapBvhBuild* Build, ISize Lo, ISize Hi, U32 Axis)
{
        while (Lo < Hi)
        {
                ISize I = Lo;
                ISize J = Hi;
                F32 PivotKey = MapBvhCentroid(Build, Build->Order[(USize)(Lo + Hi) / 2], Axis);

                while (I <= J)
                {
                        while (MapBvhCentroid(Build, Build->Order[I], Axis) < PivotKey)
                        {
                                ++I;
                        }
                        while (MapBvhCentroid(Build, Build->Order[J], Axis) > PivotKey)
                        {
                                --J;
                        }
                        if (I <= J)
                        {
                                U32 Swap = Build->Order[I];

                                Build->Order[I] = Build->Order[J];
                                Build->Order[J] = Swap;
                                ++I;
                                --J;
                        }
                }
                if (J - Lo < Hi - I)
                {
                        MapBvhSortRange(Build, Lo, J, Axis);
                        Lo = I;
                }
                else
                {
                        MapBvhSortRange(Build, I, Hi, Axis);
                        Hi = J;
                }
        }
}

// Fill the preallocated node NodeIndex with the range [First, First+Count).
// Internal nodes reserve their two children back to back, so the right child
// is always Left + 1.

static Bool MapBvhBuildNode(MapBvhBuild* Build, U32 NodeIndex, U32 First, U32 Count)
{
        F32 Min[3];
        F32 Max[3];
        U32 Axis;
        U32 Half;
        U32 LeftChild;
        U32 RightChild;

        MapBvhRangeBounds(Build, First, Count, Min, Max);
        Axis = 0;
        if (Max[1] - Min[1] > Max[Axis] - Min[Axis])
        {
                Axis = 1;
        }
        if (Max[2] - Min[2] > Max[Axis] - Min[Axis])
        {
                Axis = 2;
        }
        if (Count <= MAP_BVH_LEAF || Max[Axis] - Min[Axis] <= 0.0f)
        {
                // small range, or every centroid sits in one plane: no split
                MapBvhNode* Node = &Build->Nodes[NodeIndex];

                memcpy(Node->Min, Min, sizeof(Min));
                memcpy(Node->Max, Max, sizeof(Max));
                Node->Left = First;
                Node->Count = Count;
                return true;
        }

        MapBvhSortRange(Build, (ISize)First, (ISize)(First + Count) - 1, Axis);
        Half = Count / 2;
        if (!MapBvhPushNode(Build, &LeftChild) || !MapBvhPushNode(Build, &RightChild))
        {
                return false;
        }
        if (!MapBvhBuildNode(Build, LeftChild, First, Half))
        {
                return false;
        }
        if (!MapBvhBuildNode(Build, RightChild, First + Half, Count - Half))
        {
                return false;
        }

        // the children may have grown the node array: index it fresh
        {
                MapBvhNode* Node = &Build->Nodes[NodeIndex];

                memcpy(Node->Min, Min, sizeof(Min));
                memcpy(Node->Max, Max, sizeof(Max));
                Node->Left = LeftChild;
                Node->Count = 0;
        }
        return true;
}

Bool MapBvh_Build(MapBvh* Bvh, const MapEntityData* Entities, U32 EntityCount)
{
        MapBvhBuild Build;
        U32 Root;
        U32 I;

        memset(Bvh, 0, sizeof(*Bvh));
        if (EntityCount == 0)
        {
                return true;
        }
        Build.Nodes = NULL;
        Build.NodeCount = 0;
        Build.NodeCapacity = 0;
        Build.Entities = Entities;
        Build.Order = (U32*)MemoryGp_Alloc(MapInternal_Gp(),
                (ISize)EntityCount * (ISize)sizeof(U32), MemoryTagAssets);
        if (Build.Order == NULL)
        {
                return false;
        }
        for (I = 0; I < EntityCount; ++I)
        {
                Build.Order[I] = I;
        }
        if (!MapBvhPushNode(&Build, &Root) || !MapBvhBuildNode(&Build, Root, 0, EntityCount))
        {
                MemoryGp_Free(MapInternal_Gp(), Build.Order);
                if (Build.Nodes)
                {
                        MemoryGp_Free(MapInternal_Gp(), Build.Nodes);
                }
                return false;
        }
        Bvh->Nodes = Build.Nodes;
        Bvh->NodeCount = Build.NodeCount;
        Bvh->Order = Build.Order;
        return true;
}

void MapBvh_Destroy(MapBvh* Bvh)
{
        if (Bvh->Nodes)
        {
                MemoryGp_Free(MapInternal_Gp(), Bvh->Nodes);
        }
        if (Bvh->Order)
        {
                MemoryGp_Free(MapInternal_Gp(), Bvh->Order);
        }
        memset(Bvh, 0, sizeof(*Bvh));
}

static Bool MapBvhBoxOverlap(const F32 AMin[3], const F32 AMax[3], const F32 BMin[3], const F32 BMax[3])
{
        return AMin[0] <= BMax[0] && AMax[0] >= BMin[0]
                && AMin[1] <= BMax[1] && AMax[1] >= BMin[1]
                && AMin[2] <= BMax[2] && AMax[2] >= BMin[2];
}

U32 MapBvh_QueryBox(const MapBvh* Bvh, const MapEntityData* Entities, const F32 Min[3], const F32 Max[3], U32* Out, U32 Cap)
{
        U32 Stack[128];
        I32 Top = 0;
        U32 Found = 0;

        if (Bvh->NodeCount == 0)
        {
                return 0;
        }
        Stack[Top++] = 0;
        while (Top > 0)
        {
                const MapBvhNode* Node = &Bvh->Nodes[Stack[--Top]];

                if (!MapBvhBoxOverlap(Node->Min, Node->Max, Min, Max))
                {
                        continue;
                }
                if (Node->Count)
                {
                        U32 I;

                        for (I = 0; I < Node->Count; ++I)
                        {
                                U32 Entity = Bvh->Order[Node->Left + I];

                                if (MapBvhBoxOverlap(Entities[Entity].Min, Entities[Entity].Max, Min, Max))
                                {
                                        if (Out && Found < Cap)
                                        {
                                                Out[Found] = Entity;
                                        }
                                        ++Found;
                                }
                        }
                }
                else
                {
                        if (Top < (I32)(sizeof(Stack) / sizeof(Stack[0])) - 2)
                        {
                                Stack[Top++] = Node->Left;
                                Stack[Top++] = Node->Left + 1;
                        }
                        else
                        {
                                return Found; // traversal stack full: report what was found, never index past it
                        }
                }
        }
        return Found;
}

// True when the bounds are fully outside one plane (the positive vertex has a
// negative signed distance); bounds inside or straddling survive.

static Bool MapBvhPlaneCulls(const F32* Planes, const F32 Min[3], const F32 Max[3])
{
        U32 Plane;

        for (Plane = 0; Plane < 6; ++Plane)
        {
                const F32* P = Planes + Plane * 4;
                F32 X = P[0] > 0.0f ? Max[0] : Min[0];
                F32 Y = P[1] > 0.0f ? Max[1] : Min[1];
                F32 Z = P[2] > 0.0f ? Max[2] : Min[2];

                if (P[0] * X + P[1] * Y + P[2] * Z + P[3] < 0.0f)
                {
                        return true;
                }
        }
        return false;
}

U32 MapBvh_QueryFrustum(const MapBvh* Bvh, const MapEntityData* Entities, const F32* Planes, U32* Out, U32 Cap)
{
        U32 Stack[128];
        I32 Top = 0;
        U32 Found = 0;

        if (Bvh->NodeCount == 0)
        {
                return 0;
        }
        Stack[Top++] = 0;
        while (Top > 0)
        {
                const MapBvhNode* Node = &Bvh->Nodes[Stack[--Top]];

                if (MapBvhPlaneCulls(Planes, Node->Min, Node->Max))
                {
                        continue;
                }
                if (Node->Count)
                {
                        U32 I;

                        for (I = 0; I < Node->Count; ++I)
                        {
                                U32 Entity = Bvh->Order[Node->Left + I];

                                if (!MapBvhPlaneCulls(Planes, Entities[Entity].Min, Entities[Entity].Max))
                                {
                                        if (Out && Found < Cap)
                                        {
                                                Out[Found] = Entity;
                                        }
                                        ++Found;
                                }
                        }
                }
                else
                {
                        if (Top < (I32)(sizeof(Stack) / sizeof(Stack[0])) - 2)
                        {
                                Stack[Top++] = Node->Left;
                                Stack[Top++] = Node->Left + 1;
                        }
                }
        }
        return Found;
}

// Slab test of one bounds pair against [0, MaxDistance]; HitDistance receives
// the entry distance. Degenerate directions are handled per axis.

static Bool MapBvhRayAabb(const F32 Origin[3], const F32 Direction[3], const F32 Min[3], const F32 Max[3], F32 MaxDistance, F32* HitDistance)
{
        F32 T0 = 0.0f;
        F32 T1 = MaxDistance;
        U32 Axis;

        for (Axis = 0; Axis < 3; ++Axis)
        {
                if (fabsf(Direction[Axis]) < 1e-12f)
                {
                        if (Origin[Axis] < Min[Axis] || Origin[Axis] > Max[Axis])
                        {
                                return false;
                        }
                        continue;
                }
                {
                        F32 NearT = (Min[Axis] - Origin[Axis]) / Direction[Axis];
                        F32 FarT = (Max[Axis] - Origin[Axis]) / Direction[Axis];
                        F32 Swap;

                        if (NearT > FarT)
                        {
                                Swap = NearT;
                                NearT = FarT;
                                FarT = Swap;
                        }
                        if (NearT > T0)
                        {
                                T0 = NearT;
                        }
                        if (FarT < T1)
                        {
                                T1 = FarT;
                        }
                        if (T0 > T1)
                        {
                                return false;
                        }
                }
        }
        *HitDistance = T0;
        return true;
}

Bool MapBvh_Raycast(const MapBvh* Bvh, const MapEntityData* Entities, const F32 Origin[3], const F32 Direction[3], F32 MaxDistance, MapRaycastHit* Out)
{
        F32 BestDistance = MaxDistance;
        U32 BestEntity = (U32)-1;
        U32 Stack[128];
        I32 Top = 0;

        if (Bvh->NodeCount == 0)
        {
                return false;
        }
        Stack[Top++] = 0;
        while (Top > 0)
        {
                const MapBvhNode* Node = &Bvh->Nodes[Stack[--Top]];
                F32 NodeDistance;

                if (!MapBvhRayAabb(Origin, Direction, Node->Min, Node->Max, BestDistance, &NodeDistance))
                {
                        continue;
                }
                if (Node->Count)
                {
                        U32 I;

                        for (I = 0; I < Node->Count; ++I)
                        {
                                U32 Entity = Bvh->Order[Node->Left + I];
                                F32 Distance;

                                if (MapBvhRayAabb(Origin, Direction, Entities[Entity].Min, Entities[Entity].Max, BestDistance, &Distance) && Distance < BestDistance)
                                {
                                        BestDistance = Distance;
                                        BestEntity = Entity;
                                }
                        }
                }
                else
                {
                        if (Top < (I32)(sizeof(Stack) / sizeof(Stack[0])) - 2)
                        {
                                Stack[Top++] = Node->Left;
                                Stack[Top++] = Node->Left + 1;
                        }
                }
        }
        if (BestEntity == (U32)-1)
        {
                return false;
        }
        if (Out)
        {
                Out->Entity = BestEntity;
                Out->Distance = BestDistance;
                Out->Point[0] = Origin[0] + Direction[0] * BestDistance;
                Out->Point[1] = Origin[1] + Direction[1] * BestDistance;
                Out->Point[2] = Origin[2] + Direction[2] * BestDistance;
        }
        return true;
}
