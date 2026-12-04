#pragma once

#include <string_view>
#include <radray/gpu/swap_chain.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu::detail {

// 返回可借用的原生对象，已销毁的校验对象返回空。
Nullable<GpuObject*> UnwrapValidationObject(GpuObject* object) noexcept;
// 仅在所有后备缓冲均无依赖时清除校验层缓存，必须先于原生 ResizeBuffers。
bool ReleaseValidationSwapChainBackBuffers(SwapChain* chain, std::string_view operation) noexcept;

Nullable<shared_ptr<Device>> CreateValidationDevice(shared_ptr<Device> device, const GpuValidationOptions& options);

}  // namespace radray::gpu::detail
