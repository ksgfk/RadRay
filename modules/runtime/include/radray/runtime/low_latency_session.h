#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray {

class SurfacePresenter;

enum class LowLatencyMode {
    Disabled,
    ReflexOff,  // 关闭低延迟模式和 Boost，保留每帧 Sleep 和遥测。
    Reflex,
    ReflexBoost
};

enum class LowLatencySessionState {
    Disabled,
    Suspended,
    PendingSwapChain,
    Active,
    Fallback,
    DeviceLost
};

enum class LowLatencyWaitStatus {
    Ready,
    Skipped,
    TimedOut,
    Unsupported,
    DeviceLost
};

struct LowLatencyConfig {
    LowLatencyMode Mode{LowLatencyMode::Disabled};
    // 三档 Reflex 均透传此间隔。宿主自行限帧时填 0。
    uint32_t MinimumIntervalUs{};
    gpu::LatencySleepMode GetSleepMode() const noexcept;
};

// 仅供单窗口渲染（含 ReflexOff）。宿主保证设备在整个生命周期内只向同一窗口呈现，
// 包括关闭低延迟之后。可在该窗口上重建交换链。多窗口渲染使用普通 SurfacePacer。
// 会话由 SurfacePresenter 持有。宿主保证该会话独占设备上的低延迟扩展，
// 不与其他会话或原生交换链控制方混用。帧循环、配置和窗口操作由宿主串行执行。
// 输入与分析线程可并发标记、查询；Shutdown 排空原生调用并永久停用会话。
// 调用方须在 Presenter 析构前停止所有线程对会话的访问。
class LowLatencySession final {
public:
    LowLatencySession(const LowLatencySession&) = delete;
    LowLatencySession& operator=(const LowLatencySession&) = delete;
    LowLatencySession(LowLatencySession&&) = delete;
    LowLatencySession& operator=(LowLatencySession&&) = delete;

    bool IsSupported() const noexcept;
    bool IsActive() const noexcept;
    LowLatencySessionState GetState() const noexcept;
    LowLatencyConfig GetRequestedConfig() const noexcept;
    LowLatencyMode GetEffectiveMode() const noexcept;
    // 在两个 SurfaceFrame 之间配置。返回请求是否被接受；AcquireFrame 后可查询生效模式。
    bool Configure(const LowLatencyConfig& config) noexcept;

    // 每次独立渲染（含拖拽重绘）先推进一次，与 FrameScheduler 帧槽无关。Shutdown 后返回 0。
    uint64_t BeginFrame() noexcept;
    uint64_t GetCurrentFrameId() const noexcept;
    // 输入采样前调用。Ready 仅表示本帧等待完成，限帧取决于生效配置。
    // Skipped 允许继续建链；超时后可用同一帧号继续等待。
    // Vulkan 排空旧信号与本帧等待共用超时预算。降级准入也支持超时；零为轮询。
    // NVAPI Sleep 为同步调用，无严格超时上限；零预算不会启动同步 Sleep。
    LowLatencyWaitStatus Wait(uint64_t frameId, uint64_t timeoutMs = 100) noexcept;
    // 先发 SimulationStart。SurfacePresenter 自动发送 PresentStart 和 PresentEnd。
    void SetMarker(uint64_t frameId, gpu::LatencyMarker marker) const noexcept;
    // 从旧到新写入最近的记录；预热期间可含帧号 0 的占位记录。
    size_t QueryTimings(std::span<gpu::LatencyTimingSample> out) const noexcept;
    std::optional<gpu::LatencyTimingSample> QueryTiming(uint64_t frameId) const noexcept;

private:
    friend class SurfacePresenter;
    class State;
    LowLatencySession() noexcept;
    ~LowLatencySession() noexcept;
    bool Initialize(SurfacePresenter& presenter, gpu::Device& device) noexcept;
    void Shutdown() noexcept;
    bool Activate(gpu::SwapChain* chain) noexcept;
    bool Deactivate(LowLatencySessionState next) noexcept;
    void DeviceLost() noexcept;
    unique_ptr<State> _state;
};

}  // namespace radray
