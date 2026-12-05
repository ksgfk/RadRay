#include <gtest/gtest.h>

#include <radray/runtime/frame_scheduler.h>

#include "test_fakes.h"

namespace radray {
namespace {

using test::FakeBuffer;
using test::FakePipeline;
using test::RecordingEncoder;

class FrameSlotTest : public testing::Test {
protected:
    unique_ptr<FrameScheduler> Create(uint32_t slotCount) { return test::CreateScheduler(_gpu.Context, _pipeline, slotCount); }

    test::FakeGpu _gpu;
    test::CallbackPipeline* _pipeline{nullptr};
};

TEST_F(FrameSlotTest, CountsLinearOverflowAndScratchGrowthPerUse) {
    constexpr size_t initialSize = 128 * 1024;
    constexpr size_t overflowSize = 2 * initialSize;
    constexpr size_t scratchSize = 96 * 1024;
    auto scheduler = Create(1);
    ASSERT_TRUE(scheduler);
    auto& slot = scheduler->BeginFrame();
    EXPECT_EQ(slot.GetMemoryUsage().InitialBytes, 0u);
    auto& linear = slot.GetMemoryResource();
    auto* small = linear.allocate(16);
    EXPECT_EQ(slot.GetMemoryUsage().InitialBytes, initialSize);
    EXPECT_EQ(slot.GetMemoryUsage().LinearOverflow.Calls, 0u);
    auto* large = linear.allocate(overflowSize);
    linear.deallocate(large, overflowSize);
    linear.deallocate(small, 16);
    const auto used = slot.GetMemoryUsage();
    EXPECT_EQ(used.LinearOverflow.Calls, 1u);
    EXPECT_GE(used.LinearOverflow.Bytes, overflowSize);
    EXPECT_EQ(used.ScratchGrowth.Calls, 0u);
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);

    auto& next = scheduler->BeginFrame();
    auto& scratch = next.GetScratchMemoryResource();
    auto* temp = scratch.allocate(scratchSize);
    scratch.deallocate(temp, scratchSize);
    auto& reused = next.GetMemoryResource();
    auto* reusedSmall = reused.allocate(16);
    reused.deallocate(reusedSmall, 16);
    const auto growth = next.GetMemoryUsage();
    EXPECT_EQ(growth.InitialBytes, 0u);
    EXPECT_EQ(growth.LinearOverflow.Calls, 0u);
    EXPECT_EQ(growth.LinearOverflow.Bytes, 0u);
    EXPECT_GT(growth.ScratchGrowth.Calls, 0u);
    EXPECT_GE(growth.ScratchGrowth.Bytes, scratchSize);
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);

    const auto reset = scheduler->BeginFrame().GetMemoryUsage();
    EXPECT_EQ(reset.ScratchGrowth.Calls, 0u);
    EXPECT_EQ(reset.ScratchGrowth.Bytes, 0u);
}

TEST_F(FrameSlotTest, AdaptiveLinearBufferEliminatesSubsequentOverflows) {
    constexpr size_t guiLikeBytes = 200 * 1024;
    auto scheduler = Create(1);
    ASSERT_TRUE(scheduler);

    // A single transient spike does not permanently grow the initial buffer.
    {
        auto& slot = scheduler->BeginFrame();
        auto& linear = slot.GetMemoryResource();
        auto* p = linear.allocate(guiLikeBytes);
        linear.deallocate(p, guiLikeBytes);
        EXPECT_GT(slot.GetMemoryUsage().LinearOverflow.Calls, 0u);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    }
    {
        auto& slot = scheduler->BeginFrame();
        auto& linear = slot.GetMemoryResource();
        auto* p = linear.allocate(16);
        linear.deallocate(p, 16);
        EXPECT_EQ(slot.GetMemoryUsage().LinearOverflow.Calls, 0u);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    }

    // Two consecutive overflow frames trigger adaptive initial buffer growth.
    for (int frame = 0; frame < 2; ++frame) {
        auto& slot = scheduler->BeginFrame();
        auto& linear = slot.GetMemoryResource();
        auto* p = linear.allocate(guiLikeBytes);
        linear.deallocate(p, guiLikeBytes);
        EXPECT_GT(slot.GetMemoryUsage().LinearOverflow.Calls, 0u);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    }

    // Subsequent frames reuse the adapted capacity with zero linear overflow.
    for (int frame = 0; frame < 2; ++frame) {
        auto& slot = scheduler->BeginFrame();
        auto& linear = slot.GetMemoryResource();
        auto* p = linear.allocate(guiLikeBytes);
        linear.deallocate(p, guiLikeBytes);
        EXPECT_EQ(slot.GetMemoryUsage().LinearOverflow.Calls, 0u);
        EXPECT_EQ(slot.GetMemoryUsage().LinearOverflow.Bytes, 0u);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    }
}

