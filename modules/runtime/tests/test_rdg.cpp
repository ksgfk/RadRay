#include <gtest/gtest.h>

#include <radray/logger.h>

#include <algorithm>
#include <cstring>
#include <cstdio>

#include <radray/runtime/rdg.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/scene.h>
#include <radray/runtime/geometry_buffer_pool.h>
#include <radray/runtime/gpu_resource.h>

#include "test_fakes.h"
#include "../../gpu_impl/src/rhi_validation.h"

using namespace radray;
using namespace radray::test;
using namespace radray::gpu;

namespace {

class ContainerProbe final : public std::pmr::memory_resource {
public:
    explicit ContainerProbe(std::pmr::memory_resource& upstream) noexcept : _upstream(upstream) {}
    size_t LiveBytes{0};
    size_t Allocations{0};
    bool Fail{false};

private:
    void* do_allocate(size_t bytes, size_t alignment) override {
        if (Fail) std::function<void()>{}();
        auto* result = _upstream.allocate(bytes, alignment);
        LiveBytes += bytes;
        ++Allocations;
        return result;
    }
    void do_deallocate(void* storage, size_t bytes, size_t alignment) override {
        EXPECT_GE(LiveBytes, bytes);
        LiveBytes -= bytes;
        _upstream.deallocate(storage, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
    std::pmr::memory_resource& _upstream;
};

struct Probe {
    struct RasterScope {
        vector<RenderPassColorAttachment> Colors;
        std::optional<RenderPassDepthStencilAttachment> Depth;
        bool AllowUavWrites;
        std::optional<Rect> Area;
    };
    vector<ResourceBarrierDescriptor> Barriers;
    vector<size_t> BarrierBatches;
    vector<RasterScope> RasterScopes;
    uint32_t ComputeScopes{0};
    vector<string> DebugGroups;
    uint32_t DebugDepth{0};
    vector<string> Executed;
    vector<BufferDescriptor> BufferAllocations;
    vector<TextureDescriptor> TextureAllocations;
    vector<TextureViewDescriptor> Views;
    unordered_map<Texture*, size_t> LiveViews;
    uint32_t Maps{0}, Flushes{0};
    uint32_t Copies{0};
    RDGBufferSlice LastBufferCopySource{};
    BufferToTextureCopyDescriptor LastTextureCopy{};
    vector<TextureRegion2D> TextureCopies;
    int32_t TextureCopiesUntilFailure{-1};
    uint32_t OpenEncoders{0};
};

class ByteBuffer final : public FakeBuffer {
public:
    ByteBuffer(BufferDescriptor desc, Probe& probe) : FakeBuffer(desc.Size, desc.Usage), Bytes(desc.Size), _probe(probe) { Desc = desc; }
    Nullable<void*> GetMappedData() noexcept override {
        ++_probe.Maps;
        return Desc.Memory == MemoryType::DeviceLocal ? nullptr : Bytes.data();
    }
    bool FlushMappedRange(BufferRange) noexcept override { ++_probe.Flushes; return true; }
    vector<byte> Bytes;

private:
    Probe& _probe;
};

class ProbeTexture final : public Texture {
public:
    explicit ProbeTexture(TextureDescriptor desc) noexcept : Desc(desc) {}
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    TextureDescriptor GetDesc() const noexcept override { return Desc; }
    TextureDescriptor Desc;
};

class ProbeView final : public TextureView {
public:
    explicit ProbeView(TextureViewDescriptor desc, Probe* probe = nullptr) noexcept : Desc(desc), Owner(probe) {
        if (Owner) ++Owner->LiveViews[Desc.Target];
    }
    ~ProbeView() noexcept override {
        if (Owner) --Owner->LiveViews.at(Desc.Target);
    }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    TextureViewDescriptor GetDesc() const noexcept override { return Desc; }
    TextureViewDescriptor Desc;
    Probe* Owner;
};

class ProbeComputeEncoder final : public ComputeCommandEncoder {
public:
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    CommandBuffer* GetCommandBuffer() const noexcept override { return nullptr; }
    void BindShaderParameterSet(uint32_t, ShaderParameterSet*, std::span<const ShaderParameterDynamicOffset>) noexcept override {}
    bool SetPushConstants(uint32_t, uint32_t, std::span<const byte>) noexcept override { return true; }
    void BindComputePipelineState(ComputePipelineState*) noexcept override {}
    void Dispatch(uint32_t, uint32_t, uint32_t) noexcept override {}
    void DispatchIndirect(Buffer*, uint64_t) noexcept override {}
};

class ProbeCommand final : public FakeCommandBuffer {
public:
    explicit ProbeCommand(Probe& probe) noexcept : _probe(probe) {}
    void ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0);
        _probe.BarrierBatches.push_back(barriers.size());
        _probe.Barriers.insert(_probe.Barriers.end(), barriers.begin(), barriers.end());
    }
    void PushDebugGroup(std::string_view name) noexcept override {
        _probe.DebugGroups.emplace_back(name);
        ++_probe.DebugDepth;
    }
    void PopDebugGroup() noexcept override {
        ASSERT_GT(_probe.DebugDepth, 0u);
        --_probe.DebugDepth;
    }
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0);
        _probe.RasterScopes.push_back({{desc.Colors.begin(), desc.Colors.end()}, desc.DepthStencil, desc.AllowUavWrites, desc.RenderArea});
        ++_probe.OpenEncoders;
        return make_unique<RecordingEncoder>();
    }
    void EndRenderPass(unique_ptr<GraphicsCommandEncoder>) noexcept override { --_probe.OpenEncoders; }
    Nullable<unique_ptr<ComputeCommandEncoder>> BeginComputePass() noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0);
        ++_probe.ComputeScopes;
        ++_probe.OpenEncoders;
        return make_unique<ProbeComputeEncoder>();
    }
    void EndComputePass(unique_ptr<ComputeCommandEncoder>) noexcept override { --_probe.OpenEncoders; }
    void CopyBufferToBuffer(Buffer* dst, uint64_t dstOffset, Buffer* src, uint64_t srcOffset, uint64_t size) noexcept override {
        ++_probe.Copies;
        _probe.LastBufferCopySource = {src, srcOffset, size};
        std::memcpy(static_cast<ByteBuffer*>(dst)->Bytes.data() + dstOffset, static_cast<ByteBuffer*>(src)->Bytes.data() + srcOffset, size);
    }
    bool CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0u);
        EXPECT_GT(_probe.DebugDepth, 0u);
        if (_probe.TextureCopiesUntilFailure == 0) return false;
        if (_probe.TextureCopiesUntilFailure > 0) --_probe.TextureCopiesUntilFailure;
        _probe.TextureCopies.push_back(desc.Region.Destination);
        _probe.LastTextureCopy = desc;
        return true;
    }

private:
    Probe& _probe;
};

class ProbeDevice final : public FakeDevice {
public:
    explicit ProbeDevice(Probe& probe) noexcept : _probe(probe) {}
    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator*) noexcept override { return make_unique<ProbeCommand>(_probe); }
    Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override {
        _probe.BufferAllocations.push_back(desc);
        if (FailAllocations) return nullptr;
        return make_unique<ByteBuffer>(desc, _probe);
    }
    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override {
        _probe.TextureAllocations.push_back(desc);
        if (FailAllocations) return nullptr;
        return make_unique<ProbeTexture>(desc);
    }
    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept override {
        _probe.Views.push_back(desc);
        return make_unique<ProbeView>(desc, &_probe);
    }
    bool FailAllocations{false};

private:
    Probe& _probe;
};

TextureDescriptor ColorDescriptor() {
    return {.Dim = TextureDimension::Dim2D, .Width = 32, .Height = 16, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::UnorderedAccess | TextureUse::Resource | TextureUse::CopySource};
}

class RDGExecutionTest : public testing::Test {
protected:
    void SetUp() override {
        auto pipeline = make_unique<CallbackPipeline>();
        pipeline->OnExtract = [&](FrameSlot& slot) {
            Recorded = Prepared = false;
            const auto buffers = Trace.BufferAllocations.size();
            const auto textures = Trace.TextureAllocations.size();
            RDGBuilder graph{slot};
            Setup(graph);
            Compiled = graph.Compile();
            ASSERT_TRUE(Compiled);
            EXPECT_EQ(Trace.BufferAllocations.size(), buffers);
            EXPECT_EQ(Trace.TextureAllocations.size(), textures);
            if (AfterCompile) AfterCompile();
        };
        pipeline->OnPrepare = [&](FrameSlot& slot) {
            if (!Compiled) return;
            Pool.BeginFrame();
            Staging.BeginFrame();
            Uploads.BeginFrame();
            Prepared = Compiled->Prepare(slot, Pool, Staging, Uploads);
            if (!Prepared) {
                EXPECT_FALSE(ExpectSuccess);
            }
            if (AfterPrepare) AfterPrepare();
            if (Prepared) {
                PreparedCommand = slot.AcquireCommandBuffer();
                ASSERT_TRUE(PreparedCommand);
            }
        };
        pipeline->OnRecord = [&](FrameSlot&) {
            if (!Prepared) return;
            auto command = PreparedCommand;
            command->Begin();
            const auto maps = Trace.Maps, flushes = Trace.Flushes;
            const auto buffers = Trace.BufferAllocations.size(), views = Trace.Views.size();
            Recorded = Compiled->Record(*command);
            EXPECT_EQ(Trace.Maps, maps);
            EXPECT_EQ(Trace.Flushes, flushes);
            EXPECT_EQ(Trace.BufferAllocations.size(), buffers);
            EXPECT_EQ(Trace.Views.size(), views);
            if (AfterRecord) AfterRecord();
            EXPECT_EQ(Recorded, ExpectSuccess);
            command->End();
        };
        pipeline->OnSubmit = [&](FrameSlot& slot) {
            if (Recorded) {
                auto* command = PreparedCommand.Get();
                auto plan = Compiled->CreateSubmitPlan({&command, 1});
                if (InspectPlan) InspectPlan(plan);
                ASSERT_TRUE(slot.GetQueue().Submit(plan.Build()));
                Compiled->CommitSubmittedStates();
            }
        };
        auto scheduler = FrameScheduler::Create(Context, std::move(pipeline), 1);
        ASSERT_TRUE(scheduler);
        Scheduler = scheduler.Release();
    }
    void TearDown() override {
        Scheduler.reset();
        EXPECT_EQ(Trace.OpenEncoders, 0);
        EXPECT_EQ(Trace.DebugDepth, 0);
    }
    void Run() { Scheduler->RunFrame(); }
    Probe Trace;
    shared_ptr<ProbeDevice> Device{make_shared<ProbeDevice>(Trace)};
    DeviceContext Context{Device, &Device->Queue};
    RDGTransientResourcePool Pool{*Device};
    StagingBufferPool Staging{*Device, 64};
    DynamicBufferArena Uploads{*Device, 64};
    bool Prepared{false}, Recorded{false};
    Nullable<CommandBuffer*> PreparedCommand{nullptr};
    Scene Source;
    unique_ptr<FrameScheduler> Scheduler;
    std::function<void(RDGBuilder&)> Setup;
    std::function<void()> AfterCompile, AfterPrepare, AfterRecord;
    std::function<void(RDGSubmitPlan&)> InspectPlan;
    Nullable<CompiledRDG*> Compiled{nullptr};
    bool ExpectSuccess{true};
};

TEST_F(RDGExecutionTest, MergesRasterAttachmentsFoldsActionsAndHoistsLaterConstants) {
    ByteBuffer ubo0{{.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, Trace};
    ByteBuffer ubo1{ubo0.Desc, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto constants0 = graph.ImportBuffer(&ubo0, BufferState::HostWrite, BufferState::HostWrite);
        const auto constants1 = graph.ImportBuffer(&ubo1, BufferState::HostWrite, BufferState::HostWrite);
        const auto color = graph.CreateTexture(ColorDescriptor());
        auto depthDesc = ColorDescriptor();
        depthDesc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        depthDesc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(depthDesc);
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {
                    std::remove_cvref_t<decltype(i)> I;
                    decltype(&Trace) TraceRef;
                };
                auto pass = graph.AddRasterPass(radray::format("raster{}", i), PassData{i, &Trace}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
            const auto& i = data.I; auto& Trace = *data.TraceRef;
                auto& encoder = static_cast<RecordingEncoder&>(ctx.GetEncoder());
                EXPECT_FALSE(encoder.Stencils.empty());
                if (!encoder.Stencils.empty()) {
                    EXPECT_EQ(encoder.Stencils.back(), 0);
                }
                encoder.SetStencilReference(7);
                EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{4}));
                Trace.Executed.emplace_back(radray::format("raster{}", i));
                return true; });

                const auto load = i == 0 ? LoadAction::Clear : LoadAction::Load;
                const auto store = i == 2 ? StoreAction::Discard : StoreAction::Store;
                pass.WriteColor(0, color, load, store, {float(i) * 0.25f, 0.5f, 0.75f, 1.0f})
                    .SetDepthStencil(depth, TextureState::DepthWrite, load, store, load, store, {0.5f + float(i) * 0.1f, uint8_t(i + 3)})
                    .ReadBuffer(i == 1 ? constants1 : constants0, BufferState::CBuffer);
            };
        }
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"raster0", "raster1", "raster2"}));
    EXPECT_EQ(Trace.DebugGroups, Trace.Executed);
    ASSERT_EQ(Trace.RasterScopes.size(), 1);
    const auto& scope = Trace.RasterScopes.front();
    EXPECT_EQ(scope.Colors[0].Load, LoadAction::Clear);
    EXPECT_EQ(scope.Colors[0].Store, StoreAction::Discard);
    EXPECT_EQ(scope.Colors[0].Clear.Value, (array<float, 4>{0.0f, 0.5f, 0.75f, 1.0f}));
    ASSERT_TRUE(scope.Depth);
    EXPECT_EQ(scope.Depth->DepthLoad, LoadAction::Clear);
    EXPECT_EQ(scope.Depth->DepthStore, StoreAction::Discard);
    EXPECT_EQ(scope.Depth->StencilLoad, LoadAction::Clear);
    EXPECT_EQ(scope.Depth->StencilStore, StoreAction::Discard);
    EXPECT_EQ(scope.Depth->Clear.Depth, 0.5f);
    EXPECT_EQ(scope.Depth->Clear.Stencil, 3);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{4, 2}));
}

TEST(RDG, PersistentMappedBufferAcceptsGraphWritesInEitherImportOrder) {
    FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->Capabilities.Limits.HostCoherentAtomSize = 64;
    size_t maps = 0;
    gpu.Device->OnMap = [&] { ++maps; };
    gpu.Device->FailMaps = true;
    EXPECT_FALSE(GpuBuffer::Create(*gpu.Device, {128, BufferUse::CopySource, GpuBufferMemory::DeviceUploadWithFallback}));
    gpu.Device->FailMaps = false;
    auto upload = GpuBuffer::Create(*gpu.Device, {128, BufferUse::CopySource, GpuBufferMemory::DeviceUploadWithFallback}).Unwrap();
    EXPECT_EQ(upload->AlignSliceSize(65), 128u);
    EXPECT_EQ(upload->AlignSliceSize(UINT64_MAX), 0u);
    const array<byte, 4> bytes{byte{9}};
    std::memcpy(upload->GetMappedData().Unwrap() + 64, bytes.data(), bytes.size());
    ASSERT_TRUE(upload->FlushMappedRange({64, bytes.size()}));
    for (bool rawFirst : {false, true}) {
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        auto& slot = scheduler->BeginFrame();
        RDGBuilder graph{slot};
        auto raw = graph.ImportBuffer(upload->GetBuffer(), BufferState::HostWrite, BufferState::HostWrite);
        if (!rawFirst) graph.ImportPersistentOwned(upload);
        graph.UploadBuffer(raw, 0, RDGUploadSource::SnapshotBytes(bytes));
        if (rawFirst) graph.ImportPersistentBorrowed(*upload);
        graph.MarkOutput(raw);
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        RDGTransientResourcePool pool{*gpu.Device};
        StagingBufferPool staging{*gpu.Device};
        DynamicBufferArena dynamic{*gpu.Device};
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, dynamic));
        EXPECT_EQ(upload->GetMappedData().Unwrap()[0], bytes[0]);
        EXPECT_EQ(upload->GetMappedData().Unwrap()[64], bytes[0]);
        EXPECT_EQ(staging.GetCapacity(), 0u);
    }
    {
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGBuilder graph{scheduler->BeginFrame()};
        auto raw = graph.ImportBuffer(upload->GetBuffer(), BufferState::HostWrite, BufferState::HostWrite);
        graph.UploadBuffer(raw, 0, RDGUploadSource::SnapshotBytes(bytes));
        graph.MarkOutput(raw);
        EXPECT_TRUE(graph.Compile());
    }
    EXPECT_EQ(maps, 2u);
}

TEST(RDG, CullsDeadMeshPassesAndKeepsFirstDeclarationOrder) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto live = graph.CreateTexture(ColorDescriptor());
    const auto dead = graph.CreateTexture(ColorDescriptor());
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("dead", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.UseMeshPass({2}).WriteColor(0, dead, LoadAction::Clear, StoreAction::Store);
    };
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("live", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.UseMeshPass({3}).UseMeshPass({1}).UseMeshPass({3}).WriteColor(0, live, LoadAction::Clear, StoreAction::Store);
    };
    graph.MarkOutput(live);

    const auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    const auto passes = compiled->GetAliveMeshPasses();
    ASSERT_EQ(passes.size(), 2);
    EXPECT_EQ(passes[0], MeshPassId{3});
    EXPECT_EQ(passes[1], MeshPassId{1});
}

TEST(RDG, BlackboardIsPerGraphAndWholeResourceClearRejectsMipChains) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    RDGBuilder graph{slot}, other{slot};
    auto& board = graph.GetBlackboard();
    EXPECT_FALSE(board.Get<int>());
    ASSERT_TRUE(board.Emplace<int>(7));
    EXPECT_FALSE(board.Emplace<int>(8));
    EXPECT_EQ(*board.Get<int>(), 7);
    EXPECT_FALSE(other.GetBlackboard().Get<int>());
    auto desc = ColorDescriptor();
    desc.MipLevels = 2;
    graph.AddClearColor(graph.CreateTexture(desc), {});
    EXPECT_FALSE(graph.Compile());
    desc.Format = TextureFormat::D24_UNORM_S8_UINT;
    desc.Usage = TextureUse::DepthStencilWrite;
    other.AddClearDepthStencil(other.CreateTexture(desc), {1, 0}, true, true);
    EXPECT_FALSE(other.Compile());
}

TEST_F(RDGExecutionTest, SingleAspectClearPreservesTheOtherAspectAndItsWriter) {
    Setup = [](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D24_UNORM_S8_UINT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        graph.AddClearDepthStencil(depth, {0.5f, 7});
        graph.AddClearDepthStencil(depth, {0.25f, 0}, true, false);
        graph.AddClearDepthStencil(depth, {1.f, 11}, false, true);
        graph.MarkOutput(depth);
    };
    Run();
    ASSERT_EQ(Trace.RasterScopes.size(), 3u);
    const auto& depth = *Trace.RasterScopes[1].Depth;
    EXPECT_EQ(depth.DepthLoad, LoadAction::Clear);
    EXPECT_EQ(depth.StencilLoad, LoadAction::Load);
    EXPECT_EQ(depth.StencilStore, StoreAction::Store);
    const auto& stencil = *Trace.RasterScopes[2].Depth;
    EXPECT_EQ(stencil.StencilLoad, LoadAction::Clear);
    EXPECT_EQ(stencil.DepthLoad, LoadAction::Load);
    EXPECT_EQ(stencil.DepthStore, StoreAction::Store);
}

TEST(RDG, RejectsAreasOutsideTheSelectedMipAndInvalidClearRanges) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    auto desc = ColorDescriptor();
    desc.MipLevels = 2;
    for (const auto area : {Rect{-1, 0, 1, 1}, Rect{0, -1, 1, 1}, Rect{0, 0, 0, 1}, Rect{0, 0, 1, 0},
                            Rect{16, 0, 1, 1}, Rect{0, 8, 1, 1}, Rect{1, 1, UINT32_MAX, UINT32_MAX}}) {
        RDGBuilder graph{slot};
        graph.AddClearColor(graph.CreateTexture(desc), {}, {0, 1, 1, 1}, area);
        EXPECT_FALSE(graph.Compile());
    }
    RDGBuilder color{slot}, depth{slot}, aspect{slot};
    EXPECT_FALSE(color.AddClearColor(color.CreateTexture(desc), {}, {0, 1, 0, 2}).IsValid());
    EXPECT_FALSE(color.Compile());
    desc.Format = TextureFormat::D24_UNORM_S8_UINT;
    desc.Usage = TextureUse::DepthStencilWrite;
    EXPECT_FALSE(depth.AddClearDepthStencil(depth.CreateTexture(desc), {}, SubresourceRange{0, 1, 0, 2}).IsValid());
    EXPECT_FALSE(depth.Compile());
    aspect.AddClearDepthStencil(aspect.CreateTexture(desc), {}, {0, 1, 0, 1, TextureAspect::Depth});
    EXPECT_FALSE(aspect.Compile());
}

TEST_F(RDGExecutionTest, MergeRequiresSameEffectiveAreaAndLayer) {
    Device->EnableTextures = true;
    Setup = [](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Dim = TextureDimension::Dim2DArray;
        desc.DepthOrArraySize = 2;
        const auto color = graph.CreateTexture(desc);
        graph.AddClearColor(color, {}, {0, 2, 0, 1});
        auto load = [&](SubresourceRange range, Rect area) {
            graph.AddRasterPass("load", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; })
                .SetRenderArea(area).WriteColor(0, color, LoadAction::Load, StoreAction::Store, {}, range);
        };
        load({0, SubresourceRange::All, 0, 1}, {0, 0, desc.Width, desc.Height});
        load({0, 1, 0, 1}, {0, 0, 4, 4});
        load({1, 1, 0, 1}, {0, 0, 4, 4});
        load({1, 1, 0, 1}, {1, 0, 4, 4});
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 4u);
}

TEST(RDG, OrderBarriersBridgeCulledIntervalsAndDoNotKeepDeadPassesAlive) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    auto compute = [&](const char* name) { return graph.AddComputePass(name, 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }); };
    auto copy = [&](const char* name) { return graph.AddCopyPass(name, 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }); };
    const auto start = compute("start").NeverCull().GetHandle();
    graph.AddOrderBarrier(start);
    compute("dead interval");
    graph.AddOrderBarrier(copy("culled barrier").GetHandle());
    graph.AddOrderBarrier(compute("middle").NeverCull().GetHandle());
    const auto interior = compute("work").NeverCull().GetHandle();
    const auto next = copy("copy").NeverCull().GetHandle();
    graph.AddOrderDependency(interior, next);
    graph.AddOrderDependency(interior, next);
    graph.AddOrderBarrier(copy("end").NeverCull().GetHandle());
    const auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    EXPECT_EQ(compiled->GetRecordedPassNames(), (vector<string>{"start", "middle", "work", "copy", "end"}));
}

TEST(RDG, RejectsInvalidOrderEdgesAndBarrierRegistrations) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    for (int scenario = 0; scenario < 6; ++scenario) {
        RDGBuilder graph{slot};
        const auto first = graph.AddCopyPass("first", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).GetHandle();
        const auto last = graph.AddComputePass("last", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).GetHandle();
        switch (scenario) {
            case 0: graph.AddOrderDependency(first, first); break;
            case 1: graph.AddOrderDependency(last, first); break;
            case 2: graph.AddOrderDependency(first, {}); break;
            case 3: graph.AddOrderBarrier({}); break;
            case 4: graph.AddOrderBarrier(first); break;
            case 5: graph.AddOrderBarrier(last); graph.AddOrderBarrier(last); break;
        }
        EXPECT_FALSE(graph.Compile()) << scenario;
    }
}

TEST_F(RDGExecutionTest, PartialClearsKeepPreviousMipsAndBindExactAttachmentRange) {
    Device->EnableTextures = true;
    Setup = [](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Dim = TextureDimension::Dim2DArray;
        desc.DepthOrArraySize = 2;
        desc.MipLevels = 2;
        const auto color = graph.CreateTexture(desc);
        graph.AddClearColor(color, {1, 0, 0, 1}, SubresourceRange{0, 2, 0, 1});
        graph.AddClearColor(color, {0, 0, 1, 1}, SubresourceRange{1, 1, 1, 1}, Rect{3, 2, 4, 2});
        graph.MarkOutput(color);
    };
    Run();
    ASSERT_EQ(Trace.RasterScopes.size(), 2u);
    const auto& second = Trace.RasterScopes.back();
    ASSERT_TRUE(second.Area);
    EXPECT_EQ(second.Area->X, 3);
    EXPECT_EQ(second.Area->Y, 2);
    EXPECT_EQ(second.Area->Width, 4u);
    EXPECT_EQ(second.Area->Height, 2u);
    const auto range = second.Colors.front().View->GetDesc().Range;
    EXPECT_EQ(range.BaseArrayLayer, 1u);
    EXPECT_EQ(range.ArrayLayerCount, 1u);
    EXPECT_EQ(range.BaseMipLevel, 1u);
}

