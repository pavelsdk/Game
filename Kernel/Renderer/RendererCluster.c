/*
        RendererCluster.c - the view-space cluster grid: the grid dimensions for
        the current output size and the device-local light list the binning
        compute pass fills every frame. The cluster bounding boxes are derived
        analytically inside ClusterBinning.comp from the projection and the
        tile bounds, so no box storage, no CPU rebuild and no device stall on
        camera or size changes. The same pass bakes the PhosphorShadows
        cluster visibility masks into the grid's second buffer: one U32 word
        per cluster, bit P = the P-th local light page's term is shadowed at
        the cluster's box center (the cheap tier the lighting pass reads
        below full quality, one fetch instead of the per-pixel PCF).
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
        if (!RendererMemory_CreateBuffer(&Cluster->Visibility, (VkDeviceSize)Cluster->ClusterCount * sizeof(U32),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) // never transferred: the binning pass overwrites every word
        {
                RendererCluster_Destroy(Output);
                return false;
        }
        return true;
}

void RendererCluster_Destroy(RendererOutput* Output)
{
        RendererClusterGrid* Cluster = &Output->Cluster;

        RendererMemory_DestroyBuffer(&Cluster->Visibility);
        RendererMemory_DestroyBuffer(&Cluster->Lights);
        Cluster->ClusterCount = 0;
        Cluster->GridX = 0;
        Cluster->GridY = 0;
        Cluster->GridZ = 0;
}