TEST_F(FrameSlotTest, AcquireReturnsDistinctBuffersWithinFrame) {
    auto scheduler = Create(1);
    ASSERT_TRUE(scheduler);
    _pipeline->OnPrepare = [](FrameSlot& slot) {
        const auto first = slot.AcquireCommandBuffer();
        const auto second = slot.AcquireCommandBuffer();
        ASSERT_TRUE(first && second);
        EXPECT_NE(first.Get(), second.Get());
    };
    scheduler->RunFrame();
}

TEST_F(FrameSlotTest, AcquireReusesBuffersAfterSlotReset) {
    auto scheduler = Create(1);
    ASSERT_TRUE(scheduler);
    const array<size_t, 3> counts{2, 1, 2};
    vector<vector<gpu::CommandBuffer*>> frames;
    _pipeline->OnPrepare = [&](FrameSlot& slot) {
        auto& acquired = frames.emplace_back();
        for (size_t index = 0; index < counts[frames.size() - 1]; ++index) acquired.push_back(slot.AcquireCommandBuffer().Get());
    };
    for (size_t frame = 0; frame < counts.size(); ++frame) scheduler->RunFrame();
    EXPECT_EQ(frames[1][0], frames[0][0]);
    EXPECT_EQ(frames[2], frames[0]);
}

TEST_F(FrameSlotTest, AcquireReturnsNullWhenBufferCreationFails) {
    auto scheduler = Create(1);
    ASSERT_TRUE(scheduler);
    _gpu.Device->FailCommandBuffers = true;
    _pipeline->OnPrepare = [](FrameSlot& slot) { EXPECT_FALSE(slot.AcquireCommandBuffer()); };
    scheduler->RunFrame();
}

VisibleMeshDrawCommand Keyed(uint64_t sortKey, uint32_t firstInstance) {
    return {.SortKey = sortKey, .FirstInstance = firstInstance};
}

TEST(MeshPassFrameDrawListTest, SortOrdersBySortKeyAndKeepsTies) {
    MeshPassFrameDrawList list;
    list.VisibleCommands = {Keyed(2, 0), Keyed(1, 1), Keyed(2, 2), Keyed(1, 3)};
    list.SortVisibleCommands();
    vector<uint32_t> order;
    for (const auto& visible : list.VisibleCommands) order.push_back(visible.FirstInstance);
    EXPECT_EQ(order, (vector<uint32_t>{1, 3, 0, 2}));
}

TEST(MeshPassFrameDrawListTest, SortPublishesDynamicPointersAfterCommandStorageGrows) {
    MeshPassFrameDrawList list;
    list.DynamicContext.Commands.reserve(1);
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.emplace_back();
    const MeshDrawCommand cached{};
    for (uint32_t index = 0; index < 64; ++index) {
        MeshDrawCommand initializer;
        list.DynamicContext.AddCommand({primitive, batch}, 0, initializer, 63 - index);
        if (index == 31) list.VisibleCommands.push_back({.SortKey = uint64_t{32} << 32, .CachedCommand = &cached});
    }

    list.SortVisibleCommands();
    list.SortVisibleCommands();
    ASSERT_EQ(list.VisibleCommands.size(), 65u);
    EXPECT_EQ(list.VisibleCommands[0].CachedCommand.Get(), &list.DynamicContext.Commands[63]);
    EXPECT_EQ(list.VisibleCommands[32].CachedCommand.Get(), &list.DynamicContext.Commands[31]);
    EXPECT_EQ(list.VisibleCommands[33].CachedCommand.Get(), &cached);
    EXPECT_EQ(list.VisibleCommands[64].CachedCommand.Get(), &list.DynamicContext.Commands[0]);
}

