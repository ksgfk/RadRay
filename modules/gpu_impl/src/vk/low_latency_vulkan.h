#pragma once

#include <radray/gpu/low_latency.h>

namespace radray::gpu::vulkan {
class DeviceVulkan;

class LowLatencyVulkan final : public LowLatencyExtension {
public:
    explicit LowLatencyVulkan(DeviceVulkan* device) noexcept;
    bool SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept override;

private:
    DeviceVulkan* _device;
};
}  // namespace radray::gpu::vulkan
