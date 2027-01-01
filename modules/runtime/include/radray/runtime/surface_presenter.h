#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/nullable.h>
#include <radray/runtime/rdg.h>
#include <radray/types.h>

namespace radray {

class DeviceContext;
class FrameScheduler;
class SurfacePresenter;

enum class SurfaceAcquireStatus {
    Acquired,
    Skipped,
    Unsupported,
    DeviceLost
};

enum class SurfacePacingStatus {
    Ready,
    Skipped,
    Unsupported,
    DeviceLost,
    TimedOut
};

enum class SurfaceLatencyPacing {
    Auto,  // 跟随 Vsync。
    Enabled,
    Disabled
};

enum class SurfacePresentStatus {
    Presented,
    Skipped,
    DeviceLost
};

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

struct LowLatencyConfig {
    LowLatencyMode Mode{LowLatencyMode::Disabled};
    // 三档 Reflex 均透传此间隔；宿主自行限帧时填 0。
    uint32_t MinimumIntervalUs{};
    gpu::LatencySleepMode GetSleepMode() const noexcept;
    friend bool operator==(const LowLatencyConfig&, const LowLatencyConfig&) noexcept = default;
};

struct SurfacePacingConfig {
    uint32_t MaxFrameLatency{2};
    uint64_t WaitTimeoutMs{100};
    bool Vsync{true};
    SurfaceLatencyPacing LatencyPacing{SurfaceLatencyPacing::Auto};
    LowLatencyConfig LowLatency{};
    friend bool operator==(const SurfacePacingConfig&, const SurfacePacingConfig&) noexcept = default;
};

// 可在模拟、输入与分析线程间拷贝，副本可安全跨越 Presenter::Shutdown。
// 使用低延迟（含 ReflexOff）的原生设备终身只向同一窗口呈现，允许重建交换链。
// 宿主保证只有一个控制方，不混用显式 Vulkan 提交归属。多窗口须全部使用 Disabled。
class SurfacePacer final {
public:
    SurfacePacer() noexcept = default;
    ~SurfacePacer() noexcept;
    SurfacePacer(const SurfacePacer&) noexcept;
    SurfacePacer& operator=(const SurfacePacer&) noexcept;
    SurfacePacer(SurfacePacer&&) noexcept;
    SurfacePacer& operator=(SurfacePacer&&) noexcept;
    explicit operator bool() const noexcept;
    // 只分配帧号，不切换标记窗口。Shutdown 后返回 0。也可统一使用宿主递增帧号。
    uint64_t NextFrameId() const noexcept;
    bool IsLowLatencySupported() const noexcept;
    LowLatencySessionState GetLowLatencyState() const noexcept;
    LowLatencyMode GetEffectiveLowLatencyMode() const noexcept;

    // 输入采样前等待。三档 Reflex 均须提供与 AcquireFrame 一致的非零递增帧号。
    // Skipped 允许继续建链；TimedOut 可用原帧号续等。零预算轮询，
    // 不启动同步 NVAPI Sleep；NVAPI 的非零预算没有严格超时上限。
    SurfacePacingStatus Wait(const SurfacePacingConfig& config = {}, uint64_t frameId = 0) const noexcept;
    // SimulationStart 开启标记窗口，Presenter 自动包裹 PresentStart 和 PresentEnd。
    void SetMarker(uint64_t frameId, gpu::LatencyMarker marker) const noexcept;
    // 从旧到新写入最近的记录；预热期间可含帧号 0 的占位记录。
    size_t QueryTimings(std::span<gpu::LatencyTimingSample> out) const noexcept;
    // 在最近 64 条记录中查找指定的非零帧号。更长的驱动历史可用 QueryTimings 读取。
    std::optional<gpu::LatencyTimingSample> QueryTiming(uint64_t frameId) const noexcept;

private:
    friend class SurfacePresenter;
    struct SharedState;
    explicit SurfacePacer(shared_ptr<SharedState> state) noexcept;
    shared_ptr<SharedState> _state;
};

struct SurfaceFrameRequest {
    uint32_t Width{}, Height{};
    gpu::SwapChainFormat Format{gpu::SwapChainFormat::BT709_G22_8BIT};
    gpu::SwapChainScaling Scaling{gpu::SwapChainScaling::Stretch};
    gpu::SwapChainGravity GravityX{gpu::SwapChainGravity::Centered};
    gpu::SwapChainGravity GravityY{gpu::SwapChainGravity::Centered};
    uint32_t BackBufferCount{3};
    uint32_t ResizeSettleFrames{};
    bool AllowTearing{};
    // 显示器迁移或系统色彩空间变更时，重新验证相同尺寸与格式的交换链。
    bool ForceRecreate{};
    SurfacePacingConfig Pacing{};
    std::optional<gpu::HdrMetadataDescriptor> HdrMetadata{};
};

class SurfaceFrame final {
public:
    SurfaceFrame() noexcept = default;
    ~SurfaceFrame() noexcept;
    SurfaceFrame(SurfaceFrame&& other) noexcept;
    SurfaceFrame& operator=(SurfaceFrame&& other) noexcept;
    SurfaceFrame(const SurfaceFrame&) = delete;
    SurfaceFrame& operator=(const SurfaceFrame&) = delete;

    bool HasImage() const noexcept;
    Nullable<gpu::Texture*> GetTexture() const noexcept;
    uint32_t GetWidth() const noexcept;
    uint32_t GetHeight() const noexcept;
    gpu::TextureFormat GetFormat() const noexcept;
    // 图提交或丢弃前会借用此图像；此期间须保留令牌。
    RDGTextureHandle ImportToGraph(RDGBuilder& graph, gpu::TextureSyncState initialState = gpu::TextureSyncState::Undefined());

private:
    friend class SurfacePresenter;
    explicit SurfaceFrame(SurfacePresenter& owner) noexcept;
    Nullable<SurfacePresenter*> _owner{nullptr};
};

struct SurfaceAcquireResult {
    SurfaceAcquireStatus Status{SurfaceAcquireStatus::Skipped};
    SurfaceFrame Frame{};
};

// 宿主调用与帧循环串行；表面、设备和调度器的生命周期须覆盖 Presenter。
class SurfacePresenter final {
public:
    static Nullable<unique_ptr<SurfacePresenter>> Create(DeviceContext& device, FrameScheduler& scheduler, const gpu::NativeSurfaceHandle& surface);
    ~SurfacePresenter() noexcept;
    SurfacePresenter(const SurfacePresenter&) = delete;
    SurfacePresenter& operator=(const SurfacePresenter&) = delete;
    // 在宿主线程取得副本。副本可在其他线程等待，并可安全地跨越 Shutdown。
    SurfacePacer GetPacer() const noexcept;
    // 低延迟时传入与 Wait、标记一致的非零递增帧号。特殊重绘可直接取图，不补做 Sleep。
    SurfaceAcquireResult AcquireFrame(const SurfaceFrameRequest& request, uint64_t frameId = 0) noexcept;
    SurfacePresentStatus Present(SurfaceFrame&& frame) noexcept;
    void AbortFrame(SurfaceFrame&& frame) noexcept;
    void NotifyHidden() noexcept;
    std::optional<gpu::DisplayDescriptor> GetDisplayDesc(float whiteLevelHintNits = 0, float peakHintNits = 0) const noexcept;
    void Shutdown() noexcept;

private:
    friend class SurfaceFrame;
    class State;
    explicit SurfacePresenter(unique_ptr<State> state) noexcept;
    unique_ptr<State> _state;
};

}  // namespace radray