TEST(MeshPassFrameDrawListTest, MovedListKeepsDynamicContextBoundToItself) {
    vector<MeshPassFrameDrawList> lists(1);
    const MeshDrawCommand cached{};
    lists[0].VisibleCommands.push_back({.SortKey = 42, .CachedCommand = &cached});
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.emplace_back();
    MeshDrawCommand initializer;
    lists[0].DynamicContext.AddCommand({primitive, batch}, 0, initializer);
    lists.resize(16);
    auto& list = lists[0];
    auto& command = list.DynamicContext.AddCommand({primitive, batch}, 0, initializer);
    ASSERT_EQ(list.VisibleCommands.size(), 3u);
    EXPECT_EQ(list.VisibleCommands[0].CachedCommand.Get(), &cached);
    EXPECT_EQ(list.VisibleCommands[0].SortKey, 42u);
    list.DynamicContext.FinalizeVisibleCommands();
    EXPECT_EQ(list.VisibleCommands[1].CachedCommand.Get(), &list.DynamicContext.Commands[0]);
    EXPECT_EQ(list.VisibleCommands[2].CachedCommand.Get(), &command);
}

TEST(MeshPassFrameDrawListTest, MoveAssignmentKeepsBorrowingAndRebindsDynamicContext) {
    MeshPassFrameDrawList source;
    const MeshDrawCommand cached{};
    source.VisibleCommands.push_back({.SortKey = 42, .CachedCommand = &cached});
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.emplace_back();
    MeshDrawCommand initializer;
    source.DynamicContext.AddCommand({primitive, batch}, 0, initializer);
    MeshPassFrameDrawList target;
    target = std::move(source);
    auto& command = target.DynamicContext.AddCommand({primitive, batch}, 0, initializer);
    ASSERT_EQ(target.VisibleCommands.size(), 3u);
    EXPECT_EQ(target.VisibleCommands[0].CachedCommand.Get(), &cached);
    EXPECT_EQ(target.VisibleCommands[0].SortKey, 42u);
    target.DynamicContext.FinalizeVisibleCommands();
    EXPECT_EQ(target.VisibleCommands[1].CachedCommand.Get(), &target.DynamicContext.Commands[0]);
    EXPECT_EQ(target.VisibleCommands[2].CachedCommand.Get(), &command);
}

TEST(MeshPassFrameDrawListTest, ClearEmptiesAllCommandsAndKeepsCapacity) {
    MeshPassFrameDrawList list;
    list.VisibleCommands.emplace_back();
    list.DynamicContext.Commands.emplace_back();
    const auto visibleCapacity = list.VisibleCommands.capacity();
    const auto dynamicCapacity = list.DynamicContext.Commands.capacity();
    list.Clear();
    EXPECT_TRUE(list.VisibleCommands.empty());
    EXPECT_TRUE(list.DynamicContext.Commands.empty());
    EXPECT_EQ(list.VisibleCommands.capacity(), visibleCapacity);
    EXPECT_EQ(list.DynamicContext.Commands.capacity(), dynamicCapacity);
}

TEST(MeshPassFrameDrawListTest, SubmitDrawsCachedAndDynamicCommands) {
    FakePipeline pipeline;
    FakeBuffer vertices{128, gpu::BufferUse::Vertex};
    FakeBuffer indices{128, gpu::BufferUse::Index};
    MeshDrawCommand command;
    command.Pipeline = &pipeline;
    MeshDrawCommandBindingStorage storage;
    MeshDrawCommandBindings bindings;
    bindings.VertexBuffers.push_back({0, {&vertices, 0, 48}});
    command.IndexBuffer = {&indices, 0, 4};
    command.IndexCount = 3;
    storage.Store(command, bindings);
    const auto cached = command;
    MeshPassFrameDrawList list;
    list.VisibleCommands.push_back({.CachedCommand = &cached});
    command.FirstIndex = 3;
    list.DynamicContext.Commands.push_back(command);
    list.VisibleCommands.push_back({.CachedCommand = &list.DynamicContext.Commands[0]});
    RecordingEncoder encoder;
    ASSERT_TRUE(list.Submit(encoder));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 0u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 3u);
}

