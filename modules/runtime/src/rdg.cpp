#include <radray/runtime/rdg.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <numeric>
#include <map>
#include <memory_resource>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <radray/runtime/gpu_resource.h>
#include <radray/runtime/gpu_device.h>
#include <radray/gpu_impl/validation.h>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/runtime/rdg_vulkan.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/rhi_validation.h>
#endif

#include <radray/logger.h>
#include <radray/profiler.h>

namespace radray {
namespace detail {

enum class RDGPassKind { Raster,
                         VulkanRenderPass,
                         Compute,
                         Copy,
                         Upload,
                         HostWrite };

struct RDGColorAttachment {
    uint32_t Slot;
    RDGTextureHandle Texture;
    gpu::LoadAction Load;
    gpu::StoreAction Store;
    gpu::ColorClearValue Clear;
    Nullable<gpu::TextureView*> View;
    gpu::SubresourceRange Range{0, gpu::SubresourceRange::All, 0, 1};
};

struct RDGDepthAttachment {
    RDGTextureHandle Texture;
    gpu::TextureState State;
    gpu::LoadAction DepthLoad;
    gpu::StoreAction DepthStore;
    gpu::LoadAction StencilLoad;
    gpu::StoreAction StencilStore;
    gpu::DepthStencilClearValue Clear;
    Nullable<gpu::TextureView*> View;
    gpu::SubresourceRange Range{0, gpu::SubresourceRange::All, 0, 1};
};

struct PixelLocalBinding {
    RDGTextureHandle Source, Input;
    gpu::SubresourceRange Range;
    RDGTextureViewDescriptor View;
    std::optional<uint32_t> CopyPass;
};

struct SnapshotCopy {
    RDGTextureHandle Source, Destination;
    gpu::SubresourceRange Range;
};

#ifdef RADRAY_ENABLE_VULKAN
struct RDGVulkanView {
    RDGTextureHandle Texture;
    RDGTextureViewDescriptor Request;
};

struct RDGVulkanStage {
    std::pmr::string Name;
    RDGAccessTable Accesses;
    void* Callback;
    bool (*Record)(const void*, RDGRasterPassContext&) noexcept;
    bool (*Prepare)(void*, RDGPrepareContext&) noexcept;
    std::pmr::vector<Nullable<gpu::TextureView*>> Inputs;
    std::pmr::vector<RDGVulkanView> Views;
    std::pmr::vector<gpu::TextureAspects> FullOverwrites;
};

struct RDGVulkanAttachment {
    RDGTextureHandle Texture{};
    gpu::SubresourceRange Range{};
    VkClearValue Clear{};
    Nullable<gpu::TextureView*> View{nullptr};
    gpu::TextureViewUsage ViewUsage{gpu::TextureViewUsage::UNKNOWN};
};

enum class ContentEffect { Preserve,
                           Define,
                           Invalidate };

struct RDGVulkanBoundary {
    RDGVulkanTextureState Entry, Exit;
    ContentEffect Effect{ContentEffect::Preserve};
    bool TransitionOnly{};
};

struct RDGVulkanPass {
    shared_ptr<const gpu::vulkan::RenderPassLayoutVulkan> Layout;
    std::pmr::vector<RDGVulkanAttachment> Attachments;
    std::pmr::vector<RDGVulkanStage> Stages;
    std::pmr::vector<gpu::vulkan::BoundAttachmentVulkan> Bound;
    std::pmr::vector<RDGVulkanBoundary> Boundaries;
    shared_ptr<const gpu::vulkan::RenderPassLayoutVulkan> ExecutionLayout;
    std::optional<uint32_t> ActiveStage{};
    bool ExplicitExtent{}, Closed{};
};
#endif

struct RDGUserPass {
    std::pmr::string Name;
    RDGAccessTable AccessTable;
    std::pmr::vector<MeshPassId> MeshPasses;
    std::pmr::vector<RDGColorAttachment> Colors;
    std::optional<RDGDepthAttachment> Depth{};
    ErasedPassCallback Callback{};
    Nullable<bool (*)(const void*, RDGRasterPassContext&) noexcept> RasterExecute{nullptr};
    Nullable<bool (*)(const void*, RDGComputePassContext&) noexcept> ComputeExecute{nullptr};
    Nullable<bool (*)(const void*, RDGCopyPassContext&) noexcept> CopyExecute{nullptr};
    Nullable<bool (*)(void*, RDGPrepareContext&) noexcept> Prepare{nullptr};
    uint32_t Width{1}, Height{1}, Layers{1};
    std::optional<Rect> RenderArea{};
    std::pmr::vector<PixelLocalBinding> LocalInputs;
    std::optional<SnapshotCopy> Snapshot{};
#ifdef RADRAY_ENABLE_VULKAN
    Nullable<RDGVulkanPass*> Vulkan{nullptr};
#endif
};

struct RDGScatterRange {
    uint32_t BufferIndex{0};
    gpu::BufferRange Range{};
};

struct RDGUpload {
    RDGUploadSource Source;
    RDGAccess Access{};
    uint64_t UploadOffset{0};
    uint64_t SourceRowPitch{0};
    gpu::TextureRegion2D Region{};
    uint32_t SourceRowsPerImage{0};
    std::pmr::vector<RDGAccess> ScatterAccesses;
    std::pmr::vector<RDGScatterRange> ScatterRanges;
    uint64_t TotalBytes{0};
};

struct RDGPass {
    RDGPassKind Kind;
    uint32_t Payload;
    std::pmr::vector<uint32_t> DataDependencies;
    std::pmr::vector<uint32_t> OrderDependencies;
    uint32_t PreparedUpload{std::numeric_limits<uint32_t>::max()};
    bool NeverCull{false};
    bool Alive{false};
    bool OrderBarrier{false};
};

struct RDGPreparedUpload {
    uint64_t ActualSize{0};
    uint32_t StagingPitch{0};
    UploadAllocation Staging{};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> Barriers;
};

struct RDGImportSync {
    bool Texture;
    uint32_t Index;
    std::optional<RDGFenceSync> Wait{}, Signal{};
    std::optional<uint32_t> BackBufferImport{};
    Nullable<gpu::VulkanBinarySemaphore*> Acquire{nullptr}, Present{nullptr};
    gpu::PipelineStages FirstStages{};
};

struct RDGTexture {
    gpu::TextureDescriptor Desc;
    Nullable<gpu::Texture*> Imported{nullptr};
    gpu::TextureState InitialState{gpu::TextureState::Undefined};
    std::optional<gpu::TextureState> FinalState{};
    RDGExternalOwnership Ownership{};
    std::optional<uint32_t> Sync{};
    Nullable<GpuTexture*> Persistent{nullptr};
    IntrusivePtr<GpuTexture> Owner{};
    size_t CellOffset{};
    Nullable<TextureStateTable*> Published{nullptr};
    // A single entry represents a uniform imported table.
    std::span<const TextureSubresourceState> InitialCells{};
#ifdef RADRAY_ENABLE_VULKAN
    VkImageUsageFlags ExtraUsage{};
    std::span<const RDGVulkanTextureState> NativeInitial{};
    Nullable<RDGVulkanTextureStateTable*> NativePublished{nullptr};
    std::optional<VkImageLayout> NativeFinal{}, StencilFinal{};
    bool NativeBoundary{};
    std::span<RDGVulkanTextureState> NativeCurrent{};
#endif
    bool Output{false};
    bool Alive{false};
};

struct RDGBuffer {
    gpu::BufferDescriptor Desc;
    Nullable<gpu::Buffer*> Imported{nullptr};
    gpu::BufferStates InitialState{gpu::BufferState::Undefined};
    std::optional<gpu::BufferStates> FinalState{};
    std::optional<uint32_t> LastWriter{};
    std::pmr::vector<uint32_t> Readers;
    RDGExternalOwnership Ownership{};
    std::optional<uint32_t> Sync{};
    Nullable<GpuBuffer*> Persistent{nullptr};
    IntrusivePtr<GpuBuffer> Owner{};
    bool Dynamic{false};
    DynamicBufferResidency Residency{DynamicBufferResidency::PreferDevice};
    uint64_t Alignment{1};
    bool Output{false};
    bool Alive{false};
};

struct RDGExecutionGroup {
    RDGPassKind Kind;
    std::pmr::vector<uint32_t> Passes;
    std::pmr::vector<gpu::ResourceBarrierDescriptor> Barriers;
    std::pmr::vector<gpu::RenderPassColorAttachment> Colors;
    std::optional<gpu::RenderPassDepthStencilAttachment> Depth{};
    bool Uav{false};
#ifdef RADRAY_ENABLE_VULKAN
    size_t NativeBegin{}, NativeCount{};
#endif
};

struct RDGData {
    RDGData(std::pmr::memory_resource& memory, std::pmr::memory_resource& scratch) noexcept
        : MemoryResource(memory), ScratchResource(scratch) {}
    ~RDGData() noexcept;
    std::pmr::memory_resource& MemoryResource;
    std::pmr::memory_resource& ScratchResource;
    RDGDeviceConstraints Constraints;
    RDGCompileOptions Options;
    uint64_t Generation{};
    bool SeparatePlanes{};
#ifdef RADRAY_ENABLE_VULKAN
    VkQueueFlags QueueFlags{};
#endif
    size_t TextureCells{};
    std::pmr::vector<RDGTexture> Textures{&MemoryResource};
    std::pmr::vector<RDGBuffer> Buffers{&MemoryResource};
    std::pmr::unordered_map<gpu::Texture*, uint32_t> TextureImports{&MemoryResource};
    std::pmr::unordered_map<gpu::Buffer*, uint32_t> BufferImports{&MemoryResource};
    std::pmr::vector<RDGImportSync> ImportSync{&MemoryResource};
    std::pmr::vector<RDGBackBufferImportDescriptor> BackBufferImports{&MemoryResource};
    std::pmr::vector<gpu::FenceWaitDescriptor> Waits{&MemoryResource};
    std::pmr::vector<gpu::FenceSignalDescriptor> Signals{&MemoryResource};
    std::pmr::vector<RDGPass> Passes{&MemoryResource};
    std::pmr::vector<RDGUserPass> UserPasses{&MemoryResource};
    std::pmr::vector<RDGUpload> Uploads{&MemoryResource};
    std::pmr::vector<uint32_t> ScheduledPasses{&MemoryResource};
    std::pmr::vector<RDGExecutionGroup> Groups{&MemoryResource};
    std::pmr::vector<MeshPassId> AliveMeshPasses{&MemoryResource};
    bool Failed{false};
    bool Sealed{false};
};

template <class T, class State>
struct RDGPhysicalResource {
    Nullable<T*> Resource{nullptr};
    State CurrentState;
    bool PendingWrite{false};
    bool PendingExternalAcquire{false};
    bool NeedsExternalRelease{false};
    bool PendingQueueWait{false};
};

class RDGStateTracker {
public:
    explicit RDGStateTracker(RDGData& data) noexcept : _data(data) {}
    void Initialize();
    void BindTexture(uint32_t index, gpu::Texture* texture, gpu::TextureState initialState, std::span<const TextureSubresourceState> states) noexcept;
    std::span<const TextureSubresourceState> TextureCells(uint32_t index) const noexcept;
    void BindBuffer(uint32_t index, gpu::Buffer* buffer, gpu::BufferStates initialState) noexcept;
    const RDGPhysicalResource<gpu::Texture, gpu::TextureState>& GetTexture(uint32_t index) const noexcept { return _textures[index]; }
    const RDGPhysicalResource<gpu::Buffer, gpu::BufferStates>& GetBuffer(uint32_t index) const noexcept { return _buffers[index]; }
    void PrepareHostWrite(uint32_t index) noexcept;
    void PrepareBarriers(StagingBufferPool& staging, DynamicBufferArena& dynamic, std::span<RDGPreparedUpload> preparedUploads, std::span<const uint32_t> uploadCounts);
#ifdef RADRAY_ENABLE_VULKAN
    std::span<const gpu::vulkan::TextureBarrierVulkan> GetNativeFinalBarriers() const noexcept;
    std::span<const gpu::vulkan::TextureBarrierVulkan> NativeGroupBarriers(const RDGExecutionGroup& group) const noexcept;
    RDGVulkanTextureState NativeState(uint32_t index, uint32_t cell) const noexcept;
#endif
    std::span<const gpu::ResourceBarrierDescriptor> GetBeginBarriers() const noexcept { return _beginBarriers; }
    std::span<const gpu::ResourceBarrierDescriptor> GetFinalBarriers() const noexcept { return _finalBarriers; }
    std::span<const gpu::ResourceBarrierDescriptor> GetReleaseBarriers() const noexcept { return _releaseBarriers; }

private:
    void TransitionTexture(uint32_t index, uint32_t cell, gpu::TextureStates next, gpu::ShaderStages stages, bool write,
                           std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers) noexcept;
    RDGData& _data;
    struct CellFlags {
        bool Write{}, Acquire{}, Wait{};
#ifdef RADRAY_ENABLE_VULKAN
        bool Native{};
#endif
    };
#ifdef RADRAY_ENABLE_VULKAN
    void NativeTransition(uint32_t index, uint32_t cell, RDGVulkanTextureState next, gpu::ExternalOwnershipTransfer ownership = gpu::ExternalOwnershipTransfer::None);
    std::pmr::vector<gpu::vulkan::TextureBarrierVulkan> _nativeBarriers{&_data.MemoryResource};
    size_t _firstFinal{};
#endif
    std::pmr::vector<TextureSubresourceState> _states{&_data.MemoryResource};
    std::pmr::vector<CellFlags> _flags{&_data.MemoryResource};
    void TransitionBuffer(uint32_t index, gpu::BufferStates next, bool write, std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers) noexcept;
    std::pmr::vector<RDGPhysicalResource<gpu::Texture, gpu::TextureState>> _textures{&_data.MemoryResource};
    std::pmr::vector<RDGPhysicalResource<gpu::Buffer, gpu::BufferStates>> _buffers{&_data.MemoryResource};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> _beginBarriers{&_data.MemoryResource};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> _finalBarriers{&_data.MemoryResource};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> _releaseBarriers{&_data.MemoryResource};
};

// Different subpasses can read the same subresource with different descriptor layouts.
// Keep the distinction in the graph's private view caches, never on a shared view.
struct RDGViewKey {
    gpu::TextureViewDescriptor Desc;
#ifdef RADRAY_ENABLE_VULKAN
    VkImageLayout InputLayout{VK_IMAGE_LAYOUT_UNDEFINED};
#endif

    bool IsOrdinaryView() const noexcept {
#ifdef RADRAY_ENABLE_VULKAN
        return InputLayout == VK_IMAGE_LAYOUT_UNDEFINED;
#else
        return true;
#endif
    }

    Nullable<unique_ptr<gpu::TextureView>> Create(gpu::Device& device) const noexcept {
#ifdef RADRAY_ENABLE_VULKAN
        if (!IsOrdinaryView()) return gpu::vulkan::CreateInputAttachmentViewVulkan(device, {Desc.Target, Desc.Dim, Desc.Format, Desc.Range}, InputLayout);
#endif
        return device.CreateTextureView(Desc);
    }

    bool operator==(const RDGViewKey& other) const noexcept {
#ifdef RADRAY_ENABLE_VULKAN
        if (InputLayout != other.InputLayout) return false;
#endif
        const auto& b = other.Desc;
        return Desc.Target == b.Target && Desc.Dim == b.Dim && Desc.Format == b.Format && Desc.Range == b.Range && Desc.Usage == b.Usage;
    }
};

struct RDGExecution {
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, const RDGViewKey& key, bool create);
    struct FrameView {
        RDGTextureHandle Texture;
        RDGViewKey Key;
        gpu::TextureView* View;
    };
    RDGData& Data;
    FrameSlot& Slot;
    RDGTransientResourcePool& Pool;
    StagingBufferPool& Staging;
    DynamicBufferArena& Dynamic;
    Nullable<gpu::CommandBuffer*> Command{nullptr};
    RDGStateTracker States{Data};
    Nullable<const RDGPass*> Pass{nullptr};
#ifdef RADRAY_ENABLE_VULKAN
    Nullable<const RDGVulkanStage*> Stage{nullptr};
#endif
    std::pmr::vector<FrameView> Views{&Data.MemoryResource};
    std::pmr::vector<unique_ptr<gpu::TextureView>> ViewOwners{&Data.MemoryResource};
    std::pmr::vector<RDGBufferSlice> Slices{&Data.MemoryResource};
    std::pmr::vector<RDGPreparedUpload> PreparedUploads{&Data.MemoryResource};
    std::pmr::vector<gpu::VulkanBinarySemaphoreWaitDescriptor> AcquireWaits{&Data.MemoryResource};
    std::pmr::vector<gpu::VulkanBinarySemaphore*> PresentSignals{&Data.MemoryResource};
};

}  // namespace detail

