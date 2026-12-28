#pragma once

#ifdef RADRAY_ENABLE_VULKAN

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <radray/gpu/types.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/intrusive_ptr.h>
#include <radray/nullable.h>
#include <radray/types.h>

// The explicit layout API uses core Vulkan types. Leave loader tables and
// allocator headers to vulkan_impl.h and use the same prototype policy as Volk.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace radray::gpu::vulkan {

class DeviceVulkan;
struct NativeRenderPassVulkan;

// Initial and final are the native render-pass boundaries, independent of the surrounding graph.
struct AttachmentVulkan {
    TextureFormat Format{TextureFormat::UNKNOWN};
    uint32_t Samples{1};
    LoadAction Load{LoadAction::DontCare};
    StoreAction Store{StoreAction::Store};
    LoadAction StencilLoad{LoadAction::DontCare};
    StoreAction StencilStore{StoreAction::Discard};
    VkImageLayout Initial{VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageLayout Final{VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    std::optional<VkImageLayout> StencilInitial{}, StencilFinal{};
    bool MayAlias{};
    friend bool operator==(const AttachmentVulkan&, const AttachmentVulkan&) = default;
};

struct AttachmentReferenceVulkan {
    uint32_t Attachment{VK_ATTACHMENT_UNUSED};
    // UNDEFINED requests the default for this role. An unused slot has no layout.
    VkImageLayout Layout{VK_IMAGE_LAYOUT_UNDEFINED};
    TextureAspects Aspects{TextureAspect::Auto};
    std::optional<VkImageLayout> StencilLayout{};
    friend bool operator==(const AttachmentReferenceVulkan&, const AttachmentReferenceVulkan&) = default;
};

struct RasterSubpassVulkan {
    vector<AttachmentReferenceVulkan> Colors{}, Inputs{}, Resolves{};
    AttachmentReferenceVulkan DepthStencil{}, DepthStencilResolve{};
    ResolveMode DepthResolve{ResolveMode::None}, StencilResolve{ResolveMode::None};
    vector<uint32_t> Preserve{};
    uint32_t ViewMask{};
    uint32_t GetTimestampQueryWidth() const noexcept;
    friend bool operator==(const RasterSubpassVulkan&, const RasterSubpassVulkan&) = default;
};

struct SubpassDependencyVulkan {
    uint32_t Source{VK_SUBPASS_EXTERNAL}, Destination{VK_SUBPASS_EXTERNAL};
    VkPipelineStageFlags SrcStages{}, DstStages{};
    VkAccessFlags SrcAccess{}, DstAccess{};
    VkDependencyFlags Flags{};
    int32_t ViewOffset{};
    friend bool operator==(const SubpassDependencyVulkan&, const SubpassDependencyVulkan&) = default;
};

enum class DependencyModeVulkan { Automatic,
                                  Manual };

struct RenderPassDescriptionVulkan {
    vector<AttachmentVulkan> Attachments{};
    vector<RasterSubpassVulkan> Subpasses{};
    vector<SubpassDependencyVulkan> Dependencies{};
    vector<uint32_t> CorrelatedViewMasks{};
    DependencyModeVulkan Mode{DependencyModeVulkan::Automatic};
    bool AutomaticExternalDependencies{true};
    friend bool operator==(const RenderPassDescriptionVulkan&, const RenderPassDescriptionVulkan&) = default;
};

enum class RenderPassStatusVulkan { Supported,
                                    Unsupported,
                                    Invalid,
                                    CreationFailed };

struct RenderPassSupportVulkan {
    RenderPassStatusVulkan Status{RenderPassStatusVulkan::Supported};
    std::string_view Reason{};
};

// Hashes are computed once at layout creation. Equality always checks content.
struct LayoutKeyVulkan {
    shared_ptr<const RenderPassDescriptionVulkan> Description;
    size_t Hash{};
    bool operator==(const LayoutKeyVulkan& other) const noexcept;
};

struct AttachmentStepVulkan {
    VkPipelineStageFlags Stages{};
    VkAccessFlags Access{};
    TextureAspects Writes{}, Inputs{};
    uint32_t Views{};
    bool First{}, Last{};
    VkImageLayout Layout{VK_IMAGE_LAYOUT_UNDEFINED};
    std::optional<VkImageLayout> StencilLayout{};
};

struct AttachmentUseVulkan {
    vector<AttachmentStepVulkan> Steps{};
    TextureUses Usage{};
    bool Input{};
    bool IsUsed() const noexcept;
    TextureAspects Reads{}, Writes{};
    uint32_t ViewMask{}, TransitionMask{};
    uint32_t PrimaryWriteMask{}, StencilWriteMask{};
    uint32_t FirstSubpass{VK_SUBPASS_EXTERNAL};
    uint32_t LastSubpass{VK_SUBPASS_EXTERNAL};
    VkPipelineStageFlags FirstStages{}, LastStages{};
    VkAccessFlags FirstAccess{}, LastWrites{};
};

Nullable<shared_ptr<const TiledPassLayout>> CreateTiledLayoutVulkan(Device& device, const TiledPassLayoutDesc& desc, std::string_view name);

class RenderPassLayoutVulkan final : public TiledPassLayout, public enable_shared_from_this<RenderPassLayoutVulkan> {
public:
    static RenderPassSupportVulkan QuerySupport(Device& device, const RenderPassDescriptionVulkan& desc);
    static Nullable<shared_ptr<const RenderPassLayoutVulkan>> Create(
        Device& device, const RenderPassDescriptionVulkan& desc, std::string_view name = {},
        Nullable<RenderPassSupportVulkan*> status = nullptr);
    ~RenderPassLayoutVulkan() noexcept override;
    RenderPassLayoutVulkan(const RenderPassLayoutVulkan&) = delete;
    RenderPassLayoutVulkan& operator=(const RenderPassLayoutVulkan&) = delete;

    const RenderPassDescriptionVulkan& GetDesc() const noexcept;
    const LayoutKeyVulkan& GetCompatibilityKey() const noexcept;
    const AttachmentUseVulkan& GetAttachmentUse(uint32_t index) const noexcept;
    std::span<const uint32_t> GetAttachmentOrder() const noexcept;
    const AttachmentSignature& GetSignature(uint32_t subpass) const noexcept;
    DeviceVulkan& GetDevice() const noexcept;
    NativeRenderPassVulkan& GetPass() const noexcept;
    bool CoversDependency(const SubpassDependencyVulkan& barrier) const noexcept;
    bool AllowsAliasing(uint32_t first, uint32_t second) const noexcept override;
    bool CoversStorageDependency(uint32_t source, uint32_t destination, PipelineStages srcStages, PipelineStages dstStages, AccessFlags src, AccessFlags dst) const noexcept override;
    bool CompatibleStage(const TiledPassLayout& other, uint32_t index) const noexcept override;
    TextureLayout InputLayout(uint32_t stage, uint32_t slot) const noexcept override;
    Nullable<unique_ptr<GraphicsPipelineState>> CreatePipeline(const GraphicsPipelineStateDescriptor& desc, uint32_t index) const noexcept override;
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginTiledPass(CommandBuffer& command, const RenderPassBeginDescriptor& desc, std::span<const BoundTiledAttachment> attachments) const noexcept override;
    bool NextTiledStage(GraphicsCommandEncoder& encoder) const noexcept override;
    bool IsStageValid(GraphicsCommandEncoder& encoder, uint32_t index) const noexcept override;

private:
    RenderPassLayoutVulkan(Device& owner, DeviceVulkan& device) noexcept;
    bool PrepareExecution(std::string_view name);
    shared_ptr<const RenderPassLayoutVulkan> _execution;
    DeviceVulkan* _device;
    IntrusivePtr<NativeRenderPassVulkan> _pass;
    LayoutKeyVulkan _compatibility;
    vector<AttachmentUseVulkan> _uses;
    vector<uint32_t> _order;
    vector<AttachmentSignature> _signatures;
};

struct SubpassTargetVulkan {
    shared_ptr<const RenderPassLayoutVulkan> Layout;
    uint32_t Index{};
    bool operator==(const SubpassTargetVulkan& other) const noexcept;
};

struct BoundAttachmentVulkan {
    TextureView* View;
    VkClearValue Clear{};
};

struct RenderPassInstanceVulkan {
    shared_ptr<const RenderPassLayoutVulkan> Layout;
    std::span<const BoundAttachmentVulkan> Attachments;
};

VkImageLayout InputViewLayoutVulkan(const AttachmentReferenceVulkan& reference) noexcept;
// Dispatch through the validation wrappers when enabled. Non-Vulkan objects are rejected.
Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineStateVulkan(
    Device& device, const GraphicsPipelineStateDescriptor& desc, const SubpassTargetVulkan& target) noexcept;
Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPassVulkan(
    CommandBuffer& command, const RenderPassBeginDescriptor& desc, const RenderPassInstanceVulkan& instance) noexcept;
bool NextSubpassVulkan(GraphicsCommandEncoder& encoder) noexcept;
bool SubpassBarrierVulkan(GraphicsCommandEncoder& encoder, const SubpassDependencyVulkan& barrier) noexcept;
bool IsSubpassValidVulkan(GraphicsCommandEncoder& encoder, std::optional<uint32_t> expectedIndex = std::nullopt) noexcept;

}  // namespace radray::gpu::vulkan
#endif
