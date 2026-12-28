#include <radray/runtime/mesh_pass_processor.h>

#include <algorithm>
#include <limits>

#include <radray/logger.h>

namespace radray {

MeshPassDrawListContext::MeshPassDrawListContext(Nullable<const MeshBatch*> validatedBatch) noexcept
    : _validatedBatch(validatedBatch) {}

CachedPassMeshDrawListContext::CachedPassMeshDrawListContext(CachedPassMeshDrawList& passDrawList, uint32_t batchIndex, Nullable<const MeshBatch*> validatedBatch) noexcept
    : MeshPassDrawListContext(validatedBatch), _batchIndex(batchIndex), _passDrawList(&passDrawList) {}

MeshDrawCommandBindingStorage& CachedPassMeshDrawListContext::GetBindingStorage() noexcept { return _passDrawList->_bindings; }

MeshDrawCommand& CachedPassMeshDrawListContext::AddCommand(const MeshBatchContext& context, MeshDrawCommand& initializer, uint32_t stateSortKey) {
    RADRAY_ASSERT(!_committed);
    _committed = true;
    auto& command = _passDrawList->AddCommand(_batchIndex, initializer);
    const auto& element = context.Batch.Element;
    auto& slot = _passDrawList->_batchSlots[_batchIndex];
    slot.StateSortKey = stateSortKey;
    slot.FirstInstance = element.FirstInstance;
    slot.InstanceCount = element.InstanceCount;
    return command;
}

DynamicMeshPassDrawListContext::DynamicMeshPassDrawListContext(vector<VisibleMeshDrawCommand>& visibleCommands, MeshPassSortMode sortMode) noexcept
    : _visibleCommands(&visibleCommands), _sortMode(sortMode) {}

void DynamicMeshPassDrawListContext::SetSortMode(MeshPassSortMode mode) noexcept {
    RADRAY_ASSERT(Commands.empty() || _sortMode == mode);
    _sortMode = mode;
}

void DynamicMeshPassDrawListContext::BindVisibleCommands(vector<VisibleMeshDrawCommand>& visibleCommands) noexcept {
    _visibleCommands = &visibleCommands;
}

MeshDrawCommandBindingStorage& DynamicMeshPassDrawListContext::GetBindingStorage() noexcept {
    if (!_bindings) _bindings = make_unique<MeshDrawCommandBindingStorage>();
    return *_bindings;
}

MeshDrawCommand& DynamicMeshPassDrawListContext::AddCommand(const MeshBatchContext& context, MeshDrawCommand& initializer, uint32_t stateSortKey) {
    RADRAY_ASSERT(!_finalized);
    RADRAY_ASSERT(!initializer.BindingStorage || initializer.BindingStorage.Get() == &GetBindingStorage());
    auto& command = Commands.emplace_back(initializer);
    initializer.PayloadIndex = kInvalidBindingIndex;
    initializer.VertexBuffersIndex = kInvalidBindingIndex;
    initializer.BindingStorage = nullptr;
    if (_visibleCommands) {
        _pendingVisibleCommands.push_back({Commands.size() - 1, _visibleCommands->size()});
        const auto& element = context.Batch.Element;
        _visibleCommands->push_back({.SortKey = ComposeMeshDrawSortKey(_sortMode, stateSortKey, context.VisibilitySortKey),
                                     .FirstInstance = element.FirstInstance,
                                     .InstanceCount = element.InstanceCount});
    }
    return command;
}

void DynamicMeshPassDrawListContext::FinalizeVisibleCommands() noexcept {
    if (_finalized) return;
    for (const auto& pending : _pendingVisibleCommands) {
        RADRAY_ASSERT(_visibleCommands && pending.VisibleIndex < _visibleCommands->size() && pending.CommandIndex < Commands.size());
        auto& visible = (*_visibleCommands)[pending.VisibleIndex];
        visible.CachedCommand = &Commands[pending.CommandIndex];
    }
    _pendingVisibleCommands.clear();
    _finalized = true;
}

void DynamicMeshPassDrawListContext::Clear() noexcept {
    Commands.clear();
    if (_bindings) _bindings->Clear();
    _pendingVisibleCommands.clear();
    _finalized = false;
}

void MeshPassProcessor::BuildMeshDrawCommands(const MeshBatchContext& context, const MeshDrawCommandSharedState& sharedState, MeshPassDrawListContext& output) {
    const auto& batch = context.Batch;
    const auto& element = batch.Element;
    if (element.IndexCount == 0 || element.InstanceCount == 0) return;
#if RADRAY_IS_DEBUG
    if (!batch.VertexInput || !ValidateVertexInput(*batch.VertexInput)) RADRAY_ABORT("MeshPassProcessor: invalid vertex input");
    if (!output.HasValidatedElements(batch) && !ValidateMeshBatchElements(batch)) RADRAY_ABORT("MeshPassProcessor: invalid mesh batch element");
    if (sharedState.PushConstants && (sharedState.PushConstants->Data.empty() || !sharedState.PushConstants->Data.data())) RADRAY_ABORT("MeshPassProcessor: push constants require nonempty data");
#endif
    MeshDrawCommand initializer;
    MeshDrawCommandBindings bindings;
    initializer.Pipeline = sharedState.Pipeline;
    initializer.StencilReference = sharedState.StencilReference;
    bindings.ParameterSets.assign(sharedState.ParameterSets.begin(), sharedState.ParameterSets.end());
    if (sharedState.PushConstants) {
        const auto& source = *sharedState.PushConstants;
        MeshPushConstantCommandBinding push{source.PushConstantId, source.Offset, {}};
        push.Data.assign(source.Data.begin(), source.Data.end());
        bindings.PushConstants = std::move(push);
    }
    for (const auto& stream : batch.VertexInput->Streams) {
        bindings.VertexBuffers.push_back({stream.Binding, {stream.Buffer.Get(), stream.Offset, stream.Size}});
    }
    std::sort(bindings.VertexBuffers.begin(), bindings.VertexBuffers.end(), [](const auto& a, const auto& b) { return a.Binding < b.Binding; });
    for (const auto& layout : batch.VertexInput->Layouts) {
        bindings.VertexStreamLayouts.push_back({layout.Binding, layout.ArrayStride, layout.StepMode});
    }
    std::sort(bindings.VertexStreamLayouts.begin(), bindings.VertexStreamLayouts.end(), [](const auto& a, const auto& b) { return a.Binding < b.Binding; });
    const bool indexed = element.IndexBuffer != nullptr;
    initializer.IndexBuffer = indexed ? gpu::IndexBufferView{element.IndexBuffer.Get(), element.IndexBufferOffset, element.IndexStride}
                                      : gpu::IndexBufferView{nullptr, 0, 0};
    initializer.IndexCount = element.IndexCount;
    initializer.FirstIndex = element.FirstIndex;
    initializer.VertexOffset = element.VertexOffset;
#if RADRAY_IS_DEBUG
    const VisibleMeshDrawCommand visibleDefaults{.FirstInstance = element.FirstInstance, .InstanceCount = element.InstanceCount};
    if (!MeshDrawCommandBindingStorage::ValidateConstruction(initializer, bindings, visibleDefaults, !output.HasValidatedElements(batch))) RADRAY_ABORT("MeshPassProcessor: invalid mesh draw command construction");
#endif
    auto& storage = output.GetBindingStorage();
    storage.Store(initializer, bindings);
    const auto stateSortKey = sharedState.CustomStateSortKey ? *sharedState.CustomStateSortKey : storage.GetStateSortKey(initializer);
    output.AddCommand(context, initializer, stateSortKey);
}

bool MeshPassDrawListContext::HasValidatedElements(const MeshBatch& batch) const noexcept {
    return _validatedBatch.Get() == &batch;
}

MeshPassSortMode DynamicMeshPassDrawListContext::GetSortMode() const noexcept {
    return _sortMode;
}

}  // namespace radray