namespace {

using namespace detail;

bool IsUpload(const RDGPass& pass) noexcept {
    return pass.Kind == RDGPassKind::Upload || pass.Kind == RDGPassKind::HostWrite;
}

RDGUserPass& User(RDGData& data, const RDGPass& pass) noexcept { return data.UserPasses[pass.Payload]; }
const RDGUserPass& User(const RDGData& data, const RDGPass& pass) noexcept { return data.UserPasses[pass.Payload]; }
RDGUpload& Upload(RDGData& data, const RDGPass& pass) noexcept { return data.Uploads[pass.Payload]; }
const RDGUpload& Upload(const RDGData& data, const RDGPass& pass) noexcept { return data.Uploads[pass.Payload]; }
std::span<const RDGAccess> Accesses(const RDGData& data, const RDGPass& pass) noexcept {
    if (IsUpload(pass)) {
        const auto& upload = Upload(data, pass);
        return upload.ScatterAccesses.empty() ? std::span<const RDGAccess>{&upload.Access, 1}
                                              : std::span<const RDGAccess>{upload.ScatterAccesses};
    }
    return User(data, pass).AccessTable.Accesses;
}
std::string_view PassName(const RDGData& data, const RDGPass& pass) noexcept {
    if (IsUpload(pass)) {
        const auto& upload = Upload(data, pass);
        if (!upload.ScatterRanges.empty()) return "UploadBuffers";
        return upload.Access.Texture ? "UploadTexture" : "UploadBuffer";
    }
    return User(data, pass).Name;
}
RDGPreparedUpload& Prepared(RDGExecution& execution, const RDGPass& pass) noexcept { return execution.PreparedUploads[pass.PreparedUpload]; }

void RequireOpen(const RDGData& data) noexcept {
    if (data.Sealed) RADRAY_ABORT("RDG: declarations cannot change after Compile");
}

void Fail(RDGData& data, std::string_view message) noexcept {
    RADRAY_ERR_LOG("RDG: {}", message);
    data.Failed = true;
}

bool SameDescriptor(const gpu::TextureDescriptor& a, const gpu::TextureDescriptor& b) noexcept {
    return a.Dim == b.Dim && a.Width == b.Width && a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize &&
           a.MipLevels == b.MipLevels && a.SampleCount == b.SampleCount && a.Format == b.Format && a.Memory == b.Memory && a.Usage == b.Usage && a.Hints == b.Hints;
}

gpu::TextureViewUsage DepthUsage(gpu::TextureState state) noexcept {
    switch (state) {
        case gpu::TextureState::DepthRead: return gpu::TextureViewUsage::DepthRead;
        case gpu::TextureState::DepthWrite: return gpu::TextureViewUsage::DepthWrite;
        case gpu::TextureState::DepthReadStencilWrite: return gpu::TextureViewUsage::DepthReadStencilWrite;
        case gpu::TextureState::DepthWriteStencilRead: return gpu::TextureViewUsage::DepthWriteStencilRead;
        default: return gpu::TextureViewUsage::UNKNOWN;
    }
}

bool IsWriteState(gpu::TextureStates state) noexcept {
    return bool(state & (gpu::TextureState::RenderTarget | gpu::TextureState::DepthWrite | gpu::TextureState::DepthReadStencilWrite |
                         gpu::TextureState::DepthWriteStencilRead | gpu::TextureState::UnorderedAccess | gpu::TextureState::CopyDestination));
}

bool IsWriteState(gpu::BufferStates state) noexcept {
    return state == gpu::BufferState::HostWrite || state == gpu::BufferState::UnorderedAccess || state == gpu::BufferState::CopyDestination;
}

bool IsReadOnlyBufferState(gpu::BufferStates state) noexcept {
    constexpr auto kReadOnlyBufferStates = gpu::BufferState::CopySource | gpu::BufferState::Vertex | gpu::BufferState::Index |
                                           gpu::BufferState::CBuffer | gpu::BufferState::ShaderRead | gpu::BufferState::Indirect;
    return state && !(state & ~kReadOnlyBufferStates);
}

bool ValidBufferState(const gpu::BufferDescriptor& desc, gpu::BufferStates state) noexcept {
    if (IsReadOnlyBufferState(state)) {
        const auto compatible = [&](gpu::BufferState bit, gpu::BufferUse usage) {
            return !state.HasFlag(bit) || desc.Usage.HasFlag(usage);
        };
        return compatible(gpu::BufferState::CopySource, gpu::BufferUse::CopySource) &&
               compatible(gpu::BufferState::Vertex, gpu::BufferUse::Vertex) &&
               compatible(gpu::BufferState::Index, gpu::BufferUse::Index) &&
               compatible(gpu::BufferState::CBuffer, gpu::BufferUse::CBuffer) &&
               compatible(gpu::BufferState::ShaderRead, gpu::BufferUse::Resource) &&
               compatible(gpu::BufferState::Indirect, gpu::BufferUse::Indirect);
    }
    using enum gpu::BufferState;
    switch (static_cast<gpu::BufferState>(state)) {
        case Undefined:
        case Common: return true;
        case gpu::BufferState::CopySource: return desc.Usage.HasFlag(gpu::BufferUse::CopySource);
        case gpu::BufferState::CopyDestination: return desc.Usage.HasFlag(gpu::BufferUse::CopyDestination);
        case gpu::BufferState::Vertex: return desc.Usage.HasFlag(gpu::BufferUse::Vertex);
        case gpu::BufferState::Index: return desc.Usage.HasFlag(gpu::BufferUse::Index);
        case gpu::BufferState::CBuffer: return desc.Usage.HasFlag(gpu::BufferUse::CBuffer);
        case ShaderRead: return desc.Usage.HasFlag(gpu::BufferUse::Resource);
        case gpu::BufferState::UnorderedAccess: return desc.Usage.HasFlag(gpu::BufferUse::UnorderedAccess);
        case gpu::BufferState::Indirect: return desc.Usage.HasFlag(gpu::BufferUse::Indirect);
        case HostRead: return desc.Memory == gpu::MemoryType::HostReadBack && desc.Usage.HasFlag(gpu::BufferUse::MapRead);
        case HostWrite: return desc.Usage.HasFlag(gpu::BufferUse::MapWrite);
        default: return false;
    }
}

bool ValidTextureState(const gpu::TextureDescriptor& desc, gpu::TextureState state) noexcept {
    using enum gpu::TextureState;
    switch (state) {
        case Undefined:
        case Common:
        case Present: return true;
        case ResolveSource:
        case CopySource: return desc.Usage.HasFlag(gpu::TextureUse::CopySource);
        case ResolveDestination:
        case CopyDestination: return desc.Usage.HasFlag(gpu::TextureUse::CopyDestination);
        case AttachmentResolveDestination: return bool(desc.Usage & (gpu::TextureUse::RenderTarget | gpu::TextureUse::DepthStencilWrite));
        case ShaderRead: return desc.Usage.HasFlag(gpu::TextureUse::Resource);
        case RenderTarget: return desc.Usage.HasFlag(gpu::TextureUse::RenderTarget) && !gpu::IsDepthStencilFormat(desc.Format);
        case DepthRead: return desc.Usage.HasFlag(gpu::TextureUse::DepthStencilRead) && gpu::IsDepthStencilFormat(desc.Format);
        case DepthWrite: return desc.Usage.HasFlag(gpu::TextureUse::DepthStencilWrite) && gpu::IsDepthStencilFormat(desc.Format);
        case DepthReadStencilWrite:
        case DepthWriteStencilRead: return desc.Usage.HasFlag(gpu::TextureUse::DepthStencilRead | gpu::TextureUse::DepthStencilWrite) && gpu::IsDepthStencilFormat(desc.Format);
        case UnorderedAccess: return desc.Usage.HasFlag(gpu::TextureUse::UnorderedAccess);
        default: return false;
    }
}

bool ValidImportedCell(const gpu::TextureDescriptor& desc, const TextureSubresourceState& cell) noexcept {
    using enum gpu::TextureState;
    if (cell.Stages.value() & ~gpu::ShaderStages{gpu::ShaderStage::Graphics | gpu::ShaderStage::Compute}.value()) return false;
    if (cell.Defined && cell.State == Undefined) return false;
    auto state = cell.State;
    if (state.HasFlag(ShaderRead) && state != ShaderRead) {
        if (!desc.Usage.HasFlag(gpu::TextureUse::Resource)) return false;
        state &= ~gpu::TextureStates{ShaderRead};
        if (state != DepthRead && state != DepthReadStencilWrite && state != DepthWriteStencilRead) return false;
    }
    return ValidTextureState(desc, static_cast<gpu::TextureState>(state.value()));
}

bool UsesCoupledDepthStencilLayouts(const RDGData& data, const gpu::TextureDescriptor& desc) noexcept {
    return !data.SeparatePlanes && gpu::GetTextureFormatAspects(desc.Format).HasFlag(gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil);
}

bool ValidAccess(const RDGData& data, const RDGPass& pass, const RDGAccess& access) noexcept;

void AddAccess(RDGData& data, uint32_t passIndex, RDGAccess access) {
    RequireOpen(data);
    if ((access.Texture && access.Index >= data.Textures.size()) || (!access.Texture && access.Index >= data.Buffers.size())) {
        Fail(data, "invalid resource handle");
        return;
    }
    auto& pass = data.Passes[passIndex];
    const auto [existing, inserted] = User(data, pass).AccessTable.FindOrEmplace(access);
    if (inserted) return;
    const auto combined = gpu::TextureStates{access.State | existing->State};
    const bool sampledDepth = combined == (gpu::TextureState::DepthRead | gpu::TextureState::ShaderRead);
    if (access.Texture && (access.Local || existing->Local || sampledDepth)) {
        if (access.Write || existing->Write ||
            (combined != gpu::TextureState::ShaderRead && !sampledDepth)) {
            Fail(data, "sampled input overlaps a writable or incompatible subresource");
            return;
        }
        // An unrestricted shader declaration broadens the shader visibility.
        if ((!access.Local && access.State == uint32_t(gpu::TextureState::ShaderRead)) ||
            (!existing->Local && existing->State == uint32_t(gpu::TextureState::ShaderRead))) existing->WholeShaderView = true;
        if (existing->WholeShaderView)
            existing->Stages = {};
        else
            existing->Stages |= access.Stages;
        existing->State = combined.value();
        existing->Read = true;
        existing->Preserve |= access.Preserve;
        existing->Local |= access.Local;
        return;
    }
    if (existing->State != access.State) {
        if (!access.Texture && !existing->Write && !access.Write &&
            IsReadOnlyBufferState(gpu::BufferStates{existing->State}) && IsReadOnlyBufferState(gpu::BufferStates{access.State})) {
            access.State |= existing->State;
            if (ValidAccess(data, pass, access)) {
                existing->State = access.State;
                return;
            }
        }
        Fail(data, "conflicting states on an overlapping resource range");
        return;
    }
    existing->Read |= access.Read;
    existing->Write |= access.Write;
    existing->Preserve |= access.Preserve;
    existing->Discard |= access.Discard;
}

void BufferAccess(RDGData& data, uint32_t pass, RDGBufferHandle buffer, gpu::BufferStates state, bool read, bool write) {
    AddAccess(data, pass, {false, buffer.Index, state.value(), read, write, write});
}

template <class F>
bool ForTextureCells(const gpu::TextureDescriptor& desc, gpu::SubresourceRange requested, F&& process) {
    const auto range = gpu::NormalizeSubresourceRange(desc, requested);
    if (!range || TextureSubresourceCount(desc) > std::numeric_limits<uint32_t>::max()) return false;
    for (const auto aspect : {gpu::TextureAspect::Color, gpu::TextureAspect::Depth, gpu::TextureAspect::Stencil}) {
        if (!range->Aspects.HasFlag(aspect)) continue;
        for (uint32_t layer = 0; layer < range->ArrayLayerCount; ++layer) {
            const auto first = TextureSubresourceIndex(desc, range->BaseMipLevel, range->BaseArrayLayer + layer, aspect);
            for (uint32_t mip = 0; mip < range->MipLevelCount; ++mip) process(static_cast<uint32_t>(first + mip), aspect);
        }
    }
    return true;
}

void AddTextureRange(RDGData& data, uint32_t pass, RDGAccess access, gpu::SubresourceRange range) {
    if (access.Index >= data.Textures.size() || !ForTextureCells(data.Textures[access.Index].Desc, range, [&](uint32_t cell, gpu::TextureAspect) {
            access.Cell = cell;
            AddAccess(data, pass, access);
        })) Fail(data, "invalid texture access range");
}

void TextureAccess(RDGData& data, uint32_t pass, RDGTextureHandle texture, gpu::TextureState state, bool read, bool write) {
    AddTextureRange(data, pass, {true, texture.Index, static_cast<uint32_t>(state), read, write, write}, gpu::SubresourceRange::AllSub());
}

uint32_t AddNode(RDGData& data, RDGPassKind kind, uint32_t payload) {
    if (data.Passes.size() >= std::numeric_limits<uint32_t>::max()) RADRAY_ABORT("RDG: too many passes");
    const auto index = static_cast<uint32_t>(data.Passes.size());
    data.Passes.push_back({kind, payload, std::pmr::vector<uint32_t>{&data.MemoryResource}, std::pmr::vector<uint32_t>{&data.MemoryResource}});
    return index;
}

uint32_t AddPass(RDGData& data, std::string_view name, RDGPassKind kind) {
    RequireOpen(data);
    if (data.Passes.size() >= std::numeric_limits<uint32_t>::max()) RADRAY_ABORT("RDG: too many passes");
    const auto index = static_cast<uint32_t>(data.Passes.size());
    const auto payload = static_cast<uint32_t>(data.UserPasses.size());
    std::pmr::string passName{name, &data.MemoryResource};
    data.UserPasses.push_back(RDGUserPass{.Name = std::move(passName),
                                          .AccessTable = RDGAccessTable{&data.MemoryResource},
                                          .MeshPasses = std::pmr::vector<MeshPassId>{&data.MemoryResource},
                                          .Colors = std::pmr::vector<RDGColorAttachment>{&data.MemoryResource},
                                          .LocalInputs = std::pmr::vector<PixelLocalBinding>{&data.MemoryResource}});
    AddNode(data, kind, payload);
    return index;
}

bool ValidLoad(gpu::LoadAction action) noexcept {
    return action == gpu::LoadAction::Clear || action == gpu::LoadAction::Load || action == gpu::LoadAction::DontCare;
}

bool ValidStore(gpu::StoreAction action) noexcept {
    return action == gpu::StoreAction::Store || action == gpu::StoreAction::Discard;
}

void ValidateAttachments(RDGData& data, RDGPass& pass) {
    if (pass.Kind != RDGPassKind::Raster) return;
    if (User(data, pass).Colors.empty() && !User(data, pass).Depth) Fail(data, "raster pass requires an attachment");
    std::optional<array<uint32_t, 4>> shape;
    auto& raster = User(data, pass);
    const auto validate = [&](RDGTextureHandle handle, Nullable<gpu::TextureView*> view, gpu::SubresourceRange& range, gpu::TextureViewUsage usage) {
        const auto& resource = data.Textures[handle.Index];
        const auto& desc = resource.Desc;
        if (view) {
            const auto v = view->GetDesc();
            if (!resource.Imported || v.Target != resource.Imported.Get() || !view->IsValid() || v.Usage != usage ||
                gpu::IsDepthStencilFormat(v.Format) != gpu::IsDepthStencilFormat(desc.Format)) {
                Fail(data, "explicit attachment view does not match the imported resource or usage");
                return;
            }
            range = v.Range;
        }
        const auto normalized = gpu::NormalizeSubresourceRange(desc, range);
        if (!normalized || normalized->MipLevelCount != 1 || normalized->BaseMipLevel >= 32 ||
            normalized->Aspects != gpu::GetTextureFormatAspects(desc.Format)) {
            Fail(data, "invalid attachment subresource range");
            return;
        }
        const auto layers = desc.Dim == gpu::TextureDimension::Dim3D ? std::max(1u, desc.DepthOrArraySize >> normalized->BaseMipLevel) : normalized->ArrayLayerCount;
        const array current{std::max(1u, desc.Width >> normalized->BaseMipLevel), std::max(1u, desc.Height >> normalized->BaseMipLevel), layers, desc.SampleCount};
        if (shape && *shape != current) Fail(data, "attachment dimensions, layers and samples must match");
        shape = current;
        range = *normalized;
        const auto area = raster.RenderArea.value_or(Rect{0, 0, current[0], current[1]});
        if (area.X < 0 || area.Y < 0 || !area.Width || !area.Height ||
            uint64_t(area.X) + area.Width > current[0] || uint64_t(area.Y) + area.Height > current[1]) {
            Fail(data, "render area exceeds attachment subresource");
            return;
        }
        if (area.Width != current[0] || area.Height != current[1]) {
            ForTextureCells(desc, range, [&](uint32_t cell, gpu::TextureAspect) {
                if (auto access = raster.AccessTable.Find(true, handle.Index, cell)) access->Preserve = true;
            });
        }
    };
    for (uint32_t slot = 0; slot < User(data, pass).Colors.size(); ++slot) {
        auto& color = raster.Colors[slot];
        if (color.Slot != slot) Fail(data, "color attachment slots must be contiguous from zero");
        if (!ValidLoad(color.Load) || !ValidStore(color.Store)) Fail(data, "invalid color attachment load/store");
        validate(color.Texture, color.View, color.Range, gpu::TextureViewUsage::RenderTarget);
    }
    if (User(data, pass).Depth) {
        auto& depth = *raster.Depth;
        const auto usage = DepthUsage(depth.State);
        const bool stencil = gpu::GetTextureFormatAspects(data.Textures[depth.Texture.Index].Desc.Format).HasFlag(gpu::TextureAspect::Stencil);
        if (!ValidLoad(depth.DepthLoad) || !ValidStore(depth.DepthStore) || !ValidLoad(depth.StencilLoad) || !ValidStore(depth.StencilStore)) Fail(data, "invalid depth/stencil load/store");
        if ((gpu::IsDepthReadOnly(usage) && (depth.DepthLoad != gpu::LoadAction::Load || depth.DepthStore != gpu::StoreAction::Store)) ||
            (stencil && gpu::IsStencilReadOnly(usage) && (depth.StencilLoad != gpu::LoadAction::Load || depth.StencilStore != gpu::StoreAction::Store))) Fail(data, "read-only depth/stencil aspects require Load and Store");
        validate(depth.Texture, depth.View, depth.Range, usage);
    }
    for (const auto& binding : raster.LocalInputs) {
        const auto& desc = data.Textures[binding.Source.Index].Desc;
        const auto mip = binding.Range.BaseMipLevel;
        if (!shape || (*shape)[0] != std::max(1u, desc.Width >> mip) ||
            (*shape)[1] != std::max(1u, desc.Height >> mip) || (*shape)[2] != 1 || (*shape)[3] != desc.SampleCount)
            Fail(data, "pixel-local input must match raster attachment dimensions and samples");
        if (binding.CopyPass && std::none_of(raster.Colors.begin(), raster.Colors.end(), [&](const auto& target) {
                return target.Texture == binding.Source && target.Range == binding.Range &&
                       (target.Load == gpu::LoadAction::Clear || target.Load == gpu::LoadAction::Load);
            })) Fail(data, "snapshot requires a matching color attachment with Load or Clear");
    }
    if (shape) {
        User(data, pass).Width = (*shape)[0];
        User(data, pass).Height = (*shape)[1];
        User(data, pass).Layers = (*shape)[2];
    }
}

bool ValidAccess(const RDGData& data, const RDGPass& pass, const RDGAccess& access) noexcept {
    if (access.Texture) {
        const auto& desc = data.Textures[access.Index].Desc;
        if (access.RenderAttachment) return pass.Kind == RDGPassKind::VulkanRenderPass;
        if (pass.Kind == RDGPassKind::Copy && User(data, pass).Snapshot && access.Read &&
            !data.Textures[access.Index].Imported && access.State == uint32_t(gpu::TextureState::CopySource)) return true;
        if (gpu::TextureStates{access.State} == (gpu::TextureState::ShaderRead | gpu::TextureState::DepthRead)) {
            if (pass.Kind != RDGPassKind::Raster || access.Write || !desc.Usage.HasFlag(gpu::TextureUse::DepthStencilRead | gpu::TextureUse::Resource)) return false;
            const auto& depth = User(data, pass).Depth;
            const auto cell = TextureSubresourceAt(desc, access.Cell);
            return depth && depth->Texture.Index == access.Index && depth->Range.BaseMipLevel == cell.BaseMipLevel &&
                   cell.BaseArrayLayer >= depth->Range.BaseArrayLayer && cell.BaseArrayLayer - depth->Range.BaseArrayLayer < depth->Range.ArrayLayerCount &&
                   gpu::TextureStateForAspect(depth->State, static_cast<gpu::TextureAspect>(cell.Aspects.value())) == gpu::TextureState::DepthRead;
        }
        const auto state = static_cast<gpu::TextureState>(access.State);
        if (!ValidTextureState(desc, state)) return false;
        if ((pass.Kind == RDGPassKind::Compute || pass.Kind == RDGPassKind::VulkanRenderPass) && state != gpu::TextureState::ShaderRead && state != gpu::TextureState::UnorderedAccess) return false;
        if (pass.Kind == RDGPassKind::Raster && state != gpu::TextureState::ShaderRead && state != gpu::TextureState::UnorderedAccess) {
            const bool color = state == gpu::TextureState::RenderTarget && std::any_of(User(data, pass).Colors.begin(), User(data, pass).Colors.end(), [&](const auto& attachment) { return attachment.Texture.Index == access.Index; });
            const bool depth = User(data, pass).Depth && User(data, pass).Depth->Texture.Index == access.Index && gpu::TextureStateForAspect(User(data, pass).Depth->State, static_cast<gpu::TextureAspect>(TextureSubresourceAt(desc, access.Cell).Aspects.value())) == state;
            if (!color && !depth) return false;
        }
        if (access.Write) {
            return state == gpu::TextureState::UnorderedAccess || state == gpu::TextureState::CopyDestination ||
                   state == gpu::TextureState::RenderTarget || DepthUsage(state) == gpu::TextureViewUsage::DepthWrite ||
                   state == gpu::TextureState::DepthReadStencilWrite || state == gpu::TextureState::DepthWriteStencilRead;
        }
        return state == gpu::TextureState::ShaderRead || state == gpu::TextureState::CopySource ||
               state == gpu::TextureState::DepthRead || state == gpu::TextureState::UnorderedAccess;
    }
    const auto state = gpu::BufferStates{access.State};
    if (!ValidBufferState(data.Buffers[access.Index].Desc, state)) return false;
    if (pass.Kind == RDGPassKind::Raster || pass.Kind == RDGPassKind::VulkanRenderPass || pass.Kind == RDGPassKind::Compute) {
        if (state == gpu::BufferState::UnorderedAccess) return true;
        auto allowed = gpu::BufferState::CBuffer | gpu::BufferState::ShaderRead | gpu::BufferState::Indirect;
        if (pass.Kind != RDGPassKind::Compute) allowed |= gpu::BufferState::Vertex | gpu::BufferState::Index;
        return !access.Write && state && !(state & ~allowed);
    }
    if (access.Write) return state == gpu::BufferState::CopyDestination ||
                             (pass.Kind == RDGPassKind::HostWrite && state == gpu::BufferState::HostWrite);
    return state == gpu::BufferState::CopySource;
}

RDGTextureViewDescriptor DefaultViewRequest(gpu::TextureViewUsage usage) noexcept {
    const uint32_t mipCount = usage == gpu::TextureViewUsage::Resource ? gpu::SubresourceRange::All : 1u;
    return {.Range = {0, gpu::SubresourceRange::All, 0, mipCount}, .Usage = usage};
}

gpu::Texture& ResolveTexture(const RDGExecution& execution, RDGTextureHandle handle) noexcept {
    if (handle.Index >= execution.Data.Textures.size() || !execution.States.GetTexture(handle.Index).Resource) RADRAY_ABORT("RDG: resolving undeclared texture");
    return *execution.States.GetTexture(handle.Index).Resource;
}

RDGBufferSlice ResolveBuffer(const RDGExecution& execution, RDGBufferHandle handle) noexcept {
    if (handle.Index >= execution.Slices.size()) RADRAY_ABORT("RDG: invalid buffer handle");
    return execution.Slices[handle.Index];
}

Nullable<gpu::TextureView*> ResolveTextureView(RDGExecution& execution, RDGTextureHandle handle, const RDGTextureViewDescriptor& request, bool create, bool attachmentTable = false) noexcept {
    const auto usage = request.Usage;
    if (handle.Index >= execution.Data.Textures.size() || !execution.States.GetTexture(handle.Index).Resource) return nullptr;
    auto& texture = ResolveTexture(execution, handle);
    const auto desc = texture.GetDesc();
    auto dim = request.Dim == gpu::TextureDimension::UNKNOWN ? desc.Dim : request.Dim;
    if (request.Dim == gpu::TextureDimension::UNKNOWN && usage != gpu::TextureViewUsage::Resource &&
        (dim == gpu::TextureDimension::Cube || dim == gpu::TextureDimension::CubeArray)) dim = gpu::TextureDimension::Dim2DArray;
    auto range = request.Range;
    if (!range.Aspects && usage == gpu::TextureViewUsage::Resource && gpu::IsDepthStencilFormat(desc.Format)) range.Aspects = gpu::TextureAspect::Depth;
    if (range.ArrayLayerCount == gpu::SubresourceRange::All && (dim == gpu::TextureDimension::Dim1D || dim == gpu::TextureDimension::Dim2D || dim == gpu::TextureDimension::Dim3D)) range.ArrayLayerCount = 1;
    const auto normalized = gpu::NormalizeSubresourceRange(desc, range);
    if (!normalized) return nullptr;
    if (!attachmentTable && execution.Pass && !IsUpload(*execution.Pass)) {
        const auto& user = User(execution.Data, *execution.Pass);
        bool compatible = true;
        ForTextureCells(desc, *normalized, [&](uint32_t cell, gpu::TextureAspect aspect) {
#ifdef RADRAY_ENABLE_VULKAN
            const auto access = execution.Stage ? execution.Stage.Get()->Accesses.Find(true, handle.Index, cell) : user.AccessTable.Find(true, handle.Index, cell);
#else
            const auto access = user.AccessTable.Find(true, handle.Index, cell);
#endif
            if (!access) {
                compatible = false;
                return;
            }
            if (access->RenderAttachment) {
                compatible = false;
                return;
            }
            const gpu::TextureStates states{access->State};
            if (usage == gpu::TextureViewUsage::Resource)
                compatible &= states.HasFlag(gpu::TextureState::ShaderRead);
            else if (usage == gpu::TextureViewUsage::UnorderedAccess)
                compatible &= states == gpu::TextureState::UnorderedAccess;
            else if (usage == gpu::TextureViewUsage::RenderTarget)
                compatible &= states == gpu::TextureState::RenderTarget;
            else
                compatible &= user.Depth && user.Depth->Texture == handle && DepthUsage(user.Depth->State) == usage &&
                              states.HasFlag(static_cast<gpu::TextureState>(gpu::TextureStateForAspect(user.Depth->State, aspect).value()));
        });
        if (!compatible) return nullptr;
    }
    const gpu::TextureViewDescriptor descriptor{&texture, dim, request.Format == gpu::TextureFormat::UNKNOWN ? desc.Format : request.Format, *normalized, usage};
    return execution.ResolveView(handle, {descriptor}, create);
}

Nullable<gpu::TextureView*> ResolveTextureView(RDGExecution& execution, RDGTextureHandle handle, gpu::TextureViewUsage usage) noexcept {
    return ResolveTextureView(execution, handle, DefaultViewRequest(usage), false);
}

template <class Attachment>
Nullable<gpu::TextureView*> ResolveAttachmentView(RDGExecution& execution, const Attachment& attachment, gpu::TextureViewUsage usage, bool create) noexcept {
    if (attachment.View) return attachment.View;
    return ResolveTextureView(execution, attachment.Texture, {.Range = attachment.Range, .Usage = usage}, create);
}

struct GroupAccess {
    size_t Group{std::numeric_limits<size_t>::max()};
    RDGAccess Access{};
};

size_t AccessIndex(const RDGData& data, const RDGAccess& access) noexcept {
    return access.Texture ? data.Textures[access.Index].CellOffset + access.Cell : data.TextureCells + access.Index;
}

bool CanMerge(const RDGData& data, const RDGPass& candidate, std::span<const GroupAccess> accesses) noexcept {
    if (data.Groups.empty()) return false;
    const auto& group = data.Groups.back();
    if (group.Kind != candidate.Kind) return false;
    if (group.Kind == RDGPassKind::Upload) return true;
    if (group.Kind != RDGPassKind::Raster && group.Kind != RDGPassKind::Compute) return false;
    const auto& previous = data.Passes[group.Passes.back()];
    if (group.Kind == RDGPassKind::Raster) {
        const auto& left = User(data, previous);
        const auto& right = User(data, candidate);
        const auto aRect = left.RenderArea.value_or(Rect{0, 0, left.Width, left.Height});
        const auto bRect = right.RenderArea.value_or(Rect{0, 0, right.Width, right.Height});
        if (aRect.X != bRect.X || aRect.Y != bRect.Y || aRect.Width != bRect.Width || aRect.Height != bRect.Height) return false;
        if (User(data, previous).Colors.size() != User(data, candidate).Colors.size() || bool(User(data, previous).Depth) != bool(User(data, candidate).Depth)) return false;
        for (size_t i = 0; i < User(data, previous).Colors.size(); ++i) {
            const auto& a = User(data, previous).Colors[i];
            const auto& b = User(data, candidate).Colors[i];
            if (a.Slot != b.Slot || a.Texture != b.Texture || a.View != b.View || a.Range != b.Range || a.Store != gpu::StoreAction::Store || b.Load != gpu::LoadAction::Load) return false;
        }
        if (User(data, previous).Depth) {
            const auto& a = *User(data, previous).Depth;
            const auto& b = *User(data, candidate).Depth;
            if (a.Texture != b.Texture || a.View != b.View || a.Range != b.Range || a.State != b.State || a.DepthStore != gpu::StoreAction::Store || b.DepthLoad != gpu::LoadAction::Load) return false;
            const bool stencil = gpu::GetTextureFormatAspects(data.Textures[a.Texture.Index].Desc.Format).HasFlag(gpu::TextureAspect::Stencil);
            if (stencil && (a.StencilStore != gpu::StoreAction::Store || b.StencilLoad != gpu::LoadAction::Load)) return false;
        }
    }
    for (const auto& access : Accesses(data, candidate)) {
        const auto& entry = accesses[AccessIndex(data, access)];
        if (entry.Group != data.Groups.size() - 1) continue;
        const auto& old = entry.Access;
        if (old.State != access.State || old.Stages != access.Stages) return false;
        if (candidate.Kind == RDGPassKind::Raster && access.Texture) {
            if (User(data, candidate).Depth && User(data, candidate).Depth->Texture.Index == access.Index && access.State == static_cast<uint32_t>(User(data, candidate).Depth->State)) continue;
            if (access.State == static_cast<uint32_t>(gpu::TextureState::RenderTarget) &&
                std::any_of(User(data, candidate).Colors.begin(), User(data, candidate).Colors.end(), [&](const auto& color) { return color.Texture.Index == access.Index; })) continue;
        }
        if (old.Write || access.Write) return false;
    }
    return true;
}

bool SchedulePasses(RDGData& data) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile.Schedule");
    const auto count = data.Passes.size();
    std::pmr::vector<std::pmr::vector<uint32_t>> dependents(count, &data.ScratchResource);
    std::pmr::vector<uint32_t> inDegree(count, 0, &data.ScratchResource);
    std::pmr::vector<uint32_t> seen(count, std::numeric_limits<uint32_t>::max(), &data.ScratchResource);
    std::pmr::set<uint32_t> readyHost{&data.ScratchResource};
    std::pmr::set<uint32_t> readyUpload{&data.ScratchResource};
    std::pmr::set<uint32_t> readyOther{&data.ScratchResource};
    const auto enqueue = [&](uint32_t index) {
        const auto kind = data.Passes[index].Kind;
        (kind == RDGPassKind::HostWrite ? readyHost : kind == RDGPassKind::Upload || kind == RDGPassKind::Copy ? readyUpload
                                                                                                               : readyOther)
            .insert(index);
    };
    size_t aliveCount = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const auto& pass = data.Passes[index];
        if (!pass.Alive) continue;
        ++aliveCount;
        const auto add = [&](const auto& dependencies) {
            for (const auto dep : dependencies) {
                if (!data.Passes[dep].Alive || seen[dep] == index) continue;
                seen[dep] = index;
                dependents[dep].push_back(index);
                ++inDegree[index];
            }
        };
        add(pass.DataDependencies);
        add(pass.OrderDependencies);
        if (!inDegree[index]) enqueue(index);
    }
    std::pmr::vector<GroupAccess> accesses(data.TextureCells + data.Buffers.size(), &data.ScratchResource);
    data.ScheduledPasses.reserve(aliveCount);
    std::optional<uint32_t> nextLocal;
    while (!readyHost.empty() || !readyUpload.empty() || !readyOther.empty()) {
        uint32_t index;
        if (!readyHost.empty()) {
            index = *readyHost.begin();
            readyHost.erase(readyHost.begin());
        } else if (nextLocal) {
            index = *nextLocal;
            (data.Passes[index].Kind == RDGPassKind::Copy ? readyUpload : readyOther).erase(index);
        } else {
            auto merge = readyOther.end();
            if (!data.Groups.empty() && data.Groups.back().Kind != RDGPassKind::Upload && data.Groups.back().Kind != RDGPassKind::Copy) {
                merge = std::find_if(readyOther.begin(), readyOther.end(), [&](uint32_t value) { return CanMerge(data, data.Passes[value], accesses); });
            }
            if (merge != readyOther.end()) {
                index = *merge;
                readyOther.erase(merge);
            } else if (!readyUpload.empty()) {
                index = *readyUpload.begin();
                readyUpload.erase(readyUpload.begin());
            } else {
                index = *readyOther.begin();
                readyOther.erase(readyOther.begin());
            }
        }
        const auto& pass = data.Passes[index];
        data.ScheduledPasses.push_back(index);
        if (pass.Kind != RDGPassKind::HostWrite) {
            if (!CanMerge(data, pass, accesses)) data.Groups.push_back({pass.Kind,
                                                                        std::pmr::vector<uint32_t>{&data.MemoryResource},
                                                                        std::pmr::vector<gpu::ResourceBarrierDescriptor>{&data.MemoryResource},
                                                                        std::pmr::vector<gpu::RenderPassColorAttachment>{&data.MemoryResource}});
            data.Groups.back().Passes.push_back(index);
            for (const auto& access : Accesses(data, pass)) {
                auto& entry = accesses[AccessIndex(data, access)];
                if (entry.Group != data.Groups.size() - 1)
                    entry = {data.Groups.size() - 1, access};
                else
                    entry.Access.Write |= access.Write;
            }
        }
        nextLocal.reset();
        for (const auto next : dependents[index]) {
            if (--inDegree[next] != 0) continue;
            enqueue(next);
            const auto& candidate = data.Passes[next];
            if (nextLocal || IsUpload(candidate)) continue;
            const auto& user = User(data, candidate);
            if (user.LocalInputs.empty() && !user.Snapshot) continue;
            for (const auto& output : Accesses(data, pass)) {
                if (!output.Texture || !output.Write) continue;
                const auto input = user.AccessTable.Find(true, output.Index, output.Cell);
                if (input && input->Read && (input->Local || user.Snapshot)) {
                    nextLocal = next;
                    break;
                }
            }
        }
    }
    if (data.ScheduledPasses.size() != aliveCount) Fail(data, "cannot schedule all live passes");
    return !data.Failed;
}

std::optional<uint64_t> AlignBytes(uint64_t value, uint64_t alignment) noexcept {
    alignment = std::max(uint64_t{1}, alignment);
    const auto padding = (alignment - value % alignment) % alignment;
    if (padding > std::numeric_limits<uint64_t>::max() - value) return std::nullopt;
    return value + padding;
}

std::optional<uint64_t> MergeAlignment(uint64_t a, uint64_t b) noexcept {
    a = std::max(uint64_t{1}, a);
    b = std::max(uint64_t{1}, b);
    const auto factor = a / std::gcd(a, b);
    if (factor > std::numeric_limits<uint64_t>::max() / b) return std::nullopt;
    return factor * b;
}

bool IsStagingOnly(gpu::BufferUses usage) noexcept {
    return (usage & ~gpu::BufferUses{gpu::BufferUse::MapWrite}) == gpu::BufferUse::CopySource;
}

gpu::BufferStates BufferReads(gpu::BufferUses usage) noexcept {
    gpu::BufferStates result{};
    if (usage.HasFlag(gpu::BufferUse::CopySource)) result |= gpu::BufferState::CopySource;
    if (usage.HasFlag(gpu::BufferUse::Vertex)) result |= gpu::BufferState::Vertex;
    if (usage.HasFlag(gpu::BufferUse::Index)) result |= gpu::BufferState::Index;
    if (usage.HasFlag(gpu::BufferUse::CBuffer)) result |= gpu::BufferState::CBuffer;
    if (usage.HasFlag(gpu::BufferUse::Resource)) result |= gpu::BufferState::ShaderRead;
    if (usage.HasFlag(gpu::BufferUse::Indirect)) result |= gpu::BufferState::Indirect;
    return result;
}

bool ApplyDeviceConstraints(RDGDeviceConstraints& graph, const RDGDeviceConstraints& device) noexcept {
    for (const auto field : {&RDGDeviceConstraints::BufferCopyAlignment, &RDGDeviceConstraints::TexturePlacementAlignment,
                             &RDGDeviceConstraints::TexturePitchAlignment, &RDGDeviceConstraints::CBufferSizeAlignment,
                             &RDGDeviceConstraints::CBufferOffsetAlignment, &RDGDeviceConstraints::StorageOffsetAlignment,
                             &RDGDeviceConstraints::TexelOffsetAlignment}) {
        if (graph.*field == device.*field) continue;
        const auto alignment = MergeAlignment(graph.*field, device.*field);
        if (!alignment) return false;
        graph.*field = *alignment;
    }
    for (const auto field : {&RDGDeviceConstraints::MaxBufferSize, &RDGDeviceConstraints::MaxCBufferRange, &RDGDeviceConstraints::MaxStorageRange}) {
        const auto maximum = device.*field;
        if (maximum && (!(graph.*field) || maximum < graph.*field)) graph.*field = maximum;
    }
    return true;
}

std::optional<UploadAllocation> AllocateStagingBuffer(StagingBufferPool& arena, const RDGDeviceConstraints& c, uint64_t size, uint64_t alignment) {
    const auto merged = MergeAlignment(alignment, c.BufferCopyAlignment);
    if (!merged || (c.MaxBufferSize && size > c.MaxBufferSize)) return std::nullopt;
    return arena.Allocate(size, *merged);
}

std::optional<UploadAllocation> AllocateBuffer(DynamicBufferArena& arena, const RDGDeviceConstraints& c, uint64_t size,
                                               gpu::BufferUses usage, uint64_t alignment, gpu::BufferStates reads, DynamicBufferResidency residency) {
    const auto merge = [&](uint64_t value) {
        const auto result = MergeAlignment(alignment, value);
        if (!result) return false;
        alignment = *result;
        return true;
    };
    if (!merge(c.BufferCopyAlignment)) return std::nullopt;
    if (usage.HasFlag(gpu::BufferUse::Index) && !merge(4)) return std::nullopt;
    if (usage.HasFlag(gpu::BufferUse::Indirect) && !merge(4)) return std::nullopt;
    if (usage.HasFlag(gpu::BufferUse::CBuffer) && !merge(c.CBufferOffsetAlignment)) return std::nullopt;
    if (usage.HasFlag(gpu::BufferUse::Resource) && (!merge(c.StorageOffsetAlignment) || !merge(c.TexelOffsetAlignment))) return std::nullopt;
    if ((c.MaxBufferSize && size > c.MaxBufferSize) ||
        (usage.HasFlag(gpu::BufferUse::CBuffer) && c.MaxCBufferRange && size > c.MaxCBufferRange) ||
        (usage.HasFlag(gpu::BufferUse::Resource) && c.MaxStorageRange && size > c.MaxStorageRange)) return std::nullopt;
    const auto reserved = AlignBytes(size, usage.HasFlag(gpu::BufferUse::CBuffer) ? c.CBufferSizeAlignment : 1);
    if (!reserved) return std::nullopt;
    return arena.Allocate(size, alignment, *reserved, reads, residency);
}

}  // namespace

