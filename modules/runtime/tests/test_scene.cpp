#include <gtest/gtest.h>

#include <limits>
#include <type_traits>
#include <utility>

#include <radray/runtime/frame_slot.h>
#include <radray/runtime/scene.h>

#include "test_fakes.h"

namespace radray {
namespace {

using test::FakeBuffer;
using test::FakePipeline;

// Scene 查询仅接受对应类型的句柄，拒绝其他元素类型与底层原始句柄。
static_assert(std::is_invocable_v<decltype(&Scene::GetPrimitive), const Scene&, PrimitiveHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetPrimitive), const Scene&, MeshBatchHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetPrimitive), const Scene&, MaterialProxyHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetPrimitive), const Scene&, SparseSetHandle>);
static_assert(std::is_invocable_v<decltype(&Scene::GetMeshBatch), const Scene&, MeshBatchHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMeshBatch), const Scene&, PrimitiveHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMeshBatch), const Scene&, MaterialProxyHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMeshBatch), const Scene&, SparseSetHandle>);
static_assert(std::is_invocable_v<decltype(&Scene::GetMaterial), const Scene&, MaterialProxyHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMaterial), const Scene&, PrimitiveHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMaterial), const Scene&, MeshBatchHandle> &&
              !std::is_invocable_v<decltype(&Scene::GetMaterial), const Scene&, SparseSetHandle>);
static_assert(!std::is_constructible_v<PrimitiveHandle, SparseSetHandle> &&
              !std::is_constructible_v<MeshBatchHandle, SparseSetHandle> &&
              !std::is_constructible_v<MaterialProxyHandle, SparseSetHandle>);

class RecordingProcessor final : public MeshPassProcessor {
public:
    explicit RecordingProcessor(gpu::GraphicsPipelineState& pipeline) noexcept
        : _pipeline(&pipeline) {}

    void AddMeshBatch(const MeshBatchContext& context, MeshPassDrawListContext& output) override {
        Calls.push_back(context.BatchHandle);
        LastMaterial = context.Material;
        BuildMeshDrawCommands(context, {.Pipeline = _pipeline, .CustomStateSortKey = SortKey}, output);
    }

    vector<MeshBatchHandle> Calls;
    Nullable<const MaterialRenderProxy*> LastMaterial{nullptr};
    uint32_t SortKey{0};

private:
    gpu::GraphicsPipelineState* _pipeline;
};

class SceneTest : public testing::Test {
protected:
    SceneTest() {
        _input.Layouts.push_back({0, 12, gpu::VertexStepMode::Vertex});
        _input.Attributes.push_back({0, 0, "POSITION", 0, gpu::VertexFormat::FLOAT32X3});
        _input.Streams.push_back({&_vertices, 0, 48, 0});
        _material = _world.AddMaterial({});
        _primitive = _world.AddPrimitive();
    }
    MeshBatch MakeBatch(uint32_t elementCount = 1) {
        MeshBatch batch;
        batch.Material = _material;
        batch.VertexInput = &_input;
        for (uint32_t index = 0; index < elementCount; ++index) {
            batch.Elements.push_back({.IndexBuffer = &_indices, .FirstIndex = index * 3, .IndexCount = 3});
        }
        return batch;
    }
    MeshBatchHandle AddBatch(uint32_t elementCount = 1) { return _world.AddMeshBatch(_primitive, MakeBatch(elementCount)); }
    void Sync() {
        const MeshPassRegistration pass{Pass, &_processor};
        _world.SyncCachedMeshDrawCommands(std::span{&pass, 1});
    }
    uint32_t CommandIndex(MeshBatchHandle batch) const { return _world.GetPassCache(Pass)->GetBatchSlot(batch.GetIndex())->CommandDenseIndex; }
    const MeshDrawCommand& CachedCommand(MeshBatchHandle batch) const { return *_world.GetPassCache(Pass)->GetCommand(batch.GetIndex()); }
    bool Gather(std::span<const VisibleMeshBatch> requests, vector<VisibleMeshDrawCommand>& output) const {
        return _world.GatherVisibleMeshDrawCommands(Pass, requests, output);
    }

    static constexpr MeshPassId Pass{0};
    FakePipeline _pipeline;
    FakeBuffer _vertices{128, gpu::BufferUse::Vertex};
    FakeBuffer _indices{128, gpu::BufferUse::Index};
    VertexInput _input;
    RecordingProcessor _processor{_pipeline};
    Scene _world;
    MaterialProxyHandle _material;
    PrimitiveHandle _primitive;
};

TEST_F(SceneTest, AddMeshBatchLinksBatchToPrimitive) {
    const auto batch = AddBatch();
    ASSERT_TRUE(batch.IsValid());
    EXPECT_EQ((*_world.GetPrimitive(_primitive)).Meshes, (vector<MeshBatchHandle>{batch}));
    EXPECT_EQ(_world.GetOwningPrimitive(batch), _primitive);
    EXPECT_EQ(_world.GetDirtyBatches().size(), 1u);
}

TEST_F(SceneTest, AddMeshBatchRejectsUnknownPrimitive) {
    EXPECT_FALSE(_world.AddMeshBatch({}, MakeBatch()).IsValid());
    EXPECT_EQ(_world.GetMeshBatchCount(), 0u);
}

TEST_F(SceneTest, AddMeshBatchRejectsUnknownMaterial) {
    auto batch = MakeBatch();
    batch.Material = {};
    EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(batch)).IsValid());
}

TEST_F(SceneTest, AddMeshBatchRejectsIndexRangePastBuffer) {
    auto batch = MakeBatch();
    batch.Elements[0].FirstIndex = 31;
    EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(batch)).IsValid());
}

TEST_F(SceneTest, AddMeshBatchAcceptsBatchWithoutGeometry) {
    MeshBatch empty;
    empty.Material = _material;
    EXPECT_TRUE(_world.AddMeshBatch(_primitive, std::move(empty)).IsValid());
}

