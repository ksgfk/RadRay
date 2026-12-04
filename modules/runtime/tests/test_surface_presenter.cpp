#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <limits>
#include <string>
#include <radray/gpu/swap_chain.h>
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
#include <radray/platform.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#endif
#if defined(RADRAY_TEST_LINUX_WINDOW)
#include <radray/window/native_window.h>
#endif
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_TEST_LINUX_WINDOW)
#include "../../gpu_impl/tests/gpu_test_fixture.h"
#endif

namespace radray {
// Keep the public class-key consistent across translation units (including the MSVC ABI).
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(error : 4099)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wmismatched-tags"
#endif
class RDGBackBufferImportDescriptor;
#if defined(_MSC_VER) && !defined(__clang__)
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
        const auto submit = plan.Build();
        Signals.assign(submit.VulkanSignalSemaphores.begin(), submit.VulkanSignalSemaphores.end());
        return RenderGraphFramePipeline::SubmitFrame(slot, plan);
    }
    vector<gpu::VulkanBinarySemaphore*> Signals;
    std::function<void(RDGBuilder&, FrameSlot&)> Setup;
};

#ifdef RADRAY_ENABLE_VULKAN
namespace vk = gpu::vulkan;

// 用设备分派表驱动真正的 Vulkan 交换链。探针的生命周期与本次测试相同。
struct TestSurface {
    VkResult AcquireStatus{VK_SUCCESS}, PresentStatus{VK_SUCCESS}, WaitStatus{VK_SUCCESS};
    uint32_t Creates{}, ChainsDestroyed{}, Releases{}, Presents{}, FenceWaits{}, PacingWaits{};
    uint32_t FencesCreated{}, FencesDestroyed{}, NotReadyFences{};
    uint64_t LastPresentId{};
    uint64_t PacingTimeoutNs{}, AcquireTimeoutNs{};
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
        auto& api = Native._ftb;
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
        auto desc = requested;
        desc.PresentQueue = &Queue;
        Native._presentWait = true;
        Native._swapChainMaintenance = !Probe.NeedsProof;
        auto chain = make_unique<vk::SwapChainVulkan>(&Native, nullptr, desc);
        chain->_chain = reinterpret_cast<VkSwapchainKHR>(new TestChainImages{desc.BackBufferCount});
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

class SurfaceDevice final : public test::FakeDevice {
public:
    explicit SurfaceDevice(TestSurface& surface) : _extension(surface) {}
    Nullable<unique_ptr<gpu::Fence>> CreateFence() noexcept override { return make_unique<TestFence>(); }
    gpu::GpuBackend GetBackend() noexcept override { return gpu::GpuBackend::Vulkan; }
    Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (!IsDeviceLost() && name == gpu::SwapChainExtension::ExtensionName()) return &_extension;
        return nullptr;
    }
    Nullable<unique_ptr<gpu::VulkanBinarySemaphore>> CreateVulkanBinarySemaphore() noexcept override {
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
    uint32_t SemaphoreCreates{}, FailSemaphore{};

private:
    TestExtension _extension;
};

class SurfacePresenterTest : public testing::Test {
protected:
    void SetUp() override {
        Device->EnableTextures = true;
        Device->Queue.InspectSubmit = [this](const gpu::CommandQueueSubmitDescriptor& desc) {
            if (desc.CmdBuffers.empty() && !desc.VulkanWaitSemaphores.empty()) {
                EXPECT_EQ(desc.VulkanWaitSemaphores.size(), 1u);
                EXPECT_EQ(desc.VulkanWaitSemaphores[0].DstStages, gpu::PipelineStage::AllCommands);
                Consumed.push_back(desc.VulkanWaitSemaphores[0].Target);
            }
            for (const auto& signal : desc.SignalFences) signal.Target->Signal(signal.Value);
        };
        auto pipeline = make_unique<SurfacePipeline>(Context, 3);
        Pipe = pipeline.get();
        Pipe->Setup = [this](RDGBuilder& graph, FrameSlot&) {
            if (Frame.HasImage()) graph.AddClearColor(Frame.ImportToGraph(graph), {0, 0, 0, 1});
        };
        Scheduler = FrameScheduler::Create(Context, std::move(pipeline), 3).Release();
        ASSERT_TRUE(Scheduler);
    }
    unique_ptr<SurfacePresenter> Attach(gpu::NativeSurfaceType type = gpu::NativeSurfaceType::Win32) {
        const gpu::NativeSurfaceHandle surface{type, type == gpu::NativeSurfaceType::Wayland ? &First : nullptr, &First};
        return SurfacePresenter::Create(Context, *Scheduler, surface).Unwrap();
    }
    TestSurface First;
    shared_ptr<SurfaceDevice> Device{make_shared<SurfaceDevice>(First)};
    DeviceContext Context{Device, &Device->Queue};
    SurfacePipeline* Pipe{};
    vector<gpu::VulkanBinarySemaphore*> Consumed;
    unique_ptr<FrameScheduler> Scheduler;
    SurfaceFrame Frame;
    SurfaceFrameRequest Request{.Width = 160, .Height = 120};
};

TEST_F(SurfacePresenterTest, AcquiringAndSkippingPreserveTheSchedulersSlot) {
    auto presenter = Attach();
    Request.WaitTimeoutMs = 0;
    First.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(First.AcquireTimeoutNs, 0u);
    EXPECT_FALSE(Scheduler->GetCurrentSlot());
    First.AcquireStatus = VK_SUCCESS;
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    EXPECT_FALSE(Scheduler->GetCurrentSlot());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);

