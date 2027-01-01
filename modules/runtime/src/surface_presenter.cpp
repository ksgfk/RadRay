#include <radray/runtime/surface_presenter.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <radray/enum_flags.h>
#include <radray/logger.h>
#include <radray/profiler.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/nullable.h>
#include <radray/platform.h>
#include <radray/ring_buffer.h>
#include <radray/scope_guard.h>
#include <radray/types.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/frame_slot.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/rdg.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <basetsd.h>
#include <combaseapi.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#include <dxgicommon.h>
#include <intsafe.h>
#include <minwindef.h>
#include <windef.h>
#include <winerror.h>
#include <wingdi.h>
#include <winnt.h>
#include <winuser.h>
#include <wrl/client.h>
#include <string_view>
#endif
#ifdef RADRAY_ENABLE_D3D12
#include <radray/gpu_impl/backend/swap_chain_d3d12.h>
#include <dxgi1_2.h>
#include <synchapi.h>
#include <winbase.h>
#endif
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <volk.h>
#include <vulkan/vulkan_core.h>
#endif

namespace radray {

gpu::LatencySleepMode LowLatencyConfig::GetSleepMode() const noexcept {
    if (Mode == LowLatencyMode::ReflexOff) return {false, false, MinimumIntervalUs};
    if (Mode != LowLatencyMode::Reflex && Mode != LowLatencyMode::ReflexBoost) return {};
    return {true, Mode == LowLatencyMode::ReflexBoost, MinimumIntervalUs};
}

namespace detail::surface_presenter {
using Code = gpu::SwapChainResultCode;

}  // namespace detail::surface_presenter

namespace {
using Code = gpu::SwapChainResultCode;
using Clock = std::chrono::steady_clock;
using LatencyState = LowLatencySessionState;

Clock::time_point FrameWaitDeadline(uint64_t timeoutMs) noexcept {
    const auto now = Clock::now();
    const auto maxMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now).count();
    if (timeoutMs > static_cast<uint64_t>(maxMs)) return Clock::time_point::max();
    return now + std::chrono::milliseconds{static_cast<int64_t>(timeoutMs)};
}

uint64_t RemainingTimeoutNs(const std::optional<Clock::time_point>& deadline) noexcept {
    if (!deadline) return 0;
    const auto now = Clock::now();
    if (now >= *deadline) return 0;
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - now).count());
}

SurfaceAcquireStatus AcquireStatus(Code code) noexcept {
    if (code == Code::DeviceLost) return SurfaceAcquireStatus::DeviceLost;
    if (code == Code::Unsupported || code == Code::InvalidArgument) return SurfaceAcquireStatus::Unsupported;
    return SurfaceAcquireStatus::Skipped;
}

SurfacePacingStatus PacingStatus(Code code) noexcept {
    if (code == Code::Ok || code == Code::Suboptimal) return SurfacePacingStatus::Ready;
    if (code == Code::NotReady) return SurfacePacingStatus::TimedOut;
    if (code == Code::DeviceLost) return SurfacePacingStatus::DeviceLost;
    if (code == Code::Unsupported || code == Code::InvalidArgument || code == Code::Error) return SurfacePacingStatus::Unsupported;
    return SurfacePacingStatus::Skipped;
}

bool ShouldPace(const SurfacePacingConfig& request) noexcept {
    if (request.LatencyPacing == SurfaceLatencyPacing::Disabled) return false;
    if (request.LatencyPacing == SurfaceLatencyPacing::Enabled) return true;
    return request.Vsync;
}

bool ValidatePacing(const SurfacePacingConfig& config, bool vulkan, uint64_t frameId) noexcept {
    return config.MaxFrameLatency && (vulkan || config.MaxFrameLatency <= 16) && EnumContains(config.LatencyPacing) &&
           EnumContains(config.LowLatency.Mode) && (config.LowLatency.Mode == LowLatencyMode::Disabled || frameId);
}

SurfacePacingConfig FallbackPacing(SurfacePacingConfig config) noexcept {
    if (config.LowLatency.GetSleepMode().Enabled) {
        config.LatencyPacing = SurfaceLatencyPacing::Enabled;
        config.MaxFrameLatency = 1;
    }
    return config;
}

bool ValidateRequest(const SurfaceFrameRequest& request, bool vulkan, uint64_t frameId) noexcept {
    return ValidatePacing(request.Pacing, vulkan, frameId) && request.BackBufferCount &&
           EnumContains(request.Format) && EnumContains(request.Scaling) &&
           (!request.HdrMetadata || request.HdrMetadata->IsValid()) &&
           (!vulkan || (EnumContains(request.GravityX) && EnumContains(request.GravityY))) &&
           (vulkan || (request.BackBufferCount >= 2 && request.BackBufferCount <= 16));
}

bool SameConfiguration(const SurfaceFrameRequest& a, const SurfaceFrameRequest& b) noexcept {
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format && a.BackBufferCount == b.BackBufferCount &&
           a.Scaling == b.Scaling && a.GravityX == b.GravityX && a.GravityY == b.GravityY &&
           a.Pacing.Vsync == b.Pacing.Vsync && a.AllowTearing == b.AllowTearing && a.HdrMetadata == b.HdrMetadata &&
           ShouldPace(a.Pacing) == ShouldPace(b.Pacing) && (!ShouldPace(a.Pacing) || a.Pacing.MaxFrameLatency == b.Pacing.MaxFrameLatency);
}

#if defined(RADRAY_PLATFORM_WINDOWS)
std::optional<float> GetSdrWhiteLevel(std::wstring_view outputName) noexcept {
    UINT32 pathCount{}, modeCount{};
    vector<DISPLAYCONFIG_PATH_INFO> paths;
    vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status;
    do {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return std::nullopt;
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    } while (status == ERROR_INSUFFICIENT_BUFFER);
    if (status != ERROR_SUCCESS) return std::nullopt;
    paths.resize(pathCount);
    std::optional<UINT32> level;
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || outputName != source.viewGdiDeviceName) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), path.targetInfo.adapterId, path.targetInfo.id};
        // SDR 白电平以参考白 80 nit 的千分之一为单位。
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS || !white.SDRWhiteLevel) return std::nullopt;
        // 同一复制源的目标白电平可能不同。
        if (level && *level != white.SDRWhiteLevel) return std::nullopt;
        level = white.SDRWhiteLevel;
    }
    if (!level) return std::nullopt;
    return 80.0f * static_cast<float>(*level) / 1000.0f;
}

std::optional<gpu::DisplayDescriptor> QuerySurfaceDisplay(const gpu::NativeSurfaceHandle& surface) noexcept {
    using Microsoft::WRL::ComPtr;
    if (surface.Type != gpu::NativeSurfaceType::Win32 || !surface.IsValid()) return std::nullopt;
    const auto hwnd = static_cast<HWND>(const_cast<void*>(surface.Handle));
    if (!IsWindow(hwnd)) return std::nullopt;
    const auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIFactory1> factory;
    if (!monitor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return std::nullopt;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf())); ++i) {
        ComPtr<IDXGIOutput> output;
        for (UINT j = 0; SUCCEEDED(adapter->EnumOutputs(j, output.ReleaseAndGetAddressOf())); ++j) {
            ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 info{};
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&info)) || info.Monitor != monitor) continue;
            return gpu::DisplayDescriptor{
                .RedPrimary = {info.RedPrimary[0], info.RedPrimary[1]},
                .GreenPrimary = {info.GreenPrimary[0], info.GreenPrimary[1]},
                .BluePrimary = {info.BluePrimary[0], info.BluePrimary[1]},
                .WhitePoint = {info.WhitePoint[0], info.WhitePoint[1]},
                .MinLuminance = info.MinLuminance,
                .MaxLuminance = info.MaxLuminance,
                .MaxFullFrameLuminance = info.MaxFullFrameLuminance,
                .SdrWhiteLevelNits = GetSdrWhiteLevel(info.DeviceName).value_or(0.0f),
                .HdrSupported = info.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
            };
        }
    }
    return std::nullopt;
}
#endif

#ifdef RADRAY_ENABLE_D3D12
// MODE_CHANGED 已消耗本次准入，WAS_STILL_DRAWING 可沿用准入重试。
constexpr bool ConsumesAdmission(gpu::SwapChainPresentResult result) noexcept {
    return result.Status == Code::Ok || result.NativeStatusCode == DXGI_STATUS_OCCLUDED || result.NativeStatusCode == DXGI_STATUS_MODE_CHANGED;
}
static_assert(ConsumesAdmission({Code::OutOfDate, DXGI_STATUS_MODE_CHANGED}));
static_assert(ConsumesAdmission({Code::NotReady, DXGI_STATUS_OCCLUDED}));
static_assert(!ConsumesAdmission({Code::NotReady, DXGI_ERROR_WAS_STILL_DRAWING}));
#endif
}  // namespace

namespace detail::surface_presenter {
#ifdef RADRAY_ENABLE_D3D12
struct D3D12ChainState {
    gpu::d3d12::SwapChainD3D12* Native;
    gpu::CommandQueue* Queue;
    unique_ptr<gpu::Fence> PresentFence;
    uint64_t LastPresentValue{};
    bool HasUnfencedPresent{}, Occluded{};