TEST_F(SceneTest, UpdateMeshBatchRejectsInvalidBatchAndKeepsRecord) {
    const auto batch = AddBatch();
    auto invalid = MakeBatch();
    invalid.Elements[0].IndexStride = 3;
    EXPECT_FALSE(_world.UpdateMeshBatch(batch, std::move(invalid)));
    EXPECT_EQ((*_world.GetMeshBatch(batch)).Elements[0].IndexStride, 4u);
}

TEST_F(SceneTest, RemoveMeshBatchRequiresOwningPrimitive) {
    const auto batch = AddBatch();
    const auto other = _world.AddPrimitive();
    EXPECT_FALSE(_world.RemoveMeshBatch(other, batch));
    EXPECT_TRUE(_world.RemoveMeshBatch(_primitive, batch));
    EXPECT_FALSE(_world.GetMeshBatch(batch));
    EXPECT_TRUE((*_world.GetPrimitive(_primitive)).Meshes.empty());
    EXPECT_FALSE(_world.HasDirtyBatches());
}

TEST_F(SceneTest, RemovePrimitiveRemovesItsBatchesAndCommands) {
    const auto batch = AddBatch();
    Sync();
    ASSERT_TRUE(_world.RemovePrimitive(_primitive));
    EXPECT_FALSE(_world.GetPrimitive(_primitive));
    EXPECT_FALSE(_world.GetMeshBatch(batch));
    EXPECT_EQ(_world.GetCachedDrawList(Pass)->GetCommands().size(), 0u);
}

TEST_F(SceneTest, RemoveMaterialRejectsReferencedMaterial) {
    const auto batch = AddBatch();
    EXPECT_FALSE(_world.RemoveMaterial(_material));
    ASSERT_TRUE(_world.RemoveMeshBatch(_primitive, batch));
    EXPECT_TRUE(_world.RemoveMaterial(_material));
}

TEST_F(SceneTest, AddPrimitiveRejectsPrepopulatedLinks) {
    PrimitiveSceneInfo primitive;
    primitive.Meshes.emplace_back();
    EXPECT_FALSE(_world.AddPrimitive(primitive).IsValid());
}

TEST_F(SceneTest, AddPrimitiveRejectsBatchOwnedByAnotherPrimitive) {
    const auto batch = AddBatch();
    PrimitiveSceneInfo primitive;
    primitive.Meshes.push_back(batch);
    EXPECT_FALSE(_world.AddPrimitive(std::move(primitive)).IsValid());
    EXPECT_EQ(_world.GetPrimitiveCount(), 1u);
}

TEST_F(SceneTest, FirstSyncBuildsEveryLinkedBatch) {
    const auto added = AddBatch();
    const auto direct = AddBatch();
    Sync();
    EXPECT_EQ(_processor.Calls.size(), 2u);
    EXPECT_EQ((_world.GetPassCache(Pass)->GetCommand(added.GetIndex()) ? 1u : 0u), 1u);
    EXPECT_EQ((_world.GetPassCache(Pass)->GetCommand(direct.GetIndex()) ? 1u : 0u), 1u);
    EXPECT_FALSE(_world.HasDirtyBatches());
}

TEST_F(SceneTest, SyncLeavesCleanBatchesUntouched) {
    const auto batch = AddBatch();
    Sync();
    const auto handle = CommandIndex(batch);
    _processor.Calls.clear();
    Sync();
    EXPECT_TRUE(_processor.Calls.empty());
    EXPECT_EQ(CommandIndex(batch), handle);
}

TEST_F(SceneTest, UpdatedBatchIsRebuiltOnNextSync) {
    const auto edited = AddBatch();
    const auto untouched = AddBatch();
    Sync();
    const auto untouchedBindings = CachedCommand(untouched).VertexBuffersIndex;
    auto batch = MakeBatch();
    batch.Elements[0].FirstIndex = 6;
    ASSERT_TRUE(_world.UpdateMeshBatch(edited, std::move(batch)));
    _processor.Calls.clear();
    Sync();
    EXPECT_EQ(_processor.Calls, (vector<MeshBatchHandle>{edited}));
    EXPECT_EQ(CachedCommand(edited).FirstIndex, 6u);
    EXPECT_EQ(CachedCommand(untouched).VertexBuffersIndex, untouchedBindings);
}

TEST_F(SceneTest, UpdateRebuildsOwnedElementCopy) {
    const auto batch = AddBatch();
    Sync();
    auto edited = *_world.GetMeshBatch(batch);
    edited.Elements[0].VertexOffset = 5;
    ASSERT_TRUE(_world.UpdateMeshBatch(batch, edited));
    edited.Elements[0].VertexOffset = 9;
    Sync();
    EXPECT_EQ(CachedCommand(batch).VertexOffset, 5);
}

TEST_F(SceneTest, MarkBatchDirtyQueuesBatchOnce) {
    const auto batch = AddBatch();
    Sync();
    _world.MarkBatchDirty(batch);
    _world.MarkBatchDirty(batch);
    EXPECT_EQ(_world.GetDirtyBatches().size(), 1u);
}

TEST_F(SceneTest, UpdateMaterialMarksOnlyReferencingBatchesDirty) {
    const auto referencing = AddBatch();
    auto other = MakeBatch();
    other.Material = _world.AddMaterial({});
    ASSERT_TRUE(_world.AddMeshBatch(_primitive, std::move(other)).IsValid());
    Sync();
    ASSERT_TRUE(_world.UpdateMaterial(_material, {}));
    EXPECT_EQ(vector<MeshBatchHandle>(_world.GetDirtyBatches().begin(), _world.GetDirtyBatches().end()), (vector<MeshBatchHandle>{referencing}));
}

TEST_F(SceneTest, ProcessorReceivesBatchMaterial) {
    AddBatch();
    Sync();
    EXPECT_EQ(_processor.LastMaterial.Get(), &(*_world.GetMaterial(_material)));
}

TEST_F(SceneTest, RegistrationChangeRebuildsEveryBatch) {
    const auto batch = AddBatch();
    Sync();
    RecordingProcessor replacement{_pipeline};
    const MeshPassRegistration pass{Pass, &replacement};
    _world.SyncCachedMeshDrawCommands(std::span{&pass, 1});
    EXPECT_EQ(replacement.Calls, (vector<MeshBatchHandle>{batch}));
    EXPECT_EQ(_world.GetCachedDrawList(Pass)->GetCommands().size(), 1u);
}