TEST_F(RDGExecutionTest, SubresourceViewsUseTheirTextureOwnersAndReleaseRawImportsAtWaitIdle) {
    Device->EnableTextures = true;
    Device->Capabilities.Limits.MaxTexture2DDimension = 32;
    Device->Capabilities.Limits.MaxTextureArrayLayers = 1;
    auto desc = ColorDescriptor();
    desc.MipLevels = 2;
    ProbeTexture raw{desc};
    auto persistent = GpuTexture::Create(*Device, {.Width = desc.Width, .Height = desc.Height, .MipLevels = 2,
        .Format = desc.Format, .Usage = desc.Usage}).Unwrap();
    const RDGTextureViewDescriptor mip{.Range = {0, 1, 1, 1}, .Usage = TextureViewUsage::UnorderedAccess};
    array<TextureView*, 3> views{};
    struct Pass {
        array<RDGTextureHandle, 3> Textures;
        RDGTextureViewDescriptor Mip;
        array<TextureView*, 3>* Views;
    };
    Setup = [&](RDGBuilder& graph) {
        const array handles{graph.CreateTexture(desc), graph.ImportPersistentOwned(persistent),
                            graph.ImportTexture(&raw, TextureState::Undefined)};
        auto pass = graph.AddComputePass("mip views", Pass{handles, mip, &views},
            +[](const Pass& data, RDGComputePassContext& context) noexcept {
                for (size_t i = 0; i < data.Textures.size(); ++i)
                    EXPECT_EQ(context.ResolveView(data.Textures[i], data.Mip).Get(), (*data.Views)[i]);
                return true;
            }, +[](Pass& data, RDGPrepareContext& context) noexcept {
                for (size_t i = 0; i < data.Textures.size(); ++i) {
                    const auto view = context.ResolveView(data.Textures[i], data.Mip);
                    if (!view) return false;
                    (*data.Views)[i] = view.Get();
                }
                return true;
            });
        for (const auto texture : handles) pass.WriteTexture(texture);
        pass.NeverCull();
    };
    Run();
    auto* transient = views[0];
    auto* owned = views[1];
    ASSERT_NE(transient, nullptr);
    ASSERT_NE(owned, nullptr);
    auto* transientTexture = transient->GetDesc().Target;
    EXPECT_GT(Trace.LiveViews[&raw], 0u);
    Scheduler->WaitIdle();
    EXPECT_EQ(Trace.LiveViews[&raw], 0u);
    EXPECT_GT(Trace.LiveViews[transientTexture], 0u);
    EXPECT_EQ(persistent->GetOrCreateView(*Device, mip).Get(), owned);
    Run();
    EXPECT_EQ(views[0], transient);
    EXPECT_EQ(views[1], owned);
    Scheduler->WaitIdle();
    EXPECT_EQ(Trace.LiveViews[&raw], 0u);
}

TEST(RDG, RejectsOverlappingDirectUploads) {
    FakeBuffer buffer{16, BufferUse::MapWrite | BufferUse::Vertex};
    buffer.Desc.Memory = MemoryType::HostUpload;
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto dst = graph.ImportBuffer(&buffer, BufferState::HostWrite);
    const array<byte, 8> bytes{};
    graph.UploadBuffer(dst, 0, RDGUploadSource::SnapshotBytes(bytes));
    graph.UploadBuffer(dst, 4, RDGUploadSource::SnapshotBytes(bytes));
    graph.MarkOutput(dst);

    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsAttachmentViewOfAnotherResource) {
    ProbeTexture texture{ColorDescriptor()};
    ProbeTexture other{ColorDescriptor()};
    ProbeView view{{&other, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto color = graph.ImportTexture(&texture, TextureState::Undefined);
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("invalid view", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, &view).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsIncompatibleAttachmentDimensions) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto a = graph.CreateTexture(ColorDescriptor());
    auto smaller = ColorDescriptor();
    smaller.Width /= 2;
    const auto b = graph.CreateTexture(smaller);
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("invalid extent", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.WriteColor(0, a, LoadAction::Clear, StoreAction::Store).WriteColor(1, b, LoadAction::Clear, StoreAction::Store).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsClearOfReadOnlyDepthAttachment) {
    auto descriptor = ColorDescriptor();
    descriptor.Format = TextureFormat::D32_FLOAT;
    descriptor.Usage = TextureUse::DepthStencilRead;
    ProbeTexture texture{descriptor};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto depth = graph.ImportTexture(&texture, TextureState::DepthRead);
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("read-only clear", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.SetDepthStencil(depth, TextureState::DepthRead, LoadAction::Clear, StoreAction::Store).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, DeadPassesDoNotExecuteAllocateOrUpload) {
    ByteBuffer unused{{.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&unused, BufferState::HostWrite, BufferState::HostWrite);
        const array<byte, 16> bytes{};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        const auto color = graph.CreateTexture(ColorDescriptor());
        graph.CreateBuffer({.Size = 128, .Usage = BufferUse::UnorderedAccess});
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("unused", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("dead"); return true; });
            pass.UseMeshPass({5}).ReadBuffer(buffer, BufferState::CBuffer).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
    };
    Run();
    EXPECT_TRUE(Trace.Executed.empty());
    EXPECT_TRUE(Trace.TextureAllocations.empty());
    EXPECT_TRUE(Trace.BufferAllocations.empty());
    EXPECT_TRUE(Trace.Views.empty());
    EXPECT_TRUE(Trace.Barriers.empty());
    EXPECT_EQ(Trace.Maps, 0);
}

TEST_F(RDGExecutionTest, SegmentedDeviceUploadsRetainCopiedBytesAndFinalStateWithoutDraws) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination | BufferUse::Vertex}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferState::Undefined, BufferState::Vertex);
        array bytes{byte{1}, byte{2}, byte{3}, byte{4}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        bytes = {byte{5}, byte{6}, byte{7}, byte{8}};
        graph.UploadBuffer(buffer, 4, RDGUploadSource::SnapshotBytes(bytes));
        bytes.fill(byte{0});
        graph.MarkOutput(buffer);
    };
    Run();
    EXPECT_EQ(target.Bytes, (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}}));
    EXPECT_EQ(Trace.Copies, 2);
    const auto* epilogue = std::get_if<BarrierBufferDescriptor>(&Trace.Barriers.back());
    ASSERT_NE(epilogue, nullptr);
    EXPECT_EQ(epilogue->Target, &target);
    EXPECT_EQ(epilogue->Before, BufferStates{BufferState::CopyDestination});
    EXPECT_EQ(epilogue->After, BufferStates{BufferState::Vertex});
}

TEST_F(RDGExecutionTest, DisjointDirectUploadsAreChainedBeforeGpuReads) {
    ByteBuffer target{{.Size = 8, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::Resource}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferState::HostWrite, BufferState::HostWrite);
        const array bytes{byte{7}, byte{8}, byte{9}, byte{10}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        graph.UploadBuffer(buffer, 4, RDGUploadSource::SnapshotBytes(bytes));
        {
            struct PassData {
                std::remove_cvref_t<decltype(buffer)> Buffer;
                decltype(&target) TargetRef;
            };
            auto pass = graph.AddComputePass("read", PassData{buffer, &target}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
            const auto& buffer = data.Buffer; auto& target = *data.TargetRef;
                                 EXPECT_EQ(ctx.ResolveBuffer(buffer).Buffer.Get(), &target);
                                 EXPECT_EQ(target.Bytes[7], byte{10});
                                 return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
    };
    Run();
    EXPECT_EQ(Trace.Maps, 2);
    EXPECT_EQ(Trace.Copies, 0);
    EXPECT_TRUE(Trace.BufferAllocations.empty());
    const auto* epilogue = std::get_if<BarrierBufferDescriptor>(&Trace.Barriers.back());
    ASSERT_NE(epilogue, nullptr);
    EXPECT_EQ(epilogue->After, BufferStates{BufferState::HostWrite});
}

TEST(RDG, RejectsDirectUploadAfterGpuReadEvenForDisjointRanges) {
    FakeBuffer target{16, BufferUse::MapWrite | BufferUse::Resource};
    target.Desc.Memory = MemoryType::HostUpload;
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto buffer = graph.ImportBuffer(&target, BufferState::HostWrite);
    const array<byte, 4> bytes{};
    graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
    {
        struct PassData {};
        auto pass = graph.AddComputePass("read", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.ReadBuffer(buffer).NeverCull();
    };
    graph.UploadBuffer(buffer, 4, RDGUploadSource::SnapshotBytes(bytes));
    graph.MarkOutput(buffer);
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, DeviceBufferCanBeReuploadedBetweenGpuReads) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination | BufferUse::Resource}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferState::Undefined);
        const array bytes{byte{1}, byte{2}, byte{3}, byte{4}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        {
            struct PassData {};
            auto pass = graph.AddComputePass("first read", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        {
            struct PassData {};
            auto pass = graph.AddComputePass("second read", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
    };
    Run();
    EXPECT_EQ(Trace.Copies, 2);
}

TEST_F(RDGExecutionTest, InPlaceComputeKeepsUpstreamRasterAndResolvesUavView) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("raster", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("raster"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(color)> Color;
                std::remove_cvref_t<decltype(make_unique<uint32_t>(9))> Owner;
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("post", PassData{color, make_unique<uint32_t>(9), &Trace}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
            const auto& color = data.Color; const auto& owner = data.Owner; auto& Trace = *data.TraceRef;
                                 EXPECT_EQ(*owner, 9);
                                 EXPECT_TRUE(ctx.ResolveView(color, TextureViewUsage::UnorderedAccess));
                                 EXPECT_FALSE(ctx.ResolveView(color, TextureViewUsage::Resource));
                                 Trace.Executed.push_back("compute");
                                 return true; });
            pass.ReadWriteTexture(color);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(color)> Color;
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("readback", PassData{color, &Trace}, +[](const PassData& data, RDGCopyPassContext& ctx) noexcept {
            const auto& color = data.Color; auto& Trace = *data.TraceRef;
                              EXPECT_EQ(ctx.Resolve(color).GetDesc().Width, 32);
                              Trace.Executed.push_back("copy");
                              return true; });
            pass.ReadTexture(color).NeverCull();
        };
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"raster", "compute", "copy"}));
    ASSERT_EQ(Trace.Barriers.size(), 3);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[1]).After, TextureStates{TextureState::UnorderedAccess});
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[2]).After, TextureStates{TextureState::CopySource});
}

TEST_F(RDGExecutionTest, OverwritingColorClearCullsPreviousWriterAndBridgesStates) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("dead writer", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("dead"); return true; });
            pass.WriteTexture(color);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("clear"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"clear"}));
    ASSERT_EQ(Trace.Barriers.size(), 1);
    const auto& first = std::get<BarrierTextureDescriptor>(Trace.Barriers[0]);
    EXPECT_EQ(first.Before, TextureStates{TextureState::Undefined});
    EXPECT_EQ(first.After, TextureStates{TextureState::RenderTarget});
}

TEST_F(RDGExecutionTest, MergedAttachmentsReuseRealFinalStateOnNextFrame) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        auto depthDesc = ColorDescriptor();
        depthDesc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        depthDesc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(depthDesc);
        for (uint32_t i = 0; i < 2; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddRasterPass("attachments", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

                const auto load = i == 0 ? LoadAction::Clear : LoadAction::Load;
                pass.WriteColor(0, color, load, StoreAction::Store)
                    .SetDepthStencil(depth, TextureState::DepthWrite, load, StoreAction::Store, load, StoreAction::Store);
            };
        }
        graph.MarkOutput(color);
    };
    Run();
    ASSERT_EQ(Trace.TextureAllocations.size(), 2);
    ASSERT_EQ(Trace.Barriers.size(), 2);
    EXPECT_EQ(Trace.RasterScopes.size(), 1);
    Trace.Barriers.clear();
    Run();
    EXPECT_EQ(Trace.TextureAllocations.size(), 2);
    EXPECT_EQ(Trace.Views.size(), 2);
    ASSERT_EQ(Trace.Barriers.size(), 2);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[0]).Before, TextureStates{TextureState::RenderTarget});
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[1]).Before, TextureStates{TextureState::DepthWrite});
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[0]).After, TextureStates{TextureState::RenderTarget});
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[1]).After, TextureStates{TextureState::DepthWrite});
}

TEST_F(RDGExecutionTest, UavReadWriteReadReadSynchronizesOnlyBeforeAndAfterWrite) {
    ByteBuffer target{{.Size = 16, .Usage = BufferUse::Resource | BufferUse::UnorderedAccess}, Trace};
    ProbeTexture texture{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferState::ShaderRead);
        const auto color = graph.ImportTexture(&texture, TextureState::ShaderRead);
        for (uint32_t i = 0; i < 4; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddComputePass("uav sequence", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });

                if (i == 1)
                    pass.WriteBuffer(buffer).WriteTexture(color);
                else
                    pass.ReadBuffer(buffer, BufferState::UnorderedAccess).ReadTexture(color, TextureState::UnorderedAccess);
                pass.NeverCull();
            };
        }
    };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 6);
    EXPECT_TRUE(std::holds_alternative<BarrierBufferDescriptor>(Trace.Barriers[0]));
    EXPECT_TRUE(std::holds_alternative<BarrierTextureDescriptor>(Trace.Barriers[1]));
    for (size_t i = 2; i < Trace.Barriers.size(); ++i) EXPECT_TRUE(std::holds_alternative<BarrierUavDescriptor>(Trace.Barriers[i]));
}

TEST_F(RDGExecutionTest, ImportedOutputsGetEpilogueEvenWithoutPasses) {
    ProbeTexture texture{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        graph.MarkOutput(graph.ImportTexture(&texture, TextureState::RenderTarget, TextureState::Present));
    };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 1);
    const auto barrier = std::get<BarrierTextureDescriptor>(Trace.Barriers[0]);
    EXPECT_EQ(barrier.Target, &texture);
    EXPECT_EQ(barrier.After, TextureStates{TextureState::Present});
}

TEST_F(RDGExecutionTest, CallbackFailureClosesEncoderAndStopsLaterPasses) {
    ExpectSuccess = false;
    Setup = [&](RDGBuilder& graph) {
        {
            struct PassData {};
            auto pass = graph.AddComputePass("failure", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return false; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("later", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("later"); return true; });
            pass.NeverCull();
        };
    };
    Run();
    EXPECT_TRUE(Trace.Executed.empty());
    EXPECT_EQ(Trace.OpenEncoders, 0);
    EXPECT_EQ(Trace.ComputeScopes, 1);
}

TEST_F(RDGExecutionTest, AllocationFailureReturnsFalseBeforeExecutingPasses) {
    ExpectSuccess = false;
    Device->FailAllocations = true;
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::UnorderedAccess});
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("allocation", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("unexpected"); return true; });
            pass.WriteBuffer(buffer).NeverCull();
        };
    };
    Run();
    EXPECT_TRUE(Trace.Executed.empty());
}

TEST_F(RDGExecutionTest, CombinesRepeatedReadOnlyBufferAccessesAndRestoresBoundary) {
    ByteBuffer input{{.Size = 16, .Usage = BufferUse::Vertex | BufferUse::Resource}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferState::Common, BufferState::Common);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("read geometry", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
            pass.ReadBuffer(buffer, BufferState::Vertex).ReadBuffer(buffer, BufferState::ShaderRead);
        };
    };
    Run();
    vector<BarrierBufferDescriptor> barriers;
    for (const auto& barrier : Trace.Barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier)) barriers.push_back(*buffer);
    }
    ASSERT_EQ(barriers.size(), 2u);
    EXPECT_EQ(barriers[0].Before, BufferStates{BufferState::Common});
    EXPECT_EQ(barriers[0].After, BufferState::Vertex | BufferState::ShaderRead);
    EXPECT_EQ(barriers[1].Before, barriers[0].After);
    EXPECT_EQ(barriers[1].After, BufferStates{BufferState::Common});
}

TEST(RenderGraphFramePipeline, ExtractedGeometryUsesPageDeclaredWhileEmpty) {
    class LateGeometryPipeline final : public RenderGraphFramePipeline {
    public:
        LateGeometryPipeline(DeviceContext& context, IndexBufferPool& pool) : RenderGraphFramePipeline(context, 1), Pool(pool) {}
        void Wait(FrameSlot&) noexcept override {}
        std::optional<IndexBufferSubAllocation> Geometry;

    private:
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
            const auto color = graph.CreateTexture(ColorDescriptor());
            auto pass = graph.AddRasterPass("late geometry", MeshPassId{0}, +[](const MeshPassId& id, RDGRasterPassContext& ctx) noexcept { return SubmitMeshDrawCommands(ctx.GetEncoder(), ctx.GetVisibleCommands(id)); });
            pass.UseMeshPass({0}).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
            Pool.AddPassReadAccess(graph, pass);
        }
        void ExtractMeshPass(MeshPassId, FrameSlot&, MeshPassFrameDrawList& list) noexcept override {
            Geometry = Pool.Allocate(3);
            ASSERT_TRUE(Geometry);
            Command.Pipeline = &Pipeline;
            Command.IndexBuffer = Geometry->GetIndexBufferView();
            Command.IndexCount = Geometry->GetIndexCount();
            list.VisibleCommands.push_back({.CachedCommand = &Command});
        }
        bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }
        IndexBufferPool& Pool;
        FakePipeline Pipeline;
        MeshDrawCommand Command;
    };

    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto pool = IndexBufferPool::Create(*device, {.PageIndexCapacity = 3});
    ASSERT_TRUE(pool);
    auto first = pool->Allocate(3);
    auto middle = pool->Allocate(3);
    auto last = pool->Allocate(3);
    ASSERT_TRUE(first && middle && last);
    auto removed = middle->GetGpuBuffer();
    middle.reset();
    ASSERT_EQ(pool->TrimEmptyPages(), 1u);
    auto owner = last->GetGpuBuffer();
    owner->CommitSubmittedState(BufferState::CopyDestination);
    last.reset();
    auto pipeline = make_unique<LateGeometryPipeline>(context, *pool);
    auto* observed = pipeline.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_TRUE(scheduler->RunFrame());
    scheduler->WaitIdle();
    ASSERT_TRUE(observed->Geometry);
    EXPECT_EQ(observed->Geometry->GetGpuBuffer(), owner);
    vector<BarrierBufferDescriptor> transitions;
    for (const auto& barrier : trace.Barriers) {
        const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier);
        if (buffer) {
            EXPECT_NE(buffer->Target, removed->GetBuffer());
            if (buffer->Target == owner->GetBuffer()) transitions.push_back(*buffer);
        }
    }
    ASSERT_EQ(transitions.size(), 2u);
    EXPECT_EQ(transitions[0].Before, BufferStates{BufferState::CopyDestination});
    EXPECT_EQ(transitions[0].After, BufferStates{BufferState::Index});
    EXPECT_EQ(transitions[1].Before, transitions[0].After);
    EXPECT_EQ(transitions[1].After, BufferStates{BufferState::Common});
}

TEST_F(RDGExecutionTest, GeometryPoolsShareUploadBoundaryAcrossUploadOnlyAndDrawFrames) {
    const array layouts{VertexBufferLayout{0, 12, VertexStepMode::Vertex}};
    const array attributes{VertexInputAttribute{0, 0, "POSITION", 0, VertexFormat::FLOAT32X3}};
    auto vertices = VertexBufferPool::Create(*Device, {.VertexStride = 12, .PageVertexCapacity = 3, .AdditionalUsage = BufferUse::Resource, .Layouts = layouts, .Attributes = attributes});
    auto indices = IndexBufferPool::Create(*Device, {.PageIndexCapacity = 3});
    ASSERT_TRUE(vertices && indices);
    auto v = vertices->Allocate(3);
    auto i = indices->Allocate(3);
    ASSERT_TRUE(v && i);
    const array<byte, 36> vertexBytes{byte{42}};
    const array<uint32_t, 3> indexBytes{0, 1, 2};
    bool draw = false;
    Setup = [&](RDGBuilder& graph) {
        if (!draw) {
            const auto vb = graph.ImportPersistentOwned(v->GetGpuBuffer());
            const auto ib = graph.ImportPersistentOwned(i->GetGpuBuffer());
            graph.UploadBuffer(vb, v->GetByteOffset(), RDGUploadSource::BorrowedBytes(vertexBytes));
            graph.UploadBuffer(ib, i->GetByteOffset(), RDGUploadSource::BorrowedBytes(std::as_bytes(std::span{indexBytes})));
            graph.MarkOutput(vb);
            graph.MarkOutput(ib);
            return;
        }
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("pooled geometry", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
            vertices->AddPassReadAccess(graph, pass, BufferState::Vertex | BufferState::ShaderRead);
            indices->AddPassReadAccess(graph, pass);
        };
    };
    Run();
    EXPECT_EQ(Trace.Copies, 2u);
    draw = true;
    Trace.Barriers.clear();
    Run();
    uint32_t pooledTransitions = 0;
    for (const auto& barrier : Trace.Barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier)) {
            if (buffer->Target == v->GetBuffer()) {
                EXPECT_TRUE(buffer->Before == BufferState::Common || buffer->After == BufferState::Common);
                EXPECT_TRUE(buffer->Before == (BufferState::Vertex | BufferState::ShaderRead) || buffer->After == (BufferState::Vertex | BufferState::ShaderRead));
            }
            ++pooledTransitions;
        }
    }
    EXPECT_EQ(pooledTransitions, 4u);
    Scheduler->WaitIdle();
}

TEST(RDG, CombinedBufferStateRequiresEveryUsageAndPassCompatibleBit) {
    for (const auto usage : {BufferUses{BufferUse::Vertex}, BufferUse::Vertex | BufferUse::Resource}) {
        FakeGpu gpu;
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGBuilder graph{scheduler->BeginFrame()};
        FakeBuffer input{16, usage};
        const auto buffer = graph.ImportBuffer(&input, BufferState::Common);
        {
            struct PassData {};
            auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer, BufferState::Vertex | BufferState::ShaderRead).NeverCull();
        };
        EXPECT_FALSE(graph.Compile());
    }
}

TEST(RDG, ValidatesEveryReadOnlyBufferUsageAndCombinedImportBoundary) {
    const auto combined = BufferState::Vertex | BufferState::ShaderRead;
    for (const auto usage : {BufferUses{BufferUse::Vertex}, BufferUse::Vertex | BufferUse::Resource}) {
        FakeGpu gpu;
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGBuilder graph{scheduler->BeginFrame()};
        FakeBuffer input{16, usage};
        const auto buffer = graph.ImportBuffer(&input, combined, combined);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("geometry", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

            pass.WriteColor(0, graph.CreateTexture(ColorDescriptor()), LoadAction::Clear, StoreAction::Store);
            pass.ReadBuffer(buffer, combined).NeverCull();
        };
        EXPECT_EQ(bool{graph.Compile()}, usage.HasFlag(BufferUse::Resource));
    }
}

TEST(RDG, ComputeCombinesShaderConstantAndIndirectReads) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    FakeBuffer input{16, BufferUse::Resource | BufferUse::CBuffer | BufferUse::Indirect};
    const auto buffer = graph.ImportBuffer(&input, BufferState::Common);
    {
        struct PassData {};
        auto pass = graph.AddComputePass("combined reads", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.ReadBuffer(buffer).ReadBuffer(buffer, BufferState::CBuffer | BufferState::Indirect).NeverCull();
    };
    EXPECT_TRUE(graph.Compile());
}

TEST(RDGTransientPool, RetainsCombinedReadOnlyBufferStateAcrossReuse) {
    Probe trace;
    ProbeDevice device{trace};
    RDGTransientResourcePool pool{device};
    const BufferDescriptor desc{.Size = 16, .Usage = BufferUse::Vertex | BufferUse::Resource};
    const auto first = pool.AcquireBuffer(desc);
    ASSERT_TRUE(first.Buffer);
    pool.CommitBufferState(first.Buffer.Get(), BufferState::Vertex | BufferState::ShaderRead);
    pool.BeginFrame();
    const auto reused = pool.AcquireBuffer(desc);
    EXPECT_EQ(reused.Buffer.Get(), first.Buffer.Get());
    EXPECT_EQ(reused.LastState, BufferState::Vertex | BufferState::ShaderRead);
}

