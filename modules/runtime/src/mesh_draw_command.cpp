#include <radray/runtime/mesh_draw_command.h>

#include <algorithm>
#include <limits>
#include <utility>

#include <radray/profiler.h>

namespace radray {
namespace {

bool ValidateVertexBuffer(const gpu::VertexBufferView& view) noexcept {
    if (!view.Target || !view.Target->IsValid() || view.Size == 0 || view.Size > std::numeric_limits<uint32_t>::max()) return false;
    const auto desc = view.Target->GetDesc();
    return desc.Usage.HasFlag(gpu::BufferUse::Vertex) && view.Offset <= desc.Size && view.Size <= desc.Size - view.Offset;
}

bool ValidateParameterSets(std::span<const MeshShaderParameterBinding> bindings) noexcept {
    for (size_t index = 0; index < bindings.size(); ++index) {
        const auto& binding = bindings[index];
        if (!binding.ParameterSet || !binding.ParameterSet->IsValid()) return false;
        for (size_t previous = 0; previous < index; ++previous) {
            if (bindings[previous].GroupIndex == binding.GroupIndex) return false;
        }
        for (size_t offset = 0; offset < binding.DynamicOffsets.size(); ++offset) {
            for (size_t previous = 0; previous < offset; ++previous) {
                if (binding.DynamicOffsets[previous].BindingId == binding.DynamicOffsets[offset].BindingId &&
                    binding.DynamicOffsets[previous].ArrayIndex == binding.DynamicOffsets[offset].ArrayIndex) return false;
            }
        }
    }
    return true;
}

bool ValidateSubmitArgs(const MeshPassSubmitArgs& submitArgs) noexcept {
    return ValidateParameterSets(submitArgs.ParameterSets);
}

bool SameVertexBufferView(const gpu::VertexBufferView& a, const gpu::VertexBufferView& b) noexcept {
    return a.Target == b.Target && a.Offset == b.Offset && a.Size == b.Size;
}

bool SameIndexBufferView(const gpu::IndexBufferView& a, const gpu::IndexBufferView& b) noexcept {
    return a.Target == b.Target && a.Offset == b.Offset && a.Stride == b.Stride;
}

bool SameParameterBinding(const MeshShaderParameterBinding& a, const MeshShaderParameterBinding& b) noexcept {
    return a.GroupIndex == b.GroupIndex && a.ParameterSet.Get() == b.ParameterSet.Get() && a.DynamicOffsets == b.DynamicOffsets;
}

bool SamePushConstants(const MeshPushConstantCommandBinding& a, const MeshPushConstantCommandBinding& b) noexcept {
    return a.PushConstantId == b.PushConstantId && a.Offset == b.Offset && a.Data == b.Data;
}

struct MeshDrawCommandStateCache {
    Nullable<gpu::GraphicsPipelineState*> Pipeline{nullptr};
    Nullable<gpu::PipelineLayout*> Layout{nullptr};
    std::optional<gpu::IndexBufferView> IndexBuffer{};
    std::optional<uint8_t> StencilReference{};
    array<gpu::VertexBufferView, 32> BoundVertexSlots{};
    uint32_t BoundVertexMask{0};
    Nullable<const MeshDrawCommandBindingStorage*> LastVertexStorage{nullptr};
    uint32_t LastVertexBuffersIndex{kInvalidBindingIndex};
    Nullable<const MeshDrawCommandBindingStorage*> LastPayloadStorage{nullptr};
    uint32_t LastPayloadIndex{kInvalidBindingIndex};
    Nullable<const MeshPushConstantCommandBinding*> BoundPushConstants{nullptr};
    InlineVector<MeshShaderParameterBinding, 4> CommandParameterSets;

    void OnPipelineChanged(gpu::GraphicsPipelineState* pipeline, Nullable<gpu::PipelineLayout*> layout, bool sameLayout) noexcept {
        Pipeline = pipeline;
        Layout = layout;
        BoundVertexMask = 0;
        LastVertexStorage = nullptr;
        LastVertexBuffersIndex = kInvalidBindingIndex;
        if (!sameLayout) {
            LastPayloadStorage = nullptr;
            LastPayloadIndex = kInvalidBindingIndex;
            BoundPushConstants = nullptr;
            CommandParameterSets.clear();
        }
    }

    bool UpdateVertexBuffer(const gpu::VertexBufferBinding& binding) noexcept {
        if (binding.Binding >= BoundVertexSlots.size()) return true;
        const auto bit = uint32_t{1} << binding.Binding;
        auto& slot = BoundVertexSlots[binding.Binding];
        if ((BoundVertexMask & bit) && SameVertexBufferView(slot, binding.View)) return false;
        slot = binding.View;
        BoundVertexMask |= bit;
        return true;
    }

