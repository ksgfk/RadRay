#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>

#include <radray/file.h>
#include <radray/logger.h>
#include <radray/profiler.h>
#include <radray/runtime/frame_pipeline.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/gpu_env.h>
#include <radray/runtime/readback_queue.h>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/runtime/rdg_vulkan.h>
#endif
#include <radray/shader/client.h>
#include <radray/shader/shader_artifact.h>

namespace {
using namespace radray;
using namespace radray::gpu;

struct Workload {
    GpuBackend Backend;
    uint32_t Width, Height, Layers;
    bool BoundsSnapshot, SceneSnapshot;
    uint32_t Order;
    bool Subpasses{};
};

class WaitPipeline final : public FramePipeline {
public:
    void Extract(FrameSlot&) noexcept override {}
    void Prepare(FrameSlot&) noexcept override {}
    void Record(FrameSlot&) noexcept override {}
    bool Submit(FrameSlot&) noexcept override { return true; }
    void Wait(FrameSlot& slot) noexcept override { slot.GetQueue().Wait(); }
};

struct Step {
    unique_ptr<Shader> VS, PS;
    shared_ptr<BindingGroupLayout> Group;
    unique_ptr<PipelineLayout> Layout;
#ifdef RADRAY_ENABLE_VULKAN
    std::optional<vulkan::SubpassTargetVulkan> Target;
#endif
    unique_ptr<GraphicsPipelineState> Pipeline;
};

#ifdef RADRAY_ENABLE_VULKAN
bool CreateOITLayout(Device& device, const Workload& cfg, array<Step, 6>& steps) {
    vulkan::RenderPassDescriptionVulkan desc;
    if (cfg.BoundsSnapshot) {
        // The snapshot copy and the overwrite of bounds precede this group.
        desc.Attachments = {
            {.Format = TextureFormat::RG32_FLOAT, .Load = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {.Format = TextureFormat::R32_FLOAT, .Load = LoadAction::Clear},
            {.Format = TextureFormat::RGBA16_FLOAT, .Load = LoadAction::Clear}};
        desc.Subpasses = {
            {.Colors = {{1}}, .Inputs = {{0}}},
            {.Colors = {{2}}, .Inputs = {{0}, {1}}}};
    } else {
        const vulkan::AttachmentReferenceVulkan depth{4, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, TextureAspect::Depth};
        desc.Attachments = {
            {.Format = TextureFormat::RG32_FLOAT, .Load = LoadAction::Clear, .Store = StoreAction::Discard, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {.Format = TextureFormat::RG32_FLOAT, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {.Format = TextureFormat::R32_FLOAT, .Load = LoadAction::Clear, .Final = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {.Format = TextureFormat::RGBA16_FLOAT, .Load = LoadAction::Clear},
            {.Format = TextureFormat::D32_FLOAT, .Load = LoadAction::Load, .Initial = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, .Final = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}};
        desc.Subpasses = {
            {.Colors = {{0}}, .Inputs = {depth}, .DepthStencil = depth},
            {.Colors = {{1}}, .Inputs = {{0}}},
            {.Colors = {{2}}, .Inputs = {{1}}},
            {.Colors = {{3}}, .Inputs = {{1}, {2}}}};
    }
    auto layout = vulkan::RenderPassLayoutVulkan::Create(device, desc, "OIT");
    if (!layout) return false;
    const uint32_t first = cfg.BoundsSnapshot ? 3 : 1;
    auto owner = layout.Release();
    for (uint32_t i = first; i <= 4; ++i) steps[i].Target = vulkan::SubpassTargetVulkan{owner, i - first};
    return true;
}
#endif

bool CreateStep(Device& device, const shader::Client& compiler, uint32_t index, TextureFormat format, Step& step, double& psoUs) {
    const auto root = std::filesystem::path{RADRAY_PROJECT_DIR};
    const auto source = ReadBinaryFile(root / "benchmarks/bench_rdg_pixel_local/oit.hlsl");
    if (!source) return false;
    const array paths{root / "shaderlib"};
    const auto target = device.GetBackend() == GpuBackend::D3D12 ? shader::ShaderTargetMask::DXIL : shader::ShaderTargetMask::SPIRV;
    vector<shader::Define> defines{{"STEP", radray::format("{}", index)}};
#ifdef RADRAY_ENABLE_VULKAN
    if (step.Target) defines.push_back({"RR_NATIVE_PIXEL_LOCAL", "1"});
#endif
    const auto contract = compiler.DiscoverSourceContract({"oit.hlsl", *source, defines, target}, paths);
    if (!contract.Succeeded()) {
        std::fprintf(stderr, "%s\n", contract.Diagnostics.c_str());
        return false;
    }
    const auto compiled = compiler.CompileVariant({.SourceName = "oit.hlsl", .RootSource = *source, .Defines = defines, .Assignments = {}, .Targets = target, .ExpectedContract = contract.Value->Hash}, paths);
    if (!compiled.Succeeded()) {
        std::fprintf(stderr, "%s\n", compiled.Diagnostics.c_str());
        return false;
    }
    const auto category = target == shader::ShaderTargetMask::DXIL ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV;
    for (const auto& entry : compiled.Value->front().Stages) {
        const bool vertex = entry.Stage == shader::ShaderStage::Vertex;
        auto shader = device.CreateShader({entry.Bytecode, category, vertex ? ShaderStage::Vertex : ShaderStage::Pixel});
        if (!shader) return false;
        (vertex ? step.VS : step.PS) = shader.Release();
    }
    vector<BindingDescriptor> bindings;
    const uint32_t count = index == 5 ? 3 : index == 4 ? 2
                                        : index        ? 1
                                                       : 0;
    for (uint32_t i = 0; i < count; ++i)
        bindings.push_back({.BindingId = i, .Kind = BindingKind::Texture, .Stages = ShaderStage::Pixel, .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, i}, .Vulkan = VulkanBindingDescriptor{0, i}});
#ifdef RADRAY_ENABLE_VULKAN
    if (step.Target) {
        const auto& lane = compiled.Value->front();
        shader::WireMetadataEnvelope envelope;
        if (lane.Metadata.size() < 152 || !shader::DecodeShaderMetadataEnvelope(std::span{lane.Metadata}.first(152), envelope)) return false;
        const auto artifact = shader::DecodeSpirvShaderArtifact(lane.Metadata,
                                                                {shader::ShaderTarget::SPIRV, envelope.GpuArtifact, shader::ShaderToolchainIdentityForSchema(envelope.SchemaVersion)});
        if (!artifact.Succeeded()) return false;
        for (auto& binding : bindings) {
            const auto entries = artifact.Value->Generic().Bindings();
            auto found = std::ranges::find_if(entries, [&](const auto& b) { return b.Group == 0 && b.Binding == binding.BindingId; });
            if (found == entries.end() || !found->InputAttachmentIndex) return false;
            binding.Vulkan->InputAttachmentIndex = found->InputAttachmentIndex;
        }
    }
#endif
    vector<PipelineLayoutGroupDescriptor> groups;
    if (count) {
        auto group = device.CreateBindingGroupLayout({bindings});
        if (!group) return false;
        step.Group = group.Release();
        groups.push_back({0, step.Group.get()});
    }
    const PushConstantDescriptor push{.Size = 8, .Stages = ShaderStage::Vertex, .D3D12 = PushConstantDescriptor::D3D12Location{}, .Vulkan = PushConstantDescriptor::VulkanLocation{}};
    auto layout = device.CreatePipelineLayout({groups, {&push, 1}});
    if (!layout) return false;
    step.Layout = layout.Release();
    auto color = ColorTargetState::Default(format);
    if (index >= 1 && index <= 4) {
        BlendComponent blend{BlendFactor::One, BlendFactor::One, index <= 2 ? BlendOperation::Min : BlendOperation::Add};
        if (index == 3) blend = {BlendFactor::Zero, BlendFactor::Src, BlendOperation::Add};
        color.Blend = BlendState{blend, blend};
    }
    auto primitive = PrimitiveState::Default();
    primitive.Cull = CullMode::None;
    primitive.UnclippedDepth = false;
    std::optional<DepthStencilState> depth;
    if (index == 1) {
        depth = DepthStencilState::Default();
        depth->Format = TextureFormat::D32_FLOAT;
        depth->DepthTestEnable = true;
        depth->DepthWriteEnable = false;
        depth->DepthCompare = CompareFunction::LessEqual;
    }
    GraphicsPipelineStateDescriptor descriptor{.PipelineLayout = step.Layout.get(), .VS = ShaderEntry{step.VS.get(), "VSMain"}, .PS = ShaderEntry{step.PS.get(), "PSMain"}, .Primitive = primitive, .DepthStencil = depth, .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}};
    const auto start = std::chrono::steady_clock::now();
    Nullable<unique_ptr<GraphicsPipelineState>> pso = nullptr;
#ifdef RADRAY_ENABLE_VULKAN
    if (step.Target)
        pso = vulkan::CreateGraphicsPipelineStateVulkan(device, descriptor, *step.Target);
    else
#endif
        pso = device.CreateGraphicsPipelineState(descriptor);
    psoUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    if (!pso) return false;
    step.Pipeline = pso.Release();
    return true;
}

struct Draw {
    const Step* Program;
    Workload Config;
    uint32_t Instances;
    bool Partial;
    array<RDGPixelLocalToken, 3> Inputs{};
    uint32_t Count{};
    Nullable<ShaderParameterSet*> Set{nullptr};
};

bool Prepare(Draw& draw, RDGPrepareContext& ctx) noexcept {
    if (!draw.Count) return true;
    array<TransientParameterBinding, 3> bindings{};
    for (uint32_t i = 0; i < draw.Count; ++i) {
#ifdef RADRAY_ENABLE_VULKAN
        const auto view = draw.Program->Target ? ctx.ResolveInputAttachment(i) : ctx.ResolvePixelLocal(draw.Inputs[i]);
#else
        const auto view = ctx.ResolvePixelLocal(draw.Inputs[i]);
#endif
        if (!view) return false;
        bindings[i] = {i, 0, view.Get()};
    }
    draw.Set = ctx.GetSlot().AcquireParameterSet(draw.Program->Group, std::span{bindings}.first(draw.Count));
    return bool(draw.Set);
}

bool Record(const Draw& draw, RDGRasterPassContext& ctx) noexcept {
    auto& enc = ctx.GetEncoder();
    const auto& cfg = draw.Config;
    enc.BindGraphicsPipelineState(draw.Program->Pipeline.get());
    if (draw.Set) enc.BindShaderParameterSet(0, draw.Set.Get());
    enc.SetViewport({0, 0, float(cfg.Width), float(cfg.Height), 0, 1});
    enc.SetScissor({0, 0, cfg.Width - (draw.Partial ? 1u : 0u), cfg.Height});
    const array<uint32_t, 2> params{cfg.Layers, cfg.Order};
    if (!enc.SetPushConstants(0, 0, std::as_bytes(std::span{params}))) return false;
    enc.Draw(3, draw.Instances, 0, 0);
    return true;
}

bool BuildGraph(RDGBuilder& graph, const Workload& cfg, const array<Step, 6>& steps, Nullable<AsyncReadbackQueue*> readbacks) {
    const array names{"Background", "RecordBounds", "TightenBounds", "Transmittance", "Accumulate", "Composite"};
    const auto create = [&](TextureFormat format, TextureUses usage, [[maybe_unused]] bool input = false, [[maybe_unused]] bool transient = false) {
        const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = cfg.Width, .Height = cfg.Height, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = format, .Usage = usage};
#ifdef RADRAY_ENABLE_VULKAN
        if (input) return graph.CreateVulkanTexture({desc, VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | (transient ? VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT : 0u)});
#endif
        return graph.CreateTexture(desc);
    };
    const auto color = TextureUse::RenderTarget | TextureUse::Resource | TextureUse::CopySource;
    const bool localBounds = cfg.Subpasses && !cfg.BoundsSnapshot;
    const auto depth = create(TextureFormat::D32_FLOAT, TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite | (localBounds ? TextureUses{} : TextureUses{TextureUse::Resource}), localBounds);
    graph.AddClearDepthStencil(depth, {14.f / 32, 0}, true, false);
    const auto scene = create(TextureFormat::RGBA8_UNORM, color);
    const auto outer = create(TextureFormat::RG32_FLOAT, localBounds ? TextureUses{TextureUse::RenderTarget} : color, cfg.Subpasses, localBounds);
    const auto inner = cfg.BoundsSnapshot ? outer : create(TextureFormat::RG32_FLOAT, color, cfg.Subpasses);
    const auto transmission = create(TextureFormat::R32_FLOAT, color, cfg.Subpasses);
    const auto accum = create(TextureFormat::RGBA16_FLOAT, color);
    const auto output = cfg.SceneSnapshot ? scene : create(TextureFormat::RGBA8_UNORM, color);
    const auto add = [&](uint32_t index, RDGTextureHandle target, std::initializer_list<RDGTextureHandle> inputs,
                         LoadAction load, ColorClearValue clear) {
        graph.AddRasterPass(names[index], Draw{&steps[index], cfg, index == 0 || index == 5 ? 1u : cfg.Layers, index == 5}, [&](RDGRasterPassBuilder& pass, Draw& draw) {
                for (const auto source : inputs) {
                    draw.Inputs[draw.Count] = source == target ? pass.ReadPixelLocalSnapshot(source) : pass.ReadPixelLocal(source);
                    ++draw.Count;
                }
                if (index == 1) pass.SetDepthStencil(depth, TextureState::DepthRead, LoadAction::Load, StoreAction::Store);
                pass.WriteColor(0, target, load, StoreAction::Store, clear); }, Record, Prepare);
    };
    if (!cfg.Subpasses || cfg.BoundsSnapshot) {
        add(1, outer, {depth}, LoadAction::Clear, {{1, 1, 0, 0}});
        add(2, inner, {outer}, LoadAction::Clear, {{1, 1, 0, 0}});
    }
    if (!cfg.Subpasses) {
        add(3, transmission, {inner}, LoadAction::Clear, {{1, 0, 0, 0}});
        add(4, accum, {inner, transmission}, LoadAction::Clear, {});
    }
#ifdef RADRAY_ENABLE_VULKAN
    else {
        graph.AddVulkanRenderPass("OIT", steps[4].Target->Layout, [&](RDGVulkanRenderPassBuilder& group) {
            const VkClearValue bounds{.color = {.float32 = {1, 1, 0, 0}}};
            const VkClearValue transmittance{.color = {.float32 = {1, 0, 0, 0}}};
            if (cfg.BoundsSnapshot) {
                group.BindAttachment(0, inner).BindAttachment(1, transmission, {}, transmittance).BindAttachment(2, accum);
            } else {
                group.BindAttachment(0, outer, {}, bounds).BindAttachment(1, inner, {}, bounds).BindAttachment(2, transmission, {}, transmittance).BindAttachment(3, accum).BindAttachment(4, depth);
            }
            for (uint32_t index = cfg.BoundsSnapshot ? 3 : 1; index <= 4; ++index) {
                Draw draw{&steps[index], cfg, cfg.Layers, false};
                draw.Count = index == 4 ? 2 : 1;
                group.AddSubpass(names[index], draw, Record, Prepare);
            }
        });
    }
#endif
    // Keep background initialization adjacent to composition in both paths.
    // The output background and composite can share an ordinary Raster scope.
    add(0, scene, {}, LoadAction::DontCare, {});
    if (!cfg.SceneSnapshot) add(0, output, {}, LoadAction::DontCare, {});
    add(5, output, {accum, transmission, scene}, LoadAction::Load, {});
    graph.MarkOutput(output);
    return !readbacks || (readbacks->EnqueueTexture(graph, 1, output) && readbacks->EnqueueTexture(graph, 2, inner));
}

struct FrameResult {
    double CompileUs{}, PrepareUs{}, RecordUs{}, GpuUs{};
    vector<std::pair<string, double>> Passes;
    vector<uint64_t> Ticks;
    vector<byte> Pixels;
    vector<float> Bounds;
};

bool RunFrame(const Workload& cfg, const array<Step, 6>& steps, FrameScheduler& scheduler,
              RDGTransientResourcePool& pool, StagingBufferPool& staging, DynamicBufferArena& dynamic,
              QueryPool& queries, Buffer& timestamps, double tickNs, Nullable<AsyncReadbackQueue*> readback, FrameResult& result) {
    auto& slot = scheduler.BeginFrame();
    pool.BeginFrame();
    staging.BeginFrame();
    dynamic.BeginFrame();
    RDGBuilder graph{slot};
    if (readback) readback->BeginFrame();
    if (!BuildGraph(graph, cfg, steps, readback)) return false;
    const auto compileStart = std::chrono::steady_clock::now();
    auto compiled = graph.Compile();
    const auto prepareStart = std::chrono::steady_clock::now();
    result.CompileUs = std::chrono::duration<double, std::micro>(prepareStart - compileStart).count();
    if (!compiled || !compiled->Prepare(slot, pool, staging, dynamic)) return false;
    result.PrepareUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - prepareStart).count();
    const auto names = compiled->GetRecordedPassNames();
    const auto required = compiled->GetTimestampQueryCount();
    if (required > queries.GetCount()) return false;
    const auto count = static_cast<uint32_t>(required);
    auto command = slot.AcquireCommandBuffer();
    if (!command) return false;
    command->Begin();
    command->ResetQueryPool(&queries, 0, count);
    const ResourceBarrierDescriptor begin = BarrierBufferDescriptor{&timestamps, BufferState::HostRead, BufferState::CopyDestination};
    command->ResourceBarrier({&begin, 1});
    command->WriteTimestamp({&queries, QueryPipelineStage::Bottom, 0});
    const auto start = std::chrono::steady_clock::now();
    if (!compiled->Record(*command, &queries)) return false;
    result.RecordUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    command->WriteTimestamp({&queries, QueryPipelineStage::Bottom, 1});
    if (!compiled->ResolveTimestamps(*command, queries, timestamps)) return false;
    const ResourceBarrierDescriptor end = BarrierBufferDescriptor{&timestamps, BufferState::CopyDestination, BufferState::HostRead};
    command->ResourceBarrier({&end, 1});
    command->End();
    auto* raw = command.Get();
    if (!slot.GetQueue().Submit(compiled->CreateSubmitPlan({&raw, 1}).Build())) return false;
    compiled->CommitSubmittedStates();
    if (readback) readback->MarkSubmitted(1);
    if (scheduler.RunFrame() != FrameRunResult::Submitted) return false;
    slot.GetQueue().Wait();
    vector<uint64_t> ticks(2 + 2 * names.size());
    if (!timestamps.InvalidateMappedRange({0, count * sizeof(uint64_t)}) || !timestamps.GetMappedData()) return false;
    std::memcpy(ticks.data(), timestamps.GetMappedData().Get(), ticks.size() * sizeof(uint64_t));
    const uint32_t valid = slot.GetQueue().GetTimestampValidBits();
    if (!valid) return false;
    const auto mask = std::numeric_limits<uint64_t>::max() >> (64 - valid);
    const auto elapsed = [&](size_t i) { return double((ticks[i + 1] - ticks[i]) & mask) * tickNs / 1000.; };
    result.GpuUs = elapsed(0);
    for (size_t i = 0; i < names.size(); ++i) result.Passes.emplace_back(names[i], elapsed(2 + 2 * i));
    result.Ticks = std::move(ticks);
    if (readback) {
        ReadbackResultInfo info{};
        result.Pixels.resize(size_t{cfg.Width} * cfg.Height * 4);
        result.Bounds.resize(size_t{cfg.Width} * cfg.Height * 2);
        if (readback->Poll(1, 1, info, result.Pixels.data(), result.Pixels.size()) != ReadbackStatus::Ready ||
            readback->Poll(2, 1, info, reinterpret_cast<byte*>(result.Bounds.data()), result.Bounds.size() * sizeof(float)) != ReadbackStatus::Ready)
            return false;
    }
    return true;
}

bool CheckReference(const Workload& cfg, const FrameResult& frame) {
    for (uint32_t y = 0; y < cfg.Height; ++y) {
        for (uint32_t x = 0; x < cfg.Width; ++x) {
            const auto band = x % 8;
            const uint32_t count = band == 0 ? 0 : band == 1 ? 1
                                                             : std::min(cfg.Layers, 14u);
            const uint32_t first = count >= 3 ? 1 : 0, end = count >= 3 ? count - 1 : count;
            const auto pixel = size_t{y} * cfg.Width + x;
            if (frame.Bounds[2 * pixel] != (count ? (first + 1) / 32.f : 1.f) ||
                frame.Bounds[2 * pixel + 1] != (count ? 1.f - end / 32.f : 1.f)) return false;
            const double t = std::pow(0.75, end - first);
            array<double, 3> sum{};
            double weights = 0;
            for (uint32_t i = first; i < end; ++i) {
                const auto weight = band == 2 ? 1. / 16384 : 0.25 + (1 - (i + 1) / 32.) * (1 - t);
                weights += weight;
                for (uint32_t c = 0; c < 3; ++c) sum[c] += weight * ((i + c) % 4) / 3.;
            }
            const array<double, 3> bg{std::round(255. * band / 7), std::round(255. * (y % 4) / 3), 64.};
            for (uint32_t c = 0; c < 4; ++c) {
                const bool unchanged = !count || x + 1 == cfg.Width;
                const auto expected = c == 3 ? 255. : unchanged ? bg[c]
                                                                : std::round(bg[c] * t + 255 * (1 - t) * sum[c] / std::max(weights, 1. / 1024));
                const auto value = std::to_integer<int>(frame.Pixels[4 * pixel + c]);
                if (std::abs(value - expected) > (unchanged ? 0 : band == 2 ? 2
                                                                            : 1)) {
                    std::fprintf(stderr, "pixel (%u,%u) channel %u: %d expected %.0f\n", x, y, c, value, expected);
                    return false;
                }
            }
        }
    }
    return true;
}

bool RunCase(const Workload& cfg, Nullable<benchmark::State*> timing, std::ostream& csv, vector<byte>& pixels) {
    auto env = Environment::Create(cfg.Backend, !timing, "Pixel-local OIT");
    if (!env) return false;
    auto ctx = DeviceContext::Create(*env);
    if (!ctx) return false;
    auto& device = ctx->GetDevice();
    shader::Client compiler;
    array<Step, 6> steps;
    double layoutUs = 0, psoUs = 0;
#ifdef RADRAY_ENABLE_VULKAN
    if (cfg.Subpasses) {
        const auto start = std::chrono::steady_clock::now();
        if (!compiler.SupportsInputAttachments() || !CreateOITLayout(device, cfg, steps)) return false;
        layoutUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    }
#endif
    const array formats{TextureFormat::RGBA8_UNORM, TextureFormat::RG32_FLOAT, TextureFormat::RG32_FLOAT,
                        TextureFormat::R32_FLOAT, TextureFormat::RGBA16_FLOAT, TextureFormat::RGBA8_UNORM};
    for (uint32_t i = 0; i < steps.size(); ++i)
        if (!CreateStep(device, compiler, i, formats[i], steps[i], psoUs)) {
            std::fprintf(stderr, "Pipeline creation failed at step %u\n", i);
            return false;
        }
    auto queries = device.CreateQueryPool({.Count = 32});
    auto timestamps = device.CreateBuffer({.Size = 32 * sizeof(uint64_t), .Memory = MemoryType::HostReadBack, .Usage = BufferUse::CopyDestination | BufferUse::MapRead});
    if (!queries || !timestamps) return false;
    const auto tick = queries->GetTimestampCalibration(&ctx->GetQueue()).TickPeriodNs;
    if (tick <= 0) return false;
    AsyncReadbackQueue readback{device};
    RDGTransientResourcePool pool{device};
    StagingBufferPool staging{device};
    DynamicBufferArena dynamic{device};
    auto scheduler = FrameScheduler::Create(*ctx, make_unique<WaitPipeline>(), 1).Unwrap();
    const auto frame = [&](FrameResult& result) {
        return RunFrame(cfg, steps, *scheduler, pool, staging, dynamic, *queries, *timestamps, tick, timing ? nullptr : &readback, result);
    };
    if (!timing) {
        FrameResult result;
        if (!frame(result) || !CheckReference(cfg, result)) return false;
        pixels = std::move(result.Pixels);
    } else {
        for (uint32_t i = 0; i < 8; ++i) {
            FrameResult result;
            if (!frame(result)) return false;
            if (i == 0) timing->counters["FirstRecord_us"] = result.RecordUs;
        }
        timing->counters["RenderPassLayout_us"] = layoutUs;
        timing->counters["CreatePso_us"] = psoUs;
        uint32_t sample = 0;
        for (auto iteration : *timing) {
            FrameResult result;
            if (!frame(result)) return false;
            timing->SetIterationTime(result.GpuUs / 1e6);
            size_t query = 0;
            const auto row = [&](std::string_view name, double gpu) {
                csv << radray::format("{},{},{},{},{},{},{},{},{},{:.4f},{:.4f},{},{},{:.10g},{},{:.4f},{:.4f},{:.4f},{:.4f}\n", cfg.Backend, cfg.Width, cfg.Height, cfg.Layers,
                                      cfg.BoundsSnapshot, cfg.SceneSnapshot, cfg.Subpasses, sample, name, gpu, result.RecordUs, result.Ticks[query], result.Ticks[query + 1], tick, ctx->GetQueue().GetTimestampValidBits(), layoutUs, psoUs, result.CompileUs, result.PrepareUs)
                           .c_str();
                query += 2;
            };
            row("Frame", result.GpuUs);
            for (const auto& [name, duration] : result.Passes) row(name, duration);
            ++sample;
        }
    }
    scheduler->WaitIdle();
    return csv.good();
}

bool Compare(const vector<byte>& a, const vector<byte>& b, uint32_t width, bool order) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const bool nearZero = ((i / 4) % width) % 8 == 2;
        if (std::abs(std::to_integer<int>(a[i]) - std::to_integer<int>(b[i])) > (order && nearZero ? 2 : 1)) return false;
    }
    return true;
}

