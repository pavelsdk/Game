#pragma once

#if defined(KERNEL_STATIC)
#define KERNEL_API
#elif defined(KERNEL_EXPORTS)
#define KERNEL_API __declspec(dllexport)
#else
#define KERNEL_API __declspec(dllimport)
#endif

KERNEL_API const char* Kernel_GetVersion();