    auto& slot = Scheduler->BeginFrame();
    First.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(Scheduler->GetCurrentSlot().Get(), &slot);
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
}

TEST_F(SurfacePresenterTest, ZeroBudgetDoesNotWaitForAnInFlightSlotOrReuseItsSemaphore) {
    auto presenter = Attach();
    Request.WaitTimeoutMs = 0;
    gpu::FenceSignalDescriptor pending{};
    const auto inspect = Device->Queue.InspectSubmit;
    Device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        ASSERT_EQ(desc.SignalFences.size(), 1u);
        pending = desc.SignalFences.front();
    };
    for (uint32_t i = 0; i < Scheduler->GetSlotCount(); ++i) {
        Frame = presenter->AcquireFrame(Request).Frame;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    }
    Device->Queue.InspectSubmit = inspect;
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_FALSE(Scheduler->GetCurrentSlot());
    EXPECT_EQ(First.Acquires.size(), Scheduler->GetSlotCount());
    ASSERT_TRUE(pending.Target->Signal(pending.Value));
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Acquired);
}

TEST_F(SurfacePresenterTest, StandaloneGraphCommitAuthorizesPresent) {
    TestSurface secondSurface;
    vector<gpu::FenceSignalDescriptor> pending;
    bool waited = false;
    auto presenter = Attach();
    auto second = SurfacePresenter::Create(Context, *Scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &secondSurface}).Unwrap();
    auto frame = presenter->AcquireFrame(Request).Frame;
    auto otherFrame = second->AcquireFrame(Request).Frame;
    ASSERT_TRUE(frame.HasImage() && otherFrame.HasImage());
    auto& slot = Scheduler->BeginFrame();
    RDGTransientResourcePool pool{*Device};
    StagingBufferPool staging{*Device, 64};
    DynamicBufferArena uploads{*Device, 64};
    auto original = Device->Queue.InspectSubmit;
    auto restore = MakeScopeGuard([&] { Device->Queue.InspectSubmit = std::move(original); });
    Device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& submit) {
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
        ASSERT_TRUE(slot.GetQueue().Submit(plan.Build()));
        compiled->CommitSubmittedStates();
    }
    ASSERT_EQ(pending.size(), 1u);
    for (auto signal : pending) {
        static_cast<TestFence*>(signal.Target)->OnWait = [&] {
            waited = true;
            for (auto completed : pending) completed.Target->Signal(completed.Value);
        };
    }
    EXPECT_FALSE(Scheduler->GetCurrentSlot());
    EXPECT_EQ(Scheduler->GetNextFrameId(), slot.GetFrameId() + 1);
    EXPECT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    EXPECT_EQ(second->Present(std::move(otherFrame)), SurfacePresentStatus::Presented);
    EXPECT_TRUE(Consumed.empty());
    Scheduler->WaitIdle();
    EXPECT_TRUE(waited);
    for (auto signal : pending) static_cast<TestFence*>(signal.Target)->OnWait = {};
}

