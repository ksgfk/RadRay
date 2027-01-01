#include "gpu_test_fixture.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <gtest/gtest.h>
#include <radray/logger.h>

#include <radray/platform.h>
#include <radray/gpu/bootstrap.h>
#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/factory.h>
#include <radray/nullable.h>
#include <radray/scope_guard.h>
#include <radray/types.h>

#if defined(RADRAY_ENABLE_VULKAN)
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <libloaderapi.h>
#include <windef.h>
#include <winuser.h>
#endif
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <volk.h>
#include <vulkan/vulkan_core.h>
#include "../src/vk/vulkan_wsi.h"
#include "../src/vk/low_latency_vulkan.h"

namespace radray::gpu {
namespace {

using CreateSurfaceFunction = VkResult (*)(VkInstance, std::span<const string>, const NativeSurfaceHandle&,
                                           Nullable<const VkAllocationCallbacks*>, VkSurfaceKHR*) noexcept;
static_assert(std::is_same_v<decltype(&vulkan::CreateVulkanSurface), CreateSurfaceFunction>);

TEST(VulkanSwapChainFormat, SemanticFormatsRequireTheMatchingChannelOrderAndColorSpace) {
    const VkSurfaceFormatKHR supported[]{
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT}};
    EXPECT_EQ(vulkan::SelectSwapChainFormat(SwapChainFormat::BT709_G22_8BIT, supported), TextureFormat::BGRA8_UNORM);
    EXPECT_EQ(vulkan::SelectSwapChainFormat(SwapChainFormat::BT709_G22_8BIT_SRGB, supported), TextureFormat::BGRA8_UNORM_SRGB);
    EXPECT_EQ(vulkan::SelectSwapChainFormat(SwapChainFormat::BT709_G22_10BIT, supported), TextureFormat::RGB10A2_UNORM);
    EXPECT_EQ(vulkan::SelectSwapChainFormat(SwapChainFormat::BT2020_G2084_10BIT, supported), TextureFormat::RGB10A2_UNORM);
    EXPECT_EQ(vulkan::SelectSwapChainFormat(SwapChainFormat::BT709_G10_16BIT, supported), TextureFormat::RGBA16_FLOAT);
    const VkSurfaceFormatKHR reversed[]{{VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    EXPECT_FALSE(vulkan::SelectSwapChainFormat(SwapChainFormat::BT709_G22_10BIT, reversed));
}

TEST(VulkanNativeLatency, SubmissionTagsSurviveValidationAndRequireRevisionThree) {
    std::optional<uint64_t> submitted;
    vulkan::InstanceVulkanImpl instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    auto device = make_shared<vulkan::DeviceVulkan>(&instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&submitted));
    device->OwnsNative = false;
    device->Vma = make_unique<vulkan::VMA>(VK_NULL_HANDLE);
    device->LowLatency = true;
    device->LowLatencyRevision = 3;
    device->Ftb.vkQueueSubmit = +[](VkQueue q, uint32_t count, const VkSubmitInfo* submits, VkFence) {
        EXPECT_EQ(count, 1u);
        auto& id = *reinterpret_cast<std::optional<uint64_t>*>(q);
        id.reset();
        for (auto* item = static_cast<const VkBaseInStructure*>(submits->pNext); item; item = item->pNext) {
            if (item->sType == VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV)
                id = reinterpret_cast<const VkLatencySubmissionPresentIdNV*>(item)->presentID;
        }
        return VK_SUCCESS;
    };
    device->Queues[static_cast<size_t>(QueueType::Direct)].push_back(make_unique<vulkan::QueueVulkan>(
        device.get(), reinterpret_cast<VkQueue>(&submitted), vulkan::QueueIndexInFamily{}, QueueType::Direct, VK_QUEUE_GRAPHICS_BIT, VkExtent3D{1, 1, 1}, 0));
    uint32_t errors{};
    auto validated = detail::CreateValidationDevice(device, {.IsEnabled = true,
                                                             .LogCallback = [](LogLevel, std::string_view, void* count) { ++*static_cast<uint32_t*>(count); },
                                                             .LogUserData = &errors})
                         .Unwrap();
    auto queue = validated->GetCommandQueue(QueueType::Direct).Unwrap();
    auto extension = validated->GetExtension<VulkanExtension>().Unwrap();
    ASSERT_TRUE(queue->Submit({}));
    EXPECT_FALSE(submitted);
    ASSERT_TRUE(extension->Submit(queue, {}, {.LatencyFrameId = 73}));
    EXPECT_EQ(submitted, 73u);
    EXPECT_FALSE(extension->Submit(queue, {}, {.LatencyFrameId = 0}));
    EXPECT_EQ(errors, 1u);
    EXPECT_EQ(submitted, 73u);
    ASSERT_TRUE(extension->Submit(queue, {}, {.LatencyFrameId = 74}));
    EXPECT_EQ(submitted, 74u);
    ASSERT_TRUE(queue->Submit({}));
    EXPECT_EQ(submitted, 0u);
    ASSERT_TRUE(extension->Submit(queue, {}));
    EXPECT_FALSE(submitted);
    device->LowLatencyRevision = 2;
    ASSERT_TRUE(extension->Submit(queue, {}, {.LatencyFrameId = 75}));
    EXPECT_FALSE(submitted);
    device->LowLatencyRevision = 3;
    device->LowLatency = false;
    ASSERT_TRUE(extension->Submit(queue, {}, {.LatencyFrameId = 76}));
    EXPECT_FALSE(submitted);
}

TEST(VulkanNativeLatency, TimingsQueryReadsTheNewestReportsFromTheReturnedCount) {
    struct Probe {
        uint32_t Available{}, Written{}, Queries{}, Reads{};
    } probe;
    vulkan::InstanceVulkanImpl instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    vulkan::DeviceVulkan device{&instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&probe)};
    device.OwnsNative = false;
    device.Vma = make_unique<vulkan::VMA>(VK_NULL_HANDLE);
    device.Ftb.vkSetLatencySleepModeNV = +[](VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV*) { return VK_SUCCESS; };
    device.Ftb.vkGetLatencyTimingsNV = +[](VkDevice d, VkSwapchainKHR chain, VkGetLatencyMarkerInfoNV* info) {
        auto& state = *reinterpret_cast<Probe*>(d);
        EXPECT_EQ(std::bit_cast<uint64_t>(chain), 1u);
        EXPECT_EQ(info->sType, VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV);
        if (!info->pTimings) {
            ++state.Queries;
            info->timingCount = state.Available;
            return;
        }
        ++state.Reads;
        ASSERT_EQ(info->timingCount, state.Available);
        for (uint32_t i = 0; i < state.Written; ++i) {
            auto& report = info->pTimings[i];
            EXPECT_EQ(report.sType, VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV);
            EXPECT_EQ(report.pNext, nullptr);
            report.presentID = i + 1;
            report.gpuRenderEndTimeUs = 1000 + i;
        }
        info->timingCount = state.Written;
    };
    vulkan::LowLatencyVulkan latency{&device};
    ASSERT_TRUE(latency.Bind({&device, 1}));
    ASSERT_TRUE(latency.SetSleepMode({}));
    array<LatencyTimingSample, 3> out{};
    EXPECT_EQ(latency.GetTimings(out), 0u);
    EXPECT_EQ(probe.Queries, 1u);
    EXPECT_EQ(probe.Reads, 0u);
    probe.Available = 64;
    probe.Written = 2;
    ASSERT_EQ(latency.GetTimings(out), 2u);
    EXPECT_EQ(out[0].FrameId, 1u);
    EXPECT_EQ(out[1].FrameId, 2u);
    probe.Available = 130;
    probe.Written = 129;
    ASSERT_EQ(latency.GetTimings(out), 3u);
    EXPECT_EQ(out[0].FrameId, 127u);
    EXPECT_EQ(out[1].FrameId, 128u);
    EXPECT_EQ(out[2].FrameId, 129u);
    EXPECT_EQ(out[2].GpuRenderEndTimeUs, 1128u);
    EXPECT_EQ(probe.Queries, 3u);
    EXPECT_EQ(probe.Reads, 2u);
    EXPECT_TRUE(latency.Unbind());
}

TEST(VulkanNativeLatency, TimeoutDrainSwitchAndLoss) {
    struct Probe {
        VkResult Wait{VK_TIMEOUT};
        uint64_t Signals{}, Destroys{};
        bool DelayOnce{};
        vector<uint64_t> Budgets;
    } probe;
    vulkan::InstanceVulkanImpl instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    vulkan::DeviceVulkan device{&instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&probe)};
    device.OwnsNative = false;
    device.Vma = make_unique<vulkan::VMA>(VK_NULL_HANDLE);
    device.EnabledFeatures.Vulkan12.timelineSemaphore = VK_TRUE;
    device.Ftb.vkSetLatencySleepModeNV = +[](VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV*) { return VK_SUCCESS; };
    device.Ftb.vkCreateSemaphore = +[](VkDevice d, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
        *out = reinterpret_cast<VkSemaphore>(d);
        return VK_SUCCESS;
    };
    device.Ftb.vkLatencySleepNV = +[](VkDevice d, VkSwapchainKHR, const VkLatencySleepInfoNV* info) {
        EXPECT_EQ(info->value, ++reinterpret_cast<Probe*>(d)->Signals);
        return VK_SUCCESS;
    };
    device.Ftb.vkWaitSemaphores = +[](VkDevice d, const VkSemaphoreWaitInfo* info, uint64_t timeout) {
        auto& state = *reinterpret_cast<Probe*>(d);
        EXPECT_EQ(*info->pValues, state.Signals);
        state.Budgets.push_back(timeout);
        if (std::exchange(state.DelayOnce, false)) std::this_thread::sleep_for(std::chrono::milliseconds{2});
        return state.Wait;
    };
    device.Ftb.vkDestroySemaphore = +[](VkDevice d, VkSemaphore, const VkAllocationCallbacks*) { ++reinterpret_cast<Probe*>(d)->Destroys; };
    device.Ftb.vkDeviceWaitIdle = +[](VkDevice) { return VK_ERROR_DEVICE_LOST; };
    {
        vulkan::LowLatencyVulkan latency{&device};
        const NativeLatencySwapChain a{&device, 1}, b{&device, 2};
        EXPECT_FALSE(latency.Bind(NativeLatencySwapChain{&device}));
        ASSERT_TRUE(latency.Bind(a));
        EXPECT_EQ(latency.Sleep(10).Status, SwapChainResultCode::InvalidArgument);
        ASSERT_TRUE(latency.SetSleepMode({.Enabled = true}));
        EXPECT_EQ(latency.Sleep(10, 0).Status, SwapChainResultCode::NotReady);
        EXPECT_EQ(latency.Sleep(10, 1).Status, SwapChainResultCode::NotReady);
        EXPECT_EQ(probe.Signals, 1u);
        EXPECT_FALSE(latency.Unbind());
        EXPECT_TRUE(latency.Targets(a.Handle));
        EXPECT_EQ(probe.Destroys, 0u);
        probe.Wait = VK_SUCCESS;
        EXPECT_EQ(latency.Sleep(10).Status, SwapChainResultCode::Ok);
        EXPECT_EQ(probe.Signals, 1u);
        probe.Wait = VK_TIMEOUT;
        EXPECT_EQ(latency.Sleep(11, 0).Status, SwapChainResultCode::NotReady);
        const auto blocked = latency.Sleep(12, 0);
        EXPECT_EQ(blocked.Status, SwapChainResultCode::NotReady);
        EXPECT_EQ(blocked.PendingFrameId, 11u);
        EXPECT_EQ(probe.Budgets.back(), 0u);
        EXPECT_EQ(probe.Signals, 2u);
        probe.Wait = VK_SUCCESS;
        probe.DelayOnce = true;
        probe.Budgets.clear();
        const auto completed = latency.Sleep(12, 1000000000);
        EXPECT_EQ(completed.Status, SwapChainResultCode::Ok);
        EXPECT_EQ(completed.PendingFrameId, 0u);
        ASSERT_EQ(probe.Budgets.size(), 2u);
        EXPECT_LT(probe.Budgets[1], probe.Budgets[0]);
        EXPECT_EQ(probe.Signals, 3u);
        ASSERT_TRUE(latency.SetSleepMode({}));
        EXPECT_TRUE(latency.IsBound());
        EXPECT_EQ(latency.Sleep(13).Status, SwapChainResultCode::Ok);
        EXPECT_EQ(probe.Signals, 4u);
        ASSERT_TRUE(latency.Unbind());
        ASSERT_TRUE(latency.Bind(b));
        ASSERT_TRUE(latency.SetSleepMode({.Enabled = true}));
        probe.Wait = VK_ERROR_DEVICE_LOST;
        EXPECT_EQ(latency.Sleep(1).Status, SwapChainResultCode::DeviceLost);
        EXPECT_EQ(probe.Signals, 5u);
        EXPECT_TRUE(latency.Unbind());
        EXPECT_FALSE(latency.IsBound());
    }
    EXPECT_EQ(probe.Destroys, 1u);
}

