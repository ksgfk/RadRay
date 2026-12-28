#include <gtest/gtest.h>

#include <limits>

#include <radray/runtime/mesh_pass_processor.h>

#include "test_fakes.h"

namespace radray {
namespace {

using test::FakeBuffer;
using test::FakeParameterSet;
using test::FakePipeline;
using test::RecordingEncoder;

class VertexInputTest : public testing::Test {
protected:
    VertexInputTest() {
        _input.Layouts.push_back({0, 12, gpu::VertexStepMode::Vertex});
        _input.Attributes.push_back({0, 0, "POSITION", 0, gpu::VertexFormat::FLOAT32X3});
        _input.Streams.push_back({&_vertices, 0, 48, 0});
    }
    void AddInstanceLayout(uint32_t binding, uint32_t location) {
        _input.Layouts.push_back({binding, 16, gpu::VertexStepMode::Instance});
        _input.Attributes.push_back({binding, 0, "INSTANCE", location, gpu::VertexFormat::FLOAT32X4});
    }

    FakeBuffer _vertices{128, gpu::BufferUse::Vertex};
    VertexInput _input;
};

TEST_F(VertexInputTest, AcceptsLayoutsWithBoundStreams) {
    EXPECT_TRUE(ValidateVertexInput(_input));
}

TEST_F(VertexInputTest, RejectsLayoutWithoutStream) {
    _input.Streams.clear();
    EXPECT_FALSE(ValidateVertexInput(_input));
}

TEST_F(VertexInputTest, RejectsDuplicateStreamBinding) {
    _input.Streams.push_back({&_vertices, 48, 48, 0});
    EXPECT_FALSE(ValidateVertexInput(_input));
}

TEST_F(VertexInputTest, RejectsMissingInstanceStream) {
    AddInstanceLayout(1, 1);
    EXPECT_FALSE(ValidateVertexInput(_input));
}

TEST_F(VertexInputTest, AcceptsSeveralInstanceLayoutsWhenAllStreamsBound) {
    AddInstanceLayout(1, 1);
    AddInstanceLayout(2, 2);
    _input.Streams.push_back({&_vertices, 0, 64, 1});
    _input.Streams.push_back({&_vertices, 64, 64, 2});
    EXPECT_TRUE(ValidateVertexInput(_input));
}

class MeshDrawCommandTest : public testing::Test {
protected:
    struct TestCommand : MeshDrawCommand {
        MeshDrawCommandBindings Bindings;
    };
    bool Validate(const TestCommand& command, const VisibleMeshDrawCommand& visible = {}, const MeshPassSubmitArgs& args = {}) {
        return ValidateMeshDrawCommand(command, command.Bindings, visible, args);
    }
    TestCommand MakeCommand() {
        TestCommand command;
        command.Pipeline = &_pipeline;
        command.Bindings.VertexBuffers.push_back({0, {&_vertices, 0, 48}});
        command.IndexBuffer = {&_indices, 0, 4};
        command.IndexCount = 3;
        return command;
    }

