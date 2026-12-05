#include <gtest/gtest.h>

#include <cstring>

#include <radray/runtime/mesh_pass_processor.h>

#include "test_fakes.h"

namespace radray {
namespace {

using test::FakeBuffer;
using test::FakeParameterSet;
using test::FakePipeline;

class BuildingProcessor final : public MeshPassProcessor {
public:
    void AddMeshBatch(const MeshBatchContext& context, MeshPassDrawListContext& output) override { BuildMeshDrawCommands(context, State, output); }

    MeshDrawCommandSharedState State{};
};

class MeshPassProcessorTest : public testing::Test {
protected:
    MeshPassProcessorTest() {
        _input.Layouts.push_back({0, 12, gpu::VertexStepMode::Vertex});
        _input.Attributes.push_back({0, 0, "POSITION", 0, gpu::VertexFormat::FLOAT32X3});
        _input.Streams.push_back({&_vertices, 0, 48, 0});
        _batch.VertexInput = &_input;
        _batch.Elements.push_back(Element(0));
    }
    MeshBatchElement Element(uint32_t firstIndex) {
        return {.IndexBuffer = &_indices, .FirstIndex = firstIndex, .IndexCount = 3};
    }
    void AddInstanceLayout() {
        _input.Layouts.push_back({1, 16, gpu::VertexStepMode::Instance});
        _input.Attributes.push_back({1, 0, "INSTANCE", 0, gpu::VertexFormat::FLOAT32X4});
    }
    MeshBatchContext Context() const { return {_primitive, _batch}; }
    void Build(const MeshDrawCommandSharedState& state) {
        _processor.State = state;
        _processor.AddMeshBatch(Context(), _output);
    }