TEST_F(SceneTest, RemovedPassDropsCachedCommands) {
    AddBatch();
    Sync();
    _world.SyncCachedMeshDrawCommands({});
    EXPECT_FALSE(_world.GetPassCache(Pass));
}

TEST_F(SceneTest, BorrowedVertexInputBindingsUpdateAfterMarkBatchDirty) {
    const auto batch = AddBatch();
    Sync();
    _input.Streams[0].Offset = 16;
    _input.Streams[0].Size = 64;
    _world.MarkBatchDirty(batch);
    Sync();
    EXPECT_FALSE(_world.HasDirtyBatches());
    EXPECT_TRUE(_world.GetDirtyBatches().empty());
    const auto& command = CachedCommand(batch);
    const auto vertices = command.BindingStorage->GetVertexBuffers(command.VertexBuffersIndex);
    ASSERT_TRUE(vertices);
    ASSERT_EQ(vertices->Bindings.size(), 1u);
    EXPECT_EQ(vertices->Bindings[0].View.Offset, 16u);
    EXPECT_EQ(vertices->Bindings[0].View.Size, 64u);
}

TEST_F(SceneTest, GatherCombinesBaseAndVisibilitySortKeys) {
    _processor.SortKey = 3;
    const auto batch = AddBatch();
    Sync();
    const VisibleMeshBatch request{.Batch = batch, .VisibilitySortKey = 7};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(std::span{&request, 1}, visible));
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].CachedCommand.Get(), &CachedCommand(batch));
    EXPECT_EQ(visible[0].SortKey, (uint64_t{3} << 32) | 7);
}

TEST_F(SceneTest, GatherUsesElementInstanceRangeUnlessOverridden) {
    auto batch = MakeBatch();
    batch.Elements[0].FirstInstance = 7;
    batch.Elements[0].InstanceCount = 3;
    const auto handle = _world.AddMeshBatch(_primitive, std::move(batch));
    Sync();
    const array<VisibleMeshBatch, 3> requests{{{.Batch = handle},
                                               {.Batch = handle, .FirstInstanceOverride = 20},
                                               {.Batch = handle, .InstanceCountOverride = 0}}};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(requests, visible));
    ASSERT_EQ(visible.size(), 3u);
    EXPECT_EQ(visible[0].FirstInstance, 7u);
    EXPECT_EQ(visible[0].InstanceCount, 3u);
    EXPECT_EQ(visible[1].FirstInstance, 20u);
    EXPECT_EQ(visible[1].InstanceCount, 3u);
    EXPECT_EQ(visible[2].FirstInstance, 7u);
    EXPECT_EQ(visible[2].InstanceCount, 0u);
}

TEST_F(SceneTest, GatherSelectsSingleElement) {
    const auto batch = AddBatch(2);
    Sync();
    const VisibleMeshBatch request{.Batch = batch, .ElementMask = VisibleMeshBatch::MaskForElement(1)};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(std::span{&request, 1}, visible));
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].CachedCommand.Get(), &CachedCommand(batch));
}

TEST_F(SceneTest, GatherRejectsDirtyBatchAndKeepsEarlierOutput) {
    const auto clean = AddBatch();
    const auto dirty = AddBatch();
    Sync();
    _world.MarkBatchDirty(dirty);
    vector<VisibleMeshDrawCommand> visible(1);
    const array<VisibleMeshBatch, 2> requests{{{.Batch = clean}, {.Batch = dirty}}};
    EXPECT_FALSE(Gather(requests, visible));
    EXPECT_EQ(visible.size(), 1u);
}

TEST_F(SceneTest, GatherVisiblePrimitivesCollectsEveryBatch) {
    AddBatch();
    AddBatch(2);
    Sync();
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, std::span{&_primitive, 1}, visible));
    EXPECT_EQ(visible.size(), 2u);
}

TEST_F(SceneTest, GatheredCommandsSubmitWithoutCachedListLookup) {
    AddBatch(2);
    Sync();
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, std::span{&_primitive, 1}, visible));

    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 0u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 3u);
}

TEST_F(SceneTest, RegatherUsesCurrentAddressesAfterOtherCacheChanges) {
    const auto first = AddBatch();
    const auto kept = AddBatch();
    Sync();
    const VisibleMeshBatch request{.Batch = kept};
    for (int index = 0; index < 64; ++index) AddBatch();
    Sync();
    ASSERT_TRUE(_world.RemoveMeshBatch(_primitive, first));
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(std::span{&request, 1}, visible));
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].CachedCommand.Get(), &CachedCommand(kept));
}

TEST_F(SceneTest, FrameDrawListSubmitsSortedBorrowedCommands) {
    _processor.SortKey = 3;
    const auto batch = AddBatch(2);
    Sync();
    const auto& command = CachedCommand(batch);
    const array<VisibleMeshBatch, 2> requests{{{.Batch = batch, .ElementMask = VisibleMeshBatch::MaskForElement(1), .VisibilitySortKey = 7, .FirstInstanceOverride = 20, .InstanceCountOverride = 2},
                                               {.Batch = batch, .ElementMask = VisibleMeshBatch::MaskForElement(0), .VisibilitySortKey = 3}}};
    MeshPassFrameDrawList list;
    ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, requests, list));
    ASSERT_EQ(list.VisibleCommands.size(), 2u);
    EXPECT_EQ(list.VisibleCommands[0].CachedCommand.Get(), &CachedCommand(batch));
    EXPECT_EQ(list.VisibleCommands[1].CachedCommand.Get(), &command);
    EXPECT_EQ(list.VisibleCommands[0].SortKey, (uint64_t{3} << 32) | 7);

    list.SortVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(list.Submit(encoder));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 0u);
    EXPECT_EQ(encoder.Draws[0].FirstInstance, 0u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 3u);
    EXPECT_EQ(encoder.Draws[1].FirstInstance, 20u);
    EXPECT_EQ(encoder.Draws[1].InstanceCount, 2u);
}