    FakePipeline _pipeline;
    FakeBuffer _vertices{128, gpu::BufferUse::Vertex};
    FakeBuffer _instances{128, gpu::BufferUse::Vertex};
    FakeBuffer _indices{128, gpu::BufferUse::Index};
    FakeParameterSet _parameters;
};

TEST_F(MeshDrawCommandTest, AcceptsCompleteCommand) {
    EXPECT_TRUE(Validate(MakeCommand()));
}

TEST_F(MeshDrawCommandTest, RejectsIndexRangePastBufferEnd) {
    auto command = MakeCommand();
    command.FirstIndex = 30;
    EXPECT_FALSE(Validate(command));
    command.FirstIndex = 29;
    EXPECT_TRUE(Validate(command));
}

TEST_F(MeshDrawCommandTest, RejectsIndexStrideOtherThanTwoOrFour) {
    auto command = MakeCommand();
    command.IndexBuffer.Stride = 3;
    EXPECT_FALSE(Validate(command));
}

TEST_F(MeshDrawCommandTest, RejectsIndexOffsetNotAlignedToStride) {
    auto command = MakeCommand();
    command.IndexBuffer.Offset = 2;
    EXPECT_FALSE(Validate(command));
}

TEST_F(MeshDrawCommandTest, RejectsInstanceRangePastUint32) {
    const VisibleMeshDrawCommand visible{.FirstInstance = std::numeric_limits<uint32_t>::max(), .InstanceCount = 2};
    EXPECT_FALSE(Validate(MakeCommand(), visible));
}

TEST_F(MeshDrawCommandTest, RejectsDuplicateVertexBinding) {
    auto command = MakeCommand();
    command.Bindings.VertexBuffers.push_back({0, {&_vertices, 48, 48}});
    EXPECT_FALSE(Validate(command));
}

TEST_F(MeshDrawCommandTest, RejectsDuplicateParameterGroup) {
    auto command = MakeCommand();
    command.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    command.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    EXPECT_FALSE(Validate(command));
}

TEST_F(MeshDrawCommandTest, RejectsCommandGroupAlsoUsedByPass) {
    auto command = MakeCommand();
    command.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    const MeshShaderParameterBinding pass{1, &_parameters, {}};
    EXPECT_FALSE(Validate(command, {}, {.ParameterSets = std::span{&pass, 1}}));
}

TEST_F(MeshDrawCommandTest, RejectsPushConstantsNotFourByteAligned) {
    auto command = MakeCommand();
    command.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 2, {byte{}, byte{}, byte{}, byte{}}};
    EXPECT_FALSE(Validate(command));
    command.Bindings.PushConstants->Offset = 0;
    command.Bindings.PushConstants->Data.pop_back();
    EXPECT_FALSE(Validate(command));
}

TEST_F(MeshDrawCommandTest, BindingStorageOwnsOverflowPayloads) {
    auto source = MakeCommand();
    source.Bindings.PushConstants = MeshPushConstantCommandBinding{3, 4, {}};
    for (uint32_t index = 0; index < 80; ++index) source.Bindings.PushConstants->Data.push_back(byte{0x37});
    source.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    for (uint32_t index = 0; index < 6; ++index) source.Bindings.ParameterSets[0].DynamicOffsets.push_back({index, 0, index * 16});
    MeshDrawCommandBindingStorage storage;
    MeshDrawCommand command = source;
    storage.Store(command, source.Bindings);
    source.Bindings = {};
    const auto push = storage.GetPayload(command.PayloadIndex)->PushConstants;
    const auto& parameters = storage.GetPayload(command.PayloadIndex)->ParameterSets;
    ASSERT_TRUE(push);
    EXPECT_EQ(push->PushConstantId, 3u);
    EXPECT_EQ(push->Offset, 4u);
    EXPECT_EQ((vector<byte>{push->Data.begin(), push->Data.end()}), (vector<byte>(80, byte{0x37})));
    ASSERT_EQ(parameters[0].DynamicOffsets.size(), 6u);
    EXPECT_EQ(parameters[0].DynamicOffsets[5], (gpu::ShaderParameterDynamicOffset{5, 0, 80}));
    EXPECT_TRUE(ValidateMeshDrawCommand(command, storage));
}

TEST_F(MeshDrawCommandTest, InternedBindingsRemainAliveUntilLastOwnerIsDestroyed) {
    auto source = MakeCommand();
    source.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    MeshDrawCommandBindingStorage storage;
    MeshDrawCommand first = source;
    MeshDrawCommand second = source;
    storage.Store(first, source.Bindings);
    storage.Store(second, source.Bindings);
    EXPECT_EQ(first.VertexBuffersIndex, second.VertexBuffersIndex);
    EXPECT_EQ(first.PayloadIndex, second.PayloadIndex);
    storage.Destroy(first);
    EXPECT_TRUE(ValidateMeshDrawCommand(second, storage));
    EXPECT_EQ(storage.GetPayloadCount(), 1u);
    storage.Destroy(second);
    EXPECT_EQ(storage.GetPayloadCount(), 0u);
    EXPECT_FALSE(storage.GetPayload(second.PayloadIndex));
    MeshDrawCommand replacement = source;
    storage.Store(replacement, source.Bindings);
    EXPECT_TRUE(ValidateMeshDrawCommand(replacement, storage));
}

TEST_F(MeshDrawCommandTest, EmptyBindingsAllocateNoPoolEntries) {
    MeshDrawCommand command;
    MeshDrawCommandBindingStorage storage;
    storage.Store(command, {});
    EXPECT_FALSE((command.PayloadIndex != kInvalidBindingIndex));
    EXPECT_TRUE(storage.GetPayloadCount() == 0);
}

class SubmitMeshDrawCommandsTest : public MeshDrawCommandTest {
protected:
    VisibleMeshDrawCommand Dynamic(const TestCommand& command) {
        auto& stored = _commands.emplace_back(static_cast<const MeshDrawCommand&>(command));
        _storage.Store(stored, command.Bindings);
        return {.CachedCommand = &stored};
    }

    MeshDrawCommandBindingStorage _storage;
    deque<MeshDrawCommand> _commands;
    RecordingEncoder _encoder;
};

TEST_F(SubmitMeshDrawCommandsTest, DrawsWithCommandGeometryAndVisibleInstances) {
    auto command = MakeCommand();
    command.FirstIndex = 6;
    command.VertexOffset = -2;
    const array commands{command};
    auto visible = Dynamic(commands[0]);
    visible.FirstInstance = 5;
    visible.InstanceCount = 3;
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, std::span{&visible, 1}));
    ASSERT_EQ(_encoder.Draws.size(), 1u);
    const auto& draw = _encoder.Draws[0];
    EXPECT_EQ(draw.IndexCount, 3u);
    EXPECT_EQ(draw.InstanceCount, 3u);
    EXPECT_EQ(draw.FirstIndex, 6u);
    EXPECT_EQ(draw.VertexOffset, -2);
    EXPECT_EQ(draw.FirstInstance, 5u);
}

TEST_F(SubmitMeshDrawCommandsTest, BindsStateInDocumentedOrder) {
    auto command = MakeCommand();
    command.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    command.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{}, byte{}, byte{}, byte{}}};
    const array commands{command};
    const auto visible = Dynamic(commands[0]);
    FakeParameterSet passParameters;
    const MeshShaderParameterBinding pass{0, &passParameters, {}};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, std::span{&visible, 1}, {.ParameterSets = std::span{&pass, 1}}));
    const vector<std::string_view> expected{"pipeline", "parameters", "vertex", "stencil", "parameters", "push", "index", "draw"};
    EXPECT_EQ(_encoder.Order, expected);
    ASSERT_EQ(_encoder.ParameterBinds.size(), 2u);
    EXPECT_EQ(_encoder.ParameterBinds[0].Set, &passParameters);
    EXPECT_EQ(_encoder.ParameterBinds[1].Set, &_parameters);
}

