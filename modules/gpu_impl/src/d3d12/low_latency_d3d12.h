#pragma once

#include <radray/gpu/low_latency.h>
#include <radray/nullable.h>
#include <radray/types.h>

namespace radray::gpu::d3d12 {
class DeviceD3D12;
Nullable<unique_ptr<LowLatencyExtension>> CreateLowLatencyD3D12(DeviceD3D12* device) noexcept;
}  // namespace radray::gpu::d3d12
