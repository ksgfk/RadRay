#include "gpu_test_fixture.h"

#include <algorithm>

#include <radray/platform.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/factory.h>
#include <radray/scope_guard.h>

#if defined(RADRAY_ENABLE_VULKAN)
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include "../src/vk/swap_chain_vulkan.h"
#if defined(RADRAY_PLATFORM_WINDOWS)
#include "../src/rhi_validation.h"
#include <radray/platform/win32_headers.h>
#endif

namespace radray::gpu {
namespace {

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
            device._ftb.vkQueueWaitIdle = +[](VkQueue q) -> VkResult {
                ++reinterpret_cast<Probe*>(q)->QueueIdles;
                return VK_ERROR_DEVICE_LOST;
            };
            device._ftb.vkDeviceWaitIdle = +[](VkDevice d) -> VkResult {
                ++reinterpret_cast<Probe*>(d)->Idles;
                return VK_ERROR_DEVICE_LOST;
            };
            device._ftb.vkGetSemaphoreCounterValue = +[](VkDevice d, VkSemaphore, uint64_t* value) -> VkResult {
                auto& trace = *reinterpret_cast<Probe*>(d);
                ++trace.CounterReads;
                if (trace.LoseCounter) return VK_ERROR_DEVICE_LOST;
                *value = 7;
                return VK_SUCCESS;
            };
            device._ftb.vkWaitSemaphores = +[](VkDevice d, const VkSemaphoreWaitInfo*, uint64_t) -> VkResult {
                ++reinterpret_cast<Probe*>(d)->Waits;
                return VK_TIMEOUT;
            };
            device._ftb.vkQueueSubmit = +[](VkQueue q, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
                ++reinterpret_cast<Probe*>(q)->Signals;
                return VK_ERROR_DEVICE_LOST;
            };
            device._ftb.vkDestroySemaphore = +[](VkDevice d, VkSemaphore, const VkAllocationCallbacks*) {
                auto& trace = *reinterpret_cast<Probe*>(d);
                EXPECT_EQ(trace.Idles, 1);
                ++trace.Semaphores;
            };
            device._ftb.vkDestroyDevice = +[](VkDevice d, const VkAllocationCallbacks*) {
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
        DeviceRef = static_cast<vulkan::DeviceVulkan*>(dev.Get());
        Window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay Vulkan presentation test",
                                 WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ASSERT_TRUE(Window);
        ASSERT_TRUE(SetWindowPos(Window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSIZE | SWP_NOMOVE));
        Desc = {.PresentQueue = &test::DirectQueue(*DeviceRef), .Surface = {NativeSurfaceType::Win32, nullptr, Window}, .Width = 128, .Height = 96};
        Extension = DeviceRef->GetExtension<SwapChainExtension>();
        ASSERT_TRUE(Extension);
    }
    void TearDown() override {
        Chain.reset();
        Releases.clear();
        Acquire.reset();
        if (Window) DestroyWindow(Window);
        GpuTest::TearDown();
    }
    void Create() {
        auto result = Extension->CreateSwapChain(Desc);
        ASSERT_EQ(result.Status, SwapChainStatus::Success) << result.NativeStatusCode;
        Chain = result.Value.Release();
        Acquire = DeviceRef->CreateVulkanBinarySemaphore().Release();
        ASSERT_TRUE(Acquire);
        for (uint32_t i = 0; i < Chain->GetBackBufferCount(); ++i) {
            Releases.push_back(DeviceRef->CreateVulkanBinarySemaphore().Release());
            ASSERT_TRUE(Releases.back());
        }
    }
    void SubmitImage(const SwapChainAcquireResult& image) {
        ASSERT_TRUE(image.BackBuffer);
        auto record = test::BeginRecording(*DeviceRef);
        test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = image.BackBuffer.Get(), .Before = TextureState::Undefined, .After = TextureState::Present}});
        record.Commands->End();
        CommandBuffer* command = record.Commands.get();
        VulkanBinarySemaphoreWaitDescriptor wait{Acquire.get(), PipelineStage::BottomOfPipe};
        VulkanBinarySemaphore* signal = Releases[image.BackBufferIndex].get();
        ASSERT_TRUE(Desc.PresentQueue->Submit({.CmdBuffers = {&command, 1}, .VulkanWaitSemaphores = {&wait, 1}, .VulkanSignalSemaphores = {&signal, 1}}));
        Desc.PresentQueue->Wait();
        record.Allocator->Reset();
    }
    vulkan::DeviceVulkan* DeviceRef{};
    HWND Window{};
    SwapChainDescriptor Desc;
    Nullable<SwapChainExtension*> Extension;
    unique_ptr<VulkanBinarySemaphore> Acquire;
    vector<unique_ptr<VulkanBinarySemaphore>> Releases;
    unique_ptr<SwapChain> Chain;
};

