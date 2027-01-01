#pragma once

#include <concepts>
#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <radray/nullable.h>
#include <radray/scope_guard.h>
#include <radray/runtime/gpu_resource.h>
#include <radray/runtime/mesh_draw_command.h>
#include <radray/types.h>
#include <radray/viewport.h>
#include <radray/intrusive_ptr.h>
#include <radray/gpu/types.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/runtime/frame_slot.h>
#include <radray/runtime/dynamic_buffer_arena.h>
#include <radray/runtime/staging_buffer_pool.h>

namespace radray {

struct RDGBufferSlice {
    Nullable<gpu::Buffer*> Buffer{nullptr};
    uint64_t Offset{0};
    uint64_t Size{0};
};

using RDGTextureViewDescriptor = GpuTextureViewKey;

class RDGAttachmentSlice {
public:
    uint32_t MipLevel{0};
    uint32_t BaseArrayLayer{0};
    uint32_t ArrayLayerCount{gpu::SubresourceRange::All};
    constexpr gpu::SubresourceRange ToSubresourceRange(gpu::TextureAspects aspects = {}) const noexcept {
        return {BaseArrayLayer, ArrayLayerCount, MipLevel, 1, aspects};
    }
    friend constexpr bool operator==(const RDGAttachmentSlice&, const RDGAttachmentSlice&) noexcept = default;
};

class RDGBlackboard final {
public:
    explicit RDGBlackboard(FrameSlot& slot);
    RDGBlackboard(const RDGBlackboard&) = delete;
    RDGBlackboard& operator=(const RDGBlackboard&) = delete;

    template <class T, class... Args>
    Nullable<T*> Emplace(Args&&... args) {
        const std::type_index key{typeid(T)};
        if (!_entries.try_emplace(key, nullptr).second) return nullptr;
        auto rollback = MakeScopeGuard([&]() noexcept { _entries.erase(key); });
        auto* value = _slot.Emplace<T>(std::forward<Args>(args)...);
        _entries.at(key) = value;
        rollback.Dismiss();
        return value;
    }

    template <class T>
    Nullable<T*> Get() const noexcept {
        const auto entry = _entries.find(typeid(T));
        return entry == _entries.end() ? nullptr : static_cast<T*>(entry->second);
    }
private:
    FrameSlot& _slot;
    std::pmr::unordered_map<std::type_index, void*> _entries;
};

struct RDGDeviceConstraints {
    uint64_t BufferCopyAlignment{1};
    uint64_t TexturePlacementAlignment{1};
    uint64_t TexturePitchAlignment{1};
    uint64_t CBufferSizeAlignment{1};
    uint64_t CBufferOffsetAlignment{1};
    uint64_t StorageOffsetAlignment{1};
    uint64_t TexelOffsetAlignment{1};
    uint64_t MaxBufferSize{0};
    uint64_t MaxCBufferRange{0};
    uint64_t MaxStorageRange{0};
};

struct RDGCompileOptions {
    bool FullValidation{true};
};

struct RDGTransientBufferDescriptor {
    uint64_t Size{0};
    gpu::BufferUses Usage{gpu::BufferUse::UNKNOWN};
    gpu::ResourceHints Hints{};
};

struct RDGDynamicBufferDescriptor {
    uint64_t MaxSize{0};
    gpu::BufferUses Usage{gpu::BufferUse::CBuffer};
    uint64_t Alignment{1};
    DynamicBufferResidency Residency{DynamicBufferResidency::PreferDevice};
};

class RDGUploadPrepareContext final {
public:
    RDGUploadPrepareContext(FrameSlot& slot, std::span<const MeshPassId> passes) noexcept;
    std::span<const MeshPassId> GetAliveMeshPasses() const noexcept;
    MeshPassFrameDrawList& GetPassDrawList(MeshPassId pass) noexcept;
    uint64_t GetFrameId() const noexcept;
    uint32_t GetSlotIndex() const noexcept;

private:
    FrameSlot& _slot;
    std::span<const MeshPassId> _passes;
};

struct RDGUploadWriteContext {
    std::span<byte> Bytes;
    uint64_t Size;
    uint64_t RowPitch{0};
    uint64_t RowBytes{0};
    uint32_t Rows{1};
    uint32_t Depth{1};  // Rows is the number of block rows per tightly staged slice.
};

class RDGUploadSource final {
public:
    RDGUploadSource() noexcept = default;
    RDGUploadSource(RDGUploadSource&&) noexcept = default;
    RDGUploadSource& operator=(RDGUploadSource&&) noexcept = default;
    RDGUploadSource(const RDGUploadSource&) = delete;
    RDGUploadSource& operator=(const RDGUploadSource&) = delete;
    // 借用到 Prepare 消费结束；SnapshotBytes 是唯一立即复制 payload 的入口。
    static RDGUploadSource BorrowedBytes(std::span<const byte> bytes) noexcept;
    static RDGUploadSource OwnedBytes(vector<byte>&& bytes) noexcept;
    static RDGUploadSource SnapshotBytes(std::span<const byte> bytes);