TEST(VulkanDeviceLoss, FrozenTimelineAndSingleIdleBeforeNativeDestruction) {
    struct Probe {
        bool LoseCounter{};
        int QueueIdles{}, Idles{}, Signals{}, Semaphores{}, Devices{};
        int CounterReads{}, Waits{};
    };
    enum class LossAt { Submit, Drain, Counter };
    for (const LossAt lossAt : {LossAt::Submit, LossAt::Drain, LossAt::Counter}) {
        SCOPED_TRACE(static_cast<int>(lossAt));
        Probe probe{};
        vulkan::InstanceVulkanImpl instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
        {
            vulkan::DeviceVulkan device{&instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&probe)};
            device.Ftb.vkQueueWaitIdle = +[](VkQueue q) -> VkResult {
                ++reinterpret_cast<Probe*>(q)->QueueIdles;
                return VK_ERROR_DEVICE_LOST;
            };
            device.Ftb.vkDeviceWaitIdle = +[](VkDevice d) -> VkResult {
                ++reinterpret_cast<Probe*>(d)->Idles;
                return VK_ERROR_DEVICE_LOST;
            };
            device.Ftb.vkGetSemaphoreCounterValue = +[](VkDevice d, VkSemaphore, uint64_t* value) -> VkResult {
                auto& trace = *reinterpret_cast<Probe*>(d);
                ++trace.CounterReads;
                if (trace.LoseCounter) return VK_ERROR_DEVICE_LOST;
                *value = 7;
                return VK_SUCCESS;
            };
            device.Ftb.vkWaitSemaphores = +[](VkDevice d, const VkSemaphoreWaitInfo*, uint64_t) -> VkResult {
                ++reinterpret_cast<Probe*>(d)->Waits;
                return VK_TIMEOUT;
            };
            device.Ftb.vkQueueSubmit = +[](VkQueue q, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
                ++reinterpret_cast<Probe*>(q)->Signals;
                return VK_ERROR_DEVICE_LOST;
            };
            device.Ftb.vkDestroySemaphore = +[](VkDevice d, VkSemaphore, const VkAllocationCallbacks*) {
                auto& trace = *reinterpret_cast<Probe*>(d);
                EXPECT_EQ(trace.Idles, 1);
                ++trace.Semaphores;
            };
            device.Ftb.vkDestroyDevice = +[](VkDevice d, const VkAllocationCallbacks*) {
                auto& trace = *reinterpret_cast<Probe*>(d);
                EXPECT_EQ(trace.Idles, 1);
                ++trace.Devices;
            };
            vulkan::QueueVulkan queue{&device, reinterpret_cast<VkQueue>(&probe), {}, QueueType::Direct, VK_QUEUE_GRAPHICS_BIT, {1, 1, 1}, 0};
            vulkan::FenceVulkan fence{&device, make_unique<vulkan::TimelineSemaphoreVulkan>(&device, reinterpret_cast<VkSemaphore>(&probe))};
            EXPECT_EQ(fence.WaitForStatus(7, 0), FenceStatus::Completed);
            EXPECT_EQ(probe.CounterReads, 1);
            EXPECT_EQ(fence.WaitForStatus(8, 0), FenceStatus::NotReady);
            EXPECT_EQ(probe.Waits, 0);
            if (lossAt == LossAt::Counter) {
                probe.LoseCounter = true;
                EXPECT_FALSE(device.IsDeviceLost());
                EXPECT_EQ(fence.WaitForStatus(7, 0), FenceStatus::DeviceLost);
            } else if (lossAt == LossAt::Drain) {
                const auto result = device.WaitPresentationIdle(queue);
                EXPECT_EQ(result, VK_ERROR_DEVICE_LOST);
                EXPECT_TRUE(device.MarkDeviceLost(result, "presentation queue idle"));
                device.EnsureLostDeviceDrained();
            } else {
                FenceSignalDescriptor signal[]{{&fence, 8}};
                EXPECT_FALSE(queue.Submit({.SignalFences = signal}));
            }
            EXPECT_TRUE(device.IsDeviceLost());
            EXPECT_EQ(probe.QueueIdles, lossAt == LossAt::Drain ? 1 : 0);
            EXPECT_EQ(probe.Idles, lossAt == LossAt::Drain ? 1 : 0);
            EXPECT_EQ(fence.WaitForStatus(7, 0), FenceStatus::DeviceLost);
            probe.LoseCounter = true;
            EXPECT_EQ(fence.GetCompletedValue(), 7u);
            EXPECT_EQ(fence.WaitForStatus(8, 30'000'000'000), FenceStatus::DeviceLost);
            fence.Wait(8);
            EXPECT_FALSE(queue.Submit({}));
            queue.Wait();
            EXPECT_EQ(probe.Waits, 0);
            fence.Destroy();
            EXPECT_EQ(probe.Idles, 1);
        }
        EXPECT_EQ(probe.Signals, lossAt == LossAt::Submit ? 1 : 0);
        EXPECT_EQ(probe.Semaphores, 1);
        EXPECT_EQ(probe.Devices, 1);
    }
}

#if defined(RADRAY_PLATFORM_WINDOWS)
class VulkanSwapChainWindowTest : public test::GpuTest {
protected:
    void SetUp() override {
        auto dev = OpenDevice(GpuBackend::Vulkan, 1, false);
        if (!dev) return;
        _deviceRef = static_cast<vulkan::DeviceVulkan*>(dev.Get());
        _window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay Vulkan presentation test",
                                  WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ASSERT_TRUE(_window);
        ASSERT_TRUE(SetWindowPos(_window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSIZE | SWP_NOMOVE));
        _desc = {.PresentQueue = &test::DirectQueue(*_deviceRef), .Surface = {NativeSurfaceType::Win32, nullptr, _window}, .Width = 128, .Height = 96};
        _extension = _deviceRef->GetExtension<SwapChainExtension>();
        ASSERT_TRUE(_extension);
        _vulkan = _deviceRef->GetExtension<VulkanExtension>();
        ASSERT_TRUE(_vulkan);
    }
    void TearDown() override {
        if (_deviceRef && !_deviceRef->IsDeviceLost()) _desc.PresentQueue->Wait();
        _chain.reset();
        _releases.clear();
        _acquire.reset();
        if (_window) DestroyWindow(_window);
        GpuTest::TearDown();
    }
    void Create() {
        auto result = _extension->CreateSwapChain(_desc);
        ASSERT_EQ(result.Status, SwapChainResultCode::Ok) << result.NativeStatusCode;
        _chain = result.Value.Release();
        _acquire = _vulkan->CreateBinarySemaphore().Release();
        ASSERT_TRUE(_acquire);
        for (uint32_t i = 0; i < _chain->GetBackBufferCount(); ++i) {
            _releases.push_back(_vulkan->CreateBinarySemaphore().Release());
            ASSERT_TRUE(_releases.back());
        }
    }
    void SubmitImage(const SwapChainAcquireResult& image) {
        ASSERT_TRUE(image.BackBuffer);
        auto record = test::BeginRecording(*_deviceRef);
        test::Barrier(*record.Commands, {MakeTextureBarrier(image.BackBuffer.Get(), TextureSyncState::Undefined(), TextureSyncState::Present())});
        record.Commands->End();
        CommandBuffer* command = record.Commands.get();
        VulkanBinarySemaphoreWaitDescriptor wait{_acquire.get(), PipelineStage::BottomOfPipe};
        VulkanBinarySemaphore* signal = _releases[image.BackBufferIndex].get();
        ASSERT_TRUE(_vulkan->Submit(_desc.PresentQueue, {.CmdBuffers = {&command, 1}},
                                    {.WaitSemaphores = {&wait, 1}, .SignalSemaphores = {&signal, 1}}));
        _desc.PresentQueue->Wait();
        record.Allocator->Reset();
    }
    vulkan::DeviceVulkan* _deviceRef{};
    HWND _window{};
    SwapChainDescriptor _desc;
    Nullable<SwapChainExtension*> _extension;
    Nullable<VulkanExtension*> _vulkan;
    unique_ptr<VulkanBinarySemaphore> _acquire;
    vector<unique_ptr<VulkanBinarySemaphore>> _releases;
    unique_ptr<SwapChain> _chain;
};

TEST_F(VulkanSwapChainWindowTest, PresentIdVersionRespectsLatencyRevisionAndWaitFallback) {
    ASSERT_NO_FATAL_FAILURE(Create());
    if (!vkGetPhysicalDeviceSurfaceCapabilities2KHR) GTEST_SKIP() << "Surface capabilities2 unavailable";
    const auto original = vkGetPhysicalDeviceSurfaceCapabilities2KHR;
    auto restore = MakeScopeGuard([&] { vkGetPhysicalDeviceSurfaceCapabilities2KHR = original; });
    vkGetPhysicalDeviceSurfaceCapabilities2KHR = +[](VkPhysicalDevice physical, const VkPhysicalDeviceSurfaceInfo2KHR* surface, VkSurfaceCapabilities2KHR* caps) {
        for (auto* p = static_cast<VkBaseOutStructure*>(caps->pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR)
                reinterpret_cast<VkSurfaceCapabilitiesPresentId2KHR*>(p)->presentId2Supported = VK_TRUE;
            if (p->sType == VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR)
                reinterpret_cast<VkSurfaceCapabilitiesPresentWait2KHR*>(p)->presentWait2Supported = VK_TRUE;
            if (p->sType == VK_STRUCTURE_TYPE_LATENCY_SURFACE_CAPABILITIES_NV) {
                auto& latency = *reinterpret_cast<VkLatencySurfaceCapabilitiesNV*>(p);
                latency.presentModeCount = 1;
                latency.pPresentModes[0] = VK_PRESENT_MODE_FIFO_KHR;
            }
        }
        return vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface->surface, &caps->surfaceCapabilities);
    };
    auto& device = *_deviceRef;
    device.LowLatency = device.PresentId = device.PresentId2 = true;
    device.PresentWait = device.PresentWait2 = true;
    device.LowLatencyRevision = 2;
    _desc.Vsync = true;
    _desc.Vulkan = VulkanSwapChainDescriptor{.EnableLowLatency = true};
    vulkan::SwapChainConfigVulkan config{};
    const auto resolve = [&] {
        vulkan::SwapChainImageCountRangeVulkan counts{};
        VkPresentModeKHR mode{};
        return static_cast<vulkan::SwapChainVulkan&>(*_chain).Resolve(_desc, config, mode, counts, nullptr);
    };
    ASSERT_EQ(resolve(), VK_SUCCESS);
    EXPECT_FALSE(config.Id2);
    EXPECT_FALSE(config.Wait2);
    _desc.Vulkan->EnableLowLatency = false;
    ASSERT_EQ(resolve(), VK_SUCCESS);
    EXPECT_TRUE(config.Id2);
    EXPECT_TRUE(config.Wait2);
    _desc.Vulkan->EnableLowLatency = true;
    device.LowLatencyRevision = 3;
    ASSERT_EQ(resolve(), VK_SUCCESS);
    EXPECT_TRUE(config.Id2);
    EXPECT_TRUE(config.Wait2);
    device.PresentWait2 = false;
    ASSERT_EQ(resolve(), VK_SUCCESS);
    EXPECT_FALSE(config.Id2);
    EXPECT_FALSE(config.Wait2);
    device.PresentWait = device.PresentId = false;
    ASSERT_EQ(resolve(), VK_SUCCESS);
    EXPECT_TRUE(config.Id2);
    EXPECT_FALSE(config.Wait2);
    device.LowLatencyRevision = 2;
    EXPECT_EQ(resolve(), VK_ERROR_FEATURE_NOT_PRESENT);
}

