#include <thread>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <semaphore>
#include <span>
#include <string>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/types.h>
#include <radray/logger.h>
#include <radray/gpu/vulkan_extension.h>
#include <utility>
#include <radray/runtime/surface_presenter.h>
#include <radray/gpu_impl/rhi_validation.h>
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#endif
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/render_graph_pipeline.h>
#include "test_fakes.h"
#include <radray/scope_guard.h>
#include <radray/types.h>
#include <radray/platform.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#endif
#if defined(RADRAY_TEST_LINUX_WINDOW)
#include <radray/window/native_window.h>
#endif
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_TEST_LINUX_WINDOW)
#include "../../gpu_impl/tests/gpu_test_fixture.h"
#endif

namespace radray {
// Keep the public class-key consistent across translation units (including the MSVC ABI).
#if defined(RADRAY_COMPILER_MSVC)
#pragma warning(push)
#pragma warning(error : 4099)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wmismatched-tags"
#endif
class RDGBackBufferImportDescriptor;
#if defined(RADRAY_COMPILER_MSVC)
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif
namespace {

class SurfacePipeline : public RenderGraphFramePipeline {
public:
    using RenderGraphFramePipeline::RenderGraphFramePipeline;
    void Wait(FrameSlot& slot) noexcept override {
        slot.GetQueue().Wait();
    }
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        if (Setup) Setup(graph, slot);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        const auto submit = plan.BuildVulkan();
        Signals.assign(submit.SignalSemaphores.begin(), submit.SignalSemaphores.end());
        return RenderGraphFramePipeline::SubmitFrame(slot, plan);
    }
    vector<gpu::VulkanBinarySemaphore*> Signals;
    std::function<void(RDGBuilder&, FrameSlot&)> Setup;
};

TEST(SurfacePacerTest, CopiesShareFrameNumbersAndCloseWithPresenter) {
    test::FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<test::CallbackPipeline>(), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(gpu.Context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &gpu}).Unwrap();
    auto a = presenter->GetPacer();
    const auto b = a;
    EXPECT_FALSE(a.IsLowLatencySupported());
    EXPECT_EQ(a.NextFrameId(), 1u);
    EXPECT_EQ(b.NextFrameId(), 2u);
    EXPECT_EQ(a.GetLowLatencyState(), LowLatencySessionState::Disabled);
    EXPECT_EQ(a.Wait({.MaxFrameLatency = 0}), SurfacePacingStatus::Unsupported);
    EXPECT_EQ(a.Wait({.LowLatency = {static_cast<LowLatencyMode>(100)}}, 1), SurfacePacingStatus::Unsupported);
    const SurfacePacingConfig pacing{.LowLatency = {LowLatencyMode::Reflex}};
    EXPECT_EQ(a.Wait(pacing), SurfacePacingStatus::Unsupported);
    EXPECT_EQ(a.Wait(pacing, 2), SurfacePacingStatus::Skipped);
    EXPECT_EQ(b.GetLowLatencyState(), LowLatencySessionState::PendingSwapChain);
    EXPECT_EQ(a.Wait(pacing, 1), SurfacePacingStatus::Unsupported);
    presenter->NotifyHidden();
    EXPECT_EQ(b.GetLowLatencyState(), LowLatencySessionState::Suspended);
    EXPECT_EQ(b.Wait(pacing, 2), SurfacePacingStatus::Skipped);
    presenter.reset();
    EXPECT_EQ(b.NextFrameId(), 0u);
    EXPECT_EQ(a.Wait(), SurfacePacingStatus::Skipped);
    EXPECT_EQ(a.GetLowLatencyState(), LowLatencySessionState::Disabled);
    EXPECT_FALSE(b.QueryTiming(2));
}

TEST(SurfacePacerTest, ReflexIntervalIsIndependentOfLowLatencyAndBoost) {
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::Disabled, 8334}.GetSleepMode()), gpu::LatencySleepMode{});
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::ReflexOff, 8334}.GetSleepMode()), (gpu::LatencySleepMode{false, false, 8334}));
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::Reflex, 8334}.GetSleepMode()), (gpu::LatencySleepMode{true, false, 8334}));
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::ReflexBoost, 8334}.GetSleepMode()), (gpu::LatencySleepMode{true, true, 8334}));
}

TEST(SurfacePacerTest, DeviceLostIsTerminal) {
    test::FakeGpu gpu;
    auto scheduler = FrameScheduler::Create(gpu.Context, make_unique<test::CallbackPipeline>(), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(gpu.Context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &gpu}).Unwrap();
    const auto pacer = presenter->GetPacer();
    gpu.Device->Lost = true;
    EXPECT_EQ(pacer.Wait(), SurfacePacingStatus::DeviceLost);
    gpu.Device->Lost = false;
    EXPECT_EQ(pacer.Wait(), SurfacePacingStatus::DeviceLost);
    EXPECT_EQ(presenter->AcquireFrame({.Width = 1, .Height = 1}).Status, SurfaceAcquireStatus::DeviceLost);
    presenter->Shutdown();
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::DeviceLost);
}

#ifdef RADRAY_ENABLE_VULKAN
namespace vk = gpu::vulkan;

// 用设备分派表驱动真正的 Vulkan 交换链。探针的生命周期与本次测试相同。
struct TestSurface {
    VkResult AcquireStatus{VK_SUCCESS}, PresentStatus{VK_SUCCESS}, WaitStatus{VK_SUCCESS};
    uint32_t Creates{}, ChainsDestroyed{}, Releases{}, Presents{}, FenceWaits{}, PacingWaits{};
    uint32_t FencesCreated{}, FencesDestroyed{}, NotReadyFences{};
    uint64_t LastPresentId{};
    bool Reflex{}, RejectLowLatencyChain{};
    bool SupportsPresentWait{true};
    std::optional<gpu::LatencySleepMode> RejectedSleepMode;
    uint32_t Sleeps{}, SleepModeCalls{}, MarkerCalls{}, TimingCalls{};
    VkResult SleepStatus{VK_SUCCESS};
    uint64_t SleepValue{};
    std::function<void()> OnSleep;
    gpu::LatencySleepMode SleepMode{};
    uint64_t LastMarkerFrameId{};
    gpu::LatencyMarker LastMarker{};
    vector<gpu::LatencyTimingSample> TimingSamples;
    std::function<void()> OnGetTimings;
    std::function<void()> OnMarker;
    uint64_t PacingTimeoutNs{}, AcquireTimeoutNs{};
    std::chrono::nanoseconds PacingDelay{};
    bool ReleaseSupported{true}, NeedsProof{}, FailAcquireOnce{}, UsedOldChain{};
    vector<VkSemaphore> Acquires;
};

struct TestChainImages {
    uint32_t Count;
    uint32_t Next{};
};

class TestExtension final : public gpu::SwapChainExtension {
public:
    explicit TestExtension(TestSurface& surface)
        : Probe(surface), Native(&Instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&surface)),
          Queue(&Native, reinterpret_cast<VkQueue>(&surface), {}, gpu::QueueType::Direct, VK_QUEUE_GRAPHICS_BIT, {1, 1, 1}, 0) {
        auto& api = Native.Ftb;
        Native.EnabledFeatures.Vulkan12.timelineSemaphore = VK_TRUE;
        api.vkDeviceWaitIdle = +[](VkDevice) { return VK_SUCCESS; };
        api.vkCreateSemaphore = +[](VkDevice d, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
            *out = reinterpret_cast<VkSemaphore>(d);
            return VK_SUCCESS;
        };
        api.vkSetLatencySleepModeNV = +[](VkDevice device, VkSwapchainKHR, const VkLatencySleepModeInfoNV* info) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            ++trace.SleepModeCalls;
            const gpu::LatencySleepMode mode{info->lowLatencyMode != 0, info->lowLatencyBoost != 0, info->minimumIntervalUs};
            if (trace.RejectedSleepMode == mode) return VK_ERROR_FEATURE_NOT_PRESENT;
            trace.SleepMode = mode;
            return VK_SUCCESS;
        };
        api.vkLatencySleepNV = +[](VkDevice device, VkSwapchainKHR, const VkLatencySleepInfoNV* info) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            EXPECT_GT(info->value, trace.SleepValue);
            trace.SleepValue = info->value;
            ++trace.Sleeps;
            if (trace.OnSleep) trace.OnSleep();
            return VK_SUCCESS;
        };
        api.vkWaitSemaphores = +[](VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            EXPECT_EQ(*info->pValues, trace.SleepValue);
            return trace.SleepStatus;
        };
        api.vkSetLatencyMarkerNV = +[](VkDevice device, VkSwapchainKHR, const VkSetLatencyMarkerInfoNV* info) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            ++trace.MarkerCalls;
            trace.LastMarkerFrameId = info->presentID;
            trace.LastMarker = static_cast<gpu::LatencyMarker>(info->marker);
            if (trace.OnMarker) trace.OnMarker();
        };
        api.vkGetLatencyTimingsNV = +[](VkDevice device, VkSwapchainKHR, VkGetLatencyMarkerInfoNV* info) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            if (!info->pTimings) {
                ++trace.TimingCalls;
                if (trace.OnGetTimings) trace.OnGetTimings();
                info->timingCount = static_cast<uint32_t>(trace.TimingSamples.size());
                return;
            }
            for (uint32_t i = 0; i < info->timingCount; ++i) {
                const auto& sample = trace.TimingSamples[i];
                info->pTimings[i].presentID = sample.FrameId;
                info->pTimings[i].inputSampleTimeUs = sample.InputSampleTimeUs;
                info->pTimings[i].gpuRenderEndTimeUs = sample.GpuRenderEndTimeUs;
            }
        };
        api.vkDestroyDevice = +[](VkDevice, const VkAllocationCallbacks*) {};
        api.vkDestroySemaphore = +[](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
        api.vkQueueWaitIdle = +[](VkQueue) { return VK_SUCCESS; };
        api.vkAcquireNextImageKHR = +[](VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore semaphore, VkFence, uint32_t* index) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            trace.AcquireTimeoutNs = timeout;
            trace.Acquires.push_back(semaphore);
            if (std::exchange(trace.FailAcquireOnce, false)) return VK_ERROR_OUT_OF_DATE_KHR;
            auto& images = *reinterpret_cast<TestChainImages*>(chain);
            if (trace.AcquireStatus == VK_SUCCESS || trace.AcquireStatus == VK_SUBOPTIMAL_KHR)
                *index = images.Next++ % images.Count;
            return trace.AcquireStatus;
        };
        api.vkGetSwapchainImagesKHR = +[](VkDevice, VkSwapchainKHR chain, uint32_t* count, VkImage* images) {
            *count = reinterpret_cast<TestChainImages*>(chain)->Count;
            if (images) {
                for (uint32_t i = 0; i < *count; ++i) images[i] = reinterpret_cast<VkImage>(uintptr_t{1} + i);
            }
            return VK_SUCCESS;
        };
        api.vkDestroySwapchainKHR = +[](VkDevice device, VkSwapchainKHR chain, const VkAllocationCallbacks*) {
            ++reinterpret_cast<TestSurface*>(device)->ChainsDestroyed;
            delete reinterpret_cast<TestChainImages*>(chain);
        };
        api.vkReleaseSwapchainImagesEXT = +[](VkDevice device, const VkReleaseSwapchainImagesInfoEXT*) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            ++trace.Releases;
            return trace.ReleaseSupported ? VK_SUCCESS : VK_ERROR_OUT_OF_DATE_KHR;
        };
        api.vkQueuePresentKHR = +[](VkQueue queue, const VkPresentInfoKHR* info) {
            auto& trace = *reinterpret_cast<TestSurface*>(queue);
            ++trace.Presents;
            trace.LastPresentId = 0;
            for (auto* next = static_cast<const VkBaseInStructure*>(info->pNext); next; next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR)
                    trace.LastPresentId = *reinterpret_cast<const VkPresentIdKHR*>(next)->pPresentIds;
            }
            return trace.PresentStatus;
        };
        api.vkWaitForPresentKHR = +[](VkDevice device, VkSwapchainKHR, uint64_t, uint64_t timeout) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            trace.PacingTimeoutNs = timeout;
            ++trace.PacingWaits;
            if (trace.PacingDelay > std::chrono::nanoseconds::zero())
                std::this_thread::sleep_until(std::chrono::steady_clock::now() + trace.PacingDelay);
            return trace.WaitStatus;
        };
        api.vkCreateFence = +[](VkDevice device, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            ++trace.FencesCreated;
            *fence = reinterpret_cast<VkFence>(uintptr_t{0x1000} + trace.FencesCreated);
            return VK_SUCCESS;
        };
        api.vkGetFenceStatus = +[](VkDevice device, VkFence) {
            auto& trace = *reinterpret_cast<TestSurface*>(device);
            if (trace.NotReadyFences > 0) {
                --trace.NotReadyFences;
                return VK_NOT_READY;
            }
            return VK_SUCCESS;
        };
        api.vkResetFences = +[](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
        api.vkWaitForFences = +[](VkDevice device, uint32_t count, const VkFence*, VkBool32, uint64_t) {
            reinterpret_cast<TestSurface*>(device)->FenceWaits += count;
            return VK_SUCCESS;
        };
        api.vkDestroyFence = +[](VkDevice device, VkFence, const VkAllocationCallbacks*) {
            ++reinterpret_cast<TestSurface*>(device)->FencesDestroyed;
        };
    }

    gpu::SwapChainSurfaceSupport QuerySurfaceSupport(gpu::CommandQueue*, const gpu::NativeSurfaceHandle&) const noexcept override {
        return {.Status = gpu::SwapChainResultCode::Ok, .CanPresent = true};
    }
    gpu::SwapChainCreateResult CreateSwapChain(const gpu::SwapChainDescriptor& requested) noexcept override {
        ++Probe.Creates;
        Probe.UsedOldChain = requested.Vulkan && requested.Vulkan->OldSwapChain;
        const bool reflex = requested.Vulkan && requested.Vulkan->EnableLowLatency;
        if (reflex && Probe.RejectLowLatencyChain) return {.Status = gpu::SwapChainResultCode::Unsupported};
        auto desc = requested;
        desc.PresentQueue = &Queue;
        Native.PresentId = true;
        Native.LowLatency = Probe.Reflex;
        Native.PresentWait = Probe.SupportsPresentWait;
        Native.SwapChainMaintenance = !Probe.NeedsProof;
        auto chain = make_unique<vk::SwapChainVulkan>(&Native, nullptr, desc);
        chain->Config.LowLatency = reflex;
        chain->Chain = reinterpret_cast<VkSwapchainKHR>(new TestChainImages{desc.BackBufferCount});
        const auto status = chain->CreateImages(VK_FORMAT_R8G8B8A8_UNORM, gpu::TextureFormat::RGBA8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        EXPECT_EQ(status, VK_SUCCESS);
        return {.Status = gpu::SwapChainResultCode::Ok, .Value = std::move(chain)};
    }

    TestSurface& Probe;
    vk::InstanceVulkanImpl Instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    vk::DeviceVulkan Native;
    vk::QueueVulkan Queue;
};

