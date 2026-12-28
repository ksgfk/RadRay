#pragma once

#include <volk.h>
#include <radray/nullable.h>

namespace radray::gpu::vulkan {

VkResult CreateMacOSMetalSurface(VkInstance instance, const void* layer,
                                 Nullable<const VkAllocationCallbacks*> allocator, VkSurfaceKHR* surface) noexcept;

}  // namespace radray::gpu::vulkan
