#include <radray/runtime/rdg.h>
#if defined(VOLK_H_) || defined(AMD_VULKAN_MEMORY_ALLOCATOR_H)
#error "The RDG API must not include Vulkan headers"
#endif
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <vulkan/vulkan_core.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/scope_guard.h>
#endif

#include "../../gpu_impl/tests/gpu_test_fixture.h"

#include <filesystem>
#include <span>
#include <tuple>
#include <gtest/gtest.h>

#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/types.h>
#include <radray/file.h>
#include <radray/shader/client.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/gpu_resource.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/readback_queue.h>
#include <radray/runtime/texture_asset.h>

namespace radray::rdg_upload_tests {
namespace {

using namespace gpu;

class UploadPipeline final : public RenderGraphFramePipeline {
public:
    UploadPipeline(DeviceContext& device, uint32_t slots, uint64_t pageSize = 1024 * 1024) : RenderGraphFramePipeline(device, slots, pageSize) {}
    std::function<void(RDGBuilder&, FrameSlot&)> Build;
    void Wait(FrameSlot& slot) noexcept override { slot.GetQueue().Wait(); }
    vector<RDGGpuTimingStatus> Retired;
    void OnFrameSlotRetired(FrameSlot&, const RDGGpuTimingSnapshot& snapshot) noexcept override {
        Retired.push_back(snapshot.Status);
    }

private:
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override { Build(graph, slot); }
};

struct BufferCopyData {
    RDGBufferHandle Source, Destination;
    uint64_t Size;
};

class GpuTimingTest : public gpu::test::BackendTest {};
TEST_P(GpuTimingTest, PublishesOnlyRequestedScopesWithSubmittedUserSequence) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    auto* runner = pipeline.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    runner->Build = [](RDGBuilder& graph, FrameSlot&) {
        const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = 16, .Height = 16, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget};
        graph.AddClearColor(graph.CreateTexture(desc), {});
        const auto live = graph.CreateTexture(desc);
        graph.AddClearColor(live, {});
        struct Load {};
        graph.AddRasterPass("load existing color", Load{}, +[](const Load&, RDGRasterPassContext&) noexcept { return true; })
            .WriteColor(0, live, gpu::LoadAction::Load, gpu::StoreAction::Store);
        graph.MarkOutput(live);
    };
    uint64_t id = 19;
    for (auto mode : {RDGGpuProfilingMode::FrameAndPasses, RDGGpuProfilingMode::FrameOnly, RDGGpuProfilingMode::Off}) {
        auto& slot = scheduler->BeginFrame();
        runner->SetGpuProfiling(slot, mode, ++id);
        const auto frameId = slot.GetFrameId();
        scheduler->RunFrame();
        scheduler->WaitIdle();
        scheduler->WaitIdle();
        ASSERT_EQ(runner->Retired.size(), id - 19);
        const auto result = runner->GetCompletedGpuTiming(slot);
        if (mode == RDGGpuProfilingMode::Off || !device.GetCapabilities().Features.TimestampQueries || !slot.GetQueue().GetTimestampValidBits()) {
            EXPECT_FALSE(result);
            EXPECT_EQ(runner->Retired.back(), mode == RDGGpuProfilingMode::Off ? RDGGpuTimingStatus::Off : RDGGpuTimingStatus::Unavailable);
        } else {
            ASSERT_TRUE(result);
            EXPECT_EQ(runner->Retired.back(), RDGGpuTimingStatus::Valid);
            EXPECT_EQ(result->UserSequence, id);
            EXPECT_EQ(result->FrameId, frameId);
            ASSERT_EQ(result->Passes.size(), mode == RDGGpuProfilingMode::FrameAndPasses ? 2u : 0u);
            if (!result->Passes.empty()) {
                EXPECT_EQ(result->Passes[0].Name, "ClearColor");
                EXPECT_EQ(result->Passes[1].Name, "load existing color");
            }
        }
    }
}
TEST_P(GpuTimingTest, ExternalQueryPoolSurvivesOverwriteAndIndependentCopyScheduling) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    if (!device.GetCapabilities().Features.TimestampQueries || !queue.GetTimestampValidBits()) GTEST_SKIP();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto queries = device.CreateQueryPool({QueryType::Timestamp, 2, "external RDG timestamps"}).Unwrap();
    auto result = gpu::test::CreateReadbackBuffer(device, 2 * sizeof(uint64_t)).Unwrap();
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto reset = graph.AddCopyPass("reset", queries.get(), +[](QueryPool* const& pool, RDGCopyPassContext& ctx) noexcept {
            ctx.GetCommandBuffer().ResetQueryPool(pool, 0, 2);
            return true;
        }).NeverCull().GetHandle();
        graph.AddOrderBarrier(reset);
        const auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget});
        const auto stamp = graph.AddRasterPass("timestamps", queries.get(), +[](QueryPool* const& pool, RDGRasterPassContext& ctx) noexcept {
            auto* commands = ctx.GetEncoder().GetCommandBuffer();
            commands->WriteTimestamp({pool, QueryPipelineStage::Top, 0});
            commands->WriteTimestamp({pool, QueryPipelineStage::Bottom, 1});
            return true;
        }).WriteColor(0, color, LoadAction::Clear, StoreAction::Store).NeverCull().GetHandle();
        graph.AddOrderBarrier(stamp);
        graph.AddClearColor(color, {});
        graph.MarkOutput(color);
        struct Resolve { QueryPool* Pool; RDGBufferHandle Output; };
        const auto output = graph.ImportBuffer(result.get(), BufferSyncState::Undefined(), BufferSyncState::HostRead());
        const auto resolve = graph.AddCopyPass("resolve", Resolve{queries.get(), output}, +[](const Resolve& data, RDGCopyPassContext& ctx) noexcept {
            const auto slice = ctx.ResolveBuffer(data.Output);
            ctx.GetCommandBuffer().ResolveQueryData({data.Pool, 0, 2, slice.Buffer.Get(), slice.Offset});
            return true;
        }).WriteBuffer(output).NeverCull().GetHandle();
        graph.AddOrderBarrier(resolve);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    scheduler->WaitIdle();
    const auto ticks = gpu::test::FromBytes<uint64_t>(gpu::test::MapAndRead(*result));
    ASSERT_EQ(ticks.size(), 2u);
    EXPECT_GT(ticks[0], 0u);
    EXPECT_GE(ticks[1], ticks[0]);
}
INSTANTIATE_TEST_SUITE_P(Backends, GpuTimingTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

class RDGQueueSyncTest : public gpu::test::GpuTest, public testing::WithParamInterface<GpuBackend> {};

TEST_P(RDGQueueSyncTest, SecondQueueReadsColorAfterResourceFenceAndSignalsCompletion) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected.Get();
    shared_ptr<Device> borrowed{&device, [](Device*) {}};
    DeviceContext producer{borrowed, &gpu::test::DirectQueue(device)};
    DeviceContext consumer{borrowed, device.GetCommandQueue(QueueType::Direct, 1).Get()};
    auto ready = device.CreateFence().Unwrap();
    auto done = device.CreateFence().Unwrap();
    auto image = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 4, .DepthOrArraySize = 1,
                                       .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM,
                                       .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    auto writer = make_unique<UploadPipeline>(producer, 1);
    writer->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto target = graph.ImportTexture({.Target = image.get(), .SignalFence = RDGFenceSync{ready.get(), 1}});
        graph.AddClearColor(target, {{0, 1, 0, 1}});
        graph.MarkOutput(target);
    };
    AsyncReadbackQueue readbacks{device};
    auto reader = make_unique<UploadPipeline>(consumer, 1);
    reader->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto source = graph.ImportTexture({.Target = image.get(), .InitialState = TextureSyncState::RenderTarget(), .WaitFence = RDGFenceSync{ready.get(), 1}});
        EXPECT_TRUE(readbacks.EnqueueTexture(graph, 1, source));
        graph.AddSignalFence(done.get(), 5);
    };
    auto writeFrames = FrameScheduler::Create(producer, std::move(writer), 1).Unwrap();
    auto readFrames = FrameScheduler::Create(consumer, std::move(reader), 1).Unwrap();
    writeFrames->RunFrame();
    readFrames->RunFrame();
    readbacks.MarkSubmitted(5);
    ASSERT_EQ(done->WaitForStatus(5, 5'000'000'000), FenceStatus::Completed);
    vector<byte> pixels(8 * 4 * 4);
    ReadbackResultInfo result{};
    ASSERT_EQ(readbacks.Poll(1, done->GetCompletedValue(), result, pixels.data(), pixels.size()), ReadbackStatus::Ready);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        EXPECT_EQ(pixels[i], byte{0});
        EXPECT_EQ(pixels[i + 1], byte{255});
        EXPECT_EQ(pixels[i + 2], byte{0});
        EXPECT_EQ(pixels[i + 3], byte{255});
    }
}

struct TextureLoadProgram {
    unique_ptr<BindingGroupLayout> Group;
    unique_ptr<PipelineLayout> Layout;
    unique_ptr<Shader> Code;
    unique_ptr<ComputePipelineState> Kernel;

    explicit TextureLoadProgram(Device& device) {
        const array bindings{
            BindingDescriptor{.BindingId = 0, .Kind = BindingKind::Texture, .Count = 1, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{GetBindingRegisterClass(BindingKind::Texture), 0, 0, D3D12BufferPlacement::Table}, .Vulkan = VulkanBindingDescriptor{0, 0}},
            BindingDescriptor{.BindingId = 1, .Kind = BindingKind::RWStructuredBuffer, .Count = 1, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{GetBindingRegisterClass(BindingKind::RWStructuredBuffer), 0, 0, D3D12BufferPlacement::Table}, .Vulkan = VulkanBindingDescriptor{0, 1}}};
        Group = device.CreateBindingGroupLayout({bindings}).Unwrap();
        const PipelineLayoutGroupDescriptor layoutGroup{0, Group.get()};
        const PushConstantDescriptor push{.PushId = 0, .Size = 16, .Stages = ShaderStage::Compute, .D3D12 = PushConstantDescriptor::D3D12Location{0, 0}, .Vulkan = PushConstantDescriptor::VulkanLocation{0}};
        Layout = device.CreatePipelineLayout({std::span{&layoutGroup, 1}, std::span{&push, 1}}).Unwrap();
        Code = gpu::test::LoadShader(device, "texture_upload", "LoadUploadedTexture", ShaderStage::Compute).Unwrap();
        Kernel = device.CreateComputePipelineState({.PipelineLayout = Layout.get(), .CS = ShaderEntry{Code.get(), "LoadUploadedTexture"}}).Unwrap();
    }
};