TEST_F(SurfacePresenterTest, LegacyGenerationsSurviveUntilAReacquiredSuccessorCompletes) {
    First.NeedsProof = true;
    auto presenter = Attach();
    auto draw = [&] {
        Frame = presenter->AcquireFrame(Request).Frame;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    };
    draw();
    Request.ForceRecreate = true;
    draw();
    draw();
    EXPECT_EQ(First.ChainsDestroyed, 0u);
    Request.ForceRecreate = false;
    for (uint32_t i = 1; i < Request.BackBufferCount; ++i) draw();
    EXPECT_EQ(First.ChainsDestroyed, 0u);
    const auto inspect = Device->Queue.InspectSubmit;
    gpu::FenceSignalDescriptor pending{};
    Device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        ASSERT_EQ(desc.SignalFences.size(), 1u);
        pending = desc.SignalFences.front();
    };
    draw();
    Device->Queue.InspectSubmit = inspect;
    ASSERT_TRUE(pending.Target);
    First.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(First.ChainsDestroyed, 0u);
    ASSERT_TRUE(pending.Target->Signal(pending.Value));
    First.AcquireStatus = VK_SUCCESS;
    auto next = presenter->AcquireFrame(Request);
    ASSERT_TRUE(next.Frame.HasImage());
    EXPECT_EQ(First.ChainsDestroyed, 2u);
}

TEST_F(SurfacePresenterTest, OnlyASubmittedImportAuthorizesPresentation) {
    auto presenter = Attach();
    auto unused = presenter->AcquireFrame(Request);
    ASSERT_EQ(unused.Status, SurfaceAcquireStatus::Acquired);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(unused.Frame)), SurfacePresentStatus::Skipped);
    EXPECT_EQ(First.Presents, 0u);
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    EXPECT_EQ(Frame.GetWidth(), 160u);
    EXPECT_EQ(Frame.GetHeight(), 120u);
    EXPECT_EQ(Frame.GetFormat(), gpu::TextureFormat::RGBA8_UNORM);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    EXPECT_FALSE(Frame.HasImage());
    EXPECT_EQ(First.Presents, 1u);
}

TEST_F(SurfacePresenterTest, SkippedSurfaceAllowsOneOffscreenSubmission) {
    auto presenter = Attach();
    First.AcquireStatus = VK_NOT_READY;
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    int setups = 0;
    Pipe->Setup = [&](RDGBuilder&, FrameSlot&) { ++setups; };
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(setups, 1);
    EXPECT_EQ(First.Presents, 0u);
}

TEST_F(SurfacePresenterTest, DroppingATokenConsumesItsAcquireAndReleasesOrRetiresTheImage) {
    auto presenter = Attach();
    for (bool canRelease : {true, false}) {
        First.ReleaseSupported = canRelease;
        auto image = presenter->AcquireFrame(Request);
        ASSERT_EQ(image.Status, SurfaceAcquireStatus::Acquired);
    }
    ASSERT_EQ(Consumed.size(), First.Acquires.size());
    for (size_t i = 0; i < Consumed.size(); ++i)
        EXPECT_EQ(static_cast<vk::VulkanBinarySemaphoreVulkan*>(Consumed[i])->Native->_semaphore, First.Acquires[i]);
    EXPECT_EQ(First.Releases, 2u);
    auto image = presenter->AcquireFrame(Request);
    EXPECT_TRUE(image.Frame.HasImage());
    EXPECT_EQ(First.Creates, 2u);
    EXPECT_TRUE(First.UsedOldChain);
    EXPECT_EQ(First.Acquires.front(), First.Acquires.back());
    presenter->Shutdown();
    EXPECT_FALSE(image.Frame.HasImage());
    presenter->Shutdown();
}

TEST_F(SurfacePresenterTest, AbortingSubmittedImageConsumesRenderingSignal) {
    auto presenter = Attach();
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    presenter->AbortFrame(std::move(Frame));
    EXPECT_EQ(Consumed, Pipe->Signals);
    EXPECT_EQ(First.Presents, 0u);
}

TEST_F(SurfacePresenterTest, PartialSemaphoreAllocationCanRetryWithoutLosingSlotSync) {
    Device->FailSemaphore = Scheduler->GetSlotCount() + 2;
    auto presenter = Attach();
    EXPECT_EQ(presenter->AcquireFrame(Request).Status, SurfaceAcquireStatus::Skipped);
    EXPECT_EQ(First.ChainsDestroyed, 1u);
    EXPECT_TRUE(First.Acquires.empty());
    auto recovered = presenter->AcquireFrame(Request);
    EXPECT_EQ(recovered.Status, SurfaceAcquireStatus::Acquired);
    EXPECT_EQ(Device->SemaphoreCreates, Device->FailSemaphore + Request.BackBufferCount);
}