TEST(MeshPassFrameDrawListTest, SubmitBorrowedAndDynamicCommandsWithPassBindings) {
    FakePipeline pipeline;
    FakeBuffer vertices{128, gpu::BufferUse::Vertex};
    FakeBuffer instances{128, gpu::BufferUse::Vertex};
    FakeBuffer indices{128, gpu::BufferUse::Index};
    test::FakeParameterSet parameters;
    MeshDrawCommand command;
    command.Pipeline = &pipeline;
    MeshDrawCommandBindingStorage storage;
    MeshDrawCommandBindings bindings;
    bindings.VertexBuffers.push_back({0, {&vertices, 0, 48}});
    bindings.InstanceStreamBinding = 1;
    command.IndexBuffer = {&indices, 0, 4};
    command.IndexCount = 3;
    storage.Store(command, bindings);
    MeshPassFrameDrawList list;
    const auto cached = command;
    list.VisibleCommands.push_back({.CachedCommand = &cached, .FirstInstance = 7, .InstanceCount = 2});
    command.FirstIndex = 3;
    list.DynamicContext.Commands.push_back(command);
    list.VisibleCommands.push_back({.CachedCommand = &list.DynamicContext.Commands[0], .FirstInstance = 9});
    const MeshShaderParameterBinding passBinding{0, &parameters, {}};
    const MeshPassSubmitArgs args{
        .ParameterSets = std::span{&passBinding, 1},
        .InstanceStream = gpu::VertexBufferBinding{1, {&instances, 0, 128}}};
    RecordingEncoder encoder;
    ASSERT_TRUE(list.Submit(encoder, args));
    ASSERT_EQ(encoder.Draws.size(), 2u);
    EXPECT_EQ(encoder.Draws[0].FirstIndex, 0u);
    EXPECT_EQ(encoder.Draws[0].FirstInstance, 7u);
    EXPECT_EQ(encoder.Draws[0].InstanceCount, 2u);
    EXPECT_EQ(encoder.Draws[1].FirstIndex, 3u);
    EXPECT_EQ(encoder.Draws[1].FirstInstance, 9u);
    ASSERT_EQ(encoder.ParameterBinds.size(), 1u);
    EXPECT_EQ(encoder.ParameterBinds[0].Set, &parameters);
    ASSERT_EQ(encoder.VertexCalls.size(), 2u);
    ASSERT_EQ(encoder.VertexCalls[0].size(), 1u);
    EXPECT_EQ(encoder.VertexCalls[0][0].View.Target, &instances);
}

TEST(MeshPassFrameDrawListTest, SortFreezesDynamicPointersForReadOnlySubmitAndClearAllowsNextFrame) {
    FakePipeline pipeline;
    FakeBuffer indices{1024, gpu::BufferUse::Index};
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.push_back({.IndexBuffer = &indices, .IndexCount = 3});
    MeshDrawCommand initializer;
    initializer.Pipeline = &pipeline;
    initializer.IndexBuffer = {&indices, 0, 4};
    initializer.IndexCount = 3;
    MeshPassFrameDrawList list;
    list.DynamicContext.Commands.reserve(1);
    for (uint32_t frame = 0; frame < 2; ++frame) {
        for (uint32_t index = 0; index < 64; ++index) {
            initializer.FirstIndex = index;
            list.DynamicContext.AddCommand({primitive, batch}, 0, initializer);
            list.VisibleCommands.back().FirstInstance = frame + index;
            list.VisibleCommands.back().InstanceCount = 2;
        }
        list.SortVisibleCommands();
        RecordingEncoder encoder;
        ASSERT_TRUE(list.Submit(encoder));
        ASSERT_EQ(encoder.Draws.size(), 64u);
        for (uint32_t index = 0; index < encoder.Draws.size(); ++index) {
            EXPECT_EQ(encoder.Draws[index].FirstIndex, index);
            EXPECT_EQ(encoder.Draws[index].FirstInstance, frame + index);
            EXPECT_EQ(encoder.Draws[index].InstanceCount, 2u);
        }
        list.Clear();
    }
}