TEST_F(SceneTest, FrameGatherAppendsOnlyRequestedPassAndKeepsPreviousBorrowing) {
    const auto batch = AddBatch();
    RecordingProcessor other{_pipeline};
    other.SortKey = 99;
    const array<MeshPassRegistration, 2> passes{{{Pass, &_processor}, {{1}, &other}}};
    _world.SyncCachedMeshDrawCommands(passes);
    MeshPassFrameDrawList list;
    ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, std::span{&_primitive, 1}, list));
    ASSERT_TRUE(_world.GatherVisiblePrimitives({1}, std::span{&_primitive, 1}, list));
    ASSERT_EQ(list.VisibleCommands.size(), 2u);
    EXPECT_EQ(list.VisibleCommands[0].CachedCommand.Get(), &CachedCommand(batch));
    EXPECT_EQ(list.VisibleCommands[1].CachedCommand.Get(), _world.GetPassCache({1})->GetCommand(batch.GetIndex()).Get());
    EXPECT_NE(list.VisibleCommands[0].CachedCommand.Get(), list.VisibleCommands[1].CachedCommand.Get());
    EXPECT_EQ(list.VisibleCommands[0].SortKey, 0u);
    EXPECT_EQ(list.VisibleCommands[1].SortKey, uint64_t{99} << 32);
    test::RecordingEncoder encoder;
    ASSERT_TRUE(list.Submit(encoder));
    EXPECT_EQ(encoder.Draws.size(), 2u);
}

TEST_F(SceneTest, FrameGatherRollsBackOnInvalidBatch) {
    const auto batch = AddBatch();
    Sync();
    const VisibleMeshBatch valid{.Batch = batch, .VisibilitySortKey = 7};
    MeshPassFrameDrawList list;
    ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, std::span{&valid, 1}, list));
    const array<VisibleMeshBatch, 2> invalid{{valid, {.Batch = {}}}};
    EXPECT_FALSE(_world.GatherVisibleMeshDrawCommands(Pass, invalid, list));
    ASSERT_EQ(list.VisibleCommands.size(), 1u);
    EXPECT_EQ(list.VisibleCommands[0].CachedCommand.Get(), &CachedCommand(batch));
    EXPECT_EQ(list.VisibleCommands[0].SortKey, 7u);
}

TEST_F(SceneTest, FrameGatherRejectsRemovedBatchWithoutChangingEarlierOutput) {
    const auto validBatch = AddBatch();
    const auto staleBatch = AddBatch();
    Sync();
    ASSERT_TRUE(_world.RemoveMeshBatch(staleBatch));
    const VisibleMeshBatch valid{.Batch = validBatch};
    MeshPassFrameDrawList list;
    ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, std::span{&valid, 1}, list));
    const array<VisibleMeshBatch, 2> invalid{{valid, {.Batch = staleBatch}}};
    EXPECT_FALSE(_world.GatherVisibleMeshDrawCommands(Pass, invalid, list));
    EXPECT_EQ(list.VisibleCommands.size(), 1u);
}

TEST_F(SceneTest, FramePrimitiveGatherRollsBackOnInvalidPrimitive) {
    AddBatch();
    AddBatch(2);
    Sync();
    MeshPassFrameDrawList list;
    ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, std::span{&_primitive, 1}, list));
    const array<PrimitiveHandle, 2> invalid{_primitive, {}};
    EXPECT_FALSE(_world.GatherVisiblePrimitives(Pass, invalid, list));
    EXPECT_EQ(list.VisibleCommands.size(), 2u);
    test::RecordingEncoder encoder;
    ASSERT_TRUE(list.Submit(encoder));
    EXPECT_EQ(encoder.Draws.size(), 3u);
}

TEST_F(SceneTest, RecordBorrowsCommandsAndNextFrameReflectsMeshRemoval) {
    const auto batch = AddBatch();
    test::FakeGpu gpu;
    test::RecordingEncoder encoder;
    test::CallbackPipeline* callbacks{nullptr};
    auto scheduler = test::CreateScheduler(gpu.Context, callbacks, 1);
    ASSERT_TRUE(scheduler);
    callbacks->Passes = {{Pass, &_processor}};
    callbacks->OnExtract = [&](FrameSlot& slot) {
        ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, std::span{&_primitive, 1}, slot.GetPassDrawList(Pass)));
    };
    callbacks->OnRecord = [&](FrameSlot& slot) {
        auto& list = slot.GetPassDrawList(Pass);
        list.SortVisibleCommands();
        ASSERT_TRUE(list.Submit(encoder));
    };
    _world.SyncCachedMeshDrawCommands(callbacks->GetMeshPassRegistrations());
    scheduler->RunFrame();
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].IndexCount, 3u);
    ASSERT_TRUE(_world.RemoveMeshBatch(_primitive, batch));
    _world.SyncCachedMeshDrawCommands(callbacks->GetMeshPassRegistrations());
    scheduler->RunFrame();
    EXPECT_EQ(encoder.Draws.size(), 1u);
    AddBatch(2);
    _world.SyncCachedMeshDrawCommands(callbacks->GetMeshPassRegistrations());
    scheduler->RunFrame();
    ASSERT_EQ(encoder.Draws.size(), 3u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 0u);
    EXPECT_EQ(encoder.Draws[2].FirstIndex, 3u);
    _world.Clear();
    scheduler->WaitIdle();
}

TEST_F(SceneTest, DirtyBatchRebuildReleasesBindingsAndKeepsOtherBatchAlive) {
    const auto changed = AddBatch(3);
    const auto kept = AddBatch(2);
    Sync();
    const auto oldBindings = CachedCommand(changed).VertexBuffersIndex;
    const auto keptBindings = CachedCommand(kept).VertexBuffersIndex;

    ASSERT_EQ(_world.GetCachedDrawList(Pass)->GetBindings().GetVertexBufferCount(), 1u);
    _world.MarkBatchDirty(changed);
    Sync();
    const auto& storage = _world.GetCachedDrawList(Pass)->GetBindings();
    EXPECT_EQ(oldBindings, keptBindings);
    EXPECT_TRUE(storage.GetVertexBuffers(keptBindings));
    EXPECT_EQ(CachedCommand(kept).VertexBuffersIndex, keptBindings);
    EXPECT_EQ(storage.GetVertexBufferCount(), 1u);
    EXPECT_TRUE(_world.RemoveMeshBatch(_primitive, changed));
    EXPECT_EQ(storage.GetVertexBufferCount(), 1u);
    EXPECT_TRUE(storage.GetVertexBuffers(keptBindings));
    _world.SyncCachedMeshDrawCommands({});
    EXPECT_TRUE(storage.GetVertexBufferCount() == 0);
}