    template <class T>
    static RDGUploadSource Generated(uint64_t maxSize, T context,
                                     bool (*write)(const T&, RDGUploadWriteContext&) noexcept,
                                     std::type_identity_t<Nullable<uint64_t (*)(T&, RDGUploadPrepareContext&) noexcept>> layout = nullptr) {
        class Generator {
        public:
            T Context;
            bool (*Write)(const T&, RDGUploadWriteContext&) noexcept;
            Nullable<uint64_t (*)(T&, RDGUploadPrepareContext&) noexcept> Layout;
        };
        constexpr bool kInlineGenerator = sizeof(Generator) <= 64 &&
                                          alignof(Generator) <= alignof(std::max_align_t) &&
                                          std::is_nothrow_move_constructible_v<Generator>;
        RDGUploadSource result;
        result._maxSize = maxSize;
        auto& source = result._storage.emplace<GeneratedSource>();
        if constexpr (kInlineGenerator) {
            ::new (static_cast<void*>(source.Storage)) Generator{std::move(context), write, layout};
            source.Layout = [](void* ptr, RDGUploadPrepareContext& ctx, uint64_t maximum) noexcept {
                auto& generator = *std::launder(reinterpret_cast<Generator*>(ptr));
                return generator.Layout ? generator.Layout.Get()(generator.Context, ctx) : maximum;
            };
            source.Write = [](const void* ptr, RDGUploadWriteContext& ctx) noexcept {
                const auto& generator = *std::launder(reinterpret_cast<const Generator*>(ptr));
                return generator.Write(generator.Context, ctx);
            };
            source.Move = [](void* dst, void* src) noexcept {
                auto* from = std::launder(reinterpret_cast<Generator*>(src));
                ::new (dst) Generator(std::move(*from));
                std::destroy_at(from);
            };
            source.Destroy = [](void* ptr) noexcept {
                std::destroy_at(std::launder(reinterpret_cast<Generator*>(ptr)));
            };
        } else {
            auto* heapPtr = new Generator{std::move(context), write, layout};
            ::new (static_cast<void*>(source.Storage)) Generator*(heapPtr);
            source.Layout = [](void* ptr, RDGUploadPrepareContext& ctx, uint64_t maximum) noexcept {
                auto* generator = *std::launder(reinterpret_cast<Generator**>(ptr));
                return generator->Layout ? generator->Layout.Get()(generator->Context, ctx) : maximum;
            };
            source.Write = [](const void* ptr, RDGUploadWriteContext& ctx) noexcept {
                const auto* generator = *std::launder(reinterpret_cast<Generator* const*>(ptr));
                return generator->Write(generator->Context, ctx);
            };
            source.Move = [](void* dst, void* src) noexcept {
                auto* generator = *std::launder(reinterpret_cast<Generator**>(src));
                ::new (dst) Generator*(generator);
            };
            source.Destroy = [](void* ptr) noexcept {
                auto* generator = *std::launder(reinterpret_cast<Generator**>(ptr));
                delete generator;
            };
        }
        return result;
    }
    uint64_t GetMaxSize() const noexcept;
    uint64_t PrepareLayout(RDGUploadPrepareContext& context) noexcept;
    bool Write(RDGUploadWriteContext& context, uint64_t sourceRowPitch = 0, uint32_t sourceRowsPerImage = 0) const noexcept;
    void ReleaseSource() noexcept;

private:
    class GeneratedSource final {
    public:
        GeneratedSource() noexcept = default;
        GeneratedSource(GeneratedSource&& other) noexcept;
        GeneratedSource& operator=(GeneratedSource&& other) noexcept;
        GeneratedSource(const GeneratedSource&) = delete;
        GeneratedSource& operator=(const GeneratedSource&) = delete;
        ~GeneratedSource() noexcept;
        void Reset() noexcept;

        alignas(std::max_align_t) byte Storage[64]{};
        Nullable<uint64_t (*)(void*, RDGUploadPrepareContext&, uint64_t) noexcept> Layout{nullptr};
        Nullable<bool (*)(const void*, RDGUploadWriteContext&) noexcept> Write{nullptr};
        void (*Move)(void*, void*) noexcept {nullptr};
        void (*Destroy)(void*) noexcept {nullptr};
    };
    std::variant<std::span<const byte>, vector<byte>, GeneratedSource> _storage;
    uint64_t _maxSize{0};
};

class RDGTextureUploadSource final {
public:
    static RDGTextureUploadSource BorrowedBytes(std::span<const byte> bytes, uint64_t sourceRowPitch = 0, uint32_t rowsPerImage = 0) noexcept;
    static RDGTextureUploadSource OwnedBytes(vector<byte>&& bytes, uint64_t sourceRowPitch = 0, uint32_t rowsPerImage = 0) noexcept;
    static RDGTextureUploadSource SnapshotBytes(std::span<const byte> bytes, uint64_t sourceRowPitch = 0, uint32_t rowsPerImage = 0);
    template <class T>
    static RDGTextureUploadSource Generated(uint64_t size, T data, bool (*write)(const T&, RDGUploadWriteContext&) noexcept) {
        return {RDGUploadSource::Generated(size, std::move(data), write), 0};
    }
    RDGUploadSource Source;
    uint64_t SourceRowPitch;
    uint32_t RowsPerImage{0};
};

namespace detail {
inline constexpr uint32_t kRDGLinearAccessThreshold = 16;
inline constexpr uint32_t kRDGInvalidAccessSlot = std::numeric_limits<uint32_t>::max();

struct RDGAccess {
    static constexpr uint32_t kWholeTextureCell = std::numeric_limits<uint32_t>::max();
    bool Texture{false};
    uint32_t Index{0};
    gpu::PipelineStages Stages{};
    gpu::AccessFlags Access{};
    gpu::TextureLayout Layout{gpu::TextureLayout::Undefined};
    bool Read{false};
    bool Write{false};
    bool Preserve{false};
    uint32_t Cell{0};
    bool Discard{false};
    bool Local{false};
    bool RenderAttachment{false};
};

class RDGAccessTable {
public:
    explicit RDGAccessTable(std::pmr::memory_resource* memory) noexcept;
    RDGAccessTable(RDGAccessTable&&) noexcept = default;
    RDGAccessTable& operator=(RDGAccessTable&&) = default;
    RDGAccessTable(const RDGAccessTable&) = delete;
    RDGAccessTable& operator=(const RDGAccessTable&) = delete;

