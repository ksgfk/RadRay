// Compile the ordinary graph and pipeline API before any test fixtures or backend headers.
#include <radray/runtime/rdg.h>
#include <radray/runtime/pso_cache.h>

#if defined(VK_VERSION_1_0) || defined(VK_NO_PROTOTYPES) || defined(VOLK_H_) || defined(AMD_VULKAN_MEMORY_ALLOCATOR_H)
#error "The public RDG and PSO cache headers must not include Vulkan SDK, Volk or VMA headers"
#endif

#include <gtest/gtest.h>

#include <radray/logger.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/validation.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/intrusive_ptr.h>
#include <radray/types.h>

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <utility>
#include <variant>

#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/scene.h>
#include <radray/runtime/gpu_resource.h>

#include "test_fakes.h"
#include <radray/gpu_impl/rhi_validation.h>

namespace radray::rdg_tests {

using namespace radray::test;
using namespace gpu;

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
    enum class Event { Acquire,
                       Barrier,
                       Pass,
                       Release };
    vector<Event> Events;
    vector<ExternalResourceBarrier> Acquires, Releases;
    vector<size_t> AcquireBatches, ReleaseBatches;
    uint32_t ExternalQueries{};
    bool FailAcquire{}, FailRelease{};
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
    vector<TextureCopyDescriptor> SnapshotCopies;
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
    uint64_t GetBindingIdentity() const noexcept override { return 0; }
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
    ProbeCommand(Probe& probe, Device& owner) noexcept : _probe(probe), _owner(owner) {}
    void ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0);
        _probe.BarrierBatches.push_back(barriers.size());
        _probe.Events.push_back(Probe::Event::Barrier);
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
        if (!ValidateRenderScope(desc, _owner)) return nullptr;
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
    void CopyTextureToTexture(const TextureCopyDescriptor& copy) noexcept override {
        EXPECT_EQ(_probe.OpenEncoders, 0u);
        _probe.SnapshotCopies.push_back(copy);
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
    Device& _owner;
};

class FakeVulkanExtension final : public FakeVulkanExtensionBase {
public:
    explicit FakeVulkanExtension(Device& owner) noexcept : _owner(owner) {}
    uint32_t Prepares{}, Begins{};
    bool FailPrepare{}, FailBegin{};
    Nullable<IntrusivePtr<RenderPassReservation>> PrepareRenderPass(const RenderPassBeginDescriptor& desc) noexcept override {
        ++Prepares;
        if (FailPrepare || !ValidateRenderScope(desc, _owner)) return nullptr;
        return FakeVulkanExtensionBase::PrepareRenderPass(desc);
    }
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(
        CommandBuffer* command, const RenderPassBeginDescriptor& desc, RenderPassReservation& reservation) noexcept override {
        ++Begins;
        if (FailBegin) return nullptr;
        return FakeVulkanExtensionBase::BeginRenderPass(command, desc, reservation);
    }
    Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override { return nullptr; }

    bool Submit(CommandQueue* queue, const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept override {
        ++Submits;
        LatencyFrameId = vulkan.LatencyFrameId;
        Waits.assign(vulkan.WaitSemaphores.begin(), vulkan.WaitSemaphores.end());
        Signals.assign(vulkan.SignalSemaphores.begin(), vulkan.SignalSemaphores.end());
        return queue->Submit(desc);
    }

    uint32_t Submits{};
    std::optional<uint64_t> LatencyFrameId;
    vector<VulkanBinarySemaphoreWaitDescriptor> Waits;
    vector<VulkanBinarySemaphore*> Signals;

private:
    Device& _owner;
};

class ProbeExternal final : public FakeExternalResourceExtensionBase {
public:
    explicit ProbeExternal(Probe& probe) noexcept : _probe(probe) {}

    bool AcquireOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept override {
        if (!command || barriers.empty() || _probe.OpenEncoders) return false;
        _probe.Events.push_back(Probe::Event::Acquire);
        _probe.AcquireBatches.push_back(barriers.size());
        _probe.Acquires.insert(_probe.Acquires.end(), barriers.begin(), barriers.end());
        return !_probe.FailAcquire;
    }

    bool ReleaseOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept override {
        if (!command || barriers.empty() || _probe.OpenEncoders) return false;
        _probe.Events.push_back(Probe::Event::Release);
        _probe.ReleaseBatches.push_back(barriers.size());
        _probe.Releases.insert(_probe.Releases.end(), barriers.begin(), barriers.end());
        return !_probe.FailRelease;
    }

private:
    Probe& _probe;
};

class ProbeDevice final : public FakeDevice {
public:
    explicit ProbeDevice(Probe& probe) noexcept : External(std::in_place, probe), _probe(probe) {}
    std::optional<ProbeExternal> External;
    std::optional<FakeVulkanExtension> Vulkan;
    GpuBackend Backend{GpuBackend::D3D12};
    uint32_t VulkanQueries{};
    GpuBackend GetBackend() noexcept override { return Backend; }
    Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (name == ExternalResourceExtension::ExtensionName()) {
            ++_probe.ExternalQueries;
            return External ? &*External : nullptr;
        }
        if (name == VulkanExtension::ExtensionName()) {
            ++VulkanQueries;
            return Vulkan ? &*Vulkan : nullptr;
        }
        return FakeDevice::QueryExtension(name);
    }
    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator*) noexcept override { return make_unique<ProbeCommand>(_probe, *this); }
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
            _recorded = _prepared = false;
            const auto buffers = _trace.BufferAllocations.size();
            const auto textures = _trace.TextureAllocations.size();
            RDGBuilder graph{slot};
            _setup(graph);
            _compiled = graph.Compile();
            ASSERT_TRUE(_compiled);
            EXPECT_EQ(_trace.BufferAllocations.size(), buffers);
            EXPECT_EQ(_trace.TextureAllocations.size(), textures);
            if (_afterCompile) _afterCompile();
        };
        pipeline->OnPrepare = [&](FrameSlot& slot) {
            if (!_compiled) return;
            _pool.BeginFrame();
            _staging.BeginFrame();
            _uploads.BeginFrame();
            _prepared = _compiled->Prepare(slot, _pool, _staging, _uploads);
            if (!_prepared) {
                EXPECT_FALSE(_expectSuccess);
            }
            if (_afterPrepare) _afterPrepare();
            if (_prepared) {
                _preparedCommand = slot.AcquireCommandBuffer();
                ASSERT_TRUE(_preparedCommand);
            }
        };
        pipeline->OnRecord = [&](FrameSlot&) {
            if (!_prepared) return;
            auto command = _preparedCommand;
            command->Begin();
            const auto maps = _trace.Maps, flushes = _trace.Flushes;
            const auto buffers = _trace.BufferAllocations.size(), views = _trace.Views.size();
            _recorded = _compiled->Record(*command);
            EXPECT_EQ(_trace.Maps, maps);
            EXPECT_EQ(_trace.Flushes, flushes);
            EXPECT_EQ(_trace.BufferAllocations.size(), buffers);
            EXPECT_EQ(_trace.Views.size(), views);
            if (_afterRecord) _afterRecord();
            EXPECT_EQ(_recorded, _expectSuccess);
            command->End();
        };
        pipeline->OnSubmit = [&](FrameSlot& slot) {
            if (_recorded) {
                auto* command = _preparedCommand.Get();
                auto plan = _compiled->CreateSubmitPlan({&command, 1});
                if (_inspectPlan) _inspectPlan(plan);
                ASSERT_TRUE(plan.Submit(slot.GetQueue()));
                _compiled->CommitSubmittedStates();
            }
        };
        auto scheduler = FrameScheduler::Create(_context, std::move(pipeline), 1);
        ASSERT_TRUE(scheduler);
        _scheduler = scheduler.Release();
    }
    void TearDown() override {
        _scheduler.reset();
        EXPECT_EQ(_trace.OpenEncoders, 0);
        EXPECT_EQ(_trace.DebugDepth, 0);
    }
    void RunGraph() { _scheduler->RunFrame(); }
    Probe _trace;
    shared_ptr<ProbeDevice> _device{make_shared<ProbeDevice>(_trace)};
    DeviceContext _context{_device, &_device->Queue};
    RDGTransientResourcePool _pool{*_device};
    StagingBufferPool _staging{*_device, 64};
    DynamicBufferArena _uploads{*_device, 64};
    bool _prepared{false}, _recorded{false};
    Nullable<CommandBuffer*> _preparedCommand{nullptr};
    Scene _source;
    unique_ptr<FrameScheduler> _scheduler;
    std::function<void(RDGBuilder&)> _setup;
    std::function<void()> _afterCompile, _afterPrepare, _afterRecord;
    std::function<void(RDGSubmitPlan&)> _inspectPlan;
    Nullable<CompiledRDG*> _compiled{nullptr};
    bool _expectSuccess{true};
};

TEST_F(RDGExecutionTest, VulkanRasterCachesTheExtensionAndNeverFallsBackToImmediateRecording) {
    _device->Backend = GpuBackend::Vulkan;
    _setup = [](RDGBuilder& graph) {
        for (int i = 0; i < 2; ++i) {
            const auto color = graph.CreateTexture(ColorDescriptor());
            graph.AddClearColor(color, {});
            graph.MarkOutput(color);
        }
    };
    _expectSuccess = false;
    RunGraph();
    EXPECT_FALSE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_EQ(_device->VulkanQueries, 1u);
    auto& extension = _device->Vulkan.emplace(*_device);
    extension.FailPrepare = true;
    RunGraph();
    EXPECT_FALSE(_prepared);
    EXPECT_EQ(extension.Prepares, 1u);
    EXPECT_EQ(extension.Begins, 0u);
    extension.FailPrepare = false;
    extension.FailBegin = true;
    RunGraph();
    EXPECT_TRUE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_TRUE(_trace.RasterScopes.empty());
    EXPECT_EQ(extension.Begins, 1u);

    _expectSuccess = true;
    extension.FailBegin = false;
    extension.Prepares = extension.Begins = _device->VulkanQueries = 0;
    RunGraph();
    EXPECT_TRUE(_recorded);
    EXPECT_EQ(_device->VulkanQueries, 1u);
    EXPECT_EQ(extension.Prepares, 2u);
    EXPECT_EQ(extension.Begins, 2u);
    EXPECT_EQ(_trace.RasterScopes.size(), 2u);
}

TEST_F(RDGExecutionTest, ChangedViewFailsDuringVulkanReservationOrDirectRecording) {
    ProbeTexture target{ColorDescriptor()};
    ProbeView view{{&target, target.Desc.Dim, target.Desc.Format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}};
    _expectSuccess = false;
    auto& extension = _device->Vulkan.emplace(*_device);
    for (auto backend : {GpuBackend::D3D12, GpuBackend::Vulkan}) {
        _device->Backend = backend;
        view.Desc.Usage = TextureViewUsage::RenderTarget;
        _setup = [&](RDGBuilder& graph) {
            auto color = graph.ImportTexture(&target, TextureSyncState::Common());
            graph.AddRasterPass("invalid view", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, &view).NeverCull();
        };
        _afterCompile = [&] { view.Desc.Usage = TextureViewUsage::Resource; };
        RunGraph();
        EXPECT_EQ(_prepared, backend == GpuBackend::D3D12);
        EXPECT_FALSE(_recorded);
        EXPECT_TRUE(_trace.RasterScopes.empty());
        EXPECT_EQ(extension.Prepares, backend == GpuBackend::Vulkan ? 1u : 0u);
        EXPECT_EQ(extension.Begins, 0u);
    }
}

TEST_F(RDGExecutionTest, MergesRasterAttachmentsFoldsActionsAndHoistsLaterConstants) {
    ByteBuffer ubo0{{.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, _trace};
    ByteBuffer ubo1{ubo0.Desc, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto constants0 = graph.ImportBuffer(&ubo0, BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
        const auto constants1 = graph.ImportBuffer(&ubo1, BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
        const auto color = graph.CreateTexture(ColorDescriptor());
        auto depthDesc = ColorDescriptor();
        depthDesc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        depthDesc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(depthDesc);
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {
                    std::remove_cvref_t<decltype(i)> I;
                    decltype(&_trace) TraceRef;
                };
                auto pass = graph.AddRasterPass(radray::format("raster{}", i), PassData{i, &_trace}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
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
                    .SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), load, store, load, store, {0.5f + float(i) * 0.1f, uint8_t(i + 3)})
                    .ReadBuffer(i == 1 ? constants1 : constants0, BufferSyncState::CBuffer());
            };
        }
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"raster0", "raster1", "raster2"}));
    EXPECT_EQ(_trace.DebugGroups, _trace.Executed);
    ASSERT_EQ(_trace.RasterScopes.size(), 1);
    const auto& scope = _trace.RasterScopes.front();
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
    EXPECT_EQ(_trace.BarrierBatches, (vector<size_t>{4, 2}));
}

TEST(RDG, PersistentMappedBufferAcceptsGraphWritesInEitherImportOrder) {
    FakeGpu gpu;
    gpu.Device->EnableHostBuffers = true;
    gpu.Device->CapabilitiesTable.Set(gpu::capabilities::HostCoherentAtomSize, 64);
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
        auto raw = graph.ImportBuffer(upload->GetBuffer(), BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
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
        auto raw = graph.ImportBuffer(upload->GetBuffer(), BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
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
    _setup = [](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D24_UNORM_S8_UINT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        graph.AddClearDepthStencil(depth, {0.5f, 7});
        graph.AddClearDepthStencil(depth, {0.25f, 0}, true, false);
        graph.AddClearDepthStencil(depth, {1.f, 11}, false, true);
        graph.MarkOutput(depth);
    };
    RunGraph();
    ASSERT_EQ(_trace.RasterScopes.size(), 3u);
    const auto& depth = *_trace.RasterScopes[1].Depth;
    EXPECT_EQ(depth.DepthLoad, LoadAction::Clear);
    EXPECT_EQ(depth.StencilLoad, LoadAction::Load);
    EXPECT_EQ(depth.StencilStore, StoreAction::Store);
    const auto& stencil = *_trace.RasterScopes[2].Depth;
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
    _device->EnableTextures = true;
    _setup = [](RDGBuilder& graph) {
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
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 4u);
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

TEST(RDG, OrderHandlesCheckGraphAndGenerationIncludingUploads) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    const auto upload = [](RDGBuilder& graph) {
        const auto dst = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::CopyDestination});
        const array<byte, 4> bytes{};
        return graph.UploadBuffer(dst, 0, RDGUploadSource::SnapshotBytes(bytes));
    };
    RDGBuilder foreign{slot};
    const auto other = upload(foreign);
    for (int scenario = 0; scenario < 5; ++scenario) {
        RDGBuilder graph{slot};
        const auto current = upload(graph);
        ASSERT_TRUE(current.IsValid());
        ASSERT_NE(current, other);
        auto stale = current;
        ++stale.Generation;
        if (scenario == 0 || scenario == 1)
            graph.AddOrderBarrier(scenario ? stale : other);
        else {
            graph.AddOrderBarrier(current);
            auto end = graph.AddComputePass("end", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; });
            graph.AddOrderDependency(scenario == 2 ? other : scenario == 3 ? stale
                                                                           : current,
                                     end.NeverCull().GetHandle());
        }
        EXPECT_EQ(bool(graph.Compile()), scenario == 4) << scenario;
    }
}

TEST_F(RDGExecutionTest, CopyWriteAndComputeStorageBarriersStayWithinSelectedMip) {
    _device->EnableTextures = true;
    const SubresourceRange range{0, 1, 1, 1, TextureAspect::Color};
    _setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.MipLevels = 3;
        desc.Usage |= TextureUse::CopyDestination;
        const auto texture = graph.CreateTexture(desc);
        graph.AddCopyPass("upload mip", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(texture, range);
        graph.AddComputePass("write mip", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadWriteTexture(texture, range);
        graph.AddComputePass("read mip", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadTexture(texture, range, TextureSyncState::StorageRead(PipelineStage::ComputeShader)).NeverCull();
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.Barriers.size(), 3u);
    for (const auto& barrier : _trace.Barriers) EXPECT_EQ(std::get<BarrierTextureDescriptor>(barrier).Range, range);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[0]).After, TextureSyncState::CopyDest());
    const auto& storage = std::get<BarrierTextureDescriptor>(_trace.Barriers[2]);
    EXPECT_EQ(storage.Before, TextureSyncState::StorageReadWrite(PipelineStage::ComputeShader));
    EXPECT_EQ(storage.After, TextureSyncState::StorageRead(PipelineStage::ComputeShader));
    EXPECT_FALSE(storage.DiscardContent);
}

TEST_F(RDGExecutionTest, PartialClearsKeepPreviousMipsAndBindExactAttachmentRange) {
    _device->EnableTextures = true;
    _setup = [](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Dim = TextureDimension::Dim2DArray;
        desc.DepthOrArraySize = 2;
        desc.MipLevels = 2;
        const auto color = graph.CreateTexture(desc);
        graph.AddClearColor(color, {1, 0, 0, 1}, SubresourceRange{0, 2, 0, 1});
        graph.AddClearColor(color, {0, 0, 1, 1}, SubresourceRange{1, 1, 1, 1}, Rect{3, 2, 4, 2});
        graph.MarkOutput(color);
    };
    RunGraph();
    ASSERT_EQ(_trace.RasterScopes.size(), 2u);
    const auto& second = _trace.RasterScopes.back();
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
    _device->EnableTextures = true;
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 32);
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 1);
    auto desc = ColorDescriptor();
    desc.MipLevels = 2;
    ProbeTexture raw{desc};
    auto persistent = GpuTexture::Create(*_device, {.Width = desc.Width, .Height = desc.Height, .MipLevels = 2,
        .Format = desc.Format, .Usage = desc.Usage}).Unwrap();
    const RDGTextureViewDescriptor mip{.Range = {0, 1, 1, 1}, .Usage = TextureViewUsage::UnorderedAccess};
    array<TextureView*, 3> views{};
    struct Pass {
        array<RDGTextureHandle, 3> Textures;
        RDGTextureViewDescriptor Mip;
        array<TextureView*, 3>* Views;
    };
    _setup = [&](RDGBuilder& graph) {
        const array handles{graph.CreateTexture(desc), graph.ImportPersistentOwned(persistent),
                            graph.ImportTexture(&raw, TextureSyncState::Undefined())};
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
    RunGraph();
    auto* transient = views[0];
    auto* owned = views[1];
    ASSERT_NE(transient, nullptr);
    ASSERT_NE(owned, nullptr);
    auto* transientTexture = transient->GetDesc().Target;
    EXPECT_GT(_trace.LiveViews[&raw], 0u);
    _scheduler->WaitIdle();
    EXPECT_EQ(_trace.LiveViews[&raw], 0u);
    EXPECT_GT(_trace.LiveViews[transientTexture], 0u);
    EXPECT_EQ(persistent->GetOrCreateView(*_device, mip).Get(), owned);
    RunGraph();
    EXPECT_EQ(views[0], transient);
    EXPECT_EQ(views[1], owned);
    _scheduler->WaitIdle();
    EXPECT_EQ(_trace.LiveViews[&raw], 0u);
}

TEST(RDG, RejectsOverlappingDirectUploads) {
    FakeBuffer buffer{16, BufferUse::MapWrite | BufferUse::Vertex};
    buffer.Desc.Memory = MemoryType::HostUpload;
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto dst = graph.ImportBuffer(&buffer, BufferSyncState::HostWrite());
    const array<byte, 8> bytes{};
    graph.UploadBuffer(dst, 0, RDGUploadSource::SnapshotBytes(bytes));
    graph.UploadBuffer(dst, 4, RDGUploadSource::SnapshotBytes(bytes));
    graph.MarkOutput(dst);

    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, ValidatesColorLimitsAndAttachmentCellsAtCompileTime) {
    const auto compile = [](uint32_t limit, SubresourceRange first, SubresourceRange second) {
        FakeGpu gpu;
        gpu.Device->CapabilitiesTable.Set(gpu::capabilities::MaxColorAttachments, limit);
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGBuilder graph{scheduler->BeginFrame()};
        auto desc = ColorDescriptor();
        desc.Dim = TextureDimension::Dim2DArray;
        desc.DepthOrArraySize = 4;
        auto target = graph.CreateTexture(desc);
        graph.AddRasterPass("color layers", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, target, LoadAction::Clear, StoreAction::Store, {}, first).WriteColor(1, target, LoadAction::Clear, StoreAction::Store, {}, second).NeverCull();
        return bool(graph.Compile());
    };
    EXPECT_TRUE(compile(2, {0, 2, 0, 1}, {2, 2, 0, 1}));
    EXPECT_FALSE(compile(1, {0, 2, 0, 1}, {2, 2, 0, 1}));
    EXPECT_FALSE(compile(2, {0, 2, 0, 1}, {1, 2, 0, 1}));
    EXPECT_FALSE(compile(2, SubresourceRange::AllSub(), SubresourceRange::AllSub()));
}

