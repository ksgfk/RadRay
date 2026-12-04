#include "../../gpu_impl/tests/gpu_test_fixture.h"

#include <thread>
#include "test_fakes.h"

#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/gpu_resource.h>
#include <radray/runtime/readback_queue.h>
#include <radray/runtime/render_graph_pipeline.h>

namespace radray {
namespace {

class ReadbackPipeline final : public RenderGraphFramePipeline {
public:
    ReadbackPipeline(DeviceContext& ctx, AsyncReadbackQueue& reads, gpu::Fence& fence)
        : RenderGraphFramePipeline(ctx, 1), Reads(reads), Fence(fence) {}
    void Wait(FrameSlot&) noexcept override { Fence.Wait(Submitted); }
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
        Reads.BeginFrame();
        const auto target = graph.CreateTexture({.Dim = gpu::TextureDimension::Dim2D, .Width = 7, .Height = 3, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleCount = 1, .Format = gpu::TextureFormat::RGBA8_UNORM, .Usage = gpu::TextureUse::RenderTarget | gpu::TextureUse::CopySource});
        graph.AddClearColor(target, {{0, 1, 0, 1}});
        EXPECT_TRUE(Reads.ReserveTexture(2, {6, 3, gpu::TextureFormat::RGBA8_UNORM}));
        EXPECT_FALSE(Reads.EnqueueReserved(graph, 2, target));
        EXPECT_TRUE(Reads.ReserveTexture(3, {7, 3, gpu::TextureFormat::RGBA8_UNORM}));
        EXPECT_TRUE(Reads.EnqueueReserved(graph, 3, target));
        ReadbackResultInfo info{};
        EXPECT_EQ(Reads.Poll(3, UINT64_MAX, info), ReadbackStatus::Pending);
        EXPECT_FALSE(info.Ready);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        auto next = Submitted + 1;
        plan.AddSignalFence(&Fence, next);
        if (!slot.GetQueue().Submit(plan.Build())) return false;
        Submitted = next;
        Reads.MarkSubmitted(Submitted);
        return true;
    }
    AsyncReadbackQueue& Reads;
    gpu::Fence& Fence;
    uint64_t Submitted{};
};

TEST(AsyncReadbackQueue, MapsAtReservationAndInvalidatesAtConsumption) {
    class CopyCommand final : public radray::test::FakeCommandBuffer {
    public:
        bool CopyTextureToBufferRegion(const gpu::TextureToBufferCopyDescriptor&) noexcept override { return true; }
    } command;
    radray::test::FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->EnableTextures = true;
    AsyncReadbackQueue reads{*gpu.Device, 2};
    size_t maps = 0, invalidations = 0;
    gpu.Device->OnMap = [&] { ++maps; };
    gpu.Device->OnInvalidate = [&](gpu::BufferRange) { ++invalidations; };
    const ReadbackTexturePlan plan{2, 2, gpu::TextureFormat::RGBA8_UNORM};
    gpu.Device->FailMaps = true;
    EXPECT_FALSE(reads.ReserveBuffer(1, 16));
    EXPECT_FALSE(reads.ReserveTexture(2, plan));
    ASSERT_EQ(reads.GetActiveRequestCount(), 0u);
    gpu.Device->FailMaps = false;
    ASSERT_TRUE(reads.ReserveBuffer(1, 16));
    ASSERT_TRUE(reads.ReserveTexture(2, plan));
    ASSERT_EQ(maps, 4u);
    gpu.Device->FailMaps = true;

    auto buffer = gpu.Device->CreateBuffer({.Size = 16, .Usage = gpu::BufferUse::CopySource}).Unwrap();
    auto texture = gpu.Device->CreateTexture({.Dim = gpu::TextureDimension::Dim2D, .Width = 2, .Height = 2,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = plan.Format, .Usage = gpu::TextureUse::CopySource}).Unwrap();
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<radray::test::CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    RDGTransientResourcePool pool{*gpu.Device};
    StagingBufferPool staging{*gpu.Device, 64};
    DynamicBufferArena uploads{*gpu.Device, 64};
    RDGBuilder graph{slot};
    const auto srcBuffer = graph.ImportBuffer(buffer.get(), gpu::BufferState::CopySource);
    const auto srcTexture = graph.ImportTexture(texture.get(), gpu::TextureState::CopySource);
    ASSERT_TRUE(reads.EnqueueReservedBuffer(graph, 1, srcBuffer));
    ASSERT_TRUE(reads.EnqueueReserved(graph, 2, srcTexture));
    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    pool.BeginFrame();
    ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
    command.Begin();
    ASSERT_TRUE(compiled->Record(command));
    command.End();
    gpu::CommandBuffer* commands[]{&command};
    ASSERT_TRUE(gpu.Device->Queue.Submit({.CmdBuffers = commands}));
    reads.MarkSubmitted(1);
    array<byte, 16> bytes{};
    ReadbackResultInfo info{};
    for (uint64_t id : {1u, 2u}) {
        ASSERT_EQ(reads.Poll(id, 0, info), ReadbackStatus::Pending);
        EXPECT_FALSE(info.Ready);
        ASSERT_EQ(reads.Poll(id, 1, info, bytes.data(), bytes.size()), ReadbackStatus::Ready);
        EXPECT_TRUE(info.Ready);
    }
    EXPECT_EQ(invalidations, 2u);
    EXPECT_TRUE(reads.ReserveBuffer(3, 8));
    EXPECT_EQ(maps, 4u);
}

TEST(AsyncReadbackQueue, CancelledGraphCannotPrepareAReusedRequestId) {
    radray::test::FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    AsyncReadbackQueue reads{*gpu.Device, 1};
    auto source = gpu.Device->CreateBuffer({.Size = 16, .Usage = gpu::BufferUse::CopySource}).Unwrap();
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<radray::test::CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    RDGTransientResourcePool pool{*gpu.Device};
    StagingBufferPool staging{*gpu.Device, 64};
    DynamicBufferArena uploads{*gpu.Device, 64};
    const auto build = [&](RDGBuilder& graph, uint64_t size) {
        auto handle = graph.ImportBuffer(source.get(), gpu::BufferState::CopySource);
        EXPECT_TRUE(reads.EnqueueBuffer(graph, 7, handle, 0, size));
        return graph.Compile();
    };
    RDGBuilder abandoned{slot};
    auto oldGraph = build(abandoned, 4);
    ASSERT_TRUE(oldGraph);
    reads.CancelUnsubmitted();
    RDGBuilder current{slot};
    auto newGraph = build(current, 16);
    ASSERT_TRUE(newGraph);
    pool.BeginFrame();
    EXPECT_FALSE(oldGraph->Prepare(slot, pool, staging, uploads));
    ASSERT_TRUE(newGraph->Prepare(slot, pool, staging, uploads));
    ReadbackResultInfo info{};
    EXPECT_EQ(reads.Poll(7, 0, info), ReadbackStatus::Pending);
    gpu.Device->Lost = true;
    EXPECT_EQ(reads.Poll(7, 0, info), ReadbackStatus::DeviceLost);
}

TEST(AsyncReadbackQueue, ReusesTheSmallestBufferWithinTheBucketAndDeviceLimit) {
    test::FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->Capabilities.Limits.MaxBufferSize = 6000;
    AsyncReadbackQueue reads{*gpu.Device};
    for (uint64_t size : {300u, 510u, 6000u}) ASSERT_TRUE(reads.ReserveBuffer(size, size));
    reads.CancelUnsubmitted();
    gpu.Device->BuffersUntilFailure = 0;
    EXPECT_FALSE(reads.ReserveBuffer(1, 256));
    EXPECT_TRUE(reads.ReserveBuffer(2, 257));
    EXPECT_TRUE(reads.ReserveBuffer(3, 510));
    EXPECT_TRUE(reads.ReserveBuffer(4, 4097));
}

TEST(AsyncReadbackQueue, SkippedFramesPreserveStagingAndSmallReadsLetLargeBuffersExpire) {
    class Pipeline final : public RenderGraphFramePipeline {
    public:
        Pipeline(DeviceContext& ctx, AsyncReadbackQueue& reads, gpu::Buffer& source)
            : RenderGraphFramePipeline(ctx, 1), Reads(reads), Source(source) {}
        bool HasOffscreenWork() const noexcept override { return Work; }
        void Wait(FrameSlot&) noexcept override {}
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
            Reads.BeginFrame();
            if (Size) EXPECT_TRUE(Reads.EnqueueBuffer(graph, 1, graph.ImportBuffer(&Source, gpu::BufferState::CopySource), 0, Size));
        }
        bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
            if (!RenderGraphFramePipeline::SubmitFrame(slot, plan)) return false;
            Reads.MarkSubmitted(++Submitted);
            return true;
        }
        AsyncReadbackQueue& Reads;
        gpu::Buffer& Source;
        bool Work{true};
        uint64_t Size{}, Submitted{};
    };

    constexpr uint64_t large = 1024 * 1024;
    vector<uint64_t> created, destroyed;
    test::FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->OnCreateBuffer = [&](const auto& desc) {
        if (desc.Memory == gpu::MemoryType::HostReadBack) created.push_back(desc.Size);
    };
    gpu.Device->OnBufferDestroyed = [&](const auto& desc) {
        if (desc.Memory == gpu::MemoryType::HostReadBack) destroyed.push_back(desc.Size);
    };
    auto source = gpu.Device->CreateBuffer({.Size = large, .Usage = gpu::BufferUse::CopySource}).Unwrap();
    AsyncReadbackQueue reads{*gpu.Device};
    SurfacePresenter surface{gpu.Context, {}};
    surface.UpdateHostState({32, 32, true});
    auto pipeline = make_unique<Pipeline>(gpu.Context, reads, *source);
    auto& pipe = *pipeline;
    pipe.RegisterPresenter(surface);
    auto scheduler = FrameScheduler::Create(gpu.Context, std::move(pipeline), 1).Unwrap();
    vector<byte> output(large);
    const auto read = [&](uint64_t size) {
        pipe.Size = size;
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ReadbackResultInfo info{};
        ASSERT_EQ(reads.Poll(1, pipe.Submitted, info, output.data(), output.size()), ReadbackStatus::Ready);
        EXPECT_EQ(info.PackedByteSize, size);
    };
    ASSERT_NO_FATAL_FAILURE(read(large));
    pipe.Size = 0;
    for (int frame = 0; frame < 7; ++frame) {
        pipe.Work = false;
        surface.RequestCreateRetry();
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Skipped);
        pipe.Work = true;
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    }
    ASSERT_TRUE(reads.ReserveBuffer(2, large));
    EXPECT_EQ(created, (vector<uint64_t>{large}));
    reads.CancelUnsubmitted();
    for (int frame = 1; frame <= 8; ++frame) {
        ASSERT_NO_FATAL_FAILURE(read(4));
        EXPECT_EQ(created, (vector<uint64_t>{large, 4}));
        EXPECT_EQ(destroyed.size(), frame == 8 ? 1u : 0u);
    }
    EXPECT_EQ(destroyed, (vector<uint64_t>{large}));
}