    Nullable<RDGAccess*> Find(bool texture, uint32_t index, uint32_t cell = 0) noexcept;
    Nullable<const RDGAccess*> Find(bool texture, uint32_t index, uint32_t cell = 0) const noexcept;
    std::pair<RDGAccess*, bool> FindOrEmplace(const RDGAccess& access);

    std::pmr::vector<RDGAccess> Accesses;
    std::pmr::vector<uint32_t> AccessBuckets;

private:
    void Rehash(size_t bucketCount);
};

struct RDGData;
struct RDGExecution;
RDGDeviceConstraints QueryRDGDeviceConstraints(const gpu::Device& device) noexcept;
}  // namespace detail

class RDGPassHandle {
public:
    uint32_t Index{std::numeric_limits<uint32_t>::max()};
    Nullable<const detail::RDGData*> Graph{nullptr};
    uint64_t Generation{};
    constexpr bool IsValid() const noexcept { return Index != std::numeric_limits<uint32_t>::max(); }
    friend constexpr bool operator==(RDGPassHandle, RDGPassHandle) = default;
};

class RDGTextureHandle {
public:
    uint32_t Index{std::numeric_limits<uint32_t>::max()};
    constexpr bool IsValid() const noexcept { return Index != std::numeric_limits<uint32_t>::max(); }
    friend constexpr bool operator==(RDGTextureHandle, RDGTextureHandle) = default;
};

class RDGPixelLocalToken {
public:
    RDGPixelLocalToken() noexcept = default;

private:
    friend class RDGRasterPassBuilder;
    friend class RDGPrepareContext;
    friend class RDGRasterPassContext;
    Nullable<const detail::RDGData*> _graph{nullptr};
    uint64_t _generation{};
    uint32_t _pass{}, _binding{};
};

class RDGBufferHandle {
public:
    uint32_t Index{std::numeric_limits<uint32_t>::max()};
    constexpr bool IsValid() const noexcept { return Index != std::numeric_limits<uint32_t>::max(); }
    friend constexpr bool operator==(RDGBufferHandle, RDGBufferHandle) = default;
};

struct RDGTransientTextureAllocation {
    Nullable<gpu::Texture*> Texture{nullptr};
    gpu::TextureSyncState LastState{gpu::TextureSyncState::Undefined()};
    std::span<const TextureSubresourceState> Subresources{};
};

struct RDGTransientBufferAllocation {
    Nullable<gpu::Buffer*> Buffer{nullptr};
    gpu::BufferSyncState LastState{gpu::BufferSyncState::Undefined()};
};

class RDGTransientResourcePool final {
public:
    explicit RDGTransientResourcePool(gpu::Device& device) noexcept;
    ~RDGTransientResourcePool() noexcept;
    RDGTransientResourcePool(const RDGTransientResourcePool&) = delete;
    RDGTransientResourcePool& operator=(const RDGTransientResourcePool&) = delete;

    // 仅在本槽上一帧工作完成且命令存储已重置后调用。
    // Submissions on one queue may share resources. Keep every frame >= oldestInFlight alive.
    void BeginFrame(uint64_t frameId = 0, uint64_t oldestInFlight = 1) noexcept;
    // 释放池内资源所有者前，所有引用它们的命令存储必须先重置。
    void Clear() noexcept;
    RDGTransientTextureAllocation AcquireTexture(const gpu::TextureDescriptor& desc);
    RDGTransientBufferAllocation AcquireBuffer(const gpu::BufferDescriptor& desc);
    void CommitTextureState(gpu::Texture* texture, gpu::TextureSyncState finalState) noexcept;
    void CommitTextureState(gpu::Texture* texture, std::span<const TextureSubresourceState> states) noexcept;
    void CommitBufferState(gpu::Buffer* buffer, gpu::BufferSyncState finalState) noexcept;
    Nullable<gpu::TextureView*> AcquireTextureView(const gpu::TextureViewDescriptor& desc);

private:
    friend struct detail::RDGExecution;
    friend class CompiledRDG;
    class Impl;
    unique_ptr<Impl> _impl;
};

class RDGPrepareContext final {
public:
    Nullable<gpu::TextureView*> ResolvePixelLocal(uint32_t slot) const noexcept;
    Nullable<gpu::TextureView*> ResolvePixelLocal(RDGPixelLocalToken token) const noexcept;
    explicit RDGPrepareContext(detail::RDGExecution& execution) noexcept;
    FrameSlot& GetSlot() noexcept;
    RDGBufferSlice ResolveBuffer(RDGBufferHandle handle) const noexcept;
    gpu::Texture& Resolve(RDGTextureHandle handle) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept;

private:
    detail::RDGExecution& _execution;
};

class RDGRasterPassContext final {
public:
    Nullable<gpu::TextureView*> ResolvePixelLocal(uint32_t slot) const noexcept;
    Nullable<gpu::TextureView*> ResolvePixelLocal(RDGPixelLocalToken token) const noexcept;
    gpu::GraphicsCommandEncoder& GetEncoder() noexcept;
    uint64_t GetFrameId() const noexcept;
    uint32_t GetSlotIndex() const noexcept;
    std::span<const VisibleMeshDrawCommand> GetVisibleCommands(MeshPassId pass) const noexcept;
    // 仅可解析本 Pass 已声明的资源；借用随命令 epoch 结束而失效。
    gpu::Texture& Resolve(RDGTextureHandle handle) const noexcept;
    RDGBufferSlice ResolveBuffer(RDGBufferHandle handle) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept;

private:
    friend class CompiledRDG;
    RDGRasterPassContext(detail::RDGExecution& execution, gpu::GraphicsCommandEncoder& encoder) noexcept;
    detail::RDGExecution& _execution;
    gpu::GraphicsCommandEncoder& _encoder;
};

class RDGComputePassContext final {
public:
    gpu::ComputeCommandEncoder& GetEncoder() noexcept;
    uint64_t GetFrameId() const noexcept;
    uint32_t GetSlotIndex() const noexcept;
    std::span<const VisibleMeshDrawCommand> GetVisibleCommands(MeshPassId pass) const noexcept;
    gpu::Texture& Resolve(RDGTextureHandle handle) const noexcept;
    RDGBufferSlice ResolveBuffer(RDGBufferHandle handle) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, gpu::TextureViewUsage usage) const noexcept;
    Nullable<gpu::TextureView*> ResolveView(RDGTextureHandle handle, const RDGTextureViewDescriptor& view) const noexcept;

private:
    friend class CompiledRDG;
    RDGComputePassContext(detail::RDGExecution& execution, gpu::ComputeCommandEncoder& encoder) noexcept;
    detail::RDGExecution& _execution;
    gpu::ComputeCommandEncoder& _encoder;
};