bool Verify(std::span<const GpuBackend> backends, std::ostream& output, bool inputAttachments) {
    for (uint32_t layers : {4u, 16u}) {
        array<vector<byte>, 12> otherBackend;
        for (auto backend : backends) {
            array<vector<byte>, 3> pingPong;
            for (uint32_t mode = 0; mode < 4; ++mode) {
                vector<byte> forward;
                for (uint32_t order = 0; order < 3; ++order) {
                    Workload cfg{backend, 32, 16, layers, bool(mode & 1), bool(mode & 2), order};
                    vector<byte> pixels;
                    if (!RunCase(cfg, nullptr, output, pixels)) return false;
                    if (backend == GpuBackend::Vulkan && inputAttachments) {
                        cfg.Subpasses = true;
                        vector<byte> merged;
                        if (!RunCase(cfg, nullptr, output, merged) || merged != pixels) return false;
                    }
                    auto& previous = otherBackend[3 * mode + order];
                    if (!previous.empty() && !Compare(previous, pixels, cfg.Width, false)) return false;
                    if (!mode) pingPong[order] = pixels;
                    if (!Compare(pingPong[order], pixels, cfg.Width, false)) return false;
                    if (!order) forward = pixels;
                    if (!Compare(forward, pixels, cfg.Width, true)) return false;
                    previous = std::move(pixels);
                }
            }
        }
    }
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    ScopedProfiler profiler;
    vector<GpuBackend> backends;
#ifdef RADRAY_ENABLE_D3D12
    backends.push_back(GpuBackend::D3D12);
#endif
#ifdef RADRAY_ENABLE_VULKAN
    backends.push_back(GpuBackend::Vulkan);
#endif
    bool verify = false;
    string path{"pixel-local.csv"};
    int retained = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--oit_verify")
            verify = true;
        else if (arg.starts_with("--oit_csv="))
            path = arg.substr(10);
        else
            argv[retained++] = argv[i];
    }
    argc = retained;
    const bool inputAttachments = std::ranges::find(backends, GpuBackend::Vulkan) != backends.end() && shader::Client{}.SupportsInputAttachments();
    if (!inputAttachments && std::ranges::find(backends, GpuBackend::Vulkan) != backends.end())
        std::cerr << "SKIP Vulkan input attachment cases: shader compiler requires schema 11.\n";
    if (verify) {
        std::atomic_bool validationError{};
        SetLogCallback([](LogLevel level, std::string_view message, void* data) {
            if (level >= LogLevel::Err || message.find("RHI validation:") != std::string_view::npos || message.find("VUID-") != std::string_view::npos || message.find("SYNC-HAZARD-") != std::string_view::npos)
                static_cast<std::atomic_bool*>(data)->store(true, std::memory_order_relaxed);
        },
                       &validationError);
        const bool matched = !backends.empty() && Verify(backends, std::cout, inputAttachments);
        ClearLogCallback();
        return matched && !validationError.load(std::memory_order_relaxed) ? 0 : 1;
    }
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv) || backends.empty()) return 2;
    std::ofstream csv{path.c_str()};
    if (!csv) return 1;
    csv << "backend,width,height,layers,bounds_snapshot,scene_snapshot,subpasses,sample,scope,gpu_us,record_us,begin_tick,end_tick,tick_ns,valid_bits,layout_us,pso_us,compile_us,prepare_us\n";
    bool failed = false;
    for (auto backend : backends) {
        for (uint32_t height : {1080u, 1440u}) {
            for (uint32_t layers : {4u, 16u}) {
                for (uint32_t mode = 0; mode < (backend == GpuBackend::Vulkan && inputAttachments ? 8u : 4u); ++mode) {
                    Workload cfg{backend, height * 16 / 9, height, layers, bool(mode & 1), bool(mode & 2), 0, bool(mode & 4)};
                    const auto name = radray::format("PixelLocal/{}/{}p/{}L/{}", backend, height, layers, mode);
                    benchmark::RegisterBenchmark(name.c_str(), [&, cfg](benchmark::State& state) {
                        vector<byte> pixels;
                        if (!RunCase(cfg, &state, csv, pixels)) {
                            state.SkipWithError("frame or GPU initialization failed");
                            failed = true;
                        }
                    })->Iterations(32)
                        ->UseManualTime()
                        ->Unit(benchmark::kMicrosecond);
                }
            }
        }
    }
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    csv.flush();
    return failed || !csv ? 1 : 0;
}