TEST_F(VulkanSwapChainWindowTest, FailedCreationLatchesOnlyDeviceLoss) {
    auto validated = detail::CreateValidationDevice(DeviceRef->shared_from_this(), {});
    ASSERT_TRUE(validated);
    const auto wrapped = validated->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(wrapped);
    EXPECT_NE(wrapped.Get(), Extension.Get());
    auto& create = DeviceRef->_ftb.vkCreateSwapchainKHR;
    const auto original = create;
    auto restore = MakeScopeGuard([&] { create = original; });
    create = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
    EXPECT_EQ(Extension->CreateSwapChain(Desc).Status, SwapChainStatus::Error);
    ASSERT_FALSE(DeviceRef->IsDeviceLost());
    EXPECT_EQ(DeviceRef->GetExtension<SwapChainExtension>().Get(), Extension.Get());
    EXPECT_EQ(validated->GetExtension<SwapChainExtension>().Get(), wrapped.Get());
    create = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_DEVICE_LOST; };
    EXPECT_EQ(Extension->CreateSwapChain(Desc).Status, SwapChainStatus::DeviceLost);
    EXPECT_TRUE(DeviceRef->IsDeviceLost());
    EXPECT_FALSE(DeviceRef->GetExtension<SwapChainExtension>());
    EXPECT_FALSE(validated->GetExtension<SwapChainExtension>());
}

TEST_F(VulkanSwapChainWindowTest, SuboptimalAcquisitionDeliversAnImageThatCanBePresented) {
    ASSERT_NO_FATAL_FAILURE(Create());
    auto& acquire = DeviceRef->_ftb.vkAcquireNextImageKHR;
    const auto original = acquire;
    auto restore = MakeScopeGuard([&] { acquire = original; });
    acquire = +[](VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
        const auto realAcquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(device, "vkAcquireNextImageKHR"));
        const auto result = realAcquire(device, chain, timeout, sem, fence, index);
        return result == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : result;
    };
    const auto image = Chain->AcquireNext(Acquire.get(), 2000);
    ASSERT_EQ(image.Status, SwapChainStatus::Suboptimal);
    ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
    const auto result = Chain->Present(Releases[image.BackBufferIndex].get(), 7);
    EXPECT_TRUE(result.Status == SwapChainStatus::Success || result.Status == SwapChainStatus::Suboptimal);
}