TEST(RDG, RejectsMixedReadAndWriteBufferStates) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    FakeBuffer input{16, BufferUse::Vertex | BufferUse::UnorderedAccess};
    const auto buffer = graph.ImportBuffer(&input, BufferState::Common);
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("invalid", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

        pass.WriteColor(0, graph.CreateTexture(ColorDescriptor()), LoadAction::Clear, StoreAction::Store);
        pass.ReadBuffer(buffer, BufferState::Vertex | BufferState::UnorderedAccess).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsInvalidResourceHandles) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    {
        struct PassData {};
        auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.ReadBuffer({}).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsConflictingWholeResourceStates) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto buffer = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::Resource | BufferUse::UnorderedAccess});
    {
        struct PassData {};
        auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.WriteBuffer(buffer).ReadBuffer(buffer).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsUninitializedResourceReads) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto buffer = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::Resource});
    {
        struct PassData {};
        auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.ReadBuffer(buffer).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, RejectsAttachmentStatesInComputePasses) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto texture = graph.CreateTexture(ColorDescriptor());
    {
        struct PassData {};
        auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.WriteTexture(texture, TextureState::RenderTarget).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, DuplicateImportsCannotDeclareDifferentPhysicalInitialStates) {
    FakeBuffer target{16, BufferUse::Resource | BufferUse::UnorderedAccess};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto a = graph.ImportBuffer(&target, BufferState::ShaderRead);
    const auto b = graph.ImportBuffer(&target, BufferState::UnorderedAccess);
    EXPECT_EQ(a, b);
    EXPECT_FALSE(graph.Compile());
}

TEST(RDGTransientPool, ReusesOnlyCompletedMatchingAllocationsAndKeepsTheirState) {
    Probe trace;
    ProbeDevice device{trace};
    RDGTransientResourcePool pool{device};
    const BufferDescriptor desc{.Size = 16, .Usage = BufferUse::CopySource};
    const auto first = pool.AcquireBuffer(desc);
    const auto sibling = pool.AcquireBuffer(desc);
    ASSERT_TRUE(first.Buffer);
    ASSERT_TRUE(sibling.Buffer);
    EXPECT_NE(first.Buffer.Get(), sibling.Buffer.Get());
    EXPECT_EQ(first.LastState, BufferState::Undefined);
    pool.CommitBufferState(first.Buffer.Get(), BufferState::CopySource);
    pool.BeginFrame();
    const auto reused = pool.AcquireBuffer(desc);
    EXPECT_EQ(reused.Buffer.Get(), first.Buffer.Get());
    EXPECT_EQ(reused.LastState, BufferState::CopySource);
    auto different = desc;
    different.Hints = ResourceHint::Dedicated;
    const auto other = pool.AcquireBuffer(different);
    ASSERT_TRUE(other.Buffer);
    EXPECT_NE(other.Buffer.Get(), sibling.Buffer.Get());
    EXPECT_EQ(trace.BufferAllocations.size(), 3);
}

TEST_F(RDGExecutionTest, ReadOnlyDepthAttachmentKeepsPriorDepthWriter) {
    Setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        desc.Usage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("depth", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("depth"); return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Clear, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("color", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("color"); return true; });
            pass.SetDepthStencil(depth, TextureState::DepthRead, LoadAction::Load, StoreAction::Store, LoadAction::Load, StoreAction::Store)
                .WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"depth", "color"}));
    ASSERT_FALSE(Trace.Views.empty());
    EXPECT_EQ(Trace.Views[0].Usage, TextureViewUsage::DepthWrite);
    ASSERT_EQ(Trace.RasterScopes.size(), 2u);
    EXPECT_EQ(Trace.RasterScopes[1].Depth->View->GetDesc().Usage, TextureViewUsage::DepthRead);
}

TEST_F(RDGExecutionTest, ImportedAttachmentUsesExplicitViewAndSynchronizesSameStateEpilogue) {
    ProbeTexture target{ColorDescriptor()};
    ProbeView view{{&target, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}};
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureState::Undefined, TextureState::RenderTarget);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("external", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, &view);
        };
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_TRUE(Trace.Views.empty());
    EXPECT_TRUE(Trace.TextureAllocations.empty());
    ASSERT_EQ(Trace.Barriers.size(), 2);
    const auto epilogue = std::get<BarrierTextureDescriptor>(Trace.Barriers.back());
    EXPECT_EQ(epilogue.Before, TextureStates{TextureState::RenderTarget});
    EXPECT_EQ(epilogue.After, TextureStates{TextureState::RenderTarget});
}

TEST_F(RDGExecutionTest, ReordersUploadsAndIndependentPassesButKeepsMeshDeclarationOrder) {
    ByteBuffer constants{{.Size = 4, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto other = graph.CreateTexture(ColorDescriptor());
        const auto buffer = graph.ImportBuffer(&constants, BufferState::HostWrite);
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("first", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("first"); return true; });
            pass.UseMeshPass({3}).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("independent", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("compute"); return true; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("other", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("other"); return true; });
            pass.UseMeshPass({1}).WriteColor(0, other, LoadAction::Clear, StoreAction::Store).NeverCull();
        };
        const array bytes{byte{42}, byte{}, byte{}, byte{}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        {
            struct PassData {
                std::remove_cvref_t<decltype(buffer)> Buffer;
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("last", PassData{buffer, &Trace}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
            const auto& buffer = data.Buffer; auto& Trace = *data.TraceRef;
            EXPECT_EQ(static_cast<ByteBuffer&>(*ctx.ResolveBuffer(buffer).Buffer).Bytes[0], byte{42});
            Trace.Executed.push_back("last");
            return true; });
            pass.UseMeshPass({2}).UseMeshPass({3}).WriteColor(0, color, LoadAction::Load, StoreAction::Store).ReadBuffer(buffer, BufferState::CBuffer);
        };
        graph.MarkOutput(color);
    };
    for (uint32_t repeat = 0; repeat < 3; ++repeat) {
        Trace.Executed.clear();
        Trace.RasterScopes.clear();
        Run();
        EXPECT_EQ(Trace.Executed, (vector<string>{"first", "last", "compute", "other"}));
        EXPECT_EQ(Trace.RasterScopes.size(), 2);
        const auto alive = Compiled->GetAliveMeshPasses();
        EXPECT_EQ((vector<MeshPassId>{alive.begin(), alive.end()}), (vector<MeshPassId>{{3}, {1}, {2}}));
    }
}

TEST_F(RDGExecutionTest, LiveReaderRunsBeforePreferredCopyOverwrite) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::Resource | BufferUse::CopyDestination}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferState::ShaderRead);
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("reader", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("reader"); return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("overwrite", PassData{&Trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("overwrite"); return true; });
            pass.WriteBuffer(buffer);
        };
        graph.MarkOutput(buffer);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"reader", "overwrite"}));
}

TEST_F(RDGExecutionTest, TextureReaderPrecedesMergeableComputeOverwrite) {
    ProbeTexture target{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        const auto source = graph.ImportTexture(&target, TextureState::ShaderRead);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("open compute", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("open"); return true; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("reader", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("reader"); return true; });
            pass.ReadTexture(source).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("overwrite", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("overwrite"); return true; });
            pass.WriteTexture(source);
        };
        graph.MarkOutput(source);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"open", "reader", "overwrite"}));
    EXPECT_EQ(Trace.ComputeScopes, 2);
}

TEST_F(RDGExecutionTest, OrderEdgesDoNotKeepDeadReadersAlive) {
    ProbeTexture target{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureState::ShaderRead);
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("dead reader", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("dead"); return true; });
            pass.ReadTexture(color);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("clear"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"clear"}));
}

TEST_F(RDGExecutionTest, OrderEdgeDoesNotHideDataEdgeFromSamePredecessor) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::Resource | BufferUse::UnorderedAccess}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto x = graph.ImportBuffer(&target, BufferState::ShaderRead);
        const auto y = graph.CreateBuffer({target.Desc.Size, target.Desc.Usage});
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("producer", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("producer"); return true; });
            pass.ReadBuffer(x).WriteBuffer(y);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("consumer", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("consumer"); return true; });
            pass.WriteBuffer(x).ReadBuffer(y);
        };
        graph.MarkOutput(x);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"producer", "consumer"}));
    EXPECT_EQ(Trace.ComputeScopes, 2);
}

TEST_F(RDGExecutionTest, ClearStaysAfterWriterKeptAliveByAnotherOutput) {
    Setup = [&](RDGBuilder& graph) {
        const auto x = graph.CreateTexture(ColorDescriptor());
        const auto y = graph.CreateTexture(ColorDescriptor());
        const auto gate = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("gate", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("gate"); return true; });
            pass.WriteColor(0, gate, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("old writer", PassData{&Trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("old writer"); return true; });
            pass.ReadTexture(gate).WriteTexture(x).WriteTexture(y);
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("new writer", PassData{&Trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("copy"); return true; });
            pass.ReadTexture(gate).NeverCull();
        };
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.push_back("clear"); return true; });
            pass.WriteColor(0, x, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(x);
        graph.MarkOutput(y);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"gate", "copy", "old writer", "clear"}));
}

TEST_F(RDGExecutionTest, ComputeHoistsIndependentResourcesAndSplitsAtUavDependency) {
    Setup = [&](RDGBuilder& graph) {
        const auto a = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::UnorderedAccess});
        const auto b = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                std::remove_cvref_t<decltype(a)> A;
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddComputePass("write a", PassData{a, &Trace}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
            const auto& a = data.A; auto& Trace = *data.TraceRef; EXPECT_EQ(ctx.ResolveBuffer(a).Size, 4); EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{2})); return true; });
            pass.WriteBuffer(a);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(b)> B;
            };
            auto pass = graph.AddComputePass("write b", PassData{b}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
            const auto& b = data.B; EXPECT_TRUE(ctx.ResolveView(b, TextureViewUsage::UnorderedAccess)); return true; });
            pass.WriteTexture(b);
        };
        {
            struct PassData {};
            auto pass = graph.AddComputePass("update a", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadWriteBuffer(a);
        };
        graph.MarkOutput(a);
        graph.MarkOutput(b);
    };
    Run();
    EXPECT_EQ(Trace.ComputeScopes, 2);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{2, 1}));
    ASSERT_EQ(Trace.Barriers.size(), 3);
    EXPECT_TRUE(std::holds_alternative<BarrierUavDescriptor>(Trace.Barriers.back()));
}

TEST_F(RDGExecutionTest, RasterGroupTracksConflictsAcrossAllEarlierSubpasses) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto uav = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::UnorderedAccess});
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddRasterPass("raster", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

                pass.WriteColor(0, color, i == 0 ? LoadAction::Clear : LoadAction::Load, StoreAction::Store);
                if (i != 1) pass.WriteBuffer(uav);
            };
        }
        graph.MarkOutput(color);
    };
    Run();
    ASSERT_EQ(Trace.RasterScopes.size(), 2);
    EXPECT_TRUE(Trace.RasterScopes[0].AllowUavWrites);
    EXPECT_TRUE(Trace.RasterScopes[1].AllowUavWrites);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{2, 2}));
    EXPECT_TRUE(std::holds_alternative<BarrierUavDescriptor>(Trace.Barriers.back()));
}

TEST_F(RDGExecutionTest, RasterSplitsWhenReadOnlyBufferChangesState) {
    ByteBuffer input{{.Size = 16, .Usage = BufferUse::Vertex | BufferUse::CBuffer}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferState::Vertex);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("vertex", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store).ReadBuffer(buffer, BufferState::Vertex);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("constant", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Load, StoreAction::Store).ReadBuffer(buffer, BufferState::CBuffer);
        };
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 2);
    ASSERT_EQ(Trace.Barriers.size(), 3);
    const auto& transition = std::get<BarrierBufferDescriptor>(Trace.Barriers.back());
    EXPECT_EQ(transition.Before, BufferStates{BufferState::Vertex});
    EXPECT_EQ(transition.After, BufferStates{BufferState::CBuffer});
}

TEST_F(RDGExecutionTest, ClearAndDiscardSeparateRasterScopes) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddRasterPass("raster", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
                pass.WriteColor(0, color, i == 2 ? LoadAction::Load : LoadAction::Clear, i == 1 ? StoreAction::Discard : StoreAction::Store).NeverCull();
            };
        }
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 3);
    ASSERT_EQ(Trace.Barriers.size(), 3);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[1]).Before, TextureStates{TextureState::RenderTarget});
}

TEST_F(RDGExecutionTest, DepthStateChangeSeparatesOtherwiseMatchingAttachments) {
    Setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT;
        desc.Usage = TextureUse::DepthStencilWrite | TextureUse::DepthStencilRead;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("write depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("read depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthRead, LoadAction::Load, StoreAction::Store).NeverCull();
        };
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 2);
    ASSERT_EQ(Trace.Barriers.size(), 2);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers.back()).After, TextureStates{TextureState::DepthRead});
}

TEST_F(RDGExecutionTest, RasterCallbackFailureClosesMergedScopeAndSkipsRemainingCallbacks) {
    ExpectSuccess = false;
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {
                    std::remove_cvref_t<decltype(i)> I;
                    decltype(&Trace) TraceRef;
                };
                auto pass = graph.AddRasterPass("raster", PassData{i, &Trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            const auto& i = data.I; auto& Trace = *data.TraceRef; Trace.Executed.emplace_back(radray::format("{}", i)); return i != 1; });
                pass.WriteColor(0, color, i == 0 ? LoadAction::Clear : LoadAction::Load, StoreAction::Store);
            };
        }
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"0", "1"}));
    EXPECT_EQ(Trace.RasterScopes.size(), 1);
}

TEST_F(RDGExecutionTest, DifferentExplicitViewsOfSameTextureSplitRasterScopes) {
    ProbeTexture target{ColorDescriptor()};
    const TextureViewDescriptor desc{&target, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget};
    ProbeView first{desc};
    ProbeView second{desc};
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureState::Undefined);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("first view", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, &first);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("second view", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Load, StoreAction::Store, {}, &second);
        };
        graph.MarkOutput(color);
    };
    Run();
    ASSERT_EQ(Trace.RasterScopes.size(), 2);
    EXPECT_EQ(Trace.RasterScopes[0].Colors[0].View, &first);
    EXPECT_EQ(Trace.RasterScopes[1].Colors[0].View, &second);
}

TEST_F(RDGExecutionTest, DepthOnlyFormatIgnoresAbsentStencilActionsWhenMerging) {
    Setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("load depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Load, StoreAction::Store);
        };
        graph.MarkOutput(depth);
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 1);
    EXPECT_EQ(Trace.Barriers.size(), 1);
}

TEST_F(RDGExecutionTest, StencilClearSeparatesOtherwiseMatchingDepthScopes) {
    Setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear both", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Clear, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear stencil", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Load, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(depth);
    };
    Run();
    EXPECT_EQ(Trace.RasterScopes.size(), 2);
    EXPECT_EQ(Trace.Barriers.size(), 2);
}

TEST_F(RDGExecutionTest, LaterRasterUavWriteEnablesWritesForWholeMergedScope) {
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto uav = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("color", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(uav)> Uav;
            };
            auto pass = graph.AddRasterPass("uav", PassData{uav}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
            const auto& uav = data.Uav; return bool(ctx.ResolveView(uav, TextureViewUsage::UnorderedAccess)); });
            pass.WriteColor(0, color, LoadAction::Load, StoreAction::Store).WriteTexture(uav);
        };
        graph.MarkOutput(color);
    };
    Run();
    ASSERT_EQ(Trace.RasterScopes.size(), 1);
    EXPECT_TRUE(Trace.RasterScopes[0].AllowUavWrites);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{2}));
}

TEST_F(RDGExecutionTest, ComputeSharedReadsMergeButTextureUavWritesSplit) {
    ByteBuffer input{{.Size = 4, .Usage = BufferUse::Resource}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferState::ShaderRead);
        const auto uav = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddComputePass("reader", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
        {
            struct PassData {};
            auto pass = graph.AddComputePass("writer", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer).WriteTexture(uav);
        };
        {
            struct PassData {};
            auto pass = graph.AddComputePass("update", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadWriteTexture(uav);
        };
        graph.MarkOutput(uav);
    };
    Run();
    EXPECT_EQ(Trace.ComputeScopes, 2);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{1, 1}));
    ASSERT_EQ(Trace.Barriers.size(), 2);
    EXPECT_TRUE(std::holds_alternative<BarrierUavDescriptor>(Trace.Barriers.back()));
}

class LossTestDevice final : public FakeDevice {
public:
    bool LoseOnBegin{};
    bool LoseOnTexture{};
    vector<uint32_t> TimestampIndices;
    int EndCalls{}, Resolves{}, BarrierBatches{};

    Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept override {
        class Pool final : public QueryPool {
        public:
            explicit Pool(uint32_t count) : Count(count) {}
            bool IsValid() const noexcept override { return true; }
            void Destroy() noexcept override {}
            void SetDebugName(std::string_view) noexcept override {}
            QueryType GetType() const noexcept override { return QueryType::Timestamp; }
            uint32_t GetCount() const noexcept override { return Count; }
            TimestampQueryCalibration GetTimestampCalibration(CommandQueue*) const noexcept override { return {}; }
            uint32_t Count;
        };
        return make_unique<Pool>(desc.Count);
    }

    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator*) noexcept override {
        class Command final : public FakeCommandBuffer {
        public:
            explicit Command(LossTestDevice& device) : Device(device) {}
            void Begin() noexcept override { if (Device.LoseOnBegin) Device.Lost = true; }
            void End() noexcept override { ++Device.EndCalls; }
            void WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept override { Device.TimestampIndices.push_back(desc.Index); }
            void ResolveQueryData(const QueryResolveDescriptor&) noexcept override { ++Device.Resolves; }
            void ResourceBarrier(std::span<const ResourceBarrierDescriptor>) noexcept override { ++Device.BarrierBatches; }
            LossTestDevice& Device;
        };
        return make_unique<Command>(*this);
    }
    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override {
        if (LoseOnTexture) {
            Lost = true;
            return nullptr;
        }
        return FakeDevice::CreateTexture(desc);
    }
};

class LossTestPipeline final : public RenderGraphFramePipeline {
public:
    explicit LossTestPipeline(DeviceContext& device) : RenderGraphFramePipeline(device, 1) {}
    std::function<void(RDGBuilder&)> Setup;
    int Submissions{};
    vector<RDGGpuTimingStatus> Retirements;
    vector<uint64_t> Sequences;
    void OnFrameSlotRetired(FrameSlot&, const RDGGpuTimingSnapshot& snapshot) noexcept override {
        Retirements.push_back(snapshot.Status);
        Sequences.push_back(snapshot.UserSequence);
    }
    void Wait(FrameSlot& slot) noexcept override { slot.GetQueue().Wait(); }

private:
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override { Setup(graph); }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        ++Submissions;
        return slot.GetQueue().Submit(plan.Build());
    }
};

TEST(RenderGraphFramePipeline, ValidatedRecordingClosesAfterLossAtBeginOrInsidePass) {
    for (const bool atBegin : {true, false}) {
        auto native = make_shared<LossTestDevice>();
        native->LoseOnBegin = atBegin;
        vector<string> diagnostics;
        auto device = gpu::detail::CreateValidationDevice(native, {.LogCallback = +[](LogLevel, std::string_view message, void* data) {
            static_cast<vector<string>*>(data)->emplace_back(message);
        }, .LogUserData = &diagnostics}).Unwrap();
        {
            auto* queue = device->GetCommandQueue(QueueType::Direct, 0).Get();
            DeviceContext context{device, queue};
            auto pipeline = make_unique<LossTestPipeline>(context);
            auto* runner = pipeline.get();
            bool entered = false;
            runner->Setup = [&](RDGBuilder& graph) {
                struct Data { LossTestDevice* Device; bool* Entered; };
                graph.AddCopyPass("lose while recording", Data{native.get(), &entered}, +[](const Data& data, RDGCopyPassContext&) noexcept {
                    *data.Entered = true;
                    data.Device->Lost = true;
                    return false;
                }).NeverCull();
            };
            auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
            EXPECT_FALSE(scheduler->RunFrame());
            EXPECT_TRUE(device->IsDeviceLost());
            EXPECT_EQ(entered, !atBegin);
            EXPECT_EQ(runner->Submissions, 0);
            scheduler->WaitIdle();
        }
        device.reset();
        EXPECT_TRUE(diagnostics.empty());
    }
}

TEST(RenderGraphFramePipeline, DeviceLossEndsOnlyStartedRecordingAndSkipsFrameTimingTail) {
    struct Scenario { bool LoseOnBegin, PassResult; };
    for (const auto scenario : {Scenario{true, false}, Scenario{false, false}, Scenario{false, true}}) {
        SCOPED_TRACE(::testing::Message() << "lose on Begin=" << scenario.LoseOnBegin << ", pass result=" << scenario.PassResult);
        auto device = make_shared<LossTestDevice>();
        device->LoseOnBegin = scenario.LoseOnBegin;
        device->Capabilities.Features.TimestampQueries = true;
        device->Queue.TimestampBits = 64;
        device->EnableHostBuffers = true;
        DeviceContext context{device, &device->Queue};
        auto pipeline = make_unique<LossTestPipeline>(context);
        auto* runner = pipeline.get();
        int passCalls = 0;
        runner->Setup = [&](RDGBuilder& graph) {
            struct Data { LossTestDevice* Device; int* Calls; bool Result; };
            graph.AddCopyPass("device loss", Data{device.get(), &passCalls, scenario.PassResult},
                +[](const Data& data, RDGCopyPassContext&) noexcept {
                    ++*data.Calls;
                    data.Device->Lost = true;
                    return data.Result;
                }).NeverCull();
        };
        auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
        runner->SetGpuProfiling(scheduler->BeginFrame(), RDGGpuProfilingMode::FrameOnly, 1);
        EXPECT_FALSE(scheduler->RunFrame());
        const int started = scenario.LoseOnBegin ? 0 : 1;
        EXPECT_EQ(passCalls, started);
        EXPECT_EQ(device->EndCalls, started);
        EXPECT_EQ(device->TimestampIndices, scenario.LoseOnBegin ? vector<uint32_t>{} : vector<uint32_t>{0});
        EXPECT_EQ(device->Resolves, 0);
        EXPECT_EQ(device->BarrierBatches, 0);
        EXPECT_EQ(runner->Submissions, 0);
        scheduler->WaitIdle();
    }
}

