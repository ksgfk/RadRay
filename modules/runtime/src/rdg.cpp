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
#include <radray/gpu/capabilities.h>
#include <radray/gpu/types.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/validation.h>
#include <radray/gpu/vulkan_extension.h>

#include <radray/logger.h>
#include <radray/types.h>
#include <radray/profiler.h>

namespace radray {
namespace detail {

enum class RDGPassKind { Raster,
                         VulkanRenderPass,
                         TiledPass = VulkanRenderPass,
                         Compute,
                         Copy,
                         Upload,
                         HostWrite };

struct RDGResolveAttachment {
    RDGTextureHandle Texture;
    gpu::SubresourceRange Range;
    Nullable<gpu::TextureView*> View;
    gpu::ResolveMode Depth{}, Stencil{};
};

struct RDGColorAttachment {
    uint32_t Slot;
    RDGTextureHandle Texture;
    gpu::LoadAction Load;
    gpu::StoreAction Store;
    gpu::ColorClearValue Clear;
    Nullable<gpu::TextureView*> View;
    gpu::SubresourceRange Range{0, gpu::SubresourceRange::All, 0, 1};
    std::optional<RDGResolveAttachment> Resolve{};
};

struct RDGDepthAttachment {
    RDGTextureHandle Texture;
    gpu::TextureSyncState State;
    gpu::LoadAction DepthLoad;
    gpu::StoreAction DepthStore;
    gpu::LoadAction StencilLoad;
    gpu::StoreAction StencilStore;
    gpu::DepthStencilClearValue Clear;
    Nullable<gpu::TextureView*> View;
    gpu::SubresourceRange Range{0, gpu::SubresourceRange::All, 0, 1};
    std::optional<RDGResolveAttachment> Resolve{};
};

struct PixelLocalBinding {
    RDGTextureHandle Source, Input;
    gpu::SubresourceRange Range;
    RDGTextureViewDescriptor View;
    std::optional<uint32_t> CopyPass;
    std::optional<uint32_t> InputSlot{};
    Nullable<gpu::TextureView*> PreparedView{nullptr};
};

struct SnapshotCopy {
    RDGTextureHandle Source, Destination;
    gpu::SubresourceRange Range;
};

struct RDGTiledView {
    RDGTextureHandle Texture;
    RDGTextureViewDescriptor Request;
};

struct RDGTiledStage {
    std::pmr::string Name;
    RDGAccessTable Accesses;
    void* Callback;
    bool (*Record)(const void*, RDGRasterPassContext&) noexcept;
    bool (*Prepare)(void*, RDGPrepareContext&) noexcept;
    std::pmr::vector<Nullable<gpu::TextureView*>> Inputs;
    std::pmr::vector<RDGTiledView> Views;
    std::pmr::vector<gpu::TextureAspects> FullOverwrites;
    std::pmr::vector<MeshPassId> MeshPasses;
};

struct RDGTiledAttachment {
    RDGTextureHandle Texture{};
    gpu::SubresourceRange Range{};
    gpu::ClearValue Clear{};
    Nullable<gpu::TextureView*> View{nullptr};
    gpu::TextureViewUsage ViewUsage{gpu::TextureViewUsage::UNKNOWN};
};

enum class ContentEffect { Preserve,
                           Define,
                           Invalidate };

struct RDGTiledBoundary {
    TextureSubresourceState Entry, Exit;
    ContentEffect Effect{ContentEffect::Preserve};
    bool TransitionOnly{};
};

struct RDGTiledPass {
    shared_ptr<const gpu::TiledPassLayout> Layout;
    std::pmr::vector<RDGTiledAttachment> Attachments;
    std::pmr::vector<RDGTiledStage> Stages;
    std::pmr::vector<gpu::BoundTiledAttachment> Bound;
    std::pmr::vector<RDGTiledBoundary> Boundaries;
    std::optional<uint32_t> ActiveStage{};
    bool ExplicitExtent{}, Closed{};
};

struct RDGUserPass {
    std::pmr::string Name;
    RDGAccessTable AccessTable;
    std::pmr::vector<MeshPassId> MeshPasses;
    std::pmr::vector<RDGColorAttachment> Colors;
    std::optional<RDGDepthAttachment> Depth{};
    Nullable<void*> Callback{nullptr};
    Nullable<bool (*)(const void*, RDGRasterPassContext&) noexcept> RasterExecute{nullptr};
    Nullable<bool (*)(const void*, RDGComputePassContext&) noexcept> ComputeExecute{nullptr};
    Nullable<bool (*)(const void*, RDGCopyPassContext&) noexcept> CopyExecute{nullptr};
    Nullable<bool (*)(void*, RDGPrepareContext&) noexcept> Prepare{nullptr};
    uint32_t Width{1}, Height{1}, Layers{1};
    std::optional<Rect> RenderArea{};
    std::pmr::vector<RDGTiledView> ShaderViews;
    std::pmr::vector<PixelLocalBinding> LocalInputs;
    std::optional<SnapshotCopy> Snapshot{};
    Nullable<RDGTiledPass*> Tiled{nullptr};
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
    std::optional<uint32_t> FirstStage{};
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
    gpu::TextureSyncState InitialState{gpu::TextureSyncState::Undefined()};
    std::optional<gpu::TextureSyncState> FinalState{};
    RDGExternalOwnership Ownership{};
    std::optional<uint32_t> Sync{};
    Nullable<GpuTexture*> Persistent{nullptr};
    IntrusivePtr<GpuTexture> Owner{};
    size_t CellOffset{};
    Nullable<TextureStateTable*> Published{nullptr};
    // A single entry represents a uniform imported table.
    std::span<const TextureSubresourceState> InitialCells{};
    bool IsSplit{};
    size_t CellCount() const noexcept;
    // A previously split pooled texture can be rebound to a whole-resource graph.
    std::span<const TextureSubresourceState> ReusedCells{};
    bool Output{false};
    bool Alive{false};
};

struct RDGBuffer {
    gpu::BufferDescriptor Desc;
    Nullable<gpu::Buffer*> Imported{nullptr};
    gpu::BufferSyncState InitialState{gpu::BufferSyncState::Undefined()};
    std::optional<gpu::BufferSyncState> FinalState{};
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
    IntrusivePtr<gpu::RenderPassReservation> Reservation{};
    size_t AcquireEnd{};
};

struct RDGData {
    RDGData(std::pmr::memory_resource& memory, std::pmr::memory_resource& scratch) noexcept
        : MemoryResource(memory), ScratchResource(scratch) {}
    std::pmr::memory_resource& MemoryResource;
    std::pmr::memory_resource& ScratchResource;
    RDGDeviceConstraints Constraints;
    RDGCompileOptions Options;
    uint64_t Generation{};
    bool SeparatePlanes{};
    uint32_t MaxColorAttachments{};
    gpu::PipelineStages QueueStages{};
    size_t TextureCells{};
    std::pmr::vector<RDGTexture> Textures{&MemoryResource};
    std::pmr::vector<RDGBuffer> Buffers{&MemoryResource};
    // Callback-owned bindings are destroyed before these views, then the imported owners.
    std::pmr::vector<unique_ptr<gpu::TextureView>> ViewOwners{&MemoryResource};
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

struct RDGPhysicalTexture {
    Nullable<gpu::Texture*> Resource{nullptr};
    bool NeedsExternalRelease{};
};

struct RDGPhysicalBuffer {
    Nullable<gpu::Buffer*> Resource{nullptr};
    gpu::BufferSyncState CurrentState{};
    bool PendingWrite{false};
    bool PendingExternalAcquire{false};
    bool NeedsExternalRelease{false};
    bool PendingQueueWait{false};
};

class RDGStateTracker {
public:
    explicit RDGStateTracker(RDGData& data) noexcept : _data(data) {}
    void Initialize();
    void BindTexture(uint32_t index, gpu::Texture* texture, gpu::TextureSyncState initialState, std::span<const TextureSubresourceState> states) noexcept;
    std::span<const TextureSubresourceState> TextureCells(uint32_t index) const noexcept;
    void BindBuffer(uint32_t index, gpu::Buffer* buffer, gpu::BufferSyncState initialState) noexcept;
    const RDGPhysicalTexture& GetTexture(uint32_t index) const noexcept { return _textures[index]; }
    const RDGPhysicalBuffer& GetBuffer(uint32_t index) const noexcept { return _buffers[index]; }
    void PrepareHostWrite(uint32_t index);
    void PrepareBarriers(StagingBufferPool& staging, DynamicBufferArena& dynamic, std::span<RDGPreparedUpload> preparedUploads, std::span<const uint32_t> uploadCounts);
    std::span<const gpu::ResourceBarrierDescriptor> GetBeginBarriers() const noexcept { return _beginBarriers; }
    std::span<const gpu::ResourceBarrierDescriptor> GetFinalBarriers() const noexcept { return _finalBarriers; }
    size_t GetBeginAcquireEnd() const noexcept { return _beginAcquireEnd; }
    std::span<const gpu::ExternalResourceBarrier> GetAcquireBarriers() const noexcept { return _acquireBarriers; }
    std::span<const gpu::ExternalResourceBarrier> GetReleaseBarriers() const noexcept { return _releaseBarriers; }

private:
    void TransitionTexture(uint32_t index, uint32_t cell, TextureSubresourceState next, bool write,
                           std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers, bool overwrite = false);
    RDGData& _data;
    struct CellFlags {
        bool Write{}, Acquire{}, Wait{};
    };
    std::pmr::vector<TextureSubresourceState> _states{&_data.MemoryResource};
    std::pmr::vector<CellFlags> _flags{&_data.MemoryResource};
    void TransitionBuffer(uint32_t index, gpu::BufferSyncState next, bool write, std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers);
    std::pmr::vector<RDGPhysicalTexture> _textures{&_data.MemoryResource};
    std::pmr::vector<RDGPhysicalBuffer> _buffers{&_data.MemoryResource};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> _beginBarriers{&_data.MemoryResource};
    std::pmr::vector<gpu::ResourceBarrierDescriptor> _finalBarriers{&_data.MemoryResource};
    // A single slab covers the prelude, execution groups and graph exit. Never merge across a batch boundary.
    size_t _beginAcquireEnd{}, _acquireBatchBegin{};
    std::pmr::vector<gpu::ExternalResourceBarrier> _acquireBarriers{&_data.MemoryResource};
    std::pmr::vector<gpu::ExternalResourceBarrier> _releaseBarriers{&_data.MemoryResource};
};

struct RDGViewKey {
    gpu::Texture* Target;
    GpuTextureViewKey View;

    gpu::TextureViewDescriptor Descriptor() const noexcept {
        return {Target, View.Dim, View.Format, View.Range, View.Usage, View.PixelLocalLayout};
    }

