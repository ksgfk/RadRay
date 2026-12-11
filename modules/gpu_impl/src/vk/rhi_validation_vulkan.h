#pragma once

#include <optional>

#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <radray/types.h>

namespace radray::gpu::vulkan {

class BindingGroupLayoutVulkan;
class DeviceVulkan;
class ImageViewVulkan;

bool MatchesReservation(const DeviceVulkan& device, const RenderPassReservation& reservation,
                        const RenderPassBeginDescriptor& scope, const AttachmentSignature& signature) noexcept;
bool ValidateRenderPassInstanceVulkan(const RenderPassBeginDescriptor& desc, const RenderPassInstanceVulkan& instance, DeviceVulkan& device) noexcept;
bool ValidateSubpassPipelineVulkan(const GraphicsPipelineStateDescriptor& desc, Nullable<const SubpassTargetVulkan*> subpass, DeviceVulkan& device) noexcept;
bool MatchesInputAttachmentVulkan(const ImageViewVulkan& view, const TextureViewDescriptor& attachment, const AttachmentReferenceVulkan& reference) noexcept;

bool FitsVertexInputLimits(const DeviceVulkan& device, const VertexInputState& input) noexcept;
std::string_view TextureViewError(const DeviceVulkan& device, const TextureViewDescriptor& desc) noexcept;
bool SupportsTexelBuffer(const DeviceVulkan& device, TextureFormat format, BindingKind kind, uint64_t bytes) noexcept;
bool CompatibleGroups(const BindingGroupLayoutVulkan& destination, const BindingGroupLayoutVulkan& source) noexcept;
std::optional<string> ValidateLayoutLimits(const DeviceVulkan& device, const PipelineLayoutDescriptor& layout) noexcept;

}  // namespace radray::gpu::vulkan
