#include <radray/runtime/surface_presenter.h>

#include <algorithm>
#include <limits>
#include <radray/logger.h>
#include <radray/runtime/render_graph_pipeline.h>

namespace radray {

SurfacePresenter::SurfacePresenter(DeviceContext& device, const SurfacePresenterConfig& config)
    : _device(device), _config(config) {}

SurfacePresenter::~SurfacePresenter() noexcept { Shutdown(); }

void SurfacePresenter::UpdateHostState(const SurfaceHostState& state) noexcept {
    if (state == _host) return;
    if (state.Width != _host.Width || state.Height != _host.Height) _stableFrames = 0;
    _host = state;
    _createBlocked = false;
}

void SurfacePresenter::SetConfig(const SurfacePresenterConfig& config) noexcept {
    if (_config == config) return;
    _config = config;
    _hardRecreate = true;
    _createBlocked = false;
}

void SurfacePresenter::RequestCreateRetry() noexcept {
    if (!_swapChain) _createBlocked = false;
}

void SurfacePresenter::RequestRecreate() noexcept {
    if (_swapChain) _hardRecreate = true;
    _createBlocked = false;
}

gpu::SwapChainStatus SurfacePresenter::GetLastStatus() const noexcept { return _lastStatus; }
bool SurfacePresenter::HasAcquiredFrame() const noexcept { return _frame.has_value(); }
gpu::SwapChainDescriptor SurfacePresenter::GetActiveSwapChainDesc() const noexcept { return _active; }

RDGTextureHandle SurfacePresenter::ImportBackBuffer(RDGBuilder& graph, gpu::TextureState initialState) {
    if (!_frame) RADRAY_ABORT("SurfacePresenter: no image was acquired for this frame");
    auto desc = _frame->Import;
    desc.InitialState = initialState;
    return graph.ImportBackBuffer(desc);
}

bool SurfacePresenter::PrepareSurface(bool& drain) noexcept {
    _needsBuild = false;
    if (!_host.Visible || !_host.Width || !_host.Height || _createBlocked) return false;
    if (_stableFrames < std::numeric_limits<uint32_t>::max()) ++_stableFrames;
    const bool resize = _host.Width != _builtWidth || _host.Height != _builtHeight;
    const bool settled = _config.Scaling == gpu::SwapChainScaling::OneToOne || _stableFrames >= _config.ResizeSettleFrames;
    _needsBuild = !_swapChain || _hardRecreate || ((_suboptimal || resize) && settled);
    if (_needsBuild && _swapChain) drain = true;
    return true;
}

void SurfacePresenter::DropSwapChain() noexcept {
    _views.clear();
    if (_swapChain && _hasQueuedPresent && !_device.GetDevice().IsDeviceLost() && _device.GetDevice().GetBackend() == gpu::GpuBackend::D3D12)
        _device.GetQueue().Wait();
    _hasQueuedPresent = false;
    _swapChain.reset();
    _imageReleaseSemaphores.clear();
    _frame.reset();
    _active = {};
    _successfulPresentIds.clear();
    _nextPresentId = 0;
    _oldestId = 0;
    _submitted = false;
}

bool SurfacePresenter::BuildSwapChain(uint32_t slotCount) noexcept {
    if (!_needsBuild) return true;
    _needsBuild = false;
    DropSwapChain();
    auto ext = _device.GetDevice().GetExtension<gpu::SwapChainExtension>();
    if (!ext) {
        _lastStatus = _device.GetDevice().IsDeviceLost() ? gpu::SwapChainStatus::DeviceLost : gpu::SwapChainStatus::Unsupported;
        _createBlocked = _lastStatus == gpu::SwapChainStatus::Unsupported;
        return _lastStatus != gpu::SwapChainStatus::DeviceLost;
    }
    const gpu::SwapChainDescriptor desc{.PresentQueue = &_device.GetQueue(), .Surface = _config.Surface, .Width = _host.Width, .Height = _host.Height, .BackBufferCount = _config.BackBufferCount, .QueuedFrameCount = _config.QueuedFrameCount, .Format = _config.Format, .Flags = _config.Flags, .Scaling = _config.Scaling, .GravityX = _config.GravityX, .GravityY = _config.GravityY, .RestrictViewCreationToSwapChain = true};
    auto created = ext.Get()->CreateSwapChain(desc);
    _lastStatus = created.Status;
    if (!created.Value) {
        _createBlocked = _lastStatus == gpu::SwapChainStatus::Unsupported || _lastStatus == gpu::SwapChainStatus::InvalidArgument;
        return _lastStatus != gpu::SwapChainStatus::DeviceLost;
    }
    const auto active = created.Value->GetDesc();
    vector<unique_ptr<gpu::VulkanBinarySemaphore>> acquire, release;
    if (_device.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan) {
        const auto allocate = [this](auto& semaphores, uint32_t count) {
            semaphores.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                auto sem = _device.GetDevice().CreateVulkanBinarySemaphore();
                if (!sem) return false;
                semaphores.push_back(sem.Release());
            }
            return true;
        };
        if ((_slotAcquireSemaphores.size() != slotCount && !allocate(acquire, slotCount)) || !allocate(release, active.BackBufferCount)) {
            _lastStatus = _device.GetDevice().IsDeviceLost() ? gpu::SwapChainStatus::DeviceLost : gpu::SwapChainStatus::Error;
            return _lastStatus != gpu::SwapChainStatus::DeviceLost;
        }
    }
    if (!acquire.empty()) _slotAcquireSemaphores = std::move(acquire);
    _imageReleaseSemaphores = std::move(release);
    _swapChain = created.Value.Release();
    _active = active;
    _builtWidth = _host.Width;
    _builtHeight = _host.Height;
    _stableFrames = 0;
    _hardRecreate = false;
    _suboptimal = false;
    return true;
}