    bool operator==(const RDGViewKey&) const noexcept = default;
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
    Nullable<gpu::ExternalResourceExtension*> External{nullptr};
    Nullable<gpu::VulkanExtension*> Vulkan{nullptr};
    Nullable<const RDGPass*> Pass{nullptr};
    Nullable<const RDGTiledStage*> Stage{nullptr};
    std::pmr::vector<FrameView> Views{&Data.MemoryResource};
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

gpu::RenderPassBeginDescriptor RasterScope(const RDGData& data, const RDGExecutionGroup& group) noexcept {
    const auto& raster = User(data, data.Passes[group.Passes.front()]);
    return {.Colors = group.Colors, .DepthStencil = group.Depth, .Width = raster.Width, .Height = raster.Height, .Layers = raster.Layers, .RenderArea = raster.RenderArea, .Name = raster.Name, .AllowUavWrites = group.Uav};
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

gpu::TextureViewUsage DepthUsage(gpu::TextureSyncState state) noexcept {
    switch (state.Layout) {
        case gpu::TextureLayout::DepthStencilRead: return gpu::TextureViewUsage::DepthRead;
        case gpu::TextureLayout::DepthStencilWrite: return gpu::TextureViewUsage::DepthWrite;
        case gpu::TextureLayout::DepthReadStencilWrite: return gpu::TextureViewUsage::DepthReadStencilWrite;
        case gpu::TextureLayout::DepthWriteStencilRead: return gpu::TextureViewUsage::DepthWriteStencilRead;
        default: return gpu::TextureViewUsage::UNKNOWN;
    }
}

bool IsWriteAccess(gpu::AccessFlags access) noexcept {
    using enum gpu::AccessFlag;
    return bool(access & (ShaderWrite | ColorWrite | DepthStencilWrite | CopyWrite | HostWrite | MemoryWrite));
}

bool ValidBufferState(const gpu::BufferDescriptor& desc, gpu::BufferSyncState state) noexcept {
    return gpu::ValidBarrierScope(state.Stages, state.Access) && gpu::BufferAccessMatchesUsage(state.Access, desc.Usage) &&
           (!state.Access.HasFlag(gpu::AccessFlag::HostRead) || desc.Memory == gpu::MemoryType::HostReadBack);
}

bool ValidTextureState(const gpu::TextureDescriptor& desc, gpu::TextureSyncState state, bool source = false) noexcept {
    if (!state.IsDefined()) return state == gpu::TextureSyncState::Undefined();
    if (!state.Stages || !gpu::ValidBarrierScope(state.Stages, state.Access) ||
        !gpu::TextureSyncMatchesUsage(state, desc.Usage, source)) return false;
    if (state.Layout == gpu::TextureLayout::RenderTarget) return !gpu::IsDepthStencilFormat(desc.Format);
    if (state.Layout == gpu::TextureLayout::DepthReadStencilWrite || state.Layout == gpu::TextureLayout::DepthWriteStencilRead)
        return gpu::GetTextureFormatAspects(desc.Format).HasFlag(gpu::TextureAspect::Stencil);
    return DepthUsage(state) == gpu::TextureViewUsage::UNKNOWN || gpu::IsDepthStencilFormat(desc.Format);
}

bool ValidImportedCell(const gpu::TextureDescriptor& desc, const TextureSubresourceState& cell) noexcept {
    return (!cell.Defined || cell.Sync.IsDefined()) && ValidTextureState(desc, cell.Sync, true);
}

RDGAccess MakeAccess(uint32_t index, gpu::BufferSyncState state, bool read, bool write) noexcept {
    return {.Index = index, .Stages = state.Stages, .Access = state.Access, .Read = read, .Write = write, .Preserve = write};
}

RDGAccess MakeAccess(uint32_t index, gpu::TextureSyncState state, bool read, bool write) noexcept {
    return {.Texture = true, .Index = index, .Stages = state.Stages, .Access = state.Access, .Layout = state.Layout, .Read = read, .Write = write, .Preserve = write};
}

bool StorageAccess(const RDGAccess& access) noexcept {
    return bool(access.Access & (gpu::AccessFlag::StorageRead | gpu::AccessFlag::ShaderWrite));
}

bool MergeAccess(RDGAccess& existing, const RDGAccess& access) noexcept {
    using enum gpu::TextureLayout;
    const bool sampledDepth = access.Texture && !existing.Write && !access.Write &&
                              ((existing.Layout == DepthStencilRead && access.Layout == ShaderRead) ||
                               (existing.Layout == ShaderRead && access.Layout == DepthStencilRead));
    if (sampledDepth) {
        existing.Layout = DepthStencilRead;
    } else if (existing.Layout != access.Layout || StorageAccess(existing) != StorageAccess(access) ||
               ((access.Write || existing.Write) && !StorageAccess(access) && existing.Access != access.Access)) {
        return false;
    }
    existing.Stages |= access.Stages;
    existing.Access |= access.Access;
    existing.Read |= access.Read;
    existing.Write |= access.Write;
    existing.Preserve |= access.Preserve;
    existing.Local |= access.Local;
    existing.Discard |= access.Discard;
    return true;
}

bool UsesCoupledDepthStencilLayouts(const RDGData& data, const gpu::TextureDescriptor& desc) noexcept {
    return !data.SeparatePlanes && gpu::GetTextureFormatAspects(desc.Format).HasFlag(gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil);
}

void AddAccess(RDGData& data, uint32_t passIndex, RDGAccess access) {
    RequireOpen(data);
    if ((access.Texture && access.Index >= data.Textures.size()) || (!access.Texture && access.Index >= data.Buffers.size())) {
        Fail(data, "invalid resource handle");
        return;
    }
    if (access.Texture && access.Cell != RDGAccess::kWholeTextureCell)
        data.Textures[access.Index].IsSplit |= TextureSubresourceCount(data.Textures[access.Index].Desc) > 1;
    auto& pass = data.Passes[passIndex];
    const auto [existing, inserted] = User(data, pass).AccessTable.FindOrEmplace(access);
    if (inserted) return;
    // A second write to the same attachment cell is invalid even when its sync state matches.
    // This also catches whole-resource declarations replayed by ExpandSplitAccesses.
    if (pass.Kind == RDGPassKind::Raster && (access.Layout == gpu::TextureLayout::RenderTarget || access.Layout == gpu::TextureLayout::AttachmentResolveDest)) {
        Fail(data, "overlapping render or resolve attachments");
        return;
    }
    if (!MergeAccess(*existing, access)) Fail(data, "conflicting states on an overlapping resource range");
}

void BufferAccess(RDGData& data, uint32_t pass, RDGBufferHandle buffer, gpu::BufferSyncState state, bool read, bool write) {
    AddAccess(data, pass, MakeAccess(buffer.Index, state, read, write));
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
    if (access.Index < data.Textures.size()) {
        const auto& desc = data.Textures[access.Index].Desc;
        const auto normalized = gpu::NormalizeSubresourceRange(desc, range);
        const bool single = TextureSubresourceCount(desc) == 1;
        if (normalized && (single || *normalized == gpu::ResolveSubresourceRange(desc, gpu::SubresourceRange::AllSub()))) {
            access.Cell = single ? 0 : RDGAccess::kWholeTextureCell;
            AddAccess(data, pass, access);
            return;
        }
    }
    if (access.Index >= data.Textures.size() || !ForTextureCells(data.Textures[access.Index].Desc, range, [&](uint32_t cell, gpu::TextureAspect) {
            access.Cell = cell;
            AddAccess(data, pass, access);
        })) Fail(data, "invalid texture access range");
}

// Expand prior whole uses only for resources that have a slice declaration.
// This runs before dependency construction, so all earlier writers and readers
// are replayed on each affected cell in declaration order.
void ExpandSplitAccesses(RDGData& data, uint32_t index) {
    auto& table = User(data, data.Passes[index]).AccessTable;
    const auto split = [&](const RDGAccess& a) {
        return a.Texture && a.Cell == RDGAccess::kWholeTextureCell && data.Textures[a.Index].IsSplit;
    };
    if (!std::ranges::any_of(table.Accesses, split)) return;
    auto original = std::move(table.Accesses);
    table.AccessBuckets.clear();
    for (auto a : original) {
        if (!split(a))
            AddAccess(data, index, a);
        else {
            const auto count = data.Textures[a.Index].CellCount();
            for (uint32_t cell = 0; cell < count; ++cell) {
                a.Cell = cell;
                AddAccess(data, index, a);
            }
        }
    }
}

RDGTextureViewDescriptor DefaultViewRequest(gpu::TextureViewUsage usage) noexcept;

void TextureAccess(RDGData& data, uint32_t pass, RDGTextureHandle texture, gpu::TextureSyncState state, bool read, bool write, gpu::SubresourceRange range = gpu::SubresourceRange::AllSub()) {
    if (state.Layout == gpu::TextureLayout::ShaderRead || state.Layout == gpu::TextureLayout::UnorderedAccess) {
        const auto usage = state.Layout == gpu::TextureLayout::ShaderRead ? gpu::TextureViewUsage::Resource : gpu::TextureViewUsage::UnorderedAccess;
        auto view = DefaultViewRequest(usage);
        if (range != gpu::SubresourceRange::AllSub()) view.Range = range;
        User(data, data.Passes[pass]).ShaderViews.push_back({texture, view});
    }
    AddTextureRange(data, pass, MakeAccess(texture.Index, state, read, write), range);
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
                                          .ShaderViews = std::pmr::vector<RDGTiledView>{&data.MemoryResource},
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

void ValidateAttachments(RDGData& data, RDGPass& pass, uint32_t maxColors) {
    if (pass.Kind != RDGPassKind::Raster) return;
    auto& raster = User(data, pass);
    if (raster.Colors.empty() && !raster.Depth) Fail(data, "raster pass requires an attachment");
    if (raster.Colors.size() > maxColors) Fail(data, "color attachment count exceeds device limit");
    std::optional<array<uint32_t, 4>> shape;
    const auto validate = [&](RDGTextureHandle handle, Nullable<gpu::TextureView*> view, gpu::SubresourceRange& range, gpu::TextureViewUsage usage) {
        const auto& resource = data.Textures[handle.Index];
        const auto& desc = resource.Desc;
        if (!desc.SampleCount || desc.SampleCount > 64 || (desc.SampleCount & (desc.SampleCount - 1)) ||
            desc.Format == gpu::TextureFormat::UNKNOWN || gpu::IsDepthStencilFormat(desc.Format) != gpu::IsDepthStencilViewUsage(usage)) {
            Fail(data, "invalid raster attachment format or sample count");
            return;
        }
        if (view) {
            const auto v = view->GetDesc();
            if (!resource.Imported || v.Target != resource.Imported.Get() || !view->IsValid() || v.Usage != usage || v.Format == gpu::TextureFormat::UNKNOWN ||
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
            if (auto whole = raster.AccessTable.Find(true, handle.Index, RDGAccess::kWholeTextureCell))
                whole->Preserve = true;
            else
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
            (*shape)[1] != std::max(1u, desc.Height >> mip) || (*shape)[2] != 1 || (!binding.InputSlot && (*shape)[3] != desc.SampleCount))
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

bool ValidAccess(const RDGData& data, const RDGPass& pass, const RDGAccess& access, bool mergedStages = false) noexcept {
    using A = gpu::AccessFlag;
    using P = gpu::PipelineStage;
    using L = gpu::TextureLayout;
    if (access.RenderAttachment) return access.Texture && pass.Kind == RDGPassKind::TiledPass;
    if (!access.Access || (access.Stages & ~(data.QueueStages | P::Host))) return false;
    const bool compute = pass.Kind == RDGPassKind::Compute;
    const bool graphics = pass.Kind == RDGPassKind::Raster || pass.Kind == RDGPassKind::TiledPass;
    const auto shaders = compute ? gpu::PipelineStages{P::ComputeShader} : P::VertexShader | P::PixelShader | P::AllGraphics;
    const auto shaderScope = shaders | P::AllCommands;
    const auto validStorage = [&] {
        if (!(compute || graphics) || (access.Stages & ~shaderScope)) return false;
        // A tiled pass may produce storage contents and read them in a later stage.
        return access.Write == access.Access.HasFlag(A::ShaderWrite) &&
               (access.Read == access.Access.HasFlag(A::StorageRead) || (mergedStages && access.Write && !access.Read));
    };
    if (access.Texture) {
        const auto& desc = data.Textures[access.Index].Desc;
        const gpu::TextureSyncState state{access.Stages, access.Access, access.Layout};
        if (pass.Kind == RDGPassKind::Copy && User(data, pass).Snapshot && access.Read &&
            !data.Textures[access.Index].Imported && state == gpu::TextureSyncState::CopySource()) return true;
        if (!ValidTextureState(desc, state)) return false;
        if (!compute && !graphics) return state == (access.Write ? gpu::TextureSyncState::CopyDest() : gpu::TextureSyncState::CopySource());
        if (state.Layout == L::ShaderRead) return !access.Write && state.Access == A::ShaderRead && !(state.Stages & ~shaderScope);
        if (state.Layout == L::UnorderedAccess) return validStorage();
        if (pass.Kind != RDGPassKind::Raster) return false;
        if (state.Layout == L::AttachmentResolveDest) return access.Write && !access.Read;
        const auto& user = User(data, pass);
        if (state.Layout == L::RenderTarget)
            return access.Write && std::ranges::any_of(user.Colors, [&](const auto& a) { return a.Texture.Index == access.Index; });
        if (!user.Depth || user.Depth->Texture.Index != access.Index || access.Cell == RDGAccess::kWholeTextureCell) return false;
        const auto cell = TextureSubresourceAt(desc, access.Cell);
        const auto& range = user.Depth->Range;
        return cell.BaseMipLevel == range.BaseMipLevel && cell.BaseArrayLayer >= range.BaseArrayLayer &&
               cell.BaseArrayLayer - range.BaseArrayLayer < range.ArrayLayerCount &&
               gpu::TextureSyncForAspect(user.Depth->State, static_cast<gpu::TextureAspect>(cell.Aspects.value())).Layout == state.Layout &&
               !(state.Stages & ~(shaderScope | P::DepthStencil)) && access.Write == state.Access.HasFlag(A::DepthStencilWrite);
    }
    const gpu::BufferSyncState state{access.Stages, access.Access};
    if (!ValidBufferState(data.Buffers[access.Index].Desc, state)) return false;
    if (compute || graphics) {
        if (StorageAccess(access)) return validStorage();
        auto allowed = A::ConstantRead | A::ShaderRead | A::IndirectRead;
        auto stages = shaderScope | P::DrawIndirect;
        if (graphics) {
            allowed |= A::VertexRead | A::IndexRead;
            stages |= P::VertexInput;
        }
        return !access.Write && !(state.Access & ~allowed) && !(state.Stages & ~stages);
    }
    if (pass.Kind == RDGPassKind::HostWrite) return access.Write && state == gpu::BufferSyncState::HostWrite();
    return state == (access.Write ? gpu::BufferSyncState::CopyDest() : gpu::BufferSyncState::CopySource());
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
    auto& texture = *execution.States.GetTexture(handle.Index).Resource;
    const auto& desc = execution.Data.Textures[handle.Index].Desc;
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
        const auto check = [&](uint32_t cell, gpu::TextureAspect aspect) {
            const auto& table = execution.Stage ? execution.Stage.Get()->Accesses : user.AccessTable;
            auto access = table.Find(true, handle.Index, cell);
            if (!access && execution.Stage) access = table.Find(true, handle.Index, RDGAccess::kWholeTextureCell);
            if (!access) {
                compatible = false;
                return;
            }
            if (access->RenderAttachment) {
                compatible = false;
                return;
            }
            const auto layout = access->Layout;
            if (layout == gpu::TextureLayout::AttachmentResolveDest) {
                compatible &= usage == (gpu::IsDepthStencilFormat(desc.Format) ? gpu::TextureViewUsage::DepthWrite : gpu::TextureViewUsage::RenderTarget);
                return;
            }
            if (usage == gpu::TextureViewUsage::Resource)
                compatible &= access->Access.HasFlag(gpu::AccessFlag::ShaderRead);
            else if (usage == gpu::TextureViewUsage::UnorderedAccess)
                compatible &= layout == gpu::TextureLayout::UnorderedAccess;
            else if (usage == gpu::TextureViewUsage::RenderTarget)
                compatible &= layout == gpu::TextureLayout::RenderTarget;
            else
                compatible &= user.Depth && user.Depth->Texture == handle && DepthUsage(user.Depth->State) == usage &&
                              layout == gpu::TextureSyncForAspect(user.Depth->State, aspect).Layout;
        };
        if (!execution.Data.Textures[handle.Index].IsSplit)
            check(TextureSubresourceCount(desc) == 1 ? 0 : RDGAccess::kWholeTextureCell, static_cast<gpu::TextureAspect>(normalized->Aspects.value()));
        else
            ForTextureCells(desc, *normalized, check);
        if (!compatible) return nullptr;
    }
    auto key = request;
    key.Dim = dim;
    if (key.Format == gpu::TextureFormat::UNKNOWN) key.Format = desc.Format;
    key.Range = *normalized;
    return execution.ResolveView(handle, {&texture, key}, create);
}

Nullable<gpu::TextureView*> ResolveTextureView(RDGExecution& execution, RDGTextureHandle handle, gpu::TextureViewUsage usage) noexcept {
    return ResolveTextureView(execution, handle, DefaultViewRequest(usage), false);
}

template <class Attachment>
Nullable<gpu::TextureView*> ResolveAttachmentView(RDGExecution& execution, const Attachment& attachment, gpu::TextureViewUsage usage) noexcept {
    if (attachment.View) return attachment.View;
    return ResolveTextureView(execution, attachment.Texture, {.Range = attachment.Range, .Usage = usage}, true);
}

struct GroupAccess {
    size_t Group{std::numeric_limits<size_t>::max()};
    RDGAccess Access{};
};

size_t AccessIndex(const RDGData& data, const RDGAccess& access) noexcept {
    return access.Texture ? data.Textures[access.Index].CellOffset + (access.Cell == RDGAccess::kWholeTextureCell ? 0 : access.Cell) : data.TextureCells + access.Index;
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
        const auto hasResolve = [](const auto& user) {
            return (user.Depth && user.Depth->Resolve) || std::ranges::any_of(user.Colors, [](const auto& color) { return bool(color.Resolve); });
        };
        if (hasResolve(left) || hasResolve(right)) return false;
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
        if (old.Layout != access.Layout || old.Access != access.Access || old.Stages != access.Stages) return false;
        if (candidate.Kind == RDGPassKind::Raster && access.Texture) {
            if (User(data, candidate).Depth && User(data, candidate).Depth->Texture.Index == access.Index && access.Layout == User(data, candidate).Depth->State.Layout) continue;
            if (access.Layout == gpu::TextureLayout::RenderTarget &&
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
    data.Groups.reserve(std::min(aliveCount, data.UserPasses.size() + 1));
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

gpu::BufferSyncState BufferReads(gpu::BufferUses usage) noexcept {
    gpu::BufferSyncState result{};
    if (usage.HasFlag(gpu::BufferUse::CopySource)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::CopySource());
    if (usage.HasFlag(gpu::BufferUse::Vertex)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::Vertex());
    if (usage.HasFlag(gpu::BufferUse::Index)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::Index());
    if (usage.HasFlag(gpu::BufferUse::CBuffer)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::CBuffer());
    if (usage.HasFlag(gpu::BufferUse::Resource)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::ShaderRead());
    if (usage.HasFlag(gpu::BufferUse::Indirect)) result = gpu::MergeReadOnlyBufferSync(result, gpu::BufferSyncState::Indirect());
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
                                               gpu::BufferUses usage, uint64_t alignment, gpu::BufferSyncState reads, DynamicBufferResidency residency) {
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

RDGDeviceConstraints QueryRDGDeviceConstraints(const gpu::Device& device) noexcept {
    const uint64_t cbufferAlign = device.GetCapability(gpu::capabilities::CBufferOffsetAlignment);
    return {device.GetCapability(gpu::capabilities::BufferCopyOffsetAlignment),
            device.GetCapability(gpu::capabilities::TextureDataPlacementAlignment),
            device.GetCapability(gpu::capabilities::TextureDataPitchAlignment),
            cbufferAlign,
            cbufferAlign,
            device.GetCapability(gpu::capabilities::StorageBufferOffsetAlignment),
            device.GetCapability(gpu::capabilities::TexelBufferOffsetAlignment),
            device.GetCapability(gpu::capabilities::MaxBufferSize),
            device.GetCapability(gpu::capabilities::MaxUniformBufferRange),
            device.GetCapability(gpu::capabilities::MaxStorageBufferRange)};
}

size_t RDGTexture::CellCount() const noexcept { return IsSplit ? TextureSubresourceCount(Desc) : 1; }

void RDGStateTracker::Initialize() {
    _states.resize(_data.TextureCells);
    _flags.resize(_data.TextureCells);
    _textures.resize(_data.Textures.size());
    _buffers.resize(_data.Buffers.size());
}

std::span<const TextureSubresourceState> RDGStateTracker::TextureCells(uint32_t index) const noexcept {
    const auto& resource = _data.Textures[index];
    return std::span{_states}.subspan(resource.CellOffset, resource.CellCount());
}

void RDGStateTracker::BindTexture(uint32_t index, gpu::Texture* texture, gpu::TextureSyncState initialState,
                                  std::span<const TextureSubresourceState> states) noexcept {
    auto& resource = _data.Textures[index];
    _textures[index] = {texture, resource.Ownership.Release};
    const bool wait = resource.Sync && (_data.ImportSync[*resource.Sync].Wait || _data.ImportSync[*resource.Sync].Acquire);
    if (!resource.IsSplit && states.size() > 1) resource.ReusedCells = states;
    for (size_t cell = 0; cell < resource.CellCount(); ++cell) {
        const auto i = resource.CellOffset + cell;
        auto& state = _states[i];
        state = states.empty() ? TextureSubresourceState{initialState, initialState.IsDefined()} : states[states.size() == 1 ? 0 : cell];
        if (_data.SeparatePlanes && resource.IsSplit && gpu::IsDepthStencilFormat(resource.Desc.Format)) {
            const auto aspect = static_cast<gpu::TextureAspect>(TextureSubresourceAt(resource.Desc, cell).Aspects.value());
            state.Sync = gpu::TextureSyncForAspect(state.Sync, aspect);
        }
        if (!resource.Imported) state.Defined = false;
        _flags[i] = {IsWriteAccess(state.Sync.Access), resource.Ownership.Acquire, wait};
    }
}

void RDGStateTracker::BindBuffer(uint32_t index, gpu::Buffer* buffer, gpu::BufferSyncState initialState) noexcept {
    const auto& resource = _data.Buffers[index];
    auto& current = _buffers[index];
    current = {buffer, initialState, IsWriteAccess(initialState.Access), resource.Ownership.Acquire, resource.Ownership.Release};
    current.PendingQueueWait = resource.Sync && _data.ImportSync[*resource.Sync].Wait;
}

namespace {

template <class Barrier, class TextureBarrier>
bool MergeTextureBarrier(Barrier& barrier, const TextureBarrier& next) noexcept {
    auto* previous = std::get_if<TextureBarrier>(&barrier);
    if (!previous || previous->Target != next.Target || previous->Range.Aspects != next.Range.Aspects) return false;
    if constexpr (std::is_same_v<TextureBarrier, gpu::BarrierTextureDescriptor>) {
        if (previous->Before != next.Before || previous->After != next.After ||
            previous->DiscardContent != next.DiscardContent || previous->AfterQueueWait != next.AfterQueueWait) return false;
    }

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

template <class Barrier, class TextureBarrier>
void AppendTextureBarrier(std::pmr::vector<Barrier>& barriers, const TextureBarrier& next, size_t batchBegin = 0) {
    if (barriers.size() == batchBegin || !MergeTextureBarrier(barriers.back(), next)) {
        barriers.emplace_back(next);
        return;
    }
    // Completing a mip run can make its entire layer range adjacent to the preceding rectangle.
    while (barriers.size() >= batchBegin + 2) {
        const auto* last = std::get_if<TextureBarrier>(&barriers.back());
        if (!last || !MergeTextureBarrier(barriers[barriers.size() - 2], *last)) break;
        barriers.pop_back();
    }
}

}  // namespace

namespace {
const RDGTiledBoundary& BoundaryFor(const RDGData& data, const RDGPass& pass, const RDGAccess& access) noexcept {
    const auto& user = User(data, pass);
    return user.Tiled.Get()->Boundaries[&access - user.AccessTable.Accesses.data()];
}

bool IsDefinedAfter(const RDGData& data, const RDGPass& pass, const RDGAccess& access, bool before) noexcept {
    if (!access.RenderAttachment) return !access.Discard;
    const auto effect = BoundaryFor(data, pass, access).Effect;
    return effect == ContentEffect::Preserve ? before : effect == ContentEffect::Define;
}
}  // namespace

void RDGStateTracker::TransitionTexture(uint32_t index, uint32_t cell, TextureSubresourceState next, bool write,
                                        std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers, bool overwrite) {
    auto& resource = _data.Textures[index];
    auto range = resource.IsSplit ? TextureSubresourceAt(resource.Desc, cell) : gpu::ResolveSubresourceRange(resource.Desc, gpu::SubresourceRange::AllSub());
    const bool coupled = resource.IsSplit && UsesCoupledDepthStencilLayouts(_data, resource.Desc);
    if (coupled) {
        range.Aspects = gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil;
        cell = static_cast<uint32_t>(TextureSubresourceIndex(resource.Desc, range.BaseMipLevel, range.BaseArrayLayer, gpu::TextureAspect::Depth));
    }
    const auto offset = resource.CellOffset + (resource.IsSplit ? cell : 0);
    auto& current = _states[offset];
    auto& flags = _flags[offset];
    auto* texture = _textures[index].Resource.Get();
    if (flags.Acquire) AppendTextureBarrier(_acquireBarriers, gpu::ExternalTextureBarrier{texture, range}, _acquireBatchBegin);
    const auto emit = [&](const TextureSubresourceState& before, gpu::SubresourceRange sub, bool priorWrite) {
        const bool storage = before.Sync.Layout == gpu::TextureLayout::UnorderedAccess && next.Sync.Layout == before.Sync.Layout;
        // The ownership barrier supplies the memory dependency for a pure Common hand-off.
        const bool handoff = (flags.Acquire || _textures[index].NeedsExternalRelease) && next.Sync == gpu::TextureSyncState::Common();
        if (before.Sync != next.Sync || (priorWrite && !handoff) || (storage && write)) {
            const bool afterWait = !flags.Acquire && flags.Wait;
            if (afterWait && resource.IsSplit) {
                // A mip untouched by passes can first transition at graph exit. Include that
                // stage in a narrowed wait, keeping the AllCommands fallback for idle imports.
                auto& stages = _data.ImportSync[*resource.Sync].FirstStages;
                if (stages) stages |= next.Sync.Stages;
            }
            // A packed depth/stencil transition must preserve the sibling plane.
            const bool discard = !flags.Acquire && (coupled ? !before.Defined && !_states[offset + resource.CellCount() / 2].Defined : !before.Defined || overwrite);
            AppendTextureBarrier(barriers, gpu::BarrierTextureDescriptor{texture, sub, before.Sync, next.Sync, discard, afterWait});
        }
    };
    if (resource.ReusedCells.empty())
        emit(current, range, flags.Write);
    else {
        for (size_t i = 0; i < resource.ReusedCells.size(); ++i) {
            const auto& before = resource.ReusedCells[i];
            auto sub = TextureSubresourceAt(resource.Desc, i);
            if (UsesCoupledDepthStencilLayouts(_data, resource.Desc)) {
                if (sub.Aspects == gpu::TextureAspect::Stencil) continue;
                sub.Aspects |= gpu::TextureAspect::Stencil;
            }
            emit(before, sub, IsWriteAccess(before.Sync.Access));
        }
        resource.ReusedCells = {};
    }
    next.Defined = current.Defined;
    current = next;
    flags = {write, false, false};
    if (coupled) {
        const auto stencil = offset + resource.CellCount() / 2;
        next.Defined = _states[stencil].Defined;
        _states[stencil] = next;
        _flags[stencil] = flags;
    }
}

void RDGStateTracker::TransitionBuffer(uint32_t index, gpu::BufferSyncState next, bool write, std::pmr::vector<gpu::ResourceBarrierDescriptor>& barriers) {
    auto& current = _buffers[index];
    if (!current.Resource) return;
    const auto& logical = _data.Buffers[index];
    if (logical.Dynamic) return;
    const auto before = current.CurrentState;
    const bool acquire = std::exchange(current.PendingExternalAcquire, false);
    if (acquire) _acquireBarriers.emplace_back(gpu::ExternalBufferBarrier{current.Resource.Get()});
    const bool afterWait = (acquire || next != gpu::BufferSyncState::HostWrite()) && std::exchange(current.PendingQueueWait, false);
    const bool handoff = (acquire || current.NeedsExternalRelease) && next == gpu::BufferSyncState::Common();
    if (before != next || (current.PendingWrite && !handoff) || (write && next.Access.HasFlag(gpu::AccessFlag::ShaderWrite))) {
        barriers.emplace_back(gpu::MakeBufferBarrier(current.Resource.Get(), before, next, gpu::BufferRange::AllRange(), !acquire && afterWait));
    }
    current.CurrentState = next;
    current.PendingWrite = write;
}

void RDGStateTracker::PrepareHostWrite(uint32_t index) {
    TransitionBuffer(index, gpu::BufferSyncState::HostWrite(), false, _beginBarriers);
}

void RDGStateTracker::PrepareBarriers(StagingBufferPool& staging, DynamicBufferArena& dynamic, std::span<RDGPreparedUpload> preparedUploads, std::span<const uint32_t> uploadCounts) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.PlanBarriers");
    staging.AppendReadBarriers(_beginBarriers);
    dynamic.AppendReadBarriers(_beginBarriers);
    _beginAcquireEnd = _acquireBatchBegin = _acquireBarriers.size();
    std::pmr::vector<size_t> seen(_data.TextureCells + _data.Buffers.size(), std::numeric_limits<size_t>::max(), &_data.ScratchResource);
    for (size_t groupIndex = 0; groupIndex < _data.Groups.size(); ++groupIndex) {
        auto& group = _data.Groups[groupIndex];
        // 上传区间只在当前批次内优化；区间覆盖保守地包含纹理行间空隙。
        using RangeMap = std::pmr::map<uint64_t, uint64_t>;
        std::pmr::map<std::pair<uint32_t, uint64_t>, RangeMap> writtenRanges{&_data.ScratchResource};
        for (const auto passIndex : group.Passes) {
            auto& pass = _data.Passes[passIndex];
            for (const auto& access : Accesses(_data, pass)) {
                group.Uav |= access.Access.HasFlag(gpu::AccessFlag::ShaderWrite);
                auto& stamp = seen[AccessIndex(_data, access)];
                if (group.Kind == RDGPassKind::Upload && !preparedUploads[pass.PreparedUpload].ActualSize) continue;
                auto publish = MakeScopeGuard([&]() noexcept {
                    if (access.Texture && (access.Write || access.Discard)) {
                        auto& defined = _states[AccessIndex(_data, access)].Defined;
                        defined = IsDefinedAfter(_data, pass, access, defined);
                    }
                });
                if (stamp == std::numeric_limits<size_t>::max()) {
                    const auto syncIndex = access.Texture ? _data.Textures[access.Index].Sync : _data.Buffers[access.Index].Sync;
                    if (syncIndex) {
                        auto& sync = _data.ImportSync[*syncIndex];
                        sync.FirstStages |= access.RenderAttachment ? BoundaryFor(_data, pass, access).Entry.Sync.Stages : access.Stages;
                    }
                }
                if (group.Kind == RDGPassKind::Upload) {
                    // 仅有一个生产者的资源不需要区间索引。
                    if (uploadCounts[AccessIndex(_data, access)] == 1) {
                        if (access.Texture)
                            TransitionTexture(access.Index, access.Cell, {{access.Stages, access.Access, access.Layout}}, true, group.Barriers);
                        else
                            TransitionBuffer(access.Index, {access.Stages, access.Access}, true, group.Barriers);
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
                            TransitionBuffer(access.Index, {access.Stages, access.Access}, true, barriers);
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
                            TransitionTexture(access.Index, access.Cell, {{access.Stages, access.Access, access.Layout}}, true, barriers);
                        else
                            TransitionBuffer(access.Index, {access.Stages, access.Access}, true, barriers);
                    }
                    if (overlap) ranges.clear();
                    ranges.emplace(begin, end);
                    stamp = groupIndex;
                } else if (stamp != groupIndex) {
                    stamp = groupIndex;
                    if (access.Texture) {
                        gpu::TextureSyncState next{access.Stages, access.Access, access.Layout};
                        bool write = access.Write;
                        const auto& desc = _data.Textures[access.Index].Desc;
                        const bool coupled = UsesCoupledDepthStencilLayouts(_data, desc);
                        if (coupled && access.RenderAttachment && TextureSubresourceAt(desc, access.Cell).Aspects == gpu::TextureAspect::Stencil) continue;
                        if (access.RenderAttachment) {
                            const auto& boundary = BoundaryFor(_data, pass, access);
                            const auto& texture = _data.Textures[access.Index];
                            auto entry = boundary.TransitionOnly ? boundary.Exit : boundary.Entry;
                            // External subpass dependencies cover implicit discards on this queue.
                            // An ownership transfer or semaphore wait still needs its explicit barrier.
                            if (entry.Sync.Layout == gpu::TextureLayout::Undefined) {
                                const auto offset = AccessIndex(_data, access);
                                if (_flags[offset].Acquire || _flags[offset].Wait) entry.Sync.Layout = _states[offset].Sync.Layout;
                            }
                            if (entry.Sync.Layout != gpu::TextureLayout::Undefined)
                                TransitionTexture(access.Index, access.Cell, entry, true, group.Barriers);
                            const auto finish = [&](uint32_t cell) {
                                const auto offset = texture.CellOffset + cell;
                                auto after = boundary.Exit;
                                after.Defined = _states[offset].Defined;
                                _states[offset] = after;
                                _flags[offset] = {true, false, false};
                            };
                            finish(access.Cell);
                            if (coupled) finish(access.Cell + static_cast<uint32_t>(texture.CellCount() / 2));
                            continue;
                        }
                        if (coupled && pass.Kind == RDGPassKind::Raster) {
                            const auto& raster = User(_data, pass);
                            const auto range = TextureSubresourceAt(desc, access.Cell);
                            if (raster.Depth && raster.Depth->Texture.Index == access.Index &&
                                range.BaseMipLevel == raster.Depth->Range.BaseMipLevel && range.BaseArrayLayer >= raster.Depth->Range.BaseArrayLayer &&
                                range.BaseArrayLayer - raster.Depth->Range.BaseArrayLayer < raster.Depth->Range.ArrayLayerCount) {
                                const auto depthCell = static_cast<uint32_t>(TextureSubresourceIndex(desc, range.BaseMipLevel, range.BaseArrayLayer, gpu::TextureAspect::Depth));
                                const auto depth = raster.AccessTable.Find(true, access.Index, depthCell);
                                next = raster.Depth->State;
                                if (depth && depth->Access.HasFlag(gpu::AccessFlag::ShaderRead)) {
                                    next.Access |= gpu::AccessFlag::ShaderRead;
                                    next.Stages |= depth->Stages;
                                }
                                write = next.Access.HasFlag(gpu::AccessFlag::DepthStencilWrite);
                                if (access.Cell != depthCell) continue;
                            }
                        }
                        TransitionTexture(access.Index, access.Cell, {next}, write, group.Barriers, write && !access.Read && !access.Preserve);
                    } else
                        TransitionBuffer(access.Index, {access.Stages, access.Access}, access.Write, group.Barriers);
                } else if (access.Texture) {
                    _flags[AccessIndex(_data, access)].Write |= access.Write;
                } else {
                    _buffers[access.Index].PendingWrite |= access.Write;
                }
            }
        }
        group.AcquireEnd = _acquireBatchBegin = _acquireBarriers.size();
    }
    for (uint32_t i = 0; i < _data.Textures.size(); ++i) {
        const auto& resource = _data.Textures[i];
        if (!resource.Alive) continue;
        const auto count = resource.CellCount();
        const bool coupled = resource.IsSplit && UsesCoupledDepthStencilLayouts(_data, resource.Desc);
        for (uint32_t cell = 0; cell < (coupled ? count / 2 : count); ++cell) {
            const auto& current = _states[resource.CellOffset + cell];
            auto range = resource.IsSplit ? TextureSubresourceAt(resource.Desc, cell) : gpu::ResolveSubresourceRange(resource.Desc, gpu::SubresourceRange::AllSub());
            if (resource.FinalState || _flags[resource.CellOffset + cell].Acquire) {
                auto after = current;
                if (resource.FinalState) {
                    after.Sync = coupled || !resource.IsSplit ? *resource.FinalState : gpu::TextureSyncForAspect(*resource.FinalState, static_cast<gpu::TextureAspect>(range.Aspects.value()));
                }
                TransitionTexture(i, cell, after, false, _finalBarriers);
            }
            if (_textures[i].NeedsExternalRelease) {
                if (coupled) range.Aspects = gpu::TextureAspect::Depth | gpu::TextureAspect::Stencil;
                AppendTextureBarrier(_releaseBarriers, gpu::ExternalTextureBarrier{_textures[i].Resource.Get(), range});
            }
        }
    }
    for (uint32_t i = 0; i < _data.Buffers.size(); ++i) {
        const auto& resource = _data.Buffers[i];
        if (!resource.Alive) continue;
        if (resource.FinalState || _buffers[i].PendingExternalAcquire)
            TransitionBuffer(i, resource.FinalState.value_or(_buffers[i].CurrentState), false, _finalBarriers);
        if (_buffers[i].NeedsExternalRelease) _releaseBarriers.emplace_back(gpu::ExternalBufferBarrier{_buffers[i].Resource.Get()});
    }
}

}  // namespace detail

class RDGTransientResourcePool::Impl {
public:
    struct TextureEntry {
        gpu::TextureDescriptor Desc;
        unique_ptr<gpu::Texture> Resource;
        TextureStateTable States;
        bool Used{true};
        uint64_t UnusedFrames{}, LastSubmittedFrameId{};
    };
    struct BufferEntry {
        gpu::BufferDescriptor Desc;
        unique_ptr<gpu::Buffer> Resource;
        gpu::BufferSyncState State;
        bool Used{true};
        uint64_t UnusedFrames{}, LastSubmittedFrameId{};
    };
    RDGTransientTextureAllocation AcquireTexture(const gpu::TextureDescriptor& desc);
    void CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states) noexcept;
    Nullable<gpu::TextureView*> AcquireTextureView(const detail::RDGViewKey& key);
    struct ViewEntry {
        detail::RDGViewKey Key;
        unique_ptr<gpu::TextureView> View;
    };
    explicit Impl(gpu::Device& device) noexcept
        : Device(device), MaxBufferSize(device.GetCapability(gpu::capabilities::MaxBufferSize)) {}
    gpu::Device& Device;
    uint64_t MaxBufferSize{0};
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
                return view.Key.Target == target;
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
    return _impl->AcquireTexture(desc);
}

RDGTransientTextureAllocation RDGTransientResourcePool::Impl::AcquireTexture(const gpu::TextureDescriptor& desc) {
    RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.AcquireTexture");
    for (auto& entry : Textures) {
        if (!entry.Used && SameDescriptor(entry.Desc, desc)) {
            RADRAY_PROFILE_COUNTER_INC(TextureHits);
            RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureHits", static_cast<int64_t>(TextureHits));
            entry.Used = true;
            entry.UnusedFrames = 0;
            return {entry.Resource.get(), entry.States.UniformState().value_or(gpu::TextureSyncState{}), entry.States.Entries()};
        }
    }
    RADRAY_PROFILE_COUNTER_INC(TextureMisses);
    RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureMisses", static_cast<int64_t>(TextureMisses));
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Pool.CreateTexture");
        auto resource = Device.CreateTexture(desc);
        if (!resource) return {};
        auto& entry = Textures.emplace_back(Impl::TextureEntry{desc, resource.Release(), TextureStateTable{desc}});
        RADRAY_PROFILE_COUNTER_INC(TextureCreates);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.TextureCreates", static_cast<int64_t>(TextureCreates));
        return {entry.Resource.get(), entry.States.UniformState().value_or(gpu::TextureSyncState{}), entry.States.Entries()};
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
        const uint64_t maxBufferSize = _impl->MaxBufferSize;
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
        const auto state = gpu::BufferSyncState::Undefined();
        auto& entry = _impl->Buffers.emplace_back(Impl::BufferEntry{actualDesc, resource.Release(), state});
        RADRAY_PROFILE_COUNTER_INC(_impl->BufferCreates);
        RADRAY_PROFILE_PLOT("RadRay.RDG.Pool.BufferCreates", static_cast<int64_t>(_impl->BufferCreates));
        return {entry.Resource.get(), entry.State};
    }
}

void RDGTransientResourcePool::CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states) noexcept {
    _impl->CommitTextureState(texture, states);
}

void RDGTransientResourcePool::Impl::CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states) noexcept {
    for (auto& entry : Textures) {
        if (entry.Resource.get() != texture || !entry.Used) continue;
        entry.LastSubmittedFrameId = FrameId;
        entry.States.Publish(states, false);
        return;
    }
    RADRAY_ABORT("RDG: committing texture not borrowed from this pool");
}

void RDGTransientResourcePool::CommitTextureState(gpu::Texture* texture, gpu::TextureSyncState state) noexcept {
    for (auto& entry : _impl->Textures) {
        if (entry.Resource.get() == texture && entry.Used) {
            entry.LastSubmittedFrameId = _impl->FrameId;
            entry.States.SetAll({state});
            return;
        }
    }
    RADRAY_ABORT("RDG: committing texture not borrowed from this pool");
}

void RDGTransientResourcePool::CommitBufferState(gpu::Buffer* buffer, gpu::BufferSyncState state) noexcept {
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
    return _impl->AcquireTextureView({desc.Target, {desc.Dim, desc.Format, desc.Range, desc.Usage, desc.PixelLocalLayout}});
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
        auto view = Device.CreateTextureView(key.Descriptor());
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
    const auto& resource = Data.Textures[handle.Index];
    const auto imported = resource.Sync ? Data.ImportSync[*resource.Sync].BackBufferImport : std::nullopt;
    const auto* back = imported ? &Data.BackBufferImports[*imported] : nullptr;
    Nullable<gpu::TextureView*> view;
    if (back && back->ResolveCachedView) {
        view = back->ResolveCachedView.Get()(back->ViewCacheContext, key.Descriptor());
    } else if (!create) {
        return nullptr;
    } else if (resource.Persistent) {
        view = resource.Persistent->GetOrCreateView(Slot.GetDevice(), key.View);
    } else if (resource.Imported) {
        auto owner = Slot.GetDevice().CreateTextureView(key.Descriptor());
        if (!owner) return nullptr;
        view = owner.Get();
        Data.ViewOwners.push_back(owner.Release());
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
    _data.SeparatePlanes = slot.GetDevice().GetCapability(gpu::capabilities::IndependentDepthStencilTransitions);
    _data.MaxColorAttachments = slot.GetDevice().GetCapability(gpu::capabilities::MaxColorAttachments);
    const auto queue = slot.GetQueue().GetQueueType();
    _data.QueueStages = slot.GetDevice().GetCapabilities().Queues[static_cast<size_t>(queue)].SupportedQueueStages;
    if (!_data.QueueStages) _data.QueueStages = gpu::SupportedStages(queue);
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
    pass.SetDepthStencil(texture, gpu::TextureSyncState::DepthStencilWrite(), clearDepth ? gpu::LoadAction::Clear : gpu::LoadAction::Load, gpu::StoreAction::Store,
                         !stencil ? gpu::LoadAction::DontCare : clearStencil ? gpu::LoadAction::Clear
                                                                             : gpu::LoadAction::Load,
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

RDGTextureHandle RDGBuilder::ImportTexture(gpu::Texture* texture, gpu::TextureSyncState initialState, std::optional<gpu::TextureSyncState> finalState) {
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
    if (inserted && desc.Subresources) {
        resource.Published = desc.Subresources;
        auto states = desc.Subresources->Entries();
        if (desc.Subresources->IsUniform() && !states.empty()) states = states.first(1);
        std::pmr::polymorphic_allocator<TextureSubresourceState> allocator{&_data.MemoryResource};
        auto* copy = allocator.allocate(states.size());
        std::uninitialized_copy(states.begin(), states.end(), copy);
        resource.InitialCells = {copy, states.size()};
        resource.IsSplit = states.size() > 1;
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

RDGBufferHandle RDGBuilder::ImportBuffer(gpu::Buffer* buffer, gpu::BufferSyncState initialState, std::optional<gpu::BufferSyncState> finalState) {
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
    const auto handle = ImportTexture(desc.Target, desc.InitialState, gpu::TextureSyncState::Present());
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
    const auto finalState = buffer.IsHostVisible() ? gpu::BufferSyncState::HostWrite() : gpu::BufferSyncState::Common();
    const auto handle = ImportBuffer(buffer.GetBuffer(), buffer.IsHostVisible() ? gpu::BufferSyncState::HostWrite() : buffer.GetSubmittedState(), finalState);
    auto& resource = _data.Buffers[handle.Index];
    if (resource.Persistent && resource.Persistent.Get() != &buffer) Fail(_data, "duplicate buffer wrapper");
    resource.Persistent = &buffer;
    return handle;
}
RDGTextureHandle RDGBuilder::ImportPersistentBorrowed(GpuTexture& texture) {
    const auto finalState = texture.GetDesc().Usage.HasFlag(gpu::TextureUse::Resource) ? std::optional{gpu::TextureSyncState::ShaderRead()} : std::nullopt;
    return ImportPersistentBorrowed(texture, finalState);
}
RDGTextureHandle RDGBuilder::ImportPersistentBorrowed(GpuTexture& texture, std::optional<gpu::TextureSyncState> finalState) {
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
    const auto finalState = texture->GetDesc().Usage.HasFlag(gpu::TextureUse::Resource) ? std::optional{gpu::TextureSyncState::ShaderRead()} : std::nullopt;
    return ImportPersistentOwned(texture, finalState);
}
RDGTextureHandle RDGBuilder::ImportPersistentOwned(const IntrusivePtr<GpuTexture>& texture, std::optional<gpu::TextureSyncState> finalState) {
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
    _data.Uploads.push_back({std::move(source), MakeAccess(dst.Index, host ? gpu::BufferSyncState::HostWrite() : gpu::BufferSyncState::CopyDest(), false, true), offset, 0, {}, 0, std::pmr::vector<RDGAccess>{&_data.MemoryResource}, std::pmr::vector<RDGScatterRange>{&_data.MemoryResource}, 0});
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
            scatterAccesses.push_back(MakeAccess(dest.Buffer.Index, gpu::BufferSyncState::CopyDest(), false, true));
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
    _data.Textures[dst.Index].IsSplit = TextureSubresourceCount(desc) > 1;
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
    auto access = MakeAccess(dst.Index, gpu::TextureSyncState::CopyDest(), false, true);
    access.Cell = static_cast<uint32_t>(TextureSubresourceIndex(desc, region.MipLevel, region.ArrayLayer, gpu::TextureAspect::Color));
    _data.Uploads.push_back({std::move(source.Source), access, 0, pitch, region, imageRows, std::pmr::vector<RDGAccess>{&_data.MemoryResource}, std::pmr::vector<RDGScatterRange>{&_data.MemoryResource}, 0});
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

uint32_t RDGBuilder::AddRasterPassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGRasterPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Raster);
    User(_data, _data.Passes[index]).Callback = callback;
    User(_data, _data.Passes[index]).RasterExecute = execute;
    User(_data, _data.Passes[index]).Prepare = prepare;
    return index;
}

uint32_t RDGBuilder::AddComputePassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGComputePassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Compute);
    User(_data, _data.Passes[index]).Callback = callback;
    User(_data, _data.Passes[index]).ComputeExecute = execute;
    User(_data, _data.Passes[index]).Prepare = prepare;
    return index;
}

uint32_t RDGBuilder::AddCopyPassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGCopyPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    const auto index = AddPass(_data, name, RDGPassKind::Copy);
    User(_data, _data.Passes[index]).Callback = callback;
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
        copy.Hints &= ~gpu::ResourceHints{gpu::ResourceHint::Memoryless};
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
        AddTextureRange(_data, index, MakeAccess(texture.Index, gpu::TextureSyncState::CopySource(), true, false), *range);
        TextureAccess(_data, index, binding.Input, gpu::TextureSyncState::CopyDest(), false, true);
    }
    auto access = MakeAccess(binding.Input.Index, gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::PixelShader), true, false);
    access.Local = true;
    AddTextureRange(_data, _pass, access, binding.View.Range);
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
    colors.push_back(attachment);
    const bool load = attachment.Load == gpu::LoadAction::Load;
    auto range = attachment.View ? attachment.View->GetDesc().Range : attachment.Range;
    auto access = MakeAccess(attachment.Texture.Index, gpu::TextureSyncState::RenderTarget(), load, true);
    access.Preserve = load;
    access.Discard = attachment.Store == gpu::StoreAction::Discard;
    AddTextureRange(data, pass, access, range);
}

void AddDepthAttachment(RDGData& data, uint32_t pass, const RDGDepthAttachment& attachment) {
    RequireOpen(data);
    auto& raster = User(data, data.Passes[pass]);
    using P = gpu::PipelineStage;
    using A = gpu::AccessFlag;
    const auto& sync = attachment.State;
    const auto sampled = sync.Stages & ~gpu::PipelineStages{P::DepthStencil};
    const bool writable = sync.Layout != gpu::TextureLayout::DepthStencilRead;
    const auto expected = A::DepthStencilRead | (writable ? A::DepthStencilWrite : A::None) | (sampled ? A::ShaderRead : A::None);
    if (raster.Depth || DepthUsage(sync) == gpu::TextureViewUsage::UNKNOWN ||
        !sync.Stages.HasFlag(P::DepthStencil) || sync.Access != expected ||
        (sampled & ~(P::VertexShader | P::PixelShader | P::AllGraphics | P::AllCommands)) ||
        (sampled && sync.Layout == gpu::TextureLayout::DepthStencilWrite)) {
        Fail(data, "invalid or duplicate depth/stencil attachment");
        return;
    }
    raster.Depth = attachment;
    const auto range = attachment.View ? attachment.View->GetDesc().Range : attachment.Range;
    if (attachment.Texture.Index >= data.Textures.size() ||
        !ForTextureCells(data.Textures[attachment.Texture.Index].Desc, range, [&](uint32_t cell, gpu::TextureAspect aspect) {
            const bool stencil = aspect == gpu::TextureAspect::Stencil;
            const auto state = gpu::TextureSyncForAspect(attachment.State, aspect);
            const bool write = state.Access.HasFlag(A::DepthStencilWrite);
            const bool load = (stencil ? attachment.StencilLoad : attachment.DepthLoad) == gpu::LoadAction::Load;
            const bool discard = (stencil ? attachment.StencilStore : attachment.DepthStore) == gpu::StoreAction::Discard;
            auto access = MakeAccess(attachment.Texture.Index, state, load || !write, write);
            access.Preserve = load;
            access.Cell = cell;
            access.Discard = discard;
            AddAccess(data, pass, access);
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

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, Nullable<gpu::TextureView*> explicitView) {
    AddDepthAttachment(_data, _pass, {texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, explicitView});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, gpu::SubresourceRange range) {
    AddDepthAttachment(_data, _pass, {texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, nullptr, range});
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                                            gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                                            gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                                            gpu::DepthStencilClearValue clear, RDGAttachmentSlice slice) {
    return SetDepthStencil(texture, state, depthLoad, depthStore, stencilLoad, stencilStore, clear, slice.ToSubresourceRange());
}

RDGTiledStageBuilder::RDGTiledStageBuilder(detail::RDGData& data, uint32_t pass, uint32_t stage) noexcept
    : _data(data), _pass(pass), _stage(stage) {}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    return Access(MakeAccess(handle.Index, state, true, false));
}

RDGTiledStageBuilder& RDGTiledStageBuilder::WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    return Access(MakeAccess(handle.Index, state, false, true));
}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    return Access(MakeAccess(handle.Index, state, true, true));
}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    return ReadTexture(handle, gpu::SubresourceRange::AllSub(), state);
}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    return Access(MakeAccess(handle.Index, state, true, false), range);
}

RDGTiledStageBuilder& RDGTiledStageBuilder::WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    return WriteTexture(handle, gpu::SubresourceRange::AllSub(), state);
}

RDGTiledStageBuilder& RDGTiledStageBuilder::WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    return Access(MakeAccess(handle.Index, state, false, true), range);
}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    return ReadWriteTexture(handle, gpu::SubresourceRange::AllSub(), state);
}

RDGTiledStageBuilder& RDGTiledStageBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    return Access(MakeAccess(handle.Index, state, true, true), range);
}