    Code CheckDrawable(gpu::SwapChain& chain) noexcept;
    Code Update(const gpu::SwapChainDescriptor& requested) noexcept;
    Code Resize(const gpu::SwapChainDescriptor& requested) noexcept;
    gpu::SwapChainPresentResult FinishPresent(gpu::SwapChainPresentResult result) noexcept;
    void Drain() noexcept;
};

Code D3D12ChainState::CheckDrawable(gpu::SwapChain& chain) noexcept {
    const auto hwnd = static_cast<HWND>(const_cast<void*>(Native->Desc.Surface.Handle));
    RECT area{};
    if (!IsWindow(hwnd) || !GetClientRect(hwnd, &area)) return Code::SurfaceLost;
    if (IsIconic(hwnd) || area.right <= area.left || area.bottom <= area.top) return Code::NotReady;
    if (!Occluded) return Code::Ok;
    // TEST 只探测遮挡恢复，保留本次帧延迟准入。
    auto probe = chain.Present({.D3D12 = gpu::D3D12PresentOptions{.TestOnly = true}});
    Occluded = probe.NativeStatusCode == DXGI_STATUS_OCCLUDED;
    return probe.Status;
}

Code D3D12ChainState::Update(const gpu::SwapChainDescriptor& requested) noexcept {
    auto& active = Native->Desc;
    if (active.D3D12->Scaling != requested.D3D12->Scaling ||
        active.D3D12->FrameLatencyWaitable != requested.D3D12->FrameLatencyWaitable ||
        active.Width != requested.Width || active.Height != requested.Height ||
        active.Format != requested.Format || active.BackBufferCount != requested.BackBufferCount)
        return Code::OutOfDate;
    const bool latencyChanged = active.D3D12->FrameLatencyWaitable &&
                                active.D3D12->MaxFrameLatency != requested.D3D12->MaxFrameLatency;
    if (latencyChanged) {
        const auto hr = Native->Swapchain->SetMaximumFrameLatency(requested.D3D12->MaxFrameLatency);
        if (FAILED(hr)) return gpu::d3d12::GetPresentStatus(*Native->Device, hr);
    }
    if (active.HdrMetadata != requested.HdrMetadata) {
        const auto hr = Native->ApplyHdrMetadata(requested.HdrMetadata);
        if (FAILED(hr)) {
            const auto status = gpu::d3d12::GetPresentStatus(*Native->Device, hr);
            if (latencyChanged && status != Code::DeviceLost) {
                const auto restored = Native->Swapchain->SetMaximumFrameLatency(active.D3D12->MaxFrameLatency);
                if (FAILED(restored)) return Native->Device->MarkDeviceLost(restored, "Restore frame latency") ? Code::DeviceLost : Code::Error;
            }
            return status;
        }
    }
    active.D3D12->MaxFrameLatency = requested.D3D12->MaxFrameLatency;
    active.HdrMetadata = requested.HdrMetadata;
    active.Vsync = requested.Vsync;
    return Code::Ok;
}

Code D3D12ChainState::Resize(const gpu::SwapChainDescriptor& requested) noexcept {
    auto& active = Native->Desc;
    if (active.D3D12->Scaling != requested.D3D12->Scaling ||
        active.D3D12->FrameLatencyWaitable != requested.D3D12->FrameLatencyWaitable)
        return Code::OutOfDate;
    // ResizeBuffers 前须释放所有 GetBuffer 引用，并保留建链时的标记。
    DXGI_SWAP_CHAIN_DESC1 info{};
    auto hr = Native->Swapchain->GetDesc1(&info);
    if (FAILED(hr)) return gpu::d3d12::GetPresentStatus(*Native->Device, hr);
    Native->Images.clear();
    const auto resize = [&](const gpu::SwapChainDescriptor& desc) {
        const auto nativeFormat = gpu::d3d12::GetSwapChainBufferFormat(desc.Format);
        return Native->Swapchain->ResizeBuffers(desc.BackBufferCount, desc.Width, desc.Height, nativeFormat, info.Flags);
    };
    hr = resize(requested);
    const bool resized = SUCCEEDED(hr);
    if (resized) hr = Native->CreateImages(requested, active.HdrMetadata.has_value());
    const bool configured = SUCCEEDED(hr);
    if (configured && active.D3D12->FrameLatencyWaitable && active.D3D12->MaxFrameLatency != requested.D3D12->MaxFrameLatency)
        hr = Native->Swapchain->SetMaximumFrameLatency(requested.D3D12->MaxFrameLatency);
    if (FAILED(hr)) {
        const auto status = gpu::d3d12::GetPresentStatus(*Native->Device, hr);
        if (status == Code::DeviceLost) return status;
        // 缓冲格式调整成功后，输出仍可能拒绝新的色彩空间。
        // 返回失败前恢复原缓冲、色彩空间和静态元数据。
        Native->Images.clear();
        auto restored = resized ? resize(active) : S_OK;
        if (SUCCEEDED(restored)) restored = Native->CreateImages(active, configured && requested.HdrMetadata.has_value());
        if (FAILED(restored)) return Native->Device->MarkDeviceLost(restored, "Restore swap chain") ? Code::DeviceLost : Code::Error;
        return status;
    }
    active.Width = requested.Width;
    active.Height = requested.Height;
    active.BackBufferCount = requested.BackBufferCount;
    active.Format = requested.Format;
    active.HdrMetadata = requested.HdrMetadata;
    active.D3D12->MaxFrameLatency = requested.D3D12->MaxFrameLatency;
    active.Vsync = requested.Vsync;
    return Code::Ok;
}

gpu::SwapChainPresentResult D3D12ChainState::FinishPresent(gpu::SwapChainPresentResult result) noexcept {
    // Direct 队列严格按提交序执行；不在稳态每帧额外 Submit Signal，延迟至 Drain() 时按需排空队尾。
    if (result.Status != Code::DeviceLost) HasUnfencedPresent = true;
    Occluded = result.NativeStatusCode == DXGI_STATUS_OCCLUDED;
    return result;
}

void D3D12ChainState::Drain() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Drain");
    if (!HasUnfencedPresent) return;
    if (!Native->Device->IsDeviceLost()) {
        if (LastPresentValue == std::numeric_limits<uint64_t>::max() - 1) RADRAY_ABORT("DXGI presentation fence exhausted");
        const gpu::FenceSignalDescriptor signal{PresentFence.get(), LastPresentValue + 1};
        if (Queue->Submit({.SignalFences = {&signal, 1}})) {
            ++LastPresentValue;
            if (!Native->Device->IsDeviceLost() && PresentFence->GetCompletedValue() < LastPresentValue)
                PresentFence->Wait(LastPresentValue);
        } else if (!Native->Device->IsDeviceLost()) {
            RADRAY_ABORT("Failed to fence DXGI presentation");
        }
    }
    HasUnfencedPresent = false;
}

#endif

#ifdef RADRAY_ENABLE_VULKAN
constexpr size_t kMaxCachedPresentFences = 8;

struct VulkanReleaseSemaphore {
    unique_ptr<gpu::VulkanBinarySemaphore> Owner;
    gpu::vulkan::VulkanBinarySemaphoreVulkan* Native;
};

struct VulkanChainState {
    gpu::vulkan::SwapChainVulkan* Native;
    vector<VulkanReleaseSemaphore> ReleaseSemaphores;
    RingBuffer<VkFence> PendingFences;
    vector<VkFence> FreeFences;
    uint64_t LastId{};
    bool UsePresentWait{};
    bool HadQueuedPresent{};
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t FenceReuses{}, FenceCreates{}, FenceEvictions{};
#endif

    Code Update(const gpu::SwapChainDescriptor& requested, bool usePresentWait, bool deferExtent) noexcept;
    VkResult AcquirePresentFence(VkFence& fence) noexcept;
    bool CreateReleaseSemaphores(gpu::Device& device) noexcept;
    gpu::SwapChainPresentResult PreparePresent(uint64_t latencyId, uint64_t& presentId, VkFence& fence) noexcept;
    void FinishPresent(gpu::SwapChainPresentResult result, uint64_t presentId, VkFence fence) noexcept;
    bool NeedsSuccessorProof() const noexcept;
    void Drain() noexcept;
};

Code VulkanChainState::Update(const gpu::SwapChainDescriptor& requested, bool usePresentWait, bool deferExtent) noexcept {
    VkPresentModeKHR mode{};
    gpu::vulkan::SwapChainConfigVulkan config{};
    gpu::vulkan::SwapChainImageCountRangeVulkan counts{};
    auto vr = Native->Resolve(requested, config, mode, counts, nullptr);
    Native->Device->MarkDeviceLost(vr, "Query presentation configuration");
    if (vr != VK_SUCCESS) return gpu::vulkan::GetPresentStatus(vr);
    if (deferExtent) {
        config.Width = Native->Config.Width;
        config.Height = Native->Config.Height;
    }
    if (Native->MinImageCount < counts.Min || Native->MinImageCount > counts.Max ||
        (requested.BackBufferCount != Native->Desc.BackBufferCount && counts.Min != Native->MinImageCount) ||
        config != Native->Config || std::ranges::find(Native->Modes, mode) == Native->Modes.end())
        return Code::OutOfDate;
    if (Native->Device->HdrMetadata && requested.HdrMetadata != Native->Desc.HdrMetadata) {
        // 元数据在本链上持续生效，恢复到未指定状态需要换链。
        if (!requested.HdrMetadata) return Code::OutOfDate;
        Native->ApplyHdrMetadata(*requested.HdrMetadata);
    }
    Native->Desc.HdrMetadata = requested.HdrMetadata;
    Native->Desc.BackBufferCount = requested.BackBufferCount;
    UsePresentWait = usePresentWait;
    Native->Mode = mode;
    Native->Desc.Vsync = requested.Vsync;
    Native->Desc.Vulkan = requested.Vulkan;
    return Code::Ok;
}

VkResult VulkanChainState::AcquirePresentFence(VkFence& fence) noexcept {
    auto& device = *Native->Device;
    fence = VK_NULL_HANDLE;
    if (!FreeFences.empty()) {
        const auto candidate = FreeFences.back();
        const auto vr = device.Ftb.vkResetFences(device.Device, 1, &candidate);
        if (vr == VK_SUCCESS) {
            FreeFences.pop_back();
            fence = candidate;
            RADRAY_PROFILE_COUNTER_INC(FenceReuses);
            RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Reuses", static_cast<int64_t>(FenceReuses));
        }
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Free", static_cast<int64_t>(FreeFences.size()));
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Pending", static_cast<int64_t>(PendingFences.Size()));
        return vr;
    }
    while (!PendingFences.Empty()) {
        const auto candidate = PendingFences.Front();
        const auto vr = device.Ftb.vkGetFenceStatus(device.Device, candidate);
        if (vr == VK_NOT_READY) break;
        if (vr != VK_SUCCESS) return vr;
        PendingFences.PopFront();
        if (fence == VK_NULL_HANDLE) {
            const auto reset = device.Ftb.vkResetFences(device.Device, 1, &candidate);
            if (reset != VK_SUCCESS) {
                device.DestroyNative(candidate, device.Ftb.vkDestroyFence);
                return reset;
            }
            fence = candidate;
            RADRAY_PROFILE_COUNTER_INC(FenceReuses);
            RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Reuses", static_cast<int64_t>(FenceReuses));
            // 稳态下在途围栏数未超过缓存上限时，单次探测即可返回，避免多余驱动查询。
            if (PendingFences.Size() < kMaxCachedPresentFences) {
                RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Free", static_cast<int64_t>(FreeFences.size()));
                RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Pending", static_cast<int64_t>(PendingFences.Size()));
                return VK_SUCCESS;
            }
        } else if (FreeFences.size() < kMaxCachedPresentFences) {
            FreeFences.push_back(candidate);
        } else {
            device.DestroyNative(candidate, device.Ftb.vkDestroyFence);
            RADRAY_PROFILE_COUNTER_INC(FenceEvictions);
            RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Evictions", static_cast<int64_t>(FenceEvictions));
        }
    }
    if (fence != VK_NULL_HANDLE) return VK_SUCCESS;
    const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    const auto created = device.Ftb.vkCreateFence(device.Device, &info, device.GetAllocationCallbacks(), &fence);
    if (created == VK_SUCCESS) {
        RADRAY_PROFILE_COUNTER_INC(FenceCreates);
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Creates", static_cast<int64_t>(FenceCreates));
    }
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Free", static_cast<int64_t>(FreeFences.size()));
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Pending", static_cast<int64_t>(PendingFences.Size()));
    return created;
}