TEST_F(SubmitMeshDrawCommandsTest, BindsUnchangedStateOncePerCall) {
    auto command = MakeCommand();
    command.Bindings.ParameterSets.push_back({1, &_parameters, {}});
    command.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{}, byte{}, byte{}, byte{}}};
    const array commands{command, command};
    const array visible{Dynamic(commands[0]), Dynamic(commands[1])};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_EQ(_encoder.Pipelines.size(), 1u);
    EXPECT_EQ(_encoder.VertexCalls.size(), 1u);
    EXPECT_EQ(_encoder.IndexBuffers.size(), 1u);
    EXPECT_EQ(_encoder.Stencils.size(), 1u);
    EXPECT_EQ(_encoder.ParameterBinds.size(), 1u);
    EXPECT_EQ(_encoder.Pushes.size(), 1u);
    EXPECT_EQ(_encoder.Draws.size(), 2u);
}

TEST_F(SubmitMeshDrawCommandsTest, PipelineChangeRebindsPassParametersAndVertexBuffers) {
    FakePipeline other;
    auto second = MakeCommand();
    second.Pipeline = &other;
    const array commands{MakeCommand(), second};
    const array visible{Dynamic(commands[0]), Dynamic(commands[1])};
    FakeParameterSet passParameters;
    const MeshShaderParameterBinding pass{0, &passParameters, {}};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible, {.ParameterSets = std::span{&pass, 1}}));
    EXPECT_EQ(_encoder.Pipelines, (vector<gpu::GraphicsPipelineState*>{&_pipeline, &other}));
    EXPECT_EQ(_encoder.ParameterBinds.size(), 2u);
    EXPECT_EQ(_encoder.VertexCalls.size(), 2u);
    EXPECT_EQ(_encoder.IndexBuffers.size(), 1u);
}

TEST_F(SubmitMeshDrawCommandsTest, VertexSlotsBindWithoutOverwritingUnchangedSlots) {
    auto first = MakeCommand();
    first.Bindings.VertexBuffers = {{2, {&_vertices, 0, 32}}, {0, {&_vertices, 32, 32}}, {1, {&_vertices, 64, 32}}};
    auto second = first;
    second.Bindings.VertexBuffers[0].View.Offset = 16;
    second.Bindings.VertexBuffers[1].View.Offset = 48;
    const array commands{first, second};
    const array visible{Dynamic(commands[0]), Dynamic(commands[1])};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.VertexCalls.size(), 3u);
    ASSERT_EQ(_encoder.VertexCalls[0].size(), 3u);
    for (uint32_t slot = 0; slot < 3; ++slot) EXPECT_EQ(_encoder.VertexCalls[0][slot].Binding, slot);
    ASSERT_EQ(_encoder.VertexCalls[1].size(), 1u);
    EXPECT_EQ(_encoder.VertexCalls[1][0].Binding, 0u);
    ASSERT_EQ(_encoder.VertexCalls[2].size(), 1u);
    EXPECT_EQ(_encoder.VertexCalls[2][0].Binding, 2u);
}

TEST_F(SubmitMeshDrawCommandsTest, SkipsZeroInstanceCommands) {
    FakePipeline other;
    auto skipped = MakeCommand();
    skipped.Pipeline = &other;
    const array commands{MakeCommand(), skipped, MakeCommand()};
    array visible{Dynamic(commands[0]), Dynamic(commands[1]), Dynamic(commands[2])};
    visible[1].InstanceCount = 0;
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_EQ(_encoder.Draws.size(), 2u);
    EXPECT_EQ(_encoder.Pipelines.size(), 1u);
}

TEST_F(SubmitMeshDrawCommandsTest, ReturnsFalseForNullCommandPointer) {
    const array commands{MakeCommand()};
    const array visible{Dynamic(commands[0]), VisibleMeshDrawCommand{}};
    EXPECT_FALSE(SubmitMeshDrawCommands(_encoder, visible));
}

TEST_F(SubmitMeshDrawCommandsTest, ReturnsFalseWhenPushConstantsFail) {
    auto command = MakeCommand();
    command.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{}, byte{}, byte{}, byte{}}};
    const array commands{command};
    const auto visible = Dynamic(commands[0]);
    _encoder.FailPushConstants = true;
    EXPECT_FALSE(SubmitMeshDrawCommands(_encoder, std::span{&visible, 1}));
    EXPECT_TRUE(_encoder.Draws.empty());
}

TEST_F(SubmitMeshDrawCommandsTest, DebugPreflightRejectsInvalidListBeforeRecording) {
#if RADRAY_IS_DEBUG
    auto invalid = MakeCommand();
    invalid.IndexBuffer.Stride = 3;
    const array commands{MakeCommand(), invalid};
    const array visible{Dynamic(commands[0]), Dynamic(commands[1])};
    EXPECT_FALSE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_TRUE(_encoder.Order.empty());
#else
    GTEST_SKIP() << "Release submission trusts validated commands";
#endif
}