TEST_F(SceneTest, ClearRemovesRecordsAndCommands) {
    AddBatch();
    Sync();
    _world.Clear();
    EXPECT_EQ(_world.GetPrimitiveCount(), 0u);
    EXPECT_EQ(_world.GetMeshBatchCount(), 0u);
    EXPECT_EQ(_world.GetMaterialCount(), 0u);
    EXPECT_FALSE(_world.GetPassCache(Pass));
}

TEST_F(SceneTest, GatherFiltersEmptyAndUnknownBitsWithoutExpandingBatch) {
    auto source = MakeBatch(4);
    source.Elements[1].IndexCount = 0;
    source.Elements[3].InstanceCount = 0;
    const auto batch = _world.AddMeshBatch(_primitive, std::move(source));
    Sync();
    const array<VisibleMeshBatch, 3> requests{{{.Batch = batch, .ElementMask = 0},
                                               {.Batch = batch, .ElementMask = 0x8000000a},
                                               {.Batch = batch}}};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(requests, visible));
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].ElementMask, 5u);
    EXPECT_EQ((_world.GetPassCache(Pass)->GetCommand(batch.GetIndex()) ? 1u : 0u), 1u);
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 6u);
    EXPECT_EQ(VisibleMeshBatch::MaskForElement(32), 0u);
}

TEST_F(SceneTest, DifferentElementInstancesAndIndependentOverridesSurviveBatching) {
    auto source = MakeBatch(2);
    source.Elements[0].FirstInstance = 3;
    source.Elements[0].InstanceCount = 2;
    source.Elements[1].FirstInstance = 8;
    source.Elements[1].InstanceCount = 5;
    const auto batch = _world.AddMeshBatch(_primitive, std::move(source));
    Sync();
    const array<VisibleMeshBatch, 4> requests{{{.Batch = batch},
                                               {.Batch = batch, .FirstInstanceOverride = 20},
                                               {.Batch = batch, .InstanceCountOverride = 4},
                                               {.Batch = batch, .InstanceCountOverride = 0}}};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(requests, visible));
    ASSERT_EQ(visible.size(), 4u);
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, visible));
    ASSERT_EQ(encoder.Draws.size(), 6u);
    const array<uint32_t, 6> first{3, 8, 20, 20, 3, 8};
    const array<uint32_t, 6> count{2, 5, 2, 5, 4, 4};
    for (size_t index = 0; index < first.size(); ++index) {
        EXPECT_EQ(encoder.Draws[index].FirstInstance, first[index]);
        EXPECT_EQ(encoder.Draws[index].InstanceCount, count[index]);
    }
}

TEST_F(SceneTest, RejectsMoreThan32EntriesBeforeLinkingBatch) {
    auto source = MakeBatch();
    while (source.Elements.size() < 33) source.Elements.emplace_back();
    EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(source)).IsValid());
    EXPECT_TRUE((*_world.GetPrimitive(_primitive)).Meshes.empty());
}

TEST_F(SceneTest, InstanceOverrideValidationOnlyChecksSelectedElements) {
    auto source = MakeBatch(2);
    source.Elements[0].FirstInstance = std::numeric_limits<uint32_t>::max();
    source.Elements[1].FirstInstance = 3;
    const auto batch = _world.AddMeshBatch(_primitive, std::move(source));
    Sync();
    const VisibleMeshBatch request{.Batch = batch, .ElementMask = 2, .InstanceCountOverride = 2};
    vector<VisibleMeshDrawCommand> visible;
    ASSERT_TRUE(Gather(std::span{&request, 1}, visible));
    ASSERT_EQ(visible.size(), 1u);
    const auto& storage = _world.GetCachedDrawList(Pass)->GetBindings();
    EXPECT_TRUE(ValidateMeshDrawCommand(*visible[0].CachedCommand, storage, visible[0]));
    visible[0].ElementMask = 1;
    EXPECT_FALSE(ValidateMeshDrawCommand(*visible[0].CachedCommand, storage, visible[0]));
}

TEST_F(SceneTest, RetargetingMaterialUpdatesReverseReferences) {
    const auto handle = AddBatch();
    const auto second = _world.AddMaterial({});
    auto batch = *_world.GetMeshBatch(handle);
    batch.Material = second;
    ASSERT_TRUE(_world.UpdateMeshBatch(handle, batch));
    EXPECT_TRUE(_world.RemoveMaterial(_material));
    EXPECT_FALSE(_world.RemoveMaterial(second));
    Sync();
    _world.MarkMaterialDirty(second);
    EXPECT_TRUE(_world.IsBatchDirty(handle));
    EXPECT_TRUE(_world.RemoveMeshBatch(handle));
    EXPECT_TRUE(_world.RemoveMaterial(second));
}

TEST_F(SceneTest, DeletedDirtyEntryDoesNotRebuildReusedSlotTwice) {
    const auto removed = AddBatch();
    ASSERT_TRUE(_world.RemoveMeshBatch(removed));
    const auto replacement = AddBatch();
    ASSERT_EQ(removed.GetIndex(), replacement.GetIndex());
    Sync();
    EXPECT_EQ(_processor.Calls, (vector<MeshBatchHandle>{replacement}));
    EXPECT_FALSE(_world.HasDirtyBatches());
    const VisibleMeshBatch stale{.Batch = removed};
    vector<VisibleMeshDrawCommand> visible;
    EXPECT_FALSE(Gather(std::span{&stale, 1}, visible));
}