bool VulkanChainState::CreateReleaseSemaphores(gpu::Device& device) noexcept {
    const auto extension = device.GetExtension<gpu::VulkanExtension>();
    if (!extension) return false;
    const auto count = Native->GetBackBufferCount();
    ReleaseSemaphores.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto owner = extension->CreateBinarySemaphore();
        if (!owner) return false;
        auto* semaphore = static_cast<gpu::VulkanBinarySemaphore*>(gpu::detail::UnwrapValidationObject(owner.Get()).Get());
        if (!semaphore) return false;
        auto native = gpu::vulkan::VulkanBinarySemaphoreVulkan::From(*semaphore);
        if (!native || !native->IsValid() || native->Native->Device != Native->Device) return false;
        // 此处检查并借用原生信号量，Owner 保活至本代交换链退役。
        ReleaseSemaphores.push_back({owner.Release(), native.Get()});
    }
    return true;
}

gpu::SwapChainPresentResult VulkanChainState::PreparePresent(uint64_t latencyId, uint64_t& presentId, VkFence& fence) noexcept {
    auto& device = *Native->Device;
    if (Native->Config.LowLatency) {
        if (latencyId <= LastId) return {.Status = gpu::SwapChainResultCode::InvalidArgument};
        presentId = latencyId;
    } else if (UsePresentWait && (Native->Config.Wait2 || device.PresentWait)) {
        if (LastId == std::numeric_limits<uint64_t>::max()) RADRAY_ABORT("Vulkan present IDs exhausted");
        presentId = LastId + 1;
    }
    if (device.SwapChainMaintenance) {
        const auto vr = AcquirePresentFence(fence);
        if (vr != VK_SUCCESS) {
            device.MarkDeviceLost(vr, "AcquirePresentFence");
            return {.Status = gpu::vulkan::GetPresentStatus(vr), .NativeStatusCode = vr};
        }
    }
    return {.Status = Code::Ok};
}

void VulkanChainState::FinishPresent(gpu::SwapChainPresentResult result, uint64_t presentId, VkFence fence) noexcept {
    const bool success = result.Status == Code::Ok || result.Status == Code::Suboptimal;
    // OUT_OF_DATE 与 SURFACE_LOST 仍入队等待信号量和呈现围栏。只有成功提交的 ID 可用于节流。
    if (success || result.Status == Code::OutOfDate || result.Status == Code::SurfaceLost) {
        if (presentId) LastId = presentId;
        HadQueuedPresent = true;
        if (fence) PendingFences.PushBack(fence);
    } else if (fence) {
        Native->Device->DestroyNative(fence, Native->Device->Ftb.vkDestroyFence);
    }
}

bool VulkanChainState::NeedsSuccessorProof() const noexcept {
    return !Native->Device->SwapChainMaintenance && HadQueuedPresent;
}

void VulkanChainState::Drain() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Drain");
    auto& device = *Native->Device;
    VkResult vr = VK_SUCCESS;
    if (!device.IsDeviceLost() && HadQueuedPresent) {
        // 呈现围栏证明实现已释放引用，呈现 ID 仅用于节流。
        if (!PendingFences.Empty()) {
            PendingFences.ForEachSpan([&](std::span<const VkFence> span) noexcept {
                if (vr != VK_SUCCESS || span.empty()) return;
                vr = device.Ftb.vkWaitForFences(device.Device, static_cast<uint32_t>(span.size()), span.data(), VK_TRUE, std::numeric_limits<uint64_t>::max());
            });
        } else {
            vr = device.WaitPresentationIdle(*gpu::vulkan::CastVkObject(Native->Desc.PresentQueue));
        }
        if (vr != VK_SUCCESS && !device.MarkDeviceLost(vr, "Retire swapchain")) RADRAY_ABORT("Failed to retire Vulkan presentation: {}", vr);
    }
    if (device.IsDeviceLost()) device.EnsureLostDeviceDrained();
    PendingFences.ForEachSpan([&](std::span<const VkFence> span) noexcept {
        for (auto fence : span) device.DestroyNative(fence, device.Ftb.vkDestroyFence);
    });
    PendingFences.Clear();
    for (auto fence : FreeFences) device.DestroyNative(fence, device.Ftb.vkDestroyFence);
    FreeFences.clear();
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Free", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.VulkanFences.Pending", int64_t{0});
    HadQueuedPresent = false;
}

#endif

struct Generation {
    unique_ptr<gpu::SwapChain> Chain;
    std::variant<
#ifdef RADRAY_ENABLE_D3D12
        D3D12ChainState,
#endif
#ifdef RADRAY_ENABLE_VULKAN
        VulkanChainState,
#endif
        std::monostate>
        Native{std::monostate{}};

    std::pair<uint32_t, uint32_t> GetExtent() const noexcept {
#ifdef RADRAY_ENABLE_D3D12
        if (const auto* dx = std::get_if<D3D12ChainState>(&Native))
            return {dx->Native->Desc.Width, dx->Native->Desc.Height};
#endif
#ifdef RADRAY_ENABLE_VULKAN
        if (const auto* vk = std::get_if<VulkanChainState>(&Native))
            return {vk->Native->Desc.Width, vk->Native->Desc.Height};
#endif
        return {0, 0};
    }

    void Drain() noexcept {
#ifdef RADRAY_ENABLE_D3D12
        if (auto* dx = std::get_if<D3D12ChainState>(&Native)) dx->Drain();
#endif
#ifdef RADRAY_ENABLE_VULKAN
        if (auto* vk = std::get_if<VulkanChainState>(&Native)) vk->Drain();
#endif
    }
};

struct DefaultBackBufferView {
    gpu::Texture* Target{nullptr};
    gpu::TextureView* View{nullptr};
    gpu::TextureViewDescriptor Desc{};
};

}  // namespace detail::surface_presenter

struct SurfacePacer::SharedState {
    explicit SharedState(gpu::Device& device) noexcept
        : Device(&device), Supported(device.GetCapability(gpu::capabilities::LowLatency)), Vulkan(device.GetBackend() == gpu::GpuBackend::Vulkan) {
#ifdef RADRAY_ENABLE_D3D12
        if (Supported && !Vulkan) Dx = dynamic_cast<gpu::d3d12::DeviceD3D12*>(gpu::detail::UnwrapValidationObject(&device).Get());
#endif
    }

    Nullable<gpu::Device*> Device;
    const bool Supported, Vulkan;
    std::atomic<uint64_t> NextId{1};
    std::mutex Mutex;
    std::condition_variable Changed;
    // Waiting and InFrame are mutually exclusive. Either owner may drop Mutex across a native wait.
    uint64_t GenerationId{};
    bool Closed{}, Hidden{}, InFrame{}, Waiting{}, Occluded{}, TokenHeld{}, CanPace{};
    Code LastWaitCode{Code::Ok};
    LatencyState Status{LatencyState::Disabled};
    LowLatencyMode Effective{LowLatencyMode::Disabled};
    std::optional<gpu::LatencySleepMode> AppliedMode, RejectedMode;
    uint64_t LogicalFrame{}, CompletedSleep{}, FailedSleep{};
    size_t ActiveTelemetryCalls{};
    std::mutex NativeMutex;
    struct MarkerGate {
        uint64_t FrameId{};
        bool PresentStarted{}, PresentEnded{};
    } Markers;
#ifdef RADRAY_ENABLE_D3D12
    Nullable<gpu::d3d12::DeviceD3D12*> Dx{nullptr};
    HANDLE Event{};
#endif
#ifdef RADRAY_ENABLE_VULKAN
    Nullable<gpu::vulkan::SwapChainVulkan*> Chain{nullptr};
    Nullable<gpu::vulkan::DeviceVulkan*> SleepDevice{nullptr};
    RingBuffer<uint64_t> SuccessfulIds;
#endif

    bool Lost() noexcept {
        if (Device && Device->IsDeviceLost()) Status = LatencyState::DeviceLost;
        return Status == LatencyState::DeviceLost;
    }

    bool SetMode(const gpu::LatencySleepMode& mode) noexcept {
#ifdef RADRAY_ENABLE_D3D12
        if (Dx) return Dx->SetLatencySleepMode(mode);
#endif
#ifdef RADRAY_ENABLE_VULKAN
        if (Chain) return Chain->SetLatencySleepMode(mode);
#endif
        return false;
    }

    bool Activate(std::unique_lock<std::mutex>& lock, const LowLatencyConfig& config) noexcept {
        if (Lost()) return false;
        const auto mode = config.GetSleepMode();
        if (AppliedMode != mode) {
            // Close the telemetry gate before draining. A driver callback can query Status.
            Status = LatencyState::PendingSwapChain;
            Changed.wait(lock, [&] { return !ActiveTelemetryCalls; });
            if (Closed || Hidden || Lost() || !SetMode(mode)) return false;
            AppliedMode = mode;
#ifdef RADRAY_ENABLE_VULKAN
            if (Chain) SleepDevice = Chain->Device;
#endif
        }
        Effective = config.Mode;
        Status = LatencyState::Active;
        return true;
    }

    bool Deactivate(std::unique_lock<std::mutex>& lock, LatencyState next, bool reset = true) noexcept {
        if (!Lost()) Status = next;
        Changed.wait(lock, [&] { return !ActiveTelemetryCalls; });
        if (AppliedMode && !Lost()) {
#ifdef RADRAY_ENABLE_VULKAN
            if (SleepDevice && !SleepDevice->DrainLatencySleep() && !Lost()) return false;
#endif
            if (reset && !Lost() && !SetMode({}) && !Lost()) return false;
        }
        AppliedMode.reset();
        Effective = LowLatencyMode::Disabled;
        Markers = {};
        return true;
    }

    // Frame ownership survives replacement. The previous swapchain cannot be used after vkCreateSwapchainKHR.
    bool Detach(bool replacingLatencyChain) noexcept {
        std::unique_lock lock(Mutex);
#ifdef RADRAY_ENABLE_VULKAN
        if (Vulkan) {
            if (AppliedMode && !Deactivate(lock, LatencyState::PendingSwapChain, !replacingLatencyChain)) return false;
            Chain = nullptr;
            SuccessfulIds.Clear();
        }
#else
        (void)replacingLatencyChain;
#endif
#ifdef RADRAY_ENABLE_D3D12
        Event = nullptr;
#endif
        ++GenerationId;
        LastWaitCode = Code::Ok;
        TokenHeld = Occluded = CanPace = false;
        Changed.notify_all();
        return true;
    }