class RDGCopyPassContext final {
public:
    gpu::CommandBuffer& GetCommandBuffer() noexcept;
    uint64_t GetFrameId() const noexcept;
    uint32_t GetSlotIndex() const noexcept;
    std::span<const VisibleMeshDrawCommand> GetVisibleCommands(MeshPassId pass) const noexcept;
    gpu::Texture& Resolve(RDGTextureHandle handle) const noexcept;
    RDGBufferSlice ResolveBuffer(RDGBufferHandle handle) const noexcept;

private:
    friend class CompiledRDG;
    explicit RDGCopyPassContext(detail::RDGExecution& execution) noexcept;
    detail::RDGExecution& _execution;
};

namespace detail {
// The slot owns callbacks, including those shared by a tiled stage and its lowered pass.
template <class T, class Context>
struct PassCallback {
    T Data;
    bool (*Record)(const T&, Context&) noexcept;
    Nullable<bool (*)(T&, RDGPrepareContext&) noexcept> Prepare;

    // Register during construction so failed graph allocation unwinds Data before
    // FrameSlot links this object into its destruction list.
    template <class Register>
    PassCallback(T&& data, decltype(Record) record, decltype(Prepare) prepare, Register&& registerPass)
        : Data(std::move(data)), Record(record), Prepare(prepare) {
        registerPass(this, Execute, PrepareBindings);
    }

    static bool Execute(const void* ptr, Context& context) noexcept {
        const auto& callback = *static_cast<const PassCallback*>(ptr);
        return callback.Record(callback.Data, context);
    }
    static bool PrepareBindings(void* ptr, RDGPrepareContext& context) noexcept {
        auto& callback = *static_cast<PassCallback*>(ptr);
        return !callback.Prepare || callback.Prepare.Get()(callback.Data, context);
    }
};

template <class T, class Context, class Builder, class Register>
std::pair<uint32_t, T&> EmplacePassCallback(FrameSlot& slot, T&& data, bool (*record)(const T&, Context&) noexcept,
                                            Nullable<bool (*)(T&, RDGPrepareContext&) noexcept> prepare,
                                            Builder& builder, Register registration, std::string_view name) {
    uint32_t index{};
    auto* callback = slot.Emplace<PassCallback<T, Context>>(std::move(data), record, prepare, [&](auto* ptr, auto execute, auto bindings) {
        index = (builder.*registration)(name, ptr, execute, bindings);
    });
    return {index, callback->Data};
}
}  // namespace detail

class RDGTiledStageBuilder final {
public:
    RDGTiledStageBuilder(const RDGTiledStageBuilder&) = delete;
    RDGTiledStageBuilder(RDGTiledStageBuilder&&) = delete;
    RDGTiledStageBuilder& operator=(const RDGTiledStageBuilder&) = delete;
    RDGTiledStageBuilder& operator=(RDGTiledStageBuilder&&) = delete;
    // The caller guarantees full coverage of each selected aspect in every active view.
    RDGTiledStageBuilder& DeclareFullOverwrite(uint32_t attachmentIndex, gpu::TextureAspects aspects);
    RDGTiledStageBuilder& UseMeshPass(MeshPassId mesh);
    // Shader access scopes also determine the required explicit dependencies
    // between subpasses sharing a storage resource.
    RDGTiledStageBuilder& ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state);
    RDGTiledStageBuilder& WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::VertexShader | gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::VertexShader | gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));
    RDGTiledStageBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));

private:
    friend class RDGTiledPassBuilder;
    bool CanMutate() const noexcept;
    void Finish() noexcept;
    RDGTiledStageBuilder(detail::RDGData& data, uint32_t pass, uint32_t stage) noexcept;
    RDGTiledStageBuilder& Access(detail::RDGAccess access, gpu::SubresourceRange range = {});
    detail::RDGData& _data;
    uint32_t _pass, _stage;
};