TEST(RDG, RejectsAttachmentViewOfAnotherResource) {
    ProbeTexture texture{ColorDescriptor()};
    ProbeTexture other{ColorDescriptor()};
    ProbeView view{{&other, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto color = graph.ImportTexture(&texture, TextureSyncState::Undefined());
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
    const auto depth = graph.ImportTexture(&texture, TextureSyncState::DepthStencilRead());
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("read-only clear", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
        pass.SetDepthStencil(depth, TextureSyncState::DepthStencilRead(), LoadAction::Clear, StoreAction::Store).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, DeadPassesDoNotExecuteAllocateOrUpload) {
    ByteBuffer unused{{.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&unused, BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
        const array<byte, 16> bytes{};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        const auto color = graph.CreateTexture(ColorDescriptor());
        graph.CreateBuffer({.Size = 128, .Usage = BufferUse::UnorderedAccess});
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("unused", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("dead"); return true; });
            pass.UseMeshPass({5}).ReadBuffer(buffer, BufferSyncState::CBuffer()).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
    };
    RunGraph();
    EXPECT_TRUE(_trace.Executed.empty());
    EXPECT_TRUE(_trace.TextureAllocations.empty());
    EXPECT_TRUE(_trace.BufferAllocations.empty());
    EXPECT_TRUE(_trace.Views.empty());
    EXPECT_TRUE(_trace.Barriers.empty());
    EXPECT_EQ(_trace.Maps, 0);
}

TEST_F(RDGExecutionTest, SegmentedDeviceUploadsRetainCopiedBytesAndFinalStateWithoutDraws) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination | BufferUse::Vertex}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferSyncState::Undefined(), BufferSyncState::Vertex());
        array bytes{byte{1}, byte{2}, byte{3}, byte{4}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        bytes = {byte{5}, byte{6}, byte{7}, byte{8}};
        graph.UploadBuffer(buffer, 4, RDGUploadSource::SnapshotBytes(bytes));
        bytes.fill(byte{0});
        graph.MarkOutput(buffer);
    };
    RunGraph();
    EXPECT_EQ(target.Bytes, (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}}));
    EXPECT_EQ(_trace.Copies, 2);
    const auto* epilogue = std::get_if<BarrierBufferDescriptor>(&_trace.Barriers.back());
    ASSERT_NE(epilogue, nullptr);
    EXPECT_EQ(epilogue->Target, &target);
    EXPECT_EQ(epilogue->Before, BufferSyncState::CopyDest());
    EXPECT_EQ(epilogue->After, BufferSyncState::Vertex());
}

TEST_F(RDGExecutionTest, DisjointDirectUploadsAreChainedBeforeGpuReads) {
    ByteBuffer target{{.Size = 8, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::Resource}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferSyncState::HostWrite(), BufferSyncState::HostWrite());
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
    RunGraph();
    EXPECT_EQ(_trace.Maps, 2);
    EXPECT_EQ(_trace.Copies, 0);
    EXPECT_TRUE(_trace.BufferAllocations.empty());
    const auto* epilogue = std::get_if<BarrierBufferDescriptor>(&_trace.Barriers.back());
    ASSERT_NE(epilogue, nullptr);
    EXPECT_EQ(epilogue->After, BufferSyncState::HostWrite());
}

TEST(RDG, RejectsDirectUploadAfterGpuReadEvenForDisjointRanges) {
    FakeBuffer target{16, BufferUse::MapWrite | BufferUse::Resource};
    target.Desc.Memory = MemoryType::HostUpload;
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto buffer = graph.ImportBuffer(&target, BufferSyncState::HostWrite());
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
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination | BufferUse::Resource}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferSyncState::Undefined());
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
    RunGraph();
    EXPECT_EQ(_trace.Copies, 2);
}

TEST_F(RDGExecutionTest, InPlaceComputeKeepsUpstreamRasterAndResolvesUavView) {
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("raster", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("raster"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(color)> Color;
                std::remove_cvref_t<decltype(make_unique<uint32_t>(9))> Owner;
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("post", PassData{color, make_unique<uint32_t>(9), &_trace}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
            const auto& color = data.Color; const auto& owner = data.Owner; auto& Trace = *data.TraceRef;
                                 EXPECT_EQ(*owner, 9);
                                 EXPECT_TRUE(ctx.ResolveView(color, TextureViewUsage::UnorderedAccess));
                                 EXPECT_FALSE(ctx.ResolveView(color, TextureViewUsage::Resource));
                                 Trace.Executed.emplace_back("compute");
                                 return true; });
            pass.ReadWriteTexture(color);
        };
        {
            struct PassData {
                std::remove_cvref_t<decltype(color)> Color;
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("readback", PassData{color, &_trace}, +[](const PassData& data, RDGCopyPassContext& ctx) noexcept {
            const auto& color = data.Color; auto& Trace = *data.TraceRef;
                              EXPECT_EQ(ctx.Resolve(color).GetDesc().Width, 32);
                              Trace.Executed.emplace_back("copy");
                              return true; });
            pass.ReadTexture(color).NeverCull();
        };
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"raster", "compute", "copy"}));
    ASSERT_EQ(_trace.Barriers.size(), 3);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[1]).After, TextureSyncState::StorageReadWrite(PipelineStage::ComputeShader));
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[2]).After, TextureSyncState::CopySource());
}

TEST_F(RDGExecutionTest, OverwritingColorClearCullsPreviousWriterAndBridgesStates) {
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("dead writer", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("dead"); return true; });
            pass.WriteTexture(color);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("clear"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"clear"}));
    ASSERT_EQ(_trace.Barriers.size(), 1);
    const auto& first = std::get<BarrierTextureDescriptor>(_trace.Barriers[0]);
    EXPECT_EQ(first.Before, TextureSyncState::Undefined());
    EXPECT_EQ(first.After, TextureSyncState::RenderTarget());
}

TEST_F(RDGExecutionTest, MergedAttachmentsReuseRealFinalStateOnNextFrame) {
    _setup = [&](RDGBuilder& graph) {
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
                    .SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), load, StoreAction::Store, load, StoreAction::Store);
            };
        }
        graph.MarkOutput(color);
    };
    RunGraph();
    ASSERT_EQ(_trace.TextureAllocations.size(), 2);
    ASSERT_EQ(_trace.Barriers.size(), 2);
    EXPECT_EQ(_trace.RasterScopes.size(), 1);
    _trace.Barriers.clear();
    RunGraph();
    EXPECT_EQ(_trace.TextureAllocations.size(), 2);
    EXPECT_EQ(_trace.Views.size(), 2);
    ASSERT_EQ(_trace.Barriers.size(), 2);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[0]).Before, TextureSyncState::RenderTarget());
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[1]).Before, TextureSyncState::DepthStencilWrite());
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[0]).After, TextureSyncState::RenderTarget());
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[1]).After, TextureSyncState::DepthStencilWrite());
}

TEST_F(RDGExecutionTest, UavReadWriteReadReadSynchronizesOnlyBeforeAndAfterWrite) {
    ByteBuffer target{{.Size = 16, .Usage = BufferUse::Resource | BufferUse::UnorderedAccess}, _trace};
    ProbeTexture texture{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferSyncState::ShaderRead());
        const auto color = graph.ImportTexture(&texture, TextureSyncState::ShaderRead());
        for (uint32_t i = 0; i < 4; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddComputePass("uav sequence", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });

                if (i == 1)
                    pass.WriteBuffer(buffer).WriteTexture(color);
                else
                    pass.ReadBuffer(buffer, BufferSyncState::StorageRead(PipelineStage::ComputeShader)).ReadTexture(color, TextureSyncState::StorageRead(PipelineStage::ComputeShader));
                pass.NeverCull();
            };
        }
    };
    RunGraph();
    ASSERT_EQ(_trace.Barriers.size(), 6);
    EXPECT_TRUE(std::holds_alternative<BarrierBufferDescriptor>(_trace.Barriers[0]));
    EXPECT_TRUE(std::holds_alternative<BarrierTextureDescriptor>(_trace.Barriers[1]));
    for (size_t i = 2; i < _trace.Barriers.size(); i += 2) {
        const bool writing = i == 2;
        const auto& b = std::get<BarrierBufferDescriptor>(_trace.Barriers[i]);
        const auto& t = std::get<BarrierTextureDescriptor>(_trace.Barriers[i + 1]);
        EXPECT_EQ(b.Target, &target);
        EXPECT_EQ(t.Target, &texture);
        EXPECT_EQ(b.Before, writing ? BufferSyncState::StorageRead(PipelineStage::ComputeShader) : BufferSyncState::StorageWrite(PipelineStage::ComputeShader));
        EXPECT_EQ(b.After, writing ? BufferSyncState::StorageWrite(PipelineStage::ComputeShader) : BufferSyncState::StorageRead(PipelineStage::ComputeShader));
        EXPECT_EQ(t.Before, writing ? TextureSyncState::StorageRead(PipelineStage::ComputeShader) : TextureSyncState::StorageWrite(PipelineStage::ComputeShader));
        EXPECT_EQ(t.After, writing ? TextureSyncState::StorageWrite(PipelineStage::ComputeShader) : TextureSyncState::StorageRead(PipelineStage::ComputeShader));
    }
}

TEST_F(RDGExecutionTest, ImportedOutputsGetEpilogueEvenWithoutPasses) {
    ProbeTexture texture{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        graph.MarkOutput(graph.ImportTexture(&texture, TextureSyncState::RenderTarget(), TextureSyncState::Present()));
    };
    RunGraph();
    ASSERT_EQ(_trace.Barriers.size(), 1);
    const auto barrier = std::get<BarrierTextureDescriptor>(_trace.Barriers[0]);
    EXPECT_EQ(barrier.Target, &texture);
    EXPECT_EQ(barrier.After, TextureSyncState::Present());
}

TEST_F(RDGExecutionTest, CallbackFailureClosesEncoderAndStopsLaterPasses) {
    _expectSuccess = false;
    _setup = [&](RDGBuilder& graph) {
        {
            struct PassData {};
            auto pass = graph.AddComputePass("failure", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return false; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("later", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("later"); return true; });
            pass.NeverCull();
        };
    };
    RunGraph();
    EXPECT_TRUE(_trace.Executed.empty());
    EXPECT_EQ(_trace.OpenEncoders, 0);
    EXPECT_EQ(_trace.ComputeScopes, 1);
}

TEST_F(RDGExecutionTest, AllocationFailureReturnsFalseBeforeExecutingPasses) {
    _expectSuccess = false;
    _device->FailAllocations = true;
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::UnorderedAccess});
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("allocation", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("unexpected"); return true; });
            pass.WriteBuffer(buffer).NeverCull();
        };
    };
    RunGraph();
    EXPECT_TRUE(_trace.Executed.empty());
}

TEST_F(RDGExecutionTest, CombinesRepeatedReadOnlyBufferAccessesAndRestoresBoundary) {
    ByteBuffer input{{.Size = 16, .Usage = BufferUse::Vertex | BufferUse::Resource}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferSyncState::Common(), BufferSyncState::Common());
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("read geometry", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
            pass.ReadBuffer(buffer, BufferSyncState::Vertex()).ReadBuffer(buffer, BufferSyncState::ShaderRead());
        };
    };
    RunGraph();
    vector<BarrierBufferDescriptor> barriers;
    for (const auto& barrier : _trace.Barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier)) barriers.push_back(*buffer);
    }
    ASSERT_EQ(barriers.size(), 2u);
    EXPECT_EQ(barriers[0].Before, BufferSyncState::Common());
    EXPECT_EQ(barriers[0].After, MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead()));
    EXPECT_EQ(barriers[1].Before, barriers[0].After);
    EXPECT_EQ(barriers[1].After, BufferSyncState::Common());
}

TEST_F(RDGExecutionTest, PersistentBuffersShareUploadBoundaryAcrossUploadOnlyAndDrawFrames) {
    auto vbOwner = GpuBuffer::Create(*_device, {.Size = 36, .Usage = BufferUse::Vertex | BufferUse::Resource}).Unwrap();
    auto ibOwner = GpuBuffer::Create(*_device, {.Size = 12, .Usage = BufferUse::Index}).Unwrap();
    const array<byte, 36> vertexBytes{byte{42}};
    const array<uint32_t, 3> indexBytes{0, 1, 2};
    bool draw = false;
    _setup = [&](RDGBuilder& graph) {
        if (!draw) {
            const auto vb = graph.ImportPersistentOwned(vbOwner);
            const auto ib = graph.ImportPersistentOwned(ibOwner);
            graph.UploadBuffer(vb, 0, RDGUploadSource::BorrowedBytes(vertexBytes));
            graph.UploadBuffer(ib, 0, RDGUploadSource::BorrowedBytes(std::as_bytes(std::span{indexBytes})));
            graph.MarkOutput(vb);
            graph.MarkOutput(ib);
            return;
        }
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto vb = graph.ImportPersistentOwned(vbOwner);
        const auto ib = graph.ImportPersistentOwned(ibOwner);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("persistent geometry", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
                .ReadBuffer(vb, MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead()))
                .ReadBuffer(ib, BufferSyncState::Index())
                .NeverCull();
        };
    };
    RunGraph();
    EXPECT_EQ(_trace.Copies, 2u);
    draw = true;
    _trace.Barriers.clear();
    RunGraph();
    uint32_t transitions = 0;
    for (const auto& barrier : _trace.Barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier)) {
            if (buffer->Target == vbOwner->GetBuffer()) {
                EXPECT_TRUE(buffer->Before == BufferSyncState::Common() || buffer->After == BufferSyncState::Common());
                EXPECT_TRUE(buffer->Before == (MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead())) || buffer->After == (MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead())));
            }
            ++transitions;
        }
    }
    EXPECT_EQ(transitions, 4u);
    _scheduler->WaitIdle();
}

TEST(RDG, CombinedBufferStateRequiresEveryUsageAndPassCompatibleBit) {
    for (const auto usage : {BufferUses{BufferUse::Vertex}, BufferUse::Vertex | BufferUse::Resource}) {
        FakeGpu gpu;
        auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
        RDGBuilder graph{scheduler->BeginFrame()};
        FakeBuffer input{16, usage};
        const auto buffer = graph.ImportBuffer(&input, BufferSyncState::Common());
        {
            struct PassData {};
            auto pass = graph.AddComputePass("invalid", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
            pass.ReadBuffer(buffer, MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead())).NeverCull();
        };
        EXPECT_FALSE(graph.Compile());
    }
}

TEST(RDG, ValidatesEveryReadOnlyBufferUsageAndCombinedImportBoundary) {
    const auto combined = MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead());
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
    const auto buffer = graph.ImportBuffer(&input, BufferSyncState::Common());
    {
        struct PassData {};
        auto pass = graph.AddComputePass("combined reads", PassData{}, +[](const PassData&, RDGComputePassContext&) noexcept { return true; });
        pass.ReadBuffer(buffer).ReadBuffer(buffer, MergeReadOnlyBufferSync(BufferSyncState::CBuffer(), BufferSyncState::Indirect())).NeverCull();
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
    pool.CommitBufferState(first.Buffer.Get(), MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead()));
    pool.BeginFrame();
    const auto reused = pool.AcquireBuffer(desc);
    EXPECT_EQ(reused.Buffer.Get(), first.Buffer.Get());
    EXPECT_EQ(reused.LastState, MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead()));
}

TEST(RDG, RejectsMixedReadAndWriteBufferStates) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    FakeBuffer input{16, BufferUse::Vertex | BufferUse::UnorderedAccess};
    const auto buffer = graph.ImportBuffer(&input, BufferSyncState::Common());
    {
        struct PassData {};
        auto pass = graph.AddRasterPass("invalid", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });

        pass.WriteColor(0, graph.CreateTexture(ColorDescriptor()), LoadAction::Clear, StoreAction::Store);
        pass.ReadBuffer(buffer, BufferSyncState{PipelineStage::VertexInput | PipelineStage::ComputeShader, AccessFlag::VertexRead | AccessFlag::ShaderWrite}).NeverCull();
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
        pass.WriteTexture(texture, TextureSyncState::RenderTarget()).NeverCull();
    };
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, DuplicateImportsCannotDeclareDifferentPhysicalInitialStates) {
    FakeBuffer target{16, BufferUse::Resource | BufferUse::UnorderedAccess};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto a = graph.ImportBuffer(&target, BufferSyncState::ShaderRead());
    const auto b = graph.ImportBuffer(&target, BufferSyncState::StorageReadWrite());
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
    EXPECT_EQ(first.LastState, BufferSyncState::Undefined());
    pool.CommitBufferState(first.Buffer.Get(), BufferSyncState::CopySource());
    pool.BeginFrame();
    const auto reused = pool.AcquireBuffer(desc);
    EXPECT_EQ(reused.Buffer.Get(), first.Buffer.Get());
    EXPECT_EQ(reused.LastState, BufferSyncState::CopySource());
    auto different = desc;
    different.Hints = ResourceHint::Dedicated;
    const auto other = pool.AcquireBuffer(different);
    ASSERT_TRUE(other.Buffer);
    EXPECT_NE(other.Buffer.Get(), sibling.Buffer.Get());
    EXPECT_EQ(trace.BufferAllocations.size(), 3);
}

TEST_F(RDGExecutionTest, ReadOnlyDepthAttachmentKeepsPriorDepthWriter) {
    _setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        desc.Usage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("depth", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("depth"); return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("color", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("color"); return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilRead(), LoadAction::Load, StoreAction::Store, LoadAction::Load, StoreAction::Store)
                .WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"depth", "color"}));
    ASSERT_FALSE(_trace.Views.empty());
    EXPECT_EQ(_trace.Views[0].Usage, TextureViewUsage::DepthWrite);
    ASSERT_EQ(_trace.RasterScopes.size(), 2u);
    EXPECT_EQ(_trace.RasterScopes[1].Depth->View->GetDesc().Usage, TextureViewUsage::DepthRead);
}

TEST_F(RDGExecutionTest, ImportedAttachmentUsesExplicitViewAndSynchronizesSameStateEpilogue) {
    ProbeTexture target{ColorDescriptor()};
    ProbeView view{{&target, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}};
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureSyncState::Undefined(), TextureSyncState::RenderTarget());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("external", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, &view);
        };
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_TRUE(_trace.Views.empty());
    EXPECT_TRUE(_trace.TextureAllocations.empty());
    ASSERT_EQ(_trace.Barriers.size(), 2);
    const auto epilogue = std::get<BarrierTextureDescriptor>(_trace.Barriers.back());
    EXPECT_EQ(epilogue.Before, TextureSyncState::RenderTarget());
    EXPECT_EQ(epilogue.After, TextureSyncState::RenderTarget());
}