TEST(RenderGraphFramePipeline, RequiredTextureAllocationSeparatesDeviceLossFromHealthyFailure) {
    auto device = make_shared<LossTestDevice>();
    device->EnableTextures = true;
    DeviceContext context{device, &device->Queue};
    auto pipeline = make_unique<LossTestPipeline>(context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder& graph) {
        auto color = graph.CreateTexture(ColorDescriptor());
        graph.AddClearColor(color, {});
        graph.MarkOutput(color);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    device->FailTextures = true;
    EXPECT_DEATH({
        SetLogCallback([](LogLevel, std::string_view message, void*) {
            std::fwrite(message.data(), 1, message.size(), stderr);
            std::fflush(stderr);
        }, nullptr);
        scheduler->RunFrame();
    }, "RDG Prepare failed");
    device->LoseOnTexture = true;
    EXPECT_FALSE(scheduler->RunFrame());
    EXPECT_TRUE(device->IsDeviceLost());
    EXPECT_EQ(runner->Submissions, 0);
    scheduler->WaitIdle();
}

TEST(RenderGraphFramePipeline, OptionalTimingAllocationFailureOnHealthyDeviceStillSubmits) {
    auto device = make_shared<FakeDevice>();
    device->Queue.TimestampBits = 64;
    device->Capabilities.Features.TimestampQueries = true;
    DeviceContext context{device, &device->Queue};
    auto pipeline = make_unique<LossTestPipeline>(context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder& graph) {
        graph.AddCopyPass("work", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).NeverCull();
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    runner->SetGpuProfiling(slot, RDGGpuProfilingMode::FrameAndPasses, 1);
    EXPECT_TRUE(scheduler->RunFrame());
    scheduler->WaitIdle();
    EXPECT_EQ(runner->Submissions, 1);
    EXPECT_FALSE(runner->GetCompletedGpuTiming(slot));
}

TEST(RenderGraphFramePipeline, CancellingPreparationDropsItsProfilingModeAndSequence) {
    FakeGpu gpu;
    auto pipeline = make_unique<LossTestPipeline>(gpu.Context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder&) {};
    auto scheduler = FrameScheduler::Create(gpu.Context, std::move(pipeline), 1).Unwrap();
    runner->SetGpuProfiling(scheduler->BeginFrame(), RDGGpuProfilingMode::FrameOnly, 73);
    scheduler->WaitIdle();
    EXPECT_TRUE(runner->Retirements.empty());
    ASSERT_TRUE(scheduler->RunFrame());
    scheduler->WaitIdle();
    EXPECT_EQ(runner->Sequences, (vector<uint64_t>{0}));
    EXPECT_EQ(runner->Retirements, (vector<RDGGpuTimingStatus>{RDGGpuTimingStatus::Off}));
}

TEST(RenderGraphFramePipeline, FailedSubmissionDropsPendingProfilingBeforeReusingTheFrameId) {
    FakeGpu gpu;
    auto pipeline = make_unique<LossTestPipeline>(gpu.Context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder&) {};
    auto scheduler = FrameScheduler::Create(gpu.Context, std::move(pipeline), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    const auto frameId = slot.GetFrameId();
    runner->SetGpuProfiling(slot, RDGGpuProfilingMode::FrameOnly, 41);
    runner->SetGpuProfiling(slot, RDGGpuProfilingMode::FrameAndPasses, 42);
    gpu.Device->Queue.OnSubmit = [&] { gpu.Device->Lost = true; return false; };
    EXPECT_FALSE(scheduler->RunFrame());
    scheduler->WaitIdle();
    EXPECT_TRUE(runner->Retirements.empty());
    gpu.Device->Lost = false;
    gpu.Device->Queue.OnSubmit = {};
    EXPECT_EQ(scheduler->BeginFrame().GetFrameId(), frameId);
    ASSERT_TRUE(scheduler->RunFrame());
    scheduler->WaitIdle();
    EXPECT_EQ(runner->Sequences, (vector<uint64_t>{0}));
    EXPECT_EQ(runner->Retirements, (vector<RDGGpuTimingStatus>{RDGGpuTimingStatus::Off}));
}

TEST(RenderGraphFramePipeline, EachSubmittedSlotRetiresOnceIncludingLoss) {
    auto device = make_shared<LossTestDevice>();
    DeviceContext context{device, &device->Queue};
    auto pipeline = make_unique<LossTestPipeline>(context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder&) {};
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto submit = [&](RDGGpuProfilingMode mode, uint64_t sequence) {
        runner->SetGpuProfiling(scheduler->BeginFrame(), mode, sequence);
        return scheduler->RunFrame();
    };
    ASSERT_TRUE(submit(RDGGpuProfilingMode::Off, 3));
    scheduler->WaitIdle();
    ASSERT_TRUE(submit(RDGGpuProfilingMode::FrameOnly, 4));
    scheduler->WaitIdle();
    device->Capabilities.Features.TimestampQueries = true;
    device->Queue.TimestampBits = 64;
    ASSERT_TRUE(submit(RDGGpuProfilingMode::FrameOnly, 5));
    scheduler->WaitIdle();
    device->EnableHostBuffers = true;
    ASSERT_TRUE(submit(RDGGpuProfilingMode::FrameOnly, 6));
    device->Lost = true;
    device->OnInvalidate = [](BufferRange) { ADD_FAILURE() << "lost slot accessed timestamp memory"; };
    device->OnMap = [] { ADD_FAILURE() << "lost slot mapped timestamp memory"; };
    scheduler->WaitIdle();
    scheduler->WaitIdle();
    EXPECT_EQ(runner->Retirements, (vector<RDGGpuTimingStatus>{RDGGpuTimingStatus::Off, RDGGpuTimingStatus::Unavailable,
                                                              RDGGpuTimingStatus::AllocationFailed, RDGGpuTimingStatus::DeviceLost}));
    EXPECT_EQ(runner->Sequences, (vector<uint64_t>{3, 4, 5, 6}));
}

TEST(RDG, ValidatedCacheOperationsReportFirstAndLatchedDeviceLoss) {
    auto native = make_shared<FakeDevice>();
    native->EnableHostBuffers = true;
    auto device = gpu::detail::CreateValidationDevice(native, {}).Unwrap();
    auto target = device->CreateBuffer({.Size = 16, .Memory = MemoryType::HostReadBack, .Usage = BufferUse::MapRead | BufferUse::CopyDestination}).Unwrap();
    auto source = device->CreateBuffer({.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CopySource}).Unwrap();
    native->OnInvalidate = [&](BufferRange) { native->Lost = true; };
    EXPECT_FALSE(target->InvalidateMappedRange({0, 16}));
    EXPECT_FALSE(source->FlushMappedRange({0, 16}));
    EXPECT_FALSE(device->CreateBuffer(source->GetDesc()));
}

TEST(RDG, ValidatedQueueRejectsUnrecordedCommandsAndPropagatesNativeLoss) {
    auto native = make_shared<FakeDevice>();
    int diagnostics = 0, submissions = 0;
    auto device = gpu::detail::CreateValidationDevice(native, {.LogCallback = +[](LogLevel, std::string_view, void* data) {
        ++*static_cast<int*>(data);
    }, .LogUserData = &diagnostics}).Unwrap();
    auto* queue = device->GetCommandQueue(QueueType::Direct, 0).Get();
    auto allocator = device->CreateCommandAllocator(queue).Unwrap();
    auto commands = device->CreateCommandBuffer(allocator.get()).Unwrap();
    auto* raw = commands.get();
    native->Queue.OnSubmit = [&] { ++submissions; native->Lost = true; return false; };
    EXPECT_FALSE(queue->Submit({.CmdBuffers = {&raw, 1}}));
    EXPECT_EQ(diagnostics, 1);
    EXPECT_FALSE(device->IsDeviceLost());
    EXPECT_EQ(submissions, 0);
    commands->Begin();
    commands->End();
    EXPECT_FALSE(queue->Submit({.CmdBuffers = {&raw, 1}}));
    EXPECT_EQ(submissions, 1);
    EXPECT_TRUE(device->IsDeviceLost());
    allocator->Reset();
    commands.reset();
    allocator.reset();
    device.reset();
    EXPECT_EQ(diagnostics, 1);
}

TEST(RenderGraphFramePipeline, RejectedNativeSubmissionDoesNotPublishPersistentState) {
    auto device = make_shared<FakeDevice>();
    device->EnableTextures = true;
    device->Capabilities.Limits.MaxTexture2DDimension = 4;
    device->Capabilities.Limits.MaxTextureArrayLayers = 1;
    DeviceContext context{device, &device->Queue};
    auto texture = GpuTexture::Create(*device, {.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4,
        .ArrayLayers = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::CopyDestination}).Unwrap();
    auto pipeline = make_unique<LossTestPipeline>(context);
    pipeline->Setup = [&](RDGBuilder& graph) {
        const auto target = graph.ImportPersistentOwned(texture);
        graph.AddCopyPass("write", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(target).NeverCull();
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    device->Queue.OnSubmit = [&] { device->Lost = true; return false; };
    const auto before = texture->GetSubmittedState();
    EXPECT_FALSE(scheduler->RunFrame());
    EXPECT_EQ(texture->GetSubmittedState(), before);
    scheduler->WaitIdle();
}

class RdgOnlyPipeline final : public RenderGraphFramePipeline {
public:
    explicit RdgOnlyPipeline(DeviceContext& context) : RenderGraphFramePipeline(context, 2) {}
    Nullable<const uint32_t*> Input{nullptr};
    bool DeclareMesh{false};
    vector<uint32_t> Recorded;
    void Wait(FrameSlot&) noexcept override { EXPECT_FALSE(Input); }

private:
    void ExtractFrameData(FrameSlot& slot) noexcept override {
        ASSERT_TRUE(Input);
        _values[slot.GetIndex()] = slot.Emplace<uint32_t>(*Input);
    }
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        const auto value = *_values[slot.GetIndex()];
        if (DeclareMesh) {
            const auto color = graph.CreateTexture(ColorDescriptor());
            {
                struct PassData {};
                auto pass = graph.AddRasterPass("missing extraction", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

                pass.UseMeshPass({9}).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
            };
            graph.MarkOutput(color);
        } else {
            {
                struct PassData {
                    std::remove_cvref_t<decltype(value)> Value;
                    decltype(&Recorded) RecordedRef;
                };
                auto pass = graph.AddCopyPass("custom content", PassData{value, &Recorded}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
                    const auto& value = data.Value;
                    auto& Recorded = *data.RecordedRef;
                    Recorded.push_back(value);
                    return true; });
                pass.NeverCull();
            };
        }
    }
    bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }
    array<Nullable<uint32_t*>, 2> _values{nullptr, nullptr};
};

TEST(RenderGraphFramePipeline, CustomContentNeedsNoSceneOrMeshExtraction) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto owner = make_unique<RdgOnlyPipeline>(context);
    auto* pipeline = owner.get();
    auto scheduler = FrameScheduler::Create(context, std::move(owner), 2);
    ASSERT_TRUE(scheduler);
    for (uint32_t value : {17u, 29u, 41u}) {
        scheduler->BeginFrame();
        pipeline->Input = &value;
        scheduler->RunFrame();
        pipeline->Input = nullptr;
    }
    EXPECT_EQ(pipeline->Recorded, (vector<uint32_t>{17, 29, 41}));
    scheduler->WaitIdle();
    scheduler = nullptr;
}

TEST(RenderGraphFramePipeline, AliveMeshPassWithoutExtractionTerminatesWithDiagnostic) {
    EXPECT_DEATH(([] {
                     SetLogCallback([](LogLevel, std::string_view message, void*) {
                         std::fwrite(message.data(), 1, message.size(), stderr);
                         std::fflush(stderr);
                     },
                                    nullptr);
                     Probe trace;
                     auto device = make_shared<ProbeDevice>(trace);
                     DeviceContext context{device, &device->Queue};
                     auto owner = make_unique<RdgOnlyPipeline>(context);
                     uint32_t value = 1;
                     owner->Input = &value;
                     owner->DeclareMesh = true;
                     auto scheduler = FrameScheduler::Create(context, std::move(owner), 2);
                     scheduler->RunFrame();
                 }()),
                 "alive mesh pass 9 requires an ExtractMeshPass implementation");
}

class SceneRdgPipeline final : public RenderGraphFramePipeline {
public:
    SceneRdgPipeline(DeviceContext& context, MeshPassProcessor& processor, Buffer& vertices, Buffer& indices)
        : RenderGraphFramePipeline(context, 2), Registration{{0}, &processor}, Vertices(vertices), Indices(indices) {}
    Nullable<const Scene*> Source{nullptr};
    PrimitiveHandle Candidate;
    MeshPassRegistration Registration;
    vector<uint32_t> Recorded;
    std::span<const MeshPassRegistration> GetMeshPassRegistrations() noexcept override { return {&Registration, 1}; }
    void Wait(FrameSlot&) noexcept override { EXPECT_FALSE(Source); }

private:
    void ExtractFrameData(FrameSlot&) noexcept override {
        if (!Source) RADRAY_ABORT("missing test scene input");
    }
    void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
        const auto count = Source->GetPrimitiveCount();
        {
            struct PassData {
                std::remove_cvref_t<decltype(count)> Count;
                decltype(&Recorded) RecordedRef;
            };
            auto pass = graph.AddCopyPass("custom RDG content", PassData{count, &Recorded}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
                const auto& count = data.Count;
                auto& Recorded = *data.RecordedRef;
                Recorded.push_back(count);
                return true; });
            pass.NeverCull();
        };
        const auto vertices = graph.ImportBuffer(&Vertices, BufferState::Vertex);
        const auto indices = graph.ImportBuffer(&Indices, BufferState::Index);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("cached Scene content", PassData{}, +[](const PassData&, RDGRasterPassContext& context) noexcept { return SubmitMeshDrawCommands(context.GetEncoder(), context.GetVisibleCommands({0})); });

            pass.UseMeshPass({0}).ReadBuffer(vertices, BufferState::Vertex).ReadBuffer(indices, BufferState::Index).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    }
    void ExtractMeshPass(MeshPassId pass, FrameSlot&, MeshPassFrameDrawList& list) noexcept override {
        if (!Source->GatherVisiblePrimitives(pass, std::span{&Candidate, 1}, list)) RADRAY_ABORT("cannot gather test scene");
    }
    bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }
    Buffer& Vertices;
    Buffer& Indices;
};

TEST(RenderGraphFramePipeline, ExplicitSceneInputsCoexistWithCustomRdgPassAndMayBeClearedBeforeWait) {
    class Processor final : public MeshPassProcessor {
    public:
        void AddMeshBatch(const MeshBatchContext& context, MeshPassDrawListContext& output) override {
            BuildMeshDrawCommands(context, {.Pipeline = &Pipeline}, output);
        }
        FakePipeline Pipeline;
    } processor;
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    FakeBuffer vertices{48, BufferUse::Vertex}, indices{12, BufferUse::Index};
    VertexInput input;
    input.Layouts = {{0, 12, VertexStepMode::Vertex}};
    input.Attributes = {{0, 0, "POSITION", 0, VertexFormat::FLOAT32X3}};
    input.Streams = {{&vertices, 0, 48, 0}};
    const auto add = [&](Scene& scene) {
        const auto primitive = scene.AddPrimitive();
        MeshBatch batch;
        batch.VertexInput = &input;
        batch.Material = scene.AddMaterial({});
        batch.Elements.push_back({.IndexBuffer = &indices, .IndexStride = 4, .IndexCount = 3});
        EXPECT_TRUE(scene.AddMeshBatch(primitive, std::move(batch)).IsValid());
        return primitive;
    };
    Scene first, second;
    auto a = add(first), b = add(second);
    second.AddPrimitive();
    auto owner = make_unique<SceneRdgPipeline>(context, processor, vertices, indices);
    auto* pipeline = owner.get();
    auto scheduler = FrameScheduler::Create(context, std::move(owner), 2);
    ASSERT_TRUE(scheduler);
    const auto run = [&](const Scene& scene, PrimitiveHandle candidate) {
        scheduler->BeginFrame();
        pipeline->Source = &scene;
        pipeline->Candidate = candidate;
        scheduler->RunFrame();
        pipeline->Source = nullptr;
    };
    first.SyncCachedMeshDrawCommands(pipeline->GetMeshPassRegistrations());
    run(first, a);
    first.Clear();
    second.SyncCachedMeshDrawCommands(pipeline->GetMeshPassRegistrations());
    run(second, b);
    second.Clear();
    a = add(first);
    first.SyncCachedMeshDrawCommands(pipeline->GetMeshPassRegistrations());
    run(first, a);
    first.Clear();
    scheduler->WaitIdle();
    EXPECT_EQ(pipeline->Recorded, (vector<uint32_t>{1, 2, 1}));
}

class FilteringPipeline final : public RenderGraphFramePipeline {
public:
    explicit FilteringPipeline(DeviceContext& context) : RenderGraphFramePipeline(context, 1) {}
    void Wait(FrameSlot&) noexcept override {}
    vector<string> Events;
    vector<MeshPassId> Extracted;
    std::function<void(RDGBuilder&)> OnSetup;
    bool Reorder{false};

protected:
    void ExtractFrameData(FrameSlot&) noexcept override { Events.push_back("frame"); }
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        Events.push_back("setup");
        if (OnSetup) OnSetup(graph);
        // 被裁剪的列表保持不变，包括其初始顺序。
        slot.GetPassDrawList({7}).VisibleCommands = {{.SortKey = 8}, {.SortKey = 1}};
        const auto live = graph.CreateTexture(ColorDescriptor());
        const auto dead = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("dead", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return false; });
            pass.UseMeshPass({7}).WriteColor(0, dead, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&Events) EventsRef;
            };
            auto pass = graph.AddRasterPass("live", PassData{&Events}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
            auto& Events = *data.EventsRef;
            Events.push_back("execute");
            const auto& commands = ctx.GetVisibleCommands({3});
            EXPECT_EQ(commands[0].SortKey, 1);
            EXPECT_EQ(commands[1].SortKey, 8);
            EXPECT_EQ(ctx.GetVisibleCommands({7})[0].SortKey, 8);
            return true; });
            pass.UseMeshPass({3}).UseMeshPass({3}).WriteColor(0, live, LoadAction::Clear, StoreAction::Store);
        };
        if (Reorder) {
            const auto other = graph.CreateTexture(ColorDescriptor());
            {
                struct PassData {
                    decltype(&Events) EventsRef;
                };
                auto pass = graph.AddRasterPass("other", PassData{&Events}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Events = *data.EventsRef; Events.push_back("other"); return true; });
                pass.UseMeshPass({1}).WriteColor(0, other, LoadAction::Clear, StoreAction::Store).NeverCull();
            };
            {
                struct PassData {
                    decltype(&Events) EventsRef;
                };
                auto pass = graph.AddRasterPass("tail", PassData{&Events}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Events = *data.EventsRef; Events.push_back("tail"); return true; });
                pass.UseMeshPass({2}).WriteColor(0, live, LoadAction::Load, StoreAction::Store);
            };
        }
        graph.MarkOutput(live);
    }
    void ExtractMeshPass(MeshPassId pass, FrameSlot&, MeshPassFrameDrawList& list) noexcept override {
        Events.push_back("mesh");
        Extracted.push_back(pass);
        list.VisibleCommands = {{.SortKey = 8}, {.SortKey = 1}};
    }
    bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { Events.push_back("submit"); return true; }
};

TEST(RenderGraphFramePipeline, ExtractsAndSortsOnlyAliveMeshPassesBeforeExecution) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto owner = make_unique<FilteringPipeline>(context);
    auto* pipeline = owner.get();
    auto scheduler = FrameScheduler::Create(context, std::move(owner), 1);
    ASSERT_TRUE(scheduler);
    Scene scene;
    scheduler->RunFrame();
    EXPECT_EQ(pipeline->Events, (vector<string>{"frame", "setup", "mesh", "execute", "submit"}));
    EXPECT_EQ(pipeline->Extracted, (vector<MeshPassId>{{3}}));
    EXPECT_EQ(trace.TextureAllocations.size(), 1);
}

TEST(RenderGraphFramePipeline, ExtractionKeepsDeclarationOrderWhenGpuPassesReorder) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto owner = make_unique<FilteringPipeline>(context);
    auto* pipeline = owner.get();
    pipeline->Reorder = true;
    auto scheduler = FrameScheduler::Create(context, std::move(owner), 1);
    ASSERT_TRUE(scheduler);
    Scene scene;
    scheduler->RunFrame();
    EXPECT_EQ(pipeline->Extracted, (vector<MeshPassId>{{3}, {1}, {2}}));
    EXPECT_EQ(pipeline->Events, (vector<string>{"frame", "setup", "mesh", "mesh", "mesh", "execute", "tail", "other", "submit"}));
    EXPECT_EQ(trace.RasterScopes.size(), 2);
}

TEST(RenderGraphFramePipeline, SetupAndExecuteBorrowCurrentSceneUntilRecordCompletes) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    Scene scene;
    const auto primitive = scene.AddPrimitive();
    auto owner = make_unique<FilteringPipeline>(context);
    vector<uint32_t> recordedCounts;
    owner->OnSetup = [&](RDGBuilder& graph) {
        ASSERT_TRUE(scene.GetPrimitive(primitive));
        {
            struct PassData {
                decltype(&scene) SceneRef;
                decltype(&recordedCounts) RecordedCountsRef;
            };
            auto pass = graph.AddCopyPass("borrow scene", PassData{&scene, &recordedCounts}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& scene = *data.SceneRef; auto& recordedCounts = *data.RecordedCountsRef;
            recordedCounts.push_back(scene.GetPrimitiveCount());
            return true; });
            pass.NeverCull();
        };
    };
    auto scheduler = FrameScheduler::Create(context, std::move(owner), 1);
    ASSERT_TRUE(scheduler);
    scheduler->RunFrame();
    scene.AddPrimitive();
    scheduler->RunFrame();
    EXPECT_EQ(recordedCounts, (vector<uint32_t>{1, 2}));
    scene.Clear();
    scheduler->WaitIdle();
}

}  // namespace

TEST_F(RDGExecutionTest, ExternalOwnershipIsRecordedWithoutExecutionGroupsOrStateChanges) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    ProbeTexture texture{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        graph.MarkOutput(graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::Vertex, .FinalState = BufferState::Vertex, .Ownership = {true, true}}));
        graph.MarkOutput(graph.ImportTexture({.Target = &texture, .InitialState = TextureState::ShaderRead, .FinalState = TextureState::ShaderRead, .Ownership = {true, true}}));
    };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 4u);
    EXPECT_TRUE(Trace.Executed.empty());
    const auto& textureAcquire = std::get<BarrierTextureDescriptor>(Trace.Barriers[0]);
    const auto& bufferAcquire = std::get<BarrierBufferDescriptor>(Trace.Barriers[1]);
    const auto& textureRelease = std::get<BarrierTextureDescriptor>(Trace.Barriers[2]);
    const auto& bufferRelease = std::get<BarrierBufferDescriptor>(Trace.Barriers[3]);
    EXPECT_EQ(textureAcquire.ExternalTransfer, ExternalOwnershipTransfer::Acquire);
    EXPECT_EQ(bufferAcquire.ExternalTransfer, ExternalOwnershipTransfer::Acquire);
    EXPECT_EQ(textureRelease.ExternalTransfer, ExternalOwnershipTransfer::Release);
    EXPECT_EQ(bufferRelease.ExternalTransfer, ExternalOwnershipTransfer::Release);
    EXPECT_EQ(textureAcquire.Before, textureAcquire.After);
    EXPECT_EQ(bufferAcquire.Before, bufferAcquire.After);
    EXPECT_EQ(Trace.BarrierBatches, (vector<size_t>{2, 2}));
}

TEST_F(RDGExecutionTest, ExternalOwnershipAcquiresOnceBeforeFirstAccessAndReleasesAtGraphEnd) {
    FakeBuffer buffer{64, BufferUse::Vertex | BufferUse::CopySource};
    ProbeTexture texture{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        const auto b = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::Vertex, .FinalState = BufferState::Vertex, .Ownership = {true, true}});
        const auto t = graph.ImportTexture({.Target = &texture, .InitialState = TextureState::ShaderRead, .FinalState = TextureState::ShaderRead, .Ownership = {true, true}});
        for (uint32_t i = 0; i < 2; ++i) {
            {
                struct PassData {
                    decltype(&Trace) TraceRef;
                };
                auto pass = graph.AddCopyPass("read", PassData{&Trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef;
                EXPECT_EQ(Trace.Barriers.size(), 2u);
                EXPECT_EQ(std::get<BarrierBufferDescriptor>(Trace.Barriers[0]).ExternalTransfer, ExternalOwnershipTransfer::Acquire);
                EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[1]).ExternalTransfer, ExternalOwnershipTransfer::Acquire);
                return true; });
                pass.ReadBuffer(b).ReadTexture(t).NeverCull();
            };
        }
    };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 6u);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(Trace.Barriers[4]).ExternalTransfer, ExternalOwnershipTransfer::Release);
    EXPECT_EQ(std::get<BarrierBufferDescriptor>(Trace.Barriers[5]).ExternalTransfer, ExternalOwnershipTransfer::Release);
}

TEST_F(RDGExecutionTest, CulledExternalResourcesDoNotTransferOwnership) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    Setup = [&](RDGBuilder& graph) { graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::Vertex, .Ownership = {true, true}}); };
    Run();
    EXPECT_TRUE(Trace.Barriers.empty());
}

TEST_F(RDGExecutionTest, ExternalOwnershipWithoutFinalStateStillTransfersBothDirections) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    Setup = [&](RDGBuilder& graph) { graph.MarkOutput(graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::Vertex, .Ownership = {true, true}})); };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 2u);
    EXPECT_EQ(std::get<BarrierBufferDescriptor>(Trace.Barriers[0]).ExternalTransfer, ExternalOwnershipTransfer::Acquire);
    EXPECT_EQ(std::get<BarrierBufferDescriptor>(Trace.Barriers[1]).ExternalTransfer, ExternalOwnershipTransfer::Release);
}