TEST_F(VulkanSwapChainWindowTest, LatencyTargetMustBeUnboundBeforeSwapChainRetirement) {
    auto latency = _deviceRef->GetExtension<LowLatencyExtension>();
    if (!latency) GTEST_SKIP() << "VK_NV_low_latency2 unavailable";
    _desc.Vulkan = VulkanSwapChainDescriptor{.EnableLowLatency = true};
    auto created = _extension->CreateSwapChain(_desc);
    if (created.Status == SwapChainResultCode::Unsupported) GTEST_SKIP() << "Surface does not support latency mode";
    ASSERT_TRUE(created.Value);
    _chain = created.Value.Release();
    auto cleanup = MakeScopeGuard([&] {
        if (latency->IsBound()) EXPECT_TRUE(latency->Unbind());
    });
    const auto handle = std::bit_cast<uint64_t>(static_cast<vulkan::SwapChainVulkan*>(_chain.get())->Chain);
    const NativeLatencySwapChain external{_deviceRef, handle};
    ASSERT_TRUE(latency->Bind(_chain.get()));
    ASSERT_TRUE(latency->SetSleepMode({}));
    _desc.Vulkan->OldSwapChain = _chain.get();
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::InvalidArgument);
    ASSERT_TRUE(latency->Unbind());
    ASSERT_TRUE(latency->Bind(external));
    ASSERT_TRUE(latency->SetSleepMode({}));
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::InvalidArgument);
    ASSERT_TRUE(latency->Unbind());
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::Ok);
    EXPECT_FALSE(latency->Bind(_chain.get()));
}