TEST_F(SubmitMeshDrawCommandsTest, EqualHandlesFromDifferentPoolsDoNotSkipBindings) {
    auto source = MakeCommand();
    source.Bindings.ParameterSets.push_back({1, &_parameters, {{0, 0, 16}}});
    const auto first = Dynamic(source);
    source.Bindings.VertexBuffers[0].View.Offset = 16;
    source.Bindings.ParameterSets[0].DynamicOffsets[0].Offset = 32;
    MeshDrawCommandBindingStorage otherStorage;
    MeshDrawCommand other = source;
    otherStorage.Store(other, source.Bindings);
    ASSERT_EQ(first.CachedCommand->PayloadIndex, other.PayloadIndex);
    const array visible{first, VisibleMeshDrawCommand{.CachedCommand = &other}, first};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.VertexCalls.size(), 3u);
    EXPECT_EQ(_encoder.VertexCalls[0][0].View.Offset, 0u);
    EXPECT_EQ(_encoder.VertexCalls[1][0].View.Offset, 16u);
    EXPECT_EQ(_encoder.VertexCalls[2][0].View.Offset, 0u);
    ASSERT_EQ(_encoder.ParameterBinds.size(), 3u);
    EXPECT_EQ(_encoder.ParameterBinds[0].DynamicOffsets[0].Offset, 16u);
    EXPECT_EQ(_encoder.ParameterBinds[1].DynamicOffsets[0].Offset, 32u);
    EXPECT_EQ(_encoder.ParameterBinds[2].DynamicOffsets[0].Offset, 16u);
}

TEST_F(SubmitMeshDrawCommandsTest, SharedHandlesRebindAfterPipelineChangeAndAcrossCalls) {
    auto source = MakeCommand();
    source.Bindings.VertexBuffers.push_back({1, {&_instances, 16, 48}});
    source.Bindings.ParameterSets.push_back({1, &_parameters, {{0, 0, 16}}});
    const auto first = Dynamic(source);
    FakePipeline otherPipeline;
    auto other = *first.CachedCommand;
    other.Pipeline = &otherPipeline;
    const array visible{first, first, VisibleMeshDrawCommand{.CachedCommand = &other}, first};
    for (uint32_t call = 0; call < 2; ++call) ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_EQ(_encoder.Draws.size(), 8u);
    EXPECT_EQ(_encoder.Pipelines.size(), 6u);
    EXPECT_EQ(_encoder.ParameterBinds.size(), 6u);
    ASSERT_EQ(_encoder.VertexCalls.size(), 6u);
    for (const auto& call : _encoder.VertexCalls) {
        ASSERT_EQ(call.size(), 2u);
        EXPECT_EQ(call[1].Binding, 1u);
        EXPECT_EQ(call[1].View.Offset, 16u);
    }
}

TEST_F(SubmitMeshDrawCommandsTest, WideVertexOffsetsAndHighSlotsRemainExact) {
    _vertices.Desc.Size = (uint64_t{1} << 32) + 128;
    auto source = MakeCommand();
    source.Bindings.VertexBuffers = {{31, {&_vertices, (uint64_t{1} << 32) + 16, 48}}};
    const auto first = Dynamic(source);
    source.Bindings.VertexBuffers[0].View.Offset += 16;
    const auto second = Dynamic(source);
    const array visible{first, first, second, first};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.VertexCalls.size(), 3u);
    EXPECT_EQ(_encoder.VertexCalls[0][0].Binding, 31u);
    EXPECT_EQ(_encoder.VertexCalls[0][0].View.Offset, (uint64_t{1} << 32) + 16);
    EXPECT_EQ(_encoder.VertexCalls[1][0].View.Offset, (uint64_t{1} << 32) + 32);
    EXPECT_EQ(_encoder.VertexCalls[2][0].View.Offset, (uint64_t{1} << 32) + 16);
}

TEST_F(MeshDrawCommandTest, CachedListMoveRebindsPayloadIdentityAndCanBeReused) {
    auto source = MakeCommand();
    source.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{1}, byte{2}, byte{3}, byte{4}}};
    vector<CachedPassMeshDrawList> lists(1);
    PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Element = {.IndexBuffer = &_indices, .IndexCount = 3};
    const auto add = [&](CachedPassMeshDrawList& list, uint32_t index) {
        CachedPassMeshDrawListContext context{list, index};
        MeshDrawCommand initializer = source;
        context.GetBindingStorage().Store(initializer, source.Bindings);
        context.AddCommand({primitive, batch}, initializer);
    };
    add(lists[0], 0);
    add(lists[0], 1);
    lists.resize(16);
    CachedPassMeshDrawList moved;
    moved = std::move(lists[0]);
    const auto& command = *moved.GetCommand(0);
    EXPECT_EQ(command.BindingStorage.Get(), &moved.GetBindings());
    EXPECT_TRUE(ValidateMeshDrawCommand(command, moved.GetBindings()));
    const VisibleMeshDrawCommand visible{.CachedCommand = &command};
    RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder, std::span{&visible, 1}));
    ASSERT_EQ(encoder.Pushes.size(), 1u);
    EXPECT_EQ(encoder.Pushes[0], (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}}));
    add(lists[0], 0);
    EXPECT_TRUE(ValidateMeshDrawCommand(*lists[0].GetCommand(0), lists[0].GetBindings()));
}

TEST_F(SubmitMeshDrawCommandsTest, VertexBindingGapsSplitOnlyAtMissingSlots) {
    auto source = MakeCommand();
    source.Bindings.VertexBuffers = {{3, {&_vertices, 64, 32}}, {0, {&_vertices, 0, 32}}, {2, {&_vertices, 32, 32}}};
    const auto visible = Dynamic(source);
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, std::span{&visible, 1}));
    ASSERT_EQ(_encoder.VertexCalls.size(), 2u);
    ASSERT_EQ(_encoder.VertexCalls[0].size(), 1u);
    EXPECT_EQ(_encoder.VertexCalls[0][0].Binding, 0u);
    ASSERT_EQ(_encoder.VertexCalls[1].size(), 2u);
    EXPECT_EQ(_encoder.VertexCalls[1][0].Binding, 2u);
    EXPECT_EQ(_encoder.VertexCalls[1][1].Binding, 3u);
}