TEST_F(RDGExecutionTest, ReordersUploadsAndIndependentPassesButKeepsMeshDeclarationOrder) {
    ByteBuffer constants{{.Size = 4, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CBuffer}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto other = graph.CreateTexture(ColorDescriptor());
        const auto buffer = graph.ImportBuffer(&constants, BufferSyncState::HostWrite());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("first", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("first"); return true; });
            pass.UseMeshPass({3}).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("independent", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("compute"); return true; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("other", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("other"); return true; });
            pass.UseMeshPass({1}).WriteColor(0, other, LoadAction::Clear, StoreAction::Store).NeverCull();
        };
        const array bytes{byte{42}, byte{}, byte{}, byte{}};
        graph.UploadBuffer(buffer, 0, RDGUploadSource::SnapshotBytes(bytes));
        {
            struct PassData {
                std::remove_cvref_t<decltype(buffer)> Buffer;
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("last", PassData{buffer, &_trace}, +[](const PassData& data, RDGRasterPassContext& ctx) noexcept {
            const auto& buffer = data.Buffer; auto& Trace = *data.TraceRef;
            EXPECT_EQ(static_cast<ByteBuffer&>(*ctx.ResolveBuffer(buffer).Buffer).Bytes[0], byte{42});
            Trace.Executed.emplace_back("last");
            return true; });
            pass.UseMeshPass({2}).UseMeshPass({3}).WriteColor(0, color, LoadAction::Load, StoreAction::Store).ReadBuffer(buffer, BufferSyncState::CBuffer());
        };
        graph.MarkOutput(color);
    };
    for (uint32_t repeat = 0; repeat < 3; ++repeat) {
        _trace.Executed.clear();
        _trace.RasterScopes.clear();
        RunGraph();
        EXPECT_EQ(_trace.Executed, (vector<string>{"first", "last", "compute", "other"}));
        EXPECT_EQ(_trace.RasterScopes.size(), 2);
        const auto alive = _compiled->GetAliveMeshPasses();
        EXPECT_EQ((vector<MeshPassId>{alive.begin(), alive.end()}), (vector<MeshPassId>{{3}, {1}, {2}}));
    }
}

TEST_F(RDGExecutionTest, LiveReaderRunsBeforePreferredCopyOverwrite) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::Resource | BufferUse::CopyDestination}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&target, BufferSyncState::ShaderRead());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("reader", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("reader"); return true; });
            pass.ReadBuffer(buffer).NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("overwrite", PassData{&_trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("overwrite"); return true; });
            pass.WriteBuffer(buffer);
        };
        graph.MarkOutput(buffer);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"reader", "overwrite"}));
}

TEST_F(RDGExecutionTest, TextureReaderPrecedesMergeableComputeOverwrite) {
    ProbeTexture target{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        const auto source = graph.ImportTexture(&target, TextureSyncState::ShaderRead());
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("open compute", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("open"); return true; });
            pass.NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("reader", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("reader"); return true; });
            pass.ReadTexture(source).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("overwrite", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("overwrite"); return true; });
            pass.WriteTexture(source);
        };
        graph.MarkOutput(source);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"open", "reader", "overwrite"}));
    EXPECT_EQ(_trace.ComputeScopes, 2);
}

TEST_F(RDGExecutionTest, OrderEdgesDoNotKeepDeadReadersAlive) {
    ProbeTexture target{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureSyncState::ShaderRead());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("dead reader", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("dead"); return true; });
            pass.ReadTexture(color);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("clear"); return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"clear"}));
}

TEST_F(RDGExecutionTest, OrderEdgeDoesNotHideDataEdgeFromSamePredecessor) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::Resource | BufferUse::UnorderedAccess}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto x = graph.ImportBuffer(&target, BufferSyncState::ShaderRead());
        const auto y = graph.CreateBuffer({target.Desc.Size, target.Desc.Usage});
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("producer", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("producer"); return true; });
            pass.ReadBuffer(x).WriteBuffer(y);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("consumer", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("consumer"); return true; });
            pass.WriteBuffer(x).ReadBuffer(y);
        };
        graph.MarkOutput(x);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"producer", "consumer"}));
    EXPECT_EQ(_trace.ComputeScopes, 2);
}

TEST_F(RDGExecutionTest, ClearStaysAfterWriterKeptAliveByAnotherOutput) {
    _setup = [&](RDGBuilder& graph) {
        const auto x = graph.CreateTexture(ColorDescriptor());
        const auto y = graph.CreateTexture(ColorDescriptor());
        const auto gate = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("gate", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("gate"); return true; });
            pass.WriteColor(0, gate, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("old writer", PassData{&_trace}, +[](const PassData& data, RDGComputePassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("old writer"); return true; });
            pass.ReadTexture(gate).WriteTexture(x).WriteTexture(y);
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("new writer", PassData{&_trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("copy"); return true; });
            pass.ReadTexture(gate).NeverCull();
        };
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddRasterPass("clear", PassData{&_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Trace = *data.TraceRef; Trace.Executed.emplace_back("clear"); return true; });
            pass.WriteColor(0, x, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(x);
        graph.MarkOutput(y);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"gate", "copy", "old writer", "clear"}));
}

TEST_F(RDGExecutionTest, ComputeHoistsIndependentResourcesAndSplitsAtUavDependency) {
    _setup = [&](RDGBuilder& graph) {
        const auto a = graph.CreateBuffer({.Size = 4, .Usage = BufferUse::UnorderedAccess});
        const auto b = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {
                std::remove_cvref_t<decltype(a)> A;
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddComputePass("write a", PassData{a, &_trace}, +[](const PassData& data, RDGComputePassContext& ctx) noexcept {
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
    RunGraph();
    EXPECT_EQ(_trace.ComputeScopes, 2);
    EXPECT_EQ(_trace.BarrierBatches, (vector<size_t>{2, 1}));
    ASSERT_EQ(_trace.Barriers.size(), 3);
    const auto& storage = std::get<BarrierBufferDescriptor>(_trace.Barriers.back());
    EXPECT_EQ(storage.Before, BufferSyncState::StorageWrite(PipelineStage::ComputeShader));
    EXPECT_EQ(storage.After, BufferSyncState::StorageReadWrite(PipelineStage::ComputeShader));
}

TEST_F(RDGExecutionTest, RasterGroupTracksConflictsAcrossAllEarlierSubpasses) {
    _setup = [&](RDGBuilder& graph) {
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
    RunGraph();
    ASSERT_EQ(_trace.RasterScopes.size(), 2);
    EXPECT_TRUE(_trace.RasterScopes[0].AllowUavWrites);
    EXPECT_TRUE(_trace.RasterScopes[1].AllowUavWrites);
    EXPECT_EQ(_trace.BarrierBatches, (vector<size_t>{2, 2}));
    const auto& storage = std::get<BarrierBufferDescriptor>(_trace.Barriers.back());
    EXPECT_EQ(storage.Before, BufferSyncState::StorageWrite(PipelineStage::PixelShader));
    EXPECT_EQ(storage.After, BufferSyncState::StorageWrite(PipelineStage::PixelShader));
}

TEST_F(RDGExecutionTest, RasterSplitsWhenReadOnlyBufferChangesState) {
    ByteBuffer input{{.Size = 16, .Usage = BufferUse::Vertex | BufferUse::CBuffer}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferSyncState::Vertex());
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("vertex", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store).ReadBuffer(buffer, BufferSyncState::Vertex());
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("constant", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.WriteColor(0, color, LoadAction::Load, StoreAction::Store).ReadBuffer(buffer, BufferSyncState::CBuffer());
        };
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 2);
    ASSERT_EQ(_trace.Barriers.size(), 3);
    const auto& transition = std::get<BarrierBufferDescriptor>(_trace.Barriers.back());
    EXPECT_EQ(transition.Before, BufferSyncState::Vertex());
    EXPECT_EQ(transition.After, BufferSyncState::CBuffer());
}

TEST_F(RDGExecutionTest, ClearAndDiscardSeparateRasterScopes) {
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {};
                auto pass = graph.AddRasterPass("raster", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
                pass.WriteColor(0, color, LoadAction::Clear, i == 1 ? StoreAction::Discard : StoreAction::Store).NeverCull();
            };
        }
    };
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 3);
    ASSERT_EQ(_trace.Barriers.size(), 3);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers[1]).Before, TextureSyncState::RenderTarget());
}

TEST(RDG, ImportedPixelLocalStateRangesAndCopyUsageAreValidated) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 3;
    desc.MipLevels = 2;
    desc.Usage = TextureUse::Resource | TextureUse::RenderTarget;
    ProbeTexture image{desc};
    TextureStateTable states{desc};
    const auto sampled = TextureSubresourceState{TextureSyncState::ShaderRead(PipelineStage::PixelShader), true};
    const SubresourceRange middle{1, 1, 0, 2, TextureAspect::Color};
    ASSERT_TRUE(states.SetRange(middle, sampled));
    ASSERT_FALSE(states.IsUniform());
    EXPECT_EQ(states.Get(1, 1, TextureAspect::Color), sampled);
    ASSERT_TRUE(states.SetRange(middle, {}));
    EXPECT_TRUE(states.IsUniform());
    EXPECT_FALSE(states.Get(0, 3, TextureAspect::Color));
    states.SetAll(sampled);
    RDGBuilder missingUsage{slot};
    const auto noCopy = missingUsage.ImportTexture({.Target = &image, .Subresources = &states});
    auto pass = missingUsage.AddRasterPass("snapshot", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
    const auto token = pass.ReadPixelLocalSnapshot(noCopy);
    pass.WriteColor(0, token).NeverCull();
    EXPECT_FALSE(missingUsage.Compile());
    ASSERT_TRUE(states.SetRange(middle, TextureSubresourceState{TextureSyncState::CopySource(), true}));
    RDGBuilder invalidBoundary{slot};
    invalidBoundary.ImportTexture({.Target = &image, .Subresources = &states});
    EXPECT_FALSE(invalidBoundary.Compile());
}

TEST(RDG, ReadyPixelLocalConsumerFollowsItsProducer) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    const auto source = graph.CreateTexture(ColorDescriptor()), output = graph.CreateTexture(ColorDescriptor());
    const auto producer = graph.AddClearColor(source, {});
    const auto copy = graph.AddCopyPass("independent copy", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).NeverCull().GetHandle();
    graph.AddOrderDependency(producer, copy);
    auto consumer = graph.AddRasterPass("consumer", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
    consumer.ReadPixelLocal(source);
    consumer.WriteColor(0, output, LoadAction::Clear, StoreAction::Store);
    graph.MarkOutput(output);
    const auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    EXPECT_EQ(compiled->GetRecordedPassNames(), (vector<string>{"ClearColor", "consumer", "independent copy"}));
}

TEST(RDG, PixelLocalRejectsInvalidDependencies) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    for (uint32_t scenario = 0; scenario < 9; ++scenario) {
        SCOPED_TRACE(scenario);
        RDGBuilder graph{slot};
        const auto source = graph.CreateTexture(ColorDescriptor());
        auto desc = ColorDescriptor();
        if (scenario == 1) desc.Width *= 2;
        if (scenario == 2) desc.SampleCount = 4;
        if (scenario != 3) {
            graph.AddRasterPass("initialize", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, source, LoadAction::Clear, (scenario == 4 || scenario >= 7) ? StoreAction::Discard : StoreAction::Store);
        }
        const auto output = graph.CreateTexture(desc);
        auto pass = graph.AddRasterPass("consume", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        if (scenario == 7) {
            pass.WriteColor(0, source, LoadAction::Load, StoreAction::Store);
        } else if (scenario == 5 || scenario == 6 || scenario == 8) {
            const auto snapshot = pass.ReadPixelLocalSnapshot(source);
            if (scenario == 8)
                pass.WriteColor(0, snapshot, LoadAction::Clear);
            else if (scenario == 5)
                pass.WriteColor(0, snapshot, LoadAction::DontCare);
            else
                pass.WriteColor(0, output, LoadAction::Clear, StoreAction::Store);
        } else {
            pass.ReadPixelLocal(source);
            pass.WriteColor(0, scenario == 0 ? source : output, LoadAction::Clear, StoreAction::Store);
        }
        EXPECT_FALSE(graph.Compile());
    }
}

TEST_F(RDGExecutionTest, PixelLocalCopiesSelectedArraySliceBeforeClearAndPreservesViewDimension) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 4;
    desc.MipLevels = 2;
    const RDGAttachmentSlice slice{1, 2, 1};
    RDGPixelLocalToken foreign;
    _setup = [&](RDGBuilder& graph) {
        const auto source = graph.CreateTexture(desc);
        graph.AddClearColor(source, {}, slice);
        const auto unused = graph.CreateTexture(desc);
        graph.AddClearColor(unused, {}, slice);
        auto dead = graph.AddRasterPass("culled consumer", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        // Both the unused snapshot and its copy node must be culled.
        foreign = dead.ReadPixelLocalSnapshot(unused, slice);
        dead.WriteColor(0, foreign, LoadAction::Clear);
        struct Data {
            RDGPixelLocalToken Own, Foreign;
        };
        graph.AddRasterPass("overwrite", Data{{}, foreign}, [&](RDGRasterPassBuilder& p, Data& d) {
            d.Own = p.ReadPixelLocalSnapshot(source, {slice.MipLevel, slice.BaseArrayLayer});
            p.WriteColor(0, d.Own, LoadAction::Clear).NeverCull(); }, +[](const Data& d, RDGRasterPassContext& ctx) noexcept {
            EXPECT_FALSE(ctx.ResolvePixelLocal(d.Foreign));
            const auto view = ctx.ResolvePixelLocal(d.Own);
            if (!view) return false;
            EXPECT_EQ(view->GetDesc().Dim, TextureDimension::Dim2DArray);
            EXPECT_EQ(view->GetDesc().Range, (SubresourceRange{0, 1, 0, 1, TextureAspect::Color}));
            return true; });
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.SnapshotCopies.size(), 1u);
    const auto& copy = _trace.SnapshotCopies.front();
    EXPECT_EQ(copy.SourceMipLevel, 1u);
    EXPECT_EQ(copy.SourceArrayLayer, 2u);
    EXPECT_EQ(copy.Width, desc.Width / 2);
    EXPECT_EQ(_trace.RasterScopes.back().Colors.front().Load, LoadAction::Clear);
    EXPECT_TRUE(std::ranges::any_of(_trace.Barriers, [&](const auto& b) {
        auto* t = std::get_if<BarrierTextureDescriptor>(&b);
        return t && t->Target == copy.Destination && t->Before == TextureSyncState::CopyDest() &&
               t->After == TextureSyncState::ShaderRead(PipelineStage::PixelShader);
    }));
}

TEST_F(RDGExecutionTest, ExplicitViewsSelectSnapshotAndCoupledDepthSlice) {
    _device->CapabilitiesTable.Set(gpu::capabilities::IndependentDepthStencilTransitions, false);
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 3;
    desc.MipLevels = 2;
    ProbeTexture color{desc};
    desc.Format = TextureFormat::D24_UNORM_S8_UINT;
    desc.Usage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite | TextureUse::Resource;
    ProbeTexture depth{desc};
    const RDGAttachmentSlice slice{1, 2, 1};
    ProbeView rtv{{&color, desc.Dim, color.Desc.Format, slice.ToSubresourceRange(), TextureViewUsage::RenderTarget}};
    ProbeView dsv{{&depth, desc.Dim, depth.Desc.Format, slice.ToSubresourceRange(), TextureViewUsage::DepthReadStencilWrite}};
    _setup = [&](RDGBuilder& graph) {
        const auto c = graph.ImportTexture(&color, TextureSyncState::Common());
        const auto d = graph.ImportTexture(&depth, TextureSyncState::Common());
        auto pass = graph.AddRasterPass("explicit slice", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        pass.ReadPixelLocalSnapshot(c, slice);
        pass.ReadPixelLocal(d, slice);
        pass.WriteColor(0, c, LoadAction::Clear, StoreAction::Store, {}, &rtv);
        pass.SetDepthStencil(d, TextureSyncState::DepthReadStencilWrite(), LoadAction::Load, StoreAction::Store,
                             LoadAction::Clear, StoreAction::Store, {}, &dsv)
            .NeverCull();
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.SnapshotCopies.size(), 1u);
    EXPECT_EQ(_trace.SnapshotCopies.front().SourceMipLevel, slice.MipLevel);
    EXPECT_EQ(_trace.SnapshotCopies.front().SourceArrayLayer, slice.BaseArrayLayer);
    size_t depthBarriers = 0;
    for (const auto& barrier : _trace.Barriers) {
        const auto* t = std::get_if<BarrierTextureDescriptor>(&barrier);
        if (!t || t->Target != &depth) continue;
        ++depthBarriers;
        EXPECT_EQ(t->Range, slice.ToSubresourceRange(TextureAspect::Depth | TextureAspect::Stencil));
        EXPECT_EQ(t->After, TextureSyncState::DepthReadStencilWrite(PipelineStage::PixelShader));
    }
    EXPECT_EQ(depthBarriers, 1u);
}

TEST_F(RDGExecutionTest, CoalescesMipLayerRectanglesForAcquireTransitionAndRelease) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 6;
    desc.MipLevels = 3;
    ProbeTexture texture{desc};
    _setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}});
        graph.AddCopyPass("read array", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; })
            .ReadTexture(input).NeverCull();
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.Barriers.size(), 2u);
    const SubresourceRange expected{0, 6, 0, 3, TextureAspect::Color};
    for (const auto& barrier : _trace.Barriers) {
        const auto& transition = std::get<BarrierTextureDescriptor>(barrier);
        EXPECT_EQ(transition.Target, &texture);
        EXPECT_EQ(transition.Range, expected);
    }
    for (const auto* batch : {&_trace.Acquires, &_trace.Releases}) {
        ASSERT_EQ(batch->size(), 1u);
        const auto& transfer = std::get<ExternalTextureBarrier>(batch->front());
        EXPECT_EQ(transfer.Target, &texture);
        EXPECT_EQ(transfer.Range, expected);
    }
}

TEST_F(RDGExecutionTest, ReleaseBarriersKeepDistinctShaderStagesWithoutCoveringHoles) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 4;
    desc.MipLevels = 3;
    ProbeTexture texture{desc};
    TextureStateTable states{desc};
    states.SetAll(TextureSubresourceState{TextureSyncState::ShaderRead(PipelineStage::PixelShader), true});
    ASSERT_TRUE(states.SetRange({2, 1, 1, 1}, TextureSubresourceState{TextureSyncState::ShaderRead(PipelineStage::VertexShader), true}));
    _setup = [&](RDGBuilder& graph) {
        graph.MarkOutput(graph.ImportTexture({.Target = &texture, .FinalState = TextureSyncState::Common(), .Ownership = {.Release = true}, .Subresources = &states}));
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.Releases.size(), 1u);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Releases[0]).Range, (SubresourceRange{0, 4, 0, 3, TextureAspect::Color}));
    array<array<unsigned, 3>, 4> covered{};
    for (const auto& barrier : _trace.Barriers) {
        const auto& t = std::get<BarrierTextureDescriptor>(barrier);

        EXPECT_EQ(t.Before.Layout, TextureLayout::ShaderRead);
        EXPECT_EQ(t.After.Layout, TextureLayout::Common);

        for (uint32_t layer = t.Range.BaseArrayLayer; layer < t.Range.BaseArrayLayer + t.Range.ArrayLayerCount; ++layer) {
            for (uint32_t mip = t.Range.BaseMipLevel; mip < t.Range.BaseMipLevel + t.Range.MipLevelCount; ++mip) {
                ASSERT_LT(layer, covered.size());
                ASSERT_LT(mip, covered[layer].size());
                EXPECT_EQ(t.Before.Stages, PipelineStages{layer == 2 && mip == 1 ? PipelineStage::VertexShader : PipelineStage::PixelShader});
                ++covered[layer][mip];
            }
        }
    }
    for (const auto& layer : covered) {
        for (const auto count : layer) EXPECT_EQ(count, 1u);
    }
}

TEST(RDG, UniformStateTableSplitsLazilyAndRecombinesWithoutStaleSlices) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 256;
    desc.MipLevels = 4;
    TextureStateTable states{desc};
    const auto color = TextureSubresourceState{TextureSyncState::RenderTarget(), true};
    const auto sampled = TextureSubresourceState{TextureSyncState::ShaderRead(PipelineStage::PixelShader), true};
    states.SetAll(sampled);
    ASSERT_EQ(states.Entries().size(), 1u);
    ASSERT_TRUE(states.SetRange({255, 1, 3, 1}, color));
    ASSERT_EQ(states.Entries().size(), 1024u);
    EXPECT_EQ(states.Get(3, 254, TextureAspect::Color), sampled);
    ASSERT_TRUE(states.SetRange({255, 1, 3, 1}, sampled));
    EXPECT_EQ(states.Entries().size(), 1u);
    states.SetAll(color);
    ASSERT_TRUE(states.SetRange({1, 1, 0, 1}, sampled));
    EXPECT_EQ(states.Get(3, 255, TextureAspect::Color), color);
    EXPECT_EQ(states.Get(0, 1, TextureAspect::Color), sampled);
}