    bool Suspend(bool close) noexcept {
        std::unique_lock lock(Mutex);
        Hidden = true;
        Closed = close;
        if (close) NextId.store(0, std::memory_order_relaxed);
        Changed.notify_all();
        Changed.wait(lock, [&] { return !Waiting; });
        const auto next = close || Status == LatencyState::Disabled ? LatencyState::Disabled : LatencyState::Suspended;
        if (!Deactivate(lock, next)) return false;
        if (close) {
#ifdef RADRAY_ENABLE_VULKAN
            if (SleepDevice) SleepDevice->ResetLatencyFrameHistory();
            SleepDevice = nullptr;
            Chain = nullptr;
#endif
#ifdef RADRAY_ENABLE_D3D12
            Dx = nullptr;
            Event = nullptr;
#endif
            Device = nullptr;
        }
        return true;
    }

    template <class Fn>
    void WithTelemetry(Fn&& call) noexcept {
        {
            std::lock_guard lock(Mutex);
            if (Closed || Hidden || Status != LatencyState::Active || Lost()) return;
            ++ActiveTelemetryCalls;
        }
        {
            // Serialize the marker gate with dispatch, and the entire two-call timing query with its scratch storage.
            std::lock_guard native(NativeMutex);
            call();
        }
        std::lock_guard lock(Mutex);
        if (!--ActiveTelemetryCalls) Changed.notify_all();
    }

    void Mark(uint64_t id, gpu::LatencyMarker marker) noexcept {
        if (!id || !EnumContains(marker)) return;
        WithTelemetry([&] {
            if (marker == gpu::LatencyMarker::SimulationStart) {
                if (id <= Markers.FrameId) return;
                Markers = {.FrameId = id};
            } else if (id != Markers.FrameId) {
                return;
            } else if (marker == gpu::LatencyMarker::PresentStart) {
                if (Markers.PresentStarted) return;
                Markers.PresentStarted = true;
            } else if (marker == gpu::LatencyMarker::PresentEnd) {
                if (!Markers.PresentStarted || Markers.PresentEnded) return;
                Markers.PresentEnded = true;
            }
#ifdef RADRAY_ENABLE_D3D12
            if (Dx) Dx->SetLatencyMarker(id, marker);
#endif
#ifdef RADRAY_ENABLE_VULKAN
            if (Chain) Chain->SetLatencyMarker(id, marker);
#endif
        });
    }

    // Called exclusively under Waiting (frame head) or InFrame (AcquireFrame); never waits for its own transaction.
    Code Admit(uint32_t latency, const std::optional<Clock::time_point>& deadline) noexcept {
#ifdef RADRAY_ENABLE_D3D12
        if (Event && !TokenHeld) {
            const auto ms = deadline ? std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()).count() : 0;
            const auto result = WaitForSingleObjectEx(Event, static_cast<DWORD>(std::clamp<int64_t>(ms, 0, INFINITE - 1)), FALSE);
            TokenHeld = result == WAIT_OBJECT_0;
            return TokenHeld ? Code::Ok : result == WAIT_TIMEOUT ? Code::NotReady
                                                                 : Code::Error;
        }
#endif
#ifdef RADRAY_ENABLE_VULKAN
        if (CanPace && Chain && SuccessfulIds.Size() >= latency) {
            auto& device = *Chain->Device;
            const auto native = Chain->Chain;
            const auto id = SuccessfulIds[SuccessfulIds.Size() - latency];
            VkPresentWait2InfoKHR wait{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, nullptr, id, RemainingTimeoutNs(deadline)};
            const auto vr = Chain->Config.Wait2 ? device.Ftb.vkWaitForPresent2KHR(device.Device, native, &wait)
                                                : device.Ftb.vkWaitForPresentKHR(device.Device, native, id, wait.timeout);
            device.MarkDeviceLost(vr, "WaitForPresent");
            if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR)
                while (!SuccessfulIds.Empty() && SuccessfulIds.Front() <= id) SuccessfulIds.PopFront();
            return gpu::vulkan::GetPresentStatus(vr);
        }
#else
        (void)latency;
#endif
        return Code::Ok;
    }

    Code Sleep([[maybe_unused]] uint64_t id, uint64_t timeoutNs) noexcept {
#ifdef RADRAY_ENABLE_VULKAN
        if (Chain) return Chain->Device->LatencySleep(Chain->Chain, id, timeoutNs);
#endif
#ifdef RADRAY_ENABLE_D3D12
        if (Dx) return Dx->LatencySleep(timeoutNs);
#endif
        return Code::Unsupported;
    }

    void EndFrame() noexcept {
        std::lock_guard lock(Mutex);
        InFrame = false;
        Changed.notify_all();
    }
};

SurfacePacer::SurfacePacer(shared_ptr<SharedState> state) noexcept : _state(std::move(state)) {}
SurfacePacer::~SurfacePacer() noexcept = default;
SurfacePacer::SurfacePacer(const SurfacePacer&) noexcept = default;
SurfacePacer& SurfacePacer::operator=(const SurfacePacer&) noexcept = default;
SurfacePacer::SurfacePacer(SurfacePacer&&) noexcept = default;
SurfacePacer& SurfacePacer::operator=(SurfacePacer&&) noexcept = default;
SurfacePacer::operator bool() const noexcept { return static_cast<bool>(_state); }

uint64_t SurfacePacer::NextFrameId() const noexcept {
    if (!_state) return 0;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    auto id = _state->NextId.load(std::memory_order_relaxed);
    while (id) {
        if (id == std::numeric_limits<uint64_t>::max()) RADRAY_ABORT("Surface frame IDs exhausted");
        if (_state->NextId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed)) break;
    }
    return id;
}

bool SurfacePacer::IsLowLatencySupported() const noexcept {
    return _state && _state->Supported && _state->NextId.load(std::memory_order_relaxed) != 0;
}

LowLatencySessionState SurfacePacer::GetLowLatencyState() const noexcept {
    if (!_state) return LatencyState::Disabled;
    std::lock_guard lock(_state->Mutex);
    _state->Lost();
    return _state->Status;
}

LowLatencyMode SurfacePacer::GetEffectiveLowLatencyMode() const noexcept {
    if (!_state) return LowLatencyMode::Disabled;
    std::lock_guard lock(_state->Mutex);
    return !_state->Lost() && _state->Status == LatencyState::Active ? _state->Effective : LowLatencyMode::Disabled;
}

void SurfacePacer::SetMarker(uint64_t frameId, gpu::LatencyMarker marker) const noexcept {
    if (_state) _state->Mark(frameId, marker);
}

size_t SurfacePacer::QueryTimings(std::span<gpu::LatencyTimingSample> out) const noexcept {
    size_t count{};
    if (_state && !out.empty()) _state->WithTelemetry([&] {
#ifdef RADRAY_ENABLE_D3D12
        if (_state->Dx) count = _state->Dx->GetLatencyTimings(out);
#endif
#ifdef RADRAY_ENABLE_VULKAN
        if (_state->Chain) count = _state->Chain->GetLatencyTimings(out);
#endif
    });
    return std::min(count, out.size());
}

std::optional<gpu::LatencyTimingSample> SurfacePacer::QueryTiming(uint64_t frameId) const noexcept {
    if (!frameId) return std::nullopt;
    array<gpu::LatencyTimingSample, 64> samples;
    for (const auto& sample : std::span{samples}.first(QueryTimings(samples))) {
        if (sample.FrameId == frameId) return sample;
    }
    return std::nullopt;
}

SurfacePacingStatus SurfacePacer::Wait(const SurfacePacingConfig& config, uint64_t frameId) const noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePacer.Wait");
    using Result = SurfacePacingStatus;
    if (!_state) return Result::Skipped;
    auto& s = *_state;
    const auto deadline = config.WaitTimeoutMs ? std::optional{FrameWaitDeadline(config.WaitTimeoutMs)} : std::nullopt;
    std::unique_lock lock(s.Mutex);
    const auto ready = [&] { return s.Closed || s.Hidden || (!s.Waiting && !s.InFrame); };
    if (!ready() && (!deadline || !s.Changed.wait_until(lock, *deadline, ready))) return Result::TimedOut;
    if (s.Closed) return Result::Skipped;
    if (s.Lost()) return Result::DeviceLost;
    if (!ValidatePacing(config, s.Vulkan, frameId)) return Result::Unsupported;
    const bool reflex = config.LowLatency.Mode != LowLatencyMode::Disabled;
    if (s.Hidden) {
        if (!s.Waiting) s.Status = reflex ? LatencyState::Suspended : LatencyState::Disabled;
        return Result::Skipped;
    }
    if (reflex && frameId < s.LogicalFrame) return Result::Unsupported;
    if (reflex) s.LogicalFrame = frameId;
    s.Waiting = true;
    auto finish = MakeScopeGuard([&] {
        s.Waiting = false;
        s.Changed.notify_all();
    });
    const auto generation = s.GenerationId;
    auto pacing = config;
    if (!reflex) {
        if (s.Status != LatencyState::Disabled || s.AppliedMode) {
            if (!s.Deactivate(lock, LatencyState::Disabled)) return Result::Unsupported;
            if (s.Lost()) return Result::DeviceLost;
        }
    } else if (s.Status == LatencyState::Active) {
        if (!s.Activate(lock, config.LowLatency)) {
            if (s.Lost()) return Result::DeviceLost;
            if (s.Closed || s.Hidden) return Result::Skipped;
            s.RejectedMode = config.LowLatency.GetSleepMode();
            if (!s.Deactivate(lock, LatencyState::Fallback)) return Result::Unsupported;
            return s.Lost() ? Result::DeviceLost : Result::Skipped;
        }
        if (s.Occluded) return Result::Skipped;
        if (s.CompletedSleep == frameId) return Result::Ready;
        if (s.FailedSleep == frameId) return Result::Unsupported;
        const auto budget = RemainingTimeoutNs(deadline);
        if (deadline && !budget) return Result::TimedOut;
        lock.unlock();
        const auto code = s.Sleep(frameId, budget);
        lock.lock();
        if (code == Code::DeviceLost) s.Status = LatencyState::DeviceLost;
        if (s.Lost()) return Result::DeviceLost;
        if (code == Code::OutOfDate || code == Code::SurfaceLost) s.LastWaitCode = code;
        const auto result = PacingStatus(code);
        if (result == Result::Ready) s.CompletedSleep = frameId;
        if (result == Result::Unsupported) s.FailedSleep = frameId;
        return s.Closed || s.Hidden ? Result::Skipped : result;
    } else if (s.Status == LatencyState::Fallback) {
        pacing = FallbackPacing(config);
    } else {
        s.Status = LatencyState::PendingSwapChain;
        return Result::Skipped;
    }
    if (s.Occluded) return Result::Skipped;
    if (!ShouldPace(pacing)) return Result::Ready;
    if (!s.CanPace) return reflex ? Result::Skipped : Result::Ready;
    if (s.LastWaitCode != Code::Ok && s.LastWaitCode != Code::Suboptimal) return PacingStatus(s.LastWaitCode);
    lock.unlock();
    const auto code = s.Admit(pacing.MaxFrameLatency, deadline);
    lock.lock();
    if (code == Code::DeviceLost) s.Status = LatencyState::DeviceLost;
    if (s.Lost()) return Result::DeviceLost;
    if (generation != s.GenerationId || s.Closed) return Result::Skipped;
    if (code != Code::NotReady && code != Code::Ok) s.LastWaitCode = code;
    return s.Hidden ? Result::Skipped : PacingStatus(code);
}