class ReadbackQueueTest : public gpu::test::BackendTest {};
TEST_P(ReadbackQueueTest, OnlySubmittedGraphCanBeConsumedAndOnlyAfterCopy) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    AsyncReadbackQueue reads{device, 2};
    auto fence = device.CreateFence().Unwrap();
    auto scheduler = FrameScheduler::Create(context, make_unique<ReadbackPipeline>(context, reads, *fence), 1).Unwrap();
    {
        RDGBuilder abandoned{scheduler->BeginFrame()};
        const auto source = abandoned.CreateTexture({.Dim = gpu::TextureDimension::Dim2D, .Width = 7, .Height = 3, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleCount = 1, .Format = gpu::TextureFormat::RGBA8_UNORM, .Usage = gpu::TextureUse::CopySource});
        EXPECT_TRUE(reads.ReserveTexture(1, {7, 3, gpu::TextureFormat::RGBA8_UNORM}));
        EXPECT_FALSE(reads.ReserveTexture(1, {7, 3, gpu::TextureFormat::RGBA8_UNORM}));
        EXPECT_TRUE(reads.EnqueueReserved(abandoned, 1, source));
    }
    reads.CancelUnsubmitted();
    scheduler->RunFrame();
    ReadbackResultInfo info{};
    EXPECT_FALSE(reads.HasRequest(1));
    EXPECT_EQ(reads.GetActiveRequestCount(), 2u);
    EXPECT_FALSE(reads.ReserveTexture(4, {7, 3, gpu::TextureFormat::RGBA8_UNORM}));
    ASSERT_EQ(reads.Poll(3, 0, info), ReadbackStatus::Pending);
    EXPECT_FALSE(info.Ready);
    reads.CancelUnsubmitted();
    EXPECT_FALSE(reads.HasRequest(2));
    scheduler->WaitIdle();
    const auto completed = fence->GetCompletedValue();
    ASSERT_EQ(reads.Poll(3, completed, info), ReadbackStatus::Ready);
    EXPECT_TRUE(info.Ready);
    ASSERT_EQ(info.PackedByteSize, 7u * 3 * 4);
    EXPECT_EQ(reads.Poll(3, completed, info), ReadbackStatus::Ready);
    vector<byte> bytes(info.PackedByteSize);
    EXPECT_EQ(reads.Poll(3, completed, info, bytes.data(), 0), ReadbackStatus::DestinationTooSmall);
    EXPECT_EQ(reads.Poll(3, completed, info, bytes.data(), bytes.size() - 1), ReadbackStatus::DestinationTooSmall);
    ASSERT_EQ(reads.Poll(3, completed, info, bytes.data(), bytes.size()), ReadbackStatus::Ready);
    for (size_t i = 0; i < bytes.size(); i += 4) {
        EXPECT_EQ(bytes[i], byte{0}); EXPECT_EQ(bytes[i + 1], byte{255});
        EXPECT_EQ(bytes[i + 2], byte{0}); EXPECT_EQ(bytes[i + 3], byte{255});
    }
    EXPECT_EQ(reads.Poll(3, completed, info), ReadbackStatus::InvalidRequest);
}
TEST_P(ReadbackQueueTest, PersistentUploadOwnedByGraphSuppliesBufferReadback) {
    EXPECT_GE(GetDevice().GetCapabilities().Limits.HostCoherentAtomSize, 1u);
    class Pipeline final : public RenderGraphFramePipeline {
    public:
        Pipeline(DeviceContext& ctx, AsyncReadbackQueue& reads, gpu::Fence& fence)
            : RenderGraphFramePipeline(ctx, 1), Reads(reads), Fence(fence) {}
        void Wait(FrameSlot&) noexcept override { Fence.Wait(1); }
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
            Reads.BeginFrame();
            const auto src = graph.ImportPersistentOwned(Upload);
            Upload.Reset();
            EXPECT_TRUE(Reads.EnqueueBuffer(graph, 7, src, 4, 4));
            const array<byte, 4> data{byte{1}, byte{2}, byte{3}, byte{4}};
            const auto shortSource = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{.MaxSize = 16, .Usage = gpu::BufferUse::CopySource},
                                                        RDGUploadSource::SnapshotBytes(data));
            EXPECT_FALSE(graph.IsDynamicBuffer(src));
            EXPECT_FALSE(graph.IsDynamicBuffer({}));
            EXPECT_TRUE(graph.IsDynamicBuffer(shortSource));
            EXPECT_TRUE(Reads.EnqueueBuffer(graph, 8, shortSource, 0, 8));
            EXPECT_TRUE(Reads.EnqueueBuffer(graph, 9, shortSource, 0, 4));
        }
        bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
            plan.AddSignalFence(&Fence, 1);
            if (!slot.GetQueue().Submit(plan.Build())) return false;
            Reads.MarkSubmitted(1);
            return true;
        }
        AsyncReadbackQueue& Reads;
        gpu::Fence& Fence;
        IntrusivePtr<GpuBuffer> Upload;
    };
    auto& device = GetDevice();
    DeviceContext ctx{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    auto fence = device.CreateFence().Unwrap();
    AsyncReadbackQueue reads{device};
    auto pipeline = make_unique<Pipeline>(ctx, reads, *fence);
    const array<byte, 4> payload{byte{5}, byte{7}, byte{11}, byte{13}};
    std::jthread producer{[&] {
        pipeline->Upload = GpuBuffer::Create(device, {.Size = 8, .Usage = gpu::BufferUse::CopySource, .Memory = GpuBufferMemory::DeviceUploadWithFallback}).Release();
        if (pipeline->Upload) std::memcpy(pipeline->Upload->GetMappedData().Unwrap() + 4, payload.data(), payload.size());
    }};
    producer.join();
    ASSERT_TRUE(pipeline->Upload);
    ASSERT_TRUE(pipeline->Upload->FlushMappedRange({4, payload.size()}));
    auto scheduler = FrameScheduler::Create(ctx, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    ReadbackResultInfo info{};
    EXPECT_EQ(reads.Poll(8, 0, info), ReadbackStatus::Pending);
    EXPECT_TRUE(reads.HasRequest(8));
    scheduler->WaitIdle();
    array<byte, 4> data{};
    ASSERT_EQ(reads.Poll(7, fence->GetCompletedValue(), info, data.data(), data.size()), ReadbackStatus::Ready);
    EXPECT_TRUE(info.Ready);
    EXPECT_EQ(info.PackedByteSize, 4u);
    EXPECT_EQ(data, payload);
    EXPECT_EQ(reads.Poll(8, fence->GetCompletedValue(), info), ReadbackStatus::SourceOutOfRange);
    EXPECT_FALSE(reads.HasRequest(8));
    ASSERT_EQ(reads.Poll(9, fence->GetCompletedValue(), info, data.data(), data.size()), ReadbackStatus::Ready);
    EXPECT_EQ(data[3], byte{4});
}

INSTANTIATE_TEST_SUITE_P(Backends, ReadbackQueueTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);
}  // namespace
}  // namespace radray