RDGTiledPassBuilder::RDGTiledPassBuilder(FrameSlot& slot, RDGData& data, std::string_view name,
                                         shared_ptr<const gpu::TiledPassLayout> layout)
    : _slot(slot), _data(data), _pass(AddPass(data, name, RDGPassKind::TiledPass)) {
    auto* memory = &data.MemoryResource;
    auto* group = slot.Emplace<RDGTiledPass>(RDGTiledPass{
        std::move(layout), std::pmr::vector<RDGTiledAttachment>{memory}, std::pmr::vector<RDGTiledStage>{memory}, std::pmr::vector<gpu::BoundTiledAttachment>{memory}, std::pmr::vector<RDGTiledBoundary>{memory}});
    User(data, data.Passes[_pass]).Tiled = group;
    if (!group->Layout || !group->Layout->HasExternalDependencies() || &group->Layout->GetOwner() != &slot.GetDevice()) {
        Fail(data, "tiled pass requires a layout from the active device");
        return;
    }
    group->Attachments.resize(group->Layout->GetDescription().Attachments.size());
    group->Stages.reserve(group->Layout->GetDescription().Stages.size());
}

bool RDGTiledPassBuilder::CanMutate() const noexcept {
    const auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    if (!_data.Sealed && !group.Closed && !group.ActiveStage && !_data.Failed) return true;
    Fail(_data, "tiled group mutation outside its setup or inside a subpass");
    return false;
}