class SurfacePresenter::State {
public:
    using DefaultBackBufferView = detail::surface_presenter::DefaultBackBufferView;
    using Generation = detail::surface_presenter::Generation;
#ifdef RADRAY_ENABLE_D3D12
    using D3D12ChainState = detail::surface_presenter::D3D12ChainState;
#endif
#ifdef RADRAY_ENABLE_VULKAN
    using VulkanChainState = detail::surface_presenter::VulkanChainState;
#endif

    struct LowLatencyFailure {
        SurfaceFrameRequest Request;
        // 缺少扩展或无法建链时，所有睡眠模式共用此次失败。
        std::optional<gpu::LatencySleepMode> RejectedMode;
    };

    State(DeviceContext& device, FrameScheduler& scheduler, const gpu::NativeSurfaceHandle& surface)
        : Device(device), Scheduler(scheduler), Surface(surface), Vulkan(device.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan),
          SlotUses(scheduler.GetSlotCount()), AcquireValues(Vulkan ? scheduler.GetSlotCount() : 0) {}

    DeviceContext& Device;
    FrameScheduler& Scheduler;
    const gpu::NativeSurfaceHandle Surface;
    const bool Vulkan;
    gpu::FenceSignalDescriptor RenderCompletion{};
    vector<std::optional<uint64_t>> SlotUses;
    vector<unique_ptr<gpu::TextureView>> Views;
    vector<DefaultBackBufferView> DefaultViews;
    SurfaceFrameRequest Applied{};
    std::optional<gpu::HdrMetadataDescriptor> DisplayMetadata;
    std::optional<LowLatencyFailure> UnsupportedReflex;
    bool AppliedLowLatency{};
    uint64_t AcquiredLatencyId{}, LastPresentedFrameId{};
    uint32_t PendingWidth{}, PendingHeight{}, StableFrames{};
    bool MustReplace{}, ResizeRequired{}, SurfaceLost{}, Suboptimal{}, SuboptimalAcknowledged{}, FrameSuboptimal{};
    Nullable<SurfaceFrame*> Token{nullptr};
    Nullable<FrameSlot*> Slot{nullptr};
    bool Submitted{};
    RDGBackBufferImportDescriptor Import{};

    shared_ptr<SurfacePacer::SharedState> Pacing{make_shared<SurfacePacer::SharedState>(Device.GetDevice())};
    Generation Active;
    vector<Generation> Retired;
    vector<uint8_t> PresentedImages;
    uint64_t LastSubmittedValue{}, SuccessorProof{};
    vector<unique_ptr<gpu::VulkanBinarySemaphore>> AcquireSemaphores;
    vector<uint64_t> AcquireValues;
    size_t AcquireIndex{};
    uint32_t ImageIndex{};
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t BackBufferViewHits{}, BackBufferViewMisses{}, BackBufferViewCreates{}, AcquireSemaphoreCreates{};
#endif

    Code SelectAcquireSemaphore(const std::optional<Clock::time_point>& deadline) noexcept;
    void CollectRetired() noexcept;
    void RetireChain(bool hasSuccessor) noexcept;
    bool AllocateSemaphores(vector<unique_ptr<gpu::VulkanBinarySemaphore>>& result, uint32_t count) noexcept;
    Code Replace(gpu::SwapChainDescriptor desc, bool usePresentWait, bool allowResize, bool surfaceLost) noexcept;
    void LogConfiguration() const noexcept;
    gpu::SwapChainAcquireResult Acquire(const std::optional<Clock::time_point>& deadline) noexcept;
    gpu::SwapChainPresentResult Present() noexcept;
    void Cancel() noexcept;

    std::optional<gpu::FenceSignalDescriptor> ReserveCompletion(uint64_t frameId) noexcept {
        return Scheduler.ReserveFrameCompletion(frameId);
    }

    gpu::SwapChainDescriptor Describe(const SurfaceFrameRequest& request, bool lowLatency) noexcept {
        gpu::SwapChainDescriptor desc{
            .PresentQueue = &Device.GetQueue(),
            .Surface = Surface,
            .Width = request.Width,
            .Height = request.Height,
            .BackBufferCount = request.BackBufferCount,
            .Format = request.Format,
            .Vsync = request.Pacing.Vsync,
            .HdrMetadata = request.HdrMetadata,
        };
        if (Vulkan)
            desc.Vulkan = gpu::VulkanSwapChainDescriptor{.Scaling = request.Scaling, .GravityX = request.GravityX, .GravityY = request.GravityY, .AllowTearing = request.AllowTearing, .EnableLowLatency = lowLatency};
        else
            desc.D3D12 = gpu::D3D12SwapChainDescriptor{
                .AllowTearing = true,
                .FrameLatencyWaitable = ShouldPace(request.Pacing),
                .MaxFrameLatency = request.Pacing.MaxFrameLatency,
                .Scaling = request.Scaling,
            };
        return desc;
    }

    void DrainRendering() noexcept {
        RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.DrainRendering");
        if (Device.GetDevice().IsDeviceLost()) Scheduler.DrainSubmittedCommands();
        for (uint32_t i = 0; i < SlotUses.size(); ++i) {
            if (SlotUses[i]) Scheduler.DrainSubmission(i, *SlotUses[i]);
            SlotUses[i].reset();
        }
        if (auto completion = Scheduler.EnsureSubmissionFence();
            completion && !Device.GetDevice().IsDeviceLost() && LastSubmittedValue && completion->GetCompletedValue() < LastSubmittedValue)
            completion->Wait(LastSubmittedValue);
        CollectRetired();
        DefaultViews.clear();
        Views.clear();
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Entries", int64_t{0});
    }

    Code Configure(const SurfaceFrameRequest& request, bool force) noexcept {
        const auto config = request.Pacing.LowLatency;
        std::unique_lock lock(Pacing->Mutex);
        if (Pacing->Lost()) return Code::DeviceLost;
        if (Pacing->RejectedMode) {
            UnsupportedReflex = LowLatencyFailure{Applied, Pacing->RejectedMode};
            Pacing->RejectedMode.reset();
        }
        if (config.Mode == LowLatencyMode::Disabled) {
            if (Pacing->Status != LatencyState::Disabled || Pacing->AppliedMode) {
                if (!Pacing->Deactivate(lock, LatencyState::Disabled)) return Code::Error;
                if (Pacing->Lost()) return Code::DeviceLost;
            }
            UnsupportedReflex.reset();
            lock.unlock();
            return ConfigureChain(request, force);
        }
        auto desired = request;
        desired.Pacing.LatencyPacing = SurfaceLatencyPacing::Disabled;
        const auto mode = config.GetSleepMode();
        const bool rejected = UnsupportedReflex && SameConfiguration(desired, UnsupportedReflex->Request) &&
                              (!UnsupportedReflex->RejectedMode || *UnsupportedReflex->RejectedMode == mode);
        if (Pacing->Supported && (force || !rejected)) {
            lock.unlock();
            const auto status = ConfigureChain(desired, force, true);
            lock.lock();
            if (status == Code::Ok) {
                if (Pacing->Activate(lock, config)) {
                    UnsupportedReflex.reset();
                    return Code::Ok;
                }
                UnsupportedReflex = LowLatencyFailure{desired, mode};
            } else if (status == Code::Unsupported) {
                UnsupportedReflex = LowLatencyFailure{desired, std::nullopt};
            } else {
                // A failed DXGI replacement can leave no live window target.
                if (!Vulkan && !Active.Chain && !Pacing->Deactivate(lock, LatencyState::PendingSwapChain)) return Code::Error;
                return status;
            }
        }
        if ((Pacing->Status != LatencyState::Fallback || Pacing->AppliedMode) && !Pacing->Deactivate(lock, LatencyState::Fallback)) return Code::Error;
        if (Pacing->Lost()) return Code::DeviceLost;
        lock.unlock();
        desired.Pacing = FallbackPacing(request.Pacing);
        return ConfigureChain(desired, force);
    }

