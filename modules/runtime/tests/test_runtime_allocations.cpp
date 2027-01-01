#include <radray/gpu/external_resource.h>
#include <radray/gpu/validation.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <gtest/gtest.h>
#include <radray/gpu/capabilities.h>

#include <radray/platform.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <utility>

#include <radray/intrusive_ptr.h>
#include <radray/nullable.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/rdg.h>
#include <radray/runtime/readback_queue.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/surface_presenter.h>
#include <radray/runtime/transient_parameter_pool.h>
#include <radray/types.h>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#endif

#include "test_fakes.h"

#ifdef RADRAY_PLATFORM_WINDOWS
#include <malloc.h>
#endif

// This standalone executable replaces global operator new/delete under RADRAY_ENABLE_MIMALLOC=OFF
// so O1/O2/M2 tests can count calling-thread allocations and deallocations directly.
namespace allocation_probe {

thread_local bool Enabled = false;
thread_local size_t Allocations = 0;
thread_local size_t Deallocations = 0;
thread_local size_t AllocatedBytes = 0;

void* Allocate(size_t size) {
    if (Enabled) {
        ++Allocations;
        AllocatedBytes += size;
    }
    if (void* result = std::malloc(std::max(size, size_t{1}))) return result;
    std::abort();
}

void Deallocate(void* ptr) noexcept {
    if (ptr != nullptr && Enabled) ++Deallocations;
    std::free(ptr);
}

void* AllocateAligned(size_t size, size_t alignment) {
    if (Enabled) {
        ++Allocations;
        AllocatedBytes += size;
    }
    size = std::max(size, size_t{1});
#ifdef RADRAY_PLATFORM_WINDOWS
    void* result = _aligned_malloc(size, alignment);
#else
    void* result = std::aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
#endif
    if (result != nullptr) return result;
    std::abort();
}

void DeallocateAligned(void* ptr) noexcept {
    if (ptr != nullptr && Enabled) ++Deallocations;
#ifdef RADRAY_PLATFORM_WINDOWS
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

struct Counts {
    size_t Allocations{0};
    size_t Deallocations{0};
    size_t AllocatedBytes{0};
};

template <class F>
Counts Measure(F&& callback) {
    Allocations = 0;
    Deallocations = 0;
    AllocatedBytes = 0;
    Enabled = true;
    callback();
    Enabled = false;
    return {Allocations, Deallocations, AllocatedBytes};
}

}  // namespace allocation_probe

void* operator new(size_t size) { return allocation_probe::Allocate(size); }
void* operator new[](size_t size) { return allocation_probe::Allocate(size); }
void operator delete(void* value) noexcept { allocation_probe::Deallocate(value); }
void operator delete[](void* value) noexcept { allocation_probe::Deallocate(value); }
void operator delete(void* value, size_t) noexcept { allocation_probe::Deallocate(value); }
void operator delete[](void* value, size_t) noexcept { allocation_probe::Deallocate(value); }
void* operator new(size_t size, std::align_val_t alignment) { return allocation_probe::AllocateAligned(size, static_cast<size_t>(alignment)); }
void* operator new[](size_t size, std::align_val_t alignment) { return allocation_probe::AllocateAligned(size, static_cast<size_t>(alignment)); }
void operator delete(void* value, std::align_val_t) noexcept { allocation_probe::DeallocateAligned(value); }
void operator delete[](void* value, std::align_val_t) noexcept { allocation_probe::DeallocateAligned(value); }
void operator delete(void* value, size_t, std::align_val_t) noexcept { allocation_probe::DeallocateAligned(value); }
void operator delete[](void* value, size_t, std::align_val_t) noexcept { allocation_probe::DeallocateAligned(value); }

namespace radray {
namespace {

class AllocFakeLayout final : public gpu::BindingGroupLayout {
public:
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    gpu::BindingGroupLayoutDescriptor GetDesc() const noexcept override { return {}; }
};

class AllocFakeDevice final : public test::FakeDevice {
public:
    AllocFakeDevice() {
        EnableHostBuffers = true;
        EnableTextures = true;
    }
    Nullable<unique_ptr<gpu::ShaderParameterSet>> CreateShaderParameterSet(const gpu::ShaderParameterSetDescriptor&) noexcept override {
        return make_unique<test::FakeParameterSet>();
    }
};

TEST(RuntimeAllocationsTest, O2ProbeCalibrationAndSteadyStateZeroAllocations) {
    // 1. Calibration: prove probe observes radray::unordered_map node allocation on emplace and deallocation on clear.
    unordered_map<uint64_t, uint64_t> calibrationMap;
    calibrationMap.reserve(64);
    const auto emplaceCounts = allocation_probe::Measure([&] { calibrationMap.emplace(1u, 42u); });
    EXPECT_GT(emplaceCounts.Allocations, 0u);
    const auto clearCounts = allocation_probe::Measure([&] { calibrationMap.clear(); });
    EXPECT_GT(clearCounts.Deallocations, 0u);

    // 2. O2 steady-state cycle on FrameSlot: BeginFrame + misses + hits + slot reset -> 0 allocs & 0 deallocs.
    auto device = make_shared<AllocFakeDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    auto layout = make_shared<AllocFakeLayout>();
    test::FakeBuffer buffer{65536, gpu::BufferUse::CBuffer};

    constexpr uint32_t kKeyCount = 32;
    vector<array<TransientParameterBinding, 2>> keys;
    keys.reserve(kKeyCount);
    for (uint32_t i = 0; i < kKeyCount; ++i) {
        keys.push_back({
            TransientParameterBinding{2, 0, gpu::ShaderBufferBinding{&buffer, {uint64_t{i} * 256, 256}, 0}},
            TransientParameterBinding{1, 0, gpu::ShaderBufferBinding{&buffer, {uint64_t{i} * 128, 128}, 0}}});
    }

    const auto runCycle = [&] {
        auto& slot = scheduler->BeginFrame();
        // Misses (unsorted input exercises sort + insert)
        for (uint32_t i = 0; i < kKeyCount; ++i) {
            ASSERT_TRUE(slot.AcquireParameterSet(layout, keys[i]));
        }
        // Hits
        for (uint32_t i = 0; i < kKeyCount; ++i) {
            ASSERT_TRUE(slot.AcquireParameterSet(layout, keys[i]));
        }
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };

    // Warmup
    for (uint32_t w = 0; w < 3; ++w) runCycle();

    const auto steady = allocation_probe::Measure([&] { runCycle(); });
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
    scheduler->WaitIdle();
}

TEST(RuntimeAllocationsTest, O1SteadyStateRdgBuildAndInlineGeneratorZeroGlobalAllocations) {
    auto device = make_shared<AllocFakeDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device, 64 * 1024};
    DynamicBufferArena uploads{*device, 64 * 1024};
    const string longRaster(48, 'R');
    const string longCompute(48, 'C');
    const string longCopy(48, 'P');
    const gpu::TextureDescriptor colorDesc{
        .Dim = gpu::TextureDimension::Dim2D,
        .Width = 4,
        .Height = 4,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleCount = 1,
        .Format = gpu::TextureFormat::RGBA8_UNORM,
        .Memory = gpu::MemoryType::DeviceLocal,
        .Usage = gpu::TextureUse::RenderTarget | gpu::TextureUse::Resource};