TEST_F(SceneTest, RemovedAndUnregisteredPassesProduceEmptyOutput) {
    const auto batch = AddBatch();
    Sync();
    vector<VisibleMeshDrawCommand> visible;
    const VisibleMeshBatch request{.Batch = batch};
    EXPECT_TRUE(_world.GatherVisibleMeshDrawCommands({3}, std::span{&request, 1}, visible));
    _world.SyncCachedMeshDrawCommands({});
    EXPECT_TRUE(Gather(std::span{&request, 1}, visible));
    EXPECT_TRUE(visible.empty());
}

TEST_F(SceneTest, CachedAndDynamicCommandsUseTheSamePassSortMode) {
    const auto cachedBatch = AddBatch();
    const auto dynamicBatch = MakeBatch();
    _processor.SortKey = 7;
    for (const auto mode : {MeshPassSortMode::StateFirst, MeshPassSortMode::DepthFirst}) {
        const MeshPassRegistration pass{Pass, &_processor, mode};
        _world.SyncCachedMeshDrawCommands(std::span{&pass, 1});
        MeshPassFrameDrawList list{mode};
        const VisibleMeshBatch request{.Batch = cachedBatch, .VisibilitySortKey = 3};
        ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, std::span{&request, 1}, list));
        RecordingProcessor dynamic{_pipeline};
        dynamic.SortKey = 2;
        dynamic.AddMeshBatch({*_world.GetPrimitive(_primitive), dynamicBatch, {}, {}, nullptr, 9}, list.DynamicContext);
        list.SortVisibleCommands();
        ASSERT_EQ(list.VisibleCommands.size(), 2u);
        const auto cachedKey = ComposeMeshDrawSortKey(mode, 7, 3);
        const auto dynamicKey = ComposeMeshDrawSortKey(mode, 2, 9);
        EXPECT_EQ(list.VisibleCommands[0].SortKey, std::min(cachedKey, dynamicKey));
        EXPECT_EQ(list.VisibleCommands[1].SortKey, std::max(cachedKey, dynamicKey));
        const size_t cachedPosition = mode == MeshPassSortMode::DepthFirst ? 0 : 1;
        EXPECT_EQ(list.VisibleCommands[cachedPosition].CachedCommand.Get(), &CachedCommand(cachedBatch));
    }
}

TEST_F(SceneTest, SwappingLastCommandIntoHolePreservesItsBatchAndInstanceDefaults) {
    _world.Reserve(1, 128, 1);
    const auto removed = AddBatch();
    auto batch = MakeBatch(2);
    batch.Elements[0].FirstInstance = batch.Elements[1].FirstInstance = 17;
    const auto moved = _world.AddMeshBatch(_primitive, batch);
    Sync();
    const auto removedIndex = CommandIndex(removed);
    ASSERT_TRUE(_world.RemoveMeshBatch(removed));
    EXPECT_EQ(CommandIndex(moved), removedIndex);
    vector<VisibleMeshDrawCommand> visible;
    const VisibleMeshBatch request{.Batch = moved};
    ASSERT_TRUE(Gather(std::span{&request, 1}, visible));
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].CachedCommand.Get(), &CachedCommand(moved));
    EXPECT_EQ(visible[0].FirstInstance, 17u);
}

TEST_F(SceneTest, SyncRevalidatesBorrowedVerticesOnlyInDebug) {
    class DescribedBuffer final : public FakeBuffer {
    public:
        using FakeBuffer::FakeBuffer;
        gpu::BufferDescriptor GetDesc() const noexcept override {
            ++Descriptions;
            return Desc;
        }
        mutable uint32_t Descriptions{0};
    };
    DescribedBuffer indices{128, gpu::BufferUse::Index};
    DescribedBuffer vertices{128, gpu::BufferUse::Vertex};
    _input.Streams[0].Buffer = &vertices;
    auto batch = MakeBatch(3);
    for (auto& element : batch.Elements) element.IndexBuffer = &indices;
    const auto handle = _world.AddMeshBatch(_primitive, batch);
    ASSERT_TRUE(handle.IsValid());
    EXPECT_GT(indices.Descriptions, 0u);
    EXPECT_GT(vertices.Descriptions, 0u);
    indices.Descriptions = vertices.Descriptions = 0;
    Sync();
    EXPECT_EQ(indices.Descriptions, 0u);
#if RADRAY_IS_DEBUG
    EXPECT_GT(vertices.Descriptions, 0u);
#else
    EXPECT_EQ(vertices.Descriptions, 0u);
#endif
    _world.MarkMaterialDirty(_material);
    Sync();
    EXPECT_EQ(indices.Descriptions, 0u);
    ASSERT_TRUE(_world.UpdateMeshBatch(handle, batch));
    EXPECT_GT(indices.Descriptions, 0u);
}

TEST_F(SceneTest, RemovedDepthPassDoesNotChangeExistingFrameSortMode) {
    const auto batch = AddBatch();
    const MeshPassRegistration pass{Pass, &_processor, MeshPassSortMode::DepthFirst};
    _world.SyncCachedMeshDrawCommands(std::span{&pass, 1});
    _world.SyncCachedMeshDrawCommands({});
    MeshPassFrameDrawList list;
    list.VisibleCommands.push_back({.SortKey = 42});
    const VisibleMeshBatch request{.Batch = batch};
    ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, std::span{&request, 1}, list));
    EXPECT_EQ(list.VisibleCommands.size(), 1u);
    EXPECT_EQ(list.VisibleCommands[0].SortKey, 42u);
    EXPECT_EQ(list.GetSortMode(), MeshPassSortMode::StateFirst);
}

