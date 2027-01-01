#include "low_latency_vulkan.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>  // IWYU pragma: keep
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include <radray/inline_vector.h>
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

LowLatencyVulkan::LowLatencyVulkan(DeviceVulkan* device) noexcept : LowLatencyDriver(*device), _device(device) {}

LowLatencyVulkan::~LowLatencyVulkan() noexcept {
    if (!Drain() && !_device->IsDeviceLost()) {
        // A failed host wait does not cancel the signal. Leave it to device teardown.
        RADRAY_ERR_LOG("Failed to retire latency semaphore");
        _semaphore->Semaphore = VK_NULL_HANDLE;
    }
}

std::optional<uint64_t> LowLatencyVulkan::Resolve(SwapChain* chain) const noexcept {
    auto* vk = dynamic_cast<SwapChainVulkan*>(chain);
    if (!vk || vk->Device != _device || !vk->Config.LowLatency || vk->IsRetired()) return std::nullopt;
    return std::bit_cast<uint64_t>(vk->Chain);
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
    if (result == VK_SUCCESS) _pendingFrame = 0;
    return GetPresentStatus(result);
}

bool LowLatencyVulkan::ApplyMode(uint64_t handle, const LatencySleepMode& mode) noexcept {
    VkLatencySleepModeInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, nullptr, mode.Enabled, mode.Boost, mode.MinimumIntervalUs};
    const auto result = _device->Ftb.vkSetLatencySleepModeNV(_device->Device, std::bit_cast<VkSwapchainKHR>(handle), &info);
    _device->MarkDeviceLost(result, "vkSetLatencySleepModeNV");
    return result == VK_SUCCESS;
}

LatencySleepResult LowLatencyVulkan::SleepNative(uint64_t handle, uint64_t frameId, std::optional<uint64_t> timeoutNs) noexcept {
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
        if (retry || status != SwapChainResultCode::Ok) return {status, _pendingFrame};
        if (timeoutNs && *timeoutNs && !remaining()) return {SwapChainResultCode::NotReady};
    }
    if (!_semaphore) {
        auto semaphore = _device->CreateTimelineSemaphore(0);
        if (!semaphore) return {_device->IsDeviceLost() ? SwapChainResultCode::DeviceLost : SwapChainResultCode::Error};
        _semaphore = semaphore.Release();
    }
    if (_value == std::numeric_limits<uint64_t>::max()) return {SwapChainResultCode::Error};
    VkLatencySleepInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, nullptr, _semaphore->Semaphore, _value + 1};
    const auto result = _device->Ftb.vkLatencySleepNV(_device->Device, std::bit_cast<VkSwapchainKHR>(handle), &info);
    _device->MarkDeviceLost(result, "vkLatencySleepNV");
    if (result != VK_SUCCESS) return {GetPresentStatus(result)};
    _value = info.value;
    _pendingFrame = frameId;
    return {WaitPending(remaining()), _pendingFrame};
}

void LowLatencyVulkan::MarkNative(uint64_t handle, uint64_t frameId, LatencyMarker marker) noexcept {
    VkSetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, nullptr, frameId, static_cast<VkLatencyMarkerNV>(marker)};
    _device->Ftb.vkSetLatencyMarkerNV(_device->Device, std::bit_cast<VkSwapchainKHR>(handle), &info);
}

size_t LowLatencyVulkan::ReadTimings(uint64_t handle, std::span<LatencyTimingSample> out) noexcept {
    const auto chain = std::bit_cast<VkSwapchainKHR>(handle);
    VkGetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, nullptr, 0, nullptr};
    _device->Ftb.vkGetLatencyTimingsNV(_device->Device, chain, &info);
    if (!info.timingCount) return 0;

    // The driver writes oldest first. Read the full history before taking the newest samples.
    InlineVector<VkLatencyTimingsFrameReportNV, 64> reports;
    reports.reserve(info.timingCount);
    for (uint32_t i = 0; i < info.timingCount; ++i)
        reports.emplace_back().sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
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
