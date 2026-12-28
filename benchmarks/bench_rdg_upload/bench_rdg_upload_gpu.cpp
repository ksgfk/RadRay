#include "rdg_gpu_benchmarks.h"

#include <charconv>
#include <cstdio>
#include <string_view>
#include <system_error>

#include <benchmark/benchmark_api.h>

#include <radray/gpu/types.h>
#include <radray/profiler.h>

int main(int argc, char** argv) {
    using radray::gpu::GpuBackend;
    radray::ScopedProfiler profiler;
#if defined(RADRAY_ENABLE_D3D12)
    radray::RDGGpuBenchmarkOptions options{GpuBackend::D3D12};
#else
    radray::RDGGpuBenchmarkOptions options{GpuBackend::Vulkan};
#endif
    constexpr std::string_view rawPrefix{"--rdg_raw="};
    bool waitForCapture = false;
    int retained = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--rdg_backend=vulkan")
            options.Backend = GpuBackend::Vulkan;
        else if (arg == "--rdg_backend=d3d12")
            options.Backend = GpuBackend::D3D12;
        else if (arg == "--rdg_barriers")
            options.BarriersOnly = true;
        else if (arg == "--rdg_capture_wait")
            waitForCapture = true;
        else if (arg.starts_with(rawPrefix))
            options.RawPath = argv[i] + rawPrefix.size();
        else if (arg.starts_with("--rdg_samples=") || arg.starts_with("--rdg_warmup=")) {
            const auto value = arg.substr(arg.find('=') + 1);
            auto& target = arg.starts_with("--rdg_samples=") ? options.Samples : options.Warmup;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), target);
            if (error != std::errc{} || end != value.data() + value.size() || target == 0) return 2;
        } else
            argv[retained++] = argv[i];
    }
    argc = retained;
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 2;
    RADRAY_PROFILE_FRAME();
    if (waitForCapture) {
        std::puts("Waiting for capture; send newline after Tracy connects.");
        std::fflush(stdout);
        if (std::getchar() == EOF) return 2;
    }
    return radray::RunRDGGpuBenchmarks(options) ? 0 : 1;
}