TEST_F(VulkanSwapChainWindowTest, FailedCreationLatchesOnlyDeviceLoss) {
    auto validated = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {});
    ASSERT_TRUE(validated);
    const auto wrapped = validated->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(wrapped);
    EXPECT_NE(wrapped.Get(), _extension.Get());
    const auto tiled = validated->GetExtension<TiledPassExtension>();
    ASSERT_TRUE(tiled);
    auto& create = _deviceRef->Ftb.vkCreateSwapchainKHR;
    const auto original = create;
    auto restore = MakeScopeGuard([&] { create = original; });
    create = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::Error);
    ASSERT_FALSE(_deviceRef->IsDeviceLost());
    EXPECT_EQ(_deviceRef->GetExtension<SwapChainExtension>().Get(), _extension.Get());
    EXPECT_EQ(validated->GetExtension<SwapChainExtension>().Get(), wrapped.Get());
    create = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_DEVICE_LOST; };
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::DeviceLost);
    EXPECT_TRUE(_deviceRef->IsDeviceLost());
    EXPECT_FALSE(_deviceRef->GetExtension<SwapChainExtension>());
    EXPECT_FALSE(validated->GetExtension<SwapChainExtension>());
    EXPECT_FALSE(_deviceRef->GetExtension<VulkanExtension>());
    EXPECT_FALSE(validated->GetExtension<VulkanExtension>());
    EXPECT_FALSE(_deviceRef->GetExtension<TiledPassExtension>());
    EXPECT_FALSE(validated->GetExtension<TiledPassExtension>());
    EXPECT_FALSE(tiled->CreateTiledPassLayout({.Stages = {{}}, .Mode = TiledPassMode::ForceMultiPassLowering}));
    EXPECT_FALSE(_vulkan->PrepareRenderPass({}));
    EXPECT_FALSE(_vulkan->CreateBinarySemaphore());
    EXPECT_FALSE(_vulkan->Submit(_desc.PresentQueue, {}));
}

