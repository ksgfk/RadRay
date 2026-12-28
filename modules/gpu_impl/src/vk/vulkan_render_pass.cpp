#include <radray/gpu_impl/backend/vulkan_render_pass.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <numeric>
#include <utility>

#include <radray/gpu/tiled_pass.h>
#include <radray/enum_flags.h>
#include <radray/gpu/types.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/hash.h>
#include <radray/logger.h>

namespace radray::gpu::vulkan {
namespace {

using Status = RenderPassStatusVulkan;
using Support = RenderPassSupportVulkan;
using Reference = AttachmentReferenceVulkan;
using Dependency = SubpassDependencyVulkan;

using Use = AttachmentStepVulkan;

bool Used(const Reference& ref) noexcept { return ref.Attachment != VK_ATTACHMENT_UNUSED; }

bool IsStencilReadLayout(VkImageLayout layout) noexcept {
    return layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL ||
           layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
}

bool IsDepthReadLayout(VkImageLayout layout) noexcept {
    return layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
           layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
}

// Subpass dependencies interpret ALL_COMMANDS as ALL_GRAPHICS even on the external side.
VkPipelineStageFlags SubpassStages(VkPipelineStageFlags stages) noexcept {
    if (stages & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
        return (stages & ~VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    return stages;
}

bool CoversStages(VkPipelineStageFlags supplied, VkPipelineStageFlags required) noexcept {
    supplied = SubpassStages(supplied);
    required = SubpassStages(required);
    if (supplied & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT)
        supplied |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    return !(required & ~supplied);
}

bool CoversAccess(VkAccessFlags supplied, VkAccessFlags required) noexcept {
    constexpr VkAccessFlags writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    if (supplied & VK_ACCESS_MEMORY_WRITE_BIT) required &= ~writes;
    if (supplied & VK_ACCESS_MEMORY_READ_BIT) required &= writes;
    return !(required & ~supplied);
}

bool Covers(const Dependency& supplied, const Dependency& required) noexcept {
    return supplied.Source == required.Source && supplied.Destination == required.Destination &&
           CoversStages(supplied.SrcStages, required.SrcStages) && CoversStages(supplied.DstStages, required.DstStages) &&
           CoversAccess(supplied.SrcAccess, required.SrcAccess) && CoversAccess(supplied.DstAccess, required.DstAccess);
}

bool SupportsDependencyStages(const DeviceVulkan& device, const Dependency& d) noexcept {
    const auto stages = d.SrcStages | d.DstStages;
    const auto& features = device.EnabledFeatures.Core;
    return (features.geometryShader || !(stages & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT)) &&
           (features.tessellationShader || !(stages & (VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT)));
}

bool ValidDependency(const DeviceVulkan& device, const RenderPassDescriptionVulkan& desc, const Dependency& d) noexcept {
    if (!SupportsDependencyStages(device, d)) return false;
    const auto count = desc.Subpasses.size();
    const bool fromExternal = d.Source == VK_SUBPASS_EXTERNAL;
    const bool toExternal = d.Destination == VK_SUBPASS_EXTERNAL;
    constexpr auto framebuffer = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr auto nonGraphics = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    const bool viewLocal = d.Flags & VK_DEPENDENCY_VIEW_LOCAL_BIT;
    if ((!fromExternal && (d.Source >= count || (d.SrcStages & nonGraphics))) ||
        (!toExternal && (d.Destination >= count || (d.DstStages & nonGraphics))) ||
        (fromExternal && toExternal) || (!fromExternal && d.Source > d.Destination) ||
        !AreAccessFlagsSupportedVulkan(SubpassStages(d.SrcStages), d.SrcAccess) ||
        !AreAccessFlagsSupportedVulkan(SubpassStages(d.DstStages), d.DstAccess) ||
        (d.Flags & ~(VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT | VK_DEPENDENCY_DEVICE_GROUP_BIT)) ||
        (viewLocal && (fromExternal || toExternal || !desc.Subpasses[d.Source].ViewMask)) ||
        (d.ViewOffset && (!viewLocal || d.Source == d.Destination))) return false;
    if (d.Source == d.Destination) {
        if ((d.SrcStages & framebuffer) && (!(d.Flags & VK_DEPENDENCY_BY_REGION_BIT) || (d.DstStages & ~framebuffer))) return false;
        if (std::popcount(desc.Subpasses[d.Source].ViewMask) > 1 && !viewLocal) return false;
    }
    return true;
}

bool ValidBoundary(const AttachmentVulkan& a, bool initial, bool separate) noexcept {
    const auto state = initial ? a.Initial : a.Final;
    const auto stencil = initial ? a.StencilInitial : a.StencilFinal;
    const bool depth = IsDepthStencilFormat(a.Format);
    const bool hasStencil = GetTextureFormatAspects(a.Format).HasFlag(TextureAspect::Stencil);
    if (stencil) {
        if (!hasStencil || !separate) return false;
        switch (*stencil) {
            case VK_IMAGE_LAYOUT_UNDEFINED:
                if (!initial || a.StencilLoad == LoadAction::Load) return false;
                break;
            case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_GENERAL:
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: break;
            default: return false;
        }
    }
    switch (state) {
        case VK_IMAGE_LAYOUT_UNDEFINED: return initial && a.Load != LoadAction::Load && (stencil || !hasStencil || a.StencilLoad != LoadAction::Load);
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return !depth;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL: return depth && separate && (!hasStencil || stencil);
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return depth;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_GENERAL:
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return true;
        default: return false;
    }
}

TextureUses BoundaryUsage(VkImageLayout layout, bool input) noexcept {
    switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return TextureUse::RenderTarget;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return TextureUse::DepthStencilRead;
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return TextureUse::DepthStencilWrite;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return input ? TextureUses{} : TextureUses{TextureUse::Resource};
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return TextureUse::CopySource;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return TextureUse::CopyDestination;
        default: return {};
    }
}

TextureUses BoundaryUsage(const AttachmentVulkan& a, bool input) noexcept {
    return BoundaryUsage(a.Initial, input) | BoundaryUsage(a.Final, input) |
           BoundaryUsage(a.StencilInitial.value_or(VK_IMAGE_LAYOUT_UNDEFINED), input) |
           BoundaryUsage(a.StencilFinal.value_or(VK_IMAGE_LAYOUT_UNDEFINED), input);
}

// Render-pass compatibility ignores load/store operations and image layouts.
// Canonicalize attachment references with equivalent format and sample count.
LayoutKeyVulkan MakeKey(RenderPassDescriptionVulkan desc, bool compatibility) {
    HashCode hash;
    desc.Mode = DependencyModeVulkan::Manual;
    if (compatibility) desc.AutomaticExternalDependencies = true;
    hash.Add(desc.AutomaticExternalDependencies);
    for (auto& a : desc.Attachments) {
        if (compatibility) a = {.Format = a.Format, .Samples = a.Samples, .MayAlias = a.MayAlias};
        hash.Add(a.Format);
        hash.Add(a.Samples);
        hash.Add(a.Load);
        hash.Add(a.Store);
        hash.Add(a.StencilLoad);
        hash.Add(a.StencilStore);
        hash.Add(a.Initial);
        hash.Add(a.Final);
        hash.Add(a.StencilInitial.value_or(VK_IMAGE_LAYOUT_MAX_ENUM));
        hash.Add(a.StencilFinal.value_or(VK_IMAGE_LAYOUT_MAX_ENUM));
        hash.Add(a.MayAlias);
    }
    const auto hashRef = [&](Reference& r) {
        if (compatibility && Used(r)) {
            const auto& a = desc.Attachments[r.Attachment];
            const auto it = std::find_if(desc.Attachments.begin(), desc.Attachments.end(), [&](const auto& b) {
                return a.Format == b.Format && a.Samples == b.Samples;
            });
            r = {static_cast<uint32_t>(it - desc.Attachments.begin())};
        }
        hash.Add(r.Attachment);
        hash.Add(r.Layout);
        hash.Add(r.Aspects.value());
        hash.Add(r.StencilLayout.value_or(VK_IMAGE_LAYOUT_UNDEFINED));
    };
    for (auto& stage : desc.Subpasses) {
        if (compatibility && desc.Subpasses.size() == 1) {
            stage.Resolves.clear();
            stage.DepthStencilResolve = {};
            stage.DepthResolve = stage.StencilResolve = ResolveMode::None;
        }
        for (auto* refs : {&stage.Colors, &stage.Inputs, &stage.Resolves}) {
            if (compatibility)
                while (!refs->empty() && !Used(refs->back())) refs->pop_back();
            hash.Add(refs->size());
            for (auto& r : *refs) hashRef(r);
        }
        hashRef(stage.DepthStencil);
        hashRef(stage.DepthStencilResolve);
        hash.Add(stage.ViewMask);
        hash.Add(stage.DepthResolve);
        hash.Add(stage.StencilResolve);
        for (auto p : stage.Preserve) hash.Add(p);
    }
    for (const auto& dep : desc.Dependencies) {
        hash.Add(dep.Source);
        hash.Add(dep.Destination);
        hash.Add(dep.SrcStages);
        hash.Add(dep.DstStages);
        hash.Add(dep.SrcAccess);
        hash.Add(dep.DstAccess);
        hash.Add(dep.Flags);
        hash.Add(dep.ViewOffset);
    }
    for (auto mask : desc.CorrelatedViewMasks) hash.Add(mask);
    return {make_shared<const RenderPassDescriptionVulkan>(std::move(desc)), hash.ToHashCode()};
}

Dependency AliasDependency(const AttachmentUseVulkan& before, const AttachmentUseVulkan& after) noexcept {
    return {before.LastSubpass, after.FirstSubpass, before.LastStages, after.FirstStages, before.LastWrites, after.FirstAccess};
}

// Support queries and validation build the same plan as native creation. Compile out
// caller diagnostics for the native specialization, retaining construction and driver limits.
template <bool Check>
Support BuildPlan(DeviceVulkan& device, RenderPassDescriptionVulkan& desc, vector<AttachmentUseVulkan>& uses, vector<AttachmentSignature>& signatures) {
    const auto& limits = device.Properties.limits;
    const auto count = desc.Subpasses.size(), size = desc.Attachments.size();
    if (Check && desc.Mode != DependencyModeVulkan::Automatic && desc.Mode != DependencyModeVulkan::Manual) return {Status::Invalid, "unknown dependency mode"};
    if (!count || count >= VK_SUBPASS_EXTERNAL || size >= VK_ATTACHMENT_UNUSED) return {Status::Invalid, "invalid attachment or subpass count"};
    const bool separate = device.EnabledFeatures.Vulkan12.separateDepthStencilLayouts;
    const bool multiview = desc.Subpasses.front().ViewMask != 0;
    if (multiview && !device.EnabledFeatures.Vulkan11.multiview) return {Status::Unsupported, "multiview is not enabled"};
    if constexpr (Check) {
        uint32_t correlated = 0;
        for (auto mask : desc.CorrelatedViewMasks) {
            if (!multiview || (correlated & mask)) return {Status::Invalid, "invalid correlated view masks"};
            correlated |= mask;
        }
    }
    for (const auto& d : desc.Dependencies) {
        if constexpr (Check) {
            if (!ValidDependency(device, desc, d)) return {Status::Invalid, "invalid subpass dependency"};
        } else if (!SupportsDependencyStages(device, d)) {
            return {Status::Unsupported, "subpass dependency uses a disabled shader stage"};
        }
    }
    uses.resize(size);
    signatures.resize(count);
    for (size_t i = 0; i < size; ++i) {
        auto& a = desc.Attachments[i];
        if (a.StencilInitial || a.StencilFinal) {
            if (!separate) return {Status::Unsupported, "separate depth/stencil layouts are not enabled"};
            // The pNext structure specifies both boundaries. Combined layouts are not legal in it.
            const auto stencil = [](VkImageLayout layout) {
                if (layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL || layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL)
                    return VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
                if (layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL)
                    return VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
                return layout;
            };
            if (!a.StencilInitial) a.StencilInitial = stencil(a.Initial);
            if (!a.StencilFinal) a.StencilFinal = stencil(a.Final);
        }
        if constexpr (Check) {
            if (a.Format == TextureFormat::UNKNOWN || !EnumContains(a.Format) || !std::has_single_bit(a.Samples) || a.Samples > 64 ||
                !EnumContains(a.Load) || !EnumContains(a.Store) || !EnumContains(a.StencilLoad) || !EnumContains(a.StencilStore) ||
                !ValidBoundary(a, true, separate) || !ValidBoundary(a, false, separate)) return {Status::Invalid, "invalid attachment description"};
        }
    }
    vector<vector<Use>> history(size, vector<Use>(count));
    constexpr auto tests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    for (uint32_t i = 0; i < count; ++i) {
        auto& stage = desc.Subpasses[i];
        auto& signature = signatures[i];
        if (Check && bool(stage.ViewMask) != multiview) return {Status::Invalid, "all view masks must be zero or all nonzero"};
        if (uint32_t(std::bit_width(stage.ViewMask)) > device.ExtProperties.Vulkan11.maxMultiviewViewCount ||
            stage.Colors.size() > limits.maxColorAttachments || stage.Inputs.size() > limits.maxPerStageDescriptorInputAttachments)
            return {Status::Unsupported, "subpass exceeds device attachment or view limits"};
        if (!stage.Resolves.empty() && stage.Resolves.size() != stage.Colors.size()) return {Status::Invalid, "resolve and color arrays must have equal size"};
        // Unused slots carry no layout or extension chain into the native arrays.
        for (auto* slots : {&stage.Colors, &stage.Inputs, &stage.Resolves})
            for (auto& slot : *slots)
                if (!Used(slot)) slot = {};
        if (!Used(stage.DepthStencil)) stage.DepthStencil = {};
        if (!Used(stage.DepthStencilResolve)) stage.DepthStencilResolve = {};
        uint32_t samples{};
        const auto agree = [&](uint32_t n) {
            if (!samples) samples = n;
            return samples == n;
        };
        vector<std::optional<Reference>> refs(size);
        const auto bind = [&](Reference& r, VkImageLayout fallback, bool input = false) {
            if (r.Attachment >= size) return false;
            if (r.Layout == VK_IMAGE_LAYOUT_UNDEFINED) r.Layout = fallback;
            auto& seen = refs[r.Attachment];
            if (Check && seen && (seen->Layout != r.Layout || seen->StencilLayout != r.StencilLayout || !input)) return false;
            const auto aspects = GetTextureFormatAspects(desc.Attachments[r.Attachment].Format);
            if (!r.Aspects) r.Aspects = aspects;
            if (Check && ((r.Aspects & ~aspects) || (!input && r.Aspects != aspects))) return false;
            if (r.StencilLayout && !separate) return false;
            if constexpr (Check) {
                if (r.StencilLayout) {
                    const auto layout = *r.StencilLayout;
                    if (!aspects.HasFlag(TextureAspect::Stencil) ||
                        (layout != VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL && layout != VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL &&
                         layout != VK_IMAGE_LAYOUT_GENERAL && !(input && layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))) return false;
                }
            }
            if (!seen) seen = r;
            uses[r.Attachment].ViewMask |= stage.ViewMask;
            return true;
        };
        const auto touch = [&](const Reference& r, TextureUses usage, VkPipelineStageFlags stages, VkAccessFlags access, TextureAspects writes) {
            auto& use = uses[r.Attachment];
            use.Usage |= usage;
            use.Writes |= writes;
            auto& h = history[r.Attachment][i];
            h.Stages |= stages;
            h.Access |= access;
            h.Writes |= writes;
            h.Views = stage.ViewMask ? stage.ViewMask : 1u;
            h.Layout = r.Layout;
            h.StencilLayout = r.StencilLayout;
            if (access & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT) {
                h.Inputs |= r.Aspects;
                use.Input = true;
            }
            if (use.FirstSubpass == VK_SUBPASS_EXTERNAL) use.FirstSubpass = i;
            use.LastSubpass = i;
        };
        for (size_t slot = 0; slot < stage.Colors.size(); ++slot) {
            auto& c = stage.Colors[slot];
            if (!Used(c)) {
                if (Check && !stage.Resolves.empty() && Used(stage.Resolves[slot])) return {Status::Invalid, "resolve references an unused color slot"};
                signature.Colors.push_back(TextureFormat::UNKNOWN);
                continue;
            }
            if (!bind(c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) ||
                (Check && c.Layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && c.Layout != VK_IMAGE_LAYOUT_GENERAL) ||
                c.Aspects != TextureAspect::Color || !agree(desc.Attachments[c.Attachment].Samples))
                return {Status::Invalid, "invalid color reference or inconsistent sample count"};
            signature.Colors.push_back(desc.Attachments[c.Attachment].Format);
            touch(c, TextureUse::RenderTarget, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, TextureAspect::Color);
            if (stage.Resolves.empty() || !Used(stage.Resolves[slot])) continue;
            auto& r = stage.Resolves[slot];
            if (!bind(r, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) || samples == 1 ||
                (Check && r.Layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && r.Layout != VK_IMAGE_LAYOUT_GENERAL) ||
                desc.Attachments[r.Attachment].Samples != 1 || desc.Attachments[r.Attachment].Format != desc.Attachments[c.Attachment].Format)
                return {Status::Invalid, "invalid color resolve"};
            touch(r, TextureUse::RenderTarget, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, TextureAspect::Color);
        }
        auto& d = stage.DepthStencil;
        auto& resolve = stage.DepthStencilResolve;
        if (Used(d)) {
            if (!bind(d, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) || !d.Aspects.HasFlag(TextureAspect::Depth) ||
                !agree(desc.Attachments[d.Attachment].Samples)) return {Status::Invalid, "invalid depth/stencil reference"};
            const bool split = d.Layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || d.Layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
            if (split ? !separate || (d.Aspects.HasFlag(TextureAspect::Stencil) && !d.StencilLayout)
                      : d.Layout != VK_IMAGE_LAYOUT_GENERAL && d.Layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                            d.Layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL && d.Layout != VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL &&
                            d.Layout != VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL)
                return {Status::Invalid, "invalid depth/stencil layout"};
            const auto& attachment = desc.Attachments[d.Attachment];
            signature.DepthStencil = attachment.Format;
            const auto usage = DepthViewUsageVulkan(d);
            auto writes = d.Aspects;
            if (IsDepthReadOnly(usage)) writes &= ~TextureAspects{TextureAspect::Depth};
            if (IsStencilReadOnly(usage)) writes &= ~TextureAspects{TextureAspect::Stencil};
            TextureUses features{};
            if (writes) features |= TextureUse::DepthStencilWrite;
            if (writes != d.Aspects) features |= TextureUse::DepthStencilRead;
            touch(d, features, tests, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | (writes ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0), writes);
        }
        if (Used(resolve) != (stage.DepthResolve != ResolveMode::None || stage.StencilResolve != ResolveMode::None))
            return {Status::Invalid, "missing depth/stencil resolve mode or attachment"};
        if (Used(resolve)) {
            if (!Used(d) || !bind(resolve, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) || samples == 1 ||
                (resolve.Layout != VK_IMAGE_LAYOUT_GENERAL && resolve.Layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                 !(resolve.Layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL && separate)) ||
                desc.Attachments[resolve.Attachment].Samples != 1 || desc.Attachments[resolve.Attachment].Format != *signature.DepthStencil)
                return {Status::Invalid, "invalid depth/stencil resolve"};
            if (Check && stage.StencilResolve != ResolveMode::None && IsStencilReadLayout(resolve.StencilLayout.value_or(resolve.Layout)))
                return {Status::Invalid, "cannot resolve into a read-only stencil aspect"};
            const auto support = device.QueryAttachmentResolveSupport(*signature.DepthStencil, samples);
            const auto valid = [](ResolveMode mode, ResolveModes modes) {
                return mode == ResolveMode::None || (std::has_single_bit(uint32_t(mode)) && modes.HasFlag(mode));
            };
            if (!valid(stage.DepthResolve, support.DepthModes) || !valid(stage.StencilResolve, support.StencilModes) ||
                (d.Aspects.HasFlag(TextureAspect::Stencil) && stage.DepthResolve != stage.StencilResolve &&
                 (!support.IndependentResolve && !(support.IndependentResolveNone && (stage.DepthResolve == ResolveMode::None || stage.StencilResolve == ResolveMode::None)))))
                return {Status::Unsupported, "unsupported depth/stencil resolve modes"};
            TextureAspects writes{};
            if (stage.DepthResolve != ResolveMode::None) writes |= TextureAspect::Depth;
            if (stage.StencilResolve != ResolveMode::None) writes |= TextureAspect::Stencil;
            // Fixed-function resolves read the multisample attachment and
            // access the destination at COLOR_ATTACHMENT_OUTPUT, even for depth.
            touch(d, {}, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, {});
            touch(resolve, TextureUse::DepthStencilWrite, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, writes);
        }
        signature.Samples = samples ? samples : 1;
        for (auto& input : stage.Inputs) {
            if (!Used(input)) continue;
            if (input.Attachment >= size) return {Status::Invalid, "invalid input attachment"};
            const auto& a = desc.Attachments[input.Attachment];
            const bool depth = IsDepthStencilFormat(a.Format);
            if (!input.Aspects && depth) input.Aspects = TextureAspect::Depth;
            if (input.Layout == VK_IMAGE_LAYOUT_UNDEFINED && refs[input.Attachment]) {
                input.Layout = refs[input.Attachment]->Layout;
                if (!input.StencilLayout) input.StencilLayout = refs[input.Attachment]->StencilLayout;
            }
            if (!bind(input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true)) return {Status::Invalid, "invalid input attachment"};
            if constexpr (Check) {
                if ((input.Layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && input.Layout != VK_IMAGE_LAYOUT_GENERAL &&
                     !(depth && (IsDepthReadLayout(input.Layout) || IsStencilReadLayout(input.Layout)))) ||
                    !std::has_single_bit(input.Aspects.value())) return {Status::Invalid, "invalid input reference or layout"};
            }
            const auto aspectLayout = input.Aspects == TextureAspect::Stencil ? input.StencilLayout.value_or(input.Layout) : input.Layout;
            if (Check && depth && aspectLayout != VK_IMAGE_LAYOUT_GENERAL && aspectLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                !(input.Aspects == TextureAspect::Stencil ? IsStencilReadLayout(aspectLayout) : IsDepthReadLayout(aspectLayout)))
                return {Status::Invalid, "input aspect is not readable in the specified layout"};
            if (!separate && (aspectLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL || aspectLayout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL))
                return {Status::Unsupported, "separate depth/stencil layouts are not enabled"};
            if (Check && (history[input.Attachment][i].Writes & input.Aspects) && aspectLayout != VK_IMAGE_LAYOUT_GENERAL)
                return {Status::Invalid, "feedback requires a common GENERAL layout"};
            touch(input, {}, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, {});
        }
        if constexpr (Check) {
            std::sort(stage.Preserve.begin(), stage.Preserve.end());
            if (std::adjacent_find(stage.Preserve.begin(), stage.Preserve.end()) != stage.Preserve.end())
                return {Status::Invalid, "duplicate preserve reference"};
        }
        for (auto p : stage.Preserve)
            if (p >= size || (Check && refs[p])) return {Status::Invalid, "cannot preserve an active or missing attachment"};
    }

    // A declared self-dependency authorizes a barrier but does not execute it.
    // Only cross-subpass dependencies are generated here.
    const bool automatic = desc.Mode == DependencyModeVulkan::Automatic;
    VkPipelineStageFlags externalStages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const auto& queues = device.Queues[static_cast<size_t>(QueueType::Direct)];
    if (!queues.empty() && std::ranges::all_of(queues, [](const auto& q) { return (q->QueueFlags & VK_QUEUE_COMPUTE_BIT) != 0; }))
        externalStages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    const auto ensure = [&](const Dependency& dependency) {
        if (std::ranges::any_of(desc.Dependencies, [&](const auto& d) {
                return Covers(d, dependency) && !d.ViewOffset && (dependency.Flags || !(d.Flags & (VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT)));
            })) return true;
        const bool external = dependency.Source == VK_SUBPASS_EXTERNAL || dependency.Destination == VK_SUBPASS_EXTERNAL;
        if (external ? !desc.AutomaticExternalDependencies : !automatic) return false;
        auto it = std::ranges::find_if(desc.Dependencies, [&](const auto& d) {
            return d.Source == dependency.Source && d.Destination == dependency.Destination && d.Flags == dependency.Flags && d.ViewOffset == 0;
        });
        if (it == desc.Dependencies.end())
            desc.Dependencies.push_back(dependency);
        else {
            it->SrcStages |= dependency.SrcStages;
            it->DstStages |= dependency.DstStages;
            it->SrcAccess |= dependency.SrcAccess;
            it->DstAccess |= dependency.DstAccess;
        }
        return true;
    };
    uint32_t transitionMask = 0;
    for (const auto& stage : desc.Subpasses) transitionMask |= stage.ViewMask;
    for (uint32_t index = 0; index < size; ++index) {
        const auto& a = desc.Attachments[index];
        auto& use = uses[index];
        use.TransitionMask = transitionMask;
        if (!use.IsUsed()) continue;
        // A depth format alone does not imply depth/stencil attachment usage.
        // Dedicated read-only layouts require that bit even for input-only slots.
        if (IsDepthStencilFormat(a.Format) && !(use.Usage & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite)) &&
            (std::ranges::any_of(history[index], [](const Use& step) {
                return IsDepthReadLayout(step.Layout) || IsStencilReadLayout(step.StencilLayout.value_or(step.Layout));
            }))) use.Usage |= TextureUse::DepthStencilRead;
        auto required = use.Usage | BoundaryUsage(a, use.Input);
        if (use.Input) required |= TextureUse::PixelLocal;
        const auto support = device.QueryTextureSupport({TextureDimension::Dim2D, a.Format, required});
        if (!support.Supported || !(support.SampleCounts.value() & a.Samples)) return {Status::Unsupported, "attachment format, samples or usage unsupported"};
        const bool depth = IsDepthStencilFormat(a.Format);
        const auto primary = depth ? TextureAspect::Depth : TextureAspect::Color;
        const bool stencil = GetTextureFormatAspects(a.Format).HasFlag(TextureAspect::Stencil);
        if (a.Load == LoadAction::Load) use.Reads |= primary;
        if (a.Load == LoadAction::Clear) use.Writes |= primary;
        if (stencil && a.StencilLoad == LoadAction::Load) use.Reads |= TextureAspect::Stencil;
        if (stencil && a.StencilLoad == LoadAction::Clear) use.Writes |= TextureAspect::Stencil;
        auto& steps = history[index];
        // With multiview each view has its own first and last reference.
        // A write to a different view cannot initialize an input.
        uint32_t seen = 0;
        for (auto& step : steps) {
            if (!step.Views) continue;
            if (step.Writes.HasFlag(primary)) use.PrimaryWriteMask |= step.Views;
            if (step.Writes.HasFlag(TextureAspect::Stencil)) use.StencilWriteMask |= step.Views;
            if constexpr (Check) {
                if ((!use.Reads.HasFlag(primary) && step.Inputs.HasFlag(primary) && (step.Views & ~use.PrimaryWriteMask)) ||
                    (!use.Reads.HasFlag(TextureAspect::Stencil) && step.Inputs.HasFlag(TextureAspect::Stencil) && (step.Views & ~use.StencilWriteMask)))
                    return {Status::Invalid, "input attachment view has no load or prior writer"};
            }
            step.First = (step.Views & ~seen) != 0;
            if (!step.First) continue;
            if constexpr (Check) {
                if ((a.Load == LoadAction::Clear && !step.Writes.HasFlag(primary)) ||
                    (stencil && a.StencilLoad == LoadAction::Clear && !step.Writes.HasFlag(TextureAspect::Stencil)))
                    return {Status::Invalid, "cannot clear a read-only attachment aspect"};
            }
            step.Stages |= depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            if (use.Reads) step.Access |= depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
            // CLEAR and DONT_CARE load operations write at the load stage. A
            // depth/stencil resolve itself writes at COLOR_ATTACHMENT_OUTPUT.
            if (a.Load != LoadAction::Load || (stencil && a.StencilLoad != LoadAction::Load))
                step.Access |= depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            seen |= step.Views;
        }
        seen = 0;
        for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
            it->Last = (it->Views & ~seen) != 0;
            if (!it->Last) continue;
            // Even DONT_CARE stores synchronize as writes on input-only subpasses.
            it->Stages |= depth ? VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            it->Access |= depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            seen |= it->Views;
        }
        use.FirstStages = steps[use.FirstSubpass].Stages;
        use.FirstAccess = steps[use.FirstSubpass].Access;
        use.LastStages = steps[use.LastSubpass].Stages;
        use.LastWrites = steps[use.LastSubpass].Access & (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        uint32_t previous = VK_SUBPASS_EXTERNAL;
        uint32_t resolvedOnly = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& current = steps[i];
            if (!current.Stages) continue;
            // Sync validation can treat the first non-resolve reference to a
            // depth/stencil resolve target as its load. Cover both references
            // without losing the actual resolve-to-consumer dependency.
            if (desc.AutomaticExternalDependencies && depth) {
                if (desc.Subpasses[i].DepthStencilResolve.Attachment == index) {
                    if (current.First) resolvedOnly |= current.Views;
                } else if (resolvedOnly & current.Views) {
                    ensure({VK_SUBPASS_EXTERNAL, i, externalStages, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT});
                    resolvedOnly &= ~current.Views;
                }
            }
            if (desc.AutomaticExternalDependencies && current.First)
                ensure({VK_SUBPASS_EXTERNAL, i, externalStages, current.Stages,
                        VK_ACCESS_MEMORY_WRITE_BIT, current.Access});
            if (desc.AutomaticExternalDependencies && current.Last)
                ensure({i, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, externalStages,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT});
            if (previous != VK_SUBPASS_EXTERNAL) {
                for (uint32_t gap = previous + 1; gap < i; ++gap) {
                    auto& preserve = desc.Subpasses[gap].Preserve;
                    if (std::ranges::find(preserve, index) == preserve.end()) {
                        if (!automatic) return {Status::Invalid, "missing preserve attachment between uses"};
                        preserve.push_back(index);
                    }
                }
                auto pending = current.Views;
                for (uint32_t prior = i; pending && prior-- > 0;) {
                    const auto& before = steps[prior];
                    if (!(before.Views & pending)) continue;
                    const bool transition = before.Layout != current.Layout || before.StencilLayout != current.StencilLayout;
                    if (!before.Writes && !current.Writes && !transition) continue;
                    const VkAccessFlags writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    if (!ensure({prior, i, before.Stages, current.Stages, before.Access & writes, current.Access, VK_DEPENDENCY_BY_REGION_BIT}))
                        return {Status::Invalid, "missing attachment dependency"};
                    if (before.Writes) pending &= ~before.Views;
                }
            }
            previous = i;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        auto& preserve = desc.Subpasses[i].Preserve;
        std::sort(preserve.begin(), preserve.end());
        for (auto p : preserve) {
            // A preserving subpass must depend on an earlier use or preserve.
            const auto prior = [&](uint32_t j) {
                return j < i && (history[p][j].Stages || std::ranges::binary_search(desc.Subpasses[j].Preserve, p));
            };
            if (std::ranges::any_of(desc.Dependencies, [&](const auto& d) { return d.Destination == i && prior(d.Source); })) continue;
            uint32_t j = i;
            while (j && !prior(j - 1)) --j;
            if (!automatic || !j) return {Status::Invalid, "preserved attachment needs an earlier use and dependency"};
            ensure({j - 1, i, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 0, VK_DEPENDENCY_BY_REGION_BIT});
        }
    }
    // Aliasable slots can be rebound every frame. Provide non-local ordering
    // for disjoint lifetimes, then verify actual overlaps at binding time.
    if (automatic) {
        for (uint32_t i = 0; i < size; ++i) {
            if (!desc.Attachments[i].MayAlias || !uses[i].IsUsed()) continue;
            for (uint32_t j = 0; j < size; ++j)
                if (desc.Attachments[j].MayAlias && uses[j].IsUsed() && uses[i].LastSubpass < uses[j].FirstSubpass &&
                    desc.Attachments[j].Initial == VK_IMAGE_LAYOUT_UNDEFINED) ensure(AliasDependency(uses[i], uses[j]));
        }
    }
    for (size_t i = 0; i < size; ++i) uses[i].Steps = std::move(history[i]);
    return {};
}

Nullable<DeviceVulkan*> NativeDevice(Device& device) noexcept {
    if (device.GetBackend() != GpuBackend::Vulkan || device.IsDeviceLost()) return nullptr;
    return dynamic_cast<DeviceVulkan*>(detail::UnwrapValidationObject(&device).Get());
}

}  // namespace

bool AttachmentUseVulkan::IsUsed() const noexcept { return FirstSubpass != VK_SUBPASS_EXTERNAL; }

uint32_t RasterSubpassVulkan::GetTimestampQueryWidth() const noexcept {
    return ViewMask ? static_cast<uint32_t>(std::popcount(ViewMask)) : 1u;
}

bool LayoutKeyVulkan::operator==(const LayoutKeyVulkan& other) const noexcept {
    return Description == other.Description ||
           (Hash == other.Hash && Description && other.Description && *Description == *other.Description);
}

bool SubpassTargetVulkan::operator==(const SubpassTargetVulkan& other) const noexcept {
    if (Index != other.Index) return false;
    if (Layout == other.Layout) return true;
    if (!Layout || !other.Layout || &Layout->GetDevice() != &other.Layout->GetDevice() ||
        Layout->GetCompatibilityKey() != other.Layout->GetCompatibilityKey() ||
        Index >= Layout->GetDesc().Subpasses.size() || Layout->GetSignature(Index) != other.Layout->GetSignature(Index)) return false;
    // Vulkan compatibility ignores layouts. The engine also checks write
    // permissions and the shader's numeric input type when creating a PSO.
    // A cache hit or a later bind must preserve those checks.
    const auto& a = Layout->GetDesc().Subpasses[Index];
    const auto& b = other.Layout->GetDesc().Subpasses[Index];
    if (Used(a.DepthStencil) && DepthViewUsageVulkan(a.DepthStencil) != DepthViewUsageVulkan(b.DepthStencil)) return false;
    for (size_t i = 0; i < std::min(a.Inputs.size(), b.Inputs.size()); ++i)
        if (Used(a.Inputs[i]) && a.Inputs[i].Aspects != b.Inputs[i].Aspects) return false;
    return true;
}

RenderPassLayoutVulkan::RenderPassLayoutVulkan(Device& owner, DeviceVulkan& device) noexcept : TiledPassLayout(owner, true), _device(&device) {}
RenderPassLayoutVulkan::~RenderPassLayoutVulkan() noexcept = default;
const RenderPassDescriptionVulkan& RenderPassLayoutVulkan::GetDesc() const noexcept { return *_pass->Key.Layout.Description; }
const LayoutKeyVulkan& RenderPassLayoutVulkan::GetCompatibilityKey() const noexcept { return _compatibility; }
const AttachmentUseVulkan& RenderPassLayoutVulkan::GetAttachmentUse(uint32_t index) const noexcept { return _uses[index]; }
std::span<const uint32_t> RenderPassLayoutVulkan::GetAttachmentOrder() const noexcept { return _order; }
const AttachmentSignature& RenderPassLayoutVulkan::GetSignature(uint32_t subpass) const noexcept { return _signatures[subpass]; }
DeviceVulkan& RenderPassLayoutVulkan::GetDevice() const noexcept { return *_device; }
NativeRenderPassVulkan& RenderPassLayoutVulkan::GetPass() const noexcept { return *_pass; }
bool RenderPassLayoutVulkan::CoversDependency(const Dependency& barrier) const noexcept {
    if (!ValidDependency(*_device, GetDesc(), barrier)) return false;
    return std::ranges::any_of(GetDesc().Dependencies, [&](const auto& d) {
        return Covers(d, barrier) && d.Flags == barrier.Flags && d.ViewOffset == barrier.ViewOffset;
    });
}

bool RenderPassLayoutVulkan::AllowsAliasing(uint32_t first, uint32_t second) const noexcept {
    if (first >= _uses.size() || second >= _uses.size() || first == second) return false;
    if (_uses[first].FirstSubpass > _uses[second].FirstSubpass) std::swap(first, second);
    const auto& a = _uses[first];
    const auto& b = _uses[second];
    const auto& slots = GetDesc().Attachments;
    return a.IsUsed() && b.IsUsed() &&
           (slots[first].MayAlias && slots[second].MayAlias && slots[second].Initial == VK_IMAGE_LAYOUT_UNDEFINED &&
            a.LastSubpass < b.FirstSubpass && CoversDependency(AliasDependency(a, b)));
}

RenderPassSupportVulkan RenderPassLayoutVulkan::QuerySupport(Device& device, const RenderPassDescriptionVulkan& desc) {
    auto native = NativeDevice(device);
    if (!native) return {Status::Unsupported, "requires a live Vulkan device"};
    auto plan = desc;
    vector<AttachmentUseVulkan> uses;
    vector<AttachmentSignature> signatures;
    return BuildPlan<true>(*native.Get(), plan, uses, signatures);
}

Nullable<shared_ptr<const RenderPassLayoutVulkan>> RenderPassLayoutVulkan::Create(
    Device& device, const RenderPassDescriptionVulkan& desc, std::string_view name, Nullable<RenderPassSupportVulkan*> status) {
    const auto fail = [&](Support error) -> Nullable<shared_ptr<const RenderPassLayoutVulkan>> {
        if (status) *status.Get() = error;
        if (error.Status != Status::Invalid || !detail::ReportRenderPassError(device, "CreateRenderPassLayout", error.Reason))
            RADRAY_ERR_LOG("Vulkan RenderPass '{}': {}", name, error.Reason);
        return nullptr;
    };
    auto native = NativeDevice(device);
    if (!native) return fail({Status::Unsupported, "requires a live Vulkan device"});
    auto plan = desc;
    shared_ptr<RenderPassLayoutVulkan> layout{new RenderPassLayoutVulkan(device, *native.Get())};
    auto support = &device == native.Get() ? BuildPlan<false>(*native.Get(), plan, layout->_uses, layout->_signatures)
                                           : BuildPlan<true>(*native.Get(), plan, layout->_uses, layout->_signatures);
    if (support.Status != Status::Supported) return fail(support);
    layout->_order.resize(layout->_uses.size());
    std::iota(layout->_order.begin(), layout->_order.end(), 0u);
    std::ranges::sort(layout->_order, {}, [&](uint32_t i) { return layout->_uses[i].FirstSubpass; });
    layout->_compatibility = MakeKey(plan, true);
    RenderPassExecutionKeyVulkan key;
    key.Layout = MakeKey(std::move(plan), false);
    layout->_pass = native.Get()->RenderPassCache->Acquire(key, name);
    if (!layout->_pass) return fail({Status::CreationFailed, "native render pass creation failed"});
    if (!layout->PrepareExecution(name)) return fail({Status::CreationFailed, "incompatible execution render pass"});
    if (status) *status.Get() = {};
    return shared_ptr<const RenderPassLayoutVulkan>{std::move(layout)};
}

namespace {
TextureLayout SharedBoundary(VkImageLayout layout, bool input) noexcept {
    using enum TextureLayout;
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED: return Undefined;
        case VK_IMAGE_LAYOUT_GENERAL: return Common;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return RenderTarget;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL: return DepthStencilWrite;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL: return input ? PixelLocalRead : DepthStencilRead;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL: return DepthReadStencilWrite;
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return DepthWriteStencilRead;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return CopySource;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return CopyDest;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return input ? PixelLocalRead : ShaderRead;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return Present;
        default: return Undefined;
    }
}
}  // namespace