class TestFence final : public gpu::Fence {
public:
    bool Signal(uint64_t value) noexcept override {
        Value = value;
        return true;
    }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    gpu::FenceStatus WaitForStatus(uint64_t value, uint64_t) noexcept override { return Value >= value ? gpu::FenceStatus::Completed : gpu::FenceStatus::Timeout; }
    uint64_t GetCompletedValue() const noexcept override { return Value; }
    void Wait(uint64_t value) noexcept override {
        if (OnWait) OnWait();
        EXPECT_GE(Value, value);
    }
    std::function<void()> OnWait;
    uint64_t Value{};
};

class SurfaceDevice final : public test::FakeDevice, public test::FakeVulkanExtensionBase {
public:
    explicit SurfaceDevice(TestSurface& surface) : _extension(surface) {}
    gpu::CapabilityValue QueryCapability(std::string_view name) const noexcept override {
        if (name == gpu::capabilities::LowLatency.Name) return gpu::CapabilityValue::From(_extension.Probe.Reflex);
        return FakeDevice::QueryCapability(name);
    }
    Nullable<unique_ptr<gpu::Fence>> CreateFence() noexcept override { return make_unique<TestFence>(); }
    gpu::GpuBackend GetBackend() noexcept override { return gpu::GpuBackend::Vulkan; }
    Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (IsDeviceLost()) return nullptr;
        if (name == gpu::VulkanExtension::ExtensionName()) return this;
        if (name == gpu::SwapChainExtension::ExtensionName()) return &_extension;
        return nullptr;
    }
    Nullable<unique_ptr<gpu::VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override {
        if (++SemaphoreCreates == FailSemaphore) return nullptr;
        return make_unique<vk::VulkanBinarySemaphoreVulkan>(make_unique<vk::LegacySemaphoreVulkan>(&_extension.Native, reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(SemaphoreCreates))));
    }
    Nullable<unique_ptr<gpu::CommandBuffer>> CreateCommandBuffer(gpu::CommandAllocator*) noexcept override {
        class Command final : public test::FakeCommandBuffer {
            Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> BeginRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept override {
                return make_unique<test::RecordingEncoder>();
            }
        };
        return make_unique<Command>();
    }
    bool Submit(gpu::CommandQueue* queue, const gpu::CommandQueueSubmitDescriptor& desc, const gpu::VulkanSubmitDescriptor& vulkan) noexcept override {
        if (desc.CmdBuffers.empty() && !vulkan.WaitSemaphores.empty()) {
            ValidConsumeWaits &= vulkan.WaitSemaphores.size() == 1 && vulkan.WaitSemaphores.front().DstStages == gpu::PipelineStage::AllCommands;
            Consumed.push_back(vulkan.WaitSemaphores.front().Target);
        }
        return queue == &Queue && queue->Submit(desc);
    }
    bool ValidConsumeWaits{true};
    vector<gpu::VulkanBinarySemaphore*> Consumed;
    uint32_t SemaphoreCreates{}, FailSemaphore{};

private:
    TestExtension _extension;
};

class SurfacePresenterTest : public testing::Test {
protected:
    void SetUp() override {
        _device->EnableTextures = true;
        _device->Queue.InspectSubmit = [](const gpu::CommandQueueSubmitDescriptor& desc) {
            for (const auto& signal : desc.SignalFences) signal.Target->Signal(signal.Value);
        };
        auto pipeline = make_unique<SurfacePipeline>(_context, 3);
        _pipe = pipeline.get();
        _pipe->Setup = [this](RDGBuilder& graph, FrameSlot&) {
            if (_frame.HasImage()) graph.AddClearColor(_frame.ImportToGraph(graph), {0, 0, 0, 1});
        };
        _scheduler = FrameScheduler::Create(_context, std::move(pipeline), 3).Release();
        ASSERT_TRUE(_scheduler);
    }
    void TearDown() override { EXPECT_TRUE(_device->ValidConsumeWaits); }
    unique_ptr<SurfacePresenter> Attach(gpu::NativeSurfaceType type = gpu::NativeSurfaceType::Win32) {
        const gpu::NativeSurfaceHandle surface{type, type == gpu::NativeSurfaceType::Wayland ? &_first : nullptr, &_first};
        return SurfacePresenter::Create(_context, *_scheduler, surface).Unwrap();
    }
    TestSurface _first;
    shared_ptr<SurfaceDevice> _device{make_shared<SurfaceDevice>(_first)};
    DeviceContext _context{_device, &_device->Queue};
    SurfacePipeline* _pipe{};
    unique_ptr<FrameScheduler> _scheduler;
    SurfaceFrame _frame;
    SurfaceFrameRequest _request{.Width = 160, .Height = 120};
};

TEST_F(SurfacePresenterTest, AcquiringAndSkippingPreserveTheSchedulersSlot) {
    auto presenter = Attach();
    _request.Pacing.WaitTimeoutMs = 0;
    _first.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(_first.AcquireTimeoutNs, 0u);
    EXPECT_FALSE(_scheduler->GetCurrentSlot());
    _first.AcquireStatus = VK_SUCCESS;
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_FALSE(_scheduler->GetCurrentSlot());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);

    auto& slot = _scheduler->BeginFrame();
    _first.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(_scheduler->GetCurrentSlot().Get(), &slot);
    EXPECT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
}

TEST_F(SurfacePresenterTest, ZeroBudgetDoesNotWaitForAnInFlightSlotOrReuseItsSemaphore) {
    auto presenter = Attach();
    _request.Pacing.WaitTimeoutMs = 0;
    gpu::FenceSignalDescriptor pending{};
    const auto inspect = _device->Queue.InspectSubmit;
    _device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        ASSERT_EQ(desc.SignalFences.size(), 1u);
        pending = desc.SignalFences.front();
    };
    for (uint32_t i = 0; i < _scheduler->GetSlotCount(); ++i) {
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    }
    _device->Queue.InspectSubmit = inspect;
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_FALSE(_scheduler->GetCurrentSlot());
    EXPECT_EQ(_first.Acquires.size(), _scheduler->GetSlotCount());
    ASSERT_TRUE(pending.Target->Signal(pending.Value));
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Acquired);
}

TEST_F(SurfacePresenterTest, StandaloneGraphCommitAuthorizesPresent) {
    TestSurface secondSurface;
    vector<gpu::FenceSignalDescriptor> pending;
    bool waited = false;
    auto presenter = Attach();
    auto second = SurfacePresenter::Create(_context, *_scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &secondSurface}).Unwrap();
    auto frame = presenter->AcquireFrame(_request).Frame;
    auto otherFrame = second->AcquireFrame(_request).Frame;
    ASSERT_TRUE(frame.HasImage() && otherFrame.HasImage());
    auto& slot = _scheduler->BeginFrame();
    RDGTransientResourcePool pool{*_device};
    StagingBufferPool staging{*_device, 64};
    DynamicBufferArena uploads{*_device, 64};
    auto original = _device->Queue.InspectSubmit;
    auto restore = MakeScopeGuard([&] { _device->Queue.InspectSubmit = std::move(original); });
    _device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& submit) {
        pending.assign(submit.SignalFences.begin(), submit.SignalFences.end());
    };
    {
        RDGBuilder graph{slot};
        ASSERT_TRUE(frame.ImportToGraph(graph).IsValid());
        ASSERT_TRUE(otherFrame.ImportToGraph(graph).IsValid());
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        auto* command = slot.AcquireCommandBuffer().Unwrap();
        command->Begin();
        ASSERT_TRUE(compiled->Record(*command));
        command->End();
        auto plan = compiled->CreateSubmitPlan({&command, 1});
        ASSERT_TRUE(plan.Submit(slot.GetQueue()));
        compiled->CommitSubmittedStates();
    }
    ASSERT_EQ(pending.size(), 1u);
    for (auto signal : pending) {
        static_cast<TestFence*>(signal.Target)->OnWait = [&] {
            waited = true;
            for (auto completed : pending) completed.Target->Signal(completed.Value);
        };
    }
    EXPECT_FALSE(_scheduler->GetCurrentSlot());
    EXPECT_EQ(_scheduler->GetNextFrameId(), slot.GetFrameId() + 1);
    EXPECT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    EXPECT_EQ(second->Present(std::move(otherFrame)), SurfacePresentStatus::Presented);
    EXPECT_TRUE(_device->Consumed.empty());
    _scheduler->WaitIdle();
    EXPECT_TRUE(waited);
    for (auto signal : pending) static_cast<TestFence*>(signal.Target)->OnWait = {};
}

TEST_F(SurfacePresenterTest, LegacyGenerationsSurviveUntilAReacquiredSuccessorCompletes) {
    _first.NeedsProof = true;
    auto presenter = Attach();
    auto draw = [&] {
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    };
    draw();
    _request.ForceRecreate = true;
    draw();
    draw();
    EXPECT_EQ(_first.ChainsDestroyed, 0u);
    _request.ForceRecreate = false;
    for (uint32_t i = 1; i < _request.BackBufferCount; ++i) draw();
    EXPECT_EQ(_first.ChainsDestroyed, 0u);
    const auto inspect = _device->Queue.InspectSubmit;
    gpu::FenceSignalDescriptor pending{};
    _device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        ASSERT_EQ(desc.SignalFences.size(), 1u);
        pending = desc.SignalFences.front();
    };
    draw();
    _device->Queue.InspectSubmit = inspect;
    ASSERT_TRUE(pending.Target);
    _first.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(_first.ChainsDestroyed, 0u);
    ASSERT_TRUE(pending.Target->Signal(pending.Value));
    _first.AcquireStatus = VK_SUCCESS;
    auto next = presenter->AcquireFrame(_request);
    ASSERT_TRUE(next.Frame.HasImage());
    EXPECT_EQ(_first.ChainsDestroyed, 2u);
}

