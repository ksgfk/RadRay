#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string_view>

#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/logger.h>
#include <radray/platform.h>
#include <radray/profiler.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/gpu_env.h>
#include <radray/runtime/rdg.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/surface_presenter.h>
#include <radray/scope_guard.h>
#include <radray/gpu_impl/rhi_validation.h>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#endif
#ifdef RADRAY_ENABLE_D3D12
#include <radray/gpu_impl/backend/swap_chain_d3d12.h>
#endif
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#endif

namespace radray {
namespace {
using Clock = std::chrono::steady_clock;

#if defined(RADRAY_PLATFORM_WINDOWS)
void PumpMessages() noexcept {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct BenchWindow {
    HWND Handle{CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay SurfacePresenter GPU Bench",
        WS_OVERLAPPEDWINDOW, 80, 80, 256, 256, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr)};
    ~BenchWindow() {
        if (Handle) DestroyWindow(Handle);
    }
    bool Show() const noexcept {
        return Handle && SetWindowPos(Handle, HWND_TOP, 80, 80, 256, 256, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
};

double PercentileUs(vector<double> values, double fraction) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>(std::floor(fraction * static_cast<double>(values.size() - 1)))] / 1000.0;
}

class SharedFencedGpuPipeline final : public RenderGraphFramePipeline {
public:
    using RenderGraphFramePipeline::RenderGraphFramePipeline;
    void Wait(FrameSlot& slot) noexcept override { slot.WaitCompletion(); }
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        if (Setup) Setup(graph, slot);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        if (auto sig = slot.ReserveCompletionSignal()) plan.AddSignalFence(sig->Target, sig->Value);
        const auto t0 = Clock::now();
        const bool ok = plan.Submit(slot.GetQueue());
        const auto t1 = Clock::now();
        LastSubmitNs = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        return ok;
    }
    std::function<void(RDGBuilder&, FrameSlot&)> Setup;
    double LastSubmitNs{};
};

struct RunConfig {
    gpu::GpuBackend Backend;
    SurfaceLatencyPacing Pacing;
    bool Vsync{false};
    bool Validation{false};
    bool InjectSuboptimal{false};
    bool UseWaitForPacing{false};
    uint32_t Warmup{120};
    uint32_t Samples{600};
};

void RunGpuBenchmark(benchmark::State& state, const RunConfig& cfg, bool& failed) {
    const auto fail = [&](const char* msg) {
        state.SkipWithError(msg);
        failed = true;
    };
    const auto skip = [&](const char* msg) {
        if (cfg.Validation)
            fail(msg);
        else
            state.SkipWithMessage(msg);
    };
    BenchWindow win;
    if (!win.Show()) return fail("failed to create Win32 benchmark window");
    PumpMessages();
    const gpu::NativeSurfaceHandle surface{gpu::NativeSurfaceType::Win32, nullptr, win.Handle};
    auto env = Environment::Create(cfg.Backend, cfg.Validation, "SurfacePresenter GPU Benchmark", cfg.Validation);
    if (!env) return fail("environment creation failed");
    auto ctx = DeviceContext::Create(*env.Get(), surface);
    if (!ctx) return fail("device context creation failed");

    auto pipe = make_unique<SharedFencedGpuPipeline>(*ctx.Get(), 3);
    auto* pipePtr = pipe.get();
    auto sched = FrameScheduler::Create(*ctx.Get(), std::move(pipe), 3);
    if (!sched) return fail("frame scheduler creation failed");
    auto presenter = SurfacePresenter::Create(*ctx.Get(), *sched.Get(), surface);
    if (!presenter) return fail("surface presenter creation failed");

    SurfaceFrame frame;
    pipePtr->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(frame.ImportToGraph(graph), {0.1f, 0.2f, 0.3f, 1.0f});
    };
    SurfaceFrameRequest req{
        .Width = 256,
        .Height = 256,
        .BackBufferCount = 3,
        .MaxFrameLatency = 2,
        .WaitTimeoutMs = 1000,
        .Vsync = cfg.Vsync,
        .AllowTearing = !cfg.Vsync,
        .LatencyPacing = cfg.Pacing,
    };

#ifdef RADRAY_ENABLE_VULKAN
    gpu::vulkan::DeviceVulkan* nativeVk = nullptr;
    VolkDeviceTable savedFtb{};
    if (cfg.Backend == gpu::GpuBackend::Vulkan && cfg.InjectSuboptimal) {
        nativeVk = dynamic_cast<gpu::vulkan::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(&ctx->GetDevice()).Get());
        if (nativeVk) savedFtb = nativeVk->Ftb;
    }
    auto restoreVk = MakeScopeGuard([&]() noexcept {
        if (nativeVk) nativeVk->Ftb = savedFtb;
    });
