#include "rhi_validation_vulkan.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <optional>
#include <string_view>

#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/viewport.h>
#include <vulkan/vulkan_core.h>
#include <volk.h>
#include <radray/logger.h>

namespace radray::gpu::vulkan {

namespace {
bool ValidPixelLocalLayout(const TextureViewDescriptor& desc, TextureAspects aspects) noexcept {
    using enum TextureLayout;
    if (aspects != TextureAspect::Depth && aspects != TextureAspect::Stencil && aspects != TextureAspect::Color)
        return false;
    switch (desc.PixelLocalLayout) {
        case Common: return true;
        case ShaderRead: return true;
        case PixelLocalRead: break;
        case DepthStencilRead:
            if (aspects == TextureAspect::Color) return false;
            break;
        case DepthReadStencilWrite:
            if (aspects != TextureAspect::Depth) return false;
            break;
        case DepthWriteStencilRead:
            if (aspects != TextureAspect::Stencil) return false;
            break;
        default: return false;
    }
    return true;
}
}  // namespace

bool FitsVertexInputLimits(const DeviceVulkan& device, const VertexInputState& input) noexcept {
    const auto& limits = device.Properties.limits;
    return input.Attributes.size() <= limits.maxVertexInputAttributes &&
           std::ranges::all_of(input.Attributes, [&](const auto& attribute) {
               return attribute.Location < limits.maxVertexInputAttributes && attribute.Offset <= limits.maxVertexInputAttributeOffset;
           }) &&
           std::ranges::all_of(input.Buffers, [&](const auto& buffer) { return buffer.ArrayStride <= limits.maxVertexInputBindingStride; });
}

std::string_view TextureViewError(const DeviceVulkan& device, const TextureViewDescriptor& desc) noexcept {
    const auto* image = static_cast<const ImageVulkan*>(desc.Target);
    if (!(image->CreateFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)
            ? image->RawFormat != MapType(desc.Format)
            : !AreViewFormatsCompatibleVulkan(image->Format, desc.Format, image->CreateFlags))
        return "Vulkan image and view formats are not compatible with the image creation flags";
    const auto usage = MapImageViewUsageVulkan(desc.Usage);
    if (!usage || (image->NativeUsage & usage) != usage)
        return "Vulkan image was not created with the requested view usage";
    if (desc.Dim == TextureDimension::CubeArray && !device.EnabledFeatures.Core.imageCubeArray)
        return "Vulkan imageCubeArray is not enabled";
    const auto& range = desc.Range;
    if (desc.Usage != TextureViewUsage::Resource && range.MipLevelCount != 1)
        return "Vulkan attachment and storage views must select one mip level";
    if (desc.Usage == TextureViewUsage::RenderTarget && IsDepthStencilFormat(desc.Format))
        return "Vulkan color attachment view requires a color format";
    if (desc.Usage == TextureViewUsage::PixelLocal) {
        if (!ValidPixelLocalLayout(desc, range.Aspects) ||
            (desc.Dim != TextureDimension::Dim2D && desc.Dim != TextureDimension::Dim2DArray) ||
            MapType(image->GetDesc().Dim) != VK_IMAGE_TYPE_2D ||
            !SupportsLayoutVulkan(MapPixelLocalLayout(desc, range.Aspects), image->NativeUsage, range.Aspects, device.EnabledFeatures.Vulkan12.separateDepthStencilLayouts))
            return "invalid pixel-local view dimension, aspect, or input layout";
    }
    VkFormatFeatureFlags required{};
    switch (desc.Usage) {
        case TextureViewUsage::PixelLocal:
            required = IsDepthStencilFormat(desc.Format) ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
            break;
        case TextureViewUsage::Resource: required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT; break;
        case TextureViewUsage::UnorderedAccess: required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT; break;
        case TextureViewUsage::RenderTarget: required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT; break;
        case TextureViewUsage::DepthRead:
        case TextureViewUsage::DepthReadStencilWrite:
        case TextureViewUsage::DepthWriteStencilRead:
        case TextureViewUsage::DepthWrite: required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT; break;
        case TextureViewUsage::UNKNOWN: return "Vulkan view usage is invalid";
    }
    VkFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    vkGetPhysicalDeviceFormatProperties2(device.PhysicalDevice, MapType(desc.Format), &properties);
    if ((properties.formatProperties.optimalTilingFeatures & required) != required)
        return "Vulkan view format does not support the requested usage";
    return {};
}

bool SupportsTexelBuffer(const DeviceVulkan& device, TextureFormat format, BindingKind kind, uint64_t bytes) noexcept {
    const auto element = GetTextureFormatBytesPerPixel(format);
    if (!element || bytes / element > device.Properties.limits.maxTexelBufferElements) return false;
    VkFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    vkGetPhysicalDeviceFormatProperties2(device.PhysicalDevice, MapType(format), &properties);
    const auto required = kind == BindingKind::RWTypedBuffer ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    return (properties.formatProperties.bufferFeatures & required) != 0;
}

bool CompatibleGroups(const BindingGroupLayoutVulkan& destination, const BindingGroupLayoutVulkan& source) noexcept {
    if (destination.Entries.size() != source.Entries.size()) return false;
    // Native layouts are sorted by binding. The pipeline chooses the set number at bind time.
    for (size_t i = 0; i < destination.Entries.size(); ++i) {
        const auto& a = destination.Entries[i];
        const auto& b = source.Entries[i];
        const auto& lhs = destination.Bindings[i];
        const auto& rhs = source.Bindings[i];
        if (a.Binding != b.Binding || a.BindingId != b.BindingId || a.LogicalKind != b.LogicalKind ||
            a.DescriptorType != b.DescriptorType || a.Count != b.Count || a.Flags != b.Flags || a.Placement != b.Placement ||
            lhs.Stages != rhs.Stages || lhs.ImmutableSampler != rhs.ImmutableSampler ||
            lhs.Vulkan->InputAttachmentIndex != rhs.Vulkan->InputAttachmentIndex ||
            (lhs.Vulkan->InputAttachmentIndex && (lhs.Vulkan->InputType != rhs.Vulkan->InputType ||
                                                  lhs.Vulkan->MultisampledInput != rhs.Vulkan->MultisampledInput))) return false;
    }
    return true;
}

namespace {
struct DescriptorCountsVulkan {
    uint64_t Samplers{0};
    uint64_t UniformBuffers{0};
    uint64_t DynamicUniformBuffers{0};
    uint64_t StorageBuffers{0};
    uint64_t DynamicStorageBuffers{0};
    uint64_t InputAttachments{0};
    uint64_t SampledImages{0};
    uint64_t StorageImages{0};
    uint64_t Resources{0};