TEST_F(SurfacePresenterTest, AbandonedGraphCannotAuthorizePresentation) {
    auto presenter = Attach();
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    Pipe->Setup = [&](RDGBuilder&, FrameSlot& slot) {
        RDGBuilder discarded{slot};
        EXPECT_TRUE(Frame.ImportToGraph(discarded).IsValid());
    };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Skipped);
    EXPECT_EQ(First.Presents, 0u);
}

TEST_F(SurfacePresenterTest, OutOfDateRebuildsAndReacquiresInOneCall) {
    auto presenter = Attach();
    First.FailAcquireOnce = true;
    auto image = presenter->AcquireFrame(Request);
    EXPECT_EQ(image.Status, SurfaceAcquireStatus::Acquired);
    EXPECT_EQ(First.Creates, 2u);
    EXPECT_TRUE(First.UsedOldChain);
    EXPECT_TRUE(Consumed.empty());
}

TEST_F(SurfacePresenterTest, SurfaceLossRecreatesSurfaceWithoutPassingOldChain) {
    auto presenter = Attach();
    First.PresentStatus = VK_ERROR_SURFACE_LOST_KHR;
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Skipped);
    EXPECT_TRUE(presenter->AcquireFrame(Request).Frame.HasImage());
    EXPECT_EQ(First.Creates, 2u);
    EXPECT_FALSE(First.UsedOldChain);
}

TEST_F(SurfacePresenterTest, NonVsyncSkipsPresentIdsAndWaits) {
    Request.Vsync = false;
    Request.MaxFrameLatency = 1;
    auto presenter = Attach();
    for (unsigned i = 0; i < 3; ++i) {
        Frame = presenter->AcquireFrame(Request).Frame;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(First.LastPresentId, 0u);
    }
    EXPECT_EQ(First.PacingWaits, 0u);
}

TEST_F(SurfacePresenterTest, NativeAcquisitionUsesTheBudgetRemainingAfterPacing) {
    auto presenter = Attach();
    Request.WaitTimeoutMs = std::numeric_limits<uint64_t>::max();
    Request.MaxFrameLatency = 1;
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    ASSERT_TRUE(presenter->AcquireFrame(Request).Frame.HasImage());
    EXPECT_GT(First.PacingTimeoutNs, 0u);
    EXPECT_LT(First.AcquireTimeoutNs, First.PacingTimeoutNs);
}

class VulkanPresentIdTest : public testing::TestWithParam<bool> {};

TEST_P(VulkanPresentIdTest, NonzeroIdsIncreaseAcrossQueuedPresentsAndRemainRetryableOnFailure) {
    using Code = gpu::SwapChainResultCode;
    TestSurface surface;
    shared_ptr<gpu::Device> device = make_shared<SurfaceDevice>(surface);
    if (GetParam()) device = gpu::detail::CreateValidationDevice(device, {}).Unwrap();
    auto ext = device->GetExtension<gpu::SwapChainExtension>();
    ASSERT_TRUE(ext);
    auto chain = ext->CreateSwapChain({.PresentQueue = device->GetCommandQueue(gpu::QueueType::Direct, 0).Get(),
                                       .Surface = {gpu::NativeSurfaceType::Win32, nullptr, &surface}, .Width = 160, .Height = 120}).Value.Release();
    ASSERT_TRUE(chain);
    auto semaphore = device->CreateVulkanBinarySemaphore().Release();
    ASSERT_TRUE(semaphore);
    const auto acquire = [&] { return chain->Acquire({0, semaphore.get()}).Status; };
    const auto present = [&](uint64_t id) { return chain->Present({.Vulkan = gpu::VulkanPresentOptions{.PresentId = id}}).Status; };
    ASSERT_EQ(acquire(), Code::Ok);
    ASSERT_EQ(present(7), Code::Ok);
    ASSERT_EQ(acquire(), Code::Ok);
    ASSERT_EQ(present(0), Code::Ok);
    ASSERT_EQ(acquire(), Code::Ok);
    EXPECT_EQ(present(7), Code::InvalidArgument);
    EXPECT_EQ(present(6), Code::InvalidArgument);
    EXPECT_EQ(surface.Presents, 2u);
    surface.PresentStatus = VK_ERROR_OUT_OF_HOST_MEMORY;
    EXPECT_EQ(present(8), Code::Error);
    surface.PresentStatus = VK_SUBOPTIMAL_KHR;
    EXPECT_EQ(present(8), Code::Suboptimal);
    ASSERT_EQ(acquire(), Code::Ok);
    EXPECT_EQ(present(8), Code::InvalidArgument);
    surface.PresentStatus = VK_ERROR_OUT_OF_DATE_KHR;
    ASSERT_EQ(present(9), Code::OutOfDate);
    ASSERT_EQ(acquire(), Code::Ok);
    EXPECT_EQ(present(9), Code::InvalidArgument);
    surface.PresentStatus = VK_SUCCESS;
    EXPECT_EQ(present(10), Code::Ok);
}

