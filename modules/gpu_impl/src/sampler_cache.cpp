#include <radray/gpu_impl/sampler_cache.h>

#include <radray/hash.h>
#include <radray/profiler.h>

std::size_t std::hash<radray::gpu::SamplerDescriptor>::operator()(
    const radray::gpu::SamplerDescriptor& desc) const noexcept {
    radray::HashCode hash;
    hash.Add(static_cast<radray::int32_t>(desc.AddressS));
    hash.Add(static_cast<radray::int32_t>(desc.AddressT));
    hash.Add(static_cast<radray::int32_t>(desc.AddressR));
    hash.Add(static_cast<radray::int32_t>(desc.MinFilter));
    hash.Add(static_cast<radray::int32_t>(desc.MagFilter));
    hash.Add(static_cast<radray::int32_t>(desc.MipmapFilter));
    hash.Add(desc.LodMin == 0 ? 0.0f : desc.LodMin);
    hash.Add(desc.LodMax == 0 ? 0.0f : desc.LodMax);
    hash.Add(desc.Compare.has_value());
    hash.Add(desc.Compare.has_value() ? static_cast<radray::int32_t>(*desc.Compare) : 0);
    hash.Add(desc.AnisotropyClamp);
    hash.Add(desc.MipLodBias == 0 ? 0.0f : desc.MipLodBias);
    hash.Add(static_cast<uint32_t>(desc.BorderColor));
    hash.Add(static_cast<uint32_t>(desc.Reduction));
    hash.Add(desc.UnnormalizedCoordinates);
    return hash.ToHashCode();
}

namespace radray::gpu {

SamplerCache::SamplerCache(Device* device) noexcept
    : _device(device) {}

SamplerCache::~SamplerCache() noexcept {
    Clear();
}

Nullable<Sampler*> SamplerCache::GetOrCreate(
    const SamplerDescriptor& desc) noexcept {
    std::lock_guard lock{_mutex};
    if (_device == nullptr) {
        return nullptr;
    }
    if (const auto it = _cache.find(desc); it != _cache.end()) {
        RADRAY_PROFILE_COUNTER_INC(_hits);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerCache.Hits", static_cast<int64_t>(_hits));
        return it->second.get();
    }
    RADRAY_PROFILE_COUNTER_INC(_misses);
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerCache.Misses", static_cast<int64_t>(_misses));
    auto sampler = _device->CreateSampler(desc);
    if (!sampler.HasValue()) {
        return nullptr;
    }
    Sampler* result = sampler.Get();
    _cache.emplace(desc, sampler.Release());
    RADRAY_PROFILE_COUNTER_INC(_creates);
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerCache.Creates", static_cast<int64_t>(_creates));
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerCache.Entries", static_cast<int64_t>(_cache.size()));
    return result;
}

void SamplerCache::Clear() noexcept {
    std::lock_guard lock{_mutex};
    for (auto& [desc, sampler] : _cache) {
        (void)desc;
        if (sampler != nullptr) {
            sampler->Destroy();
        }
    }
    _cache.clear();
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerCache.Entries", int64_t{0});
    _device = nullptr;
}

}  // namespace radray::gpu