    FakePipeline _pipeline;
    FakeBuffer _vertices{128, gpu::BufferUse::Vertex};
    FakeBuffer _indices{128, gpu::BufferUse::Index};
    VertexInput _input;
    PrimitiveSceneInfo _primitive;
    MeshBatch _batch;
    vector<VisibleMeshDrawCommand> _visible;
    DynamicMeshPassDrawListContext _output{_visible};
    BuildingProcessor _processor;
};

TEST_F(MeshPassProcessorTest, DynamicAddPreservesAssembledGeometryAndUsesSelectedInstanceRange) {
    _batch.Elements.push_back({.IndexBuffer = &_indices, .IndexBufferOffset = 8, .IndexStride = 2, .FirstIndex = 4, .IndexCount = 6, .VertexOffset = -1, .FirstInstance = 2, .InstanceCount = 5});
    MeshDrawCommand initializer;
    initializer.Pipeline = &_pipeline;
    initializer.ValidElementMask = 2;
    initializer.IndexBuffer = {&_indices, 16, 4};
    initializer.FirstIndex = 6;
    initializer.IndexCount = 9;
    initializer.VertexOffset = -2;
    auto& command = _output.AddCommand(Context(), 1, initializer);
    EXPECT_EQ(command.Pipeline.Get(), &_pipeline);
    EXPECT_EQ(command.IndexBuffer.Target, &_indices);
    EXPECT_EQ(command.IndexBuffer.Offset, 16u);
    EXPECT_EQ(command.IndexBuffer.Stride, 4u);
    EXPECT_EQ(command.FirstIndex, 6u);
    EXPECT_EQ(command.IndexCount, 9u);
    EXPECT_EQ(command.VertexOffset, -2);
    ASSERT_EQ(_visible.size(), 1u);
    EXPECT_EQ(_visible[0].FirstInstance, 2u);
    EXPECT_EQ(_visible[0].InstanceCount, 5u);
}

TEST_F(MeshPassProcessorTest, DynamicAddAppendsVisibleCommand) {
    _batch.Elements[0].FirstInstance = 3;
    MeshDrawCommand initializer;
    _output.AddCommand(Context(), 0, initializer, 42);
    ASSERT_EQ(_visible.size(), 1u);
    EXPECT_FALSE(_visible[0].CachedCommand);
    _output.FinalizeVisibleCommands();
    EXPECT_EQ(_visible[0].CachedCommand.Get(), &_output.Commands[0]);
    EXPECT_EQ(_visible[0].SortKey, uint64_t{42} << 32);
    EXPECT_EQ(_visible[0].FirstInstance, 3u);
    EXPECT_EQ(_visible[0].InstanceCount, 1u);
}

TEST_F(MeshPassProcessorTest, CachedAddRecordsEntryOnTargetBatch) {
    CachedPassMeshDrawList list;
    CachedPassMeshDrawListContext cached{list, 2};
    _batch.Elements[0].FirstInstance = 4;
    MeshDrawCommand initializer;
    initializer.Pipeline = &_pipeline;
    initializer.IndexBuffer = {&_indices, 8, 2};
    initializer.IndexCount = 6;
    initializer.FirstIndex = 4;
    initializer.VertexOffset = -1;
    const auto& command = cached.AddCommand(Context(), 0, initializer, 9);
    EXPECT_EQ(command.IndexBuffer.Target, &_indices);
    EXPECT_EQ(command.IndexBuffer.Offset, 8u);
    EXPECT_EQ(command.IndexBuffer.Stride, 2u);
    EXPECT_EQ(command.IndexCount, 6u);
    EXPECT_EQ(command.FirstIndex, 4u);
    EXPECT_EQ(command.VertexOffset, -1);
    ASSERT_EQ(list.GetCommands().size(), 1u);
    const auto& info = *list.GetBatchSlot(2);
    EXPECT_TRUE(list.GetCommand(2));
    EXPECT_EQ(info.StateSortKey, 9u);
    EXPECT_EQ(info.FirstInstance, 4u);
}

TEST_F(MeshPassProcessorTest, BuildEmitsOneCommandPerBatch) {
    _batch.Elements.push_back(Element(3));
    _batch.Elements.push_back({.IndexBuffer = &_indices, .IndexCount = 0});
    _batch.Elements.push_back({.IndexBuffer = &_indices, .IndexCount = 3, .InstanceCount = 0});
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    EXPECT_EQ(_output.Commands[0].FirstIndex, 0u);
    EXPECT_EQ(_output.Commands[0].ValidElementMask, 3u);
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 3u);
}

TEST_F(MeshPassProcessorTest, ProcessorPublishesToEachExplicitOutput) {
    _processor.State = {.Pipeline = &_pipeline, .CustomStateSortKey = 17};
    CachedPassMeshDrawList cachedList;
    CachedPassMeshDrawListContext cached{cachedList, 2};
    _processor.AddMeshBatch(Context(), cached);
    _batch.Elements[0].FirstIndex = 3;
    _processor.AddMeshBatch(Context(), _output);
    _batch.Elements[0].FirstIndex = 6;
    _processor.AddMeshBatch(Context(), _output);

    ASSERT_EQ(cachedList.GetCommands().size(), 1u);
    EXPECT_EQ(cachedList.GetCommand(2)->FirstIndex, 0u);
    EXPECT_EQ(cachedList.GetBatchSlot(2)->StateSortKey, 17u);
    EXPECT_EQ(cachedList.GetCommand(2)->BindingStorage.Get(), &cachedList.GetBindings());
    ASSERT_EQ(_output.Commands.size(), 2u);
    EXPECT_EQ(_output.Commands[0].FirstIndex, 3u);
    EXPECT_EQ(_output.Commands[1].FirstIndex, 6u);
    EXPECT_EQ(_output.Commands[0].BindingStorage.Get(), &_output.GetBindingStorage());
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 3u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 6u);
}

TEST_F(MeshPassProcessorTest, BatchOwnsOneEntryPerNonemptyPool) {
    for (uint32_t index = 1; index < 7; ++index) _batch.Elements.push_back(Element(index * 3));
    FakeParameterSet parameters;
    const MeshShaderParameterBinding binding{1, &parameters, {}};
    const array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    Build({.Pipeline = &_pipeline, .ParameterSets = std::span{&binding, 1}, .PushConstants = MeshPushConstantBinding{0, 0, bytes}});
    ASSERT_EQ(_output.Commands.size(), 1u);
    const auto& command = _output.Commands[0];
    EXPECT_EQ(command.ValidElementMask, 127u);
    EXPECT_EQ(_output.GetBindingStorage().GetPayloadCount(), 1u);
    EXPECT_EQ(_output.GetBindingStorage().GetVertexBufferCount(), 1u);
    EXPECT_EQ(_output.GetBindingStorage().GetExtraElementsCount(), 1u);
    const auto payload = _output.GetBindingStorage().GetPayload(command.PayloadIndex);
    ASSERT_TRUE(payload);
    const auto elements = _output.GetBindingStorage().GetExtraElements(command.ExtraElementsIndex);
    ASSERT_TRUE(elements);
    ASSERT_EQ(elements->ExtraElements.size(), 6u);
    EXPECT_EQ(elements->ExtraElements.back().FirstIndex, 18u);
    EXPECT_EQ(elements->ExtraElements.back().ElementIndex, 6u);
}