TEST(MeshPassFrameDrawListTest, FinalizedDynamicBindingsSurviveListMoveAndGrowth) {
    FakePipeline pipeline;
    FakeBuffer indices{128, gpu::BufferUse::Index};
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.push_back({.IndexBuffer = &indices, .IndexCount = 3});
    vector<MeshPassFrameDrawList> lists(1);
    auto& context = lists[0].DynamicContext;
    MeshDrawCommand initializer;
    initializer.Pipeline = &pipeline;
    initializer.IndexBuffer = {&indices, 0, 4};
    initializer.IndexCount = 3;
    MeshDrawCommandBindings bindings;
    bindings.PushConstants = MeshPushConstantCommandBinding{0, 0, {byte{1}, byte{2}, byte{3}, byte{4}}};
    context.GetBindingStorage().Store(initializer, bindings);
    context.AddCommand({primitive, batch}, 0, initializer);
    lists[0].SortVisibleCommands();
    const auto storage = lists[0].VisibleCommands[0].CachedCommand->BindingStorage;
    lists.resize(16);
    MeshPassFrameDrawList moved;
    moved = std::move(lists[0]);
    lists[0].Clear();
    EXPECT_EQ(moved.VisibleCommands[0].CachedCommand->BindingStorage, storage);
    RecordingEncoder encoder;
    ASSERT_TRUE(moved.Submit(encoder));
    ASSERT_EQ(encoder.Pushes.size(), 1u);
    EXPECT_EQ(encoder.Pushes[0], (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}}));
}

TEST(MeshPassFrameDrawListTest, RadixSortMatchesStableOrderAcrossAllKeyBytesAndReusedFrames) {
    MeshPassFrameDrawList list;
    for (uint32_t frame = 0; frame < 3; ++frame) {
        list.Clear();
        for (uint32_t i = 0; i < 1024; ++i) {
            const uint64_t key = (uint64_t{(i * 37) % 19} * 0x0100010101000101ULL) ^ (uint64_t{frame} << 48);
            list.VisibleCommands.push_back(Keyed(key, i));
        }
        auto expected = list.VisibleCommands;
        std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.SortKey < b.SortKey; });
        list.SortVisibleCommands();
        for (size_t i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(list.VisibleCommands[i].SortKey, expected[i].SortKey);
            EXPECT_EQ(list.VisibleCommands[i].FirstInstance, expected[i].FirstInstance);
        }
    }
}

TEST(MeshPassFrameDrawListTest, SortAlreadySortedLargeListPreservesStableOrderAndFinalizesDynamicCommands) {
    MeshPassFrameDrawList list;
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.emplace_back();
    const MeshDrawCommand cached{};
    for (uint32_t i = 0; i < 80; ++i) {
        if (i % 4 == 0) {
            MeshDrawCommand initializer;
            list.DynamicContext.AddCommand({primitive, batch}, 0, initializer, i / 8);
            list.VisibleCommands.back().FirstInstance = i;
        } else {
            list.VisibleCommands.push_back({.SortKey = uint64_t{i / 8} << 32, .CachedCommand = &cached, .FirstInstance = i});
        }
    }
    list.SortVisibleCommands();
    ASSERT_EQ(list.VisibleCommands.size(), 80u);
    uint32_t dynamicIndex = 0;
    for (uint32_t i = 0; i < 80; ++i) {
        EXPECT_EQ(list.VisibleCommands[i].FirstInstance, i);
        if (i % 4 == 0) {
            EXPECT_EQ(list.VisibleCommands[i].CachedCommand.Get(), &list.DynamicContext.Commands[dynamicIndex++]);
        } else {
            EXPECT_EQ(list.VisibleCommands[i].CachedCommand.Get(), &cached);
        }
    }
}