    const auto runFrame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto color = graph.CreateTexture(colorDesc);
        const auto dynBuf = graph.CreateDynamicBuffer(
            RDGDynamicBufferDescriptor{.MaxSize = 16, .Usage = gpu::BufferUse::CBuffer},
            RDGUploadSource::Generated(16, uint64_t{0xCAFEBABEULL},
                                       +[](const uint64_t& val, RDGUploadWriteContext& out) noexcept {
                                           std::memcpy(out.Bytes.data(), &val, sizeof(val));
                                           return true;
                                       }));
        graph.AddRasterPass(longRaster, uint32_t{1}, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; }).WriteColor(0, color, gpu::LoadAction::Clear, gpu::StoreAction::Store).ReadBuffer(dynBuf, gpu::BufferSyncState::CBuffer()).NeverCull();
        graph.AddComputePass(longCompute, uint32_t{2}, +[](const uint32_t&, RDGComputePassContext&) noexcept { return true; }).ReadBuffer(dynBuf, gpu::BufferSyncState::CBuffer()).NeverCull();
        graph.AddCopyPass(longCopy, uint32_t{3}, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; })
            .NeverCull();
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };

    // Warmup settles 128 KiB slot buffer, scratch pool chunks, transient pool, and upload arena.
    for (uint32_t w = 0; w < 4; ++w) runFrame();

    const auto steady = allocation_probe::Measure([&] { runFrame(); });
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
    scheduler->WaitIdle();
}