TEST_F(SubmitMeshDrawCommandsTest, WholeVertexGroupsFromDifferentPoolsDoNotAlias) {
    auto source = MakeCommand();
    source.Bindings.VertexBuffers = {{0, {&_vertices, 0, 32}}, {1, {&_vertices, 32, 32}}, {2, {&_vertices, 64, 32}}};
    const auto first = Dynamic(source);
    for (auto& binding : source.Bindings.VertexBuffers) binding.View.Offset += 16;
    MeshDrawCommandBindingStorage otherStorage;
    MeshDrawCommand other = source;
    otherStorage.Store(other, source.Bindings);
    ASSERT_EQ(first.CachedCommand->VertexBuffersIndex, other.VertexBuffersIndex);
    const array visible{first, VisibleMeshDrawCommand{.CachedCommand = &other}, first};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.VertexCalls.size(), 3u);
    for (const auto& call : _encoder.VertexCalls) ASSERT_EQ(call.size(), 3u);
    EXPECT_EQ(_encoder.VertexCalls[0][0].View.Offset, 0u);
    EXPECT_EQ(_encoder.VertexCalls[1][0].View.Offset, 16u);
    EXPECT_EQ(_encoder.VertexCalls[2][0].View.Offset, 0u);
}

TEST_F(SubmitMeshDrawCommandsTest, PipelineChangeRebindsWholeContiguousVertexGroup) {
    auto source = MakeCommand();
    source.Bindings.VertexBuffers = {{0, {&_vertices, 0, 32}}, {1, {&_vertices, 32, 32}}, {2, {&_vertices, 64, 32}}};
    const auto first = Dynamic(source);
    FakePipeline secondPipeline;
    auto second = *first.CachedCommand;
    second.Pipeline = &secondPipeline;
    const array visible{first, first, VisibleMeshDrawCommand{.CachedCommand = &second}, first};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.VertexCalls.size(), 3u);
    for (const auto& call : _encoder.VertexCalls) ASSERT_EQ(call.size(), 3u);
    EXPECT_EQ(_encoder.Draws.size(), 4u);
}

TEST_F(SubmitMeshDrawCommandsTest, VisibleInstanceCountKeepsAll32Bits) {
    auto visible = Dynamic(MakeCommand());
    visible.InstanceCount = (uint32_t{1} << 24) + 3;
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, std::span{&visible, 1}));
    ASSERT_EQ(_encoder.Draws.size(), 1u);
    EXPECT_EQ(_encoder.Draws[0].InstanceCount, visible.InstanceCount);
}

TEST_F(MeshDrawCommandTest, InterningDistinguishesFullViewsOffsetsAndPushConstantBytes) {
    MeshDrawCommandBindingStorage storage;
    auto source = MakeCommand();
    source.Bindings.ParameterSets.push_back({1, &_parameters, {{0, 0, 16}}});
    source.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{1}, byte{2}, byte{3}, byte{4}}};
    MeshDrawCommand original = source;
    storage.Store(original, source.Bindings);
    source.Bindings.ParameterSets[0].DynamicOffsets[0].Offset = 32;
    MeshDrawCommand changedOffset = source;
    storage.Store(changedOffset, source.Bindings);
    EXPECT_EQ(original.VertexBuffersIndex, changedOffset.VertexBuffersIndex);
    EXPECT_NE(original.PayloadIndex, changedOffset.PayloadIndex);
    source.Bindings.ParameterSets[0].DynamicOffsets[0].Offset = 16;
    source.Bindings.PushConstants->Data[3] = byte{5};
    source.Bindings.VertexBuffers[0].View.Offset = uint64_t{1} << 32;
    MeshDrawCommand changedBytes = source;
    storage.Store(changedBytes, source.Bindings);
    EXPECT_NE(original.VertexBuffersIndex, changedBytes.VertexBuffersIndex);
    EXPECT_NE(original.PayloadIndex, changedBytes.PayloadIndex);
    storage.Destroy(changedOffset);
    storage.Destroy(changedBytes);
    EXPECT_TRUE(ValidateMeshDrawCommand(original, storage));
}

TEST_F(MeshDrawCommandTest, PipelineAndPayloadBucketOverflowDoesNotContaminateAdjacentFields) {
    MeshDrawCommandBindingStorage storage;
    vector<test::FakePipelineLayout> layouts(20);
    vector<FakePipeline> pipelines(520);
    for (size_t i = 0; i < layouts.size(); ++i) {
        pipelines[i].Layout = &layouts[i];
    }
    for (size_t i = 0; i < pipelines.size(); ++i) {
        MeshDrawCommand command;
        command.Pipeline = &pipelines[i];
        const auto key = storage.GetStateSortKey(command);
        if (i < layouts.size()) {
            EXPECT_NE(key >> 28, 0u);
        } else {
            EXPECT_EQ(key >> 28, 0u);
        }
        EXPECT_NE((key >> 19) & 0x1ffu, 0u);
        EXPECT_EQ(key & 0x7ffffu, 0u);
    }
    const auto basePipelineBits = storage.GetStateSortKey(MeshDrawCommand{.Pipeline = &pipelines[0]}) & 0xfff80000u;
    for (uint32_t i = 0; i < 600; ++i) {
        MeshDrawCommand command;
        command.Pipeline = &pipelines[0];
        MeshDrawCommandBindings bindings;
        bindings.ParameterSets.push_back({i, &_parameters, {}});
        storage.Store(command, bindings);
        const auto key = storage.GetStateSortKey(command);
        EXPECT_EQ(key & 0xfff80000u, basePipelineBits);
        EXPECT_NE((key >> 10) & 0x1ffu, 0u);
        EXPECT_EQ(key & 0x3ffu, 0u);
    }
    for (uint32_t i = 0; i < 300; ++i) {
        MeshDrawCommand command;
        command.Pipeline = &pipelines[0];
        command.IndexBuffer = {&_indices, i * 4u, 4u};
        command.StencilReference = static_cast<uint8_t>(i & 0xffu);
        const auto key = storage.GetStateSortKey(command);
        EXPECT_EQ(key & 0xfffffc00u, basePipelineBits);
        EXPECT_NE((key >> 2) & 0xffu, 0u);
        if (command.StencilReference == 0) {
            EXPECT_EQ(key & 0x3u, 0u);
        } else {
            EXPECT_NE(key & 0x3u, 0u);
        }
    }
}

