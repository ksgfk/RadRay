#include <radray/gpu/tiled_pass.h>

#include <algorithm>
#include <bit>
#include <numeric>
#include <string_view>

#include <radray/enum_flags.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/types.h>
#include <radray/nullable.h>

namespace radray::gpu {

uint32_t TiledStage::GetTimestampQueryWidth() const noexcept { return ViewMask ? std::popcount(ViewMask) : 1u; }
bool TiledAttachmentUse::IsUsed() const noexcept { return FirstStage != TiledAttachmentReference::Unused; }
bool TiledStageTarget::operator==(const TiledStageTarget& other) const noexcept {
    return Index == other.Index && (Layout == other.Layout || (Layout && other.Layout && Layout->CompatibleStage(*other.Layout, Index)));
}

TiledPassLayout::TiledPassLayout(Device& device, bool native) noexcept : _owner(device), _native(native) {}
bool TiledPassLayout::HasExternalDependencies() const noexcept { return _externalDependencies; }
bool TiledPassLayout::IsNativeTiled() const noexcept { return _native; }
Device& TiledPassLayout::GetOwner() const noexcept { return _owner; }
const TiledPassLayoutDesc& TiledPassLayout::GetDescription() const noexcept { return _description; }
const TiledAttachmentUse& TiledPassLayout::GetUse(uint32_t index) const noexcept { return _attachmentUses[index]; }
std::span<const uint32_t> TiledPassLayout::AttachmentOrder() const noexcept { return _attachmentOrder; }
const AttachmentSignature& TiledPassLayout::StageSignature(uint32_t index) const noexcept { return _stageSignatures[index]; }
bool TiledPassLayout::CompatibleStage(const TiledPassLayout& other, uint32_t index) const noexcept {
    return !other.IsNativeTiled() && &_owner == &other.GetOwner() && index < _stageSignatures.size() &&
           index < other.GetDescription().Stages.size() && StageSignature(index) == other.StageSignature(index);
}
bool TiledPassLayout::AllowsAliasing(uint32_t a, uint32_t b) const noexcept {
    if (a >= _attachmentUses.size() || b >= _attachmentUses.size()) return false;
    if (GetUse(a).FirstStage > GetUse(b).FirstStage) std::swap(a, b);
    return GetUse(a).IsUsed() && GetUse(b).IsUsed() && GetUse(a).LastStage < GetUse(b).FirstStage &&
           _description.Attachments[a].MayAlias && _description.Attachments[b].MayAlias &&
           _description.Attachments[b].Load != LoadAction::Load && _description.Attachments[b].StencilLoad != LoadAction::Load;
}
bool TiledPassLayout::CoversStorageDependency(uint32_t, uint32_t, PipelineStages, PipelineStages, AccessFlags, AccessFlags) const noexcept { return false; }
TextureLayout TiledPassLayout::InputLayout(uint32_t, uint32_t) const noexcept { return TextureLayout::ShaderRead; }
Nullable<unique_ptr<GraphicsPipelineState>> TiledPassLayout::CreatePipeline(const GraphicsPipelineStateDescriptor& desc, uint32_t index) const noexcept {
    if (index >= _stageSignatures.size() || GetAttachmentSignature(desc) != StageSignature(index)) return nullptr;
    return _owner.CreateGraphicsPipelineState(desc);
}
Nullable<unique_ptr<GraphicsCommandEncoder>> TiledPassLayout::BeginTiledPass(CommandBuffer&, const RenderPassBeginDescriptor&, std::span<const BoundTiledAttachment>) const noexcept { return nullptr; }
bool TiledPassLayout::NextTiledStage(GraphicsCommandEncoder&) const noexcept { return false; }
bool TiledPassLayout::IsStageValid(GraphicsCommandEncoder&, uint32_t) const noexcept { return false; }

TiledPassExtension::~TiledPassExtension() noexcept = default;

namespace {

// Validation checks the descriptor while populating the same per-stage uses and signatures.
template <bool Check>
std::string_view BuildLoweredPlan(Device& owner, TiledPassLayoutDesc& desc, vector<TiledAttachmentUse>& uses,
                                  vector<AttachmentSignature>& signatures) {
    const auto count = desc.Attachments.size();
    if (desc.Stages.empty() || desc.Stages.size() >= TiledAttachmentReference::Unused || count >= TiledAttachmentReference::Unused)
        return "invalid attachment or stage count";
    uses.resize(count);
    for (size_t i = 0; i < count; ++i) {
        if constexpr (Check) {
            const auto& a = desc.Attachments[i];
            if (!EnumContains(a.Format) || a.Format == TextureFormat::UNKNOWN || !EnumContains(static_cast<SampleCount>(a.Samples)) ||
                !EnumContains(a.Load) || !EnumContains(a.Store) || !EnumContains(a.StencilLoad) || !EnumContains(a.StencilStore))
                return "invalid attachment format, sample count or load/store operation";
        }
        uses[i].Steps.resize(desc.Stages.size());
    }
    const auto maxColors = owner.GetCapability(capabilities::MaxColorAttachments);
    for (uint32_t j = 0; j < desc.Stages.size(); ++j) {
        auto& stage = desc.Stages[j];
        // Regular render scopes cannot express a sparse view mask.
        if (stage.ViewMask || (!stage.Resolves.empty() && stage.Resolves.size() != stage.Colors.size()) ||
            stage.Colors.size() > maxColors) return "unsupported view mask or attachment count";
        auto& signature = signatures.emplace_back();
        uint32_t samples{};
        const auto bind = [&](TiledAttachmentReference& ref, TextureUses usage, bool input, bool resolve) {
            const auto index = ref.Attachment;
            if (index >= count) return false;
            const auto& a = desc.Attachments[index];
            const auto aspects = GetTextureFormatAspects(a.Format);
            if (!ref.Aspects) ref.Aspects = aspects;
            if constexpr (Check) {
                if (!ref.Aspects || (ref.Aspects & ~aspects) || (!input && ref.ReadOnly && !usage.HasFlag(TextureUse::DepthStencilRead))) return false;
            }
            auto& use = uses[index];
            auto& step = use.Steps[j];
            if (input) {
                if (Check && (step.Writes || !std::has_single_bit(ref.Aspects.value()))) return false;
                step.Inputs |= ref.Aspects;
                use.Input = true;
            } else {
                if (Check && (step.Views || ref.Aspects != aspects || IsDepthStencilFormat(a.Format) == usage.HasFlag(TextureUse::RenderTarget))) return false;
                if (!resolve) {
                    if (samples && samples != a.Samples) return false;
                    samples = a.Samples;
                }
                if (!usage.HasFlag(TextureUse::DepthStencilRead)) step.Writes |= aspects;
            }
            step.Views = 1;
            use.FirstStage = std::min(use.FirstStage, j);
            use.LastStage = j;
            use.Usage |= usage;
            return true;
        };
        const auto resolve = [&](TiledAttachmentReference& ref, uint32_t source, TextureUse usage) {
            if (!bind(ref, usage, false, true) || samples <= 1) return false;
            const auto& dest = desc.Attachments[ref.Attachment];
            return dest.Samples == 1 && dest.Format == desc.Attachments[source].Format;
        };
        for (size_t k = 0; k < stage.Colors.size(); ++k) {
            auto& ref = stage.Colors[k];
            if (!bind(ref, TextureUse::RenderTarget, false, false)) return "invalid or duplicate color attachment";
            signature.Colors.push_back(desc.Attachments[ref.Attachment].Format);
            if (!stage.Resolves.empty() && stage.Resolves[k].Attachment != TiledAttachmentReference::Unused &&
                (!resolve(stage.Resolves[k], ref.Attachment, TextureUse::RenderTarget) || !owner.QueryAttachmentResolveSupport(signature.Colors.back(), samples).ColorAverage)) return "unsupported color resolve";
        }
        auto& depth = stage.DepthStencil;
        if (depth.Attachment != TiledAttachmentReference::Unused) {
            if (!bind(depth, depth.ReadOnly ? TextureUse::DepthStencilRead : TextureUse::DepthStencilWrite, false, false)) return "invalid depth/stencil attachment";
            signature.DepthStencil = desc.Attachments[depth.Attachment].Format;
        }
        if (stage.DepthStencilResolve.Attachment != TiledAttachmentReference::Unused) {
            if (!signature.DepthStencil || !resolve(stage.DepthStencilResolve, depth.Attachment, TextureUse::DepthStencilWrite)) return "invalid depth/stencil resolve attachment";
            const auto support = owner.QueryAttachmentResolveSupport(*signature.DepthStencil, samples);
            const auto d = stage.DepthResolve, s = stage.StencilResolve;
            if (Check && (!EnumContains(d) || !EnumContains(s) || (d == ResolveMode::None && s == ResolveMode::None))) return "missing or invalid depth/stencil resolve mode";
            if ((d != ResolveMode::None && !support.DepthModes.HasFlag(d)) ||
                (s != ResolveMode::None && !support.StencilModes.HasFlag(s))) return "unsupported depth/stencil resolve mode";
            if (GetTextureFormatAspects(*signature.DepthStencil).HasFlag(TextureAspect::Stencil) && d != s &&
                ((d == ResolveMode::None || s == ResolveMode::None) ? !support.IndependentResolveNone : !support.IndependentResolve)) return "independent resolve is unsupported";
        } else if (Check && (stage.DepthResolve != ResolveMode::None || stage.StencilResolve != ResolveMode::None))
            return "missing depth/stencil resolve target";
        if (!samples) return "stage has no render target";
        signature.Samples = samples;
        for (auto& input : stage.Inputs)
            if (input.Attachment != TiledAttachmentReference::Unused && !bind(input, {}, true, false)) return "invalid input attachment or input/output conflict";
    }
    if constexpr (Check) {
        for (size_t i = 0; i < count; ++i) {
            const auto& use = uses[i];
            if (!use.IsUsed()) continue;
            const auto& a = desc.Attachments[i];
            const auto& first = use.Steps[use.FirstStage];
            const auto aspects = GetTextureFormatAspects(a.Format);
            if (a.Load == LoadAction::Clear && !(first.Writes & (TextureAspect::Color | TextureAspect::Depth))) return "cannot clear a read-only attachment";
            if (aspects.HasFlag(TextureAspect::Stencil) && a.StencilLoad == LoadAction::Clear && !first.Writes.HasFlag(TextureAspect::Stencil)) return "cannot clear a read-only attachment";
        }
    }
    return {};
}

}  // namespace

Nullable<shared_ptr<const TiledPassLayout>> TiledPassExtension::CreateLoweredLayout(
    Device& owner, const TiledPassLayoutDesc& desc, std::string_view, Nullable<std::string_view*> diagnostic) {
    if (owner.IsDeviceLost()) return nullptr;
    shared_ptr<TiledPassLayout> layout{new TiledPassLayout{owner, false}};
    layout->_description = desc;
    auto& uses = layout->_attachmentUses;
    const auto reason = diagnostic ? BuildLoweredPlan<true>(owner, layout->_description, uses, layout->_stageSignatures)
                                   : BuildLoweredPlan<false>(owner, layout->_description, uses, layout->_stageSignatures);
    if (!reason.empty()) {
        if (diagnostic) *diagnostic.Get() = reason;
        return nullptr;
    }
    auto& order = layout->_attachmentOrder;
    order.resize(uses.size());
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::sort(order, {}, [&](uint32_t i) { return uses[i].FirstStage; });
    return shared_ptr<const TiledPassLayout>{std::move(layout)};
}

}  // namespace radray::gpu