TEST_F(VulkanSwapChainWindowTest, FailedCreationDiscardsTheOutputHandle) {
    auto& dispatch = _deviceRef->Ftb;
    const auto create = dispatch.vkCreateSwapchainKHR;
    const auto destroy = dispatch.vkDestroySwapchainKHR;
    auto restore = MakeScopeGuard([&] { dispatch.vkCreateSwapchainKHR = create; dispatch.vkDestroySwapchainKHR = destroy; });
    dispatch.vkCreateSwapchainKHR = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* out) {
        *out = reinterpret_cast<VkSwapchainKHR>(uintptr_t{1});
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    dispatch.vkDestroySwapchainKHR = +[](VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*) {
        ADD_FAILURE() << "failed creation transferred no swapchain to the caller";
    };
    const auto result = _extension->CreateSwapChain(_desc);
    EXPECT_EQ(result.NativeStatusCode, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    EXPECT_FALSE(result.Value);
}

TEST_F(VulkanSwapChainWindowTest, FailedCompatibilityQueryIgnoresTheReturnedCount) {
    ASSERT_NO_FATAL_FAILURE(Create());
    if (!vkGetPhysicalDeviceSurfaceCapabilities2KHR) GTEST_SKIP() << "Surface capabilities2 unavailable";
    const auto original = vkGetPhysicalDeviceSurfaceCapabilities2KHR;
    const auto maintenance = _deviceRef->SwapChainMaintenance;
    auto restore = MakeScopeGuard([&] { vkGetPhysicalDeviceSurfaceCapabilities2KHR = original;
        _deviceRef->SwapChainMaintenance = maintenance; });
    _deviceRef->SwapChainMaintenance = true;
    vkGetPhysicalDeviceSurfaceCapabilities2KHR = +[](VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR*, VkSurfaceCapabilities2KHR* caps) {
        for (auto* p = static_cast<VkBaseOutStructure*>(caps->pNext); p; p = p->pNext) {
            if (p->sType != VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT) continue;
            auto& list = *reinterpret_cast<VkSurfacePresentModeCompatibilityEXT*>(p);
            list.presentModeCount = list.pPresentModes ? 7 : 2;
            return list.pPresentModes ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
        }
        return VK_ERROR_FEATURE_NOT_PRESENT;
    };
    vector<VkPresentModeKHR> modes;
    vulkan::SwapChainConfigVulkan config{};
    vulkan::SwapChainImageCountRangeVulkan counts{};
    VkPresentModeKHR mode{};
    const auto& chain = static_cast<vulkan::SwapChainVulkan&>(*_chain);
    EXPECT_EQ(chain.Resolve(_desc, config, mode, counts, &modes), VK_ERROR_SURFACE_LOST_KHR);
    EXPECT_TRUE(modes.empty());
}

TEST_F(VulkanSwapChainWindowTest, SuboptimalAcquisitionDeliversAnImageThatCanBePresented) {
    ASSERT_NO_FATAL_FAILURE(Create());
    auto& acquire = _deviceRef->Ftb.vkAcquireNextImageKHR;
    const auto original = acquire;
    auto restore = MakeScopeGuard([&] { acquire = original; });
    acquire = +[](VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
        const auto realAcquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(device, "vkAcquireNextImageKHR"));
        const auto result = realAcquire(device, chain, timeout, sem, fence, index);
        return result == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : result;
    };
    const auto image = _chain->Acquire({2000, _acquire.get()});
    ASSERT_EQ(image.Status, SwapChainResultCode::Suboptimal);
    ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
    const auto result = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
    EXPECT_TRUE(result.Status == SwapChainResultCode::Ok || result.Status == SwapChainResultCode::Suboptimal);
}

TEST_F(VulkanSwapChainWindowTest, PresentOutOfMemoryPreservesTheImageForClose) {
    const bool supported = _deviceRef->SwapChainMaintenance;
    auto& present = _deviceRef->Ftb.vkQueuePresentKHR;
    const auto original = present;
    auto restore = MakeScopeGuard([&] { present = original;
        _deviceRef->SwapChainMaintenance = supported; });
    for (const bool maintenance : {false, true}) {
        if (maintenance && !supported) continue;
        SCOPED_TRACE(maintenance);
        _deviceRef->SwapChainMaintenance = maintenance;
        ASSERT_NO_FATAL_FAILURE(Create());
        const auto image = _chain->Acquire({2000, _acquire.get()});
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        present = +[](VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
        auto result = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
        EXPECT_EQ(result.Status, SwapChainResultCode::Error);
        EXPECT_EQ(result.NativeStatusCode, VK_ERROR_OUT_OF_HOST_MEMORY);
        EXPECT_FALSE(_deviceRef->IsDeviceLost());
        present = original;
        const auto retried = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
        EXPECT_TRUE(retried.Status == SwapChainResultCode::Ok || retried.Status == SwapChainResultCode::Suboptimal);
        _desc.PresentQueue->Wait();
        _chain.reset();
        _releases.clear();
        present = original;
    }
}

TEST_F(VulkanSwapChainWindowTest, FailedReplacementRetiresOldChainEvenWhenCreationFails) {
    ASSERT_NO_FATAL_FAILURE(Create());
    EXPECT_FALSE(_chain->GetCurrentBackBuffer());
    const auto first = _chain->Acquire({2000, _acquire.get()});
    ASSERT_TRUE(first.BackBuffer);
    ASSERT_EQ(_chain->GetCurrentBackBuffer().Get(), first.BackBuffer.Get());
    auto* image = first.BackBuffer.Get();
    ASSERT_NO_FATAL_FAILURE(SubmitImage(first));
    const auto presented = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[first.BackBufferIndex].get()}});
    _desc.PresentQueue->Wait();
    ASSERT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
    EXPECT_FALSE(_chain->GetCurrentBackBuffer());
    ASSERT_TRUE(image->IsValid());
    auto& create = _deviceRef->Ftb.vkCreateSwapchainKHR;
    const auto original = create;
    auto restore = MakeScopeGuard([&] { create = original; });
    create = +[](VkDevice, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks*, VkSwapchainKHR*) {
        EXPECT_NE(info->oldSwapchain, VK_NULL_HANDLE);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    _desc.Vulkan = VulkanSwapChainDescriptor{.OldSwapChain = _chain.get()};
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::Error);
    EXPECT_FALSE(_chain->GetCurrentBackBuffer());
    EXPECT_FALSE(image->IsValid());
    EXPECT_EQ(_chain->Acquire({0, _acquire.get()}).Status, SwapChainResultCode::OutOfDate);
    EXPECT_TRUE(static_cast<vulkan::SwapChainVulkan*>(_chain.get())->IsRetired());
}

