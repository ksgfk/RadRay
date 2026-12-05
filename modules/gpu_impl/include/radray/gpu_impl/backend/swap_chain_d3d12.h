#pragma once

#ifdef RADRAY_ENABLE_D3D12

#include <cstdint>
#include <optional>
#include <string_view>

#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>
#include <radray/gpu/swap_chain.h>
#include <dxgi1_6.h>
#include <radray/platform/win32_headers.h>
#include <radray/gpu_impl/backend/d3d12_helper.h>
#include <radray/gpu_impl/backend/d3d12_impl.h>

namespace radray::gpu::d3d12 {

DXGI_COLOR_SPACE_TYPE GetDxgiSwapChainColorSpace(SwapChainFormat format) noexcept;
SwapChainResultCode GetPresentStatus(DeviceD3D12& device, HRESULT hr) noexcept;
DXGI_FORMAT GetSwapChainBufferFormat(SwapChainFormat requested) noexcept;
DXGI_HDR_METADATA_HDR10 EncodeHdr10Metadata(const HdrMetadataDescriptor& metadata) noexcept;

class SwapChainExtensionD3D12 final : public SwapChainExtension {
public:
    explicit SwapChainExtensionD3D12(DeviceD3D12* device) noexcept;
    SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept override;
    SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& requested) noexcept override;

private:
    DeviceD3D12* _device;
};

class SwapChainD3D12 final : public SwapChain {
public:
    SwapChainD3D12(DeviceD3D12* device, ComPtr<IDXGISwapChain3> swapchain, const SwapChainDescriptor& desc) noexcept;
    ~SwapChainD3D12() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    uint32_t GetBackBufferCount() const noexcept override;
    Nullable<Texture*> GetCurrentBackBuffer() const noexcept override;
    SwapChainAcquireResult Acquire(const SwapChainAcquireDescriptor& desc) noexcept override;
    SwapChainPresentResult Present(const SwapChainPresentDescriptor& desc) noexcept override;
    HRESULT Initialize() noexcept;

    HRESULT CreateImages(const SwapChainDescriptor& desc, bool clearMetadata) noexcept;
    HRESULT ApplyHdrMetadata(const std::optional<HdrMetadataDescriptor>& metadata) noexcept;
    DeviceD3D12* Device;
    ComPtr<IDXGISwapChain3> Swapchain;
    SwapChainDescriptor Desc;
    vector<unique_ptr<TextureD3D12>> Images;
    HANDLE FrameLatencyEvent{nullptr};
};

}  // namespace radray::gpu::d3d12

#endif