TEST_F(MeshDrawCommandTest, StateSortKeyIsConsistentAcrossPoolsAndClustersLayoutIbStencil) {
    test::FakePipelineLayout layoutA;
    FakePipeline psoA1{&layoutA};
    FakePipeline psoA2{&layoutA};
    FakeBuffer indicesB{128, gpu::BufferUse::Index};

    MeshDrawCommandBindingStorage cachedStorage;
    MeshDrawCommandBindingStorage dynamicStorage;
    {
        auto noise = MakeCommand();
        noise.Bindings.ParameterSets.push_back({3, &_parameters, {}});
        MeshDrawCommand noiseCmd = noise;
        dynamicStorage.Store(noiseCmd, noise.Bindings);
    }

    auto makeShared = [&](gpu::GraphicsPipelineState* pso, gpu::IndexBufferView ib, uint8_t stencil) {
        auto cmd = MakeCommand();
        cmd.Pipeline = pso;
        cmd.IndexBuffer = ib;
        cmd.StencilReference = stencil;
        cmd.Bindings.ParameterSets.push_back({1, &_parameters, {{0, 0, 16}}});
        cmd.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{1}, byte{2}, byte{3}, byte{4}}};
        return cmd;
    };

    auto srcCached = makeShared(&psoA1, {&_indices, 0, 4}, 2);
    auto srcDynamic = makeShared(&psoA1, {&_indices, 0, 4}, 2);
    MeshDrawCommand cachedCmd = srcCached;
    MeshDrawCommand dynamicCmd = srcDynamic;
    cachedStorage.Store(cachedCmd, srcCached.Bindings);
    dynamicStorage.Store(dynamicCmd, srcDynamic.Bindings);
    ASSERT_NE(cachedCmd.PayloadIndex, dynamicCmd.PayloadIndex);
    EXPECT_EQ(cachedStorage.GetStateSortKey(cachedCmd), dynamicStorage.GetStateSortKey(dynamicCmd));

    auto srcA2 = makeShared(&psoA2, {&_indices, 0, 4}, 2);
    MeshDrawCommand cmdA2 = srcA2;
    cachedStorage.Store(cmdA2, srcA2.Bindings);
    const auto keyA1 = cachedStorage.GetStateSortKey(cachedCmd);
    const auto keyA2 = cachedStorage.GetStateSortKey(cmdA2);
    EXPECT_EQ(keyA1 >> 28, keyA2 >> 28);
    EXPECT_NE(keyA1 >> 28, 0u);

    auto srcOtherIb = makeShared(&psoA1, {&indicesB, 0, 4}, 2);
    MeshDrawCommand cmdOtherIb = srcOtherIb;
    cachedStorage.Store(cmdOtherIb, srcOtherIb.Bindings);
    auto srcNoIb = makeShared(&psoA1, {nullptr, 0, 0}, 2);
    MeshDrawCommand cmdNoIb = srcNoIb;
    cachedStorage.Store(cmdNoIb, srcNoIb.Bindings);
    const auto keyOtherIb = cachedStorage.GetStateSortKey(cmdOtherIb);
    const auto keyNoIb = cachedStorage.GetStateSortKey(cmdNoIb);
    EXPECT_EQ(keyA1 & 0xfffffc03u, keyOtherIb & 0xfffffc03u);
    EXPECT_EQ(keyA1 & 0xfffffc03u, keyNoIb & 0xfffffc03u);
    // 顶点和索引绑定共用 255 个非零几何桶，不同绑定的哈希可能碰撞。
    EXPECT_NE((keyA1 >> 2) & 0xffu, 0u);
    EXPECT_NE((keyNoIb >> 2) & 0xffu, 0u);
    dynamicCmd.IndexBuffer = {};
    EXPECT_EQ(dynamicStorage.GetStateSortKey(dynamicCmd), keyNoIb);

    for (uint8_t s = 0; s < 4; ++s) {
        auto srcS = makeShared(&psoA1, {&_indices, 0, 4}, s);
        MeshDrawCommand cmdS = srcS;
        cachedStorage.Store(cmdS, srcS.Bindings);
        const auto keyS = cachedStorage.GetStateSortKey(cmdS);
        EXPECT_EQ(keyS & 0xfffffffcu, keyA1 & 0xfffffffcu);
        EXPECT_EQ(keyS & 0x3u, s);
    }
}

