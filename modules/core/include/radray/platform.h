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
#endif

#if defined(RADRAY_PLATFORM_LINUX) || defined(RADRAY_PLATFORM_APPLE)
#define RADRAY_PLATFORM_POSIX 1
#endif

#if defined(RADRAY_PLATFORM_WINDOWS) && defined(_MSC_VER)
#define RADRAY_COMPILER_MSVC_SEH
#endif