TEST_P(RDGQueueSyncTest, SecondQueueSamplesUploadedTextureAcrossReadAndCommonStates) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected;
    DeviceContext producer{device.shared_from_this(), &gpu::test::DirectQueue(device)};
    DeviceContext consumer{device.shared_from_this(), device.GetCommandQueue(QueueType::Direct, 1).Get()};
    TextureLoadProgram program{device};
    constexpr auto compute = TextureSyncState::ShaderRead(PipelineStage::ComputeShader);
    for (const auto state : {compute, TextureSyncState::ShaderRead(PipelineStage::PixelShader), TextureSyncState::Common()}) {
        SCOPED_TRACE(format_as(static_cast<PipelineStage>(state.Stages.value())));
        auto ready = device.CreateFence().Unwrap();
        auto done = device.CreateFence().Unwrap();
        const array<uint32_t, 4> texels{41, 137, 971, 2026};
        const TextureDescriptor desc{.Dim = TextureDimension::Dim2DArray, .Width = 2, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::R32_UINT, .Usage = TextureUse::CopyDestination | TextureUse::Resource};
        auto texture = device.CreateTexture(desc).Unwrap();
        auto view = device.CreateTextureView({texture.get(), desc.Dim, desc.Format, {0, 1, 0, 1}, TextureViewUsage::Resource}).Unwrap();
        auto output = device.CreateBuffer({.Size = sizeof(texels), .Usage = BufferUse::UnorderedAccess | BufferUse::CopySource}).Unwrap();
        auto parameters = device.CreateShaderParameterSet({program.Group.get()}).Unwrap();
        ASSERT_TRUE(parameters->Set(0, 0, view.get()));
        ASSERT_TRUE(parameters->Set(1, 0, ShaderBufferBinding{output.get(), {0, sizeof(texels)}, 4}));
        ASSERT_TRUE(parameters->FlushWrites());
        auto writer = make_unique<UploadPipeline>(producer, 1);
        writer->Build = [&](RDGBuilder& graph, FrameSlot&) {
            auto target = graph.ImportTexture({.Target = texture.get(), .FinalState = state, .SignalFence = RDGFenceSync{ready.get(), 1}});
            graph.UploadTexture(target, {.Width = 2, .Height = 2}, RDGTextureUploadSource::BorrowedBytes(std::as_bytes(std::span{texels}), 8));
            graph.MarkOutput(target);
        };
        AsyncReadbackQueue readbacks{device};
        auto reader = make_unique<UploadPipeline>(consumer, 1);
        reader->Build = [&](RDGBuilder& graph, FrameSlot&) {
            const auto source = graph.ImportTexture({.Target = texture.get(), .InitialState = state, .WaitFence = RDGFenceSync{ready.get(), 1}});
            const auto result = graph.ImportBuffer(output.get(), BufferSyncState::Undefined());
            struct Data {
                ComputePipelineState* Kernel;
                ShaderParameterSet* Parameters;
            };
            graph.AddComputePass("read after wait", Data{program.Kernel.get(), parameters.get()}, +[](const Data& data, RDGComputePassContext& ctx) noexcept {
                auto& encoder = ctx.GetEncoder();
                encoder.BindComputePipelineState(data.Kernel);
                encoder.BindShaderParameterSet(0, data.Parameters);
                const array<uint32_t, 4> selection{0, 0, 2, 0};
                if (!encoder.SetPushConstants(0, 0, std::as_bytes(std::span{selection}))) return false;
                encoder.Dispatch(2, 2, 1);
                return true; }).ReadTexture(source).WriteBuffer(result);
            EXPECT_TRUE(readbacks.EnqueueBuffer(graph, 1, result, 0, sizeof(texels)));
            graph.AddSignalFence(done.get(), 1);
        };
        auto writeFrames = FrameScheduler::Create(producer, std::move(writer), 1).Unwrap();
        auto readFrames = FrameScheduler::Create(consumer, std::move(reader), 1).Unwrap();
        ASSERT_EQ(writeFrames->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(readFrames->RunFrame(), FrameRunResult::Submitted);
        readbacks.MarkSubmitted(1);
        ASSERT_EQ(done->WaitForStatus(1, 5'000'000'000), FenceStatus::Completed);
        ReadbackResultInfo info{};
        array<uint32_t, 4> result{};
        auto bytes = std::as_writable_bytes(std::span{result});
        ASSERT_EQ(readbacks.Poll(1, done->GetCompletedValue(), info, bytes.data(), bytes.size()), ReadbackStatus::Ready);
        EXPECT_EQ(result, texels);
    }
}

INSTANTIATE_TEST_SUITE_P(Backends, RDGQueueSyncTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

struct PixelLocalProgram {
    unique_ptr<Shader> Vertex, Pixel;
    unique_ptr<BindingGroupLayout> Group;
    unique_ptr<PipelineLayout> Layout;

    std::optional<TiledStageTarget> Target;

    unique_ptr<GraphicsPipelineState> Pipeline;
};

void CreateArrayProgram(Device& device, const shader::Client& compiler, uint32_t step, TextureFormat depthFormat, uint32_t samples, PixelLocalProgram& program) {
    const auto library = std::filesystem::path{RADRAY_SHADERLIB_DIR};
    const auto bytes = ReadBinaryFile(library.parent_path() / "modules/runtime/tests/pixel_local_array.hlsl");
    ASSERT_TRUE(bytes);
    const array includes{library};
    vector<shader::Define> defines{{"STEP", radray::format("{}", step)}, {"SAMPLES", radray::format("{}", samples)}};
    const bool d3d = device.GetBackend() == GpuBackend::D3D12;
    const auto target = d3d ? shader::ShaderTargetMask::DXIL : shader::ShaderTargetMask::SPIRV;
    const bool native = program.Target && program.Target->Layout->IsNativeTiled();
    if (native) defines.push_back({"RR_NATIVE_PIXEL_LOCAL", "1"});
    const auto contract = compiler.DiscoverSourceContract({"pixel_local_array.hlsl", *bytes, defines, target}, includes);
    ASSERT_TRUE(contract.Succeeded()) << contract.Diagnostics;
    const auto result = compiler.CompileVariant({.SourceName = "pixel_local_array.hlsl", .RootSource = *bytes, .Defines = defines, .Assignments = {}, .Targets = target, .ExpectedContract = contract.Value->Hash}, includes);
    ASSERT_TRUE(result.Succeeded()) << result.Diagnostics;
    for (const auto& entry : result.Value->front().Stages) {
        const bool vs = entry.Stage == shader::ShaderStage::Vertex;
        auto shader = device.CreateShader({entry.Bytecode, d3d ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV, vs ? ShaderStage::Vertex : ShaderStage::Pixel});
        ASSERT_TRUE(shader);
        (vs ? program.Vertex : program.Pixel) = shader.Release();
    }
    vector<BindingDescriptor> bindings;
    const uint32_t count = step == 0 ? 0 : (step == 1 || step == 4) ? 2
                                                                    : 1;
    for (uint32_t i = 0; i < count; ++i) bindings.push_back({.BindingId = i, .Kind = BindingKind::Texture, .Stages = ShaderStage::Pixel, .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, i}, .Vulkan = VulkanBindingDescriptor{0, i}});
    if (native && step == 3) {
        bindings.front().Vulkan->InputAttachmentIndex = 0;
        bindings.front().Vulkan->MultisampledInput = samples > 1;
    } else if (step == 4) {
        bindings[0].Vulkan = VulkanBindingDescriptor{.Binding = 3, .InputAttachmentIndex = 0};
        bindings[1].Vulkan = VulkanBindingDescriptor{.Binding = 7, .InputAttachmentIndex = 2, .InputType = VulkanBindingDescriptor::InputAttachmentType::Uint};
    }
    vector<PipelineLayoutGroupDescriptor> groups;
    if (count) {
        auto group = device.CreateBindingGroupLayout({bindings});
        ASSERT_TRUE(group);
        program.Group = group.Release();
        groups.push_back({0, program.Group.get()});
    }
    auto layout = device.CreatePipelineLayout({groups});
    ASSERT_TRUE(layout);
    program.Layout = layout.Release();
    auto primitive = PrimitiveState::Default();
    primitive.Cull = CullMode::None;
    primitive.UnclippedDepth = false;
    auto multi = MultiSampleState::Default();
    multi.Count = step == 2 ? 1 : samples;
    const auto color = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
    std::optional<DepthStencilState> depth;
    if (step < 2) {
        depth = DepthStencilState::Default();
        depth->Format = depthFormat;
        depth->DepthTestEnable = true;
        depth->DepthWriteEnable = step == 0;
        depth->DepthCompare = step == 0 ? CompareFunction::Always : CompareFunction::LessEqual;
        if (step == 1 && GetTextureFormatAspects(depthFormat).HasFlag(TextureAspect::Stencil)) {
            depth->Stencil = StencilState::Default();
            depth->Stencil->Front.PassOp = depth->Stencil->Back.PassOp = StencilOperation::Replace;
        }
    }
    GraphicsPipelineStateDescriptor desc{.PipelineLayout = program.Layout.get(), .VS = ShaderEntry{program.Vertex.get(), "VSMain"}, .PS = ShaderEntry{program.Pixel.get(), "PSMain"}, .Primitive = primitive, .DepthStencil = depth, .MultiSample = multi, .ColorTargets = {&color, 1}};
    Nullable<unique_ptr<GraphicsPipelineState>> pipeline = nullptr;

    if (program.Target)
        pipeline = program.Target->Layout->CreatePipeline(desc, program.Target->Index);
    else

        pipeline = device.CreateGraphicsPipelineState(desc);
    ASSERT_TRUE(pipeline);
    program.Pipeline = pipeline.Release();
}

#ifdef RADRAY_ENABLE_VULKAN
class VulkanRDGTest : public gpu::test::GpuTest {};

bool RecordEmptySubpass(const uint32_t&, RDGRasterPassContext&) noexcept {
    return true;
}

static_assert(!std::is_copy_constructible_v<RDGTiledPassBuilder> && !std::is_move_constructible_v<RDGTiledPassBuilder>);
static_assert(!std::is_copy_constructible_v<RDGTiledStageBuilder> && !std::is_move_constructible_v<RDGTiledStageBuilder>);

class VulkanBoundaryTest : public gpu::test::GpuTest {
protected:
    void Readback(vulkan::DependencyModeVulkan mode, bool dependency);
    void Multiview(bool finalState, bool sparse = false);
    void Snapshot(bool live);
    void Timestamp(bool recorded);
    void StoreToCompute(vulkan::DependencyModeVulkan mode);
};

void VulkanBoundaryTest::Multiview(bool finalState, bool sparse) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    const auto layers = sparse ? 3u : 2u;
    const auto image = device->CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 8, .DepthOrArraySize = layers, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget | TextureUse::CopySource | TextureUse::Resource}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    const RenderPassDescriptionVulkan desc{.Attachments = {{.Format = fmt, .Load = LoadAction::Clear, .Initial = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}},
                                           .Subpasses = {{.Colors = {{0}}, .ViewMask = 1}, {.ViewMask = 1u << (layers - 1)}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP();
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.ImportTexture({.Target = image.get(), .FinalState = finalState ? std::optional{TextureSyncState::ShaderRead()} : std::nullopt, .Subresources = &states});
        graph.AddClearColor(texture, {}, RDGAttachmentSlice{0, 1, layers - 1});
        const auto pass = graph.AddTiledPass("two masks", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture, {0, 0, layers}).NeverCull();
            group.AddStage("write", 0u, RecordEmptySubpass);
            group.AddStage("other", 0u, RecordEmptySubpass);
        });
        graph.AddOrderBarrier(pass);
        graph.MarkOutput(texture);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    // The final transition changes the layout. The scope still describes the store.
    auto stored = TextureSyncState::RenderTarget();
    stored.Layout = TextureLayout::CopySource;
    EXPECT_EQ(states.Get(0, 0, TextureAspect::Color)->Sync, finalState ? TextureSyncState::ShaderRead() : stored);
    if (sparse) {
        EXPECT_TRUE(states.Get(0, 1, TextureAspect::Color)->Defined);
        EXPECT_TRUE(states.Get(0, 1, TextureAspect::Color)->Sync == TextureSyncState::RenderTarget());
    }
    EXPECT_TRUE(states.Get(0, layers - 1, TextureAspect::Color)->Defined);
    const TextureSyncState transitioned{PipelineStage::AllGraphics, AccessFlag::MemoryRead | AccessFlag::MemoryWrite, TextureLayout::CopySource};
    EXPECT_EQ(states.Get(0, layers - 1, TextureAspect::Color)->Sync, finalState ? TextureSyncState::ShaderRead() : transitioned);
}

TEST_F(VulkanBoundaryTest, TwoViewMasks) { Multiview(false); }
TEST_F(VulkanBoundaryTest, TwoViewMasksThenRead) { Multiview(true); }

TEST_F(VulkanBoundaryTest, SparseTransitionMaskLeavesTheHoleInItsOriginalLayout) { Multiview(false, true); }

TEST_F(VulkanBoundaryTest, UnusedSlot) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    const auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    auto sampledDesc = image->GetDesc();
    sampledDesc.Usage = TextureUse::Resource;
    auto sampled = device->CreateTexture(sampledDesc).Unwrap();
    TextureStateTable sampledStates{sampledDesc};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = fmt, .Initial = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
                                                                           {.Format = fmt, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                           .Subpasses = {{}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.ImportTexture({.Target = image.get(), .Subresources = &states});
        const auto unused = graph.ImportTexture({.Target = sampled.get(), .Subresources = &sampledStates});
        graph.AddClearColor(texture, {});
        const auto pass = graph.AddTiledPass("unused", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture).BindAttachment(1, unused).NeverCull();
            group.AddStage("none", 0u, RecordEmptySubpass);
        });
        graph.AddOrderBarrier(pass);
        graph.MarkOutput(texture);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    for (uint32_t frame = 0; frame < 3; ++frame) ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    const TextureSyncState transitioned{PipelineStage::AllGraphics, AccessFlag::MemoryRead | AccessFlag::MemoryWrite, TextureLayout::CopySource};
    EXPECT_EQ(states.Get(0, 0, TextureAspect::Color)->Sync, transitioned);
    EXPECT_TRUE(states.Get(0, 0, TextureAspect::Color)->Defined);
    EXPECT_EQ(sampledStates.Get(0, 0, TextureAspect::Color)->Sync.Layout, TextureLayout::ShaderRead);
    EXPECT_FALSE(sampledStates.Get(0, 0, TextureAspect::Color)->Defined);
}

void VulkanBoundaryTest::Readback(vulkan::DependencyModeVulkan mode, bool dependency) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc{.Attachments = {{.Format = fmt, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}},
                                     .Subpasses = {{.Colors = {{0}}}},
                                     .Mode = mode};
    if (dependency) desc.Dependencies.push_back({0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT});
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    AsyncReadbackQueue readbacks{*device};
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget | TextureUse::CopySource});
        graph.AddTiledPass("source", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture);
            group.AddStage("clear", 0u, RecordEmptySubpass);
        });
        EXPECT_TRUE(readbacks.EnqueueTexture(graph, 1, texture));
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
}

TEST_F(VulkanBoundaryTest, ManualToCopy) { Readback(vulkan::DependencyModeVulkan::Manual, false); }
TEST_F(VulkanBoundaryTest, AutoToCopy) { Readback(vulkan::DependencyModeVulkan::Automatic, false); }
TEST_F(VulkanBoundaryTest, ManualToCopyWithDependency) { Readback(vulkan::DependencyModeVulkan::Manual, true); }

TEST_F(VulkanBoundaryTest, RejectLateStageMutation) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    const auto layout = RenderPassLayoutVulkan::Create(*device, {.Subpasses = {{}}}).Unwrap();
    RDGBuilder graph{slot};
    graph.AddTiledPass("test", layout, [&](RDGTiledPassBuilder& group) {
        group.SetExtent(4, 4).NeverCull().AddStage("ok", 0u, [&](RDGTiledStageBuilder&, uint32_t&) { group.AddStage("reentrant", 1u, RecordEmptySubpass); }, RecordEmptySubpass);
    });
    EXPECT_FALSE(graph.Compile());
}

TEST_F(VulkanBoundaryTest, RejectsMissingRecordCallbackBeforePrepare) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto frames = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    RDGBuilder graph{frames->BeginFrame()};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Subpasses = {{}}}).Unwrap();
    graph.AddTiledPass("missing callback", layout, [](RDGTiledPassBuilder& group) {
        group.SetExtent(4, 4).NeverCull().AddStage("empty", 0u, static_cast<decltype(&RecordEmptySubpass)>(nullptr));
    });
    EXPECT_FALSE(graph.Compile());
}

TEST_F(VulkanBoundaryTest, RejectLateResourceMutation) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    const auto layout = RenderPassLayoutVulkan::Create(*device, {.Subpasses = {{}}}).Unwrap();
    RDGBuilder graph{slot};
    const auto buffer = graph.CreateBuffer({.Size = 64, .Usage = BufferUse::Resource});
    graph.AddTiledPass("test", layout, [&](RDGTiledPassBuilder& group) {
        group.SetExtent(4, 4).NeverCull().AddStage("uninitialized", 0u, [&](RDGTiledStageBuilder& sub, uint32_t&) { sub.ReadBuffer(buffer, BufferSyncState::ShaderRead()); }, RecordEmptySubpass);
    });
    EXPECT_FALSE(graph.Compile());
}

TEST_F(VulkanBoundaryTest, DontCareDepth) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::D32_FLOAT;
    const auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::DepthStencilWrite | TextureUse::DepthStencilRead | TextureUse::Resource}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = fmt, .Load = LoadAction::DontCare, .Store = StoreAction::Store, .Initial = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}},
                                                           .Subpasses = {{.DepthStencil = {0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.ImportTexture({.Target = image.get(), .FinalState = TextureSyncState::DepthStencilRead(), .Subresources = &states});
        graph.AddClearDepthStencil(texture, {}, true, false);
        const auto pass = graph.AddTiledPass("dontcare", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture).NeverCull();
            group.AddStage("readonly", 0u, RecordEmptySubpass);
        });
        graph.AddOrderBarrier(pass);
        graph.MarkOutput(texture);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    EXPECT_FALSE(states.Get(0, 0, TextureAspect::Depth)->Defined);
}

void VulkanBoundaryTest::Snapshot(bool live) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena dynamic{*device};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    pool.BeginFrame();
    staging.BeginFrame();
    dynamic.BeginFrame();
    const auto fmt = TextureFormat::RGBA8_UNORM;
    const auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = fmt, .Load = LoadAction::Clear}}, .Subpasses = {{.Colors = {{0}}}}}).Unwrap();
    RDGBuilder graph{slot};
    const auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget, .Hints = ResourceHint::Memoryless});
    graph.AddTiledPass("transient", layout, [&](RDGTiledPassBuilder& group) {
        group.BindAttachment(0, color);
        group.AddStage("clear", 0u, RecordEmptySubpass);
    });
    auto writer = graph.AddRasterPass("read snapshot", 0u, RecordEmptySubpass);
    writer.WriteColor(0, writer.ReadPixelLocalSnapshot(color));
    if (live)
        writer.NeverCull();
    else {
        graph.AddClearColor(color, {});
        graph.MarkOutput(color);
    }
    auto compiled = graph.Compile();
    if (live) {
        EXPECT_FALSE(compiled);
        return;
    }
    ASSERT_TRUE(compiled);
    EXPECT_EQ(compiled->GetRecordedPassNames(), (vector<string>{"ClearColor"}));
    EXPECT_EQ(graph.GetTextureDescriptor(color)->Usage, TextureUse::RenderTarget);
    EXPECT_TRUE(compiled->Prepare(slot, pool, staging, dynamic));
}

TEST_F(VulkanBoundaryTest, TransientSnapshot) { Snapshot(true); }
TEST_F(VulkanBoundaryTest, CulledSnapshot) { Snapshot(false); }

TEST_F(VulkanBoundaryTest, RecordUsesPreparedRenderPassesOnFirstAndReusedFrames) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    auto* native = static_cast<vulkan::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device.Get()).Get());
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena dynamic{*device};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto layout = vulkan::RenderPassLayoutVulkan::Create(*device, {.Subpasses = {{}, {}}}).Unwrap();
    for (int frame = 0; frame < 2; ++frame) {
        SCOPED_TRACE(frame);
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        dynamic.BeginFrame();
        RDGBuilder graph{slot};
        const auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget});
        graph.AddClearColor(color, {});
        graph.MarkOutput(color);
        graph.AddTiledPass("prepared", layout, [&](RDGTiledPassBuilder& group) {
            group.SetExtent(4, 4).NeverCull();
            group.AddStage("first", 0u, RecordEmptySubpass);
            group.AddStage("second", 0u, RecordEmptySubpass);
        });
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, dynamic));
        auto recording = gpu::test::BeginRecording(*device);
        {
            auto& dispatch = native->Ftb;
            const auto pass = dispatch.vkCreateRenderPass2;
            const auto pipelines = dispatch.vkCreateGraphicsPipelines;
            auto restore = MakeScopeGuard([&] {
                dispatch.vkCreateRenderPass2 = pass;
                dispatch.vkCreateGraphicsPipelines = pipelines;
            });
            dispatch.vkCreateRenderPass2 = +[](VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*) {
                ADD_FAILURE() << "vkCreateRenderPass2 during Record";
                return VK_ERROR_INITIALIZATION_FAILED;
            };
            dispatch.vkCreateGraphicsPipelines = +[](VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*) {
                ADD_FAILURE() << "vkCreateGraphicsPipelines during Record";
                return VK_ERROR_INITIALIZATION_FAILED;
            };
            ASSERT_TRUE(compiled->Record(*recording.Commands));
        }
        gpu::test::SubmitAndWait(*device, recording);
        compiled->CommitSubmittedStates();
        scheduler->WaitIdle();
    }
}