TEST_F(SurfacePresenterTest, OnlyASubmittedImportAuthorizesPresentation) {
    auto presenter = Attach();
    auto unused = presenter->AcquireFrame(_request);
    ASSERT_EQ(unused.Status, SurfaceAcquireStatus::Acquired);
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(unused.Frame)), SurfacePresentStatus::Skipped);
    EXPECT_EQ(_first.Presents, 0u);
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_EQ(_frame.GetWidth(), 160u);
    EXPECT_EQ(_frame.GetHeight(), 120u);
    EXPECT_EQ(_frame.GetFormat(), gpu::TextureFormat::RGBA8_UNORM);
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    EXPECT_FALSE(_frame.HasImage());
    EXPECT_EQ(_first.Presents, 1u);
}

TEST_F(SurfacePresenterTest, SkippedSurfaceAllowsOneOffscreenSubmission) {
    auto presenter = Attach();
    _first.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    int setups = 0;
    _pipe->Setup = [&](RDGBuilder&, FrameSlot&) { ++setups; };
    EXPECT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(setups, 1);
    EXPECT_EQ(_first.Presents, 0u);
}

TEST_F(SurfacePresenterTest, DroppingATokenConsumesItsAcquireAndReleasesOrRetiresTheImage) {
    auto presenter = Attach();
    for (bool canRelease : {true, false}) {
        _first.ReleaseSupported = canRelease;
        auto image = presenter->AcquireFrame(_request);
        ASSERT_EQ(image.Status, SurfaceAcquireStatus::Acquired);
    }
    ASSERT_EQ(_device->Consumed.size(), _first.Acquires.size());
    for (size_t i = 0; i < _device->Consumed.size(); ++i)
        EXPECT_EQ(static_cast<vk::VulkanBinarySemaphoreVulkan*>(_device->Consumed[i])->Native->Semaphore, _first.Acquires[i]);
    EXPECT_EQ(_first.Releases, 2u);
    auto image = presenter->AcquireFrame(_request);
    EXPECT_TRUE(image.Frame.HasImage());
    EXPECT_EQ(_first.Creates, 2u);
    EXPECT_TRUE(_first.UsedOldChain);
    EXPECT_EQ(_first.Acquires.front(), _first.Acquires.back());
    presenter->Shutdown();
    EXPECT_FALSE(image.Frame.HasImage());
    presenter->Shutdown();
}

TEST_F(SurfacePresenterTest, AbortingSubmittedImageConsumesRenderingSignal) {
    auto presenter = Attach();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    presenter->AbortFrame(std::move(_frame));
    EXPECT_EQ(_device->Consumed, _pipe->Signals);
    EXPECT_EQ(_first.Presents, 0u);
}

TEST_F(SurfacePresenterTest, PartialSemaphoreAllocationCanRetryWithoutLosingSlotSync) {
    _device->FailSemaphore = _scheduler->GetSlotCount() + 2;
    auto presenter = Attach();
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(_first.ChainsDestroyed, 1u);
    EXPECT_TRUE(_first.Acquires.empty());
    auto recovered = presenter->AcquireFrame(_request);
    EXPECT_EQ(recovered.Status, SurfaceAcquireStatus::Acquired);
    EXPECT_EQ(_device->SemaphoreCreates, _device->FailSemaphore + _request.BackBufferCount);
}

TEST_F(SurfacePresenterTest, AbandonedGraphCannotAuthorizePresentation) {
    auto presenter = Attach();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    _pipe->Setup = [&](RDGBuilder&, FrameSlot& slot) {
        RDGBuilder discarded{slot};
        EXPECT_TRUE(_frame.ImportToGraph(discarded).IsValid());
    };
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Skipped);
    EXPECT_EQ(_first.Presents, 0u);
}

TEST_F(SurfacePresenterTest, OutOfDateRebuildsAndReacquiresInOneCall) {
    auto presenter = Attach();
    _first.FailAcquireOnce = true;
    auto image = presenter->AcquireFrame(_request);
    EXPECT_EQ(image.Status, SurfaceAcquireStatus::Acquired);
    EXPECT_EQ(_first.Creates, 2u);
    EXPECT_TRUE(_first.UsedOldChain);
    EXPECT_TRUE(_device->Consumed.empty());
}

TEST_F(SurfacePresenterTest, SurfaceLossRecreatesSurfaceWithoutPassingOldChain) {
    auto presenter = Attach();
    _first.PresentStatus = VK_ERROR_SURFACE_LOST_KHR;
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Skipped);
    EXPECT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    EXPECT_EQ(_first.Creates, 2u);
    EXPECT_FALSE(_first.UsedOldChain);
}

TEST_F(SurfacePresenterTest, NonVsyncSkipsPresentIdsAndWaits) {
    _request.Pacing.Vsync = false;
    _request.Pacing.MaxFrameLatency = 1;
    auto presenter = Attach();
    for (unsigned i = 0; i < 3; ++i) {
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, 0u);
    }
    EXPECT_EQ(_first.PacingWaits, 0u);
}

TEST_F(SurfacePresenterTest, NativeAcquisitionUsesTheBudgetRemainingAfterPacing) {
    auto presenter = Attach();
    // An immediate fake wait can finish within one steady_clock tick.
    _first.PacingDelay = std::chrono::milliseconds{1};
    _request.Pacing.MaxFrameLatency = 1;
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    for (const auto budget : {uint64_t{2000}, std::numeric_limits<uint64_t>::max()}) {
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        _request.Pacing.WaitTimeoutMs = budget;
        const auto waits = _first.PacingWaits;
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_first.PacingWaits, waits + 1);
        EXPECT_GT(_first.AcquireTimeoutNs, 0u);
        ASSERT_LT(_first.AcquireTimeoutNs, _first.PacingTimeoutNs);
        EXPECT_GE(_first.PacingTimeoutNs - _first.AcquireTimeoutNs, static_cast<uint64_t>(_first.PacingDelay.count()));
    }
}

class VulkanPresentIdTest : public testing::TestWithParam<bool> {};

TEST_P(VulkanPresentIdTest, NonzeroIdsIncreaseAcrossQueuedPresentsAndRemainRetryableOnFailure) {
    using Code = gpu::SwapChainResultCode;
    TestSurface surface;
    uint32_t errors{};
    shared_ptr<gpu::Device> device = make_shared<SurfaceDevice>(surface);
    if (GetParam()) {
        device = gpu::detail::CreateValidationDevice(device, {.IsEnabled = true,
                                                              .LogCallback = [](LogLevel, std::string_view, void* count) { ++*static_cast<uint32_t*>(count); },
                                                              .LogUserData = &errors})
                     .Unwrap();
    }
    auto ext = device->GetExtension<gpu::SwapChainExtension>();
    ASSERT_TRUE(ext);
    auto chain = ext->CreateSwapChain({.PresentQueue = device->GetCommandQueue(gpu::QueueType::Direct, 0).Get(),
                                       .Surface = {gpu::NativeSurfaceType::Win32, nullptr, &surface}, .Width = 160, .Height = 120}).Value.Release();
    ASSERT_TRUE(chain);
    auto vulkan = device->GetExtension<gpu::VulkanExtension>();
    ASSERT_TRUE(vulkan);
    auto semaphore = vulkan->CreateBinarySemaphore().Release();
    ASSERT_TRUE(semaphore);
    const auto acquire = [&] { return chain->Acquire({0, semaphore.get()}).Status; };
    const auto present = [&](uint64_t id) { return chain->Present({.Vulkan = gpu::VulkanPresentOptions{.PresentId = id}}).Status; };
    ASSERT_EQ(acquire(), Code::Ok);
    ASSERT_EQ(present(7), Code::Ok);
    ASSERT_EQ(acquire(), Code::Ok);
    ASSERT_EQ(present(0), Code::Ok);
    ASSERT_EQ(acquire(), Code::Ok);
    if (GetParam()) {
        EXPECT_EQ(present(7), Code::InvalidArgument);
        EXPECT_EQ(present(6), Code::InvalidArgument);
        EXPECT_EQ(errors, 2u);
    }
    EXPECT_EQ(surface.Presents, 2u);
    surface.PresentStatus = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_EQ(present(8), Code::Error);
    surface.PresentStatus = VK_SUBOPTIMAL_KHR;
    EXPECT_EQ(present(8), Code::Suboptimal);
    ASSERT_EQ(acquire(), Code::Ok);
    if (GetParam()) {
        EXPECT_EQ(present(8), Code::InvalidArgument);
    }
    surface.PresentStatus = VK_ERROR_OUT_OF_DATE_KHR;
    ASSERT_EQ(present(9), Code::OutOfDate);
    ASSERT_EQ(acquire(), Code::Ok);
    if (GetParam()) {
        EXPECT_EQ(present(9), Code::InvalidArgument);
    }
    surface.PresentStatus = VK_SUCCESS;
    EXPECT_EQ(present(10), Code::Ok);
    EXPECT_EQ(surface.Presents, 6u);
    EXPECT_EQ(errors, GetParam() ? 4u : 0u);
}

INSTANTIATE_TEST_SUITE_P(Interfaces, VulkanPresentIdTest, testing::Bool(),
                         [](const auto& parameter) { return parameter.param ? "Validated" : "Raw"; });

TEST_F(SurfacePresenterTest, SuboptimalWaitDeliversAnImage) {
    _request.Pacing.MaxFrameLatency = 1;
    auto presenter = Attach();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    EXPECT_NE(_first.LastPresentId, 0u);
    _first.WaitStatus = VK_SUBOPTIMAL_KHR;
    EXPECT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    EXPECT_EQ(_first.PacingWaits, 1u);
}

TEST_F(SurfacePresenterTest, OutOfDatePresentWaitsItsFenceOnRetirement) {
    auto presenter = Attach();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    _first.PresentStatus = VK_ERROR_OUT_OF_DATE_KHR;
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Skipped);
    EXPECT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    EXPECT_EQ(_first.FenceWaits, 1u);
    EXPECT_EQ(_first.PacingWaits, 0u);
}

TEST_F(SurfacePresenterTest, SharedSubmissionFenceDeduplicatesMultiWindowAndSlotCompletion) {
    class SharedFencedPipeline final : public SurfacePipeline {
    public:
        using SurfacePipeline::SurfacePipeline;
        void Wait(FrameSlot& slot) noexcept override { slot.WaitCompletion(); }
        bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
            if (auto signal = slot.ReserveCompletionSignal()) plan.AddSignalFence(signal->Target, signal->Value);
            return SurfacePipeline::SubmitFrame(slot, plan);
        }
    };
    auto pipeline = make_unique<SharedFencedPipeline>(_context, 3);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(_context, std::move(pipeline), 3).Unwrap();
    TestSurface secondSurface;
    auto first = SurfacePresenter::Create(_context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &_first}).Unwrap();
    auto second = SurfacePresenter::Create(_context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &secondSurface}).Unwrap();
    SurfaceFrame fa, fb;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(fa.ImportToGraph(graph), {0, 0, 0, 1});
        graph.AddClearColor(fb.ImportToGraph(graph), {1, 1, 1, 1});
    };
    uint32_t observedSignals = 0;
    const auto original = _device->Queue.InspectSubmit;
    _device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        observedSignals = static_cast<uint32_t>(desc.SignalFences.size());
        original(desc);
    };
    for (int i = 0; i < 4; ++i) {
        fa = first->AcquireFrame(_request).Frame;
        fb = second->AcquireFrame(_request).Frame;
        ASSERT_TRUE(fa.HasImage() && fb.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(observedSignals, 1u);
        EXPECT_EQ(first->Present(std::move(fa)), SurfacePresentStatus::Presented);
        EXPECT_EQ(second->Present(std::move(fb)), SurfacePresentStatus::Presented);
    }
    first->Shutdown();
    second->Shutdown();
}

TEST_F(SurfacePresenterTest, PacerWaitBeforeAcquireConsumesAdmissionWithoutDoubleWait) {
    _request.Pacing.MaxFrameLatency = 1;
    _request.Pacing.Vsync = true;
    auto presenter = Attach();
    EXPECT_EQ(presenter->GetPacer().Wait(_request.Pacing), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.PacingWaits, 0u);
    EXPECT_TRUE(_first.Acquires.empty());

    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    EXPECT_EQ(_first.Acquires.size(), 1u);

    EXPECT_EQ(presenter->GetPacer().Wait(_request.Pacing), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.PacingWaits, 1u);
    EXPECT_EQ(_first.Acquires.size(), 1u);

    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_EQ(_first.PacingWaits, 1u);
    EXPECT_EQ(_first.Acquires.size(), 2u);
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
}