bool SurfacePresenter::CanAcquire() const noexcept {
    return _host.Visible && _host.Width && _host.Height && _swapChain && !_hardRecreate && !_frame;
}

void SurfacePresenter::HandleStatus(gpu::SwapChainStatus status) noexcept {
    _lastStatus = status;
    switch (status) {
        case gpu::SwapChainStatus::Suboptimal:
            if (!_suboptimal) _stableFrames = 0;
            _suboptimal = true;
            break;
        case gpu::SwapChainStatus::RequireRecreate:
        case gpu::SwapChainStatus::SurfaceLost:
        case gpu::SwapChainStatus::Error:
        case gpu::SwapChainStatus::Unsupported:
            _hardRecreate = true;
            break;
        case gpu::SwapChainStatus::InvalidArgument:
            RADRAY_ABORT("SurfacePresenter: swapchain contract violation");
        default: break;
    }
}

gpu::SwapChainStatus SurfacePresenter::TryAcquire(FrameSlot& slot, Clock::time_point deadline) noexcept {
    const auto remaining = [deadline]() -> uint64_t {
        const auto now = Clock::now();
        if (now >= deadline) return 0;
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    };
    if (_active.Flags.HasFlag(gpu::SwapChainFlag::Waitable)) {
        const auto id = _successfulPresentIds.size() == _active.QueuedFrameCount ? _successfulPresentIds[_oldestId] : 0;
        const auto wait = _swapChain->WaitForPresent(id, remaining());
        HandleStatus(wait.Status);
        if (wait.Status != gpu::SwapChainStatus::Success && wait.Status != gpu::SwapChainStatus::Suboptimal) return wait.Status;
    }
    auto* acquire = _slotAcquireSemaphores.empty() ? nullptr : _slotAcquireSemaphores[slot.GetIndex()].get();
    const auto image = _swapChain->AcquireNext(acquire, remaining());
    HandleStatus(image.Status);
    if (image.Status == gpu::SwapChainStatus::Success || image.Status == gpu::SwapChainStatus::Suboptimal) {
        if (!image.BackBuffer || image.BackBufferIndex >= _active.BackBufferCount)
            RADRAY_ABORT("SurfacePresenter: acquired image exceeds the native back buffer count");
        auto* release = _imageReleaseSemaphores.empty() ? nullptr : _imageReleaseSemaphores[image.BackBufferIndex].get();
        _frame = AcquiredBackBuffer{{.Target = image.BackBuffer.Get(), .VulkanAcquireSemaphore = acquire, .VulkanReleaseSemaphore = release, .AcquiredFrameId = slot.GetFrameId(), .ViewCacheContext = this, .ResolveCachedView = ResolveView}, image.BackBufferIndex};
    }
    return image.Status;
}

gpu::SwapChainStatus SurfacePresenter::PresentFrame() noexcept {
    const bool numbered = _active.Flags.HasFlag(gpu::SwapChainFlag::Waitable);
    if (numbered && _nextPresentId == std::numeric_limits<uint64_t>::max()) RADRAY_ABORT("SurfacePresenter: present IDs exhausted");
    const auto id = numbered ? ++_nextPresentId : 0;
    auto* release = _imageReleaseSemaphores.empty() ? nullptr : _imageReleaseSemaphores[_frame->Index].get();
    const auto result = _swapChain->Present(release, id);
    _frame.reset();
    HandleStatus(result.Status);
    const bool queued = result.Status == gpu::SwapChainStatus::Success || result.Status == gpu::SwapChainStatus::Suboptimal;
    if (queued && !_device.GetDevice().IsDeviceLost()) _hasQueuedPresent = true;
    if (numbered && queued) {
        if (_successfulPresentIds.size() < _active.QueuedFrameCount)
            _successfulPresentIds.push_back(id);
        else {
            _successfulPresentIds[_oldestId] = id;
            _oldestId = (_oldestId + 1) % _successfulPresentIds.size();
        }
    }
    return result.Status;
}

Nullable<gpu::TextureView*> SurfacePresenter::ResolveView(void* context, const gpu::TextureViewDescriptor& desc) noexcept {
    auto& self = *static_cast<SurfacePresenter*>(context);
    if (!self._frame || desc.Target != self._frame->Import.Target) return nullptr;
    for (const auto& cached : self._views) {
        const auto& d = cached.Descriptor;
        if (d.Target == desc.Target && d.Range == desc.Range && d.Dim == desc.Dim && d.Format == desc.Format && d.Usage == desc.Usage)
            return cached.Owner.get();
    }
    auto view = self._swapChain->CreateBackBufferView(desc);
    if (!view) return nullptr;
    self._views.push_back({desc, view.Release()});
    return self._views.back().Owner.get();
}

void SurfacePresenter::Shutdown() noexcept {
    if (_registeredPipeline) _registeredPipeline.Get()->UnregisterPresenter(*this);
    DropSwapChain();
    _slotAcquireSemaphores.clear();
    _createBlocked = false;
}

}  // namespace radray