TEST(MeshPassFrameDrawListTest, IndirectDrawsSurviveSlotGrowthListMovesAndClear) {
    test::FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();

    FakePipeline pipeline;
    FakeBuffer indices{128, gpu::BufferUse::Index};
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.push_back({.IndexBuffer = &indices, .IndexCount = 3});

    auto& list0 = slot.GetPassDrawList({0});
    MeshDrawCommand initializer;
    initializer.Pipeline = &pipeline;
    initializer.IndexBuffer = {&indices, 0, 4};
    initializer.IndexCount = 3;
    list0.DynamicContext.AddCommand({primitive, batch}, 0, initializer);
    list0.SortVisibleCommands();
    ASSERT_TRUE(BuildMeshPassIndirectDraws(list0.VisibleCommands, list0.IndirectDraws));
    ASSERT_EQ(list0.IndirectDraws.Batches.size(), 1u);
    ASSERT_EQ(list0.IndirectDraws.IndexedArguments.size(), 1u);

    // 触发 FrameSlot::_passDrawLists 扩容搬移。
    (void)slot.GetPassDrawList({16});
    auto& afterGrowth = slot.GetPassDrawList({0});
    ASSERT_EQ(afterGrowth.IndirectDraws.Batches.size(), 1u);
    ASSERT_EQ(afterGrowth.IndirectDraws.IndexedArguments.size(), 1u);
    EXPECT_EQ(afterGrowth.IndirectDraws.IndexedArguments[0].IndexCount, 3u);

    // 移动构造与移动赋值均完整迁移 IndirectDraws。
    MeshPassFrameDrawList moveConstructed{std::move(afterGrowth)};
    ASSERT_EQ(moveConstructed.IndirectDraws.Batches.size(), 1u);
    EXPECT_EQ(moveConstructed.IndirectDraws.IndexedArguments[0].IndexCount, 3u);

    MeshPassFrameDrawList moveAssigned;
    moveAssigned = std::move(moveConstructed);
    ASSERT_EQ(moveAssigned.IndirectDraws.Batches.size(), 1u);
    EXPECT_EQ(moveAssigned.IndirectDraws.IndexedArguments[0].IndexCount, 3u);

    FakeBuffer indirectBuf{64, gpu::BufferUse::Indirect};
    gpu::GpuDeviceCapabilities caps{};
    caps.Features.IndirectDraw = true;
    caps.Limits.MaxDrawIndirectCount = 4;
    RecordingEncoder encoder;
    ASSERT_TRUE(SubmitMeshPassIndirectDraws(encoder, moveAssigned.VisibleCommands, moveAssigned.IndirectDraws, {&indirectBuf, 0, 64}, {}, caps));
    ASSERT_EQ(encoder.IndexedIndirectDraws.size(), 1u);
    EXPECT_EQ(encoder.IndexedIndirectDraws[0].Count, 1u);

    const auto batchCap = moveAssigned.IndirectDraws.Batches.capacity();
    moveAssigned.Clear();
    EXPECT_TRUE(moveAssigned.IndirectDraws.Batches.empty());
    EXPECT_TRUE(moveAssigned.IndirectDraws.IndexedArguments.empty());
    EXPECT_EQ(moveAssigned.IndirectDraws.Batches.capacity(), batchCap);
    scheduler->WaitIdle();
}

TEST(MeshPassFrameDrawListTest, SortOddAndEvenActiveBytesPreservesStabilityAndDynamicPointers) {
    const PrimitiveSceneInfo primitive;
    MeshBatch batch;
    batch.Elements.emplace_back();
    const MeshDrawCommand cached{};

    for (const uint32_t activeBytes : {1u, 2u, 3u, 4u, 5u}) {
        MeshPassFrameDrawList list;
        list.DynamicContext.Commands.reserve(1);
        constexpr uint32_t kCount = 256;
        vector<std::pair<uint64_t, uint32_t>> expected;
        expected.reserve(kCount);
        vector<uint32_t> dynamicIndexByOrder(kCount, std::numeric_limits<uint32_t>::max());
        uint32_t nextDynamic = 0;

        for (uint32_t i = 0; i < kCount; ++i) {
            uint64_t key = 0xA5A5A5A5A5A5A5A5ULL;
            for (uint32_t b = 0; b < activeBytes; ++b) {
                const uint32_t shift = b * 8u;
                // 刻意产生重复键值以验证稳定性。
                const uint64_t byteVal = ((i * (37u + b * 14u) + b * 11u) / 3u) & 0xFFu;
                key = (key & ~(uint64_t{0xFFu} << shift)) | (byteVal << shift);
            }
            if (i % 3 == 0) {
                MeshDrawCommand initializer;
                list.DynamicContext.AddCommand({primitive, batch}, 0, initializer, 0);
                list.VisibleCommands.back().SortKey = key;
                list.VisibleCommands.back().FirstInstance = i;
                dynamicIndexByOrder[i] = nextDynamic++;
            } else {
                list.VisibleCommands.push_back({.SortKey = key, .CachedCommand = &cached, .FirstInstance = i});
            }
            expected.emplace_back(key, i);
        }

        std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        list.SortVisibleCommands();

        ASSERT_EQ(list.VisibleCommands.size(), kCount) << "activeBytes=" << activeBytes;
        for (uint32_t i = 0; i < kCount; ++i) {
            EXPECT_EQ(list.VisibleCommands[i].SortKey, expected[i].first) << "activeBytes=" << activeBytes << " i=" << i;
            EXPECT_EQ(list.VisibleCommands[i].FirstInstance, expected[i].second) << "activeBytes=" << activeBytes << " i=" << i;
            const uint32_t origIdx = expected[i].second;
            if (dynamicIndexByOrder[origIdx] != std::numeric_limits<uint32_t>::max()) {
                EXPECT_EQ(list.VisibleCommands[i].CachedCommand.Get(), &list.DynamicContext.Commands[dynamicIndexByOrder[origIdx]])
                    << "activeBytes=" << activeBytes << " i=" << i;
            } else {
                EXPECT_EQ(list.VisibleCommands[i].CachedCommand.Get(), &cached)
                    << "activeBytes=" << activeBytes << " i=" << i;
            }
        }
    }
}