TEST_F(VulkanBoundaryTest, PartialClear) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    const auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = fmt, .Load = LoadAction::Clear, .Initial = VK_IMAGE_LAYOUT_UNDEFINED, .Final = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}},
                                                           .Subpasses = {{.Colors = {{0}}}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.ImportTexture({.Target = image.get(), .Subresources = &states});
        graph.AddClearColor(texture, {});
        const auto pass = graph.AddTiledPass("unused", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture).SetRenderArea({0, 0, 4, 4}).NeverCull();
            group.AddStage("none", 0u, RecordEmptySubpass);
        });
        graph.AddOrderBarrier(pass);
        graph.MarkOutput(texture);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    EXPECT_FALSE(states.Get(0, 0, TextureAspect::Color)->Defined);
}

void VulkanBoundaryTest::Timestamp(bool recorded) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena dynamic{*device};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    pool.BeginFrame();
    staging.BeginFrame();
    dynamic.BeginFrame();
    const auto layout = RenderPassLayoutVulkan::Create(*device, {.Subpasses = {{}, {}}}).Unwrap();
    RDGBuilder graph{slot};
    graph.AddTiledPass("no timestamps", layout, [&](RDGTiledPassBuilder& group) {
        group.SetExtent(4, 4).NeverCull();
        group.AddStage("first", 0u, RecordEmptySubpass);
        group.AddStage("second", 0u, RecordEmptySubpass);
    });
    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    ASSERT_TRUE(compiled->Prepare(slot, pool, staging, dynamic));
    if (!device->GetCapabilities().Features.TimestampQueries || !slot.GetQueue().GetTimestampValidBits()) GTEST_SKIP();
    auto poolA = device->CreateQueryPool({QueryType::Timestamp, 6, "A"}).Unwrap();
    auto poolB = device->CreateQueryPool({QueryType::Timestamp, 6, "B"}).Unwrap();
    auto destination = gpu::test::CreateReadbackBuffer(*device, 6 * sizeof(uint64_t)).Unwrap();
    auto rec = gpu::test::BeginRecording(*device);
    rec.Commands->ResetQueryPool(poolA.get(), 0, 6);
    rec.Commands->ResetQueryPool(poolB.get(), 0, 6);
    rec.Commands->WriteTimestamp({poolA.get(), QueryPipelineStage::Top, 0});
    rec.Commands->WriteTimestamp({poolB.get(), QueryPipelineStage::Top, 0});
    ASSERT_TRUE(compiled->Record(*rec.Commands, recorded ? poolA.get() : nullptr));
    rec.Commands->WriteTimestamp({poolA.get(), QueryPipelineStage::Bottom, 1});
    rec.Commands->WriteTimestamp({poolB.get(), QueryPipelineStage::Bottom, 1});
    EXPECT_FALSE(compiled->ResolveTimestamps(*rec.Commands, *poolB, *destination));
    auto small = gpu::test::CreateReadbackBuffer(*device, 5 * sizeof(uint64_t)).Unwrap();
    EXPECT_FALSE(compiled->ResolveTimestamps(*rec.Commands, *poolA, *small));
    EXPECT_EQ(compiled->ResolveTimestamps(*rec.Commands, *poolA, *destination), recorded);
    rec.Commands->End();
    // The intentionally unused second pool contains no subpass timestamps.
}

TEST_F(VulkanBoundaryTest, ResolveOtherPool) { Timestamp(true); }
TEST_F(VulkanBoundaryTest, ResolveWithoutPassQueries) { Timestamp(false); }

TEST_F(VulkanBoundaryTest, ShortViewMaskAttachment) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    const RenderPassDescriptionVulkan desc{.Attachments = {{.Format = fmt, .Load = LoadAction::Clear}},
                                           .Subpasses = {{.Colors = {{0}}, .ViewMask = 1}, {.ViewMask = 2}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP();
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    RDGBuilder graph{slot};
    const auto texture = graph.CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget});
    graph.AddTiledPass("two masks, one layer", layout, [&](RDGTiledPassBuilder& group) {
        group.BindAttachment(0, texture, {0, 0, 1}).NeverCull();
        group.AddStage("write", 0u, RecordEmptySubpass);
        group.AddStage("other", 0u, RecordEmptySubpass);
    });
    EXPECT_FALSE(graph.Compile());
}

TEST_F(VulkanBoundaryTest, HandsOffInputOnlyLayoutAndCommitsAfterSubmission) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::CopySource | TextureUse::PixelLocal};
    auto image = device->CreateTexture(desc).Unwrap();
    ASSERT_FALSE(image->GetDesc().Usage.HasFlag(TextureUse::Resource));
    TextureStateTable states{desc};
    auto producer = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = format, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                             .Subpasses = {{.Colors = {{0}}}}})
                        .Unwrap();
    auto consumer = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = format, .Load = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}},
                                                             .Subpasses = {{.Inputs = {{0}}}},
                                                             .Mode = DependencyModeVulkan::Manual})
                        .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    bool first = true;
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto texture = graph.ImportTexture({.Target = image.get(), .Subresources = &states});
        if (!first) states.SetAll({});  // Import snapshots the producer's submitted state.
        graph.AddTiledPass("handoff", first ? producer : consumer, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, texture, {}, ColorClearValue{{1.f, 0.f, 0.f, 1.f}}).NeverCull();
            group.AddStage("step", 0u, RecordEmptySubpass);
        });
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto written = states.Get(0, 0, TextureAspect::Color).value();
    EXPECT_TRUE(written.Defined);
    EXPECT_EQ(written.Sync.Layout, TextureLayout::PixelLocalRead);
    EXPECT_TRUE(written.Sync.Stages.HasFlag(PipelineStage::ColorAttachment));
    EXPECT_TRUE(written.Sync.Access.HasFlag(AccessFlag::ColorWrite));
    first = false;
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    const auto result = states.Get(0, 0, TextureAspect::Color).value();
    EXPECT_TRUE(result.Defined);
    EXPECT_EQ(result.Sync.Layout, TextureLayout::CopySource);
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::ReadTexture(*device, *image, TextureSyncState::CopySource())), vector<uint32_t>(16, 0xff0000ffu));
}

TEST_F(VulkanBoundaryTest, RejectsUnrepresentableOrConflictingImportsAndUnmanagedDependencies) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    const auto format = TextureFormat::RGBA8_UNORM;
    const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal};
    auto image = device->CreateTexture(desc).Unwrap();
    TextureStateTable states{desc};
    const auto make = [&](bool external) {
        return RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = format, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                        .Subpasses = {{.Colors = {{0}}}},
                                                        .Mode = DependencyModeVulkan::Manual,
                                                        .AutomaticExternalDependencies = external})
            .Unwrap();
    };
    auto layout = make(true), manual = make(false);
    EXPECT_TRUE(manual->GetDesc().Dependencies.empty());
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto frames = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = frames->BeginFrame();
    enum class Case { MissingFinal,
                      GenericFinal,
                      Mixing,
                      InvalidState,
                      Manual };
    for (auto c : {Case::MissingFinal, Case::GenericFinal, Case::Mixing, Case::Manual, Case::InvalidState}) {
        RDGBuilder graph{slot};
        const auto imageHandle = c == Case::InvalidState ? graph.ImportTexture({.Target = image.get(), .FinalState = TextureSyncState::CopySource(), .Subresources = &states}) : graph.ImportTexture(image.get(), TextureSyncState::Undefined(), c == Case::MissingFinal ? std::nullopt : std::optional{TextureSyncState::RenderTarget()});
        if (c == Case::Mixing) graph.ImportTexture({.Target = image.get(), .Subresources = &states});
        graph.AddTiledPass("export", c == Case::Manual ? manual : layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, imageHandle).NeverCull();
            group.AddStage("clear", 0u, RecordEmptySubpass);
        });
        EXPECT_EQ(bool(graph.Compile()), c == Case::GenericFinal || c == Case::MissingFinal);
    }
}

TEST_F(VulkanBoundaryTest, RequiresFullOverwriteBeforeAnInputRead) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    const auto fmt = TextureFormat::RGBA8_UNORM;
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = fmt, .Load = LoadAction::DontCare}},
                                                           .Subpasses = {{.Colors = {{0}}}, {.Inputs = {{0}}}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto frames = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = frames->BeginFrame();
    enum class Case { None,
                      Full,
                      Partial,
                      WrongAspect,
                      ReadOnly };
    for (auto c : {Case::None, Case::Full, Case::Partial, Case::WrongAspect, Case::ReadOnly}) {
        RDGBuilder graph{slot};
        const auto image = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = fmt, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal});
        graph.AddTiledPass("draw", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, image).NeverCull();
            if (c == Case::Partial) group.SetRenderArea({0, 0, 2, 2});
            group.AddStage("overwrite", 0u, [c](RDGTiledStageBuilder& sub, uint32_t&) {
                if (c != Case::None) sub.DeclareFullOverwrite(0, c == Case::WrongAspect ? TextureAspect::Depth : TextureAspect::Color); }, RecordEmptySubpass);
            group.AddStage("consume", 1u, [c](RDGTiledStageBuilder& sub, uint32_t&) {
                if (c == Case::ReadOnly) sub.DeclareFullOverwrite(0, TextureAspect::Color); }, RecordEmptySubpass);
        });
        EXPECT_EQ(bool(graph.Compile()), c == Case::Full);
    }
}

TEST_F(VulkanBoundaryTest, ResolveUsesSourceContentsBeforeDiscardAndRequiresFullCoverage) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Samples = 4, .Load = LoadAction::Clear, .Store = StoreAction::Discard},
                        {.Format = format}},
        .Subpasses = {{.Colors = {{0}}, .Resolves = {{1}}}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto frames = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = frames->BeginFrame();
    enum class Case { Clear,
                      Undefined,
                      Overwrite,
                      Partial,
                      PreserveOutside,
                      Discard };
    for (auto c : {Case::Clear, Case::Undefined, Case::Overwrite, Case::Partial, Case::PreserveOutside, Case::Discard}) {
        SCOPED_TRACE(static_cast<int>(c));
        desc.Attachments[0].Load = c == Case::Undefined || c == Case::Overwrite ? LoadAction::DontCare : LoadAction::Clear;
        desc.Attachments[1].Initial = c == Case::PreserveOutside ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        desc.Attachments[1].Store = c == Case::Discard ? StoreAction::Discard : StoreAction::Store;
        auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
        RDGBuilder graph{slot};
        TextureDescriptor image{.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 4, .Format = format, .Usage = TextureUse::RenderTarget};
        const auto src = graph.CreateTexture(image);
        image.SampleCount = 1;
        image.Usage |= TextureUse::CopySource;
        const auto dst = graph.CreateTexture(image);
        if (c == Case::PreserveOutside) graph.AddClearColor(dst, {});
        graph.AddTiledPass("resolve", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, src).BindAttachment(1, dst);
            if (c == Case::Partial || c == Case::PreserveOutside) group.SetRenderArea({1, 1, 4, 4});
            group.AddStage("draw", 0u, [c](RDGTiledStageBuilder& sub, uint32_t&) {
                if (c == Case::Overwrite) sub.DeclareFullOverwrite(0, TextureAspect::Color); }, RecordEmptySubpass);
        });
        graph.AddCopyPass("read", 0u, +[](const uint32_t&, RDGCopyPassContext&) noexcept { return true; }).ReadTexture(dst).NeverCull();
        EXPECT_EQ(bool(graph.Compile()), c == Case::Clear || c == Case::Overwrite || c == Case::PreserveOutside);
    }
}

TEST_F(VulkanBoundaryTest, IndependentStencilLayoutAndDiscardSurviveHandoff) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    if (!device->GetCapabilities().Features.IndependentDepthStencilTransitions) GTEST_SKIP();
    const auto format = TextureFormat::D32_FLOAT_S8_UINT;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Load = LoadAction::Clear, .StencilLoad = LoadAction::Clear, .StencilStore = StoreAction::Discard, .Final = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL, .StencilFinal = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL}},
        .Subpasses = {{.DepthStencil = {0}}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP();
    auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto handle = graph.ImportTexture({.Target = image.get(), .Subresources = &states});
        graph.AddTiledPass("depth", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, handle, {}, DepthStencilClearValue{0.25f, 7}).NeverCull();
            group.AddStage("clear", 0u, RecordEmptySubpass);
        });
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    scheduler->WaitIdle();
    EXPECT_EQ(states.Get(0, 0, TextureAspect::Depth)->Sync.Layout, TextureLayout::DepthStencilRead);
    EXPECT_EQ(states.Get(0, 0, TextureAspect::Stencil)->Sync.Layout, TextureLayout::DepthStencilWrite);
    EXPECT_TRUE(states.Get(0, 0, TextureAspect::Depth)->Defined);
    EXPECT_FALSE(states.Get(0, 0, TextureAspect::Stencil)->Defined);
}

TEST_F(VulkanBoundaryTest, SeparatesPooledNativeUsageAndResetsLogicalContents) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = desc.Format, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                           .Subpasses = {{.Colors = {{0}}}, {.Inputs = {{0}}}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    vector<Texture*> allocations;
    struct Check {
        RDGTextureHandle Handle;
        vector<Texture*>* Images;
        VkImageUsageFlags Expected;
    };
    const auto check = +[](const Check& data, RDGRasterPassContext& ctx) noexcept {
        auto& texture = ctx.Resolve(data.Handle);
        data.Images->push_back(&texture);
        EXPECT_EQ(GetTextureUsageVulkan(texture), data.Expected);
        return true;
    };
    uint32_t frame = 0;
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        if (!frame) {
            const auto color = graph.CreateTexture(desc);
            graph.AddRasterPass("ordinary", Check{color, &allocations, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT}, check)
                .WriteColor(0, color, LoadAction::Clear, StoreAction::Store)
                .NeverCull();
            return;
        }
        VkImageUsageFlags extra = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        if (frame == 2) extra |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        auto tiled = desc;
        tiled.Usage |= TextureUse::PixelLocal;
        if (frame == 2) tiled.Hints |= ResourceHint::Memoryless;
        auto color = graph.CreateTexture(tiled);
        graph.AddTiledPass("pool", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, color).NeverCull();
            group.AddStage("clear", Check{color, &allocations, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | extra}, check);
            group.AddStage("consume", 0u, RecordEmptySubpass);
        });
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    for (; frame < 4; ++frame) {
        ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
        frames->WaitIdle();
    }
    ASSERT_EQ(allocations.size(), 4u);
    EXPECT_NE(allocations[0], allocations[1]);
    EXPECT_NE(allocations[1], allocations[2]);
    EXPECT_EQ(allocations[1], allocations[3]);
    auto load = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = desc.Format, .Load = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                         .Subpasses = {{.Inputs = {{0}}}}})
                    .Unwrap();
    RDGBuilder graph{frames->BeginFrame()};
    auto input = desc;
    input.Usage |= TextureUse::PixelLocal;
    const auto color = graph.CreateTexture(input);
    graph.AddTiledPass("new logical texture", load, [&](RDGTiledPassBuilder& group) {
        group.BindAttachment(0, color).NeverCull();
        group.AddStage("read", 0u, RecordEmptySubpass);
    });
    EXPECT_FALSE(graph.Compile());
}

