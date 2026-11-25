/*
        RendererCluster.c - the view-space cluster grid: the grid dimensions for
        the current output size and the device-local light list the binning
        compute pass fills every frame. The cluster bounding boxes are derived
        analytically inside ClusterBinning.comp from the projection and the
        tile bounds, so no box storage, no CPU rebuild and no device stall on
        camera or size changes.
*/

#include "RendererInternal.h"

// Grid lifetime

Bool RendererCluster_Create(RendererOutput* Output)
{
        RendererClusterGrid* Cluster = &Output->Cluster;

        Cluster->GridX = (Output->Width + RENDERER_CLUSTER_TILE - 1) / RENDERER_CLUSTER_TILE;
        Cluster->GridY = (Output->Height + RENDERER_CLUSTER_TILE - 1) / RENDERER_CLUSTER_TILE;
        Cluster->GridZ = RENDERER_CLUSTER_SLICES;
        Cluster->ClusterCount = Cluster->GridX * Cluster->GridY * Cluster->GridZ;
        Cluster->LightsSize = (VkDeviceSize)Cluster->ClusterCount * (1 + RENDERER_MAX_CLUSTER_LIGHTS) * sizeof(U32);

        if (!RendererMemory_CreateBuffer(&Cluster->Lights, Cluster->LightsSize,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) // never transferred: the binning pass overwrites every count
        {
                RendererCluster_Destroy(Output);
                return false;
        }
        return true;
}

void RendererCluster_Destroy(RendererOutput* Output)
{
        RendererClusterGrid* Cluster = &Output->Cluster;

        RendererMemory_DestroyBuffer(&Cluster->Lights);
        Cluster->ClusterCount = 0;
        Cluster->GridX = 0;
        Cluster->GridY = 0;
        Cluster->GridZ = 0;
}