namespace detail {

namespace {

uint32_t HashRDGAccessKey(bool texture, uint32_t index, uint32_t cell) noexcept {
    uint64_t key = (uint64_t{index} << 1) | uint64_t{texture ? 1u : 0u};
    key ^= uint64_t{cell} * 0x9e3779b97f4a7c15ULL;
    key ^= key >> 30;
    key *= 0xbf58476d1ce4e5b9ULL;
    key ^= key >> 27;
    key *= 0x94d049bb133111ebULL;
    key ^= key >> 31;
    return static_cast<uint32_t>(key);
}

}  // namespace

RDGAccessTable::RDGAccessTable(std::pmr::memory_resource* memory) noexcept
    : Accesses(memory), AccessBuckets(memory) {}

Nullable<RDGAccess*> RDGAccessTable::Find(bool texture, uint32_t index, uint32_t cell) noexcept {
    if (AccessBuckets.empty()) {
        for (auto& entry : Accesses) {
            if (entry.Texture == texture && entry.Index == index && entry.Cell == cell) return &entry;
        }
        return nullptr;
    }
    const size_t mask = AccessBuckets.size() - 1;
    size_t bucket = HashRDGAccessKey(texture, index, cell) & mask;
    while (true) {
        const uint32_t slot = AccessBuckets[bucket];
        if (slot == kRDGInvalidAccessSlot) return nullptr;
        auto& entry = Accesses[slot];
        if (entry.Texture == texture && entry.Index == index && entry.Cell == cell) return &entry;
        bucket = (bucket + 1) & mask;
    }
}

Nullable<const RDGAccess*> RDGAccessTable::Find(bool texture, uint32_t index, uint32_t cell) const noexcept {
    if (AccessBuckets.empty()) {
        for (const auto& entry : Accesses) {
            if (entry.Texture == texture && entry.Index == index && entry.Cell == cell) return &entry;
        }
        return nullptr;
    }
    const size_t mask = AccessBuckets.size() - 1;
    size_t bucket = HashRDGAccessKey(texture, index, cell) & mask;
    while (true) {
        const uint32_t slot = AccessBuckets[bucket];
        if (slot == kRDGInvalidAccessSlot) return nullptr;
        const auto& entry = Accesses[slot];
        if (entry.Texture == texture && entry.Index == index && entry.Cell == cell) return &entry;
        bucket = (bucket + 1) & mask;
    }
}

std::pair<RDGAccess*, bool> RDGAccessTable::FindOrEmplace(const RDGAccess& access) {
    if (AccessBuckets.empty()) {
        for (auto& entry : Accesses) {
            if (entry.Texture == access.Texture && entry.Index == access.Index && entry.Cell == access.Cell) return {&entry, false};
        }
        Accesses.push_back(access);
        if (Accesses.size() > kRDGLinearAccessThreshold) Rehash(64);
        return {&Accesses.back(), true};
    }
    const size_t mask = AccessBuckets.size() - 1;
    size_t bucket = HashRDGAccessKey(access.Texture, access.Index, access.Cell) & mask;
    while (true) {
        const uint32_t slot = AccessBuckets[bucket];
        if (slot == kRDGInvalidAccessSlot) break;
        auto& entry = Accesses[slot];
        if (entry.Texture == access.Texture && entry.Index == access.Index && entry.Cell == access.Cell) return {&entry, false};
        bucket = (bucket + 1) & mask;
    }
    const uint32_t newSlot = static_cast<uint32_t>(Accesses.size());
    Accesses.push_back(access);
    if (Accesses.size() > AccessBuckets.size() / 2) {
        Rehash(AccessBuckets.size() * 2);
    } else {
        AccessBuckets[bucket] = newSlot;
    }
    return {&Accesses.back(), true};
}

void RDGAccessTable::Rehash(size_t bucketCount) {
    RADRAY_ASSERT(bucketCount >= 64 && (bucketCount & (bucketCount - 1)) == 0);
    AccessBuckets.assign(bucketCount, kRDGInvalidAccessSlot);
    const size_t mask = bucketCount - 1;
    for (uint32_t slot = 0; slot < static_cast<uint32_t>(Accesses.size()); ++slot) {
        const auto& entry = Accesses[slot];
        size_t bucket = HashRDGAccessKey(entry.Texture, entry.Index, entry.Cell) & mask;
        while (AccessBuckets[bucket] != kRDGInvalidAccessSlot) {
            bucket = (bucket + 1) & mask;
        }
        AccessBuckets[bucket] = slot;
    }
}

ErasedPassCallback::ErasedPassCallback(void* instance, void (*destroy)(void*) noexcept) noexcept
    : _instance(instance), _destroy(destroy) {}

ErasedPassCallback::ErasedPassCallback(ErasedPassCallback&& other) noexcept
    : _instance(std::exchange(other._instance, nullptr)), _destroy(std::exchange(other._destroy, nullptr)) {}

ErasedPassCallback& ErasedPassCallback::operator=(ErasedPassCallback&& other) noexcept {
    if (this != &other) {
        Reset();
        _instance = std::exchange(other._instance, nullptr);
        _destroy = std::exchange(other._destroy, nullptr);
    }
    return *this;
}

ErasedPassCallback::~ErasedPassCallback() noexcept { Reset(); }

void* ErasedPassCallback::Get() const noexcept { return _instance; }

void ErasedPassCallback::Reset() noexcept {
    if (_instance && _destroy) _destroy(_instance);
    _instance = nullptr;
    _destroy = nullptr;
}

RDGData::~RDGData() noexcept {
    for (auto& pass : UserPasses) pass.Callback.Reset();
}

RDGDeviceConstraints QueryRDGDeviceConstraints(const gpu::Device& device) noexcept {
    const auto& limits = device.GetCapabilities().Limits;
    return {limits.BufferCopyOffsetAlignment, limits.TextureDataPlacementAlignment, limits.TextureDataPitchAlignment,
            limits.CBufferOffsetAlignment, limits.CBufferOffsetAlignment, limits.StorageBufferOffsetAlignment,
            limits.TexelBufferOffsetAlignment, limits.MaxBufferSize, limits.MaxUniformBufferRange, limits.MaxStorageBufferRange};
}

void RDGStateTracker::Initialize() {
    _states.resize(_data.TextureCells);
    _flags.resize(_data.TextureCells);
    _textures.resize(_data.Textures.size());
    _buffers.resize(_data.Buffers.size());
}

std::span<const TextureSubresourceState> RDGStateTracker::TextureCells(uint32_t index) const noexcept {
    const auto& resource = _data.Textures[index];
    return std::span{_states}.subspan(resource.CellOffset, TextureSubresourceCount(resource.Desc));
}

void RDGStateTracker::BindTexture(uint32_t index, gpu::Texture* texture, gpu::TextureState initialState,
                                  std::span<const TextureSubresourceState> states) noexcept {
    auto& resource = _data.Textures[index];
#ifdef RADRAY_ENABLE_VULKAN
    if (resource.NativeBoundary) {
        std::pmr::polymorphic_allocator<RDGVulkanTextureState> alloc{&_data.MemoryResource};
        const auto count = TextureSubresourceCount(resource.Desc);
        auto* statesNative = alloc.allocate(count);
        std::uninitialized_value_construct_n(statesNative, count);
        resource.NativeCurrent = {statesNative, count};
    }
#endif
    auto& current = _textures[index];
    current = {texture, initialState, IsWriteState(initialState), resource.Ownership.Acquire, resource.Ownership.Release};
    if (resource.Sync) {
        const auto& sync = _data.ImportSync[*resource.Sync];
        current.PendingQueueWait = sync.Wait.has_value() || sync.Acquire;
    }
    const auto count = TextureSubresourceCount(resource.Desc);
    for (size_t cell = 0; cell < count; ++cell) {
        const auto i = resource.CellOffset + cell;
        _states[i] = states.empty() ? TextureSubresourceState{initialState, {}, initialState != gpu::TextureState::Undefined} : states[states.size() == 1 ? 0 : cell];
        if (_data.SeparatePlanes && gpu::IsDepthStencilFormat(resource.Desc.Format)) {
            const auto plane = TextureSubresourceAt(resource.Desc, cell).Aspects;
            _states[i].State = gpu::TextureStateForAspect(_states[i].State, static_cast<gpu::TextureAspect>(plane.value()));
        }
        if (!resource.Imported) _states[i].Defined = false;
        _flags[i] = {IsWriteState(_states[i].State), current.PendingExternalAcquire, current.PendingQueueWait};
#ifdef RADRAY_ENABLE_VULKAN
        if (!resource.NativeInitial.empty()) {
            auto& native = resource.NativeCurrent[cell];
            native = resource.NativeInitial[cell];
            _states[i].Defined = resource.Imported && native.Defined;
            _flags[i].Native = true;
        }
#endif
    }
}

void RDGStateTracker::BindBuffer(uint32_t index, gpu::Buffer* buffer, gpu::BufferStates initialState) noexcept {
    const auto& resource = _data.Buffers[index];
    auto& current = _buffers[index];
    current = {buffer, initialState, IsWriteState(initialState), resource.Ownership.Acquire, resource.Ownership.Release};
    current.PendingQueueWait = resource.Sync && _data.ImportSync[*resource.Sync].Wait;
}

namespace {

bool MergeTextureBarrier(gpu::ResourceBarrierDescriptor& barrier, const gpu::BarrierTextureDescriptor& next) noexcept {
    auto* previous = std::get_if<gpu::BarrierTextureDescriptor>(&barrier);
    if (!previous || previous->Target != next.Target || previous->Before != next.Before || previous->After != next.After ||
        previous->BeforeStages != next.BeforeStages || previous->AfterStages != next.AfterStages ||
        previous->ExternalTransfer != next.ExternalTransfer || previous->AfterQueueWait != next.AfterQueueWait ||
        previous->Range.Aspects != next.Range.Aspects) return false;

    auto& a = previous->Range;
    const auto& b = next.Range;
    if (a.BaseArrayLayer == b.BaseArrayLayer && a.ArrayLayerCount == b.ArrayLayerCount && a.BaseMipLevel + a.MipLevelCount == b.BaseMipLevel) {
        a.MipLevelCount += b.MipLevelCount;
        return true;
    }
    if (a.BaseMipLevel == b.BaseMipLevel && a.MipLevelCount == b.MipLevelCount && a.BaseArrayLayer + a.ArrayLayerCount == b.BaseArrayLayer) {
        a.ArrayLayerCount += b.ArrayLayerCount;
        return true;
    }
    return false;
}

void AppendTextureBarrier(std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers, const gpu::BarrierTextureDescriptor& next) {
    if (barriers.empty() || !MergeTextureBarrier(barriers.back(), next)) {
        barriers.emplace_back(next);
        return;
    }
    // Completing a mip run can make its entire layer range adjacent to the preceding rectangle.
    while (barriers.size() >= 2 && MergeTextureBarrier(barriers[barriers.size() - 2], std::get<gpu::BarrierTextureDescriptor>(barriers.back()))) {
        barriers.pop_back();
    }
}

}  // namespace

#ifdef RADRAY_ENABLE_VULKAN
namespace {
RDGVulkanTextureState VulkanState(const RDGData& data, const gpu::TextureDescriptor& desc, gpu::TextureAspect aspect,
                                  const TextureSubresourceState& state, bool source) noexcept {
    using namespace gpu::vulkan;
    const auto stages = ResolveShaderPipelineStagesVulkan(TextureStateToPipelineStageFlags(state.State, source), state.Stages, data.QueueFlags);
    return {TextureStateToLayout(state.State, desc.Format, aspect, data.SeparatePlanes),
            stages ? stages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, TextureStateToAccessFlags(state.State), state.Defined};
}

gpu::TextureState SharedLayout(const RDGData& data, const gpu::TextureDescriptor& desc, gpu::TextureAspect aspect, VkImageLayout layout) noexcept {
    using enum gpu::TextureState;
    for (auto state : {RenderTarget, DepthRead, DepthWrite, ShaderRead, CopySource, CopyDestination, DepthReadStencilWrite,
                       DepthWriteStencilRead, Present, Common}) {
        if (ValidTextureState(desc, state) && gpu::vulkan::TextureStateToLayout(state, desc.Format, aspect, data.SeparatePlanes) == layout)
            return state;
    }
    return UNKNOWN;
}

const RDGVulkanBoundary& BoundaryFor(const RDGData& data, const RDGPass& pass, const RDGAccess& access) noexcept {
    const auto& user = User(data, pass);
    return user.Vulkan.Get()->Boundaries[&access - user.AccessTable.Accesses.data()];
}

bool IsDefinedAfter(const RDGData& data, const RDGPass& pass, const RDGAccess& access, bool before) noexcept {
    if (!access.RenderAttachment) return !access.Discard;
    const auto effect = BoundaryFor(data, pass, access).Effect;
    return effect == ContentEffect::Preserve ? before : effect == ContentEffect::Define;
}
}  // namespace

std::span<const gpu::vulkan::TextureBarrierVulkan> RDGStateTracker::GetNativeFinalBarriers() const noexcept {
    return std::span{_nativeBarriers}.subspan(_firstFinal);
}

std::span<const gpu::vulkan::TextureBarrierVulkan> RDGStateTracker::NativeGroupBarriers(const RDGExecutionGroup& group) const noexcept {
    return std::span{_nativeBarriers}.subspan(group.NativeBegin, group.NativeCount);
}

RDGVulkanTextureState RDGStateTracker::NativeState(uint32_t index, uint32_t cell) const noexcept {
    const auto& r = _data.Textures[index];
    const auto& state = _states[r.CellOffset + cell];
    if (_flags[r.CellOffset + cell].Native) {
        auto value = r.NativeCurrent[cell];
        value.Defined = state.Defined;
        return value;
    }
    const auto aspect = static_cast<gpu::TextureAspect>(TextureSubresourceAt(r.Desc, cell).Aspects.value());
    return VulkanState(_data, r.Desc, aspect, state, true);
}

void RDGStateTracker::NativeTransition(uint32_t index, uint32_t cell, RDGVulkanTextureState next, gpu::ExternalOwnershipTransfer ownership) {
    const auto& r = _data.Textures[index];
    const auto before = NativeState(index, cell);
    auto range = TextureSubresourceAt(r.Desc, cell);
    if (UsesCoupledDepthStencilLayouts(_data, r.Desc)) range.Aspects = gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil;
    auto& flags = _flags[r.CellOffset + cell];
    auto* texture = _textures[index].Resource.Get();
    if (flags.Acquire) {
        _nativeBarriers.push_back({texture, range, before.Layout, before.Layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, gpu::ExternalOwnershipTransfer::Acquire});
    }
    // UNDEFINED is an instruction to the render pass, never the destination of an image barrier.
    if (next.Layout == VK_IMAGE_LAYOUT_UNDEFINED) next.Layout = before.Layout;
    if (next.Layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        const VkPipelineStageFlags src = before.Stages ? before.Stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        _nativeBarriers.push_back({texture, range, before.Layout, next.Layout, flags.Wait ? src | next.Stages : src,
                                   next.Stages, before.Access, next.Access, ownership});
    }
    flags.Acquire = flags.Wait = false;
}
#else
namespace {
bool IsDefinedAfter(const RDGData&, const RDGPass&, const RDGAccess& access, bool) noexcept { return !access.Discard; }
}  // namespace
#endif

void RDGStateTracker::TransitionTexture(uint32_t index, uint32_t cell, gpu::TextureStates next, gpu::ShaderStages stages, bool write,
                                        std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers) noexcept {
    const auto& logical = _data.Textures[index];
    auto range = TextureSubresourceAt(logical.Desc, cell);
    const bool coupled = UsesCoupledDepthStencilLayouts(_data, logical.Desc);
    if (coupled) {
        range.Aspects = gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil;
        cell = static_cast<uint32_t>(TextureSubresourceIndex(logical.Desc, range.BaseMipLevel, range.BaseArrayLayer, gpu::TextureAspect::Depth));
    }
    const auto offset = logical.CellOffset + cell;
    auto& current = _states[offset];
    auto& flags = _flags[offset];
    auto* texture = _textures[index].Resource.Get();
#ifdef RADRAY_ENABLE_VULKAN
    if (flags.Native) {
        NativeTransition(index, cell, VulkanState(_data, logical.Desc, static_cast<gpu::TextureAspect>(range.Aspects.value()), {next, stages}, false));
    } else
#endif
        if (!flags.Acquire && current.State == gpu::TextureState::UnorderedAccess && next == current.State && (flags.Write || write)) {
        barriers.emplace_back(gpu::BarrierUavDescriptor{texture});
    } else if (current.State != next || current.Stages != stages || flags.Write || flags.Acquire || (flags.Wait && next.HasFlag(gpu::TextureState::ShaderRead))) {
        AppendTextureBarrier(barriers, {.Target = texture, .Before = current.State, .After = next, .Range = range,
                                        .BeforeStages = current.Stages, .AfterStages = stages,
                                        .ExternalTransfer = flags.Acquire ? gpu::ExternalOwnershipTransfer::Acquire : gpu::ExternalOwnershipTransfer::None,
                                        .AfterQueueWait = flags.Wait});
    }
    current.State = next;
    current.Stages = stages;
    flags = {write, false, false};
    if (coupled) {
        const auto stencil = logical.CellOffset + TextureSubresourceIndex(logical.Desc, range.BaseMipLevel, range.BaseArrayLayer, gpu::TextureAspect::Stencil);
        _states[stencil].State = next;
        _states[stencil].Stages = stages;
        _flags[stencil] = flags;
    }
}

void RDGStateTracker::TransitionBuffer(uint32_t index, gpu::BufferStates next, bool write, std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers) noexcept {
    auto& current = _buffers[index];
    if (!current.Resource) return;
    const auto& logical = _data.Buffers[index];
    if (logical.Dynamic) return;
    const auto before = current.CurrentState;
    const bool afterWait = next != gpu::BufferState::HostWrite && std::exchange(current.PendingQueueWait, false);
    if (current.PendingExternalAcquire) {
        barriers.emplace_back(gpu::BarrierBufferDescriptor{.Target = current.Resource.Get(), .Before = before, .After = next, .ExternalTransfer = gpu::ExternalOwnershipTransfer::Acquire});
        current.PendingExternalAcquire = false;
    } else if (before == gpu::BufferState::UnorderedAccess && next == before && (current.PendingWrite || write)) {
        barriers.emplace_back(gpu::BarrierUavDescriptor{current.Resource.Get()});
    } else if (before != next || current.PendingWrite || (afterWait && (next & (gpu::BufferState::ShaderRead | gpu::BufferState::CBuffer)))) {
        barriers.emplace_back(gpu::BarrierBufferDescriptor{.Target = current.Resource.Get(), .Before = before, .After = next, .AfterQueueWait = afterWait});
    }
    current.CurrentState = next;
    current.PendingWrite = write;
}

void RDGStateTracker::PrepareHostWrite(uint32_t index) noexcept {
    TransitionBuffer(index, gpu::BufferState::HostWrite, false, _beginBarriers);
}

namespace {

gpu::PipelineStages FirstAccessStages(const RDGAccess& access, RDGPassKind kind) noexcept {
    using enum gpu::PipelineStage;
    if (access.RenderAttachment) return AllCommands;
    const auto shaders = kind == RDGPassKind::Compute ? gpu::PipelineStages{ComputeShader} : VertexShader | PixelShader;
    if (access.Texture) {
        const gpu::TextureStates state{access.State};
        if (state.HasFlag(gpu::TextureState::ShaderRead)) {
            auto stages = access.Stages == gpu::ShaderStage::Pixel ? gpu::PipelineStages{PixelShader} : shaders;
            if (state.HasFlag(gpu::TextureState::DepthRead)) stages |= DepthStencil;
            return stages;
        }
        switch (static_cast<gpu::TextureState>(access.State)) {
            case gpu::TextureState::RenderTarget: return ColorAttachment;
            case gpu::TextureState::DepthRead:
            case gpu::TextureState::DepthWrite:
            case gpu::TextureState::DepthReadStencilWrite:
            case gpu::TextureState::DepthWriteStencilRead: return DepthStencil;
            case gpu::TextureState::CopySource:
            case gpu::TextureState::CopyDestination:
            case gpu::TextureState::ResolveSource:
            case gpu::TextureState::ResolveDestination: return Copy;
            case gpu::TextureState::AttachmentResolveDestination: return ColorAttachment | DepthStencil;
            case gpu::TextureState::UnorderedAccess: return shaders;
            default: return AllCommands;
        }
    }
    using B = gpu::BufferState;
    const gpu::BufferStates state{access.State};
    gpu::PipelineStages stages{};
    if (state & (B::CopySource | B::CopyDestination)) stages |= Copy;
    if (state & (B::Vertex | B::Index)) stages |= VertexInput;
    if (state.HasFlag(B::Indirect)) stages |= DrawIndirect;
    if (state & (B::CBuffer | B::ShaderRead | B::UnorderedAccess)) stages |= shaders;
    return stages ? stages : gpu::PipelineStages{AllCommands};
}

}  // namespace

void RDGStateTracker::PrepareBarriers(StagingBufferPool& staging, DynamicBufferArena& dynamic, std::span<RDGPreparedUpload> preparedUploads, std::span<const uint32_t> uploadCounts) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.PlanBarriers");
    staging.AppendReadBarriers(_beginBarriers);
    dynamic.AppendReadBarriers(_beginBarriers);
    std::pmr::vector<size_t> seen(_data.TextureCells + _data.Buffers.size(), std::numeric_limits<size_t>::max(), &_data.ScratchResource);
    for (size_t groupIndex = 0; groupIndex < _data.Groups.size(); ++groupIndex) {
        auto& group = _data.Groups[groupIndex];
#ifdef RADRAY_ENABLE_VULKAN
        const auto nativeBegin = _nativeBarriers.size();
#endif
        // 上传区间只在当前批次内优化；区间覆盖保守地包含纹理行间空隙。
        using RangeMap = std::pmr::map<uint64_t, uint64_t>;
        std::pmr::map<std::pair<uint32_t, uint64_t>, RangeMap> writtenRanges{&_data.ScratchResource};
        for (const auto passIndex : group.Passes) {
            auto& pass = _data.Passes[passIndex];
            for (const auto& access : Accesses(_data, pass)) {
                group.Uav |= access.Write && access.State == (access.Texture ? static_cast<uint32_t>(gpu::TextureState::UnorderedAccess) : static_cast<uint32_t>(gpu::BufferState::UnorderedAccess));
                auto& stamp = seen[AccessIndex(_data, access)];
                if (group.Kind == RDGPassKind::Upload && !preparedUploads[pass.PreparedUpload].ActualSize) continue;
                if (access.Texture && access.Write) {
                    auto& defined = _states[AccessIndex(_data, access)].Defined;
                    defined = IsDefinedAfter(_data, pass, access, defined);
                }
                if (stamp == std::numeric_limits<size_t>::max()) {
                    const auto syncIndex = access.Texture ? _data.Textures[access.Index].Sync : _data.Buffers[access.Index].Sync;
                    if (syncIndex) {
                        auto& sync = _data.ImportSync[*syncIndex];
                        sync.FirstStages |= FirstAccessStages(access, pass.Kind);
                    }
                }
                if (group.Kind == RDGPassKind::Upload) {
                    // 仅有一个生产者的资源不需要区间索引。
                    if (uploadCounts[AccessIndex(_data, access)] == 1) {
                        if (access.Texture)
                            TransitionTexture(access.Index, access.Cell, gpu::TextureStates{access.State}, access.Stages, true, group.Barriers);
                        else
                            TransitionBuffer(access.Index, gpu::BufferStates{access.State}, true, group.Barriers);
                        stamp = groupIndex;
                        continue;
                    }
                    const auto& upload = Upload(_data, pass);
                    auto& barriers = stamp == groupIndex ? preparedUploads[pass.PreparedUpload].Barriers : group.Barriers;
                    if (!upload.ScatterRanges.empty()) {
                        auto& ranges = writtenRanges[{static_cast<uint32_t>(AccessIndex(_data, access)), 0}];
                        bool overlap = false;
                        for (const auto& item : upload.ScatterRanges) {
                            if (item.BufferIndex != access.Index) continue;
                            const uint64_t begin = item.Range.Offset;
                            const uint64_t end = begin + item.Range.Size;
                            auto next = ranges.lower_bound(begin);
                            if (next != ranges.end() && next->first < end) overlap = true;
                            if (next != ranges.begin() && std::prev(next)->second > begin) overlap = true;
                            if (overlap) break;
                        }
                        if (stamp != groupIndex || overlap) {
                            TransitionBuffer(access.Index, gpu::BufferStates{access.State}, true, barriers);
                        }
                        if (overlap) ranges.clear();
                        for (const auto& item : upload.ScatterRanges) {
                            if (item.BufferIndex != access.Index) continue;
                            uint64_t begin = item.Range.Offset;
                            uint64_t end = begin + item.Range.Size;
                            auto it = ranges.lower_bound(begin);
                            if (it != ranges.begin() && std::prev(it)->second >= begin) --it;
                            while (it != ranges.end() && it->first <= end) {
                                begin = std::min(begin, it->first);
                                end = std::max(end, it->second);
                                it = ranges.erase(it);
                            }
                            ranges.emplace(begin, end);
                        }
                        stamp = groupIndex;
                        continue;
                    }
                    uint64_t begin = upload.UploadOffset, end = begin + preparedUploads[pass.PreparedUpload].ActualSize, subresource = 0;
                    if (access.Texture) {
                        const auto width = std::max(1u, _data.Textures[access.Index].Desc.Width >> upload.Region.MipLevel);
                        begin = uint64_t{upload.Region.Y} * width + upload.Region.X;
                        end = begin + uint64_t{upload.Region.Height - 1} * width + upload.Region.Width;
                        subresource = (uint64_t{upload.Region.ArrayLayer} << 32) | upload.Region.MipLevel;
                    }
                    auto& ranges = writtenRanges[{static_cast<uint32_t>(AccessIndex(_data, access)), subresource}];
                    auto next = ranges.lower_bound(begin);
                    bool overlap = next != ranges.end() && next->first < end;
                    if (next != ranges.begin()) overlap |= std::prev(next)->second > begin;
                    if (stamp != groupIndex || overlap) {
                        if (access.Texture)
                            TransitionTexture(access.Index, access.Cell, gpu::TextureStates{access.State}, access.Stages, true, barriers);
                        else
                            TransitionBuffer(access.Index, gpu::BufferStates{access.State}, true, barriers);
                    }
                    if (overlap) ranges.clear();
                    ranges.emplace(begin, end);
                    stamp = groupIndex;
                } else if (stamp != groupIndex) {
                    stamp = groupIndex;
                    if (access.Texture) {
                        gpu::TextureStates next{access.State};
                        auto stages = access.Stages;
                        bool write = access.Write;
                        const auto& desc = _data.Textures[access.Index].Desc;
                        const bool coupled = UsesCoupledDepthStencilLayouts(_data, desc);
                        if (coupled && access.RenderAttachment && TextureSubresourceAt(desc, access.Cell).Aspects == gpu::TextureAspect::Stencil) continue;
#ifdef RADRAY_ENABLE_VULKAN
                        if (access.RenderAttachment) {
                            const auto& boundary = BoundaryFor(_data, pass, access);
                            NativeTransition(access.Index, access.Cell, boundary.TransitionOnly ? boundary.Exit : boundary.Entry);
                            const auto& texture = _data.Textures[access.Index];
                            const auto finish = [&](uint32_t cell) {
                                const auto offset = texture.CellOffset + cell;
                                const auto aspect = static_cast<gpu::TextureAspect>(TextureSubresourceAt(desc, cell).Aspects.value());
                                texture.NativeCurrent[cell] = boundary.Exit;
                                _states[offset].State = SharedLayout(_data, desc, aspect, boundary.Exit.Layout);
                                _states[offset].Stages = {};
                                _flags[offset] = {true, false, false, true};
                            };
                            finish(access.Cell);
                            if (coupled) finish(access.Cell + static_cast<uint32_t>(TextureSubresourceCount(desc) / 2));
                            continue;
                        }
#endif
                        if (coupled && pass.Kind == RDGPassKind::Raster) {
                            const auto& raster = User(_data, pass);
                            const auto range = TextureSubresourceAt(desc, access.Cell);
                            if (raster.Depth && raster.Depth->Texture.Index == access.Index &&
                                range.BaseMipLevel == raster.Depth->Range.BaseMipLevel && range.BaseArrayLayer >= raster.Depth->Range.BaseArrayLayer &&
                                range.BaseArrayLayer - raster.Depth->Range.BaseArrayLayer < raster.Depth->Range.ArrayLayerCount) {
                                const auto depthCell = static_cast<uint32_t>(TextureSubresourceIndex(desc, range.BaseMipLevel, range.BaseArrayLayer, gpu::TextureAspect::Depth));
                                const auto depth = raster.AccessTable.Find(true, access.Index, depthCell);
                                next = raster.Depth->State;
                                if (depth && gpu::TextureStates{depth->State}.HasFlag(gpu::TextureState::ShaderRead)) next |= gpu::TextureState::ShaderRead;
                                stages = depth ? depth->Stages : gpu::ShaderStages{};
                                write = raster.Depth->State != gpu::TextureState::DepthRead;
                                if (access.Cell != depthCell) continue;
                            }
                        }
                        TransitionTexture(access.Index, access.Cell, next, stages, write, group.Barriers);
                    } else
                        TransitionBuffer(access.Index, gpu::BufferStates{access.State}, access.Write, group.Barriers);
                } else if (access.Texture) {
                    _flags[AccessIndex(_data, access)].Write |= access.Write;
                } else {
                    _buffers[access.Index].PendingWrite |= access.Write;
                }
            }
        }
#ifdef RADRAY_ENABLE_VULKAN
        group.NativeBegin = nativeBegin;
        group.NativeCount = _nativeBarriers.size() - nativeBegin;
#endif
    }
#ifdef RADRAY_ENABLE_VULKAN
    _firstFinal = _nativeBarriers.size();
#endif
    for (uint32_t i = 0; i < _data.Textures.size(); ++i) {
        const auto& resource = _data.Textures[i];
        if (!resource.Alive) continue;
        const auto count = TextureSubresourceCount(resource.Desc);
        const bool coupled = UsesCoupledDepthStencilLayouts(_data, resource.Desc);
        for (uint32_t cell = 0; cell < (coupled ? count / 2 : count); ++cell) {
            const auto& current = _states[resource.CellOffset + cell];
            auto range = TextureSubresourceAt(resource.Desc, cell);
#ifdef RADRAY_ENABLE_VULKAN
            if (resource.NativePublished) {
                const auto requested = range.Aspects == gpu::TextureAspect::Stencil && resource.StencilFinal ? resource.StencilFinal : resource.NativeFinal;
                const auto before = NativeState(i, cell);
                if (requested || _flags[resource.CellOffset + cell].Acquire) {
                    RDGVulkanTextureState next{requested.value_or(before.Layout), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                               VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, before.Defined};
                    NativeTransition(i, cell, next);
                    resource.NativeCurrent[cell] = next;
                    _flags[resource.CellOffset + cell].Native = true;
                    if (coupled) {
                        resource.NativeCurrent[cell + count / 2] = next;
                        _flags[resource.CellOffset + cell + count / 2].Native = true;
                    }
                }
                if (_textures[i].NeedsExternalRelease)
                    NativeTransition(i, cell, {NativeState(i, cell).Layout, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0}, gpu::ExternalOwnershipTransfer::Release);
                continue;
            }
#endif
            if (resource.FinalState || _flags[resource.CellOffset + cell].Acquire) {
                const auto requested = resource.FinalState ? gpu::TextureStates{*resource.FinalState} : current.State;
                const auto after = coupled ? gpu::TextureStates{requested} : gpu::TextureStateForAspect(requested, static_cast<gpu::TextureAspect>(range.Aspects.value()));
                TransitionTexture(i, cell, after, resource.FinalState ? gpu::ShaderStages{} : current.Stages, false, _finalBarriers);
            }
            if (_textures[i].NeedsExternalRelease) {
                if (coupled) range.Aspects = gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil;
                AppendTextureBarrier(_releaseBarriers, {.Target = _textures[i].Resource.Get(), .Before = current.State, .After = current.State, .Range = range,
                                                        .BeforeStages = current.Stages, .AfterStages = current.Stages, .ExternalTransfer = gpu::ExternalOwnershipTransfer::Release});
            }
        }
    }
    for (uint32_t i = 0; i < _data.Buffers.size(); ++i) {
        const auto& resource = _data.Buffers[i];
        if (!resource.Alive) continue;
        if (resource.FinalState || _buffers[i].PendingExternalAcquire)
            TransitionBuffer(i, resource.FinalState.value_or(_buffers[i].CurrentState), false, _finalBarriers);
    }
    for (const auto& resource : _buffers) {
        if (resource.NeedsExternalRelease) _releaseBarriers.emplace_back(gpu::BarrierBufferDescriptor{.Target = resource.Resource.Get(), .Before = resource.CurrentState, .After = resource.CurrentState, .ExternalTransfer = gpu::ExternalOwnershipTransfer::Release});
    }
}

}  // namespace detail

