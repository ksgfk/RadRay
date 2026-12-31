#pragma once

#include <cstdint>
#include <optional>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/nullable.h>
#include <radray/runtime/low_latency_session.h>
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
    DeviceLost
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

struct SurfacePacingRequest {
    uint32_t MaxFrameLatency{2};
    uint64_t WaitTimeoutMs{100};
    bool Vsync{true};
    SurfaceLatencyPacing LatencyPacing{SurfaceLatencyPacing::Auto};
};

class SurfacePacer final {
public:
    SurfacePacer() noexcept = default;
    ~SurfacePacer() noexcept;
    SurfacePacer(const SurfacePacer&) noexcept;
    SurfacePacer& operator=(const SurfacePacer&) noexcept;
    SurfacePacer(SurfacePacer&&) noexcept;
    SurfacePacer& operator=(SurfacePacer&&) noexcept;
    explicit operator bool() const noexcept;
    SurfacePacingStatus Wait(const SurfacePacingRequest& request) const noexcept;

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
    uint32_t MaxFrameLatency{2};
    uint32_t ResizeSettleFrames{};
    uint64_t WaitTimeoutMs{100};
    bool Vsync{true};
    bool AllowTearing{};
    // 显示器迁移或系统色彩空间变更时，重新验证相同尺寸与格式的交换链。
    bool ForceRecreate{};
    SurfaceLatencyPacing LatencyPacing{SurfaceLatencyPacing::Auto};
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
    // 宿主保证单窗口、每台设备仅一个低延迟控制方。首次在帧间创建，后续返回同一会话。
    // 无硬件扩展时仍可降级等待。返回值借用至 Presenter 析构，Shutdown 后停止工作。
    Nullable<LowLatencySession*> GetOrCreateLowLatencySession() noexcept;
    // 可选：在每帧采样输入前提前等待呈现准入，不锁定交换链图像。
    // 同帧随后调用 AcquireFrame 时复用本次准入，不重复等待。
    SurfacePacingStatus WaitForPacing(const SurfaceFrameRequest& request) noexcept;
    // 只取得当前窗口的图像，帧槽由宿主或 RunFrame 开启。
    SurfaceAcquireResult AcquireFrame(const SurfaceFrameRequest& request) noexcept;
    SurfacePresentStatus Present(SurfaceFrame&& frame) noexcept;
    void AbortFrame(SurfaceFrame&& frame) noexcept;
    void NotifyHidden() noexcept;
    std::optional<gpu::DisplayDescriptor> GetDisplayDesc(float whiteLevelHintNits = 0, float peakHintNits = 0) const noexcept;
    void Shutdown() noexcept;

private:
    friend class SurfaceFrame;
    friend class LowLatencySession;
    bool CanConfigureLatency() const noexcept;
    void RejectLatencyMode(const gpu::LatencySleepMode& mode) noexcept;
    LowLatencyWaitStatus WaitForAdmission(uint64_t timeoutMs) noexcept;
    class State;
    explicit SurfacePresenter(unique_ptr<State> state) noexcept;
    // Shutdown 释放交换链状态后，其他线程仍可通过已借用的会话安全地查询。
    LowLatencySession _session;
    unique_ptr<State> _state;
};

}  // namespace radray