namespace {

class PlanFence final : public Fence {
public:
    bool Signal(uint64_t) noexcept override { return false; }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    FenceStatus WaitForStatus(uint64_t, uint64_t) noexcept override { return FenceStatus::Completed; }
    uint64_t GetCompletedValue() const noexcept override { return 0; }
    void Wait(uint64_t) noexcept override {}
};

class FrameSync final : public SwapChainSyncObject {
public:
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
};

class PlanSwapChain final : public SwapChain {
public:
    SwapChainFrame Frame(Texture& texture, Nullable<SwapChainSyncObject*> acquire, Nullable<SwapChainSyncObject*> present) {
        return MakeFrame(this, 1, &texture, 0, acquire.Get(), present.Get());
    }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    SwapChainAcquireResult AcquireNext(uint64_t) noexcept override { return {}; }
    SwapChainPresentResult Present(SwapChainFrame) noexcept override { return {}; }
    SwapChainPresentResult DiscardAcquiredFrame(SwapChainFrame) noexcept override { return {}; }
    bool Recreate(uint32_t, uint32_t, TextureFormat, PresentMode) noexcept override { return false; }
    uint32_t GetBackBufferCount() const noexcept override { return 1; }
    SwapChainDescriptor GetDesc() const noexcept override { return {}; }
};

}  // namespace

TEST_F(RDGExecutionTest, BackBuffersWaitAtTheirOwnFirstUseAndAlwaysReachPresent) {
    PlanSwapChain chains[4];
    FrameSync acquire[3], present[3];
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture color{desc}, copy{desc}, idle{desc}, implicitSync{desc};
    auto drawFrame = chains[0].Frame(color, &acquire[0], &present[0]);
    auto copyFrame = chains[1].Frame(copy, &acquire[1], &present[1]);
    auto idleFrame = chains[2].Frame(idle, &acquire[2], &present[2]);
    auto implicitFrame = chains[3].Frame(implicitSync, nullptr, nullptr);
    Setup = [&](RDGBuilder& graph) {
        const auto draw = graph.ImportBackBuffer(drawFrame, TextureState::Present);
        EXPECT_EQ(graph.ImportBackBuffer(drawFrame, TextureState::Present), draw);
        graph.AddClearColor(draw, {});
        auto dst = graph.ImportBackBuffer(copyFrame);
        graph.AddCopyPass("copy", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(dst);
        graph.ImportBackBuffer(idleFrame);
        graph.ImportBackBuffer(implicitFrame);
    };
    InspectPlan = [&](RDGSubmitPlan& plan) {
        auto submit = plan.Build();
        ASSERT_EQ(submit.CmdBuffers.size(), 1u);
        EXPECT_EQ(submit.CmdBuffers[0], PreparedCommand.Get());
        ASSERT_EQ(submit.WaitToExecute.size(), 3u);
        ASSERT_EQ(submit.ReadyToPresent.size(), 3u);
        const PipelineStage expected[]{PipelineStage::ColorAttachment, PipelineStage::Copy, PipelineStage::BottomOfPipe};
        for (size_t i = 0; i < 3; ++i) {
            EXPECT_EQ(submit.WaitToExecute[i].Target, &acquire[i]);
            EXPECT_EQ(submit.WaitToExecute[i].DstStages, expected[i]);
            EXPECT_EQ(submit.ReadyToPresent[i], &present[i]);
        }
        for (const auto* image : {&color, &copy, &idle, &implicitSync}) {
            EXPECT_TRUE(std::ranges::any_of(Trace.Barriers, [&](const auto& barrier) {
                const auto* transition = std::get_if<BarrierTextureDescriptor>(&barrier);
                return transition && transition->Target == image && transition->After == TextureState::Present;
            }));
        }
    };
    Run();
    EXPECT_TRUE(drawFrame.IsValid());
}

TEST_F(RDGExecutionTest, FenceWaitsMergeLiveFirstUsesAfterEmptyUpload) {
    PlanFence producer, unused, completion;
    FakeBuffer vertices{64, BufferUse::Vertex | BufferUse::Indirect | BufferUse::CopyDestination};
    FakeBuffer culled{64, BufferUse::Vertex};
    ProbeTexture texture{ColorDescriptor()};
    Setup = [&](RDGBuilder& graph) {
        const auto vb = graph.ImportBuffer({.Target = &vertices, .InitialState = BufferState::Vertex, .WaitFence = RDGFenceSync{&producer, 42}});
        graph.UploadBuffer(vb, 0, RDGUploadSource::Generated(4, 0,
            +[](const int&, RDGUploadWriteContext&) noexcept { return false; },
            +[](int&, RDGUploadPrepareContext&) noexcept -> uint64_t { return 0; }));
        graph.AddRasterPass("draw", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; })
            .WriteColor(0, graph.CreateTexture(ColorDescriptor()), LoadAction::Clear, StoreAction::Store)
            .ReadBuffer(vb, BufferState::Vertex).ReadBuffer(vb, BufferState::Indirect).NeverCull();
        const auto input = graph.ImportTexture({.Target = &texture, .InitialState = TextureState::Common,
                                               .WaitFence = RDGFenceSync{&producer, 38}, .SignalFence = RDGFenceSync{&completion, 7}});
        graph.AddComputePass("sample", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadTexture(input).NeverCull();
        graph.ImportBuffer({.Target = &culled, .WaitFence = RDGFenceSync{&unused, 99}, .SignalFence = RDGFenceSync{&unused, 100}});
        graph.AddSignalFence(&completion, 7);
    };
    InspectPlan = [&](RDGSubmitPlan& plan) {
        auto submit = plan.Build();
        ASSERT_EQ(submit.WaitFences.size(), 1u);
        EXPECT_EQ(submit.WaitFences[0].Target, &producer);
        EXPECT_EQ(submit.WaitFences[0].Value, 42u);
        EXPECT_TRUE(std::ranges::any_of(Trace.Barriers, [&](const auto& barrier) {
            const auto* transition = std::get_if<BarrierTextureDescriptor>(&barrier);
            return transition && transition->Target == &texture && transition->AfterQueueWait;
        }));
        EXPECT_EQ(submit.WaitFences[0].DstStages, PipelineStage::VertexInput | PipelineStage::DrawIndirect | PipelineStage::ComputeShader);
        plan.AddWaitFence(&producer, 43, PipelineStage::Copy);
        plan.AddSignalFence(&completion, 7);
        submit = plan.Build();
        EXPECT_EQ(submit.WaitFences[0].Value, 43u);
        EXPECT_TRUE(submit.WaitFences[0].DstStages.HasFlag(PipelineStage::Copy));
        ASSERT_EQ(submit.SignalFences.size(), 1u);
        EXPECT_EQ(submit.SignalFences[0].Target, &completion);
        EXPECT_EQ(submit.SignalFences[0].Value, 7u);
    };
    Run();
}

TEST(RDG, BackBufferRejectsOrdinaryImportInEitherOrderAndReusedSyncAcrossFrames) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    PlanSwapChain chains[2];
    FrameSync sync;
    ProbeTexture a{ColorDescriptor()}, b{ColorDescriptor()};
    auto first = chains[0].Frame(a, &sync, nullptr);
    auto second = chains[1].Frame(b, nullptr, &sync);
    RDGBuilder ordinaryFirst{slot}, frameFirst{slot}, reused{slot};
    ordinaryFirst.ImportTexture(&a, TextureState::Undefined);
    ordinaryFirst.ImportBackBuffer(first);
    EXPECT_FALSE(ordinaryFirst.Compile());
    frameFirst.ImportBackBuffer(first);
    frameFirst.ImportTexture(&a, TextureState::Undefined);
    EXPECT_FALSE(frameFirst.Compile());
    reused.ImportBackBuffer(first);
    reused.ImportBackBuffer(second);
    EXPECT_FALSE(reused.Compile());
    auto alias = chains[1].Frame(a, &sync, nullptr);
    RDGBuilder sameImage{slot};
    sameImage.ImportBackBuffer(first);
    sameImage.ImportBackBuffer(alias);
    EXPECT_FALSE(sameImage.Compile());
}

TEST(RDG, InvalidFenceDeclarationsFailEvenOnCulledResources) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    FakeBuffer buffer{64, BufferUse::Vertex};
    PlanFence fence;
    RDGBuilder missing{slot}, overflow{slot}, conflict{slot}, emptyWait{slot};
    missing.ImportBuffer({.Target = &buffer, .WaitFence = RDGFenceSync{}});
    EXPECT_FALSE(missing.Compile());
    overflow.AddSignalFence(&fence, std::numeric_limits<uint64_t>::max());
    EXPECT_FALSE(overflow.Compile());
    conflict.AddSignalFence(&fence, 3);
    conflict.ImportBuffer({.Target = &buffer, .SignalFence = RDGFenceSync{&fence, 4}});
    EXPECT_FALSE(conflict.Compile());
    emptyWait.AddWaitFence(&fence, 0, PipelineStage::NONE);
    EXPECT_FALSE(emptyWait.Compile());
}

TEST(RDG, InvalidAcquiredFrameFailsCompilation) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    graph.ImportBackBuffer(SwapChainFrame{});
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, DuplicateImportsRequireConsistentOwnership) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::Vertex, .Ownership = {true, false}});
    graph.ImportBuffer(&buffer, BufferState::Vertex);
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, SameStateGroupReadStillAcquiresExternalOwnership) {
    FakeBuffer buffer{64, BufferUse::CopySource};
    Setup = [&](RDGBuilder& graph) {
        const auto handle = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferState::CopySource, .Ownership = {true, false}});
        {
            struct PassData {
                decltype(&Trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("read", PassData{&Trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef;
            EXPECT_EQ(Trace.Barriers.size(), 1u);
            return true; });
            pass.ReadBuffer(handle).NeverCull();
        };
    };
    Run();
    ASSERT_EQ(Trace.Barriers.size(), 1u);
    const auto& barrier = std::get<BarrierBufferDescriptor>(Trace.Barriers[0]);
    EXPECT_EQ(barrier.Before, barrier.After);
    EXPECT_EQ(barrier.ExternalTransfer, ExternalOwnershipTransfer::Acquire);
}

TEST_F(RDGExecutionTest, BorrowConsumesAtPrepareAndRecordUsesFrozenBytes) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};
    array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common);
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
    };
    AfterCompile = [&] { EXPECT_EQ(Trace.Maps, 0u); bytes[0] = byte{9}; };
    AfterPrepare = [&] { bytes.fill(byte{0}); EXPECT_EQ(Trace.Copies, 0u); };
    Run();
    EXPECT_EQ(target.Bytes, (vector<byte>{byte{9}, byte{2}, byte{3}, byte{4}}));
}

TEST_F(RDGExecutionTest, ScratchReuseAfterPrepareKeepsRecordedUploadsAndBarriers) {
    ByteBuffer target{{.Size = 64, .Usage = BufferUse::CopyDestination}, Trace};
    const array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common, BufferState::Common);
        for (uint32_t i = 0; i < 16; ++i) graph.UploadBuffer(dst, i * bytes.size(), RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
    };
    AfterPrepare = [&] {
        auto& scratch = Scheduler->GetCurrentSlot()->GetScratchMemoryResource();
        for (size_t size = 16; size <= 4096; size *= 2) {
            std::pmr::vector<std::pmr::vector<byte>> overwrite{&scratch};
            for (uint32_t i = 0; i < 64; ++i) overwrite.emplace_back(size, byte{0xff});
        }
    };
    Run();
    EXPECT_EQ(Trace.Copies, 16u);
    for (size_t i = 0; i < target.Bytes.size(); ++i) EXPECT_EQ(target.Bytes[i], bytes[i % bytes.size()]);
    bool entersCopy = false, exitsCopy = false;
    for (const auto& barrier : Trace.Barriers) {
        const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier);
        if (!buffer || buffer->Target != &target) continue;
        entersCopy |= buffer->Before == BufferState::Common && buffer->After == BufferState::CopyDestination;
        exitsCopy |= buffer->Before == BufferState::CopyDestination && buffer->After == BufferState::Common;
    }
    EXPECT_TRUE(entersCopy);
    EXPECT_TRUE(exitsCopy);
}

TEST_F(RDGExecutionTest, OwnedSourceMovesAllocationAndSnapshotsRemainExplicit) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination}, Trace};
    vector<byte> owned{byte{1}, byte{2}, byte{3}, byte{4}};
    auto* source = owned.data();
    array<byte, 4> snapshot{byte{5}, byte{6}, byte{7}, byte{8}};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common);
        graph.UploadBuffer(dst, 0, RDGUploadSource::OwnedBytes(std::move(owned)));
        graph.UploadBuffer(dst, 4, RDGUploadSource::SnapshotBytes(snapshot));
        // 移交后的原地址仍指向来源存储；只在消费前验证没有复制。
        source[0] = byte{9};
        snapshot.fill(byte{0});
        graph.MarkOutput(dst);
    };
    Run();
    EXPECT_TRUE(owned.empty());
    EXPECT_EQ(target.Bytes, (vector<byte>{byte{9}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}}));
}

TEST_F(RDGExecutionTest, DeadBorrowAndGeneratorNeverPrepareOrAllocate) {
    uint32_t layouts = 0, writes = 0;
    struct Generator {
        uint32_t* Layouts;
        uint32_t* Writes;
    };
    array<byte, 64> bytes{};
    Setup = [&](RDGBuilder& graph) {
        graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{1024 * 1024, BufferUse::Vertex},
                           RDGUploadSource::Generated(1024 * 1024, Generator{&layouts, &writes}, +[](const Generator& data, RDGUploadWriteContext&) noexcept { ++*data.Writes; return true; }, +[](Generator& data, RDGUploadPrepareContext&) noexcept { ++*data.Layouts; return uint64_t{16}; }));
        const auto buffer = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 64, .Usage = BufferUse::CopyDestination});
        graph.UploadBuffer(buffer, 0, RDGUploadSource::BorrowedBytes(bytes));
    };
    Run();
    EXPECT_EQ(layouts, 0u);
    EXPECT_EQ(writes, 0u);
    EXPECT_EQ(Trace.Maps, 0u);
    EXPECT_EQ(Trace.Copies, 0u);
    EXPECT_TRUE(Trace.BufferAllocations.empty());
}

TEST_F(RDGExecutionTest, ActualDynamicSizeReservesPaddingAndSharesPhysicalReadState) {
    Device->Capabilities.Limits.CBufferOffsetAlignment = 256;
    RDGBufferSlice constants, vertices;
    uint32_t layouts = 0, writes = 0;
    struct Generator {
        uint32_t* Layouts;
        uint32_t* Writes;
    };
    Setup = [&](RDGBuilder& graph) {
        const auto a = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{1024 * 1024, BufferUse::CBuffer},
                                          RDGUploadSource::Generated(1024 * 1024, Generator{&layouts, &writes}, +[](const Generator& data, RDGUploadWriteContext& write) noexcept {
                    ++*data.Writes;
                    EXPECT_EQ(write.Bytes.size(), 80u);
                    std::fill(write.Bytes.begin(), write.Bytes.end(), byte{42});
                    return true; }, +[](Generator& data, RDGUploadPrepareContext&) noexcept { ++*data.Layouts; return uint64_t{80}; }));
        array<byte, 16> bytes{};
        const auto b = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{16, BufferUse::Vertex}, RDGUploadSource::SnapshotBytes(bytes));
        const auto color = graph.CreateTexture(ColorDescriptor());
        struct Data {
            RDGBufferHandle A, B;
            RDGBufferSlice* Constants;
            RDGBufferSlice* Vertices;
        };
        graph.AddRasterPass("slices", Data{a, b, &constants, &vertices}, +[](const Data& data, RDGRasterPassContext& ctx) noexcept {
                EXPECT_EQ(ctx.ResolveBuffer(data.A).Size, 80u);
                return true; }, +[](Data& data, RDGPrepareContext& ctx) noexcept {
                *data.Constants = ctx.ResolveBuffer(data.A);
                *data.Vertices = ctx.ResolveBuffer(data.B);
                return true; }).ReadBuffer(a, BufferState::CBuffer).ReadBuffer(b, BufferState::Vertex).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
    };
    AfterCompile = [&] { EXPECT_EQ(layouts, 0u); EXPECT_EQ(writes, 0u); };
    Run();
    EXPECT_EQ(layouts, 1u);
    EXPECT_EQ(writes, 1u);
    EXPECT_EQ(constants.Size, 80u);
    EXPECT_EQ(Trace.Copies, 0u);
    for (const auto& allocation : Trace.BufferAllocations) EXPECT_LT(allocation.Size, 1024u * 1024u);
    if (constants.Buffer == vertices.Buffer) {
        EXPECT_GE(vertices.Offset, constants.Offset + 256);
    }
}

TEST_F(RDGExecutionTest, UploadCommandsAndCopyOnlySlicesShareStagingPage) {
    auto& slot = Scheduler->BeginFrame();
    Device->Capabilities.Limits.BufferCopyOffsetAlignment = 4;
    Device->Capabilities.Memory.HostVisibleDeviceLocalBytes = 4096;
    auto constraints = Context.GetRDGConstraints();
    constraints.BufferCopyAlignment = 6;
    constraints.TexturePlacementAlignment = 16;
    RDGBuilder graph{slot, constraints};
    const array<byte, 4> bytes{byte{42}};
    const auto dynamic = [&](BufferUses usage, uint64_t alignment = 1, DynamicBufferResidency residency = DynamicBufferResidency::PreferDevice) {
        return graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{bytes.size(), usage, alignment, residency}, RDGUploadSource::BorrowedBytes(bytes));
    };
    graph.MarkOutput(dynamic(BufferUse::CopySource));
    const auto copy = dynamic(BufferUse::CopySource, 8);
    const auto vertex = dynamic(BufferUse::Vertex | BufferUse::CopySource, 1, DynamicBufferResidency::HostOnly);
    const auto constants = dynamic(BufferUse::CBuffer | BufferUse::CopySource);
    array<RDGBufferSlice, 3> slices{};
    struct Sources {
        array<RDGBufferHandle, 3> Handles;
        array<RDGBufferSlice, 3>* Slices;
    };
    graph.AddCopyPass("read slices", Sources{{copy, vertex, constants}, &slices}, +[](const Sources& data, RDGCopyPassContext& ctx) noexcept {
        for (size_t i = 0; i < data.Handles.size(); ++i) (*data.Slices)[i] = ctx.ResolveBuffer(data.Handles[i]);
        return true;
    }).ReadBuffer(copy).ReadBuffer(vertex).ReadBuffer(constants).NeverCull();

    ByteBuffer target{{.Size = bytes.size(), .Usage = BufferUse::CopyDestination}, Trace};
    const auto dst = graph.ImportBuffer(&target, BufferState::Common);
    graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
    graph.MarkOutput(dst);
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    const auto image = graph.CreateTexture(desc);
    graph.UploadTexture(image, {.Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(bytes, 4));
    graph.MarkOutput(image);

    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    ASSERT_TRUE(compiled->Prepare(slot, Pool, Staging, Uploads));
    auto* command = slot.AcquireCommandBuffer().Unwrap();
    command->Begin();
    ASSERT_TRUE(compiled->Record(*command));
    command->End();

    ASSERT_TRUE(slices[0].Buffer && slices[1].Buffer && slices[2].Buffer);
    EXPECT_EQ(slices[0].Buffer->GetDesc().Usage, BufferUse::MapWrite | BufferUse::CopySource);
    EXPECT_GT(slices[0].Offset, 0u);
    EXPECT_EQ(slices[0].Offset % 24, 0u);
    EXPECT_EQ(Trace.LastBufferCopySource.Buffer, slices[0].Buffer);
    EXPECT_EQ(Trace.LastBufferCopySource.Offset % 12, 0u);
    EXPECT_EQ(Trace.LastTextureCopy.Source, slices[0].Buffer.Get());
    EXPECT_EQ(Trace.LastTextureCopy.Region.SourceOffset % 16, 0u);
    EXPECT_EQ(slices[0].Buffer->GetDesc().Memory, MemoryType::HostUpload);
    EXPECT_EQ(slices[1].Buffer->GetDesc().Memory, MemoryType::HostUpload);
    EXPECT_EQ(slices[2].Buffer->GetDesc().Memory, MemoryType::DeviceUpload);
    EXPECT_NE(slices[1].Buffer, slices[2].Buffer);
    EXPECT_NE(slices[0].Buffer, slices[1].Buffer);
    EXPECT_TRUE(slices[1].Buffer->GetDesc().Usage.HasFlag(BufferUse::CBuffer | BufferUse::Vertex));
    Scheduler->WaitIdle();
}

TEST_F(RDGExecutionTest, StagingRespectsGraphSizeLimitForDynamicBuffersAndPaddedTextures) {
    auto& slot = Scheduler->BeginFrame();
    auto constraints = Context.GetRDGConstraints();
    constraints.MaxBufferSize = 8;
    constraints.TexturePitchAlignment = 8;
    const array<byte, 12> bytes{};
    {
        RDGBuilder graph{slot, constraints};
        graph.MarkOutput(graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{bytes.size(), BufferUse::CopySource}, RDGUploadSource::BorrowedBytes(bytes)));
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        EXPECT_FALSE(compiled->Prepare(slot, Pool, Staging, Uploads));
    }
    {
        RDGBuilder graph{slot, constraints};
        auto desc = ColorDescriptor();
        desc.Usage |= TextureUse::CopyDestination;
        const auto image = graph.CreateTexture(desc);
        graph.UploadTexture(image, {.Width = 1, .Height = 2}, RDGTextureUploadSource::BorrowedBytes(std::span{bytes}.first(8), 4));
        graph.MarkOutput(image);
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        EXPECT_FALSE(compiled->Prepare(slot, Pool, Staging, Uploads));
    }
    EXPECT_EQ(Uploads.GetCapacity() + Staging.GetCapacity(), 0u);
    Scheduler->WaitIdle();
}

TEST_F(RDGExecutionTest, ZeroDynamicSliceKeepsRasterClearWithoutAllocatingBuffer) {
    Setup = [&](RDGBuilder& graph) {
        const auto instances = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{4096, BufferUse::Vertex},
                                                  RDGUploadSource::Generated(4096, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{0}; }));
        const auto color = graph.CreateTexture(ColorDescriptor());
        graph.AddRasterPass("empty", instances, +[](const RDGBufferHandle& handle, RDGRasterPassContext& ctx) noexcept {
            EXPECT_EQ(ctx.ResolveBuffer(handle).Size, 0u);
            EXPECT_FALSE(ctx.ResolveBuffer(handle).Buffer);
            return true; }).ReadBuffer(instances, BufferState::Vertex).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        graph.MarkOutput(color);
    };
    Run();
    EXPECT_TRUE(Trace.BufferAllocations.empty());
    EXPECT_EQ(Trace.Maps, 0u);
    EXPECT_EQ(Trace.Flushes, 0u);
    ASSERT_EQ(Trace.RasterScopes.size(), 1u);
    EXPECT_EQ(Trace.RasterScopes[0].Colors[0].Load, LoadAction::Clear);
}

TEST_F(RDGExecutionTest, UploadBatchesKeepAllMembersAndIntermediateConsumerOrdering) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination | BufferUse::CopySource}, Trace};
    ByteBuffer observed{{.Size = 8, .Usage = BufferUse::CopyDestination}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common);
        const auto out = graph.ImportBuffer(&observed, BufferState::Common);
        const array<byte, 4> a{byte{1}, byte{2}, byte{3}, byte{4}}, b{byte{5}, byte{6}, byte{7}, byte{8}}, c{byte{9}};
        graph.UploadBuffer(dst, 0, RDGUploadSource::SnapshotBytes(a));
        graph.UploadBuffer(dst, 4, RDGUploadSource::SnapshotBytes(b));
        struct Data {
            RDGBufferHandle In, Out;
        };
        graph.AddCopyPass("observe", Data{dst, out}, +[](const Data& data, RDGCopyPassContext& ctx) noexcept {
            const auto in = ctx.ResolveBuffer(data.In), out = ctx.ResolveBuffer(data.Out);
            ctx.GetCommandBuffer().CopyBufferToBuffer(out.Buffer.Get(), out.Offset, in.Buffer.Get(), in.Offset, in.Size);
            return true; }).ReadBuffer(dst).WriteBuffer(out).NeverCull();
        graph.UploadBuffer(dst, 0, RDGUploadSource::SnapshotBytes(c));
        graph.MarkOutput(dst);
    };
    Run();
    EXPECT_EQ(observed.Bytes, (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}}));
    EXPECT_EQ(target.Bytes[0], byte{9});
    EXPECT_EQ(Trace.Copies, 4u);
    EXPECT_EQ(Trace.DebugGroups, (vector<string>{"RDG UploadBatch", "observe", "RDG UploadBatch"}));
}

