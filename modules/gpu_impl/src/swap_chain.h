#pragma once

#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>

namespace radray::gpu::detail {

bool IsSwapChainDescriptorValid(const SwapChainDescriptor& desc) noexcept;
TextureFormat GetSwapChainTextureFormat(SwapChainFormat format) noexcept;

}  // namespace radray::gpu::detail