TEST_F(VulkanRDGTest, CullsAndSchedulesWholeGroupsAndKeepsAllLiveMeshPasses) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    const auto format = TextureFormat::RGBA8_UNORM;
    const auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = format, .Load = LoadAction::Clear, .Store = StoreAction::Discard}, {.Format = format, .Load = LoadAction::Clear}},
                                                                 .Subpasses = {{.Colors = {{0}}}, {}, {.Colors = {{1}}, .Inputs = {{0}}}}})
                            .Unwrap();
    RDGBuilder graph{slot};
    const auto make = [&] {
        return graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal});
    };
    const auto add = [&](uint32_t id) {
        const auto temp = make(), output = make();
        const auto pass = graph.AddTiledPass("explicit group", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(1, output).BindAttachment(0, temp);
            group.AddStage("write", 0u, [id](RDGTiledStageBuilder& sub, uint32_t&) { sub.UseMeshPass({id}); }, RecordEmptySubpass);
            group.AddStage("gap", 1u, RecordEmptySubpass);
            group.AddStage("read", 2u, [id](RDGTiledStageBuilder& sub, uint32_t&) { sub.UseMeshPass({id + 1}).UseMeshPass({id}); }, RecordEmptySubpass);
        });
        EXPECT_TRUE(pass.IsValid());
        graph.AddOrderBarrier(pass);
        return output;
    };
    add(10);
    graph.MarkOutput(add(20));
    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    EXPECT_EQ(compiled->GetRecordedPassNames(), (vector<string>{"write", "gap", "read"}));
    const auto meshes = compiled->GetAliveMeshPasses();
    ASSERT_EQ(meshes.size(), 2u);
    EXPECT_EQ(meshes[0], MeshPassId{20});
    EXPECT_EQ(meshes[1], MeshPassId{21});
}

TEST_F(VulkanRDGTest, RejectsMissingBindingsStagesDependenciesAndDiscardedReads) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear, .Store = StoreAction::Discard}},
        .Subpasses = {{.Colors = {{0}}}, {}}};
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    desc.Dependencies.push_back({0, 1, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT});
    const auto ordered = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    enum class Case { Missing,
                      Duplicate,
                      Extent,
                      Format,
                      Count,
                      Extra,
                      Overlap,
                      Discard,
                      NoSync,
                      WrongScope,
                      Valid };
    for (auto scenario : {Case::Missing, Case::Duplicate, Case::Extent, Case::Format, Case::Count, Case::Extra, Case::Overlap, Case::Discard, Case::NoSync, Case::WrongScope, Case::Valid}) {
        SCOPED_TRACE(static_cast<int>(scenario));
        RDGBuilder graph{slot};
        const auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = scenario == Case::Format ? TextureFormat::R32_FLOAT : TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::Resource});
        const auto buffer = graph.CreateBuffer({.Size = 64, .Usage = BufferUse::UnorderedAccess});
        graph.AddTiledPass("test", scenario == Case::NoSync ? layout : ordered, [&](RDGTiledPassBuilder& group) {
            group.NeverCull();
            if (scenario != Case::Missing) group.BindAttachment(0, color);
            if (scenario == Case::Duplicate) group.BindAttachment(0, color);
            if (scenario == Case::Extent) group.SetExtent(5, 4);
            group.AddStage("write", 0u, [&](RDGTiledStageBuilder& sub, uint32_t&) {
                sub.WriteBuffer(buffer, BufferSyncState::StorageWrite(scenario == Case::WrongScope ? PipelineStage::VertexShader : PipelineStage::PixelShader));
                if (scenario == Case::Overlap) sub.ReadTexture(color); }, RecordEmptySubpass);
            if (scenario != Case::Count)
                group.AddStage("consume", 1u, [&](RDGTiledStageBuilder& sub, uint32_t&) { sub.ReadWriteBuffer(buffer); }, RecordEmptySubpass);
            if (scenario == Case::Extra) group.AddStage("extra", 2u, RecordEmptySubpass);
        });
        if (scenario == Case::Discard) {
            graph.AddRasterPass("read discarded", 0u, RecordEmptySubpass).ReadTexture(color).NeverCull();
        }
        EXPECT_EQ(bool(graph.Compile()), scenario == Case::Valid);
    }
}

TEST_F(VulkanRDGTest, AliasedSlotsFollowSubpassOrderAndPublishTheLastLayout) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .MayAlias = true},
                        {.Format = format, .Load = LoadAction::Clear, .Store = StoreAction::Discard, .MayAlias = true}},
        .Subpasses = {{.Colors = {{1}}}, {.Colors = {{0}}}}};
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    EXPECT_TRUE(layout->AllowsAliasing(0, 1));
    auto manual = desc;
    manual.Mode = DependencyModeVulkan::Manual;
    const auto missing = RenderPassLayoutVulkan::Create(*device, manual).Unwrap();
    EXPECT_FALSE(missing->AllowsAliasing(0, 1));
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    const auto build = [&](RDGBuilder& graph, const shared_ptr<const RenderPassLayoutVulkan>& selected) {
        const auto color = graph.ImportTexture(image.get(), TextureSyncState::Undefined(), TextureSyncState::CopySource());
        graph.AddTiledPass("aliased", selected, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, color, {}, ColorClearValue{{1, 0, 0, 1}});
            group.BindAttachment(1, color, {}, ColorClearValue{{0, 1, 0, 1}});
            group.AddStage("first", 1u, RecordEmptySubpass);
            group.AddStage("last", 0u, RecordEmptySubpass);
        });
        graph.MarkOutput(color);
    };
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot& slot) {
        RDGBuilder invalid{slot};
        build(invalid, missing);
        EXPECT_FALSE(invalid.Compile());
        build(graph, layout);
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::ReadTexture(*device, *image, TextureSyncState::CopySource())),
              vector<uint32_t>(16, 0xff0000ffu));
}

TEST_F(VulkanRDGTest, StopsAfterCallbackFailureAndClosesTheRenderPass) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget}).Unwrap();
    TextureStateTable states{image->GetDesc()};
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear}},
                                                           .Subpasses = {{.Colors = {{0}}}, {}, {}}})
                      .Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    RDGTransientResourcePool pool{*device};
    StagingBufferPool staging{*device};
    DynamicBufferArena dynamic{*device};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    pool.BeginFrame();
    staging.BeginFrame();
    dynamic.BeginFrame();
    RDGBuilder graph{slot};
    struct Data {
        uint32_t Index;
        vector<uint32_t>* Visited;
    };
    vector<uint32_t> visited;
    const auto color = graph.ImportTexture({.Target = image.get(), .Subresources = &states});
    graph.AddTiledPass("stopped", layout, [&](RDGTiledPassBuilder& group) {
        group.BindAttachment(0, color).SetExtent(4, 4).NeverCull();
        for (uint32_t i = 0; i < 3; ++i)
            group.AddStage("step", Data{i, &visited}, +[](const Data& data, RDGRasterPassContext&) noexcept {
                data.Visited->push_back(data.Index);
                return data.Index != 1; });
    });
    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    ASSERT_TRUE(compiled->Prepare(slot, pool, staging, dynamic));
    auto recording = gpu::test::BeginRecording(*device);
    EXPECT_FALSE(compiled->Record(*recording.Commands));
    EXPECT_EQ(visited, (vector<uint32_t>{0, 1}));
    EXPECT_EQ(states.Entries().front(), TextureSubresourceState{});
    recording.Commands->End();
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
}

TEST_F(VulkanRDGTest, RejectsExplicitSlicesThatDisagreeWithImportedViews) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    const auto format = TextureFormat::RGBA8_UNORM;
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .DepthOrArraySize = 2, .MipLevels = 2, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget}).Unwrap();
    auto view = device->CreateTextureView({image.get(), TextureDimension::Dim2DArray, format, {1, 1, 1, 1}, TextureViewUsage::RenderTarget}).Unwrap();
    auto layout = RenderPassLayoutVulkan::Create(*device, {.Attachments = {{.Format = format, .Load = LoadAction::Clear}}, .Subpasses = {{.Colors = {{0}}}}}).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<UploadPipeline>(context, 1), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    for (const auto slice : {RDGAttachmentSlice{}, RDGAttachmentSlice{1, 1, 1}, RDGAttachmentSlice{1, 0, 1}, RDGAttachmentSlice{0, 1, 1}}) {
        RDGBuilder graph{slot};
        const auto color = graph.ImportTexture(image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget());
        graph.AddTiledPass("import", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, color, slice, {}, view.get()).NeverCull();
            group.AddStage("clear", 0u, RecordEmptySubpass);
        });
        EXPECT_EQ(bool(graph.Compile()), slice == RDGAttachmentSlice{} || (slice.MipLevel == 1 && slice.BaseArrayLayer == 1));
    }
}

TEST_F(VulkanRDGTest, TimesSubpassesWithDifferentViewCountsWithoutOverlappingQueries) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    auto& queue = gpu::test::DirectQueue(*device);
    if (!device->GetCapabilities().Features.TimestampQueries || !queue.GetTimestampValidBits()) GTEST_SKIP() << "timestamps unavailable";
    RenderPassDescriptionVulkan desc{.Subpasses = {{.ViewMask = 5}, {.ViewMask = 7}, {.ViewMask = 2}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP() << "three multiview views required";
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &queue};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    auto* runner = pipeline.get();
    const auto add = [&](RDGBuilder& graph) {
        graph.AddTiledPass("timed multiview", layout, [&](RDGTiledPassBuilder& group) {
            group.SetExtent(4, 4).NeverCull();
            group.AddStage("two views", 0u, RecordEmptySubpass);
            group.AddStage("three views", 1u, RecordEmptySubpass);
            group.AddStage("one view", 2u, RecordEmptySubpass);
        });
    };
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) { add(graph); };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto& slot = frames->BeginFrame();
    RDGBuilder graph{slot};
    add(graph);
    auto compiled = graph.Compile();
    ASSERT_TRUE(compiled);
    EXPECT_EQ(compiled->GetTimestampQueryCount(), 13u);
    runner->SetGpuProfiling(slot, RDGGpuProfilingMode::FrameAndPasses, 91);
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    const auto timing = runner->GetCompletedGpuTiming(slot);
    ASSERT_TRUE(timing);
    ASSERT_EQ(timing->Passes.size(), 3u);
    EXPECT_EQ(timing->UserSequence, 91u);
    EXPECT_EQ(timing->Passes[0].Name, "two views");
    EXPECT_EQ(timing->Passes[1].Name, "three views");
    EXPECT_EQ(timing->Passes[2].Name, "one view");
}

TEST_F(VulkanRDGTest, CachesInputViewsByDescriptorLayout) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Load = LoadAction::Clear}},
        .Subpasses = {{.Colors = {{0}}}, {.Inputs = {{0}}}, {.Inputs = {{0, VK_IMAGE_LAYOUT_GENERAL}}}, {.Inputs = {{0}}}}};
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    struct Data {
        uint32_t Index;
        vector<TextureView*>* Inputs;
    };
    vector<TextureView*> views;
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        auto color = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::PixelLocal});
        graph.AddTiledPass("input layouts", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, color).NeverCull();
            for (uint32_t i = 0; i < 4; ++i)
                group.AddStage("step", Data{i, &views}, +[](const Data& data, RDGRasterPassContext& ctx) noexcept {
                    if (!data.Index) return true;
                    auto view = ctx.ResolvePixelLocal(0);
                    if (!view) return false;
                    EXPECT_NE(vulkan::GetInputLayoutVulkan(*view), VK_IMAGE_LAYOUT_UNDEFINED);
                    data.Inputs->push_back(view.Get());
                    return true; });
        });
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    ASSERT_EQ(views.size(), 3u);
    EXPECT_NE(views[0], views[1]);
    EXPECT_EQ(views[0], views[2]);
}

TEST_F(VulkanRDGTest, RecordsSparseMultiviewImportedViewsAndSlicedExternalResources) {
    using namespace vulkan;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    const auto format = TextureFormat::RGBA8_UNORM;
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = format, .Load = LoadAction::Clear}},
        .Subpasses = {{.Colors = {{0}}, .ViewMask = 5}, {.Inputs = {{}, {0}}, .ViewMask = 5}}};
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP() << "three multiview views required";
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .DepthOrArraySize = 3, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::CopySource | TextureUse::PixelLocal}).Unwrap();
    auto view = device->CreateTextureView({image.get(), TextureDimension::Dim2DArray, format, {0, 3, 0, 1}, TextureViewUsage::RenderTarget}).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    struct Data {
        RDGTextureHandle Extra;
        uint32_t Index;
        vector<uint32_t>* Order;
    };
    vector<uint32_t> order;
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto color = graph.ImportTexture(image.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget());
        const auto extra = graph.CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .DepthOrArraySize = 2, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = TextureUse::RenderTarget | TextureUse::Resource});
        graph.AddClearColor(extra, {}, RDGAttachmentSlice{0, 0, 1});
        graph.AddClearColor(color, {{0, 1, 0, 1}}, RDGAttachmentSlice{0, 1, 1});
        graph.AddTiledPass("sparse", layout, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, color, {}, ColorClearValue{{1, 0, 0, 1}}, view.get()).NeverCull();
            for (uint32_t i = 0; i < 2; ++i)
                group.AddStage("step", Data{extra, i, &order}, [](RDGTiledStageBuilder& stage, Data& data) {
                    if (!data.Index) stage.ReadTexture(data.Extra, {0, 1, 0, 1}); }, +[](const Data& data, RDGRasterPassContext& ctx) noexcept {
                    data.Order->push_back(2 + data.Index);
                    EXPECT_EQ(bool(ctx.ResolvePixelLocal(1)), data.Index == 1);
                    EXPECT_FALSE(ctx.ResolvePixelLocal(0));
                    EXPECT_FALSE(ctx.ResolveView(data.Extra, TextureViewUsage::Resource));
                    EXPECT_EQ(bool(ctx.ResolveView(data.Extra, {.Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::Resource})), data.Index == 0);
                    return true; }, +[](Data& data, RDGPrepareContext& ctx) noexcept {
                    data.Order->push_back(data.Index);
                    EXPECT_EQ(bool(ctx.ResolvePixelLocal(1)), data.Index == 1);
                    return true; });
        });
        graph.MarkOutput(color);
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    EXPECT_EQ(order, (vector<uint32_t>{0, 1, 2, 3}));
    for (uint32_t layer = 0; layer < 3; ++layer)
        EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::ReadTexture(*device, *image, TextureSyncState::RenderTarget(), layer)),
                  vector<uint32_t>(16, layer == 1 ? 0xff00ff00u : 0xff0000ffu));
}
#endif