INSTANTIATE_TEST_SUITE_P(Interfaces, VulkanPresentIdTest, testing::Bool(),
                         [](const auto& parameter) { return parameter.param ? "Validated" : "Raw"; });

TEST_F(SurfacePresenterTest, SuboptimalWaitDeliversAnImage) {
    Request.MaxFrameLatency = 1;
    auto presenter = Attach();
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    EXPECT_NE(First.LastPresentId, 0u);
    First.WaitStatus = VK_SUBOPTIMAL_KHR;
    EXPECT_TRUE(presenter->AcquireFrame(Request).Frame.HasImage());
    EXPECT_EQ(First.PacingWaits, 1u);
}

TEST_F(SurfacePresenterTest, OutOfDatePresentWaitsItsFenceOnRetirement) {
    auto presenter = Attach();
    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    First.PresentStatus = VK_ERROR_OUT_OF_DATE_KHR;
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Skipped);
    EXPECT_TRUE(presenter->AcquireFrame(Request).Frame.HasImage());
    EXPECT_EQ(First.FenceWaits, 1u);
    EXPECT_EQ(First.PacingWaits, 0u);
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
    auto pipeline = make_unique<SharedFencedPipeline>(Context, 3);
    auto& pipe = *pipeline;
    auto scheduler = FrameScheduler::Create(Context, std::move(pipeline), 3).Unwrap();
    TestSurface secondSurface;
    auto first = SurfacePresenter::Create(Context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &First}).Unwrap();
    auto second = SurfacePresenter::Create(Context, *scheduler, {gpu::NativeSurfaceType::Win32, nullptr, &secondSurface}).Unwrap();
    SurfaceFrame fa, fb;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(fa.ImportToGraph(graph), {0, 0, 0, 1});
        graph.AddClearColor(fb.ImportToGraph(graph), {1, 1, 1, 1});
    };
    uint32_t observedSignals = 0;
    const auto original = Device->Queue.InspectSubmit;
    Device->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        observedSignals = static_cast<uint32_t>(desc.SignalFences.size());
        original(desc);
    };
    for (int i = 0; i < 4; ++i) {
        fa = first->AcquireFrame(Request).Frame;
        fb = second->AcquireFrame(Request).Frame;
        ASSERT_TRUE(fa.HasImage() && fb.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        EXPECT_EQ(observedSignals, 1u);
        EXPECT_EQ(first->Present(std::move(fa)), SurfacePresentStatus::Presented);
        EXPECT_EQ(second->Present(std::move(fb)), SurfacePresentStatus::Presented);
    }
    first->Shutdown();
    second->Shutdown();
}

TEST_F(SurfacePresenterTest, WaitForPacingBeforeAcquireConsumesAdmissionWithoutDoubleWait) {
    Request.MaxFrameLatency = 1;
    Request.Vsync = true;
    auto presenter = Attach();
    EXPECT_EQ(presenter->WaitForPacing(Request), SurfacePacingStatus::Ready);
    EXPECT_EQ(First.PacingWaits, 0u);
    EXPECT_TRUE(First.Acquires.empty());

    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    EXPECT_EQ(First.Acquires.size(), 1u);

    EXPECT_EQ(presenter->WaitForPacing(Request), SurfacePacingStatus::Ready);
    EXPECT_EQ(First.PacingWaits, 1u);
    EXPECT_EQ(First.Acquires.size(), 1u);

    Frame = presenter->AcquireFrame(Request).Frame;
    ASSERT_TRUE(Frame.HasImage());
    EXPECT_EQ(First.PacingWaits, 1u);
    EXPECT_EQ(First.Acquires.size(), 2u);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
}