class RDGTiledPassBuilder final {
public:
    RDGTiledPassBuilder(const RDGTiledPassBuilder&) = delete;
    RDGTiledPassBuilder(RDGTiledPassBuilder&&) = delete;
    RDGTiledPassBuilder& operator=(const RDGTiledPassBuilder&) = delete;
    RDGTiledPassBuilder& operator=(RDGTiledPassBuilder&&) = delete;
    // An imported view supplies its range. A non-default slice must agree with it.
    RDGTiledPassBuilder& BindAttachment(uint32_t index, RDGTextureHandle texture, RDGAttachmentSlice slice = {},
                                        gpu::ClearValue clear = {}, Nullable<gpu::TextureView*> view = nullptr);
    RDGTiledPassBuilder& SetExtent(uint32_t width, uint32_t height, uint32_t layers = 1);
    RDGTiledPassBuilder& SetRenderArea(Rect area);
    RDGTiledPassBuilder& NeverCull() noexcept;

    template <class T, class Setup>
    requires std::invocable<Setup&, RDGTiledStageBuilder&, T&>
    void AddStage(std::string_view name, T data, Setup&& setup,
                  bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                  std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        if (!CanAddStage(record != nullptr)) return;
        auto [index, value] = detail::EmplacePassCallback(_slot, std::move(data), record, prepare, *this, &RDGTiledPassBuilder::AddStageImpl, name);
        RDGTiledStageBuilder stage{_data, _pass, index};
        setup(stage, value);
        stage.Finish();
    }

    template <class T>
    void AddStage(std::string_view name, T data, bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                  std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        AddStage(name, std::move(data), [](RDGTiledStageBuilder&, T&) {}, record, prepare);
    }

private:
    friend class RDGBuilder;
    bool CanMutate() const noexcept;
    bool CanAddStage(bool hasRecord) const noexcept;
    RDGTiledPassBuilder(FrameSlot& slot, detail::RDGData& data, std::string_view name,
                        shared_ptr<const gpu::TiledPassLayout> layout);
    uint32_t AddStageImpl(std::string_view name, void* callback,
                          bool (*record)(const void*, RDGRasterPassContext&) noexcept,
                          bool (*prepare)(void*, RDGPrepareContext&) noexcept);
    RDGPassHandle Finish();
    FrameSlot& _slot;
    detail::RDGData& _data;
    uint32_t _pass;
};

class RDGRasterPassBuilder final {
public:
    RDGPassHandle GetHandle() const noexcept;
    // The slice names one mip and one layer. An omitted layer count selects one.
    RDGPixelLocalToken ReadPixelLocal(RDGTextureHandle texture, RDGAttachmentSlice slice = {0, 0, 1});
    RDGPixelLocalToken ReadPixelLocalSnapshot(RDGTextureHandle texture, RDGAttachmentSlice slice = {0, 0, 1});
    RDGRasterPassBuilder& WriteColor(uint32_t slot, RDGPixelLocalToken snapshot, gpu::LoadAction load = gpu::LoadAction::Load,
                                     gpu::StoreAction store = gpu::StoreAction::Store, gpu::ColorClearValue clear = {});
    RDGRasterPassBuilder& SetRenderArea(Rect area);
    RDGRasterPassBuilder& UseMeshPass(MeshPassId pass);
    RDGRasterPassBuilder& ReadIndexedIndirectCount(RDGBufferHandle arguments, RDGBufferHandle count);
    RDGRasterPassBuilder& ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state);
    RDGRasterPassBuilder& WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::VertexShader | gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::VertexShader | gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader));
    RDGRasterPassBuilder& WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                     gpu::ColorClearValue clear = {}, Nullable<gpu::TextureView*> explicitView = nullptr);
    RDGRasterPassBuilder& WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                     gpu::ColorClearValue clear, gpu::SubresourceRange range);
    RDGRasterPassBuilder& WriteColor(uint32_t slot, RDGTextureHandle texture, gpu::LoadAction load, gpu::StoreAction store,
                                     gpu::ColorClearValue clear, RDGAttachmentSlice slice);
    RDGRasterPassBuilder& SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                          gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                          gpu::LoadAction stencilLoad = gpu::LoadAction::DontCare,
                                          gpu::StoreAction stencilStore = gpu::StoreAction::Discard,
                                          gpu::DepthStencilClearValue clear = {}, Nullable<gpu::TextureView*> explicitView = nullptr);
    RDGRasterPassBuilder& SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                          gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                          gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                          gpu::DepthStencilClearValue clear, gpu::SubresourceRange range);
    RDGRasterPassBuilder& SetDepthStencil(RDGTextureHandle texture, gpu::TextureSyncState state,
                                          gpu::LoadAction depthLoad, gpu::StoreAction depthStore,
                                          gpu::LoadAction stencilLoad, gpu::StoreAction stencilStore,
                                          gpu::DepthStencilClearValue clear, RDGAttachmentSlice slice);
    RDGRasterPassBuilder& NeverCull() noexcept;

private:
    friend class RDGBuilder;
    RDGPixelLocalToken DeclarePixelLocal(RDGTextureHandle texture, RDGAttachmentSlice slice, bool snapshot);
    RDGRasterPassBuilder(detail::RDGData& data, uint32_t pass) noexcept;
    detail::RDGData& _data;
    uint32_t _pass;
};