TEST_F(SurfacePresenterTest, SharedPacerSurvivesReplacementAndShutdown) {
    _request.Pacing.MaxFrameLatency = 1;
    _request.Pacing.Vsync = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    std::jthread waiter([pacer] {
        EXPECT_EQ(pacer.Wait({.MaxFrameLatency = 1, .WaitTimeoutMs = 2000}), SurfacePacingStatus::Ready);
    });
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    waiter.join();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_EQ(_first.PacingWaits, 1u);
    presenter->AbortFrame(std::move(_frame));
    _request.ForceRecreate = true;
    _frame = presenter->AcquireFrame(_request).Frame;
    std::jthread closing([pacer] { pacer.Wait({}); });
    presenter->Shutdown();
    closing.join();
    EXPECT_EQ(pacer.Wait({}), SurfacePacingStatus::Skipped);
}

TEST_F(SurfacePresenterTest, SingleWindowPacerSurvivesHideAndRecreationUntilShutdown) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    EXPECT_TRUE(pacer.IsLowLatencySupported());
    ASSERT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    EXPECT_EQ(presenter->AcquireFrame(_request).Status, SurfaceAcquireStatus::Unsupported);
    const auto id = pacer.NextFrameId();
    EXPECT_EQ(pacer.Wait(_request.Pacing, id), SurfacePacingStatus::Skipped);
    _frame = presenter->AcquireFrame(_request, id).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_TRUE(_first.SleepMode.Boost);
    presenter->NotifyHidden();
    EXPECT_FALSE(_frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Suspended);
    EXPECT_EQ(pacer.Wait(_request.Pacing, id), SurfacePacingStatus::Skipped);
    EXPECT_EQ(_first.SleepMode, gpu::LatencySleepMode{});
    ASSERT_TRUE(presenter->AcquireFrame(_request, id).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    _request.ForceRecreate = true;
    ASSERT_TRUE(presenter->AcquireFrame(_request, pacer.NextFrameId()).Frame.HasImage());
    EXPECT_TRUE(_first.UsedOldChain);
    EXPECT_EQ(_first.SleepMode.MinimumIntervalUs, 8334u);
    presenter->Shutdown();
    EXPECT_EQ(_first.SleepMode, gpu::LatencySleepMode{});
    EXPECT_FALSE(presenter->GetPacer());
    EXPECT_EQ(pacer.NextFrameId(), 0u);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Disabled);
}

TEST_F(SurfacePresenterTest, LatencyIdIsCapturedAtAcquireIndependentlyOfTheScheduler) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency.Mode = LowLatencyMode::ReflexOff;
    const auto before = _scheduler->GetNextFrameId();
    for (int i = 0; i < 5; ++i) pacer.NextFrameId();
    EXPECT_EQ(_scheduler->GetNextFrameId(), before);
    auto current = pacer.NextFrameId();
    for (uint64_t expected : {6u, 7u}) {
        _frame = presenter->AcquireFrame(_request, current).Frame;
        ASSERT_TRUE(_frame.HasImage());
        current = pacer.NextFrameId();
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, expected);
    }
}

TEST_F(SurfacePresenterTest, PacerRetriesTimeoutAndDoesNotSleepTwiceAcrossRecreation) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    auto& config = _request.Pacing;
    config.LowLatency.Mode = LowLatencyMode::Reflex;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    _first.SleepStatus = VK_TIMEOUT;
    config.WaitTimeoutMs = 0;
    EXPECT_EQ(pacer.Wait(config, 2), SurfacePacingStatus::TimedOut);
    config.WaitTimeoutMs = 100;
    EXPECT_EQ(pacer.Wait(config, 2), SurfacePacingStatus::TimedOut);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    _first.SleepStatus = VK_SUCCESS;
    EXPECT_EQ(pacer.Wait(config, 2), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.Sleeps, 1u);
    _request.ForceRecreate = true;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_EQ(pacer.Wait(config, 2), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.Sleeps, 1u);
    _first.SleepStatus = VK_ERROR_DEVICE_LOST;
    EXPECT_EQ(pacer.Wait(config, 3), SurfacePacingStatus::DeviceLost);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::DeviceLost);
    EXPECT_EQ(presenter->AcquireFrame(_request, 3).Status, SurfaceAcquireStatus::DeviceLost);
}

TEST_F(SurfacePresenterTest, DrainingAnOlderSignalAcrossReplacementDoesNotCompleteTheNewFrame) {
    _first.Reflex = true;
    _request.Pacing.LowLatency.Mode = LowLatencyMode::Reflex;
    auto presenter = Attach();
    auto pacer = presenter->GetPacer();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    _first.SleepStatus = VK_TIMEOUT;
    EXPECT_EQ(pacer.Wait(_request.Pacing, 2), SurfacePacingStatus::TimedOut);
    EXPECT_EQ(pacer.Wait(_request.Pacing, 3), SurfacePacingStatus::TimedOut);
    _request.ForceRecreate = true;
    EXPECT_EQ(presenter->AcquireFrame(_request, 3).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(_first.ChainsDestroyed, 0u);
    _first.SleepStatus = VK_SUCCESS;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 3).Frame.HasImage());
    EXPECT_EQ(_first.Sleeps, 1u);
    ASSERT_EQ(pacer.Wait(_request.Pacing, 3), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.Sleeps, 2u);
    presenter->Shutdown();
    presenter = Attach();
    pacer = presenter->GetPacer();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    ASSERT_EQ(pacer.Wait(_request.Pacing, 3), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.Sleeps, 3u);
}

TEST_F(SurfacePresenterTest, NextWaitCannotChangeModeOrMarkersDuringFrame) {
    _first.Reflex = true;
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _frame = presenter->AcquireFrame(_request, 1).Frame;
    ASSERT_TRUE(_frame.HasImage());
    pacer.SetMarker(1, gpu::LatencyMarker::SimulationStart);
    std::jthread next([pacer] {
        EXPECT_EQ(pacer.Wait({.WaitTimeoutMs = 0}), SurfacePacingStatus::TimedOut);
    });
    next.join();
    EXPECT_EQ(pacer.GetEffectiveLowLatencyMode(), LowLatencyMode::ReflexBoost);
    EXPECT_TRUE(_first.SleepMode.Boost);
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    EXPECT_EQ(_first.LastMarker, gpu::LatencyMarker::PresentEnd);
    EXPECT_EQ(pacer.Wait(), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.SleepMode, gpu::LatencySleepMode{});
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Disabled);
}

TEST_F(SurfacePresenterTest, NativeSleepAllowsTelemetryButExcludesAcquireAndOtherWaiters) {
    _first.Reflex = true;
    _request.Pacing.LowLatency.Mode = LowLatencyMode::Reflex;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    std::binary_semaphore entered{0}, release{0};
    _first.OnSleep = [&] {
        entered.release();
        EXPECT_TRUE(release.try_acquire_for(std::chrono::seconds{5}));
    };
    std::jthread sleeper([pacer, config = _request.Pacing] { EXPECT_EQ(pacer.Wait(config, 2), SurfacePacingStatus::Ready); });
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{5}));
    pacer.SetMarker(2, gpu::LatencyMarker::SimulationStart);
    EXPECT_EQ(_first.MarkerCalls, 1u);
    _request.Pacing.WaitTimeoutMs = 0;
    EXPECT_EQ(pacer.Wait(_request.Pacing, 2), SurfacePacingStatus::TimedOut);
    EXPECT_EQ(presenter->AcquireFrame(_request, 2).Status, SurfaceAcquireStatus::Skipped);
    release.release();
    sleeper.join();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_EQ(_first.Sleeps, 1u);
}

TEST_F(SurfacePresenterTest, ExternalWaitErrorReplacesOnlyItsOwnGeneration) {
    _request.Pacing.MaxFrameLatency = 1;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    _first.WaitStatus = VK_ERROR_SURFACE_LOST_KHR;
    EXPECT_EQ(pacer.Wait(_request.Pacing), SurfacePacingStatus::Skipped);
    ASSERT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    EXPECT_FALSE(_first.UsedOldChain);
    EXPECT_EQ(_first.Creates, 2u);
    ASSERT_TRUE(presenter->AcquireFrame(_request).Frame.HasImage());
    EXPECT_EQ(_first.Creates, 2u);
    EXPECT_EQ(_first.PacingWaits, 1u);
}

TEST_F(SurfacePresenterTest, WindowPacingHonorsVsyncAndExplicitPolicyWithoutActivatingReflex) {
    _first.Reflex = true;
    _request.Pacing.MaxFrameLatency = 1;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);

    EXPECT_EQ(pacer.Wait({.MaxFrameLatency = 1, .Vsync = false}), SurfacePacingStatus::Ready);
    EXPECT_EQ(pacer.Wait({.MaxFrameLatency = 1, .LatencyPacing = SurfaceLatencyPacing::Disabled}), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.PacingWaits, 0u);
    EXPECT_EQ(pacer.Wait({.MaxFrameLatency = 1, .Vsync = false, .LatencyPacing = SurfaceLatencyPacing::Enabled}), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.PacingWaits, 1u);
    EXPECT_EQ(_first.SleepModeCalls, 0u);
    EXPECT_EQ(_first.Sleeps, 0u);
}

TEST_F(SurfacePresenterTest, ReflexRejectsDuplicateIdsAndReleasesTheUnpresentedImage) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::Reflex};
    auto id = pacer.NextFrameId();
    const auto run = [&] {
        _frame = presenter->AcquireFrame(_request, id).Frame;
        EXPECT_TRUE(_frame.HasImage());
        EXPECT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        return presenter->Present(std::move(_frame));
    };
    ASSERT_EQ(run(), SurfacePresentStatus::Presented);
    const auto presents = _first.Presents;
    const auto releases = _first.Releases;
    EXPECT_EQ(run(), SurfacePresentStatus::Skipped);
    EXPECT_EQ(_first.Presents, presents);
    EXPECT_EQ(_first.Releases, releases + 1);
    id = pacer.NextFrameId();
    EXPECT_EQ(run(), SurfacePresentStatus::Presented);
    EXPECT_EQ(_first.LastPresentId, id);
}

TEST_F(SurfacePresenterTest, ReflexUsesFrameIdAndUpdatesModeWithoutReplacingChain) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::Reflex};
    auto current = pacer.NextFrameId();
    EXPECT_EQ(pacer.Wait(_request.Pacing, current), SurfacePacingStatus::Skipped);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::PendingSwapChain);
    for (int i = 0; i < 2; ++i) {
        _frame = presenter->AcquireFrame(_request, current).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
        EXPECT_EQ(_first.Sleeps, static_cast<uint32_t>(i));
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, current);
        EXPECT_EQ(_first.Creates, 1u);
        current = pacer.NextFrameId();
        _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
        EXPECT_EQ(pacer.Wait(_request.Pacing, current), SurfacePacingStatus::Ready);
        EXPECT_EQ(pacer.Wait(_request.Pacing, current), SurfacePacingStatus::Ready);
        EXPECT_TRUE(_first.SleepMode.Boost);
        EXPECT_EQ(_first.SleepMode.MinimumIntervalUs, 8334u);
    }
    _request.Pacing.LowLatency = {};
    _frame = presenter->AcquireFrame(_request, 0).Frame;
    EXPECT_TRUE(_frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_FALSE(_first.SleepMode.Enabled);
    EXPECT_EQ(_first.Creates, 2u);
}

TEST_F(SurfacePresenterTest, MissingExtensionFallsBackWithoutDoubleWaitingOrInventingAdmission) {
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::Reflex};
    EXPECT_FALSE(pacer.IsLowLatencySupported());
    _request.Pacing.Vsync = false;
    _frame = presenter->AcquireFrame(_request, 1).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Fallback);
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    auto poll = _request.Pacing;
    poll.WaitTimeoutMs = 0;
    _first.WaitStatus = VK_TIMEOUT;
    EXPECT_EQ(pacer.Wait(poll, 2), SurfacePacingStatus::TimedOut);
    EXPECT_EQ(_first.PacingTimeoutNs, 0u);
    _first.WaitStatus = VK_SUCCESS;
    EXPECT_EQ(pacer.Wait(_request.Pacing, 2), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.PacingWaits, 2u);
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_EQ(_first.PacingWaits, 2u);
    _first.SupportsPresentWait = false;
    _request.ForceRecreate = true;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_EQ(pacer.Wait(_request.Pacing, 3), SurfacePacingStatus::Skipped);
    EXPECT_EQ(_first.PacingWaits, 2u);
    EXPECT_EQ(_first.SleepModeCalls, 0u);
}