TEST_F(SceneTest, NonIndexedBatchFullPipelineMergingAndValidationBoundaries) {
    class MergingProcessor final : public MeshPassProcessor {
    public:
        explicit MergingProcessor(gpu::GraphicsPipelineState& pipeline) noexcept : _pipeline(&pipeline) {}
        void AddMeshBatch(const MeshBatchContext& context, MeshPassDrawListContext& output) override {
            BuildMeshDrawCommands(context, {.Pipeline = _pipeline, .AllowElementMerging = true}, output);
        }

    private:
        gpu::GraphicsPipelineState* _pipeline;
    };

    // 1. 拒绝混用有索引与无索引元素、非零 IndexBufferOffset/VertexOffset 以及顶点越界。
    {
        MeshBatch mixed;
        mixed.Material = _material;
        mixed.VertexInput = &_input;
        mixed.Elements.push_back({.IndexBuffer = &_indices, .FirstIndex = 0, .IndexCount = 3});
        mixed.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 0, .IndexCount = 3});
        EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(mixed)).IsValid());

        MeshBatch badOffset;
        badOffset.Material = _material;
        badOffset.VertexInput = &_input;
        badOffset.Elements.push_back({.IndexBuffer = nullptr, .IndexBufferOffset = 4, .FirstIndex = 0, .IndexCount = 3});
        EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(badOffset)).IsValid());

        MeshBatch badVertexOffset;
        badVertexOffset.Material = _material;
        badVertexOffset.VertexInput = &_input;
        badVertexOffset.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 0, .IndexCount = 3, .VertexOffset = 1});
        EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(badVertexOffset)).IsValid());

        // Input.Streams[0] = 48 B, stride 12 => 4 vertices max; FirstIndex=2, IndexCount=3 needs 5 vertices.
        MeshBatch oobVertices;
        oobVertices.Material = _material;
        oobVertices.VertexInput = &_input;
        oobVertices.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 2, .IndexCount = 3});
        EXPECT_FALSE(_world.AddMeshBatch(_primitive, std::move(oobVertices)).IsValid());
    }

    // 2. 全链路无索引 TriangleList 连续单实例合并。
    _vertices.Desc.Size = 256;
    _input.Streams[0].Size = 144;  // 12 vertices at stride 12
    MeshBatch mergedBatch;
    mergedBatch.Material = _material;
    mergedBatch.VertexInput = &_input;
    mergedBatch.Topology = gpu::PrimitiveTopology::TriangleList;
    mergedBatch.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 0, .IndexCount = 3});
    mergedBatch.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 3, .IndexCount = 3});
    const auto mergedHandle = _world.AddMeshBatch(_primitive, mergedBatch);
    ASSERT_TRUE(mergedHandle.IsValid());

    // 3. TriangleStrip、非完整图元、不同 FirstInstance 均不合并。
    MeshBatch stripBatch = mergedBatch;
    stripBatch.Topology = gpu::PrimitiveTopology::TriangleStrip;
    const auto stripHandle = _world.AddMeshBatch(_primitive, stripBatch);
    ASSERT_TRUE(stripHandle.IsValid());

    MeshBatch incompleteBatch = mergedBatch;
    incompleteBatch.Elements[0].IndexCount = 2;
    incompleteBatch.Elements[1].FirstIndex = 2;
    incompleteBatch.Elements[1].IndexCount = 3;
    const auto incompleteHandle = _world.AddMeshBatch(_primitive, incompleteBatch);
    ASSERT_TRUE(incompleteHandle.IsValid());

    MeshBatch diffInstanceBatch = mergedBatch;
    diffInstanceBatch.Elements[1].FirstInstance = 1;
    const auto diffInstanceHandle = _world.AddMeshBatch(_primitive, diffInstanceBatch);
    ASSERT_TRUE(diffInstanceHandle.IsValid());

    MergingProcessor mergingProcessor{_pipeline};
    const MeshPassRegistration pass{Pass, &mergingProcessor};
    _world.SyncCachedMeshDrawCommands(std::span{&pass, 1});

    const auto submitSingle = [&](MeshBatchHandle handle, test::RecordingEncoder& encoder) {
        vector<VisibleMeshDrawCommand> visible;
        const VisibleMeshBatch req{.Batch = handle};
        EXPECT_TRUE(Gather(std::span{&req, 1}, visible));
        EXPECT_TRUE(SubmitMeshDrawCommands(encoder, visible));
    };

    test::RecordingEncoder mergedEnc;
    submitSingle(mergedHandle, mergedEnc);
    EXPECT_TRUE(mergedEnc.IndexBuffers.empty());
    EXPECT_TRUE(mergedEnc.Draws.empty());
    ASSERT_EQ(mergedEnc.NonIndexedDraws.size(), 1u);
    EXPECT_EQ(mergedEnc.NonIndexedDraws[0].VertexCount, 6u);
    EXPECT_EQ(mergedEnc.NonIndexedDraws[0].InstanceCount, 1u);
    EXPECT_EQ(mergedEnc.NonIndexedDraws[0].FirstVertex, 0u);
    EXPECT_EQ(mergedEnc.NonIndexedDraws[0].FirstInstance, 0u);

    test::RecordingEncoder stripEnc;
    submitSingle(stripHandle, stripEnc);
    EXPECT_TRUE(stripEnc.IndexBuffers.empty());
    ASSERT_EQ(stripEnc.NonIndexedDraws.size(), 2u);

    test::RecordingEncoder incompleteEnc;
    submitSingle(incompleteHandle, incompleteEnc);
    EXPECT_TRUE(incompleteEnc.IndexBuffers.empty());
    ASSERT_EQ(incompleteEnc.NonIndexedDraws.size(), 2u);

    test::RecordingEncoder diffInstEnc;
    submitSingle(diffInstanceHandle, diffInstEnc);
    EXPECT_TRUE(diffInstEnc.IndexBuffers.empty());
    ASSERT_EQ(diffInstEnc.NonIndexedDraws.size(), 2u);
    EXPECT_EQ(diffInstEnc.NonIndexedDraws[0].FirstInstance, 0u);
    EXPECT_EQ(diffInstEnc.NonIndexedDraws[1].FirstInstance, 1u);
}