TEST(MeshPassFrameDrawListTest, SortOddPassesSwapsBufferAndPreservesLargeReservationForNextFrame) {
    MeshPassFrameDrawList list;
    list.VisibleCommands.reserve(40000);
    for (uint32_t i = 0; i < 10000; ++i) {
        const uint64_t key = 0x1122334455667700ULL | ((uint64_t{i} * 73u + 19u) & 0xFFu);
        list.VisibleCommands.push_back(Keyed(key, i));
    }
    const auto* bufferBeforeFrame0Sort = list.VisibleCommands.data();
    list.SortVisibleCommands();
    EXPECT_NE(list.VisibleCommands.data(), bufferBeforeFrame0Sort);
    EXPECT_GE(list.VisibleCommands.capacity(), 40000u);
    for (size_t i = 1; i < list.VisibleCommands.size(); ++i) {
        EXPECT_LE(list.VisibleCommands[i - 1].SortKey, list.VisibleCommands[i].SortKey);
    }

    list.Clear();
    const auto* bufferFrame1 = list.VisibleCommands.data();
    for (uint32_t i = 0; i < 20000; ++i) {
        const uint64_t b0 = (uint64_t{i} * 73u + 19u) & 0xFFu;
        const uint64_t b2 = (uint64_t{i} * 131u + 7u) & 0xFFu;
        const uint64_t b4 = (uint64_t{i} * 29u + 3u) & 0xFFu;
        const uint64_t key = 0x1122330055007700ULL | b0 | (b2 << 16) | (b4 << 32);
        list.VisibleCommands.push_back(Keyed(key, i));
    }
    EXPECT_EQ(list.VisibleCommands.data(), bufferFrame1);
    list.SortVisibleCommands();
    EXPECT_EQ(list.VisibleCommands.data(), bufferBeforeFrame0Sort);
    EXPECT_GE(list.VisibleCommands.capacity(), 40000u);
    for (size_t i = 1; i < list.VisibleCommands.size(); ++i) {
        EXPECT_LE(list.VisibleCommands[i - 1].SortKey, list.VisibleCommands[i].SortKey);
    }
}

TEST(MeshPassFrameDrawListTest, SortEvenPassesWithLargeReservationKeepsVisibleBufferInPlace) {
    MeshPassFrameDrawList list;
    list.VisibleCommands.reserve(40000);
    for (uint32_t i = 0; i < 65; ++i) {
        const uint64_t b0 = (64u - i) & 0xFFu;
        const uint64_t b1 = ((i * 13u) & 0xFFu) << 8;
        list.VisibleCommands.push_back(Keyed(0x1122334455660000ULL | b1 | b0, i));
    }
    const auto* bufferBeforeSort = list.VisibleCommands.data();
    list.SortVisibleCommands();
    EXPECT_EQ(list.VisibleCommands.data(), bufferBeforeSort);
    EXPECT_GE(list.VisibleCommands.capacity(), 40000u);
    for (size_t i = 1; i < list.VisibleCommands.size(); ++i) {
        EXPECT_LE(list.VisibleCommands[i - 1].SortKey, list.VisibleCommands[i].SortKey);
    }
}

}  // namespace
}  // namespace radray