TEST_F(SubmitMeshDrawCommandsTest, GeometryBucketCollisionStillRebindsDistinctIndexViews) {
    FakeBuffer indices{2048, gpu::BufferUse::Index};
    auto command = MakeCommand();
    command.IndexBuffer.Target = &indices;
    array<VisibleMeshDrawCommand, 256> first{};
    array<VisibleMeshDrawCommand, 2> collision{};
    uint32_t distinct = 0;
    for (uint32_t i = 0; i < first.size(); ++i) {
        command.IndexBuffer.Offset = i * 4u;
        auto visible = Dynamic(command);
        visible.SortKey = _storage.GetStateSortKey(*visible.CachedCommand);
        const auto bucket = (visible.SortKey >> 2) & 0xffu;
        ASSERT_NE(bucket, 0u);
        if (first[bucket].CachedCommand) {
            collision = {first[bucket], visible};
        } else {
            first[bucket] = visible;
            ++distinct;
        }
    }

    ASSERT_GT(distinct, 1u);
    ASSERT_TRUE(collision[0].CachedCommand);
    ASSERT_EQ(collision[0].SortKey, collision[1].SortKey);
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, collision));
    ASSERT_EQ(_encoder.IndexBuffers.size(), 2u);
    EXPECT_NE(_encoder.IndexBuffers[0].Offset, _encoder.IndexBuffers[1].Offset);
    EXPECT_EQ(_encoder.Draws.size(), 2u);
}

TEST_F(MeshDrawCommandTest, NonIndexedSharedBufferWithDifferentStridesInternsSeparatelyAndValidatesInstanceBounds) {
    MeshDrawCommandBindingStorage storage;
    TestCommand source16;
    source16.Pipeline = &_pipeline;
    source16.IndexBuffer = {nullptr, 0, 0};
    source16.IndexCount = 3;
    source16.Bindings.VertexBuffers = {{0, {&_vertices, 0, 48}}, {1, {&_instances, 0, 64}}};
    source16.Bindings.VertexStreamLayouts = {
        {0, 12, gpu::VertexStepMode::Vertex},
        {1, 16, gpu::VertexStepMode::Instance}};

    TestCommand source32 = source16;
    source32.Bindings.VertexStreamLayouts[1].ArrayStride = 32;

    MeshDrawCommand cmd16 = source16;
    MeshDrawCommand cmd32 = source32;
    storage.Store(cmd16, source16.Bindings);
    storage.Store(cmd32, source32.Bindings);

    EXPECT_NE(cmd16.VertexBuffersIndex, cmd32.VertexBuffersIndex);

    const VisibleMeshDrawCommand thirdInstance{.CachedCommand = &cmd16, .FirstInstance = 2, .InstanceCount = 1};
    const VisibleMeshDrawCommand thirdInstance32{.CachedCommand = &cmd32, .FirstInstance = 2, .InstanceCount = 1};
    EXPECT_TRUE(ValidateMeshDrawCommand(cmd16, storage, thirdInstance));
    EXPECT_FALSE(ValidateMeshDrawCommand(cmd32, storage, thirdInstance32));

    const VisibleMeshDrawCommand threeInstances16{.CachedCommand = &cmd16, .FirstInstance = 0, .InstanceCount = 3};
    const VisibleMeshDrawCommand threeInstances32{.CachedCommand = &cmd32, .FirstInstance = 0, .InstanceCount = 3};
    EXPECT_TRUE(ValidateMeshDrawCommand(cmd16, storage, threeInstances16));
    EXPECT_FALSE(ValidateMeshDrawCommand(cmd32, storage, threeInstances32));

    RecordingEncoder encoder16;
    ASSERT_TRUE(SubmitMeshDrawCommands(encoder16, std::span{&thirdInstance, 1}));
    ASSERT_EQ(encoder16.NonIndexedDraws.size(), 1u);
    EXPECT_EQ(encoder16.NonIndexedDraws[0].VertexCount, 3u);
    EXPECT_EQ(encoder16.NonIndexedDraws[0].FirstInstance, 2u);
    EXPECT_TRUE(encoder16.IndexBuffers.empty());

#if RADRAY_IS_DEBUG
    RecordingEncoder encoder32;
    EXPECT_FALSE(SubmitMeshDrawCommands(encoder32, std::span{&thirdInstance32, 1}));
    EXPECT_TRUE(encoder32.Order.empty());
#endif
}

TEST_F(SubmitMeshDrawCommandsTest, NonIndexedDrawLeavesIndexBufferStateCacheIntact) {
    auto indexed = MakeCommand();
    TestCommand nonIndexed;
    nonIndexed.Pipeline = &_pipeline;
    nonIndexed.IndexBuffer = {nullptr, 0, 0};
    nonIndexed.IndexCount = 3;
    nonIndexed.FirstIndex = 1;
    nonIndexed.Bindings.VertexBuffers = {{0, {&_vertices, 0, 48}}};
    nonIndexed.Bindings.VertexStreamLayouts = {{0, 12, gpu::VertexStepMode::Vertex}};

    const auto v0 = Dynamic(indexed);
    const auto v1 = Dynamic(nonIndexed);
    const auto v2 = Dynamic(indexed);
    const array visible{v0, v1, v2};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_EQ(_encoder.IndexBuffers.size(), 1u);
    EXPECT_EQ(_encoder.Draws.size(), 2u);
    ASSERT_EQ(_encoder.NonIndexedDraws.size(), 1u);
    EXPECT_EQ(_encoder.NonIndexedDraws[0].VertexCount, 3u);
    EXPECT_EQ(_encoder.NonIndexedDraws[0].FirstVertex, 1u);
}