class RDGComputePassBuilder final {
public:
    RDGPassHandle GetHandle() const noexcept;
    RDGComputePassBuilder& ReadBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::ShaderRead(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& WriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& ReadWriteBuffer(RDGBufferHandle handle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageReadWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& ReadTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& WriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& ReadWriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range, gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::ComputeShader));
    RDGComputePassBuilder& NeverCull() noexcept;

private:
    friend class RDGBuilder;
    RDGComputePassBuilder(detail::RDGData& data, uint32_t pass) noexcept;
    detail::RDGData& _data;
    uint32_t _pass;
};

class RDGCopyPassBuilder final {
public:
    RDGPassHandle GetHandle() const noexcept;
    RDGCopyPassBuilder& ReadTexture(RDGTextureHandle handle);
    RDGCopyPassBuilder& ReadTexture(RDGTextureHandle handle, gpu::SubresourceRange range);
    RDGCopyPassBuilder& WriteTexture(RDGTextureHandle handle);
    RDGCopyPassBuilder& WriteTexture(RDGTextureHandle handle, gpu::SubresourceRange range);
    RDGCopyPassBuilder& ReadBuffer(RDGBufferHandle handle);
    RDGCopyPassBuilder& WriteBuffer(RDGBufferHandle handle);
    RDGCopyPassBuilder& NeverCull() noexcept;

private:
    friend class RDGBuilder;
    RDGCopyPassBuilder(detail::RDGData& data, uint32_t pass) noexcept;
    detail::RDGData& _data;
    uint32_t _pass;
};

class RDGBackBufferImportDescriptor {
public:
    gpu::Texture* Target{nullptr};
    gpu::TextureSyncState InitialState{gpu::TextureSyncState::Undefined()};
    Nullable<gpu::VulkanBinarySemaphore*> VulkanAcquireSemaphore{nullptr};
    Nullable<gpu::VulkanBinarySemaphore*> VulkanReleaseSemaphore{nullptr};
    std::optional<uint64_t> AcquiredFrameId{};
    // Single-window present ID captured at acquire. RDG uses implicit Vulkan submission attribution.
    std::optional<uint64_t> LatencyFrameId{};
    using ViewResolver = Nullable<gpu::TextureView*> (*)(Nullable<void*>, const gpu::TextureViewDescriptor&) noexcept;
    using SubmissionCallback = void (*)(Nullable<void*>, uint64_t slotIndex) noexcept;
    Nullable<void*> ViewCacheContext{nullptr};
    Nullable<ViewResolver> ResolveCachedView{nullptr};
    Nullable<void*> SubmissionContext{nullptr};
    Nullable<SubmissionCallback> OnSubmitted{nullptr};
    friend bool operator==(const RDGBackBufferImportDescriptor&, const RDGBackBufferImportDescriptor&) noexcept = default;
};

// 提交计划借用帧槽。Build 和 BuildVulkan 分别返回通用部分和 Vulkan 部分，
// 其中的 span 在计划修改或销毁前有效。使用 Submit 一并提交两部分。
class RDGSubmitPlan final {
public:
    RDGSubmitPlan(const RDGSubmitPlan&) = delete;
    RDGSubmitPlan& operator=(const RDGSubmitPlan&) = delete;
    RDGSubmitPlan(RDGSubmitPlan&&) noexcept = default;
    void AddWaitFence(gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages = gpu::PipelineStage::AllCommands);
    void AddSignalFence(gpu::Fence* fence, uint64_t value);
    void PrependCommandBuffer(gpu::CommandBuffer& command);
    gpu::CommandQueueSubmitDescriptor Build() const noexcept;
    gpu::VulkanSubmitDescriptor BuildVulkan() const noexcept;
    bool HasVulkanSemaphores() const noexcept;
    bool Submit(gpu::CommandQueue& queue) const noexcept;
    bool Submit() const noexcept;
    std::span<const RDGBackBufferImportDescriptor> GetBackBufferImports() const noexcept;

private:
    friend class CompiledRDG;
    RDGSubmitPlan(FrameSlot& slot, const gpu::CommandQueueSubmitDescriptor& prepared,
                  const gpu::VulkanSubmitDescriptor& vulkan, std::span<const RDGBackBufferImportDescriptor> imports);
    FrameSlot& _slot;
    std::pmr::vector<gpu::CommandBuffer*> _commands;
    std::pmr::vector<gpu::FenceWaitDescriptor> _waits;
    std::pmr::vector<gpu::FenceSignalDescriptor> _signals;
    gpu::VulkanSubmitDescriptor _vulkan;
    std::span<const RDGBackBufferImportDescriptor> _imports;
};

class CompiledRDG final {
public:
    explicit CompiledRDG(detail::RDGData& data) noexcept;
    std::span<const MeshPassId> GetAliveMeshPasses() const noexcept;
    // Prepare、Record、CommitSubmittedStates 各一次；Record 要求命令已 Begin。
    // 失败使本帧不可恢复；不支持重试、状态回滚或部分提交。
    ~CompiledRDG() noexcept;
    bool Prepare(FrameSlot& slot, RDGTransientResourcePool& transientPool, StagingBufferPool& stagingPool, DynamicBufferArena& dynamicArena) noexcept;
    vector<string> GetRecordedPassNames() const;
    // 查询 0/1 留给整帧。多视图可能占用额外的查询槽。
    uint64_t GetTimestampQueryCount() const noexcept;
    bool Record(gpu::CommandBuffer& commandBuffer, Nullable<gpu::QueryPool*> passTimestamps = nullptr) noexcept;
    // 按整帧和 GetRecordedPassNames 的顺序紧密写入每对起止时间戳，跳过多视图的额外槽位。
    bool ResolveTimestamps(gpu::CommandBuffer& command, gpu::QueryPool& queries, gpu::Buffer& destination) const noexcept;
    RDGSubmitPlan CreateSubmitPlan(std::span<gpu::CommandBuffer* const> cmdBuffers) const;
    void CommitSubmittedStates() noexcept;

private:
    friend class RDGBuilder;
    class ExecutionDeleter {
    public:
        void operator()(detail::RDGExecution* execution) const noexcept;
    };
    detail::RDGData& _data;
    unique_ptr<detail::RDGExecution, ExecutionDeleter> _execution;
    Nullable<gpu::QueryPool*> _recordedQueries{nullptr};
    bool _prepareAttempted{false}, _prepared{false}, _recordAttempted{false}, _recorded{false}, _committed{false};
};

