#include <radray/runtime/rdg_vulkan.h>

#ifdef RADRAY_ENABLE_VULKAN

#include <algorithm>
#include <bit>

namespace radray {

RDGVulkanTextureStateTable::RDGVulkanTextureStateTable(const gpu::TextureDescriptor& desc)
    : _desc(desc), _states(TextureSubresourceCount(desc)) {}

bool RDGVulkanTextureStateTable::Matches(const gpu::TextureDescriptor& desc) const noexcept {
    return _desc.Dim == desc.Dim && _desc.Format == desc.Format && _desc.MipLevels == desc.MipLevels &&
           _desc.DepthOrArraySize == desc.DepthOrArraySize;
}

std::span<const RDGVulkanTextureState> RDGVulkanTextureStateTable::Entries() const noexcept { return _states; }

std::optional<RDGVulkanTextureState> RDGVulkanTextureStateTable::Get(uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) const noexcept {
    if (!std::has_single_bit(static_cast<uint32_t>(aspect)) || !gpu::NormalizeSubresourceRange(_desc, {layer, 1, mip, 1, aspect})) return std::nullopt;
    return _states[TextureSubresourceIndex(_desc, mip, layer, aspect)];
}

bool RDGVulkanTextureStateTable::SetRange(gpu::SubresourceRange range, RDGVulkanTextureState state) noexcept {
    const auto r = gpu::NormalizeSubresourceRange(_desc, range);
    if (!r) return false;
    for (const auto aspect : {gpu::TextureAspect::Color, gpu::TextureAspect::Depth, gpu::TextureAspect::Stencil}) {
        if (!r->Aspects.HasFlag(aspect)) continue;
        for (uint32_t layer = 0; layer < r->ArrayLayerCount; ++layer) {
            const auto index = TextureSubresourceIndex(_desc, r->BaseMipLevel, r->BaseArrayLayer + layer, aspect);
            std::fill_n(_states.begin() + index, r->MipLevelCount, state);
        }
    }
    return true;
}

void RDGVulkanTextureStateTable::SetAll(RDGVulkanTextureState state) noexcept { std::ranges::fill(_states, state); }

RDGVulkanSubpassBuilder::RDGVulkanSubpassBuilder(detail::RDGData& data, uint32_t pass, uint32_t stage) noexcept
    : _data(data), _pass(pass), _stage(stage) {}

RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::ReadBuffer(RDGBufferHandle buffer, gpu::BufferStates state, gpu::ShaderStages stages) {
    return Access({.Index = buffer.Index, .State = state.value(), .Read = true, .Stages = stages});
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::WriteBuffer(RDGBufferHandle buffer, gpu::ShaderStages stages) {
    return Access({.Index = buffer.Index, .State = uint32_t(gpu::BufferState::UnorderedAccess), .Write = true, .Preserve = true, .Stages = stages});
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::ReadWriteBuffer(RDGBufferHandle buffer, gpu::ShaderStages stages) {
    return Access({.Index = buffer.Index, .State = uint32_t(gpu::BufferState::UnorderedAccess), .Read = true, .Write = true, .Preserve = true, .Stages = stages});
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::ReadTexture(RDGTextureHandle texture, gpu::SubresourceRange range, gpu::ShaderStages stages) {
    return Access({.Texture = true, .Index = texture.Index, .State = uint32_t(gpu::TextureState::ShaderRead), .Read = true, .Stages = stages}, range);
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::ReadStorageTexture(RDGTextureHandle texture, gpu::SubresourceRange range, gpu::ShaderStages stages) {
    return Access({.Texture = true, .Index = texture.Index, .State = uint32_t(gpu::TextureState::UnorderedAccess), .Read = true, .Stages = stages}, range);
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::WriteTexture(RDGTextureHandle texture, gpu::SubresourceRange range, gpu::ShaderStages stages) {
    return Access({.Texture = true, .Index = texture.Index, .State = uint32_t(gpu::TextureState::UnorderedAccess), .Write = true, .Preserve = true, .Stages = stages}, range);
}
RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::ReadWriteTexture(RDGTextureHandle texture, gpu::SubresourceRange range, gpu::ShaderStages stages) {
    return Access({.Texture = true, .Index = texture.Index, .State = uint32_t(gpu::TextureState::UnorderedAccess), .Read = true, .Write = true, .Preserve = true, .Stages = stages}, range);
}

}  // namespace radray

#endif