TEST_F(RDGExecutionTest, WholeOverwriteDiscardsContentButPreservesSplitPhysicalBeforeLayouts) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 256;
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.CreateTexture(desc);
        graph.AddClearColor(image, {}, RDGAttachmentSlice{0, 42, 1});
        graph.AddCopyPass("read one layer", image, [](RDGCopyPassBuilder& pass, RDGTextureHandle& src) { pass.ReadTexture(src, {42, 1, 0, 1}).NeverCull(); }, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { return true; });
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    _trace.Barriers.clear();
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.CreateTexture(desc);
        graph.AddClearColor(image, {});
        graph.MarkOutput(image);
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.TextureAllocations.size(), 1u);
    ASSERT_EQ(_trace.Barriers.size(), 3u);
    const auto& middle = std::get<BarrierTextureDescriptor>(_trace.Barriers[1]);
    EXPECT_EQ(middle.Range, (SubresourceRange{42, 1, 0, 1, TextureAspect::Color}));
    EXPECT_EQ(middle.Before.Layout, TextureLayout::CopySource);
    EXPECT_EQ(middle.After.Layout, TextureLayout::RenderTarget);
    EXPECT_TRUE(middle.DiscardContent);
    _trace.Barriers.clear();
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.Barriers.size(), 1u);
    const auto& all = std::get<BarrierTextureDescriptor>(_trace.Barriers[0]);
    EXPECT_EQ(all.Range.ArrayLayerCount, 256u);
    EXPECT_EQ(all.Before.Layout, TextureLayout::RenderTarget);
    EXPECT_TRUE(all.DiscardContent);
}

TEST(RDG, WholeTextureStateMustBeRepresentableAcrossAllPlanesAndSlices) {
    auto desc = ColorDescriptor();
    desc.Format = TextureFormat::D32_FLOAT;
    TextureStateTable depth{desc};
    const auto sampled = TextureSyncState::DepthStencilRead(PipelineStage::PixelShader);
    depth.SetAll(TextureSubresourceState{sampled, true});
    EXPECT_EQ(depth.UniformState(), sampled);
    EXPECT_EQ(depth.Get(0, 0, TextureAspect::Depth)->Sync, sampled);

    desc.Format = TextureFormat::D24_UNORM_S8_UINT;
    desc.MipLevels = 3;
    TextureStateTable ds{desc};
    for (const auto mixed : {TextureSyncState::DepthReadStencilWrite(), TextureSyncState::DepthWriteStencilRead()}) {
        ds.SetAll(TextureSubresourceState{mixed});
        EXPECT_EQ(ds.UniformState(), mixed);
        for (const auto aspect : {TextureAspect::Depth, TextureAspect::Stencil}) {
            ASSERT_TRUE(ds.SetRange({0, 1, 0, 3, aspect}, TextureSubresourceState{TextureSyncForAspect(mixed, aspect)}));
        }
        EXPECT_EQ(ds.UniformState(), mixed);
        ASSERT_TRUE(ds.SetRange({0, 1, 1, 1, TextureAspect::Stencil}, TextureSubresourceState{TextureSyncState::CopySource()}));
        EXPECT_FALSE(ds.UniformState());
    }
}

TEST_F(RDGExecutionTest, ReusedPoolSliceRequiresInitializationAndKeepsPhysicalBeforeState) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 6;
    const RDGAttachmentSlice slice{0, 4, 1};
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.CreateTexture(desc);
        graph.AddClearColor(image, {}, slice);
        auto pass = graph.AddRasterPass("consumer", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        pass.ReadPixelLocal(image, slice);
        pass.WriteColor(0, image, LoadAction::Clear, StoreAction::Store, {}, RDGAttachmentSlice{0, 3, 1}).NeverCull();
    };
    RunGraph();
    const auto allocations = _trace.TextureAllocations.size();
    auto& slot = _scheduler->BeginFrame();
    RDGBuilder invalid{slot};
    const auto stale = invalid.CreateTexture(desc);
    auto reader = invalid.AddRasterPass("read without initialization", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
    reader.ReadPixelLocal(stale, slice);
    reader.WriteColor(0, stale, LoadAction::Clear, StoreAction::Store, {}, RDGAttachmentSlice{0, 3, 1}).NeverCull();
    EXPECT_FALSE(invalid.Compile());
    _trace.Barriers.clear();
    RunGraph();
    EXPECT_EQ(allocations, _trace.TextureAllocations.size());
    EXPECT_TRUE(std::ranges::any_of(_trace.Barriers, [](const auto& barrier) {
        const auto* t = std::get_if<BarrierTextureDescriptor>(&barrier);
        return t && t->Range.BaseArrayLayer == 4 && t->Before == TextureSyncState::ShaderRead(PipelineStage::PixelShader) && t->After == TextureSyncState::RenderTarget();
    }));
}

TEST_F(RDGExecutionTest, PixelLocalHandoffPublishesOnlySubmittedCells) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 6;
    ProbeTexture texture{desc};
    TextureStateTable states{desc};
    uint32_t frame = 0;
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.ImportTexture({.Target = &texture, .Subresources = &states});
        const RDGAttachmentSlice source{0, 4, 1}, destination{0, 5, 1};
        if (!frame)
            graph.AddClearColor(image, {}, source);
        else {
            auto pass = graph.AddRasterPass("copy slice", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
            pass.ReadPixelLocal(image, source);
            pass.WriteColor(0, image, LoadAction::Clear, StoreAction::Store, {}, destination);
        }
        graph.MarkOutput(image);
    };
    _afterRecord = [&] { EXPECT_FALSE(states.Get(0, 5, TextureAspect::Color)->Defined); };
    RunGraph();
    ASSERT_TRUE(states.Entries()[4].Defined);
    EXPECT_FALSE(states.Entries()[5].Defined);
    ++frame;
    RunGraph();
    EXPECT_EQ(states.Entries()[4].Sync, TextureSyncState::ShaderRead(PipelineStage::PixelShader));
    EXPECT_EQ(states.Entries()[4].Sync.Stages, PipelineStages{PipelineStage::PixelShader});
    EXPECT_EQ(states.Entries()[5].Sync, TextureSyncState::RenderTarget());
    EXPECT_FALSE(states.Entries()[0].Defined);
}

TEST_F(RDGExecutionTest, DepthStateChangeSeparatesOtherwiseMatchingAttachments) {
    _setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT;
        desc.Usage = TextureUse::DepthStencilWrite | TextureUse::DepthStencilRead;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("write depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("read depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilRead(), LoadAction::Load, StoreAction::Store).NeverCull();
        };
    };
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 2);
    ASSERT_EQ(_trace.Barriers.size(), 2);
    EXPECT_EQ(std::get<BarrierTextureDescriptor>(_trace.Barriers.back()).After, TextureSyncState::DepthStencilRead());
}

TEST_F(RDGExecutionTest, RasterCallbackFailureClosesMergedScopeAndSkipsRemainingCallbacks) {
    _expectSuccess = false;
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        for (uint32_t i = 0; i < 3; ++i) {
            {
                struct PassData {
                    std::remove_cvref_t<decltype(i)> I;
                    decltype(&_trace) TraceRef;
                };
                auto pass = graph.AddRasterPass("raster", PassData{i, &_trace}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            const auto& i = data.I; auto& Trace = *data.TraceRef; Trace.Executed.emplace_back(radray::format("{}", i)); return i != 1; });
                pass.WriteColor(0, color, i == 0 ? LoadAction::Clear : LoadAction::Load, StoreAction::Store);
            };
        }
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"0", "1"}));
    EXPECT_EQ(_trace.RasterScopes.size(), 1);
}

TEST_F(RDGExecutionTest, DifferentExplicitViewsOfSameTextureSplitRasterScopes) {
    ProbeTexture target{ColorDescriptor()};
    const TextureViewDescriptor desc{&target, TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::RenderTarget};
    ProbeView first{desc};
    ProbeView second{desc};
    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportTexture(&target, TextureSyncState::Undefined());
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
    RunGraph();
    ASSERT_EQ(_trace.RasterScopes.size(), 2);
    EXPECT_EQ(_trace.RasterScopes[0].Colors[0].View, &first);
    EXPECT_EQ(_trace.RasterScopes[1].Colors[0].View, &second);
}

TEST_F(RDGExecutionTest, DepthOnlyFormatIgnoresAbsentStencilActionsWhenMerging) {
    _setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("load depth", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Load, StoreAction::Store);
        };
        graph.MarkOutput(depth);
    };
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 1);
    EXPECT_EQ(_trace.Barriers.size(), 1);
}

TEST_F(RDGExecutionTest, StencilClearSeparatesOtherwiseMatchingDepthScopes) {
    _setup = [&](RDGBuilder& graph) {
        auto desc = ColorDescriptor();
        desc.Format = TextureFormat::D32_FLOAT_S8_UINT;
        desc.Usage = TextureUse::DepthStencilWrite;
        const auto depth = graph.CreateTexture(desc);
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear both", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("clear stencil", PassData{}, +[](const PassData&, RDGRasterPassContext&) noexcept { return true; });
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Load, StoreAction::Store, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(depth);
    };
    RunGraph();
    EXPECT_EQ(_trace.RasterScopes.size(), 2);
    EXPECT_EQ(_trace.Barriers.size(), 2);
}

TEST_F(RDGExecutionTest, LaterRasterUavWriteEnablesWritesForWholeMergedScope) {
    _setup = [&](RDGBuilder& graph) {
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
    RunGraph();
    ASSERT_EQ(_trace.RasterScopes.size(), 1);
    EXPECT_TRUE(_trace.RasterScopes[0].AllowUavWrites);
    EXPECT_EQ(_trace.BarrierBatches, (vector<size_t>{2}));
}

TEST_F(RDGExecutionTest, ComputeSharedReadsMergeButTextureUavWritesSplit) {
    ByteBuffer input{{.Size = 4, .Usage = BufferUse::Resource}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.ImportBuffer(&input, BufferSyncState::ShaderRead(PipelineStage::ComputeShader));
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
    RunGraph();
    EXPECT_EQ(_trace.ComputeScopes, 2);
    EXPECT_EQ(_trace.BarrierBatches, (vector<size_t>{1, 1}));
    ASSERT_EQ(_trace.Barriers.size(), 2);
    const auto& storage = std::get<BarrierTextureDescriptor>(_trace.Barriers.back());
    EXPECT_EQ(storage.Before, TextureSyncState::StorageWrite(PipelineStage::ComputeShader));
    EXPECT_EQ(storage.After, TextureSyncState::StorageReadWrite(PipelineStage::ComputeShader));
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
    explicit LossTestPipeline(DeviceContext& device, uint32_t slots = 1) : RenderGraphFramePipeline(device, slots) {}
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
        return plan.Submit(slot.GetQueue());
    }
};

TEST(RenderGraphFramePipeline, TwoSlotsShareAQueueOrderedAttachmentSet) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto pipeline = make_unique<LossTestPipeline>(context, 2);
    pipeline->Setup = [](RDGBuilder& graph) {
        auto a = graph.CreateTexture(ColorDescriptor());
        auto b = graph.CreateTexture(ColorDescriptor());
        auto pass = graph.AddRasterPass("shared", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        pass.WriteColor(0, a, LoadAction::Clear, StoreAction::Store)
            .WriteColor(1, b, LoadAction::Clear, StoreAction::Store)
            .NeverCull();
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    for (int i = 0; i < 6; ++i) ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(trace.TextureAllocations.size(), 2u);
    EXPECT_EQ(trace.Views.size(), 2u);
}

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
            EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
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
        device->CapabilitiesTable.Set(gpu::capabilities::TimestampQueries, true);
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
        EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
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
    EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
    EXPECT_TRUE(device->IsDeviceLost());
    EXPECT_EQ(runner->Submissions, 0);
    scheduler->WaitIdle();
}

TEST(RenderGraphFramePipeline, OptionalTimingAllocationFailureOnHealthyDeviceStillSubmits) {
    auto device = make_shared<FakeDevice>();
    device->Queue.TimestampBits = 64;
    device->CapabilitiesTable.Set(gpu::capabilities::TimestampQueries, true);
    DeviceContext context{device, &device->Queue};
    auto pipeline = make_unique<LossTestPipeline>(context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder& graph) {
        graph.AddCopyPass("work", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).NeverCull();
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    runner->SetGpuProfiling(slot, RDGGpuProfilingMode::FrameAndPasses, 1);
    EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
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
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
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
    EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
    scheduler->WaitIdle();
    EXPECT_TRUE(runner->Retirements.empty());
    gpu.Device->Lost = false;
    gpu.Device->Queue.OnSubmit = {};
    EXPECT_EQ(scheduler->BeginFrame().GetFrameId(), frameId);
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    EXPECT_EQ(runner->Sequences, (vector<uint64_t>{0}));
    EXPECT_EQ(runner->Retirements, (vector<RDGGpuTimingStatus>{RDGGpuTimingStatus::Off}));
}

TEST(RenderGraphFramePipeline, EachSubmittedSlotRetiresOnceIncludingLoss) {
    auto device = make_shared<LossTestDevice>();
    DeviceContext context{device, &device->Queue};
    device->CapabilitiesTable.Set(gpu::capabilities::TimestampQueries, true);
    auto pipeline = make_unique<LossTestPipeline>(context);
    auto* runner = pipeline.get();
    runner->Setup = [](RDGBuilder&) {};
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto submit = [&](RDGGpuProfilingMode mode, uint64_t sequence) {
        runner->SetGpuProfiling(scheduler->BeginFrame(), mode, sequence);
        return scheduler->RunFrame() == FrameRunResult::Submitted;
    };
    ASSERT_TRUE(submit(RDGGpuProfilingMode::Off, 3));
    scheduler->WaitIdle();
    ASSERT_TRUE(submit(RDGGpuProfilingMode::FrameOnly, 4));
    scheduler->WaitIdle();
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
    device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 4);
    device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 1);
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
    EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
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
        : RenderGraphFramePipeline(context, 2), Registration{{0}, &processor}, _vertices(vertices), _indices(indices) {}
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
        const auto vertices = graph.ImportBuffer(&_vertices, BufferSyncState::Vertex());
        const auto indices = graph.ImportBuffer(&_indices, BufferSyncState::Index());
        const auto color = graph.CreateTexture(ColorDescriptor());
        {
            struct PassData {};
            auto pass = graph.AddRasterPass("cached Scene content", PassData{}, +[](const PassData&, RDGRasterPassContext& context) noexcept { return SubmitMeshDrawCommands(context.GetEncoder(), context.GetVisibleCommands({0})); });

            pass.UseMeshPass({0}).ReadBuffer(vertices, BufferSyncState::Vertex()).ReadBuffer(indices, BufferSyncState::Index()).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        };
        graph.MarkOutput(color);
    }
    void ExtractMeshPass(MeshPassId pass, FrameSlot&, MeshPassFrameDrawList& list) noexcept override {
        if (!Source->GatherVisiblePrimitives(pass, std::span{&Candidate, 1}, list)) RADRAY_ABORT("cannot gather test scene");
    }
    bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { return true; }
    Buffer& _vertices;
    Buffer& _indices;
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
        batch.Element = {.IndexBuffer = &indices, .IndexStride = 4, .IndexCount = 3};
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
    void ExtractFrameData(FrameSlot&) noexcept override { Events.emplace_back("frame"); }
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        Events.emplace_back("setup");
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
            Events.emplace_back("execute");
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
            auto& Events = *data.EventsRef; Events.emplace_back("other"); return true; });
                pass.UseMeshPass({1}).WriteColor(0, other, LoadAction::Clear, StoreAction::Store).NeverCull();
            };
            {
                struct PassData {
                    decltype(&Events) EventsRef;
                };
                auto pass = graph.AddRasterPass("tail", PassData{&Events}, +[](const PassData& data, RDGRasterPassContext&) noexcept {
            auto& Events = *data.EventsRef; Events.emplace_back("tail"); return true; });
                pass.UseMeshPass({2}).WriteColor(0, live, LoadAction::Load, StoreAction::Store);
            };
        }
        graph.MarkOutput(live);
    }
    void ExtractMeshPass(MeshPassId pass, FrameSlot&, MeshPassFrameDrawList& list) noexcept override {
        Events.emplace_back("mesh");
        Extracted.push_back(pass);
        list.VisibleCommands = {{.SortKey = 8}, {.SortKey = 1}};
    }
    bool SubmitFrame(FrameSlot&, RDGSubmitPlan&) noexcept override { Events.emplace_back("submit"); return true; }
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
    _setup = [&](RDGBuilder& graph) {
        graph.MarkOutput(graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .FinalState = BufferSyncState::Common(), .Ownership = {true, true}}));
        graph.MarkOutput(graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}}));
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    EXPECT_TRUE(_trace.Barriers.empty());
    EXPECT_TRUE(_trace.Executed.empty());
    for (const auto* batch : {&_trace.Acquires, &_trace.Releases}) {
        ASSERT_EQ(batch->size(), 2u);
        EXPECT_EQ(std::get<ExternalTextureBarrier>((*batch)[0]).Target, &texture);
        EXPECT_EQ(std::get<ExternalBufferBarrier>((*batch)[1]).Target, &buffer);
    }
    EXPECT_EQ(_trace.AcquireBatches, (vector<size_t>{2}));
    EXPECT_EQ(_trace.ReleaseBatches, (vector<size_t>{2}));
    EXPECT_EQ(_trace.Events, (vector<Probe::Event>{Probe::Event::Acquire, Probe::Event::Release}));
    EXPECT_EQ(_trace.ExternalQueries, 1u);
}

TEST_F(RDGExecutionTest, ExternalOwnershipAcquiresOnceBeforeFirstAccessAndReleasesAtGraphEnd) {
    FakeBuffer buffer{64, BufferUse::Vertex | BufferUse::CopySource};
    ProbeTexture texture{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        const auto b = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .FinalState = BufferSyncState::Common(), .Ownership = {true, true}});
        const auto t = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}});
        for (uint32_t i = 0; i < 2; ++i) {
            graph.AddCopyPass("read", &_trace, +[](Probe* const& trace, RDGCopyPassContext&) noexcept {
                trace->Events.push_back(Probe::Event::Pass);
                return true; }).ReadBuffer(b).ReadTexture(t).NeverCull();
        }
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    using enum Probe::Event;
    EXPECT_EQ(_trace.Events, (vector<Probe::Event>{Acquire, Barrier, Pass, Pass, Barrier, Release}));
    EXPECT_EQ(_trace.AcquireBatches, (vector<size_t>{2}));
    EXPECT_EQ(_trace.ReleaseBatches, (vector<size_t>{2}));
    ASSERT_EQ(_trace.Barriers.size(), 4u);
    ASSERT_EQ(_trace.Acquires.size(), 2u);
    ASSERT_EQ(_trace.Releases.size(), 2u);
    EXPECT_EQ(std::get<ExternalBufferBarrier>(_trace.Acquires[0]).Target, &buffer);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Acquires[1]).Target, &texture);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Releases[0]).Target, &texture);
    EXPECT_EQ(std::get<ExternalBufferBarrier>(_trace.Releases[1]).Target, &buffer);
}

