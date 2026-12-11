#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <radray/gpu/swap_chain.h>

namespace radray::gpu {

enum class LatencyMarker : uint8_t {
    SimulationStart,
    SimulationEnd,
    RenderSubmitStart,
    RenderSubmitEnd,
    PresentStart,
    PresentEnd,
    InputSample,
    TriggerFlash
};

struct LatencySleepMode {
    bool Enabled{}, Boost{};
    uint32_t MinimumIntervalUs{};
    friend bool operator==(const LatencySleepMode&, const LatencySleepMode&) noexcept = default;
};

struct LatencyTimingSample {
    uint64_t FrameId{}, InputSampleTimeUs{}, SimulationStartTimeUs{}, SimulationEndTimeUs{};
    uint64_t RenderSubmitStartTimeUs{}, RenderSubmitEndTimeUs{}, PresentStartTimeUs{}, PresentEndTimeUs{};
    uint64_t DriverStartTimeUs{}, DriverEndTimeUs{}, OsRenderQueueStartTimeUs{}, OsRenderQueueEndTimeUs{};
    uint64_t GpuRenderStartTimeUs{}, GpuRenderEndTimeUs{};
};

/// The swap chain must be live and belong to this device. Use nonzero frame IDs and valid
/// markers. The caller provides writable timing storage for the duration of GetTimings.
/// An empty output span returns zero without querying the driver.
class LowLatencyExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.low_latency"; }
    ~LowLatencyExtension() noexcept override;
    virtual bool SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept = 0;
    // NVAPI Sleep is synchronous. Vulkan bounds the host semaphore wait by timeoutNs.
    virtual SwapChainResultCode Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs = std::nullopt) noexcept = 0;
    virtual void SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept = 0;
    virtual size_t GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept = 0;
};

}  // namespace radray::gpu
