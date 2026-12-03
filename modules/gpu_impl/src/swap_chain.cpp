#include "swap_chain.h"

#include <cmath>
#include <radray/enum_flags.h>

namespace radray::gpu::detail {

bool IsSwapChainDescriptorValid(const SwapChainDescriptor& desc) noexcept {
    const SwapChainFlags known = SwapChainFlag::Vsync | SwapChainFlag::AllowTearing | SwapChainFlag::Waitable;
    return desc.PresentQueue && desc.Surface.IsValid() && desc.Width && desc.Height && desc.BackBufferCount && desc.QueuedFrameCount &&
           EnumContains(desc.Format) && EnumContains(desc.Scaling) && EnumContains(desc.GravityX) && EnumContains(desc.GravityY) &&
           !(desc.Flags.value() & ~known.value());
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

bool IsHdrMetadataValid(const HdrMetadataDescriptor& metadata) noexcept {
    const auto chromaticity = [](ChromaticityCoord p) { return p.X >= 0 && p.X <= 1 && p.Y >= 0 && p.Y <= 1; };
    return chromaticity(metadata.RedPrimary) && chromaticity(metadata.GreenPrimary) &&
           chromaticity(metadata.BluePrimary) && chromaticity(metadata.WhitePoint) &&
           std::isfinite(metadata.MaxMasteringLuminance) && metadata.MinMasteringLuminance >= 0 &&
           metadata.MaxMasteringLuminance >= metadata.MinMasteringLuminance &&
           std::isfinite(metadata.MaxContentLightLevel) && metadata.MaxContentLightLevel >= 0 &&
           std::isfinite(metadata.MaxFrameAverageLightLevel) && metadata.MaxFrameAverageLightLevel >= 0;
}

}  // namespace radray::gpu::detail
