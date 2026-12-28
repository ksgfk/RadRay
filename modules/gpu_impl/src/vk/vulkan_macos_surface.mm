#include "vulkan_macos_surface.h"

#include <radray/gpu_impl/backend/vulkan_helper.h>

#import <QuartzCore/CAMetalLayer.h>
#include <vulkan/vulkan_metal.h>

namespace radray::gpu::vulkan {

VkResult CreateMacOSMetalSurface(VkInstance instance, const void* layer,
                                 Nullable<const VkAllocationCallbacks*> allocator, VkSurfaceKHR* surface) noexcept {
    auto create = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkMetalSurfaceCreateInfoEXT info{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, nullptr, 0, (__bridge CAMetalLayer*)layer};
    return create(instance, &info, allocator.Get(), surface);
}

}  // namespace radray::gpu::vulkan
