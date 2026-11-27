/*
        StbImages.c - the stb_image implementation unit of the Kernel project.
        stb_image.h and stb_image_resize2.h are header only; this translation
        unit compiles them once (STB_IMAGE_IMPLEMENTATION and
        STB_IMAGE_RESIZE2_IMPLEMENTATION) for the map module's texture loading
        (decode plus the oversized texture downscale). The stb default allocator
        (malloc / free) is kept on purpose: decoded and resized textures are
        short lived staging buffers, not tracked engine objects.
*/

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define STB_IMAGE_RESIZE2_IMPLEMENTATION
#include "stb_image_resize2.h"
