#pragma once

#ifdef RADRAY_ENABLE_VULKAN

#include <concepts>
#include <cstdint>
#include <string_view>
#include <optional>
#include <span>
#include <radray/types.h>
#include <type_traits>
#include <utility>

#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <radray/runtime/rdg.h>

namespace radray {

struct RDGVulkanTextureDescriptor {
    gpu::TextureDescriptor Texture;
    // Only INPUT_ATTACHMENT and TRANSIENT_ATTACHMENT supplement the shared usage.
    VkImageUsageFlags ExtraUsage{};
};

struct RDGVulkanTextureState {
    VkImageLayout Layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkPipelineStageFlags Stages{};
    VkAccessFlags Access{};
    bool Defined{false};
    friend bool operator==(const RDGVulkanTextureState&, const RDGVulkanTextureState&) = default;
};

class RDGVulkanTextureStateTable final {
public:
    explicit RDGVulkanTextureStateTable(const gpu::TextureDescriptor& desc);
    bool Matches(const gpu::TextureDescriptor& desc) const noexcept;
    std::span<const RDGVulkanTextureState> Entries() const noexcept;
    std::optional<RDGVulkanTextureState> Get(uint32_t mip, uint32_t layer, gpu::TextureAspect aspect) const noexcept;
    bool SetRange(gpu::SubresourceRange range, RDGVulkanTextureState state) noexcept;
    void SetAll(RDGVulkanTextureState state) noexcept;

private:
    friend class CompiledRDG;
    gpu::TextureDescriptor _desc;
    vector<RDGVulkanTextureState> _states;
};

struct RDGVulkanTextureImportDescriptor {
    gpu::Texture* Target;
    // Borrowed through submission. Entries are snapshotted at import and updated only on commit.
    RDGVulkanTextureStateTable* Subresources;
    std::optional<VkImageLayout> Final{};
    std::optional<VkImageLayout> StencilFinal{};
    std::optional<RDGFenceSync> WaitFence{}, SignalFence{};
    RDGExternalOwnership Ownership{};
};

class RDGVulkanSubpassBuilder final {
public:
    RDGVulkanSubpassBuilder(const RDGVulkanSubpassBuilder&) = delete;
    RDGVulkanSubpassBuilder(RDGVulkanSubpassBuilder&&) = delete;
    RDGVulkanSubpassBuilder& operator=(const RDGVulkanSubpassBuilder&) = delete;
    RDGVulkanSubpassBuilder& operator=(RDGVulkanSubpassBuilder&&) = delete;
    // The caller guarantees full coverage of each selected aspect in every active view.
    RDGVulkanSubpassBuilder& DeclareFullOverwrite(uint32_t attachmentIndex, gpu::TextureAspects aspects);
    RDGVulkanSubpassBuilder& UseMeshPass(MeshPassId mesh);
    // Shader access scopes also determine the required explicit dependencies
    // between subpasses sharing a storage resource.
    RDGVulkanSubpassBuilder& ReadBuffer(RDGBufferHandle buffer, gpu::BufferStates state, gpu::ShaderStages stages = gpu::ShaderStage::Graphics);
    RDGVulkanSubpassBuilder& WriteBuffer(RDGBufferHandle buffer, gpu::ShaderStages stages = gpu::ShaderStage::Pixel);
    RDGVulkanSubpassBuilder& ReadWriteBuffer(RDGBufferHandle buffer, gpu::ShaderStages stages = gpu::ShaderStage::Pixel);
    RDGVulkanSubpassBuilder& ReadTexture(RDGTextureHandle texture, gpu::SubresourceRange range = gpu::SubresourceRange::AllSub(),
                                         gpu::ShaderStages stages = gpu::ShaderStage::Graphics);
    RDGVulkanSubpassBuilder& ReadStorageTexture(RDGTextureHandle texture, gpu::SubresourceRange range = gpu::SubresourceRange::AllSub(),
                                                gpu::ShaderStages stages = gpu::ShaderStage::Pixel);
    RDGVulkanSubpassBuilder& WriteTexture(RDGTextureHandle texture, gpu::SubresourceRange range = gpu::SubresourceRange::AllSub(),
                                          gpu::ShaderStages stages = gpu::ShaderStage::Pixel);
    RDGVulkanSubpassBuilder& ReadWriteTexture(RDGTextureHandle texture, gpu::SubresourceRange range = gpu::SubresourceRange::AllSub(),
                                              gpu::ShaderStages stages = gpu::ShaderStage::Pixel);

private:
    friend class RDGVulkanRenderPassBuilder;
    bool CanMutate() const noexcept;
    void Finish() noexcept;
    RDGVulkanSubpassBuilder(detail::RDGData& data, uint32_t pass, uint32_t stage) noexcept;
    RDGVulkanSubpassBuilder& Access(detail::RDGAccess access, gpu::SubresourceRange range = {});
    detail::RDGData& _data;
    uint32_t _pass, _stage;
};

class RDGVulkanRenderPassBuilder final {
public:
    RDGVulkanRenderPassBuilder(const RDGVulkanRenderPassBuilder&) = delete;
    RDGVulkanRenderPassBuilder(RDGVulkanRenderPassBuilder&&) = delete;
    RDGVulkanRenderPassBuilder& operator=(const RDGVulkanRenderPassBuilder&) = delete;
    RDGVulkanRenderPassBuilder& operator=(RDGVulkanRenderPassBuilder&&) = delete;
    // An imported view supplies its range. A non-default slice must agree with it.
    RDGVulkanRenderPassBuilder& BindAttachment(uint32_t index, RDGTextureHandle texture, RDGAttachmentSlice slice = {},
                                               VkClearValue clear = {}, Nullable<gpu::TextureView*> view = nullptr);
    RDGVulkanRenderPassBuilder& SetExtent(uint32_t width, uint32_t height, uint32_t layers = 1);
    RDGVulkanRenderPassBuilder& SetRenderArea(Rect area);
    RDGVulkanRenderPassBuilder& NeverCull() noexcept;

