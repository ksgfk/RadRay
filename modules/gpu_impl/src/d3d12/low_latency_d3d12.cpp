#include "low_latency_d3d12.h"
#include <radray/gpu_impl/backend/d3d12_impl.h>

#ifdef RADRAY_ENABLE_NVAPI
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/logger.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <nvapi.h>
#include <nvapi_lite_common.h>
#include "../nvapi/nvapi_loader.h"

namespace radray::gpu::d3d12 {
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::SimulationStart) == SIMULATION_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::SimulationEnd) == SIMULATION_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::RenderSubmitStart) == RENDERSUBMIT_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::RenderSubmitEnd) == RENDERSUBMIT_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::PresentStart) == PRESENT_START);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::PresentEnd) == PRESENT_END);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::InputSample) == INPUT_SAMPLE);
static_assert(static_cast<NV_LATENCY_MARKER_TYPE>(LatencyMarker::TriggerFlash) == TRIGGER_FLASH);

Nullable<unique_ptr<LowLatencyD3D12>> LowLatencyD3D12::Create(DeviceD3D12& device) noexcept {
    auto loader = nvapi::NvapiLoader::Create();
    if (!loader) return nullptr;
    auto result = make_unique<LowLatencyD3D12>();
    const auto status = loader->Get<decltype(&NvAPI_D3D_GetSleepStatus)>(0xaef96ca1);
    result->SetMode = loader->Get<decltype(result->SetMode)>(0xac1ca9e0);
    result->Sleep = loader->Get<decltype(result->Sleep)>(0x852cd1d2);
    result->Mark = loader->Get<decltype(result->Mark)>(0xd9984c05);
    result->Timings = loader->Get<decltype(result->Timings)>(0x1a587f9c);
    NV_GET_SLEEP_STATUS_PARAMS params{};
    params.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
    if (!status || !result->SetMode || !result->Sleep || !result->Mark || !result->Timings ||
        status(device.Device.Get(), &params) != NVAPI_OK) return nullptr;
    result->Loader = loader.Release();
    return result;
}

bool DeviceD3D12::HasLowLatency() const noexcept { return _lowLatency != nullptr; }

bool DeviceD3D12::SetLatencySleepMode(const LatencySleepMode& mode) noexcept {
    if (!_lowLatency || IsDeviceLost()) return false;
    NV_SET_SLEEP_MODE_PARAMS params{};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER;
    params.bLowLatencyMode = mode.Enabled;
    params.bLowLatencyBoost = mode.Boost;
    params.minimumIntervalUs = mode.MinimumIntervalUs;
    if (_lowLatency->SetMode(Device.Get(), &params) == NVAPI_OK) return true;
    MarkDeviceLost(Device->GetDeviceRemovedReason(), "NvAPI_D3D_SetSleepMode");
    return false;
}

SwapChainResultCode DeviceD3D12::LatencySleep(std::optional<uint64_t> timeoutNs) noexcept {
    if (IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    if (!_lowLatency) return SwapChainResultCode::Unsupported;
    if (timeoutNs == 0) return SwapChainResultCode::NotReady;
    if (_lowLatency->Sleep(Device.Get()) == NVAPI_OK) return SwapChainResultCode::Ok;
    const bool lost = MarkDeviceLost(Device->GetDeviceRemovedReason(), "NvAPI_D3D_Sleep");
    return lost ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Error;
}

void DeviceD3D12::SetLatencyMarker(uint64_t frameId, LatencyMarker marker) noexcept {
    if (!_lowLatency || IsDeviceLost()) return;
    NV_LATENCY_MARKER_PARAMS params{};
    params.version = NV_LATENCY_MARKER_PARAMS_VER;
    params.frameID = frameId;
    params.markerType = static_cast<NV_LATENCY_MARKER_TYPE>(marker);
    const auto status = _lowLatency->Mark(Device.Get(), &params);
    if (status == NVAPI_OK || MarkDeviceLost(Device->GetDeviceRemovedReason(), "NvAPI_D3D_SetLatencyMarker")) return;
    if (!_lowLatency->MarkerFailureLogged) {
        _lowLatency->MarkerFailureLogged = true;
        RADRAY_WARN_LOG("NvAPI_D3D_SetLatencyMarker failed: frame={} marker={} status={}", frameId, static_cast<int>(marker), static_cast<int>(status));
    }
}

size_t DeviceD3D12::GetLatencyTimings(std::span<LatencyTimingSample> out) noexcept {
    if (!_lowLatency || IsDeviceLost() || out.empty()) return 0;
    NV_LATENCY_RESULT_PARAMS params{};
    params.version = NV_LATENCY_RESULT_PARAMS_VER;
    if (_lowLatency->Timings(Device.Get(), &params) != NVAPI_OK) return 0;
    const auto count = std::min(out.size(), std::size(params.frameReport));
    for (size_t i = 0; i < count; ++i) {
        const auto& r = params.frameReport[std::size(params.frameReport) - count + i];
        out[i] = {r.frameID, r.inputSampleTime, r.simStartTime, r.simEndTime, r.renderSubmitStartTime, r.renderSubmitEndTime,
                  r.presentStartTime, r.presentEndTime, r.driverStartTime, r.driverEndTime,
                  r.osRenderQueueStartTime, r.osRenderQueueEndTime, r.gpuRenderStartTime, r.gpuRenderEndTime};
    }
    return count;
}
}  // namespace radray::gpu::d3d12
#else
namespace radray::gpu::d3d12 {
bool DeviceD3D12::HasLowLatency() const noexcept { return false; }
bool DeviceD3D12::SetLatencySleepMode(const LatencySleepMode&) noexcept { return false; }
SwapChainResultCode DeviceD3D12::LatencySleep(std::optional<uint64_t>) noexcept { return SwapChainResultCode::Unsupported; }
void DeviceD3D12::SetLatencyMarker(uint64_t, LatencyMarker) noexcept {}
size_t DeviceD3D12::GetLatencyTimings(std::span<LatencyTimingSample>) noexcept { return 0; }
}  // namespace radray::gpu::d3d12
#endif