bool RenderPassLayoutVulkan::PrepareExecution(std::string_view name) {
    const auto& desc = GetDesc();
    _externalDependencies = desc.AutomaticExternalDependencies;
    _stageSignatures = _signatures;
    _attachmentOrder = _order;
    bool variant = false;
    for (uint32_t i = 0; i < desc.Attachments.size(); ++i) {
        const auto& a = desc.Attachments[i];
        _description.Attachments.push_back({a.Format, a.Samples, a.Load, a.Store, a.StencilLoad, a.StencilStore, a.MayAlias});
        const auto& u = _uses[i];
        auto& use = _attachmentUses.emplace_back();
        use.Usage = u.Usage;
        use.Input = u.Input;
        use.ViewMask = u.ViewMask;
        use.TransitionMask = u.TransitionMask;
        use.FirstStage = u.FirstSubpass;
        use.LastStage = u.LastSubpass;
        use.Steps.reserve(u.Steps.size());
        for (const auto& step : u.Steps) {
            auto& mapped = use.Steps.emplace_back(TiledAttachmentStep{step.Writes, step.Inputs, step.Views});
            if (step.Stages & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) mapped.Stages |= PipelineStage::ColorAttachment;
            if (step.Stages & (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)) mapped.Stages |= PipelineStage::DepthStencil;
            if (step.Stages & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) mapped.Stages |= PipelineStage::PixelShader;
            if (step.Access & VK_ACCESS_COLOR_ATTACHMENT_READ_BIT) mapped.Access |= AccessFlag::ColorRead;
            if (step.Access & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) mapped.Access |= AccessFlag::ColorWrite;
            if (step.Access & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT) mapped.Access |= AccessFlag::DepthStencilRead;
            if (step.Access & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) mapped.Access |= AccessFlag::DepthStencilWrite;
            if (step.Access & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT) mapped.Access |= AccessFlag::PixelLocalRead;
        }
        use.Initial = SharedBoundary(a.Initial, u.Input);
        use.Final = SharedBoundary(a.Final, u.Input);
        use.StencilInitial = SharedBoundary(a.StencilInitial.value_or(a.Initial), u.Input);
        use.StencilFinal = SharedBoundary(a.StencilFinal.value_or(a.Final), u.Input);
        variant |= !u.IsUsed() && (a.Initial != a.Final || a.StencilInitial != a.StencilFinal);
    }
    for (const auto& s : desc.Subpasses) {
        auto& stage = _description.Stages.emplace_back();
        for (const auto& ref : s.Colors) stage.Colors.push_back({ref.Attachment, ref.Aspects});
        for (const auto& ref : s.Inputs) stage.Inputs.push_back({ref.Attachment, ref.Aspects});
        for (const auto& ref : s.Resolves) stage.Resolves.push_back({ref.Attachment, ref.Aspects});
        stage.DepthStencil = {s.DepthStencil.Attachment, s.DepthStencil.Aspects, IsDepthReadLayout(s.DepthStencil.Layout)};
        stage.DepthStencilResolve = {s.DepthStencilResolve.Attachment, s.DepthStencilResolve.Aspects};
        stage.DepthResolve = s.DepthResolve;
        stage.StencilResolve = s.StencilResolve;
        stage.ViewMask = s.ViewMask;
    }
    if (!variant) return true;
    // Unused slots have no subpass dependency. Move their transitions to RDG.
    auto execution = desc;
    for (uint32_t i = 0; i < execution.Attachments.size(); ++i) {
        if (_uses[i].IsUsed()) continue;
        auto& a = execution.Attachments[i];
        a.Initial = a.Final;
        a.StencilInitial = a.StencilFinal;
    }
    _execution = Create(_owner, execution, name).Release();
    return _execution && _execution->GetCompatibilityKey() == _compatibility;
}