TEST(RuntimeAllocationsTest, RenderScopeChecksAllEighteenAttachmentsWithoutAllocating) {
    using namespace gpu;
    class ResolveDevice final : public test::FakeDevice {
    public:
        AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat, uint32_t) const noexcept override {
            return {.DepthModes = ResolveMode::SampleZero, .ColorAverage = true};
        }
    } device;
    device.EnableTextures = true;
    auto desc = TextureDescriptor{.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 8, .DepthOrArraySize = 8, .MipLevels = 1, .SampleCount = 4, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget};
    auto color = device.CreateTexture(desc).Unwrap();
    desc.SampleCount = 1;
    auto resolved = device.CreateTexture(desc).Unwrap();
    desc.Format = TextureFormat::D32_FLOAT;
    desc.Usage = TextureUse::DepthStencilWrite;
    auto resolvedDepth = device.CreateTexture(desc).Unwrap();
    desc.SampleCount = 4;
    auto depth = device.CreateTexture(desc).Unwrap();
    const auto view = [&](Texture* target, uint32_t layer, TextureViewUsage usage) {
        const auto texture = target->GetDesc();
        return device.CreateTextureView({target, texture.Dim, texture.Format, {layer, 1, 0, 1}, usage}).Unwrap();
    };
    array<unique_ptr<TextureView>, 8> sources, targets;
    array<RenderPassColorAttachment, 8> colors{};
    for (uint32_t i = 0; i < colors.size(); ++i) {
        sources[i] = view(color.get(), i, TextureViewUsage::RenderTarget);
        targets[i] = view(resolved.get(), i, TextureViewUsage::RenderTarget);
        colors[i] = {.View = sources[i].get(), .ResolveTarget = targets[i].get()};
    }
    auto ds = view(depth.get(), 0, TextureViewUsage::DepthWrite);
    auto target = view(resolvedDepth.get(), 0, TextureViewUsage::DepthWrite);
    const RenderPassBeginDescriptor scope{
        .Colors = colors,
        .DepthStencil = RenderPassDepthStencilAttachment{.View = ds.get(), .Resolve = DepthStencilResolveDescriptor{target.get(), ResolveMode::SampleZero}},
        .Width = 8,
        .Height = 8};
    const auto counts = allocation_probe::Measure([&] {
        const auto signature = ValidateRenderScope(scope, device);
        ASSERT_TRUE(signature);
        EXPECT_EQ(signature->Colors.size(), 8u);
        EXPECT_EQ(signature->DepthStencil, TextureFormat::D32_FLOAT);
        EXPECT_EQ(signature->Samples, 4u);
    });
    EXPECT_EQ(counts.Allocations, 0u);
    EXPECT_EQ(counts.Deallocations, 0u);
    colors.back().ResolveTarget = targets.front().get();
    EXPECT_FALSE(ValidateRenderScope(scope, device));
    colors.back().ResolveTarget = targets.back().get();
    colors.back().View = sources.front().get();
    EXPECT_FALSE(ValidateRenderScope(scope, device));
}

class RasterCommands final : public test::FakeCommandBuffer {
public:
    Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> BeginRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept override {
        return std::move(Encoder);
    }
    void EndRenderPass(unique_ptr<gpu::GraphicsCommandEncoder> encoder) noexcept override {
        auto& trace = static_cast<test::RecordingEncoder&>(*encoder);
        trace.Stencils.clear();
        trace.Order.clear();
        Encoder = std::move(encoder);
    }
    unique_ptr<gpu::GraphicsCommandEncoder> Encoder = make_unique<test::RecordingEncoder>();
};

TEST(RuntimeAllocationsTest, BatchedOwnershipAndReservedRasterStayInTheFrameSlot) {
    using namespace gpu;
    class Ownership final : public test::FakeExternalResourceExtensionBase {
    public:
        bool AcquireOwnership(CommandBuffer*, std::span<const ExternalResourceBarrier> batch) noexcept override {
            ++Acquires;
            return batch.size() == 1;
        }
        bool ReleaseOwnership(CommandBuffer*, std::span<const ExternalResourceBarrier> batch) noexcept override {
            ++Releases;
            return batch.size() == 2;
        }
        uint32_t Acquires{}, Releases{};
    };
    class RasterDevice final : public test::FakeDevice, public test::FakeVulkanExtensionBase {
    public:
        RasterDevice() { EnableTextures = true; }
        GpuBackend GetBackend() noexcept override { return GpuBackend::Vulkan; }
        Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
            if (name == VulkanExtension::ExtensionName()) return this;
            if (name == ExternalResourceExtension::ExtensionName()) return &External;
            return FakeDevice::QueryExtension(name);
        }
        Nullable<IntrusivePtr<RenderPassReservation>> PrepareRenderPass(const RenderPassBeginDescriptor& desc) noexcept override {
            if (!ValidateRenderScope(desc, *this)) return nullptr;
            ++Reservations;
            return FakeVulkanExtensionBase::PrepareRenderPass(desc);
        }
        Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override { return nullptr; }
        bool Submit(CommandQueue*, const CommandQueueSubmitDescriptor&, const VulkanSubmitDescriptor&) noexcept override { return false; }
        Ownership External;
        uint32_t Reservations{};
    };
    auto device = make_shared<RasterDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena uploads{*device};
    RasterCommands commands;
    test::FakeBuffer vertices{256, BufferUse::Vertex};
    test::FakeTexture source{{.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 8, .DepthOrArraySize = 3, .MipLevels = 2, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::CopySource}, device->OnTextureDestroyed};
    const auto frame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto input = graph.ImportTexture({.Target = &source, .InitialState = TextureSyncState::Common(), .FinalState = TextureSyncState::Common(), .Ownership = {true, true}});
        const auto geometry = graph.ImportBuffer({.Target = &vertices, .InitialState = BufferSyncState::Common(), .FinalState = BufferSyncState::Common(), .Ownership = {true, true}});
        graph.AddCopyPass("texture", 0, +[](const int&, RDGCopyPassContext&) noexcept { return true; }).ReadTexture(input).NeverCull();
        auto raster = graph.AddRasterPass("geometry", 0, +[](const int&, RDGRasterPassContext&) noexcept { return true; });
        for (uint32_t i = 0; i < 8; ++i) {
            const auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget});
            raster.WriteColor(i, color, LoadAction::Clear, StoreAction::Store);
        }
        raster.ReadBuffer(geometry, BufferSyncState::Vertex()).NeverCull();
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        commands.Begin();
        ASSERT_TRUE(compiled->Record(commands));
        commands.End();
        CommandBuffer* raw = &commands;
        ASSERT_TRUE(compiled->CreateSubmitPlan({&raw, 1}).Submit());
        compiled->CommitSubmittedStates();
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };
    for (int i = 0; i < 4; ++i) frame();
    const auto counts = allocation_probe::Measure([&] { for (int i = 0; i < 12; ++i) frame(); });
    EXPECT_EQ(device->Reservations, 16u);
    EXPECT_EQ(device->External.Acquires, 32u);
    EXPECT_EQ(device->External.Releases, 16u);
    EXPECT_EQ(counts.Allocations, 0u);
    EXPECT_EQ(counts.Deallocations, 0u);
    scheduler->WaitIdle();
}