    bool UpdateParameterSet(const MeshShaderParameterBinding& binding) {
        const auto found = std::find_if(CommandParameterSets.begin(), CommandParameterSets.end(), [&](const MeshShaderParameterBinding& cached) {
            return cached.GroupIndex == binding.GroupIndex;
        });
        if (found != CommandParameterSets.end()) {
            if (SameParameterBinding(*found, binding)) return false;
            *found = binding;
        } else {
            CommandParameterSets.push_back(binding);
        }
        return true;
    }
};

uint64_t MixBindingHash(uint64_t value) noexcept {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

void HashField(uint64_t& hash, uint64_t value) noexcept { hash = MixBindingHash(hash ^ MixBindingHash(value)); }

uint64_t HashBinding(const MeshVertexBufferBindings& value) noexcept {
    uint64_t hash = value.Bindings.size();
    for (const auto& binding : value.Bindings) {
        HashField(hash, binding.Binding);
        HashField(hash, reinterpret_cast<uintptr_t>(binding.View.Target));
        HashField(hash, binding.View.Offset);
        HashField(hash, binding.View.Size);
    }
    HashField(hash, value.StreamLayouts.size());
    for (const auto& layout : value.StreamLayouts) {
        HashField(hash, layout.Binding);
        HashField(hash, layout.ArrayStride);
        HashField(hash, static_cast<uint64_t>(layout.StepMode));
    }
    return hash;
}

bool SameBinding(const MeshVertexBufferBindings& a, const MeshVertexBufferBindings& b) noexcept {
    return a.Bindings.size() == b.Bindings.size() &&
           a.StreamLayouts.size() == b.StreamLayouts.size() &&
           std::equal(a.Bindings.begin(), a.Bindings.end(), b.Bindings.begin(), [](const auto& x, const auto& y) {
               return x.Binding == y.Binding && SameVertexBufferView(x.View, y.View);
           }) &&
           std::equal(a.StreamLayouts.begin(), a.StreamLayouts.end(), b.StreamLayouts.begin(), [](const auto& x, const auto& y) {
               return x.Binding == y.Binding && x.ArrayStride == y.ArrayStride && x.StepMode == y.StepMode;
           });
}

uint64_t HashBinding(const MeshDrawCommandPayload& value) noexcept {
    uint64_t hash = value.ParameterSets.size();
    for (const auto& binding : value.ParameterSets) {
        HashField(hash, binding.GroupIndex);
        HashField(hash, reinterpret_cast<uintptr_t>(binding.ParameterSet.Get()));
        HashField(hash, binding.DynamicOffsets.size());
        for (const auto& offset : binding.DynamicOffsets) {
            HashField(hash, offset.BindingId);
            HashField(hash, offset.ArrayIndex);
            HashField(hash, offset.Offset);
        }
    }
    HashField(hash, value.PushConstants.has_value());
    if (value.PushConstants) {
        const auto& push = *value.PushConstants;
        HashField(hash, push.PushConstantId);
        HashField(hash, push.Offset);
        HashField(hash, push.Data.size());
        for (const auto byte : push.Data) HashField(hash, std::to_integer<uint8_t>(byte));
    }
    return hash;
}

bool SameBinding(const MeshDrawCommandPayload& a, const MeshDrawCommandPayload& b) noexcept {
    if (a.ParameterSets.size() != b.ParameterSets.size() ||
        !std::equal(a.ParameterSets.begin(), a.ParameterSets.end(), b.ParameterSets.begin(), SameParameterBinding) ||
        a.PushConstants.has_value() != b.PushConstants.has_value()) return false;
    return !a.PushConstants || (a.PushConstants->PushConstantId == b.PushConstants->PushConstantId &&
                                a.PushConstants->Offset == b.PushConstants->Offset && a.PushConstants->Data == b.PushConstants->Data);
}

template <typename Pool, typename T>
uint32_t InternBinding(Pool& pool, T value) {
    const auto hash = HashBinding(value);
    auto& candidates = pool.Lookup[hash];
    for (const auto index : candidates) {
        auto& entry = pool.Entries[index];
        if (SameBinding(entry.Value, value)) {
            RADRAY_ASSERT(entry.RefCount < std::numeric_limits<uint32_t>::max());
            ++entry.RefCount;
            return index;
        }
    }
    RADRAY_ASSERT(pool.Entries.size() < kInvalidBindingIndex);
    const auto index = pool.Free.empty() ? static_cast<uint32_t>(pool.Entries.size()) : pool.Free.back();
    if (pool.Free.empty())
        pool.Entries.emplace_back();
    else
        pool.Free.pop_back();
    pool.Entries[index] = {std::move(value), hash, 1};
    candidates.push_back(index);
    return index;
}

template <typename Pool>
void ReleaseBinding(Pool& pool, uint32_t index) noexcept {
    if (index == kInvalidBindingIndex) return;
    auto& entry = pool.Entries[index];
    RADRAY_ASSERT(entry.RefCount != 0);
    if (--entry.RefCount != 0) return;
    auto found = pool.Lookup.find(entry.Hash);
    std::erase(found->second, index);
    if (found->second.empty()) pool.Lookup.erase(found);
    entry.Value = {};
    pool.Free.push_back(index);
}

uint32_t BucketFromHash(uint64_t hash, uint32_t maxBucket) noexcept {
    return 1u + static_cast<uint32_t>(MixBindingHash(hash) % maxBucket);
}

bool StreamFitsRange(uint64_t viewSize, uint32_t stride, uint32_t first, uint32_t count) noexcept {
    if (count == 0) return true;
    const uint64_t end = uint64_t{first} + count;
    if (stride == 0) return viewSize > 0;
    return end <= viewSize / stride;
}

Nullable<const gpu::VertexBufferView*> FindActiveVertexView(std::span<const gpu::VertexBufferBinding> vertexBuffers, uint32_t binding) noexcept {
    for (const auto& entry : vertexBuffers) {
        if (entry.Binding == binding) return &entry.View;
    }
    return nullptr;
}

// 调用方已经校验整个 Pass 共用的参数。
bool ValidateMeshDrawCommandImpl(const MeshDrawCommand& command, std::span<const gpu::VertexBufferBinding> vertexBuffers,
                                 std::span<const MeshVertexStreamLayout> streamLayouts,
                                 std::span<const MeshShaderParameterBinding> parameterSets,
                                 Nullable<const MeshPushConstantCommandBinding*> pushConstants,
                                 const VisibleMeshDrawCommand& visible,
                                 const MeshPassSubmitArgs& submitArgs, bool validateGeometry = true) noexcept {
    const auto& indices = command.IndexBuffer;
    if (!command.Pipeline || !command.Pipeline->IsValid()) return false;
    const bool indexed = indices.Target != nullptr;
    if (validateGeometry) {
        if (indexed) {
            if (!indices.Target->IsValid() || command.IndexCount == 0 ||
                (indices.Stride != 2 && indices.Stride != 4) || indices.Offset % indices.Stride != 0) return false;
            const auto desc = indices.Target->GetDesc();
            const uint64_t end = uint64_t{indices.Offset} + (uint64_t{command.FirstIndex} + command.IndexCount) * indices.Stride;
            if (!desc.Usage.HasFlag(gpu::BufferUse::Index) || end > desc.Size) return false;
        } else {
            if (indices.Offset != 0 || indices.Stride != 0 || command.VertexOffset != 0 || command.IndexCount == 0) return false;
        }
    }
    for (size_t index = 0; index < streamLayouts.size(); ++index) {
        const auto& layout = streamLayouts[index];
        if (layout.StepMode != gpu::VertexStepMode::Vertex && layout.StepMode != gpu::VertexStepMode::Instance) return false;
        for (size_t previous = 0; previous < index; ++previous) {
            if (streamLayouts[previous].Binding == layout.Binding) return false;
        }
    }
    for (size_t index = 0; index < vertexBuffers.size(); ++index) {
        const auto& binding = vertexBuffers[index];
        if (!ValidateVertexBuffer(binding.View)) return false;
        for (size_t previous = 0; previous < index; ++previous) {
            if (vertexBuffers[previous].Binding == binding.Binding) return false;
        }
    }
    if (!ValidateParameterSets({parameterSets.data(), parameterSets.size()})) return false;
    for (const auto& binding : parameterSets) {
        for (const auto& passBinding : submitArgs.ParameterSets) {
            if (binding.GroupIndex == passBinding.GroupIndex) return false;
        }
    }
    if (pushConstants) {
        const auto& push = *pushConstants;
        if (push.Data.empty() || push.Offset % 4 != 0 || push.Data.size() % 4 != 0 ||
            push.Data.size() > std::numeric_limits<uint32_t>::max() - push.Offset) return false;
    }
    if (visible.InstanceCount != 0 && uint64_t{visible.FirstInstance} + visible.InstanceCount - 1 > std::numeric_limits<uint32_t>::max()) return false;
    if (!indexed && !streamLayouts.empty()) {
        for (const auto& layout : streamLayouts) {
            if (layout.StepMode == gpu::VertexStepMode::Vertex) {
                const auto view = FindActiveVertexView(vertexBuffers, layout.Binding);
                if (!view || !StreamFitsRange(view->Size, layout.ArrayStride, command.FirstIndex, command.IndexCount)) return false;
            } else if (validateGeometry && visible.InstanceCount != 0) {
                const auto view = FindActiveVertexView(vertexBuffers, layout.Binding);
                if (!view || !StreamFitsRange(view->Size, layout.ArrayStride, visible.FirstInstance, visible.InstanceCount)) return false;
            }
        }
    }
    return true;
}

bool ValidateStoredMeshDrawCommand(const MeshDrawCommand& command,
                                   const VisibleMeshDrawCommand& visibleCommand, const MeshPassSubmitArgs& submitArgs) noexcept {
    const auto storage = command.BindingStorage;
    const auto vertices = storage ? storage->GetVertexBuffers(command.VertexBuffersIndex) : nullptr;
    const auto payload = storage ? storage->GetPayload(command.PayloadIndex) : nullptr;
    if (((command.VertexBuffersIndex != kInvalidBindingIndex) && !vertices) || ((command.PayloadIndex != kInvalidBindingIndex) && !payload)) return false;
    if (vertices) {
        for (size_t index = 1; index < vertices->Bindings.size(); ++index) {
            if (vertices->Bindings[index - 1].Binding >= vertices->Bindings[index].Binding) return false;
        }
        for (size_t index = 1; index < vertices->StreamLayouts.size(); ++index) {
            if (vertices->StreamLayouts[index - 1].Binding >= vertices->StreamLayouts[index].Binding) return false;
        }
    }
    const std::span<const gpu::VertexBufferBinding> vertexBuffers =
        vertices ? std::span<const gpu::VertexBufferBinding>{vertices->Bindings.data(), vertices->Bindings.size()} : std::span<const gpu::VertexBufferBinding>{};
    const std::span<const MeshVertexStreamLayout> streamLayouts =
        vertices ? std::span<const MeshVertexStreamLayout>{vertices->StreamLayouts.data(), vertices->StreamLayouts.size()} : std::span<const MeshVertexStreamLayout>{};
    return ValidateMeshDrawCommandImpl(command, vertexBuffers, streamLayouts,
                                       payload ? std::span<const MeshShaderParameterBinding>{payload->ParameterSets.data(), payload->ParameterSets.size()} : std::span<const MeshShaderParameterBinding>{},
                                       payload && payload->PushConstants ? &*payload->PushConstants : nullptr,
                                       visibleCommand, submitArgs);
}

bool BindMeshDrawCommandState(gpu::GraphicsCommandEncoder& encoder,
                              MeshDrawCommandStateCache& stateCache,
                              const MeshDrawCommand& command,
                              const MeshPassSubmitArgs& submitArgs) noexcept {
    const auto storage = command.BindingStorage;
    const bool pipelineChanged = stateCache.Pipeline.Get() != command.Pipeline.Get();
    if (pipelineChanged) {
        const auto newLayout = command.Pipeline->GetLayout();
        const bool sameLayout = stateCache.Pipeline != nullptr && newLayout != nullptr && stateCache.Layout.Get() == newLayout.Get();
        encoder.BindGraphicsPipelineState(command.Pipeline.Get());
        stateCache.OnPipelineChanged(command.Pipeline.Get(), newLayout, sameLayout);
        if (!sameLayout) {
            for (const auto& binding : submitArgs.ParameterSets) {
                encoder.BindShaderParameterSet(binding.GroupIndex, binding.ParameterSet.Get(), {binding.DynamicOffsets.data(), binding.DynamicOffsets.size()});
            }
        }
    }
    if (command.VertexBuffersIndex != kInvalidBindingIndex &&
        (stateCache.LastVertexStorage != storage || stateCache.LastVertexBuffersIndex != command.VertexBuffersIndex)) {
        const auto& vertices = *storage->GetVertexBuffers(command.VertexBuffersIndex);
        const std::span<const gpu::VertexBufferBinding> bindings{vertices.Bindings.data(), vertices.Bindings.size()};
        size_t runStart = bindings.size();
        for (size_t index = 0; index < bindings.size(); ++index) {
            const auto& binding = bindings[index];
            const bool dirty = stateCache.UpdateVertexBuffer(binding);
            if (runStart != bindings.size() && (!dirty || binding.Binding - bindings[index - 1].Binding != 1)) {
                encoder.BindVertexBuffers(bindings.subspan(runStart, index - runStart));
                runStart = bindings.size();
            }
            if (dirty && runStart == bindings.size()) runStart = index;
        }
        if (runStart != bindings.size()) encoder.BindVertexBuffers(bindings.subspan(runStart));
        stateCache.LastVertexStorage = storage;
        stateCache.LastVertexBuffersIndex = command.VertexBuffersIndex;
    }
    if (!stateCache.StencilReference || *stateCache.StencilReference != command.StencilReference) {
        encoder.SetStencilReference(command.StencilReference);
        stateCache.StencilReference = command.StencilReference;
    }
    if (command.PayloadIndex != kInvalidBindingIndex &&
        (stateCache.LastPayloadStorage != storage || stateCache.LastPayloadIndex != command.PayloadIndex)) {
        const auto payload = storage->GetPayload(command.PayloadIndex);
        if (payload) {
            for (const auto& binding : payload->ParameterSets) {
                if (stateCache.UpdateParameterSet(binding)) encoder.BindShaderParameterSet(binding.GroupIndex, binding.ParameterSet.Get(), {binding.DynamicOffsets.data(), binding.DynamicOffsets.size()});
            }
            if (payload->PushConstants) {
                const auto& push = *payload->PushConstants;
                if (!stateCache.BoundPushConstants ||
                    (stateCache.BoundPushConstants.Get() != &push && !SamePushConstants(*stateCache.BoundPushConstants, push))) {
                    if (!encoder.SetPushConstants(push.PushConstantId, push.Offset, {push.Data.data(), push.Data.size()})) return false;
                    stateCache.BoundPushConstants = &push;
                }
            }
        }
        stateCache.LastPayloadStorage = storage;
        stateCache.LastPayloadIndex = command.PayloadIndex;
    }
    return true;
}

}  // namespace

void MeshDrawCommandBindingStorage::Reserve(uint32_t commands) {
    _vertices.Entries.reserve(commands);
    _vertices.Free.reserve(commands);
    _payloads.Entries.reserve(commands);
    _payloads.Free.reserve(commands);
}

void MeshDrawCommandBindingStorage::Store(MeshDrawCommand& command, const MeshDrawCommandBindings& bindings) {
    RADRAY_ASSERT(command.VertexBuffersIndex == kInvalidBindingIndex && command.PayloadIndex == kInvalidBindingIndex && !command.BindingStorage);
    if (!bindings.VertexBuffers.empty() || !bindings.VertexStreamLayouts.empty()) {
        MeshVertexBufferBindings vertices{bindings.VertexBuffers, bindings.VertexStreamLayouts};
        std::sort(vertices.Bindings.begin(), vertices.Bindings.end(), [](const auto& a, const auto& b) { return a.Binding < b.Binding; });
        std::sort(vertices.StreamLayouts.begin(), vertices.StreamLayouts.end(), [](const auto& a, const auto& b) { return a.Binding < b.Binding; });
        command.VertexBuffersIndex = InternBinding(_vertices, std::move(vertices));
    }
    if (!bindings.ParameterSets.empty() || bindings.PushConstants) {
        command.PayloadIndex = InternBinding(_payloads, MeshDrawCommandPayload{bindings.ParameterSets, bindings.PushConstants});
    }
    if (command.VertexBuffersIndex != kInvalidBindingIndex || command.PayloadIndex != kInvalidBindingIndex) command.BindingStorage = this;
}

void MeshDrawCommandBindingStorage::Destroy(const MeshDrawCommand& command) noexcept {
    RADRAY_ASSERT(!command.BindingStorage || command.BindingStorage.Get() == this);
    ReleaseBinding(_vertices, command.VertexBuffersIndex);
    ReleaseBinding(_payloads, command.PayloadIndex);
}

void MeshDrawCommandBindingStorage::Clear() noexcept {
    _vertices.Entries.clear();
    _vertices.Free.clear();
    _vertices.Lookup.clear();
    _payloads.Entries.clear();
    _payloads.Free.clear();
    _payloads.Lookup.clear();
}

Nullable<const MeshVertexBufferBindings*> MeshDrawCommandBindingStorage::GetVertexBuffers(uint32_t index) const noexcept {
    return index < _vertices.Entries.size() && _vertices.Entries[index].RefCount ? &_vertices.Entries[index].Value : nullptr;
}

Nullable<const MeshDrawCommandPayload*> MeshDrawCommandBindingStorage::GetPayload(uint32_t index) const noexcept {
    return index < _payloads.Entries.size() && _payloads.Entries[index].RefCount ? &_payloads.Entries[index].Value : nullptr;
}

uint32_t MeshDrawCommandBindingStorage::GetStateSortKey(const MeshDrawCommand& command) const noexcept {
    const auto layout = command.Pipeline ? command.Pipeline->GetLayout() : Nullable<gpu::PipelineLayout*>{nullptr};
    const uint32_t layoutBucket = layout ? BucketFromHash(reinterpret_cast<uintptr_t>(layout.Get()), 15u) : 0u;
    const uint32_t pipelineBucket = command.Pipeline ? BucketFromHash(reinterpret_cast<uintptr_t>(command.Pipeline.Get()), 511u) : 0u;
    const uint32_t payloadBucket =
        (command.PayloadIndex != kInvalidBindingIndex && command.PayloadIndex < _payloads.Entries.size() && _payloads.Entries[command.PayloadIndex].RefCount != 0)
            ? BucketFromHash(_payloads.Entries[command.PayloadIndex].Hash, 511u)
            : 0u;
    const bool hasVertices =
        command.VertexBuffersIndex != kInvalidBindingIndex && command.VertexBuffersIndex < _vertices.Entries.size() && _vertices.Entries[command.VertexBuffersIndex].RefCount != 0;
    const bool hasIndex = command.IndexBuffer.Target != nullptr;
    uint32_t geometryBucket = 0u;
    if (hasVertices || hasIndex) {
        uint64_t geoHash = hasVertices ? _vertices.Entries[command.VertexBuffersIndex].Hash : 0u;
        HashField(geoHash, hasIndex ? 1u : 0u);
        if (hasIndex) {
            HashField(geoHash, reinterpret_cast<uintptr_t>(command.IndexBuffer.Target));
            HashField(geoHash, command.IndexBuffer.Offset);
            HashField(geoHash, command.IndexBuffer.Stride);
        }
        geometryBucket = BucketFromHash(geoHash, 255u);
    }
    const uint32_t stencilBucket =
        command.StencilReference == 0 ? 0u : 1u + static_cast<uint32_t>((command.StencilReference - 1u) % 3u);
    return (layoutBucket << 28) | (pipelineBucket << 19) | (payloadBucket << 10) | (geometryBucket << 2) | stencilBucket;
}

CachedPassMeshDrawList::CachedPassMeshDrawList(CachedPassMeshDrawList&& other) noexcept { *this = std::move(other); }
CachedPassMeshDrawList& CachedPassMeshDrawList::operator=(CachedPassMeshDrawList&& other) noexcept {
    if (this != &other) {
        _commands = std::move(other._commands);
        _commandBatchIndices = std::move(other._commandBatchIndices);
        _batchSlots = std::move(other._batchSlots);
        _bindings = std::move(other._bindings);
        _sortMode = other._sortMode;
        _registered = other._registered;
        for (auto& command : _commands)
            if (command.BindingStorage) command.BindingStorage = &_bindings;
        other.Clear();
    }
    return *this;
}

void CachedPassMeshDrawList::Reserve(uint32_t batches) {
    _commands.reserve(batches);
    _commandBatchIndices.reserve(batches);
    _batchSlots.reserve(batches);
    _bindings.Reserve(batches);
}

Nullable<const PassBatchCacheSlot*> CachedPassMeshDrawList::GetBatchSlot(uint32_t batchIndex) const noexcept {
    return batchIndex < _batchSlots.size() ? &_batchSlots[batchIndex] : nullptr;
}

Nullable<const MeshDrawCommand*> CachedPassMeshDrawList::GetCommand(uint32_t batchIndex) const noexcept {
    const auto slot = GetBatchSlot(batchIndex);
    return slot && slot->CommandDenseIndex != kInvalidBindingIndex ? &_commands[slot->CommandDenseIndex] : nullptr;
}

MeshDrawCommand& CachedPassMeshDrawList::AddCommand(uint32_t batchIndex, MeshDrawCommand& command) {
    RADRAY_ASSERT(!command.BindingStorage || command.BindingStorage.Get() == &_bindings);
    if (_batchSlots.size() <= batchIndex) _batchSlots.resize(size_t{batchIndex} + 1);
    RADRAY_ASSERT(_batchSlots[batchIndex].CommandDenseIndex == kInvalidBindingIndex);
    _batchSlots[batchIndex].CommandDenseIndex = static_cast<uint32_t>(_commands.size());
    _commandBatchIndices.push_back(batchIndex);
    auto& result = _commands.emplace_back(command);
    command.BindingStorage = nullptr;
    command.PayloadIndex = command.VertexBuffersIndex = kInvalidBindingIndex;
    return result;
}

void CachedPassMeshDrawList::DestroyCommand(uint32_t batchIndex) noexcept {
    if (batchIndex >= _batchSlots.size()) return;
    auto& slot = _batchSlots[batchIndex];
    if (slot.CommandDenseIndex == kInvalidBindingIndex) return;
    const auto index = slot.CommandDenseIndex;
    _bindings.Destroy(_commands[index]);
    if (index != _commands.size() - 1) {
        _commands[index] = _commands.back();
        const auto movedBatch = _commandBatchIndices.back();
        _commandBatchIndices[index] = movedBatch;
        _batchSlots[movedBatch].CommandDenseIndex = index;
    }
    _commands.pop_back();
    _commandBatchIndices.pop_back();
    slot = {};
}

void CachedPassMeshDrawList::Clear() noexcept {
    _commands.clear();
    _commandBatchIndices.clear();
    _batchSlots.clear();
    _bindings.Clear();
    _registered = false;
}

bool ValidateVertexInput(const VertexInput& input) noexcept {
    if (!ValidateVertexInputLayout(input)) return false;
    for (const auto& layout : input.Layouts) {
        if (layout.StepMode != gpu::VertexStepMode::Vertex && layout.StepMode != gpu::VertexStepMode::Instance) return false;
        const auto stream = std::find_if(input.Streams.begin(), input.Streams.end(), [&](const VertexInputStream& value) {
            return value.Binding == layout.Binding;
        });
        if (stream == input.Streams.end() || stream->Size < layout.ArrayStride) return false;
    }
    for (size_t index = 0; index < input.Streams.size(); ++index) {
        const auto& stream = input.Streams[index];
        if (!ValidateVertexBuffer({stream.Buffer.Get(), stream.Offset, stream.Size}) ||
            std::none_of(input.Layouts.begin(), input.Layouts.end(), [&](const gpu::VertexBufferLayout& layout) { return layout.Binding == stream.Binding; })) return false;
        for (size_t previous = 0; previous < index; ++previous) {
            if (input.Streams[previous].Binding == stream.Binding) return false;
        }
    }
    return true;
}

bool ValidateMeshBatchElements(const MeshBatch& batch) noexcept {
    const auto& element = batch.Element;
    if (element.IndexCount == 0 || element.InstanceCount == 0) return true;
    if (!batch.VertexInput || !ValidateVertexInput(*batch.VertexInput)) return false;
    if (uint64_t{element.FirstInstance} + element.InstanceCount - 1 > std::numeric_limits<uint32_t>::max()) return false;
    if (element.IndexBuffer != nullptr) {
        if (!element.IndexBuffer->IsValid() ||
            (element.IndexStride != 2 && element.IndexStride != 4) ||
            element.IndexBufferOffset % element.IndexStride != 0) return false;
        const auto desc = element.IndexBuffer->GetDesc();
        if (!desc.Usage.HasFlag(gpu::BufferUse::Index) ||
            uint64_t{element.IndexBufferOffset} + (uint64_t{element.FirstIndex} + element.IndexCount) * element.IndexStride > desc.Size) return false;
    } else {
        if (element.IndexBufferOffset != 0 || element.VertexOffset != 0) return false;
        for (const auto& layout : batch.VertexInput->Layouts) {
            const auto stream = std::find_if(batch.VertexInput->Streams.begin(), batch.VertexInput->Streams.end(), [&](const VertexInputStream& value) {
                return value.Binding == layout.Binding;
            });
            if (layout.StepMode == gpu::VertexStepMode::Vertex) {
                if (stream == batch.VertexInput->Streams.end() ||
                    !StreamFitsRange(stream->Size, layout.ArrayStride, element.FirstIndex, element.IndexCount)) return false;
            } else if (layout.StepMode == gpu::VertexStepMode::Instance) {
                if (stream == batch.VertexInput->Streams.end() ||
                    !StreamFitsRange(stream->Size, layout.ArrayStride, element.FirstInstance, element.InstanceCount)) return false;
            }
        }
    }
    return true;
}

bool MeshDrawCommandBindingStorage::ValidateConstruction(const MeshDrawCommand& command, const MeshDrawCommandBindings& bindings, const VisibleMeshDrawCommand& visible, bool validateGeometry) noexcept {
    const std::span<const gpu::VertexBufferBinding> vertexBuffers{bindings.VertexBuffers.data(), bindings.VertexBuffers.size()};
    const std::span<const MeshVertexStreamLayout> streamLayouts{bindings.VertexStreamLayouts.data(), bindings.VertexStreamLayouts.size()};
    return ValidateMeshDrawCommandImpl(command, vertexBuffers, streamLayouts, {bindings.ParameterSets.data(), bindings.ParameterSets.size()}, bindings.PushConstants ? &*bindings.PushConstants : nullptr, visible, {}, validateGeometry);
}

bool ValidateMeshDrawCommand(const MeshDrawCommand& command, const MeshDrawCommandBindings& bindings,
                             const VisibleMeshDrawCommand& visibleCommand, const MeshPassSubmitArgs& submitArgs) noexcept {
    const std::span<const gpu::VertexBufferBinding> vertexBuffers{bindings.VertexBuffers.data(), bindings.VertexBuffers.size()};
    const std::span<const MeshVertexStreamLayout> streamLayouts{bindings.VertexStreamLayouts.data(), bindings.VertexStreamLayouts.size()};
    return ValidateSubmitArgs(submitArgs) &&
           ValidateMeshDrawCommandImpl(command, vertexBuffers, streamLayouts, {bindings.ParameterSets.data(), bindings.ParameterSets.size()}, bindings.PushConstants ? &*bindings.PushConstants : nullptr, visibleCommand, submitArgs);
}

bool ValidateMeshDrawCommand(const MeshDrawCommand& command, const MeshDrawCommandBindingStorage& storage,
                             const VisibleMeshDrawCommand& visibleCommand, const MeshPassSubmitArgs& submitArgs) noexcept {
    return (!command.BindingStorage || command.BindingStorage.Get() == &storage) &&
           ValidateSubmitArgs(submitArgs) && ValidateStoredMeshDrawCommand(command, visibleCommand, submitArgs);
}

bool SubmitMeshDrawCommands(gpu::GraphicsCommandEncoder& encoder,
                            std::span<const VisibleMeshDrawCommand> visibleCommands,
                            const MeshPassSubmitArgs& submitArgs) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.MeshDraw.Submit");
    RADRAY_PROFILE_PLOT("RadRay.MeshDraw.SubmitCommands", static_cast<int64_t>(visibleCommands.size()));
    if (!encoder.IsValid()) return false;
#if RADRAY_IS_DEBUG
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.MeshDraw.Validate");
        if (!ValidateSubmitArgs(submitArgs)) return false;
        for (const auto& visible : visibleCommands) {
            const auto command = visible.CachedCommand;
            if (!command || !ValidateStoredMeshDrawCommand(*command, visible, submitArgs)) return false;
        }
    }
#endif
    MeshDrawCommandStateCache stateCache;
    for (const auto& visible : visibleCommands) {
        if (visible.InstanceCount == 0) continue;
        const auto commandPtr = visible.CachedCommand;
        if (!commandPtr) return false;
        const auto& command = *commandPtr;
        if (!BindMeshDrawCommandState(encoder, stateCache, command, submitArgs)) return false;
        if (command.IndexBuffer.Target != nullptr) {
            if (!stateCache.IndexBuffer || !SameIndexBufferView(*stateCache.IndexBuffer, command.IndexBuffer)) {
                encoder.BindIndexBuffer(command.IndexBuffer);
                stateCache.IndexBuffer = command.IndexBuffer;
            }
            encoder.DrawIndexed(command.IndexCount, visible.InstanceCount, command.FirstIndex, command.VertexOffset, visible.FirstInstance);
        } else {
            encoder.Draw(command.IndexCount, visible.InstanceCount, command.FirstIndex, visible.FirstInstance);
        }
    }
    return true;
}

size_t MeshDrawCommandBindingStorage::GetVertexBufferCount() const noexcept {
    return _vertices.Entries.size() - _vertices.Free.size();
}

size_t MeshDrawCommandBindingStorage::GetPayloadCount() const noexcept {
    return _payloads.Entries.size() - _payloads.Free.size();
}

std::span<const MeshDrawCommand> CachedPassMeshDrawList::GetCommands() const noexcept {
    return _commands;
}

const MeshDrawCommandBindingStorage& CachedPassMeshDrawList::GetBindings() const noexcept {
    return _bindings;
}

MeshPassSortMode CachedPassMeshDrawList::GetSortMode() const noexcept {
    return _sortMode;
}

}  // namespace radray
