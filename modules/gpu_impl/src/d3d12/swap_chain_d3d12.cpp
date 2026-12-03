#include "swap_chain_d3d12.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <radray/logger.h>
#include "d3d12_diagnostics.h"
#include "../swap_chain.h"

namespace radray::gpu::d3d12 {

namespace {

SwapChainStatus PresentStatus(DeviceD3D12& device, HRESULT hr) noexcept {
    if (device.MarkDeviceLost(hr, "DXGI swap chain")) return SwapChainStatus::DeviceLost;
    switch (hr) {
        case S_OK: return SwapChainStatus::Success;
        case DXGI_STATUS_OCCLUDED:
        case DXGI_ERROR_WAS_STILL_DRAWING: return SwapChainStatus::RetryLater;
        case DXGI_ERROR_ACCESS_LOST: return SwapChainStatus::SurfaceLost;
        case DXGI_ERROR_INVALID_CALL: return SwapChainStatus::RequireRecreate;
        case DXGI_ERROR_UNSUPPORTED:
        case E_NOINTERFACE: return SwapChainStatus::Unsupported;
        default: return SwapChainStatus::Error;
    }
}

template <class T>
T Quantize(float value, double scale) noexcept {
    return static_cast<T>(std::clamp(std::round(value * scale), 0.0, static_cast<double>(std::numeric_limits<T>::max())));
}

}  // namespace

DXGI_COLOR_SPACE_TYPE GetDxgiSwapChainColorSpace(SwapChainFormat format) noexcept {
    switch (format) {
        case SwapChainFormat::BT709_G10_16BIT: return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        case SwapChainFormat::BT2020_G2084_10BIT: return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        default: return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
}

DxgiPresentationMode GetDxgiPresentationMode(SwapChainFlags requested, bool supportsTearing) noexcept {
    DxgiPresentationMode mode{requested};
    if (!supportsTearing) mode.EffectiveFlags &= ~SwapChainFlags{SwapChainFlag::AllowTearing};
    const bool tears = mode.EffectiveFlags.HasFlag(SwapChainFlag::AllowTearing);
    if (tears) mode.CreateFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    if (mode.EffectiveFlags.HasFlag(SwapChainFlag::Waitable)) mode.CreateFlags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (mode.EffectiveFlags.HasFlag(SwapChainFlag::Vsync))
        mode.SyncInterval = 1;
    else
        mode.PresentFlags = tears ? DXGI_PRESENT_ALLOW_TEARING : DXGI_PRESENT_DO_NOT_WAIT;
    return mode;
}

SwapChainExtensionD3D12::SwapChainExtensionD3D12(DeviceD3D12* device) noexcept : _device(device) {}

SwapChainSurfaceSupport SwapChainExtensionD3D12::QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (!queue || !surface.IsValid()) return {.Status = SwapChainStatus::InvalidArgument};
    if (surface.Type != NativeSurfaceType::Win32 || queue->GetQueueType() != QueueType::Direct)
        return {.Status = SwapChainStatus::Unsupported};
    if (CastD3D12Object(queue)->_device != _device) return {.Status = SwapChainStatus::InvalidArgument};
    if (!IsWindow(static_cast<HWND>(const_cast<void*>(surface.Handle)))) return {.Status = SwapChainStatus::SurfaceLost};
    return {.Status = SwapChainStatus::Success, .CanPresent = true};
}

SwapChainCreateResult SwapChainExtensionD3D12::CreateSwapChain(const SwapChainDescriptor& requested) noexcept {
    if (!gpu::detail::IsSwapChainDescriptorValid(requested) || requested.BackBufferCount < 2 || requested.BackBufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS ||
        (requested.Flags.HasFlag(SwapChainFlag::Waitable) && requested.QueuedFrameCount > 16))
        return {.Status = SwapChainStatus::InvalidArgument};
    const auto support = QuerySurfaceSupport(requested.PresentQueue, requested.Surface);
    if (!support.CanPresent) return {.Status = support.Status, .NativeStatusCode = support.NativeStatusCode};
    const auto hwnd = static_cast<HWND>(const_cast<void*>(requested.Surface.Handle));
    RECT rect{};
    if (!GetClientRect(hwnd, &rect)) return {.Status = SwapChainStatus::SurfaceLost};
    if (IsIconic(hwnd) || rect.right == rect.left || rect.bottom == rect.top) return {.Status = SwapChainStatus::RetryLater};

    auto desc = requested;
    const auto mode = GetDxgiPresentationMode(requested.Flags, _device->_isAllowTearing);
    desc.Flags = mode.EffectiveFlags;
    DXGI_SWAP_CHAIN_DESC1 native{};
    native.Width = desc.Width;
    native.Height = desc.Height;
    const auto format = gpu::detail::GetSwapChainTextureFormat(desc.Format);
    native.Format = format == TextureFormat::RGBA8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : MapType(format);
    native.SampleDesc.Count = 1;
    native.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    native.BufferCount = desc.BackBufferCount;
    native.Scaling = desc.Scaling == SwapChainScaling::Stretch ? DXGI_SCALING_STRETCH : DXGI_SCALING_NONE;
    native.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    native.Flags = mode.CreateFlags;
    ComPtr<IDXGISwapChain1> first;
    auto hr = _device->_dxgiFactory->CreateSwapChainForHwnd(CastD3D12Object(desc.PresentQueue)->_queue.Get(), hwnd, &native, nullptr, nullptr, &first);
    if (FAILED(hr)) {
        const auto status = PresentStatus(*_device, hr);
        return {.Status = status == SwapChainStatus::RequireRecreate && desc.Scaling == SwapChainScaling::OneToOne ? SwapChainStatus::Unsupported : status, .NativeStatusCode = hr};
    }
    hr = _device->_dxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(hr) && _device->MarkDeviceLost(hr, "MakeWindowAssociation")) return {.Status = SwapChainStatus::DeviceLost, .NativeStatusCode = hr};
    ComPtr<IDXGISwapChain3> nativeChain;
    hr = first.As(&nativeChain);
    if (FAILED(hr)) return {.Status = PresentStatus(*_device, hr), .NativeStatusCode = hr};
    auto chain = make_unique<SwapChainD3D12>(_device, std::move(nativeChain), desc);
    hr = chain->Initialize();
    if (FAILED(hr)) return {.Status = PresentStatus(*_device, hr), .NativeStatusCode = hr};
    return {.Status = SwapChainStatus::Success, .Value = std::move(chain)};
}

