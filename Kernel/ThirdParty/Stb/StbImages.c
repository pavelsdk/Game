/*
        StbImages.c - the stb_image implementation unit of the Kernel project.
        stb_image.h is header only; this translation unit compiles it once
        (STB_IMAGE_IMPLEMENTATION) for the map module's texture loading. The
        stb default allocator (malloc / free) is kept on purpose: decoded
        textures are short lived staging buffers, not tracked engine objects.
*/

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