TEST_F(RDGExecutionTest, OwnershipBatchesStayWithinFirstUseGroupsAndDoNotFillMipHoles) {
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 2;
    desc.MipLevels = 3;
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture texture{desc};
    const SubresourceRange first{1, 1, 0, 1, TextureAspect::Color};
    const SubresourceRange third{1, 1, 2, 1, TextureAspect::Color};
    const SubresourceRange other{0, 1, 0, 3, TextureAspect::Color};
    _setup = [&](RDGBuilder& graph) {
        const auto t = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}});
        graph.AddCopyPass("write two mips", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(t, first).WriteTexture(t, third).NeverCull();
        graph.AddComputePass("consume and overwrite", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadTexture(t, first).WriteTexture(t, other).NeverCull();
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    EXPECT_EQ(_trace.ExternalQueries, 1u);
    EXPECT_EQ(_trace.AcquireBatches, (vector<size_t>{2, 1, 1}));
    ASSERT_EQ(_trace.Acquires.size(), 4u);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Acquires[0]).Range, first);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Acquires[1]).Range, third);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Acquires[2]).Range, other);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Acquires[3]).Range, (SubresourceRange{1, 1, 1, 1, TextureAspect::Color}));
    ASSERT_EQ(_trace.Releases.size(), 1u);
    EXPECT_EQ(std::get<ExternalTextureBarrier>(_trace.Releases[0]).Range, (SubresourceRange{0, 2, 0, 3, TextureAspect::Color}));
    using enum Probe::Event;
    EXPECT_EQ(_trace.Events, (vector<Probe::Event>{Acquire, Barrier, Acquire, Barrier, Acquire, Barrier, Release}));
    size_t firstTransitions = 0;
    for (const auto& item : _trace.Barriers) {
        const auto& barrier = std::get<BarrierTextureDescriptor>(item);
        if (barrier.Before != TextureSyncState::Common()) continue;
        ++firstTransitions;
        EXPECT_NE(barrier.After, TextureSyncState::Common());
        EXPECT_FALSE(barrier.AfterQueueWait);
        EXPECT_FALSE(barrier.DiscardContent);
    }
    EXPECT_EQ(firstTransitions, 3u);
}

TEST_F(RDGExecutionTest, ExternalOwnershipRespectsIndependentAndCoupledDepthStencilPlanes) {
    auto desc = ColorDescriptor();
    desc.Format = TextureFormat::D24_UNORM_S8_UINT;
    desc.Usage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite | TextureUse::Resource | TextureUse::CopySource;
    ProbeTexture texture{desc};
    for (bool separate : {false, true}) {
        SCOPED_TRACE(separate);
        _device->CapabilitiesTable.Set(gpu::capabilities::IndependentDepthStencilTransitions, separate);
        _trace = {};
        _setup = [&](RDGBuilder& graph) {
            const auto t = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}});
            graph.AddCopyPass("read depth", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).ReadTexture(t, {0, 1, 0, 1, TextureAspect::Depth}).NeverCull();
        };
        RunGraph();
        ASSERT_TRUE(_recorded);
        const auto expected = separate ? TextureAspects{TextureAspect::Depth} : TextureAspect::Depth | TextureAspect::Stencil;
        for (const auto* batch : {&_trace.Acquires, &_trace.Releases}) {
            ASSERT_EQ(batch->size(), separate ? 2u : 1u);
            EXPECT_EQ(std::get<ExternalTextureBarrier>(batch->front()).Range.Aspects, expected);
            if (separate) {
                EXPECT_EQ(std::get<ExternalTextureBarrier>(batch->back()).Range.Aspects, TextureAspect::Stencil);
            }
        }
        EXPECT_EQ(_trace.AcquireBatches.size(), separate ? 2u : 1u);
        ASSERT_EQ(_trace.Barriers.size(), 2u);
        for (const auto& item : _trace.Barriers) EXPECT_EQ(std::get<BarrierTextureDescriptor>(item).Range.Aspects, expected);
    }
}

TEST_F(RDGExecutionTest, MissingExternalExtensionOrRecordingFailureNeverSubmitsOrPublishes) {
    ProbeTexture texture{ColorDescriptor()};
    TextureStateTable published{texture.GetDesc()};
    published.SetAll({TextureSyncState::Common(), false});
    _expectSuccess = false;
    _inspectPlan = [](RDGSubmitPlan&) { ADD_FAILURE() << "a failed graph reached submission"; };
    _setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportTexture({.Target = &texture, .FinalState = TextureSyncState::Common(), .Ownership = {true, true}, .Subresources = &published});
        graph.AddComputePass("overwrite", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).WriteTexture(input).NeverCull();
    };
    _device->External.reset();
    RunGraph();
    EXPECT_FALSE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_TRUE(_trace.Events.empty());
    _device->External.emplace(_trace);
    _trace.FailAcquire = true;
    RunGraph();
    EXPECT_TRUE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_EQ(_trace.Events, (vector<Probe::Event>{Probe::Event::Acquire}));
    _trace.FailAcquire = false;
    _trace.FailRelease = true;
    RunGraph();
    EXPECT_TRUE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_EQ(_trace.Releases.size(), 1u);
    EXPECT_EQ(_trace.ExternalQueries, 3u);
    ASSERT_TRUE(published.IsUniform());
    EXPECT_FALSE(published.Entries().front().Defined);
}

TEST_F(RDGExecutionTest, CulledExternalResourcesDoNotTransferOwnership) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    _setup = [&](RDGBuilder& graph) { graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .FinalState = BufferSyncState::Common(), .Ownership = {true, true}}); };
    RunGraph();
    EXPECT_TRUE(_trace.Barriers.empty());
    EXPECT_TRUE(_trace.Events.empty());
    EXPECT_EQ(_trace.ExternalQueries, 0u);
}

TEST_F(RDGExecutionTest, UnusedExternalBufferTransfersBothDirectionsInCommon) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    _setup = [&](RDGBuilder& graph) { graph.MarkOutput(graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .FinalState = BufferSyncState::Common(), .Ownership = {true, true}})); };
    RunGraph();
    EXPECT_TRUE(_trace.Barriers.empty());
    ASSERT_EQ(_trace.Acquires.size(), 1u);
    ASSERT_EQ(_trace.Releases.size(), 1u);
    EXPECT_EQ(std::get<ExternalBufferBarrier>(_trace.Acquires.front()).Target, &buffer);
    EXPECT_EQ(std::get<ExternalBufferBarrier>(_trace.Releases.front()).Target, &buffer);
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

class FrameSync final : public VulkanBinarySemaphore {
public:
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
};

}  // namespace

TEST_F(RDGExecutionTest, VulkanBackBufferLatencyIdDoesNotEnableExplicitSubmissionAttribution) {
    _device->Backend = GpuBackend::Vulkan;
    auto& extension = _device->Vulkan.emplace(*_device);
    ProbeTexture a{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        graph.ImportBackBuffer({.Target = &a, .LatencyFrameId = 91});
    };
    _inspectPlan = [](RDGSubmitPlan& plan) {
        EXPECT_FALSE(plan.HasVulkanSemaphores());
        ASSERT_EQ(plan.GetBackBufferImports().size(), 1u);
        EXPECT_EQ(plan.GetBackBufferImports().front().LatencyFrameId, 91u);
        EXPECT_FALSE(plan.BuildVulkan().LatencyFrameId);
    };
    RunGraph();
    EXPECT_EQ(extension.Submits, 0u);

    FrameSync acquire, release;
    _setup = [&](RDGBuilder& graph) {
        graph.ImportBackBuffer({.Target = &a, .VulkanAcquireSemaphore = &acquire, .VulkanReleaseSemaphore = &release, .LatencyFrameId = 92});
    };
    _inspectPlan = [](RDGSubmitPlan& plan) {
        EXPECT_TRUE(plan.HasVulkanSemaphores());
        EXPECT_FALSE(plan.BuildVulkan().LatencyFrameId);
    };
    RunGraph();
    EXPECT_EQ(extension.Submits, 1u);
    EXPECT_FALSE(extension.LatencyFrameId);

    _setup = [](RDGBuilder& graph) {
        auto color = graph.CreateTexture(ColorDescriptor());
        graph.AddClearColor(color, {});
        graph.MarkOutput(color);
    };
    _inspectPlan = [](RDGSubmitPlan& plan) {
        EXPECT_TRUE(plan.GetBackBufferImports().empty());
        EXPECT_FALSE(plan.BuildVulkan().LatencyFrameId);
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    EXPECT_EQ(extension.Submits, 1u);
}

TEST_F(RDGExecutionTest, D3D12LatencyIdDoesNotRequireTheVulkanExtension) {
    ProbeTexture a{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        graph.ImportBackBuffer({.Target = &a, .LatencyFrameId = 91});
    };
    _inspectPlan = [](RDGSubmitPlan& plan) {
        EXPECT_FALSE(plan.BuildVulkan().LatencyFrameId);
    };
    RunGraph();
    EXPECT_EQ(_device->VulkanQueries, 0u);
}

TEST_F(RDGExecutionTest, ZeroLatencyImportIsRejected) {
    ProbeTexture a{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        graph.ImportBackBuffer({.Target = &a, .LatencyFrameId = 0});
    };
    EXPECT_DEATH({
        SetLogCallback([](LogLevel, std::string_view message, void*) {
            std::fwrite(message.data(), 1, message.size(), stderr);
            std::fflush(stderr);
        }, nullptr);
        RunGraph(); }, "invalid latency frame ID");
}

TEST_F(RDGExecutionTest, BackBuffersWaitAtTheirOwnFirstUseAndAlwaysReachPresent) {
    FrameSync acquire[3], present[3];
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture color{desc}, copy{desc}, idle{desc}, implicitSync{desc};
    RDGBackBufferImportDescriptor drawFrame{&color, TextureSyncState::Present(), &acquire[0], &present[0]};
    RDGBackBufferImportDescriptor copyFrame{.Target = &copy, .VulkanAcquireSemaphore = &acquire[1], .VulkanReleaseSemaphore = &present[1]};
    RDGBackBufferImportDescriptor idleFrame{.Target = &idle, .VulkanAcquireSemaphore = &acquire[2], .VulkanReleaseSemaphore = &present[2]};
    RDGBackBufferImportDescriptor implicitFrame{.Target = &implicitSync};
    _setup = [&](RDGBuilder& graph) {
        const auto draw = graph.ImportBackBuffer(drawFrame);
        EXPECT_EQ(graph.ImportBackBuffer(drawFrame), draw);
        graph.AddClearColor(draw, {});
        auto dst = graph.ImportBackBuffer(copyFrame);
        graph.AddCopyPass("copy", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(dst);
        graph.ImportBackBuffer(idleFrame);
        graph.ImportBackBuffer(implicitFrame);
    };
    _inspectPlan = [&](RDGSubmitPlan& plan) {
        auto submit = plan.Build();
        ASSERT_EQ(submit.CmdBuffers.size(), 1u);
        EXPECT_EQ(submit.CmdBuffers[0], _preparedCommand.Get());
        ASSERT_EQ(plan.GetBackBufferImports().size(), 4u);
        EXPECT_EQ(plan.GetBackBufferImports().back(), implicitFrame);
        EXPECT_TRUE(plan.HasVulkanSemaphores());
        const auto vulkan = plan.BuildVulkan();
        EXPECT_FALSE(vulkan.LatencyFrameId);
        ASSERT_EQ(vulkan.WaitSemaphores.size(), 3u);
        ASSERT_EQ(vulkan.SignalSemaphores.size(), 3u);
        const PipelineStage expected[]{PipelineStage::ColorAttachment, PipelineStage::Copy, PipelineStage::AllCommands};
        for (size_t i = 0; i < 3; ++i) {
            EXPECT_EQ(vulkan.WaitSemaphores[i].Target, &acquire[i]);
            EXPECT_EQ(vulkan.WaitSemaphores[i].DstStages, expected[i]);
            EXPECT_EQ(vulkan.SignalSemaphores[i], &present[i]);
        }
        for (const auto* image : {&color, &copy, &idle, &implicitSync}) {
            EXPECT_TRUE(std::ranges::any_of(_trace.Barriers, [&](const auto& barrier) {
                const auto* transition = std::get_if<BarrierTextureDescriptor>(&barrier);
                return transition && transition->Target == image && transition->After == TextureSyncState::Present();
            }));
        }
        // A missing extension must fail without silently dropping the waits.
        EXPECT_FALSE(plan.Submit());
        _device->Vulkan.emplace(*_device);
    };
    uint32_t submissions = 0;
    _device->Queue.InspectSubmit = [&](const CommandQueueSubmitDescriptor& desc) {
        ++submissions;
        ASSERT_EQ(desc.CmdBuffers.size(), 1u);
        EXPECT_EQ(desc.CmdBuffers.front(), _preparedCommand.Get());
    };
    RunGraph();
    ASSERT_TRUE(_device->Vulkan);
    EXPECT_EQ(submissions, 1u);
    EXPECT_EQ(_device->Vulkan->Submits, 1u);
    ASSERT_EQ(_device->Vulkan->Waits.size(), 3u);
    ASSERT_EQ(_device->Vulkan->Signals.size(), 3u);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(_device->Vulkan->Waits[i].Target, &acquire[i]);
        EXPECT_EQ(_device->Vulkan->Signals[i], &present[i]);
    }
}

TEST_F(RDGExecutionTest, MatchingReadOnlyStatesWaitWithoutBarriersOrVulkanSubmission) {
    PlanFence fence;
    FakeBuffer buffer{64, BufferUse::Resource}, constants{256, BufferUse::CBuffer};
    ProbeTexture texture{ColorDescriptor()};
    constexpr auto compute = PipelineStage::ComputeShader;
    const RDGFenceSync wait{&fence, 5};
    _device->Backend = GpuBackend::Vulkan;
    auto& extension = _device->Vulkan.emplace(*_device);
    _setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::ShaderRead(compute), .WaitFence = wait});
        const auto uniform = graph.ImportBuffer({.Target = &constants, .InitialState = BufferSyncState::CBuffer(compute), .WaitFence = wait});
        const auto image = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::ShaderRead(compute), .WaitFence = wait});
        graph.AddComputePass("read", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(input).ReadBuffer(uniform, BufferSyncState::CBuffer(compute)).ReadTexture(image).NeverCull();
    };
    _inspectPlan = [&](RDGSubmitPlan& plan) {
        EXPECT_FALSE(plan.HasVulkanSemaphores());
        EXPECT_TRUE(plan.BuildVulkan().WaitSemaphores.empty());
        EXPECT_TRUE(plan.BuildVulkan().SignalSemaphores.empty());
        const auto waits = plan.Build().WaitFences;
        ASSERT_EQ(waits.size(), 1u);
        EXPECT_EQ(waits.front().Target, &fence);
        EXPECT_EQ(waits.front().Value, 5u);
        EXPECT_EQ(waits.front().DstStages, compute);
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    EXPECT_TRUE(_trace.Barriers.empty());
    EXPECT_EQ(extension.Submits, 0u);
    EXPECT_EQ(_device->VulkanQueries, 0u);
}

TEST_F(RDGExecutionTest, MatchingFirstReadConsumesWaitBeforeLaterTransition) {
    PlanFence fence;
    FakeBuffer buffer{64, BufferUse::Resource | BufferUse::CopySource};
    ProbeTexture texture{ColorDescriptor()};
    constexpr auto compute = PipelineStage::ComputeShader;
    const RDGFenceSync wait{&fence, 3};
    _setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::ShaderRead(compute), .FinalState = BufferSyncState::CopySource(), .WaitFence = wait});
        const auto image = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::ShaderRead(compute), .FinalState = TextureSyncState::CopySource(), .WaitFence = wait});
        graph.AddComputePass("read", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(input).ReadTexture(image).NeverCull();
    };
    RunGraph();
    ASSERT_EQ(_trace.Barriers.size(), 2u);
    for (const auto& barrier : _trace.Barriers) {
        std::visit([&](const auto& transition) {
            EXPECT_EQ(transition.Before.Stages, compute);
            EXPECT_EQ(transition.After.Stages, PipelineStage::Copy);
            EXPECT_FALSE(transition.AfterQueueWait);
        },
                   barrier);
    }
}

TEST_F(RDGExecutionTest, WaitCoversFirstUseOfMipTransitionedOnlyAtGraphExit) {
    PlanFence fence;
    auto desc = ColorDescriptor();
    desc.MipLevels = 2;
    ProbeTexture texture{desc};
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::ShaderRead(PipelineStage::ComputeShader), .FinalState = TextureSyncState::CopySource(), .WaitFence = RDGFenceSync{&fence, 1}});
        graph.AddComputePass("read mip 0", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadTexture(image, SubresourceRange{0, 1, 0, 1}).NeverCull();
    };
    _inspectPlan = [&](RDGSubmitPlan& plan) {
        const auto waits = plan.Build().WaitFences;
        ASSERT_EQ(waits.size(), 1u);
        EXPECT_EQ(waits.front().DstStages, PipelineStage::ComputeShader | PipelineStage::Copy);
    };
    RunGraph();
    ASSERT_EQ(_trace.Barriers.size(), 2u);
    for (const auto& barrier : _trace.Barriers) {
        const auto& transition = std::get<BarrierTextureDescriptor>(barrier);
        EXPECT_EQ(transition.After, TextureSyncState::CopySource());
        EXPECT_EQ(transition.AfterQueueWait, transition.Range.BaseMipLevel == 1);
    }
}

TEST_F(RDGExecutionTest, StageChangesChainToWaitUnlessOwnershipMustBeAcquired) {
    PlanFence fence;
    FakeBuffer buffer{64, BufferUse::Resource};
    ProbeTexture texture{ColorDescriptor()};
    const RDGFenceSync wait{&fence, 7};
    for (bool acquire : {false, true}) {
        SCOPED_TRACE(acquire);
        _trace.Barriers.clear();
        _setup = [&](RDGBuilder& graph) {
            const auto beforeBuffer = acquire ? BufferSyncState::Common() : BufferSyncState::ShaderRead(PipelineStage::PixelShader);
            const auto beforeImage = acquire ? TextureSyncState::Common() : TextureSyncState::ShaderRead(PipelineStage::PixelShader);
            const auto input = graph.ImportBuffer({.Target = &buffer, .InitialState = beforeBuffer, .WaitFence = wait, .Ownership = {.Acquire = acquire}});
            const auto image = graph.ImportTexture({.Target = &texture, .InitialState = beforeImage, .WaitFence = wait, .Ownership = {.Acquire = acquire}});
            graph.AddComputePass("read", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(input).ReadTexture(image).NeverCull();
        };
        _inspectPlan = [&](RDGSubmitPlan& plan) {
            const auto waits = plan.Build().WaitFences;
            ASSERT_EQ(waits.size(), 1u);
            EXPECT_EQ(waits.front().DstStages, acquire ? PipelineStage::AllCommands : PipelineStage::ComputeShader);
        };
        RunGraph();
        ASSERT_EQ(_trace.Barriers.size(), 2u);
        EXPECT_EQ(_trace.Acquires.size(), acquire ? 2u : 0u);
        EXPECT_EQ(_trace.ExternalQueries, acquire ? 1u : 0u);
        for (const auto& barrier : _trace.Barriers) {
            std::visit([&](const auto& transition) {
                EXPECT_EQ(transition.Before.Stages, acquire ? PipelineStage::AllCommands : PipelineStage::PixelShader);
                EXPECT_EQ(transition.After.Stages, PipelineStage::ComputeShader);
                EXPECT_EQ(transition.AfterQueueWait, !acquire);
                if (acquire) {
                    EXPECT_EQ(transition.Before.Access, AccessFlag::MemoryRead | AccessFlag::MemoryWrite);
                }
            },
                       barrier);
        }
    }
}

TEST_F(RDGExecutionTest, SampledReadOnlyDepthWaitsForDeclaredShaderStagesAndDepthTests) {
    PlanFence fence;
    auto desc = ColorDescriptor();
    desc.Format = TextureFormat::D32_FLOAT;
    desc.Usage = TextureUse::DepthStencilRead | TextureUse::Resource;
    ProbeTexture texture{desc};
    for (int scenario = 0; scenario < 4; ++scenario) {
        SCOPED_TRACE(scenario);
        _setup = [&](RDGBuilder& graph) {
            const auto depth = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .WaitFence = RDGFenceSync{&fence, 1}});
            auto pass = graph.AddRasterPass("sample depth", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
            if (scenario == 2) pass.ReadTexture(depth);
            if (scenario == 0) pass.ReadPixelLocal(depth);
            pass.SetDepthStencil(depth, TextureSyncState::DepthStencilRead(), LoadAction::Load, StoreAction::Store);
            if (scenario == 1) pass.ReadPixelLocal(depth);
            if (scenario == 1 || scenario == 3) pass.ReadTexture(depth);
            pass.NeverCull();
        };
        _inspectPlan = [&](RDGSubmitPlan& plan) {
            const auto waits = plan.Build().WaitFences;
            ASSERT_EQ(waits.size(), 1u);
            auto expected = PipelineStage::PixelShader | PipelineStage::DepthStencil;
            if (scenario != 0) expected |= PipelineStage::VertexShader;
            EXPECT_EQ(waits[0].DstStages, expected);
        };
        RunGraph();
        ASSERT_TRUE(_recorded);
    }
}

