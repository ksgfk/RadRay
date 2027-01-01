#include <radray/runtime/low_latency_session.h>

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <radray/enum_flags.h>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/logger.h>
#include <radray/nullable.h>
#include <radray/runtime/surface_presenter.h>
#include <radray/types.h>

namespace radray {

gpu::LatencySleepMode LowLatencyConfig::GetSleepMode() const noexcept {
    if (Mode == LowLatencyMode::ReflexOff) return {false, false, MinimumIntervalUs};
    if (Mode != LowLatencyMode::Reflex && Mode != LowLatencyMode::ReflexBoost) return {};
    return {true, Mode == LowLatencyMode::ReflexBoost, MinimumIntervalUs};
}

class LowLatencySession::State {
public:
    State(SurfacePresenter& presenter, gpu::Device& device) noexcept;
    bool Lost() noexcept;
    bool Detach(std::unique_lock<std::mutex>& lock, LowLatencySessionState next) noexcept;

    template <class Fn>
    void WithTelemetry(Fn&& fn) noexcept {
        {
            std::lock_guard lock(Mutex);
            if (Lost() || Status != LowLatencySessionState::Active) return;
            ++TelemetryCalls;
        }
        fn(*Extension);
        std::lock_guard lock(Mutex);
        if (!--TelemetryCalls) Changed.notify_all();
    }

