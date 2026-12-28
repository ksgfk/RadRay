#include "rhi_validation_benchmarks.h"

#include <benchmark/benchmark_api.h>
#include <benchmark/state.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <variant>

#include <radray/file.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/logger.h>
#include <radray/platform.h>  // IWYU pragma: keep
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/gpu_env.h>
#include <radray/shader/client.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

namespace radray {
namespace {
using namespace gpu;
using Clock = std::chrono::steady_clock;

enum class Operation {
    Bind,
    Draw,
    Ownership,
    Submit,
};

template <class Sample>
bool Measure(benchmark::State& state, uint32_t calls, const Sample& sample) {
    for (uint32_t i = 0; i < 16; ++i)
        if (!sample()) return false;
    vector<double> timings;
    for (auto _ : state) {
        auto duration = sample();
        if (!duration) return false;
        const auto seconds = std::chrono::duration<double>(*duration).count();
        state.SetIterationTime(seconds);
        timings.push_back(1e9 * seconds / calls);
    }
    if (timings.empty()) return false;
    std::sort(timings.begin(), timings.end());
    state.counters["median_ns_per_call"] = timings[timings.size() / 2];
    state.counters["p95_ns_per_call"] = timings[(timings.size() - 1) * 95 / 100];
    state.SetItemsProcessed(state.iterations() * calls);
    return true;
}

bool MeasureSubmit(benchmark::State& state, Device& device, CommandQueue& queue) {
    auto ext = device.GetExtension<VulkanExtension>();
    if (!ext) return false;
    auto semaphore = ext->CreateBinarySemaphore();
    if (!semaphore) return false;
    VulkanBinarySemaphore* signal = semaphore.Get();
    const VulkanBinarySemaphoreWaitDescriptor wait{signal};
    return Measure(state, 2, [&]() -> std::optional<Clock::duration> {
        const auto start = Clock::now();
        const bool ok = ext->Submit(&queue, {}, {.SignalSemaphores = {&signal, 1}}) &&
                        ext->Submit(&queue, {}, {.WaitSemaphores = {&wait, 1}});
        const auto elapsed = Clock::now() - start;
        queue.Wait();
        if (!ok || device.IsDeviceLost()) return std::nullopt;
        return elapsed;
    });
}

bool MeasureOwnership(benchmark::State& state, Device& device, CommandQueue& queue) {
    auto ext = device.GetExtension<ExternalResourceExtension>();
    if (!ext) return false;
#ifdef RADRAY_PLATFORM_LINUX
    const auto type = ExternalMemoryHandleType::OpaqueFd;
#else
    const auto type = device.GetBackend() == GpuBackend::D3D12 ? ExternalMemoryHandleType::D3D12Resource : ExternalMemoryHandleType::OpaqueWin32;
#endif
    auto buffer = ext->CreateExportableBuffer({.Size = 4096, .Usage = BufferUse::CopySource | BufferUse::CopyDestination}, {type});
    auto image = ext->CreateExportableTexture({TextureDimension::Dim2DArray, 16, 16, 4, 1, 1, TextureFormat::RGBA8_UNORM, MemoryType::DeviceLocal,
                                               TextureUse::CopySource | TextureUse::CopyDestination},
                                              {type});
    if (std::holds_alternative<ExternalError>(image) || std::holds_alternative<ExternalError>(buffer)) return false;
    vector<ExternalResourceBarrier> barriers;
    for (uint32_t i = 0; i < 4; ++i) {
        barriers.emplace_back(ExternalBufferBarrier{std::get<unique_ptr<Buffer>>(buffer).get(), {i * 1024, 1024}});
        barriers.emplace_back(ExternalTextureBarrier{std::get<unique_ptr<Texture>>(image).get(), {i, 1, 0, 1}});
    }
    auto allocator = device.CreateCommandAllocator(&queue);
    if (!allocator) return false;
    auto cmd = device.CreateCommandBuffer(allocator.Get());
    if (!cmd) return false;
    // Only record. No external consumer or queue submit is included in this measurement.
    constexpr uint32_t pairs = 32;
    return Measure(state, 2 * pairs, [&]() -> std::optional<Clock::duration> {
        allocator->Reset();
        cmd->Begin();
        const auto start = Clock::now();
        bool ok = true;
        for (uint32_t i = 0; i < pairs && ok; ++i)
            ok = ext->AcquireOwnership(cmd.Get(), barriers) && ext->ReleaseOwnership(cmd.Get(), barriers);
        const auto elapsed = Clock::now() - start;
        cmd->End();
        if (!ok || device.IsDeviceLost()) return std::nullopt;
        return elapsed;
    });
}

bool MeasureGraphics(benchmark::State& state, Device& device, CommandQueue& queue, Operation op) {
    const bool tiled = op == Operation::Draw;
    const auto root = std::filesystem::path{RADRAY_PROJECT_DIR};
    const auto source = ReadBinaryFile(root / "benchmarks/bench_rhi_validation/pass.hlsl");
    if (!source) return false;
    const array paths{root / "shaderlib"};
    const auto target = device.GetBackend() == GpuBackend::D3D12 ? shader::ShaderTargetMask::DXIL : shader::ShaderTargetMask::SPIRV;
    shader::Client compiler;
    vector<shader::Define> defines;
    if (tiled) defines.push_back({"RR_NATIVE_PIXEL_LOCAL", "1"});
    const auto contract = compiler.DiscoverSourceContract({"pass.hlsl", *source, defines, target}, paths);
    if (!contract.Succeeded()) return false;
    const auto compiled = compiler.CompileVariant({.SourceName = "pass.hlsl", .RootSource = *source, .Defines = defines, .Assignments = {}, .Targets = target, .ExpectedContract = contract.Value->Hash}, paths);
    if (!compiled.Succeeded()) return false;
    unique_ptr<Shader> vs, ps;
    const auto category = target == shader::ShaderTargetMask::DXIL ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV;
    for (const auto& entry : compiled.Value->front().Stages) {
        const bool vertex = entry.Stage == shader::ShaderStage::Vertex;
        auto object = device.CreateShader({entry.Bytecode, category, vertex ? ShaderStage::Vertex : ShaderStage::Pixel});
        if (!object) return false;
        (vertex ? vs : ps) = object.Release();
    }
    constexpr auto format = TextureFormat::RGBA8_UNORM;
    shared_ptr<const TiledPassLayout> pass;
    BindingDescriptor binding{.Kind = BindingKind::Texture, .Stages = ShaderStage::Pixel, .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, 0}, .Vulkan = VulkanBindingDescriptor{0, 0}};
    if (tiled) {
        auto ext = device.GetExtension<TiledPassExtension>();
        if (!ext) return false;
        TiledPassLayoutDesc desc;
        desc.Attachments = {{.Format = format, .Load = LoadAction::Clear}, {.Format = format, .Load = LoadAction::Clear}};
        desc.Stages = {{.Colors = {{0}}}, {.Colors = {{1}}, .Inputs = {{0}}}};
        auto layout = ext->CreateTiledPassLayout(desc);
        if (!layout || !layout->IsNativeTiled()) return false;
        pass = layout.Release();
        binding.Vulkan->InputAttachmentIndex = 0;
    }
    // Bind a separately created compatible layout, exercising native layout mapping.
    auto group = device.CreateBindingGroupLayout({{&binding, 1}});
    auto sourceGroup = device.CreateBindingGroupLayout({{&binding, 1}});
    if (!group || !sourceGroup) return false;
    const PipelineLayoutGroupDescriptor slot{0, group.Get()};
    auto layout = device.CreatePipelineLayout({{&slot, 1}, {}});
    if (!layout) return false;
    auto primitive = PrimitiveState::Default();
    primitive.UnclippedDepth = false;
    const auto color = ColorTargetState::Default(format);
    GraphicsPipelineStateDescriptor pipeline{.PipelineLayout = layout.Get(), .VS = ShaderEntry{vs.get(), "VSMain"}, .PS = ShaderEntry{ps.get(), "PSMain"}, .Primitive = primitive, .MultiSample = MultiSampleState::Default(), .ColorTargets = {&color, 1}};
    auto pso = tiled ? pass->CreatePipeline(pipeline, 1) : device.CreateGraphicsPipelineState(pipeline);
    if (!pso) return false;
    const auto dim = TextureDimension::Dim2D;
    TextureDescriptor desc{dim, 16, 16, 1, 1, 1, format, MemoryType::DeviceLocal, TextureUse::RenderTarget};
    auto output = device.CreateTexture(desc);
    desc.Usage |= tiled ? TextureUse::PixelLocal : TextureUse::Resource;
    auto input = device.CreateTexture(desc);
    if (!output || !input) return false;
    auto dst = device.CreateTextureView({output.Get(), dim, format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget});
    auto src = device.CreateTextureView({input.Get(), dim, format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget});
    auto view = device.CreateTextureView({input.Get(), dim, format, {0, 1, 0, 1}, tiled ? TextureViewUsage::PixelLocal : TextureViewUsage::Resource, tiled ? pass->InputLayout(1, 0) : TextureLayout::Undefined});
    auto set = device.CreateShaderParameterSet({sourceGroup.Get()});
    if (!src || !dst || !view || !set || !set->Set(0, 0, view.Get()) || !set->FlushWrites()) return false;
    auto allocator = device.CreateCommandAllocator(&queue);
    if (!allocator) return false;
    auto cmd = device.CreateCommandBuffer(allocator.Get());
    if (!cmd) return false;
    const array bound{BoundTiledAttachment{src.Get()}, BoundTiledAttachment{dst.Get()}};
    const RenderPassColorAttachment attachment{dst.Get(), LoadAction::Clear, StoreAction::Store};
    RenderPassBeginDescriptor scope{.Width = 16, .Height = 16};
    if (!tiled) scope.Colors = {&attachment, 1};
    constexpr uint32_t calls = 128;
    return Measure(state, calls, [&]() -> std::optional<Clock::duration> {
        allocator->Reset();
        cmd->Begin();
        auto encoder = tiled ? pass->BeginTiledPass(*cmd, scope, bound) : cmd->BeginRenderPass(scope);
        if (!encoder) {
            cmd->End();
            return std::nullopt;
        }
        bool ok = !tiled || pass->NextTiledStage(*encoder);
        Clock::duration elapsed{};
        if (ok) {
            encoder->BindGraphicsPipelineState(pso.Get());
            encoder->SetViewport({0, 0, 16, 16, 0, 1});
            encoder->SetScissor({0, 0, 16, 16});
            encoder->BindShaderParameterSet(0, set.Get());
            const auto start = Clock::now();
            if (tiled) {
                for (uint32_t i = 0; i < calls; ++i) encoder->Draw(3, 1, 0, 0);
            } else {
                for (uint32_t i = 0; i < calls; ++i) encoder->BindShaderParameterSet(0, set.Get());
            }
            elapsed = Clock::now() - start;
            ok = !tiled || pass->IsStageValid(*encoder, 1);
        }
        cmd->EndRenderPass(encoder.Release());
        cmd->End();
        if (!ok || device.IsDeviceLost()) return std::nullopt;
        return elapsed;
    });
}

bool Run(benchmark::State& state, GpuBackend backend, bool validate, Operation op) {
    auto environment = Environment::Create(backend, false, "RHI Validation");
    if (!environment) return false;
    auto context = DeviceContext::Create(*environment);
    if (!context) return false;
    bool rejected = false;
    auto device = context->GetDevice().shared_from_this();
    if (validate) {
        const auto onError = [](LogLevel, std::string_view message, void* user) {
            *static_cast<bool*>(user) = true;
            RADRAY_ERR_LOG("{}", message);
        };
        auto wrapped = gpu::detail::CreateValidationDevice(device, {.IsEnabled = true, .LogCallback = onError, .LogUserData = &rejected});
        if (!wrapped) return false;
        device = wrapped.Release();
    }
    auto queue = device->GetCommandQueue(QueueType::Direct, 0);
    if (!queue) return false;
    const bool ok = op == Operation::Submit ? MeasureSubmit(state, *device, *queue) : op == Operation::Ownership ? MeasureOwnership(state, *device, *queue)
                                                                                                                 : MeasureGraphics(state, *device, *queue, op);
    return ok && !rejected;
}
}  // namespace

