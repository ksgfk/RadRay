#include <radray/gpu/low_latency.h>

#include <cstddef>
#include <mutex>
#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray::gpu {
LowLatencyExtension::~LowLatencyExtension() noexcept = default;

LowLatencyDriver::LowLatencyDriver(Device& device) noexcept : _owner(device) {}

bool LowLatencyDriver::Targets(uint64_t handle) const noexcept {
    std::lock_guard lock(_mutex);
    return _target == handle;
}

bool LowLatencyDriver::Bind(SwapChain* chain) noexcept {
    std::lock_guard lock(_mutex);
    if (_target || _owner.IsDeviceLost() || !chain || !chain->IsValid()) return false;
    _target = Resolve(chain);
    return _target.has_value();
}

bool LowLatencyDriver::Bind(NativeLatencySwapChain chain) noexcept {
    std::lock_guard lock(_mutex);
    if (_target || _owner.IsDeviceLost() || chain.Owner != &_owner ||
        (!chain.Handle && _owner.GetBackend() != GpuBackend::D3D12)) return false;
    _target = chain.Handle;
    return true;
}

bool LowLatencyDriver::IsBound() const noexcept {
    std::lock_guard lock(_mutex);
    return _target.has_value();
}

bool LowLatencyDriver::SetSleepMode(const LatencySleepMode& mode) noexcept {
    std::lock_guard lock(_mutex);
    if (!_target || _owner.IsDeviceLost()) return false;
    if (_mode == mode) return true;
    if (!ApplyMode(*_target, mode)) return false;
    _mode = mode;
    return true;
}

LatencySleepResult LowLatencyDriver::Sleep(uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept {
    std::lock_guard lock(_mutex);
    if (_owner.IsDeviceLost()) return {SwapChainResultCode::DeviceLost};
    if (!_target || !frameId || !_mode) return {SwapChainResultCode::InvalidArgument};
    return SleepNative(*_target, frameId, timeoutNs);
}

void LowLatencyDriver::SetMarker(uint64_t frameId, LatencyMarker marker) noexcept {
    std::lock_guard lock(_mutex);
    if (!_target || !_mode || !frameId || marker > LatencyMarker::TriggerFlash || _owner.IsDeviceLost()) return;
    // Keep the gate and native call under the same lock, including input-thread markers.
    if (marker == LatencyMarker::SimulationStart) {
        if (frameId <= _markers.FrameId) return;
        _markers = {.FrameId = frameId};
    } else if (frameId != _markers.FrameId) {
        return;
    } else if (marker == LatencyMarker::PresentStart) {
        if (_markers.PresentStarted) return;
        _markers.PresentStarted = true;
    } else if (marker == LatencyMarker::PresentEnd) {
        if (!_markers.PresentStarted || _markers.PresentEnded) return;
        _markers.PresentEnded = true;
    }
    MarkNative(*_target, frameId, marker);
}

size_t LowLatencyDriver::GetTimings(std::span<LatencyTimingSample> out) noexcept {
    std::lock_guard lock(_mutex);
    if (!_target || !_mode || out.empty() || _owner.IsDeviceLost()) return 0;
    return ReadTimings(*_target, out);
}

bool LowLatencyDriver::Drain() noexcept { return true; }

bool LowLatencyDriver::Unbind() noexcept {
    std::lock_guard lock(_mutex);
    if (!_target) return false;
    if (!_owner.IsDeviceLost()) {
        if (!Drain() && !_owner.IsDeviceLost()) return false;
        const bool disable = _mode && (*_mode != LatencySleepMode{} || _owner.GetBackend() == GpuBackend::Vulkan);
        if (disable && !_owner.IsDeviceLost() && !ApplyMode(*_target, {}) && !_owner.IsDeviceLost()) return false;
    }
    _target.reset();
    _mode.reset();
    _markers = {};
    return true;
}
}  // namespace radray::gpu
