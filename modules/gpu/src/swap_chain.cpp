#include <radray/gpu/swap_chain.h>

#include <algorithm>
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

void DisplayDescriptor::Sanitize() noexcept {
    const auto positive = [](float nits) { return std::isfinite(nits) && nits > 0; };
    if (!positive(SdrWhiteLevelNits)) SdrWhiteLevelNits = 0;
    if (!positive(MaxLuminance) || MaxLuminance <= SdrWhiteLevelNits) MaxLuminance = 0;
    if (!positive(MinLuminance) || MinLuminance >= MaxLuminance) MinLuminance = 0;
    if (!positive(MaxFullFrameLuminance) || MaxFullFrameLuminance > MaxLuminance) MaxFullFrameLuminance = 0;
    const auto valid = [](ChromaticityCoord p) {
        return p.X > 0 && p.Y > 0 && p.X + p.Y <= 1.0001f;
    };
    if (!valid(RedPrimary) || !valid(GreenPrimary) || !valid(BluePrimary) || !valid(WhitePoint)) {
        RedPrimary = {0.708f, 0.292f};
        GreenPrimary = {0.170f, 0.797f};
        BluePrimary = {0.131f, 0.046f};
        WhitePoint = {0.3127f, 0.3290f};
    }
}

HdrMetadataDescriptor DisplayDescriptor::MakeHdr10Metadata(float paperWhiteNits, float peakNits) const noexcept {
    auto display = *this;
    display.Sanitize();
    if (!(paperWhiteNits > 0) || !std::isfinite(paperWhiteNits)) paperWhiteNits = display.SdrWhiteLevelNits > 0 ? display.SdrWhiteLevelNits : 203.0f;
    if (!(peakNits > 0) || !std::isfinite(peakNits)) peakNits = display.MaxLuminance > 0 ? display.MaxLuminance : 1000.0f;
    peakNits = std::min(peakNits, 10000.0f);
    return {display.RedPrimary, display.GreenPrimary, display.BluePrimary, display.WhitePoint,
            peakNits, std::min(display.MinLuminance, peakNits), peakNits, std::min(paperWhiteNits, peakNits)};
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

std::string_view format_as(LatencyMarker value) noexcept { return EnumNameOr(value); }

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