class RDGTransientResourcePool::Impl {
public:
    struct TextureEntry {
        gpu::TextureDescriptor Desc;
        unique_ptr<gpu::Texture> Resource;
        TextureStateTable States;
#ifdef RADRAY_ENABLE_VULKAN
        VkImageUsageFlags ExtraUsage{};
        vector<RDGVulkanTextureState> NativeStates{};
#endif
        bool Used{true};
        uint64_t UnusedFrames{}, LastSubmittedFrameId{};
    };
    struct BufferEntry {
        gpu::BufferDescriptor Desc;
        unique_ptr<gpu::Buffer> Resource;
        gpu::BufferStates State;
        bool Used{true};
        uint64_t UnusedFrames{}, LastSubmittedFrameId{};
    };
    RDGTransientTextureAllocation AcquireTexture(const gpu::TextureDescriptor& desc, Nullable<detail::RDGTexture*> logical);
    void CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states, Nullable<const detail::RDGTexture*> logical) noexcept;
    Nullable<gpu::TextureView*> AcquireTextureView(const detail::RDGViewKey& key);
    struct ViewEntry {
        detail::RDGViewKey Key;
        unique_ptr<gpu::TextureView> View;
    };
    explicit Impl(gpu::Device& device) noexcept : Device(device) {}
    gpu::Device& Device;
    uint64_t FrameId{};
    deque<TextureEntry> Textures;
    vector<BufferEntry> Buffers;
    vector<ViewEntry> Views;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t TextureHits{}, TextureMisses{}, TextureCreates{}, BufferHits{}, BufferMisses{}, BufferCreates{};
    uint64_t ViewHits{}, ViewMisses{}, ViewCreates{}, Evictions{};
#endif
};

RDGTransientResourcePool::RDGTransientResourcePool(gpu::Device& device) noexcept : _impl(make_unique<Impl>(device)) {}
RDGTransientResourcePool::~RDGTransientResourcePool() noexcept = default;

void RDGTransientResourcePool::BeginFrame(uint64_t frameId, uint64_t oldestInFlight) noexcept {
    _impl->FrameId = frameId;
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.BeginFrame");
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureHits", static_cast<int64_t>(_impl->TextureHits));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureMisses", static_cast<int64_t>(_impl->TextureMisses));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureCreates", static_cast<int64_t>(_impl->TextureCreates));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferHits", static_cast<int64_t>(_impl->BufferHits));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferMisses", static_cast<int64_t>(_impl->BufferMisses));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferCreates", static_cast<int64_t>(_impl->BufferCreates));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewHits", static_cast<int64_t>(_impl->ViewHits));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewMisses", static_cast<int64_t>(_impl->ViewMisses));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewCreates", static_cast<int64_t>(_impl->ViewCreates));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Evictions", static_cast<int64_t>(_impl->Evictions));
    for (size_t i = 0; i < _impl->Textures.size();) {
        auto& entry = _impl->Textures[i];
        if (entry.Used) {
            entry.Used = false;
            entry.UnusedFrames = 0;
            ++i;
        } else if (++entry.UnusedFrames >= 8 && entry.LastSubmittedFrameId < oldestInFlight) {
            gpu::Texture* target = entry.Resource.get();
#ifdef RADRAY_ENABLE_PROFILER
            const auto viewCount = _impl->Views.size();
#endif
            std::erase_if(_impl->Views, [target](const Impl::ViewEntry& view) {
                return view.Key.Desc.Target == target;
            });
            RADRAY_PROFILE_COUNTER_ADD(_impl->Evictions, viewCount - _impl->Views.size());
            _impl->Textures.erase(_impl->Textures.begin() + static_cast<ptrdiff_t>(i));
            RADRAY_PROFILE_COUNTER_INC(_impl->Evictions);
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < _impl->Buffers.size();) {
        auto& entry = _impl->Buffers[i];
        if (entry.Used) {
            entry.Used = false;
            entry.UnusedFrames = 0;
            ++i;
        } else if (++entry.UnusedFrames >= 8 && entry.LastSubmittedFrameId < oldestInFlight) {
            _impl->Buffers.erase(_impl->Buffers.begin() + static_cast<ptrdiff_t>(i));
            RADRAY_PROFILE_COUNTER_INC(_impl->Evictions);
        } else {
            ++i;
        }
    }
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Textures", static_cast<int64_t>(_impl->Textures.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Buffers", static_cast<int64_t>(_impl->Buffers.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Views", static_cast<int64_t>(_impl->Views.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Evictions", static_cast<int64_t>(_impl->Evictions));
}

void RDGTransientResourcePool::Clear() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.Clear");
    _impl->Views.clear();
    _impl->Textures.clear();
    _impl->Buffers.clear();
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Textures", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Buffers", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.Views", int64_t{0});
}

RDGTransientTextureAllocation RDGTransientResourcePool::AcquireTexture(const gpu::TextureDescriptor& desc) {
    return _impl->AcquireTexture(desc, nullptr);
}

RDGTransientTextureAllocation RDGTransientResourcePool::Impl::AcquireTexture(const gpu::TextureDescriptor& desc, [[maybe_unused]] Nullable<detail::RDGTexture*> logical) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.AcquireTexture");
    for (auto& entry : Textures) {
#ifdef RADRAY_ENABLE_VULKAN
        if (entry.ExtraUsage != (logical ? logical->ExtraUsage : 0u) || (!logical && !entry.NativeStates.empty())) continue;
#endif
        if (!entry.Used && SameDescriptor(entry.Desc, desc)) {
            RADRAY_PROFILE_COUNTER_INC(TextureHits);
            RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureHits", static_cast<int64_t>(TextureHits));
#ifdef RADRAY_ENABLE_VULKAN
            if (logical && logical->NativeBoundary) entry.NativeStates.reserve(TextureSubresourceCount(desc));
            if (logical && !entry.NativeStates.empty()) {
                logical->NativeInitial = entry.NativeStates;
                logical->NativeBoundary = true;
            }
#endif
            entry.Used = true;
            entry.UnusedFrames = 0;
            return {entry.Resource.get(), entry.States.UniformState(), entry.States.Entries()};
        }
    }
    RADRAY_PROFILE_COUNTER_INC(TextureMisses);
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureMisses", static_cast<int64_t>(TextureMisses));
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.CreateTexture");
#ifdef RADRAY_ENABLE_VULKAN
        auto resource = logical && logical->ExtraUsage ? gpu::vulkan::CreateTextureVulkan(Device, desc, logical->ExtraUsage) : Device.CreateTexture(desc);
#else
        auto resource = Device.CreateTexture(desc);
#endif
        if (!resource) return {};
        auto& entry = Textures.emplace_back(Impl::TextureEntry{desc, resource.Release(), TextureStateTable{desc}});
#ifdef RADRAY_ENABLE_VULKAN
        entry.ExtraUsage = logical ? logical->ExtraUsage : 0u;
        if (logical && logical->NativeBoundary) entry.NativeStates.reserve(TextureSubresourceCount(desc));
#endif
        RADRAY_PROFILE_COUNTER_INC(TextureCreates);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureCreates", static_cast<int64_t>(TextureCreates));
        return {entry.Resource.get(), entry.States.UniformState(), entry.States.Entries()};
    }
}

RDGTransientBufferAllocation RDGTransientResourcePool::AcquireBuffer(const gpu::BufferDescriptor& desc) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.AcquireBuffer");
    if (desc.Memory != gpu::MemoryType::DeviceLocal) return {};
    uint64_t bucketSize = desc.Size;
    if (desc.Size > 0) {
        if (desc.Size <= 4096) {
            bucketSize = ((desc.Size + 255) / 256) * 256;
        } else if (desc.Size <= (uint64_t{1} << 63)) {
            bucketSize = std::bit_ceil(desc.Size);
        } else {
            bucketSize = desc.Size;
        }
        const uint64_t maxBufferSize = _impl->Device.GetCapabilities().Limits.MaxBufferSize;
        if (maxBufferSize != 0 && bucketSize > maxBufferSize) bucketSize = desc.Size;
    }
    Nullable<Impl::BufferEntry*> best{nullptr};
    for (auto& entry : _impl->Buffers) {
        if (!entry.Used && entry.Desc.Memory == desc.Memory && entry.Desc.Usage == desc.Usage &&
            entry.Desc.Hints == desc.Hints && entry.Desc.Size >= desc.Size && entry.Desc.Size <= bucketSize) {
            if (!best || entry.Desc.Size < best->Desc.Size) best = &entry;
        }
    }
    if (best) {
        RADRAY_PROFILE_COUNTER_INC(_impl->BufferHits);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferHits", static_cast<int64_t>(_impl->BufferHits));
        best->Used = true;
        best->UnusedFrames = 0;
        return {best->Resource.get(), best->State};
    }
    RADRAY_PROFILE_COUNTER_INC(_impl->BufferMisses);
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferMisses", static_cast<int64_t>(_impl->BufferMisses));
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.CreateBuffer");
        auto actualDesc = desc;
        actualDesc.Size = bucketSize;
        auto resource = _impl->Device.CreateBuffer(actualDesc);
        if (!resource && bucketSize > desc.Size) {
            actualDesc.Size = desc.Size;
            resource = _impl->Device.CreateBuffer(actualDesc);
        }
        if (!resource) return {};
        const auto state = gpu::BufferState::Undefined;
        auto& entry = _impl->Buffers.emplace_back(Impl::BufferEntry{actualDesc, resource.Release(), state});
        RADRAY_PROFILE_COUNTER_INC(_impl->BufferCreates);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferCreates", static_cast<int64_t>(_impl->BufferCreates));
        return {entry.Resource.get(), entry.State};
    }
}

void RDGTransientResourcePool::CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states) noexcept {
    _impl->CommitTextureState(texture, states, nullptr);
}

void RDGTransientResourcePool::Impl::CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states,
                                                        [[maybe_unused]] Nullable<const detail::RDGTexture*> logical) noexcept {
    for (auto& entry : Textures) {
        if (entry.Resource.get() != texture || !entry.Used) continue;
        entry.LastSubmittedFrameId = FrameId;
        entry.States.Publish(states, false);
#ifdef RADRAY_ENABLE_VULKAN
        if (logical && logical->NativeBoundary) {
            entry.NativeStates.assign(logical->NativeCurrent.begin(), logical->NativeCurrent.end());
            for (auto& state : entry.NativeStates) state.Defined = false;
        } else {
            entry.NativeStates.clear();
        }
#endif
        return;
    }
    RADRAY_ABORT("RDG: committing texture not borrowed from this pool");
}

void RDGTransientResourcePool::CommitTextureState(gpu::Texture* texture, gpu::TextureState state) noexcept {
    for (auto& entry : _impl->Textures) {
        if (entry.Resource.get() == texture && entry.Used) {
            entry.LastSubmittedFrameId = _impl->FrameId;
            entry.States.SetAll({state});
#ifdef RADRAY_ENABLE_VULKAN
            entry.NativeStates.clear();
#endif
            return;
        }
    }
    RADRAY_ABORT("RDG: committing texture not borrowed from this pool");
}

void RDGTransientResourcePool::CommitBufferState(gpu::Buffer* buffer, gpu::BufferStates state) noexcept {
    for (auto& entry : _impl->Buffers) {
        if (entry.Resource.get() == buffer && entry.Used) {
            entry.LastSubmittedFrameId = _impl->FrameId;
            entry.State = state;
            return;
        }
    }
    RADRAY_ABORT("RDG: committing buffer not borrowed from this pool");
}

Nullable<gpu::TextureView*> RDGTransientResourcePool::AcquireTextureView(const gpu::TextureViewDescriptor& desc) {
    return _impl->AcquireTextureView({desc});
}

Nullable<gpu::TextureView*> RDGTransientResourcePool::Impl::AcquireTextureView(const detail::RDGViewKey& key) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.AcquireView");
    for (auto& entry : Views) {
        if (entry.Key == key) {
            RADRAY_PROFILE_COUNTER_INC(ViewHits);
            RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewHits", static_cast<int64_t>(ViewHits));
            return entry.View.get();
        }
    }
    RADRAY_PROFILE_COUNTER_INC(ViewMisses);
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewMisses", static_cast<int64_t>(ViewMisses));
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.CreateView");
        auto view = key.Create(Device);
        if (!view) return nullptr;
        RADRAY_PROFILE_COUNTER_INC(ViewCreates);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.ViewCreates", static_cast<int64_t>(ViewCreates));
        return Views.emplace_back(ViewEntry{key, view.Release()}).View.get();
    }
}

Nullable<gpu::TextureView*> detail::RDGExecution::ResolveView(RDGTextureHandle handle, const RDGViewKey& key, bool create) {
    for (const auto& entry : Views) {
        if (entry.Texture == handle && entry.Key == key) return entry.View;
    }
    const auto& descriptor = key.Desc;
    const auto& resource = Data.Textures[handle.Index];
    const auto imported = resource.Sync ? Data.ImportSync[*resource.Sync].BackBufferImport : std::nullopt;
    const auto* back = imported ? &Data.BackBufferImports[*imported] : nullptr;
    Nullable<gpu::TextureView*> view;
    if (back && back->ResolveCachedView && key.IsOrdinaryView()) {
        view = back->ResolveCachedView.Get()(back->ViewCacheContext, descriptor);
    } else if (!create) {
        return nullptr;
    } else if (resource.Persistent && key.IsOrdinaryView()) {
        view = resource.Persistent->GetOrCreateView(Slot.GetDevice(), {descriptor.Dim, descriptor.Format, descriptor.Range, descriptor.Usage});
    } else if (resource.Imported) {
        // External caches only key on the generic descriptor.
        auto owner = key.Create(Slot.GetDevice());
        if (!owner) return nullptr;
        view = owner.Get();
        ViewOwners.push_back(owner.Release());
    } else {
        view = Pool._impl->AcquireTextureView(key);
    }
    if (view) Views.push_back({handle, key, view.Get()});
    return view;
}

RDGBlackboard::RDGBlackboard(FrameSlot& slot) : _slot(slot), _entries(&slot.GetMemoryResource()) {}

RDGBuilder::RDGBuilder(FrameSlot& slot, RDGCompileOptions options) noexcept
    : _slot(slot), _data(*slot.Emplace<detail::RDGData>(slot.GetMemoryResource(), slot.GetScratchMemoryResource())), _blackboard(*slot.Emplace<RDGBlackboard>(slot)) {
    _data.Constraints = detail::QueryRDGDeviceConstraints(slot.GetDevice());
    _data.Generation = ++slot._rdgGeneration;
    _data.SeparatePlanes = slot.GetDevice().GetCapabilities().Features.IndependentDepthStencilTransitions;
#ifdef RADRAY_ENABLE_VULKAN
    if (slot.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan) {
        auto* queue = dynamic_cast<gpu::vulkan::QueueVulkan*>(gpu::detail::UnwrapValidationObject(&slot.GetQueue()).Get());
        if (queue) _data.QueueFlags = queue->QueueFlags;
    }
#endif
    _data.Options = options;
}

RDGBuilder::RDGBuilder(FrameSlot& slot, RDGDeviceConstraints constraints, RDGCompileOptions options) noexcept
    : RDGBuilder(slot, options) {
    if (!ApplyDeviceConstraints(constraints, _data.Constraints)) Fail(_data, "graph and device alignment requirements overflow");
    _data.Constraints = constraints;
}

RDGBlackboard& RDGBuilder::GetBlackboard() noexcept { return _blackboard; }
bool RDGBuilder::IsDynamicBuffer(RDGBufferHandle buffer) const noexcept {
    return buffer.Index < _data.Buffers.size() && _data.Buffers[buffer.Index].Dynamic;
}

std::optional<gpu::BufferDescriptor> RDGBuilder::GetBufferDescriptor(RDGBufferHandle buffer) const noexcept {
    if (buffer.Index >= _data.Buffers.size()) return std::nullopt;
    return _data.Buffers[buffer.Index].Desc;
}

std::optional<gpu::TextureDescriptor> RDGBuilder::GetTextureDescriptor(RDGTextureHandle texture) const noexcept {
    if (texture.Index >= _data.Textures.size()) return std::nullopt;
    return _data.Textures[texture.Index].Desc;
}

RDGPassHandle RDGBuilder::AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value) {
    RequireOpen(_data);
    const auto desc = GetTextureDescriptor(texture);
    if (!desc || desc->MipLevels != 1) {
        Fail(_data, "color clear requires a single-mip color attachment");
        return {};
    }
    return AddClearColor(texture, value, {0, gpu::SubresourceRange::All, 0, 1});
}

RDGPassHandle RDGBuilder::AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value, gpu::SubresourceRange range, std::optional<Rect> renderArea) {
    RequireOpen(_data);
    const auto desc = GetTextureDescriptor(texture);
    if (!desc || range.MipLevelCount != 1 || !desc->Usage.HasFlag(gpu::TextureUse::RenderTarget) || gpu::IsDepthStencilFormat(desc->Format)) {
        Fail(_data, "color clear requires one mip of a color attachment");
        return {};
    }
    struct Clear {};
    auto pass = AddRasterPass("ClearColor", Clear{}, +[](const Clear&, RDGRasterPassContext&) noexcept { return true; });
    pass.WriteColor(0, texture, gpu::LoadAction::Clear, gpu::StoreAction::Store, value, range);
    if (renderArea) pass.SetRenderArea(*renderArea);
    return pass.GetHandle();
}

RDGPassHandle RDGBuilder::AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value, RDGAttachmentSlice slice, std::optional<Rect> renderArea) {
    return AddClearColor(texture, value, slice.ToSubresourceRange(), renderArea);
}

RDGPassHandle RDGBuilder::AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, bool clearDepth, bool clearStencil) {
    RequireOpen(_data);
    const auto desc = GetTextureDescriptor(texture);
    if (!desc || desc->MipLevels != 1) {
        Fail(_data, "depth/stencil clear requires a single-mip depth/stencil attachment");
        return {};
    }
    return AddClearDepthStencil(texture, value, {0, gpu::SubresourceRange::All, 0, 1}, clearDepth, clearStencil);
}

RDGPassHandle RDGBuilder::AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, gpu::SubresourceRange range,
                                               bool clearDepth, bool clearStencil, std::optional<Rect> renderArea) {
    RequireOpen(_data);
    const auto desc = GetTextureDescriptor(texture);
    if (!desc || range.MipLevelCount != 1 || !desc->Usage.HasFlag(gpu::TextureUse::DepthStencilWrite) || !gpu::IsDepthStencilFormat(desc->Format)) {
        Fail(_data, "depth/stencil clear requires one mip of a depth/stencil attachment");
        return {};
    }
    const bool stencil = gpu::GetTextureFormatAspects(desc->Format).HasFlag(gpu::TextureAspect::Stencil);
    if (!clearDepth && !(clearStencil && stencil)) {
        Fail(_data, "no selected depth/stencil aspect exists on the attachment");
        return {};
    }
    struct Clear {};
    auto pass = AddRasterPass("ClearDepthStencil", Clear{}, +[](const Clear&, RDGRasterPassContext&) noexcept { return true; });
    pass.SetDepthStencil(texture, gpu::TextureState::DepthWrite, clearDepth ? gpu::LoadAction::Clear : gpu::LoadAction::Load, gpu::StoreAction::Store,
                         !stencil ? gpu::LoadAction::DontCare : clearStencil ? gpu::LoadAction::Clear : gpu::LoadAction::Load,
                         stencil ? gpu::StoreAction::Store : gpu::StoreAction::Discard, value, range);
    if (renderArea) pass.SetRenderArea(*renderArea);
    return pass.GetHandle();
}

RDGPassHandle RDGBuilder::AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, RDGAttachmentSlice slice,
                                               bool clearDepth, bool clearStencil, std::optional<Rect> renderArea) {
    return AddClearDepthStencil(texture, value, slice.ToSubresourceRange(), clearDepth, clearStencil, renderArea);
}

namespace {

void MergeWait(std::pmr::vector<gpu::FenceWaitDescriptor>& waits, gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages) {
    const auto it = std::ranges::find(waits, fence, &gpu::FenceWaitDescriptor::Target);
    if (it == waits.end()) {
        waits.push_back({fence, value, dstStages});
    } else {
        it->Value = std::max(it->Value, value);
        it->DstStages |= dstStages;
    }
}

bool MergeSignal(std::pmr::vector<gpu::FenceSignalDescriptor>& signals, gpu::Fence* fence, uint64_t value) {
    if (!fence || value == std::numeric_limits<uint64_t>::max()) return false;
    const auto it = std::ranges::find(signals, fence, &gpu::FenceSignalDescriptor::Target);
    if (it != signals.end()) return it->Value == value;
    signals.push_back({fence, value});
    return true;
}

void MergeImportSync(RDGData& data, std::optional<uint32_t>& index, bool texture, uint32_t resource,
                     std::optional<RDGFenceSync> wait, std::optional<RDGFenceSync> signal) {
    if (!wait && !signal) return;
    if (!index) {
        index = static_cast<uint32_t>(data.ImportSync.size());
        data.ImportSync.push_back({texture, resource});
    }
    auto& sync = data.ImportSync[*index];
    const auto merge = [&](auto& previous, const auto& next) {
        if (!next) return;
        if (previous && (previous->Target != next->Target || previous->Value != next->Value))
            Fail(data, "inconsistent fence on repeated resource import");
        previous = next;
    };
    merge(sync.Wait, wait);
    merge(sync.Signal, signal);
}

}  // namespace

RDGTextureHandle RDGBuilder::ImportTexture(gpu::Texture* texture, gpu::TextureState initialState, std::optional<gpu::TextureState> finalState) {
    return ImportTexture({.Target = texture, .InitialState = initialState, .FinalState = finalState});
}

