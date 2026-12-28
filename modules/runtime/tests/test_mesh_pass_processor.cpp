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
        _batch.Element = Element(0);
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

TEST_F(MeshPassProcessorTest, DynamicAddPreservesAssembledGeometryAndUsesElementInstanceRange) {
    _batch.Element = {.IndexBuffer = &_indices, .IndexBufferOffset = 8, .IndexStride = 2, .FirstIndex = 4, .IndexCount = 6, .VertexOffset = -1, .FirstInstance = 2, .InstanceCount = 5};
    MeshDrawCommand initializer;
    initializer.Pipeline = &_pipeline;
    initializer.IndexBuffer = {&_indices, 16, 4};
    initializer.FirstIndex = 6;
    initializer.IndexCount = 9;
    initializer.VertexOffset = -2;
    auto& command = _output.AddCommand(Context(), initializer);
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
    _batch.Element.FirstInstance = 3;
    MeshDrawCommand initializer;
    _output.AddCommand(Context(), initializer, 42);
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
    _batch.Element.FirstInstance = 4;
    MeshDrawCommand initializer;
    initializer.Pipeline = &_pipeline;
    initializer.IndexBuffer = {&_indices, 8, 2};
    initializer.IndexCount = 6;
    initializer.FirstIndex = 4;
    initializer.VertexOffset = -1;
    const auto& command = cached.AddCommand(Context(), initializer, 9);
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
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    EXPECT_EQ(_output.Commands[0].FirstIndex, 0u);
    _output.FinalizeVisibleCommands();
    test::RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, _visible));
    ASSERT_EQ(encoder.Draws.size(), 1u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 0u);
}

TEST_F(MeshPassProcessorTest, ProcessorPublishesToEachExplicitOutput) {
    _processor.State = {.Pipeline = &_pipeline, .CustomStateSortKey = 17};
    CachedPassMeshDrawList cachedList;
    CachedPassMeshDrawListContext cached{cachedList, 2};
    _processor.AddMeshBatch(Context(), cached);
    _batch.Element.FirstIndex = 3;
    _processor.AddMeshBatch(Context(), _output);
    _batch.Element.FirstIndex = 6;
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
    FakeParameterSet parameters;
    const MeshShaderParameterBinding binding{1, &parameters, {}};
    const array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    Build({.Pipeline = &_pipeline, .ParameterSets = std::span{&binding, 1}, .PushConstants = MeshPushConstantBinding{0, 0, bytes}});
    ASSERT_EQ(_output.Commands.size(), 1u);
    const auto& command = _output.Commands[0];
    EXPECT_EQ(_output.GetBindingStorage().GetPayloadCount(), 1u);
    EXPECT_EQ(_output.GetBindingStorage().GetVertexBufferCount(), 1u);
    const auto payload = _output.GetBindingStorage().GetPayload(command.PayloadIndex);
    ASSERT_TRUE(payload);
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

TEST_F(MeshPassProcessorTest, BuildAcceptsBatchWithoutDrawableElement) {
    _batch.VertexInput = nullptr;
    _batch.Element.IndexCount = 0;
    Build({.Pipeline = &_pipeline});
    EXPECT_TRUE(_output.Commands.empty());
    _batch.Element.IndexCount = 3;
    _batch.Element.InstanceCount = 0;
    Build({.Pipeline = &_pipeline});
    EXPECT_TRUE(_output.Commands.empty());
}

TEST_F(MeshPassProcessorTest, BuildRequiresEveryDeclaredInstanceStreamToBeBound) {
    AddInstanceLayout();
    EXPECT_FALSE(ValidateVertexInput(_input));
    _input.Streams.push_back({&_vertices, 0, 64, 1});
    EXPECT_TRUE(ValidateVertexInput(_input));
    Build({.Pipeline = &_pipeline});
    ASSERT_EQ(_output.Commands.size(), 1u);
    const auto vertices = _output.GetBindingStorage().GetVertexBuffers(_output.Commands[0].VertexBuffersIndex);
    ASSERT_TRUE(vertices);
    EXPECT_EQ(vertices->Bindings.size(), 2u);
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
    _batch.Element = {.IndexBuffer = nullptr, .FirstIndex = 1, .IndexCount = 3};
    EXPECT_FALSE(ValidateMeshBatchElements(_batch));
#if RADRAY_IS_DEBUG
    EXPECT_DEATH(Build({.Pipeline = &_pipeline}), "");
#endif
    // 缩小到 2 个顶点（FirstIndex=1, IndexCount=2 -> 3 <= 3）后合法。
    _batch.Element.IndexCount = 2;
    EXPECT_TRUE(ValidateMeshBatchElements(_batch));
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