TEST_F(VulkanSwapChainWindowTest, RetiredChainKeepsOnlyItsAcquiredImageUntilPresent) {
    ASSERT_NO_FATAL_FAILURE(Create());
    EXPECT_FALSE(_chain->GetCurrentBackBuffer());
    const auto image = _chain->Acquire({2000, _acquire.get()});
    ASSERT_TRUE(image.BackBuffer);
    EXPECT_EQ(_chain->GetCurrentBackBuffer().Get(), image.BackBuffer.Get());
    ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
    _desc.Vulkan = VulkanSwapChainDescriptor{.OldSwapChain = _chain.get()};
    const auto replacement = _extension->CreateSwapChain(_desc);
    ASSERT_EQ(replacement.Status, SwapChainResultCode::Ok);
    EXPECT_EQ(_chain->GetCurrentBackBuffer().Get(), image.BackBuffer.Get());
    EXPECT_TRUE(image.BackBuffer->IsValid());
    const auto result = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
    _desc.PresentQueue->Wait();
    ASSERT_TRUE(result.Status == SwapChainResultCode::Ok || result.Status == SwapChainResultCode::Suboptimal || result.Status == SwapChainResultCode::OutOfDate);
    EXPECT_FALSE(_chain->GetCurrentBackBuffer());
    EXPECT_FALSE(image.BackBuffer->IsValid());
}

TEST_F(VulkanSwapChainWindowTest, ValidatedReplacementPreservesViewsOnRejectionAndInvalidatesCachedImagesOnRetirement) {
    auto device = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {}).Unwrap();
    auto ext = device->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(ext);
    auto desc = _desc;
    desc.PresentQueue = &test::DirectQueue(*device);
    auto old = ext->CreateSwapChain(desc).Value.Release();
    ASSERT_TRUE(old);
    auto vk = device->GetExtension<VulkanExtension>();
    ASSERT_TRUE(vk);
    auto acquire = vk->CreateBinarySemaphore().Release();
    auto release = vk->CreateBinarySemaphore().Release();
    ASSERT_TRUE(acquire && release);
    const auto acquired = old->Acquire({2000, acquire.get()});
    ASSERT_TRUE(acquired.Status == SwapChainResultCode::Ok || acquired.Status == SwapChainResultCode::Suboptimal);
    auto image = old->GetCurrentBackBuffer();
    ASSERT_EQ(image.Get(), acquired.BackBuffer.Get());
    ASSERT_TRUE(image);
    auto view = device->CreateTextureView({.Target = image.Get(), .Dim = TextureDimension::Dim2D, .Format = image->GetDesc().Format,
                                          .Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::RenderTarget}).Release();
    ASSERT_TRUE(view);
    desc.Vulkan = VulkanSwapChainDescriptor{.OldSwapChain = old.get()};
    ASSERT_EQ(ext->CreateSwapChain(desc).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(old->GetCurrentBackBuffer().Get(), image.Get());
    EXPECT_TRUE(view->IsValid());
    {
        auto record = test::BeginRecording(*device);
        test::Barrier(*record.Commands, {MakeTextureBarrier(image.Get(), TextureSyncState::Undefined(), TextureSyncState::Present())});
        record.Commands->End();
        CommandBuffer* cmd = record.Commands.get();
        VulkanBinarySemaphoreWaitDescriptor wait{acquire.get(), PipelineStage::BottomOfPipe};
        VulkanBinarySemaphore* signal = release.get();
        ASSERT_TRUE(vk->Submit(desc.PresentQueue, {.CmdBuffers = {&cmd, 1}},
                               {.WaitSemaphores = {&wait, 1}, .SignalSemaphores = {&signal, 1}}));
        const auto presented = old->Present({.Vulkan = VulkanPresentOptions{signal}});
        ASSERT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
        desc.PresentQueue->Wait();
        record.Allocator->Reset();
    }
    EXPECT_FALSE(old->GetCurrentBackBuffer());
    ASSERT_EQ(ext->CreateSwapChain(desc).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_TRUE(view->IsValid());
    view.reset();
    auto recording = test::BeginRecording(*device);
    test::Barrier(*recording.Commands, {MakeTextureBarrier(image.Get(), TextureSyncState::Undefined(), TextureSyncState::Present())});
    recording.Commands->End();
    auto replacement = ext->CreateSwapChain(desc);
    ASSERT_EQ(replacement.Status, SwapChainResultCode::Ok);
    EXPECT_EQ(ext->CreateSwapChain(desc).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_FALSE(old->GetCurrentBackBuffer());
    EXPECT_FALSE(image->IsValid());
    auto& submit = _deviceRef->Ftb.vkQueueSubmit;
    const auto original = submit;
    auto restore = MakeScopeGuard([&] { submit = original; });
    submit = +[](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) {
        ADD_FAILURE() << "retired back buffer reached the native queue";
        return VK_SUCCESS;
    };
    CommandBuffer* command = recording.Commands.get();
    EXPECT_FALSE(desc.PresentQueue->Submit({.CmdBuffers = {&command, 1}}));
}

TEST_F(VulkanSwapChainWindowTest, ExplicitOneToOneRequiresSurfaceScaling) {
    const auto supported = _deviceRef->SwapChainMaintenance;
    auto restore = MakeScopeGuard([&] { _deviceRef->SwapChainMaintenance = supported; });
    _deviceRef->SwapChainMaintenance = false;
    _desc.Vulkan = VulkanSwapChainDescriptor{.Scaling = SwapChainScaling::OneToOne};
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::Unsupported);
    _desc.Vulkan->Scaling = SwapChainScaling::Stretch;
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::Ok);
}