TEST(RuntimeAllocationsTest, PixelLocalAcrossSixSlicesIncludingRecordAndPublish) {
    auto device = make_shared<AllocFakeDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena uploads{*device};
    RasterCommands commands;
    uint32_t layer = 0;
    const auto frame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto target = graph.CreateTexture({.Dim = gpu::TextureDimension::Dim2DArray, .Width = 8, .Height = 4, .DepthOrArraySize = 6, .MipLevels = 1, .SampleCount = 1, .Format = gpu::TextureFormat::RGBA8_UNORM, .Usage = gpu::TextureUse::RenderTarget | gpu::TextureUse::Resource});
        const RDGAttachmentSlice slice{0, layer++ % 6, 1};
        graph.AddClearColor(target, {}, slice);
        graph.AddRasterPass("snapshot", RDGPixelLocalToken{}, [&](RDGRasterPassBuilder& pass, RDGPixelLocalToken& token) {
            token = pass.ReadPixelLocalSnapshot(target, slice);
            pass.WriteColor(0, token).NeverCull(); }, +[](const RDGPixelLocalToken& token, RDGRasterPassContext& ctx) noexcept { return bool(ctx.ResolvePixelLocal(token)); });
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        commands.Begin();
        ASSERT_TRUE(compiled->Record(commands));
        commands.End();
        gpu::CommandBuffer* raw = &commands;
        ASSERT_TRUE(compiled->CreateSubmitPlan({&raw, 1}).Submit());
        compiled->CommitSubmittedStates();
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };
    for (int i = 0; i < 12; ++i) frame();
    const auto counts = allocation_probe::Measure([&] { for (int i = 0; i < 12; ++i) frame(); });
    EXPECT_EQ(counts.Allocations, 0u);
    EXPECT_EQ(counts.Deallocations, 0u);
    scheduler->WaitIdle();
}

TEST(RuntimeAllocationsTest, WholeArrayAndAlternatingSlicesWithTiledStages) {
    auto device = make_shared<AllocFakeDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena uploads{*device};
    RasterCommands commands;
    using namespace gpu;
    TiledPassLayoutDesc spec;
    spec.Attachments = {
        {.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear, .Store = StoreAction::Discard},
        {.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear}};
    spec.Stages = {{.Colors = {{0}}}, {.Colors = {{1}}, .Inputs = {{0}}}};
    const auto tiled = device->GetExtension<TiledPassExtension>();
    ASSERT_TRUE(tiled);
    auto layout = tiled->CreateTiledPassLayout(spec).Unwrap();
    uint32_t layer = 0;
    const auto frame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const TextureDescriptor desc{.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 4, .DepthOrArraySize = 256, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::Resource};
        const auto whole = graph.CreateTexture(desc);
        const auto sliced = graph.CreateTexture(desc);
        const RDGAttachmentSlice slice{0, (layer++ % 2) * 255u, 1};
        graph.AddClearColor(whole, {});
        graph.AddClearColor(sliced, {}, slice);
        const auto temp = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = desc.Format, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal, .Hints = ResourceHint::Memoryless});
        graph.AddTiledPass("two stages", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, temp).BindAttachment(1, sliced, slice).NeverCull();
            group.AddStage("produce", 0u, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; });
            group.AddStage("consume", 0u, +[](const uint32_t&, RDGRasterPassContext& ctx) noexcept { return bool(ctx.ResolvePixelLocal(0)); });
        });
        graph.AddRasterPass("sample array", 0u, +[](const uint32_t&, RDGRasterPassContext&) noexcept { return true; }).ReadTexture(whole).WriteColor(0, sliced, LoadAction::Load, StoreAction::Store, {}, slice).NeverCull();
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        commands.Begin();
        ASSERT_TRUE(compiled->Record(commands));
        commands.End();
        gpu::CommandBuffer* raw = &commands;
        ASSERT_TRUE(compiled->CreateSubmitPlan({&raw, 1}).Submit());
        compiled->CommitSubmittedStates();
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };
    for (int i = 0; i < 12; ++i) frame();
    const auto counts = allocation_probe::Measure([&] { for (int i = 0; i < 12; ++i) frame(); });
    EXPECT_EQ(counts.Allocations, 0u);
    EXPECT_EQ(counts.Deallocations, 0u);
    scheduler->WaitIdle();
}

