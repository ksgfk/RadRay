#include <radray/runtime/pso_cache.h>

#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>

#include <radray/runtime/asset_manager.h>
#include <radray/profiler.h>
#include <radray/runtime/frame_slot.h>
#include <radray/runtime/pipeline_layout_registry.h>
#include <radray/runtime/shader_asset.h>

namespace radray {
namespace detail::pso_cache {
struct PipelineOwner {
    shared_ptr<GpuPipelineLayout> Layout;
    unique_ptr<gpu::PipelineState> State;
};

template <class Key, class Target>
struct CacheEntry {
    Key Description;
    uint32_t Revision;
    Target Subpass;
    PipelineOwner Owner;
};
}  // namespace detail::pso_cache

class PsoCache::Impl {
public:
    using PipelineOwner = detail::pso_cache::PipelineOwner;
    using GraphicsTarget = std::optional<TiledStageTarget>;
    template <class Key, class Target = std::monostate>
    using CacheEntry = detail::pso_cache::CacheEntry<Key, Target>;

    Nullable<gpu::GraphicsPipelineState*> AcquireGraphics(const GraphicsPsoKey& key, const GraphicsTarget& target);

    gpu::Device& Device;
    const AssetManager& Assets;
    PipelineLayoutRegistry& Layouts;
    Nullable<gpu::PipelineCache*> Native;
    map<UntypedAssetHandle, vector<CacheEntry<GraphicsPsoKey, GraphicsTarget>>> Graphics;
    map<UntypedAssetHandle, vector<CacheEntry<ComputePsoKey>>> Compute;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t GraphicsHits{}, GraphicsMisses{}, GraphicsCreates{}, ComputeHits{}, ComputeMisses{}, ComputeCreates{}, Retired{};
#endif

    template <class State, class Key, class Target, class Create>
    Nullable<State*> Acquire(map<UntypedAssetHandle, vector<CacheEntry<Key, Target>>>& entries, const Key& key, const Target& target, Create create) {
        const auto shader = Assets.Get(key.Shader);
        if (!shader || shader->GetBackend() != Device.GetBackend()) return nullptr;
        const auto id = key.Shader.Untyped();
        const auto revision = Assets.GetRevision(id);
        if (const auto bucket = entries.find(id); bucket != entries.end()) {
            for (auto& entry : bucket->second) {
                if (entry.Revision == revision && entry.Description == key && entry.Subpass == target) {
                    if constexpr (std::is_same_v<Key, GraphicsPsoKey>) {
                        RADRAY_PROFILE_COUNTER_INC(GraphicsHits);
                        RADRAY_PROFILE_PLOT("RadRay.PsoCache.Graphics.Hits", static_cast<int64_t>(GraphicsHits));
                    } else {
                        RADRAY_PROFILE_COUNTER_INC(ComputeHits);
                        RADRAY_PROFILE_PLOT("RadRay.PsoCache.Compute.Hits", static_cast<int64_t>(ComputeHits));
                    }
                    return static_cast<State*>(entry.Owner.State.get());
                }
            }
        }
        if constexpr (std::is_same_v<Key, GraphicsPsoKey>) {
            RADRAY_PROFILE_COUNTER_INC(GraphicsMisses);
            RADRAY_PROFILE_PLOT("RadRay.PsoCache.Graphics.Misses", static_cast<int64_t>(GraphicsMisses));
        } else {
            RADRAY_PROFILE_COUNTER_INC(ComputeMisses);
            RADRAY_PROFILE_PLOT("RadRay.PsoCache.Compute.Misses", static_cast<int64_t>(ComputeMisses));
        }
        auto layout = key.ExplicitLayout;
        if (!layout) layout = Layouts.Acquire(shader->GetLayoutDesc()).Release();
        if (!layout) return nullptr;
        auto state = create(*shader, layout->GetLayout());
        if (!state) return nullptr;
        auto* result = state.Get();
        entries[id].push_back({key, revision, target, {std::move(layout), state.Release()}});
        if constexpr (std::is_same_v<Key, GraphicsPsoKey>) {
            RADRAY_PROFILE_COUNTER_INC(GraphicsCreates);
            RADRAY_PROFILE_PLOT("RadRay.PsoCache.Graphics.Creates", static_cast<int64_t>(GraphicsCreates));
        } else {
            RADRAY_PROFILE_COUNTER_INC(ComputeCreates);
            RADRAY_PROFILE_PLOT("RadRay.PsoCache.Compute.Creates", static_cast<int64_t>(ComputeCreates));
        }
#ifdef RADRAY_ENABLE_PROFILER
        size_t total = 0;
        for (const auto& [asset, bucket] : Graphics) {
            (void)asset;
            total += bucket.size();
        }
        for (const auto& [asset, bucket] : Compute) {
            (void)asset;
            total += bucket.size();
        }
        RADRAY_PROFILE_PLOT("RadRay.PsoCache.Entries", static_cast<int64_t>(total));
#endif
        return result;
    }