TEST_F(VulkanSwapChainWindowTest, ImageFormatLimitsAreCheckedBeforeRetiringTheOldChain) {
    ASSERT_NO_FATAL_FAILURE(Create());
    const auto original = vkGetPhysicalDeviceImageFormatProperties;
    auto restore = MakeScopeGuard([&] { vkGetPhysicalDeviceImageFormatProperties = original; });
    vkGetPhysicalDeviceImageFormatProperties = +[](VkPhysicalDevice, VkFormat, VkImageType, VkImageTiling, VkImageUsageFlags, VkImageCreateFlags, VkImageFormatProperties* out) {
        *out = {{1, 1, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, 8};
        return VK_SUCCESS;
    };
    _desc.Vulkan = VulkanSwapChainDescriptor{.OldSwapChain = _chain.get()};
    const auto result = _extension->CreateSwapChain(_desc);
    EXPECT_EQ(result.Status, SwapChainResultCode::Unsupported);
    EXPECT_FALSE(result.Value);
    const auto image = _chain->Acquire({2000, _acquire.get()});
    ASSERT_TRUE(image.Status == SwapChainResultCode::Ok || image.Status == SwapChainResultCode::Suboptimal);
    ASSERT_EQ(_chain->GetCurrentBackBuffer().Get(), image.BackBuffer.Get());
    ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
    const auto presented = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
    _desc.PresentQueue->Wait();
    ASSERT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
}

TEST_F(VulkanSwapChainWindowTest, OptionalCopyUsageFallsBackToSupportedImageParameters) {
    const auto original = vkGetPhysicalDeviceImageFormatProperties;
    auto restore = MakeScopeGuard([&] { vkGetPhysicalDeviceImageFormatProperties = original; });
    vkGetPhysicalDeviceImageFormatProperties = +[](VkPhysicalDevice, VkFormat, VkImageType type, VkImageTiling tiling,
                                                   VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties* out) {
        EXPECT_EQ(type, VK_IMAGE_TYPE_2D);
        EXPECT_EQ(tiling, VK_IMAGE_TILING_OPTIMAL);
        EXPECT_EQ(flags, 0u);
        if (usage != VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        *out = {{4096, 4096, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, 128u << 20};
        return VK_SUCCESS;
    };
    ASSERT_NO_FATAL_FAILURE(Create());
    const auto image = _chain->Acquire({2000, _acquire.get()});
    ASSERT_TRUE(image.Status == SwapChainResultCode::Ok || image.Status == SwapChainResultCode::Suboptimal);
    ASSERT_EQ(_chain->GetCurrentBackBuffer().Get(), image.BackBuffer.Get());
    EXPECT_EQ(image.BackBuffer->GetDesc().Usage, TextureUse::RenderTarget);
    ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
    const auto presented = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
    _desc.PresentQueue->Wait();
    ASSERT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
}

TEST_F(VulkanSwapChainWindowTest, ValidationChecksOptionsSemaphoresAndActualImageState) {
    uint32_t errors = 0;
    auto device = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {.IsEnabled = true,
                                                                                  .LogCallback = [](LogLevel, std::string_view, void* count) { ++*static_cast<uint32_t*>(count); },
                                                                                  .LogUserData = &errors})
                      .Unwrap();
    const auto ext = device->GetExtension<SwapChainExtension>();
    const auto vk = device->GetExtension<VulkanExtension>();
    ASSERT_TRUE(ext && vk);
    auto desc = _desc;
    desc.PresentQueue = &test::DirectQueue(*device);
    desc.HdrMetadata = HdrMetadataDescriptor{.MaxContentLightLevel = -1};
    EXPECT_EQ(ext->CreateSwapChain(desc).Status, SwapChainResultCode::InvalidArgument);
    desc.HdrMetadata.reset();
    auto chain = ext->CreateSwapChain(desc).Value.Release();
    ASSERT_TRUE(chain);
    auto acquire = vk->CreateBinarySemaphore().Unwrap();
    auto release = vk->CreateBinarySemaphore().Unwrap();
    auto deleted = vk->CreateBinarySemaphore().Unwrap();
    deleted->Destroy();
    const auto raw = static_cast<VulkanBinarySemaphore*>(detail::UnwrapValidationObject(acquire.get()).Get());
    ASSERT_NE(raw, acquire.get());
    EXPECT_EQ(chain->Acquire({}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Acquire({0, raw}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Acquire({0, deleted.get()}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Present({}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(errors, 5u);
    const auto image = chain->Acquire({2000, acquire.get()});
    ASSERT_TRUE(image.BackBuffer);
    EXPECT_EQ(chain->Acquire({0, acquire.get()}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Present({.D3D12 = D3D12PresentOptions{}}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Present({.Vulkan = VulkanPresentOptions{deleted.get()}}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(chain->Present({.Vulkan = VulkanPresentOptions{raw}}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(errors, 9u);
    auto recording = test::BeginRecording(*device);
    test::Barrier(*recording.Commands, {MakeTextureBarrier(image.BackBuffer.Get(), TextureSyncState::Undefined(), TextureSyncState::Present())});
    recording.Commands->End();
    CommandBuffer* cmd = recording.Commands.get();
    const VulkanBinarySemaphoreWaitDescriptor wait{acquire.get(), PipelineStage::BottomOfPipe};
    VulkanBinarySemaphore* signal = release.get();
    ASSERT_TRUE(vk->Submit(desc.PresentQueue, {.CmdBuffers = {&cmd, 1}}, {.WaitSemaphores = {&wait, 1}, .SignalSemaphores = {&signal, 1}}));

    // SurfacePresenter presents with a native fence and bypasses SwapChainValidation.
    auto* native = static_cast<vulkan::SwapChainVulkan*>(detail::UnwrapValidationObject(chain.get()).Get());
    auto* semaphore = static_cast<vulkan::VulkanBinarySemaphoreVulkan*>(detail::UnwrapValidationObject(signal).Get());
    const auto presented = native->PresentNative(semaphore, 0, VK_NULL_HANDLE);
    desc.PresentQueue->Wait();
    EXPECT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
    EXPECT_EQ(chain->Present({}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(errors, 10u);
}

TEST_F(VulkanSwapChainWindowTest, ValidatedPresentIdsAdvanceOnlyOnQueuedPresents) {
    uint32_t errors = 0;
    auto device = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {.IsEnabled = true,
                                                                                  .LogCallback = [](LogLevel, std::string_view, void* count) { ++*static_cast<uint32_t*>(count); },
                                                                                  .LogUserData = &errors})
                      .Unwrap();
    auto desc = _desc;
    desc.PresentQueue = &test::DirectQueue(*device);
    auto chain = device->GetExtension<SwapChainExtension>()->CreateSwapChain(desc).Value.Release();
    ASSERT_TRUE(chain);
    auto binary = device->GetExtension<VulkanExtension>()->CreateBinarySemaphore().Unwrap();

    // Test the RHI state machine independently of the surface's present-ID support.
    auto& ftb = _deviceRef->Ftb;
    const auto acquire = ftb.vkAcquireNextImageKHR;
    const auto present = ftb.vkQueuePresentKHR;
    const auto presentId = _deviceRef->PresentId;
    auto restore = MakeScopeGuard([&] {
        ftb.vkAcquireNextImageKHR = acquire;
        ftb.vkQueuePresentKHR = present;
        _deviceRef->PresentId = presentId;
    });
    _deviceRef->PresentId = true;
    ftb.vkAcquireNextImageKHR = +[](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t* index) {
        *index = 0;
        return VK_SUCCESS;
    };
    ftb.vkQueuePresentKHR = +[](VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    const auto send = [&](uint64_t id) {
        return chain->Present({.Vulkan = VulkanPresentOptions{.PresentId = id}}).Status;
    };
    ASSERT_TRUE(chain->Acquire({0, binary.get()}).BackBuffer);
    EXPECT_EQ(send(9), SwapChainResultCode::Error);
    ftb.vkQueuePresentKHR = +[](VkQueue, const VkPresentInfoKHR*) { return VK_SUCCESS; };
    EXPECT_EQ(send(9), SwapChainResultCode::Ok);
    ASSERT_TRUE(chain->Acquire({0, binary.get()}).BackBuffer);
    EXPECT_EQ(send(9), SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(send(8), SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(send(10), SwapChainResultCode::Ok);
    EXPECT_EQ(errors, 2u);
}

TEST_F(VulkanSwapChainWindowTest, RawTearingPolicySelectsSupportedNonFifoModes) {
    const auto& instance = *_deviceRef->Instance;
    VkSurfaceKHR surface{};
    ASSERT_EQ(vulkan::CreateVulkanSurface(instance.Instance, instance.Exts, _desc.Surface, _deviceRef->GetAllocationCallbacks(), &surface), VK_SUCCESS);
    vector<VkPresentModeKHR> supported;
    const auto queried = vulkan::EnumerateVectorFromVkFunc(supported, vkGetPhysicalDeviceSurfacePresentModesKHR, _deviceRef->PhysicalDevice, surface);
    vkDestroySurfaceKHR(instance.Instance, surface, _deviceRef->GetAllocationCallbacks());
    ASSERT_EQ(queried, VK_SUCCESS);
    const auto checkedCreate = []<VkPresentModeKHR Mode>() -> PFN_vkCreateSwapchainKHR {
        return +[](VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* chain) {
            EXPECT_EQ(info->presentMode, Mode);
            const auto create = reinterpret_cast<PFN_vkCreateSwapchainKHR>(vkGetDeviceProcAddr(device, "vkCreateSwapchainKHR"));
            return create(device, info, allocator, chain);
        };
    };
    auto& api = _deviceRef->Ftb;
    const auto original = api;
    auto restore = MakeScopeGuard([&] { api = original; });
    bool exercised = false;
    for (const auto mode : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
        if (std::ranges::find(supported, mode) == supported.end()) continue;
        exercised = true;
        _desc.Vsync = false;
        _desc.Vulkan = VulkanSwapChainDescriptor{.AllowTearing = mode == VK_PRESENT_MODE_IMMEDIATE_KHR};
        api.vkCreateSwapchainKHR = mode == VK_PRESENT_MODE_MAILBOX_KHR ? checkedCreate.operator()<VK_PRESENT_MODE_MAILBOX_KHR>()
                                                                       : checkedCreate.operator()<VK_PRESENT_MODE_IMMEDIATE_KHR>();
        ASSERT_NO_FATAL_FAILURE(Create());
        const auto image = _chain->Acquire({2000, _acquire.get()});
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        const auto result = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[image.BackBufferIndex].get()}});
        ASSERT_TRUE(result.Status == SwapChainResultCode::Ok || result.Status == SwapChainResultCode::Suboptimal);
        _desc.PresentQueue->Wait();
        _chain.reset();
        _releases.clear();
    }
    if (!exercised) GTEST_SKIP() << "Surface supports only FIFO";
}

TEST_F(VulkanSwapChainWindowTest, FamilySelectedForTheSurfaceCanActuallyPresent) {
    const auto devices = _deviceRef->Instance->GetPhysicalDevices();
    const auto it = std::ranges::find_if(devices, [&](const auto& info) {
        return _deviceRef->Instance->GetPhysicalDeviceHandle(info.Index) == _deviceRef->PhysicalDevice;
    });
    ASSERT_NE(it, devices.end());
    const auto family = FindVulkanPresentQueueFamily(*_deviceRef->Instance, it->Index, _desc.Surface);
    ASSERT_TRUE(family);
    EXPECT_TRUE(IsVulkanSurfaceSupported(*_deviceRef->Instance, it->Index, *family, _desc.Surface));
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Direct, 1, family}};
    auto selected = vulkan::CreateDeviceVulkan({.PhysicalDeviceIndex = it->Index, .Queues = queues});
    ASSERT_TRUE(selected);
    auto queue = selected->GetCommandQueue(QueueType::Direct, 0);
    ASSERT_TRUE(queue);
    EXPECT_EQ(static_cast<vulkan::QueueVulkan*>(queue.Get())->Family.Family, *family);
    auto extension = selected->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(extension);
    EXPECT_TRUE(extension->QuerySurfaceSupport(queue.Get(), _desc.Surface).CanPresent);
}

TEST_F(VulkanSwapChainWindowTest, ValidatedComputeQueueCanCreateAChainOnASupportedSurface) {
    const auto devices = _deviceRef->Instance->GetPhysicalDevices();
    const auto physical = std::ranges::find_if(devices, [&](const auto& info) {
        return _deviceRef->Instance->GetPhysicalDeviceHandle(info.Index) == _deviceRef->PhysicalDevice;
    });
    ASSERT_NE(physical, devices.end());
    const auto family = FindVulkanPresentQueueFamily(*_deviceRef->Instance, physical->Index, _desc.Surface, QueueType::Compute);
    if (!family) GTEST_SKIP() << "No compute queue family can present to the surface";
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Compute, 1, family}};
    auto native = vulkan::CreateDeviceVulkan({.PhysicalDeviceIndex = physical->Index, .Queues = queues});
    ASSERT_TRUE(native);
    auto device = detail::CreateValidationDevice(native.Release(), {}).Unwrap();
    auto queue = device->GetCommandQueue(QueueType::Compute, 0);
    ASSERT_TRUE(queue);
    auto ext = device->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(ext);
    ASSERT_TRUE(ext->QuerySurfaceSupport(queue.Get(), _desc.Surface).CanPresent);
    auto desc = _desc;
    desc.PresentQueue = queue.Get();
    EXPECT_EQ(ext->CreateSwapChain(desc).Status, SwapChainResultCode::Ok);
}
#endif

}  // namespace
}  // namespace radray::gpu
#endif
