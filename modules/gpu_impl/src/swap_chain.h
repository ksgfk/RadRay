#pragma once

#include <radray/gpu/swap_chain.h>

namespace radray::gpu::detail {

bool IsSwapChainDescriptorValid(const SwapChainDescriptor& desc) noexcept;
TextureFormat GetSwapChainTextureFormat(SwapChainFormat format) noexcept;
bool IsHdrMetadataValid(const HdrMetadataDescriptor& metadata) noexcept;

}  // namespace radray::gpu::detail
