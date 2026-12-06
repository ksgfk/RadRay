#include "low_latency_vulkan.h"

#include <algorithm>
#include <limits>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>

namespace radray::gpu::vulkan {
namespace {
Nullable<SwapChainVulkan*> LatencyChain(SwapChain* chain, DeviceVulkan* device) noexcept {
    auto* vk = dynamic_cast<SwapChainVulkan*>(chain);
    return vk && vk->Device == device && vk->SleepSemaphore && vk->IsValid() && !device->IsDeviceLost() ? vk : nullptr;
}
}  // namespace

LowLatencyVulkan::LowLatencyVulkan(DeviceVulkan* device) noexcept : _device(device) {}

bool LowLatencyVulkan::SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept {
    auto vk = LatencyChain(chain, _device);
    if (!vk) return false;
    VkLatencySleepModeInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, nullptr, mode.Enabled, mode.Boost, mode.MinimumIntervalUs};
    auto result = _device->Ftb.vkSetLatencySleepModeNV(_device->Device, vk->Chain, &info);
    _device->MarkDeviceLost(result, "vkSetLatencySleepModeNV");
    return result == VK_SUCCESS;
}

SwapChainResultCode LowLatencyVulkan::Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept {
    auto vk = LatencyChain(chain, _device);
    if (!vk) return _device->IsDeviceLost() ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Unsupported;
    std::lock_guard lock(vk->SleepMutex);
    VkLatencySleepInfoNV sleep{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, nullptr, vk->SleepSemaphore->Semaphore, vk->SleepValue + 1};
    auto result = _device->Ftb.vkLatencySleepNV(_device->Device, vk->Chain, &sleep);
    if (result == VK_SUCCESS) {
        vk->SleepValue = sleep.value;
        VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &sleep.signalSemaphore, &sleep.value};
        result = _device->Ftb.vkWaitSemaphores(_device->Device, &wait, timeoutNs.value_or(std::numeric_limits<uint64_t>::max()));
    }
    _device->MarkDeviceLost(result, "Latency sleep");
    return GetPresentStatus(result);
}

void LowLatencyVulkan::SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept {
    auto vk = LatencyChain(chain, _device);
    if (!vk || !frameId || marker > LatencyMarker::TriggerFlash) return;
    VkSetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, nullptr, frameId, static_cast<VkLatencyMarkerNV>(marker)};
    _device->Ftb.vkSetLatencyMarkerNV(_device->Device, vk->Chain, &info);
}

size_t LowLatencyVulkan::GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept {
    auto vk = LatencyChain(chain, _device);
    if (!vk || out.empty()) return 0;
    array<VkLatencyTimingsFrameReportNV, 64> reports{};
    for (auto& report : reports) report.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
    VkGetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, nullptr, static_cast<uint32_t>(reports.size()), reports.data()};
    _device->Ftb.vkGetLatencyTimingsNV(_device->Device, vk->Chain, &info);
    const auto available = std::min<size_t>(info.timingCount, reports.size());
    const auto count = std::min(out.size(), available);
    for (size_t i = 0; i < count; ++i) {
        const auto& r = reports[available - count + i];
        out[i] = {r.presentID, r.inputSampleTimeUs, r.simStartTimeUs, r.simEndTimeUs,
                  r.renderSubmitStartTimeUs, r.renderSubmitEndTimeUs, r.presentStartTimeUs, r.presentEndTimeUs,
                  r.driverStartTimeUs, r.driverEndTimeUs, r.osRenderQueueStartTimeUs, r.osRenderQueueEndTimeUs,
                  r.gpuRenderStartTimeUs, r.gpuRenderEndTimeUs};
    }
    return count;
}
}  // namespace radray::gpu::vulkan