class PixelLocalBindingTest : public gpu::test::BackendTest {};
TEST_P(PixelLocalBindingTest, ChecksMipAndLayerOfBoundAttachment) {
    auto& device = GetDevice();
    PixelLocalProgram program;
    shader::Client compiler;
    ASSERT_NO_FATAL_FAILURE(CreateArrayProgram(device, compiler, 2, TextureFormat::D32_FLOAT, 1, program));
    const auto format = TextureFormat::RGBA8_UNORM;
    const auto dim = TextureDimension::Dim2DArray;
    auto texture = device.CreateTexture({.Dim = dim, .Width = 4, .Height = 4, .DepthOrArraySize = 2, .MipLevels = 2, .SampleCount = 1, .Format = format, .Usage = TextureUse::Resource | TextureUse::RenderTarget}).Unwrap();
    const SubresourceRange targetRange{1, 1, 0, 1, TextureAspect::Color};
    auto target = device.CreateTextureView({texture.get(), dim, format, targetRange, TextureViewUsage::RenderTarget}).Unwrap();
    const array ranges{SubresourceRange{0, 1, 0, 1}, SubresourceRange{1, 1, 1, 1}, targetRange};
    array<unique_ptr<TextureView>, 3> views;
    array<unique_ptr<ShaderParameterSet>, 3> sets;
    for (size_t i = 0; i < ranges.size(); ++i) {
        views[i] = device.CreateTextureView({texture.get(), dim, format, ranges[i], TextureViewUsage::Resource}).Unwrap();
        sets[i] = device.CreateShaderParameterSet({program.Group.get()}).Unwrap();
        ASSERT_TRUE(sets[i]->Set(0, 0, views[i].get()) && sets[i]->FlushWrites());
    }
    array<unique_ptr<TextureView>, 2> initialTargets;
    auto recording = gpu::test::BeginRecording(device);
    gpu::test::Barrier(*recording.Commands, {MakeTextureBarrier(texture.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
    for (size_t i = 0; i < initialTargets.size(); ++i) {
        initialTargets[i] = device.CreateTextureView({texture.get(), dim, format, ranges[i], TextureViewUsage::RenderTarget}).Unwrap();
        const RenderPassColorAttachment clear{initialTargets[i].get(), LoadAction::Clear, StoreAction::Store};
        const auto extent = 4u >> ranges[i].BaseMipLevel;
        auto encoder = recording.Commands->BeginRenderPass({.Colors = {&clear, 1}, .Width = extent, .Height = extent}).Unwrap();
        recording.Commands->EndRenderPass(std::move(encoder));
        gpu::test::Barrier(*recording.Commands, {MakeTextureBarrier(texture.get(), TextureSyncState::RenderTarget(), TextureSyncState::ShaderRead(), ranges[i])});
    }
    const RenderPassColorAttachment color{target.get(), LoadAction::Clear, StoreAction::Store};
    auto pass = recording.Commands->BeginRenderPass({.Colors = {&color, 1}, .Width = 4, .Height = 4}).Unwrap();
    pass->BindGraphicsPipelineState(program.Pipeline.get());
    for (size_t i = 0; i < sets.size(); ++i) {
        pass->BindShaderParameterSet(0, sets[i].get());
        EXPECT_EQ(TakeRhiValidationErrors(), i == 2 ? 1u : 0u);
    }
    recording.Commands->EndRenderPass(std::move(pass));
    gpu::test::SubmitAndWait(device, recording);
}
INSTANTIATE_TEST_SUITE_P(Backends, PixelLocalBindingTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

struct PixelLocalDraw {
    PixelLocalProgram* Program;
    uint32_t Step, Width;
    RDGTextureHandle Image;
    RDGPixelLocalToken Color{}, Depth{};
    unique_ptr<ShaderParameterSet> Set{};
};

bool PrepareArrayDraw(PixelLocalDraw& data, RDGPrepareContext& ctx) noexcept {
    if (!data.Step) return true;
    auto set = ctx.GetSlot().GetDevice().CreateShaderParameterSet({data.Program->Group.get()});
    if (!set) return false;
    Nullable<TextureView*> color{nullptr};

    if (data.Step >= 3) {
        color = ctx.ResolvePixelLocal(0);
        if (data.Step == 4) {
            auto stencil = ctx.ResolvePixelLocal(2);
            if (!stencil || !set->Set(1, 0, stencil.Get())) return false;
        }
    } else

        color = data.Step != 2 ? ctx.ResolvePixelLocal(data.Color) : ctx.ResolveView(data.Image, {.Dim = TextureDimension::Dim2DArray, .Range = {1, 1, 0, 1, TextureAspect::Color}});
    if (!color || !set->Set(0, 0, color.Get())) return false;
    if (data.Step == 1) {
        const auto depth = ctx.ResolvePixelLocal(data.Depth);
        if (!depth || !set->Set(1, 0, depth.Get())) return false;
    }
    data.Set = set.Release();
    return data.Set->FlushWrites();
}

bool RecordArrayDraw(const PixelLocalDraw& data, RDGRasterPassContext& ctx) noexcept {
    auto& enc = ctx.GetEncoder();
    enc.BindGraphicsPipelineState(data.Program->Pipeline.get());
    if (data.Set) enc.BindShaderParameterSet(0, data.Set.get());
    enc.SetViewport({0, 0, float(data.Width), 2.f, 0, 1});
    enc.SetScissor({0, 0, data.Width, 2});
    if (data.Step == 1) enc.SetStencilReference(17);
    enc.Draw(3, 1, 0, 0);
    return true;
}

#ifdef RADRAY_ENABLE_VULKAN
class VulkanRDGDepthInputTest : public gpu::test::GpuTest, public testing::WithParamInterface<std::tuple<bool, VkImageLayout, bool>> {};

TEST_P(VulkanRDGDepthInputTest, ReadsDepthAndStencilThroughIndependentSparseInputSlots) {
    using namespace vulkan;
    const auto [coupled, inputLayout, resolve] = GetParam();
    DisableSeparateDepthStencilLayouts = coupled;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    FailOnNativeWarnings = true;
    shader::Client compiler;
    if (!compiler.SupportsInputAttachments()) GTEST_SKIP() << "RadRay DXC input attachment support unavailable";
    const auto depth = TextureFormat::D32_FLOAT_S8_UINT;
    const auto color = TextureFormat::RGBA8_UNORM;
    const auto usage = TextureUse::DepthStencilWrite;
    const bool separate = device->GetCapabilities().Features.IndependentDepthStencilTransitions;
    const auto aspect = [separate, inputLayout](TextureAspect a) {
        AttachmentReferenceVulkan ref{.Attachment = 1, .Layout = inputLayout, .Aspects = a};
        if (separate && inputLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
            ref.Layout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
            ref.StencilLayout = VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
        }
        return ref;
    };
    RenderPassDescriptionVulkan desc{
        .Attachments = {{.Format = color, .Load = LoadAction::Clear},
                        {.Format = depth, .Load = LoadAction::Clear, .Store = StoreAction::Discard, .StencilLoad = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
        .Subpasses = {{.DepthStencil = {1}}, {}, {.Colors = {{0}}, .Inputs = {aspect(TextureAspect::Depth), {}, aspect(TextureAspect::Stencil)}}}};
    if (resolve) {
        desc.Attachments[1].Load = desc.Attachments[1].StencilLoad = LoadAction::DontCare;
        desc.Attachments.push_back({.Format = depth, .Samples = 4, .Load = LoadAction::Clear, .Store = StoreAction::Discard, .StencilLoad = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
        desc.Subpasses[0] = {.DepthStencil = {2}, .DepthStencilResolve = {1}, .DepthResolve = ResolveMode::SampleZero, .StencilResolve = ResolveMode::SampleZero};
    }
    if (RenderPassLayoutVulkan::QuerySupport(*device, desc).Status == RenderPassStatusVulkan::Unsupported) GTEST_SKIP() << "depth/stencil input or resolve unsupported";
    const auto layout = RenderPassLayoutVulkan::Create(*device, desc).Unwrap();
    PixelLocalProgram program;
    program.Target = TiledStageTarget{layout, 2};
    ASSERT_NO_FATAL_FAILURE(CreateArrayProgram(*device, compiler, 4, depth, 1, program));
    auto output = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = color, .Usage = TextureUse::RenderTarget | TextureUse::CopySource}).Unwrap();
    DeviceContext context{shared_ptr<Device>{device.Get(), [](Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto image = graph.ImportTexture(output.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget());
        const auto ds = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = depth, .Usage = usage | TextureUse::PixelLocal});
        RDGTextureHandle msaa{};
        if (resolve) msaa = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 4, .Format = depth, .Usage = TextureUse::DepthStencilWrite});
        graph.AddTiledPass("depth and stencil", layout, [&](RDGTiledPassBuilder& group) {
            const ClearValue clear{DepthStencilClearValue{0.25f, 37}};
            group.BindAttachment(0, image).BindAttachment(1, ds, {}, resolve ? ClearValue{} : clear);
            if (resolve) group.BindAttachment(2, msaa, {}, clear);
            group.AddStage("clear", 0u, RecordEmptySubpass);
            group.AddStage("preserve", 1u, RecordEmptySubpass);
            group.AddStage("sample", PixelLocalDraw{&program, 4, 4, ds}, RecordArrayDraw, PrepareArrayDraw);
        });
        graph.MarkOutput(image);
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::ReadTexture(*device, *output, TextureSyncState::RenderTarget())),
              vector<uint32_t>(8, 0xff002540u));
}
INSTANTIATE_TEST_SUITE_P(Layouts, VulkanRDGDepthInputTest,
                         testing::Combine(testing::Bool(), testing::Values(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL), testing::Bool()));
#endif

class PixelLocalGpuTest : public gpu::test::GpuTest, public testing::WithParamInterface<std::tuple<int, TextureFormat, uint32_t>> {};

TEST_P(PixelLocalGpuTest, CopiesAndSamplesIndividualValuesInSecondArrayLayer) {
    const auto [mode, format, samples] = GetParam();
    DisableSeparateDepthStencilLayouts = mode == 2 || mode == 4;
    auto selected = OpenDevice(mode == 0 ? GpuBackend::D3D12 : GpuBackend::Vulkan);
    if (!selected) return;
    FailOnNativeWarnings = true;
    auto& device = *selected;
    const auto dsUsage = TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite | TextureUse::Resource;
    const auto colorUsage = TextureUse::Resource | TextureUse::RenderTarget | TextureUse::CopySource;
    const auto supported = [&](TextureFormat fmt, TextureUses uses) {
        const auto support = device.QueryTextureSupport({TextureDimension::Dim2DArray, fmt, uses});
        return support.Supported && support.SampleCounts.HasFlag(static_cast<SampleCount>(samples));
    };
    if (!supported(format, dsUsage) || !supported(TextureFormat::RGBA8_UNORM, colorUsage)) GTEST_SKIP() << "unsupported format / sample count";
    if (samples > 1 && !device.GetCapabilities().Features.SampleRateShading) GTEST_SKIP() << "sample-frequency fragment shading unavailable";
    if (mode == 2) {
        EXPECT_FALSE(device.GetCapabilities().Features.IndependentDepthStencilTransitions);
    }
    shader::Client compiler;
    const bool native = mode >= 3;
    array<PixelLocalProgram, 5> programs;
    for (uint32_t i = 0; i < 3; ++i) ASSERT_NO_FATAL_FAILURE(CreateArrayProgram(device, compiler, i, format, samples, programs[i]));

    {
        if (native && !compiler.SupportsInputAttachments()) GTEST_SKIP() << "RadRay DXC input attachment support unavailable";
        if (native && !supported(TextureFormat::RGBA8_UNORM, colorUsage | TextureUse::PixelLocal)) GTEST_SKIP() << "no input attachment support";
        TiledPassLayoutDesc desc;
        desc.Mode = native ? TiledPassMode::Auto : TiledPassMode::ForceMultiPassLowering;
        desc.Attachments = {
            {.Format = TextureFormat::RGBA8_UNORM, .Samples = samples, .Load = LoadAction::Load},
            {.Format = TextureFormat::RGBA8_UNORM, .Samples = samples, .Load = LoadAction::Clear, .Store = StoreAction::Discard},
            {.Format = TextureFormat::RGBA8_UNORM, .Samples = samples, .Load = LoadAction::Clear}};
        desc.Stages = {{.Colors = {{1}}, .Inputs = {{0}}}, {.Colors = {{2}}, .Inputs = {{1}}}};
        const auto tiled = device.GetExtension<TiledPassExtension>();
        ASSERT_TRUE(tiled);
        const auto layout = tiled->CreateTiledPassLayout(desc).Unwrap();
        EXPECT_EQ(&layout->GetOwner(), &device);
        ASSERT_EQ(layout->IsNativeTiled(), native);
        for (uint32_t i = 0; i < 2; ++i) {
            programs[i + 3].Target = TiledStageTarget{layout, i};
            ASSERT_NO_FATAL_FAILURE(CreateArrayProgram(device, compiler, 3, format, samples, programs[i + 3]));
        }
    }

    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    AsyncReadbackQueue reads{device};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const RDGAttachmentSlice slice{0, 1, 1};
        const auto make = [&](TextureFormat fmt, TextureUses uses, [[maybe_unused]] bool input = false) {
            TextureDescriptor desc{.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 2, .DepthOrArraySize = 2, .MipLevels = 1, .SampleCount = samples, .Format = fmt, .Usage = uses};

            if (input) desc.Usage |= TextureUse::PixelLocal;

            return graph.CreateTexture(desc);
        };
        const auto ds = make(format, dsUsage), color = make(TextureFormat::RGBA8_UNORM, colorUsage, true);
        graph.AddClearColor(color, {}, RDGAttachmentSlice{0, 0, 1});
        const auto output = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4 * samples, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::CopySource});
        const bool stencil = GetTextureFormatAspects(format).HasFlag(TextureAspect::Stencil);
        const auto copied = make(TextureFormat::RGBA8_UNORM, colorUsage);
        graph.AddClearColor(copied, {}, RDGAttachmentSlice{0, 0, 1});
        auto readbackSource = color;
        for (uint32_t i = 0; i < 3; ++i) {
            auto pass = graph.AddRasterPass("array readback", PixelLocalDraw{&programs[i], i, i == 2 ? 4 * samples : 4, readbackSource}, [&](RDGRasterPassBuilder& pass, PixelLocalDraw& draw) {
                    if (i == 0) {
                        pass.WriteColor(0, color, LoadAction::Clear, StoreAction::Store, {}, slice);
                        pass.SetDepthStencil(ds, TextureSyncState::DepthStencilWrite(), LoadAction::Clear, StoreAction::Store,
                                             stencil ? LoadAction::Clear : LoadAction::DontCare, stencil ? StoreAction::Store : StoreAction::Discard, {1, 0}, slice);
                    } else if (i == 1) {
                        draw.Color = pass.ReadPixelLocalSnapshot(color, slice);
                        draw.Depth = pass.ReadPixelLocal(ds, slice);
                        pass.WriteColor(0, draw.Color);
                        pass.SetDepthStencil(ds, stencil ? TextureSyncState::DepthReadStencilWrite() : TextureSyncState::DepthStencilRead(), LoadAction::Load, StoreAction::Store,
                                             stencil ? LoadAction::Load : LoadAction::DontCare, stencil ? StoreAction::Store : StoreAction::Discard, {}, slice);
                    } else {
                        pass.ReadTexture(readbackSource).WriteColor(0, output, LoadAction::Clear, StoreAction::Store);
                    } }, RecordArrayDraw, PrepareArrayDraw);
            graph.AddOrderBarrier(pass.GetHandle());

            if (i == 1) {
                const auto temp = make(TextureFormat::RGBA8_UNORM, TextureUse::RenderTarget, true);
                readbackSource = copied;
                graph.AddTiledPass("array copy", programs[3].Target->Layout, [&](RDGTiledPassBuilder& group) {
                    group.BindAttachment(0, color, slice).BindAttachment(1, temp, slice).BindAttachment(2, copied, slice);
                    group.AddStage("copy first", PixelLocalDraw{&programs[3], 3, 4, color}, RecordArrayDraw, PrepareArrayDraw);
                    group.AddStage("copy second", PixelLocalDraw{&programs[4], 3, 4, temp}, RecordArrayDraw, PrepareArrayDraw);
                });
            }
        }
        EXPECT_TRUE(reads.EnqueueTexture(graph, 1, output));
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    reads.MarkSubmitted(1);
    frames->WaitIdle();
    vector<byte> bytes(2 * 4 * samples * 4);
    ReadbackResultInfo info{};
    ASSERT_EQ(reads.Poll(1, 1, info, bytes.data(), bytes.size()), ReadbackStatus::Ready);
    for (uint32_t i = 0; i < bytes.size() / 4; ++i) {
        const uint32_t id = i % samples;
        const bool covered = (i / samples) % 4 < 2;
        const auto asByte = [&](uint32_t c) { return std::to_integer<int>(bytes[4 * i + c]); };
        EXPECT_NEAR(asByte(0), (id + 1) * 255. / 8, 0.51) << i;
        EXPECT_NEAR(asByte(1), covered ? (8 + id) * 255. / 16 : 0., 0.51) << i;
        EXPECT_EQ(asByte(2), covered ? 255 : 0) << i;
        EXPECT_EQ(asByte(3), 255) << i;
    }
}
std::string PixelLocalCaseName(const testing::TestParamInfo<PixelLocalGpuTest::ParamType>& param) {
    const auto [mode, format, samples] = param.param;
    return std::string{radray::format("{}_{}_{}x", mode == 0 ? "D3D12" : mode == 1 ? "Vulkan"
                                                                     : mode == 2   ? "VulkanCoupled"
                                                                     : mode == 3   ? "VulkanNative"
                                                                                   : "VulkanNativeCoupled",
                                      format, samples)
                           .c_str()};
}
INSTANTIATE_TEST_SUITE_P(Backends, PixelLocalGpuTest, testing::Combine(testing::Values(0, 1, 2, 3, 4), testing::Values(TextureFormat::D32_FLOAT, TextureFormat::D24_UNORM_S8_UINT, TextureFormat::D32_FLOAT_S8_UINT), testing::Values(1u, 4u)), PixelLocalCaseName);

class VolumeClearTest : public gpu::test::BackendTest {};
TEST_P(VolumeClearTest, ClearsEverySliceOfSingleMipColorTarget) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    AsyncReadbackQueue readbacks{device};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto target = graph.CreateTexture({.Dim = TextureDimension::Dim3D, .Width = 7, .Height = 3, .DepthOrArraySize = 3,
            .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::CopySource});
        graph.AddClearColor(target, {{0, 0, 1, 1}});
        EXPECT_TRUE(readbacks.EnqueueTexture(graph, 1, target));
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    readbacks.MarkSubmitted(1);
    scheduler->WaitIdle();
    vector<byte> pixels(7 * 3 * 3 * 4);
    ReadbackResultInfo result{};
    ASSERT_EQ(readbacks.Poll(1, 1, result, pixels.data(), pixels.size()), ReadbackStatus::Ready);
    ASSERT_TRUE(result.Ready);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        EXPECT_EQ(pixels[i], byte{0});
        EXPECT_EQ(pixels[i + 1], byte{0});
        EXPECT_EQ(pixels[i + 2], byte{255});
        EXPECT_EQ(pixels[i + 3], byte{255});
    }
}
TEST_P(VolumeClearTest, PartialClearPreservesPixelsAcrossMipsAndArrayLayers) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    AsyncReadbackQueue readbacks{device};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto target = graph.CreateTexture({.Dim = TextureDimension::Dim2DArray, .Width = 8, .Height = 4, .DepthOrArraySize = 2,
            .MipLevels = 2, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::RenderTarget | TextureUse::CopySource});
        graph.AddClearColor(target, {{1, 0, 0, 1}}, {0, 2, 0, 1});
        graph.AddClearColor(target, {{0, 1, 0, 1}}, {0, 2, 1, 1});
        graph.AddClearColor(target, {{0, 0, 1, 1}}, {1, 1, 1, 1}, Rect{1, 0, 2, 1});
        for (uint32_t mip = 0; mip < 2; ++mip)
            for (uint32_t layer = 0; layer < 2; ++layer)
                EXPECT_TRUE(readbacks.EnqueueTexture(graph, 1 + 2 * mip + layer, target, mip, layer));
        EXPECT_TRUE(readbacks.ReserveTexture(5, {3, 1, TextureFormat::RGBA8_UNORM}));
        EXPECT_FALSE(readbacks.EnqueueReserved(graph, 5, target, 1, 1));
        EXPECT_FALSE(readbacks.EnqueueReserved(graph, 5, target, TextureRegion2D{1, 1, 2, 0, 3, 1}));
        EXPECT_TRUE(readbacks.EnqueueReserved(graph, 5, target, TextureRegion2D{1, 1, 1, 0, 3, 1}));
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    readbacks.MarkSubmitted(1);
    scheduler->WaitIdle();
    array<byte, 12> crop{};
    ReadbackResultInfo cropped{};
    ASSERT_EQ(readbacks.Poll(5, 1, cropped, crop.data(), crop.size()), ReadbackStatus::Ready);
    EXPECT_EQ(cropped.PackedRowPitch, 12u);
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(crop), (vector<uint32_t>{0xffff0000u, 0xffff0000u, 0xff00ff00u}));
    for (uint32_t mip = 0; mip < 2; ++mip) {
        for (uint32_t layer = 0; layer < 2; ++layer) {
            const uint32_t width = 8u >> mip, height = 4u >> mip;
            vector<byte> pixels(width * height * 4);
            ReadbackResultInfo info{};
            ASSERT_EQ(readbacks.Poll(1 + 2 * mip + layer, 1, info, pixels.data(), pixels.size()), ReadbackStatus::Ready);
            ASSERT_TRUE(info.Ready);
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const uint32_t channel = mip == 0 ? 0 : (layer == 1 && y == 0 && x >= 1 && x < 3 ? 2 : 1);
                    for (uint32_t c = 0; c < 4; ++c)
                        EXPECT_EQ(pixels[(y * width + x) * 4 + c], byte(c == channel || c == 3 ? 255 : 0))
                            << "mip " << mip << ", layer " << layer << ", x " << x << ", y " << y;
                }
            }
        }
    }
}
INSTANTIATE_TEST_SUITE_P(Backends, VolumeClearTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

bool RecordBufferCopy(const BufferCopyData& data, RDGCopyPassContext& context) noexcept {
    const auto source = context.ResolveBuffer(data.Source), destination = context.ResolveBuffer(data.Destination);
    context.GetCommandBuffer().CopyBufferToBuffer(destination.Buffer.Get(), destination.Offset, source.Buffer.Get(), source.Offset, data.Size);
    return true;
}

#ifdef RADRAY_ENABLE_VULKAN
TEST_F(VulkanBoundaryTest, ManualColorStoreIsVisibleToComputeAndRaster) { StoreToCompute(vulkan::DependencyModeVulkan::Manual); }
TEST_F(VulkanBoundaryTest, AutomaticColorStoreIsVisibleToComputeAndRaster) { StoreToCompute(vulkan::DependencyModeVulkan::Automatic); }

void VulkanBoundaryTest::StoreToCompute(vulkan::DependencyModeVulkan mode) {
    using namespace vulkan;
    auto selected = OpenDevice(GpuBackend::Vulkan);
    if (!selected) return;
    FailOnNativeWarnings = true;
    auto& device = *selected;
    const auto format = TextureFormat::R32_UINT;
    const auto usage = TextureUse::RenderTarget | TextureUse::Resource;
    if (!device.QueryTextureSupport({TextureDimension::Dim2DArray, format, usage}).Supported) GTEST_SKIP();
    const TextureDescriptor desc{.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = usage};
    auto texture = device.CreateTexture(desc).Unwrap();
    auto view = device.CreateTextureView({texture.get(), desc.Dim, format, {0, 1, 0, 1}, TextureViewUsage::Resource}).Unwrap();
    auto render = RenderPassLayoutVulkan::Create(device, {.Attachments = {{.Format = format, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
                                                          .Subpasses = {{.Colors = {{0}}}},
                                                          .Mode = mode})
                      .Unwrap();
    constexpr uint64_t byteSize = 16 * sizeof(uint32_t);
    auto output = device.CreateBuffer({.Size = byteSize, .Usage = BufferUse::UnorderedAccess | BufferUse::CopySource}).Unwrap();
    auto readback = gpu::test::CreateReadbackBuffer(device, byteSize).Unwrap();
    TextureLoadProgram program{device};
    auto parameters = device.CreateShaderParameterSet({program.Group.get()}).Unwrap();
    ASSERT_TRUE(parameters->Set(0, 0, view.get()));
    ASSERT_TRUE(parameters->Set(1, 0, ShaderBufferBinding{output.get(), {0, byteSize}, 4}));
    ASSERT_TRUE(parameters->FlushWrites());
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto image = graph.ImportTexture(texture.get(), TextureSyncState::Undefined(), TextureSyncState::RenderTarget());
        graph.AddTiledPass("source", render, [&](RDGTiledPassBuilder& group) {
            group.BindAttachment(0, image, {}, ColorClearValue{{37.f, 0, 0, 0}});
            group.AddStage("write", 0u, RecordEmptySubpass);
        });
        const auto values = graph.ImportBuffer(output.get(), BufferSyncState::Undefined());
        const auto result = graph.ImportBuffer(readback.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        struct Data {
            ComputePipelineState* Kernel;
            ShaderParameterSet* Parameters;
        };
        graph.AddComputePass("consume", Data{program.Kernel.get(), parameters.get()}, +[](const Data& data, RDGComputePassContext& ctx) noexcept {
            auto& encoder = ctx.GetEncoder();
            encoder.BindComputePipelineState(data.Kernel);
            encoder.BindShaderParameterSet(0, data.Parameters);
            const array<uint32_t, 4> selection{0, 0, 4, 0};
            if (!encoder.SetPushConstants(0, 0, std::as_bytes(std::span{selection}))) return false;
            encoder.Dispatch(4, 4, 1);
            return true; }).ReadTexture(image).WriteBuffer(values);
        graph.AddCopyPass("read back", BufferCopyData{values, result, byteSize}, &RecordBufferCopy).ReadBuffer(values).WriteBuffer(result);
        graph.AddRasterPass("load", 0u, RecordEmptySubpass).WriteColor(0, image, LoadAction::Load, StoreAction::Store).NeverCull();
        graph.MarkOutput(result);
    };
    auto frames = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(frames->RunFrame(), FrameRunResult::Submitted);
    frames->WaitIdle();
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readback)), vector<uint32_t>(16, 37));
}
#endif

