#include "gpu_test_fixture.h"

#include <algorithm>
#include <type_traits>

#include <radray/platform.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/factory.h>
#include <radray/scope_guard.h>

#if defined(RADRAY_ENABLE_VULKAN)
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include "../src/vk/vulkan_wsi.h"
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/platform/win32_headers.h>
#endif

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
        _acquire = _deviceRef->CreateVulkanBinarySemaphore().Release();
        ASSERT_TRUE(_acquire);
        for (uint32_t i = 0; i < _chain->GetBackBufferCount(); ++i) {
            _releases.push_back(_deviceRef->CreateVulkanBinarySemaphore().Release());
            ASSERT_TRUE(_releases.back());
        }
    }
    void SubmitImage(const SwapChainAcquireResult& image) {
        ASSERT_TRUE(image.BackBuffer);
        auto record = test::BeginRecording(*_deviceRef);
        test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = image.BackBuffer.Get(), .Before = TextureState::Undefined, .After = TextureState::Present}});
        record.Commands->End();
        CommandBuffer* command = record.Commands.get();
        VulkanBinarySemaphoreWaitDescriptor wait{_acquire.get(), PipelineStage::BottomOfPipe};
        VulkanBinarySemaphore* signal = _releases[image.BackBufferIndex].get();
        ASSERT_TRUE(_desc.PresentQueue->Submit({.CmdBuffers = {&command, 1}, .VulkanWaitSemaphores = {&wait, 1}, .VulkanSignalSemaphores = {&signal, 1}}));
        _desc.PresentQueue->Wait();
        record.Allocator->Reset();
    }
    vulkan::DeviceVulkan* _deviceRef{};
    HWND _window{};
    SwapChainDescriptor _desc;
    Nullable<SwapChainExtension*> _extension;
    unique_ptr<VulkanBinarySemaphore> _acquire;
    vector<unique_ptr<VulkanBinarySemaphore>> _releases;
    unique_ptr<SwapChain> _chain;
};

TEST_F(VulkanSwapChainWindowTest, FailedCreationLatchesOnlyDeviceLoss) {
    auto validated = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {});
    ASSERT_TRUE(validated);
    const auto wrapped = validated->GetExtension<SwapChainExtension>();
    ASSERT_TRUE(wrapped);
    EXPECT_NE(wrapped.Get(), _extension.Get());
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
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::InvalidArgument);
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
    auto acquire = device->CreateVulkanBinarySemaphore().Release();
    auto release = device->CreateVulkanBinarySemaphore().Release();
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
        test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = image.Get(), .Before = TextureState::Undefined, .After = TextureState::Present}});
        record.Commands->End();
        CommandBuffer* cmd = record.Commands.get();
        VulkanBinarySemaphoreWaitDescriptor wait{acquire.get(), PipelineStage::BottomOfPipe};
        VulkanBinarySemaphore* signal = release.get();
        ASSERT_TRUE(desc.PresentQueue->Submit({.CmdBuffers = {&cmd, 1}, .VulkanWaitSemaphores = {&wait, 1}, .VulkanSignalSemaphores = {&signal, 1}}));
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
    test::Barrier(*recording.Commands, {BarrierTextureDescriptor{.Target = image.Get(), .Before = TextureState::Undefined, .After = TextureState::Present}});
    recording.Commands->End();
    auto replacement = ext->CreateSwapChain(desc);
    ASSERT_EQ(replacement.Status, SwapChainResultCode::Ok);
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

TEST_F(VulkanSwapChainWindowTest, RawChainRejectsWrappedAndDestroyedSemaphores) {
    _desc.HdrMetadata = HdrMetadataDescriptor{.MaxContentLightLevel = -1};
    EXPECT_EQ(_extension->CreateSwapChain(_desc).Status, SwapChainResultCode::InvalidArgument);
    _desc.HdrMetadata.reset();
    ASSERT_NO_FATAL_FAILURE(Create());
    auto validated = detail::CreateValidationDevice(_deviceRef->shared_from_this(), {}).Unwrap();
    auto wrapped = validated->CreateVulkanBinarySemaphore().Unwrap();
    EXPECT_EQ(_chain->Acquire({0, wrapped.get()}).Status, SwapChainResultCode::InvalidArgument);
    const auto unwrapped = detail::UnwrapValidationObject(wrapped.get());
    ASSERT_TRUE(unwrapped);
    EXPECT_NE(unwrapped.Get(), static_cast<GpuObject*>(wrapped.get()));
    EXPECT_EQ(detail::UnwrapValidationObject(unwrapped.Get()).Get(), unwrapped.Get());
    auto deleted = _deviceRef->CreateVulkanBinarySemaphore().Unwrap();
    deleted->Destroy();
    EXPECT_EQ(_chain->Acquire({0, deleted.get()}).Status, SwapChainResultCode::InvalidArgument);
    const auto acquired = _chain->Acquire({2000, _acquire.get()});
    ASSERT_NO_FATAL_FAILURE(SubmitImage(acquired));
    EXPECT_EQ(_chain->Present({.Vulkan = VulkanPresentOptions{deleted.get()}}).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(_chain->Present({.Vulkan = VulkanPresentOptions{wrapped.get()}}).Status, SwapChainResultCode::InvalidArgument);
    const auto presented = _chain->Present({.Vulkan = VulkanPresentOptions{_releases[acquired.BackBufferIndex].get()}});
    EXPECT_TRUE(presented.Status == SwapChainResultCode::Ok || presented.Status == SwapChainResultCode::Suboptimal);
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