    Code ConfigureChain(const SurfaceFrameRequest& request, bool force, bool lowLatency = false) noexcept {
        auto desired = request;
        const bool settling = Active.Chain && !force && !ResizeRequired && StableFrames < (request.ResizeSettleFrames ? request.ResizeSettleFrames : Vulkan ? 3u
                                                                                                                                                            : 1u) &&
                              request.Scaling != gpu::SwapChainScaling::OneToOne && (request.Width != Applied.Width || request.Height != Applied.Height);
        if (settling) {
            desired.Width = Applied.Width;
            desired.Height = Applied.Height;
        }
        const bool tearingChanged = !Vulkan && Applied.AllowTearing != desired.AllowTearing;
        if (tearingChanged) Applied.AllowTearing = desired.AllowTearing;
        const bool latencyChanged = lowLatency != AppliedLowLatency;
        const bool rebuildForLatency = Vulkan && latencyChanged;
        const bool sameConfig = Active.Chain && !rebuildForLatency && SameConfiguration(desired, Applied);
        if (sameConfig && !force && !ResizeRequired && (settling || !Suboptimal || SuboptimalAcknowledged)) {
            AppliedLowLatency = lowLatency;
            if (tearingChanged || latencyChanged) LogConfiguration();
            return Code::Ok;
        }
        RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Configure");
        const bool checkingSuboptimal = sameConfig && !force && !ResizeRequired && !settling && Suboptimal;
        const bool usePresentWait = ShouldPace(desired.Pacing);
        const auto desc = Describe(desired, lowLatency);
        Code status = Code::OutOfDate;
        bool replaced = false;
        if (Active.Chain && !force && !ResizeRequired && !rebuildForLatency) {
#ifdef RADRAY_ENABLE_D3D12
            if (auto* dx = std::get_if<D3D12ChainState>(&Active.Native)) status = dx->Update(desc);
#endif
#ifdef RADRAY_ENABLE_VULKAN
            if (auto* vk = std::get_if<VulkanChainState>(&Active.Native)) {
                const bool reset = vk->UsePresentWait != usePresentWait || Applied.Pacing.Vsync != desired.Pacing.Vsync;
                status = vk->Update(desc, usePresentWait, settling);
                if (status == Code::Ok && reset) {
                    std::lock_guard lock(Pacing->Mutex);
                    Pacing->SuccessfulIds.Clear();
                    Pacing->CanPace = usePresentWait && (vk->Native->Config.Wait2 || vk->Native->Device->PresentWait);
                }
            }
#endif
        }
        if (status == Code::OutOfDate) {
            DrainRendering();
            status = Replace(desc, usePresentWait, !force, SurfaceLost);
            replaced = true;
        }
        if (status == Code::Ok) {
            Applied = desired;
            AppliedLowLatency = lowLatency;
            if (settling) {
                const auto [width, height] = Active.GetExtent();
                Applied.Width = width;
                Applied.Height = height;
            }
            // 同配置经 Resolve 确认无需重建时，抑制后续相同 SUBOPTIMAL 帧重复触发全量 surface 查询。
            SuboptimalAcknowledged = Vulkan && checkingSuboptimal && !replaced;
            MustReplace = ResizeRequired = Suboptimal = SurfaceLost = false;
            LogConfiguration();
        } else if (Active.Chain) {
            Suboptimal = true;
            SuboptimalAcknowledged = false;
        }
        return status;
    }

    static Nullable<gpu::TextureView*> ResolveView(Nullable<void*> context, const gpu::TextureViewDescriptor& desc) noexcept {
        auto& self = *static_cast<State*>(context.Get());
        if (self.ImageIndex < self.DefaultViews.size()) {
            const auto& fast = self.DefaultViews[self.ImageIndex];
            if (fast.View && fast.Target == desc.Target && fast.Desc.Range == desc.Range &&
                fast.Desc.Dim == desc.Dim && fast.Desc.Format == desc.Format && fast.Desc.Usage == desc.Usage && fast.Desc.PixelLocalLayout == desc.PixelLocalLayout) {
                RADRAY_PROFILE_COUNTER_INC(self.BackBufferViewHits);
                RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Hits", static_cast<int64_t>(self.BackBufferViewHits));
                return fast.View;
            }
        }
        for (const auto& owner : self.Views) {
            const auto d = owner->GetDesc();
            if (d.Target == desc.Target && d.Range == desc.Range && d.Dim == desc.Dim && d.Format == desc.Format && d.Usage == desc.Usage && d.PixelLocalLayout == desc.PixelLocalLayout) {
                if (self.ImageIndex < self.DefaultViews.size() && !self.DefaultViews[self.ImageIndex].View)
                    self.DefaultViews[self.ImageIndex] = {desc.Target, owner.get(), desc};
                RADRAY_PROFILE_COUNTER_INC(self.BackBufferViewHits);
                RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Hits", static_cast<int64_t>(self.BackBufferViewHits));
                return owner.get();
            }
        }
        auto view = self.Device.GetDevice().CreateTextureView(desc);
        RADRAY_PROFILE_COUNTER_INC(self.BackBufferViewMisses);
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Misses", static_cast<int64_t>(self.BackBufferViewMisses));
        if (!view) return nullptr;
        self.Views.push_back(view.Release());
        auto* raw = self.Views.back().get();
        RADRAY_PROFILE_COUNTER_INC(self.BackBufferViewCreates);
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Creates", static_cast<int64_t>(self.BackBufferViewCreates));
        RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.Views.Entries", static_cast<int64_t>(self.Views.size()));
        if (self.ImageIndex < self.DefaultViews.size() && !self.DefaultViews[self.ImageIndex].View)
            self.DefaultViews[self.ImageIndex] = {desc.Target, raw, desc};
        return raw;
    }

    static void OnSubmitted(Nullable<void*> context, uint64_t slot) noexcept {
        auto& self = *static_cast<State*>(context.Get());
        if (!self.Token || self.Submitted || self.Slot->GetIndex() != slot)
            RADRAY_ABORT("SurfacePresenter: submission does not match the acquired frame");
        self.Submitted = true;
        self.LastSubmittedValue = self.RenderCompletion.Value;
        if (self.Vulkan) {
            self.AcquireValues[self.AcquireIndex] = self.RenderCompletion.Value;
            if (!self.Retired.empty() && self.PresentedImages[self.ImageIndex] && !self.SuccessorProof)
                self.SuccessorProof = self.RenderCompletion.Value;
        }
        self.SlotUses[slot] = self.Import.AcquiredFrameId;
        self.Scheduler.RegisterSurfaceSubmission(*self.Slot, self.RenderCompletion);
    }

    void Observe(Code code) noexcept {
        if (code == Code::DeviceLost) {
            std::lock_guard lock(Pacing->Mutex);
            Pacing->Status = LatencyState::DeviceLost;
        }
        if (code == Code::Suboptimal) Suboptimal = true;
        if (code == Code::SurfaceLost) {
            SurfaceLost = true;
            SuboptimalAcknowledged = false;
        }
        if (code == Code::OutOfDate && !Vulkan) {
            ResizeRequired = true;
            SuboptimalAcknowledged = false;
        } else if (code == Code::OutOfDate || code == Code::SurfaceLost || code == Code::Error) {
            MustReplace = true;
            SuboptimalAcknowledged = false;
        }
    }
};

void SurfacePresenter::State::LogConfiguration() const noexcept {
#ifdef RADRAY_ENABLE_D3D12
    if (auto* dx = std::get_if<D3D12ChainState>(&Active.Native)) {
        const auto& chain = *dx->Native;
        const auto& desc = chain.Desc;
        const bool waitable = chain.FrameLatencyEvent != nullptr;
        const char* wait = AppliedLowLatency ? "nvapi" : waitable ? "dxgi-waitable"
                                                                  : "off";
        RADRAY_INFO_LOG("SurfacePresenter: backend=D3D12 pacing={} vsync={} syncInterval={} allowTearing={} wait={} queueLimit={} requestedBuffers={} buffers={}",
                        EnumName(Applied.Pacing.LatencyPacing), desc.Vsync, desc.Vsync ? 1 : 0,
                        !desc.Vsync && Applied.AllowTearing && desc.D3D12->AllowTearing, wait,
                        waitable ? desc.D3D12->MaxFrameLatency : 0, Applied.BackBufferCount, chain.GetBackBufferCount());
    }
#endif
#ifdef RADRAY_ENABLE_VULKAN
    if (auto* vk = std::get_if<VulkanChainState>(&Active.Native)) {
        const auto& chain = *vk->Native;
        const bool canWait = chain.Config.Wait2 || chain.Device->PresentWait;
        const char* wait = "off";
        if (vk->UsePresentWait)
            wait = chain.Config.Wait2 ? "vulkan-present-wait2" : chain.Device->PresentWait ? "vulkan-present-wait"
                                                                                           : "unavailable";
        if (chain.Config.LowLatency) wait = "vk-nv-low-latency2";
        RADRAY_INFO_LOG("SurfacePresenter: backend=Vulkan pacing={} vsync={} mode={} wait={} queueLimit={} requestedBuffers={} buffers={}",
                        EnumName(Applied.Pacing.LatencyPacing), chain.Desc.Vsync, EnumName(chain.Mode), wait,
                        vk->UsePresentWait && canWait ? Applied.Pacing.MaxFrameLatency : 0, Applied.BackBufferCount, chain.GetBackBufferCount());
    }
#endif
}

Code SurfacePresenter::State::SelectAcquireSemaphore(const std::optional<Clock::time_point>& deadline) noexcept {
    const auto it = std::min_element(AcquireValues.begin(), AcquireValues.end());
    AcquireIndex = static_cast<size_t>(it - AcquireValues.begin());
    if (*it == 0) return Code::Ok;
    auto completion = Scheduler.EnsureSubmissionFence();
    if (!completion) return Device.GetDevice().IsDeviceLost() ? Code::DeviceLost : Code::Error;
    if (completion->GetCompletedValue() >= *it) return Code::Ok;
    const auto ready = completion->WaitForStatus(*it, RemainingTimeoutNs(deadline));
    if (ready == gpu::FenceStatus::DeviceLost) return Code::DeviceLost;
    return ready == gpu::FenceStatus::Completed ? Code::Ok : Code::NotReady;
}

void SurfacePresenter::State::CollectRetired() noexcept {
    if (!SuccessorProof) return;
    auto completion = Scheduler.EnsureSubmissionFence();
    if (completion && completion->GetCompletedValue() >= SuccessorProof) {
        Retired.clear();
        SuccessorProof = 0;
    }
}

void SurfacePresenter::State::RetireChain(bool hasSuccessor) noexcept {
#ifdef RADRAY_ENABLE_VULKAN
    const auto* vk = std::get_if<VulkanChainState>(&Active.Native);
    if (hasSuccessor && vk && vk->NeedsSuccessorProof()) {
        // 后继链已呈现的图像被再次取得并消费 acquire 信号后，旧链的呈现资源才能释放。
        Retired.push_back(std::move(Active));
        Active = {};
        return;
    }
#endif
    Active.Drain();
    Active = {};
    if (!hasSuccessor) {
        for (auto& generation : Retired) generation.Drain();
        Retired.clear();
        SuccessorProof = 0;
    }
}

bool SurfacePresenter::State::AllocateSemaphores(vector<unique_ptr<gpu::VulkanBinarySemaphore>>& result, uint32_t count) noexcept {
    const auto extension = Device.GetDevice().GetExtension<gpu::VulkanExtension>();
    if (!extension) return false;
    vector<unique_ptr<gpu::VulkanBinarySemaphore>> semaphores;
    semaphores.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto semaphore = extension->CreateBinarySemaphore();
        if (!semaphore) return false;
        semaphores.push_back(semaphore.Release());
    }
    result = std::move(semaphores);
    RADRAY_PROFILE_COUNTER_ADD(AcquireSemaphoreCreates, count);
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.AcquireSemaphores.Creates", static_cast<int64_t>(AcquireSemaphoreCreates));
    RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.AcquireSemaphores.Count", static_cast<int64_t>(result.size()));
    return true;
}

