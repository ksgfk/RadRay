#pragma once

#include <radray/platform.h>

#if !defined(RADRAY_PLATFORM_WINDOWS)
#error "radray/win32_headers.h requires Windows."
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>  // IWYU pragma: export

// Load the RPC declarations before cleaning up small, which later COM headers would introduce.
#include <rpc.h>     // IWYU pragma: keep
#include <rpcndr.h>  // IWYU pragma: keep

#ifdef small
#undef small
#endif
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

// The SDK defines FAR and NEAR in terms of far and near. Keep their empty
// expansion so later SDK headers can still use them, including the COM headers.
#ifdef NEAR
#undef NEAR
#define NEAR
#endif
#ifdef FAR
#undef FAR
#define FAR
#endif
#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif
#ifdef DELETE
#undef DELETE
#endif