RDGTextureHandle RDGBuilder::ImportTexture(const RDGTextureImportDescriptor& desc) {
    RequireOpen(_data);
    if (!desc.Target || (desc.Subresources && !desc.Subresources->Matches(desc.Target->GetDesc()))) {
        Fail(_data, "missing texture import target or incompatible state table");
        return {};
    }
    const auto [it, inserted] = _data.TextureImports.try_emplace(desc.Target, static_cast<uint32_t>(_data.Textures.size()));
    const auto index = it->second;
    if (inserted) {
        _data.Textures.push_back({.Desc = desc.Target->GetDesc(), .Imported = desc.Target, .InitialState = desc.InitialState, .FinalState = desc.FinalState, .Ownership = desc.Ownership});
    }
    auto& resource = _data.Textures[index];
#ifdef RADRAY_ENABLE_VULKAN
    if (resource.NativePublished) Fail(_data, "mixing generic and Vulkan texture handoff");
    if (inserted && _slot.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan) {
        resource.ExtraUsage = gpu::vulkan::GetTextureUsageVulkan(*desc.Target) &
                              (VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
    }
#endif
    if (inserted && desc.Subresources) {
        resource.Published = desc.Subresources;
        auto states = desc.Subresources->Entries();
        if (desc.Subresources->IsUniform() && !states.empty()) states = states.first(1);
        std::pmr::polymorphic_allocator<TextureSubresourceState> allocator{&_data.MemoryResource};
        auto* copy = allocator.allocate(states.size());
        std::uninitialized_copy(states.begin(), states.end(), copy);
        resource.InitialCells = {copy, states.size()};
    }
    if (!inserted && resource.Published != desc.Subresources) Fail(_data, "inconsistent texture state handoff");
    if (!inserted) {
        if (resource.Sync && _data.ImportSync[*resource.Sync].BackBufferImport) Fail(_data, "back buffer also imported as an ordinary texture");
        if (resource.InitialState != desc.InitialState || (resource.FinalState && desc.FinalState && resource.FinalState != desc.FinalState) || resource.Ownership != desc.Ownership)
            Fail(_data, "inconsistent duplicate texture import");
        if (desc.FinalState) resource.FinalState = desc.FinalState;
    }
    MergeImportSync(_data, resource.Sync, true, index, desc.WaitFence, desc.SignalFence);
    return {index};
}

RDGBufferHandle RDGBuilder::ImportBuffer(gpu::Buffer* buffer, gpu::BufferStates initialState, std::optional<gpu::BufferStates> finalState) {
    return ImportBuffer({.Target = buffer, .InitialState = initialState, .FinalState = finalState});
}

RDGBufferHandle RDGBuilder::ImportBuffer(const RDGBufferImportDescriptor& desc) {
    RequireOpen(_data);
    if (!desc.Target) {
        Fail(_data, "missing buffer import target");
        return {};
    }
    const auto [it, inserted] = _data.BufferImports.try_emplace(desc.Target, static_cast<uint32_t>(_data.Buffers.size()));
    const auto index = it->second;
    if (inserted) {
        _data.Buffers.push_back({.Desc = desc.Target->GetDesc(), .Imported = desc.Target, .InitialState = desc.InitialState, .FinalState = desc.FinalState,
                                .Readers = std::pmr::vector<uint32_t>{&_data.MemoryResource}, .Ownership = desc.Ownership});
    }
    auto& resource = _data.Buffers[index];
    if (!inserted) {
        if (resource.InitialState != desc.InitialState || (resource.FinalState && desc.FinalState && resource.FinalState != desc.FinalState) || resource.Ownership != desc.Ownership)
            Fail(_data, "inconsistent duplicate buffer import");
        if (desc.FinalState) resource.FinalState = desc.FinalState;
    }
    MergeImportSync(_data, resource.Sync, false, index, desc.WaitFence, desc.SignalFence);
    return {index};
}

const FrameSlot& RDGBuilder::GetFrameSlot() const noexcept { return _slot; }

RDGTextureHandle RDGBuilder::ImportBackBuffer(const RDGBackBufferImportDescriptor& desc) {
    RequireOpen(_data);
    if (!desc.Target || static_cast<bool>(desc.VulkanAcquireSemaphore) != static_cast<bool>(desc.VulkanReleaseSemaphore) ||
        (desc.AcquiredFrameId && *desc.AcquiredFrameId != _slot.GetFrameId())) {
        Fail(_data, "incomplete back buffer import");
        return {};
    }
    if (const auto found = _data.TextureImports.find(desc.Target); found != _data.TextureImports.end()) {
        const auto& resource = _data.Textures[found->second];
        if (!resource.Sync || !_data.ImportSync[*resource.Sync].BackBufferImport) {
            Fail(_data, "ordinary texture also imported as a back buffer");
        } else if (_data.BackBufferImports[*_data.ImportSync[*resource.Sync].BackBufferImport] != desc) {
            Fail(_data, "inconsistent duplicate back buffer import");
        }
        return {found->second};
    }
    const auto handle = ImportTexture(desc.Target, desc.InitialState, gpu::TextureState::Present);
    auto& resource = _data.Textures[handle.Index];
    resource.Sync = static_cast<uint32_t>(_data.ImportSync.size());
    _data.ImportSync.push_back({.Texture = true, .Index = handle.Index, .BackBufferImport = static_cast<uint32_t>(_data.BackBufferImports.size()), .Acquire = desc.VulkanAcquireSemaphore, .Present = desc.VulkanReleaseSemaphore});
    _data.BackBufferImports.push_back(desc);
    MarkOutput(handle);
    return handle;
}

void RDGBuilder::AddWaitFence(gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages) {
    RequireOpen(_data);
    if (!fence || !gpu::AreWaitStagesSupported(_slot.GetQueue().GetQueueType(), dstStages)) {
        Fail(_data, "invalid graph fence wait");
        return;
    }
    MergeWait(_data.Waits, fence, value, dstStages);
}

void RDGBuilder::AddSignalFence(gpu::Fence* fence, uint64_t value) {
    RequireOpen(_data);
    if (!MergeSignal(_data.Signals, fence, value)) Fail(_data, "invalid or conflicting graph fence signal");
}

RDGBufferHandle RDGBuilder::ImportPersistentBorrowed(GpuBuffer& buffer) {
    const auto finalState = buffer.IsHostVisible() ? gpu::BufferState::HostWrite : gpu::BufferState::Common;
    const auto handle = ImportBuffer(buffer.GetBuffer(), buffer.IsHostVisible() ? gpu::BufferStates{gpu::BufferState::HostWrite} : buffer.GetSubmittedState(), finalState);
    auto& resource = _data.Buffers[handle.Index];
    if (resource.Persistent && resource.Persistent.Get() != &buffer) Fail(_data, "duplicate buffer wrapper");
    resource.Persistent = &buffer;
    return handle;
}
RDGTextureHandle RDGBuilder::ImportPersistentBorrowed(GpuTexture& texture) {
    const auto finalState = texture.GetDesc().Usage.HasFlag(gpu::TextureUse::Resource) ? std::optional{gpu::TextureState::ShaderRead} : std::nullopt;
    return ImportPersistentBorrowed(texture, finalState);
}
RDGTextureHandle RDGBuilder::ImportPersistentBorrowed(GpuTexture& texture, std::optional<gpu::TextureState> finalState) {
    const auto handle = ImportTexture({.Target = texture.GetTexture(), .FinalState = finalState, .Subresources = &texture.GetSubmittedStates()});
    auto& resource = _data.Textures[handle.Index];
    if (resource.Persistent && resource.Persistent.Get() != &texture) Fail(_data, "duplicate texture wrapper");
    resource.Persistent = &texture;
    return handle;
}
RDGBufferHandle RDGBuilder::ImportPersistentOwned(const IntrusivePtr<GpuBuffer>& buffer) {
    const auto handle = ImportPersistentBorrowed(*buffer);
    auto& resource = _data.Buffers[handle.Index];
    if (!resource.Owner) resource.Owner = buffer;
    return handle;
}
RDGTextureHandle RDGBuilder::ImportPersistentOwned(const IntrusivePtr<GpuTexture>& texture) {
    const auto finalState = texture->GetDesc().Usage.HasFlag(gpu::TextureUse::Resource) ? std::optional{gpu::TextureState::ShaderRead} : std::nullopt;
    return ImportPersistentOwned(texture, finalState);
}
RDGTextureHandle RDGBuilder::ImportPersistentOwned(const IntrusivePtr<GpuTexture>& texture, std::optional<gpu::TextureState> finalState) {
    const auto handle = ImportPersistentBorrowed(*texture, finalState);
    auto& resource = _data.Textures[handle.Index];
    if (!resource.Owner) resource.Owner = texture;
    return handle;
}

RDGUploadPrepareContext::RDGUploadPrepareContext(FrameSlot& slot, std::span<const MeshPassId> passes) noexcept : _slot(slot), _passes(passes) {}
std::span<const MeshPassId> RDGUploadPrepareContext::GetAliveMeshPasses() const noexcept { return _passes; }
MeshPassFrameDrawList& RDGUploadPrepareContext::GetPassDrawList(MeshPassId pass) noexcept { return _slot.GetPassDrawList(pass); }
uint64_t RDGUploadPrepareContext::GetFrameId() const noexcept { return _slot.GetFrameId(); }
uint32_t RDGUploadPrepareContext::GetSlotIndex() const noexcept { return _slot.GetIndex(); }

RDGUploadSource::GeneratedSource::GeneratedSource(GeneratedSource&& other) noexcept {
    if (other.Move) {
        other.Move(Storage, other.Storage);
        Layout = std::exchange(other.Layout, nullptr);
        Write = std::exchange(other.Write, nullptr);
        Move = std::exchange(other.Move, nullptr);
        Destroy = std::exchange(other.Destroy, nullptr);
    }
}

RDGUploadSource::GeneratedSource& RDGUploadSource::GeneratedSource::operator=(GeneratedSource&& other) noexcept {
    if (this != &other) {
        Reset();
        if (other.Move) {
            other.Move(Storage, other.Storage);
            Layout = std::exchange(other.Layout, nullptr);
            Write = std::exchange(other.Write, nullptr);
            Move = std::exchange(other.Move, nullptr);
            Destroy = std::exchange(other.Destroy, nullptr);
        }
    }
    return *this;
}

RDGUploadSource::GeneratedSource::~GeneratedSource() noexcept { Reset(); }

void RDGUploadSource::GeneratedSource::Reset() noexcept {
    if (Destroy) Destroy(Storage);
    Layout = nullptr;
    Write = nullptr;
    Move = nullptr;
    Destroy = nullptr;
}

RDGUploadSource RDGUploadSource::BorrowedBytes(std::span<const byte> bytes) noexcept {
    RDGUploadSource result;
    result._storage = bytes;
    result._maxSize = bytes.size();
    return result;
}
RDGUploadSource RDGUploadSource::OwnedBytes(vector<byte>&& bytes) noexcept {
    RDGUploadSource result;
    result._maxSize = bytes.size();
    result._storage = std::move(bytes);
    return result;
}
RDGUploadSource RDGUploadSource::SnapshotBytes(std::span<const byte> bytes) { return OwnedBytes(vector<byte>{bytes.begin(), bytes.end()}); }
uint64_t RDGUploadSource::GetMaxSize() const noexcept { return _maxSize; }
uint64_t RDGUploadSource::PrepareLayout(RDGUploadPrepareContext& context) noexcept {
    auto* generated = std::get_if<GeneratedSource>(&_storage);
    return generated && generated->Layout ? generated->Layout.Get()(generated->Storage, context, _maxSize) : _maxSize;
}
bool RDGUploadSource::Write(RDGUploadWriteContext& context, uint64_t sourceRowPitch, uint32_t sourceRowsPerImage) const noexcept {
    if (const auto* generated = std::get_if<GeneratedSource>(&_storage)) return generated->Write.Get()(generated->Storage, context);
    const auto* owned = std::get_if<vector<byte>>(&_storage);
    const auto bytes = owned ? std::span<const byte>{*owned} : std::get<std::span<const byte>>(_storage);
    if (context.RowBytes) {
        const auto pitch = sourceRowPitch ? sourceRowPitch : context.RowBytes;
        const auto sourceRows = sourceRowsPerImage ? sourceRowsPerImage : context.Rows;
        if (!context.RowPitch || context.RowBytes > bytes.size() || context.RowBytes > context.Bytes.size()) return false;
        for (uint32_t slice = 0; slice < context.Depth; ++slice) {
            for (uint32_t row = 0; row < context.Rows; ++row) {
                const uint64_t sourceRow = uint64_t{slice} * sourceRows + row;
                const uint64_t targetRow = uint64_t{slice} * context.Rows + row;
                if (sourceRow > (bytes.size() - context.RowBytes) / pitch || targetRow > (context.Bytes.size() - context.RowBytes) / context.RowPitch) return false;
                std::memcpy(context.Bytes.data() + targetRow * context.RowPitch, bytes.data() + sourceRow * pitch, static_cast<size_t>(context.RowBytes));
            }
        }
    } else {
        if (context.Size > bytes.size() || context.Size > context.Bytes.size()) return false;
        if (context.Size) std::memcpy(context.Bytes.data(), bytes.data(), static_cast<size_t>(context.Size));
    }
    return true;
}
void RDGUploadSource::ReleaseSource() noexcept {
    _storage.emplace<std::span<const byte>>();
}
RDGTextureUploadSource RDGTextureUploadSource::BorrowedBytes(std::span<const byte> bytes, uint64_t pitch, uint32_t rowsPerImage) noexcept { return {RDGUploadSource::BorrowedBytes(bytes), pitch, rowsPerImage}; }
RDGTextureUploadSource RDGTextureUploadSource::OwnedBytes(vector<byte>&& bytes, uint64_t pitch, uint32_t rowsPerImage) noexcept { return {RDGUploadSource::OwnedBytes(std::move(bytes)), pitch, rowsPerImage}; }
RDGTextureUploadSource RDGTextureUploadSource::SnapshotBytes(std::span<const byte> bytes, uint64_t pitch, uint32_t rowsPerImage) { return {RDGUploadSource::SnapshotBytes(bytes), pitch, rowsPerImage}; }

#ifdef RADRAY_ENABLE_VULKAN
RDGTextureHandle RDGBuilder::CreateVulkanTexture(const RDGVulkanTextureDescriptor& desc) {
    RequireOpen(_data);
    const auto& d = desc.Texture;
    if (_slot.GetDevice().GetBackend() != gpu::GpuBackend::Vulkan ||
        !gpu::vulkan::ValidTextureUsageVulkan({d.Dim, d.Format, d.Usage}, desc.ExtraUsage)) {
        Fail(_data, "invalid Vulkan texture usage or backend");
        return {};
    }
    const auto index = static_cast<uint32_t>(_data.Textures.size());
    _data.Textures.push_back({.Desc = d, .ExtraUsage = desc.ExtraUsage});
    return {index};
}

RDGTextureHandle RDGBuilder::ImportVulkanTexture(const RDGVulkanTextureImportDescriptor& desc) {
    RequireOpen(_data);
    auto* image = dynamic_cast<gpu::vulkan::ImageVulkan*>(gpu::detail::UnwrapValidationObject(desc.Target).Get());
    if (!image || !image->IsValid() || image->Device != gpu::detail::UnwrapValidationObject(&_slot.GetDevice()).Get() ||
        !desc.Subresources || !desc.Subresources->Matches(desc.Target->GetDesc())) {
        Fail(_data, "Vulkan import requires a texture from this device and matching state table");
        return {};
    }
    const auto [it, inserted] = _data.TextureImports.try_emplace(desc.Target, static_cast<uint32_t>(_data.Textures.size()));
    const auto index = it->second;
    if (inserted) {
        const auto states = desc.Subresources->Entries();
        std::pmr::polymorphic_allocator<RDGVulkanTextureState> allocator{&_data.MemoryResource};
        auto* copy = allocator.allocate(states.size());
        std::uninitialized_copy(states.begin(), states.end(), copy);
        _data.Textures.push_back({.Desc = desc.Target->GetDesc(), .Imported = desc.Target, .Ownership = desc.Ownership, .ExtraUsage = image->NativeUsage & (VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT), .NativeInitial = {copy, states.size()}, .NativePublished = desc.Subresources, .NativeFinal = desc.Final, .StencilFinal = desc.StencilFinal, .NativeBoundary = true});
    }
    auto& r = _data.Textures[index];
    if (r.NativePublished.Get() != desc.Subresources || r.Ownership != desc.Ownership || r.NativeFinal != desc.Final || r.StencilFinal != desc.StencilFinal)
        Fail(_data, "inconsistent Vulkan texture handoff");
    MergeImportSync(_data, r.Sync, true, index, desc.WaitFence, desc.SignalFence);
    return {index};
}
#endif

RDGTextureHandle RDGBuilder::CreateTexture(const gpu::TextureDescriptor& desc) {
    RequireOpen(_data);
    const auto index = static_cast<uint32_t>(_data.Textures.size());
    _data.Textures.push_back({.Desc = desc});
    return {index};
}

RDGBufferHandle RDGBuilder::CreateBuffer(const RDGTransientBufferDescriptor& desc) {
    RequireOpen(_data);
    const auto index = static_cast<uint32_t>(_data.Buffers.size());
    _data.Buffers.push_back({.Desc = {.Size = desc.Size, .Usage = desc.Usage, .Hints = desc.Hints}, .Readers = std::pmr::vector<uint32_t>{&_data.MemoryResource}});
    return {index};
}

RDGBufferHandle RDGBuilder::CreateDynamicBuffer(const RDGDynamicBufferDescriptor& desc, RDGUploadSource source) {
    RequireOpen(_data);
    const RDGBufferHandle handle{static_cast<uint32_t>(_data.Buffers.size())};
    const auto memory = IsStagingOnly(desc.Usage) || desc.Residency == DynamicBufferResidency::HostOnly
                            ? gpu::MemoryType::HostUpload : gpu::MemoryType::DeviceUpload;
    _data.Buffers.push_back({.Desc = {.Size = desc.MaxSize, .Memory = memory, .Usage = desc.Usage | gpu::BufferUse::MapWrite},
                             .Readers = std::pmr::vector<uint32_t>{&_data.MemoryResource},
                             .Dynamic = true, .Residency = desc.Residency, .Alignment = desc.Alignment});
    UploadBuffer(handle, 0, std::move(source));
    return handle;
}

RDGPassHandle RDGBuilder::CopyBuffer(RDGBufferHandle src, uint64_t srcOffset, RDGBufferHandle dst, uint64_t dstOffset, uint64_t size) {
    RequireOpen(_data);
    if (src.Index >= _data.Buffers.size() || dst.Index >= _data.Buffers.size() || src == dst) {
        Fail(_data, "invalid buffer copy handles");
        return {};
    }
    const auto& srcDesc = _data.Buffers[src.Index].Desc;
    const auto& dstDesc = _data.Buffers[dst.Index].Desc;
    const uint64_t alignment = std::max(uint64_t{1}, _data.Constraints.BufferCopyAlignment);
    if (!srcDesc.Usage.HasFlag(gpu::BufferUse::CopySource) ||
        !dstDesc.Usage.HasFlag(gpu::BufferUse::CopyDestination) ||
        srcOffset % alignment || dstOffset % alignment ||
        srcOffset > srcDesc.Size || size > srcDesc.Size - srcOffset ||
        dstOffset > dstDesc.Size || size > dstDesc.Size - dstOffset) {
        Fail(_data, "invalid buffer copy range, alignment or usage");
        return {};
    }
    if (!size) return {};
    struct Copy {
        RDGBufferHandle Src;
        RDGBufferHandle Dst;
        uint64_t SrcOffset;
        uint64_t DstOffset;
        uint64_t Size;
    };
    auto pass = AddCopyPass(
        "CopyBuffer",
        Copy{src, dst, srcOffset, dstOffset, size},
        +[](const Copy& copy, RDGCopyPassContext& ctx) noexcept {
            const auto from = ctx.ResolveBuffer(copy.Src);
            const auto to = ctx.ResolveBuffer(copy.Dst);
            if (!from.Buffer || !to.Buffer ||
                copy.SrcOffset > from.Size || copy.Size > from.Size - copy.SrcOffset ||
                copy.DstOffset > to.Size || copy.Size > to.Size - copy.DstOffset) {
                return false;
            }
            auto& cmd = ctx.GetCommandBuffer();
            cmd.CopyBufferToBuffer(to.Buffer.Get(), to.Offset + copy.DstOffset, from.Buffer.Get(), from.Offset + copy.SrcOffset, copy.Size);
            return cmd.IsValid();
        });
    pass.ReadBuffer(src).WriteBuffer(dst);
    return pass.GetHandle();
}

RDGPassHandle RDGBuilder::UploadBuffer(RDGBufferHandle dst, uint64_t offset, RDGUploadSource source) {
    RequireOpen(_data);
    if (dst.Index >= _data.Buffers.size()) {
        Fail(_data, "invalid upload destination");
        return {};
    }
    const auto& resource = _data.Buffers[dst.Index];
    const auto& desc = resource.Desc;
    if (offset > desc.Size || source.GetMaxSize() > desc.Size - offset || desc.Memory == gpu::MemoryType::HostReadBack ||
        (desc.Memory == gpu::MemoryType::DeviceLocal && (!desc.Usage.HasFlag(gpu::BufferUse::CopyDestination) || offset % std::max(uint64_t{1}, _data.Constraints.BufferCopyAlignment))) ||
        (desc.Memory != gpu::MemoryType::DeviceLocal && !desc.Usage.HasFlag(gpu::BufferUse::MapWrite))) {
        Fail(_data, "invalid upload range, memory or usage");
        return {};
    }
    if (!source.GetMaxSize() && !resource.Dynamic) return {};
    const bool host = desc.Usage.HasFlag(gpu::BufferUse::MapWrite);
    const auto payload = static_cast<uint32_t>(_data.Uploads.size());
    _data.Uploads.push_back({std::move(source), {false, dst.Index, static_cast<uint32_t>(host ? gpu::BufferState::HostWrite : gpu::BufferState::CopyDestination), false, true, true}, offset, 0, {}, 0, std::pmr::vector<RDGAccess>{&_data.MemoryResource}, std::pmr::vector<RDGScatterRange>{&_data.MemoryResource}, 0});
    return {AddNode(_data, host ? RDGPassKind::HostWrite : RDGPassKind::Upload, payload), &_data, _data.Generation};
}

RDGPassHandle RDGBuilder::UploadBuffers(std::span<const RDGBufferUploadDestination> destinations, RDGUploadSource source) {
    RequireOpen(_data);
    const uint64_t alignment = std::max(uint64_t{1}, _data.Constraints.BufferCopyAlignment);
    size_t rangeCount = 0;
    uint64_t totalBytes = 0;
    for (const auto& dest : destinations) {
        if (dest.Buffer.Index >= _data.Buffers.size()) {
            Fail(_data, "invalid scatter upload destination");
            return {};
        }
        const auto& resource = _data.Buffers[dest.Buffer.Index];
        const auto& desc = resource.Desc;
        if (resource.Dynamic || desc.Memory != gpu::MemoryType::DeviceLocal || !desc.Usage.HasFlag(gpu::BufferUse::CopyDestination)) {
            Fail(_data, "scatter upload requires device-local CopyDestination buffers");
            return {};
        }
        for (const auto& range : dest.Ranges) {
            if (range.Offset % alignment || range.Offset > desc.Size || range.Size > desc.Size - range.Offset) {
                Fail(_data, "invalid scatter upload range or alignment");
                return {};
            }
            if (!range.Size) continue;
            if (range.Size > std::numeric_limits<uint64_t>::max() - totalBytes) {
                Fail(_data, "scatter upload byte count overflow");
                return {};
            }
            totalBytes += range.Size;
            ++rangeCount;
        }
    }
    if (totalBytes > source.GetMaxSize()) {
        Fail(_data, "scatter upload source is smaller than destination ranges");
        return {};
    }
    if (!totalBytes) return {};
    std::pmr::vector<RDGAccess> scatterAccesses{&_data.MemoryResource};
    std::pmr::vector<RDGScatterRange> scatterRanges{&_data.MemoryResource};
    scatterAccesses.reserve(destinations.size());
    scatterRanges.reserve(rangeCount);
    for (const auto& dest : destinations) {
        bool hasNonEmpty = false;
        for (const auto& range : dest.Ranges) {
            if (!range.Size) continue;
            hasNonEmpty = true;
            scatterRanges.push_back({dest.Buffer.Index, range});
        }
        if (!hasNonEmpty) continue;
        const bool seen = std::any_of(scatterAccesses.begin(), scatterAccesses.end(),
                                      [&](const RDGAccess& existing) { return existing.Index == dest.Buffer.Index; });
        if (!seen) {
            scatterAccesses.push_back({false, dest.Buffer.Index, static_cast<uint32_t>(gpu::BufferState::CopyDestination), false, true, true});
        }
    }
    const auto payload = static_cast<uint32_t>(_data.Uploads.size());
    _data.Uploads.push_back({std::move(source), {}, 0, 0, {}, 0, std::move(scatterAccesses), std::move(scatterRanges), totalBytes});
    return {AddNode(_data, RDGPassKind::Upload, payload), &_data, _data.Generation};
}

RDGPassHandle RDGBuilder::UploadTexture(RDGTextureHandle dst, const gpu::TextureRegion2D& region, RDGTextureUploadSource source) {
    RequireOpen(_data);
    if (dst.Index >= _data.Textures.size()) {
        Fail(_data, "invalid texture upload destination");
        return {};
    }
    const auto& desc = _data.Textures[dst.Index].Desc;
    if (!gpu::ValidateTextureUploadRegion(desc, region).first) {
        Fail(_data, "invalid texture upload region or format");
        return {};
    }
    const auto block = gpu::GetTextureFormatBlockInfo(desc.Format);
    const uint64_t rowBytes = uint64_t{block.Columns(region.Width)} * block.BytesPerBlock;
    const auto rows = block.Rows(region.Height);
    const auto imageRows = source.RowsPerImage ? source.RowsPerImage : rows;
    const uint64_t lastRow = uint64_t{region.Depth - 1} * imageRows + rows - 1;
    const auto pitch = source.SourceRowPitch ? source.SourceRowPitch : rowBytes;
    if (imageRows < rows || pitch < rowBytes || source.Source.GetMaxSize() < rowBytes ||
        lastRow > (source.Source.GetMaxSize() - rowBytes) / pitch) {
        Fail(_data, "texture source does not cover the region");
        return {};
    }
    const auto payload = static_cast<uint32_t>(_data.Uploads.size());
    _data.Uploads.push_back({std::move(source.Source), {true, dst.Index, static_cast<uint32_t>(gpu::TextureState::CopyDestination), false, true, true, static_cast<uint32_t>(TextureSubresourceIndex(desc, region.MipLevel, region.ArrayLayer, gpu::TextureAspect::Color))}, 0, pitch, region, imageRows, std::pmr::vector<RDGAccess>{&_data.MemoryResource}, std::pmr::vector<RDGScatterRange>{&_data.MemoryResource}, 0});
    return {AddNode(_data, RDGPassKind::Upload, payload), &_data, _data.Generation};
}

void RDGBuilder::MarkOutput(RDGTextureHandle texture) {
    RequireOpen(_data);
    if (texture.Index >= _data.Textures.size())
        Fail(_data, "invalid texture output");
    else
        _data.Textures[texture.Index].Output = true;
}

void RDGBuilder::MarkOutput(RDGBufferHandle buffer) {
    RequireOpen(_data);
    if (buffer.Index >= _data.Buffers.size())
        Fail(_data, "invalid buffer output");
    else
        _data.Buffers[buffer.Index].Output = true;
}

uint32_t RDGBuilder::AddRasterPassImpl(std::string_view name, detail::ErasedPassCallback callback, bool (*execute)(const void*, RDGRasterPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Raster);
    User(_data, _data.Passes[index]).Callback = std::move(callback);
    User(_data, _data.Passes[index]).RasterExecute = execute;
    User(_data, _data.Passes[index]).Prepare = prepare;
    return index;
}

uint32_t RDGBuilder::AddComputePassImpl(std::string_view name, detail::ErasedPassCallback callback, bool (*execute)(const void*, RDGComputePassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Compute);
    User(_data, _data.Passes[index]).Callback = std::move(callback);
    User(_data, _data.Passes[index]).ComputeExecute = execute;
    User(_data, _data.Passes[index]).Prepare = prepare;
    return index;
}

uint32_t RDGBuilder::AddCopyPassImpl(std::string_view name, detail::ErasedPassCallback callback, bool (*execute)(const void*, RDGCopyPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Copy);
    User(_data, _data.Passes[index]).Callback = std::move(callback);
    User(_data, _data.Passes[index]).CopyExecute = execute;
    User(_data, _data.Passes[index]).Prepare = prepare;
    return index;
}

RDGRasterPassBuilder::RDGRasterPassBuilder(detail::RDGData& data, uint32_t pass) noexcept : _data(data), _pass(pass) {}
RDGComputePassBuilder::RDGComputePassBuilder(detail::RDGData& data, uint32_t pass) noexcept : _data(data), _pass(pass) {}
RDGCopyPassBuilder::RDGCopyPassBuilder(detail::RDGData& data, uint32_t pass) noexcept : _data(data), _pass(pass) {}

RDGPassHandle RDGRasterPassBuilder::GetHandle() const noexcept { return {_pass, &_data, _data.Generation}; }
RDGPassHandle RDGComputePassBuilder::GetHandle() const noexcept { return {_pass, &_data, _data.Generation}; }
RDGPassHandle RDGCopyPassBuilder::GetHandle() const noexcept { return {_pass, &_data, _data.Generation}; }

RDGPixelLocalToken RDGRasterPassBuilder::DeclarePixelLocal(RDGTextureHandle texture, RDGAttachmentSlice slice, bool snapshot) {
    RequireOpen(_data);
    if (texture.Index >= _data.Textures.size()) {
        Fail(_data, "invalid pixel-local source");
        return {};
    }
    auto& source = _data.Textures[texture.Index];
    const auto desc = source.Desc;
    const auto aspect = gpu::IsDepthStencilFormat(desc.Format) ? gpu::TextureAspect::Depth : gpu::TextureAspect::Color;
    // RDGAttachmentSlice defaults its count to All for layered attachments.
    // Pixel-local declarations always select the one addressed layer.
    if (slice.ArrayLayerCount == gpu::SubresourceRange::All) slice.ArrayLayerCount = 1;
    const auto range = gpu::NormalizeSubresourceRange(desc, slice.ToSubresourceRange(aspect));
    if (!range || range->ArrayLayerCount != 1 || range->BaseMipLevel >= 32 ||
        (desc.Dim != gpu::TextureDimension::Dim2D && desc.Dim != gpu::TextureDimension::Dim2DArray) ||
        (!snapshot && !desc.Usage.HasFlag(gpu::TextureUse::Resource))) {
        Fail(_data, "pixel-local read requires one 2D texture slice");
        return {};
    }
    PixelLocalBinding binding{texture, texture, *range, {.Dim = desc.Dim, .Range = *range, .Usage = gpu::TextureViewUsage::Resource}, {}};
    if (snapshot) {
        if (aspect != gpu::TextureAspect::Color || (source.Imported && !desc.Usage.HasFlag(gpu::TextureUse::CopySource))) {
            Fail(_data, "color snapshot source cannot be copied");
            return {};
        }
        auto copy = desc;
        copy.Width = std::max(1u, desc.Width >> range->BaseMipLevel);
        copy.Height = std::max(1u, desc.Height >> range->BaseMipLevel);
        copy.DepthOrArraySize = copy.MipLevels = 1;
        copy.Usage = gpu::TextureUse::CopyDestination | gpu::TextureUse::Resource;
        // D3D12 requires an attachment-capable resource for multisampled textures.
        if (copy.SampleCount > 1) copy.Usage |= gpu::TextureUse::RenderTarget;
        binding.Input = {static_cast<uint32_t>(_data.Textures.size())};
        _data.Textures.push_back({.Desc = copy});
        binding.View.Range = {0, 1, 0, 1, aspect};
        const auto index = AddPass(_data, "PixelLocalSnapshotCopy", RDGPassKind::Copy);
        auto& copyName = User(_data, _data.Passes[index]).Name;
        copyName.append("/");
        copyName.append(User(_data, _data.Passes[_pass]).Name);
        binding.CopyPass = index;
        User(_data, _data.Passes[index]).Snapshot = SnapshotCopy{texture, binding.Input, *range};
        AddTextureRange(_data, index, {true, texture.Index, uint32_t(gpu::TextureState::CopySource), true}, *range);
        TextureAccess(_data, index, binding.Input, gpu::TextureState::CopyDestination, false, true);
    }
    AddTextureRange(_data, _pass, {true, binding.Input.Index, uint32_t(gpu::TextureState::ShaderRead), true, false, false, 0, gpu::ShaderStage::Pixel, false, true}, binding.View.Range);
    auto& inputs = User(_data, _data.Passes[_pass]).LocalInputs;
    RDGPixelLocalToken token;
    token._graph = &_data;
    token._generation = _data.Generation;
    token._pass = _pass;
    token._binding = static_cast<uint32_t>(inputs.size());
    inputs.push_back(binding);
    return token;
}

RDGPixelLocalToken RDGRasterPassBuilder::ReadPixelLocal(RDGTextureHandle texture, RDGAttachmentSlice slice) {
    return DeclarePixelLocal(texture, slice, false);
}

RDGPixelLocalToken RDGRasterPassBuilder::ReadPixelLocalSnapshot(RDGTextureHandle texture, RDGAttachmentSlice slice) {
    return DeclarePixelLocal(texture, slice, true);
}
RDGRasterPassBuilder& RDGRasterPassBuilder::WriteColor(uint32_t slot, RDGPixelLocalToken token, gpu::LoadAction load,
                                                       gpu::StoreAction store, gpu::ColorClearValue clear) {
    const auto& inputs = User(_data, _data.Passes[_pass]).LocalInputs;
    if (token._graph.Get() != &_data || token._generation != _data.Generation || token._pass != _pass ||
        token._binding >= inputs.size() || !inputs[token._binding].CopyPass) {
        Fail(_data, "invalid pixel-local snapshot token");
        return *this;
    }
    const auto& binding = inputs[token._binding];
    return WriteColor(slot, binding.Source, load, store, clear, binding.Range);
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetRenderArea(Rect area) {
    RequireOpen(_data);
    User(_data, _data.Passes[_pass]).RenderArea = area;
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::UseMeshPass(MeshPassId pass) {
    RequireOpen(_data);
    if (pass.Value == std::numeric_limits<uint32_t>::max()) {
        Fail(_data, "invalid MeshPassId");
        return *this;
    }
    User(_data, _data.Passes[_pass]).MeshPasses.push_back(pass);
    return *this;
}

namespace {

void AddColorAttachment(RDGData& data, uint32_t pass, const RDGColorAttachment& attachment) {
    RequireOpen(data);
    auto& colors = User(data, data.Passes[pass]).Colors;
    for (const auto& color : colors) {
        if (color.Slot == attachment.Slot) {
            Fail(data, "duplicate color attachment");
            return;
        }
    }
    colors.push_back(attachment);
    const bool load = attachment.Load == gpu::LoadAction::Load;
    auto range = attachment.View ? attachment.View->GetDesc().Range : attachment.Range;
    if (attachment.Texture.Index < data.Textures.size()) {
        const auto& desc = data.Textures[attachment.Texture.Index].Desc;
        ForTextureCells(desc, range, [&](uint32_t cell, gpu::TextureAspect) {
            if (User(data, data.Passes[pass]).AccessTable.Find(true, attachment.Texture.Index, cell))
                Fail(data, "overlapping color attachment or shader access");
        });
    }
    AddTextureRange(data, pass, {true, attachment.Texture.Index, static_cast<uint32_t>(gpu::TextureState::RenderTarget), load, true, load, 0, {}, attachment.Store == gpu::StoreAction::Discard}, range);
}

void AddDepthAttachment(RDGData& data, uint32_t pass, const RDGDepthAttachment& attachment) {
    RequireOpen(data);
    auto& raster = User(data, data.Passes[pass]);
    if (raster.Depth || DepthUsage(attachment.State) == gpu::TextureViewUsage::UNKNOWN) {
        Fail(data, "invalid or duplicate depth/stencil attachment");
        return;
    }
    raster.Depth = attachment;
    const auto range = attachment.View ? attachment.View->GetDesc().Range : attachment.Range;
    if (attachment.Texture.Index >= data.Textures.size() ||
        !ForTextureCells(data.Textures[attachment.Texture.Index].Desc, range, [&](uint32_t cell, gpu::TextureAspect aspect) {
            const bool stencil = aspect == gpu::TextureAspect::Stencil;
            const auto state = gpu::TextureStateForAspect(attachment.State, aspect);
            const bool write = state == gpu::TextureState::DepthWrite;
            const bool load = (stencil ? attachment.StencilLoad : attachment.DepthLoad) == gpu::LoadAction::Load;
            const bool discard = (stencil ? attachment.StencilStore : attachment.DepthStore) == gpu::StoreAction::Discard;
            AddAccess(data, pass, {true, attachment.Texture.Index, state.value(), load || !write, write, load, cell, {}, discard});
        })) Fail(data, "invalid depth attachment range");
}

}  // namespace

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                                       gpu::ColorClearValue clear, Nullable<gpu::TextureView*> explicitView) {
    AddColorAttachment(_data, _pass, {slot, texture, load, store, clear, explicitView});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                                       gpu::ColorClearValue clear, gpu::SubresourceRange range) {
    AddColorAttachment(_data, _pass, {slot, texture, load, store, clear, nullptr, range});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                                       gpu::ColorClearValue clear, RDGAttachmentSlice slice) {
    return WriteColor(slot, texture, load, store, clear, slice.ToSubresourceRange());
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, Nullable<gpu::TextureView*> explicitView) {
    AddDepthAttachment(_data, _pass, {texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, explicitView});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, gpu::SubresourceRange range) {
    AddDepthAttachment(_data, _pass, {texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, nullptr, range});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, RDGAttachmentSlice slice) {
    return SetDepthStencil(texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, slice.ToSubresourceRange());
}

#ifdef RADRAY_ENABLE_VULKAN
RDGVulkanRenderPassBuilder::RDGVulkanRenderPassBuilder(FrameSlot& slot, RDGData& data, std::string_view name,
                                                       shared_ptr<const gpu::vulkan::RenderPassLayoutVulkan> layout)
    : _slot(slot), _data(data), _pass(AddPass(data, name, RDGPassKind::VulkanRenderPass)) {
    auto* memory = &data.MemoryResource;
    auto* group = slot.Emplace<RDGVulkanPass>(RDGVulkanPass{
        std::move(layout), std::pmr::vector<RDGVulkanAttachment>{memory}, std::pmr::vector<RDGVulkanStage>{memory}, std::pmr::vector<gpu::vulkan::BoundAttachmentVulkan>{memory}, std::pmr::vector<RDGVulkanBoundary>{memory}, {}});
    User(data, data.Passes[_pass]).Vulkan = group;
    if (!group->Layout || !group->Layout->GetDesc().AutomaticExternalDependencies || slot.GetDevice().GetBackend() != gpu::GpuBackend::Vulkan ||
        gpu::detail::UnwrapValidationObject(&slot.GetDevice()).Get() != &group->Layout->GetDevice()) {
        Fail(data, "explicit Vulkan render pass requires a layout from the active Vulkan device");
        return;
    }
    group->ExecutionLayout = group->Layout;
    const auto& desc = group->Layout->GetDesc();
    for (uint32_t i = 0; i < desc.Attachments.size(); ++i) {
        if (group->Layout->GetAttachmentUse(i).IsUsed()) continue;
        // No subpass dependency can synchronize an automatic transition of an unreferenced slot.
        // Use a compatible pass with that transition moved to the explicit pre-pass barriers.
        auto execution = desc;
        for (uint32_t j = i; j < execution.Attachments.size(); ++j) {
            if (group->Layout->GetAttachmentUse(j).IsUsed()) continue;
            auto& a = execution.Attachments[j];
            a.Initial = a.Final;
            a.StencilInitial = a.StencilFinal;
        }
        auto variant = gpu::vulkan::RenderPassLayoutVulkan::Create(slot.GetDevice(), execution, name);
        if (!variant || !(variant.Get()->GetCompatibilityKey() == group->Layout->GetCompatibilityKey())) {
            Fail(data, "failed to create compatible Vulkan execution layout");
            return;
        }
        group->ExecutionLayout = variant.Release();
        break;
    }
    group->Attachments.resize(group->Layout->GetDesc().Attachments.size());
    group->Stages.reserve(group->Layout->GetDesc().Subpasses.size());
}

bool RDGVulkanRenderPassBuilder::CanMutate() const noexcept {
    const auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    if (!_data.Sealed && !group.Closed && !group.ActiveStage && !_data.Failed) return true;
    Fail(_data, "Vulkan group mutation outside its setup or inside a subpass");
    return false;
}

bool RDGVulkanRenderPassBuilder::CanAddSubpass(bool hasRecord) const noexcept {
    if (!CanMutate()) return false;
    const auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    if (hasRecord && group.Stages.size() < group.Layout->GetDesc().Subpasses.size()) return true;
    Fail(_data, "Vulkan subpass requires a record callback and an available layout slot");
    return false;
}

bool RDGVulkanSubpassBuilder::CanMutate() const noexcept {
    const auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    if (!_data.Sealed && !group.Closed && group.ActiveStage == _stage && !_data.Failed) return true;
    Fail(_data, "Vulkan subpass mutation outside its setup");
    return false;
}

void RDGVulkanSubpassBuilder::Finish() noexcept {
    User(_data, _data.Passes[_pass]).Vulkan.Get()->ActiveStage.reset();
}

RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::DeclareFullOverwrite(uint32_t attachmentIndex, gpu::TextureAspects aspects) {
    if (!CanMutate()) return *this;
    auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    if (!aspects || attachmentIndex >= group.Attachments.size() || _stage >= group.Layout->GetDesc().Subpasses.size()) {
        Fail(_data, "invalid full overwrite attachment or aspects");
        return *this;
    }
    const auto& subpass = group.Layout->GetDesc().Subpasses[_stage];
    const auto& step = group.Layout->GetAttachmentUse(attachmentIndex).Steps[_stage];
    const bool target = subpass.DepthStencil.Attachment == attachmentIndex ||
                        std::ranges::any_of(subpass.Colors, [&](const auto& ref) { return ref.Attachment == attachmentIndex; });
    if (!target || (aspects & ~step.Writes)) {
        Fail(_data, "full overwrite needs a writable color or depth/stencil aspect");
        return *this;
    }
    auto& declarations = group.Stages[_stage].FullOverwrites;
    if (declarations.empty()) declarations.resize(group.Attachments.size());
    declarations[attachmentIndex] |= aspects;
    return *this;
}

RDGVulkanRenderPassBuilder& RDGVulkanRenderPassBuilder::BindAttachment(
    uint32_t index, RDGTextureHandle texture, RDGAttachmentSlice slice, VkClearValue clear, Nullable<gpu::TextureView*> view) {
    if (!CanMutate()) return *this;
    auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    if (index >= group.Attachments.size() || group.Attachments[index].Texture.IsValid() || texture.Index >= _data.Textures.size()) {
        Fail(_data, "invalid or duplicate Vulkan attachment binding");
        return *this;
    }
    const auto& resource = _data.Textures[texture.Index];
    const auto& desc = resource.Desc;
    if (resource.Imported) {
        const auto* image = dynamic_cast<gpu::vulkan::ImageVulkan*>(gpu::detail::UnwrapValidationObject(resource.Imported.Get()).Get());
        if (!image || !image->IsValid() || image->Device != &group.Layout->GetDevice()) {
            Fail(_data, "Vulkan attachment belongs to a different device");
            return *this;
        }
    }
    const auto& attachment = group.Layout->GetDesc().Attachments[index];
    const auto& use = group.Layout->GetAttachmentUse(index);
    auto range = gpu::NormalizeSubresourceRange(desc, view ? view.Get()->GetDesc().Range : slice.ToSubresourceRange());
    // Framebuffer attachments cover both aspects of a depth/stencil image.
    // The individual input references select their shader-visible aspects.
    if (range) range->Aspects = gpu::GetTextureFormatAspects(desc.Format);
    if (!range || range->MipLevelCount != 1 || range->BaseMipLevel >= 32 ||
        (view && slice != RDGAttachmentSlice{} && range != gpu::NormalizeSubresourceRange(desc, slice.ToSubresourceRange())) ||
        (view ? view.Get()->GetDesc().Format : desc.Format) != attachment.Format || desc.SampleCount != attachment.Samples ||
        (use.Usage & ~desc.Usage) || (use.Input && !(resource.ExtraUsage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) ||
        (view && (!resource.Imported || view.Get()->GetDesc().Target != resource.Imported.Get()))) {
        Fail(_data, "Vulkan attachment format, samples, usage, view or range does not match its layout");
        return *this;
    }
    group.Attachments[index] = {texture, *range, clear, view};
    return *this;
}

RDGVulkanRenderPassBuilder& RDGVulkanRenderPassBuilder::SetExtent(uint32_t width, uint32_t height, uint32_t layers) {
    if (!CanMutate()) return *this;
    auto& user = User(_data, _data.Passes[_pass]);
    user.Width = width;
    user.Height = height;
    user.Layers = layers;
    user.Vulkan.Get()->ExplicitExtent = true;
    return *this;
}

RDGVulkanRenderPassBuilder& RDGVulkanRenderPassBuilder::SetRenderArea(Rect area) {
    if (!CanMutate()) return *this;
    User(_data, _data.Passes[_pass]).RenderArea = area;
    return *this;
}

RDGVulkanRenderPassBuilder& RDGVulkanRenderPassBuilder::NeverCull() noexcept {
    if (!CanMutate()) return *this;
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

RDGVulkanSubpassBuilder RDGVulkanRenderPassBuilder::AddSubpassImpl(
    std::string_view name, void* callback, bool (*record)(const void*, RDGRasterPassContext&) noexcept,
    bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    auto& group = *User(_data, _data.Passes[_pass]).Vulkan.Get();
    const auto index = static_cast<uint32_t>(group.Stages.size());
    auto* memory = &_data.MemoryResource;
    group.ActiveStage = index;
    group.Stages.push_back({std::pmr::string{name, memory}, RDGAccessTable{memory}, callback, record, prepare,
                            std::pmr::vector<Nullable<gpu::TextureView*>>{memory}, std::pmr::vector<RDGVulkanView>{memory}, std::pmr::vector<gpu::TextureAspects>{memory}});
    return {_data, _pass, index};
}

RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::UseMeshPass(MeshPassId mesh) {
    if (!CanMutate()) return *this;
    if (mesh.Value == std::numeric_limits<uint32_t>::max())
        Fail(_data, "invalid Vulkan subpass MeshPassId");
    else
        User(_data, _data.Passes[_pass]).MeshPasses.push_back(mesh);
    return *this;
}

RDGVulkanSubpassBuilder& RDGVulkanSubpassBuilder::Access(RDGAccess access, gpu::SubresourceRange range) {
    if (!CanMutate()) return *this;
    const auto& pass = _data.Passes[_pass];
    auto& stage = User(_data, pass).Vulkan.Get()->Stages[_stage];
    auto& table = stage.Accesses;
    if (!access.Stages || (access.Stages & ~gpu::ShaderStages{gpu::ShaderStage::Graphics})) {
        Fail(_data, "Vulkan subpass resource requires a graphics shader scope");
        return *this;
    }
    const auto add = [&](uint32_t cell) {
        access.Cell = cell;
        if (!ValidAccess(_data, pass, access)) {
            Fail(_data, "invalid Vulkan subpass non-attachment access");
            return;
        }
        auto [entry, inserted] = table.FindOrEmplace(access);
        if (inserted) return;
        if (entry->State != access.State && (access.Texture || entry->Write || access.Write)) Fail(_data, "conflicting Vulkan subpass accesses");
        entry->State |= access.State;
        entry->Stages |= access.Stages;
        entry->Read |= access.Read;
        entry->Write |= access.Write;
    };
    if (access.Texture) {
        if (access.Index >= _data.Textures.size() || !ForTextureCells(_data.Textures[access.Index].Desc, range, [&](uint32_t cell, gpu::TextureAspect) {
                add(cell);
            })) {
            Fail(_data, "invalid Vulkan subpass texture range");
        } else {
            const auto usage = access.State == uint32_t(gpu::TextureState::ShaderRead) ? gpu::TextureViewUsage::Resource : gpu::TextureViewUsage::UnorderedAccess;
            if (usage == gpu::TextureViewUsage::UnorderedAccess && range.MipLevelCount == gpu::SubresourceRange::All) range.MipLevelCount = 1;
            stage.Views.push_back({{access.Index}, {.Range = range, .Usage = usage}});
        }
    } else if (access.Index < _data.Buffers.size())
        add(0);
    else
        Fail(_data, "invalid Vulkan subpass buffer");
    return *this;
}

namespace {

VkPipelineStageFlags SubpassShaderStages(gpu::ShaderStages stages) noexcept {
    VkPipelineStageFlags flags{};
    if (stages.HasFlag(gpu::ShaderStage::Vertex)) flags |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (stages.HasFlag(gpu::ShaderStage::Pixel)) flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    return flags;
}

// Resolve sources are multisampled, so they cannot themselves be resolve targets.
// Evaluate the visible render area before any store/discard, in subpass order.
bool DefinedInArea(const RDGVulkanPass& group, uint32_t slot, gpu::TextureAspect aspect, uint32_t view,
                   uint32_t end, bool& invalidRead) noexcept {
    const auto& desc = group.Layout->GetDesc();
    const auto& a = desc.Attachments[slot];
    const auto& use = group.Layout->GetAttachmentUse(slot);
    const bool stencil = aspect == gpu::TextureAspect::Stencil;
    bool defined = (stencil ? a.StencilLoad : a.Load) != gpu::LoadAction::DontCare;
    for (uint32_t i = 0; i < end; ++i) {
        const auto& step = use.Steps[i];
        if (!(step.Views & view)) continue;
        if (step.Inputs.HasFlag(aspect) && !defined) invalidRead = true;
        const auto& full = group.Stages[i].FullOverwrites;
        if (!full.empty() && full[slot].HasFlag(aspect)) defined = true;
        const auto& sub = desc.Subpasses[i];
        if (sub.DepthStencilResolve.Attachment == slot && step.Writes.HasFlag(aspect)) {
            defined = DefinedInArea(group, sub.DepthStencil.Attachment, aspect, view, i + 1, invalidRead);
        }
        for (size_t j = 0; j < sub.Resolves.size(); ++j)
            if (sub.Resolves[j].Attachment == slot)
                defined = DefinedInArea(group, sub.Colors[j].Attachment, aspect, view, i + 1, invalidRead);
    }
    return defined;
}

bool BuildBoundary(RDGData& data, RDGVulkanPass& group, uint32_t index, gpu::TextureAspect aspect,
                   uint32_t layer, bool partial, RDGVulkanBoundary& result, bool& read) {
    const auto& layout = group.Layout->GetDesc();
    const auto& a = layout.Attachments[index];
    const auto& use = group.Layout->GetAttachmentUse(index);
    const auto& binding = group.Attachments[index];
    const auto& texture = data.Textures[binding.Texture.Index];
    const auto usage = binding.View ? gpu::vulkan::GetViewUsageVulkan(*binding.View.Get())
                                    : gpu::vulkan::TextureUsageFlagsVulkan(texture.Desc.Usage) | texture.ExtraUsage;
    const bool stencil = aspect == gpu::TextureAspect::Stencil;
    auto& first = result.Entry;
    auto& last = result.Exit;
    first.Layout = stencil ? a.StencilInitial.value_or(a.Initial) : a.Initial;
    last.Layout = stencil ? a.StencilFinal.value_or(a.Final) : a.Final;
    if (!gpu::vulkan::SupportsLayoutVulkan(first.Layout, usage, aspect, data.SeparatePlanes) ||
        !gpu::vulkan::SupportsLayoutVulkan(last.Layout, usage, aspect, data.SeparatePlanes)) return false;
    result.TransitionOnly = !use.IsUsed();
    const auto view = use.TransitionMask ? 1u << layer : 1u;
    const bool content = use.IsUsed() && (!use.ViewMask || (use.ViewMask & view));
    if (!content) {
        // No load or store on this layer. A layout transition is still a synchronization hazard.
        first.Stages = last.Stages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        first.Access = last.Access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        result.Effect = first.Layout == VK_IMAGE_LAYOUT_UNDEFINED ? ContentEffect::Invalidate : ContentEffect::Preserve;
        return true;
    }
    for (const auto& step : use.Steps) {
        if (!(step.Views & view)) continue;
        if (!first.Stages) {
            first.Stages = step.Stages;
            first.Access = step.Access;
        }
        last.Stages = step.Stages;
        last.Access = step.Access;
    }
    const auto load = stencil ? a.StencilLoad : a.Load;
    const auto store = stencil ? a.StencilStore : a.Store;
    read = load == gpu::LoadAction::Load;
    bool invalidRead = false;
    const bool known = DefinedInArea(group, index, aspect, view, static_cast<uint32_t>(group.Stages.size()), invalidRead);
    if (invalidRead) return false;
    if (store == gpu::StoreAction::Discard || !known || (partial && first.Layout == VK_IMAGE_LAYOUT_UNDEFINED))
        result.Effect = ContentEffect::Invalidate;
    else
        result.Effect = partial ? ContentEffect::Preserve : ContentEffect::Define;
    return true;
}

bool AddSubpassResources(RDGData& data, uint32_t index, const RDGVulkanPass& group) {
    auto& table = User(data, data.Passes[index]).AccessTable;
    for (uint32_t i = 0; i < group.Stages.size(); ++i) {
        for (const auto& access : group.Stages[i].Accesses.Accesses) {
            const auto prior = table.Find(access.Texture, access.Index, access.Cell);
            if (!prior) {
                AddAccess(data, index, access);
                continue;
            }
            if (prior->RenderAttachment) return false;
            prior->Stages |= access.Stages;
            if (!prior->Write && !access.Write) {
                AddAccess(data, index, access);
                continue;
            }
            // An intra-pass layout change on a non-attachment cannot be expressed
            // by a subpass dependency. Keep unordered resources in GENERAL.
            if (prior->State != access.State) return false;
            for (uint32_t j = 0; j < i; ++j) {
                const auto other = group.Stages[j].Accesses.Find(access.Texture, access.Index, access.Cell);
                if (!other || (!other->Write && !access.Write)) continue;
                const VkAccessFlags src = other->Write ? VK_ACCESS_SHADER_WRITE_BIT : 0;
                const VkAccessFlags dst = (access.Read ? VK_ACCESS_SHADER_READ_BIT : 0) | (access.Write ? VK_ACCESS_SHADER_WRITE_BIT : 0);
                if (!group.Layout->CoversDependency({j, i, SubpassShaderStages(other->Stages), SubpassShaderStages(access.Stages), src, dst})) return false;
            }
            prior->Write |= access.Write;
        }
    }
    return true;
}
}  // namespace

RDGPassHandle RDGVulkanRenderPassBuilder::Finish() {
    if (_data.Sealed) return {};
    auto& user = User(_data, _data.Passes[_pass]);
    auto& group = *user.Vulkan.Get();
    if (!group.Layout || group.Stages.size() != group.Layout->GetDesc().Subpasses.size() ||
        _data.Passes.size() != size_t(_pass) + 1 || _data.Failed) {
        Fail(_data, "Vulkan render pass requires exactly one callback per subpass and cannot contain other graph nodes");
        return {};
    }
    group.Closed = true;
    return {_pass, &_data, _data.Generation};
}

namespace {
void CompileVulkanPass(RDGData& _data, uint32_t _pass) {
    auto& user = User(_data, _data.Passes[_pass]);
    auto& group = *user.Vulkan.Get();
    if (!group.Closed || group.ActiveStage || !group.Layout || group.Stages.size() != group.Layout->GetDesc().Subpasses.size()) {
        Fail(_data, "incomplete Vulkan render pass declaration");
        return;
    }
    const auto& layout = group.Layout->GetDesc();
    const bool multiview = layout.Subpasses.front().ViewMask != 0;
    if (!group.ExplicitExtent) {
        user.Width = user.Height = user.Layers = std::numeric_limits<uint32_t>::max();
        if (group.Attachments.empty()) Fail(_data, "an attachmentless render pass needs an explicit extent");
    }
    for (uint32_t i = 0; i < group.Attachments.size(); ++i) {
        const auto& a = group.Attachments[i];
        if (!a.Texture.IsValid()) {
            Fail(_data, "unbound Vulkan render pass attachment");
            return;
        }
        const auto& desc = _data.Textures[a.Texture.Index].Desc;
        const uint32_t width = std::max(1u, desc.Width >> a.Range.BaseMipLevel);
        const uint32_t height = std::max(1u, desc.Height >> a.Range.BaseMipLevel);
        const auto& use = group.Layout->GetAttachmentUse(i);
        if (!group.ExplicitExtent) {
            user.Width = std::min(user.Width, width);
            user.Height = std::min(user.Height, height);
            user.Layers = multiview ? 1u : std::min(user.Layers, a.Range.ArrayLayerCount);
        }
        if (user.Width > width || user.Height > height || user.Layers > a.Range.ArrayLayerCount ||
            uint32_t(std::bit_width(use.TransitionMask)) > a.Range.ArrayLayerCount) Fail(_data, "Vulkan attachment is smaller than the render extent or view mask");
    }
    const auto area = user.RenderArea.value_or(Rect{0, 0, user.Width, user.Height});
    if (!user.Width || !user.Height || !user.Layers || (multiview && user.Layers != 1) ||
        area.X < 0 || area.Y < 0 || !area.Width || !area.Height ||
        uint64_t(area.X) + area.Width > user.Width || uint64_t(area.Y) + area.Height > user.Height) {
        Fail(_data, "invalid Vulkan render area or layer count");
        return;
    }
    for (const auto i : group.Layout->GetAttachmentOrder()) {
        auto& a = group.Attachments[i];
        const auto& spec = layout.Attachments[i];
        for (uint32_t j = 0; j < i; ++j) {
            const auto& other = group.Attachments[j];
            if (a.Texture == other.Texture && a.Range.BaseMipLevel == other.Range.BaseMipLevel &&
                a.Range.BaseArrayLayer < other.Range.BaseArrayLayer + other.Range.ArrayLayerCount &&
                other.Range.BaseArrayLayer < a.Range.BaseArrayLayer + a.Range.ArrayLayerCount &&
                !group.Layout->AllowsAliasing(i, j)) {
                Fail(_data, "aliasing Vulkan attachments require disjoint lifetimes and a covering dependency");
                return;
            }
        }
        const auto& use = group.Layout->GetAttachmentUse(i);
        auto& texture = _data.Textures[a.Texture.Index];
        texture.NativeBoundary = true;
        const auto& desc = texture.Desc;
        // Unreferenced slots still require a framebuffer view. Select a role the
        // image actually supports without adding attachment usage to the image.
        if (!a.View) {
            const auto roles = use.IsUsed() ? use.Usage : desc.Usage;
            if (roles.HasFlag(gpu::TextureUse::RenderTarget))
                a.ViewUsage = gpu::TextureViewUsage::RenderTarget;
            else if (roles.HasFlag(gpu::TextureUse::DepthStencilWrite))
                a.ViewUsage = gpu::TextureViewUsage::DepthWrite;
            else if (roles.HasFlag(gpu::TextureUse::DepthStencilRead))
                a.ViewUsage = gpu::TextureViewUsage::DepthRead;
            else if (!(texture.ExtraUsage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) {
                if (roles.HasFlag(gpu::TextureUse::Resource))
                    a.ViewUsage = gpu::TextureViewUsage::Resource;
                else if (roles.HasFlag(gpu::TextureUse::UnorderedAccess))
                    a.ViewUsage = gpu::TextureViewUsage::UnorderedAccess;
                else {
                    Fail(_data, "Vulkan framebuffer attachment lacks image view usage");
                    return;
                }
            }
        }
        const bool partial = area.Width != std::max(1u, desc.Width >> a.Range.BaseMipLevel) ||
                             area.Height != std::max(1u, desc.Height >> a.Range.BaseMipLevel);
        if (partial && std::ranges::any_of(group.Stages, [i](const auto& stage) {
                return !stage.FullOverwrites.empty() && stage.FullOverwrites[i];
            })) Fail(_data, "full overwrite requires a full subresource render area");
        ForTextureCells(desc, a.Range, [&](uint32_t cell, gpu::TextureAspect aspect) {
            const auto layer = TextureSubresourceAt(desc, cell).BaseArrayLayer - a.Range.BaseArrayLayer;
            if (multiview ? layer >= 32 || !(use.TransitionMask & (1u << layer)) : layer >= user.Layers) return;
            RDGVulkanBoundary boundary{};
            bool read = false;
            if (!BuildBoundary(_data, group, i, aspect, layer, partial, boundary, read)) {
                Fail(_data, "incompatible Vulkan boundary layout or uninitialized subpass input");
                return;
            }
            const bool preserve = boundary.Effect == ContentEffect::Preserve;
            const bool discard = boundary.Effect == ContentEffect::Invalidate;
            const auto prior = user.AccessTable.Find(true, a.Texture.Index, cell);
            if (prior) {
                if (!spec.MayAlias || boundary.Entry.Layout != VK_IMAGE_LAYOUT_UNDEFINED || read) {
                    Fail(_data, "overlapping Vulkan attachments require explicit aliasing and a discarded second input");
                    return;
                }
                auto& old = group.Boundaries[prior.Get() - user.AccessTable.Accesses.data()];
                old.Exit = boundary.Exit;
                old.Effect = boundary.Effect;
                prior->Discard = discard;
                return;
            }
            // Attachments are inserted first in the access table. Keep the compiled boundaries in the same order.
            group.Boundaries.push_back(boundary);
            AddAccess(_data, _pass, {.Texture = true, .Index = a.Texture.Index, .Read = read, .Write = true, .Preserve = preserve, .Cell = cell, .Discard = discard, .RenderAttachment = true});
        });
    }
    if (!AddSubpassResources(_data, _pass, group)) Fail(_data, "subpass resource overlaps an attachment or lacks a matching dependency");
}

bool ValidateNativeImport(const RDGData& data, const RDGTexture& resource) noexcept {
    using namespace gpu::vulkan;
    if (!resource.NativePublished) return true;
    const auto& d = resource.Desc;
    const auto usage = GetTextureUsageVulkan(*resource.Imported.Get());
    const bool coupled = UsesCoupledDepthStencilLayouts(data, d);
    if (resource.StencilFinal && (!data.SeparatePlanes || !gpu::GetTextureFormatAspects(d.Format).HasFlag(gpu::TextureAspect::Stencil))) return false;
    for (size_t i = 0; i < resource.NativeInitial.size(); ++i) {
        const auto& state = resource.NativeInitial[i];
        const auto aspects = TextureSubresourceAt(d, i).Aspects;
        const auto final = aspects == gpu::TextureAspect::Stencil && resource.StencilFinal ? resource.StencilFinal : resource.NativeFinal;
        if ((state.Layout == VK_IMAGE_LAYOUT_UNDEFINED && (state.Defined || state.Access)) ||
            (!state.Stages && state.Access) || (state.Stages && (!ArePipelineStagesSupportedVulkan(state.Stages, data.QueueFlags) || !AreAccessFlagsSupportedVulkan(state.Stages, state.Access))) ||
            !SupportsLayoutVulkan(state.Layout, usage, aspects, data.SeparatePlanes) ||
            (final && (*final == VK_IMAGE_LAYOUT_UNDEFINED || !SupportsLayoutVulkan(*final, usage, aspects, data.SeparatePlanes)))) return false;
        if (coupled && aspects == gpu::TextureAspect::Stencil) {
            const auto& other = resource.NativeInitial[i - resource.NativeInitial.size() / 2];
            if (state.Layout != other.Layout || state.Stages != other.Stages || state.Access != other.Access) return false;
        }
        if (resource.Ownership.Acquire && state.Layout != VK_IMAGE_LAYOUT_GENERAL) return false;
        if (resource.Ownership.Release && final != VK_IMAGE_LAYOUT_GENERAL) return false;
    }
    return true;
}

// Evaluate the actual last live access, after culling and scheduling. A plain state
// table cannot advertise a sampled image just because an input used a read-only layout.
bool ValidateVulkanHandoff(RDGData& data) {
    if (std::ranges::none_of(data.Textures, [](const auto& r) { return r.Alive && r.Imported && r.NativeBoundary && !r.NativePublished && !r.FinalState; })) return true;
    std::pmr::vector<bool> checked(&data.ScratchResource);
    for (auto it = data.ScheduledPasses.rbegin(); it != data.ScheduledPasses.rend(); ++it) {
        const auto& pass = data.Passes[*it];
        for (const auto& access : Accesses(data, pass)) {
            if (!access.Texture) continue;
            const auto& r = data.Textures[access.Index];
            if (!r.Imported || !r.NativeBoundary || r.NativePublished || r.FinalState) continue;
            if (checked.empty()) checked.resize(data.TextureCells);
            const auto offset = AccessIndex(data, access);
            if (checked[offset]) continue;
            checked[offset] = true;
            if (!access.RenderAttachment) continue;
            const auto aspect = static_cast<gpu::TextureAspect>(TextureSubresourceAt(r.Desc, access.Cell).Aspects.value());
            if (SharedLayout(data, r.Desc, aspect, BoundaryFor(data, pass, access).Exit.Layout) == gpu::TextureState::UNKNOWN) {
                Fail(data, "unrepresentable Vulkan export: specify a generic final state or use ImportVulkanTexture");
                return false;
            }
        }
    }
    return true;
}

bool PrepareVulkanPass(RDGExecution& execution, RDGUserPass& user) {
    auto& group = *user.Vulkan.Get();
    const auto& layout = group.Layout->GetDesc();
    if (!group.Closed || group.ActiveStage || !group.ExecutionLayout ||
        group.Stages.size() != layout.Subpasses.size() || group.Attachments.size() != layout.Attachments.size() ||
        group.ExecutionLayout->GetDesc().Subpasses.size() != group.Stages.size()) return false;
    group.Bound.reserve(group.Attachments.size());
    for (uint32_t i = 0; i < group.Attachments.size(); ++i) {
        auto& attachment = group.Attachments[i];
        const auto& desc = execution.Data.Textures[attachment.Texture.Index].Desc;
        const auto usage = attachment.ViewUsage;
        // A framebuffer view spans the layer range, even when the multiview
        // mask only accesses a sparse subset of the layers.
        if (!attachment.View && usage == gpu::TextureViewUsage::UNKNOWN) {
            const auto dim = attachment.Range.ArrayLayerCount > 1 || desc.Dim == gpu::TextureDimension::Dim2DArray ? gpu::TextureDimension::Dim2DArray : gpu::TextureDimension::Dim2D;
            const gpu::TextureViewDescriptor view{&ResolveTexture(execution, attachment.Texture), dim, desc.Format, attachment.Range, usage};
            attachment.View = execution.ResolveView(attachment.Texture, {view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, true);
        } else if (!attachment.View) {
            attachment.View = ResolveTextureView(execution, attachment.Texture, {.Range = attachment.Range, .Usage = usage}, true, true);
        }
        if (!attachment.View || attachment.View.Get()->GetDesc().Target != &ResolveTexture(execution, attachment.Texture)) return false;
        group.Bound.push_back({attachment.View.Get(), attachment.Clear});
    }
    for (uint32_t i = 0; i < group.Stages.size(); ++i) {
        auto& stage = group.Stages[i];
        for (const auto& view : stage.Views)
            if (!ResolveTextureView(execution, view.Texture, view.Request, true)) return false;
        auto& inputs = stage.Inputs;
        for (const auto& ref : layout.Subpasses[i].Inputs) {
            if (ref.Attachment == VK_ATTACHMENT_UNUSED) {
                inputs.emplace_back(nullptr);
                continue;
            }
            const auto& attachment = group.Attachments[ref.Attachment];
            const auto view = attachment.View.Get()->GetDesc();
            auto range = attachment.Range;
            range.Aspects = ref.Aspects;
            const gpu::TextureViewDescriptor descriptor{view.Target, view.Dim, view.Format, range, gpu::TextureViewUsage::UNKNOWN};
            auto input = execution.ResolveView(attachment.Texture, {descriptor, gpu::vulkan::InputViewLayoutVulkan(ref)}, true);
            if (!input) return false;
            inputs.push_back(input);
        }
    }
    return true;
}
}  // namespace
#endif

static bool OwnsPass(const RDGData& data, RDGPassHandle handle) noexcept {
    return handle.Graph.Get() == &data && handle.Generation == data.Generation && handle.Index < data.Passes.size();
}

void RDGBuilder::AddOrderDependency(RDGPassHandle before, RDGPassHandle after) {
    RequireOpen(_data);
    if (!OwnsPass(_data, before) || !OwnsPass(_data, after) || before.Index >= after.Index) {
        Fail(_data, "order dependency must connect two declared passes in forward order");
        return;
    }
    auto& deps = _data.Passes[after.Index].OrderDependencies;
    if (std::find(deps.begin(), deps.end(), before.Index) == deps.end()) deps.push_back(before.Index);
}

void RDGBuilder::AddOrderBarrier(RDGPassHandle barrier) {
    RequireOpen(_data);
    if (!OwnsPass(_data, barrier) || std::any_of(_data.Passes.begin() + barrier.Index + 1, _data.Passes.end(), [&](const auto& pass) {
            return IsUpload(pass) || !User(_data, pass).Snapshot;
        })) {
        Fail(_data, "order barrier must be the latest declared pass");
        return;
    }
    if (_data.Passes[barrier.Index].OrderBarrier) {
        Fail(_data, "duplicate order barrier");
        return;
    }
    _data.Passes[barrier.Index].OrderBarrier = true;
}

namespace {

bool ValidateImportSync(RDGData& data) {
    if (data.ImportSync.empty()) return true;
    std::pmr::vector<gpu::FenceSignalDescriptor> signals{data.Signals, &data.ScratchResource};
    std::pmr::set<gpu::VulkanBinarySemaphore*> binary{&data.ScratchResource};
    for (const auto& sync : data.ImportSync) {
        if (sync.Wait && !sync.Wait->Target) Fail(data, "missing resource wait fence");
        if (sync.Signal && !MergeSignal(signals, sync.Signal->Target, sync.Signal->Value)) Fail(data, "invalid or conflicting resource fence signal");
        for (const auto object : {sync.Acquire, sync.Present}) {
            if (object && !binary.insert(object.Get()).second) Fail(data, "swapchain synchronization object used more than once");
        }
    }
    return !data.Failed;
}

void PrepareSubmitSync(RDGExecution& execution) {
    auto& data = execution.Data;
    for (const auto& sync : data.ImportSync) {
        if (!(sync.Texture ? data.Textures[sync.Index].Alive : data.Buffers[sync.Index].Alive)) continue;
        if (sync.Wait) {
            const bool acquireOwnership = sync.Texture ? data.Textures[sync.Index].Ownership.Acquire : data.Buffers[sync.Index].Ownership.Acquire;
            const auto stages = sync.FirstStages && !acquireOwnership ? sync.FirstStages : gpu::PipelineStages{gpu::PipelineStage::AllCommands};
            MergeWait(data.Waits, sync.Wait->Target, sync.Wait->Value, stages);
        }
        if (sync.Signal) MergeSignal(data.Signals, sync.Signal->Target, sync.Signal->Value);
        if (sync.Acquire) execution.AcquireWaits.push_back({sync.Acquire.Get(), sync.FirstStages ? sync.FirstStages : gpu::PipelineStages{gpu::PipelineStage::AllCommands}});
        if (sync.Present) execution.PresentSignals.push_back(sync.Present.Get());
    }
}

}  // namespace

Nullable<CompiledRDG*> RDGBuilder::Compile() {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile");
    RADRAY_PROFILE_PLOT("RadRay.RDG.DeclaredPasses", static_cast<int64_t>(_data.Passes.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.DeclaredTextures", static_cast<int64_t>(_data.Textures.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.DeclaredBuffers", static_cast<int64_t>(_data.Buffers.size()));
    RequireOpen(_data);
#ifdef RADRAY_ENABLE_VULKAN
    if (!_data.Failed) {
        for (uint32_t index = 0; index < _data.Passes.size(); ++index) {
            if (_data.Passes[index].Kind == RDGPassKind::VulkanRenderPass) CompileVulkanPass(_data, index);
            if (_data.Failed) break;
        }
    }
#endif
    _data.Sealed = true;
    if (_data.Failed || !ValidateImportSync(_data)) return nullptr;
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile.ValidateResources");
        for (auto& resource : _data.Textures) {
            const auto& d = resource.Desc;
            resource.CellOffset = _data.TextureCells;
            const auto count = TextureSubresourceCount(d);
            if (!count || count > std::numeric_limits<uint32_t>::max() - _data.TextureCells) {
                Fail(_data, "invalid number of texture subresources");
                return nullptr;
            }
            _data.TextureCells += count;
#ifdef RADRAY_ENABLE_VULKAN
            if (!ValidateNativeImport(_data, resource)) Fail(_data, "invalid Vulkan state, usage, ownership, or aspect handoff");
#endif
            for (const auto& cell : resource.InitialCells) {
                if (!ValidImportedCell(d, cell)) Fail(_data, "incompatible imported texture subresource state");
            }
            if (resource.InitialCells.size() > 1 && UsesCoupledDepthStencilLayouts(_data, d)) {
                for (size_t i = 0; i < count / 2; ++i) {
                    const auto& depth = resource.InitialCells[i];
                    const auto& stencil = resource.InitialCells[i + count / 2];
                    if (depth.State != stencil.State || depth.Stages != stencil.Stages) Fail(_data, "coupled depth/stencil aspects require one physical state");
                }
            }
            if (!d.Width || !d.Height || !d.DepthOrArraySize || !d.MipLevels || !d.SampleCount || d.Dim == gpu::TextureDimension::UNKNOWN || d.Format == gpu::TextureFormat::UNKNOWN ||
                (resource.Imported && (!ValidTextureState(d, resource.InitialState) || (resource.FinalState && !ValidTextureState(d, *resource.FinalState))))) Fail(_data, "invalid texture descriptor or boundary state");
        }
        for (const auto& resource : _data.Buffers) {
            if (!resource.Imported && (!gpu::IsBufferMemoryUsageValid(resource.Desc) ||
                (resource.Dynamic && (!resource.Alignment || !(resource.Desc.Usage & ~gpu::BufferUses{gpu::BufferUse::MapWrite}))))) Fail(_data, "invalid transient buffer usage or alignment");
            if ((!resource.Desc.Size && !resource.Dynamic) || (_data.Constraints.MaxBufferSize && resource.Desc.Size > _data.Constraints.MaxBufferSize && !resource.Dynamic) || (resource.Imported && (!ValidBufferState(resource.Desc, resource.InitialState) || (resource.FinalState && !ValidBufferState(resource.Desc, *resource.FinalState))))) Fail(_data, "invalid buffer descriptor or boundary state");
        }
    }
    struct CellDependency {
        std::optional<uint32_t> LastWriter{};
        std::pmr::vector<uint32_t> Readers;
        bool Defined{};
    };
    std::pmr::vector<CellDependency> cells{&_data.ScratchResource};
    cells.reserve(_data.TextureCells);
    for (const auto& texture : _data.Textures) {
        for (size_t cell = 0; cell < TextureSubresourceCount(texture.Desc); ++cell) {
            const bool defined =
#ifdef RADRAY_ENABLE_VULKAN
                !texture.NativeInitial.empty() ? texture.NativeInitial[cell].Defined :
#endif
                texture.InitialCells.empty() ? texture.Imported && texture.InitialState != gpu::TextureState::Undefined
                                             : texture.InitialCells[texture.InitialCells.size() == 1 ? 0 : cell].Defined;
            cells.push_back({{}, std::pmr::vector<uint32_t>{&_data.ScratchResource}, defined});
        }
    }
    std::pmr::vector<uint32_t> declarationOrder{&_data.ScratchResource};
    declarationOrder.reserve(_data.Passes.size());
    for (uint32_t i = 0; i < _data.Passes.size(); ++i) {
        const auto& pass = _data.Passes[i];
        if (!IsUpload(pass)) {
            const auto& user = User(_data, pass);
            if (user.Snapshot) continue;
            for (const auto& binding : user.LocalInputs) {
                if (binding.CopyPass) {
                    auto& copy = _data.Passes[*binding.CopyPass];
                    copy.OrderDependencies.insert(copy.OrderDependencies.end(), pass.OrderDependencies.begin(), pass.OrderDependencies.end());
                    declarationOrder.push_back(*binding.CopyPass);
                }
            }
        }
        declarationOrder.push_back(i);
    }
    std::pmr::vector<bool> gpuAccessed(_data.Buffers.size(), false, &_data.ScratchResource);
    std::pmr::vector<std::pmr::vector<std::pair<uint64_t, uint64_t>>> hostRanges(_data.Buffers.size(), &_data.ScratchResource);
    std::pmr::vector<uint32_t> seenData(_data.Passes.size(), std::numeric_limits<uint32_t>::max(), &_data.ScratchResource);
    std::pmr::vector<uint32_t> seenOrder(_data.Passes.size(), std::numeric_limits<uint32_t>::max(), &_data.ScratchResource);
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile.Dependencies");
        for (const uint32_t index : declarationOrder) {
            auto& pass = _data.Passes[index];
            const auto addEdge = [index](auto& dependencies, auto& seen, uint32_t predecessor) {
                if (seen[predecessor] == index) return;
                seen[predecessor] = index;
                dependencies.push_back(predecessor);
            };
            if (pass.Kind == RDGPassKind::Raster) std::sort(User(_data, pass).Colors.begin(), User(_data, pass).Colors.end(), [](const auto& a, const auto& b) { return a.Slot < b.Slot; });
            ValidateAttachments(_data, pass);
            for (const auto& access : Accesses(_data, pass)) {
                if (_data.Options.FullValidation && !ValidAccess(_data, pass, access)) Fail(_data, radray::format("pass '{}': {}#{} state {} is incompatible with usage, access mode or pass kind", PassName(_data, pass), access.Texture ? "texture" : "buffer", access.Index, access.State));
                if (!access.Texture && _data.Buffers[access.Index].Desc.Usage.HasFlag(gpu::BufferUse::MapWrite) &&
                    access.Write && pass.Kind != RDGPassKind::HostWrite) Fail(_data, "Upload buffers only accept Prepare writes");
                auto& lastWriter = access.Texture ? cells[AccessIndex(_data, access)].LastWriter : _data.Buffers[access.Index].LastWriter;
                const bool imported = access.Texture ? bool(_data.Textures[access.Index].Imported) : bool(_data.Buffers[access.Index].Imported);
                const bool undefined = access.Texture ? _data.Textures[access.Index].InitialState == gpu::TextureState::Undefined : _data.Buffers[access.Index].InitialState == gpu::BufferState::Undefined;
                if (access.Read && (access.Texture ? !cells[AccessIndex(_data, access)].Defined : !lastWriter && (!imported || undefined))) Fail(_data, "resource read before initialization");
                if (access.Texture && access.Write) {
                    auto& defined = cells[AccessIndex(_data, access)].Defined;
                    defined = IsDefinedAfter(_data, pass, access, defined);
                }
                auto& readers = access.Texture ? cells[AccessIndex(_data, access)].Readers : _data.Buffers[access.Index].Readers;
                if ((access.Read || access.Preserve) && lastWriter) addEdge(pass.DataDependencies, seenData, *lastWriter);
                if (access.Write) {
                    if (!access.Read && !access.Preserve && lastWriter) addEdge(pass.OrderDependencies, seenOrder, *lastWriter);
                    for (const auto reader : readers) addEdge(pass.OrderDependencies, seenOrder, reader);
                    lastWriter = index;
                    readers.clear();
                } else if (access.Read) {
                    readers.push_back(index);
                }
                if (!access.Texture && _data.Buffers[access.Index].Desc.Usage.HasFlag(gpu::BufferUse::MapWrite)) {
                    if (pass.Kind == RDGPassKind::HostWrite) {
                        if (gpuAccessed[access.Index]) Fail(_data, "direct upload must precede GPU access");
                        hostRanges[access.Index].emplace_back(Upload(_data, pass).UploadOffset, Upload(_data, pass).UploadOffset + Upload(_data, pass).Source.GetMaxSize());
                    } else {
                        gpuAccessed[access.Index] = true;
                    }
                }
            }
        }
    }
    for (auto& ranges : hostRanges) {
        std::sort(ranges.begin(), ranges.end());
        for (size_t i = 1; i < ranges.size(); ++i) {
            if (ranges[i].first < ranges[i - 1].second) Fail(_data, "overlapping direct upload ranges");
        }
    }
    if (_data.Failed) return nullptr;
    std::pmr::vector<uint32_t> pending{&_data.ScratchResource};
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile.Cull");
        for (uint32_t i = 0; i < _data.Passes.size(); ++i) {
            if (_data.Passes[i].NeverCull) pending.push_back(i);
        }
        const auto roots = [&](auto& resources) {
            for (auto& resource : resources) {
                if (!resource.Output) continue;
                resource.Alive = true;
                if (resource.LastWriter)
                    pending.push_back(*resource.LastWriter);
                else if (!resource.Imported)
                    Fail(_data, "transient output has no writer");
            }
        };
        for (auto& resource : _data.Textures) {
            if (!resource.Output) continue;
            bool produced = false;
            resource.Alive = true;
            for (const auto& cell : std::span{cells}.subspan(resource.CellOffset, TextureSubresourceCount(resource.Desc))) {
                if (cell.LastWriter) {
                    pending.push_back(*cell.LastWriter);
                    produced = true;
                }
            }
            if (!produced && !resource.Imported) Fail(_data, "transient texture output has no writer");
        }
        roots(_data.Buffers);
        if (_data.Failed) return nullptr;
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            auto& pass = _data.Passes[index];
            if (pass.Alive) continue;
            pass.Alive = true;
            pending.insert(pending.end(), pass.DataDependencies.begin(), pass.DataDependencies.end());
        }
        for (const auto& pass : _data.Passes) {
            if (!pass.Alive) continue;
            for (const auto& access : Accesses(_data, pass)) {
                if (access.Texture)
                    _data.Textures[access.Index].Alive = true;
                else
                    _data.Buffers[access.Index].Alive = true;
            }
            if (IsUpload(pass)) continue;
            if (const auto& snapshot = User(_data, pass).Snapshot) {
                auto& source = _data.Textures[snapshot->Source.Index];
#ifdef RADRAY_ENABLE_VULKAN
                if (source.ExtraUsage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) {
                    Fail(_data, "a live snapshot requires a non-transient Vulkan source");
                    return nullptr;
                }
#endif
                if (!source.Imported) source.Desc.Usage |= gpu::TextureUse::CopySource;
            }
            for (const auto meshPass : User(_data, pass).MeshPasses) {
                if (std::find(_data.AliveMeshPasses.begin(), _data.AliveMeshPasses.end(), meshPass) == _data.AliveMeshPasses.end()) _data.AliveMeshPasses.push_back(meshPass);
            }
        }
    }
    std::optional<uint32_t> lastBarrier;
    std::pmr::vector<uint32_t> interval{&_data.ScratchResource};
    for (const auto i : declarationOrder) {
        auto& pass = _data.Passes[i];
        if (!pass.Alive) continue;
        if (pass.OrderBarrier) {
            if (interval.empty() && lastBarrier) pass.OrderDependencies.push_back(*lastBarrier);
            pass.OrderDependencies.insert(pass.OrderDependencies.end(), interval.begin(), interval.end());
            interval.clear();
            lastBarrier = i;
        } else {
            if (lastBarrier) pass.OrderDependencies.push_back(*lastBarrier);
            interval.push_back(i);
        }
    }
    if (!SchedulePasses(_data)) return nullptr;
#ifdef RADRAY_ENABLE_VULKAN
    if (!ValidateVulkanHandoff(_data)) return nullptr;
#endif
    RADRAY_PROFILE_PLOT("RadRay.RDG.AlivePasses", static_cast<int64_t>(_data.ScheduledPasses.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.ExecutionGroups", static_cast<int64_t>(_data.Groups.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.AliveMeshPasses", static_cast<int64_t>(_data.AliveMeshPasses.size()));
    return _slot.Emplace<CompiledRDG>(_data);
}

CompiledRDG::CompiledRDG(detail::RDGData& data) noexcept : _data(data) {}
void CompiledRDG::ExecutionDeleter::operator()(detail::RDGExecution* execution) const noexcept {
    std::pmr::polymorphic_allocator<>{&execution->Data.MemoryResource}.delete_object(execution);
}
CompiledRDG::~CompiledRDG() noexcept {
    // 参数组先于帧内视图解除引用；底层 owner 由 RDGData 最后释放。
    for (auto& pass : _data.UserPasses) pass.Callback.Reset();
}
std::span<const MeshPassId> CompiledRDG::GetAliveMeshPasses() const noexcept { return _data.AliveMeshPasses; }

bool CompiledRDG::Prepare(FrameSlot& slot, RDGTransientResourcePool& pool, StagingBufferPool& staging, DynamicBufferArena& dynamic) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Prepare");
    if (_prepareAttempted) return false;
    _prepareAttempted = true;
    if (&slot.GetMemoryResource() != &_data.MemoryResource) return false;
    _execution.reset(std::pmr::polymorphic_allocator<>{&_data.MemoryResource}.new_object<RDGExecution>(RDGExecution{_data, slot, pool, staging, dynamic}));
    auto& execution = *_execution;
    const auto& constraints = _data.Constraints;
    RDGUploadPrepareContext layout{slot, _data.AliveMeshPasses};
    size_t aliveUploads = 0;
    for (const auto index : _data.ScheduledPasses) aliveUploads += IsUpload(_data.Passes[index]);
    execution.PreparedUploads.reserve(aliveUploads);
    std::pmr::vector<uint64_t> sizes{&_data.ScratchResource};
    sizes.reserve(_data.Buffers.size());
    for (const auto& buffer : _data.Buffers) sizes.push_back(buffer.Desc.Size);
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.PrepareLayout");
        for (const auto index : _data.ScheduledPasses) {
            auto& pass = _data.Passes[index];
            if (pass.Kind != RDGPassKind::Upload && pass.Kind != RDGPassKind::HostWrite) continue;
            pass.PreparedUpload = static_cast<uint32_t>(execution.PreparedUploads.size());
            execution.PreparedUploads.push_back({.Barriers = std::pmr::vector<gpu::ResourceBarrierDescriptor>{&_data.MemoryResource}});
            const auto& upload = Upload(_data, pass);
            Prepared(execution, pass).ActualSize = Upload(_data, pass).Source.PrepareLayout(layout);
            if (Prepared(execution, pass).ActualSize > upload.Source.GetMaxSize()) return false;
            if (!upload.ScatterRanges.empty()) {
                const auto actual = Prepared(execution, pass).ActualSize;
                if (actual != upload.TotalBytes && actual != 0) return false;
                if (!actual) {
                    for (const auto& dstAccess : upload.ScatterAccesses) {
                        const auto& resource = _data.Buffers[dstAccess.Index];
                        if (!resource.Imported || resource.InitialState == gpu::BufferState::Undefined) return false;
                    }
                }
                const uint64_t alignment = std::max(uint64_t{1}, constraints.BufferCopyAlignment);
                for (const auto& item : upload.ScatterRanges) {
                    const auto bufSize = sizes[item.BufferIndex];
                    if (item.Range.Offset % alignment || item.Range.Offset > bufSize || item.Range.Size > bufSize - item.Range.Offset) return false;
                }
                continue;
            }
            const auto& access = Accesses(_data, pass).front();
            if (access.Texture) {
                if (Prepared(execution, pass).ActualSize != upload.Source.GetMaxSize()) return false;
                // 来源覆盖量包含行 padding；实际有效量只计算像素。
                const auto& region = upload.Region;
                const auto block = gpu::GetTextureFormatBlockInfo(_data.Textures[access.Index].Desc.Format);
                Prepared(execution, pass).ActualSize = uint64_t{block.Columns(region.Width)} * block.Rows(region.Height) * region.Depth * block.BytesPerBlock;
            }
            if (!access.Texture) {
                const auto& resource = _data.Buffers[access.Index];
                if (resource.Dynamic)
                    sizes[access.Index] = Prepared(execution, pass).ActualSize;
                else if (!Prepared(execution, pass).ActualSize && (!resource.Imported || resource.InitialState == gpu::BufferState::Undefined))
                    return false;
                if (upload.UploadOffset > sizes[access.Index] || Prepared(execution, pass).ActualSize > sizes[access.Index] - upload.UploadOffset) return false;
                if (pass.Kind == RDGPassKind::Upload && upload.UploadOffset % std::max(uint64_t{1}, constraints.BufferCopyAlignment)) return false;
            }
        }
    }
    execution.States.Initialize();
    execution.Slices.resize(_data.Buffers.size());
    std::pmr::vector<UploadAllocation> direct(_data.Buffers.size(), &_data.ScratchResource);
    std::pmr::vector<gpu::BufferStates> reads(_data.Buffers.size(), &_data.ScratchResource);
    std::pmr::vector<uint32_t> uploadCounts(_data.TextureCells + _data.Buffers.size(), 0, &_data.ScratchResource);
    for (const auto index : _data.ScheduledPasses) {
        for (const auto& access : Accesses(_data, _data.Passes[index])) {
            if (!access.Texture && !access.Write) reads[access.Index] |= gpu::BufferStates{access.State};
            if (_data.Passes[index].Kind == RDGPassKind::Upload) ++uploadCounts[AccessIndex(_data, access)];
        }
    }
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.AcquireResources");
        for (size_t i = 0; i < _data.Textures.size(); ++i) {
            auto& resource = _data.Textures[i];
            if (!resource.Alive) continue;
            const auto allocation = resource.Imported ? RDGTransientTextureAllocation{resource.Imported, resource.InitialState, resource.InitialCells} : pool._impl->AcquireTexture(resource.Desc, &resource);
            if (!allocation.Texture) return false;
            execution.States.BindTexture(static_cast<uint32_t>(i), allocation.Texture.Get(), allocation.LastState, allocation.Subresources);
        }
        for (size_t i = 0; i < _data.Buffers.size(); ++i) {
            const auto& resource = _data.Buffers[i];
            if (!resource.Alive || !sizes[i]) continue;
            if (resource.Dynamic) {
                const auto usage = resource.Desc.Usage;
                const auto resolvedReads = reads[i] ? reads[i] : BufferReads(usage);
                const bool stagingOnly = IsStagingOnly(usage);
                const auto allocation = stagingOnly
                                            ? AllocateStagingBuffer(staging, constraints, sizes[i], resource.Alignment)
                                            : AllocateBuffer(dynamic, constraints, sizes[i], usage, resource.Alignment, resolvedReads, resource.Residency);
                if (!allocation) return false;
                direct[i] = *allocation;
                execution.Slices[i] = {allocation->Buffer, allocation->Offset, sizes[i]};
                execution.States.BindBuffer(static_cast<uint32_t>(i), allocation->Buffer.Get(), resolvedReads);
            } else {
                const auto allocation = resource.Imported ? RDGTransientBufferAllocation{resource.Imported, resource.InitialState} : pool.AcquireBuffer(resource.Desc);
                if (!allocation.Buffer) return false;
                execution.States.BindBuffer(static_cast<uint32_t>(i), allocation.Buffer.Get(), allocation.LastState);
                execution.Slices[i] = {allocation.Buffer, 0, sizes[i]};
            }
        }
    }
    // 所有视图在用户 Prepare 之前物化，Record 只查准备表。
    for (const auto index : _data.ScheduledPasses) {
        auto& pass = _data.Passes[index];
        execution.Pass = &pass;
        for (const auto& access : Accesses(_data, pass)) {
            if (pass.Kind == RDGPassKind::VulkanRenderPass || !access.Texture || access.Cell != 0 || (access.Local && !access.WholeShaderView)) continue;
            const auto state = access.WholeShaderView ? gpu::TextureState::ShaderRead : static_cast<gpu::TextureState>(access.State);
            if (state != gpu::TextureState::ShaderRead && state != gpu::TextureState::UnorderedAccess) continue;
            const auto usage = state == gpu::TextureState::ShaderRead ? gpu::TextureViewUsage::Resource : gpu::TextureViewUsage::UnorderedAccess;
            if (!ResolveTextureView(execution, {access.Index}, DefaultViewRequest(usage), true)) return false;
        }
#ifdef RADRAY_ENABLE_VULKAN
        if (pass.Kind == RDGPassKind::VulkanRenderPass && !PrepareVulkanPass(execution, User(_data, pass))) return false;
#endif
        if (pass.Kind == RDGPassKind::Raster) {
            const auto& raster = User(_data, pass);
            for (const auto& binding : raster.LocalInputs)
                if (!ResolveTextureView(execution, binding.Input, binding.View, true)) return false;
            for (const auto& color : raster.Colors) {
                if (!ResolveAttachmentView(execution, color, gpu::TextureViewUsage::RenderTarget, true)) return false;
            }
            if (raster.Depth && !ResolveAttachmentView(execution, *raster.Depth, DepthUsage(raster.Depth->State), true)) return false;
        }
    }
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.FillUploads");
        for (const auto index : _data.ScheduledPasses) {
            auto& pass = _data.Passes[index];
            if (pass.Kind != RDGPassKind::Upload && pass.Kind != RDGPassKind::HostWrite) continue;
            const auto& access = Accesses(_data, pass).front();
            RADRAY_PROFILE_PLOT("RadRay.RDG.UploadBytes", static_cast<int64_t>(Prepared(execution, pass).ActualSize));
            if (!Prepared(execution, pass).ActualSize) {
                Upload(_data, pass).Source.ReleaseSource();
                continue;
            }
            uint64_t mappedSize = Prepared(execution, pass).ActualSize, rowBytes = 0;
            uint32_t rows = 1, depth = 1;
            if (access.Texture) {
                const auto block = gpu::GetTextureFormatBlockInfo(_data.Textures[access.Index].Desc.Format);
                const auto& region = Upload(_data, pass).Region;
                rowBytes = uint64_t{block.Columns(region.Width)} * block.BytesPerBlock;
                rows = block.Rows(region.Height);
                depth = region.Depth;
                const auto pitchAlignment = MergeAlignment(constraints.TexturePitchAlignment, block.BytesPerBlock);
                const auto placement = MergeAlignment(constraints.TexturePlacementAlignment, block.BytesPerBlock);
                if (!pitchAlignment || !placement) return false;
                const auto pitch = AlignBytes(rowBytes, *pitchAlignment);
                const uint64_t lastRow = uint64_t{rows} * depth - 1;
                if (!pitch || *pitch > std::numeric_limits<uint32_t>::max() || lastRow > (std::numeric_limits<uint64_t>::max() - rowBytes) / *pitch) return false;
                Prepared(execution, pass).StagingPitch = static_cast<uint32_t>(*pitch);
                mappedSize = *pitch * lastRow + rowBytes;
                if (constraints.MaxBufferSize && mappedSize > constraints.MaxBufferSize) return false;
                const auto allocation = staging.Allocate(mappedSize, *placement);
                if (!allocation) return false;
                Prepared(execution, pass).Staging = *allocation;
            } else if (pass.Kind == RDGPassKind::Upload) {
                const auto allocation = AllocateStagingBuffer(staging, constraints, mappedSize, 1);
                if (!allocation) return false;
                Prepared(execution, pass).Staging = *allocation;
            } else if (direct[access.Index].Buffer) {
                Prepared(execution, pass).Staging = direct[access.Index];
                Prepared(execution, pass).Staging.Offset += Upload(_data, pass).UploadOffset;
                Prepared(execution, pass).Staging.Data = Prepared(execution, pass).Staging.Data.Get() + Upload(_data, pass).UploadOffset;
                Prepared(execution, pass).Staging.Size = mappedSize;
            } else {
                auto& physical = execution.States.GetBuffer(access.Index);
                const auto persistent = _data.Buffers[access.Index].Persistent;
                auto* mapped = persistent ? persistent->GetMappedData().Get() : static_cast<byte*>(physical.Resource->GetMappedData().Get());
                if (!mapped) return false;
                Prepared(execution, pass).Staging = {physical.Resource, mapped + Upload(_data, pass).UploadOffset, Upload(_data, pass).UploadOffset, mappedSize, mappedSize};
            }
            RDGUploadWriteContext write{{Prepared(execution, pass).Staging.Data.Get(), static_cast<size_t>(mappedSize)}, Prepared(execution, pass).ActualSize, Prepared(execution, pass).StagingPitch, rowBytes, rows, depth};
            const bool written = Upload(_data, pass).Source.Write(write, Upload(_data, pass).SourceRowPitch, Upload(_data, pass).SourceRowsPerImage);
            if (pass.Kind == RDGPassKind::HostWrite && _data.Buffers[access.Index].Imported) {
                auto& physical = execution.States.GetBuffer(access.Index);
                const auto persistent = _data.Buffers[access.Index].Persistent;
                const gpu::BufferRange range{Upload(_data, pass).UploadOffset, mappedSize};
                if (written && !(persistent ? persistent->FlushMappedRange(range) : physical.Resource->FlushMappedRange(range))) return false;
                execution.States.PrepareHostWrite(access.Index);
            }
            Prepared(execution, pass).Staging.Data = nullptr;
            Upload(_data, pass).Source.ReleaseSource();
            if (!written) return false;
        }
    }
    for (const auto index : _data.ScheduledPasses) {
        auto& pass = _data.Passes[index];
        execution.Pass = &pass;
#ifdef RADRAY_ENABLE_VULKAN
        if (pass.Kind == RDGPassKind::VulkanRenderPass) {
            RDGPrepareContext context{execution};
            for (auto& stage : User(_data, pass).Vulkan.Get()->Stages) {
                execution.Stage = &stage;
                if (!stage.Prepare(stage.Callback, context)) return false;
            }
            execution.Stage = nullptr;
        }
#endif
        if (!IsUpload(pass) && User(_data, pass).Prepare) {
            RADRAY_PROFILE_SCOPE_N("RadRay.RDG.PrepareBindings");
            RDGPrepareContext context{execution};
            if (!User(_data, pass).Prepare.Get()(User(_data, pass).Callback.Get(), context)) return false;
        }
    }
    if (!staging.Flush() || !dynamic.Flush()) return false;
    execution.States.PrepareBarriers(staging, dynamic, execution.PreparedUploads, uploadCounts);
    for (auto& group : _data.Groups) {
        if (group.Kind == RDGPassKind::Raster) {
            execution.Pass = &_data.Passes[group.Passes.front()];
            const auto& first = _data.Passes[group.Passes.front()];
            const auto& last = _data.Passes[group.Passes.back()];
            for (size_t i = 0; i < User(_data, first).Colors.size(); ++i) {
                const auto& a = User(_data, first).Colors[i];
                const auto view = ResolveAttachmentView(execution, a, gpu::TextureViewUsage::RenderTarget, false);
                if (!view) return false;
                group.Colors.push_back({view.Get(), a.Load, User(_data, last).Colors[i].Store, a.Clear});
            }
            if (User(_data, first).Depth) {
                const auto& a = *User(_data, first).Depth;
                const auto view = ResolveAttachmentView(execution, a, DepthUsage(a.State), false);
                if (!view) return false;
                group.Depth = {view.Get(), a.DepthLoad, User(_data, last).Depth->DepthStore, a.StencilLoad, User(_data, last).Depth->StencilStore, a.Clear};
            }
        }
    }
    execution.Pass = nullptr;
    PrepareSubmitSync(execution);
    _prepared = true;
    return true;
}

