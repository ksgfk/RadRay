#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/types.h>
#include <vulkan/vulkan_core.h>

namespace radray::gpu::vulkan {
class DeviceVulkan;
class TimelineSemaphoreVulkan;

class LowLatencyVulkan final {
public:
    explicit LowLatencyVulkan(DeviceVulkan* device) noexcept;
    ~LowLatencyVulkan() noexcept;
    SwapChainResultCode Sleep(VkSwapchainKHR chain, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept;
    size_t ReadTimings(VkSwapchainKHR chain, std::span<LatencyTimingSample> out) noexcept;
    bool Drain() noexcept;
    void ResetFrameHistory() noexcept;

private:
    DeviceVulkan* _device;
    SwapChainResultCode WaitPending(uint64_t timeoutNs) noexcept;
    unique_ptr<TimelineSemaphoreVulkan> _semaphore;
    uint64_t _value{}, _pendingFrame{}, _completedFrame{};
    vector<VkLatencyTimingsFrameReportNV> _scratchReports;
};
}  // namespace radray::gpu::vulkan
