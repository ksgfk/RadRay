#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/types.h>

namespace radray::gpu::vulkan {
class DeviceVulkan;
class TimelineSemaphoreVulkan;

class LowLatencyVulkan final : public LowLatencyDriver {
public:
    explicit LowLatencyVulkan(DeviceVulkan* device) noexcept;
    ~LowLatencyVulkan() noexcept override;

private:
    std::optional<uint64_t> Resolve(SwapChain* chain) const noexcept override;
    bool ApplyMode(uint64_t handle, const LatencySleepMode& mode) noexcept override;
    LatencySleepResult SleepNative(uint64_t handle, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept override;
    void MarkNative(uint64_t handle, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t ReadTimings(uint64_t handle, std::span<LatencyTimingSample> out) noexcept override;
    bool Drain() noexcept override;
    DeviceVulkan* _device;
    SwapChainResultCode WaitPending(uint64_t timeoutNs) noexcept;
    unique_ptr<TimelineSemaphoreVulkan> _semaphore;
    uint64_t _value{}, _pendingFrame{};
};
}  // namespace radray::gpu::vulkan
