#pragma once

#include <volk.h>

namespace radray::gpu::vulkan {

VkResult CreateMacOSMetalSurface(VkInstance instance, const void* layer,
                                 const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface) noexcept;

}  // namespace radray::gpu::vulkan
