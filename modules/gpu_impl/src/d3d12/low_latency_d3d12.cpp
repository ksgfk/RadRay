#include "low_latency_d3d12.h"

#ifdef RADRAY_ENABLE_NVAPI
#include <algorithm>
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <nvapi.h>
#include "../nvapi/nvapi_loader.h"

namespace radray::gpu::d3d12 {
namespace {
struct ReflexFunctions {
    decltype(&NvAPI_D3D_SetSleepMode) SetMode;
    decltype(&NvAPI_D3D_Sleep) Sleep;
    decltype(&NvAPI_D3D_SetLatencyMarker) Mark;
    decltype(&NvAPI_D3D_GetLatency) Timings;
};

class LowLatencyD3D12 final : public LowLatencyExtension {
public:
    LowLatencyD3D12(DeviceD3D12* device, unique_ptr<nvapi::NvapiLoader> loader, ReflexFunctions functions) noexcept;
    bool SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept override;
    bool SetSleepMode(NativeLatencySwapChain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(NativeLatencySwapChain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(NativeLatencySwapChain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(NativeLatencySwapChain, std::span<LatencyTimingSample> out) noexcept override;

private:
    DeviceD3D12* _device;
    unique_ptr<nvapi::NvapiLoader> _loader;
    ReflexFunctions _functions;
};

LowLatencyD3D12::LowLatencyD3D12(DeviceD3D12* device, unique_ptr<nvapi::NvapiLoader> loader, ReflexFunctions functions) noexcept
    : _device(device), _loader(std::move(loader)), _functions(functions) {}

bool LowLatencyD3D12::SetSleepMode(SwapChain*, const LatencySleepMode& mode) noexcept { return SetSleepMode(NativeLatencySwapChain{}, mode); }
SwapChainResultCode LowLatencyD3D12::Sleep(SwapChain*, std::optional<uint64_t> timeoutNs) noexcept { return Sleep(NativeLatencySwapChain{}, timeoutNs); }
void LowLatencyD3D12::SetMarker(SwapChain*, uint64_t id, LatencyMarker marker) noexcept { SetMarker(NativeLatencySwapChain{}, id, marker); }
size_t LowLatencyD3D12::GetTimings(SwapChain*, std::span<LatencyTimingSample> out) noexcept { return GetTimings(NativeLatencySwapChain{}, out); }

bool LowLatencyD3D12::SetSleepMode(NativeLatencySwapChain, const LatencySleepMode& mode) noexcept {
    if (_device->IsDeviceLost()) return false;
    NV_SET_SLEEP_MODE_PARAMS params{};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER;
    params.bLowLatencyMode = mode.Enabled;
    params.bLowLatencyBoost = mode.Boost;
    params.minimumIntervalUs = mode.MinimumIntervalUs;
    return _functions.SetMode(_device->Device.Get(), &params) == NVAPI_OK;
}

SwapChainResultCode LowLatencyD3D12::Sleep(NativeLatencySwapChain, std::optional<uint64_t>) noexcept {
    if (_device->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    return _functions.Sleep(_device->Device.Get()) == NVAPI_OK ? SwapChainResultCode::Ok : SwapChainResultCode::Error;
}

void LowLatencyD3D12::SetMarker(NativeLatencySwapChain, uint64_t frameId, LatencyMarker marker) noexcept {
    if (_device->IsDeviceLost()) return;
    NV_LATENCY_MARKER_PARAMS params{};
    params.version = NV_LATENCY_MARKER_PARAMS_VER;
    params.frameID = frameId;
    params.markerType = static_cast<NV_LATENCY_MARKER_TYPE>(marker);
    _functions.Mark(_device->Device.Get(), &params);
}

size_t LowLatencyD3D12::GetTimings(NativeLatencySwapChain, std::span<LatencyTimingSample> out) noexcept {
    if (_device->IsDeviceLost() || out.empty()) return 0;
    NV_LATENCY_RESULT_PARAMS params{};
    params.version = NV_LATENCY_RESULT_PARAMS_VER;
    if (_functions.Timings(_device->Device.Get(), &params) != NVAPI_OK) return 0;
    const auto count = std::min(out.size(), std::size(params.frameReport));
    for (size_t i = 0; i < count; ++i) {
        const auto& r = params.frameReport[std::size(params.frameReport) - count + i];
        out[i] = {r.frameID, r.inputSampleTime, r.simStartTime, r.simEndTime, r.renderSubmitStartTime, r.renderSubmitEndTime,
                  r.presentStartTime, r.presentEndTime, r.driverStartTime, r.driverEndTime,
                  r.osRenderQueueStartTime, r.osRenderQueueEndTime, r.gpuRenderStartTime, r.gpuRenderEndTime};
    }
    return count;
}
}  // namespace

Nullable<unique_ptr<LowLatencyExtension>> CreateLowLatencyD3D12(DeviceD3D12* device) noexcept {
    auto loader = nvapi::NvapiLoader::Create();
    if (!loader) return nullptr;
    const auto status = loader->Get<decltype(&NvAPI_D3D_GetSleepStatus)>(0xaef96ca1);
    ReflexFunctions functions{loader->Get<decltype(&NvAPI_D3D_SetSleepMode)>(0xac1ca9e0),
                              loader->Get<decltype(&NvAPI_D3D_Sleep)>(0x852cd1d2),
                              loader->Get<decltype(&NvAPI_D3D_SetLatencyMarker)>(0xd9984c05),
                              loader->Get<decltype(&NvAPI_D3D_GetLatency)>(0x1a587f9c)};
    NV_GET_SLEEP_STATUS_PARAMS params{};
    params.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
    if (!status || !functions.SetMode || !functions.Sleep || !functions.Mark || !functions.Timings ||
        status(device->Device.Get(), &params) != NVAPI_OK) return nullptr;
    return make_unique<LowLatencyD3D12>(device, loader.Release(), functions);
}
}  // namespace radray::gpu::d3d12
#endif