TEST_F(SurfacePresenterTest, LatencyPacingModeControlsVulkanPresentWait) {
    Request.MaxFrameLatency = 1;
    Request.Vsync = false;
    Request.LatencyPacing = SurfaceLatencyPacing::Enabled;
    auto presenter = Attach();
    for (int i = 0; i < 3; ++i) {
        Frame = presenter->AcquireFrame(Request).Frame;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
        EXPECT_NE(First.LastPresentId, 0u);
    }
    EXPECT_EQ(First.PacingWaits, 2u);

    Request.Vsync = true;
    Request.LatencyPacing = SurfaceLatencyPacing::Disabled;
    Request.ForceRecreate = true;
    const uint32_t waitsBefore = First.PacingWaits;
    for (int i = 0; i < 3; ++i) {
        Frame = presenter->AcquireFrame(Request).Frame;
        Request.ForceRecreate = false;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
        EXPECT_EQ(First.LastPresentId, 0u);
    }
    EXPECT_EQ(First.PacingWaits, waitsBefore);
}

TEST_F(SurfacePresenterTest, PendingFencesBurstReusesAndTrimsExcessFences) {
    Request.Vsync = false;
    auto presenter = Attach();
    auto draw = [&] {
        Frame = presenter->AcquireFrame(Request).Frame;
        ASSERT_TRUE(Frame.HasImage());
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(Frame)), SurfacePresentStatus::Presented);
    };
    draw();
    First.NotReadyFences = 20;
    for (int i = 0; i < 20; ++i) draw();
    EXPECT_GT(First.FencesCreated, 10u);
    EXPECT_EQ(First.FencesDestroyed, 0u);

    First.NotReadyFences = 0;
    draw();
    draw();
    EXPECT_GT(First.FencesDestroyed, 0u);
    EXPECT_LE(First.FencesCreated - First.FencesDestroyed, 10u);
    presenter->Shutdown();
    EXPECT_EQ(First.FencesCreated, First.FencesDestroyed);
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
    FencedSurfacePipeline(DeviceContext& device, uint32_t slotCount) : SurfacePipeline(device, slotCount), Values(slotCount) {
        for (uint32_t i = 0; i < slotCount; ++i) Fences.push_back(device.GetDevice().CreateFence().Unwrap());
    }
    void Wait(FrameSlot& slot) noexcept override {
        Fences[slot.GetIndex()]->Wait(Values[slot.GetIndex()]);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        auto& value = Values[slot.GetIndex()];
        plan.AddSignalFence(Fences[slot.GetIndex()].get(), value + 1);
        auto desc = plan.Build();
        vector<gpu::CommandBuffer*> commands;
        if (BeforeGraph) {
            commands.push_back(BeforeGraph.Get());
            commands.insert(commands.end(), desc.CmdBuffers.begin(), desc.CmdBuffers.end());
            desc.CmdBuffers = commands;
            BeforeGraph = nullptr;
        }
        if (!slot.GetQueue().Submit(desc)) return false;
        ++value;
        return true;
    }
    Nullable<gpu::CommandBuffer*> BeforeGraph{nullptr};

private:
    vector<unique_ptr<gpu::Fence>> Fences;
    vector<uint64_t> Values;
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
    auto frame = presenter->AcquireFrame({.Width = 128, .Height = 96, .WaitTimeoutMs = 2000}).Frame;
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
        ASSERT_TRUE(slot.GetQueue().Submit(plan.Build()));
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
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .WaitTimeoutMs = 2000};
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
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .WaitTimeoutMs = 2000};
    request.HdrMetadata = gpu::HdrMetadataDescriptor{.MaxMasteringLuminance = 1000};
    ASSERT_TRUE(presenter->AcquireFrame(request).Frame.HasImage());
    request.WaitTimeoutMs = 0;
    request.MaxFrameLatency = 1;
    request.HdrMetadata->MaxContentLightLevel = 650;
    ASSERT_TRUE(presenter->AcquireFrame(request).Frame.HasImage());
    request.HdrMetadata.reset();
    request.Vsync = false;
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