class BufferUploadGpuTest : public gpu::test::BackendTest {
protected:
    void VerifyUploads(uint32_t slots) {
        auto& device = GetDevice();
        auto& queue = gpu::test::DirectQueue(device);
        DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
        auto buffer = GpuBuffer::Create(device, {.Size = 32, .Usage = BufferUse::CopySource}).Unwrap();
        auto middle = gpu::test::CreateReadbackBuffer(device, 32).Unwrap();
        auto output = gpu::test::CreateReadbackBuffer(device, 32).Unwrap();
        auto pipeline = make_unique<UploadPipeline>(context, slots);
        auto* runner = pipeline.get();
        auto scheduler = FrameScheduler::Create(context, std::move(pipeline), slots).Unwrap();
        vector<byte> original(32), expected(32);
        for (size_t i = 0; i < original.size(); ++i) original[i] = static_cast<byte>(i);
        const array patch{byte{91}, byte{92}, byte{93}, byte{94}};
        expected = original;
        std::copy(patch.begin(), patch.end(), expected.begin() + 4);
        runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
            const auto dst = graph.ImportPersistentOwned(buffer);
            graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(std::span{original}.first(16)));
            graph.UploadBuffer(dst, 16, RDGUploadSource::BorrowedBytes(std::span{original}.subspan(16)));
            const auto before = graph.ImportBuffer(middle.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
            graph.AddCopyPass("middle consumer", BufferCopyData{dst, before, 32}, &RecordBufferCopy).ReadBuffer(dst).WriteBuffer(before).NeverCull();
            graph.UploadBuffer(dst, 4, RDGUploadSource::BorrowedBytes(patch));
            const auto result = graph.ImportBuffer(output.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
            graph.AddCopyPass("after patch", BufferCopyData{dst, result, 32}, &RecordBufferCopy).ReadBuffer(dst).WriteBuffer(result);
            graph.MarkOutput(result);
        };
        scheduler->RunFrame();
        scheduler->WaitIdle();
        EXPECT_EQ(gpu::test::MapAndRead(*middle), original);
        EXPECT_EQ(gpu::test::MapAndRead(*output), expected);
        const array tail{byte{101}, byte{102}, byte{103}};
        for (uint32_t frame = 0; frame <= slots; ++frame) {
            runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
                const auto dst = graph.ImportPersistentOwned(buffer);
                EXPECT_EQ(dst, graph.ImportPersistentOwned(buffer));
                graph.UploadBuffer(dst, 28, RDGUploadSource::BorrowedBytes(tail));
                const auto result = graph.ImportBuffer(output.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
                graph.AddCopyPass("tail read", BufferCopyData{dst, result, 32}, &RecordBufferCopy).ReadBuffer(dst).WriteBuffer(result);
                graph.MarkOutput(result);
                if (frame == slots) buffer.Reset();
            };
            scheduler->RunFrame();
        }
        scheduler->WaitIdle();
        std::copy(tail.begin(), tail.end(), expected.begin() + 28);
        EXPECT_EQ(gpu::test::MapAndRead(*output), expected);
    }
};

TEST_P(BufferUploadGpuTest, OverlapIntermediateConsumerTailAndOwnershipSingleSlot) { VerifyUploads(1); }
TEST_P(BufferUploadGpuTest, OverlapIntermediateConsumerTailAndOwnershipThreeSlots) { VerifyUploads(3); }

TEST_P(BufferUploadGpuTest, UploadPageUsageTracksEachPoolAndFrameSlot) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    auto buffer = GpuBuffer::Create(device, {.Size = 32, .Usage = BufferUse::CopySource}).Unwrap();
    auto pipeline = make_unique<UploadPipeline>(context, 2, 1024);
    auto* runner = pipeline.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    const array<byte, 32> bytes{};
    runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto dst = graph.ImportPersistentOwned(buffer);
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(dst);
    };
    auto& first = scheduler->BeginFrame();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto staging = runner->GetUploadPageUsage(first);
    EXPECT_EQ(staging.StagingUsed, bytes.size());
    EXPECT_EQ(staging.StagingCapacity, 1024u);
    EXPECT_EQ(staging.DynamicUsed, 0u);
    EXPECT_EQ(staging.DynamicCapacity, 0u);

    runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto vertex = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{bytes.size(), BufferUse::Vertex}, RDGUploadSource::BorrowedBytes(bytes));
        graph.MarkOutput(vertex);
    };
    auto& second = scheduler->BeginFrame();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto dynamic = runner->GetUploadPageUsage(second);
    EXPECT_EQ(dynamic.StagingUsed, 0u);
    EXPECT_EQ(dynamic.StagingCapacity, 0u);
    EXPECT_EQ(dynamic.DynamicUsed, bytes.size());
    EXPECT_EQ(dynamic.DynamicCapacity, 1024u);
    EXPECT_EQ(runner->GetUploadPageUsage(first).StagingUsed, bytes.size());

    runner->Build = [](RDGBuilder&, FrameSlot&) {};
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto recycled = runner->GetUploadPageUsage(first);
    EXPECT_EQ(recycled.StagingUsed, 0u);
    EXPECT_EQ(recycled.StagingCapacity, staging.StagingCapacity);
    EXPECT_EQ(runner->GetUploadPageUsage(second).DynamicUsed, bytes.size());
    scheduler->WaitIdle();
}

TEST_P(BufferUploadGpuTest, ManySmallMixedUploadsAndOverlappingTilesReadBack) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto buffer = GpuBuffer::Create(device, {.Size = 2048, .Usage = BufferUse::CopySource}).Unwrap();
    auto texture = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 32, .Height = 16, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::CopyDestination | TextureUse::CopySource | TextureUse::Resource}).Unwrap();
    auto middle = gpu::test::CreateReadbackBuffer(device, 2048).Unwrap();
    auto output = gpu::test::CreateReadbackBuffer(device, 2048).Unwrap();
    vector<uint32_t> original(512), expected(512);
    for (uint32_t i = 0; i < 512; ++i) original[i] = i | 0xff000000;
    expected = original;
    expected[1] = 0xffabcdef;
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto dst = graph.ImportPersistentOwned(buffer);
        const auto image = graph.ImportTexture(texture.get(), TextureSyncState::Undefined(), TextureSyncState::ShaderRead());
        for (uint32_t i = 0; i < 512; ++i) {
            const auto bytes = std::as_bytes(std::span{original}.subspan(i, 1));
            graph.UploadBuffer(dst, i * 4, RDGUploadSource::BorrowedBytes(bytes));
            graph.UploadTexture(image, {.X = i % 32, .Y = i / 32, .Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(bytes, 4));
        }
        const auto before = graph.ImportBuffer(middle.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        graph.AddCopyPass("before patch", BufferCopyData{dst, before, 2048}, &RecordBufferCopy).ReadBuffer(dst).WriteBuffer(before).NeverCull();
        const auto patch = std::as_bytes(std::span{expected}.subspan(1, 1));
        graph.UploadBuffer(dst, 4, RDGUploadSource::BorrowedBytes(patch));
        graph.UploadBuffer(dst, 0, RDGUploadSource::BorrowedBytes({}));
        graph.UploadTexture(image, {.X = 1, .Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(std::as_bytes(std::span{original}.subspan(1, 1)), 4));
        graph.UploadTexture(image, {.X = 1, .Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(patch, 4));
        const auto result = graph.ImportBuffer(output.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        graph.AddCopyPass("after patch", BufferCopyData{dst, result, 2048}, &RecordBufferCopy).ReadBuffer(dst).WriteBuffer(result);
        graph.MarkOutput(result);
        graph.MarkOutput(image);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    scheduler->WaitIdle();
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*middle)), original);
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*output)), expected);
    EXPECT_EQ(buffer->GetSubmittedState(), BufferSyncState::Common());
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::ReadTexture(device, *texture, TextureSyncState::ShaderRead())), expected);
}