Nullable<shared_ptr<const TiledPassLayout>> CreateTiledLayoutVulkan(Device& device, const TiledPassLayoutDesc& desc, std::string_view name) {
    if (device.IsDeviceLost()) return nullptr;
    RenderPassDescriptionVulkan native;
    for (const auto& a : desc.Attachments) {
        const auto layout = IsDepthStencilFormat(a.Format) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        native.Attachments.push_back({a.Format, a.Samples, a.Load, a.Store, a.StencilLoad, a.StencilStore, VK_IMAGE_LAYOUT_UNDEFINED, layout, {}, {}, a.MayAlias});
    }
    vector<bool> seen(desc.Attachments.size());
    for (const auto& stage : desc.Stages) {
        auto& out = native.Subpasses.emplace_back();
        const auto convert = [&](TiledAttachmentReference ref, VkImageLayout layout) -> Reference {
            if (ref.Attachment == TiledAttachmentReference::Unused) return {};
            if (ref.Attachment < native.Attachments.size()) {
                auto& a = native.Attachments[ref.Attachment];
                if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && IsDepthStencilFormat(a.Format)) layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                if (!seen[ref.Attachment] && (a.Load == LoadAction::Load || a.StencilLoad == LoadAction::Load)) a.Initial = layout;
                seen[ref.Attachment] = true;
                a.Final = layout;
            }
            return {ref.Attachment, layout, ref.Aspects};
        };
        for (const auto& c : stage.Colors) out.Colors.push_back(convert(c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
        for (const auto& c : stage.Resolves) out.Resolves.push_back(convert(c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
        out.DepthStencil = convert(stage.DepthStencil, stage.DepthStencil.ReadOnly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        out.DepthStencilResolve = convert(stage.DepthStencilResolve, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        for (const auto& input : stage.Inputs) out.Inputs.push_back(convert(input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        out.DepthResolve = stage.DepthResolve;
        out.StencilResolve = stage.StencilResolve;
        out.ViewMask = stage.ViewMask;
    }
    auto result = RenderPassLayoutVulkan::Create(device, native, name);
    if (!result) return nullptr;
    return shared_ptr<const TiledPassLayout>{result.Release()};
}

bool RenderPassLayoutVulkan::CoversStorageDependency(uint32_t source, uint32_t destination, PipelineStages srcStages, PipelineStages dstStages, AccessFlags src, AccessFlags dst) const noexcept {
    return CoversDependency({source, destination, PipelineStagesToVulkan(srcStages), PipelineStagesToVulkan(dstStages), AccessToVulkan(src), AccessToVulkan(dst)});
}
bool RenderPassLayoutVulkan::CompatibleStage(const TiledPassLayout& other, uint32_t index) const noexcept {
    const auto* layout = dynamic_cast<const RenderPassLayoutVulkan*>(&other);
    return layout && SubpassTargetVulkan{shared_from_this(), index} == SubpassTargetVulkan{layout->shared_from_this(), index};
}
TextureLayout RenderPassLayoutVulkan::InputLayout(uint32_t stage, uint32_t slot) const noexcept {
    const auto layout = InputViewLayoutVulkan(GetDesc().Subpasses[stage].Inputs[slot]);
    if (layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL) return TextureLayout::PixelLocalRead;
    return SharedBoundary(layout, false);
}
Nullable<unique_ptr<GraphicsPipelineState>> RenderPassLayoutVulkan::CreatePipeline(const GraphicsPipelineStateDescriptor& desc, uint32_t index) const noexcept {
    return CreateGraphicsPipelineStateVulkan(_owner, desc, {shared_from_this(), index});
}
Nullable<unique_ptr<GraphicsCommandEncoder>> RenderPassLayoutVulkan::BeginTiledPass(CommandBuffer& command, const RenderPassBeginDescriptor& desc, std::span<const BoundTiledAttachment> attachments) const noexcept {
    if (attachments.size() != _description.Attachments.size()) {
        detail::ReportRenderPassError(_owner, "BeginTiledPass", "wrong number of bound attachments");
        return nullptr;
    }
    InlineVector<BoundAttachmentVulkan, 16> bound;
    for (const auto& a : attachments) {
        VkClearValue clear{};
        if (const auto* color = std::get_if<ColorClearValue>(&a.Clear)) {
            const auto format = _description.Attachments[bound.size()].Format;
            for (uint32_t c = 0; c < 4; ++c) {
                if (IsUintFormat(format))
                    clear.color.uint32[c] = static_cast<uint32_t>(color->Value[c]);
                else if (IsSintFormat(format))
                    clear.color.int32[c] = static_cast<int32_t>(color->Value[c]);
                else
                    clear.color.float32[c] = color->Value[c];
            }
        } else {
            const auto ds = std::get<DepthStencilClearValue>(a.Clear);
            clear.depthStencil = {ds.Depth, ds.Stencil};
        }
        bound.push_back({a.View, clear});
    }
    return BeginRenderPassVulkan(command, desc, {_execution ? _execution : shared_from_this(), {bound.data(), bound.size()}});
}
bool RenderPassLayoutVulkan::NextTiledStage(GraphicsCommandEncoder& encoder) const noexcept { return NextSubpassVulkan(encoder); }
bool RenderPassLayoutVulkan::IsStageValid(GraphicsCommandEncoder& encoder, uint32_t index) const noexcept { return IsSubpassValidVulkan(encoder, index); }

VkImageLayout InputViewLayoutVulkan(const Reference& ref) noexcept {
    return ref.Aspects == TextureAspect::Stencil ? ref.StencilLayout.value_or(ref.Layout) : ref.Layout;
}

TextureViewUsage DepthViewUsageVulkan(const Reference& ref) noexcept {
    const bool depth = IsDepthReadLayout(ref.Layout);
    const bool stencil = !ref.Aspects.HasFlag(TextureAspect::Stencil) ? depth : IsStencilReadLayout(ref.StencilLayout.value_or(ref.Layout));
    if (depth && stencil) return TextureViewUsage::DepthRead;
    if (depth) return TextureViewUsage::DepthReadStencilWrite;
    if (stencil) return TextureViewUsage::DepthWriteStencilRead;
    return TextureViewUsage::DepthWrite;
}

VkRenderPass CreateNativeRenderPassVulkan(DeviceVulkan& device, const RenderPassDescriptionVulkan& desc) {
    vector<VkAttachmentDescription2> attachments(desc.Attachments.size());
    vector<VkAttachmentDescriptionStencilLayout> stencilDescriptions(attachments.size());
    for (size_t i = 0; i < attachments.size(); ++i) {
        const auto& a = desc.Attachments[i];
        auto& native = attachments[i];
        native = {VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, nullptr, a.MayAlias ? VkAttachmentDescriptionFlags(VK_ATTACHMENT_DESCRIPTION_MAY_ALIAS_BIT) : 0u,
                  MapType(a.Format), MapSampleCount(a.Samples), MapType(a.Load), MapType(a.Store), MapType(a.StencilLoad), MapType(a.StencilStore),
                  a.Initial, a.Final};
        if (a.StencilInitial || a.StencilFinal) {
            auto& stencil = stencilDescriptions[i];
            stencil = {VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT, nullptr,
                       a.StencilInitial.value_or(a.Initial), a.StencilFinal.value_or(a.Final)};
            native.pNext = &stencil;
        }
    }
    struct References {
        vector<VkAttachmentReference2> Colors, Inputs, Resolves;
        VkAttachmentReference2 Depth{}, Resolved{};
        VkSubpassDescriptionDepthStencilResolve Resolve{};
        vector<VkAttachmentReferenceStencilLayout> Stencils;
    };
    vector<References> storage(desc.Subpasses.size());
    vector<VkSubpassDescription2> stages(storage.size());
    for (size_t i = 0; i < stages.size(); ++i) {
        const auto& stage = desc.Subpasses[i];
        auto& refs = storage[i];
        refs.Stencils.reserve(stage.Inputs.size() + 2);
        const auto make = [&](const Reference& r) {
            VkAttachmentReference2 result{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, r.Attachment, r.Layout, r.Aspects.value()};
            if (r.StencilLayout) {
                refs.Stencils.push_back({VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT, nullptr, *r.StencilLayout});
                result.pNext = &refs.Stencils.back();
            }
            return result;
        };
        for (const auto& c : stage.Colors) refs.Colors.push_back(make(c));
        for (const auto& in : stage.Inputs) refs.Inputs.push_back(make(in));
        for (const auto& r : stage.Resolves) refs.Resolves.push_back(make(r));
        refs.Depth = make(stage.DepthStencil);
        auto& native = stages[i];
        native.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
        native.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        native.viewMask = stage.ViewMask;
        native.inputAttachmentCount = static_cast<uint32_t>(refs.Inputs.size());
        native.pInputAttachments = refs.Inputs.data();
        native.colorAttachmentCount = static_cast<uint32_t>(refs.Colors.size());
        native.pColorAttachments = refs.Colors.data();
        native.pResolveAttachments = refs.Resolves.empty() ? nullptr : refs.Resolves.data();
        native.pDepthStencilAttachment = Used(stage.DepthStencil) ? &refs.Depth : nullptr;
        native.preserveAttachmentCount = static_cast<uint32_t>(stage.Preserve.size());
        native.pPreserveAttachments = stage.Preserve.data();
        if (Used(stage.DepthStencilResolve)) {
            refs.Resolved = make(stage.DepthStencilResolve);
            refs.Resolve = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE, nullptr,
                            static_cast<VkResolveModeFlagBits>(stage.DepthResolve), static_cast<VkResolveModeFlagBits>(stage.StencilResolve), &refs.Resolved};
            native.pNext = &refs.Resolve;
        }
    }
    vector<VkSubpassDependency2> dependencies;
    for (const auto& d : desc.Dependencies)
        dependencies.push_back({VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, nullptr, d.Source, d.Destination,
                                d.SrcStages, d.DstStages, d.SrcAccess, d.DstAccess, d.Flags, d.ViewOffset});
    const VkRenderPassCreateInfo2 info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, nullptr, 0,
                                       static_cast<uint32_t>(attachments.size()), attachments.data(), static_cast<uint32_t>(stages.size()), stages.data(),
                                       static_cast<uint32_t>(dependencies.size()), dependencies.data(),
                                       static_cast<uint32_t>(desc.CorrelatedViewMasks.size()), desc.CorrelatedViewMasks.data()};
    VkRenderPass pass{};
    const auto result = device.Ftb.vkCreateRenderPass2(device.Device, &info, device.GetAllocationCallbacks(), &pass);
    if (result != VK_SUCCESS) {
        if (!device.MarkDeviceLost(result, "vkCreateRenderPass2")) RADRAY_ERR_LOG("vkCreateRenderPass2 failed: {}", result);
        return VK_NULL_HANDLE;
    }
    return pass;
}

Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineStateVulkan(
    Device& device, const GraphicsPipelineStateDescriptor& desc, const SubpassTargetVulkan& target) noexcept {
    if (auto* native = dynamic_cast<DeviceVulkan*>(&device)) return native->CreateGraphicsPipelineState(desc, &target);
    return detail::CreateValidationSubpassPipeline(device, desc, target);
}

Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPassVulkan(
    CommandBuffer& command, const RenderPassBeginDescriptor& desc, const RenderPassInstanceVulkan& instance) noexcept {
    if (auto* native = dynamic_cast<CommandBufferVulkan*>(&command)) return native->BeginRenderPass(desc, &instance);
    return detail::BeginValidationRenderPass(command, desc, instance);
}

bool NextSubpassVulkan(GraphicsCommandEncoder& encoder) noexcept {
    if (auto* native = dynamic_cast<SimulateCommandEncoderVulkan*>(&encoder)) return native->NextSubpass();
    return detail::RecordValidationSubpassCommand(encoder, nullptr);
}

bool SubpassBarrierVulkan(GraphicsCommandEncoder& encoder, const SubpassDependencyVulkan& barrier) noexcept {
    if (auto* native = dynamic_cast<SimulateCommandEncoderVulkan*>(&encoder)) return native->SubpassBarrier(barrier);
    return detail::RecordValidationSubpassCommand(encoder, &barrier);
}

bool IsSubpassValidVulkan(GraphicsCommandEncoder& encoder, std::optional<uint32_t> expectedIndex) noexcept {
    if (const auto* native = dynamic_cast<SimulateCommandEncoderVulkan*>(&encoder))
        return native->RenderLayout && (!expectedIndex || native->SubpassIndex == *expectedIndex);
    return detail::IsValidationSubpassValid(encoder, expectedIndex);
}

}  // namespace radray::gpu::vulkan