TEST_F(SurfacePresenterTest, UnsupportedReflexModeFallsBackToOneFrame) {
    _first.Reflex = true;
    _first.RejectLowLatencyChain = true;
    _request.Pacing.Vsync = false;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost};
    for (int i = 0; i < 3; ++i) {
        if (i) {
            EXPECT_EQ(pacer.Wait(_request.Pacing, i + 1), SurfacePacingStatus::Ready);
            EXPECT_EQ(_first.PacingWaits, static_cast<uint32_t>(i));
            _request.Pacing.LowLatency = {LowLatencyMode::Reflex, i == 2 ? 8334u : 0u};
        }
        _frame = presenter->AcquireFrame(_request, i + 1).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    }
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Fallback);
    EXPECT_EQ(_first.Creates, 2u);
    EXPECT_EQ(_first.SleepModeCalls, 0u);
    EXPECT_EQ(_first.PacingWaits, 2u);
}

TEST_F(SurfacePresenterTest, RejectedBoostDoesNotDisableReflexOffOrOtherIntervals) {
    _first.Reflex = true;
    _first.RejectedSleepMode = gpu::LatencySleepMode{true, true, 8334};
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    ASSERT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 2), SurfacePacingStatus::Skipped);
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    const auto creates = _first.Creates;
    const auto calls = _first.SleepModeCalls;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 3).Frame.HasImage());
    EXPECT_EQ(_first.Creates, creates);
    EXPECT_EQ(_first.SleepModeCalls, calls);

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 4).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.SleepMode, gpu::LatencySleepMode{});

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 5).Frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 4167};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 6).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{true, true, 4167}));
}

TEST_F(SurfacePresenterTest, RejectedReflexOffRetriesOnlyWhenTheIntervalChanges) {
    _first.Reflex = true;
    _first.RejectedSleepMode = gpu::LatencySleepMode{};
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.SleepModeCalls, 1u);

    _first.RejectedSleepMode.reset();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 2).Frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.SleepModeCalls, 1u);

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff, 8334};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 3).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.SleepModeCalls, 2u);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{false, false, 8334}));
}

TEST_F(SurfacePresenterTest, ReflexOffSwitchesWithoutRebuildingAndKeepsTelemetryActive) {
    _first.Reflex = true;
    _first.TimingSamples = {
        {.FrameId = 10, .InputSampleTimeUs = 100, .GpuRenderEndTimeUs = 200},
        {.FrameId = 11, .InputSampleTimeUs = 300, .GpuRenderEndTimeUs = 400},
        {.FrameId = 12, .InputSampleTimeUs = 500, .GpuRenderEndTimeUs = 600},
    };
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff, 8334};
    const auto drawAndPresent = [&](uint64_t frameId) {
        _frame = presenter->AcquireFrame(_request, frameId).Frame;
        EXPECT_TRUE(_frame.HasImage());
        EXPECT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, frameId);
    };

    // The first frame activates the chain after the input wait.
    EXPECT_EQ(pacer.Wait(_request.Pacing, 10), SurfacePacingStatus::Skipped);
    drawAndPresent(10);
    EXPECT_EQ(_first.Creates, 1u);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(pacer.GetEffectiveLowLatencyMode(), LowLatencyMode::ReflexOff);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{false, false, 8334}));
    EXPECT_EQ(_first.SleepModeCalls, 1u);
    EXPECT_EQ(_first.Sleeps, 0u);
    EXPECT_EQ(_first.PacingWaits, 0u);
    EXPECT_EQ(_first.MarkerCalls, 0u);
    array<gpu::LatencyTimingSample, 4> samples{};
    EXPECT_EQ(pacer.QueryTimings(samples), 3u);
    EXPECT_EQ(samples[0].FrameId, 10u);
    EXPECT_EQ(samples[2].GpuRenderEndTimeUs, 600u);

    // ReflexOff -> Reflex: same chain, low latency enabled.
    _request.Pacing.LowLatency = {LowLatencyMode::Reflex};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 11), SurfacePacingStatus::Ready);
    _request.Pacing.WaitTimeoutMs = 500;
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{true, false, 0}));
    EXPECT_EQ(_first.Sleeps, 1u);
    drawAndPresent(11);
    EXPECT_EQ(_first.Creates, 1u);

    // Reflex -> ReflexBoost: same chain, boost and interval updated.
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 12), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{true, true, 8334}));
    EXPECT_EQ(_first.Sleeps, 2u);
    drawAndPresent(12);
    EXPECT_EQ(_first.Creates, 1u);

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff, 8334};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 13), SurfacePacingStatus::Ready);
    EXPECT_EQ(pacer.Wait(_request.Pacing, 13), SurfacePacingStatus::Ready);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{false, false, 8334}));
    EXPECT_EQ(_first.Sleeps, 3u);
    EXPECT_EQ(_first.PacingWaits, 0u);
    pacer.SetMarker(13, gpu::LatencyMarker::SimulationStart);
    pacer.SetMarker(13, gpu::LatencyMarker::InputSample);
    drawAndPresent(13);
    EXPECT_EQ(_first.Creates, 1u);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.MarkerCalls, 4u);
    EXPECT_EQ(_first.LastMarkerFrameId, 13u);
    EXPECT_EQ(_first.LastMarker, gpu::LatencyMarker::PresentEnd);
    EXPECT_EQ(pacer.QueryTimings(samples), 3u);

    // A zero interval still calls Sleep, allowing driver overrides.
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 4167};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 14), SurfacePacingStatus::Ready);
    drawAndPresent(14);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{true, true, 4167}));
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    EXPECT_EQ(pacer.Wait(_request.Pacing, 15), SurfacePacingStatus::Ready);
    drawAndPresent(15);
    EXPECT_EQ(_first.SleepMode, (gpu::LatencySleepMode{false, false, 0}));
    EXPECT_EQ(_first.Creates, 1u);
    EXPECT_EQ(_first.SleepModeCalls, 6u);
    EXPECT_EQ(_first.Sleeps, 5u);
    EXPECT_EQ(_first.PacingWaits, 0u);

    // Switching back to Disabled retires and rebuilds a normal swap chain.
    _request.Pacing.LowLatency = {};
    _frame = presenter->AcquireFrame(_request).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    EXPECT_EQ(_first.Creates, 2u);
    const auto timingCallsBefore = _first.TimingCalls;
    EXPECT_EQ(pacer.QueryTimings(samples), 0u);
    EXPECT_EQ(_first.TimingCalls, timingCallsBefore);
}

TEST_F(SurfacePresenterTest, MarkersRequireSimulationStartOnTheCurrentTarget) {
    using Marker = gpu::LatencyMarker;
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::Reflex};
    const auto draw = [&](uint64_t id) {
        pacer.SetMarker(id, Marker::SimulationStart);
        _frame = presenter->AcquireFrame(_request, id).Frame;
        ASSERT_TRUE(_frame.HasImage());
        pacer.SetMarker(id, Marker::TriggerFlash);
        pacer.SetMarker(id, Marker::RenderSubmitStart);
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        pacer.SetMarker(id, Marker::RenderSubmitEnd);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, id);
    };
    draw(pacer.NextFrameId());
    EXPECT_EQ(_first.MarkerCalls, 0u);
    _first.FailAcquireOnce = true;
    draw(pacer.NextFrameId());
    EXPECT_TRUE(_first.UsedOldChain);
    EXPECT_EQ(_first.MarkerCalls, 1u);
    EXPECT_EQ(_first.LastMarker, Marker::SimulationStart);
    presenter->NotifyHidden();
    draw(pacer.NextFrameId());
    EXPECT_EQ(_first.MarkerCalls, 1u);
    draw(pacer.NextFrameId());
    EXPECT_EQ(_first.MarkerCalls, 7u);
    EXPECT_EQ(_first.LastMarker, Marker::PresentEnd);
}

TEST_F(SurfacePresenterTest, PresentMarkersWrapOnlyNativePresentsAndIgnoreDuplicates) {
    using Marker = gpu::LatencyMarker;
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    ASSERT_TRUE(presenter->AcquireFrame(_request, pacer.NextFrameId()).Frame.HasImage());
    const auto id = pacer.NextFrameId();
    pacer.SetMarker(id, Marker::TriggerFlash);
    pacer.SetMarker(id, Marker::InputSample);
    EXPECT_EQ(_first.MarkerCalls, 0u);
    pacer.SetMarker(id, Marker::SimulationStart);
    pacer.SetMarker(id, Marker::SimulationStart);
    pacer.SetMarker(id - 1, Marker::SimulationStart);
    pacer.SetMarker(id - 1, Marker::TriggerFlash);
    pacer.SetMarker(id + 1, Marker::InputSample);
    pacer.SetMarker(id, Marker::PresentEnd);
    EXPECT_EQ(_first.MarkerCalls, 1u);
    _frame = presenter->AcquireFrame(_request, id).Frame;
    ASSERT_TRUE(_frame.HasImage());
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Skipped);
    EXPECT_EQ(_first.MarkerCalls, 1u);

    _frame = presenter->AcquireFrame(_request, id).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    _first.OnMarker = [&] {
        EXPECT_EQ(_first.FencesCreated, 1u);
        EXPECT_EQ(_first.LastMarkerFrameId, id);
        EXPECT_EQ(_first.LastMarker, _first.Presents ? Marker::PresentEnd : Marker::PresentStart);
    };
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    _first.OnMarker = {};
    EXPECT_EQ(_first.MarkerCalls, 3u);
    pacer.SetMarker(id, Marker::PresentStart);
    pacer.SetMarker(id, Marker::PresentEnd);
    EXPECT_EQ(_first.MarkerCalls, 3u);

    const auto next = pacer.NextFrameId();
    pacer.SetMarker(next, Marker::SimulationStart);
    _frame = presenter->AcquireFrame(_request, next).Frame;
    ASSERT_TRUE(_frame.HasImage());
    ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
    pacer.SetMarker(next, Marker::PresentStart);
    EXPECT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    pacer.SetMarker(next, Marker::PresentEnd);
    EXPECT_EQ(_first.MarkerCalls, 6u);
}

TEST_F(SurfacePresenterTest, SwapChainReplacementDrainsInputMarkersBeforeRetiringTheChain) {
    _first.Reflex = true;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    pacer.SetMarker(1, gpu::LatencyMarker::SimulationStart);
    std::binary_semaphore entered{0};
    _first.OnMarker = [&] {
        entered.release();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while ((pacer.GetLowLatencyState() == LowLatencySessionState::Active) && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::PendingSwapChain);
        EXPECT_EQ(_first.ChainsDestroyed, 0u);
    };
    std::jthread input([&] { pacer.SetMarker(1, gpu::LatencyMarker::InputSample); });
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{5}));
    _request.ForceRecreate = true;
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    input.join();
    _first.OnMarker = {};
    pacer.SetMarker(1, gpu::LatencyMarker::TriggerFlash);
    EXPECT_EQ(_first.MarkerCalls, 2u);
    EXPECT_EQ(_first.ChainsDestroyed, 1u);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
}

