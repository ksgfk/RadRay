#pragma once

#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray {

struct RDGGpuBenchmarkOptions {
    gpu::GpuBackend Backend;
    uint32_t Samples{1000};
    uint32_t Warmup{200};
    const char* RawPath{""};
    bool BarriersOnly{false};
};

bool RunRDGGpuBenchmarks(const RDGGpuBenchmarkOptions& options);

}  // namespace radray