TEST_P(BufferUploadGpuTest, ScatterUploadBuffersAndCopyBufferUseStagingPoolAndReadBack) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto a = GpuBuffer::Create(device, {.Size = 64, .Usage = BufferUse::CopySource | BufferUse::Vertex}).Unwrap();
    auto b = GpuBuffer::Create(device, {.Size = 64, .Usage = BufferUse::CopySource | BufferUse::Vertex}).Unwrap();
    auto c = GpuBuffer::Create(device, {.Size = 64, .Usage = BufferUse::CopySource | BufferUse::Vertex}).Unwrap();
    auto readA = gpu::test::CreateReadbackBuffer(device, 64).Unwrap();
    auto readB = gpu::test::CreateReadbackBuffer(device, 64).Unwrap();
    auto readC = gpu::test::CreateReadbackBuffer(device, 64).Unwrap();
    const array<uint32_t, 12> packed{1, 2, 3, 4, 10, 20, 30, 40, 100, 200, 300, 400};
    const array<uint32_t, 4> zeros{0, 0, 0, 0};
    const array<BufferRange, 2> rangesA{BufferRange{0, 16}, BufferRange{32, 16}};
    const array<BufferRange, 1> rangesB{BufferRange{16, 16}};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    auto* runner = pipeline.get();
    runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto ha = graph.ImportPersistentOwned(a);
        const auto hb = graph.ImportPersistentOwned(b);
        const auto hc = graph.ImportPersistentOwned(c);
        const auto rbA = graph.ImportBuffer(readA.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        const auto rbB = graph.ImportBuffer(readB.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        const auto rbC = graph.ImportBuffer(readC.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        graph.UploadBuffer(ha, 16, RDGUploadSource::BorrowedBytes(std::as_bytes(std::span{zeros})));
        graph.UploadBuffer(ha, 48, RDGUploadSource::BorrowedBytes(std::as_bytes(std::span{zeros})));
        const array<RDGBufferUploadDestination, 2> dests{
            RDGBufferUploadDestination{ha, rangesA},
            RDGBufferUploadDestination{hb, rangesB},
        };
        graph.UploadBuffers(dests, RDGUploadSource::BorrowedBytes(std::as_bytes(std::span{packed})));
        graph.CopyBuffer(ha, 0, hc, 0, 64);
        graph.CopyBuffer(ha, 0, rbA, 0, 64);
        graph.CopyBuffer(hb, 0, rbB, 0, 64);
        graph.CopyBuffer(hc, 0, rbC, 0, 64);
        graph.MarkOutput(rbA);
        graph.MarkOutput(rbB);
        graph.MarkOutput(rbC);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    auto& slot = scheduler->BeginFrame();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto usage = runner->GetUploadPageUsage(slot);
    EXPECT_GT(usage.StagingUsed, 0u);
    EXPECT_EQ(usage.DynamicUsed, 0u);
    scheduler->WaitIdle();
    const auto outA = gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readA));
    const auto outB = gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readB));
    const auto outC = gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readC));
    const vector<uint32_t> expectedA{1, 2, 3, 4, 0, 0, 0, 0, 10, 20, 30, 40, 0, 0, 0, 0};
    EXPECT_EQ(outA, expectedA);
    EXPECT_EQ(outC, expectedA);
    EXPECT_EQ(outB[4], 100u);
    EXPECT_EQ(outB[5], 200u);
    EXPECT_EQ(outB[6], 300u);
    EXPECT_EQ(outB[7], 400u);
}

TEST_P(BufferUploadGpuTest, ExternalSubmissionPublishesCopyDestinationForRdgReadback) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    const array<uint32_t, 4> values{17, 29, 41, 53};
    const auto bytes = std::as_bytes(std::span{values});
    auto buffer = GpuBuffer::Create(device, {.Size = bytes.size(), .Usage = BufferUse::CopySource}).Unwrap();
    auto source = gpu::test::CreateUploadBuffer(device, bytes, BufferUse::CopySource).Unwrap();
    auto readback = gpu::test::CreateReadbackBuffer(device, bytes.size()).Unwrap();
    auto external = gpu::test::BeginRecording(device);
    gpu::test::Barrier(*external.Commands, {MakeBufferBarrier(source.get(), BufferSyncState::HostWrite(), BufferSyncState::CopySource()),
                                            MakeBufferBarrier(buffer->GetBuffer(), BufferSyncState::Common(), BufferSyncState::CopyDest())});
    external.Commands->CopyBufferToBuffer(buffer->GetBuffer(), 0, source.get(), 0, bytes.size());
    external.Commands->End();
    auto* command = external.Commands.get();
    queue.Submit({.CmdBuffers = std::span{&command, 1}});
    buffer->CommitSubmittedState(BufferSyncState::CopyDest());

    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const auto input = graph.ImportPersistentOwned(buffer);
        const auto output = graph.ImportBuffer(readback.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        graph.AddCopyPass("read external upload", BufferCopyData{input, output, bytes.size()}, &RecordBufferCopy).ReadBuffer(input).WriteBuffer(output);
        graph.MarkOutput(output);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    EXPECT_EQ(buffer->GetSubmittedState(), BufferSyncState::Common());
    scheduler->WaitIdle();
    EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readback)), (vector<uint32_t>{values.begin(), values.end()}));
}

TEST_P(BufferUploadGpuTest, DynamicCopyUsesNonzeroSliceOffsetWithoutDeviceUploadCopy) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto output = gpu::test::CreateReadbackBuffer(device, 16).Unwrap();
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        const array<byte, 16> first{byte{1}}, second{byte{42}};
        const auto a = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{16, BufferUse::CopySource}, RDGUploadSource::SnapshotBytes(first));
        const auto b = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{16, BufferUse::CopySource}, RDGUploadSource::SnapshotBytes(second));
        graph.MarkOutput(a);
        const auto out = graph.ImportBuffer(output.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        graph.AddCopyPass("slice", BufferCopyData{b, out, 16}, +[](const BufferCopyData& data, RDGCopyPassContext& context) noexcept {
            const auto slice = context.ResolveBuffer(data.Source);
            EXPECT_GT(slice.Offset, 0u);
            EXPECT_EQ(slice.Buffer->GetDesc().Usage, BufferUse::MapWrite | BufferUse::CopySource);
            return RecordBufferCopy(data, context); }).ReadBuffer(b).WriteBuffer(out);
        graph.MarkOutput(out);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    scheduler->WaitIdle();
    EXPECT_EQ(gpu::test::MapAndRead(*output)[0], byte{42});
}

TEST_P(BufferUploadGpuTest, ConstantsUseNonzeroOffsetsAcrossPagesAndReuseParameterSets) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto result = device.CreateBuffer({.Size = 8, .Usage = BufferUse::UnorderedAccess | BufferUse::CopySource}).Unwrap();
    auto readback = gpu::test::CreateReadbackBuffer(device, 8).Unwrap();
    const array bindings{
        BindingDescriptor{.BindingId = 0, .Kind = BindingKind::RWStructuredBuffer, .Count = 1, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{GetBindingRegisterClass(BindingKind::RWStructuredBuffer), 0, 0, D3D12BufferPlacement::Table}, .Vulkan = VulkanBindingDescriptor{0, 0}},
        BindingDescriptor{.BindingId = 2, .Kind = BindingKind::CBuffer, .Count = 1, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{GetBindingRegisterClass(BindingKind::CBuffer), 0, 0, D3D12BufferPlacement::Table}, .Vulkan = VulkanBindingDescriptor{0, 2}}};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor layoutGroup{0, group.get()};
    auto layout = device.CreatePipelineLayout({.Groups = std::span{&layoutGroup, 1}, .PushConstants = {}}).Unwrap();
    auto shader = gpu::test::LoadShader(device, "compute", "ReadConstants", ShaderStage::Compute).Unwrap();
    auto kernel = device.CreateComputePipelineState({.PipelineLayout = layout.get(), .CS = ShaderEntry{shader.get(), "ReadConstants"}}).Unwrap();
    array<unique_ptr<ShaderParameterSet>, 2> sets{device.CreateShaderParameterSet({group.get()}).Unwrap(), device.CreateShaderParameterSet({group.get()}).Unwrap()};
    auto pipeline = make_unique<UploadPipeline>(context, 1, 512);
    auto* runner = pipeline.get();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    for (uint32_t frame = 0; frame < 2; ++frame) {
        runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
            const array<byte, 256> padding{};
            const auto prefix = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{256, BufferUse::CBuffer}, RDGUploadSource::SnapshotBytes(padding));
            graph.MarkOutput(prefix);
            const auto output = graph.ImportBuffer(result.get(), frame ? BufferSyncState::Common() : BufferSyncState::Undefined(), BufferSyncState::Common());
            for (uint32_t i = 0; i < 2; ++i) {
                const array<uint32_t, 2> value{42u + frame + i * 49, i};
                const auto constants = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{80, BufferUse::CBuffer, 256},
                                                          RDGUploadSource::Generated(80, value, +[](const array<uint32_t, 2>& data, RDGUploadWriteContext& ctx) noexcept {
                        std::fill(ctx.Bytes.begin(), ctx.Bytes.end(), byte{0});
                        std::memcpy(ctx.Bytes.data(), data.data(), 8);
                        return true; }));
                struct Data {
                    RDGBufferHandle Constants, Output;
                    ShaderParameterSet* Set;
                    ComputePipelineState* Pipeline;
                    uint32_t Index;
                };
                graph.AddComputePass("read sliced constants", Data{constants, output, sets[i].get(), kernel.get(), i}, +[](const Data& data, RDGComputePassContext& ctx) noexcept {
                        ctx.GetEncoder().BindComputePipelineState(data.Pipeline);
                        ctx.GetEncoder().BindShaderParameterSet(0, data.Set);
                        ctx.GetEncoder().Dispatch(1, 1, 1);
                        return true; }, +[](Data& data, RDGPrepareContext& ctx) noexcept {
                        const auto constants = ctx.ResolveBuffer(data.Constants), output = ctx.ResolveBuffer(data.Output);
                        data.Set->ResetBindingsForReuse();
                        if (data.Index == 0) {
                            EXPECT_EQ(constants.Offset, 256u);
                        }
                        if (data.Index == 1) {
                            EXPECT_EQ(constants.Offset, 0u);
                        }
                        return data.Set->Set(2, 0, ShaderBufferBinding{constants.Buffer.Get(), {constants.Offset, constants.Size}, 0}) &&
                               data.Set->Set(0, 0, ShaderBufferBinding{output.Buffer.Get(), {output.Offset, output.Size}, 4}) && data.Set->FlushWrites(); }).ReadBuffer(constants, BufferSyncState::CBuffer()).WriteBuffer(output);
            }
            const auto out = graph.ImportBuffer(readback.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
            graph.AddCopyPass("read constants", BufferCopyData{output, out, 8}, &RecordBufferCopy).ReadBuffer(output).WriteBuffer(out);
            graph.MarkOutput(out);
        };
        scheduler->RunFrame();
        scheduler->WaitIdle();
        EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readback)), (vector<uint32_t>{42 + frame, 91 + frame}));
    }
    for (auto& set : sets) set->ResetBindingsForReuse();
}

INSTANTIATE_TEST_SUITE_P(Backends, BufferUploadGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

class TextureUploadGpuTest : public gpu::test::BackendTest {
protected:
    enum class Initialization { Upload, CopyPass, ExternalCopy };
    void VerifyTexture(Initialization initialization) {
        auto& device = GetDevice();
        auto& queue = gpu::test::DirectQueue(device);
        DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
        auto texture = GpuTexture::Create(device, {.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .ArrayLayers = 2, .MipLevels = 3, .Format = TextureFormat::R32_UINT}).Unwrap();
        vector<uint32_t> expected;
        array<array<uint32_t, 3>, 2> offsets{};
        for (uint32_t layer = 0; layer < 2; ++layer) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                offsets[layer][mip] = static_cast<uint32_t>(expected.size());
                for (uint32_t i = 0; i < (4u >> mip) * (4u >> mip); ++i) expected.push_back(1000 * layer + 100 * mip + i + 1);
            }
        }
        const auto byteSize = expected.size() * 4;
        auto output = device.CreateBuffer({.Size = byteSize, .Usage = BufferUse::UnorderedAccess | BufferUse::CopySource}).Unwrap();
        auto readback = gpu::test::CreateReadbackBuffer(device, byteSize).Unwrap();
        TextureLoadProgram program{device};
        auto parameters = device.CreateShaderParameterSet({program.Group.get()}).Unwrap();
        ASSERT_TRUE(parameters->Set(0, 0, texture->GetDefaultView().Unwrap()));
        ASSERT_TRUE(parameters->Set(1, 0, ShaderBufferBinding{output.get(), {0, byteSize}, 4}));
        ASSERT_TRUE(parameters->FlushWrites());
        vector<unique_ptr<Buffer>> externalSources;
        std::optional<gpu::test::Recording> external;
        auto pipeline = make_unique<UploadPipeline>(context, 2);
        auto* runner = pipeline.get();
        auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
        runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
            const auto image = graph.ImportPersistentOwned(texture);
            for (uint32_t layer = 0; layer < 2; ++layer) {
                for (uint32_t mip = 0; mip < 3; ++mip) {
                    const auto width = 4u >> mip;
                    const TextureRegion2D region{mip, layer, 0, 0, width, width};
                    if (initialization == Initialization::CopyPass) {
                        const auto pitchAlignment = std::max(1u, device.GetCapabilities().Limits.TextureDataPitchAlignment);
                        const auto pitch = ((width * 4 + pitchAlignment - 1) / pitchAlignment) * pitchAlignment;
                        vector<byte> bytes(pitch * (width - 1) + width * 4);
                        for (uint32_t row = 0; row < width; ++row)
                            std::memcpy(bytes.data() + row * pitch, expected.data() + offsets[layer][mip] + row * width, width * 4);
                        const auto sourceSize = bytes.size();
                        const auto source = graph.CreateDynamicBuffer(RDGDynamicBufferDescriptor{sourceSize, BufferUse::CopySource, device.GetCapabilities().Limits.TextureDataPlacementAlignment}, RDGUploadSource::OwnedBytes(std::move(bytes)));
                        struct Data {
                            RDGBufferHandle Source;
                            RDGTextureHandle Target;
                            TextureRegion2D Region;
                            uint32_t Pitch;
                        };
                        graph.AddCopyPass("ordinary texture initialization", Data{source, image, region, pitch}, +[](const Data& data, RDGCopyPassContext& ctx) noexcept {
                            const auto source = ctx.ResolveBuffer(data.Source);
                            return ctx.GetCommandBuffer().CopyBufferToTextureRegion({source.Buffer.Get(), &ctx.Resolve(data.Target),
                                {source.Offset, data.Pitch, data.Region}}); }).ReadBuffer(source).WriteTexture(image);
                    } else if (layer == 1) {
                        struct Pixels {
                            std::span<const uint32_t> Values;
                            uint32_t Width;
                        };
                        graph.UploadTexture(image, region, RDGTextureUploadSource::Generated(uint64_t{width} * width * 4, Pixels{std::span{expected}.subspan(offsets[layer][mip], width * width), width}, +[](const Pixels& data, RDGUploadWriteContext& write) noexcept {
                                for (uint32_t row = 0; row < data.Width; ++row)
                                    std::memcpy(write.Bytes.data() + row * write.RowPitch, data.Values.data() + row * data.Width, write.RowBytes);
                                return true; }));
                    } else {
                        // 源行 padding 刻意不服从设备 staging 对齐。
                        vector<byte> bytes((width + 1) * 4 * width, byte{0});
                        for (uint32_t row = 0; row < width; ++row)
                            std::memcpy(bytes.data() + row * (width + 1) * 4, expected.data() + offsets[layer][mip] + row * width, width * 4);
                        graph.UploadTexture(image, region, RDGTextureUploadSource::OwnedBytes(std::move(bytes), (width + 1) * 4));
                    }
                }
            }
            graph.MarkOutput(image);
        };
        if (initialization == Initialization::ExternalCopy) {
            external.emplace(gpu::test::BeginRecording(device));
            gpu::test::Barrier(*external->Commands, {MakeTextureBarrier(texture->GetTexture(), TextureSyncState::Undefined(), TextureSyncState::CopyDest())});
            for (uint32_t layer = 0; layer < 2; ++layer) {
                for (uint32_t mip = 0; mip < 3; ++mip) {
                    const auto width = 4u >> mip;
                    const auto pitch = gpu::test::CopyRowPitch(device, width, 4);
                    vector<byte> bytes(pitch * (width - 1) + width * 4);
                    for (uint32_t row = 0; row < width; ++row)
                        std::memcpy(bytes.data() + row * pitch, expected.data() + offsets[layer][mip] + row * width, width * 4);
                    auto source = gpu::test::CreateUploadBuffer(device, bytes, BufferUse::CopySource).Unwrap();
                    gpu::test::Barrier(*external->Commands, {MakeBufferBarrier(source.get(), BufferSyncState::HostWrite(), BufferSyncState::CopySource())});
                    ASSERT_TRUE(external->Commands->CopyBufferToTextureRegion({source.get(), texture->GetTexture(), {0, pitch, {mip, layer, 0, 0, width, width}}}));
                    externalSources.push_back(std::move(source));
                }
            }
            external->Commands->End();
            auto* command = external->Commands.get();
            queue.Submit({.CmdBuffers = std::span{&command, 1}});
            texture->CommitSubmittedState(TextureSyncState::CopyDest());
        } else {
            scheduler->RunFrame();
            EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::ShaderRead());
        }
        const array<uint32_t, 4> tile{9001, 9002, 9003, 9004};
        runner->Build = [&](RDGBuilder& graph, FrameSlot&) {
            const auto image = graph.ImportPersistentOwned(texture);
            graph.UploadTexture(image, {.X = 1, .Y = 1, .Width = 2, .Height = 2}, RDGTextureUploadSource::BorrowedBytes(std::as_bytes(std::span{tile}), 8));
            const auto values = graph.ImportBuffer(output.get(), BufferSyncState::Undefined(), BufferSyncState::Common());
            const auto result = graph.ImportBuffer(readback.get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
            struct Data {
                ComputePipelineState* Kernel;
                ShaderParameterSet* Parameters;
                array<array<uint32_t, 3>, 2> Offsets;
            };
            graph.AddComputePass("sample all subresources", Data{program.Kernel.get(), parameters.get(), offsets}, +[](const Data& data, RDGComputePassContext& ctx) noexcept {
                auto& encoder = ctx.GetEncoder();
                encoder.BindComputePipelineState(data.Kernel);
                encoder.BindShaderParameterSet(0, data.Parameters);
                for (uint32_t layer = 0; layer < 2; ++layer) {
                    for (uint32_t mip = 0; mip < 3; ++mip) {
                        const array<uint32_t, 4> selection{mip, layer, 4u >> mip, data.Offsets[layer][mip]};
                        if (!encoder.SetPushConstants(0, 0, std::as_bytes(std::span{selection}))) return false;
                        encoder.Dispatch(4u >> mip, 4u >> mip, 1);
                    }
                }
                return true; }).ReadTexture(image).WriteBuffer(values);
            graph.AddCopyPass("read texture values", BufferCopyData{values, result, byteSize}, &RecordBufferCopy).ReadBuffer(values).WriteBuffer(result);
            graph.MarkOutput(result);
        };
        scheduler->RunFrame();
        scheduler->WaitIdle();
        expected[5] = 9001;
        expected[6] = 9002;
        expected[9] = 9003;
        expected[10] = 9004;
        EXPECT_EQ(gpu::test::FromBytes<uint32_t>(gpu::test::MapAndRead(*readback)), expected);
        EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::ShaderRead());
    }
};