#endif

    // 首帧建链
    for (uint32_t i = 0; i < cfg.Warmup; ++i) {
        PumpMessages();
        if (cfg.UseWaitForPacing) (void)presenter->WaitForPacing(req);
        (void)sched->BeginFrame();
        auto r = presenter->AcquireFrame(req);
        if (r.Status != SurfaceAcquireStatus::Acquired) {
            presenter->Shutdown();
            skip("surface occluded or skipped during warmup");
            return;
        }
        frame = std::move(r.Frame);
        (void)sched->RunFrame();
        const auto ps = presenter->Present(std::move(frame));
        if (ps != SurfacePresentStatus::Presented) {
            presenter->Shutdown();
            skip("surface occluded or skipped during present");
            return;
        }
#ifdef RADRAY_ENABLE_VULKAN
        if (i == 4 && nativeVk && cfg.InjectSuboptimal) {
            nativeVk->Ftb.vkAcquireNextImageKHR = +[](VkDevice d, VkSwapchainKHR c, uint64_t t, VkSemaphore s, VkFence f, uint32_t* idx) {
                const auto orig = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(d, "vkAcquireNextImageKHR"));
                const auto vr = orig(d, c, t, s, f, idx);
                return vr == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : vr;
            };
        }
#endif
    }

    vector<double> paceNs, acqNs, subNs, presNs, totalNs;
    paceNs.reserve(cfg.Samples);
    acqNs.reserve(cfg.Samples);
    subNs.reserve(cfg.Samples);
    presNs.reserve(cfg.Samples);
    totalNs.reserve(cfg.Samples);

    for (auto _ : state) {
        for (uint32_t i = 0; i < cfg.Samples; ++i) {
            PumpMessages();
            const auto t0 = Clock::now();
            if (cfg.UseWaitForPacing) (void)presenter->WaitForPacing(req);
            const auto tPace = Clock::now();
            (void)sched->BeginFrame();
            const auto tBeg = Clock::now();
            auto r = presenter->AcquireFrame(req);
            const auto tAcq = Clock::now();
            if (r.Status != SurfaceAcquireStatus::Acquired) {
                presenter->Shutdown();
                skip("surface occluded during sampling");
                return;
            }
            frame = std::move(r.Frame);
            (void)sched->RunFrame();
            const auto tPre = Clock::now();
            const auto status = presenter->Present(std::move(frame));
            const auto tEnd = Clock::now();
            if (cfg.Validation && status != SurfacePresentStatus::Presented) {
                presenter->Shutdown();
                return fail("surface presentation failed during validation");
            }
            paceNs.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(tPace - t0).count()));
            acqNs.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(tAcq - tBeg).count()));
            subNs.push_back(pipePtr->LastSubmitNs);
            presNs.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(tEnd - tPre).count()));
            totalNs.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(tEnd - t0).count()));
        }
        double sumSec = 0.0;
        for (double ns : totalNs) sumSec += ns * 1e-9;
        state.SetIterationTime(sumSec / static_cast<double>(cfg.Samples));
    }

    state.counters["pace_p50_us"] = PercentileUs(paceNs, 0.50);
    state.counters["pace_p95_us"] = PercentileUs(paceNs, 0.95);
    state.counters["acquire_p50_us"] = PercentileUs(acqNs, 0.50);
    state.counters["acquire_p95_us"] = PercentileUs(acqNs, 0.95);
    state.counters["acquire_p99_us"] = PercentileUs(acqNs, 0.99);
    state.counters["submit_p50_us"] = PercentileUs(subNs, 0.50);
    state.counters["submit_p95_us"] = PercentileUs(subNs, 0.95);
    state.counters["present_p50_us"] = PercentileUs(presNs, 0.50);
    state.counters["present_p95_us"] = PercentileUs(presNs, 0.95);
    state.counters["frame_p50_us"] = PercentileUs(totalNs, 0.50);
    state.counters["frame_p95_us"] = PercentileUs(totalNs, 0.95);
    state.counters["frame_p99_us"] = PercentileUs(totalNs, 0.99);
    presenter->Shutdown();
}
#endif

}  // namespace
}  // namespace radray

