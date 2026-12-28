#pragma once

#if defined(_WIN32)
#define RADRAY_PLATFORM_WINDOWS 1
#elif defined(__linux__)
#define RADRAY_PLATFORM_LINUX 1
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#define RADRAY_PLATFORM_APPLE 1
#if TARGET_OS_OSX
#define RADRAY_PLATFORM_MACOS 1
#elif TARGET_OS_IOS
#define RADRAY_PLATFORM_IOS 1
#endif
#elif defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#define RADRAY_PLATFORM_BSD 1
#endif

#if defined(RADRAY_PLATFORM_LINUX) || defined(RADRAY_PLATFORM_APPLE) || defined(RADRAY_PLATFORM_BSD)
#define RADRAY_PLATFORM_POSIX 1
#endif

#if defined(__clang__)
#define RADRAY_COMPILER_CLANG 1
#if defined(_MSC_VER)
#define RADRAY_COMPILER_CLANG_CL 1
#endif
#elif defined(_MSC_VER)
#define RADRAY_COMPILER_MSVC 1
#elif defined(__GNUC__)
#define RADRAY_COMPILER_GCC 1
#endif

#if defined(RADRAY_PLATFORM_WINDOWS) && (defined(RADRAY_COMPILER_MSVC) || defined(RADRAY_COMPILER_CLANG_CL))
#define RADRAY_COMPILER_MSVC_SEH 1
#endif
