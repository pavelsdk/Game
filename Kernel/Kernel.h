#pragma once

#include "Utils/Types.h"

#if defined(KERNEL_STATIC)
#define KERNEL_API
#elif defined(KERNEL_EXPORTS)
#define KERNEL_API __declspec(dllexport)
#else
#define KERNEL_API __declspec(dllimport)
#endif

//====================================================================
//					General Kernel Informations
//====================================================================
KERNEL_API STR Kernel_GetVersion();
KERNEL_API STR Kernel_GetBuild();
KERNEL_API Bool Kernel_IsDeveloperPreview();