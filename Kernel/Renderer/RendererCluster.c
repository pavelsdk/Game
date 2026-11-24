/*
        RendererCluster.c - the view-space cluster grid: bounding boxes built on
        the CPU into a mapped storage buffer, and the device-local light list the
        binning compute pass fills every frame.
*/

#include "RendererInternal.h"

// View-space aabb of one cluster: the 8 corners of its pixel rect projected
// to its two depth planes, through the frame's projection matrix.

static void RendererCluster_FillAabbs(RendererOutput* Output, F32 NearZ, F32 FarZ, F32 FovYRadians)
{
        F32 Projection[16];
        F32 Project00;
        F32 Project11;
        F32 Ratio = FarZ / NearZ;
        RendererGpuCluster* Aabbs = (RendererGpuCluster*)Output->Cluster.Aabb.Mapped;
        U32 Cx;
        U32 Cy;
        U32 Cz;

        RendererMathPerspective(Projection, FovYRadians, (F32)Output->Width / (F32)Output->Height, NearZ, FarZ);
        Project00 = Projection[0];
        Project11 = Projection[5];
        for (Cz = 0; Cz < Output->Cluster.GridZ; ++Cz)
        {
                F32 Depths[2];
                F32 MinZ = NearZ * powf(Ratio, (F32)Cz / (F32)Output->Cluster.GridZ);
                F32 MaxZ = NearZ * powf(Ratio, (F32)(Cz + 1) / (F32)Output->Cluster.GridZ);

                Depths[0] = MinZ;
                Depths[1] = MaxZ > MinZ ? MaxZ : MinZ * 1.0001f;
                for (Cy = 0; Cy < Output->Cluster.GridY; ++Cy)
                {
                        U32 Py[2];
                        U32 Px[2];

                        Py[0] = Cy * RENDERER_CLUSTER_TILE;
                        Py[1] = (Cy + 1) * RENDERER_CLUSTER_TILE;
                        if (Py[1] > Output->Height)
                        {
                                Py[1] = Output->Height;
                        }
                        for (Cx = 0; Cx < Output->Cluster.GridX; ++Cx)
                        {
                                RendererGpuCluster* Aabb = &Aabbs[Cz * Output->Cluster.GridX * Output->Cluster.GridY + Cy * Output->Cluster.GridX + Cx];
                                F32 Min[3] = { 3.402823466e+38f, 3.402823466e+38f, 3.402823466e+38f };
                                F32 Max[3] = { -3.402823466e+38f, -3.402823466e+38f, -3.402823466e+38f };
                                U32 PointIndex;
                                U32 DepthIndex;
                                U32 Axis;

                                Px[0] = Cx * RENDERER_CLUSTER_TILE;
                                Px[1] = (Cx + 1) * RENDERER_CLUSTER_TILE;
                                if (Px[1] > Output->Width)
                                {
                                        Px[1] = Output->Width;
                                }
                                for (PointIndex = 0; PointIndex < 4; ++PointIndex)
                                {
                                        F32 PixelX = (F32)Px[PointIndex & 1];
                                        F32 PixelY = (F32)Py[(PointIndex >> 1) & 1];
                                        F32 NdcX = (PixelX / (F32)Output->Width) * 2.0f - 1.0f;
                                        F32 NdcY = (PixelY / (F32)Output->Height) * 2.0f - 1.0f;

                                        for (DepthIndex = 0; DepthIndex < 2; ++DepthIndex)
                                        {
                                                F32 Depth = Depths[DepthIndex];
                                                F32 Point[3];
                                                U32 Axis;

                                                Point[0] = NdcX * Depth / Project00;
                                                Point[1] = NdcY * Depth / Project11;
                                                Point[2] = -Depth;
                                                for (Axis = 0; Axis < 3; ++Axis)
                                                {
                                                        if (Point[Axis] < Min[Axis])
                                                        {
                                                                Min[Axis] = Point[Axis];
                                                        }
                                                        if (Point[Axis] > Max[Axis])
                                                        {
                                                                Max[Axis] = Point[Axis];
                                                        }
                                                }
                                        }
                                }
                                for (Axis = 0; Axis < 3; ++Axis)
                                {
                                        Aabb->Min[Axis] = Min[Axis];
                                        Aabb->Max[Axis] = Max[Axis];
                                }
                                Aabb->Min[3] = 0.0f;
                                Aabb->Max[3] = 0.0f;
                        }
                }
        }
}

// Grid lifetime

Bool RendererCluster_Create(RendererOutput* Output, F32 NearZ, F32 FarZ, F32 FovYRadians)
{
        RendererClusterGrid* Cluster = &Output->Cluster;

        if (NearZ <= 0.0f || FarZ <= NearZ || FovYRadians <= 0.0f)
        {
                return false;
        }
        Cluster->GridX = (Output->Width + RENDERER_CLUSTER_TILE - 1) / RENDERER_CLUSTER_TILE;
        Cluster->GridY = (Output->Height + RENDERER_CLUSTER_TILE - 1) / RENDERER_CLUSTER_TILE;
        Cluster->GridZ = RENDERER_CLUSTER_SLICES;
        Cluster->ClusterCount = Cluster->GridX * Cluster->GridY * Cluster->GridZ;
        Cluster->NearZ = NearZ;
        Cluster->FarZ = FarZ;
        Cluster->FovYRadians = FovYRadians;
        Cluster->LightsSize = (VkDeviceSize)Cluster->ClusterCount * (1 + RENDERER_MAX_CLUSTER_LIGHTS) * sizeof(U32);

        if (!RendererMemory_CreateBuffer(&Cluster->Aabb, (VkDeviceSize)Cluster->ClusterCount * sizeof(RendererGpuCluster),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                || !RendererMemory_CreateBuffer(&Cluster->Lights, Cluster->LightsSize,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) // never transferred: the binning pass overwrites every count
        {
                RendererCluster_Destroy(Output);
                return false;
        }
        RendererCluster_FillAabbs(Output, NearZ, FarZ, FovYRadians);
        return true;
}

void RendererCluster_Destroy(RendererOutput* Output)
{
        RendererClusterGrid* Cluster = &Output->Cluster;

        RendererMemory_DestroyBuffer(&Cluster->Aabb);
        RendererMemory_DestroyBuffer(&Cluster->Lights);
        Cluster->ClusterCount = 0;
        Cluster->GridX = 0;
        Cluster->GridY = 0;
        Cluster->GridZ = 0;
}

Bool RendererCluster_Rebuild(RendererOutput* Output, F32 NearZ, F32 FarZ, F32 FovYRadians)
{
        if (Output->Cluster.ClusterCount == 0 || NearZ <= 0.0f || FarZ <= NearZ || FovYRadians <= 0.0f)
        {
                return false;
        }
        if (Vk.DeviceWaitIdle(GlobalRenderer.Device) != VK_SUCCESS)
        {
                return false; // device lost: the old boxes stay in place
        }
        Output->Cluster.NearZ = NearZ;
        Output->Cluster.FarZ = FarZ;
        Output->Cluster.FovYRadians = FovYRadians;
        RendererCluster_FillAabbs(Output, NearZ, FarZ, FovYRadians);
        return true;
}