TEST_F(RDGExecutionTest, SmallBufferUploadsShareOneGpuScopeAndKeepOverlappingWrites) {
    ByteBuffer target{{.Size = 2048, .Usage = BufferUse::CopyDestination}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common);
        for (uint32_t i = 0; i < 512; ++i) {
            const array bytes{static_cast<byte>(i & 255), byte{2}, byte{3}, byte{4}};
            graph.UploadBuffer(dst, i * 4, RDGUploadSource::SnapshotBytes(bytes));
        }
        const array patch{byte{91}, byte{92}};
        graph.UploadBuffer(dst, 1, RDGUploadSource::SnapshotBytes(patch));
        graph.MarkOutput(dst);
    };
    Run();
    EXPECT_EQ(Trace.Copies, 513u);
    EXPECT_EQ(Trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
    EXPECT_EQ(target.Bytes[1], byte{91});
    EXPECT_EQ(target.Bytes[2], byte{92});
    for (uint32_t i = 1; i < 512; ++i) {
        EXPECT_EQ(target.Bytes[i * 4], static_cast<byte>(i & 255));
        EXPECT_EQ(target.Bytes[i * 4 + 3], byte{4});
    }
}

TEST_F(RDGExecutionTest, SmallTextureUploadsShareOneGpuScope) {
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture target{desc};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportTexture(&target, TextureState::ShaderRead);
        const array<byte, 4> pixel{byte{19}};
        for (uint32_t i = 0; i < 512; ++i) {
            graph.UploadTexture(dst, {.X = i % 32, .Y = i / 32, .Width = 1, .Height = 1}, RDGTextureUploadSource::SnapshotBytes(pixel, 4));
        }
        graph.MarkOutput(dst);
    };
    Run();
    ASSERT_EQ(Trace.TextureCopies.size(), 512u);
    EXPECT_EQ(Trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
    for (uint32_t i = 0; i < 512; ++i) {
        EXPECT_EQ(Trace.TextureCopies[i].X, i % 32);
        EXPECT_EQ(Trace.TextureCopies[i].Y, i / 32);
    }
}

TEST_F(RDGExecutionTest, EmptyUploadGroupBalancesGpuScopeWithoutCopies) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferState::Common);
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes({}));
        graph.UploadBuffer(dst, 0, RDGUploadSource::Generated(4, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{0}; }));
        graph.MarkOutput(dst);
    };
    Run();
    EXPECT_EQ(Trace.Copies, 0u);
    EXPECT_EQ(Trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
    EXPECT_EQ(Trace.DebugDepth, 0u);
}

TEST_F(RDGExecutionTest, FailedTextureUploadClosesBatchAndSkipsRemainingWork) {
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture target{desc};
    Trace.TextureCopiesUntilFailure = 1;
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportTexture(&target, TextureState::ShaderRead);
        const array<byte, 4> pixel{byte{19}};
        for (uint32_t i = 0; i < 3; ++i)
            graph.UploadTexture(dst, {.X = i, .Width = 1, .Height = 1}, RDGTextureUploadSource::SnapshotBytes(pixel, 4));
        graph.AddCopyPass("unreached", dst, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { ADD_FAILURE(); return true; }).ReadTexture(dst).NeverCull();
        graph.MarkOutput(dst);
    };
    ExpectSuccess = false;
    AfterRecord = [&] {
        EXPECT_EQ(Trace.DebugDepth, 0u);
        EXPECT_FALSE(Compiled->Record(*PreparedCommand));
        EXPECT_EQ(Trace.DebugDepth, 0u);
        PreparedCommand->PushDebugGroup("after failure");
        PreparedCommand->PopDebugGroup();
    };
    Run();
    EXPECT_EQ(Trace.TextureCopies.size(), 1u);
    EXPECT_EQ(Trace.DebugGroups, (vector<string>{"RDG UploadBatch", "after failure"}));
}

TEST_F(RDGExecutionTest, OwnedImportRetainsTargetImmediatelyAndOnlySubmissionPublishesState) {
    Device->EnableTextures = true;
    Device->Capabilities.Limits.MaxTexture2DDimension = 4096;
    Device->Capabilities.Limits.MaxTextureArrayLayers = 2048;
    auto owner = GpuTexture::Create(*Device, {.Width = 2, .Height = 2, .Format = TextureFormat::RGBA8_UNORM}).Unwrap();
    auto* resource = owner.Get();
    Setup = [&](RDGBuilder& graph) {
        const auto texture = graph.ImportPersistentOwned(owner);
        EXPECT_EQ(texture, graph.ImportPersistentOwned(owner));
        EXPECT_EQ(owner->UseCount(), 2u);
        owner.Reset();
        // 普通 CopyPass 同样关联持久提交状态；纹理不通过上传专用回调发布。
        graph.AddCopyPass("initialize", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(texture);
        graph.MarkOutput(texture);
    };
    AfterPrepare = [&] { EXPECT_EQ(resource->GetSubmittedState(), TextureState::Undefined); };
    AfterRecord = [&] { EXPECT_EQ(resource->GetSubmittedState(), TextureState::Undefined); };
    Run();
    EXPECT_EQ(resource->GetSubmittedState(), TextureState::ShaderRead);
}

TEST_F(RDGExecutionTest, PublishedExternalWriteStateSynchronizesFirstReadAndRestoresBoundary) {
    auto buffer = GpuBuffer::Create(*Device, {.Size = 16, .Usage = BufferUse::UnorderedAccess}).Unwrap();
    EXPECT_EQ(buffer->GetSubmittedState(), BufferStates{BufferState::Common});
    auto& slot = Scheduler->BeginFrame();
    auto* command = slot.AcquireCommandBuffer().Unwrap();
    command->Begin();
    const ResourceBarrierDescriptor barrier = BarrierBufferDescriptor{buffer->GetBuffer(), BufferState::Common, BufferState::UnorderedAccess};
    command->ResourceBarrier(std::span{&barrier, 1});
    command->End();
    Device->Queue.Submit({.CmdBuffers = std::span{&command, 1}});
    buffer->CommitSubmittedState(BufferState::UnorderedAccess);
    Trace.Barriers.clear();

    Setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportPersistentOwned(buffer);
        EXPECT_EQ(input, graph.ImportPersistentBorrowed(*buffer));
        graph.AddComputePass("read external UAV", input, +[](const RDGBufferHandle&, RDGComputePassContext&) noexcept { return true; })
            .ReadBuffer(input, BufferState::UnorderedAccess).NeverCull();
    };
    AfterPrepare = AfterRecord = [&] { EXPECT_EQ(buffer->GetSubmittedState(), BufferStates{BufferState::UnorderedAccess}); };
    Run();

    ASSERT_EQ(Trace.Barriers.size(), 2u);
    ASSERT_TRUE(std::holds_alternative<BarrierUavDescriptor>(Trace.Barriers[0]));
    EXPECT_EQ(std::get<BarrierUavDescriptor>(Trace.Barriers[0]).Target, buffer->GetBuffer());
    const auto& end = std::get<BarrierBufferDescriptor>(Trace.Barriers[1]);
    EXPECT_EQ(end.Before, BufferStates{BufferState::UnorderedAccess});
    EXPECT_EQ(end.After, BufferStates{BufferState::Common});
    EXPECT_EQ(buffer->GetSubmittedState(), BufferStates{BufferState::Common});
}

TEST_F(RDGExecutionTest, GeneratorSizeFailurePreventsRecordAndStatePublication) {
    auto owner = GpuBuffer::Create(*Device, {.Size = 16}).Unwrap();
    Setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportPersistentOwned(owner);
        graph.UploadBuffer(dst, 0, RDGUploadSource::Generated(16, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{17}; }));
        graph.MarkOutput(dst);
    };
    ExpectSuccess = false;
    Run();
    EXPECT_EQ(Trace.Copies, 0u);
    EXPECT_EQ(owner->GetSubmittedState(), BufferStates{BufferState::Common});
}

TEST_F(RDGExecutionTest, FailedRecordingDoesNotPublishPersistentTextureState) {
    Device->EnableTextures = true;
    Device->Capabilities.Limits.MaxTexture2DDimension = 4096;
    Device->Capabilities.Limits.MaxTextureArrayLayers = 2048;
    auto texture = GpuTexture::Create(*Device, {.Width = 2, .Height = 2, .Format = TextureFormat::RGBA8_UNORM}).Unwrap();
    Setup = [&](RDGBuilder& graph) {
        const auto image = graph.ImportPersistentOwned(texture);
        graph.AddCopyPass("failed writer", image, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { return false; }).WriteTexture(image);
        graph.MarkOutput(image);
    };
    ExpectSuccess = false;
    Run();
    EXPECT_TRUE(Prepared);
    EXPECT_FALSE(Recorded);
    EXPECT_EQ(texture->GetSubmittedState(), TextureState::Undefined);
}

TEST(RDGPersistentState, AbandonedRecordingKeepsCreationStateUntilLaterSubmission) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    device->EnableTextures = true;
    device->Capabilities.Limits.MaxTexture2DDimension = 4096;
    device->Capabilities.Limits.MaxTextureArrayLayers = 2048;
    DeviceContext context{device, &device->Queue};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device, 64};
    DynamicBufferArena uploads{*device, 64};
    auto texture = GpuTexture::Create(*device, {.Width = 2, .Height = 2, .Format = TextureFormat::RGBA8_UNORM}).Unwrap();
    auto scheduler = FrameScheduler::Create(context, make_unique<CallbackPipeline>(), 1).Unwrap();
    for (bool submit : {false, true}) {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto image = graph.ImportPersistentOwned(texture);
        graph.AddCopyPass("initialize", image, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(image);
        graph.MarkOutput(image);
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        EXPECT_EQ(texture->GetSubmittedState(), TextureState::Undefined);
        auto* command = slot.AcquireCommandBuffer().Unwrap();
        command->Begin();
        ASSERT_TRUE(compiled->Record(*command));
        command->End();
        EXPECT_EQ(texture->GetSubmittedState(), TextureState::Undefined);
        if (submit) {
            device->Queue.Submit({.CmdBuffers = std::span{&command, 1}});
            compiled->CommitSubmittedStates();
        }
        EXPECT_EQ(texture->GetSubmittedState(), submit ? TextureState::ShaderRead : TextureState::Undefined);
        scheduler->WaitIdle();
    }
}

TEST(RDGTransientPool, OnlySubmittedGraphsPublishPoolAndPageStates) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device, 64};
    DynamicBufferArena uploads{*device, 64};
    auto scheduler = FrameScheduler::Create(context, make_unique<CallbackPipeline>(), 1).Unwrap();
    const BufferDescriptor desc{.Size = 4, .Usage = BufferUse::CopyDestination};
    const array<byte, 4> bytes{byte{42}};
    for (bool submit : {false, true}) {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto dst = graph.CreateBuffer({desc.Size, desc.Usage, desc.Hints});
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        auto command = slot.AcquireCommandBuffer().Unwrap();
        command->Begin();
        ASSERT_TRUE(compiled->Record(*command));
        command->End();
        if (submit) {
            device->Queue.Submit({.CmdBuffers = std::span{&command, 1}});
            compiled->CommitSubmittedStates();
        }
        scheduler->WaitIdle();
        pool.BeginFrame();
        EXPECT_EQ(pool.AcquireBuffer(desc).LastState, submit ? BufferState::CopyDestination : BufferState::Undefined);
        vector<ResourceBarrierDescriptor> barriers;
        staging.AppendReadBarriers(barriers);
        uploads.AppendReadBarriers(barriers);
        ASSERT_FALSE(barriers.empty());
        EXPECT_EQ(std::get<BarrierBufferDescriptor>(barriers[0]).Before, submit ? BufferState::CopySource : BufferState::HostWrite);
    }
}

TEST_F(RDGExecutionTest, FailedWriterSkipsPassPrepareAndRecord) {
    Setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{16, BufferUse::CopySource},
                                               RDGUploadSource::Generated(16, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { return false; }));
        graph.AddCopyPass("must not run", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { ADD_FAILURE(); return true; }, +[](uint32_t&, RDGPrepareContext&) noexcept { ADD_FAILURE(); return true; }).ReadBuffer(buffer).NeverCull();
    };
    ExpectSuccess = false;
    Run();
    EXPECT_FALSE(Prepared);
    EXPECT_FALSE(Recorded);
    EXPECT_EQ(Trace.Copies, 0u);
}

TEST(RDG, EmptyUploadDoesNotInitializeFixedBuffer) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto target = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 16, .Usage = BufferUse::CopyDestination | BufferUse::CopySource});
    EXPECT_FALSE(graph.UploadBuffer(target, 0, RDGUploadSource::BorrowedBytes({})).IsValid());
    graph.AddCopyPass("read", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).ReadBuffer(target).NeverCull();
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, AllViewsExistBeforePassBindingPreparation) {
    Setup = [&](RDGBuilder& graph) {
        for (uint32_t i = 0; i < 2; ++i) {
            const auto color = graph.CreateTexture(ColorDescriptor());
            graph.AddRasterPass("prepared views", &Trace, +[](Probe* const&, RDGRasterPassContext&) noexcept { return true; }, +[](Probe*& trace, RDGPrepareContext&) noexcept {
                    EXPECT_EQ(trace->Views.size(), 2u);
                    return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
        }
    };
    Run();
}

TEST(RDG, FrameResetReleasesOwnersAfterAbandonedFailedAndCulledGraphs) {
    Probe trace;
    ProbeDevice device{trace};
    auto gpuOwner = GpuBuffer::Create(device, {.Size = 4}).Unwrap();
    HeapMemoryResource heap;
    ContainerProbe upstream{heap};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1, &upstream).Unwrap();
    for (uint32_t mode = 0; mode < 3; ++mode) {
        auto passOwner = make_shared<uint32_t>(1);
        auto sourceOwner = make_shared<uint32_t>(2);
        weak_ptr<uint32_t> passLifetime = passOwner, sourceLifetime = sourceOwner;
        {
            RDGBuilder graph{scheduler->BeginFrame()};
            graph.AddCopyPass("culled owner", std::move(passOwner), +[](const shared_ptr<uint32_t>&, RDGCopyPassContext&) noexcept { return true; });
            const auto target = graph.ImportPersistentOwned(gpuOwner);
            graph.UploadBuffer(target, 0, RDGUploadSource::Generated(4, std::move(sourceOwner), +[](const shared_ptr<uint32_t>&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }));
            if (mode == 1) {
                graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 0});
                EXPECT_FALSE(graph.Compile());
            } else if (mode == 2) {
                EXPECT_TRUE(graph.Compile());
            }
        }
        EXPECT_FALSE(passLifetime.expired());
        EXPECT_FALSE(sourceLifetime.expired());
        EXPECT_EQ(gpuOwner->UseCount(), 2u);
        EXPECT_GT(upstream.LiveBytes, 0u);
        scheduler->WaitIdle();
        EXPECT_TRUE(passLifetime.expired());
        EXPECT_TRUE(sourceLifetime.expired());
        EXPECT_EQ(gpuOwner->UseCount(), 1u);
    }
    RDGBuilder graph{scheduler->BeginFrame()};
    EXPECT_TRUE(graph.Compile());
    scheduler.reset();
    EXPECT_EQ(upstream.LiveBytes, 0u);
}

TEST_F(RDGExecutionTest, ReusedSlotDoesNotRetainPreviousGraphWork) {
    const array<byte, 4> bytes{byte{42}};
    uint32_t expectedCopies = 0;
    for (uint32_t count : {1024u, 3u, 0u, 4096u, 1u}) {
        Setup = [&](RDGBuilder& graph) {
            graph.AddCopyPass("frame marker", &Trace, +[](Probe* const& trace, RDGCopyPassContext&) noexcept {
                trace->Executed.emplace_back("marker");
                return true;
            }).NeverCull();
            for (uint32_t i = 0; i < count; ++i) {
                const auto target = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 4, .Usage = BufferUse::CopyDestination});
                auto source = i % 2 ? RDGUploadSource::SnapshotBytes(bytes) : RDGUploadSource::BorrowedBytes(bytes);
                graph.UploadBuffer(target, 0, std::move(source));
                graph.MarkOutput(target);
            }
        };
        Run();
        expectedCopies += count;
        EXPECT_EQ(Trace.Copies, expectedCopies);
    }
    EXPECT_EQ(Trace.Executed, (vector<string>{"marker", "marker", "marker", "marker", "marker"}));
}

TEST_F(RDGExecutionTest, GeneratedContextMovesAndIsDestroyedAfterPrepareExactlyOnce) {
    class Context {
    public:
        explicit Context(uint32_t& destroyed) noexcept : Destroyed(destroyed) {}
        ~Context() noexcept { ++Destroyed; }
        uint32_t& Destroyed;
        uint32_t Value{42};
    };
    uint32_t destroyed = 0;
    ByteBuffer target{{.Size = sizeof(uint32_t), .Usage = BufferUse::CopyDestination}, Trace};
    auto context = make_unique<Context>(destroyed);
    auto source = RDGUploadSource::Generated(sizeof(uint32_t), std::move(context),
                                            +[](const unique_ptr<Context>& value, RDGUploadWriteContext& output) noexcept {
                                                std::memcpy(output.Bytes.data(), &value->Value, sizeof(value->Value));
                                                return true;
                                            },
                                            +[](unique_ptr<Context>& value, RDGUploadPrepareContext&) noexcept {
                                                ++value->Value;
                                                return uint64_t{sizeof(value->Value)};
                                            });
    EXPECT_FALSE(context);
    RDGUploadSource moved;
    moved = std::move(source);
    Setup = [&](RDGBuilder& graph) {
        const auto destination = graph.ImportBuffer(&target, BufferState::Common);
        graph.UploadBuffer(destination, 0, std::move(moved));
        graph.MarkOutput(destination);
    };
    AfterCompile = [&] { EXPECT_EQ(destroyed, 0u); };
    AfterPrepare = [&] { EXPECT_EQ(destroyed, 1u); };
    Run();
    uint32_t actual = 0;
    std::memcpy(&actual, target.Bytes.data(), sizeof(actual));
    EXPECT_EQ(actual, 43u);
    Scheduler->WaitIdle();
    source.ReleaseSource();
    moved.ReleaseSource();
    EXPECT_EQ(destroyed, 1u);
}

TEST_F(RDGExecutionTest, AttachmentSliceOverloadsConfigureSingleMipColorDepthAndClears) {
    constexpr RDGAttachmentSlice slice{.MipLevel = 1, .BaseArrayLayer = 1, .ArrayLayerCount = 1};
    EXPECT_EQ(slice.ToSubresourceRange(), (SubresourceRange{1, 1, 1, 1}));

    TextureDescriptor colorDesc = ColorDescriptor();
    colorDesc.Dim = TextureDimension::Dim2DArray;
    colorDesc.Width = 8;
    colorDesc.Height = 8;
    colorDesc.DepthOrArraySize = 2;
    colorDesc.MipLevels = 2;
    TextureDescriptor depthDesc = colorDesc;
    depthDesc.Format = TextureFormat::D32_FLOAT;
    depthDesc.Usage = TextureUse::DepthStencilWrite | TextureUse::DepthStencilRead;

    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(colorDesc);
        const auto depth = graph.CreateTexture(depthDesc);
        EXPECT_TRUE(graph.AddClearColor(color, {{1, 0, 0, 1}}, slice, Rect{0, 0, 4, 4}).IsValid());
        EXPECT_TRUE(graph.AddClearDepthStencil(depth, {1.0f, 0}, slice, true, false, Rect{0, 0, 4, 4}).IsValid());
        graph.AddRasterPass("slice raster", uint32_t{0}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; })
            .WriteColor(0, color, LoadAction::Load, StoreAction::Store, {}, slice)
            .SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Load, StoreAction::Store, LoadAction::DontCare, StoreAction::Discard, {}, slice)
            .NeverCull();
    };
    Run();
    ASSERT_FALSE(Trace.RasterScopes.empty());
    const auto& scope = Trace.RasterScopes.back();
    ASSERT_EQ(scope.Colors.size(), 1u);
    EXPECT_EQ(scope.Colors[0].View->GetDesc().Range.BaseMipLevel, 1u);
    EXPECT_EQ(scope.Colors[0].View->GetDesc().Range.MipLevelCount, 1u);
    EXPECT_EQ(scope.Colors[0].View->GetDesc().Range.BaseArrayLayer, 1u);
    EXPECT_EQ(scope.Colors[0].View->GetDesc().Range.ArrayLayerCount, 1u);
    ASSERT_TRUE(scope.Depth);
    EXPECT_EQ(scope.Depth->View->GetDesc().Range.BaseMipLevel, 1u);
    EXPECT_EQ(scope.Depth->View->GetDesc().Range.MipLevelCount, 1u);
    EXPECT_EQ(scope.Depth->View->GetDesc().Range.BaseArrayLayer, 1u);
    EXPECT_EQ(scope.Depth->View->GetDesc().Range.ArrayLayerCount, 1u);
}

TEST(RDG, DefaultBuilderInheritsDeviceMaxBufferSizeConstraint) {
    FakeGpu gpu;
    gpu.Device->Capabilities.Limits.MaxBufferSize = 1024;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    const auto compileWithSize = [&](bool explicitConstraints, uint64_t size) {
        auto& slot = scheduler->BeginFrame();
        bool ok = false;
        if (explicitConstraints) {
            RDGBuilder graph{slot, gpu.Context.GetRDGConstraints()};
            const auto buf = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = size, .Usage = BufferUse::CopyDestination | BufferUse::CopySource});
            graph.AddCopyPass("write", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).WriteBuffer(buf);
            graph.MarkOutput(buf);
            ok = graph.Compile().HasValue();
        } else {
            RDGBuilder graph{slot};
            const auto buf = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = size, .Usage = BufferUse::CopyDestination | BufferUse::CopySource});
            graph.AddCopyPass("write", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).WriteBuffer(buf);
            graph.MarkOutput(buf);
            ok = graph.Compile().HasValue();
        }
        scheduler->WaitIdle();
        return ok;
    };
    EXPECT_TRUE(compileWithSize(false, 1024));
    EXPECT_TRUE(compileWithSize(true, 1024));
    EXPECT_FALSE(compileWithSize(false, 1025));
    EXPECT_FALSE(compileWithSize(true, 1025));
}

TEST_F(RDGExecutionTest, DynamicIndirectBufferAlignsToFourBytesAfterOneByteVertexSlice) {
    Device->Capabilities.Limits.BufferCopyOffsetAlignment = 1;
    const array<byte, 1> vertexByte{byte{0x11}};
    const array<byte, sizeof(DrawIndexedIndirectArguments)> indirectBytes{};
    RDGBufferSlice vertexSlice{}, indirectSlice{};
    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto vertexBuf = graph.CreateDynamicBuffer(
            RDGDynamicBufferDescriptor{.MaxSize = vertexByte.size(), .Usage = BufferUse::Vertex, .Alignment = 1},
            RDGUploadSource::BorrowedBytes(vertexByte));
        const auto indirectBuf = graph.CreateDynamicBuffer(
            RDGDynamicBufferDescriptor{.MaxSize = indirectBytes.size(), .Usage = BufferUse::Indirect, .Alignment = 1},
            RDGUploadSource::BorrowedBytes(indirectBytes));
        struct Capture {
            RDGBufferHandle Vertex;
            RDGBufferHandle Indirect;
            RDGBufferSlice* OutVertex;
            RDGBufferSlice* OutIndirect;
        };
        graph.AddRasterPass("indirect align", Capture{vertexBuf, indirectBuf, &vertexSlice, &indirectSlice},
                            +[](const Capture& cap, RDGRasterPassContext& ctx) noexcept {
                                *cap.OutVertex = ctx.ResolveBuffer(cap.Vertex);
                                *cap.OutIndirect = ctx.ResolveBuffer(cap.Indirect);
                                return true;
                            })
            .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
            .ReadBuffer(vertexBuf, BufferState::Vertex)
            .ReadBuffer(indirectBuf, BufferState::Indirect)
            .NeverCull();
    };
    Run();
    ASSERT_TRUE(vertexSlice.Buffer && indirectSlice.Buffer);
    EXPECT_EQ(vertexSlice.Buffer.Get(), indirectSlice.Buffer.Get());
    EXPECT_EQ(vertexSlice.Offset, 0u);
    EXPECT_EQ(vertexSlice.Size, 1u);
    EXPECT_EQ(indirectSlice.Offset, 4u);
    EXPECT_EQ(indirectSlice.Size, sizeof(DrawIndexedIndirectArguments));
}

