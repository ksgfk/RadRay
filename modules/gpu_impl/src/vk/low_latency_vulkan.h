#pragma once

#include <radray/gpu/low_latency.h>
#include <radray/types.h>
#include <mutex>

namespace radray::gpu::vulkan {
class DeviceVulkan;
class TimelineSemaphoreVulkan;

class LowLatencyVulkan final : public LowLatencyExtension {
public:
    explicit LowLatencyVulkan(DeviceVulkan* device) noexcept;
    ~LowLatencyVulkan() noexcept override;
    bool SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept override;
    bool SetSleepMode(NativeLatencySwapChain chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(NativeLatencySwapChain chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(NativeLatencySwapChain chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(NativeLatencySwapChain chain, std::span<LatencyTimingSample> out) noexcept override;

private:
    DeviceVulkan* _device;
    SwapChainResultCode WaitPending(uint64_t timeoutNs) noexcept;
    std::mutex _mutex;
    unique_ptr<TimelineSemaphoreVulkan> _semaphore;
    uint64_t _value{}, _active{};
    bool _pending{};
};
}  // namespace radray::gpu::vulkan