TEST(RuntimeAllocationsTest, SteadyStateReadbackReusesRequestsAndStagingAcrossFrames) {
    auto device = make_shared<AllocFakeDevice>();
    device->Capabilities.Detail.GpuName.assign(64, 'G');
    device->Capabilities.Detail.DriverVersion.assign(64, 'D');
    DeviceContext context{device, &device->Queue};
    AsyncReadbackQueue reads{*device};
    auto source = device->CreateBuffer({.Size = 16, .Usage = gpu::BufferUse::CopySource}).Unwrap();
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device, 64};
    DynamicBufferArena uploads{*device, 64};
    auto texture = device->CreateTexture({.Dim = gpu::TextureDimension::Dim2D, .Width = 2, .Height = 2, .DepthOrArraySize = 1,
        .MipLevels = 1, .SampleCount = 1, .Format = gpu::TextureFormat::RGBA8_UNORM, .Usage = gpu::TextureUse::CopySource}).Unwrap();
    class CopyCommand final : public test::FakeCommandBuffer {
    public:
        bool CopyTextureToBufferRegion(const gpu::TextureToBufferCopyDescriptor&) noexcept override { return true; }
    } command;
    uint64_t id = 0;
    const auto runFrame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        const auto handle = graph.ImportBuffer(source.get(), gpu::BufferSyncState::CopySource());
        const auto color = graph.ImportTexture(texture.get(), gpu::TextureSyncState::CopySource());
        const auto bufferId = ++id, textureId = ++id;
        ASSERT_TRUE(reads.EnqueueBuffer(graph, bufferId, handle, 0, 16));
        ASSERT_TRUE(reads.EnqueueTexture(graph, textureId, color));
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        ASSERT_TRUE(compiled->Record(command));
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        reads.MarkSubmitted(id);
        array<byte, 16> data{};
        ReadbackResultInfo info{};
        for (auto request : {bufferId, textureId})
            EXPECT_EQ(reads.Poll(request, id, info, data.data(), data.size()), ReadbackStatus::Ready);
    };
    for (int frame = 0; frame < 4; ++frame) runFrame();
    const auto steady = allocation_probe::Measure(runFrame);
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
}

TEST(RuntimeAllocationsTest, M2SortVisibleCommandsAlreadySortedZeroAllocations) {
    MeshPassFrameDrawList list;
    constexpr uint32_t kCount = 256;
    list.VisibleCommands.reserve(kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
        list.VisibleCommands.push_back({.SortKey = uint64_t{i / 4} << 16, .FirstInstance = i});
    }
    const auto counts = allocation_probe::Measure([&] { list.SortVisibleCommands(); });
    EXPECT_EQ(counts.Allocations, 0u);
    EXPECT_EQ(counts.Deallocations, 0u);
    ASSERT_EQ(list.VisibleCommands.size(), kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
        EXPECT_EQ(list.VisibleCommands[i].FirstInstance, i);
    }
}

TEST(RuntimeAllocationsTest, C1SortEvenPassesDoesNotCopyLargeVisibleCapacityToScratch) {
    MeshPassFrameDrawList list;
    list.VisibleCommands.reserve(40000);
    for (uint32_t i = 0; i < 65; ++i) {
        const uint64_t b0 = (64u - i) & 0xFFu;
        const uint64_t b1 = ((i * 13u) & 0xFFu) << 8;
        list.VisibleCommands.push_back({.SortKey = 0x1122334455660000ULL | b1 | b0, .FirstInstance = i});
    }
    const auto counts = allocation_probe::Measure([&] { list.SortVisibleCommands(); });
    EXPECT_EQ(counts.Allocations, 1u);
    EXPECT_EQ(counts.Deallocations, 0u);
    EXPECT_GE(counts.AllocatedBytes, 65u * sizeof(VisibleMeshDrawCommand));
    EXPECT_LT(counts.AllocatedBytes, 4096u);
    EXPECT_GE(list.VisibleCommands.capacity(), 40000u);
}