    template <class T, class Setup>
    requires std::invocable<Setup&, RDGVulkanSubpassBuilder&, T&>
    void AddSubpass(std::string_view name, T data, Setup&& setup,
                    bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                    std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        if (!CanAddSubpass(record != nullptr)) return;
        struct Callback {
            T Data;
            bool (*Record)(const T&, RDGRasterPassContext&) noexcept;
            Nullable<bool (*)(T&, RDGPrepareContext&) noexcept> Prepare;
        };
        auto* cb = _slot.Emplace<Callback>(Callback{std::move(data), record, prepare});
        auto stage = AddSubpassImpl(name, cb, [](const void* ptr, RDGRasterPassContext& ctx) noexcept {
            const auto& value = *static_cast<const Callback*>(ptr);
            return value.Record(value.Data, ctx); }, [](void* ptr, RDGPrepareContext& ctx) noexcept {
            auto& value = *static_cast<Callback*>(ptr);
            return !value.Prepare || value.Prepare.Get()(value.Data, ctx); });
        setup(stage, cb->Data);
        stage.Finish();
    }

    template <class T>
    void AddSubpass(std::string_view name, T data, bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                    std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        AddSubpass(name, std::move(data), [](RDGVulkanSubpassBuilder&, T&) {}, record, prepare);
    }

private:
    friend class RDGBuilder;
    bool CanMutate() const noexcept;
    bool CanAddSubpass(bool hasRecord) const noexcept;
    RDGVulkanRenderPassBuilder(FrameSlot& slot, detail::RDGData& data, std::string_view name,
                               shared_ptr<const gpu::vulkan::RenderPassLayoutVulkan> layout);
    RDGVulkanSubpassBuilder AddSubpassImpl(std::string_view name, void* callback,
                                           bool (*record)(const void*, RDGRasterPassContext&) noexcept,
                                           bool (*prepare)(void*, RDGPrepareContext&) noexcept);
    RDGPassHandle Finish();
    FrameSlot& _slot;
    detail::RDGData& _data;
    uint32_t _pass;
};

// The group is a single scheduling/culling unit. No implicit fallback or splitting.
template <class Setup>
requires std::invocable<Setup&, RDGVulkanRenderPassBuilder&>
RDGPassHandle RDGBuilder::AddVulkanRenderPass(std::string_view name, shared_ptr<const gpu::vulkan::RenderPassLayoutVulkan> layout, Setup&& setup) {
    RDGVulkanRenderPassBuilder group{_slot, _data, name, std::move(layout)};
    setup(group);
    return group.Finish();
}

}  // namespace radray

#endif