SwapChainD3D12::SwapChainD3D12(DeviceD3D12* device, ComPtr<IDXGISwapChain3> swapchain, const SwapChainDescriptor& desc) noexcept
    : _device(device), _swapchain(std::move(swapchain)), _desc(desc) {}

HRESULT SwapChainD3D12::Initialize() noexcept {
    UINT support{};
    const auto color = GetDxgiSwapChainColorSpace(_desc.Format);
    auto hr = _swapchain->CheckColorSpaceSupport(color, &support);
    if (FAILED(hr)) return hr;
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return DXGI_ERROR_UNSUPPORTED;
    hr = _swapchain->SetColorSpace1(color);
    if (FAILED(hr)) return hr;
    if (_desc.Flags.HasFlag(SwapChainFlag::Waitable)) {
        hr = _swapchain->SetMaximumFrameLatency(_desc.QueuedFrameCount);
        if (FAILED(hr)) return hr;
        _frameLatencyEvent = _swapchain->GetFrameLatencyWaitableObject();
        if (!_frameLatencyEvent) return E_FAIL;
    }
    _images.reserve(_desc.BackBufferCount);
    for (uint32_t i = 0; i < _desc.BackBufferCount; ++i) {
        ComPtr<ID3D12Resource> resource;
        hr = _swapchain->GetBuffer(i, IID_PPV_ARGS(&resource));
        if (FAILED(hr)) return hr;
        auto image = make_unique<TextureD3D12>(std::move(resource), ComPtr<D3D12MA::Allocation>{});
        image->_dimension = TextureDimension::Dim2D;
        image->_format = gpu::detail::GetSwapChainTextureFormat(_desc.Format);
        image->_memory = MemoryType::DeviceLocal;
        image->_usage = TextureUse::CopySource | TextureUse::CopyDestination | TextureUse::RenderTarget;
        if (!(image->_rawDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) image->_usage |= TextureUse::Resource;
        image->_hints = ResourceHint::External;
        image->SetDebugName(radray::format("SwapChain_BackBuffer_{}", i));
        _images.push_back(std::move(image));
    }
    return S_OK;
}

SwapChainD3D12::~SwapChainD3D12() noexcept { Destroy(); }
bool SwapChainD3D12::IsValid() const noexcept { return _swapchain != nullptr; }
void SwapChainD3D12::Destroy() noexcept {
    if (!_swapchain) return;
    detail::DiagnosticTopologyScope change{_device->_diagnostics};
    _acquired.reset();
    _images.clear();
    _swapchain.Reset();
    if (_frameLatencyEvent) CloseHandle(std::exchange(_frameLatencyEvent, nullptr));
}
void SwapChainD3D12::SetDebugName(std::string_view name) noexcept {
    _swapchain->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
}
uint32_t SwapChainD3D12::GetBackBufferCount() const noexcept { return static_cast<uint32_t>(_images.size()); }
SwapChainDescriptor SwapChainD3D12::GetDesc() const noexcept { return _desc; }

std::optional<DisplayDescriptor> SwapChainD3D12::GetDisplayDesc() const noexcept {
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput6> output6;
    DXGI_OUTPUT_DESC1 info{};
    if (FAILED(_swapchain->GetContainingOutput(&output)) || FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&info))) return std::nullopt;
    return DisplayDescriptor{
        .RedPrimary = {info.RedPrimary[0], info.RedPrimary[1]}, .GreenPrimary = {info.GreenPrimary[0], info.GreenPrimary[1]}, .BluePrimary = {info.BluePrimary[0], info.BluePrimary[1]}, .WhitePoint = {info.WhitePoint[0], info.WhitePoint[1]}, .MinLuminance = info.MinLuminance, .MaxLuminance = info.MaxLuminance, .MaxFullFrameLuminance = info.MaxFullFrameLuminance, .HdrSupported = info.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020};
}