    SurfacePresenter& Presenter;
    gpu::Device& Device;
    const Nullable<gpu::LowLatencyExtension*> Extension;
    std::mutex Mutex;
    std::condition_variable Changed;
    size_t TelemetryCalls{};
    uint64_t FrameId{}, CompletedSleepId{}, PendingSleepId{}, FailedSleepId{};
    LowLatencySessionState Status{LowLatencySessionState::Disabled};
    LowLatencyConfig Requested{};
    bool Bound{}, Waiting{}, Hidden{}, Closed{};
};

LowLatencySession::State::State(SurfacePresenter& presenter, gpu::Device& device) noexcept
    : Presenter(presenter), Device(device), Extension(device.GetExtension<gpu::LowLatencyExtension>()) {}

bool LowLatencySession::State::Lost() noexcept {
    if (!Closed && Device.IsDeviceLost()) Status = LowLatencySessionState::DeviceLost;
    return Status == LowLatencySessionState::DeviceLost;
}

bool LowLatencySession::State::Detach(std::unique_lock<std::mutex>& lock, LowLatencySessionState next) noexcept {
    if (!Lost()) Status = next;
    Changed.wait(lock, [&] { return !Waiting && !TelemetryCalls; });
    if (Bound) {
        if (!Extension->Unbind()) {
            if (!Lost()) Status = LowLatencySessionState::PendingSwapChain;
            return false;
        }
        Bound = false;
        // Unbind drains the signal even if the last bounded wait timed out.
        if (PendingSleepId) CompletedSleepId = std::exchange(PendingSleepId, 0);
    }
    Lost();
    return true;
}

LowLatencySession::LowLatencySession() noexcept = default;
LowLatencySession::~LowLatencySession() noexcept = default;

bool LowLatencySession::Initialize(SurfacePresenter& presenter, gpu::Device& device) noexcept {
    if (!device.IsValid() || device.IsDeviceLost()) return false;
    _state = make_unique<State>(presenter, device);
    return true;
}

void LowLatencySession::Shutdown() noexcept {
    auto& s = *_state;
    std::unique_lock lock(s.Mutex);
    if (!s.Detach(lock, LowLatencySessionState::Disabled)) RADRAY_ABORT("Failed to retire the low latency target");
    s.Closed = true;
    s.Requested = {};
}

bool LowLatencySession::IsSupported() const noexcept { return static_cast<bool>(_state->Extension); }
bool LowLatencySession::IsActive() const noexcept { return GetState() == LowLatencySessionState::Active; }

LowLatencySessionState LowLatencySession::GetState() const noexcept {
    std::lock_guard lock(_state->Mutex);
    _state->Lost();
    return _state->Status;
}

LowLatencyConfig LowLatencySession::GetRequestedConfig() const noexcept {
    std::lock_guard lock(_state->Mutex);
    return _state->Requested;
}

LowLatencyMode LowLatencySession::GetEffectiveMode() const noexcept {
    std::lock_guard lock(_state->Mutex);
    return !_state->Lost() && _state->Status == LowLatencySessionState::Active ? _state->Requested.Mode : LowLatencyMode::Disabled;
}

bool LowLatencySession::Configure(const LowLatencyConfig& config) noexcept {
    if (!EnumContains(config.Mode)) return false;
    auto& s = *_state;
    std::unique_lock lock(s.Mutex);
    if (s.Closed || s.Lost() || !s.Presenter.CanConfigureLatency()) return false;
    if (s.Requested.Mode == config.Mode && s.Requested.GetSleepMode() == config.GetSleepMode()) {
        s.Requested = config;
        return true;
    }
    if (config.Mode == LowLatencyMode::Disabled) {
        if (!s.Detach(lock, LowLatencySessionState::Disabled)) return false;
    } else if (s.Hidden) {
        s.Status = LowLatencySessionState::Suspended;
    } else if (s.Status == LowLatencySessionState::Active) {
        if (!s.Extension->SetSleepMode(config.GetSleepMode())) {
            if (!s.Detach(lock, LowLatencySessionState::Fallback) || s.Lost()) return false;
            s.Presenter.RejectLatencyMode(config.GetSleepMode());
        }
    } else {
        s.Status = LowLatencySessionState::PendingSwapChain;
    }
    s.Requested = config;
    return !s.Lost();
}

bool LowLatencySession::Activate(gpu::SwapChain* chain) noexcept {
    auto& s = *_state;
    std::unique_lock lock(s.Mutex);
    if (s.Lost() || !s.Extension || s.Requested.Mode == LowLatencyMode::Disabled) return false;
    if (s.Status == LowLatencySessionState::Active) return true;
    s.Hidden = false;
    if (s.Bound && !s.Detach(lock, LowLatencySessionState::PendingSwapChain)) return false;
    if (!s.Extension->Bind(chain)) return false;
    s.Bound = true;
    if (!s.Extension->SetSleepMode(s.Requested.GetSleepMode())) return false;
    s.Status = LowLatencySessionState::Active;
    return true;
}

bool LowLatencySession::Deactivate(LowLatencySessionState next) noexcept {
    auto& s = *_state;
    std::unique_lock lock(s.Mutex);
    s.Hidden = next == LowLatencySessionState::Suspended;
    if (s.Requested.Mode == LowLatencyMode::Disabled) next = LowLatencySessionState::Disabled;
    if (!s.Bound && s.Status == next) return true;
    return s.Detach(lock, next);
}

void LowLatencySession::DeviceLost() noexcept {
    std::lock_guard lock(_state->Mutex);
    _state->Status = LowLatencySessionState::DeviceLost;
}

uint64_t LowLatencySession::BeginFrame() noexcept {
    std::lock_guard lock(_state->Mutex);
    if (_state->Closed) return 0;
    if (_state->FrameId == std::numeric_limits<uint64_t>::max()) RADRAY_ABORT("Low latency frame IDs exhausted");
    return ++_state->FrameId;
}

uint64_t LowLatencySession::GetCurrentFrameId() const noexcept {
    std::lock_guard lock(_state->Mutex);
    return _state->FrameId;
}

LowLatencyWaitStatus LowLatencySession::Wait(uint64_t frameId, uint64_t timeoutMs) noexcept {
    using Result = LowLatencyWaitStatus;
    using Status = LowLatencySessionState;
    auto& s = *_state;
    Status status;
    {
        std::lock_guard lock(s.Mutex);
        if (s.Lost()) return Result::DeviceLost;
        if (!frameId || frameId != s.FrameId || s.Waiting) return Result::Unsupported;
        status = s.Status;
        if (status == Status::Active) {
            if (s.CompletedSleepId == frameId) return Result::Ready;
            if (s.FailedSleepId == frameId) return Result::Unsupported;
        } else if (status != Status::Fallback || !s.Requested.GetSleepMode().Enabled) {
            return Result::Skipped;
        }
        s.Waiting = true;
    }
    Result result;
    uint64_t pending{};
    if (status == Status::Fallback) {
        result = s.Presenter.WaitForAdmission(timeoutMs);
    } else {
        constexpr uint64_t scale = 1000000;
        constexpr auto limit = std::numeric_limits<uint64_t>::max();
        const auto sleep = s.Extension->Sleep(frameId, timeoutMs > limit / scale ? limit : timeoutMs * scale);
        pending = sleep.PendingFrameId;
        using Code = gpu::SwapChainResultCode;
        result = sleep.Status == Code::Ok           ? Result::Ready
                 : sleep.Status == Code::NotReady   ? Result::TimedOut
                 : sleep.Status == Code::DeviceLost ? Result::DeviceLost
                                                    : Result::Unsupported;
    }
    std::lock_guard lock(s.Mutex);
    s.Waiting = false;
    s.Changed.notify_all();
    if (result == Result::DeviceLost) s.Status = Status::DeviceLost;
    if (s.Lost()) return Result::DeviceLost;
    if (status == Status::Active) {
        s.PendingSleepId = pending;
        if (result == Result::Ready) s.CompletedSleepId = frameId;
        if (result == Result::Unsupported) s.FailedSleepId = frameId;
    }
    return status == s.Status ? result : Result::Skipped;
}

void LowLatencySession::SetMarker(uint64_t frameId, gpu::LatencyMarker marker) const noexcept {
    if (!frameId || !EnumContains(marker)) return;
    _state->WithTelemetry([&](auto& ext) { ext.SetMarker(frameId, marker); });
}

size_t LowLatencySession::QueryTimings(std::span<gpu::LatencyTimingSample> out) const noexcept {
    size_t count{};
    if (!out.empty()) _state->WithTelemetry([&](auto& ext) { count = ext.GetTimings(out); });
    return std::min(count, out.size());
}

std::optional<gpu::LatencyTimingSample> LowLatencySession::QueryTiming(uint64_t frameId) const noexcept {
    if (!frameId) return std::nullopt;
    array<gpu::LatencyTimingSample, 64> samples;
    for (const auto& sample : std::span{samples}.first(QueryTimings(samples))) {
        if (sample.FrameId == frameId) return sample;
    }
    return std::nullopt;
}

}  // namespace radray