Code SurfacePresenter::State::Replace(gpu::SwapChainDescriptor desc, [[maybe_unused]] bool usePresentWait, [[maybe_unused]] bool allowResize, bool surfaceLost) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Replace");
    if (Device.GetDevice().IsDeviceLost()) return Code::DeviceLost;
    // 清除包装前先检查整组图像。拒绝换链时外部仍可使用原有视图。
    if (Active.Chain && !gpu::detail::ReleaseValidationSwapChainBackBuffers(Active.Chain.get(), "Replace swap chain buffers"))
        return Code::InvalidArgument;
#ifdef RADRAY_ENABLE_D3D12
    if (auto* dx = std::get_if<D3D12ChainState>(&Active.Native); allowResize && dx) {
        dx->Drain();
        const auto resized = dx->Resize(desc);
        if (resized != Code::OutOfDate) {
            if (resized == Code::Ok) DefaultViews.assign(Active.Chain->GetBackBufferCount(), {});
            return resized;
        }
    }
#endif
    // vkCreateSwapchainKHR retires oldSwapchain even on failure. NVAPI only
    // references the D3D12 device and stays configured through replacement.
    if (!Pacing->Detach(Vulkan && desc.Vulkan->EnableLowLatency)) return Code::Error;
    if (Device.GetDevice().IsDeviceLost()) return Code::DeviceLost;
    if (Vulkan && !surfaceLost)
        desc.Vulkan->OldSwapChain = Active.Chain.get();
    else
        RetireChain(false);
    auto ext = Device.GetDevice().GetExtension<gpu::SwapChainExtension>();
    if (!ext) return Device.GetDevice().IsDeviceLost() ? Code::DeviceLost : Code::Unsupported;
    auto created = ext->CreateSwapChain(desc);
    // 原生建链失败也可能已退役旧链。
    RetireChain(static_cast<bool>(created.Value) && Vulkan && !surfaceLost);
    if (!created.Value) return created.Status;
    Active.Chain = created.Value.Release();
    auto native = gpu::detail::UnwrapValidationObject(Active.Chain.get());
    auto completion = Scheduler.EnsureSubmissionFence();
#ifdef RADRAY_ENABLE_D3D12
    if (!Vulkan && completion) {
        auto* dx = dynamic_cast<gpu::d3d12::SwapChainD3D12*>(native.Get());
        auto fence = Device.GetDevice().CreateFence();
        if (dx && fence) {
            // InFrame excludes waiters until the new handle is published; Shutdown drains them before release.
            Pacing->Event = dx->FrameLatencyEvent;
            Pacing->CanPace = dx->FrameLatencyEvent != nullptr;
            Active.Native.emplace<D3D12ChainState>(dx, &Device.GetQueue(), fence.Release());
            DefaultViews.assign(Active.Chain->GetBackBufferCount(), {});
            return Code::Ok;
        }
    }
#endif
#ifdef RADRAY_ENABLE_VULKAN
    if (Vulkan && completion) {
        auto* vk = dynamic_cast<gpu::vulkan::SwapChainVulkan*>(native.Get());
        if (!AcquireSemaphores.empty()) RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.AcquireSemaphores.Reuses", static_cast<int64_t>(AcquireSemaphores.size()));
        if (vk && (!AcquireSemaphores.empty() || AllocateSemaphores(AcquireSemaphores, static_cast<uint32_t>(AcquireValues.size())))) {
            auto& state = Active.Native.emplace<VulkanChainState>(vk);
            state.UsePresentWait = usePresentWait;
            if (state.CreateReleaseSemaphores(Device.GetDevice())) {
                const auto count = Active.Chain->GetBackBufferCount();
                RADRAY_PROFILE_PLOT("RadRay.SurfacePresenter.ReleaseSemaphores.Count", static_cast<int64_t>(state.ReleaseSemaphores.size()));
                std::lock_guard lock(Pacing->Mutex);
                Pacing->Chain = vk;
                Pacing->CanPace = usePresentWait && (vk->Config.Wait2 || vk->Device->PresentWait);
                PresentedImages.assign(count, 0);
                DefaultViews.assign(count, {});
                return Code::Ok;
            }
        }
    }
#endif
    RetireChain(false);
    return Device.GetDevice().IsDeviceLost() ? Code::DeviceLost : Code::Error;
}

gpu::SwapChainAcquireResult SurfacePresenter::State::Acquire(const std::optional<Clock::time_point>& deadline) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Acquire");
    CollectRetired();
    Nullable<gpu::VulkanBinarySemaphore*> acquire{nullptr};
    std::optional<uint64_t> timeoutNs;
    if (Vulkan) {
        const auto ready = SelectAcquireSemaphore(deadline);
        if (ready != Code::Ok) return {.Status = ready};
        acquire = AcquireSemaphores[AcquireIndex].get();
        timeoutNs = RemainingTimeoutNs(deadline);
    }
    const auto image = Active.Chain->Acquire({.VulkanAcquireSemaphore = acquire, .TimeoutNs = timeoutNs});
    if (image.Status != Code::Ok && image.Status != Code::Suboptimal) return image;
    ImageIndex = image.BackBufferIndex;
    const auto backBufferCount = Active.Chain->GetBackBufferCount();
    if (!image.BackBuffer || ImageIndex >= backBufferCount) RADRAY_ABORT("Invalid acquired back buffer");
    if (DefaultViews.size() < backBufferCount) DefaultViews.assign(backBufferCount, {});
    RenderCompletion = {};
    Import = {
        .Target = image.BackBuffer.Get(),
        .VulkanAcquireSemaphore = acquire,
        .AcquiredFrameId = Scheduler.GetNextFrameId(),
        .ViewCacheContext = this,
        .ResolveCachedView = ResolveView,
        .SubmissionContext = this,
        .OnSubmitted = OnSubmitted,
    };
#ifdef RADRAY_ENABLE_VULKAN
    if (auto* vk = std::get_if<VulkanChainState>(&Active.Native))
        Import.VulkanReleaseSemaphore = vk->ReleaseSemaphores[ImageIndex].Owner.get();
#endif
    Slot = nullptr;
    Submitted = false;
    return image;
}

gpu::SwapChainPresentResult SurfacePresenter::State::Present() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Present");
    const auto present = [&](auto&& native) {
        if (!AppliedLowLatency) return native();
        Pacing->Mark(AcquiredLatencyId, gpu::LatencyMarker::PresentStart);
        const auto result = native();
        Pacing->Mark(AcquiredLatencyId, gpu::LatencyMarker::PresentEnd);
        return result;
    };
#ifdef RADRAY_ENABLE_VULKAN
    if (auto* vk = std::get_if<VulkanChainState>(&Active.Native)) {
        const auto previous = vk->LastId;
        uint64_t presentId{};
        VkFence fence{};
        const auto prepared = vk->PreparePresent(AcquiredLatencyId, presentId, fence);
        if (prepared.Status != Code::Ok) return prepared;
        const auto result = present([&] { return vk->Native->PresentNative(vk->ReleaseSemaphores[ImageIndex].Native, presentId, fence); });
        vk->FinishPresent(result, presentId, fence);
        if (vk->UsePresentWait && previous != vk->LastId && (result.Status == Code::Ok || result.Status == Code::Suboptimal)) {
            std::lock_guard lock(Pacing->Mutex);
            Pacing->SuccessfulIds.PushBack(vk->LastId);
        }
        if (result.Status == Code::Ok || result.Status == Code::Suboptimal) PresentedImages[ImageIndex] = 1;
        return result;
    }
#endif
#ifdef RADRAY_ENABLE_D3D12
    if (auto* dx = std::get_if<D3D12ChainState>(&Active.Native)) {
        // 取帧时已经等待准入。DO_NOT_WAIT 会在队列繁忙时拒绝已渲染的帧。
        const gpu::SwapChainPresentDescriptor desc{.D3D12 = gpu::D3D12PresentOptions{.AllowTearing = !Applied.Pacing.Vsync && Applied.AllowTearing}};
        const auto result = dx->FinishPresent(present([&] { return Active.Chain->Present(desc); }));
        Pacing->Occluded = dx->Occluded;
        if (ConsumesAdmission(result)) Pacing->TokenHeld = false;
        return result;
    }
#endif
    return {.Status = Code::Unsupported};
}

void SurfacePresenter::State::Cancel() noexcept {
#ifdef RADRAY_ENABLE_VULKAN
    if (Vulkan && !Device.GetDevice().IsDeviceLost()) {
        // 取图操作可能尚未完成。渲染提交后须消费对应的 release 信号量。
        const gpu::VulkanBinarySemaphoreWaitDescriptor wait{
            Submitted ? Import.VulkanReleaseSemaphore.Get() : AcquireSemaphores[AcquireIndex].get(), gpu::PipelineStage::AllCommands};
        const auto signal = Scheduler.ReserveStandaloneCompletion();
        if (!signal) {
            if (!Device.GetDevice().IsDeviceLost()) RADRAY_ABORT("Failed to reserve surface cancellation fence");
            return;
        }
        const auto extension = Device.GetDevice().GetExtension<gpu::VulkanExtension>();
        if (extension && extension->Submit(&Device.GetQueue(), {.SignalFences = {&*signal, 1}}, {.WaitSemaphores = {&wait, 1}}))
            signal->Target->Wait(signal->Value);
        else if (!Device.GetDevice().IsDeviceLost())
            RADRAY_ABORT("Failed to consume acquired surface semaphore");
        if (PresentedImages[ImageIndex] && !Retired.empty()) {
            Retired.clear();
            SuccessorProof = 0;
        }
    }
    if (auto* vk = std::get_if<VulkanChainState>(&Active.Native); vk && !vk->Native->ReleaseAcquiredImage()) MustReplace = true;
#endif
}

SurfaceFrame::SurfaceFrame(SurfacePresenter& owner) noexcept : _owner(&owner) { owner._state->Token = this; }
SurfaceFrame::~SurfaceFrame() noexcept {
    if (_owner) _owner->AbortFrame(std::move(*this));
}
SurfaceFrame::SurfaceFrame(SurfaceFrame&& other) noexcept { *this = std::move(other); }
SurfaceFrame& SurfaceFrame::operator=(SurfaceFrame&& other) noexcept {
    if (this != &other) {
        if (_owner) _owner->AbortFrame(std::move(*this));
        _owner = std::exchange(other._owner, nullptr);
        if (_owner) _owner->_state->Token = this;
    }
    return *this;
}

bool SurfaceFrame::HasImage() const noexcept { return static_cast<bool>(_owner); }
Nullable<gpu::Texture*> SurfaceFrame::GetTexture() const noexcept { return _owner ? _owner->_state->Import.Target : nullptr; }
uint32_t SurfaceFrame::GetWidth() const noexcept { return _owner ? GetTexture()->GetDesc().Width : 0; }
uint32_t SurfaceFrame::GetHeight() const noexcept { return _owner ? GetTexture()->GetDesc().Height : 0; }
gpu::TextureFormat SurfaceFrame::GetFormat() const noexcept { return _owner ? GetTexture()->GetDesc().Format : gpu::TextureFormat::UNKNOWN; }

