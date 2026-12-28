#pragma once

#include <optional>
#include <span>

#include <radray/gpu/types.h>
#include <radray/inline_vector.h>

namespace radray {

struct TextureSubresourceState {
    gpu::TextureSyncState Sync{};
    bool Defined{false};
    friend constexpr bool operator==(const TextureSubresourceState&, const TextureSubresourceState&) noexcept = default;
};

// D3D plane order: mip varies fastest, followed by array layer and format plane.
class TextureStateTable {
public:
    explicit TextureStateTable(const gpu::TextureDescriptor& desc);
    bool Matches(const gpu::TextureDescriptor& desc) const noexcept;
    // A single entry represents the entire texture when uniform.
    std::span<const TextureSubresourceState> Entries() const noexcept;
    std::optional<TextureSubresourceState> Get(uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) const noexcept;
    bool IsUniform() const noexcept;
    std::optional<gpu::TextureSyncState> UniformState() const noexcept;
    void SetAll(TextureSubresourceState state) noexcept;
    void Publish(std::span<const TextureSubresourceState> states, bool retainContents = true) noexcept;
    bool SetRange(gpu::SubresourceRange range, TextureSubresourceState state) noexcept;

private:
    gpu::TextureDescriptor _desc;
    InlineVector<TextureSubresourceState, 4> _states;
    // Zero marks a uniform table. Changing one cell affects at most two neighbors.
    size_t _differentNeighbors{0};
};

size_t TextureSubresourceCount(const gpu::TextureDescriptor& desc) noexcept;
gpu::SubresourceRange TextureSubresourceAt(const gpu::TextureDescriptor& desc, size_t index) noexcept;
size_t TextureSubresourceIndex(const gpu::TextureDescriptor& desc, uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) noexcept;

}  // namespace radray