// 外部队列所有权屏障方向。
class RDGExternalOwnership {
public:
    bool Acquire{false};
    bool Release{false};
    friend bool operator==(const RDGExternalOwnership&, const RDGExternalOwnership&) = default;
};

struct RDGFenceSync {
    gpu::Fence* Target{nullptr};
    uint64_t Value{0};
};

struct RDGTextureImportDescriptor {
    gpu::Texture* Target{nullptr};
    gpu::TextureSyncState InitialState{gpu::TextureSyncState::Undefined()};
    std::optional<gpu::TextureSyncState> FinalState{};
    std::optional<RDGFenceSync> WaitFence{};
    std::optional<RDGFenceSync> SignalFence{};
    RDGExternalOwnership Ownership{};
    // Borrowed until submission. Initial states are snapshotted during import.
    Nullable<TextureStateTable*> Subresources{nullptr};
};

struct RDGBufferUploadDestination {
    RDGBufferHandle Buffer{};
    std::span<const gpu::BufferRange> Ranges{};
};

struct RDGBufferImportDescriptor {
    gpu::Buffer* Target{nullptr};
    gpu::BufferSyncState InitialState{gpu::BufferSyncState::Undefined()};
    std::optional<gpu::BufferSyncState> FinalState{};
    std::optional<RDGFenceSync> WaitFence{};
    std::optional<RDGFenceSync> SignalFence{};
    RDGExternalOwnership Ownership{};
};

// 构图器和编译后的图借用槽内存储，直到槽位回收。
// PassData 随图清理；Prepare 可修改，Record 只读；借用输入保持到消费完成。
class RDGBuilder final {
public:
    // 要求当前槽已 BeginFrame；图声明、编译和 Prepare 使用同一槽。
    explicit RDGBuilder(FrameSlot& slot, RDGCompileOptions options = {}) noexcept;
    RDGBuilder(FrameSlot& slot, RDGDeviceConstraints constraints, RDGCompileOptions options = {}) noexcept;
    RDGBuilder(const RDGBuilder&) = delete;
    RDGBuilder& operator=(const RDGBuilder&) = delete;

