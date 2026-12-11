#pragma once

#include <string_view>
#include <radray/gpu/swap_chain.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

#ifdef RADRAY_ENABLE_VULKAN
namespace radray::gpu::vulkan {
struct SubpassTargetVulkan;
struct RenderPassInstanceVulkan;
struct SubpassDependencyVulkan;
struct TextureBarrierVulkan;
}  // namespace radray::gpu::vulkan
#endif

namespace radray::gpu::detail {

#ifdef RADRAY_ENABLE_VULKAN
bool RecordValidationTextureBarrier(CommandBuffer& command, const vulkan::TextureBarrierVulkan& barrier) noexcept;
Nullable<unique_ptr<Texture>> CreateValidationTextureVulkan(Device& device, const TextureDescriptor& desc, uint32_t extraUsage) noexcept;
Nullable<unique_ptr<TextureView>> CreateValidationInputView(Device& device, const TextureViewDescriptor& desc, uint32_t layout) noexcept;
Nullable<unique_ptr<GraphicsPipelineState>> CreateValidationSubpassPipeline(
    Device& device, const GraphicsPipelineStateDescriptor& desc, const vulkan::SubpassTargetVulkan& target) noexcept;
Nullable<unique_ptr<GraphicsCommandEncoder>> BeginValidationRenderPass(
    CommandBuffer& command, const RenderPassBeginDescriptor& desc, const vulkan::RenderPassInstanceVulkan& instance) noexcept;
// A null barrier advances the validation encoder and its attachment scope.
bool RecordValidationSubpassCommand(GraphicsCommandEncoder& encoder, Nullable<const vulkan::SubpassDependencyVulkan*> barrier) noexcept;
#endif

// 返回可借用的原生对象，已销毁的校验对象返回空。
Nullable<GpuObject*> UnwrapValidationObject(GpuObject* object) noexcept;
// 仅在所有后备缓冲均无依赖时清除校验层缓存，必须先于原生 ResizeBuffers。
bool ReleaseValidationSwapChainBackBuffers(SwapChain* chain, std::string_view operation) noexcept;

Nullable<shared_ptr<Device>> CreateValidationDevice(shared_ptr<Device> device, const GpuValidationOptions& options);

}  // namespace radray::gpu::detail
