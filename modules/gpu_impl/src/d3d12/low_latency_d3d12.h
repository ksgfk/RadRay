#pragma once

#ifdef RADRAY_ENABLE_NVAPI
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <nvapi.h>
#include "../nvapi/nvapi_loader.h"
#endif

namespace radray::gpu::d3d12 {
class LowLatencyD3D12 final {
#ifdef RADRAY_ENABLE_NVAPI
public:
    static Nullable<unique_ptr<LowLatencyD3D12>> Create(DeviceD3D12& device) noexcept;

    unique_ptr<nvapi::NvapiLoader> Loader;
    decltype(&NvAPI_D3D_SetSleepMode) SetMode{};
    decltype(&NvAPI_D3D_Sleep) Sleep{};
    decltype(&NvAPI_D3D_SetLatencyMarker) Mark{};
    decltype(&NvAPI_D3D_GetLatency) Timings{};
    bool MarkerFailureLogged{};
#endif
};
}  // namespace radray::gpu::d3d12