TEST_F(DxgiPresenterWindowTest, LatencyPacingToggleAndWaitForPacingStayValidationClean) {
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
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .WaitTimeoutMs = 2000, .Vsync = false, .AllowTearing = true};
    request.LatencyPacing = SurfaceLatencyPacing::Enabled;
    EXPECT_EQ(presenter->WaitForPacing(request), SurfacePacingStatus::Ready);
    frame = presenter->AcquireFrame(request).Frame;
    ASSERT_TRUE(frame.HasImage());
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto firstPresent = presenter->Present(std::move(frame));
    if (firstPresent == SurfacePresentStatus::Presented) {
        EXPECT_EQ(presenter->WaitForPacing(request), SurfacePacingStatus::Ready);
        request.WaitTimeoutMs = 0;
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        presenter->AbortFrame(std::move(frame));
    }
    request.WaitTimeoutMs = 2000;
    request.LatencyPacing = SurfaceLatencyPacing::Disabled;
    request.Width = 160;
    frame = presenter->AcquireFrame(request).Frame;
    if (frame.HasImage()) {
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        (void)presenter->Present(std::move(frame));
    }
    request.LatencyPacing = SurfaceLatencyPacing::Enabled;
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
    const auto api = native->_ftb;
    const bool hasHdr = native->_hdrMetadata;
    auto restore = MakeScopeGuard([&] { native->_ftb = api; native->_hdrMetadata = hasHdr; });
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
        SurfaceFrameRequest request{.Width = 160, .Height = 120, .WaitTimeoutMs = 2000};
        auto draw = [&] {
            frame = presenter->AcquireFrame(request).Frame;
            ASSERT_TRUE(frame.HasImage());
            ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
            ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
        };
        native->_hdrMetadata = enabled;
        const auto unexpected = +[](VkDevice, uint32_t, const VkSwapchainKHR*, const VkHdrMetadataEXT*) { ADD_FAILURE() << "unexpected metadata write"; };
        const auto initial = +[](VkDevice, uint32_t count, const VkSwapchainKHR*, const VkHdrMetadataEXT* hdr) {
            EXPECT_EQ(count, 1u);
            EXPECT_EQ(hdr->maxLuminance, 1000.0f);
        };
        const auto updated = +[](VkDevice, uint32_t count, const VkSwapchainKHR*, const VkHdrMetadataEXT* hdr) {
            EXPECT_EQ(count, 1u);
            EXPECT_EQ(hdr->maxContentLightLevel, 780.0f);
        };
        native->_ftb.vkSetHdrMetadataEXT = enabled ? initial : unexpected;
        request.HdrMetadata = gpu::HdrMetadataDescriptor{.MaxMasteringLuminance = 1000};
        ASSERT_NO_FATAL_FAILURE(draw());
        native->_ftb.vkCreateSwapchainKHR = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) {
            ADD_FAILURE() << "unexpected swap chain replacement";
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        };
        request.HdrMetadata->MaxContentLightLevel = 780;
        native->_ftb.vkSetHdrMetadataEXT = enabled ? updated : unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        native->_ftb.vkSetHdrMetadataEXT = unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        native->_ftb.vkCreateSwapchainKHR = api.vkCreateSwapchainKHR;
        request.ForceRecreate = true;
        native->_ftb.vkSetHdrMetadataEXT = enabled ? updated : unexpected;
        ASSERT_NO_FATAL_FAILURE(draw());
        request.ForceRecreate = false;
        request.HdrMetadata.reset();
        native->_ftb.vkSetHdrMetadataEXT = unexpected;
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
    const auto api = native->_ftb;
    const auto origPresentModes = vkGetPhysicalDeviceSurfacePresentModesKHR;
    auto restore = MakeScopeGuard([&] {
        native->_ftb = api;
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
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .WaitTimeoutMs = 2000, .Vsync = false, .AllowTearing = true};
    auto draw = [&] {
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    };

    ASSERT_NO_FATAL_FAILURE(draw());
    native->_ftb.vkCreateSwapchainKHR = forbidRecreate;
    native->_ftb.vkAcquireNextImageKHR = suboptimalAcquire;
    // 第 1 帧观测到 SUBOPTIMAL，第 2 帧执行一次 Resolve 确认配置一致并锁存抑制。
    ASSERT_NO_FATAL_FAILURE(draw());
    ASSERT_NO_FATAL_FAILURE(draw());
    vkGetPhysicalDeviceSurfacePresentModesKHR = forbidResolve;
    for (int i = 0; i < 6; ++i) ASSERT_NO_FATAL_FAILURE(draw());

    // 恢复 VK_SUCCESS 后清除抑制；再次出现 SUBOPTIMAL 时应重新 Resolve 一次后再继续抑制。
    vkGetPhysicalDeviceSurfacePresentModesKHR = origPresentModes;
    native->_ftb.vkAcquireNextImageKHR = api.vkAcquireNextImageKHR;
    ASSERT_NO_FATAL_FAILURE(draw());
    native->_ftb.vkAcquireNextImageKHR = suboptimalAcquire;
    ASSERT_NO_FATAL_FAILURE(draw());
    ASSERT_NO_FATAL_FAILURE(draw());
    vkGetPhysicalDeviceSurfacePresentModesKHR = forbidResolve;
    for (int i = 0; i < 4; ++i) ASSERT_NO_FATAL_FAILURE(draw());

    // 显式 ForceRecreate 仍可突破抑制正常重建。
    vkGetPhysicalDeviceSurfacePresentModesKHR = origPresentModes;
    native->_ftb.vkCreateSwapchainKHR = api.vkCreateSwapchainKHR;
    request.ForceRecreate = true;
    ASSERT_NO_FATAL_FAILURE(draw());
    presenter->Shutdown();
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
        const auto display = a->GetDisplayDesc();
        ASSERT_TRUE(display);
        EXPECT_GT(display->SdrWhiteLevelNits, 0.0f);
    }
    SurfaceFrame fa, fb;
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        for (auto* frame : {&fa, &fb})
            if (frame->HasImage()) graph.AddClearColor(frame->ImportToGraph(graph), {0.25f, 0.5f, 0.75f, 1.0f});
    };
    SurfaceFrameRequest request{.Width = 128, .Height = 96, .ResizeSettleFrames = 1, .WaitTimeoutMs = 1000};
    ASSERT_EQ(a->AcquireFrame(request).Status, SurfaceAcquireStatus::Acquired);  // 临时令牌在提交图前自动取消
    for (int width : {160, 192, 224}) {
        ASSERT_TRUE(SetWindowPos(first.Handle, nullptr, 0, 0, width, 140, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        RECT rect{};
        ASSERT_TRUE(GetClientRect(first.Handle, &rect));
        request.Width = static_cast<uint32_t>(rect.right);
        request.Height = static_cast<uint32_t>(rect.bottom);
        request.Vsync = width != 192;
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
    gpu::test::Barrier(*command.Get(), {gpu::BarrierBufferDescriptor{upload.get(), gpu::BufferState::HostWrite, gpu::BufferState::CopySource},
                                       gpu::BarrierBufferDescriptor{readback.get(), gpu::BufferState::Undefined, gpu::BufferState::CopyDestination}});
    command->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, payload.size());
    gpu::test::Barrier(*command.Get(), {gpu::BarrierBufferDescriptor{readback.get(), gpu::BufferState::CopyDestination, gpu::BufferState::HostRead}});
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
    SurfaceFrameRequest request{.Width = 160, .Height = 120, .WaitTimeoutMs = 2000};
    ASSERT_EQ(presenter->AcquireFrame(request).Status, SurfaceAcquireStatus::Acquired);
    for (bool replace : {false, true, false}) {
        pump->DispatchEvents();
        request.ForceRecreate = replace;
        request.Vsync = !replace;
        frame = presenter->AcquireFrame(request).Frame;
        ASSERT_TRUE(frame.HasImage());
        ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(presenter->Present(std::move(frame)), SurfacePresentStatus::Presented);
    }
    auto* native = dynamic_cast<vk::DeviceVulkan*>(gpu::detail::UnwrapValidationObject(device).Get());
    ASSERT_NE(native, nullptr);
    const auto api = native->_ftb;
    auto restore = MakeScopeGuard([&] { native->_ftb = api; });
    native->_ftb.vkAcquireNextImageKHR = +[](VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index) {
        const auto acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(device, "vkAcquireNextImageKHR"));
        const auto result = acquire(device, chain, timeout, sem, fence, index);
        return result == VK_SUCCESS ? VK_SUBOPTIMAL_KHR : result;
    };
    native->_ftb.vkCreateSwapchainKHR = +[](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) {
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