TEST_F(RDGExecutionTest, FenceWaitsMergeLiveFirstUsesAfterEmptyUpload) {
    PlanFence producer, unused, completion;
    FakeBuffer vertices{64, BufferUse::Vertex | BufferUse::Indirect | BufferUse::CopyDestination};
    FakeBuffer culled{64, BufferUse::Vertex};
    ProbeTexture texture{ColorDescriptor()};
    _setup = [&](RDGBuilder& graph) {
        const auto vb = graph.ImportBuffer({.Target = &vertices, .InitialState = BufferSyncState::Vertex(), .WaitFence = RDGFenceSync{&producer, 42}});
        graph.UploadBuffer(vb, 0, RDGUploadSource::Generated(4, 0,
            +[](const int&, RDGUploadWriteContext&) noexcept { return false; },
            +[](int&, RDGUploadPrepareContext&) noexcept -> uint64_t { return 0; }));
        graph.AddRasterPass("draw", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, graph.CreateTexture(ColorDescriptor()), LoadAction::Clear, StoreAction::Store).ReadBuffer(vb, BufferSyncState::Vertex()).ReadBuffer(vb, BufferSyncState::Indirect()).NeverCull();
        const auto input = graph.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::Common(), .WaitFence = RDGFenceSync{&producer, 38}, .SignalFence = RDGFenceSync{&completion, 7}});
        graph.AddComputePass("sample", 0, +[](const int&, RDGComputePassContext&) noexcept { return true; }).ReadTexture(input).NeverCull();
        graph.ImportBuffer({.Target = &culled, .WaitFence = RDGFenceSync{&unused, 99}, .SignalFence = RDGFenceSync{&unused, 100}});
        graph.AddSignalFence(&completion, 7);
    };
    _inspectPlan = [&](RDGSubmitPlan& plan) {
        auto submit = plan.Build();
        ASSERT_EQ(submit.WaitFences.size(), 1u);
        EXPECT_EQ(submit.WaitFences[0].Target, &producer);
        EXPECT_EQ(submit.WaitFences[0].Value, 42u);
        EXPECT_TRUE(std::ranges::any_of(_trace.Barriers, [&](const auto& barrier) {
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
    RunGraph();
}

TEST(RDG, BackBufferRejectsOrdinaryImportInEitherOrderAndReusedSyncAcrossFrames) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    FrameSync sync, release, otherAcquire;
    ProbeTexture a{ColorDescriptor()}, b{ColorDescriptor()};
    RDGBackBufferImportDescriptor first{.Target = &a, .VulkanAcquireSemaphore = &sync, .VulkanReleaseSemaphore = &release};
    RDGBackBufferImportDescriptor second{.Target = &b, .VulkanAcquireSemaphore = &otherAcquire, .VulkanReleaseSemaphore = &sync};
    RDGBuilder ordinaryFirst{slot}, frameFirst{slot}, reused{slot};
    ordinaryFirst.ImportTexture(&a, TextureSyncState::Undefined());
    ordinaryFirst.ImportBackBuffer(first);
    EXPECT_FALSE(ordinaryFirst.Compile());
    frameFirst.ImportBackBuffer(first);
    frameFirst.ImportTexture(&a, TextureSyncState::Undefined());
    EXPECT_FALSE(frameFirst.Compile());
    reused.ImportBackBuffer(first);
    reused.ImportBackBuffer(second);
    EXPECT_FALSE(reused.Compile());
    auto alias = first;
    alias.VulkanAcquireSemaphore = &otherAcquire;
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
    graph.ImportBackBuffer({});
    EXPECT_FALSE(graph.Compile());
}

TEST(RDG, LoweredTiledInputsRequireSampledImportsAndDefinedContents) {
    FakeGpu gpu;
    gpu.Device->CapabilitiesTable.Set(gpu::capabilities::MaxColorAttachments, 8);
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    auto source = ColorDescriptor();
    source.Usage = TextureUse::RenderTarget | TextureUse::PixelLocal;
    ProbeTexture imported{source};
    TiledPassLayoutDesc desc{.Attachments = {{.Format = source.Format, .Load = LoadAction::DontCare, .Store = StoreAction::Discard},
                                             {.Format = source.Format, .Load = LoadAction::Clear}},
                             .Stages = {{.Colors = {{0}}}, {.Colors = {{1}}, .Inputs = {{0}}}},
                             .Mode = TiledPassMode::ForceMultiPassLowering};
    const auto tiled = gpu.Context.GetDevice().GetExtension<TiledPassExtension>();
    ASSERT_TRUE(tiled);
    const auto layout = tiled->CreateTiledPassLayout(desc).Unwrap();
    for (const bool external : {true, false})
        for (const bool overwrite : {false, true}) {
            RDGBuilder graph{slot};
            const auto input = external ? graph.ImportTexture(&imported, TextureSyncState::Undefined()) : graph.CreateTexture(source);
            const auto output = graph.CreateTexture(ColorDescriptor());
            graph.AddTiledPass("input", layout, [&](RDGTiledPassBuilder& group) {
                group.BindAttachment(0, input).BindAttachment(1, output).NeverCull();
                const auto record = +[](const unsigned&, RDGRasterPassContext&) noexcept { return true; };
                group.AddStage("write", 0u, [&](RDGTiledStageBuilder& stage, unsigned&) { if(overwrite)stage.DeclareFullOverwrite(0,TextureAspect::Color); }, record);
                group.AddStage("read", 1u, record);
            });
            EXPECT_EQ(bool(graph.Compile()), !external && overwrite);
        }
}

TEST_F(RDGExecutionTest, TiledLoweringPreservesIntermediateAttachmentsAndRemapsInputSlots) {
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxColorAttachments, 8);
    auto desc = ColorDescriptor();
    desc.Usage = TextureUse::RenderTarget | TextureUse::PixelLocal;
    desc.Hints = ResourceHint::Memoryless;
    const auto tiled = _device->GetExtension<TiledPassExtension>();
    ASSERT_TRUE(tiled);
    const auto layout = tiled->CreateTiledPassLayout({.Attachments = {{.Format = desc.Format, .Load = LoadAction::Clear, .Store = StoreAction::Discard},
                                                                      {.Format = desc.Format, .Load = LoadAction::Clear}},
                                                      .Stages = {{.Colors = {{0}}}, {.Colors = {{1}}, .Inputs = {{}, {0}}}, {.Colors = {{0}}}}})
                            .Unwrap();
    _setup = [&](RDGBuilder& graph) {
        const auto first = graph.CreateTexture(desc), second = graph.CreateTexture(ColorDescriptor());
        graph.AddTiledPass("reuse", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, first).BindAttachment(1, second).NeverCull();
            auto record = +[](const uint32_t& index, RDGRasterPassContext& ctx) noexcept {
                EXPECT_FALSE(ctx.ResolvePixelLocal(0));
                EXPECT_EQ(bool(ctx.ResolvePixelLocal(1)), index == 1);
                return true;
            };
            for (uint32_t i = 0; i < 3; ++i) group.AddStage("stage", i, record);
        });
    };
    RunGraph();
    ASSERT_TRUE(_recorded);
    ASSERT_EQ(_trace.RasterScopes.size(), 3u);
    EXPECT_EQ(_trace.RasterScopes[0].Colors.front().Load, LoadAction::Clear);
    EXPECT_EQ(_trace.RasterScopes[0].Colors.front().Store, StoreAction::Store);
    EXPECT_EQ(_trace.RasterScopes[2].Colors.front().Load, LoadAction::Load);
    EXPECT_EQ(_trace.RasterScopes[2].Colors.front().Store, StoreAction::Discard);
    for (const auto& texture : _trace.TextureAllocations) {
        EXPECT_TRUE(texture.Usage.HasFlag(TextureUse::Resource));
        EXPECT_FALSE(texture.Hints.HasFlag(ResourceHint::Memoryless));
    }
}

TEST(RDG, ExternalTransfersRequireCommonBoundaries) {
    ProbeTexture texture{ColorDescriptor()};
    FakeBuffer buffer{64, BufferUse::Vertex};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    for (bool acquire : {true, false}) {
        RDGBuilder images{slot};
        images.MarkOutput(images.ImportTexture({.Target = &texture, .InitialState = TextureSyncState::ShaderRead(), .FinalState = TextureSyncState::ShaderRead(), .Ownership = {acquire, !acquire}}));
        EXPECT_FALSE(images.Compile());
        RDGBuilder buffers{slot};
        buffers.MarkOutput(buffers.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Vertex(), .FinalState = BufferSyncState::Vertex(), .Ownership = {acquire, !acquire}}));
        EXPECT_FALSE(buffers.Compile());
    }
}

TEST(RDG, DuplicateImportsRequireConsistentOwnership) {
    FakeBuffer buffer{64, BufferUse::Vertex};
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    RDGBuilder graph{scheduler->BeginFrame()};
    graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .Ownership = {true, false}});
    graph.ImportBuffer(&buffer, BufferSyncState::Common());
    EXPECT_FALSE(graph.Compile());
}

TEST_F(RDGExecutionTest, GroupReadAcquiresExternalOwnershipFromCommon) {
    FakeBuffer buffer{64, BufferUse::CopySource};
    _setup = [&](RDGBuilder& graph) {
        const auto handle = graph.ImportBuffer({.Target = &buffer, .InitialState = BufferSyncState::Common(), .Ownership = {true, false}});
        {
            struct PassData {
                decltype(&_trace) TraceRef;
            };
            auto pass = graph.AddCopyPass("read", PassData{&_trace}, +[](const PassData& data, RDGCopyPassContext&) noexcept {
            auto& Trace = *data.TraceRef;
            EXPECT_EQ(Trace.Barriers.size(), 1u);
            return true; });
            pass.ReadBuffer(handle).NeverCull();
        };
    };
    RunGraph();
    ASSERT_EQ(_trace.Barriers.size(), 1u);
    const auto& barrier = std::get<BarrierBufferDescriptor>(_trace.Barriers[0]);
    EXPECT_EQ(barrier.Before, BufferSyncState::Common());
    EXPECT_EQ(barrier.After, BufferSyncState::CopySource());
    ASSERT_EQ(_trace.Acquires.size(), 1u);
    EXPECT_EQ(std::get<ExternalBufferBarrier>(_trace.Acquires.front()).Target, &buffer);
    EXPECT_TRUE(_trace.Releases.empty());
}

TEST_F(RDGExecutionTest, BorrowConsumesAtPrepareAndRecordUsesFrozenBytes) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};
    array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
    };
    _afterCompile = [&] { EXPECT_EQ(_trace.Maps, 0u); bytes[0] = byte{9}; };
    _afterPrepare = [&] { bytes.fill(byte{0}); EXPECT_EQ(_trace.Copies, 0u); };
    RunGraph();
    EXPECT_EQ(target.Bytes, (vector<byte>{byte{9}, byte{2}, byte{3}, byte{4}}));
}

TEST_F(RDGExecutionTest, ScratchReuseAfterPrepareKeepsRecordedUploadsAndBarriers) {
    ByteBuffer target{{.Size = 64, .Usage = BufferUse::CopyDestination}, _trace};
    const array<byte, 4> bytes{byte{1}, byte{2}, byte{3}, byte{4}};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common(), BufferSyncState::Common());
        for (uint32_t i = 0; i < 16; ++i) graph.UploadBuffer(dst, i * bytes.size(), RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
    };
    _afterPrepare = [&] {
        auto& scratch = _scheduler->GetCurrentSlot()->GetScratchMemoryResource();
        for (size_t size = 16; size <= 4096; size *= 2) {
            std::pmr::vector<std::pmr::vector<byte>> overwrite{&scratch};
            for (uint32_t i = 0; i < 64; ++i) overwrite.emplace_back(size, byte{0xff});
        }
    };
    RunGraph();
    EXPECT_EQ(_trace.Copies, 16u);
    for (size_t i = 0; i < target.Bytes.size(); ++i) EXPECT_EQ(target.Bytes[i], bytes[i % bytes.size()]);
    bool entersCopy = false, exitsCopy = false;
    for (const auto& barrier : _trace.Barriers) {
        const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier);
        if (!buffer || buffer->Target != &target) continue;
        entersCopy |= buffer->Before == BufferSyncState::Common() && buffer->After == BufferSyncState::CopyDest();
        exitsCopy |= buffer->Before == BufferSyncState::CopyDest() && buffer->After == BufferSyncState::Common();
    }
    EXPECT_TRUE(entersCopy);
    EXPECT_TRUE(exitsCopy);
}

TEST_F(RDGExecutionTest, OwnedSourceMovesAllocationAndSnapshotsRemainExplicit) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination}, _trace};
    vector<byte> owned{byte{1}, byte{2}, byte{3}, byte{4}};
    auto* source = owned.data();
    array<byte, 4> snapshot{byte{5}, byte{6}, byte{7}, byte{8}};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
        graph.UploadBuffer(dst, 0, RDGUploadSource::OwnedBytes(std::move(owned)));
        graph.UploadBuffer(dst, 4, RDGUploadSource::SnapshotBytes(snapshot));
        // 移交后的原地址仍指向来源存储；只在消费前验证没有复制。
        source[0] = byte{9};
        snapshot.fill(byte{0});
        graph.MarkOutput(dst);
    };
    RunGraph();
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
    _setup = [&](RDGBuilder& graph) {
        graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{1024 * 1024, BufferUse::Vertex},
                           RDGUploadSource::Generated(1024 * 1024, Generator{&layouts, &writes}, +[](const Generator& data, RDGUploadWriteContext&) noexcept { ++*data.Writes; return true; }, +[](Generator& data, RDGUploadPrepareContext&) noexcept { ++*data.Layouts; return uint64_t{16}; }));
        const auto buffer = graph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 64, .Usage = BufferUse::CopyDestination});
        graph.UploadBuffer(buffer, 0, RDGUploadSource::BorrowedBytes(bytes));
    };
    RunGraph();
    EXPECT_EQ(layouts, 0u);
    EXPECT_EQ(writes, 0u);
    EXPECT_EQ(_trace.Maps, 0u);
    EXPECT_EQ(_trace.Copies, 0u);
    EXPECT_TRUE(_trace.BufferAllocations.empty());
}

TEST_F(RDGExecutionTest, ActualDynamicSizeReservesPaddingAndSharesPhysicalReadState) {
    _device->CapabilitiesTable.Set(gpu::capabilities::CBufferOffsetAlignment, 256);
    RDGBufferSlice constants, vertices;
    uint32_t layouts = 0, writes = 0;
    struct Generator {
        uint32_t* Layouts;
        uint32_t* Writes;
    };
    _setup = [&](RDGBuilder& graph) {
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
                return true; }).ReadBuffer(a, BufferSyncState::CBuffer()).ReadBuffer(b, BufferSyncState::Vertex()).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
    };
    _afterCompile = [&] { EXPECT_EQ(layouts, 0u); EXPECT_EQ(writes, 0u); };
    RunGraph();
    EXPECT_EQ(layouts, 1u);
    EXPECT_EQ(writes, 1u);
    EXPECT_EQ(constants.Size, 80u);
    EXPECT_EQ(_trace.Copies, 0u);
    for (const auto& allocation : _trace.BufferAllocations) EXPECT_LT(allocation.Size, 1024u * 1024u);
    if (constants.Buffer == vertices.Buffer) {
        EXPECT_GE(vertices.Offset, constants.Offset + 256);
    }
}

TEST_F(RDGExecutionTest, UploadCommandsAndCopyOnlySlicesShareStagingPage) {
    auto& slot = _scheduler->BeginFrame();
    _device->CapabilitiesTable.Set(gpu::capabilities::BufferCopyOffsetAlignment, 4);
    _device->Capabilities.Memory.HostVisibleDeviceLocalBytes = 4096;
    auto constraints = _context.GetRDGConstraints();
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

    ByteBuffer target{{.Size = bytes.size(), .Usage = BufferUse::CopyDestination}, _trace};
    const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
    graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
    graph.MarkOutput(dst);
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    const auto image = graph.CreateTexture(desc);
    graph.UploadTexture(image, {.Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(bytes, 4));
    graph.MarkOutput(image);

    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    ASSERT_TRUE(compiled->Prepare(slot, _pool, _staging, _uploads));
    auto* command = slot.AcquireCommandBuffer().Unwrap();
    command->Begin();
    ASSERT_TRUE(compiled->Record(*command));
    command->End();

    ASSERT_TRUE(slices[0].Buffer && slices[1].Buffer && slices[2].Buffer);
    EXPECT_EQ(slices[0].Buffer->GetDesc().Usage, BufferUse::MapWrite | BufferUse::CopySource);
    EXPECT_GT(slices[0].Offset, 0u);
    EXPECT_EQ(slices[0].Offset % 24, 0u);
    EXPECT_EQ(_trace.LastBufferCopySource.Buffer, slices[0].Buffer);
    EXPECT_EQ(_trace.LastBufferCopySource.Offset % 12, 0u);
    EXPECT_EQ(_trace.LastTextureCopy.Source, slices[0].Buffer.Get());
    EXPECT_EQ(_trace.LastTextureCopy.Region.SourceOffset % 16, 0u);
    EXPECT_EQ(slices[0].Buffer->GetDesc().Memory, MemoryType::HostUpload);
    EXPECT_EQ(slices[1].Buffer->GetDesc().Memory, MemoryType::HostUpload);
    EXPECT_EQ(slices[2].Buffer->GetDesc().Memory, MemoryType::DeviceUpload);
    EXPECT_NE(slices[1].Buffer, slices[2].Buffer);
    EXPECT_NE(slices[0].Buffer, slices[1].Buffer);
    EXPECT_TRUE(slices[1].Buffer->GetDesc().Usage.HasFlag(BufferUse::CBuffer | BufferUse::Vertex));
    _scheduler->WaitIdle();
}

TEST_F(RDGExecutionTest, StagingRespectsGraphSizeLimitForDynamicBuffersAndPaddedTextures) {
    auto& slot = _scheduler->BeginFrame();
    auto constraints = _context.GetRDGConstraints();
    constraints.MaxBufferSize = 8;
    constraints.TexturePitchAlignment = 8;
    const array<byte, 12> bytes{};
    {
        RDGBuilder graph{slot, constraints};
        graph.MarkOutput(graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{bytes.size(), BufferUse::CopySource}, RDGUploadSource::BorrowedBytes(bytes)));
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        EXPECT_FALSE(compiled->Prepare(slot, _pool, _staging, _uploads));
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
        EXPECT_FALSE(compiled->Prepare(slot, _pool, _staging, _uploads));
    }
    EXPECT_EQ(_uploads.GetCapacity() + _staging.GetCapacity(), 0u);
    _scheduler->WaitIdle();
}

