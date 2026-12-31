#include "low_latency_vulkan.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <radray/logger.h>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>

namespace radray::gpu::vulkan {
namespace {
Nullable<SwapChainVulkan*> LatencyChain(SwapChain* chain, DeviceVulkan* device) noexcept {
    auto* vk = static_cast<SwapChainVulkan*>(chain);
    return vk->SleepSemaphore && !device->IsDeviceLost() ? vk : nullptr;
}
}  // namespace

LowLatencyVulkan::LowLatencyVulkan(DeviceVulkan* device) noexcept : _device(device) {}

LowLatencyVulkan::~LowLatencyVulkan() noexcept {
    if (WaitPending(std::numeric_limits<uint64_t>::max()) != SwapChainResultCode::Ok && !_device->IsDeviceLost()) {
        // A failed host wait does not cancel the signal. Never free a pending semaphore.
        RADRAY_ERR_LOG("Failed to retire external latency semaphore");
        _semaphore->Semaphore = VK_NULL_HANDLE;
    }
}

SwapChainResultCode LowLatencyVulkan::WaitPending(uint64_t timeoutNs) noexcept {
    if (!_pending) return SwapChainResultCode::Ok;
    if (_device->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &_semaphore->Semaphore, &_value};
    const auto result = _device->Ftb.vkWaitSemaphores(_device->Device, &wait, timeoutNs);
    _device->MarkDeviceLost(result, "External latency wait");
    if (result == VK_SUCCESS) _pending = false;
    return GetPresentStatus(result);
}

bool LowLatencyVulkan::SetSleepMode(NativeLatencySwapChain chain, const LatencySleepMode& mode) noexcept {
    std::lock_guard lock{_mutex};
    if (!chain.Handle || (_active && _active != chain.Handle) || _device->IsDeviceLost()) return false;
    if (!mode.Enabled && WaitPending(std::numeric_limits<uint64_t>::max()) != SwapChainResultCode::Ok) return false;
    VkLatencySleepModeInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, nullptr, mode.Enabled, mode.Boost, mode.MinimumIntervalUs};
    const auto result = _device->Ftb.vkSetLatencySleepModeNV(_device->Device, std::bit_cast<VkSwapchainKHR>(chain.Handle), &info);
    _device->MarkDeviceLost(result, "External latency mode");
    if (result == VK_SUCCESS) _active = mode.Enabled || mode.Boost || mode.MinimumIntervalUs ? chain.Handle : 0;
    return result == VK_SUCCESS;
}

SwapChainResultCode LowLatencyVulkan::Sleep(NativeLatencySwapChain chain, std::optional<uint64_t> timeoutNs) noexcept {
    std::lock_guard lock{_mutex};
    if (_device->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    if (!chain.Handle || _active != chain.Handle) return SwapChainResultCode::InvalidArgument;
    // Never count the completion of a timed-out frame as pacing the next one.
    if (const auto status = WaitPending(0); status != SwapChainResultCode::Ok) return status;
    if (!_semaphore) {
        auto semaphore = _device->CreateTimelineSemaphore(0);
        if (!semaphore) return _device->IsDeviceLost() ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Error;
        _semaphore = semaphore.Release();
    }
    VkLatencySleepInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, nullptr, _semaphore->Semaphore, _value + 1};
    const auto result = _device->Ftb.vkLatencySleepNV(_device->Device, std::bit_cast<VkSwapchainKHR>(chain.Handle), &info);
    _device->MarkDeviceLost(result, "External latency sleep");
    if (result != VK_SUCCESS) return GetPresentStatus(result);
    _value = info.value;
    _pending = true;
    return WaitPending(timeoutNs.value_or(std::numeric_limits<uint64_t>::max()));
}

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
    if (vk) SetMarker(NativeLatencySwapChain{std::bit_cast<uint64_t>(vk->Chain)}, frameId, marker);
}

void LowLatencyVulkan::SetMarker(NativeLatencySwapChain chain, uint64_t frameId, LatencyMarker marker) noexcept {
    if (!chain.Handle || !frameId || marker > LatencyMarker::TriggerFlash || _device->IsDeviceLost()) return;
    VkSetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, nullptr, frameId, static_cast<VkLatencyMarkerNV>(marker)};
    _device->Ftb.vkSetLatencyMarkerNV(_device->Device, std::bit_cast<VkSwapchainKHR>(chain.Handle), &info);
}

size_t LowLatencyVulkan::GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept {
    auto vk = LatencyChain(chain, _device);
    return vk ? GetTimings(NativeLatencySwapChain{std::bit_cast<uint64_t>(vk->Chain)}, out) : 0;
}

size_t LowLatencyVulkan::GetTimings(NativeLatencySwapChain chain, std::span<LatencyTimingSample> out) noexcept {
    if (!chain.Handle || _device->IsDeviceLost() || out.empty()) return 0;
    array<VkLatencyTimingsFrameReportNV, 64> reports{};
    for (auto& report : reports) report.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
    VkGetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, nullptr, static_cast<uint32_t>(reports.size()), reports.data()};
    _device->Ftb.vkGetLatencyTimingsNV(_device->Device, std::bit_cast<VkSwapchainKHR>(chain.Handle), &info);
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