vector<string> CompiledRDG::GetRecordedPassNames() const {
    vector<string> result;
    for (const auto& group : _data.Groups)
        for (const auto index : group.Passes) {
#ifdef RADRAY_ENABLE_VULKAN
            if (group.Kind == RDGPassKind::VulkanRenderPass) {
                for (const auto& stage : User(_data, _data.Passes[index]).Vulkan.Get()->Stages) result.emplace_back(stage.Name);
                continue;
            }
#endif
            result.emplace_back(PassName(_data, _data.Passes[index]));
        }
    return result;
}

namespace {
// Each multiview timestamp reserves one query per active view. Only its
// first result is portable. Batch consecutive results into one copy.
template <class Emit>
uint64_t VisitTimestampRanges(const RDGData& data, Emit&& emit) noexcept {
    uint64_t first = 0, next = 2;
#ifdef RADRAY_ENABLE_VULKAN
    const auto append = [&](uint32_t width) {
        ++next;
        if (width > 1) {
            emit(first, next - first);
            next += width - 1;
            first = next;
        }
    };
#endif
    for (const auto& group : data.Groups) {
#ifdef RADRAY_ENABLE_VULKAN
        if (group.Kind == RDGPassKind::VulkanRenderPass) {
            const auto& stages = User(data, data.Passes[group.Passes.front()]).Vulkan.Get()->Layout->GetDesc().Subpasses;
            for (size_t i = 0; i < stages.size(); ++i) {
                // The first and last timestamps are outside the render pass.
                const auto width = stages[i].GetTimestampQueryWidth();
                append(i ? width : 1u);
                append(i + 1 < stages.size() ? width : 1u);
            }
            continue;
        }
#endif
        next += 2ull * group.Passes.size();
    }
    emit(first, next - first);
    return next;
}
}  // namespace