int main(int argc, char** argv) {
    radray::ScopedProfiler profiler;
#if defined(RADRAY_PLATFORM_WINDOWS)
    radray::RunConfig cfg{};
#if defined(RADRAY_ENABLE_VULKAN)
    cfg.Backend = radray::gpu::GpuBackend::Vulkan;
#else
    cfg.Backend = radray::gpu::GpuBackend::D3D12;
#endif
    cfg.Pacing = radray::SurfaceLatencyPacing::Auto;

    int retained = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--sp_backend=vulkan")
            cfg.Backend = radray::gpu::GpuBackend::Vulkan;
        else if (arg == "--sp_backend=d3d12")
            cfg.Backend = radray::gpu::GpuBackend::D3D12;
        else if (arg == "--sp_pacing=auto")
            cfg.Pacing = radray::SurfaceLatencyPacing::Auto;
        else if (arg == "--sp_pacing=enabled")
            cfg.Pacing = radray::SurfaceLatencyPacing::Enabled;
        else if (arg == "--sp_pacing=disabled")
            cfg.Pacing = radray::SurfaceLatencyPacing::Disabled;
        else if (arg == "--sp_validation")
            cfg.Validation = true;
        else if (arg == "--sp_vsync")
            cfg.Vsync = true;
        else if (arg == "--sp_suboptimal")
            cfg.InjectSuboptimal = true;
        else if (arg == "--sp_wait_pacing")
            cfg.UseWaitForPacing = true;
        else if (arg.starts_with("--sp_samples=") || arg.starts_with("--sp_warmup=")) {
            const auto value = arg.substr(arg.find('=') + 1);
            auto& target = arg.starts_with("--sp_samples=") ? cfg.Samples : cfg.Warmup;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), target);
            if (error != std::errc{} || end != value.data() + value.size() || target == 0) return 2;
        } else {
            argv[retained++] = argv[i];
        }
    }
    argc = retained;
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 2;
    bool failed = false;
    benchmark::RegisterBenchmark("SurfacePresenterGpu/Frame", [&](benchmark::State& st) {
        radray::RunGpuBenchmark(st, cfg, failed);
    })->UseManualTime()->Iterations(1)->Unit(benchmark::kMicrosecond);
    std::atomic_bool validationError{};
    if (cfg.Validation) {
        radray::SetLogCallback([](radray::LogLevel level, std::string_view message, void* data) {
            if (level >= radray::LogLevel::Err || message.find("VUID-") != std::string_view::npos ||
                message.find("SYNC-HAZARD-") != std::string_view::npos) {
                static_cast<std::atomic_bool*>(data)->store(true, std::memory_order_relaxed);
            }
        },
                               &validationError);
    }
    benchmark::RunSpecifiedBenchmarks();
    if (cfg.Validation) radray::ClearLogCallback();
    benchmark::Shutdown();
    return failed || validationError.load(std::memory_order_relaxed) ? 1 : 0;
#else
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 2;
    benchmark::RegisterBenchmark("SurfacePresenterGpu/Frame", [](benchmark::State& st) {
        st.SkipWithMessage("GPU surface presenter benchmark currently targets Win32");
    })->Iterations(1);
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
#endif
}