bool RunRhiValidationBenchmarks() {
    using gpu::GpuBackend;
    bool failed = false;
    const auto add = [&](GpuBackend backend, std::string_view name, Operation op) {
        for (const bool validate : {false, true}) {
            const auto label = radray::format("RHI/{}/{}/{}", backend, name, validate ? "Validation" : "Native");
            benchmark::RegisterBenchmark(label.c_str(), [&failed, backend, validate, op](benchmark::State& state) {
                if (!Run(state, backend, validate, op)) {
                    state.SkipWithError("RHI setup, recording or submission failed");
                    failed = true;
                }
            })->Iterations(128)
                ->UseManualTime();
        }
    };
#ifdef RADRAY_ENABLE_D3D12
    add(GpuBackend::D3D12, "Bind", Operation::Bind);
    add(GpuBackend::D3D12, "Ownership8", Operation::Ownership);
#endif
#ifdef RADRAY_ENABLE_VULKAN
    add(GpuBackend::Vulkan, "Bind", Operation::Bind);
    add(GpuBackend::Vulkan, "SubpassDraw", Operation::Draw);
    add(GpuBackend::Vulkan, "Ownership8", Operation::Ownership);
    add(GpuBackend::Vulkan, "BinarySubmit", Operation::Submit);
#endif
    benchmark::RunSpecifiedBenchmarks();
    return !failed;
}

}  // namespace radray