DXGI_HDR_METADATA_HDR10 EncodeHdr10Metadata(const HdrMetadataDescriptor& meta) noexcept {
    DXGI_HDR_METADATA_HDR10 native{};
    const auto set = [](UINT16(&xy)[2], ChromaticityCoord p) { xy[0] = Quantize<UINT16>(p.X, 50000); xy[1] = Quantize<UINT16>(p.Y, 50000); };
    set(native.RedPrimary, meta.RedPrimary);
    set(native.GreenPrimary, meta.GreenPrimary);
    set(native.BluePrimary, meta.BluePrimary);
    set(native.WhitePoint, meta.WhitePoint);
    native.MaxMasteringLuminance = Quantize<UINT>(meta.MaxMasteringLuminance, 1);
    native.MinMasteringLuminance = Quantize<UINT>(meta.MinMasteringLuminance, 10000);
    native.MaxContentLightLevel = Quantize<UINT16>(meta.MaxContentLightLevel, 1);
    native.MaxFrameAverageLightLevel = Quantize<UINT16>(meta.MaxFrameAverageLightLevel, 1);
    return native;
}

bool SwapChainD3D12::SetHdrMetadata(const HdrMetadataDescriptor& meta) noexcept {
    ComPtr<IDXGISwapChain4> chain;
    if (!gpu::detail::IsHdrMetadataValid(meta) || FAILED(_swapchain.As(&chain))) return false;
    auto native = EncodeHdr10Metadata(meta);
    const auto hr = chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(native), &native);
    return !_device->MarkDeviceLost(hr, "SetHDRMetaData") && SUCCEEDED(hr);
}

Nullable<unique_ptr<TextureView>> SwapChainD3D12::CreateBackBufferView(const TextureViewDescriptor& desc) noexcept {
    if (!_acquired || desc.Target != _images[*_acquired].get()) return nullptr;
    return _device->CreateTextureView(desc);
}

SwapChainPresentResult SwapChainD3D12::WaitForPresent(uint64_t, uint64_t timeoutMs) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (!_frameLatencyEvent) return {.Status = SwapChainStatus::Unsupported};
    if (_hasLatencyToken) return {.Status = SwapChainStatus::Success};
    const DWORD timeout = timeoutMs == UINT64_MAX ? INFINITE : static_cast<DWORD>(std::min<uint64_t>(timeoutMs, INFINITE - 1));
    const auto wait = WaitForSingleObjectEx(_frameLatencyEvent, timeout, FALSE);
    if (wait == WAIT_OBJECT_0) {
        _hasLatencyToken = true;
        return {.Status = SwapChainStatus::Success};
    }
    if (wait == WAIT_TIMEOUT) return {.Status = SwapChainStatus::RetryLater};
    return {.Status = SwapChainStatus::Error, .NativeStatusCode = HRESULT_FROM_WIN32(GetLastError())};
}

SwapChainAcquireResult SwapChainD3D12::AcquireNext(Nullable<VulkanBinarySemaphore*> sem, uint64_t) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (sem || _acquired) return {.Status = SwapChainStatus::InvalidArgument};
    const auto hwnd = static_cast<HWND>(const_cast<void*>(_desc.Surface.Handle));
    if (!IsWindow(hwnd)) return {.Status = SwapChainStatus::SurfaceLost};
    if (IsIconic(hwnd)) return {.Status = SwapChainStatus::RetryLater};
    _acquired = _swapchain->GetCurrentBackBufferIndex();
    return {.Status = SwapChainStatus::Success, .BackBuffer = _images[*_acquired].get(), .BackBufferIndex = *_acquired};
}

SwapChainPresentResult SwapChainD3D12::Present(Nullable<VulkanBinarySemaphore*> sem, uint64_t) noexcept {
    if (sem || !_acquired) return {.Status = SwapChainStatus::InvalidArgument};
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    const auto mode = GetDxgiPresentationMode(_desc.Flags, _device->_isAllowTearing);
    return CompletePresent(_swapchain->Present(mode.SyncInterval, mode.PresentFlags));
}

SwapChainPresentResult SwapChainD3D12::CompletePresent(HRESULT hr) noexcept {
    _acquired.reset();
    const auto status = PresentStatus(*_device, hr);
    if (hr == S_OK) _hasLatencyToken = false;
    detail::FlushDiagnostics(_device->_diagnostics);
    return {.Status = status, .NativeStatusCode = hr};
}

}  // namespace radray::gpu::d3d12