TEST_F(MeshPassProcessorTest, BuildCopiesSharedStateAndVertexStreams) {
    FakeParameterSet parameters;
    const MeshShaderParameterBinding binding{1, &parameters, {}};
    Build({.Pipeline = &_pipeline, .StencilReference = 7, .CustomStateSortKey = 20, .ParameterSets = std::span{&binding, 1}});
    ASSERT_EQ(_output.Commands.size(), 1u);
    const auto& command = _output.Commands[0];
    EXPECT_EQ(command.Pipeline.Get(), &_pipeline);
    EXPECT_EQ(command.StencilReference, 7);
    EXPECT_EQ(_visible[0].SortKey, uint64_t{20} << 32);
    const auto payload = _output.GetBindingStorage().GetPayload(command.PayloadIndex);
    ASSERT_TRUE(payload);
    ASSERT_EQ(payload->ParameterSets.size(), 1u);
    EXPECT_EQ(payload->ParameterSets[0].ParameterSet.Get(), &parameters);
    const auto vertices = _output.GetBindingStorage().GetVertexBuffers(command.VertexBuffersIndex);
    ASSERT_TRUE(vertices);
    ASSERT_EQ(vertices->Bindings.size(), 1u);
    EXPECT_EQ(vertices->Bindings[0].View.Target, &_vertices);
    EXPECT_EQ(vertices->Bindings[0].View.Size, 48u);
}

TEST_F(MeshPassProcessorTest, BuildCopiesPushConstantBytes) {
    float value = 0.5f;
    const MeshPushConstantBinding push{3, 0, std::as_bytes(std::span{&value, 1})};
    Build({.Pipeline = &_pipeline, .PushConstants = push});
    value = -1.0f;
    ASSERT_EQ(_output.Commands.size(), 1u);
    const auto copied = _output.GetBindingStorage().GetPayload(_output.Commands[0].PayloadIndex)->PushConstants;
    ASSERT_TRUE(copied);
    EXPECT_EQ(copied->PushConstantId, 3u);
    ASSERT_EQ(copied->Data.size(), sizeof(float));
    float stored;
    std::memcpy(&stored, copied->Data.data(), sizeof(stored));
    EXPECT_FLOAT_EQ(stored, 0.5f);
}

TEST_F(MeshPassProcessorTest, BuildAcceptsBatchWithoutDrawableElements) {
    _batch.VertexInput = nullptr;
    _batch.Elements[0].IndexCount = 0;
    Build({.Pipeline = &_pipeline});
    EXPECT_TRUE(_output.Commands.empty());
}

TEST_F(MeshPassProcessorTest, BuildRequiresInstanceStreamUnlessDeferred) {
    AddInstanceLayout();
    EXPECT_FALSE(ValidateVertexInput(_input, false));
    Build({.Pipeline = &_pipeline, .AllowDeferredInstanceStream = true});
    ASSERT_EQ(_output.Commands.size(), 1u);
    EXPECT_EQ(_output.GetBindingStorage().GetVertexBuffers(_output.Commands[0].VertexBuffersIndex)->InstanceStreamBinding, 1u);
}

TEST_F(MeshPassProcessorTest, DynamicClearReleasesBindingsAndAllowsRebuild) {
    FakeParameterSet parameters;
    const MeshShaderParameterBinding binding{1, &parameters, {}};
    const array<byte, 4> bytes{};
    const MeshDrawCommandSharedState state{.Pipeline = &_pipeline, .ParameterSets = std::span{&binding, 1}, .PushConstants = MeshPushConstantBinding{0, 0, bytes}};
    Build(state);
    _output.FinalizeVisibleCommands();
    _visible.clear();
    _output.Clear();
    auto& storage = _output.GetBindingStorage();
    EXPECT_TRUE(storage.GetPayloadCount() == 0);
    Build(state);
    EXPECT_TRUE(ValidateMeshDrawCommand(_output.Commands[0], storage));
}

