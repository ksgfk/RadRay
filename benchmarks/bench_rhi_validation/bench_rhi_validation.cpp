#include "rhi_validation_benchmarks.h"

#include <benchmark/benchmark_api.h>

#include <radray/profiler.h>

int main(int argc, char** argv) {
    radray::ScopedProfiler profiler;
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 2;
    const bool ok = radray::RunRhiValidationBenchmarks();
    benchmark::Shutdown();
    return ok ? 0 : 1;
}
