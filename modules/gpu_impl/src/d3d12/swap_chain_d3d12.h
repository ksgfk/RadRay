#pragma once

#include <optional>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/d3d12_impl.h>

namespace radray::gpu::d3d12 {

struct DxgiPresentationMode {
    SwapChainFlags EffectiveFlags;
    UINT CreateFlags{};
    UINT SyncInterval{};
    UINT PresentFlags{};
};
DxgiPresentationMode GetDxgiPresentationMode(SwapChainFlags requested, bool supportsTearing) noexcept;
DXGI_COLOR_SPACE_TYPE GetDxgiSwapChainColorSpace(SwapChainFormat format) noexcept;
DXGI_HDR_METADATA_HDR10 EncodeHdr10Metadata(const HdrMetadataDescriptor& metadata) noexcept;

class SwapChainExtensionD3D12 final : public SwapChainExtension {
public:
    explicit SwapChainExtensionD3D12(DeviceD3D12* device) noexcept;
    SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept override;
    SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept override;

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
    SwapChainDescriptor GetDesc() const noexcept override;
    std::optional<DisplayDescriptor> GetDisplayDesc() const noexcept override;
    bool SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept override;
    Nullable<unique_ptr<TextureView>> CreateBackBufferView(const TextureViewDescriptor& desc) noexcept override;
    SwapChainPresentResult WaitForPresent(uint64_t presentId, uint64_t timeoutMs) noexcept override;
    SwapChainAcquireResult AcquireNext(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t timeoutMs) noexcept override;
    SwapChainPresentResult Present(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t presentId) noexcept override;
    HRESULT Initialize() noexcept;
    SwapChainPresentResult CompletePresent(HRESULT result) noexcept;

private:
    DeviceD3D12* _device;
    ComPtr<IDXGISwapChain3> _swapchain;
    SwapChainDescriptor _desc;
    vector<unique_ptr<TextureD3D12>> _images;
    HANDLE _frameLatencyEvent{nullptr};
    std::optional<uint32_t> _acquired;
    bool _hasLatencyToken{false};
};

}  // namespace radray::gpu::d3d12