    void Add(const BindingDescriptor& binding) noexcept {
        switch (binding.Kind) {
            case BindingKind::Sampler: Samplers += binding.Count; return;
            case BindingKind::CBuffer:
                UniformBuffers += binding.Count;
                if (binding.Vulkan->Placement == VulkanBufferDescriptorPlacement::Dynamic) DynamicUniformBuffers += binding.Count;
                break;
            case BindingKind::StructuredBuffer:
            case BindingKind::RWStructuredBuffer:
            case BindingKind::RawBuffer:
            case BindingKind::RWRawBuffer:
                StorageBuffers += binding.Count;
                if (binding.Vulkan->Placement == VulkanBufferDescriptorPlacement::Dynamic) DynamicStorageBuffers += binding.Count;
                break;
            case BindingKind::Texture:
                if (binding.Vulkan->InputAttachmentIndex) {
                    InputAttachments += binding.Count;
                    break;
                }
                [[fallthrough]];
            case BindingKind::TypedBuffer: SampledImages += binding.Count; break;
            case BindingKind::RWTexture:
            case BindingKind::RWTypedBuffer: StorageImages += binding.Count; break;
        }
        Resources += binding.Count;
    }
};

}  // namespace

std::optional<string> ValidateLayoutLimits(const DeviceVulkan& device, const PipelineLayoutDescriptor& layout) noexcept {
    // Set numbers belong to the pipeline, including the default set used by empty groups.
    unordered_set<uint32_t> sets;
    for (const auto& group : layout.Groups) {
        const auto bindings = group.Layout->GetDesc().Bindings;
        const auto index = bindings.empty() ? 0u : bindings.front().Vulkan->Set;
        if (index >= device.Properties.limits.maxBoundDescriptorSets) return "Vulkan descriptor set index exceeds device limit";
        if (!sets.insert(index).second) return "Vulkan descriptor set indices overlap";
    }
    const auto& limits = device.Properties.limits;
    DescriptorCountsVulkan total;
    array<DescriptorCountsVulkan, 3> stages{};
    const ShaderStage stageTypes[] = {ShaderStage::Vertex, ShaderStage::Pixel, ShaderStage::Compute};
    for (const auto& group : layout.Groups)
        for (const auto& binding : group.Layout->GetDesc().Bindings) {
            total.Add(binding);
            for (size_t i = 0; i < stages.size(); ++i)
                if (binding.Stages.HasFlag(stageTypes[i])) stages[i].Add(binding);
        }
    std::optional<string> reason;
    const auto fits = [&reason](uint64_t count, uint32_t limit, std::string_view name) {
        if (count <= limit) return true;
        reason = radray::format("{} exceeds {}", count, name);
        return false;
    };
    if (!fits(total.InputAttachments, limits.maxDescriptorSetInputAttachments, "maxDescriptorSetInputAttachments") ||
        !fits(total.Samplers, limits.maxDescriptorSetSamplers, "maxDescriptorSetSamplers") ||
        !fits(total.UniformBuffers - total.DynamicUniformBuffers, limits.maxDescriptorSetUniformBuffers, "maxDescriptorSetUniformBuffers") ||
        !fits(total.DynamicUniformBuffers, limits.maxDescriptorSetUniformBuffersDynamic, "maxDescriptorSetUniformBuffersDynamic") ||
        !fits(total.StorageBuffers - total.DynamicStorageBuffers, limits.maxDescriptorSetStorageBuffers, "maxDescriptorSetStorageBuffers") ||
        !fits(total.DynamicStorageBuffers, limits.maxDescriptorSetStorageBuffersDynamic, "maxDescriptorSetStorageBuffersDynamic") ||
        !fits(total.SampledImages, limits.maxDescriptorSetSampledImages, "maxDescriptorSetSampledImages") ||
        !fits(total.StorageImages, limits.maxDescriptorSetStorageImages, "maxDescriptorSetStorageImages")) return reason;
    for (const auto& stage : stages) {
        if (!fits(stage.InputAttachments, limits.maxPerStageDescriptorInputAttachments, "maxPerStageDescriptorInputAttachments") ||
            !fits(stage.Samplers, limits.maxPerStageDescriptorSamplers, "maxPerStageDescriptorSamplers") ||
            !fits(stage.UniformBuffers, limits.maxPerStageDescriptorUniformBuffers, "maxPerStageDescriptorUniformBuffers") ||
            !fits(stage.StorageBuffers, limits.maxPerStageDescriptorStorageBuffers, "maxPerStageDescriptorStorageBuffers") ||
            !fits(stage.SampledImages, limits.maxPerStageDescriptorSampledImages, "maxPerStageDescriptorSampledImages") ||
            !fits(stage.StorageImages, limits.maxPerStageDescriptorStorageImages, "maxPerStageDescriptorStorageImages") ||
            !fits(stage.Resources, limits.maxPerStageResources, "maxPerStageResources")) return reason;
    }
    return std::nullopt;
}

bool MatchesInputAttachmentVulkan(const ImageViewVulkan& view, const TextureViewDescriptor& attachment, const AttachmentReferenceVulkan& ref) noexcept {
    const auto& bound = view.Mdesc;
    return bound.Target == attachment.Target && bound.Dim == attachment.Dim && bound.Format == attachment.Format &&
           bound.Range.BaseMipLevel == attachment.Range.BaseMipLevel && bound.Range.MipLevelCount == 1 &&
           bound.Range.BaseArrayLayer == attachment.Range.BaseArrayLayer && bound.Range.ArrayLayerCount == attachment.Range.ArrayLayerCount &&
           bound.Range.Aspects == ref.Aspects && view.InputLayout == InputViewLayoutVulkan(ref);
}

bool MatchesReservation(const DeviceVulkan& device, const RenderPassReservation& reservation,
                        const RenderPassBeginDescriptor& scope, const AttachmentSignature& signature) noexcept {
    const auto* native = dynamic_cast<const NativeRenderPassVulkan*>(&reservation);
    // The cache checks the reference count and pins the pass while holding its lock.
    return native && native->Cache == device.RenderPassCache.get() && native->Key == RenderPassExecutionKeyVulkan::Build(scope, signature);
}

bool ValidateRenderPassInstanceVulkan(const RenderPassBeginDescriptor& desc, const RenderPassInstanceVulkan& instance, DeviceVulkan& device) noexcept {
    if (!desc.Colors.empty() || desc.DepthStencil || !desc.Width || !desc.Height || !desc.Layers) return false;
    const auto& layout = instance.Layout;
    if (!layout || &layout->GetDevice() != &device || instance.Attachments.size() != layout->GetDesc().Attachments.size()) return false;
    const auto area = desc.RenderArea.value_or(Rect{0, 0, desc.Width, desc.Height});
    const auto& limits = device.Properties.limits;
    if (desc.Width > limits.maxFramebufferWidth || desc.Height > limits.maxFramebufferHeight || desc.Layers > limits.maxFramebufferLayers ||
        area.X < 0 || area.Y < 0 || !area.Width || !area.Height || uint64_t(area.X) + area.Width > desc.Width ||
        uint64_t(area.Y) + area.Height > desc.Height || (layout->GetDesc().Subpasses.front().ViewMask && desc.Layers != 1)) return false;
    for (uint32_t i = 0; i < instance.Attachments.size(); ++i) {
        const auto& a = layout->GetDesc().Attachments[i];
        const auto& use = layout->GetAttachmentUse(i);
        const auto* view = CastVkObject(instance.Attachments[i].View);
        const auto v = view->GetDesc();
        const auto t = v.Target->GetDesc();
        const auto required = use.Usage;
        for (const auto aspect : {TextureAspect::Color, TextureAspect::Depth, TextureAspect::Stencil}) {
            if (!GetTextureFormatAspects(a.Format).HasFlag(aspect)) continue;
            const bool stencil = aspect == TextureAspect::Stencil;
            const bool separate = device.EnabledFeatures.Vulkan12.separateDepthStencilLayouts;
            if (!SupportsLayoutVulkan(stencil ? a.StencilInitial.value_or(a.Initial) : a.Initial, view->NativeUsage, aspect, separate) ||
                !SupportsLayoutVulkan(stencil ? a.StencilFinal.value_or(a.Final) : a.Final, view->NativeUsage, aspect, separate)) return false;
        }
        if (IsDepthStencilFormat(a.Format) && a.Load == LoadAction::Clear) {
            const auto value = instance.Attachments[i].Clear.depthStencil.depth;
            if (!(value >= 0.0f && value <= 1.0f)) return false;
        }
        if (t.SampleCount != a.Samples || v.Format != a.Format || v.Range.MipLevelCount != 1 ||
            v.Range.BaseMipLevel >= 32 || v.Range.ArrayLayerCount < std::max(desc.Layers, uint32_t(std::bit_width(use.TransitionMask))) ||
            std::max(1u, t.Width >> v.Range.BaseMipLevel) < desc.Width || std::max(1u, t.Height >> v.Range.BaseMipLevel) < desc.Height ||
            (required & ~t.Usage) || (v.Dim != TextureDimension::Dim2D && v.Dim != TextureDimension::Dim2DArray) ||
            (required.HasFlag(TextureUse::RenderTarget) && !(view->NativeUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) ||
            ((required & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite)) && !(view->NativeUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) ||
            (required.HasFlag(TextureUse::CopySource) && !(view->NativeUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) ||
            (required.HasFlag(TextureUse::CopyDestination) && !(view->NativeUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ||
            (required.HasFlag(TextureUse::Resource) && !(view->NativeUsage & VK_IMAGE_USAGE_SAMPLED_BIT)) ||
            (use.Input && !(view->NativeUsage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))) return false;
        for (uint32_t j = 0; j < i; ++j) {
            const auto other = instance.Attachments[j].View->GetDesc();
            if (v.Target != other.Target || v.Range.BaseMipLevel != other.Range.BaseMipLevel ||
                v.Range.BaseArrayLayer >= other.Range.BaseArrayLayer + other.Range.ArrayLayerCount ||
                other.Range.BaseArrayLayer >= v.Range.BaseArrayLayer + v.Range.ArrayLayerCount) continue;
            if (!layout->AllowsAliasing(i, j)) return false;
        }
    }
    return true;
}

bool ValidateSubpassPipelineVulkan(const GraphicsPipelineStateDescriptor& desc, Nullable<const SubpassTargetVulkan*> subpass, DeviceVulkan& device) noexcept {
    if (!desc.PipelineLayout) return false;
    Nullable<const RasterSubpassVulkan*> stage = nullptr;
    if (subpass) {
        const auto& target = *subpass.Get();
        if (!target.Layout || &target.Layout->GetDevice() != &device || target.Index >= target.Layout->GetDesc().Subpasses.size()) return false;
        stage = &target.Layout->GetDesc().Subpasses[target.Index];
        const auto& signature = target.Layout->GetSignature(target.Index);
        const auto actual = GetAttachmentSignature(desc);
        if (actual.Colors != signature.Colors || actual.DepthStencil != signature.DepthStencil ||
            ((signature.DepthStencil || std::ranges::any_of(stage->Colors, [](const auto& ref) { return ref.Attachment != VK_ATTACHMENT_UNUSED; })) && actual.Samples != signature.Samples)) return false;
        if (desc.DepthStencil) {
            const auto usage = DepthViewUsageVulkan(stage->DepthStencil);
            if (IsDepthReadOnly(usage) && desc.DepthStencil->DepthWriteEnable) return false;
            const auto& stencil = desc.DepthStencil->Stencil;
            const auto writes = [](const StencilFaceState& face) {
                return face.FailOp != StencilOperation::Keep || face.DepthFailOp != StencilOperation::Keep || face.PassOp != StencilOperation::Keep;
            };
            if (IsStencilReadOnly(usage) && stencil && stencil->WriteMask && (writes(stencil->Front) || writes(stencil->Back))) return false;
        }
    }
    for (const auto& group : desc.PipelineLayout->GetDesc().Groups) {
        for (const auto& binding : group.Layout->GetDesc().Bindings) {
            if (!binding.Vulkan || !binding.Vulkan->InputAttachmentIndex) continue;
            const auto slot = *binding.Vulkan->InputAttachmentIndex;
            if (!stage || slot >= stage->Inputs.size() || stage->Inputs[slot].Attachment == VK_ATTACHMENT_UNUSED) return false;
            const auto& ref = stage->Inputs[slot];
            const auto& a = subpass.Get()->Layout->GetDesc().Attachments[ref.Attachment];
            const auto type = IsSintFormat(a.Format) ? VulkanBindingDescriptor::InputAttachmentType::Sint : (IsUintFormat(a.Format) || ref.Aspects == TextureAspect::Stencil) ? VulkanBindingDescriptor::InputAttachmentType::Uint
                                                                                                                                                                              : VulkanBindingDescriptor::InputAttachmentType::Float;
            if (binding.Vulkan->InputType != type || binding.Vulkan->MultisampledInput != (a.Samples > 1)) return false;
        }
    }
    return true;
}

}  // namespace radray::gpu::vulkan