TEST_F(MeshPassProcessorTest, SparseElementsKeepSourceBitsIncludingBit31) {
    _batch.Elements.clear();
    for (uint32_t index = 0; index < 32; ++index) _batch.Elements.emplace_back();
    _batch.Elements[4] = Element(3);
    _batch.Elements[31] = Element(9);
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    EXPECT_EQ(_output.Commands[0].ValidElementMask, (uint32_t{1} << 4) | (uint32_t{1} << 31));
    _output.FinalizeVisibleCommands();
    _visible[0].ElementMask = uint32_t{1} << 31;
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 9u);
    EXPECT_EQ(encoder.VertexCalls.size(), 1u);
}

TEST_F(MeshPassProcessorTest, SingleHighBitElementNeedsNoExtraElements) {
    _batch.Elements.clear();
    for (uint32_t index = 0; index < 32; ++index) _batch.Elements.emplace_back();
    _batch.Elements[31] = Element(6);
    Build({.Pipeline = &_pipeline});
    EXPECT_TRUE(_output.GetBindingStorage().GetPayloadCount() == 0);
    EXPECT_TRUE(_output.GetBindingStorage().GetExtraElementsCount() == 0);
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 6u);
}

TEST_F(MeshPassProcessorTest, BatchBindsSharedStateOnceAndDrawsSelectedIndexBuffers) {
    FakeBuffer otherIndices{128, gpu::BufferUse::Index};
    _batch.Elements.push_back({.IndexBuffer = &otherIndices, .FirstIndex = 3, .IndexCount = 6, .VertexOffset = -2});
    _batch.Elements.push_back(Element(9));
    const array<byte, 4> bytes{};
    Build({.Pipeline = &_pipeline, .PushConstants = MeshPushConstantBinding{0, 0, bytes}});
    _output.FinalizeVisibleCommands();
    _visible[0].ElementMask = 6;
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].IndexCount, 6u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 3u);
    EXPECT_EQ(encoder.Draws[0].VertexOffset, -2);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 9u);
    ASSERT_EQ(encoder.IndexBuffers.size(), 2u);
    EXPECT_EQ(encoder.IndexBuffers[0].Target, &otherIndices);
    EXPECT_EQ(encoder.IndexBuffers[1].Target, &_indices);
    EXPECT_EQ(encoder.Pushes.size(), 1u);
    EXPECT_EQ(encoder.VertexCalls.size(), 1u);
}

TEST_F(MeshPassProcessorTest, All32ElementsDrawFromOneDynamicCommand) {
    _indices.Desc.Size = 1024;
    _batch.Elements.clear();
    for (uint32_t index = 0; index < 32; ++index) _batch.Elements.push_back(Element(index * 3));
    _batch.Elements[31].FirstInstance = 5;
    _batch.Elements[31].InstanceCount = 2;
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 32u);
    for (uint32_t index = 0; index < 32; ++index) EXPECT_EQ(encoder.Draws[index].FirstIndex, index * 3);
    EXPECT_EQ(encoder.Draws.back().FirstInstance, 5u);
    EXPECT_EQ(encoder.Draws.back().InstanceCount, 2u);
    EXPECT_EQ(encoder.IndexBuffers.size(), 1u);
    EXPECT_EQ(encoder.VertexCalls.size(), 1u);
}

TEST_F(MeshPassProcessorTest, BuildStoresAllStreamsInOneSortedGroup) {
    _input.Layouts.push_back({1, 16, gpu::VertexStepMode::Vertex});
    _input.Layouts.push_back({2, 16, gpu::VertexStepMode::Vertex});
    _input.Attributes.push_back({1, 0, "TEXCOORD", 0, gpu::VertexFormat::FLOAT32X4});
    _input.Attributes.push_back({2, 0, "COLOR", 0, gpu::VertexFormat::FLOAT32X4});
    _input.Streams = {{&_vertices, 64, 32, 2}, {&_vertices, 0, 32, 0}, {&_vertices, 32, 32, 1}};
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    auto& storage = _output.GetBindingStorage();
    EXPECT_EQ(storage.GetVertexBufferCount(), 1u);
    EXPECT_TRUE(storage.GetPayloadCount() == 0);
    EXPECT_TRUE(storage.GetExtraElementsCount() == 0);
    const auto vertices = storage.GetVertexBuffers(_output.Commands[0].VertexBuffersIndex);
    ASSERT_TRUE(vertices);
    ASSERT_EQ(vertices->Bindings.size(), 3u);
    for (uint32_t index = 0; index < 3; ++index) {
        EXPECT_EQ(vertices->Bindings[index].Binding, index);
        EXPECT_EQ(vertices->Bindings[index].View.Offset, index * 32);
    }
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.VertexCalls.size(), 1u);
    EXPECT_EQ(encoder.VertexCalls[0].size(), 3u);
}