TEST(RDG, SteadyStatePassesAndInlineGeneratorUseZeroUpstreamAllocationsAndReturnOverflow) {
    HeapMemoryResource heap;
    ContainerProbe probe{heap};
    FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->EnableTextures = true;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1, &probe).Unwrap();
    const string longRasterName(48, 'R');
    const string longComputeName(48, 'C');
    const string longCopyName(48, 'P');

    const auto buildSmallFrame = [&](FrameSlot& slot) {
        RDGBuilder graph{slot};
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto buf = graph.CreateDynamicBuffer(
            RDGDynamicBufferDescriptor{.MaxSize = 16, .Usage = BufferUse::CBuffer},
            RDGUploadSource::Generated(16, uint64_t{0x12345678ULL},
                                       +[](const uint64_t& value, RDGUploadWriteContext& ctx) noexcept {
                                           std::memcpy(ctx.Bytes.data(), &value, sizeof(value));
                                           return true;
                                       }));
        graph.AddRasterPass(longRasterName, uint32_t{1}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; })
            .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
            .ReadBuffer(buf, BufferState::CBuffer)
            .NeverCull();
        graph.AddComputePass(longComputeName, uint32_t{2}, +[](const uint32_t&, RDGComputePassContext&) noexcept { return true; })
            .ReadBuffer(buf, BufferState::CBuffer)
            .NeverCull();
        graph.AddCopyPass(longCopyName, uint32_t{3}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; })
            .NeverCull();
        ASSERT_TRUE(graph.Compile());
    };

    // Warmup settles the retained 128 KiB monotonic initial block and scratch pool chunks.
    for (uint32_t warm = 0; warm < 4; ++warm) {
        buildSmallFrame(scheduler->BeginFrame());
        scheduler->WaitIdle();
    }
    const auto retainedBytes = probe.LiveBytes;
    const auto warmedAllocations = probe.Allocations;
    ASSERT_GT(retainedBytes, 0u);

    // Steady-state frames within 128 KiB initial block: 0 upstream allocations.
    for (uint32_t frame = 0; frame < 3; ++frame) {
        buildSmallFrame(scheduler->BeginFrame());
        EXPECT_EQ(probe.Allocations, warmedAllocations);
        scheduler->WaitIdle();
        EXPECT_EQ(probe.LiveBytes, retainedBytes);
    }

    // Overflow multi-pass large graph (> 128 KiB): settle scratch pool once, then verify overflow blocks are returned on ResetFrameData().
    const auto buildLargeFrame = [&](FrameSlot& slot) {
        RDGBuilder graph{slot};
        const string extraLongName(2048, 'X');
        for (uint32_t i = 0; i < 128; ++i) {
            graph.AddCopyPass(extraLongName, i, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).NeverCull();
        }
        ASSERT_TRUE(graph.Compile());
    };
    for (uint32_t warm = 0; warm < 4; ++warm) {
        buildLargeFrame(scheduler->BeginFrame());
        scheduler->WaitIdle();
    }
    const auto largeRetainedBytes = probe.LiveBytes;
    {
        buildLargeFrame(scheduler->BeginFrame());
        EXPECT_GT(probe.LiveBytes, largeRetainedBytes);
    }
    scheduler->WaitIdle();
    EXPECT_EQ(probe.LiveBytes, largeRetainedBytes);
    scheduler.reset();
    EXPECT_EQ(probe.LiveBytes, 0u);
}

TEST(RDG, PassCallbackDestroysCapturedOwnerIfRegistrationAllocationFails) {
    HeapMemoryResource heap;
    ContainerProbe probe{heap};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1, &probe).Unwrap();
    struct TrackedOwner {
        uint32_t* Destroyed{nullptr};
        unique_ptr<int> Payload;
        TrackedOwner(uint32_t& destroyed, int value) : Destroyed(&destroyed), Payload(make_unique<int>(value)) {}
        TrackedOwner(TrackedOwner&& other) noexcept
            : Destroyed(std::exchange(other.Destroyed, nullptr)), Payload(std::move(other.Payload)) {}
        TrackedOwner& operator=(TrackedOwner&&) = delete;
        ~TrackedOwner() noexcept {
            if (Destroyed) ++(*Destroyed);
        }
    };

    auto& slot = scheduler->BeginFrame();
    RDGBuilder graph{slot};
    // Callback (~24B) fits inside the 128 KiB initial block; 256 KiB pass name forces upstream PMR allocation failure.
    const string hugeName(256 * 1024, 'N');
    probe.Fail = true;
    uint32_t rasterDestroyed = 0;
    EXPECT_THROW(graph.AddRasterPass(hugeName, TrackedOwner{rasterDestroyed, 1},
                                     +[](const TrackedOwner&, RDGRasterPassContext&) noexcept { return true; }),
                 std::bad_function_call);
    EXPECT_EQ(rasterDestroyed, 1u);

    uint32_t computeDestroyed = 0;
    EXPECT_THROW(graph.AddComputePass(hugeName, TrackedOwner{computeDestroyed, 2},
                                      +[](const TrackedOwner&, RDGComputePassContext&) noexcept { return true; }),
                 std::bad_function_call);
    EXPECT_EQ(computeDestroyed, 1u);

    uint32_t copyDestroyed = 0;
    EXPECT_THROW(graph.AddCopyPass(hugeName, TrackedOwner{copyDestroyed, 3},
                                   +[](const TrackedOwner&, RDGCopyPassContext&) noexcept { return true; }),
                 std::bad_function_call);
    EXPECT_EQ(copyDestroyed, 1u);

    probe.Fail = false;
    scheduler->WaitIdle();
}

TEST_F(RDGExecutionTest, GeneratedSourceSupportsSboFallbackAndDestroysExactlyOnce) {
    static_assert(std::is_nothrow_move_constructible_v<RDGUploadSource>);
    static_assert(std::is_nothrow_move_assignable_v<RDGUploadSource>);

    // 1. Large (> 64 B) context falls back to heap.
    struct LargeContext {
        array<uint32_t, 20> Values{};
        uint32_t* Destroyed{nullptr};
        LargeContext(uint32_t tag, uint32_t& destroyed) noexcept : Destroyed(&destroyed) { Values[0] = tag; }
        LargeContext(LargeContext&& other) noexcept : Values(other.Values), Destroyed(std::exchange(other.Destroyed, nullptr)) {}
        LargeContext& operator=(LargeContext&&) = delete;
        ~LargeContext() noexcept {
            if (Destroyed) ++(*Destroyed);
        }
    };
    // 2. Over-aligned (alignas(64)) context falls back to heap and preserves 64B alignment.
    struct alignas(64) OverAlignedContext {
        uint32_t Value{0};
        uint32_t* Destroyed{nullptr};
        OverAlignedContext(uint32_t value, uint32_t& destroyed) noexcept : Value(value), Destroyed(&destroyed) {}
        OverAlignedContext(OverAlignedContext&& other) noexcept : Value(other.Value), Destroyed(std::exchange(other.Destroyed, nullptr)) {}
        OverAlignedContext& operator=(OverAlignedContext&&) = delete;
        ~OverAlignedContext() noexcept {
            if (Destroyed) ++(*Destroyed);
        }
    };
    // 3. Potentially-throwing move context falls back to heap while RDGUploadSource remains nothrow movable.
    struct ThrowingMoveContext {
        uint32_t Value{0};
        uint32_t* Destroyed{nullptr};
        ThrowingMoveContext(uint32_t value, uint32_t& destroyed) noexcept : Value(value), Destroyed(&destroyed) {}
        ThrowingMoveContext(ThrowingMoveContext&& other) noexcept(false) : Value(other.Value), Destroyed(std::exchange(other.Destroyed, nullptr)) {}
        ThrowingMoveContext& operator=(ThrowingMoveContext&&) = delete;
        ~ThrowingMoveContext() noexcept {
            if (Destroyed) ++(*Destroyed);
        }
    };
    // 4. Inline SBO context (<= 64 B total, standard alignment, nothrow move) with unique_ptr & destroy count.
    struct InlineContext {
        unique_ptr<uint32_t> Value;
        uint32_t* Destroyed{nullptr};
        InlineContext(uint32_t value, uint32_t& destroyed) : Value(make_unique<uint32_t>(value)), Destroyed(&destroyed) {}
        InlineContext(InlineContext&& other) noexcept : Value(std::move(other.Value)), Destroyed(std::exchange(other.Destroyed, nullptr)) {}
        InlineContext& operator=(InlineContext&&) = delete;
        ~InlineContext() noexcept {
            if (Destroyed) ++(*Destroyed);
        }
    };

    uint32_t largeDestroyed = 0, alignedDestroyed = 0, throwingDestroyed = 0, inlineDestroyed = 0, failedInlineDestroyed = 0;
    bool alignedAddressOk = false;
    ByteBuffer largeTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};
    ByteBuffer alignedTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};
    ByteBuffer throwingTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};
    ByteBuffer inlineTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, Trace};

    auto largeSrc = RDGUploadSource::Generated(4, LargeContext{101u, largeDestroyed}, +[](const LargeContext& c, RDGUploadWriteContext& out) noexcept {
        std::memcpy(out.Bytes.data(), &c.Values[0], 4);
        return true;
    });
    auto alignedSrc = RDGUploadSource::Generated(4, OverAlignedContext{202u, alignedDestroyed}, +[](const OverAlignedContext& c, RDGUploadWriteContext& out) noexcept {
        std::memcpy(out.Bytes.data(), &c.Value, 4);
        return (reinterpret_cast<uintptr_t>(&c) % 64) == 0;
    });
    auto throwingSrc = RDGUploadSource::Generated(4, ThrowingMoveContext{303u, throwingDestroyed}, +[](const ThrowingMoveContext& c, RDGUploadWriteContext& out) noexcept {
        std::memcpy(out.Bytes.data(), &c.Value, 4);
        return true;
    });
    auto inlineSrc = RDGUploadSource::Generated(4, InlineContext{404u, inlineDestroyed}, +[](const InlineContext& c, RDGUploadWriteContext& out) noexcept {
        std::memcpy(out.Bytes.data(), c.Value.get(), 4);
        return true;
    });

    // Exercise both move constructor and move assignment before upload.
    RDGUploadSource movedLarge{std::move(largeSrc)};
    RDGUploadSource movedAligned;
    movedAligned = std::move(alignedSrc);
    RDGUploadSource movedThrowing{std::move(throwingSrc)};
    RDGUploadSource movedInline;
    movedInline = std::move(inlineSrc);

    Setup = [&](RDGBuilder& graph) {
        const auto d0 = graph.ImportBuffer(&largeTarget, BufferState::Common);
        const auto d1 = graph.ImportBuffer(&alignedTarget, BufferState::Common);
        const auto d2 = graph.ImportBuffer(&throwingTarget, BufferState::Common);
        const auto d3 = graph.ImportBuffer(&inlineTarget, BufferState::Common);
        graph.UploadBuffer(d0, 0, std::move(movedLarge));
        graph.UploadBuffer(d1, 0, std::move(movedAligned));
        graph.UploadBuffer(d2, 0, std::move(movedThrowing));
        graph.UploadBuffer(d3, 0, std::move(movedInline));
        graph.MarkOutput(d0);
        graph.MarkOutput(d1);
        graph.MarkOutput(d2);
        graph.MarkOutput(d3);
    };
    Run();
    alignedAddressOk = Prepared;
    EXPECT_TRUE(alignedAddressOk);
    uint32_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
    std::memcpy(&v0, largeTarget.Bytes.data(), 4);
    std::memcpy(&v1, alignedTarget.Bytes.data(), 4);
    std::memcpy(&v2, throwingTarget.Bytes.data(), 4);
    std::memcpy(&v3, inlineTarget.Bytes.data(), 4);
    EXPECT_EQ(v0, 101u);
    EXPECT_EQ(v1, 202u);
    EXPECT_EQ(v2, 303u);
    EXPECT_EQ(v3, 404u);
    EXPECT_EQ(largeDestroyed, 1u);
    EXPECT_EQ(alignedDestroyed, 1u);
    EXPECT_EQ(throwingDestroyed, 1u);
    EXPECT_EQ(inlineDestroyed, 1u);

    // Inline generator destroyed on failed compile / slot reset exactly once.
    {
        auto& slot = Scheduler->BeginFrame();
        RDGBuilder badGraph{slot};
        const auto target = badGraph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 4, .Usage = BufferUse::CopyDestination});
        badGraph.UploadBuffer(target, 0, RDGUploadSource::Generated(4, InlineContext{505u, failedInlineDestroyed}, +[](const InlineContext&, RDGUploadWriteContext&) noexcept { return true; }));
        badGraph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 0});
        EXPECT_FALSE(badGraph.Compile());
        EXPECT_EQ(failedInlineDestroyed, 0u);
    }
    Scheduler->WaitIdle();
    EXPECT_EQ(failedInlineDestroyed, 1u);
}

TEST_F(RDGExecutionTest, DefaultShaderReadViewMatchesMultiMipDefaultViewWhileUavAndAttachmentsStaySingleMip) {
    Device->EnableTextures = true;
    Device->Capabilities.Limits.MaxTexture2DDimension = 4096;
    Device->Capabilities.Limits.MaxTextureArrayLayers = 2048;
    auto persistentColor = GpuTexture::Create(*Device, {.Dim = TextureDimension::Dim2D,
                                                        .Width = 16,
                                                        .Height = 16,
                                                        .ArrayLayers = 1,
                                                        .MipLevels = 4,
                                                        .Format = TextureFormat::RGBA8_UNORM,
                                                        .Usage = TextureUse::Resource | TextureUse::RenderTarget | TextureUse::UnorderedAccess})
                               .Unwrap();
    auto persistentDepth = GpuTexture::Create(*Device, {.Dim = TextureDimension::Dim2D,
                                                        .Width = 16,
                                                        .Height = 16,
                                                        .ArrayLayers = 1,
                                                        .MipLevels = 4,
                                                        .Format = TextureFormat::D32_FLOAT,
                                                        .Usage = TextureUse::DepthStencilWrite | TextureUse::DepthStencilRead})
                               .Unwrap();
    Nullable<TextureView*> sampledView{nullptr};
    Nullable<TextureView*> uavView{nullptr};
    Nullable<TextureView*> rtView{nullptr};
    Nullable<TextureView*> dsView{nullptr};

    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportPersistentBorrowed(*persistentColor);
        const auto depth = graph.ImportPersistentBorrowed(*persistentDepth);
        struct RasterCap {
            RDGTextureHandle Color;
            RDGTextureHandle Depth;
            Nullable<TextureView*>* RtView;
            Nullable<TextureView*>* DsView;
        };
        graph.AddRasterPass("raster default views", RasterCap{color, depth, &rtView, &dsView},
                            +[](const RasterCap& cap, RDGRasterPassContext& ctx) noexcept {
                                *cap.RtView = ctx.ResolveView(cap.Color, TextureViewUsage::RenderTarget);
                                *cap.DsView = ctx.ResolveView(cap.Depth, TextureViewUsage::DepthWrite);
                                return true;
                            })
            .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
            .SetDepthStencil(depth, TextureState::DepthWrite, LoadAction::Clear, StoreAction::Store);
        struct ComputeCap {
            RDGTextureHandle Color;
            Nullable<TextureView*>* UavView;
        };
        graph.AddComputePass("compute uav default view", ComputeCap{color, &uavView},
                             +[](const ComputeCap& cap, RDGComputePassContext& ctx) noexcept {
                                 *cap.UavView = ctx.ResolveView(cap.Color, TextureViewUsage::UnorderedAccess);
                                 return true;
                             })
            .WriteTexture(color, TextureState::UnorderedAccess);
        struct SampleCap {
            RDGTextureHandle Color;
            Nullable<TextureView*>* SampledView;
        };
        graph.AddComputePass("compute shader read default view", SampleCap{color, &sampledView},
                             +[](const SampleCap& cap, RDGComputePassContext& ctx) noexcept {
                                 *cap.SampledView = ctx.ResolveView(cap.Color, TextureViewUsage::Resource);
                                 return true;
                             })
            .ReadTexture(color, TextureState::ShaderRead)
            .NeverCull();
        graph.MarkOutput(color);
        graph.MarkOutput(depth);
    };
    Run();
    ASSERT_TRUE(sampledView);
    EXPECT_EQ(sampledView.Get(), persistentColor->GetDefaultView().Get());
    EXPECT_EQ(sampledView->GetDesc().Range.MipLevelCount, 4u);
    ASSERT_TRUE(uavView);
    EXPECT_EQ(uavView->GetDesc().Range.MipLevelCount, 1u);
    ASSERT_TRUE(rtView);
    EXPECT_EQ(rtView->GetDesc().Range.BaseMipLevel, 0u);
    EXPECT_EQ(rtView->GetDesc().Range.MipLevelCount, 1u);
    ASSERT_TRUE(dsView);
    EXPECT_EQ(dsView->GetDesc().Range.BaseMipLevel, 0u);
    EXPECT_EQ(dsView->GetDesc().Range.MipLevelCount, 1u);
}

TEST(RDGTransientPool, EvictsUnusedResourcesAndViewsAfterEightFramesAndBucketsBuffersWithFallback) {
    class PoolProbeDevice final : public FakeDevice {
    public:
        PoolProbeDevice() {
            EnableHostBuffers = true;
            EnableTextures = true;
        }
        Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override {
            CreatedBufferSizes.push_back(desc.Size);
            if (RejectSizeAbove != 0 && desc.Size > RejectSizeAbove) return nullptr;
            class TrackedBuffer final : public FakeBuffer {
            public:
                TrackedBuffer(const BufferDescriptor& d, uint32_t& liveCount) noexcept
                    : FakeBuffer(d.Size, d.Usage), _liveCount(liveCount) {
                    Desc = d;
                    ++_liveCount;
                }
                ~TrackedBuffer() noexcept override { --_liveCount; }

            private:
                uint32_t& _liveCount;
            };
            return make_unique<TrackedBuffer>(desc, LiveBuffers);
        }
        uint64_t RejectSizeAbove{0};
        uint32_t LiveBuffers{0};
        vector<uint64_t> CreatedBufferSizes;
    };

    PoolProbeDevice device;
    uint32_t destroyedTextures = 0, destroyedViews = 0;
    vector<string> destroyOrder;
    device.OnTextureDestroyed = [&] {
        ++destroyedTextures;
        destroyOrder.emplace_back("texture");
    };
    device.OnViewDestroyed = [&] {
        ++destroyedViews;
        destroyOrder.emplace_back("view");
    };

    RDGTransientResourcePool pool{device};
    // 1. Default FakeDevice has MaxBufferSize == 0 (unlimited): 200 B and 240 B reuse the same 256 B bucket.
    ASSERT_EQ(device.GetCapabilities().Limits.MaxBufferSize, 0u);
    pool.BeginFrame();
    const auto buf200 = pool.AcquireBuffer({.Size = 200, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::CopyDestination | BufferUse::Resource});
    ASSERT_TRUE(buf200.Buffer);
    EXPECT_EQ(buf200.Buffer->GetDesc().Size, 256u);
    const auto tex = pool.AcquireTexture(ColorDescriptor());
    ASSERT_TRUE(tex.Texture);
    const auto view = pool.AcquireTextureView({tex.Texture.Get(), TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget});
    ASSERT_TRUE(view);

    pool.BeginFrame();
    const auto buf240 = pool.AcquireBuffer({.Size = 240, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::CopyDestination | BufferUse::Resource});
    ASSERT_TRUE(buf240.Buffer);
    EXPECT_EQ(buf240.Buffer.Get(), buf200.Buffer.Get());
    // Texture was NOT re-acquired in this frame (1st unused frame).

    // 7 more BeginFrame() calls advance texture UnusedFrames to 7 (still alive on 8th unused frame).
    for (uint32_t f = 0; f < 7; ++f) {
        pool.BeginFrame();
        // Keep buf240 alive by re-acquiring it on frame 0 of loop? No, let buf240 also expire after its own 8 unused frames.
        if (f < 6) {
            EXPECT_EQ(destroyedTextures, 0u);
        }
    }
    // Wait: at frame 1 BeginFrame, texture Used->false (UnusedFrames=0).
    // After 7 more BeginFrames: UnusedFrames == 7 -> still alive!
    EXPECT_EQ(destroyedTextures, 0u);
    EXPECT_EQ(destroyedViews, 0u);
    // Next BeginFrame() hits UnusedFrames == 8 -> evicts texture (and erases its view first!).
    pool.BeginFrame();
    EXPECT_EQ(destroyedTextures, 1u);
    EXPECT_EQ(destroyedViews, 1u);
    ASSERT_EQ(destroyOrder.size(), 2u);
    EXPECT_EQ(destroyOrder[0], "view");
    EXPECT_EQ(destroyOrder[1], "texture");
    // Buffer was last acquired at frame 1 -> at frame 9 BeginFrame its UnusedFrames == 7, still alive; 1 more BeginFrame evicts it.
    EXPECT_EQ(device.LiveBuffers, 1u);
    pool.BeginFrame();
    EXPECT_EQ(device.LiveBuffers, 0u);

    // 2. Bucket creation failure fallback to exact requested size (513 MiB -> tries 1 GiB -> fails -> retries 513 MiB).
    constexpr uint64_t k513MiB = 513ULL * 1024 * 1024;
    constexpr uint64_t k514MiB = 514ULL * 1024 * 1024;
    device.RejectSizeAbove = k514MiB;
    device.CreatedBufferSizes.clear();
    pool.BeginFrame();
    const auto big = pool.AcquireBuffer({.Size = k513MiB, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::Resource});
    ASSERT_TRUE(big.Buffer);
    EXPECT_EQ(big.Buffer->GetDesc().Size, k513MiB);
    ASSERT_EQ(device.CreatedBufferSizes.size(), 2u);
    EXPECT_EQ(device.CreatedBufferSizes[0], 1024ULL * 1024 * 1024);
    EXPECT_EQ(device.CreatedBufferSizes[1], k513MiB);

    // Reuses exact 513 MiB buffer on next frame, but does NOT reuse it for 514 MiB request.
    pool.BeginFrame();
    const auto bigReuse = pool.AcquireBuffer({.Size = k513MiB, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::Resource});
    EXPECT_EQ(bigReuse.Buffer.Get(), big.Buffer.Get());
    pool.BeginFrame();
    const auto bigger = pool.AcquireBuffer({.Size = k514MiB, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::Resource});
    ASSERT_TRUE(bigger.Buffer);
    EXPECT_NE(bigger.Buffer.Get(), big.Buffer.Get());
    EXPECT_EQ(bigger.Buffer->GetDesc().Size, k514MiB);
}

TEST(RDG, IndirectGeneratorPrepareLayoutFailureStopsPrepareBeforeWrite) {
    struct ArgsGen {
        MeshPassId Pass{};
        uint64_t MaxBytes{0};
        uint32_t* WriteCalls{nullptr};
    };
    const MeshPassId passId{0};
    FakePipeline pipeline;
    FakeBuffer indices{128, BufferUse::Index};

    const auto runBadCase = [&](VisibleMeshDrawCommand badVisible) {
        Probe trace;
        auto device = make_shared<ProbeDevice>(trace);
        DeviceContext context{device, &device->Queue};
        auto scheduler = FrameScheduler::Create(context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGTransientResourcePool pool{*device};
        StagingBufferPool staging{*device, 256};
        DynamicBufferArena uploads{*device, 256};

        uint32_t writeCalls = 0;
        auto& slot = scheduler->BeginFrame();
        RDGBuilder graph{slot};
        const auto color = graph.CreateTexture(ColorDescriptor());
        const uint64_t maxBytes = sizeof(DrawIndexedIndirectArguments);
        const auto argsBuf = graph.CreateDynamicBuffer(
            RDGDynamicBufferDescriptor{.MaxSize = maxBytes, .Usage = BufferUse::Indirect},
            RDGUploadSource::Generated(
                maxBytes,
                ArgsGen{passId, maxBytes, &writeCalls},
                +[](const ArgsGen& data, RDGUploadWriteContext&) noexcept {
                    ++(*data.WriteCalls);
                    return true;
                },
                +[](ArgsGen& data, RDGUploadPrepareContext& ctx) noexcept -> uint64_t {
                    auto& list = ctx.GetPassDrawList(data.Pass);
                    list.IndirectDraws.Clear();
                    MeshPassIndirectDrawCounts counts{};
                    if (!CountMeshPassIndirectDraws(list.VisibleCommands, counts)) return data.MaxBytes + 1;
                    return uint64_t{counts.IndexedArgumentCount} * sizeof(DrawIndexedIndirectArguments);
                }));
        graph.AddRasterPass("mdi bad", uint32_t{0}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; })
            .UseMeshPass(passId)
            .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
            .ReadBuffer(argsBuf, BufferState::Indirect)
            .NeverCull();
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);

        slot.GetPassDrawList(passId).VisibleCommands.push_back(badVisible);
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        EXPECT_FALSE(compiled->Prepare(slot, pool, staging, uploads));
        EXPECT_EQ(writeCalls, 0u);
        scheduler->WaitIdle();
    };

    // 1. 默认构造空 CachedCommand。
    runBadCase(VisibleMeshDrawCommand{});

    // 2. ValidElementMask = 0b0101 但缺失 ExtraElements。
    MeshDrawCommand badMask{};
    badMask.Pipeline = &pipeline;
    badMask.IndexBuffer = {&indices, 0, 4};
    badMask.IndexCount = 3;
    badMask.ValidElementMask = 5;
    runBadCase(VisibleMeshDrawCommand{.CachedCommand = &badMask});
}

