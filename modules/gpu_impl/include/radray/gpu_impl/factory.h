#pragma once

#include <cstdint>
#include <optional>
#include <radray/nullable.h>
#include <radray/gpu/swap_chain.h>
#include <radray/types.h>
#include <radray/gpu/bootstrap.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

Nullable<shared_ptr<Device>> CreateDevice(const DeviceDescriptor& desc, const GpuValidationOptions& validation = {});
Nullable<InstanceVulkan*> InitVulkanEnv(const VulkanInstanceDescriptor& desc);
Nullable<InstanceVulkan*> BorrowVulkanEnv(const VulkanBorrowedInstanceDescriptor& desc);
void ShutdownVulkanEnv() noexcept;
bool IsVulkanSurfaceSupported(const InstanceVulkan& instance, uint32_t physicalDeviceIndex,
                              uint32_t queueFamilyIndex, const NativeSurfaceHandle& surface) noexcept;
std::optional<uint32_t> FindVulkanPresentQueueFamily(const InstanceVulkan& instance, uint32_t physicalDeviceIndex,
                                                     const NativeSurfaceHandle& surface, QueueType queueType = QueueType::Direct) noexcept;
Nullable<shared_ptr<DXGIDiagnosticContext>> CreateDXGIDiagnosticContext();
Nullable<unique_ptr<DXGIFactory>> CreateDXGIFactory(const DXGIFactoryDescriptor& desc);

}  // namespace radray::gpu