TEST_F(RDGExecutionTest, ZeroDynamicSliceKeepsRasterClearWithoutAllocatingBuffer) {
    _setup = [&](RDGBuilder& graph) {
        const auto instances = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{4096, BufferUse::Vertex},
                                                  RDGUploadSource::Generated(4096, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{0}; }));
        const auto color = graph.CreateTexture(ColorDescriptor());
        graph.AddRasterPass("empty", instances, +[](const RDGBufferHandle& handle, RDGRasterPassContext& ctx) noexcept {
            EXPECT_EQ(ctx.ResolveBuffer(handle).Size, 0u);
            EXPECT_FALSE(ctx.ResolveBuffer(handle).Buffer);
            return true; }).ReadBuffer(instances, BufferSyncState::Vertex()).WriteColor(0, color, LoadAction::Clear, StoreAction::Store);
        graph.MarkOutput(color);
    };
    RunGraph();
    EXPECT_TRUE(_trace.BufferAllocations.empty());
    EXPECT_EQ(_trace.Maps, 0u);
    EXPECT_EQ(_trace.Flushes, 0u);
    ASSERT_EQ(_trace.RasterScopes.size(), 1u);
    EXPECT_EQ(_trace.RasterScopes[0].Colors[0].Load, LoadAction::Clear);
}

TEST_F(RDGExecutionTest, UploadBatchesKeepAllMembersAndIntermediateConsumerOrdering) {
    ByteBuffer target{{.Size = 8, .Usage = BufferUse::CopyDestination | BufferUse::CopySource}, _trace};
    ByteBuffer observed{{.Size = 8, .Usage = BufferUse::CopyDestination}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
        const auto out = graph.ImportBuffer(&observed, BufferSyncState::Common());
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
    RunGraph();
    EXPECT_EQ(observed.Bytes, (vector<byte>{byte{1}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}}));
    EXPECT_EQ(target.Bytes[0], byte{9});
    EXPECT_EQ(_trace.Copies, 4u);
    EXPECT_EQ(_trace.DebugGroups, (vector<string>{"RDG UploadBatch", "observe", "RDG UploadBatch"}));
}

TEST_F(RDGExecutionTest, SmallBufferUploadsShareOneGpuScopeAndKeepOverlappingWrites) {
    ByteBuffer target{{.Size = 2048, .Usage = BufferUse::CopyDestination}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
        for (uint32_t i = 0; i < 512; ++i) {
            const array bytes{static_cast<byte>(i & 255), byte{2}, byte{3}, byte{4}};
            graph.UploadBuffer(dst, i * 4, RDGUploadSource::SnapshotBytes(bytes));
        }
        const array patch{byte{91}, byte{92}};
        graph.UploadBuffer(dst, 1, RDGUploadSource::SnapshotBytes(patch));
        graph.MarkOutput(dst);
    };
    RunGraph();
    EXPECT_EQ(_trace.Copies, 513u);
    EXPECT_EQ(_trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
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
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportTexture(&target, TextureSyncState::ShaderRead());
        const array<byte, 4> pixel{byte{19}};
        for (uint32_t i = 0; i < 512; ++i) {
            graph.UploadTexture(dst, {.X = i % 32, .Y = i / 32, .Width = 1, .Height = 1}, RDGTextureUploadSource::SnapshotBytes(pixel, 4));
        }
        graph.MarkOutput(dst);
    };
    RunGraph();
    ASSERT_EQ(_trace.TextureCopies.size(), 512u);
    EXPECT_EQ(_trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
    for (uint32_t i = 0; i < 512; ++i) {
        EXPECT_EQ(_trace.TextureCopies[i].X, i % 32);
        EXPECT_EQ(_trace.TextureCopies[i].Y, i / 32);
    }
}

TEST_F(RDGExecutionTest, EmptyUploadGroupBalancesGpuScopeWithoutCopies) {
    ByteBuffer target{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportBuffer(&target, BufferSyncState::Common());
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes({}));
        graph.UploadBuffer(dst, 0, RDGUploadSource::Generated(4, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{0}; }));
        graph.MarkOutput(dst);
    };
    RunGraph();
    EXPECT_EQ(_trace.Copies, 0u);
    EXPECT_EQ(_trace.DebugGroups, (vector<string>{"RDG UploadBatch"}));
    EXPECT_EQ(_trace.DebugDepth, 0u);
}

TEST_F(RDGExecutionTest, FailedTextureUploadClosesBatchAndSkipsRemainingWork) {
    auto desc = ColorDescriptor();
    desc.Usage |= TextureUse::CopyDestination;
    ProbeTexture target{desc};
    _trace.TextureCopiesUntilFailure = 1;
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportTexture(&target, TextureSyncState::ShaderRead());
        const array<byte, 4> pixel{byte{19}};
        for (uint32_t i = 0; i < 3; ++i)
            graph.UploadTexture(dst, {.X = i, .Width = 1, .Height = 1}, RDGTextureUploadSource::SnapshotBytes(pixel, 4));
        graph.AddCopyPass("unreached", dst, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { ADD_FAILURE(); return true; }).ReadTexture(dst).NeverCull();
        graph.MarkOutput(dst);
    };
    _expectSuccess = false;
    _afterRecord = [&] {
        EXPECT_EQ(_trace.DebugDepth, 0u);
        EXPECT_FALSE(_compiled->Record(*_preparedCommand));
        EXPECT_EQ(_trace.DebugDepth, 0u);
        _preparedCommand->PushDebugGroup("after failure");
        _preparedCommand->PopDebugGroup();
    };
    RunGraph();
    EXPECT_EQ(_trace.TextureCopies.size(), 1u);
    EXPECT_EQ(_trace.DebugGroups, (vector<string>{"RDG UploadBatch", "after failure"}));
}

TEST_F(RDGExecutionTest, OwnedImportRetainsTargetImmediatelyAndOnlySubmissionPublishesState) {
    _device->EnableTextures = true;
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 4096);
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 2048);
    auto owner = GpuTexture::Create(*_device, {.Width = 2, .Height = 2, .Format = TextureFormat::RGBA8_UNORM}).Unwrap();
    auto* resource = owner.Get();
    _setup = [&](RDGBuilder& graph) {
        const auto texture = graph.ImportPersistentOwned(owner);
        EXPECT_EQ(texture, graph.ImportPersistentOwned(owner));
        EXPECT_EQ(owner->UseCount(), 2u);
        owner.Reset();
        // 普通 CopyPass 同样关联持久提交状态；纹理不通过上传专用回调发布。
        graph.AddCopyPass("initialize", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).WriteTexture(texture);
        graph.MarkOutput(texture);
    };
    _afterPrepare = [&] { EXPECT_EQ(resource->GetSubmittedState(), TextureSyncState::Undefined()); };
    _afterRecord = [&] { EXPECT_EQ(resource->GetSubmittedState(), TextureSyncState::Undefined()); };
    RunGraph();
    EXPECT_EQ(resource->GetSubmittedState(), TextureSyncState::ShaderRead());
}

TEST_F(RDGExecutionTest, PublishedExternalWriteStateSynchronizesFirstReadAndRestoresBoundary) {
    auto buffer = GpuBuffer::Create(*_device, {.Size = 16, .Usage = BufferUse::UnorderedAccess}).Unwrap();
    EXPECT_EQ(buffer->GetSubmittedState(), BufferSyncState::Common());
    auto& slot = _scheduler->BeginFrame();
    auto* command = slot.AcquireCommandBuffer().Unwrap();
    command->Begin();
    const ResourceBarrierDescriptor barrier = MakeBufferBarrier(buffer->GetBuffer(), BufferSyncState::Common(), BufferSyncState::StorageReadWrite());
    command->ResourceBarrier(std::span{&barrier, 1});
    command->End();
    _device->Queue.Submit({.CmdBuffers = std::span{&command, 1}});
    buffer->CommitSubmittedState(BufferSyncState::StorageReadWrite());
    _trace.Barriers.clear();

    _setup = [&](RDGBuilder& graph) {
        const auto input = graph.ImportPersistentOwned(buffer);
        EXPECT_EQ(input, graph.ImportPersistentBorrowed(*buffer));
        graph.AddComputePass("read external UAV", input, +[](const RDGBufferHandle&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(input, BufferSyncState::StorageRead(PipelineStage::ComputeShader)).NeverCull();
    };
    _afterPrepare = _afterRecord = [&] { EXPECT_EQ(buffer->GetSubmittedState(), BufferSyncState::StorageReadWrite()); };
    RunGraph();

    ASSERT_EQ(_trace.Barriers.size(), 2u);
    ASSERT_TRUE(std::holds_alternative<BarrierBufferDescriptor>(_trace.Barriers[0]));
    EXPECT_EQ(std::get<BarrierBufferDescriptor>(_trace.Barriers[0]).Target, buffer->GetBuffer());
    const auto& end = std::get<BarrierBufferDescriptor>(_trace.Barriers[1]);
    EXPECT_EQ(end.Before, BufferSyncState::StorageRead(PipelineStage::ComputeShader));
    EXPECT_EQ(end.After, BufferSyncState::Common());
    EXPECT_EQ(buffer->GetSubmittedState(), BufferSyncState::Common());
}

TEST_F(RDGExecutionTest, GeneratorSizeFailurePreventsRecordAndStatePublication) {
    auto owner = GpuBuffer::Create(*_device, {.Size = 16}).Unwrap();
    _setup = [&](RDGBuilder& graph) {
        const auto dst = graph.ImportPersistentOwned(owner);
        graph.UploadBuffer(dst, 0, RDGUploadSource::Generated(16, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { ADD_FAILURE(); return false; }, +[](uint32_t&, RDGUploadPrepareContext&) noexcept { return uint64_t{17}; }));
        graph.MarkOutput(dst);
    };
    _expectSuccess = false;
    RunGraph();
    EXPECT_EQ(_trace.Copies, 0u);
    EXPECT_EQ(owner->GetSubmittedState(), BufferSyncState::Common());
}

TEST_F(RDGExecutionTest, FailedRecordingDoesNotPublishPersistentTextureState) {
    _device->EnableTextures = true;
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 4096);
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 2048);
    auto texture = GpuTexture::Create(*_device, {.Width = 2, .Height = 2, .Format = TextureFormat::RGBA8_UNORM}).Unwrap();
    _setup = [&](RDGBuilder& graph) {
        const auto image = graph.ImportPersistentOwned(texture);
        graph.AddCopyPass("failed writer", image, +[](const RDGTextureHandle&, RDGCopyPassContext&) noexcept { return false; }).WriteTexture(image);
        graph.MarkOutput(image);
    };
    _expectSuccess = false;
    RunGraph();
    EXPECT_TRUE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::Undefined());
}

TEST(RDGPersistentState, AbandonedRecordingKeepsCreationStateUntilLaterSubmission) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    device->EnableTextures = true;
    device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 4096);
    device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 2048);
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
        EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::Undefined());
        auto* command = slot.AcquireCommandBuffer().Unwrap();
        command->Begin();
        ASSERT_TRUE(compiled->Record(*command));
        command->End();
        EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::Undefined());
        if (submit) {
            device->Queue.Submit({.CmdBuffers = std::span{&command, 1}});
            compiled->CommitSubmittedStates();
        }
        EXPECT_EQ(texture->GetSubmittedState(), submit ? TextureSyncState::ShaderRead() : TextureSyncState::Undefined());
        scheduler->WaitIdle();
    }
}

TEST(RDGPersistentState, RetryAfterRejectedSubmitRetainsSliceStateAndRejectsOldToken) {
    Probe trace;
    auto device = make_shared<ProbeDevice>(trace);
    DeviceContext context{device, &device->Queue};
    auto desc = ColorDescriptor();
    desc.Dim = TextureDimension::Dim2DArray;
    desc.DepthOrArraySize = 2;
    ProbeTexture native{desc};
    TextureStateTable states{desc};
    const RDGAttachmentSlice source{0, 0, 1}, target{0, 1, 1};
    ASSERT_TRUE(states.SetRange(source.ToSubresourceRange(), TextureSubresourceState{TextureSyncState::ShaderRead(PipelineStage::PixelShader), true}));
    struct Data {
        RDGPixelLocalToken Previous, Current;
    };
    RDGPixelLocalToken previous;
    auto pipeline = make_unique<LossTestPipeline>(context);
    pipeline->Setup = [&](RDGBuilder& graph) {
        auto image = graph.ImportTexture({.Target = &native, .Subresources = &states});
        graph.AddRasterPass("copy layer", Data{previous, {}}, [&](RDGRasterPassBuilder& pass, Data& data) {
            previous = data.Current = pass.ReadPixelLocal(image, source);
            pass.WriteColor(0, image, LoadAction::Clear, StoreAction::Store, {}, target).NeverCull(); }, +[](const Data& data, RDGRasterPassContext& ctx) noexcept {
            EXPECT_FALSE(ctx.ResolvePixelLocal(data.Previous));
            return bool(ctx.ResolvePixelLocal(data.Current)); });
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    device->Queue.OnSubmit = [&] { device->Lost = true; return false; };
    EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::DeviceLost);
    scheduler->WaitIdle();
    ASSERT_FALSE(states.Get(0, 1, TextureAspect::Color)->Defined);
    device->Lost = false;
    device->Queue.OnSubmit = {};
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    EXPECT_TRUE(states.Get(0, 1, TextureAspect::Color)->Defined);
    EXPECT_EQ(states.Get(0, 1, TextureAspect::Color)->Sync, TextureSyncState::RenderTarget());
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
        EXPECT_EQ(pool.AcquireBuffer(desc).LastState, submit ? BufferSyncState::CopyDest() : BufferSyncState::Undefined());
        vector<ResourceBarrierDescriptor> barriers;
        staging.AppendReadBarriers(barriers);
        uploads.AppendReadBarriers(barriers);
        ASSERT_FALSE(barriers.empty());
        EXPECT_EQ(std::get<BarrierBufferDescriptor>(barriers[0]).Before, submit ? BufferSyncState::CopySource() : BufferSyncState::HostWrite());
    }
}

TEST_F(RDGExecutionTest, FailedWriterSkipsPassPrepareAndRecord) {
    _setup = [&](RDGBuilder& graph) {
        const auto buffer = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{16, BufferUse::CopySource},
                                               RDGUploadSource::Generated(16, uint32_t{0}, +[](const uint32_t&, RDGUploadWriteContext&) noexcept { return false; }));
        graph.AddCopyPass("must not run", uint32_t{0}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { ADD_FAILURE(); return true; }, +[](uint32_t&, RDGPrepareContext&) noexcept { ADD_FAILURE(); return true; }).ReadBuffer(buffer).NeverCull();
    };
    _expectSuccess = false;
    RunGraph();
    EXPECT_FALSE(_prepared);
    EXPECT_FALSE(_recorded);
    EXPECT_EQ(_trace.Copies, 0u);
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
    _setup = [&](RDGBuilder& graph) {
        for (uint32_t i = 0; i < 2; ++i) {
            const auto color = graph.CreateTexture(ColorDescriptor());
            graph.AddRasterPass("prepared views", &_trace, +[](Probe* const&, RDGRasterPassContext&) noexcept { return true; }, +[](Probe*& trace, RDGPrepareContext&) noexcept {
                    EXPECT_EQ(trace->Views.size(), 2u);
                    return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull();
        }
    };
    RunGraph();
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
        _setup = [&](RDGBuilder& graph) {
            graph.AddCopyPass("frame marker", &_trace, +[](Probe* const& trace, RDGCopyPassContext&) noexcept {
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
        RunGraph();
        expectedCopies += count;
        EXPECT_EQ(_trace.Copies, expectedCopies);
    }
    EXPECT_EQ(_trace.Executed, (vector<string>{"marker", "marker", "marker", "marker", "marker"}));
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
    ByteBuffer target{{.Size = sizeof(uint32_t), .Usage = BufferUse::CopyDestination}, _trace};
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
    _setup = [&](RDGBuilder& graph) {
        const auto destination = graph.ImportBuffer(&target, BufferSyncState::Common());
        graph.UploadBuffer(destination, 0, std::move(moved));
        graph.MarkOutput(destination);
    };
    _afterCompile = [&] { EXPECT_EQ(destroyed, 0u); };
    _afterPrepare = [&] { EXPECT_EQ(destroyed, 1u); };
    RunGraph();
    uint32_t actual = 0;
    std::memcpy(&actual, target.Bytes.data(), sizeof(actual));
    EXPECT_EQ(actual, 43u);
    _scheduler->WaitIdle();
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

    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(colorDesc);
        const auto depth = graph.CreateTexture(depthDesc);
        EXPECT_TRUE(graph.AddClearColor(color, {{1, 0, 0, 1}}, slice, Rect{0, 0, 4, 4}).IsValid());
        EXPECT_TRUE(graph.AddClearDepthStencil(depth, {1.0f, 0}, slice, true, false, Rect{0, 0, 4, 4}).IsValid());
        graph.AddRasterPass("slice raster", uint32_t{0}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, color, LoadAction::Load, StoreAction::Store, {}, slice).SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Load, StoreAction::Store, LoadAction::DontCare, StoreAction::Discard, {}, slice).NeverCull();
    };
    RunGraph();
    ASSERT_FALSE(_trace.RasterScopes.empty());
    const auto& scope = _trace.RasterScopes.back();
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
    gpu.Device->CapabilitiesTable.Set(gpu::capabilities::MaxBufferSize, 1024);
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
    _device->CapabilitiesTable.Set(gpu::capabilities::BufferCopyOffsetAlignment, 1);
    const array<byte, 1> vertexByte{byte{0x11}};
    const array<byte, sizeof(DrawIndexedIndirectArguments)> indirectBytes{};
    RDGBufferSlice vertexSlice{}, indirectSlice{};
    _setup = [&](RDGBuilder& graph) {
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
        graph.AddRasterPass("indirect align", Capture{vertexBuf, indirectBuf, &vertexSlice, &indirectSlice}, +[](const Capture& cap, RDGRasterPassContext& ctx) noexcept {
                                *cap.OutVertex = ctx.ResolveBuffer(cap.Vertex);
                                *cap.OutIndirect = ctx.ResolveBuffer(cap.Indirect);
                                return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).ReadBuffer(vertexBuf, BufferSyncState::Vertex()).ReadBuffer(indirectBuf, BufferSyncState::Indirect()).NeverCull();
    };
    RunGraph();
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
        graph.AddRasterPass(longRasterName, uint32_t{1}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).ReadBuffer(buf, BufferSyncState::CBuffer()).NeverCull();
        graph.AddComputePass(longComputeName, uint32_t{2}, +[](const uint32_t&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(buf, BufferSyncState::CBuffer()).NeverCull();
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
    ByteBuffer largeTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};
    ByteBuffer alignedTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};
    ByteBuffer throwingTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};
    ByteBuffer inlineTarget{{.Size = 4, .Usage = BufferUse::CopyDestination}, _trace};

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

    _setup = [&](RDGBuilder& graph) {
        const auto d0 = graph.ImportBuffer(&largeTarget, BufferSyncState::Common());
        const auto d1 = graph.ImportBuffer(&alignedTarget, BufferSyncState::Common());
        const auto d2 = graph.ImportBuffer(&throwingTarget, BufferSyncState::Common());
        const auto d3 = graph.ImportBuffer(&inlineTarget, BufferSyncState::Common());
        graph.UploadBuffer(d0, 0, std::move(movedLarge));
        graph.UploadBuffer(d1, 0, std::move(movedAligned));
        graph.UploadBuffer(d2, 0, std::move(movedThrowing));
        graph.UploadBuffer(d3, 0, std::move(movedInline));
        graph.MarkOutput(d0);
        graph.MarkOutput(d1);
        graph.MarkOutput(d2);
        graph.MarkOutput(d3);
    };
    RunGraph();
    alignedAddressOk = _prepared;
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
        auto& slot = _scheduler->BeginFrame();
        RDGBuilder badGraph{slot};
        const auto target = badGraph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 4, .Usage = BufferUse::CopyDestination});
        badGraph.UploadBuffer(target, 0, RDGUploadSource::Generated(4, InlineContext{505u, failedInlineDestroyed}, +[](const InlineContext&, RDGUploadWriteContext&) noexcept { return true; }));
        badGraph.CreateBuffer(RDGTransientBufferDescriptor{.Size = 0});
        EXPECT_FALSE(badGraph.Compile());
        EXPECT_EQ(failedInlineDestroyed, 0u);
    }
    _scheduler->WaitIdle();
    EXPECT_EQ(failedInlineDestroyed, 1u);
}