uint64_t CompiledRDG::GetTimestampQueryCount() const noexcept {
    return VisitTimestampRanges(_data, [](uint64_t, uint64_t) noexcept {});
}

bool CompiledRDG::ResolveTimestamps(gpu::CommandBuffer& command, gpu::QueryPool& queries, gpu::Buffer& destination) const noexcept {
    uint64_t results = 0;
    const auto count = VisitTimestampRanges(_data, [&](uint64_t, uint64_t size) noexcept { results += size; });
    if (!_recorded || _recordedQueries.Get() != &queries || !queries.IsValid() || !destination.IsValid() ||
        count > queries.GetCount() || results > destination.GetDesc().Size / sizeof(uint64_t)) return false;
    uint64_t offset = 0;
    VisitTimestampRanges(_data, [&](uint64_t first, uint64_t size) noexcept {
        command.ResolveQueryData({&queries, static_cast<uint32_t>(first), static_cast<uint32_t>(size), &destination, offset});
        offset += size * sizeof(uint64_t);
    });
    return true;
}

bool CompiledRDG::Record(gpu::CommandBuffer& command, Nullable<gpu::QueryPool*> passTimestamps) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Record");
    if (!_prepared || _recordAttempted) return false;
    if (passTimestamps && (!passTimestamps->IsValid() || passTimestamps->GetType() != gpu::QueryType::Timestamp ||
                           GetTimestampQueryCount() > passTimestamps->GetCount())) return false;
    _recordAttempted = true;
    auto& execution = *_execution;
    execution.Command = &command;
    uint32_t nextQuery = 2;
    const auto timestamp = [&](gpu::QueryPipelineStage stage, uint32_t width = 1) {
        if (!passTimestamps) return;
        command.WriteTimestamp({passTimestamps.Get(), stage, nextQuery});
        nextQuery += width;
    };
    if (!execution.States.GetBeginBarriers().empty()) command.ResourceBarrier(execution.States.GetBeginBarriers());
    for (const auto& group : _data.Groups) {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.RecordGroup");
        RADRAY_PROFILE_PLOT("RadRay.RDG.GroupBarriers", static_cast<int64_t>(group.Barriers.size()));
        timestamp(gpu::QueryPipelineStage::Top);
        const auto beginPass = [&](uint32_t index) {
            if (index != group.Passes.front()) timestamp(gpu::QueryPipelineStage::Top);
        };
        const auto endPass = [&](uint32_t index) {
            if (index != group.Passes.back()) timestamp(gpu::QueryPipelineStage::Bottom);
        };
#ifdef RADRAY_ENABLE_VULKAN
        for (const auto& barrier : execution.States.NativeGroupBarriers(group))
            if (!gpu::vulkan::TextureBarrierCommandVulkan(command, barrier)) return false;
#endif
        if (!group.Barriers.empty()) command.ResourceBarrier(group.Barriers);
        const auto& first = _data.Passes[group.Passes.front()];
        bool result = true;
        if (group.Kind == RDGPassKind::Upload || group.Kind == RDGPassKind::Copy) {
            command.PushDebugGroup(group.Kind == RDGPassKind::Upload ? "RDG UploadBatch" : PassName(_data, first));
            for (const auto index : group.Passes) {
                const auto& pass = _data.Passes[index];
                execution.Pass = &pass;
                RADRAY_PROFILE_SCOPE_DYN(PassName(_data, pass));
                beginPass(index);
                if (group.Kind == RDGPassKind::Copy) {
                    RDGCopyPassContext context{execution};
                    const auto& copy = User(_data, pass);
                    if (copy.Snapshot) {
                        const auto& snap = *copy.Snapshot;
                        auto& dst = context.Resolve(snap.Destination);
                        command.CopyTextureToTexture({.Destination = &dst, .Source = &context.Resolve(snap.Source), .SourceMipLevel = snap.Range.BaseMipLevel, .SourceArrayLayer = snap.Range.BaseArrayLayer, .Width = dst.GetDesc().Width, .Height = dst.GetDesc().Height});
                    } else
                        result = copy.CopyExecute.Get()(copy.Callback.Get(), context);
                } else if (Prepared(execution, pass).ActualSize) {
                    if (!Prepared(execution, pass).Barriers.empty()) command.ResourceBarrier(Prepared(execution, pass).Barriers);
                    const auto& upload = Upload(_data, pass);
                    if (!upload.ScatterRanges.empty()) {
                        uint64_t stagingOffset = Prepared(execution, pass).Staging.Offset;
                        auto* stagingBuffer = Prepared(execution, pass).Staging.Buffer.Get();
                        for (const auto& item : upload.ScatterRanges) {
                            const auto target = execution.Slices[item.BufferIndex];
                            command.CopyBufferToBuffer(target.Buffer.Get(), target.Offset + item.Range.Offset, stagingBuffer, stagingOffset, item.Range.Size);
                            stagingOffset += item.Range.Size;
                        }
                    } else {
                        const auto& access = Accesses(_data, pass).front();
                        if (access.Texture) {
                            const auto& r = upload.Region;
                            result = command.CopyBufferToTextureRegion({Prepared(execution, pass).Staging.Buffer.Get(), execution.States.GetTexture(access.Index).Resource.Get(), {Prepared(execution, pass).Staging.Offset, Prepared(execution, pass).StagingPitch, r}});
                        } else {
                            const auto target = execution.Slices[access.Index];
                            command.CopyBufferToBuffer(target.Buffer.Get(), target.Offset + upload.UploadOffset, Prepared(execution, pass).Staging.Buffer.Get(), Prepared(execution, pass).Staging.Offset, Prepared(execution, pass).ActualSize);
                        }
                    }
                }
                endPass(index);
                if (!result) break;
            }
            command.PopDebugGroup();
        } else if (group.Kind == RDGPassKind::Compute) {
            auto encoder = command.BeginComputePass();
            if (!encoder) return false;
            RDGComputePassContext context{execution, *encoder};
            for (const auto index : group.Passes) {
                const auto& pass = _data.Passes[index];
                execution.Pass = &pass;
                RADRAY_PROFILE_SCOPE_DYN(PassName(_data, pass));
                command.PushDebugGroup(PassName(_data, pass));
                beginPass(index);
                result = User(_data, pass).ComputeExecute.Get()(User(_data, pass).Callback.Get(), context);
                endPass(index);
                command.PopDebugGroup();
                if (!result) break;
            }
            command.EndComputePass(encoder.Release());
#ifdef RADRAY_ENABLE_VULKAN
        } else if (group.Kind == RDGPassKind::VulkanRenderPass) {
            auto& user = User(_data, first);
            const auto& native = *user.Vulkan.Get();
            const gpu::vulkan::RenderPassInstanceVulkan instance{native.ExecutionLayout, native.Bound};
            execution.Pass = &first;
            auto encoder = gpu::vulkan::BeginRenderPassVulkan(command, {.Width = user.Width, .Height = user.Height, .Layers = user.Layers, .RenderArea = user.RenderArea, .Name = user.Name, .AllowUavWrites = group.Uav}, instance);
            if (!encoder) return false;
            RDGRasterPassContext context{execution, *encoder};
            for (uint32_t i = 0; i < native.Stages.size(); ++i) {
                const auto width = passTimestamps ? native.Layout->GetDesc().Subpasses[i].GetTimestampQueryWidth() : 1u;
                if (i) {
                    if (!gpu::vulkan::NextSubpassVulkan(*encoder)) {
                        result = false;
                        break;
                    }
                    timestamp(gpu::QueryPipelineStage::Top, width);
                }
                const auto& stage = native.Stages[i];
                execution.Stage = &stage;
                RADRAY_PROFILE_SCOPE_DYN(stage.Name);
                command.PushDebugGroup(stage.Name);
                result = stage.Record(stage.Callback, context) && gpu::vulkan::IsSubpassValidVulkan(*encoder, i);
                command.PopDebugGroup();
                if (!result) break;
                if (i + 1 < native.Stages.size()) timestamp(gpu::QueryPipelineStage::Bottom, width);
            }
            execution.Stage = nullptr;
            command.EndRenderPass(encoder.Release());
#endif
        } else {
            const auto& raster = User(_data, first);
            auto encoder = command.BeginRenderPass({.Colors = group.Colors, .DepthStencil = group.Depth, .Width = raster.Width, .Height = raster.Height, .Layers = raster.Layers,
                                                    .RenderArea = raster.RenderArea, .Name = PassName(_data, first), .AllowUavWrites = group.Uav});
            if (!encoder) return false;
            RDGRasterPassContext context{execution, *encoder};
            for (const auto index : group.Passes) {
                const auto& pass = _data.Passes[index];
                execution.Pass = &pass;
                RADRAY_PROFILE_SCOPE_DYN(PassName(_data, pass));
                command.PushDebugGroup(PassName(_data, pass));
                beginPass(index);
                encoder->SetStencilReference(0);
                result = User(_data, pass).RasterExecute.Get()(User(_data, pass).Callback.Get(), context);
                endPass(index);
                command.PopDebugGroup();
                if (!result) break;
            }
            command.EndRenderPass(encoder.Release());
        }
        timestamp(gpu::QueryPipelineStage::Bottom);
        if (!result) return false;
    }
    RADRAY_PROFILE_PLOT("RadRay.RDG.FinalBarriers", static_cast<int64_t>(execution.States.GetFinalBarriers().size() + execution.States.GetReleaseBarriers().size()));
