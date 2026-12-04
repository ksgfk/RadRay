#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/nullable.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/rdg.h>
#include <radray/types.h>

namespace radray {

class FrameSlot;
class RenderGraphFramePipeline;

struct SurfaceHostState {
    uint32_t Width{};
    uint32_t Height{};
    bool Visible{true};
    friend bool operator==(const SurfaceHostState&, const SurfaceHostState&) noexcept = default;
};

struct SurfacePresenterConfig {
    gpu::NativeSurfaceHandle Surface{};
    gpu::SwapChainFormat Format{gpu::SwapChainFormat::BT709_G22_8BIT};
    gpu::SwapChainFlags Flags{gpu::SwapChainFlag::Vsync | gpu::SwapChainFlag::Waitable};
    gpu::SwapChainScaling Scaling{gpu::SwapChainScaling::Stretch};
    gpu::SwapChainGravity GravityX{gpu::SwapChainGravity::Centered};
    gpu::SwapChainGravity GravityY{gpu::SwapChainGravity::Centered};
    uint32_t BackBufferCount{3};
    uint32_t QueuedFrameCount{2};
    uint32_t ResizeSettleFrames{3};
    uint64_t PresentWaitTimeoutMs{100};
    friend bool operator==(const SurfacePresenterConfig&, const SurfacePresenterConfig&) noexcept = default;
};

// Device and native surface outlive the chain. Host updates are serialized with the frame loop.
class SurfacePresenter final {
public:
    SurfacePresenter(DeviceContext& device, const SurfacePresenterConfig& config);
    ~SurfacePresenter() noexcept;
    SurfacePresenter(const SurfacePresenter&) = delete;
    SurfacePresenter& operator=(const SurfacePresenter&) = delete;

    void UpdateHostState(const SurfaceHostState& state) noexcept;
    void SetConfig(const SurfacePresenterConfig& config) noexcept;
    void RequestCreateRetry() noexcept;
    // 在下次可呈现帧重建交换链或重试建链，保留槽级取图信号量。
    void RequestRecreate() noexcept;
    gpu::SwapChainStatus GetLastStatus() const noexcept;
    bool HasAcquiredFrame() const noexcept;
    gpu::SwapChainDescriptor GetActiveSwapChainDesc() const noexcept;
    RDGTextureHandle ImportBackBuffer(RDGBuilder& graph, gpu::TextureState initialState = gpu::TextureState::Undefined);
    void Shutdown() noexcept;

private:
    friend class RenderGraphFramePipeline;
    using Clock = std::chrono::steady_clock;
    struct CachedView {
        gpu::TextureViewDescriptor Descriptor;
        unique_ptr<gpu::TextureView> Owner;
    };
    bool PrepareSurface(bool& drain) noexcept;
    bool BuildSwapChain(uint32_t slotCount) noexcept;
    bool CanAcquire() const noexcept;
    gpu::SwapChainStatus TryAcquire(FrameSlot& slot, Clock::time_point deadline) noexcept;
    gpu::SwapChainStatus PresentFrame() noexcept;
    void HandleStatus(gpu::SwapChainStatus status) noexcept;
    void DropSwapChain() noexcept;
    static Nullable<gpu::TextureView*> ResolveView(void* context, const gpu::TextureViewDescriptor& desc) noexcept;

    DeviceContext& _device;
    SurfacePresenterConfig _config;
    SurfaceHostState _host{};
    Nullable<RenderGraphFramePipeline*> _registeredPipeline{nullptr};
    unique_ptr<gpu::SwapChain> _swapChain;
    gpu::SwapChainDescriptor _active{};
    vector<unique_ptr<gpu::VulkanBinarySemaphore>> _slotAcquireSemaphores;
    vector<unique_ptr<gpu::VulkanBinarySemaphore>> _imageReleaseSemaphores;
    vector<CachedView> _views;
    vector<uint64_t> _successfulPresentIds;
    size_t _oldestId{};
    uint64_t _nextPresentId{};
    uint32_t _builtWidth{};
    uint32_t _builtHeight{};
    uint32_t _stableFrames{};
    bool _hardRecreate{};
    bool _suboptimal{};
    bool _createBlocked{};
    bool _needsBuild{};
    bool _submitted{};
    bool _hasQueuedPresent{};
    gpu::SwapChainStatus _lastStatus{gpu::SwapChainStatus::RetryLater};
    struct AcquiredBackBuffer {
        RDGBackBufferImportDescriptor Import;
        uint32_t Index;
    };
    std::optional<AcquiredBackBuffer> _frame;
};

}  // namespace radray