TEST_F(SurfacePresenterTest, PacerQueryTimingsHandlesBoundsNoChainAndShutdownConcurrency) {
    array<gpu::LatencyTimingSample, 4> samples{};

    _first.Reflex = true;
    _first.TimingSamples = {
        {},
        {.FrameId = 1, .InputSampleTimeUs = 10},
        {.FrameId = 2, .InputSampleTimeUs = 20},
        {.FrameId = 3, .InputSampleTimeUs = 30},
    };
    _request.Pacing.LatencyPacing = SurfaceLatencyPacing::Disabled;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    EXPECT_EQ(pacer.QueryTimings(samples), 0u);
    EXPECT_EQ(pacer.QueryTimings({}), 0u);
    _frame = presenter->AcquireFrame(_request, 0).Frame;
    ASSERT_TRUE(_frame.HasImage());
    presenter->AbortFrame(std::move(_frame));
    EXPECT_EQ(pacer.QueryTimings(samples), 0u);
    EXPECT_EQ(_first.TimingCalls, 0u);

    _request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
    _frame = presenter->AcquireFrame(_request, 1).Frame;
    ASSERT_TRUE(_frame.HasImage());
    presenter->AbortFrame(std::move(_frame));
    EXPECT_EQ(pacer.QueryTimings({}), 0u);
    EXPECT_EQ(_first.TimingCalls, 0u);

    array<gpu::LatencyTimingSample, 2> partial{};
    EXPECT_EQ(pacer.QueryTimings(partial), 2u);
    EXPECT_EQ(partial[0].FrameId, 2u);
    EXPECT_EQ(partial[1].FrameId, 3u);
    EXPECT_FALSE(pacer.QueryTiming(0));
    const auto latest = pacer.QueryTiming(3);
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->InputSampleTimeUs, 30u);
    EXPECT_FALSE(pacer.QueryTiming(99));

    std::binary_semaphore entered{0}, release{0};
    _first.OnGetTimings = [&] {
        entered.release();
        EXPECT_TRUE(release.try_acquire_for(std::chrono::seconds{10}));
    };
    size_t concurrentCount = 0;
    std::atomic<bool> shutdownFinished = false;
    {
        std::jthread reader([&] { concurrentCount = pacer.QueryTimings(samples); });
        std::jthread stopper;
        // 包括断言失败路径，先放行查询，再由 jthread 析构等待两个线程退出。
        auto unblock = MakeScopeGuard([&]() noexcept { release.release(); });
        ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{5}));
        stopper = std::jthread([&] {
            presenter->Shutdown();
            shutdownFinished = true;
        });
        // Detach 先撤下遥测链，再等待已进入驱动的查询结束。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while ((pacer.GetLowLatencyState() == LowLatencySessionState::Active) && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        ASSERT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
        pacer.SetMarker(1, gpu::LatencyMarker::InputSample);
        EXPECT_EQ(_first.MarkerCalls, 0u);
        EXPECT_FALSE(shutdownFinished.load());
    }
    _first.OnGetTimings = {};
    EXPECT_EQ(concurrentCount, 4u);
    EXPECT_EQ(samples[0].FrameId, 0u);
    EXPECT_EQ(samples[3].FrameId, 3u);
    EXPECT_TRUE(shutdownFinished.load());
    const auto callsAfterShutdown = _first.TimingCalls;
    EXPECT_EQ(pacer.QueryTimings(samples), 0u);
    EXPECT_EQ(_first.TimingCalls, callsAfterShutdown);
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Disabled);
    EXPECT_EQ(pacer.Wait({.LatencyPacing = SurfaceLatencyPacing::Disabled}), SurfacePacingStatus::Skipped);
}

TEST_F(SurfacePresenterTest, ConcurrentTimingReadersShareTheEntireNativeQuerySafely) {
    _first.Reflex = true;
    _first.TimingSamples.resize(130);
    for (size_t i = 0; i < 130; ++i) _first.TimingSamples[i].FrameId = i + 1;
    _request.Pacing.LowLatency.Mode = LowLatencyMode::ReflexOff;
    auto presenter = Attach();
    const auto pacer = presenter->GetPacer();
    ASSERT_TRUE(presenter->AcquireFrame(_request, 1).Frame.HasImage());
    std::atomic_uint32_t readers{};
    _first.OnGetTimings = [&] {
        EXPECT_EQ(++readers, 1u);
        std::this_thread::yield();
        --readers;
    };
    const auto query = [pacer] {
        array<gpu::LatencyTimingSample, 120> samples{};
        for (int i = 0; i < 50; ++i) {
            ASSERT_EQ(pacer.QueryTimings(samples), samples.size());
            EXPECT_EQ(samples.front().FrameId, 11u);
            EXPECT_EQ(samples.back().FrameId, 130u);
        }
    };
    std::jthread reader(query);
    query();
    reader.join();
    EXPECT_EQ(_first.TimingCalls, 100u);
}

TEST_F(SurfacePresenterTest, ReflexOffFallbackPreservesWindowPacingWithoutRetrying) {
    for (bool hasExtension : {false, true}) {
        TestSurface surface;
        surface.Reflex = hasExtension;
        surface.RejectLowLatencyChain = hasExtension;
        auto device = make_shared<SurfaceDevice>(surface);
        device->EnableTextures = true;
        device->Queue.InspectSubmit = [](const gpu::CommandQueueSubmitDescriptor& desc) {
            for (const auto& signal : desc.SignalFences) signal.Target->Signal(signal.Value);
        };
        DeviceContext context{device, &device->Queue};
        auto pipeline = make_unique<SurfacePipeline>(context, 3);
        SurfaceFrame frame;
        pipeline->Setup = [&](RDGBuilder& graph, FrameSlot&) {
            if (frame.HasImage()) graph.AddClearColor(frame.ImportToGraph(graph), {0, 0, 0, 1});
        };
        auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 3).Unwrap();
        auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &surface}).Unwrap();
        const auto pacer = presenter->GetPacer();
        SurfaceFrameRequest request{.Width = 160, .Height = 120};
        request.Pacing.Vsync = !hasExtension;
        request.Pacing.LatencyPacing = hasExtension ? SurfaceLatencyPacing::Enabled : SurfaceLatencyPacing::Auto;
        request.Pacing.LowLatency.Mode = LowLatencyMode::ReflexOff;
        const uint32_t expectedCreates = hasExtension ? 2u : 1u;
        for (uint64_t i = 1; i <= 3; ++i) {
            EXPECT_EQ(pacer.NextFrameId(), i);
            EXPECT_EQ(pacer.Wait(request.Pacing, i), i == 1 ? SurfacePacingStatus::Skipped : SurfacePacingStatus::Ready);
            frame = presenter->AcquireFrame(request, i).Frame;
            ASSERT_TRUE(frame.HasImage());
            ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
            ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
            EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Fallback);
            EXPECT_EQ(surface.Creates, expectedCreates);
            EXPECT_EQ(surface.PacingWaits, i >= 3 ? 1u : 0u);
            EXPECT_EQ(surface.Sleeps, 0u);
            EXPECT_EQ(surface.LastPresentId, i);
        }
        presenter->Shutdown();
    }
}

TEST_F(SurfacePresenterTest, LatencyPacingModeControlsVulkanPresentWait) {
    _request.Pacing.MaxFrameLatency = 1;
    _request.Pacing.Vsync = false;
    _request.Pacing.LatencyPacing = SurfaceLatencyPacing::Enabled;
    auto presenter = Attach();
    for (int i = 0; i < 3; ++i) {
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_NE(_first.LastPresentId, 0u);
    }
    EXPECT_EQ(_first.PacingWaits, 2u);

    _request.Pacing.Vsync = true;
    _request.Pacing.LatencyPacing = SurfaceLatencyPacing::Disabled;
    _request.ForceRecreate = true;
    const uint32_t waitsBefore = _first.PacingWaits;
    for (int i = 0; i < 3; ++i) {
        _frame = presenter->AcquireFrame(_request).Frame;
        _request.ForceRecreate = false;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(_first.LastPresentId, 0u);
    }
    EXPECT_EQ(_first.PacingWaits, waitsBefore);
}

TEST_F(SurfacePresenterTest, PendingFencesBurstReusesAndTrimsExcessFences) {
    _request.Pacing.Vsync = false;
    auto presenter = Attach();
    auto draw = [&] {
        _frame = presenter->AcquireFrame(_request).Frame;
        ASSERT_TRUE(_frame.HasImage());
        ASSERT_EQ(_scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(_frame)), SurfacePresentStatus::Presented);
    };
    draw();
    _first.NotReadyFences = 20;
    for (int i = 0; i < 20; ++i) draw();
    EXPECT_GT(_first.FencesCreated, 10u);
    EXPECT_EQ(_first.FencesDestroyed, 0u);

    _first.NotReadyFences = 0;
    draw();
    draw();
    EXPECT_GT(_first.FencesDestroyed, 0u);
    EXPECT_LE(_first.FencesCreated - _first.FencesDestroyed, 10u);
    presenter->Shutdown();
    EXPECT_EQ(_first.FencesCreated, _first.FencesDestroyed);
}
#endif

#if defined(RADRAY_PLATFORM_WINDOWS)
class SurfacePresenterGpuTest : public gpu::test::BackendTest {};

