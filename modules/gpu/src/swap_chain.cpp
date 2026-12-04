#include <radray/gpu/swap_chain.h>

#include <cmath>
#include <limits>
#include <radray/enum_flags.h>

namespace radray::gpu {

bool NativeSurfaceHandle::IsValid() const noexcept {
    switch (Type) {
        case NativeSurfaceType::Win32:
        case NativeSurfaceType::Metal: return Handle != nullptr;
        case NativeSurfaceType::Xcb:
        case NativeSurfaceType::Xlib:
            return Display != nullptr && Handle != nullptr &&
                   reinterpret_cast<uintptr_t>(Handle) <= std::numeric_limits<uint32_t>::max();
        case NativeSurfaceType::Wayland: return Display != nullptr && Handle != nullptr;
        default: return false;
    }
}

bool HdrMetadataDescriptor::IsValid() const noexcept {
    const auto chromaticity = [](ChromaticityCoord p) { return p.X >= 0 && p.X <= 1 && p.Y >= 0 && p.Y <= 1; };
    return chromaticity(RedPrimary) && chromaticity(GreenPrimary) &&
           chromaticity(BluePrimary) && chromaticity(WhitePoint) &&
           std::isfinite(MaxMasteringLuminance) && MinMasteringLuminance >= 0 &&
           MaxMasteringLuminance >= MinMasteringLuminance &&
           std::isfinite(MaxContentLightLevel) && MaxContentLightLevel >= 0 &&
           std::isfinite(MaxFrameAverageLightLevel) && MaxFrameAverageLightLevel >= 0;
}

GpuObjectTags SwapChain::GetTag() const noexcept { return GpuObjectTag::SwapChain; }

std::string_view format_as(NativeSurfaceType value) noexcept {
    return EnumNameOr(value);
}

std::string_view format_as(SwapChainFormat value) noexcept {
    return EnumNameOr(value);
}

std::string_view format_as(SwapChainFlag value) noexcept {
    return EnumNameOr(value);
}

std::string_view format_as(SwapChainScaling value) noexcept {
    return EnumNameOr(value);
}

std::string_view format_as(SwapChainGravity value) noexcept {
    return EnumNameOr(value);
}

std::string_view format_as(SwapChainResultCode value) noexcept { return EnumNameOr(value); }

std::string_view format_as(SwapChainStatus value) noexcept {
    return EnumNameOr(value);
}

}  // namespace radray::gpu