TEST(RuntimeAllocationsTest, C1SortOddPassesPreservesReservationAndNextFrameZeroAllocations) {
    MeshPassFrameDrawList list;
    list.VisibleCommands.reserve(40000);
    for (uint32_t i = 0; i < 10000; ++i) {
        const uint64_t key = 0x1122334455667700ULL | ((uint64_t{i} * 73u + 19u) & 0xFFu);
        list.VisibleCommands.push_back({.SortKey = key, .FirstInstance = i});
    }
    list.SortVisibleCommands();
    ASSERT_GE(list.VisibleCommands.capacity(), 40000u);

    list.Clear();
    const auto steady = allocation_probe::Measure([&] {
        for (uint32_t i = 0; i < 20000; ++i) {
            const uint64_t b0 = (uint64_t{i} * 73u + 19u) & 0xFFu;
            const uint64_t b2 = (uint64_t{i} * 131u + 7u) & 0xFFu;
            const uint64_t b4 = (uint64_t{i} * 29u + 3u) & 0xFFu;
            const uint64_t key = 0x1122330055007700ULL | b0 | (b2 << 16) | (b4 << 32);
            list.VisibleCommands.push_back({.SortKey = key, .FirstInstance = i});
        }
        list.SortVisibleCommands();
    });
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
    EXPECT_GE(list.VisibleCommands.capacity(), 40000u);
}

TEST(RuntimeAllocationsTest, C4DenseBucketedRdgPassSteadyStateZeroGlobalAllocations) {
    auto device = make_shared<AllocFakeDevice>();
    DeviceContext context{device, &device->Queue};
    auto scheduler = FrameScheduler::Create(context, make_unique<test::CallbackPipeline>(), 1).Unwrap();
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device, 64 * 1024};
    DynamicBufferArena uploads{*device, 64 * 1024};

    constexpr uint32_t kBufferCount = 40;
    vector<unique_ptr<test::FakeBuffer>> buffers;
    buffers.reserve(kBufferCount);
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        buffers.push_back(make_unique<test::FakeBuffer>(64, gpu::BufferUse::Resource));
    }

    const auto runFrame = [&] {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot};
        auto pass = graph.AddComputePass("dense_bucketed", uint32_t{0}, +[](const uint32_t&, RDGComputePassContext&) noexcept { return true; });
        for (uint32_t i = 0; i < kBufferCount; ++i) {
            const auto handle = graph.ImportBuffer(buffers[i].get(), gpu::BufferSyncState::ShaderRead());
            pass.ReadBuffer(handle, gpu::BufferSyncState::ShaderRead());
        }
        pass.NeverCull();
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    };

    // 预热让 128 KiB 初始槽缓冲、scratch pool 与瞬态池进入稳态；40 项访问激活 AccessBuckets 64->128 扩桶均落在槽线性内存。
    for (uint32_t w = 0; w < 4; ++w) runFrame();
    const auto steady = allocation_probe::Measure([&] { runFrame(); });
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
    scheduler->WaitIdle();
}