struct TestWindow {
    HWND Handle{CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay Runtime WSI",
                                WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr)};
    ~TestWindow() {
        if (Handle) DestroyWindow(Handle);
    }
    bool Show() const {
        return Handle && SetWindowPos(Handle, HWND_BOTTOM, 0, 0, 0, 0,
                                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
};

#endif

#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_TEST_LINUX_WINDOW)
class FencedSurfacePipeline final : public SurfacePipeline {
public:
    FencedSurfacePipeline(DeviceContext& device, uint32_t slotCount) : SurfacePipeline(device, slotCount), _values(slotCount) {
        for (uint32_t i = 0; i < slotCount; ++i) _fences.push_back(device.GetDevice().CreateFence().Unwrap());
    }
    void Wait(FrameSlot& slot) noexcept override {
        _fences[slot.GetIndex()]->Wait(_values[slot.GetIndex()]);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        auto& value = _values[slot.GetIndex()];
        plan.AddSignalFence(_fences[slot.GetIndex()].get(), value + 1);
        if (BeforeGraph) {
            plan.PrependCommandBuffer(*BeforeGraph);
            BeforeGraph = nullptr;
        }
        if (!plan.Submit()) return false;
        ++value;
        return true;
    }
    Nullable<gpu::CommandBuffer*> BeforeGraph{nullptr};

private:
    vector<unique_ptr<gpu::Fence>> _fences;
    vector<uint64_t> _values;
};

#endif

#if defined(RADRAY_PLATFORM_WINDOWS)
TEST_P(SurfacePresenterGpuTest, StandaloneDrawRetiresCachedViewsBeforePresenterShutdown) {
    TestWindow window;
    ASSERT_TRUE(window.Show());
    auto& device = GetDevice();
    DeviceContext context{device.shared_from_this(), &gpu::test::DirectQueue(device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<FencedSurfacePipeline>(context, 2), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    auto frame = presenter->AcquireFrame({.Width = 128, .Height = 96, .Pacing = {.WaitTimeoutMs = 2000}}).Frame;
    ASSERT_TRUE(frame.HasImage());
    auto& slot = scheduler->BeginFrame();
    RDGTransientResourcePool pool{device};
    StagingBufferPool staging{device, 64};
    DynamicBufferArena uploads{device, 64};
    {
        RDGBuilder graph{slot};
        graph.AddClearColor(frame.ImportToGraph(graph), {0.25f, 0.5f, 0.75f, 1.0f});
        auto compiled = graph.Compile();
        ASSERT_TRUE(compiled);
        ASSERT_TRUE(compiled->Prepare(slot, pool, staging, uploads));
        auto* command = slot.AcquireCommandBuffer().Unwrap();
        command->Begin();
        ASSERT_TRUE(compiled->Record(*command));
        command->End();
        auto plan = compiled->CreateSubmitPlan({&command, 1});
        ASSERT_TRUE(plan.Submit(slot.GetQueue()));
        compiled->CommitSubmittedStates();
    }
    presenter->Present(std::move(frame));
    presenter->Shutdown();
    EXPECT_EQ(scheduler->BeginFrame().GetFrameId(), 1u);
}

TEST_P(SurfacePresenterGpuTest, LiveExternalViewRejectsReplacementAndRetryRecovers) {
    TestWindow window;
    ASSERT_TRUE(window.Show());
    auto& device = GetDevice();
    DeviceContext context{device.shared_from_this(), &gpu::test::DirectQueue(device)};
    auto scheduler = FrameScheduler::Create(context, make_unique<FencedSurfacePipeline>(context, 2), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .Pacing = {.WaitTimeoutMs = 2000}};
    auto frame = presenter->AcquireFrame(request).Frame;
    ASSERT_TRUE(frame.HasImage());
    auto* texture = frame.GetTexture().Get();
    auto view = device.CreateTextureView({texture, gpu::TextureDimension::Dim2D, frame.GetFormat(), {0, 1, 0, 1}, gpu::TextureViewUsage::RenderTarget}).Unwrap();
    presenter->AbortFrame(std::move(frame));

    request.Width = 192;
    request.ForceRecreate = GetParam() == gpu::GpuBackend::Vulkan;
    EXPECT_EQ(presenter->AcquireFrame(request).Status, SurfaceAcquireStatus::Unsupported);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_TRUE(texture->IsValid());
    EXPECT_EQ(view->GetDesc().Target, texture);
    view.reset();
    auto resized = presenter->AcquireFrame(request).Frame;
    ASSERT_TRUE(resized.HasImage());
    if (GetParam() == gpu::GpuBackend::D3D12) EXPECT_EQ(resized.GetWidth(), 192u);
}

#ifdef RADRAY_ENABLE_D3D12
class DxgiPresenterWindowTest : public gpu::test::GpuTest {};

TEST_F(DxgiPresenterWindowTest, AbortedFramesKeepAdmissionAcrossHdrChangesAndResize) {
    auto device = OpenDevice(gpu::GpuBackend::D3D12);
    if (!device) return;
    TestWindow window;
    ASSERT_TRUE(window.Show());
    DeviceContext context{device->shared_from_this(), &gpu::test::DirectQueue(*device.Get())};
    auto scheduler = FrameScheduler::Create(context, make_unique<FencedSurfacePipeline>(context, 2), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .Pacing = {.WaitTimeoutMs = 2000}};
    request.HdrMetadata = gpu::HdrMetadataDescriptor{.MaxMasteringLuminance = 1000};
    ASSERT_TRUE(presenter->AcquireFrame(request).Frame.HasImage());
    request.Pacing.WaitTimeoutMs = 0;
    request.Pacing.MaxFrameLatency = 1;
    request.HdrMetadata->MaxContentLightLevel = 650;
    ASSERT_TRUE(presenter->AcquireFrame(request).Frame.HasImage());
    request.HdrMetadata.reset();
    request.Pacing.Vsync = false;
    request.Width = 192;
    ASSERT_EQ(presenter->AcquireFrame(request).Frame.GetWidth(), 192u);
    auto hdr = request;
    hdr.Format = gpu::SwapChainFormat::BT2020_G2084_10BIT;
    hdr.Width = 240;
    {
        auto changed = presenter->AcquireFrame(hdr);
        if (changed.Status == SurfaceAcquireStatus::Acquired)
            EXPECT_EQ(changed.Frame.GetFormat(), gpu::TextureFormat::RGB10A2_UNORM);
        else
            EXPECT_EQ(changed.Status, SurfaceAcquireStatus::Unsupported);
    }
    auto recovered = presenter->AcquireFrame(request);
    ASSERT_TRUE(recovered.Frame.HasImage());
    EXPECT_EQ(recovered.Frame.GetWidth(), 192u);
    EXPECT_EQ(recovered.Frame.GetFormat(), gpu::TextureFormat::RGBA8_UNORM);
}

TEST_F(DxgiPresenterWindowTest, LatencyPacingToggleAndPacerWaitStayValidationClean) {
    auto device = OpenDevice(gpu::GpuBackend::D3D12);
    if (!device) return;
    TestWindow window;
    ASSERT_TRUE(window.Show());
    DeviceContext context{device->shared_from_this(), &gpu::test::DirectQueue(*device.Get())};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    SurfaceFrame frame;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(frame.ImportToGraph(graph), {0.1f, 0.2f, 0.3f, 1.0f});
    };
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .AllowTearing = true, .Pacing = {.WaitTimeoutMs = 2000, .Vsync = false}};
    request.Pacing.LatencyPacing = SurfaceLatencyPacing::Enabled;
    EXPECT_EQ(presenter->GetPacer().Wait(request.Pacing), SurfacePacingStatus::Ready);
    frame = presenter->AcquireFrame(request).Frame;
    ASSERT_TRUE(frame.HasImage());
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto firstPresent = presenter->Present(std::move(frame));
    if (firstPresent == SurfacePresentStatus::Presented) {
        EXPECT_EQ(presenter->GetPacer().Wait(request.Pacing), SurfacePacingStatus::Ready);
        request.Pacing.WaitTimeoutMs = 0;
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        presenter->AbortFrame(std::move(frame));
    }
    request.Pacing.WaitTimeoutMs = 2000;
    request.Pacing.LatencyPacing = SurfaceLatencyPacing::Auto;
    request.AllowTearing = false;
    request.Pacing.WaitTimeoutMs = 0;
    request.ResizeSettleFrames = 0;
    request.Width = 144;
    frame = presenter->AcquireFrame(request).Frame;
    ASSERT_TRUE(frame.HasImage());
    EXPECT_EQ(frame.GetWidth(), 144u);
    presenter->AbortFrame(std::move(frame));
    request.Pacing.WaitTimeoutMs = 2000;
    request.Pacing.LatencyPacing = SurfaceLatencyPacing::Disabled;
    request.Width = 160;
    frame = presenter->AcquireFrame(request).Frame;
    if (frame.HasImage()) {
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        (void)presenter->Present(std::move(frame));
    }
    request.Pacing.LatencyPacing = SurfaceLatencyPacing::Enabled;
    request.Width = 192;
    frame = presenter->AcquireFrame(request).Frame;
    if (frame.HasImage()) {
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        (void)presenter->Present(std::move(frame));
    }
    presenter->Shutdown();
}
#endif

#ifdef RADRAY_ENABLE_VULKAN
class VulkanPresenterWindowTest : public gpu::test::GpuTest {};

TEST_F(VulkanPresenterWindowTest, HdrUpdatesAndClearsRespectExtensionSupportAcrossGenerations) {
    auto device = OpenDevice(gpu::GpuBackend::Vulkan);
    if (!device) return;
    auto* native = dynamic_cast<vk::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device.Get()).Get());
    ASSERT_NE(native, nullptr);
    const auto api = native->Ftb;
    const bool hasHdr = native->HdrMetadata;
    auto restore = MakeScopeGuard([&] { native->Ftb = api; native->HdrMetadata = hasHdr; });
    TestWindow window;
    ASSERT_TRUE(window.Show());
    DeviceContext context{device->shared_from_this(), &gpu::test::DirectQueue(*device.Get())};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    SurfaceFrame frame;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) { graph.AddClearColor(frame.ImportToGraph(graph), {0, 0, 0, 1}); };
    for (bool enabled : {false, true}) {
        auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
        SurfaceFrameRequest request{.Width = 160, .Height = 120, .Pacing = {.WaitTimeoutMs = 2000}};
        auto draw = [&] {
            frame = presenter->AcquireFrame(request).Frame;
            ASSERT_TRUE(frame.HasImage());
            ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
            ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
        };
        native->HdrMetadata = enabled;
        const auto unexpected = +[](VkDevice, uint32_t, const VkSwapchainKHR*, const VkHdrMetadataEXT*) { ADD_FAILURE() << "unexpected metadata write"; };
        const auto initial = +[](VkDevice, uint32_t count, const VkSwapchainKHR*, const VkHdrMetadataEXT* hdr) {
            EXPECT_EQ(count, 1u);
            EXPECT_EQ(hdr->maxLuminance, 1000.0f);
        };
        const auto updated = +[](VkDevice, uint32_t count, const VkSwapchainKHR*, const VkHdrMetadataEXT* hdr) {
            EXPECT_EQ(count, 1u);
            EXPECT_EQ(hdr->maxContentLightLevel, 780.0f);
        };
        native->Ftb.vkSetHdrMetadataEXT = enabled ? initial : unexpected;
        request.HdrMetadata = gpu::HdrMetadataDescriptor{.MaxMasteringLuminance = 1000};
        ASSERT_NO_FATAL_FAILURE(draw());
        native->Ftb.vkCreateSwapchainKHR = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) {
            ADD_FAILURE() << "unexpected swap chain replacement";
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        };
        request.HdrMetadata->MaxContentLightLevel = 780;
        native->Ftb.vkSetHdrMetadataEXT = enabled ? updated : unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        native->Ftb.vkSetHdrMetadataEXT = unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        native->Ftb.vkCreateSwapchainKHR = api.vkCreateSwapchainKHR;
        request.ForceRecreate = true;
        native->Ftb.vkSetHdrMetadataEXT = enabled ? updated : unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        request.ForceRecreate = false;
        request.HdrMetadata.reset();
        native->Ftb.vkSetHdrMetadataEXT = unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        request.HdrMetadata = gpu::HdrMetadataDescriptor{.MaxContentLightLevel = -1};
        EXPECT_EQ(presenter->AcquireFrame(request).Status, SurfaceAcquireStatus::Unsupported);
    }
}

TEST_F(VulkanPresenterWindowTest, PersistentSuboptimalResolvesOnceUntilConfigurationChanges) {
    auto device = OpenDevice(gpu::GpuBackend::Vulkan);
    if (!device) return;
    auto* native = dynamic_cast<vk::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device.Get()).Get());
    ASSERT_NE(native, nullptr);
    const auto api = native->Ftb;
    const auto origPresentModes = vkGetPhysicalDeviceSurfacePresentModesKHR;
    auto restore = MakeScopeGuard([&] {
        native->Ftb = api;
        vkGetPhysicalDeviceSurfacePresentModesKHR = origPresentModes;
    });
    const auto suboptimalAcquire = +[](VkDevice dev, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
        const auto acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(dev, "vkAcquireNextImageKHR"));
        const auto vr = acquire(dev, chain, timeout, sem, fence, index);
        return vr == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : vr;
    };
    const auto forbidResolve = +[](VkPhysicalDevice, VkSurfaceKHR, uint32_t*, VkPresentModeKHR*) {
        ADD_FAILURE() << "unexpected SwapChainVulkan::Resolve during persistent SUBOPTIMAL";
        return VK_ERROR_SURFACE_LOST_KHR;
    };
    const auto forbidRecreate = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) {
        ADD_FAILURE() << "unexpected swap chain recreation";
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };

    TestWindow window;
    ASSERT_TRUE(window.Show());
    DeviceContext context{device->shared_from_this(), &gpu::test::DirectQueue(*device.Get())};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    SurfaceFrame frame;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) { graph.AddClearColor(frame.ImportToGraph(graph), {0, 0, 0, 1}); };
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .AllowTearing = true, .Pacing = {.WaitTimeoutMs = 2000, .Vsync = false}};
    auto draw = [&] {
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    };

    ASSERT_NO_FATAL_FAILURE(draw());
    native->Ftb.vkCreateSwapchainKHR = forbidRecreate;
    native->Ftb.vkAcquireNextImageKHR = suboptimalAcquire;
    // 第 1 帧观测到 SUBOPTIMAL，第 2 帧执行一次 Resolve 确认配置一致并锁存抑制。
    ASSERT_NO_FATAL_FAILURE(draw());
    ASSERT_NO_FATAL_FAILURE(draw());
    vkGetPhysicalDeviceSurfacePresentModesKHR = forbidResolve;
    for (int i = 0; i < 6; ++i) ASSERT_NO_FATAL_FAILURE(draw());

    // 恢复 VK_SUCCESS 后清除抑制；再次出现 SUBOPTIMAL 时应重新 Resolve 一次后再继续抑制。
    vkGetPhysicalDeviceSurfacePresentModesKHR = origPresentModes;
    native->Ftb.vkAcquireNextImageKHR = api.vkAcquireNextImageKHR;
    ASSERT_NO_FATAL_FAILURE(draw());
    native->Ftb.vkAcquireNextImageKHR = suboptimalAcquire;
    ASSERT_NO_FATAL_FAILURE(draw());
    ASSERT_NO_FATAL_FAILURE(draw());
    vkGetPhysicalDeviceSurfacePresentModesKHR = forbidResolve;
    for (int i = 0; i < 4; ++i) ASSERT_NO_FATAL_FAILURE(draw());

    // 显式 ForceRecreate 仍可突破抑制正常重建。
    vkGetPhysicalDeviceSurfacePresentModesKHR = origPresentModes;
    native->Ftb.vkCreateSwapchainKHR = api.vkCreateSwapchainKHR;
    request.ForceRecreate = true;
    ASSERT_NO_FATAL_FAILURE(draw());
    presenter->Shutdown();
}
#endif