TEST_P(TextureUploadGpuTest, ComputeMipChainReadsPreviousSliceAndWritesNextSlice) {
    FailOnNativeWarnings = true;
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &gpu::test::DirectQueue(device)};
    const auto library = std::filesystem::path{RADRAY_SHADERLIB_DIR};
    const auto bytes = ReadBinaryFile(library.parent_path() / "modules/runtime/tests/rdg_mip_chain.hlsl");
    ASSERT_TRUE(bytes);
    const array includes{library};
    const bool d3d = device.GetBackend() == GpuBackend::D3D12;
    const auto target = d3d ? shader::ShaderTargetMask::DXIL : shader::ShaderTargetMask::SPIRV;
    shader::Client compiler;
    const auto contract = compiler.DiscoverSourceContract({"rdg_mip_chain.hlsl", *bytes, {}, target}, includes);
    ASSERT_TRUE(contract.Succeeded()) << contract.Diagnostics;
    const auto compiled = compiler.CompileVariant({.SourceName = "rdg_mip_chain.hlsl", .RootSource = *bytes, .Defines = {}, .Assignments = {}, .Targets = target, .ExpectedContract = contract.Value->Hash}, includes);
    ASSERT_TRUE(compiled.Succeeded()) << compiled.Diagnostics;
    const auto& stage = compiled.Value->front().Stages.front();
    const auto code = device.CreateShader({stage.Bytecode, d3d ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV, ShaderStage::Compute}).Unwrap();
    const array bindings{
        BindingDescriptor{.BindingId = 0, .Kind = BindingKind::Texture, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, 0}, .Vulkan = VulkanBindingDescriptor{0, 0}},
        BindingDescriptor{.BindingId = 1, .Kind = BindingKind::RWTexture, .Stages = ShaderStage::Compute, .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::UAV, 1}, .Vulkan = VulkanBindingDescriptor{0, 1}}};
    shared_ptr<BindingGroupLayout> group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor layoutGroup{0, group.get()};
    auto layout = device.CreatePipelineLayout({std::span{&layoutGroup, 1}, {}}).Unwrap();
    auto kernel = device.CreateComputePipelineState({.PipelineLayout = layout.get(), .CS = ShaderEntry{code.get(), "Downsample"}}).Unwrap();
    AsyncReadbackQueue reads{device};
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    array<uint32_t, 64> pixels{};
    for (uint32_t i = 0; i < pixels.size(); ++i) pixels[i] = (i * 37u) % 67u;
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        auto image = graph.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 8, .Height = 8, .DepthOrArraySize = 1, .MipLevels = 4, .SampleCount = 1, .Format = TextureFormat::R32_UINT, .Usage = TextureUse::Resource | TextureUse::UnorderedAccess | TextureUse::CopySource | TextureUse::CopyDestination});
        graph.UploadTexture(image, {0, 0, 0, 0, 8, 8}, RDGTextureUploadSource::BorrowedBytes(std::as_bytes(std::span{pixels})));
        struct Data {
            RDGTextureHandle Image;
            SubresourceRange Src, Dst;
            ComputePipelineState* Kernel;
            shared_ptr<BindingGroupLayout> Group;
            Nullable<ShaderParameterSet*> Set{nullptr};
        };
        for (uint32_t mip = 1; mip < 4; ++mip) {
            graph.AddComputePass("mip maximum", Data{image, {0, 1, mip - 1, 1, TextureAspect::Color}, {0, 1, mip, 1, TextureAspect::Color}, kernel.get(), group}, [](RDGComputePassBuilder& pass, Data& d) { pass.ReadTexture(d.Image, d.Src).WriteTexture(d.Image, d.Dst); }, +[](const Data& d, RDGComputePassContext& ctx) noexcept {
                    auto& encoder = ctx.GetEncoder();
                    encoder.BindComputePipelineState(d.Kernel);
                    encoder.BindShaderParameterSet(0,d.Set.Get());
                    const auto width=8u>>d.Dst.BaseMipLevel;
                    encoder.Dispatch(width,width,1);
                    return true; }, +[](Data& d, RDGPrepareContext& ctx) noexcept {
                    auto src=ctx.ResolveView(d.Image,{.Dim=TextureDimension::Dim2D,.Range=d.Src});
                    auto dst=ctx.ResolveView(d.Image,{.Dim=TextureDimension::Dim2D,.Range=d.Dst,.Usage=TextureViewUsage::UnorderedAccess});
                    if(!src || !dst) return false;
                    const array entries{TransientParameterBinding{0,0,src.Get()},TransientParameterBinding{1,0,dst.Get()}};
                    d.Set=ctx.GetSlot().AcquireParameterSet(d.Group,entries);
                    return bool(d.Set); });
        }
        for (uint32_t mip = 1; mip < 4; ++mip) EXPECT_TRUE(reads.EnqueueTexture(graph, mip, image, mip));
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    reads.MarkSubmitted(1);
    scheduler->WaitIdle();
    for (uint32_t mip = 1; mip < 4; ++mip) {
        ReadbackResultInfo info{};
        array<uint32_t, 16> values{};
        ASSERT_EQ(reads.Poll(mip, 1, info, reinterpret_cast<byte*>(values.data()), sizeof(values)), ReadbackStatus::Ready);
        const uint32_t width = 8u >> mip, step = 1u << mip;
        for (uint32_t y = 0; y < width; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t expected = 0;
                for (uint32_t j = 0; j < step; ++j)
                    for (uint32_t i = 0; i < step; ++i)
                        expected = std::max(expected, pixels[(y * step + j) * 8 + x * step + i]);
                EXPECT_EQ(values[y * width + x], expected) << "mip " << mip;
            }
    }
}

TEST_P(TextureUploadGpuTest, MipsLayersSourcePaddingAndNextFrameTile) { VerifyTexture(Initialization::Upload); }

TEST_P(TextureUploadGpuTest, GraphPacksPaddedVolumeSlicesAndCopiesCubeTailBlock) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    const auto usage = TextureUse::CopySource | TextureUse::CopyDestination;
    auto cube = GpuTexture::Create(device, {.Dim = TextureDimension::Cube, .Width = 4, .Height = 4, .ArrayLayers = 6,
                                            .MipLevels = 3, .Format = TextureFormat::BC1_UNORM, .Usage = usage}).Unwrap();
    auto volume = GpuTexture::Create(device, {.Dim = TextureDimension::Dim3D, .Width = 2, .Height = 2, .ArrayLayers = 3,
                                              .Format = TextureFormat::R8_UNORM, .Usage = usage}).Unwrap();
    const uint32_t rowPitch = gpu::test::CopyRowPitch(device, 2, 1);
    auto cubeOutput = gpu::test::CreateReadbackBuffer(device, gpu::test::CopyRowPitch(device, 1, 8)).Unwrap();
    auto volumeOutput = gpu::test::CreateReadbackBuffer(device, 6 * rowPitch).Unwrap();
    const array<byte, 8> block{byte{1}, byte{2}, byte{3}, byte{4}, byte{5}, byte{6}, byte{7}, byte{8}};
    vector<byte> source(22, byte{0xec});
    for (uint32_t z = 0; z < 2; ++z)
        for (uint32_t y = 0; y < 2; ++y)
            std::fill_n(source.begin() + z * 16 + y * 4, 2, byte(8 * z + y));
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        auto cubeHandle = graph.ImportPersistentOwned(cube);
        auto volumeHandle = graph.ImportPersistentOwned(volume);
        graph.UploadTexture(cubeHandle, {2, 5, 0, 0, 1, 1}, RDGTextureUploadSource::BorrowedBytes(block));
        graph.UploadTexture(volumeHandle, {0, 0, 0, 0, 2, 2, 1, 2}, RDGTextureUploadSource::BorrowedBytes(source, 4, 4));
        auto read = [&](RDGTextureHandle texture, Buffer& output, SubresourceRange range) {
            auto result = graph.ImportBuffer(&output, BufferSyncState::Undefined(), BufferSyncState::HostRead());
            struct Data {
                RDGTextureHandle Texture;
                RDGBufferHandle Output;
                SubresourceRange Range;
            };
            graph.AddCopyPass("read uploaded mip", Data{texture, result, range}, +[](const Data& data, RDGCopyPassContext& ctx) noexcept {
                const auto slice = ctx.ResolveBuffer(data.Output);
                ctx.GetCommandBuffer().CopyTextureToBuffer(slice.Buffer.Get(), slice.Offset, &ctx.Resolve(data.Texture), data.Range);
                return true;
            }).ReadTexture(texture, range).WriteBuffer(result);
            graph.MarkOutput(result);
        };
        read(cubeHandle, *cubeOutput, {5, 1, 2, 1});
        read(volumeHandle, *volumeOutput, {0, 1, 0, 1});
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    scheduler->RunFrame();
    scheduler->WaitIdle();
    auto bytes = gpu::test::MapAndRead(*cubeOutput);
    ASSERT_GE(bytes.size(), block.size());
    EXPECT_TRUE(std::equal(block.begin(), block.end(), bytes.begin()));
    bytes = gpu::test::MapAndRead(*volumeOutput);
    ASSERT_EQ(bytes.size(), 6 * rowPitch);
    for (uint32_t z = 0; z < 2; ++z)
        for (uint32_t y = 0; y < 2; ++y)
            for (uint32_t x = 0; x < 2; ++x)
                EXPECT_EQ(bytes[(2 + z * 2 + y) * rowPitch + x], byte(8 * z + y));
}

TEST_P(TextureUploadGpuTest, AttachmentOnlyImportKeepsSubmittedStateAcrossGraphs) {
    auto& device = GetDevice();
    auto& queue = gpu::test::DirectQueue(device);
    DeviceContext context{shared_ptr<Device>{&device, [](Device*) {}}, &queue};
    auto texture = GpuTexture::Create(device, {.Width = 4, .Height = 4, .Format = TextureFormat::RGBA8_UNORM,
                                               .Usage = TextureUse::RenderTarget}).Unwrap();
    EXPECT_FALSE(texture->GetDefaultView());
    EXPECT_FALSE(TextureAsset::Create(texture));
    auto pipeline = make_unique<UploadPipeline>(context, 1);
    pipeline->Build = [&](RDGBuilder& graph, FrameSlot&) {
        auto handle = graph.ImportPersistentOwned(texture);
        struct Data {};
        graph.AddRasterPass("clear", Data{}, +[](const Data&, RDGRasterPassContext&) noexcept { return true; })
            .WriteColor(0, handle, LoadAction::Clear, StoreAction::Store, {{0, 0, 0, 1}});
        graph.MarkOutput(handle);
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 1).Unwrap();
    for (uint32_t frame = 0; frame < 2; ++frame) {
        scheduler->RunFrame();
        EXPECT_EQ(texture->GetSubmittedState(), TextureSyncState::RenderTarget());
    }
    scheduler->WaitIdle();
}

TEST_P(TextureUploadGpuTest, TextureAssetsClassifyReplacementAndReuseSamplingViews) {
    auto& device = GetDevice();
    const GpuTextureDescriptor desc{.Width = 8, .Height = 8, .MipLevels = 3, .Format = TextureFormat::BC3_UNORM};
    auto texture = GpuTexture::Create(device, desc).Unwrap();
    auto first = TextureAsset::Create(texture);
    auto same = TextureAsset::Create(texture);
    auto replacement = TextureAsset::Create(GpuTexture::Create(device, desc).Unwrap());
    ASSERT_TRUE(first && same && replacement);
    EXPECT_EQ(first->GetDefaultView(), texture->GetDefaultView().Get());
    EXPECT_EQ(first->ClassifyReload(*same).Kind, AssetReloadKind::Compatible);
    EXPECT_EQ(first->ClassifyReload(*replacement).Kind, AssetReloadKind::Breaking);
    GpuTextureViewKey key{.Dim = desc.Dim, .Format = desc.Format, .Range = SubresourceRange::AllSub(), .Usage = TextureViewUsage::Resource};
    EXPECT_EQ(texture->GetOrCreateView(device, key).Get(), first->GetDefaultView());
    key.Range = {0, 1, 1, 1};
    auto view = texture->GetOrCreateView(device, key);
    ASSERT_TRUE(view);
    EXPECT_NE(view.Get(), first->GetDefaultView());
    EXPECT_EQ(texture->GetOrCreateView(device, key).Get(), view.Get());
}
TEST_P(TextureUploadGpuTest, OrdinaryCopyInitializationPublishesStateForNextFrameTileAndSampling) { VerifyTexture(Initialization::CopyPass); }
TEST_P(TextureUploadGpuTest, ExternalSubmissionPublishesStateForTileUpdateAndSampling) { VerifyTexture(Initialization::ExternalCopy); }

INSTANTIATE_TEST_SUITE_P(Backends, TextureUploadGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

}  // namespace
}  // namespace radray::rdg_upload_tests
