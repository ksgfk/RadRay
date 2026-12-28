#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include <radray/gpu/types.h>
#include <radray/nullable.h>
#include <radray/types.h>

namespace radray::gpu {

namespace capabilities {
inline constexpr CapabilityKey<bool> SupportsNativeTiledPass{"radray.gpu.tiled_pass.supports_native", false};
inline constexpr CapabilityKey<bool> SupportsMemorylessAttachments{"radray.gpu.tiled_pass.supports_memoryless_attachments", false};
}  // namespace capabilities

enum class TiledPassMode {
    Auto,
    ForceMultiPassLowering
};

struct TiledAttachment {
    TextureFormat Format{TextureFormat::UNKNOWN};
    uint32_t Samples{1};
    LoadAction Load{LoadAction::DontCare};
    StoreAction Store{StoreAction::Store};
    LoadAction StencilLoad{LoadAction::DontCare};
    StoreAction StencilStore{StoreAction::Discard};
    bool MayAlias{};
};

struct TiledAttachmentReference {
    static constexpr uint32_t Unused = std::numeric_limits<uint32_t>::max();
    uint32_t Attachment{Unused};
    TextureAspects Aspects{};
    bool ReadOnly{};
};

struct TiledStage {
    vector<TiledAttachmentReference> Colors{}, Inputs{}, Resolves{};
    TiledAttachmentReference DepthStencil{}, DepthStencilResolve{};
    ResolveMode DepthResolve{ResolveMode::None}, StencilResolve{ResolveMode::None};
    uint32_t ViewMask{};
    uint32_t GetTimestampQueryWidth() const noexcept;
};

struct TiledPassLayoutDesc {
    vector<TiledAttachment> Attachments{};
    vector<TiledStage> Stages{};
    TiledPassMode Mode{TiledPassMode::Auto};
};

struct TiledAttachmentStep {
    TextureAspects Writes{}, Inputs{};
    uint32_t Views{};
    // Native synchronization includes implicit loads, stores and resolves.
    PipelineStages Stages{};
    AccessFlags Access{};
};

struct TiledAttachmentUse {
    vector<TiledAttachmentStep> Steps;
    TextureUses Usage{};
    bool Input{};
    uint32_t ViewMask{}, TransitionMask{};
    uint32_t FirstStage{TiledAttachmentReference::Unused}, LastStage{};
    // Physical boundaries of a native pass. Lowered stages transition individually.
    TextureLayout Initial{}, Final{}, StencilInitial{}, StencilFinal{};
    bool IsUsed() const noexcept;
};

struct BoundTiledAttachment {
    TextureView* View;
    ClearValue Clear{};
};

class TiledPassLayout;

struct TiledStageTarget {
    shared_ptr<const TiledPassLayout> Layout;
    uint32_t Index{};
    bool operator==(const TiledStageTarget& other) const noexcept;
};

// Immutable and device-local. Native render passes and compatibility variants are
// acquired during layout construction, before any frame callbacks can run.
class TiledPassLayout {
public:
    virtual ~TiledPassLayout() noexcept = default;
    TiledPassLayout(const TiledPassLayout&) = delete;
    TiledPassLayout& operator=(const TiledPassLayout&) = delete;
    bool HasExternalDependencies() const noexcept;
    bool IsNativeTiled() const noexcept;
    Device& GetOwner() const noexcept;
    const TiledPassLayoutDesc& GetDescription() const noexcept;
    const TiledAttachmentUse& GetUse(uint32_t index) const noexcept;
    std::span<const uint32_t> AttachmentOrder() const noexcept;
    const AttachmentSignature& StageSignature(uint32_t index) const noexcept;
    virtual bool AllowsAliasing(uint32_t first, uint32_t second) const noexcept;
    virtual bool CoversStorageDependency(uint32_t source, uint32_t destination, PipelineStages srcStages, PipelineStages dstStages, AccessFlags src, AccessFlags dst) const noexcept;
    virtual bool CompatibleStage(const TiledPassLayout& other, uint32_t index) const noexcept;
    virtual TextureLayout InputLayout(uint32_t stage, uint32_t slot) const noexcept;
    virtual Nullable<unique_ptr<GraphicsPipelineState>> CreatePipeline(const GraphicsPipelineStateDescriptor& desc, uint32_t index) const noexcept;
    virtual Nullable<unique_ptr<GraphicsCommandEncoder>> BeginTiledPass(CommandBuffer& command, const RenderPassBeginDescriptor& desc, std::span<const BoundTiledAttachment> attachments) const noexcept;
    virtual bool NextTiledStage(GraphicsCommandEncoder& encoder) const noexcept;
    /// Native subpasses report the current stage. Validation also reports binding, draw
    /// and dependency errors. Always end a begun pass, even after a failed stage.
    virtual bool IsStageValid(GraphicsCommandEncoder& encoder, uint32_t index) const noexcept;

protected:
    friend class TiledPassExtension;
    explicit TiledPassLayout(Device& device, bool native) noexcept;
    Device& _owner;
    bool _native;
    bool _externalDependencies{true};
    TiledPassLayoutDesc _description;
    vector<TiledAttachmentUse> _attachmentUses;
    vector<uint32_t> _attachmentOrder;
    vector<AttachmentSignature> _stageSignatures;
};

/// Both backends provide this extension. SupportsNativeTiledPass describes native execution only.
class TiledPassExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.tiled_pass"; }

    virtual Nullable<shared_ptr<const TiledPassLayout>> CreateTiledPassLayout(
        const TiledPassLayoutDesc& desc, std::string_view name = {}) = 0;

protected:
    Nullable<shared_ptr<const TiledPassLayout>> CreateLoweredLayout(
        Device& owner, const TiledPassLayoutDesc& desc, std::string_view name,
        Nullable<std::string_view*> diagnostic = nullptr);

    ~TiledPassExtension() noexcept override;
};

}  // namespace radray::gpu