    template <class Entry>
    void Retire(map<UntypedAssetHandle, vector<Entry>>& entries, FrameSlot& slot) {
        for (auto it = entries.begin(); it != entries.end();) {
            const auto revision = Assets.GetRevision(it->first);
            std::erase_if(it->second, [&](auto& entry) {
                if (entry.Revision == revision) return false;
                slot.Emplace<PipelineOwner>(std::move(entry.Owner));
                RADRAY_PROFILE_COUNTER_INC(Retired);
                return true;
            });
            if (it->second.empty()) it = entries.erase(it);
            else ++it;
        }
        RADRAY_PROFILE_PLOT("RadRay.PsoCache.Retired", static_cast<int64_t>(Retired));
    }
};

PsoCache::PsoCache(gpu::Device& device, const AssetManager& assets, PipelineLayoutRegistry& layouts, Nullable<gpu::PipelineCache*> nativeCache)
    : _impl(new Impl{device, assets, layouts, nativeCache, {}, {}}) {}
PsoCache::~PsoCache() noexcept = default;

Nullable<gpu::GraphicsPipelineState*> PsoCache::AcquireGraphics(const GraphicsPsoKey& key) {
    return _impl->AcquireGraphics(key, {});
}

Nullable<gpu::GraphicsPipelineState*> PsoCache::AcquireGraphics(const GraphicsPsoKey& key, const TiledStageTarget& target) {
    if (!target.Layout || &target.Layout->GetOwner() != &_impl->Device || target.Index >= target.Layout->GetDescription().Stages.size()) return nullptr;
    GraphicsPsoKey resolved = key;
    if (target.Layout->IsNativeTiled() && key.PixelLocalVariant) {
        resolved.Shader = key.PixelLocalVariant->Shader;
        resolved.Variant = key.PixelLocalVariant->Variant;
        resolved.ExplicitLayout = key.PixelLocalVariant->ExplicitLayout;
    }
    resolved.PixelLocalVariant.reset();
    const auto& signature = target.Layout->StageSignature(target.Index);
    if (resolved.ColorTargets.empty()) {
        for (auto format : signature.Colors) resolved.ColorTargets.push_back(gpu::ColorTargetState::Default(format));
    } else {
        if (resolved.ColorTargets.size() != signature.Colors.size()) return nullptr;
        for (size_t i = 0; i < resolved.ColorTargets.size(); ++i) resolved.ColorTargets[i].Format = signature.Colors[i];
    }
    if (signature.DepthStencil) {
        if (!resolved.DepthStencil) resolved.DepthStencil = gpu::DepthStencilState::Default();
        resolved.DepthStencil->Format = *signature.DepthStencil;
    } else if (resolved.DepthStencil)
        return nullptr;
    resolved.MultiSample.Count = signature.Samples;
    return _impl->AcquireGraphics(resolved, target.Layout->IsNativeTiled() ? Impl::GraphicsTarget{target} : std::nullopt);
}

Nullable<gpu::GraphicsPipelineState*> PsoCache::Impl::AcquireGraphics(const GraphicsPsoKey& key, const GraphicsTarget& target) {
    return Acquire<gpu::GraphicsPipelineState>(Graphics, key, target, [&](const ShaderAsset& shader, gpu::PipelineLayout& layout) -> Nullable<unique_ptr<gpu::GraphicsPipelineState>> {
        auto interface = shader.GetVariantInterface(key.Variant);
        auto vs = shader.GetStage(key.Variant, gpu::ShaderStage::Vertex);
        if (!interface || !vs) return nullptr;
        ResolvedVertexInputState vertices;
        const VertexInput source{key.VertexLayouts, key.VertexAttributes, {}};
        if (!ResolveVertexInputState(source, interface->VertexInputs, vertices)) return nullptr;
        gpu::GraphicsPipelineStateDescriptor desc{.PipelineLayout = &layout, .VS = vs, .PS = key.EnablePixelStage ? shader.GetStage(key.Variant, gpu::ShaderStage::Pixel) : std::nullopt, .VertexInput = {vertices.Layouts, vertices.Attributes}, .Primitive = key.Primitive, .DepthStencil = key.DepthStencil, .MultiSample = key.MultiSample, .ColorTargets = key.ColorTargets, .Cache = Native};
        if (target) return target->Layout->CreatePipeline(desc, target->Index);
        return Device.CreateGraphicsPipelineState(desc);
    });
}

Nullable<gpu::ComputePipelineState*> PsoCache::AcquireCompute(const ComputePsoKey& key) {
    return _impl->Acquire<gpu::ComputePipelineState>(_impl->Compute, key, {}, [&](const ShaderAsset& shader, gpu::PipelineLayout& layout) -> Nullable<unique_ptr<gpu::ComputePipelineState>> {
        const auto cs = shader.GetStage(key.Variant, gpu::ShaderStage::Compute);
        if (!cs) return nullptr;
        return _impl->Device.CreateComputePipelineState({&layout, *cs, _impl->Native});
    });
}

void PsoCache::RetireInvalidated(FrameSlot& slot) {
    _impl->Retire(_impl->Graphics, slot);
    _impl->Retire(_impl->Compute, slot);
}

}  // namespace radray
