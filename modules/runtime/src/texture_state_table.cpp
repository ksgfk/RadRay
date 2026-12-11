#include <radray/runtime/texture_state_table.h>

#include <algorithm>
#include <bit>

namespace radray {
namespace {

size_t LayerCount(const gpu::TextureDescriptor& desc) noexcept {
    return desc.Dim == gpu::TextureDimension::Dim3D ? 1 : desc.DepthOrArraySize;
}

}  // namespace

size_t TextureSubresourceCount(const gpu::TextureDescriptor& desc) noexcept {
    return LayerCount(desc) * desc.MipLevels * std::popcount(gpu::GetTextureFormatAspects(desc.Format).value());
}

gpu::SubresourceRange TextureSubresourceAt(const gpu::TextureDescriptor& desc, size_t index) noexcept {
    const size_t layer = index / desc.MipLevels;
    const auto aspects = gpu::GetTextureFormatAspects(desc.Format);
    auto aspect = gpu::TextureAspect::Color;
    if (aspects.HasFlag(gpu::TextureAspect::Depth) && layer < LayerCount(desc))
        aspect = gpu::TextureAspect::Depth;
    else if (aspects.HasFlag(gpu::TextureAspect::Stencil))
        aspect = gpu::TextureAspect::Stencil;
    return {static_cast<uint32_t>(layer % LayerCount(desc)), 1, static_cast<uint32_t>(index % desc.MipLevels), 1, aspect};
}

size_t TextureSubresourceIndex(const gpu::TextureDescriptor& desc, uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) noexcept {
    const bool secondPlane = aspect == gpu::TextureAspect::Stencil && gpu::GetTextureFormatAspects(desc.Format).HasFlag(gpu::TextureAspect::Depth);
    return ((secondPlane ? LayerCount(desc) : 0) + layer) * desc.MipLevels + mip;
}

TextureStateTable::TextureStateTable(const gpu::TextureDescriptor& desc) : _desc(desc) {
    const auto count = TextureSubresourceCount(desc);
    _states.reserve(count);
    for (size_t i = 0; i < count; ++i) _states.emplace_back();
}

bool TextureStateTable::Matches(const gpu::TextureDescriptor& desc) const noexcept {
    return _desc.Dim == desc.Dim && _desc.MipLevels == desc.MipLevels && LayerCount(_desc) == LayerCount(desc) && _desc.Format == desc.Format;
}

std::span<const TextureSubresourceState> TextureStateTable::Entries() const noexcept { return {_states.data(), _states.size()}; }
std::optional<TextureSubresourceState> TextureStateTable::Get(uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) const noexcept {
    if (!std::has_single_bit(static_cast<uint32_t>(aspect)) || !gpu::NormalizeSubresourceRange(_desc, {layer, 1, mip, 1, aspect})) return std::nullopt;
    return _states[IsUniform() ? 0 : TextureSubresourceIndex(_desc, mip, layer, aspect)];
}

bool TextureStateTable::IsUniform() const noexcept { return _differentNeighbors == 0; }

gpu::TextureState TextureStateTable::UniformState() const noexcept {
    using enum gpu::TextureState;
    if (_states.empty()) return UNKNOWN;
    const auto state = _states.front().State;
    if (!std::has_single_bit(state.value())) return UNKNOWN;
    const auto sameState = [](std::span<const TextureSubresourceState> cells, gpu::TextureStates expected) {
        return std::ranges::all_of(cells, [expected](const auto& cell) { return cell.State == expected; });
    };
    if (IsUniform() || sameState(Entries(), state)) return static_cast<gpu::TextureState>(state.value());
    if (gpu::GetTextureFormatAspects(_desc.Format) != (gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil)) return UNKNOWN;
    const auto cells = Entries();
    const size_t planeSize = cells.size() / 2;
    const auto stencil = cells[planeSize].State;
    if (!sameState(cells.first(planeSize), state) || !sameState(cells.subspan(planeSize), stencil)) return UNKNOWN;
    if (state == DepthRead && stencil == DepthWrite) return DepthReadStencilWrite;
    if (state == DepthWrite && stencil == DepthRead) return DepthWriteStencilRead;
    return UNKNOWN;
}

void TextureStateTable::SetAll(TextureSubresourceState state) noexcept {
    if (IsUniform() && !_states.empty() && _states.front() == state) return;
    std::fill(_states.begin(), _states.end(), state);
    _differentNeighbors = 0;
}

void TextureStateTable::Publish(std::span<const TextureSubresourceState> states, bool retainContents) noexcept {
    if (states.size() != _states.size()) RADRAY_ABORT("incompatible texture state table");
    _differentNeighbors = 0;
    for (size_t i = 0; i < states.size(); ++i) {
        auto cell = states[i];
        cell.Defined &= retainContents;
        _states[i] = cell;
        if (i && _states[i - 1] != cell) ++_differentNeighbors;
    }
}

bool TextureStateTable::SetRange(gpu::SubresourceRange range, TextureSubresourceState state) noexcept {
    const auto normalized = gpu::NormalizeSubresourceRange(_desc, range);
    if (!normalized) return false;
    if (normalized->MipLevelCount == _desc.MipLevels && normalized->ArrayLayerCount == LayerCount(_desc) &&
        normalized->Aspects == gpu::GetTextureFormatAspects(_desc.Format)) {
        SetAll(state);
        return true;
    }
    for (auto aspect : {gpu::TextureAspect::Color, gpu::TextureAspect::Depth, gpu::TextureAspect::Stencil}) {
        if (!normalized->Aspects.HasFlag(aspect)) continue;
        for (uint32_t layer = 0; layer < normalized->ArrayLayerCount; ++layer) {
            const auto offset = TextureSubresourceIndex(_desc, normalized->BaseMipLevel, normalized->BaseArrayLayer + layer, aspect);
            for (size_t i = offset; i < offset + normalized->MipLevelCount; ++i) {
                const auto old = _states[i];
                if (old == state) continue;
                if (i) {
                    _differentNeighbors -= (_states[i - 1] != old);
                    _differentNeighbors += (_states[i - 1] != state);
                }
                if (i + 1 < _states.size()) {
                    _differentNeighbors -= (_states[i + 1] != old);
                    _differentNeighbors += (_states[i + 1] != state);
                }
                _states[i] = state;
            }
        }
    }
    return true;
}

}  // namespace radray