TEST(RDG, DeviceLevelIndirectFallbackSkipsIndirectBuffersWhenUnsupportedOrZeroMaxCount) {
    class FallbackPipeline final : public RenderGraphFramePipeline {
    public:
        FallbackPipeline(DeviceContext& device, const MeshDrawCommand& cmd)
            : RenderGraphFramePipeline(device, 1, 64), _command(cmd) {}
        void Wait(FrameSlot&) noexcept override {}

        uint32_t DirectDraws{0};
        uint32_t IndirectDraws{0};
        bool IndirectArgsCreated{false};

    private:
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void ExtractMeshPass(MeshPassId, FrameSlot&, MeshPassFrameDrawList& drawList) noexcept override {
            for (uint32_t i = 0; i < 4; ++i) {
                drawList.VisibleCommands.push_back({.SortKey = i, .CachedCommand = &_command, .FirstInstance = i, .InstanceCount = 1});
            }
        }
        void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
            const auto& caps = slot.GetDevice().GetCapabilities();
            const bool deviceCanDrawIndirect = caps.Features.IndirectDraw && caps.Limits.MaxDrawIndirectCount >= 1;
            const auto color = graph.CreateTexture(ColorDescriptor());
            if (!deviceCanDrawIndirect) {
                struct PassData {
                    FallbackPipeline* Self;
                };
                graph.AddRasterPass("direct fallback", PassData{this}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
                    const bool ok = SubmitMeshDrawCommands(ctx.GetEncoder(), ctx.GetVisibleCommands({0}));
                    auto& enc = static_cast<RecordingEncoder&>(ctx.GetEncoder());
                    data.Self->DirectDraws = static_cast<uint32_t>(enc.Draws.size());
                    data.Self->IndirectDraws = static_cast<uint32_t>(enc.IndexedIndirectDraws.size() + enc.IndirectDraws.size());
                    return ok;
                })
                    .UseMeshPass({0})
                    .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
                    .NeverCull();
            } else {
                IndirectArgsCreated = true;
                const uint64_t maxBytes = 4 * sizeof(DrawIndexedIndirectArguments);  // 80 B > MaxBufferSize=64
                const auto args = graph.CreateDynamicBuffer(
                    RDGDynamicBufferDescriptor{.MaxSize = maxBytes, .Usage = BufferUse::Indirect},
                    RDGUploadSource::Generated(maxBytes, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { return true; }));
                graph.AddRasterPass("indirect", uint32_t{0}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; })
                    .UseMeshPass({0})
                    .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
                    .ReadBuffer(args, BufferState::Indirect)
                    .NeverCull();
            }
        }
        bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }

        const MeshDrawCommand& _command;
    };

    FakePipeline pipelineObj;
    FakeBuffer indices{128, BufferUse::Index};
    MeshDrawCommand cmd{};
    cmd.Pipeline = &pipelineObj;
    cmd.IndexBuffer = {&indices, 0, 4};
    cmd.IndexCount = 3;

    for (const auto [indirectFeature, maxIndirectCount] : array{std::pair{false, 16u}, std::pair{true, 0u}}) {
        Probe trace;
        auto device = make_shared<ProbeDevice>(trace);
        device->Capabilities.Features.IndirectDraw = indirectFeature;
        device->Capabilities.Limits.MaxDrawIndirectCount = maxIndirectCount;
        device->Capabilities.Limits.MaxBufferSize = 64;
        DeviceContext context{device, &device->Queue};
        auto pipeOwner = make_unique<FallbackPipeline>(context, cmd);
        auto* pipe = pipeOwner.get();
        auto scheduler = FrameScheduler::Create(context, std::move(pipeOwner), 1).Unwrap();
        ASSERT_TRUE(scheduler->RunFrame());
        scheduler->WaitIdle();

        EXPECT_FALSE(pipe->IndirectArgsCreated);
        EXPECT_EQ(pipe->DirectDraws, 4u);
        EXPECT_EQ(pipe->IndirectDraws, 0u);
        for (const auto& alloc : trace.BufferAllocations) {
            EXPECT_FALSE(alloc.Usage.HasFlag(BufferUse::Indirect));
        }
    }
}

TEST(RDG, BatchLevelIndirectFallbackSplitsZeroAndNonZeroFirstInstanceBatches) {
    struct ArgsGen {
        MeshPassId Pass{};
        uint64_t MaxBytes{0};
    };
    class BatchFallbackPipeline final : public RenderGraphFramePipeline {
    public:
        BatchFallbackPipeline(DeviceContext& device, const MeshDrawCommand& cmd0, const MeshDrawCommand& cmd1)
            : RenderGraphFramePipeline(device, 1, 1024), _cmd0(cmd0), _cmd1(cmd1) {}
        void Wait(FrameSlot&) noexcept override {}

        uint32_t DirectDraws{0};
        uint32_t IndirectBatches{0};
        uint32_t IndirectDrawCount{0};

    private:
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void ExtractMeshPass(MeshPassId, FrameSlot&, MeshPassFrameDrawList& drawList) noexcept override {
            drawList.VisibleCommands.push_back({.SortKey = 0, .CachedCommand = &_cmd0, .FirstInstance = 0, .InstanceCount = 1});
            drawList.VisibleCommands.push_back({.SortKey = 1, .CachedCommand = &_cmd0, .FirstInstance = 0, .InstanceCount = 1});
            drawList.VisibleCommands.push_back({.SortKey = 2, .CachedCommand = &_cmd1, .FirstInstance = 1, .InstanceCount = 1});
        }
        void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
            const uint64_t maxBytes = 4 * sizeof(DrawIndexedIndirectArguments);
            const auto args = graph.CreateDynamicBuffer(
                RDGDynamicBufferDescriptor{.MaxSize = maxBytes, .Usage = BufferUse::Indirect},
                RDGUploadSource::Generated(
                    maxBytes,
                    ArgsGen{{0}, maxBytes},
                    +[](const ArgsGen&, RDGUploadWriteContext&) noexcept { return true; },
                    +[](ArgsGen& data, RDGUploadPrepareContext& ctx) noexcept -> uint64_t {
                        auto& list = ctx.GetPassDrawList(data.Pass);
                        list.IndirectDraws.Clear();
                        MeshPassIndirectDrawCounts counts{};
                        if (!CountMeshPassIndirectDraws(list.VisibleCommands, counts)) return data.MaxBytes + 1;
                        return uint64_t{counts.IndexedArgumentCount} * sizeof(DrawIndexedIndirectArguments);
                    }));
            const auto color = graph.CreateTexture(ColorDescriptor());
            struct PassData {
                BatchFallbackPipeline* Self;
                FrameSlot* Slot;
                RDGBufferHandle Args;
            };
            graph.AddRasterPass("batch fallback", PassData{this, &slot, args}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
                auto& list = data.Slot->GetPassDrawList({0});
                if (!BuildMeshPassIndirectDraws(list.VisibleCommands, list.IndirectDraws)) return false;
                const auto slice = ctx.ResolveBuffer(data.Args);
                const bool ok = SubmitMeshPassIndirectDraws(
                    ctx.GetEncoder(), list.VisibleCommands, list.IndirectDraws, slice, {}, data.Slot->GetDevice().GetCapabilities());
                auto& enc = static_cast<RecordingEncoder&>(ctx.GetEncoder());
                data.Self->DirectDraws = static_cast<uint32_t>(enc.Draws.size());
                data.Self->IndirectBatches = static_cast<uint32_t>(enc.IndexedIndirectDraws.size());
                for (const auto& draw : enc.IndexedIndirectDraws) data.Self->IndirectDrawCount += draw.Count;
                return ok;
            })
                .UseMeshPass({0})
                .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
                .ReadBuffer(args, BufferState::Indirect)
                .NeverCull();
        }
        bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }

        const MeshDrawCommand& _cmd0;
        const MeshDrawCommand& _cmd1;
    };

    FakePipeline pipelineObj;
    FakeBuffer indices{128, BufferUse::Index};
    MeshDrawCommand cmd0{};
    cmd0.Pipeline = &pipelineObj;
    cmd0.IndexBuffer = {&indices, 0, 4};
    cmd0.IndexCount = 3;
    cmd0.StencilReference = 0;

    MeshDrawCommand cmd1 = cmd0;
    cmd1.StencilReference = 1;

    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    device->Capabilities.Features.IndirectDraw = true;
    device->Capabilities.Features.IndirectFirstInstance = false;
    device->Capabilities.Limits.MaxDrawIndirectCount = 16;
    DeviceContext context{device, &device->Queue};
    auto pipeOwner = make_unique<BatchFallbackPipeline>(context, cmd0, cmd1);
    auto* pipe = pipeOwner.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeOwner), 1).Unwrap();
    ASSERT_TRUE(scheduler->RunFrame());
    scheduler->WaitIdle();

    EXPECT_EQ(pipe->IndirectBatches, 1u);
    EXPECT_EQ(pipe->IndirectDrawCount, 2u);
    EXPECT_EQ(pipe->DirectDraws, 1u);
}

TEST(RDG, AccessTableSlotBucketsDistinguishHighBitBufferFromTextureZeroAndRespectThresholds) {
    HeapMemoryResource heap;
    ContainerProbe probe{heap};
    std::pmr::monotonic_buffer_resource arena{&probe};
    radray::detail::RDGAccessTable table{&arena};

    // 直接构造含 (false, 0x80000000u) 与 (true, 0u) 的合成 RDGAccess 记录，验证无 32 位最高位别名冲突。
    auto [bufHighBit, inserted0] = table.FindOrEmplace({false, 0x80000000u, 101u, true, false, false});
    auto [texZero, inserted1] = table.FindOrEmplace({true, 0u, 202u, true, false, false});
    ASSERT_TRUE(inserted0 && inserted1);
    EXPECT_NE(bufHighBit, texZero);
    EXPECT_TRUE(table.AccessBuckets.empty());
    EXPECT_EQ(table.AccessBuckets.capacity(), 0u);

    // 填满线性阈值 16 项：保持 AccessBuckets 为空且容量为 0。
    for (uint32_t i = 0; i < 14; ++i) {
        auto [entry, inserted] = table.FindOrEmplace({false, 1000u + i, 300u + i, true, false, false});
        ASSERT_TRUE(inserted);
        ASSERT_NE(entry, nullptr);
    }
    ASSERT_EQ(table.Accesses.size(), 16u);
    EXPECT_TRUE(table.AccessBuckets.empty());
    EXPECT_EQ(table.AccessBuckets.capacity(), 0u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->State, 101u);
    EXPECT_EQ(table.Find(true, 0u)->State, 202u);

    // 跨过 16 -> 17 项建桶阈值：分配 64 桶，最高位缓冲与 0 号纹理依然完全独立。
    auto [entry17, inserted17] = table.FindOrEmplace({true, 1u, 401u, true, false, false});
    ASSERT_TRUE(inserted17);
    ASSERT_NE(entry17, nullptr);
    EXPECT_EQ(table.Accesses.size(), 17u);
    EXPECT_EQ(table.AccessBuckets.size(), 64u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->State, 101u);
    EXPECT_EQ(table.Find(true, 0u)->State, 202u);
    EXPECT_FALSE(table.Find(true, 0x80000000u));
    EXPECT_FALSE(table.Find(false, 0u));

    // 重复查找返回已有槽位且不插入。
    auto [dupHigh, dupInserted] = table.FindOrEmplace({false, 0x80000000u, 999u, false, true, true});
    EXPECT_FALSE(dupInserted);
    EXPECT_EQ(dupHigh->State, 101u);
    EXPECT_EQ(table.Accesses.size(), 17u);

    // 填至 32 项仍保持 64 桶（装载率 32/64 = 1/2）。
    for (uint32_t i = 0; i < 15; ++i) {
        auto [_, inserted] = table.FindOrEmplace({true, 100u + i, 500u + i, true, false, false});
        ASSERT_TRUE(inserted);
    }
    EXPECT_EQ(table.Accesses.size(), 32u);
    EXPECT_EQ(table.AccessBuckets.size(), 64u);

    // 跨过 32 -> 33 项首次扩桶重哈希（64 -> 128 桶），扩桶前后全部记录均可精确命中。
    auto [entry33, inserted33] = table.FindOrEmplace({false, 0x80000001u, 601u, true, false, false});
    ASSERT_TRUE(inserted33);
    ASSERT_NE(entry33, nullptr);
    EXPECT_EQ(table.Accesses.size(), 33u);
    EXPECT_EQ(table.AccessBuckets.size(), 128u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    ASSERT_TRUE(table.Find(false, 0x80000001u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->State, 101u);
    EXPECT_EQ(table.Find(true, 0u)->State, 202u);
    EXPECT_EQ(table.Find(false, 0x80000001u)->State, 601u);
    for (uint32_t i = 0; i < 14; ++i) {
        const auto found = table.Find(false, 1000u + i);
        ASSERT_TRUE(found);
        EXPECT_EQ(found->State, 300u + i);
    }
    for (uint32_t i = 0; i < 15; ++i) {
        const auto found = table.Find(true, 100u + i);
        ASSERT_TRUE(found);
        EXPECT_EQ(found->State, 500u + i);
    }
}

TEST_F(RDGExecutionTest, DensePassCrossesBucketBuildAndRehashThresholdsAndResolvesPreRehashResources) {
    constexpr uint32_t kBufferCount = 24;
    constexpr uint32_t kTextureCount = 24;
    vector<unique_ptr<ByteBuffer>> buffers;
    buffers.reserve(kBufferCount);
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        buffers.push_back(make_unique<ByteBuffer>(BufferDescriptor{.Size = 64, .Usage = BufferUse::Vertex | BufferUse::Resource}, Trace));
    }
    vector<unique_ptr<ProbeTexture>> textures;
    textures.reserve(kTextureCount);
    for (uint32_t i = 0; i < kTextureCount; ++i) {
        textures.push_back(make_unique<ProbeTexture>(ColorDescriptor()));
    }
    ProbeTexture undeclaredTex{ColorDescriptor()};

    uint32_t prepareResolved = 0;
    uint32_t recordResolved = 0;
    bool undeclaredRejected = false;

    Setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto undeclared = graph.ImportTexture(&undeclaredTex, TextureState::ShaderRead);
        array<RDGBufferHandle, kBufferCount> bufHandles{};
        array<RDGTextureHandle, kTextureCount> texHandles{};
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            bufHandles[i] = graph.ImportBuffer(buffers[i].get(), BufferState::Common, BufferState::Common);
        }
        for (uint32_t i = 0; i < kTextureCount; ++i) {
            texHandles[i] = graph.ImportTexture(textures[i].get(), TextureState::ShaderRead, TextureState::ShaderRead);
        }

        struct PassData {
            array<RDGTextureHandle, kTextureCount> Textures;
            RDGTextureHandle Undeclared;
            uint32_t* PrepareResolved;
            uint32_t* RecordResolved;
            bool* UndeclaredRejected;
        };
        auto pass = graph.AddRasterPass(
            "dense_rehash",
            PassData{texHandles, undeclared, &prepareResolved, &recordResolved, &undeclaredRejected},
            +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
                for (const auto handle : data.Textures) {
                    if (!ctx.ResolveView(handle, TextureViewUsage::Resource)) return false;
                    ++(*data.RecordResolved);
                }
                *data.UndeclaredRejected = !ctx.ResolveView(data.Undeclared, TextureViewUsage::Resource);
                return *data.UndeclaredRejected;
            },
            +[](PassData& data, RDGPrepareContext& ctx) noexcept {
                for (const auto handle : data.Textures) {
                    if (!ctx.ResolveView(handle, TextureViewUsage::Resource)) return false;
                    ++(*data.PrepareResolved);
                }
                return !ctx.ResolveView(data.Undeclared, TextureViewUsage::Resource);
            });
        // 1 个颜色附件 + 24 个 Buffer + 24 个 Texture = 49 项独立访问，越过 16->17 与 32->33（64->128 桶）。
        pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        for (uint32_t i = 0; i < 8; ++i) pass.ReadTexture(texHandles[i], TextureState::ShaderRead);
        for (uint32_t i = 0; i < kBufferCount; ++i) pass.ReadBuffer(bufHandles[i], BufferState::Vertex);
        for (uint32_t i = 8; i < kTextureCount; ++i) pass.ReadTexture(texHandles[i], TextureState::ShaderRead);
        // 扩桶重哈希后再对早期登记（< 16 项时）的 Buffer 声明只读状态合并，与对早期 Texture 重复读。
        pass.ReadBuffer(bufHandles[0], BufferState::ShaderRead);
        pass.ReadTexture(texHandles[0], TextureState::ShaderRead);
        graph.MarkOutput(color);
    };

    Run();
    EXPECT_EQ(prepareResolved, kTextureCount);
    EXPECT_EQ(recordResolved, kTextureCount);
    EXPECT_TRUE(undeclaredRejected);
    // 验证 bufHandles[0] 在扩桶后合并的只读状态 Vertex | ShaderRead 出现在入口屏障中。
    bool sawMergedBufferState = false;
    for (const auto& barrier : Trace.Barriers) {
        if (const auto* bufBarrier = std::get_if<BarrierBufferDescriptor>(&barrier)) {
            if (bufBarrier->Target == buffers[0].get() &&
                bufBarrier->After == (BufferState::Vertex | BufferState::ShaderRead)) {
                sawMergedBufferState = true;
            }
        }
    }
    EXPECT_TRUE(sawMergedBufferState);
}

TEST_F(RDGExecutionTest, BucketedComputePassReadThenWriteSameUavMergesWriteFlagAndPreservesOrder) {
    constexpr uint32_t kPaddingBuffers = 20;  // 超过 16 项阈值以激活 AccessBuckets
    vector<unique_ptr<ByteBuffer>> padding;
    padding.reserve(kPaddingBuffers);
    for (uint32_t i = 0; i < kPaddingBuffers; ++i) {
        padding.push_back(make_unique<ByteBuffer>(BufferDescriptor{.Size = 16, .Usage = BufferUse::Resource}, Trace));
    }

    Setup = [&](RDGBuilder& graph) {
        const auto uav = graph.CreateBuffer({.Size = 16, .Usage = BufferUse::UnorderedAccess | BufferUse::Resource});
        const auto output = graph.CreateBuffer({.Size = 16, .Usage = BufferUse::UnorderedAccess});
        array<RDGBufferHandle, kPaddingBuffers> padHandles{};
        for (uint32_t i = 0; i < kPaddingBuffers; ++i) {
            padHandles[i] = graph.ImportBuffer(padding[i].get(), BufferState::ShaderRead);
        }

        struct TraceData {
            Probe* TraceRef;
            const char* Label;
        };
        const auto record = +[](const TraceData& data, RDGComputePassContext&) noexcept {
            data.TraceRef->Executed.emplace_back(data.Label);
            return true;
        };

        graph.AddComputePass("init", TraceData{&Trace, "init"}, record).WriteBuffer(uav, BufferState::UnorderedAccess);

        // 不设 NeverCull：仅当同状态 Read + Write 正确合并 Write=true 并成为 LastWriter 时，该 Pass 才会被保留。
        auto update = graph.AddComputePass("update", TraceData{&Trace, "update"}, record);
        for (const auto handle : padHandles) {
            update.ReadBuffer(handle, BufferState::ShaderRead);
        }
        update.ReadBuffer(uav, BufferState::UnorderedAccess);
        update.WriteBuffer(uav, BufferState::UnorderedAccess);

        graph.AddComputePass("consumer", TraceData{&Trace, "consumer"}, record)
            .ReadBuffer(uav, BufferState::ShaderRead)
            .WriteBuffer(output, BufferState::UnorderedAccess);
        graph.MarkOutput(output);
    };

    Run();
    EXPECT_EQ(Trace.Executed, (vector<string>{"init", "update", "consumer"}));
}

TEST(RDG, Sparse1024CopyPassesReadingHighIndexBufferDoNotAllocateBuckets) {
    // 1. 直接核验 1,024 张单高编号缓冲访问表保持 AccessBuckets.empty() 与零桶容量。
    {
        HeapMemoryResource heap;
        ContainerProbe probe{heap};
        std::pmr::monotonic_buffer_resource arena{&probe};
        vector<radray::detail::RDGAccessTable> tables;
        tables.reserve(1024);
        for (uint32_t i = 0; i < 1024; ++i) {
            auto& table = tables.emplace_back(&arena);
            auto [entry, inserted] = table.FindOrEmplace({false, 4095u, static_cast<uint32_t>(BufferState::CopySource), true, false, false});
            ASSERT_TRUE(inserted && entry != nullptr);
            EXPECT_TRUE(table.AccessBuckets.empty());
            EXPECT_EQ(table.AccessBuckets.capacity(), 0u);
        }
    }

    // 2. 端到端 RDG：1,024 个稀疏 AddCopyPass 读取高编号 Buffer[4095] 与读取 Buffer[0] 占用完全相同的槽 PMR 峰值字节，无按编号膨胀。
    const auto measurePeakBytes = [](bool readHighIndex, size_t& outPeak) {
        Probe trace;
        auto device = make_shared<ProbeDevice>(trace);
        DeviceContext context{device, &device->Queue};
        RDGTransientResourcePool pool{*device};
        StagingBufferPool staging{*device, 64 * 1024};
        DynamicBufferArena uploads{*device, 64 * 1024};
        HeapMemoryResource heap;
        struct PeakProbe final : public std::pmr::memory_resource {
            explicit PeakProbe(std::pmr::memory_resource& upstream) noexcept : Upstream(upstream) {}
            size_t Live{0}, Peak{0};
            void* do_allocate(size_t bytes, size_t alignment) override {
                void* p = Upstream.allocate(bytes, alignment);
                Live += bytes;
                Peak = std::max(Peak, Live);
                return p;
            }
            void do_deallocate(void* p, size_t bytes, size_t alignment) override {
                Live -= bytes;
                Upstream.deallocate(p, bytes, alignment);
            }
            bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
            std::pmr::memory_resource& Upstream;
        } peakProbe{heap};
        auto scheduler = FrameScheduler::Create(context, make_unique<CallbackPipeline>(), 1, &peakProbe).Unwrap();
        ByteBuffer sharedBuf{{.Size = 64, .Usage = BufferUse::CopySource}, trace};
        uint32_t executedCount = 0;
        {
            auto& slot = scheduler->BeginFrame();
            RDGBuilder graph{slot};
            RDGBufferHandle target;
            if (!readHighIndex) target = graph.ImportBuffer(&sharedBuf, BufferState::CopySource);
            for (uint32_t i = 0; i < 4095; ++i) {
                (void)graph.CreateBuffer({.Size = 64, .Usage = BufferUse::CopySource});
            }
            if (readHighIndex) target = graph.ImportBuffer(&sharedBuf, BufferState::CopySource);
            ASSERT_EQ(target.Index, readHighIndex ? 4095u : 0u);
            for (uint32_t i = 0; i < 1024; ++i) {
                graph.AddCopyPass("sparse_copy", &executedCount, +[](uint32_t* const& counter, RDGCopyPassContext&) noexcept {
                    ++(*counter);
                    return true;
                })
                    .ReadBuffer(target)
                    .NeverCull();
            }
            auto compiled = graph.Compile();
            ASSERT_TRUE(compiled);
            ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
            auto cmd = slot.AcquireCommandBuffer();
            ASSERT_TRUE(cmd);
            cmd->Begin();
            ASSERT_TRUE(compiled->Record(*cmd));
            cmd->End();
            compiled->CommitSubmittedStates();
            ASSERT_TRUE(scheduler->RunFrame());
        }
        scheduler->WaitIdle();
        EXPECT_EQ(executedCount, 1024u);
        outPeak = peakProbe.Peak;
    };

    size_t peakLow = 0;
    size_t peakHigh = 0;
    measurePeakBytes(false, peakLow);
    measurePeakBytes(true, peakHigh);
    EXPECT_GT(peakLow, 0u);
    EXPECT_EQ(peakHigh, peakLow);
}