#ifdef RADRAY_ENABLE_VULKAN
TEST(RuntimeAllocationsTest, SurfacePresenterSteadyStateZeroGlobalAllocations) {
    namespace vk = gpu::vulkan;
    struct FakeImages {
        uint32_t Count{};
        uint32_t Next{};
    };
    class ZeroAllocExtension final : public gpu::SwapChainExtension {
    public:
        ZeroAllocExtension()
            : Native(&Instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(this)),
              Queue(&Native, reinterpret_cast<VkQueue>(this), {}, gpu::QueueType::Direct, VK_QUEUE_GRAPHICS_BIT, {1, 1, 1}, 0) {
            auto& api = Native.Ftb;
            Native.PresentId = Native.LowLatency = true;
            Native.EnabledFeatures.Vulkan12.timelineSemaphore = VK_TRUE;
            api.vkCreateSemaphore = +[](VkDevice d, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
                *out = reinterpret_cast<VkSemaphore>(d);
                return VK_SUCCESS;
            };
            api.vkWaitSemaphores = +[](VkDevice, const VkSemaphoreWaitInfo*, uint64_t) { return VK_SUCCESS; };
            api.vkSetLatencySleepModeNV = +[](VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV*) { return VK_SUCCESS; };
            api.vkLatencySleepNV = +[](VkDevice, VkSwapchainKHR, const VkLatencySleepInfoNV*) { return VK_SUCCESS; };
            api.vkSetLatencyMarkerNV = +[](VkDevice, VkSwapchainKHR, const VkSetLatencyMarkerInfoNV*) {};
            api.vkGetLatencyTimingsNV = +[](VkDevice, VkSwapchainKHR, VkGetLatencyMarkerInfoNV* info) {
                if (!info->pTimings)
                    info->timingCount = 130;
                else
                    for (uint32_t i = 0; i < info->timingCount; ++i) info->pTimings[i].presentID = i + 1;
            };
            api.vkDestroyDevice = +[](VkDevice, const VkAllocationCallbacks*) {};
            api.vkDestroySemaphore = +[](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
            api.vkQueueWaitIdle = +[](VkQueue) { return VK_SUCCESS; };
            api.vkAcquireNextImageKHR = +[](VkDevice, VkSwapchainKHR chain, uint64_t, VkSemaphore, VkFence, uint32_t* index) {
                auto& imgs = *reinterpret_cast<FakeImages*>(chain);
                *index = imgs.Next++ % imgs.Count;
                return VK_SUCCESS;
            };
            api.vkGetSwapchainImagesKHR = +[](VkDevice, VkSwapchainKHR chain, uint32_t* count, VkImage* images) {
                *count = reinterpret_cast<FakeImages*>(chain)->Count;
                if (images) {
                    for (uint32_t i = 0; i < *count; ++i) images[i] = reinterpret_cast<VkImage>(uintptr_t{1} + i);
                }
                return VK_SUCCESS;
            };
            api.vkDestroySwapchainKHR = +[](VkDevice, VkSwapchainKHR chain, const VkAllocationCallbacks*) {
                delete reinterpret_cast<FakeImages*>(chain);
            };
            api.vkReleaseSwapchainImagesEXT = +[](VkDevice, const VkReleaseSwapchainImagesInfoEXT*) { return VK_SUCCESS; };
            api.vkQueuePresentKHR = +[](VkQueue, const VkPresentInfoKHR*) { return VK_SUCCESS; };
            api.vkWaitForPresentKHR = +[](VkDevice, VkSwapchainKHR, uint64_t, uint64_t) { return VK_SUCCESS; };
            api.vkCreateFence = +[](VkDevice device, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
                *fence = reinterpret_cast<VkFence>(device);
                return VK_SUCCESS;
            };
            api.vkGetFenceStatus = +[](VkDevice, VkFence) { return VK_SUCCESS; };
            api.vkResetFences = +[](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
            api.vkWaitForFences = +[](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; };
            api.vkDestroyFence = +[](VkDevice, VkFence, const VkAllocationCallbacks*) {};
        }
        gpu::SwapChainSurfaceSupport QuerySurfaceSupport(gpu::CommandQueue*, const gpu::NativeSurfaceHandle&) const noexcept override {
            return {.Status = gpu::SwapChainResultCode::Ok, .CanPresent = true};
        }
        gpu::SwapChainCreateResult CreateSwapChain(const gpu::SwapChainDescriptor& requested) noexcept override {
            auto desc = requested;
            desc.PresentQueue = &Queue;
            Native.PresentWait = true;
            Native.SwapChainMaintenance = true;
            auto chain = make_unique<vk::SwapChainVulkan>(&Native, nullptr, desc);
            chain->Config.LowLatency = desc.Vulkan && desc.Vulkan->EnableLowLatency;
            chain->Chain = reinterpret_cast<VkSwapchainKHR>(new FakeImages{desc.BackBufferCount});
            EXPECT_EQ(chain->CreateImages(VK_FORMAT_R8G8B8A8_UNORM, gpu::TextureFormat::RGBA8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), VK_SUCCESS);
            return {.Status = gpu::SwapChainResultCode::Ok, .Value = std::move(chain)};
        }
        vk::InstanceVulkanImpl Instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
        vk::DeviceVulkan Native;
        vk::QueueVulkan Queue;
    };
    class ZeroAllocFence final : public gpu::Fence {
    public:
        bool Signal(uint64_t value) noexcept override {
            Value = value;
            return true;
        }
        bool IsValid() const noexcept override { return true; }
        void Destroy() noexcept override {}
        void SetDebugName(std::string_view) noexcept override {}
        gpu::FenceStatus WaitForStatus(uint64_t value, uint64_t) noexcept override {
            return Value >= value ? gpu::FenceStatus::Completed : gpu::FenceStatus::Timeout;
        }
        uint64_t GetCompletedValue() const noexcept override { return Value; }
        void Wait(uint64_t) noexcept override {}
        uint64_t Value{};
    };
    class ZeroAllocDevice final : public test::FakeDevice, public test::FakeVulkanExtensionBase {
    public:
        ZeroAllocDevice() { EnableTextures = true; }
        Nullable<unique_ptr<gpu::Fence>> CreateFence() noexcept override { return make_unique<ZeroAllocFence>(); }
        gpu::GpuBackend GetBackend() noexcept override { return gpu::GpuBackend::Vulkan; }
        Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
            if (name == gpu::VulkanExtension::ExtensionName()) return this;
            return name == gpu::SwapChainExtension::ExtensionName() ? &_ext : nullptr;
        }
        bool Submit(gpu::CommandQueue* queue, const gpu::CommandQueueSubmitDescriptor& desc, const gpu::VulkanSubmitDescriptor&) noexcept override {
            return queue == &Queue && queue->Submit(desc);
        }
        Nullable<unique_ptr<gpu::VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override {
            ++_semId;
            return make_unique<vk::VulkanBinarySemaphoreVulkan>(
                make_unique<vk::LegacySemaphoreVulkan>(&_ext.Native, reinterpret_cast<VkSemaphore>(uintptr_t{_semId})));
        }
        Nullable<unique_ptr<gpu::CommandBuffer>> CreateCommandBuffer(gpu::CommandAllocator*) noexcept override {
            class Cmd final : public test::FakeCommandBuffer {
                Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> BeginRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept override {
                    return nullptr;
                }
            };
            return make_unique<Cmd>();
        }
        ZeroAllocExtension _ext;
        uint32_t _semId{};
    };
    class ZeroAllocPipeline final : public RenderGraphFramePipeline {
    public:
        using RenderGraphFramePipeline::RenderGraphFramePipeline;
        void Wait(FrameSlot& slot) noexcept override { slot.WaitCompletion(); }
        void ExtractFrameData(FrameSlot&) noexcept override {}
        void SetupGraph(RDGBuilder& graph, FrameSlot&) noexcept override {
            if (ActiveFrame && ActiveFrame->HasImage()) {
                (void)ActiveFrame->ImportToGraph(graph);
            }
        }
        bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
            if (auto sig = slot.ReserveCompletionSignal()) plan.AddSignalFence(sig->Target, sig->Value);
            return RenderGraphFramePipeline::SubmitFrame(slot, plan);
        }
        SurfaceFrame* ActiveFrame{nullptr};
    };

    auto device = make_shared<ZeroAllocDevice>();
    device->Queue.InspectSubmit = [](const gpu::CommandQueueSubmitDescriptor& desc) {
        for (const auto& s : desc.SignalFences) s.Target->Signal(s.Value);
    };
    DeviceContext context{device, &device->Queue};
    auto pipe = make_unique<ZeroAllocPipeline>(context, 3);
    auto* pipePtr = pipe.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipe), 3).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, device.get()}).Unwrap();
    SurfaceFrame frame;
    pipePtr->ActiveFrame = &frame;
    SurfaceFrameRequest request{.Width = 160, .Height = 120};
    auto pacer = presenter->GetPacer();

    const auto runCycle = [&] {
        const auto id = pacer.NextFrameId();
        ASSERT_EQ(pacer.Wait(request.Pacing, id), SurfacePacingStatus::Ready);
        pacer.SetMarker(id, gpu::LatencyMarker::SimulationStart);
        auto acquired = presenter->AcquireFrame(request, id);
        ASSERT_EQ(acquired.Status, SurfaceAcquireStatus::Acquired);
        frame = std::move(acquired.Frame);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
        if (pacer.GetLowLatencyState() == LowLatencySessionState::Active) {
            ASSERT_TRUE(pacer.QueryTiming(130));
        }
    };

    // 预热 3 个槽的线性 arena、scratch pool、命令缓冲与 PendingFences / SuccessfulIds 环形缓冲。
    for (int i = 0; i < 12; ++i) runCycle();

    const auto steady = allocation_probe::Measure([&] {
        for (int i = 0; i < 16; ++i) runCycle();
    });
    EXPECT_EQ(steady.Allocations, 0u);
    EXPECT_EQ(steady.Deallocations, 0u);
    presenter->Shutdown();
    for (bool supported : {true, false}) {
        device->CapabilitiesTable.Set(gpu::capabilities::LowLatency, supported);
        presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, device.get()}).Unwrap();
        pacer = presenter->GetPacer();
        request.Pacing.LowLatency.Mode = LowLatencyMode::Reflex;
        frame = presenter->AcquireFrame(request, pacer.NextFrameId()).Frame;
        ASSERT_TRUE(frame.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
        ASSERT_EQ(pacer.GetLowLatencyState(), supported ? LowLatencySessionState::Active : LowLatencySessionState::Fallback);
        for (int i = 0; i < 12; ++i) runCycle();
        const auto measured = allocation_probe::Measure([&] {
            for (int i = 0; i < 16; ++i) runCycle();
        });
        EXPECT_EQ(measured.Allocations, 0u);
        EXPECT_EQ(measured.Deallocations, 0u);
        presenter->Shutdown();
    }
}
#endif

}  // namespace
}  // namespace radray