TEST_F(MeshPassProcessorTest, MergingContiguousSingleInstanceListElementsRequiresOptIn) {
    _batch.Elements.push_back(Element(3));
    _batch.Elements.push_back(Element(6));
    Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
    _output.FinalizeVisibleCommands();
    const auto elements = _output.GetBindingStorage().GetExtraElements(_output.Commands[0].ExtraElementsIndex);
    ASSERT_TRUE(elements);
    EXPECT_EQ(elements->ContiguousMergeMask, 3u);
    EXPECT_TRUE(elements->AllElementsSharePrimaryIndexBuffer);
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].IndexCount, 9u);
}

TEST_F(MeshPassProcessorTest, MergingRespectsVisibilityHolesAndInstanceOverrides) {
    _batch.Elements.push_back(Element(3));
    _batch.Elements.push_back(Element(6));
    Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
    _output.FinalizeVisibleCommands();
    auto visible = _visible[0];
    visible.ElementMask = 5;
    test::RecordingEncoder holes;
    ASSERT_TRUE(SubmitMeshDrawCommands(holes, std::span{&visible, 1}));
    ASSERT_EQ(holes.Draws.size(), 2u);
    EXPECT_EQ(holes.Draws[1].FirstIndex, 6u);
    visible.ElementMask = 7;
    visible.InstanceCount = 2;
    visible.UseElementInstanceCount = false;
    test::RecordingEncoder instanced;
    ASSERT_TRUE(SubmitMeshDrawCommands(instanced, std::span{&visible, 1}));
    EXPECT_EQ(instanced.Draws.size(), 3u);
    visible.InstanceCount = 1;
    visible.FirstInstance = 12;
    visible.UseElementFirstInstance = false;
    test::RecordingEncoder single;
    ASSERT_TRUE(SubmitMeshDrawCommands(single, std::span{&visible, 1}));
    ASSERT_EQ(single.Draws.size(), 1u);
    EXPECT_EQ(single.Draws[0].FirstInstance, 12u);
}

TEST_F(MeshPassProcessorTest, MergingRejectsStripMisalignmentDifferentInstancesAndBaseVertices) {
    _batch.Elements.push_back(Element(3));
    const auto verifySeparate = [&]() {
        Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
        _output.FinalizeVisibleCommands();
        test::RecordingEncoder encoder;
        ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
        EXPECT_EQ(encoder.Draws.size(), 2u);
        _visible.clear();
        _output.Clear();
    };
    _batch.Topology = gpu::PrimitiveTopology::TriangleStrip;
    verifySeparate();
    _batch.Topology = gpu::PrimitiveTopology::TriangleList;
    _batch.Elements[0].IndexCount = _batch.Elements[1].FirstIndex = 2;
    verifySeparate();
    _batch.Elements[0] = Element(0);
    _batch.Elements[1] = Element(3);
    _batch.Elements[0].InstanceCount = _batch.Elements[1].InstanceCount = 2;
    verifySeparate();
    _batch.Elements[0].InstanceCount = _batch.Elements[1].InstanceCount = 1;
    _batch.Elements[1].FirstInstance = 1;
    verifySeparate();
    _batch.Elements[1].FirstInstance = 0;
    _batch.Elements[1].VertexOffset = 1;
    verifySeparate();
}

TEST_F(MeshPassProcessorTest, MergingSupportsPointAndLineListsAndHighestAdjacentBits) {
    for (const auto topology : {gpu::PrimitiveTopology::PointList, gpu::PrimitiveTopology::LineList}) {
        _batch.Topology = topology;
        _batch.Elements.clear();
        for (uint32_t i = 0; i < 32; ++i) _batch.Elements.emplace_back();
        _batch.Elements[30] = Element(0);
        _batch.Elements[31] = Element(2);
        _batch.Elements[30].IndexCount = _batch.Elements[31].IndexCount = 2;
        Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
        _output.FinalizeVisibleCommands();
        test::RecordingEncoder encoder;
        ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
        ASSERT_EQ(encoder.Draws.size(), 1u);
        EXPECT_EQ(encoder.Draws[0].IndexCount, 4u);
        _visible.clear();
        _output.Clear();
    }
}