RDGTextureHandle SurfaceFrame::ImportToGraph(RDGBuilder& graph, gpu::TextureSyncState initialState) {
    if (!_owner) RADRAY_ABORT("SurfaceFrame: empty token");
    auto& state = *_owner->_state;
    const auto& slot = graph.GetFrameSlot();
    if (state.Submitted || state.Scheduler.GetCurrentSlot().Get() != &slot || slot.GetFrameId() != state.Import.AcquiredFrameId)
        RADRAY_ABORT("SurfaceFrame: import into the bound scheduler's acquired slot");
    const auto completion = state.ReserveCompletion(slot.GetFrameId());
    if (!completion) RADRAY_ABORT("SurfaceFrame: submission completion fence unavailable");
    state.RenderCompletion = *completion;
    state.Slot = state.Scheduler.GetCurrentSlot();
    graph.AddSignalFence(state.RenderCompletion.Target, state.RenderCompletion.Value);
    auto desc = state.Import;
    desc.InitialState = initialState;
    return graph.ImportBackBuffer(desc);
}

SurfacePresenter::SurfacePresenter(unique_ptr<State> state) noexcept : _state(std::move(state)) {}
SurfacePresenter::~SurfacePresenter() noexcept { Shutdown(); }

Nullable<unique_ptr<SurfacePresenter>> SurfacePresenter::Create(DeviceContext& device, FrameScheduler& scheduler, const gpu::NativeSurfaceHandle& surface) {
    if (!surface.IsValid() || !device.IsValid() || &scheduler.GetDeviceContext() != &device) return nullptr;
    return unique_ptr<SurfacePresenter>{new SurfacePresenter{make_unique<State>(device, scheduler, surface)}};
}

SurfacePacer SurfacePresenter::GetPacer() const noexcept { return _state ? SurfacePacer{_state->Pacing} : SurfacePacer{}; }

SurfaceAcquireResult SurfacePresenter::AcquireFrame(const SurfaceFrameRequest& requested, uint64_t frameId) noexcept {
    if (!_state) return {};
    auto& state = *_state;
    auto& pacing = *state.Pacing;
    std::optional<Clock::time_point> deadline;
    const auto ensureDeadline = [&]() noexcept -> const std::optional<Clock::time_point>& {
        if (requested.Pacing.WaitTimeoutMs && !deadline) deadline = FrameWaitDeadline(requested.Pacing.WaitTimeoutMs);
        return deadline;
    };
    Code lastWait{};
    {
        std::unique_lock lock(pacing.Mutex);
        if (pacing.Lost()) return {.Status = SurfaceAcquireStatus::DeviceLost};
        if (pacing.InFrame || !requested.Width || !requested.Height) return {};
        if (!ValidateRequest(requested, state.Vulkan, frameId)) return {.Status = SurfaceAcquireStatus::Unsupported};
        if (pacing.Waiting && (!ensureDeadline() || !pacing.Changed.wait_until(lock, *deadline, [&] { return !pacing.Waiting; }))) return {};
        if (pacing.Lost()) return {.Status = SurfaceAcquireStatus::DeviceLost};
        const bool reflex = requested.Pacing.LowLatency.Mode != LowLatencyMode::Disabled;
        if (reflex && frameId < pacing.LogicalFrame) return {.Status = SurfaceAcquireStatus::Unsupported};
        state.AcquiredLatencyId = reflex ? frameId : 0;
        if (reflex) pacing.LogicalFrame = frameId;
        pacing.InFrame = true;
        pacing.Hidden = false;
        lastWait = std::exchange(pacing.LastWaitCode, Code::Ok);
    }
    auto rollback = MakeScopeGuard([&] { pacing.EndFrame(); });
    state.Observe(lastWait);
    state.FrameSuboptimal = lastWait == Code::Suboptimal;
    auto request = requested;
    if (request.ForceRecreate || state.SurfaceLost) state.DisplayMetadata.reset();
    if (request.Format == gpu::SwapChainFormat::BT2020_G2084_10BIT && !request.HdrMetadata) {
        if (!state.DisplayMetadata) state.DisplayMetadata = GetDisplayDesc().value_or(gpu::DisplayDescriptor{}).MakeHdr10Metadata(0, 0);
        request.HdrMetadata = state.DisplayMetadata;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto status = Code::Ok;
#ifdef RADRAY_ENABLE_D3D12
        if (auto* dx = std::get_if<detail::surface_presenter::D3D12ChainState>(&state.Active.Native); dx && !state.SurfaceLost) {
            status = dx->CheckDrawable(*state.Active.Chain);
            pacing.Occluded = dx->Occluded || status == Code::NotReady;
        }
#endif
        if (status == Code::Ok && attempt == 0) {
            if (state.PendingWidth != request.Width || state.PendingHeight != request.Height) {
                state.PendingWidth = request.Width;
                state.PendingHeight = request.Height;
                state.StableFrames = 0;
            }
            if (state.StableFrames < std::numeric_limits<uint32_t>::max()) ++state.StableFrames;
        }
        if (status == Code::Ok) status = state.Configure(request, request.ForceRecreate || state.MustReplace);
        if (status == Code::Ok && ShouldPace(state.Applied.Pacing)) {
            RADRAY_PROFILE_SCOPE_N("RadRay.SurfacePresenter.Admit");
            status = pacing.Admit(state.Applied.Pacing.MaxFrameLatency, ensureDeadline());
        }
        if (status == Code::Suboptimal) {
            state.FrameSuboptimal = true;
            state.Observe(status);
            status = Code::Ok;
        }
        if (status == Code::Ok) {
            if (state.Device.GetDevice().IsDeviceLost()) return {.Status = SurfaceAcquireStatus::DeviceLost};
            const auto image = state.Acquire(state.Vulkan ? ensureDeadline() : deadline);
            status = image.Status;
            if (status == Code::Ok || status == Code::Suboptimal) {
                if (status == Code::Suboptimal) state.FrameSuboptimal = true;
                state.Observe(status);
                rollback.Dismiss();
                return {.Status = SurfaceAcquireStatus::Acquired, .Frame = SurfaceFrame{*this}};
            }
        }
        state.Observe(status);
        if (!state.Vulkan || status != Code::OutOfDate || attempt != 0 || state.Surface.Type == gpu::NativeSurfaceType::Wayland)
            return {.Status = AcquireStatus(status)};
    }
    return {};
}

SurfacePresentStatus SurfacePresenter::Present(SurfaceFrame&& frame) noexcept {
    if (!_state || frame._owner.Get() != this) return SurfacePresentStatus::Skipped;
    auto& state = *_state;
    if (!state.Submitted || state.Device.GetDevice().IsDeviceLost() ||
        (state.AcquiredLatencyId && state.AcquiredLatencyId <= state.LastPresentedFrameId)) {
        AbortFrame(std::move(frame));
        return state.Device.GetDevice().IsDeviceLost() ? SurfacePresentStatus::DeviceLost : SurfacePresentStatus::Skipped;
    }
    if (state.AcquiredLatencyId) state.LastPresentedFrameId = state.AcquiredLatencyId;
    const auto result = state.Present();
    if (result.Status == Code::Ok && !state.FrameSuboptimal) {
        state.Suboptimal = false;
        state.SuboptimalAcknowledged = false;
    }
    state.FrameSuboptimal = false;
    state.Observe(result.Status);
    if (state.Vulkan && (result.Status == Code::Error || result.Status == Code::InvalidArgument)) state.Cancel();
    state.Token = nullptr;
    _state->Pacing->EndFrame();
    frame._owner = nullptr;
    if (result.Status == Code::DeviceLost || state.Device.GetDevice().IsDeviceLost()) return SurfacePresentStatus::DeviceLost;
    return result.Status == Code::Ok || result.Status == Code::Suboptimal ? SurfacePresentStatus::Presented : SurfacePresentStatus::Skipped;
}

void SurfacePresenter::AbortFrame(SurfaceFrame&& frame) noexcept {
    if (!_state || frame._owner.Get() != this) return;
    _state->Cancel();
    _state->FrameSuboptimal = false;
    _state->Token = nullptr;
    _state->Pacing->EndFrame();
    frame._owner = nullptr;
}

void SurfacePresenter::NotifyHidden() noexcept {
    if (!_state) return;
    if (_state->Token) AbortFrame(std::move(*_state->Token));
    if (!_state->Pacing->Suspend(false))
        RADRAY_ERR_LOG("Could not suspend low latency target; retaining swap chain");
    _state->StableFrames = 0;
    _state->SuboptimalAcknowledged = false;
    _state->FrameSuboptimal = false;
}

std::optional<gpu::DisplayDescriptor> SurfacePresenter::GetDisplayDesc(float whiteLevelHintNits, float peakHintNits) const noexcept {
    if (!_state) return std::nullopt;
    std::optional<gpu::DisplayDescriptor> result;
#ifdef RADRAY_PLATFORM_WINDOWS
    result = QuerySurfaceDisplay(_state->Surface);
#elif defined(RADRAY_ENABLE_VULKAN)
    if (_state->Vulkan) {
        const auto queue = gpu::detail::UnwrapValidationObject(&_state->Device.GetQueue());
        auto* vk = dynamic_cast<gpu::vulkan::QueueVulkan*>(queue.Get());
        const auto* active = std::get_if<detail::surface_presenter::VulkanChainState>(&_state->Active.Native);
        if (vk) {
            const auto hdr = gpu::vulkan::SwapChainVulkan::QueryHdrSupport(*vk->Device, _state->Surface,
                                                                           active && !_state->SurfaceLost ? active->Native : nullptr);
            if (hdr) result = gpu::DisplayDescriptor{.HdrSupported = *hdr};
        }
    }
#endif
    if (result) {
        result->Sanitize();
        if (!result->SdrWhiteLevelNits) result->SdrWhiteLevelNits = whiteLevelHintNits;
        if (!result->MaxLuminance) result->MaxLuminance = peakHintNits;
        result->Sanitize();
    }
    return result;
}

void SurfacePresenter::Shutdown() noexcept {
    if (!_state) return;
    if (_state->Token) AbortFrame(std::move(*_state->Token));
    if (!_state->Pacing->Suspend(true)) RADRAY_ABORT("Failed to retire the low latency target");
    _state->DrainRendering();
    _state->RetireChain(false);
    _state.reset();
}

}  // namespace radray