TEST_F(VulkanSwapChainWindowTest, PresentOutOfMemoryPreservesTheImageForClose) {
    const bool supported = DeviceRef->_swapChainMaintenance;
    auto& present = DeviceRef->_ftb.vkQueuePresentKHR;
    const auto original = present;
    auto restore = MakeScopeGuard([&] { present = original; DeviceRef->_swapChainMaintenance = supported; });
    for (const bool maintenance : {false, true}) {
        if (maintenance && !supported) continue;
        SCOPED_TRACE(maintenance);
        DeviceRef->_swapChainMaintenance = maintenance;
        ASSERT_NO_FATAL_FAILURE(Create());
        const auto image = Chain->AcquireNext(Acquire.get(), 2000);
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        present = +[](VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
        auto result = Chain->Present(Releases[image.BackBufferIndex].get(), 7);
        EXPECT_EQ(result.Status, SwapChainStatus::Error);
        EXPECT_EQ(result.NativeStatusCode, VK_ERROR_OUT_OF_HOST_MEMORY);
        EXPECT_FALSE(DeviceRef->IsDeviceLost());
        EXPECT_EQ(Chain->AcquireNext(Acquire.get(), 0).Status, SwapChainStatus::Error);
        Chain.reset();
        Releases.clear();
        present = original;
    }
}

TEST_F(VulkanSwapChainWindowTest, FenceAllocationFailureAndUncertainLostPresentCloseWithoutWaitingForAnUnqueuedFence) {
    if (!DeviceRef->_swapChainMaintenance) GTEST_SKIP() << "Driver lacks swapchain maintenance";
    auto& api = DeviceRef->_ftb;
    const auto createFence = api.vkCreateFence;
    const auto present = api.vkQueuePresentKHR;
    auto restore = MakeScopeGuard([&] { api.vkCreateFence = createFence; api.vkQueuePresentKHR = present; });
    for (const bool loseDevice : {false, true}) {
        ASSERT_NO_FATAL_FAILURE(Create());
        const auto image = Chain->AcquireNext(Acquire.get(), 2000);
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        if (loseDevice) {
            api.vkQueuePresentKHR = +[](VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_DEVICE_LOST; };
        } else {
            api.vkCreateFence = +[](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence*) { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
        }
        const auto result = Chain->Present(Releases[image.BackBufferIndex].get(), 1);
        EXPECT_EQ(result.Status, loseDevice ? SwapChainStatus::DeviceLost : SwapChainStatus::Error);
        EXPECT_EQ(DeviceRef->IsDeviceLost(), loseDevice);
        Chain.reset();
        Releases.clear();
        api.vkCreateFence = createFence;
    }
}

TEST_F(VulkanSwapChainWindowTest, AcquiredImageCanBeReleasedAfterWaitingOnlyForItsAcquireSemaphore) {
    if (!DeviceRef->_swapChainMaintenance) GTEST_SKIP() << "Driver lacks swapchain maintenance";
    ASSERT_NO_FATAL_FAILURE(Create());
    ASSERT_TRUE(Chain->AcquireNext(Acquire.get(), 2000).BackBuffer);
    const VulkanBinarySemaphoreWaitDescriptor wait{Acquire.get(), PipelineStage::AllCommands};
    ASSERT_TRUE(Desc.PresentQueue->Submit({.VulkanWaitSemaphores = {&wait, 1}}));
    Desc.PresentQueue->Wait();
    Chain.reset();
    EXPECT_TRUE(Acquire->IsValid());
}

TEST_F(VulkanSwapChainWindowTest, ClosingWithoutMaintenanceWaitsOnlyForTheLastSuccessfulIdThenTheQueue) {
    auto& api = DeviceRef->_ftb;
    auto& queue = *static_cast<vulkan::QueueVulkan*>(Desc.PresentQueue);
    const bool maintenance = DeviceRef->_swapChainMaintenance;
    DeviceRef->_swapChainMaintenance = false;
    auto restoreMaintenance = MakeScopeGuard([&] { DeviceRef->_swapChainMaintenance = maintenance; });
    for (const bool requestWait : {true, false}) {
        Desc.Flags = requestWait ? SwapChainFlag::Waitable | SwapChainFlag::Vsync : SwapChainFlags{SwapChainFlag::Vsync};
        ASSERT_NO_FATAL_FAILURE(Create());
        const bool canWait = Chain->GetDesc().Flags.HasFlag(SwapChainFlag::Waitable);
        auto image = Chain->AcquireNext(Acquire.get(), 2000);
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        const auto success = Chain->Present(Releases[image.BackBufferIndex].get(), 7);
        ASSERT_TRUE(success.Status == SwapChainStatus::Success || success.Status == SwapChainStatus::Suboptimal);
        image = Chain->AcquireNext(Acquire.get(), 2000);
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image));
        const auto original = api;
        auto restoreDispatch = MakeScopeGuard([&] { api = original; });
        api.vkQueuePresentKHR = +[](VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_OUT_OF_DATE_KHR; };
        EXPECT_EQ(Chain->Present(Releases[image.BackBufferIndex].get(), 8).Status, SwapChainStatus::RequireRecreate);
        struct Trace {
            VkDevice Device;
            VkQueue Queue;
            PFN_vkDestroySwapchainKHR Destroy;
            PFN_vkQueueWaitIdle Idle;
            uint32_t Waits{}, Idles{};
            bool ExpectedId;
            VkResult Wait(uint64_t id, uint64_t timeout) {
                EXPECT_EQ(id, 7u);
                EXPECT_EQ(timeout, 100'000'000u);
                EXPECT_EQ(Idles, 0u);
                ++Waits;
                return VK_TIMEOUT;
            }
        } trace{DeviceRef->_device, queue._queue, original.vkDestroySwapchainKHR, original.vkQueueWaitIdle, 0, 0, canWait};
        DeviceRef->_device = reinterpret_cast<VkDevice>(&trace);
        queue._queue = reinterpret_cast<VkQueue>(&trace);
        auto restoreHandles = MakeScopeGuard([&] { DeviceRef->_device = trace.Device; queue._queue = trace.Queue; });
        api.vkWaitForPresentKHR = +[](VkDevice d, VkSwapchainKHR, uint64_t id, uint64_t timeout) {
            return reinterpret_cast<Trace*>(d)->Wait(id, timeout);
        };
        api.vkWaitForPresent2KHR = +[](VkDevice d, VkSwapchainKHR, const VkPresentWait2InfoKHR* wait) {
            return reinterpret_cast<Trace*>(d)->Wait(wait->presentId, wait->timeout);
        };
        api.vkQueueWaitIdle = +[](VkQueue q) {
            auto& trace = *reinterpret_cast<Trace*>(q);
            EXPECT_EQ(trace.Waits, trace.ExpectedId ? 1u : 0u);
            ++trace.Idles;
            return trace.Idle(trace.Queue);
        };
        api.vkDestroySwapchainKHR = +[](VkDevice d, VkSwapchainKHR chain, const VkAllocationCallbacks* allocator) {
            auto& trace = *reinterpret_cast<Trace*>(d);
            EXPECT_EQ(trace.Idles, 1u);
            trace.Destroy(trace.Device, chain, allocator);
        };
        Chain.reset();
        EXPECT_EQ(trace.Idles, 1u);
        EXPECT_EQ(trace.Waits, canWait ? 1u : 0u);
        DeviceRef->_device = trace.Device;
        queue._queue = trace.Queue;
        Releases.clear();
    }
}