TEST_F(RDGExecutionTest, DefaultShaderReadViewMatchesMultiMipDefaultViewWhileUavAndAttachmentsStaySingleMip) {
    _device->EnableTextures = true;
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTexture2DDimension, 4096);
    _device->CapabilitiesTable.Set(gpu::capabilities::MaxTextureArrayLayers, 2048);
    auto persistentColor = GpuTexture::Create(*_device, {.Dim = TextureDimension::Dim2D,
                                                        .Width = 16,
                                                        .Height = 16,
                                                        .ArrayLayers = 1,
                                                        .MipLevels = 4,
                                                        .Format = TextureFormat::RGBA8_UNORM,
                                                        .Usage = TextureUse::Resource | TextureUse::RenderTarget | TextureUse::UnorderedAccess})
                               .Unwrap();
    auto persistentDepth = GpuTexture::Create(*_device, {.Dim = TextureDimension::Dim2D,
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

    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.ImportPersistentBorrowed(*persistentColor);
        const auto depth = graph.ImportPersistentBorrowed(*persistentDepth);
        struct RasterCap {
            RDGTextureHandle Color;
            RDGTextureHandle Depth;
            Nullable<TextureView*>* RtView;
            Nullable<TextureView*>* DsView;
        };
        graph.AddRasterPass("raster default views", RasterCap{color, depth, &rtView, &dsView}, +[](const RasterCap& cap, RDGRasterPassContext& ctx) noexcept {
                                *cap.RtView = ctx.ResolveView(cap.Color, TextureViewUsage::RenderTarget);
                                *cap.DsView = ctx.ResolveView(cap.Depth, TextureViewUsage::DepthWrite);
                                return true; }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).SetDepthStencil(depth, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store);
        struct ComputeCap {
            RDGTextureHandle Color;
            Nullable<TextureView*>* UavView;
        };
        graph.AddComputePass("compute uav default view", ComputeCap{color, &uavView}, +[](const ComputeCap& cap, RDGComputePassContext& ctx) noexcept {
                                 *cap.UavView = ctx.ResolveView(cap.Color, TextureViewUsage::UnorderedAccess);
                                 return true; }).WriteTexture(color);
        struct SampleCap {
            RDGTextureHandle Color;
            Nullable<TextureView*>* SampledView;
        };
        graph.AddComputePass("compute shader read default view", SampleCap{color, &sampledView}, +[](const SampleCap& cap, RDGComputePassContext& ctx) noexcept {
                                 *cap.SampledView = ctx.ResolveView(cap.Color, TextureViewUsage::Resource);
                                 return true; }).ReadTexture(color, TextureSyncState::ShaderRead()).NeverCull();
        graph.MarkOutput(color);
        graph.MarkOutput(depth);
    };
    RunGraph();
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
    ASSERT_EQ(device.GetCapability(gpu::capabilities::MaxBufferSize), 0u);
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
            const bool deviceCanDrawIndirect = slot.GetDevice().GetCapability(gpu::capabilities::IndirectDraw) &&
                                               slot.GetDevice().GetCapability(gpu::capabilities::MaxDrawIndirectCount) >= 1;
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
                graph.AddRasterPass("indirect", uint32_t{0}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; }).UseMeshPass({0}).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).ReadBuffer(args, BufferSyncState::Indirect()).NeverCull();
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
        device->CapabilitiesTable.Set(gpu::capabilities::IndirectDraw, indirectFeature);
        device->CapabilitiesTable.Set(gpu::capabilities::MaxDrawIndirectCount, maxIndirectCount);
        device->CapabilitiesTable.Set(gpu::capabilities::MaxBufferSize, 64);
        DeviceContext context{device, &device->Queue};
        auto pipeOwner = make_unique<FallbackPipeline>(context, cmd);
        auto* pipe = pipeOwner.get();
        auto scheduler = FrameScheduler::Create(context, std::move(pipeOwner), 1).Unwrap();
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        scheduler->WaitIdle();

        EXPECT_FALSE(pipe->IndirectArgsCreated);
        EXPECT_EQ(pipe->DirectDraws, 4u);
        EXPECT_EQ(pipe->IndirectDraws, 0u);
        for (const auto& alloc : trace.BufferAllocations) {
            EXPECT_FALSE(alloc.Usage.HasFlag(BufferUse::Indirect));
        }
    }
}

TEST(RDG, AccessTableSlotBucketsDistinguishHighBitBufferFromTextureZeroAndRespectThresholds) {
    HeapMemoryResource heap;
    ContainerProbe probe{heap};
    std::pmr::monotonic_buffer_resource arena{&probe};
    radray::detail::RDGAccessTable table{&arena};

    // 直接构造含 (false, 0x80000000u) 与 (true, 0u) 的合成 RDGAccess 记录，验证无 32 位最高位别名冲突。
    auto [bufHighBit, inserted0] = table.FindOrEmplace({.Texture = false, .Index = 0x80000000u, .Access = AccessFlags{101u}, .Read = true, .Write = false, .Preserve = false});
    auto [texZero, inserted1] = table.FindOrEmplace({.Texture = true, .Index = 0u, .Access = AccessFlags{202u}, .Read = true, .Write = false, .Preserve = false});
    ASSERT_TRUE(inserted0 && inserted1);
    EXPECT_NE(bufHighBit, texZero);
    EXPECT_TRUE(table.AccessBuckets.empty());
    EXPECT_EQ(table.AccessBuckets.capacity(), 0u);

    // 填满线性阈值 16 项：保持 AccessBuckets 为空且容量为 0。
    for (uint32_t i = 0; i < 14; ++i) {
        auto [entry, inserted] = table.FindOrEmplace({.Texture = false, .Index = 1000u + i, .Access = AccessFlags{300u + i}, .Read = true, .Write = false, .Preserve = false});
        ASSERT_TRUE(inserted);
        ASSERT_NE(entry, nullptr);
    }
    ASSERT_EQ(table.Accesses.size(), 16u);
    EXPECT_TRUE(table.AccessBuckets.empty());
    EXPECT_EQ(table.AccessBuckets.capacity(), 0u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->Access.value(), 101u);
    EXPECT_EQ(table.Find(true, 0u)->Access.value(), 202u);

    // 跨过 16 -> 17 项建桶阈值：分配 64 桶，最高位缓冲与 0 号纹理依然完全独立。
    auto [entry17, inserted17] = table.FindOrEmplace({.Texture = true, .Index = 1u, .Access = AccessFlags{401u}, .Read = true, .Write = false, .Preserve = false});
    ASSERT_TRUE(inserted17);
    ASSERT_NE(entry17, nullptr);
    EXPECT_EQ(table.Accesses.size(), 17u);
    EXPECT_EQ(table.AccessBuckets.size(), 64u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->Access.value(), 101u);
    EXPECT_EQ(table.Find(true, 0u)->Access.value(), 202u);
    EXPECT_FALSE(table.Find(true, 0x80000000u));
    EXPECT_FALSE(table.Find(false, 0u));

    // 重复查找返回已有槽位且不插入。
    auto [dupHigh, dupInserted] = table.FindOrEmplace({.Texture = false, .Index = 0x80000000u, .Access = AccessFlags{999u}, .Read = false, .Write = true, .Preserve = true});
    EXPECT_FALSE(dupInserted);
    EXPECT_EQ(dupHigh->Access.value(), 101u);
    EXPECT_EQ(table.Accesses.size(), 17u);

    // 填至 32 项仍保持 64 桶（装载率 32/64 = 1/2）。
    for (uint32_t i = 0; i < 15; ++i) {
        auto [_, inserted] = table.FindOrEmplace({.Texture = true, .Index = 100u + i, .Access = AccessFlags{500u + i}, .Read = true, .Write = false, .Preserve = false});
        ASSERT_TRUE(inserted);
    }
    EXPECT_EQ(table.Accesses.size(), 32u);
    EXPECT_EQ(table.AccessBuckets.size(), 64u);

    // 跨过 32 -> 33 项首次扩桶重哈希（64 -> 128 桶），扩桶前后全部记录均可精确命中。
    auto [entry33, inserted33] = table.FindOrEmplace({.Texture = false, .Index = 0x80000001u, .Access = AccessFlags{601u}, .Read = true, .Write = false, .Preserve = false});
    ASSERT_TRUE(inserted33);
    ASSERT_NE(entry33, nullptr);
    EXPECT_EQ(table.Accesses.size(), 33u);
    EXPECT_EQ(table.AccessBuckets.size(), 128u);
    ASSERT_TRUE(table.Find(false, 0x80000000u));
    ASSERT_TRUE(table.Find(true, 0u));
    ASSERT_TRUE(table.Find(false, 0x80000001u));
    EXPECT_EQ(table.Find(false, 0x80000000u)->Access.value(), 101u);
    EXPECT_EQ(table.Find(true, 0u)->Access.value(), 202u);
    EXPECT_EQ(table.Find(false, 0x80000001u)->Access.value(), 601u);
    for (uint32_t i = 0; i < 14; ++i) {
        const auto found = table.Find(false, 1000u + i);
        ASSERT_TRUE(found);
        EXPECT_EQ(found->Access.value(), 300u + i);
    }
    for (uint32_t i = 0; i < 15; ++i) {
        const auto found = table.Find(true, 100u + i);
        ASSERT_TRUE(found);
        EXPECT_EQ(found->Access.value(), 500u + i);
    }
}

TEST_F(RDGExecutionTest, DensePassCrossesBucketBuildAndRehashThresholdsAndResolvesPreRehashResources) {
    constexpr uint32_t kBufferCount = 24;
    constexpr uint32_t kTextureCount = 24;
    vector<unique_ptr<ByteBuffer>> buffers;
    buffers.reserve(kBufferCount);
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        buffers.push_back(make_unique<ByteBuffer>(BufferDescriptor{.Size = 64, .Usage = BufferUse::Vertex | BufferUse::Resource}, _trace));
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

    _setup = [&](RDGBuilder& graph) {
        const auto color = graph.CreateTexture(ColorDescriptor());
        const auto undeclared = graph.ImportTexture(&undeclaredTex, TextureSyncState::ShaderRead());
        array<RDGBufferHandle, kBufferCount> bufHandles{};
        array<RDGTextureHandle, kTextureCount> texHandles{};
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            bufHandles[i] = graph.ImportBuffer(buffers[i].get(), BufferSyncState::Common(), BufferSyncState::Common());
        }
        for (uint32_t i = 0; i < kTextureCount; ++i) {
            texHandles[i] = graph.ImportTexture(textures[i].get(), TextureSyncState::ShaderRead(), TextureSyncState::ShaderRead());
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
        for (uint32_t i = 0; i < 8; ++i) pass.ReadTexture(texHandles[i], TextureSyncState::ShaderRead());
        for (uint32_t i = 0; i < kBufferCount; ++i) pass.ReadBuffer(bufHandles[i], BufferSyncState::Vertex());
        for (uint32_t i = 8; i < kTextureCount; ++i) pass.ReadTexture(texHandles[i], TextureSyncState::ShaderRead());
        // 扩桶重哈希后再对早期登记（< 16 项时）的 Buffer 声明只读状态合并，与对早期 Texture 重复读。
        pass.ReadBuffer(bufHandles[0], BufferSyncState::ShaderRead());
        pass.ReadTexture(texHandles[0], TextureSyncState::ShaderRead());
        graph.MarkOutput(color);
    };

    RunGraph();
    EXPECT_EQ(prepareResolved, kTextureCount);
    EXPECT_EQ(recordResolved, kTextureCount);
    EXPECT_TRUE(undeclaredRejected);
    // 验证 bufHandles[0] 在扩桶后合并的只读状态 Vertex | ShaderRead 出现在入口屏障中。
    bool sawMergedBufferState = false;
    for (const auto& barrier : _trace.Barriers) {
        if (const auto* bufBarrier = std::get_if<BarrierBufferDescriptor>(&barrier)) {
            if (bufBarrier->Target == buffers[0].get() &&
                bufBarrier->After == (MergeReadOnlyBufferSync(BufferSyncState::Vertex(), BufferSyncState::ShaderRead()))) {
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
        padding.push_back(make_unique<ByteBuffer>(BufferDescriptor{.Size = 16, .Usage = BufferUse::Resource}, _trace));
    }

    _setup = [&](RDGBuilder& graph) {
        const auto uav = graph.CreateBuffer({.Size = 16, .Usage = BufferUse::UnorderedAccess | BufferUse::Resource});
        const auto output = graph.CreateBuffer({.Size = 16, .Usage = BufferUse::UnorderedAccess});
        array<RDGBufferHandle, kPaddingBuffers> padHandles{};
        for (uint32_t i = 0; i < kPaddingBuffers; ++i) {
            padHandles[i] = graph.ImportBuffer(padding[i].get(), BufferSyncState::ShaderRead());
        }

        struct TraceData {
            Probe* TraceRef;
            const char* Label;
        };
        const auto record = +[](const TraceData& data, RDGComputePassContext&) noexcept {
            data.TraceRef->Executed.emplace_back(data.Label);
            return true;
        };

        graph.AddComputePass("init", TraceData{&_trace, "init"}, record).WriteBuffer(uav);

        // 不设 NeverCull：仅当同状态 Read + Write 正确合并 Write=true 并成为 LastWriter 时，该 Pass 才会被保留。
        auto update = graph.AddComputePass("update", TraceData{&_trace, "update"}, record);
        for (const auto handle : padHandles) {
            update.ReadBuffer(handle, BufferSyncState::ShaderRead());
        }
        update.ReadBuffer(uav, BufferSyncState::StorageRead(PipelineStage::ComputeShader));
        update.WriteBuffer(uav);

        graph.AddComputePass("consumer", TraceData{&_trace, "consumer"}, record)
            .ReadBuffer(uav, BufferSyncState::ShaderRead())
            .WriteBuffer(output);
        graph.MarkOutput(output);
    };

    RunGraph();
    EXPECT_EQ(_trace.Executed, (vector<string>{"init", "update", "consumer"}));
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
            auto [entry, inserted] = table.FindOrEmplace({.Index = 4095u, .Stages = PipelineStage::Copy, .Access = AccessFlag::CopyRead, .Read = true});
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
            if (!readHighIndex) target = graph.ImportBuffer(&sharedBuf, BufferSyncState::CopySource());
            for (uint32_t i = 0; i < 4095; ++i) {
                (void)graph.CreateBuffer({.Size = 64, .Usage = BufferUse::CopySource});
            }
            if (readHighIndex) target = graph.ImportBuffer(&sharedBuf, BufferSyncState::CopySource());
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
            ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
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

TEST(RDG, CopyBufferAndUploadBuffersValidateRangesAlignmentAndUsage) {
    FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<CallbackPipeline>(), 1).Unwrap();
    {
        RDGBuilder graph{scheduler->BeginFrame(), RDGDeviceConstraints{.BufferCopyAlignment = 4}};
        FakeBuffer src{32, BufferUse::CopySource};
        FakeBuffer dst{32, BufferUse::CopyDestination};
        const auto s = graph.ImportBuffer(&src, BufferSyncState::Common());
        const auto d = graph.ImportBuffer(&dst, BufferSyncState::Common());
        graph.CopyBuffer(s, 0, d, 0, 16);
        graph.CopyBuffer(s, 0, d, 0, 0);
        graph.MarkOutput(d);
        EXPECT_TRUE(graph.Compile());
        scheduler->RunFrame();
    }
    {
        RDGBuilder graph{scheduler->BeginFrame(), RDGDeviceConstraints{.BufferCopyAlignment = 4}};
        FakeBuffer both{32, BufferUse::CopySource | BufferUse::CopyDestination};
        const auto h = graph.ImportBuffer(&both, BufferSyncState::Common());
        graph.CopyBuffer(h, 0, h, 16, 16);
        EXPECT_FALSE(graph.Compile());
        scheduler->RunFrame();
    }
    {
        RDGBuilder graph{scheduler->BeginFrame(), RDGDeviceConstraints{.BufferCopyAlignment = 4}};
        FakeBuffer src{32, BufferUse::CopySource};
        FakeBuffer dst{32, BufferUse::CopyDestination};
        const auto s = graph.ImportBuffer(&src, BufferSyncState::Common());
        const auto d = graph.ImportBuffer(&dst, BufferSyncState::Common());
        graph.CopyBuffer(s, 2, d, 0, 16);
        EXPECT_FALSE(graph.Compile());
        scheduler->RunFrame();
    }
    {
        RDGBuilder graph{scheduler->BeginFrame(), RDGDeviceConstraints{.BufferCopyAlignment = 4}};
        FakeBuffer dst{32, BufferUse::CopyDestination};
        const auto d = graph.ImportBuffer(&dst, BufferSyncState::Common());
        const array<BufferRange, 1> ranges{BufferRange{0, 20}};
        const array<RDGBufferUploadDestination, 1> dests{RDGBufferUploadDestination{d, ranges}};
        const array<byte, 16> small{};
        graph.UploadBuffers(dests, RDGUploadSource::BorrowedBytes(small));
        EXPECT_FALSE(graph.Compile());
        scheduler->RunFrame();
    }
    {
        RDGBuilder graph{scheduler->BeginFrame(), RDGDeviceConstraints{.BufferCopyAlignment = 4}};
        FakeBuffer a{64, BufferUse::CopyDestination};
        FakeBuffer b{64, BufferUse::CopyDestination};
        const auto ha = graph.ImportBuffer(&a, BufferSyncState::Common());
        const auto hb = graph.ImportBuffer(&b, BufferSyncState::Common());
        const array<BufferRange, 2> rangesA{BufferRange{0, 16}, BufferRange{32, 16}};
        const array<BufferRange, 1> rangesB{BufferRange{8, 16}};
        const array<RDGBufferUploadDestination, 2> dests{
            RDGBufferUploadDestination{ha, rangesA},
            RDGBufferUploadDestination{hb, rangesB},
        };
        const array<byte, 48> payload{};
        graph.UploadBuffers(dests, RDGUploadSource::BorrowedBytes(payload));
        graph.MarkOutput(ha);
        graph.MarkOutput(hb);
        EXPECT_TRUE(graph.Compile());
        scheduler->RunFrame();
    }
}

TEST_F(RDGExecutionTest, ScatterUploadBuffersAndCopyBufferEmitExpectedCopiesAndBarriers) {
    auto a = GpuBuffer::Create(*_device, {.Size = 64, .Usage = BufferUse::CopySource | BufferUse::Vertex}).Unwrap();
    auto b = GpuBuffer::Create(*_device, {.Size = 64, .Usage = BufferUse::CopySource | BufferUse::Vertex}).Unwrap();
    auto c = GpuBuffer::Create(*_device, {.Size = 64, .Usage = BufferUse::Vertex}).Unwrap();
    array<byte, 48> payload{};
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = byte{static_cast<uint8_t>(i + 1)};
    const array<BufferRange, 2> rangesA{BufferRange{0, 16}, BufferRange{32, 16}};
    const array<BufferRange, 1> rangesB{BufferRange{16, 16}};
    const array<byte, 16> overlapPatch{byte{0xEE}};
    _setup = [&](RDGBuilder& graph) {
        const auto ha = graph.ImportPersistentOwned(a);
        const auto hb = graph.ImportPersistentOwned(b);
        const auto hc = graph.ImportPersistentOwned(c);
        const array<RDGBufferUploadDestination, 2> dests{
            RDGBufferUploadDestination{ha, rangesA},
            RDGBufferUploadDestination{hb, rangesB},
        };
        graph.UploadBuffers(dests, RDGUploadSource::BorrowedBytes(payload));
        graph.UploadBuffer(ha, 0, RDGUploadSource::BorrowedBytes(overlapPatch));
        graph.CopyBuffer(ha, 0, hc, 0, 64);
        graph.MarkOutput(hb);
        graph.MarkOutput(hc);
    };
    RunGraph();
    EXPECT_EQ(_trace.Copies, 5u);
    EXPECT_EQ(a->GetSubmittedState(), BufferSyncState::Common());
    EXPECT_EQ(b->GetSubmittedState(), BufferSyncState::Common());
    EXPECT_EQ(c->GetSubmittedState(), BufferSyncState::Common());
    _scheduler->WaitIdle();
}

}  // namespace radray::rdg_tests