TEST_F(SubmitMeshDrawCommandsTest, PushConstantsDeduplicateAcrossIdenticalInterleavedAndCrossPoolCommands) {
    auto cmdA = MakeCommand();
    cmdA.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{1}, byte{2}, byte{3}, byte{4}}};
    auto cmdNone = MakeCommand();
    auto cmdB = MakeCommand();
    cmdB.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{9}, byte{8}, byte{7}, byte{6}}};

    const auto vA = Dynamic(cmdA);
    const auto vNone = Dynamic(cmdNone);
    const auto vB = Dynamic(cmdB);

    MeshDrawCommandBindingStorage otherStorage;
    MeshDrawCommand crossPoolA = cmdA;
    otherStorage.Store(crossPoolA, cmdA.Bindings);
    const VisibleMeshDrawCommand vCrossPoolA{.CachedCommand = &crossPoolA};

    const array visible{vA, vA, vNone, vA, vCrossPoolA, vB, vA};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    EXPECT_EQ(_encoder.Draws.size(), 7u);
    ASSERT_EQ(_encoder.Pushes.size(), 3u);
    EXPECT_EQ(_encoder.Pushes[0][0], byte{1});
    EXPECT_EQ(_encoder.Pushes[1][0], byte{9});
    EXPECT_EQ(_encoder.Pushes[2][0], byte{1});
}

TEST_F(SubmitMeshDrawCommandsTest, SameLayoutPipelineChangePreservesParametersAndPushConstants) {
    test::FakePipelineLayout layoutA;
    test::FakePipelineLayout layoutB;
    FakePipeline psoA1{&layoutA};
    FakePipeline psoA2{&layoutA};
    FakePipeline psoB{&layoutB};
    FakeParameterSet passSet;
    FakeParameterSet matSet1;
    FakeParameterSet matSet2;

    auto makeCmd = [&](gpu::GraphicsPipelineState* pso, gpu::ShaderParameterSet* matSet, byte pushTag) {
        auto cmd = MakeCommand();
        cmd.Pipeline = pso;
        cmd.Bindings.ParameterSets.push_back({1, matSet, {}});
        cmd.Bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {pushTag, byte{0}, byte{0}, byte{0}}};
        return Dynamic(cmd);
    };

    const auto v0 = makeCmd(&psoA1, &matSet1, byte{1});
    const auto v1 = makeCmd(&psoA2, &matSet1, byte{1});
    const auto v2 = makeCmd(&psoA2, &matSet2, byte{2});
    const auto v3 = makeCmd(&psoB, &matSet2, byte{2});

    const MeshShaderParameterBinding passBinding{0, &passSet, {}};
    const MeshPassSubmitArgs args{.ParameterSets = std::span{&passBinding, 1}};

    const array visible{v0, v1, v2, v3};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible, args));
    EXPECT_EQ(_encoder.Pipelines, (vector<gpu::GraphicsPipelineState*>{&psoA1, &psoA2, &psoB}));
    EXPECT_EQ(_encoder.VertexCalls.size(), 3u);
    ASSERT_EQ(_encoder.ParameterBinds.size(), 5u);
    EXPECT_EQ(_encoder.ParameterBinds[0].Set, &passSet);
    EXPECT_EQ(_encoder.ParameterBinds[1].Set, &matSet1);
    EXPECT_EQ(_encoder.ParameterBinds[2].Set, &matSet2);
    EXPECT_EQ(_encoder.ParameterBinds[3].Set, &passSet);
    EXPECT_EQ(_encoder.ParameterBinds[4].Set, &matSet2);
    ASSERT_EQ(_encoder.Pushes.size(), 3u);
    EXPECT_EQ(_encoder.Pushes[0][0], byte{1});
    EXPECT_EQ(_encoder.Pushes[1][0], byte{2});
    EXPECT_EQ(_encoder.Pushes[2][0], byte{2});
    EXPECT_EQ(_encoder.Draws.size(), 4u);
}

TEST_F(SubmitMeshDrawCommandsTest, SingleElementBindsAndDeduplicatesIndexBuffers) {
    FakeBuffer ibA{128, gpu::BufferUse::Index};
    FakeBuffer ibB{128, gpu::BufferUse::Index};

    auto cmd0 = MakeCommand();
    cmd0.IndexBuffer = {&ibA, 0, 4};
    cmd0.FirstIndex = 0;
    auto cmd1 = MakeCommand();
    cmd1.IndexBuffer = {&ibB, 0, 4};
    cmd1.FirstIndex = 3;
    auto cmd2 = MakeCommand();
    cmd2.IndexBuffer = {&ibB, 0, 4};
    cmd2.FirstIndex = 6;

    const auto v0 = Dynamic(cmd0);
    const auto v1 = Dynamic(cmd1);
    const auto v2 = Dynamic(cmd2);

    const array visible{v0, v1, v2};
    ASSERT_TRUE(SubmitMeshDrawCommands(_encoder, visible));
    ASSERT_EQ(_encoder.IndexBuffers.size(), 2u);
    EXPECT_EQ(_encoder.IndexBuffers[0].Target, &ibA);
    EXPECT_EQ(_encoder.IndexBuffers[1].Target, &ibB);
    ASSERT_EQ(_encoder.Draws.size(), 3u);
    EXPECT_EQ(_encoder.Draws[0].FirstIndex, 0u);
    EXPECT_EQ(_encoder.Draws[1].FirstIndex, 3u);
    EXPECT_EQ(_encoder.Draws[2].FirstIndex, 6u);
}

}  // 匿名命名空间
}  // namespace radray