TEST_F(MeshPassProcessorTest, CumulativeMergeCountCannotOverflowEvenWhenEachPairFits) {
    _indices.Desc.Size = uint64_t{1} << 36;
    _batch.Topology = gpu::PrimitiveTopology::PointList;
    _batch.Elements[0].IndexCount = 0x60000000;
    _batch.Elements.push_back(Element(0x60000000));
    _batch.Elements[1].IndexCount = 0x60000000;
    _batch.Elements.push_back(Element(0xc0000000));
    _batch.Elements[2].IndexCount = 0x60000000;
    Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].IndexCount, 0xc0000000u);
    EXPECT_EQ(encoder.Draws[1].IndexCount, 0x60000000u);
}

TEST_F(MeshPassProcessorTest, FirstSelectedDrawBindsIndexBufferEvenWhenPrimaryIsInvisible) {
    _batch.Elements.push_back(Element(3));
    Build({.Pipeline = &_pipeline, .AllowElementMerging = true});
    _output.FinalizeVisibleCommands();
    _visible[0].ElementMask = 2;
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.IndexBuffers.size(), 1u);
    EXPECT_EQ(encoder.IndexBuffers[0].Target, &_indices);
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 3u);
}

TEST_F(MeshPassProcessorTest, DefaultStateKeysClusterEqualBindingsAndKeepBucketsBounded) {
    _vertices.Desc.Size = 1 << 20;
    uint32_t expectedPipelineBits = 0u;
    for (uint32_t i = 0; i < 4100; ++i) {
        _input.Streams[0].Offset = i * 16;
        Build({.Pipeline = &_pipeline});
        const auto state = static_cast<uint32_t>(_visible.back().SortKey >> 32);
        if (i == 0) {
            expectedPipelineBits = state & 0xfff80000u;
            EXPECT_EQ(state >> 28, 0u);
            EXPECT_NE((state >> 19) & 0x1ffu, 0u);
        } else {
            EXPECT_EQ(state & 0xfff80000u, expectedPipelineBits);
        }
        EXPECT_EQ((state >> 10) & 0x1ffu, 0u);
        EXPECT_NE((state >> 2) & 0xffu, 0u);
        EXPECT_EQ(state & 0x3u, 0u);
    }
    const auto key = _visible.back().SortKey;
    Build({.Pipeline = &_pipeline});
    EXPECT_EQ(_visible.back().SortKey, key);
    EXPECT_EQ(_output.Commands.back().VertexBuffersIndex, _output.Commands[4099].VertexBuffersIndex);
}

TEST_F(MeshPassProcessorTest, DynamicNonIndexedVertexOutOfBoundsIsDetected) {
    // 顶点流仅容纳 3 个顶点（36 B，stride 12），FirstIndex=1, IndexCount=3 需要 4 个顶点。
    _input.Streams[0].Size = 36;
    _batch.Elements.clear();
    _batch.Elements.push_back({.IndexBuffer = nullptr, .FirstIndex = 1, .IndexCount = 3});
    EXPECT_FALSE(ValidateMeshBatchElements(_batch, false));
    EXPECT_FALSE(ValidateMeshBatchElements(_batch, true));
#if RADRAY_IS_DEBUG
    EXPECT_DEATH(Build({.Pipeline = &_pipeline}), "");
#endif
    // 缩小到 2 个顶点（FirstIndex=1, IndexCount=2 -> 3 <= 3）后合法。
    _batch.Elements[0].IndexCount = 2;
    EXPECT_TRUE(ValidateMeshBatchElements(_batch, false));
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    EXPECT_EQ(_output.Commands[0].IndexBuffer.Target, nullptr);
    EXPECT_EQ(_output.Commands[0].IndexBuffer.Offset, 0u);
    EXPECT_EQ(_output.Commands[0].IndexBuffer.Stride, 0u);
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    EXPECT_TRUE(encoder.IndexBuffers.empty());
    ASSERT_EQ(encoder.NonIndexedDraws.size(), 1u);
    EXPECT_EQ(encoder.NonIndexedDraws[0].VertexCount, 2u);
    EXPECT_EQ(encoder.NonIndexedDraws[0].FirstVertex, 1u);
}

}  // 匿名命名空间
}  // namespace radray