TEST_P(SurfacePresenterGpuTest, SingleWindowLowLatencyResizeAndTelemetry) {
    TestWindow window;
    ASSERT_TRUE(window.Show());
    auto& device = GetDevice();
    DeviceContext context{device.shared_from_this(), &gpu::test::DirectQueue(device)};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    const auto pacer = presenter->GetPacer();
    if (!pacer.IsLowLatencySupported()) GTEST_SKIP() << "Hardware latency extension unavailable";
    SurfaceFrame frame;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(frame.ImportToGraph(graph), {0.25f, 0.5f, 0.75f, 1.0f});
    };
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .ResizeSettleFrames = 1, .Pacing = {.WaitTimeoutMs = 2000}};
    request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost, 8334};
    array<gpu::LatencyTimingSample, 64> timings{};
    size_t records{};
    for (int i = 0; i < 12; ++i) {
        if (i == 4) {
            ASSERT_TRUE(SetWindowPos(window.Handle, nullptr, 0, 0, 240, 180, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
            request.Width = 240;
            request.Height = 180;
        }
        if (i == 6) request.Pacing.LowLatency = {};
        if (i == 7) request.Pacing.LowLatency = {LowLatencyMode::Reflex};
        if (i == 8) presenter->NotifyHidden();
        if (i == 10) request.Pacing.LowLatency = {LowLatencyMode::ReflexOff};
        if (i == 11) request.Pacing.LowLatency = {LowLatencyMode::ReflexBoost};
        request.ForceRecreate = i == 5;
        const auto id = pacer.NextFrameId();
        const bool active = pacer.GetLowLatencyState() == LowLatencySessionState::Active;
        if (i == 1 && GetParam() == gpu::GpuBackend::D3D12) {
            auto poll = request.Pacing;
            poll.WaitTimeoutMs = 0;
            EXPECT_EQ(pacer.Wait(poll, id), SurfacePacingStatus::TimedOut);
        }
        const auto wait = pacer.Wait(request.Pacing, id);
        ASSERT_EQ(wait, active ? SurfacePacingStatus::Ready : SurfacePacingStatus::Skipped);
        pacer.SetMarker(id, gpu::LatencyMarker::SimulationStart);
        pacer.SetMarker(id, gpu::LatencyMarker::InputSample);
        pacer.SetMarker(id, gpu::LatencyMarker::SimulationEnd);
        frame = presenter->AcquireFrame(request, id).Frame;
        ASSERT_TRUE(frame.HasImage());
        if (pacer.GetLowLatencyState() == LowLatencySessionState::Fallback) GTEST_SKIP() << "Surface or mode not supported";
        ASSERT_EQ(pacer.GetLowLatencyState(), i == 6 ? LowLatencySessionState::Disabled : LowLatencySessionState::Active);
        EXPECT_EQ(pacer.GetEffectiveLowLatencyMode(), request.Pacing.LowLatency.Mode);
        pacer.SetMarker(id, gpu::LatencyMarker::RenderSubmitStart);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        pacer.SetMarker(id, gpu::LatencyMarker::RenderSubmitEnd);
        const auto result = presenter->Present(std::move(frame));
        if (result == SurfacePresentStatus::Skipped && gpu::test::IsInactiveTestDesktop()) GTEST_SKIP() << "Inactive desktop";
        EXPECT_EQ(result, SurfacePresentStatus::Presented);
        records = std::max(records, pacer.QueryTimings(timings));
    }
    EXPECT_GT(records, 0u);
    presenter->Shutdown();
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Disabled);
    EXPECT_EQ(pacer.GetEffectiveLowLatencyMode(), LowLatencyMode::Disabled);
    EXPECT_FALSE(device.IsDeviceLost());
}

#ifdef RADRAY_ENABLE_VULKAN
TEST_F(VulkanPresenterWindowTest, RejectedLatencyModeFallsBackAndForcedRecreationRecovers) {
    auto device = OpenDevice(gpu::GpuBackend::Vulkan);
    if (!device) return;
    auto* native = dynamic_cast<vk::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device.Get()).Get());
    ASSERT_NE(native, nullptr);
    TestWindow window;
    ASSERT_TRUE(window.Show());
    DeviceContext context{device->shared_from_this(), &gpu::test::DirectQueue(*device.Get())};
    auto scheduler = FrameScheduler::Create(context, make_unique<FencedSurfacePipeline>(context, 2), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, window.Handle}).Unwrap();
    const auto pacer = presenter->GetPacer();
    if (!pacer.IsLowLatencySupported()) GTEST_SKIP() << "VK_NV_low_latency2 unavailable";
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .Pacing = {.WaitTimeoutMs = 2000}};
    request.Pacing.LowLatency.Mode = LowLatencyMode::ReflexBoost;
    const auto original = native->Ftb.vkSetLatencySleepModeNV;
    auto restore = MakeScopeGuard([&] { native->Ftb.vkSetLatencySleepModeNV = original; });
    native->Ftb.vkSetLatencySleepModeNV = +[](VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV* mode) {
        EXPECT_TRUE(mode->lowLatencyBoost);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    };
    ASSERT_TRUE(presenter->AcquireFrame(request, pacer.NextFrameId()).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Fallback);
    native->Ftb.vkSetLatencySleepModeNV = original;
    ASSERT_TRUE(presenter->AcquireFrame(request, pacer.NextFrameId()).Frame.HasImage());
    EXPECT_NE(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
    request.ForceRecreate = true;
    ASSERT_TRUE(presenter->AcquireFrame(request, pacer.NextFrameId()).Frame.HasImage());
    EXPECT_EQ(pacer.GetLowLatencyState(), LowLatencySessionState::Active);
}
#endif

TEST_P(SurfacePresenterGpuTest, TwoNativeWindowsRenderAndOneClosesBetweenFrames) {
    TestWindow first, second;
    ASSERT_TRUE(first.Show());
    ASSERT_TRUE(second.Show());
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    auto a = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, first.Handle}).Unwrap();
    auto b = SurfacePresenter::Create(context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, second.Handle}).Unwrap();
    if (!gpu::test::IsInactiveTestDesktop()) {
        const auto display = a->GetDisplayDesc(203.0f);
        ASSERT_TRUE(display);
        EXPECT_GT(display->SdrWhiteLevelNits, 0.0f);
    }
    SurfaceFrame fa, fb;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        for (auto* frame : {&fa, &fb})
            if (frame->HasImage()) graph.AddClearColor(frame->ImportToGraph(graph), {0.25f, 0.5f, 0.75f, 1.0f});
    };
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .Pacing = {.WaitTimeoutMs = 1000}};
    ASSERT_EQ(a->AcquireFrame(request).Status, SurfaceAcquireStatus::Acquired);  // 临时令牌在提交图前自动取消
    for (int width : {160, 192, 224}) {
        ASSERT_TRUE(SetWindowPos(first.Handle, nullptr, 0, 0, width, 140, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        RECT rect{};
        ASSERT_TRUE(GetClientRect(first.Handle, &rect));
        request.Width = static_cast<uint32_t>(rect.right);
        request.Height = static_cast<uint32_t>(rect.bottom);
        request.Pacing.Vsync = width != 192;
        request.AllowTearing = true;
        fa = a->AcquireFrame(request).Frame;
        fb = b->AcquireFrame(request).Frame;
        ASSERT_TRUE(fa.HasImage() && fb.HasImage());
        EXPECT_EQ(fa.GetWidth(), request.Width);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        const auto statusA = a->Present(std::move(fa));
        const auto statusB = b->Present(std::move(fb));
        if (GetParam() == gpu::GpuBackend::D3D12 && gpu::test::IsInactiveTestDesktop() &&
            statusA == SurfacePresentStatus::Skipped && statusB == SurfacePresentStatus::Skipped) {
            EXPECT_EQ(a->AcquireFrame(request).Status, SurfaceAcquireStatus::Skipped);
            EXPECT_EQ(b->AcquireFrame(request).Status, SurfaceAcquireStatus::Skipped);
            EXPECT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
            a->Shutdown();
            b->Shutdown();
            return;
        }
        EXPECT_EQ(statusA, SurfacePresentStatus::Presented);
        EXPECT_EQ(statusB, SurfacePresentStatus::Presented);
    }
    a->Shutdown();
    DestroyWindow(std::exchange(first.Handle, nullptr));
    const array payload{byte{1}, byte{2}, byte{3}, byte{4}};
    auto upload = gpu::test::CreateUploadBuffer(device, payload, gpu::BufferUse::CopySource).Unwrap();
    auto readback = gpu::test::CreateReadbackBuffer(device, payload.size()).Unwrap();
    auto command = scheduler->BeginFrame().AcquireCommandBuffer();
    ASSERT_TRUE(command);
    command->Begin();
    gpu::test::Barrier(*command.Get(), {gpu::MakeBufferBarrier(upload.get(), gpu::BufferSyncState::HostWrite(), gpu::BufferSyncState::CopySource()),
                                        gpu::MakeBufferBarrier(readback.get(), gpu::BufferSyncState::Undefined(), gpu::BufferSyncState::CopyDest())});
    command->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, payload.size());
    gpu::test::Barrier(*command.Get(), {gpu::MakeBufferBarrier(readback.get(), gpu::BufferSyncState::CopyDest(), gpu::BufferSyncState::HostRead())});
    command->End();
    pipe.BeforeGraph = command;
    request.ForceRecreate = true;
    fb = b->AcquireFrame(request).Frame;
    ASSERT_TRUE(fb.HasImage());
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(b->Present(std::move(fb)), SurfacePresentStatus::Presented);
    b->Shutdown();
    EXPECT_EQ(gpu::test::MapAndRead(*readback), (vector<byte>{payload.begin(), payload.end()}));
}

INSTANTIATE_TEST_SUITE_P(Backends, SurfacePresenterGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);
#endif

#ifdef RADRAY_TEST_LINUX_WINDOW
class LinuxSurfacePresenterTest : public gpu::test::GpuTest, public testing::WithParamInterface<gpu::NativeSurfaceType> {};

TEST_P(LinuxSurfacePresenterTest, CancelThenPresentAcrossGenerations) {
    const bool wayland = GetParam() == gpu::NativeSurfaceType::Wayland;
    if (!std::getenv(wayland ? "WAYLAND_DISPLAY" : "DISPLAY")) GTEST_SKIP() << "Display unavailable";
    auto* device = OpenDevice(gpu::GpuBackend::Vulkan).Get();
    if (!device) return;
    const auto spec = wayland ? NativeWindowCreateDescriptor{WaylandWindowCreateDescriptor{.Title = "RadRay Presenter", .Width = 160, .Height = 120}}
                              : NativeWindowCreateDescriptor{XcbWindowCreateDescriptor{.Title = "RadRay Presenter", .Width = 160, .Height = 120}};
    auto window = NativeWindow::Create(spec).Unwrap();
    auto pump = NativeEventPump::Create(window->GetType()).Unwrap();
    ASSERT_TRUE(pump->Register(window.get()));
    auto handle = window->GetNativeHandler();
    DeviceContext context{shared_ptr<gpu::Device>{device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(*device)};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    auto presenter = SurfacePresenter::Create(context, *scheduler, {GetParam(), handle.Display, handle.Handle}).Unwrap();
    SurfaceFrame frame;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) { graph.AddClearColor(frame.ImportToGraph(graph), {0, 0.5f, 1, 1}); };
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .Pacing = {.WaitTimeoutMs = 2000}};
    ASSERT_EQ(presenter->AcquireFrame(request).Status, SurfaceAcquireStatus::Acquired);
    for (bool replace : {false, true, false}) {
        pump->DispatchEvents();
        request.ForceRecreate = replace;
        request.Pacing.Vsync = !replace;
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    }
    auto* native = dynamic_cast<vk::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device).Get());
    ASSERT_NE(native, nullptr);
    const auto api = native->Ftb;
    auto restore = MakeScopeGuard([&] { native->Ftb = api; });
    native->Ftb.vkAcquireNextImageKHR = +[](VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
        const auto acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(device, "vkAcquireNextImageKHR"));
        const auto result = acquire(device, chain, timeout, sem, fence, index);
        return result == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : result;
    };
    native->Ftb.vkCreateSwapchainKHR = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) {
        ADD_FAILURE() << "stretch resize has not settled";
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    // 稳定尺寸和拖动期间反复收到 SUBOPTIMAL 都应继续使用原链。
    for (uint32_t width : {160u, 160u, 160u, 200u, 240u, 280u, 280u}) {
        pump->DispatchEvents();
        request.Width = width;
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        EXPECT_EQ(frame.GetWidth(), 160u);
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    }
}
INSTANTIATE_TEST_SUITE_P(Protocols, LinuxSurfacePresenterTest, testing::ValuesIn(std::initializer_list<gpu::NativeSurfaceType>{
#ifdef RADRAY_ENABLE_XCB
                                                                   gpu::NativeSurfaceType::Xcb,
#endif
#ifdef RADRAY_ENABLE_WAYLAND
                                                                   gpu::NativeSurfaceType::Wayland,
#endif
                                                               }),
                         [](const auto& p) { return std::string(gpu::format_as(p.param)); });
#endif

}  // namespace
}  // namespace radray