TEST_F(VulkanSwapChainWindowTest, WaitableNegotiationRespectsDeviceAndSurfaceCapabilities) {
    struct Capture {
        VkSwapchainCreateFlagsKHR Flags{};
        bool Called{};
    };
    auto* instance = DeviceRef->_instance;
    const auto extensions = instance->_exts;
    const bool v1 = DeviceRef->_presentWait;
    const bool v2 = DeviceRef->_presentWait2;
    const bool maintenance = DeviceRef->_swapChainMaintenance;
    const auto create = DeviceRef->_ftb.vkCreateSwapchainKHR;
    const auto nativeDevice = DeviceRef->_device;
    auto restore = MakeScopeGuard([&] {
        DeviceRef->_presentWait = v1;
        DeviceRef->_presentWait2 = v2;
        DeviceRef->_swapChainMaintenance = maintenance;
        DeviceRef->_device = nativeDevice;
        DeviceRef->_ftb.vkCreateSwapchainKHR = create;
        instance->_exts = extensions;
    });
    struct Case {
        bool Caps2, V2, V1;
    };
    for (const auto test : {Case{true, true, false}, Case{true, false, true}, Case{false, true, true}, Case{false, false, false}}) {
        instance->_exts = extensions;
        if (!test.Caps2) std::erase(instance->_exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        DeviceRef->_presentWait = test.V1 && v1;
        DeviceRef->_presentWait2 = test.V2 && v2 && test.Caps2;
        DeviceRef->_swapChainMaintenance = maintenance && test.Caps2;
        auto result = Extension->CreateSwapChain(Desc);
        ASSERT_TRUE(result.Value) << result.NativeStatusCode;
        const bool waitable = result.Value->GetDesc().Flags.HasFlag(SwapChainFlag::Waitable);
        if (!DeviceRef->_presentWait2) EXPECT_EQ(waitable, DeviceRef->_presentWait);
        EXPECT_EQ(result.Value->WaitForPresent(0, 0).Status, waitable ? SwapChainStatus::Success : SwapChainStatus::Unsupported);
        result.Value.Release().reset();

        Capture capture;
        DeviceRef->_device = reinterpret_cast<VkDevice>(&capture);
        DeviceRef->_ftb.vkCreateSwapchainKHR = +[](VkDevice d, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks*, VkSwapchainKHR*) {
            auto& attempt = *reinterpret_cast<Capture*>(d);
            attempt.Flags = info->flags;
            attempt.Called = true;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        };
        const auto rejected = Extension->CreateSwapChain(Desc);
        DeviceRef->_device = nativeDevice;
        DeviceRef->_ftb.vkCreateSwapchainKHR = create;
        EXPECT_EQ(rejected.Status, SwapChainStatus::Error);
        EXPECT_TRUE(capture.Called);
        const auto bits = VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
        EXPECT_EQ((capture.Flags & bits), (DeviceRef->_presentWait2 && waitable) ? bits : 0u);
    }
}

TEST_F(VulkanSwapChainWindowTest, FamilySelectedForTheSurfaceCanActuallyPresent) {
    const auto devices = DeviceRef->_instance->GetPhysicalDevices();
    const auto it = std::ranges::find_if(devices, [&](const auto& info) {
        return DeviceRef->_instance->GetPhysicalDeviceHandle(info.Index) == DeviceRef->_physicalDevice;
    });
    ASSERT_NE(it, devices.end());
    const auto family = FindVulkanPresentQueueFamily(*DeviceRef->_instance, it->Index, Desc.Surface);
    ASSERT_TRUE(family);
    EXPECT_TRUE(IsVulkanSurfaceSupported(*DeviceRef->_instance, it->Index, *family, Desc.Surface));
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Direct, 1, family}};
    auto selected = vulkan::CreateDeviceVulkan({.PhysicalDeviceIndex = it->Index, .Queues = queues});
    ASSERT_TRUE(selected);
    auto queue = selected->GetCommandQueue(QueueType::Direct, 0);
    ASSERT_TRUE(queue);
    EXPECT_EQ(static_cast<vulkan::QueueVulkan*>(queue.Get())->_family.Family, *family);
    auto extension = selected->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(extension);
    EXPECT_TRUE(extension->QuerySurfaceSupport(queue.Get(), Desc.Surface).CanPresent);
}
#endif

}  // namespace
}  // namespace radray::gpu
#endif