bool RDGTiledPassBuilder::CanAddStage(bool hasRecord) const noexcept {
    if (!CanMutate()) return false;
    const auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    if (hasRecord && group.Stages.size() < group.Layout->GetDescription().Stages.size()) return true;
    Fail(_data, "tiled stage requires a record callback and an available layout slot");
    return false;
}

bool RDGTiledStageBuilder::CanMutate() const noexcept {
    const auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    if (!_data.Sealed && !group.Closed && group.ActiveStage == _stage && !_data.Failed) return true;
    Fail(_data, "tiled stage mutation outside its setup");
    return false;
}

void RDGTiledStageBuilder::Finish() noexcept {
    User(_data, _data.Passes[_pass]).Tiled.Get()->ActiveStage.reset();
}

RDGTiledStageBuilder& RDGTiledStageBuilder::DeclareFullOverwrite(uint32_t attachmentIndex, gpu::TextureAspects aspects) {
    if (!CanMutate()) return *this;
    auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    if (!aspects || attachmentIndex >= group.Attachments.size() || _stage >= group.Layout->GetDescription().Stages.size()) {
        Fail(_data, "invalid full overwrite attachment or aspects");
        return *this;
    }
    const auto& subpass = group.Layout->GetDescription().Stages[_stage];
    const auto& step = group.Layout->GetUse(attachmentIndex).Steps[_stage];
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

RDGTiledPassBuilder& RDGTiledPassBuilder::BindAttachment(
    uint32_t index, RDGTextureHandle texture, RDGAttachmentSlice slice, gpu::ClearValue clear, Nullable<gpu::TextureView*> view) {
    if (!CanMutate()) return *this;
    auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    if (index >= group.Attachments.size() || group.Attachments[index].Texture.IsValid() || texture.Index >= _data.Textures.size()) {
        Fail(_data, "invalid or duplicate tiled attachment binding");
        return *this;
    }
    const auto& resource = _data.Textures[texture.Index];
    const auto& desc = resource.Desc;
    const auto& attachment = group.Layout->GetDescription().Attachments[index];
    const auto& use = group.Layout->GetUse(index);
    auto range = gpu::NormalizeSubresourceRange(desc, view ? view.Get()->GetDesc().Range : slice.ToSubresourceRange());
    // Framebuffer attachments cover both aspects of a depth/stencil image.
    // The individual input references select their shader-visible aspects.
    if (range) range->Aspects = gpu::GetTextureFormatAspects(desc.Format);
    if (!range || range->MipLevelCount != 1 || range->BaseMipLevel >= 32 ||
        (view && slice != RDGAttachmentSlice{} && range != gpu::NormalizeSubresourceRange(desc, slice.ToSubresourceRange())) ||
        (view ? view.Get()->GetDesc().Format : desc.Format) != attachment.Format || desc.SampleCount != attachment.Samples ||
        (use.Usage & ~desc.Usage) || (use.Input && group.Layout->IsNativeTiled() && !desc.Usage.HasFlag(gpu::TextureUse::PixelLocal)) ||
        (view && (!resource.Imported || view.Get()->GetDesc().Target != resource.Imported.Get()))) {
        Fail(_data, "tiled attachment format, samples, usage, view or range does not match its layout");
        return *this;
    }
    group.Attachments[index] = {texture, *range, clear, view};
    return *this;
}

RDGTiledPassBuilder& RDGTiledPassBuilder::SetExtent(uint32_t width, uint32_t height, uint32_t layers) {
    if (!CanMutate()) return *this;
    auto& user = User(_data, _data.Passes[_pass]);
    user.Width = width;
    user.Height = height;
    user.Layers = layers;
    user.Tiled.Get()->ExplicitExtent = true;
    return *this;
}

RDGTiledPassBuilder& RDGTiledPassBuilder::SetRenderArea(Rect area) {
    if (!CanMutate()) return *this;
    User(_data, _data.Passes[_pass]).RenderArea = area;
    return *this;
}

RDGTiledPassBuilder& RDGTiledPassBuilder::NeverCull() noexcept {
    if (!CanMutate()) return *this;
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

uint32_t RDGTiledPassBuilder::AddStageImpl(
    std::string_view name, void* callback, bool (*record)(const void*, RDGRasterPassContext&) noexcept,
    bool (*prepare)(void*, RDGPrepareContext&) noexcept) {
    auto& group = *User(_data, _data.Passes[_pass]).Tiled.Get();
    const auto index = static_cast<uint32_t>(group.Stages.size());
    auto* memory = &_data.MemoryResource;
    group.Stages.push_back({std::pmr::string{name, memory}, RDGAccessTable{memory}, callback, record, prepare,
                            std::pmr::vector<Nullable<gpu::TextureView*>>{memory}, std::pmr::vector<RDGTiledView>{memory}, std::pmr::vector<gpu::TextureAspects>{memory}, std::pmr::vector<MeshPassId>{memory}});
    group.ActiveStage = index;
    return index;
}

RDGTiledStageBuilder& RDGTiledStageBuilder::UseMeshPass(MeshPassId mesh) {
    if (!CanMutate()) return *this;
    if (mesh.Value == std::numeric_limits<uint32_t>::max())
        Fail(_data, "invalid tiled stage MeshPassId");
    else
        User(_data, _data.Passes[_pass]).Tiled.Get()->Stages[_stage].MeshPasses.push_back(mesh);
    return *this;
}

RDGTiledStageBuilder& RDGTiledStageBuilder::Access(RDGAccess access, gpu::SubresourceRange range) {
    if (!CanMutate()) return *this;
    const auto& pass = _data.Passes[_pass];
    auto& stage = User(_data, pass).Tiled.Get()->Stages[_stage];
    auto& table = stage.Accesses;
    const auto add = [&](uint32_t cell) {
        access.Cell = cell;
        if (!ValidAccess(_data, pass, access)) {
            Fail(_data, "invalid tiled stage non-attachment access");
            return;
        }
        auto [entry, inserted] = table.FindOrEmplace(access);
        if (inserted) return;
        if (!MergeAccess(*entry, access)) Fail(_data, "conflicting tiled stage accesses");
    };
    if (access.Texture) {
        if (access.Index >= _data.Textures.size()) {
            Fail(_data, "invalid tiled stage texture");
            return *this;
        }
        auto& resource = _data.Textures[access.Index];
        const auto normalized = gpu::NormalizeSubresourceRange(resource.Desc, range);
        if (!normalized) {
            Fail(_data, "invalid tiled stage texture range");
            return *this;
        }
        if (TextureSubresourceCount(resource.Desc) > 1 && *normalized == gpu::ResolveSubresourceRange(resource.Desc, gpu::SubresourceRange::AllSub()))
            add(RDGAccess::kWholeTextureCell);
        else {
            resource.IsSplit |= TextureSubresourceCount(resource.Desc) > 1;
            if (!ForTextureCells(resource.Desc, range, [&](uint32_t cell, gpu::TextureAspect) { add(cell); })) Fail(_data, "invalid tiled stage range");
        }
        {
            const auto usage = access.Layout == gpu::TextureLayout::ShaderRead ? gpu::TextureViewUsage::Resource : gpu::TextureViewUsage::UnorderedAccess;
            if (usage == gpu::TextureViewUsage::UnorderedAccess && range.MipLevelCount == gpu::SubresourceRange::All) range.MipLevelCount = 1;
            stage.Views.push_back({{access.Index}, {.Range = range, .Usage = usage}});
        }
    } else if (access.Index < _data.Buffers.size())
        add(0);
    else
        Fail(_data, "invalid tiled stage buffer");
    return *this;
}

namespace {

// Resolve sources are multisampled, so they cannot themselves be resolve targets.
// Evaluate the visible render area before any store/discard, in subpass order.
bool DefinedInArea(const RDGTiledPass& group, uint32_t slot, gpu::TextureAspect aspect, uint32_t view,
                   uint32_t end, bool& invalidRead) noexcept {
    const auto& desc = group.Layout->GetDescription();
    const auto& a = desc.Attachments[slot];
    const auto& use = group.Layout->GetUse(slot);
    const bool stencil = aspect == gpu::TextureAspect::Stencil;
    bool defined = (stencil ? a.StencilLoad : a.Load) != gpu::LoadAction::DontCare;
    for (uint32_t i = 0; i < end; ++i) {
        const auto& step = use.Steps[i];
        if (!(step.Views & view)) continue;
        if (step.Inputs.HasFlag(aspect) && !defined) invalidRead = true;
        const auto& full = group.Stages[i].FullOverwrites;
        if (!full.empty() && full[slot].HasFlag(aspect)) defined = true;
        const auto& sub = desc.Stages[i];
        if (sub.DepthStencilResolve.Attachment == slot && step.Writes.HasFlag(aspect)) {
            defined = DefinedInArea(group, sub.DepthStencil.Attachment, aspect, view, i + 1, invalidRead);
        }
        for (size_t j = 0; j < sub.Resolves.size(); ++j)
            if (sub.Resolves[j].Attachment == slot)
                defined = DefinedInArea(group, sub.Colors[j].Attachment, aspect, view, i + 1, invalidRead);
    }
    return defined;
}

bool BuildBoundary(RDGData& data, RDGTiledPass& group, uint32_t index, gpu::TextureAspect aspect,
                   uint32_t layer, bool partial, RDGTiledBoundary& result, bool& read) {
    const auto& layout = group.Layout->GetDescription();
    const auto& a = layout.Attachments[index];
    const auto& use = group.Layout->GetUse(index);
    const auto& binding = group.Attachments[index];
    const auto& desc = data.Textures[binding.Texture.Index].Desc;
    const bool stencil = aspect == gpu::TextureAspect::Stencil;
    auto& first = result.Entry.Sync;
    auto& last = result.Exit.Sync;
    first.Layout = stencil ? use.StencilInitial : use.Initial;
    last.Layout = stencil ? use.StencilFinal : use.Final;
    if (last.Layout == gpu::TextureLayout::Undefined) return false;
    if (!desc.Usage.HasFlag(gpu::TextureUse::Resource) && desc.Usage.HasFlag(gpu::TextureUse::PixelLocal)) {
        if (first.Layout == gpu::TextureLayout::ShaderRead) first.Layout = gpu::TextureLayout::PixelLocalRead;
        if (last.Layout == gpu::TextureLayout::ShaderRead) last.Layout = gpu::TextureLayout::PixelLocalRead;
    }
    for (auto layoutValue : {first.Layout, last.Layout}) {
        if (layoutValue == gpu::TextureLayout::ShaderRead && desc.Usage.HasFlag(gpu::TextureUse::PixelLocal)) continue;
        if (layoutValue == gpu::TextureLayout::DepthStencilRead && desc.Usage.HasFlag(gpu::TextureUse::DepthStencilWrite)) continue;
        if (!gpu::TextureSyncMatchesUsage({.Layout = layoutValue}, desc.Usage)) return false;
    }
    result.TransitionOnly = !use.IsUsed();
    const auto view = use.TransitionMask ? 1u << layer : 1u;
    const bool content = use.IsUsed() && (!use.ViewMask || (use.ViewMask & view));
    if (!content) {
        // No load or store on this layer. A layout transition is still a synchronization hazard.
        first.Stages = last.Stages = gpu::PipelineStage::AllGraphics;
        first.Access = last.Access = gpu::AccessFlag::MemoryRead | gpu::AccessFlag::MemoryWrite;
        result.Effect = first.Layout == gpu::TextureLayout::Undefined ? ContentEffect::Invalidate : ContentEffect::Preserve;
        return true;
    }
    // The render pass can transition from its declared initial layout to a
    // different layout for the first operation. Its final layout can likewise
    // differ from the last access, including an implicit attachment store.
    for (const auto& step : use.Steps) {
        if (!(step.Views & view)) continue;
        if (!first.Stages) {
            first.Stages = step.Stages;
            first.Access = gpu::AccessFlag::MemoryRead | gpu::AccessFlag::MemoryWrite;
        }
        last.Stages = step.Stages;
        last.Access = step.Access;
    }
    if (!first.Stages || !last.Stages) return false;
    const auto load = stencil ? a.StencilLoad : a.Load;
    const auto store = stencil ? a.StencilStore : a.Store;
    read = load == gpu::LoadAction::Load;
    bool invalidRead = false;
    const bool known = DefinedInArea(group, index, aspect, view, static_cast<uint32_t>(group.Stages.size()), invalidRead);
    if (invalidRead) return false;
    if (store == gpu::StoreAction::Discard || !known || (partial && first.Layout == gpu::TextureLayout::Undefined))
        result.Effect = ContentEffect::Invalidate;
    else
        result.Effect = partial ? ContentEffect::Preserve : ContentEffect::Define;
    return true;
}

bool AddStageResources(RDGData& data, uint32_t index, RDGTiledPass& group) {
    auto& table = User(data, data.Passes[index]).AccessTable;
    for (uint32_t i = 0; i < group.Stages.size(); ++i) {
        auto& stage = group.Stages[i].Accesses;
        if (std::ranges::any_of(stage.Accesses, [&](const RDGAccess& a) {
                return a.Texture && a.Cell == RDGAccess::kWholeTextureCell && data.Textures[a.Index].IsSplit;
            })) {
            auto prior = std::move(stage.Accesses);
            stage.AccessBuckets.clear();
            for (auto access : prior) {
                const bool split = access.Texture && access.Cell == RDGAccess::kWholeTextureCell && data.Textures[access.Index].IsSplit;
                const auto count = split ? data.Textures[access.Index].CellCount() : 1;
                for (uint32_t cell = 0; cell < count; ++cell) {
                    if (split) access.Cell = cell;
                    const auto [entry, added] = stage.FindOrEmplace(access);
                    if (added) continue;
                    if (!MergeAccess(*entry, access)) return false;
                }
            }
        }
        for (const auto& access : stage.Accesses) {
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
            if (!StorageAccess(*prior) || !StorageAccess(access) || prior->Layout != access.Layout) return false;
            prior->Access |= access.Access;
            for (uint32_t j = 0; j < i; ++j) {
                const auto other = group.Stages[j].Accesses.Find(access.Texture, access.Index, access.Cell);
                if (!other || (!other->Write && !access.Write)) continue;
                const auto src = other->Access & gpu::AccessFlag::ShaderWrite;
                const auto dst = access.Access;
                if (!group.Layout->CoversStorageDependency(j, i, other->Stages, access.Stages, src, dst)) return false;
            }
            prior->Write |= access.Write;
        }
    }
    return true;
}
// Expand while the group is still the tail of the declaration list. Each
// callback stays in its frame slot. The ordinary scheduler owns all RAW/WAR
// edges, culling, and resource transitions for the resulting raster passes.
uint32_t LowerTiledPass(RDGData& data, uint32_t first, RDGTiledPass& group) {
    const auto& layout = group.Layout->GetDescription();
    const bool keep = data.Passes[first].NeverCull;
    const auto& declaration = User(data, data.Passes[first]);
    auto area = declaration.RenderArea;
    if (!area && group.ExplicitExtent) area = Rect{0, 0, declaration.Width, declaration.Height};
    for (uint32_t slot = 0; slot < group.Attachments.size(); ++slot) {
        const auto& a = group.Attachments[slot];
        if (!a.Texture.IsValid()) {
            Fail(data, "unbound tiled attachment");
            return first;
        }
        const auto& use = group.Layout->GetUse(slot);
        auto& resource = data.Textures[a.Texture.Index];
        if (use.Input && (a.Range.ArrayLayerCount != 1 || (resource.Imported && !resource.Desc.Usage.HasFlag(gpu::TextureUse::Resource)))) {
            Fail(data, "lowered pixel-local inputs require a single slice and sampled usage on imports");
            return first;
        }
        if (use.Input) {
            bool invalidRead = false;
            for (const auto aspect : {gpu::TextureAspect::Color, gpu::TextureAspect::Depth, gpu::TextureAspect::Stencil})
                if (a.Range.Aspects.HasFlag(aspect))
                    DefinedInArea(group, slot, aspect, 1, static_cast<uint32_t>(group.Stages.size()), invalidRead);
            if (invalidRead) {
                Fail(data, "tiled input requires defined contents or a declared full overwrite");
                return first;
            }
        }
        if (group.ExplicitExtent && (declaration.Width > std::max(1u, resource.Desc.Width >> a.Range.BaseMipLevel) ||
                                     declaration.Height > std::max(1u, resource.Desc.Height >> a.Range.BaseMipLevel) || declaration.Layers != a.Range.ArrayLayerCount)) {
            Fail(data, "invalid lowered tiled extent or layer count");
            return first;
        }
        if (!resource.Imported) {
            if (!gpu::ValidTextureHints(resource.Desc)) {
                Fail(data, "memoryless textures require attachment-only usage");
                return first;
            }
            resource.Desc.Hints &= ~gpu::ResourceHints{gpu::ResourceHint::Memoryless};
            if (use.Input) resource.Desc.Usage |= gpu::TextureUse::Resource;
        }
        for (uint32_t previous = 0; previous < slot; ++previous) {
            const auto& other = group.Attachments[previous];
            if (a.Texture == other.Texture && a.Range.BaseMipLevel == other.Range.BaseMipLevel &&
                a.Range.BaseArrayLayer < other.Range.BaseArrayLayer + other.Range.ArrayLayerCount &&
                other.Range.BaseArrayLayer < a.Range.BaseArrayLayer + a.Range.ArrayLayerCount &&
                !group.Layout->AllowsAliasing(slot, previous)) {
                Fail(data, "overlapping tiled attachments require explicit aliasing");
                return first;
            }
        }
    }
    uint32_t index = first;
    for (uint32_t j = 0; j < group.Stages.size(); ++j) {
        auto& stage = group.Stages[j];
        const auto& spec = layout.Stages[j];
        if (j) index = AddPass(data, stage.Name, RDGPassKind::Raster);
        auto& pass = data.Passes[index];
        pass.Kind = RDGPassKind::Raster;
        pass.NeverCull = keep;
        pass.FirstStage = first;
        auto& user = User(data, pass);
        user.Name = stage.Name;
        user.RenderArea = area;
        user.Callback = stage.Callback;
        user.RasterExecute = stage.Record;
        user.Prepare = stage.Prepare;
        user.MeshPasses = std::move(stage.MeshPasses);
        user.ShaderViews = std::move(stage.Views);
        for (const auto& access : stage.Accesses.Accesses) {
            if (access.Texture) {
                for (const auto& a : group.Attachments) {
                    if (a.Texture.Index != access.Index) continue;
                    const auto cell = access.Cell == RDGAccess::kWholeTextureCell ? a.Range : TextureSubresourceAt(data.Textures[access.Index].Desc, access.Cell);
                    if (cell.BaseMipLevel == a.Range.BaseMipLevel && cell.BaseArrayLayer - a.Range.BaseArrayLayer < a.Range.ArrayLayerCount)
                        Fail(data, "stage resource overlaps a tiled attachment");
                }
            }
            AddAccess(data, index, access);
        }
        const auto actions = [&](uint32_t slot, bool stencil = false) {
            const auto& use = group.Layout->GetUse(slot);
            const auto& a = layout.Attachments[slot];
            const auto load = use.FirstStage == j ? (stencil ? a.StencilLoad : a.Load) : gpu::LoadAction::Load;
            const auto store = use.LastStage == j ? (stencil ? a.StencilStore : a.Store) : gpu::StoreAction::Store;
            return std::pair{load, store};
        };
        const auto resolve = [&](uint32_t slot) -> std::optional<RDGResolveAttachment> {
            if (slot == gpu::TiledAttachmentReference::Unused) return {};
            const auto& dest = group.Attachments[slot];
            auto access = MakeAccess(dest.Texture.Index, gpu::TextureSyncState::AttachmentResolveDest(), false, true);
            access.Preserve = false;
            access.Discard = actions(slot).second == gpu::StoreAction::Discard;
            AddTextureRange(data, index, access, dest.Range);
            return RDGResolveAttachment{dest.Texture, dest.Range, dest.View, spec.DepthResolve, spec.StencilResolve};
        };
        for (uint32_t k = 0; k < spec.Colors.size(); ++k) {
            const auto slot = spec.Colors[k].Attachment;
            const auto& a = group.Attachments[slot];
            const auto [load, store] = actions(slot);
            const auto* clear = std::get_if<gpu::ColorClearValue>(&a.Clear);
            AddColorAttachment(data, index, {k, a.Texture, load, store, clear ? *clear : gpu::ColorClearValue{}, a.View, a.Range, spec.Resolves.empty() ? std::nullopt : resolve(spec.Resolves[k].Attachment)});
        }
        if (spec.DepthStencil.Attachment != gpu::TiledAttachmentReference::Unused) {
            const auto slot = spec.DepthStencil.Attachment;
            const auto& a = group.Attachments[slot];
            const auto [load, store] = actions(slot);
            const auto [sl, ss] = actions(slot, true);
            const auto* clear = std::get_if<gpu::DepthStencilClearValue>(&a.Clear);
            const auto state = spec.DepthStencil.ReadOnly ? gpu::TextureSyncState::DepthStencilRead() : gpu::TextureSyncState::DepthStencilWrite();
            AddDepthAttachment(data, index, {a.Texture, state, load, store, sl, ss, clear ? *clear : gpu::DepthStencilClearValue{}, a.View, a.Range, resolve(spec.DepthStencilResolve.Attachment)});
        }
        for (uint32_t k = 0; k < spec.Inputs.size(); ++k) {
            const auto& ref = spec.Inputs[k];
            if (ref.Attachment == gpu::TiledAttachmentReference::Unused) continue;
            const auto& a = group.Attachments[ref.Attachment];
            auto range = a.Range;
            range.Aspects = ref.Aspects;
            const auto [load, store] = actions(ref.Attachment, range.Aspects == gpu::TextureAspect::Stencil);
            if (load != gpu::LoadAction::Load) Fail(data, "first lowered input must load defined contents");
            auto access = MakeAccess(a.Texture.Index, gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::PixelShader), true, false);
            access.Discard = store == gpu::StoreAction::Discard;
            access.Local = true;
            AddTextureRange(data, index, access, range);
            user.LocalInputs.push_back({a.Texture, a.Texture, range, {.Range = range, .Usage = gpu::TextureViewUsage::Resource}, {}, k});
        }
    }
    return index;
}
}  // namespace

RDGPassHandle RDGTiledPassBuilder::Finish() {
    if (_data.Sealed) return {};
    auto& user = User(_data, _data.Passes[_pass]);
    auto& group = *user.Tiled.Get();
    if (!group.Layout || group.Stages.size() != group.Layout->GetDescription().Stages.size() ||
        _data.Passes.size() != size_t(_pass) + 1 || _data.Failed) {
        Fail(_data, "tiled pass requires exactly one callback per subpass and cannot contain other graph nodes");
        return {};
    }
    group.Closed = true;
    if (group.Layout->IsNativeTiled()) {
        for (const auto& stage : group.Stages)
            user.MeshPasses.insert(user.MeshPasses.end(), stage.MeshPasses.begin(), stage.MeshPasses.end());
        return {_pass, &_data, _data.Generation};
    }
    const auto last = LowerTiledPass(_data, _pass, group);
    return {last, &_data, _data.Generation};
}

namespace {
void CompileTiledPass(RDGData& _data, uint32_t _pass) {
    auto& user = User(_data, _data.Passes[_pass]);
    auto& group = *user.Tiled.Get();
    if (!group.Closed || group.ActiveStage || !group.Layout || group.Stages.size() != group.Layout->GetDescription().Stages.size()) {
        Fail(_data, "incomplete tiled pass declaration");
        return;
    }
    const auto& layout = group.Layout->GetDescription();
    const bool multiview = layout.Stages.front().ViewMask != 0;
    if (!group.ExplicitExtent) {
        user.Width = user.Height = user.Layers = std::numeric_limits<uint32_t>::max();
        if (group.Attachments.empty()) Fail(_data, "an attachmentless render pass needs an explicit extent");
    }
    for (uint32_t i = 0; i < group.Attachments.size(); ++i) {
        const auto& a = group.Attachments[i];
        if (!a.Texture.IsValid()) {
            Fail(_data, "unbound tiled pass attachment");
            return;
        }
        const auto& desc = _data.Textures[a.Texture.Index].Desc;
        const uint32_t width = std::max(1u, desc.Width >> a.Range.BaseMipLevel);
        const uint32_t height = std::max(1u, desc.Height >> a.Range.BaseMipLevel);
        const auto& use = group.Layout->GetUse(i);
        if (!group.ExplicitExtent) {
            user.Width = std::min(user.Width, width);
            user.Height = std::min(user.Height, height);
            user.Layers = multiview ? 1u : std::min(user.Layers, a.Range.ArrayLayerCount);
        }
        if (user.Width > width || user.Height > height || user.Layers > a.Range.ArrayLayerCount ||
            uint32_t(std::bit_width(use.TransitionMask)) > a.Range.ArrayLayerCount) Fail(_data, "tiled attachment is smaller than the render extent or view mask");
    }
    const auto area = user.RenderArea.value_or(Rect{0, 0, user.Width, user.Height});
    if (!user.Width || !user.Height || !user.Layers || (multiview && user.Layers != 1) ||
        area.X < 0 || area.Y < 0 || !area.Width || !area.Height ||
        uint64_t(area.X) + area.Width > user.Width || uint64_t(area.Y) + area.Height > user.Height) {
        Fail(_data, "invalid tiled render area or layer count");
        return;
    }
    for (const auto i : group.Layout->AttachmentOrder()) {
        auto& a = group.Attachments[i];
        const auto& spec = layout.Attachments[i];
        for (uint32_t j = 0; j < i; ++j) {
            const auto& other = group.Attachments[j];
            if (a.Texture == other.Texture && a.Range.BaseMipLevel == other.Range.BaseMipLevel &&
                a.Range.BaseArrayLayer < other.Range.BaseArrayLayer + other.Range.ArrayLayerCount &&
                other.Range.BaseArrayLayer < a.Range.BaseArrayLayer + a.Range.ArrayLayerCount &&
                !group.Layout->AllowsAliasing(i, j)) {
                Fail(_data, "aliasing tiled attachments require disjoint lifetimes and a covering dependency");
                return;
            }
        }
        const auto& use = group.Layout->GetUse(i);
        auto& texture = _data.Textures[a.Texture.Index];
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
            else if (!desc.Usage.HasFlag(gpu::TextureUse::PixelLocal)) {
                if (roles.HasFlag(gpu::TextureUse::Resource))
                    a.ViewUsage = gpu::TextureViewUsage::Resource;
                else if (roles.HasFlag(gpu::TextureUse::UnorderedAccess))
                    a.ViewUsage = gpu::TextureViewUsage::UnorderedAccess;
                else {
                    Fail(_data, "tiled framebuffer attachment lacks image view usage");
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
            RDGTiledBoundary boundary{};
            bool read = false;
            if (!BuildBoundary(_data, group, i, aspect, layer, partial, boundary, read)) {
                Fail(_data, "incompatible tiled boundary layout or uninitialized subpass input");
                return;
            }
            const bool preserve = boundary.Effect == ContentEffect::Preserve;
            const bool discard = boundary.Effect == ContentEffect::Invalidate;
            const auto prior = user.AccessTable.Find(true, a.Texture.Index, cell);
            if (prior) {
                if (!spec.MayAlias || boundary.Entry.Sync.Layout != gpu::TextureLayout::Undefined || read) {
                    Fail(_data, "overlapping tiled attachments require explicit aliasing and a discarded second input");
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
    if (!AddStageResources(_data, _pass, group)) Fail(_data, "subpass resource overlaps an attachment or lacks a matching dependency");
}

bool PrepareTiledPass(RDGExecution& execution, RDGUserPass& user) {
    auto& group = *user.Tiled.Get();
    const auto& layout = group.Layout->GetDescription();
    if (!group.Closed || group.ActiveStage || !group.Layout ||
        group.Stages.size() != layout.Stages.size() || group.Attachments.size() != layout.Attachments.size() ||
        group.Layout->GetDescription().Stages.size() != group.Stages.size()) return false;
    group.Bound.reserve(group.Attachments.size());
    for (uint32_t i = 0; i < group.Attachments.size(); ++i) {
        auto& attachment = group.Attachments[i];
        const auto& desc = execution.Data.Textures[attachment.Texture.Index].Desc;
        const auto usage = attachment.ViewUsage;
        // A framebuffer view spans the layer range, even when the multiview
        // mask only accesses a sparse subset of the layers.
        if (!attachment.View && usage == gpu::TextureViewUsage::UNKNOWN) {
            const auto dim = attachment.Range.ArrayLayerCount > 1 || desc.Dim == gpu::TextureDimension::Dim2DArray ? gpu::TextureDimension::Dim2DArray : gpu::TextureDimension::Dim2D;
            attachment.View = execution.ResolveView(attachment.Texture, {&ResolveTexture(execution, attachment.Texture), {dim, desc.Format, attachment.Range, gpu::TextureViewUsage::PixelLocal, gpu::TextureLayout::ShaderRead}}, true);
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
        inputs.reserve(layout.Stages[i].Inputs.size());
        for (const auto& ref : layout.Stages[i].Inputs) {
            if (ref.Attachment == gpu::TiledAttachmentReference::Unused) {
                inputs.emplace_back(nullptr);
                continue;
            }
            const auto& attachment = group.Attachments[ref.Attachment];
            const auto view = attachment.View.Get()->GetDesc();
            auto range = attachment.Range;
            range.Aspects = ref.Aspects;
            const auto inputLayout = group.Layout->InputLayout(i, static_cast<uint32_t>(inputs.size()));
            auto input = execution.ResolveView(attachment.Texture, {view.Target, {view.Dim, view.Format, range, gpu::TextureViewUsage::PixelLocal, inputLayout}}, true);
            if (!input) return false;
            inputs.push_back(input);
        }
    }
    return true;
}
}  // namespace

static bool OwnsPass(const RDGData& data, RDGPassHandle handle) noexcept {
    return handle.Graph.Get() == &data && handle.Generation == data.Generation && handle.Index < data.Passes.size();
}

void RDGBuilder::AddOrderDependency(RDGPassHandle before, RDGPassHandle after) {
    RequireOpen(_data);
    if (!OwnsPass(_data, before) || !OwnsPass(_data, after) || before.Index >= after.Index) {
        Fail(_data, "order dependency must connect two declared passes in forward order");
        return;
    }
    for (uint32_t i = _data.Passes[after.Index].FirstStage.value_or(after.Index); i <= after.Index; ++i) {
        auto& deps = _data.Passes[i].OrderDependencies;
        for (uint32_t j = _data.Passes[before.Index].FirstStage.value_or(before.Index); j <= before.Index; ++j)
            if (std::find(deps.begin(), deps.end(), j) == deps.end()) deps.push_back(j);
    }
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
    if (!_data.Failed) {
        for (uint32_t index = 0; index < _data.Passes.size(); ++index) {
            if (_data.Passes[index].Kind == RDGPassKind::TiledPass) CompileTiledPass(_data, index);
            if (_data.Failed) break;
        }
    }
    if (!_data.Failed && std::ranges::any_of(_data.Textures, &RDGTexture::IsSplit)) {
        for (uint32_t i = 0; i < _data.Passes.size(); ++i)
            if (!IsUpload(_data.Passes[i])) ExpandSplitAccesses(_data, i);
    }
    _data.Sealed = true;
    if (_data.Failed || !ValidateImportSync(_data)) return nullptr;
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.Compile.ValidateResources");
        for (auto& resource : _data.Textures) {
            const auto& d = resource.Desc;
            resource.CellOffset = _data.TextureCells;
            const auto count = resource.CellCount();
            if (!count || count > std::numeric_limits<uint32_t>::max() - _data.TextureCells) {
                Fail(_data, "invalid number of texture subresources");
                return nullptr;
            }
            _data.TextureCells += count;
            if (!gpu::ValidTextureHints(d)) Fail(_data, "memoryless textures require attachment-only usage");
            if (resource.Ownership.Acquire && (resource.InitialCells.empty() ? resource.InitialState != gpu::TextureSyncState::Common() : std::ranges::any_of(resource.InitialCells, [](const auto& cell) { return cell.Sync != gpu::TextureSyncState::Common(); }))) Fail(_data, "texture acquire requires Common");
            if (resource.Ownership.Release && resource.FinalState != gpu::TextureSyncState::Common()) Fail(_data, "texture release requires Common");
            for (const auto& cell : resource.InitialCells) {
                if ((cell.Sync.Stages & ~_data.QueueStages) || !ValidImportedCell(d, cell)) Fail(_data, "incompatible imported texture subresource state");
            }
            if (resource.InitialCells.size() > 1 && UsesCoupledDepthStencilLayouts(_data, d)) {
                for (size_t i = 0; i < count / 2; ++i) {
                    const auto& depth = resource.InitialCells[i];
                    const auto& stencil = resource.InitialCells[i + count / 2];
                    if (depth.Sync != stencil.Sync) Fail(_data, "coupled depth/stencil aspects require one physical state");
                }
            }
            if (!d.Width || !d.Height || !d.DepthOrArraySize || !d.MipLevels || !d.SampleCount || d.Dim == gpu::TextureDimension::UNKNOWN || d.Format == gpu::TextureFormat::UNKNOWN ||
                (resource.Imported && (!ValidTextureState(d, resource.InitialState, true) || (resource.InitialState.Stages & ~_data.QueueStages) ||
                                       (resource.FinalState && (!resource.FinalState->IsDefined() || (resource.FinalState->Stages & ~_data.QueueStages) || !ValidTextureState(d, *resource.FinalState)))))) Fail(_data, "invalid texture descriptor or boundary state");
        }
        for (const auto& resource : _data.Buffers) {
            if ((resource.Ownership.Acquire && resource.InitialState != gpu::BufferSyncState::Common()) ||
                (resource.Ownership.Release && resource.FinalState != gpu::BufferSyncState::Common())) Fail(_data, "buffer ownership requires Common");
            if (!resource.Imported && (!gpu::IsBufferMemoryUsageValid(resource.Desc) ||
                (resource.Dynamic && (!resource.Alignment || !(resource.Desc.Usage & ~gpu::BufferUses{gpu::BufferUse::MapWrite}))))) Fail(_data, "invalid transient buffer usage or alignment");
            if ((!resource.Desc.Size && !resource.Dynamic) || (_data.Constraints.MaxBufferSize && resource.Desc.Size > _data.Constraints.MaxBufferSize && !resource.Dynamic) || (resource.Imported && (!ValidBufferState(resource.Desc, resource.InitialState) || (resource.InitialState.Stages & ~(_data.QueueStages | gpu::PipelineStage::Host)) || (resource.FinalState && (!resource.FinalState->IsDefined() || (resource.FinalState->Stages & ~(_data.QueueStages | gpu::PipelineStage::Host)) || !ValidBufferState(resource.Desc, *resource.FinalState)))))) Fail(_data, "invalid buffer descriptor or boundary state");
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
        for (size_t cell = 0; cell < texture.CellCount(); ++cell) {
            const bool defined =
                texture.InitialCells.empty() ? texture.Imported && texture.InitialState != gpu::TextureSyncState::Undefined()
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
        const auto maxColors = _data.MaxColorAttachments;
        for (const uint32_t index : declarationOrder) {
            auto& pass = _data.Passes[index];
            const auto addEdge = [index](auto& dependencies, auto& seen, uint32_t predecessor) {
                if (seen[predecessor] == index) return;
                seen[predecessor] = index;
                dependencies.push_back(predecessor);
            };
            if (pass.Kind == RDGPassKind::Raster) std::sort(User(_data, pass).Colors.begin(), User(_data, pass).Colors.end(), [](const auto& a, const auto& b) { return a.Slot < b.Slot; });
            ValidateAttachments(_data, pass, maxColors);
            for (const auto& access : Accesses(_data, pass)) {
                if (_data.Options.FullValidation && !ValidAccess(_data, pass, access, pass.Kind == RDGPassKind::TiledPass)) Fail(_data, radray::format("pass '{}': {}#{} layout {}, stages {}, access {} are incompatible with usage, access mode or pass kind", PassName(_data, pass), access.Texture ? "texture" : "buffer", access.Index, access.Layout, access.Stages, access.Access));
                if (!access.Texture && _data.Buffers[access.Index].Desc.Usage.HasFlag(gpu::BufferUse::MapWrite) &&
                    access.Write && pass.Kind != RDGPassKind::HostWrite) Fail(_data, "Upload buffers only accept Prepare writes");
                auto& lastWriter = access.Texture ? cells[AccessIndex(_data, access)].LastWriter : _data.Buffers[access.Index].LastWriter;
                const bool imported = access.Texture ? bool(_data.Textures[access.Index].Imported) : bool(_data.Buffers[access.Index].Imported);
                const bool undefined = access.Texture ? _data.Textures[access.Index].InitialState == gpu::TextureSyncState::Undefined() : _data.Buffers[access.Index].InitialState == gpu::BufferSyncState::Undefined();
                if (access.Read && (access.Texture ? !cells[AccessIndex(_data, access)].Defined : !lastWriter && (!imported || undefined))) Fail(_data, "resource read before initialization");
                if (access.Texture && (access.Write || access.Discard)) {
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
            for (const auto& cell : std::span{cells}.subspan(resource.CellOffset, resource.CellCount())) {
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
                if (source.Desc.Hints.HasFlag(gpu::ResourceHint::Memoryless)) {
                    Fail(_data, "a live snapshot requires a non-transient attachment-only source");
                    return nullptr;
                }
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
    RADRAY_PROFILE_PLOT("RadRay.RDG.AlivePasses", static_cast<int64_t>(_data.ScheduledPasses.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.ExecutionGroups", static_cast<int64_t>(_data.Groups.size()));
    RADRAY_PROFILE_PLOT("RadRay.RDG.AliveMeshPasses", static_cast<int64_t>(_data.AliveMeshPasses.size()));
    return _slot.Emplace<CompiledRDG>(_data);
}

CompiledRDG::CompiledRDG(detail::RDGData& data) noexcept : _data(data) {}
void CompiledRDG::ExecutionDeleter::operator()(detail::RDGExecution* execution) const noexcept {
    std::pmr::polymorphic_allocator<>{&execution->Data.MemoryResource}.delete_object(execution);
}
CompiledRDG::~CompiledRDG() noexcept = default;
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
    size_t aliveUploads = 0, viewCount = 0;
    for (const auto index : _data.ScheduledPasses) {
        const auto& pass = _data.Passes[index];
        if (IsUpload(pass)) {
            ++aliveUploads;
            continue;
        }
        const auto& user = User(_data, pass);
        viewCount += user.ShaderViews.size() + user.Colors.size() + user.Depth.has_value() + user.LocalInputs.size();
        if (pass.Kind == RDGPassKind::TiledPass) {
            const auto& tiled = *user.Tiled.Get();
            viewCount += tiled.Attachments.size();
            for (const auto& stage : tiled.Layout->GetDescription().Stages) viewCount += stage.Inputs.size();
        }
    }
    execution.Views.reserve(viewCount);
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
                        if (!resource.Imported || resource.InitialState == gpu::BufferSyncState::Undefined()) return false;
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
                else if (!Prepared(execution, pass).ActualSize && (!resource.Imported || resource.InitialState == gpu::BufferSyncState::Undefined()))
                    return false;
                if (upload.UploadOffset > sizes[access.Index] || Prepared(execution, pass).ActualSize > sizes[access.Index] - upload.UploadOffset) return false;
                if (pass.Kind == RDGPassKind::Upload && upload.UploadOffset % std::max(uint64_t{1}, constraints.BufferCopyAlignment)) return false;
            }
        }
    }
    execution.States.Initialize();
    execution.Slices.resize(_data.Buffers.size());
    std::pmr::vector<UploadAllocation> direct(_data.Buffers.size(), &_data.ScratchResource);
    std::pmr::vector<gpu::BufferSyncState> reads(_data.Buffers.size(), &_data.ScratchResource);
    std::pmr::vector<uint32_t> uploadCounts{&_data.ScratchResource};
    if (aliveUploads) uploadCounts.resize(_data.TextureCells + _data.Buffers.size());
    if (aliveUploads || !_data.Buffers.empty()) {
        for (const auto index : _data.ScheduledPasses) {
            const auto& pass = _data.Passes[index];
            for (const auto& access : Accesses(_data, pass)) {
                if (!access.Texture && !access.Write) reads[access.Index] = gpu::MergeReadOnlyBufferSync(reads[access.Index], {access.Stages, access.Access});
                if (pass.Kind == RDGPassKind::Upload) ++uploadCounts[AccessIndex(_data, access)];
            }
        }
    }
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.RDG.AcquireResources");
        for (size_t i = 0; i < _data.Textures.size(); ++i) {
            auto& resource = _data.Textures[i];
            if (!resource.Alive) continue;
            const auto allocation = resource.Imported ? RDGTransientTextureAllocation{resource.Imported, resource.InitialState, resource.InitialCells} : pool.AcquireTexture(resource.Desc);
            if (!allocation.Texture) return false;
            execution.States.BindTexture(static_cast<uint32_t>(i), allocation.Texture.Get(), allocation.LastState, allocation.Subresources);
        }
        for (size_t i = 0; i < _data.Buffers.size(); ++i) {
            const auto& resource = _data.Buffers[i];
            if (!resource.Alive || !sizes[i]) continue;
            if (resource.Dynamic) {
                const auto usage = resource.Desc.Usage;
                const auto resolvedReads = reads[i].IsDefined() ? reads[i] : BufferReads(usage);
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
        if (!IsUpload(pass)) {
            for (const auto& view : User(_data, pass).ShaderViews)
                if (!ResolveTextureView(execution, view.Texture, view.Request, true)) return false;
        }
        if (pass.Kind == RDGPassKind::TiledPass && !PrepareTiledPass(execution, User(_data, pass))) return false;
        if (pass.Kind == RDGPassKind::Raster) {
            auto& raster = User(_data, pass);
            for (auto& binding : raster.LocalInputs) {
                binding.PreparedView = ResolveTextureView(execution, binding.Input, binding.View, true);
                if (!binding.PreparedView) return false;
            }
            for (auto& color : raster.Colors) {
                color.View = ResolveAttachmentView(execution, color, gpu::TextureViewUsage::RenderTarget);
                if (!color.View) return false;
            }
            if (raster.Depth) {
                auto& depth = *raster.Depth;
                depth.View = ResolveAttachmentView(execution, depth, DepthUsage(depth.State));
                if (!depth.View) return false;
            }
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
        if (pass.Kind == RDGPassKind::TiledPass) {
            RDGPrepareContext context{execution};
            for (auto& stage : User(_data, pass).Tiled.Get()->Stages) {
                execution.Stage = &stage;
                if (!stage.Prepare(stage.Callback, context)) return false;
            }
            execution.Stage = nullptr;
        }
        if (!IsUpload(pass) && User(_data, pass).Prepare) {
            RADRAY_PROFILE_SCOPE_N("RadRay.RDG.PrepareBindings");
            RDGPrepareContext context{execution};
            if (!User(_data, pass).Prepare.Get()(User(_data, pass).Callback.Get(), context)) return false;
        }
    }
    if (!staging.Flush() || !dynamic.Flush()) return false;
    execution.States.PrepareBarriers(staging, dynamic, execution.PreparedUploads, uploadCounts);
    if (!execution.States.GetAcquireBarriers().empty() || !execution.States.GetReleaseBarriers().empty()) {
        execution.External = slot.GetDevice().GetExtension<gpu::ExternalResourceExtension>();
        if (!execution.External) return false;
    }
    const bool vulkan = slot.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan;
    for (auto& group : _data.Groups) {
        if (group.Kind == RDGPassKind::Raster) {
            execution.Pass = &_data.Passes[group.Passes.front()];
            const auto& first = _data.Passes[group.Passes.front()];
            const auto& last = _data.Passes[group.Passes.back()];
            group.Colors.reserve(User(_data, first).Colors.size());
            for (size_t i = 0; i < User(_data, first).Colors.size(); ++i) {
                const auto& a = User(_data, first).Colors[i];
                group.Colors.push_back({a.View.Get(), a.Load, User(_data, last).Colors[i].Store, a.Clear});
                if (a.Resolve) {
                    auto dest = ResolveAttachmentView(execution, *a.Resolve, gpu::TextureViewUsage::RenderTarget);
                    if (!dest) return false;
                    group.Colors.back().ResolveTarget = dest;
                }
            }
            if (User(_data, first).Depth) {
                const auto& a = *User(_data, first).Depth;
                group.Depth = {a.View.Get(), a.DepthLoad, User(_data, last).Depth->DepthStore, a.StencilLoad, User(_data, last).Depth->StencilStore, a.Clear};
                if (a.Resolve) {
                    auto dest = ResolveAttachmentView(execution, *a.Resolve, gpu::TextureViewUsage::DepthWrite);
                    if (!dest) return false;
                    group.Depth->Resolve = gpu::DepthStencilResolveDescriptor{dest.Get(), a.Resolve->Depth, a.Resolve->Stencil};
                }
            }
            if (vulkan) {
                if (!execution.Vulkan) execution.Vulkan = slot.GetDevice().GetExtension<gpu::VulkanExtension>();
                if (!execution.Vulkan) return false;
                auto reservation = execution.Vulkan->PrepareRenderPass(RasterScope(_data, group));
                if (!reservation) return false;
                group.Reservation = reservation.Release();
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
            if (group.Kind == RDGPassKind::TiledPass) {
                for (const auto& stage : User(_data, _data.Passes[index]).Tiled.Get()->Stages) result.emplace_back(stage.Name);
                continue;
            }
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
    const auto append = [&](uint32_t width) {
        ++next;
        if (width > 1) {
            emit(first, next - first);
            next += width - 1;
            first = next;
        }
    };
    for (const auto& group : data.Groups) {
        if (group.Kind == RDGPassKind::TiledPass) {
            const auto& stages = User(data, data.Passes[group.Passes.front()]).Tiled.Get()->Layout->GetDescription().Stages;
            for (size_t i = 0; i < stages.size(); ++i) {
                // The first and last timestamps are outside the render pass.
                const auto width = stages[i].GetTimestampQueryWidth();
                append(i ? width : 1u);
                append(i + 1 < stages.size() ? width : 1u);
            }
            continue;
        }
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
    const auto acquires = execution.States.GetAcquireBarriers();
    size_t acquired = 0;
    const auto acquireUntil = [&](size_t end) {
        if (end == acquired) return true;
        const auto batch = acquires.subspan(acquired, end - acquired);
        acquired = end;
        return execution.External->AcquireOwnership(&command, batch);
    };
    if (!acquireUntil(execution.States.GetBeginAcquireEnd())) return false;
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
        if (!acquireUntil(group.AcquireEnd)) return false;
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
        } else if (group.Kind == RDGPassKind::TiledPass) {
            auto& user = User(_data, first);
            const auto& native = *user.Tiled.Get();
            execution.Pass = &first;
            auto encoder = native.Layout->BeginTiledPass(command, {.Width = user.Width, .Height = user.Height, .Layers = user.Layers, .RenderArea = user.RenderArea, .Name = user.Name, .AllowUavWrites = group.Uav}, native.Bound);
            if (!encoder) return false;
            RDGRasterPassContext context{execution, *encoder};
            for (uint32_t i = 0; i < native.Stages.size(); ++i) {
                const auto width = passTimestamps ? native.Layout->GetDescription().Stages[i].GetTimestampQueryWidth() : 1u;
                if (i) {
                    if (!native.Layout->NextTiledStage(*encoder)) {
                        result = false;
                        break;
                    }
                    timestamp(gpu::QueryPipelineStage::Top, width);
                }
                encoder->SetStencilReference(0);
                const auto& stage = native.Stages[i];
                execution.Stage = &stage;
                RADRAY_PROFILE_SCOPE_DYN(stage.Name);
                command.PushDebugGroup(stage.Name);
                result = stage.Record(stage.Callback, context) && native.Layout->IsStageValid(*encoder, i);
                command.PopDebugGroup();
                if (!result) break;
                if (i + 1 < native.Stages.size()) timestamp(gpu::QueryPipelineStage::Bottom, width);
            }
            execution.Stage = nullptr;
            command.EndRenderPass(encoder.Release());
        } else {
            const auto scope = RasterScope(_data, group);
            auto encoder = group.Reservation ? execution.Vulkan->BeginRenderPass(&command, scope, *group.Reservation)
                                             : command.BeginRenderPass(scope);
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
    if (!acquireUntil(acquires.size())) return false;
    if (!execution.States.GetFinalBarriers().empty()) command.ResourceBarrier(execution.States.GetFinalBarriers());
    const auto releases = execution.States.GetReleaseBarriers();
    if (!releases.empty() && !execution.External->ReleaseOwnership(&command, releases)) return false;
    _recordedQueries = passTimestamps;
    _recorded = true;
    return true;
}

RDGSubmitPlan::RDGSubmitPlan(FrameSlot& slot, const gpu::CommandQueueSubmitDescriptor& prepared,
                             const gpu::VulkanSubmitDescriptor& vulkan, std::span<const RDGBackBufferImportDescriptor> imports)
    : _slot(slot),
      _commands(prepared.CmdBuffers.begin(), prepared.CmdBuffers.end(), &slot.GetMemoryResource()),
      _waits(prepared.WaitFences.begin(), prepared.WaitFences.end(), &slot.GetMemoryResource()),
      _signals(prepared.SignalFences.begin(), prepared.SignalFences.end(), &slot.GetMemoryResource()),
      _vulkan(vulkan), _imports(imports) {
    if (imports.size() == 1 && imports.front().LatencyFrameId) {
        const auto id = *imports.front().LatencyFrameId;
        if (!id) RADRAY_ABORT("RDG: invalid latency frame ID");
        if (slot.GetDevice().GetBackend() == gpu::GpuBackend::Vulkan) _vulkan.LatencyFrameId = id;
    }
}

void RDGSubmitPlan::AddWaitFence(gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages) {
    if (!fence || !gpu::AreWaitStagesSupported(_slot.GetQueue().GetQueueType(), dstStages)) RADRAY_ABORT("RDG: invalid submit-time wait");
    MergeWait(_waits, fence, value, dstStages);
}

void RDGSubmitPlan::AddSignalFence(gpu::Fence* fence, uint64_t value) {
    if (!MergeSignal(_signals, fence, value)) RADRAY_ABORT("RDG: invalid or conflicting submit-time signal");
}

std::span<const RDGBackBufferImportDescriptor> RDGSubmitPlan::GetBackBufferImports() const noexcept { return _imports; }

void RDGSubmitPlan::PrependCommandBuffer(gpu::CommandBuffer& command) {
    _commands.insert(_commands.begin(), &command);
}

gpu::CommandQueueSubmitDescriptor RDGSubmitPlan::Build() const noexcept {
    return {.CmdBuffers = _commands, .WaitFences = _waits, .SignalFences = _signals};
}

gpu::VulkanSubmitDescriptor RDGSubmitPlan::BuildVulkan() const noexcept { return _vulkan; }

bool RDGSubmitPlan::HasVulkanSemaphores() const noexcept {
    return !_vulkan.WaitSemaphores.empty() || !_vulkan.SignalSemaphores.empty();
}

bool RDGSubmitPlan::Submit(gpu::CommandQueue& queue) const noexcept {
    if (!HasVulkanSemaphores() && !_vulkan.LatencyFrameId) return queue.Submit(Build());
    const auto extension = _slot.GetDevice().GetExtension<gpu::VulkanExtension>();
    return extension && extension->Submit(&queue, Build(), BuildVulkan());
}

bool RDGSubmitPlan::Submit() const noexcept { return Submit(_slot.GetQueue()); }

RDGSubmitPlan CompiledRDG::CreateSubmitPlan(std::span<gpu::CommandBuffer* const> cmdBuffers) const {
    if (!_recorded || _committed) RADRAY_ABORT("RDG: create the submit plan after Record and before commit");
    return RDGSubmitPlan{_execution->Slot,
                         {.CmdBuffers = cmdBuffers, .WaitFences = _data.Waits, .SignalFences = _data.Signals},
                         {.WaitSemaphores = _execution->AcquireWaits, .SignalSemaphores = _execution->PresentSignals},
                         _data.BackBufferImports};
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
        if (!resource.Imported) execution.Pool.CommitTextureState(physical.Resource.Get(), states);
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
    return inputs[token._binding].PreparedView;
}

RDGPrepareContext::RDGPrepareContext(detail::RDGExecution& execution) noexcept : _execution(execution) {}
Nullable<gpu::TextureView*> RDGPrepareContext::ResolvePixelLocal(uint32_t slot) const noexcept {
    if (_execution.Stage) return slot < _execution.Stage.Get()->Inputs.size() ? _execution.Stage.Get()->Inputs[slot] : nullptr;
    if (!_execution.Pass || _execution.Pass->Kind != RDGPassKind::Raster) return nullptr;
    for (const auto& input : User(_execution.Data, *_execution.Pass).LocalInputs)
        if (input.InputSlot == slot) return input.PreparedView;
    return nullptr;
}
Nullable<gpu::TextureView*> RDGRasterPassContext::ResolvePixelLocal(uint32_t slot) const noexcept {
    if (_execution.Stage) return slot < _execution.Stage.Get()->Inputs.size() ? _execution.Stage.Get()->Inputs[slot] : nullptr;
    if (!_execution.Pass || _execution.Pass->Kind != RDGPassKind::Raster) return nullptr;
    for (const auto& input : User(_execution.Data, *_execution.Pass).LocalInputs)
        if (input.InputSlot == slot) return input.PreparedView;
    return nullptr;
}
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
    return inputs[token._binding].PreparedView;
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

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadIndexedIndirectCount(RDGBufferHandle arguments, RDGBufferHandle count) {
    ReadBuffer(arguments, gpu::BufferSyncState::Indirect());
    if (arguments != count) ReadBuffer(count, gpu::BufferSyncState::Indirect());
    return *this;
}
RDGRasterPassBuilder& RDGRasterPassBuilder::ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, false, range);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, false, true, range);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, true, range);
    return *this;
}

RDGRasterPassBuilder& RDGRasterPassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state) {
    BufferAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, false);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, false, range);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, false, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, false, true, range);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, true);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state) {
    TextureAccess(_data, _pass, handle, state, true, true, range);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadBuffer(RDGBufferHandle handle) {
    BufferAccess(_data, _pass, handle, gpu::BufferSyncState::CopySource(), true, false);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::WriteBuffer(RDGBufferHandle handle) {
    BufferAccess(_data, _pass, handle, gpu::BufferSyncState::CopyDest(), false, true);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadTexture(RDGTextureHandle handle) {
    TextureAccess(_data, _pass, handle, gpu::TextureSyncState::CopySource(), true, false);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range) {
    TextureAccess(_data, _pass, handle, gpu::TextureSyncState::CopySource(), true, false, range);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::WriteTexture(RDGTextureHandle handle) {
    return WriteTexture(handle, gpu::SubresourceRange::AllSub());
}

RDGCopyPassBuilder& RDGCopyPassBuilder::WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range) {
    TextureAccess(_data, _pass, handle, gpu::TextureSyncState::CopyDest(), false, true, range);
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::NeverCull() noexcept {
    RequireOpen(_data);
    _data.Passes[_pass].NeverCull = true;
    return *this;
}

}  // namespace radray
