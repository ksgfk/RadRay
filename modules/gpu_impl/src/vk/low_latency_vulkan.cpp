#include "low_latency_vulkan.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>  // IWYU pragma: keep
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include <radray/logger.h>
#include <radray/types.h>
#include <volk.h>
#include <vulkan/vulkan_core.h>

namespace radray::gpu::vulkan {

static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::SimulationStart) == VK_LATENCY_MARKER_SIMULATION_START_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::SimulationEnd) == VK_LATENCY_MARKER_SIMULATION_END_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::RenderSubmitStart) == VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::RenderSubmitEnd) == VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::PresentStart) == VK_LATENCY_MARKER_PRESENT_START_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::PresentEnd) == VK_LATENCY_MARKER_PRESENT_END_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::InputSample) == VK_LATENCY_MARKER_INPUT_SAMPLE_NV);
static_assert(static_cast<VkLatencyMarkerNV>(LatencyMarker::TriggerFlash) == VK_LATENCY_MARKER_TRIGGER_FLASH_NV);

LowLatencyVulkan::LowLatencyVulkan(DeviceVulkan* device) noexcept : _device(device) {}

LowLatencyVulkan::~LowLatencyVulkan() noexcept {
    if (!Drain() && !_device->IsDeviceLost()) {
        // A failed host wait does not cancel the signal. Leave it to device teardown.
        RADRAY_ERR_LOG("Failed to retire latency semaphore");
        _semaphore->Semaphore = VK_NULL_HANDLE;
    }
}

SwapChainResultCode DeviceVulkan::LatencySleep(VkSwapchainKHR chain, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept {
    if (IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    if (!chain || !frameId || !_lowLatency) return SwapChainResultCode::InvalidArgument;
    return _lowLatency->Sleep(chain, frameId, timeoutNs);
}

bool DeviceVulkan::DrainLatencySleep() noexcept {
    return !_lowLatency || _lowLatency->Drain();
}

void DeviceVulkan::ResetLatencyFrameHistory() noexcept {
    if (_lowLatency) _lowLatency->ResetFrameHistory();
}

void LowLatencyVulkan::ResetFrameHistory() noexcept {
    // Only the controller lifetime ends. The semaphore's signal value never rewinds.
    _completedFrame = 0;
}

bool LowLatencyVulkan::Drain() noexcept {
    return WaitPending(std::numeric_limits<uint64_t>::max()) == SwapChainResultCode::Ok;
}

SwapChainResultCode LowLatencyVulkan::WaitPending(uint64_t timeoutNs) noexcept {
    if (!_pendingFrame) return SwapChainResultCode::Ok;
    if (_device->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &_semaphore->Semaphore, &_value};
    const auto result = _device->Ftb.vkWaitSemaphores(_device->Device, &wait, timeoutNs);
    _device->MarkDeviceLost(result, "Latency wait");
    if (result == VK_SUCCESS) {
        _completedFrame = _pendingFrame;
        _pendingFrame = 0;
    }
    return GetPresentStatus(result);
}

bool SwapChainVulkan::SetLatencySleepMode(const LatencySleepMode& mode) noexcept {
    if (!Config.LowLatency || !Chain || IsRetired() || Device->IsDeviceLost()) return false;
    VkLatencySleepModeInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, nullptr, mode.Enabled, mode.Boost, mode.MinimumIntervalUs};
    const auto result = Device->Ftb.vkSetLatencySleepModeNV(Device->Device, Chain, &info);
    Device->MarkDeviceLost(result, "vkSetLatencySleepModeNV");
    if (result == VK_SUCCESS && !Device->_lowLatency) Device->_lowLatency = make_unique<LowLatencyVulkan>(Device);
    return result == VK_SUCCESS;
}

SwapChainResultCode LowLatencyVulkan::Sleep(VkSwapchainKHR chain, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept {
    if (frameId == _completedFrame) return SwapChainResultCode::Ok;
    if (frameId < _completedFrame || frameId < _pendingFrame) return SwapChainResultCode::InvalidArgument;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto remaining = [&]() noexcept {
        if (!timeoutNs) return std::numeric_limits<uint64_t>::max();
        const auto elapsed = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
        return *timeoutNs - std::min(*timeoutNs, elapsed);
    };
    if (_pendingFrame) {
        const bool retry = frameId == _pendingFrame;
        const auto status = WaitPending(remaining());
        if (retry || status != SwapChainResultCode::Ok) return status;
        if (timeoutNs && *timeoutNs && !remaining()) return SwapChainResultCode::NotReady;
    }
    if (!_semaphore) {
        auto semaphore = _device->CreateTimelineSemaphore(0);
        if (!semaphore) return _device->IsDeviceLost() ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Error;
        _semaphore = semaphore.Release();
    }
    if (_value == std::numeric_limits<uint64_t>::max()) return SwapChainResultCode::Error;
    VkLatencySleepInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, nullptr, _semaphore->Semaphore, _value + 1};
    const auto result = _device->Ftb.vkLatencySleepNV(_device->Device, chain, &info);
    _device->MarkDeviceLost(result, "vkLatencySleepNV");
    if (result != VK_SUCCESS) return GetPresentStatus(result);
    _value = info.value;
    _pendingFrame = frameId;
    return WaitPending(remaining());
}

void SwapChainVulkan::SetLatencyMarker(uint64_t frameId, LatencyMarker marker) noexcept {
    if (!Config.LowLatency || !Chain || IsRetired() || Device->IsDeviceLost()) return;
    VkSetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, nullptr, frameId, static_cast<VkLatencyMarkerNV>(marker)};
    Device->Ftb.vkSetLatencyMarkerNV(Device->Device, Chain, &info);
}

size_t SwapChainVulkan::GetLatencyTimings(std::span<LatencyTimingSample> out) noexcept {
    if (!Config.LowLatency || !Chain || IsRetired() || Device->IsDeviceLost() || !Device->_lowLatency || out.empty()) return 0;
    return Device->_lowLatency->ReadTimings(Chain, out);
}

size_t LowLatencyVulkan::ReadTimings(VkSwapchainKHR chain, std::span<LatencyTimingSample> out) noexcept {
    VkGetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, nullptr, 0, nullptr};
    _device->Ftb.vkGetLatencyTimingsNV(_device->Device, chain, &info);
    if (!info.timingCount) return 0;

    // The driver writes oldest first. Read the full history before taking the newest samples.
    auto& reports = _scratchReports;
    reports.resize(info.timingCount);
    for (auto& report : reports) {
        report = {};
        report.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
    }
    info.pTimings = reports.data();
    _device->Ftb.vkGetLatencyTimingsNV(_device->Device, chain, &info);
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
