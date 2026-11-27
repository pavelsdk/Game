/*
        StbResize.c - the stb_image_resize implementation unit of the Kernel
        project. stb_image_resize2.h is header only; this translation unit
        compiles it once (STB_IMAGE_RESIZE2_IMPLEMENTATION) for the renderer
        module's texture streaming downscale. The stb default allocator
        (malloc / free) is kept on purpose: the resize output buffers are
        written straight into engine allocations (the resizer only uses
        scratch), and short lived staging memory is not tracked engine state.
*/

#define STB_IMAGE_RESIZE2_IMPLEMENTATION
#include "stb_image_resize2.h"
