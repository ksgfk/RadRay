#include <radray/gpu_impl/backend/swap_chain_d3d12.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <radray/logger.h>
#include "d3d12_diagnostics.h"
#include "../swap_chain.h"

namespace radray::gpu::d3d12 {

SwapChainResultCode GetPresentStatus(DeviceD3D12& device, HRESULT hr) noexcept {
    if (device.MarkDeviceLost(hr, "DXGI swap chain")) return SwapChainResultCode::DeviceLost;
    switch (hr) {
        case S_OK: return SwapChainResultCode::Ok;
        case DXGI_STATUS_OCCLUDED:
        case DXGI_ERROR_WAS_STILL_DRAWING: return SwapChainResultCode::NotReady;
        case DXGI_ERROR_ACCESS_LOST: return SwapChainResultCode::SurfaceLost;
        case DXGI_STATUS_MODE_CHANGED: return SwapChainResultCode::OutOfDate;
        case DXGI_ERROR_INVALID_CALL: return SwapChainResultCode::InvalidArgument;
        case DXGI_ERROR_UNSUPPORTED:
        case E_NOINTERFACE: return SwapChainResultCode::Unsupported;
        default: return SwapChainResultCode::Error;
    }
}

namespace {

template <class T>
T Quantize(float value, double scale) noexcept {
    return static_cast<T>(std::clamp(std::round(value * scale), 0.0, static_cast<double>(std::numeric_limits<T>::max())));
}

}  // namespace

DXGI_FORMAT GetSwapChainBufferFormat(SwapChainFormat requested) noexcept {
    const auto format = gpu::detail::GetSwapChainTextureFormat(requested);
    return format == TextureFormat::RGBA8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : MapType(format);
}

DXGI_COLOR_SPACE_TYPE GetDxgiSwapChainColorSpace(SwapChainFormat format) noexcept {
    switch (format) {
        case SwapChainFormat::BT709_G10_16BIT: return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        case SwapChainFormat::BT2020_G2084_10BIT: return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        default: return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
}

SwapChainExtensionD3D12::SwapChainExtensionD3D12(DeviceD3D12* device) noexcept : _device(device) {}

SwapChainSurfaceSupport SwapChainExtensionD3D12::QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    const auto* native = dynamic_cast<CmdQueueD3D12*>(queue);
    if (!native || !native->IsValid() || native->_device != _device || !surface.IsValid()) return {.Status = SwapChainResultCode::InvalidArgument};
    if (surface.Type != NativeSurfaceType::Win32 || queue->GetQueueType() != QueueType::Direct)
        return {.Status = SwapChainResultCode::Unsupported};
    if (!IsWindow(static_cast<HWND>(const_cast<void*>(surface.Handle)))) return {.Status = SwapChainResultCode::SurfaceLost};
    return {.Status = SwapChainResultCode::Ok, .CanPresent = true};
}

SwapChainCreateResult SwapChainExtensionD3D12::CreateSwapChain(const SwapChainDescriptor& requested) noexcept {
    if (!gpu::detail::IsSwapChainDescriptorValid(requested) || requested.Vulkan || requested.BackBufferCount < 2 || requested.BackBufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
        return {.Status = SwapChainResultCode::InvalidArgument};
    const auto support = QuerySurfaceSupport(requested.PresentQueue, requested.Surface);
    if (!support.CanPresent) return {.Status = support.Status, .NativeStatusCode = support.NativeStatusCode};
    const auto hwnd = static_cast<HWND>(const_cast<void*>(requested.Surface.Handle));
    RECT rect{};
    if (!GetClientRect(hwnd, &rect)) return {.Status = SwapChainResultCode::SurfaceLost};
    if (IsIconic(hwnd) || rect.right == rect.left || rect.bottom == rect.top) return {.Status = SwapChainResultCode::NotReady};

    auto desc = requested;
    desc.D3D12 = requested.D3D12.value_or(D3D12SwapChainDescriptor{});
    desc.D3D12->AllowTearing &= _device->_isAllowTearing;
    DXGI_SWAP_CHAIN_DESC1 native{};
    native.Width = desc.Width;
    native.Height = desc.Height;
    native.Format = GetSwapChainBufferFormat(desc.Format);
    native.SampleDesc.Count = 1;
    native.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
    native.BufferCount = desc.BackBufferCount;
    native.Scaling = desc.D3D12->Scaling == SwapChainScaling::Stretch ? DXGI_SCALING_STRETCH : DXGI_SCALING_NONE;
    native.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    native.Flags = (desc.D3D12->AllowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
                   (desc.D3D12->FrameLatencyWaitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
    ComPtr<IDXGISwapChain1> first;
    auto hr = _device->_dxgiFactory->CreateSwapChainForHwnd(CastD3D12Object(desc.PresentQueue)->_queue.Get(), hwnd, &native, nullptr, nullptr, &first);
    if (FAILED(hr)) {
        const auto status = GetPresentStatus(*_device, hr);
        return {.Status = status == SwapChainResultCode::InvalidArgument && desc.D3D12->Scaling == SwapChainScaling::OneToOne ? SwapChainResultCode::Unsupported : status, .NativeStatusCode = hr};
    }
    hr = _device->_dxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(hr)) return {.Status = GetPresentStatus(*_device, hr), .NativeStatusCode = hr};
    ComPtr<IDXGISwapChain3> nativeChain;
    hr = first.As(&nativeChain);
    if (FAILED(hr)) return {.Status = GetPresentStatus(*_device, hr), .NativeStatusCode = hr};
    auto chain = make_unique<SwapChainD3D12>(_device, std::move(nativeChain), desc);
    hr = chain->Initialize();
    if (FAILED(hr)) return {.Status = GetPresentStatus(*_device, hr), .NativeStatusCode = hr};
    return {.Status = SwapChainResultCode::Ok, .Value = std::move(chain)};
}

SwapChainD3D12::SwapChainD3D12(DeviceD3D12* device, ComPtr<IDXGISwapChain3> swapchain, const SwapChainDescriptor& desc) noexcept
    : _device(device), _swapchain(std::move(swapchain)), _desc(desc) {}

HRESULT SwapChainD3D12::Initialize() noexcept {
    if (_desc.D3D12->FrameLatencyWaitable) {
        auto hr = _swapchain->SetMaximumFrameLatency(_desc.D3D12->MaxFrameLatency);
        if (FAILED(hr)) return hr;
        _frameLatencyEvent = _swapchain->GetFrameLatencyWaitableObject();
        if (!_frameLatencyEvent) return E_FAIL;
    }
    return CreateImages(_desc, false);
}

HRESULT SwapChainD3D12::CreateImages(const SwapChainDescriptor& desc, bool clearMetadata) noexcept {
    UINT support{};
    const auto color = GetDxgiSwapChainColorSpace(desc.Format);
    auto hr = _swapchain->CheckColorSpaceSupport(color, &support);
    if (FAILED(hr)) return hr;
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return DXGI_ERROR_UNSUPPORTED;
    hr = _swapchain->SetColorSpace1(color);
    if (FAILED(hr)) return hr;
    _images.reserve(desc.BackBufferCount);
    for (uint32_t i = 0; i < desc.BackBufferCount; ++i) {
        ComPtr<ID3D12Resource> resource;
        hr = _swapchain->GetBuffer(i, IID_PPV_ARGS(&resource));
        if (FAILED(hr)) return hr;
        auto image = make_unique<TextureD3D12>(std::move(resource), ComPtr<D3D12MA::Allocation>{});
        image->_dimension = TextureDimension::Dim2D;
        image->_format = gpu::detail::GetSwapChainTextureFormat(desc.Format);
        image->_memory = MemoryType::DeviceLocal;
        image->_usage = TextureUse::CopySource | TextureUse::CopyDestination | TextureUse::RenderTarget;
        if (!(image->_rawDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) image->_usage |= TextureUse::Resource;
        image->_hints = ResourceHint::External;
        image->SetDebugName(radray::format("SwapChain_BackBuffer_{}", i));
        _images.push_back(std::move(image));
    }
    return desc.HdrMetadata || clearMetadata ? ApplyHdrMetadata(desc.HdrMetadata) : S_OK;
}

SwapChainD3D12::~SwapChainD3D12() noexcept { Destroy(); }
bool SwapChainD3D12::IsValid() const noexcept { return _swapchain != nullptr; }
void SwapChainD3D12::Destroy() noexcept {
    if (!_swapchain) return;
    detail::DiagnosticTopologyScope change{_device->_diagnostics};
    _images.clear();
    _swapchain.Reset();
    if (_frameLatencyEvent) CloseHandle(std::exchange(_frameLatencyEvent, nullptr));
}
void SwapChainD3D12::SetDebugName(std::string_view name) noexcept {
    _swapchain->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(name.size()), name.data());
}
uint32_t SwapChainD3D12::GetBackBufferCount() const noexcept { return static_cast<uint32_t>(_images.size()); }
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

HRESULT SwapChainD3D12::ApplyHdrMetadata(const std::optional<HdrMetadataDescriptor>& metadata) noexcept {
    ComPtr<IDXGISwapChain4> chain;
    const auto hr = _swapchain.As(&chain);
    if (FAILED(hr)) return hr;
    // NONE clears the HDR10 payload independently of the color space selected by SetColorSpace1.
    if (!metadata) return chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
    auto native = EncodeHdr10Metadata(*metadata);
    return chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(native), &native);
}

Nullable<Texture*> SwapChainD3D12::GetCurrentBackBuffer() const noexcept {
    if (!IsValid() || _images.empty()) return nullptr;
    const auto index = _swapchain->GetCurrentBackBufferIndex();
    return index < _images.size() && _images[index]->IsValid() ? _images[index].get() : nullptr;
}

SwapChainAcquireResult SwapChainD3D12::Acquire(const SwapChainAcquireDescriptor& desc) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    if (!IsValid() || desc.VulkanAcquireSemaphore) return {.Status = SwapChainResultCode::InvalidArgument};
    const auto index = _swapchain->GetCurrentBackBufferIndex();
    auto* backBuffer = index < _images.size() && _images[index]->IsValid() ? _images[index].get() : nullptr;
    return {.Status = SwapChainResultCode::Ok, .BackBuffer = backBuffer, .BackBufferIndex = index};
}

SwapChainPresentResult SwapChainD3D12::Present(const SwapChainPresentDescriptor& desc) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    if (!IsValid() || desc.Vulkan) return {.Status = SwapChainResultCode::InvalidArgument};
    auto options = desc.D3D12.value_or(D3D12PresentOptions{});
    const UINT interval = options.TestOnly || !_desc.Vsync ? 0 : 1;
    const UINT flags = options.TestOnly ? DXGI_PRESENT_TEST : ((options.AllowTearing && !interval && _desc.D3D12->AllowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0) | (options.DoNotWait ? DXGI_PRESENT_DO_NOT_WAIT : 0));
    const auto hr = _swapchain->Present(interval, flags);
    const auto status = GetPresentStatus(*_device, hr);
    detail::FlushDiagnostics(_device->_diagnostics);
    return {.Status = status, .NativeStatusCode = hr};
}

}  // namespace radray::gpu::d3d12