TEST_F(SceneTest, BothGatherEntryPointsValidateHandlesAndDirtyBeforeNullCacheAndSkipFilteredTailBatches) {
    // 1. 未注册 Pass（cache == nullptr）：干净有效 Batch 返回 true 且输出 0 条；
    //    混入失效句柄或尚未同步的新脏 Batch 时返回 false 并回滚 output（双入口一致）。
    {
        const auto cleanBatch = AddBatch();
        Sync();
        constexpr MeshPassId kUnregisteredPass{7};
        ASSERT_FALSE(_world.GetPassCache(kUnregisteredPass));

        vector<VisibleMeshDrawCommand> outBatches(1);
        outBatches[0].SortKey = 999u;
        const VisibleMeshBatch cleanReq{.Batch = cleanBatch};
        EXPECT_TRUE(_world.GatherVisibleMeshDrawCommands(kUnregisteredPass, std::span{&cleanReq, 1}, outBatches));
        EXPECT_EQ(outBatches.size(), 1u);
        EXPECT_EQ(outBatches[0].SortKey, 999u);

        vector<VisibleMeshDrawCommand> outPrims(1);
        outPrims[0].SortKey = 888u;
        EXPECT_TRUE(_world.GatherVisiblePrimitives(kUnregisteredPass, std::span{&_primitive, 1}, outPrims));
        EXPECT_EQ(outPrims.size(), 1u);
        EXPECT_EQ(outPrims[0].SortKey, 888u);

        // 混入失效句柄 -> 必须返回 false 并保持原有输出不变。
        const array<VisibleMeshBatch, 2> withStaleBatch{{cleanReq, {.Batch = {}}}};
        EXPECT_FALSE(_world.GatherVisibleMeshDrawCommands(kUnregisteredPass, withStaleBatch, outBatches));
        EXPECT_EQ(outBatches.size(), 1u);
        EXPECT_EQ(outBatches[0].SortKey, 999u);

        const array<PrimitiveHandle, 2> withStalePrim{_primitive, {}};
        EXPECT_FALSE(_world.GatherVisiblePrimitives(kUnregisteredPass, withStalePrim, outPrims));
        EXPECT_EQ(outPrims.size(), 1u);
        EXPECT_EQ(outPrims[0].SortKey, 888u);

        // 新增未同步的脏 Batch -> 即使目标 Pass 未注册，双入口也必须拒绝并回滚。
        const auto dirtyPrim = _world.AddPrimitive();
        const auto dirtyBatch = _world.AddMeshBatch(dirtyPrim, MakeBatch());
        ASSERT_TRUE(dirtyBatch.IsValid());
        const array<VisibleMeshBatch, 2> withDirtyBatch{{cleanReq, {.Batch = dirtyBatch}}};
        EXPECT_FALSE(_world.GatherVisibleMeshDrawCommands(kUnregisteredPass, withDirtyBatch, outBatches));
        EXPECT_EQ(outBatches.size(), 1u);

        const array<PrimitiveHandle, 2> withDirtyPrim{_primitive, dirtyPrim};
        EXPECT_FALSE(_world.GatherVisiblePrimitives(kUnregisteredPass, withDirtyPrim, outPrims));
        EXPECT_EQ(outPrims.size(), 1u);

        ASSERT_TRUE(_world.RemovePrimitive(dirtyPrim));
    }

    // 2. 已注册 Pass 下最高编号存活 Batch 被处理器过滤（batchIndex >= _batchSlots.size()）时安全跳过并保留前面命令。
    {
        class FilterTailProcessor final : public MeshPassProcessor {
        public:
            FilterTailProcessor(gpu::GraphicsPipelineState& pipeline, MaterialProxyHandle accepted) noexcept
                : _pipeline(&pipeline), _accepted(accepted) {}
            void AddMeshBatch(const MeshBatchContext& context, MeshPassDrawListContext& output) override {
                if (context.Batch.Material != _accepted) return;
                BuildMeshDrawCommands(context, {.Pipeline = _pipeline, .CustomStateSortKey = 5u}, output);
            }

        private:
            gpu::GraphicsPipelineState* _pipeline;
            MaterialProxyHandle _accepted;
        };

        const auto filteredMat = _world.AddMaterial({});
        const auto primAccepted = _world.AddPrimitive();
        const auto primFilteredTail = _world.AddPrimitive();
        const auto acceptedBatch = _world.AddMeshBatch(primAccepted, MakeBatch());
        auto tailBatchDesc = MakeBatch();
        tailBatchDesc.Material = filteredMat;
        const auto filteredTailBatch = _world.AddMeshBatch(primFilteredTail, std::move(tailBatchDesc));
        ASSERT_TRUE(acceptedBatch.IsValid() && filteredTailBatch.IsValid());
        ASSERT_GT(filteredTailBatch.GetIndex(), acceptedBatch.GetIndex());

        FilterTailProcessor filterProc{_pipeline, _material};
        const MeshPassRegistration reg{Pass, &filterProc};
        _world.SyncCachedMeshDrawCommands(std::span{&reg, 1});
        // 确认 filteredTailBatch 未生成槽位（batchIndex >= _batchSlots.size()）。
        ASSERT_FALSE(_world.GetPassCache(Pass)->GetBatchSlot(filteredTailBatch.GetIndex()));

        // 批量入口
        const array<VisibleMeshBatch, 2> batchReqs{{{.Batch = acceptedBatch, .VisibilitySortKey = 11}, {.Batch = filteredTailBatch, .VisibilitySortKey = 22}}};
        vector<VisibleMeshDrawCommand> outBatches;
        ASSERT_TRUE(_world.GatherVisibleMeshDrawCommands(Pass, batchReqs, outBatches));
        ASSERT_EQ(outBatches.size(), 1u);
        EXPECT_EQ(outBatches[0].CachedCommand.Get(), &CachedCommand(acceptedBatch));
        EXPECT_EQ(outBatches[0].SortKey, (uint64_t{5} << 32) | 11u);

        // Primitive 入口
        const array<PrimitiveHandle, 2> primReqs{primAccepted, primFilteredTail};
        vector<VisibleMeshDrawCommand> outPrims;
        ASSERT_TRUE(_world.GatherVisiblePrimitives(Pass, primReqs, outPrims));
        ASSERT_EQ(outPrims.size(), 1u);
        EXPECT_EQ(outPrims[0].CachedCommand.Get(), &CachedCommand(acceptedBatch));
        EXPECT_EQ(outPrims[0].SortKey, uint64_t{5} << 32);
    }
}

}  // namespace
}  // namespace radray