    RDGTextureHandle ImportTexture(gpu::Texture* texture, gpu::TextureSyncState initialState,
                                   std::optional<gpu::TextureSyncState> finalState = std::nullopt);
    RDGBufferHandle ImportBuffer(gpu::Buffer* buffer, gpu::BufferSyncState initialState,
                                 std::optional<gpu::BufferSyncState> finalState = std::nullopt);
    RDGTextureHandle ImportTexture(const RDGTextureImportDescriptor& desc);
    RDGBufferHandle ImportBuffer(const RDGBufferImportDescriptor& desc);
    // 图像和可选视图缓存由图借用至提交完成。
    const FrameSlot& GetFrameSlot() const noexcept;
    RDGTextureHandle ImportBackBuffer(const RDGBackBufferImportDescriptor& desc);
    void AddWaitFence(gpu::Fence* fence, uint64_t value, gpu::PipelineStages dstStages = gpu::PipelineStage::AllCommands);
    void AddSignalFence(gpu::Fence* fence, uint64_t value);
    RDGTextureHandle CreateTexture(const gpu::TextureDescriptor& desc);
    RDGBlackboard& GetBlackboard() noexcept;
    bool IsDynamicBuffer(RDGBufferHandle buffer) const noexcept;
    // 动态缓冲描述给出大小上限与首选内存域，ResolveBuffer 提供实际切片。
    std::optional<gpu::BufferDescriptor> GetBufferDescriptor(RDGBufferHandle buffer) const noexcept;
    std::optional<gpu::TextureDescriptor> GetTextureDescriptor(RDGTextureHandle texture) const noexcept;
    RDGPassHandle AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value);
    RDGPassHandle AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value, gpu::SubresourceRange range, std::optional<Rect> renderArea = std::nullopt);
    RDGPassHandle AddClearColor(RDGTextureHandle texture, gpu::ColorClearValue value, RDGAttachmentSlice slice, std::optional<Rect> renderArea = std::nullopt);
    RDGPassHandle AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, bool clearDepth = true, bool clearStencil = true);
    RDGPassHandle AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, gpu::SubresourceRange range,
                                       bool clearDepth = true, bool clearStencil = true, std::optional<Rect> renderArea = std::nullopt);
    RDGPassHandle AddClearDepthStencil(RDGTextureHandle texture, gpu::DepthStencilClearValue value, RDGAttachmentSlice slice,
                                       bool clearDepth = true, bool clearStencil = true, std::optional<Rect> renderArea = std::nullopt);
    RDGBufferHandle CreateBuffer(const RDGTransientBufferDescriptor& desc);
    RDGBufferHandle CreateDynamicBuffer(const RDGDynamicBufferDescriptor& desc, RDGUploadSource source);
    RDGBufferHandle ImportPersistentBorrowed(GpuBuffer& buffer);
    RDGTextureHandle ImportPersistentBorrowed(GpuTexture& texture);
    RDGTextureHandle ImportPersistentBorrowed(GpuTexture& texture, std::optional<gpu::TextureSyncState> finalState);
    RDGBufferHandle ImportPersistentOwned(const IntrusivePtr<GpuBuffer>& buffer);
    RDGTextureHandle ImportPersistentOwned(const IntrusivePtr<GpuTexture>& texture);
    RDGTextureHandle ImportPersistentOwned(const IntrusivePtr<GpuTexture>& texture, std::optional<gpu::TextureSyncState> finalState);
    RDGPassHandle CopyBuffer(RDGBufferHandle src, uint64_t srcOffset, RDGBufferHandle dst, uint64_t dstOffset, uint64_t size);
    RDGPassHandle UploadBuffer(RDGBufferHandle dst, uint64_t dstOffset, RDGUploadSource source);
    // 同一调用内发往同一目标缓冲的区间不得重叠；source 字节按 destinations 中各区间顺序紧密排列。
    RDGPassHandle UploadBuffers(std::span<const RDGBufferUploadDestination> destinations, RDGUploadSource source);
    RDGPassHandle UploadTexture(RDGTextureHandle dst, const gpu::TextureRegion2D& region, RDGTextureUploadSource source);
    void AddOrderDependency(RDGPassHandle before, RDGPassHandle after);
    void AddOrderBarrier(RDGPassHandle barrier);
    template <class Setup>
    requires std::invocable<Setup&, RDGTiledPassBuilder&>
    RDGPassHandle AddTiledPass(std::string_view name, shared_ptr<const gpu::TiledPassLayout> layout, Setup&& setup);
    void MarkOutput(RDGTextureHandle texture);
    void MarkOutput(RDGBufferHandle buffer);

    template <class T>
    RDGRasterPassBuilder AddRasterPass(std::string_view name, T data,
                                       bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                                       std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        return AddRasterPass(name, std::move(data), [](RDGRasterPassBuilder&, T&) {}, record, prepare);
    }

    template <class T, class Setup>
    requires std::invocable<Setup&, RDGRasterPassBuilder&, T&>
    RDGRasterPassBuilder AddRasterPass(std::string_view name, T data, Setup&& setup,
                                       bool (*record)(const T&, RDGRasterPassContext&) noexcept,
                                       std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        auto [index, value] = detail::EmplacePassCallback(_slot, std::move(data), record, prepare, *this, &RDGBuilder::AddRasterPassImpl, name);
        RDGRasterPassBuilder builder{_data, index};
        setup(builder, value);
        return builder;
    }

    template <class T>
    RDGComputePassBuilder AddComputePass(std::string_view name, T data,
                                         bool (*record)(const T&, RDGComputePassContext&) noexcept,
                                         std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        return AddComputePass(name, std::move(data), [](RDGComputePassBuilder&, T&) {}, record, prepare);
    }

    template <class T, class Setup>
    requires std::invocable<Setup&, RDGComputePassBuilder&, T&>
    RDGComputePassBuilder AddComputePass(std::string_view name, T data, Setup&& setup,
                                         bool (*record)(const T&, RDGComputePassContext&) noexcept,
                                         std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        auto [index, value] = detail::EmplacePassCallback(_slot, std::move(data), record, prepare, *this, &RDGBuilder::AddComputePassImpl, name);
        RDGComputePassBuilder builder{_data, index};
        setup(builder, value);
        return builder;
    }

    template <class T>
    RDGCopyPassBuilder AddCopyPass(std::string_view name, T data,
                                   bool (*record)(const T&, RDGCopyPassContext&) noexcept,
                                   std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        return AddCopyPass(name, std::move(data), [](RDGCopyPassBuilder&, T&) {}, record, prepare);
    }

    template <class T, class Setup>
    requires std::invocable<Setup&, RDGCopyPassBuilder&, T&>
    RDGCopyPassBuilder AddCopyPass(std::string_view name, T data, Setup&& setup,
                                   bool (*record)(const T&, RDGCopyPassContext&) noexcept,
                                   std::type_identity_t<Nullable<bool (*)(T&, RDGPrepareContext&) noexcept>> prepare = nullptr) {
        auto [index, value] = detail::EmplacePassCallback(_slot, std::move(data), record, prepare, *this, &RDGBuilder::AddCopyPassImpl, name);
        RDGCopyPassBuilder builder{_data, index};
        setup(builder, value);
        return builder;
    }

    // 执行一次 CPU 校验与裁剪；声明无效时记录日志并返回空值。
    Nullable<CompiledRDG*> Compile();

private:
    uint32_t AddRasterPassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGRasterPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept);
    uint32_t AddComputePassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGComputePassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept);
    uint32_t AddCopyPassImpl(std::string_view name, void* callback, bool (*execute)(const void*, RDGCopyPassContext&) noexcept, bool (*prepare)(void*, RDGPrepareContext&) noexcept);
    FrameSlot& _slot;
    detail::RDGData& _data;
    RDGBlackboard& _blackboard;
};

template <class Setup>
requires std::invocable<Setup&, RDGTiledPassBuilder&>
RDGPassHandle RDGBuilder::AddTiledPass(std::string_view name, shared_ptr<const gpu::TiledPassLayout> layout, Setup&& setup) {
    RDGTiledPassBuilder group{_slot, _data, name, std::move(layout)};
    setup(group);
    return group.Finish();
}

}  // namespace radray
