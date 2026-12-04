#pragma once

#include <span>

#include <volk.h>

#include <radray/gpu/swap_chain.h>
#include <radray/nullable.h>
#include <radray/types.h>

namespace radray::gpu::vulkan {

vector<const char*> GetSupportedVulkanSurfaceExtensions(std::span<const VkExtensionProperties> available);

VkResult CreateVulkanSurface(VkInstance instance, std::span<const string> extensions, const NativeSurfaceHandle& native,
                             Nullable<const VkAllocationCallbacks*> allocator, VkSurfaceKHR* surface) noexcept;

}  // namespace radray::gpu::vulkan
