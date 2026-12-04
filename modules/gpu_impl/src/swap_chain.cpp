#include "swap_chain.h"

#include <radray/enum_flags.h>

namespace radray::gpu::detail {

bool IsSwapChainDescriptorValid(const SwapChainDescriptor& desc) noexcept {
    return desc.PresentQueue && desc.Surface.IsValid() && desc.Width && desc.Height && desc.BackBufferCount &&
           EnumContains(desc.Format) && (!desc.HdrMetadata || desc.HdrMetadata->IsValid()) && !(desc.D3D12 && desc.Vulkan) &&
           (!desc.D3D12 || (EnumContains(desc.D3D12->Scaling) &&
                            (!desc.D3D12->FrameLatencyWaitable || (desc.D3D12->MaxFrameLatency && desc.D3D12->MaxFrameLatency <= 16)))) &&
           (!desc.Vulkan || (EnumContains(desc.Vulkan->Scaling) && EnumContains(desc.Vulkan->GravityX) && EnumContains(desc.Vulkan->GravityY)));
}

TextureFormat GetSwapChainTextureFormat(SwapChainFormat format) noexcept {
    switch (format) {
        case SwapChainFormat::BT709_G22_8BIT: return TextureFormat::RGBA8_UNORM;
        case SwapChainFormat::BT709_G22_8BIT_SRGB: return TextureFormat::RGBA8_UNORM_SRGB;
        case SwapChainFormat::BT709_G22_10BIT:
        case SwapChainFormat::BT2020_G2084_10BIT: return TextureFormat::RGB10A2_UNORM;
        case SwapChainFormat::BT709_G10_16BIT: return TextureFormat::RGBA16_FLOAT;
    }
    return TextureFormat::UNKNOWN;
}

}  // namespace radray::gpu::detail
