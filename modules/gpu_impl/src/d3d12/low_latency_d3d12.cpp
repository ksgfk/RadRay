#include "low_latency_d3d12.h"

#ifdef RADRAY_ENABLE_NVAPI
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/gpu_impl/backend/swap_chain_d3d12.h>
#include <radray/logger.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <nvapi.h>
#include <nvapi_lite_common.h>
#include "../nvapi/nvapi_loader.h"

namespace radray::gpu::d3d12 {
namespace {
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::SimulationStart) == SIMULATION_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::SimulationEnd) == SIMULATION_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::RenderSubmitStart) == RENDERSUBMIT_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::RenderSubmitEnd) == RENDERSUBMIT_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::PresentStart) == PRESENT_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::PresentEnd) == PRESENT_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::InputSample) == INPUT_SAMPLE);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::TriggerFlash) == TRIGGER_FLASH);

struct ReflexFunctions {
    decltype(&NvAPI_D3D_SetSleepMode) SetMode;
    decltype(&NvAPI_D3D_Sleep) Sleep;
    decltype(&NvAPI_D3D_SetLatencyMarker) Mark;
    decltype(&NvAPI_D3D_GetLatency) Timings;
};

class LowLatencyD3D12 final : public LowLatencyDriver {
public:
    LowLatencyD3D12(DeviceD3D12* device, unique_ptr<nvapi::NvapiLoader> loader, ReflexFunctions functions) noexcept;

private:
    std::optional<uint64_t> Resolve(SwapChain* chain) const noexcept override;
    bool ApplyMode(uint64_t, const LatencySleepMode& mode) noexcept override;
    LatencySleepResult SleepNative(uint64_t, uint64_t, std::optional<uint64_t> timeoutNs) noexcept override;
    void MarkNative(uint64_t, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t ReadTimings(uint64_t, std::span<LatencyTimingSample> out) noexcept override;
    DeviceD3D12* _device;
    unique_ptr<nvapi::NvapiLoader> _loader;
    ReflexFunctions _functions;
    bool _markerFailureLogged{};
};

LowLatencyD3D12::LowLatencyD3D12(DeviceD3D12* device, unique_ptr<nvapi::NvapiLoader> loader, ReflexFunctions functions) noexcept
    : LowLatencyDriver(*device), _device(device), _loader(std::move(loader)), _functions(functions) {}

std::optional<uint64_t> LowLatencyD3D12::Resolve(SwapChain* chain) const noexcept {
    auto* dx = dynamic_cast<SwapChainD3D12*>(chain);
    if (!dx || dx->Device != _device) return std::nullopt;
    // NVAPI targets the device. Never retain a DXGI object across ResizeBuffers.
    return 0;
}

bool LowLatencyD3D12::ApplyMode(uint64_t, const LatencySleepMode& mode) noexcept {
    NV_SET_SLEEP_MODE_PARAMS params{};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER;
    params.bLowLatencyMode = mode.Enabled;
    params.bLowLatencyBoost = mode.Boost;
    params.minimumIntervalUs = mode.MinimumIntervalUs;
    if (_functions.SetMode(_device->Device.Get(), &params) == NVAPI_OK) return true;
    _device->MarkDeviceLost(_device->Device->GetDeviceRemovedReason(), "NvAPI_D3D_SetSleepMode");
    return false;
}

LatencySleepResult LowLatencyD3D12::SleepNative(uint64_t, uint64_t, std::optional<uint64_t> timeoutNs) noexcept {
    if (timeoutNs == 0) return {SwapChainResultCode::NotReady};
    if (_functions.Sleep(_device->Device.Get()) == NVAPI_OK) return {SwapChainResultCode::Ok};
    const bool lost = _device->MarkDeviceLost(_device->Device->GetDeviceRemovedReason(), "NvAPI_D3D_Sleep");
    return {lost ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Error};
}

void LowLatencyD3D12::MarkNative(uint64_t, uint64_t frameId, LatencyMarker marker) noexcept {
    NV_LATENCY_MARKER_PARAMS params{};
    params.version = NV_LATENCY_MARKER_PARAMS_VER;
    params.frameID = frameId;
    params.markerType = static_cast<NV_LATENCY_MARKER_TYPE>(marker);
    const auto status = _functions.Mark(_device->Device.Get(), &params);
    if (status == NVAPI_OK || _device->MarkDeviceLost(_device->Device->GetDeviceRemovedReason(), "NvAPI_D3D_SetLatencyMarker")) return;
    if (!_markerFailureLogged) {
        _markerFailureLogged = true;
        RADRAY_WARN_LOG("NvAPI_D3D_SetLatencyMarker failed: frame={} marker={} status={}", frameId, static_cast<int>(marker), static_cast<int>(status));
    }
}

size_t LowLatencyD3D12::ReadTimings(uint64_t, std::span<LatencyTimingSample> out) noexcept {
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
