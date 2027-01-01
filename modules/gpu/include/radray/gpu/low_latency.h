#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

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
    // Independent of Enabled. Zero leaves the frame rate limit to the host or driver settings.
    uint32_t MinimumIntervalUs{};
    friend bool operator==(const LatencySleepMode&, const LatencySleepMode&) noexcept = default;
};

struct LatencyTimingSample {
    uint64_t FrameId{}, InputSampleTimeUs{}, SimulationStartTimeUs{}, SimulationEndTimeUs{};
    uint64_t RenderSubmitStartTimeUs{}, RenderSubmitEndTimeUs{}, PresentStartTimeUs{}, PresentEndTimeUs{};
    uint64_t DriverStartTimeUs{}, DriverEndTimeUs{}, OsRenderQueueStartTimeUs{}, OsRenderQueueEndTimeUs{};
    uint64_t GpuRenderStartTimeUs{}, GpuRenderEndTimeUs{};
};

/// The host certifies that Handle is a live VkSwapchainKHR created on Owner
/// with latencyModeEnable. D3D12 uses device-wide NVAPI and ignores Handle.
struct NativeLatencySwapChain {
    Device* Owner;
    uint64_t Handle{};
};

struct LatencySleepResult {
    SwapChainResultCode Status{SwapChainResultCode::Error};
    // A timeout may have exhausted the budget on an older signal, before
    // submitting the requested frame. Zero means there is no pending signal.
    uint64_t PendingFrameId{};
};

/// Low latency (including telemetry only) is for single-window rendering. The
/// host must use just one presentation surface on this device, including any
/// native swap chains. Resizing or replacing the chain on that surface is fine.
/// The host assigns one controller per device, either a runtime session or a
/// direct user of this extension. Keep the target live until Unbind succeeds.
/// Call Sleep before input in every configured mode, including Enabled == false.
class LowLatencyExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.low_latency"; }
    ~LowLatencyExtension() noexcept override;
    virtual bool Bind(SwapChain* chain) noexcept = 0;
    virtual bool Bind(NativeLatencySwapChain chain) noexcept = 0;
    virtual bool IsBound() const noexcept = 0;
    virtual bool SetSleepMode(const LatencySleepMode& mode) noexcept = 0;
    // Retry with the same nonzero frame ID after NotReady. NVAPI is synchronous.
    virtual LatencySleepResult Sleep(uint64_t frameId, std::optional<uint64_t> timeoutNs = std::nullopt) noexcept = 0;
    // SimulationStart opens a strictly increasing frame on this target. Other markers
    // apply only to that frame; each present pair is recorded at most once.
    virtual void SetMarker(uint64_t frameId, LatencyMarker marker) noexcept = 0;
    virtual size_t GetTimings(std::span<LatencyTimingSample> out) noexcept = 0;
    virtual bool Unbind() noexcept = 0;
};

// Both native backends serialize binding changes and calls on the active target.
class LowLatencyDriver : public LowLatencyExtension {
public:
    bool Targets(uint64_t handle) const noexcept;
    bool Bind(SwapChain* chain) noexcept final;
    bool Bind(NativeLatencySwapChain chain) noexcept final;
    bool IsBound() const noexcept final;
    bool SetSleepMode(const LatencySleepMode& mode) noexcept final;
    LatencySleepResult Sleep(uint64_t frameId, std::optional<uint64_t> timeoutNs = std::nullopt) noexcept final;
    void SetMarker(uint64_t frameId, LatencyMarker marker) noexcept final;
    size_t GetTimings(std::span<LatencyTimingSample> out) noexcept final;
    bool Unbind() noexcept final;

protected:
    explicit LowLatencyDriver(Device& device) noexcept;
    virtual std::optional<uint64_t> Resolve(SwapChain* chain) const noexcept = 0;
    virtual bool ApplyMode(uint64_t handle, const LatencySleepMode& mode) noexcept = 0;
    virtual LatencySleepResult SleepNative(uint64_t handle, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept = 0;
    virtual void MarkNative(uint64_t handle, uint64_t frameId, LatencyMarker marker) noexcept = 0;
    virtual size_t ReadTimings(uint64_t handle, std::span<LatencyTimingSample> out) noexcept = 0;
    virtual bool Drain() noexcept;

private:
    struct MarkerState {
        uint64_t FrameId{};
        bool PresentStarted{}, PresentEnded{};
    };
    Device& _owner;
    mutable std::mutex _mutex;
    std::optional<uint64_t> _target;
    std::optional<LatencySleepMode> _mode;
    MarkerState _markers;
};

}  // namespace radray::gpu