#ifdef RADRAY_ENABLE_VULKAN
    for (const auto& barrier : execution.States.GetNativeFinalBarriers())
        if (!gpu::vulkan::TextureBarrierCommandVulkan(command, barrier)) return false;
#endif
    if (!execution.States.GetFinalBarriers().empty()) command.ResourceBarrier(execution.States.GetFinalBarriers());
    if (!execution.States.GetReleaseBarriers().empty()) command.ResourceBarrier(execution.States.GetReleaseBarriers());
    _recordedQueries = passTimestamps;
    _recorded = true;
    return true;
}

RDGSubmitPlan::RDGSubmitPlan(FrameSlot& slot, const gpu::CommandQueueSubmitDescriptor& prepared, std::span<const RDGBackBufferImportDescriptor> imports)
    : _queueType(slot.GetQueue().GetQueueType()),
      _latencyFrameId(prepared.LatencyFrameId),
      _commands(prepared.CmdBuffers.begin(), prepared.CmdBuffers.end(), &slot.GetMemoryResource()),
      _waits(prepared.WaitFences.begin(), prepared.WaitFences.end(), &slot.GetMemoryResource()),
      _signals(prepared.SignalFences.begin(), prepared.SignalFences.end(), &slot.GetMemoryResource()),
      _acquire(prepared.VulkanWaitSemaphores), _present(prepared.VulkanSignalSemaphores), _imports(imports) {}

void RDGSubmitPlan::AddWaitFence(gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages) {
    if (!fence || !gpu::AreWaitStagesSupported(_queueType, dstStages)) RADRAY_ABORT("RDG: invalid submit-time wait");
    MergeWait(_waits, fence, value, dstStages);
}

void RDGSubmitPlan::AddSignalFence(gpu::Fence* fence, uint64_t value) {
    if (!MergeSignal(_signals, fence, value)) RADRAY_ABORT("RDG: invalid or conflicting submit-time signal");
}

std::span<const RDGBackBufferImportDescriptor> RDGSubmitPlan::GetBackBufferImports() const noexcept { return _imports; }

void RDGSubmitPlan::SetLatencyFrameId(uint64_t frameId) noexcept {
    _latencyFrameId = frameId ? std::optional{frameId} : std::nullopt;
}

gpu::CommandQueueSubmitDescriptor RDGSubmitPlan::Build() const noexcept {
    return {.CmdBuffers = _commands, .WaitFences = _waits, .SignalFences = _signals, .VulkanWaitSemaphores = _acquire, .VulkanSignalSemaphores = _present, .LatencyFrameId = _latencyFrameId};
}

RDGSubmitPlan CompiledRDG::CreateSubmitPlan(std::span<gpu::CommandBuffer* const> cmdBuffers) const {
    if (!_recorded || _committed) RADRAY_ABORT("RDG: create the submit plan after Record and before commit");
    return RDGSubmitPlan{_execution->Slot, {.CmdBuffers = cmdBuffers, .WaitFences = _data.Waits, .SignalFences = _data.Signals, .VulkanWaitSemaphores = _execution->AcquireWaits, .VulkanSignalSemaphores = _execution->PresentSignals}, _data.BackBufferImports};
}

void CompiledRDG::CommitSubmittedStates() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.CommitSubmittedStates");
    if (!_recorded || _committed) RADRAY_ABORT("RDG: commit requires successful Record and exactly one submission");
    _committed = true;
    auto& execution = *_execution;
    for (const auto& item : _data.BackBufferImports) {
        if (item.OnSubmitted) item.OnSubmitted.Get()(item.SubmissionContext, execution.Slot.GetIndex());
    }
    for (size_t i = 0; i < _data.Textures.size(); ++i) {
        auto& resource = _data.Textures[i];
        if (!resource.Alive) continue;
        const auto& physical = execution.States.GetTexture(static_cast<uint32_t >(i));
        const auto states = execution.States.TextureCells(static_cast<uint32_t>(i));
        if (resource.Published) resource.Published->Publish(states);
#ifdef RADRAY_ENABLE_VULKAN
        if (resource.NativeBoundary) {
            for (uint32_t cell = 0; cell < states.size(); ++cell)
                resource.NativeCurrent[cell] = execution.States.NativeState(static_cast<uint32_t>(i), cell);
            if (resource.NativePublished)
                std::ranges::copy(resource.NativeCurrent, resource.NativePublished->_states.begin());
        }
#endif
        if (!resource.Imported) execution.Pool._impl->CommitTextureState(physical.Resource.Get(), states, &resource);
    }
    for (size_t i = 0; i < _data.Buffers.size(); ++i) {
        auto& resource = _data.Buffers[i];
        if (!resource.Alive) continue;
        const auto& physical = execution.States.GetBuffer(static_cast<uint32_t >(i));
        if (resource.Persistent) resource.Persistent->CommitSubmittedState(physical.CurrentState);
        if (!resource.Imported && !resource.Dynamic) execution.Pool.CommitBufferState(physical.Resource.Get(), physical.CurrentState);
    }
    execution.Staging.CommitSubmittedStates();
    execution.Dynamic.CommitSubmittedStates();
}

Nullable<gpu::TextureView*> RDGPrepareContext::ResolvePixelLocal(RDGPixelLocalToken token) const noexcept {
    const auto& data = _execution.Data;
    if (token._graph.Get() != &data || token._generation != data.Generation || token._pass >= data.Passes.size() ||
        _execution.Pass.Get() != &data.Passes[token._pass]) return nullptr;
    const auto& inputs = User(data, data.Passes[token._pass]).LocalInputs;
    if (token._binding >= inputs.size()) return nullptr;
    const auto& binding = inputs[token._binding];
    return ResolveTextureView(_execution, binding.Input, binding.View, false);
}

RDGPrepareContext::RDGPrepareContext(detail::RDGExecution& execution) noexcept : _execution(execution) {}
#ifdef RADRAY_ENABLE_VULKAN
Nullable<gpu::TextureView*> RDGPrepareContext::ResolveInputAttachment(uint32_t slot) const noexcept {
    if (!_execution.Stage || slot >= _execution.Stage.Get()->Inputs.size()) return nullptr;
    return _execution.Stage.Get()->Inputs[slot];
}
Nullable<gpu::TextureView*> RDGRasterPassContext::ResolveInputAttachment(uint32_t slot) const noexcept {
    if (!_execution.Stage || slot >= _execution.Stage.Get()->Inputs.size()) return nullptr;
    return _execution.Stage.Get()->Inputs[slot];
}
#endif
FrameSlot& RDGPrepareContext::GetSlot() noexcept { return _execution.Slot; }
RDGBufferSlice RDGPrepareContext::ResolveBuffer(RDGBufferHandle handle) const noexcept { return radray::ResolveBuffer(_execution, handle); }
gpu::Texture& RDGPrepareContext::Resolve(RDGTextureHandle handle) const noexcept { return ResolveTexture(_execution, handle); }
Nullable<gpu::TextureView*> RDGPrepareContext::ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept { return ResolveTextureView(_execution, handle, usage); }
Nullable<gpu::TextureView*> RDGPrepareContext::ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept { return ResolveTextureView(_execution, handle, view, true); }

Nullable<gpu::TextureView*> RDGRasterPassContext::ResolvePixelLocal(RDGPixelLocalToken token) const noexcept {
    const auto& data = _execution.Data;
    if (token._graph.Get() != &data || token._generation != data.Generation || token._pass >= data.Passes.size() ||
        _execution.Pass.Get() != &data.Passes[token._pass]) return nullptr;
    const auto& inputs = User(data, data.Passes[token._pass]).LocalInputs;
    if (token._binding >= inputs.size()) return nullptr;
    const auto& binding = inputs[token._binding];
    return ResolveTextureView(_execution, binding.Input, binding.View, false);
}

RDGRasterPassContext::RDGRasterPassContext(detail::RDGExecution& execution, gpu::GraphicsCommandEncoder& encoder) noexcept : _execution(execution), _encoder(encoder) {}
gpu::GraphicsCommandEncoder& RDGRasterPassContext::GetEncoder() noexcept { return _encoder; }
RDGComputePassContext::RDGComputePassContext(detail::RDGExecution& execution, gpu::ComputeCommandEncoder& encoder) noexcept : _execution(execution), _encoder(encoder) {}
gpu::ComputeCommandEncoder& RDGComputePassContext::GetEncoder() noexcept { return _encoder; }
RDGCopyPassContext::RDGCopyPassContext(detail::RDGExecution& execution) noexcept : _execution(execution) {}
gpu::CommandBuffer& RDGCopyPassContext::GetCommandBuffer() noexcept { return *_execution.Command; }
uint64_t RDGRasterPassContext::GetFrameId() const noexcept { return _execution.Slot.GetFrameId(); }
uint32_t RDGRasterPassContext::GetSlotIndex() const noexcept { return _execution.Slot.GetIndex(); }
std::span<const VisibleMeshDrawCommand> RDGRasterPassContext::GetVisibleCommands(MeshPassId pass) const noexcept { return std::as_const(_execution.Slot).GetPassDrawList(pass).VisibleCommands; }
gpu::Texture& RDGRasterPassContext::Resolve(RDGTextureHandle handle) const noexcept { return ResolveTexture(_execution, handle); }
RDGBufferSlice RDGRasterPassContext::ResolveBuffer(RDGBufferHandle handle) const noexcept { return radray::ResolveBuffer(_execution, handle); }
Nullable<gpu::TextureView*> RDGRasterPassContext::ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept { return ResolveTextureView(_execution, handle, usage); }
Nullable<gpu::TextureView*> RDGRasterPassContext::ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept { return ResolveTextureView(_execution, handle, view, false); }
uint64_t RDGComputePassContext::GetFrameId() const noexcept { return _execution.Slot.GetFrameId(); }
uint32_t RDGComputePassContext::GetSlotIndex() const noexcept { return _execution.Slot.GetIndex(); }
std::span<const VisibleMeshDrawCommand> RDGComputePassContext::GetVisibleCommands(MeshPassId pass) const noexcept { return std::as_const(_execution.Slot).GetPassDrawList(pass).VisibleCommands; }
gpu::Texture& RDGComputePassContext::Resolve(RDGTextureHandle handle) const noexcept { return ResolveTexture(_execution, handle); }
RDGBufferSlice RDGComputePassContext::ResolveBuffer(RDGBufferHandle handle) const noexcept { return radray::ResolveBuffer(_execution, handle); }
Nullable<gpu::TextureView*> RDGComputePassContext::ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept { return ResolveTextureView(_execution, handle, usage); }
Nullable<gpu::TextureView*> RDGComputePassContext::ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept { return ResolveTextureView(_execution, handle, view, false); }
uint64_t RDGCopyPassContext::GetFrameId() const noexcept { return _execution.Slot.GetFrameId(); }
uint32_t RDGCopyPassContext::GetSlotIndex() const noexcept { return _execution.Slot.GetIndex(); }
std::span<const VisibleMeshDrawCommand> RDGCopyPassContext::GetVisibleCommands(MeshPassId pass) const noexcept { return std::as_const(_execution.Slot).GetPassDrawList(pass).VisibleCommands; }
gpu::Texture& RDGCopyPassContext::Resolve(RDGTextureHandle handle) const noexcept { return ResolveTexture(_execution, handle); }
RDGBufferSlice RDGCopyPassContext::ResolveBuffer(RDGBufferHandle handle) const noexcept { return radray::ResolveBuffer(_execution, handle); }

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadBuffer(RDGBufferHandle handle, gpu::BufferStates state) {
    BufferAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteBuffer(RDGBufferHandle handle, gpu::BufferState state) {
    BufferAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferState state) {
    BufferAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadBuffer(RDGBufferHandle handle, gpu::BufferStates state) {
    BufferAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::WriteBuffer(RDGBufferHandle handle, gpu::BufferState state) {
    BufferAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferState state) {
    BufferAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::WriteTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::TextureState state) {
    TextureAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadBuffer(RDGBufferHandle handle) {
    BufferAccess(_data, _pass, handle, gpu::BufferState::CopySource, true, false);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::WriteBuffer(RDGBufferHandle handle) {
    BufferAccess(_data, _pass, handle, gpu::BufferState::CopyDestination, false, true);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadTexture(RDGTextureHandle handle) {
    TextureAccess(_data, _pass, handle, gpu::TextureState::CopySource, true, false);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range) {
    AddTextureRange(_data, _pass, {true, handle.Index, uint32_t(gpu::TextureState::CopySource), true}, range);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::WriteTexture(RDGTextureHandle handle) {
    TextureAccess(_data, _pass, handle, gpu::TextureState::CopyDestination, false, true);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

}  // namespace radray
