#include <radray/gpu_impl/backend/vulkan_helper.h>

#include "vulkan_wsi.h"

#include <algorithm>
#include <string_view>

#include <radray/platform.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/platform/win32_headers.h>
#include <vulkan/vulkan_win32.h>
#endif
#ifdef RADRAY_ENABLE_XCB
#include <xcb/xcb.h>
#include <vulkan/vulkan_xcb.h>
#endif
#ifdef RADRAY_ENABLE_XLIB
#include <X11/Xlib.h>
#include <vulkan/vulkan_xlib.h>
#undef None
#undef Status
#undef Success
#undef Bool
#endif
#ifdef RADRAY_ENABLE_WAYLAND
#include <wayland-client.h>
#include <vulkan/vulkan_wayland.h>
#endif
#ifdef RADRAY_PLATFORM_MACOS
#include <vulkan/vulkan_metal.h>
#include "vulkan_macos_surface.h"
#endif

namespace radray::gpu::vulkan {
namespace {

Nullable<const char*> GetPlatformExtension(NativeSurfaceType type) noexcept {
    switch (type) {
#ifdef RADRAY_PLATFORM_WINDOWS
        case NativeSurfaceType::Win32: return VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#endif
#ifdef RADRAY_PLATFORM_MACOS
        case NativeSurfaceType::Metal: return VK_EXT_METAL_SURFACE_EXTENSION_NAME;
#endif
#ifdef RADRAY_ENABLE_XCB
        case NativeSurfaceType::Xcb: return VK_KHR_XCB_SURFACE_EXTENSION_NAME;
#endif
#ifdef RADRAY_ENABLE_XLIB
        case NativeSurfaceType::Xlib: return VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
#endif
#ifdef RADRAY_ENABLE_WAYLAND
        case NativeSurfaceType::Wayland: return VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
#endif
        default: return nullptr;
    }
}

template <class Create, class Info>
VkResult CreateSurface(VkInstance instance, const char* name, const Info& info,
                       Nullable<const VkAllocationCallbacks*> allocator, VkSurfaceKHR* surface) noexcept {
    auto create = reinterpret_cast<Create>(vkGetInstanceProcAddr(instance, name));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return create(instance, &info, allocator.Get(), surface);
}

}  // namespace

vector<const char*> GetSupportedVulkanSurfaceExtensions(std::span<const VkExtensionProperties> available) {
    const auto supported = [available](std::string_view name) {
        return std::ranges::any_of(available, [name](const auto& extension) { return extension.extensionName == name; });
    };
    vector<const char*> result;
    if (!supported(VK_KHR_SURFACE_EXTENSION_NAME)) return result;
    for (auto type : {NativeSurfaceType::Win32, NativeSurfaceType::Metal, NativeSurfaceType::Xcb, NativeSurfaceType::Xlib, NativeSurfaceType::Wayland}) {
        if (const auto extension = GetPlatformExtension(type); extension && supported(extension.Get()))
            result.push_back(extension.Get());
    }
    if (!result.empty()) {
        result.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        if (supported(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
            result.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
            if (supported(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) result.push_back(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
            if (supported(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) result.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        }
        if (supported(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) result.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }
    return result;
}

VkResult CreateVulkanSurface([[maybe_unused]] VkInstance instance, std::span<const string> extensions,
                             const NativeSurfaceHandle& native, [[maybe_unused]] Nullable<const VkAllocationCallbacks*> allocator,
                             [[maybe_unused]] VkSurfaceKHR* surface) noexcept {
    const auto extension = GetPlatformExtension(native.Type);
    if (!extension || std::ranges::find(extensions, extension.Get()) == extensions.end())
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    switch (native.Type) {
#ifdef RADRAY_PLATFORM_WINDOWS
        case NativeSurfaceType::Win32: {
            const auto hwnd = static_cast<HWND>(const_cast<void*>(native.Handle));
            const auto module = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
            if (!module) return VK_ERROR_INITIALIZATION_FAILED;
            const VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, nullptr, 0, module, hwnd};
            return CreateSurface<PFN_vkCreateWin32SurfaceKHR>(instance, "vkCreateWin32SurfaceKHR", info, allocator, surface);
        }
#endif
#ifdef RADRAY_PLATFORM_MACOS
        case NativeSurfaceType::Metal: return CreateMacOSMetalSurface(instance, native.Handle, allocator, surface);
#endif
#ifdef RADRAY_ENABLE_XCB
        case NativeSurfaceType::Xcb: {
            const VkXcbSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, nullptr, 0,
                                                 static_cast<xcb_connection_t*>(const_cast<void*>(native.Display.Get())),
                                                 static_cast<xcb_window_t>(reinterpret_cast<uintptr_t>(native.Handle))};
            return CreateSurface<PFN_vkCreateXcbSurfaceKHR>(instance, "vkCreateXcbSurfaceKHR", info, allocator, surface);
        }
#endif
#ifdef RADRAY_ENABLE_XLIB
        case NativeSurfaceType::Xlib: {
            const VkXlibSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, nullptr, 0,
                                                  static_cast<::Display*>(const_cast<void*>(native.Display.Get())), static_cast<::Window>(reinterpret_cast<uintptr_t>(native.Handle))};
            return CreateSurface<PFN_vkCreateXlibSurfaceKHR>(instance, "vkCreateXlibSurfaceKHR", info, allocator, surface);
        }
#endif
#ifdef RADRAY_ENABLE_WAYLAND
        case NativeSurfaceType::Wayland: {
            const VkWaylandSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, nullptr, 0,
                                                     static_cast<wl_display*>(const_cast<void*>(native.Display.Get())), static_cast<wl_surface*>(const_cast<void*>(native.Handle))};
            return CreateSurface<PFN_vkCreateWaylandSurfaceKHR>(instance, "vkCreateWaylandSurfaceKHR", info, allocator, surface);
        }
#endif
        default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
}

}  // namespace radray::gpu::vulkan
