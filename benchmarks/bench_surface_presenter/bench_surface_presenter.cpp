#include <benchmark/benchmark.h>

#include <cstdint>
#include <functional>
#include <utility>

#include <radray/gpu/swap_chain.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu/types.h>
#include <radray/profiler.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/rdg.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/runtime/surface_presenter.h>
#include "test_fakes.h"
#ifdef RADRAY_ENABLE_VULKAN
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#endif

namespace radray {
namespace {

#ifdef RADRAY_ENABLE_VULKAN
namespace vk = gpu::vulkan;

struct FakeVkProbe {
    uint32_t Acquires{};
    uint32_t Presents{};
    uint32_t FenceCreates{};
    uint32_t FenceDestroys{};
    uint32_t NotReadyBudget{};
    bool Maintenance1{true};
    bool PresentWait{true};
};

struct FakeVkImages {
    uint32_t Count{};
    uint32_t Next{};
};

class FakeVkExtension final : public gpu::SwapChainExtension {
public:
    explicit FakeVkExtension(FakeVkProbe& probe)
        : Probe(probe),
          Native(&Instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&probe)),
          Queue(&Native, reinterpret_cast<VkQueue>(&probe), {}, gpu::QueueType::Direct, VK_QUEUE_GRAPHICS_BIT, {1, 1, 1}, 0) {
        auto& api = Native.Ftb;
        api.vkDestroyDevice = +[](VkDevice, const VkAllocationCallbacks*) {};
        api.vkDestroySemaphore = +[](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
        api.vkQueueWaitIdle = +[](VkQueue) { return VK_SUCCESS; };
        api.vkAcquireNextImageKHR = +[](VkDevice device, VkSwapchainKHR chain, uint64_t, VkSemaphore, VkFence, uint32_t* index) {
            auto& p = *reinterpret_cast<FakeVkProbe*>(device);
            ++p.Acquires;
            auto& imgs = *reinterpret_cast<FakeVkImages*>(chain);
            *index = imgs.Next++ % imgs.Count;
            return VK_SUCCESS;
        };
        api.vkGetSwapchainImagesKHR = +[](VkDevice, VkSwapchainKHR chain, uint32_t* count, VkImage* images) {
            *count = reinterpret_cast<FakeVkImages*>(chain)->Count;
            if (images) {
                for (uint32_t i = 0; i < *count; ++i) images[i] = reinterpret_cast<VkImage>(uintptr_t{1} + i);
            }
            return VK_SUCCESS;
        };
        api.vkDestroySwapchainKHR = +[](VkDevice, VkSwapchainKHR chain, const VkAllocationCallbacks*) {
            delete reinterpret_cast<FakeVkImages*>(chain);
        };
        api.vkReleaseSwapchainImagesEXT = +[](VkDevice, const VkReleaseSwapchainImagesInfoEXT*) { return VK_SUCCESS; };
        api.vkQueuePresentKHR = +[](VkQueue queue, const VkPresentInfoKHR*) {
            ++reinterpret_cast<FakeVkProbe*>(queue)->Presents;
            return VK_SUCCESS;
        };
        api.vkWaitForPresentKHR = +[](VkDevice, VkSwapchainKHR, uint64_t, uint64_t) { return VK_SUCCESS; };
        api.vkCreateFence = +[](VkDevice device, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
            auto& p = *reinterpret_cast<FakeVkProbe*>(device);
            ++p.FenceCreates;
            *fence = reinterpret_cast<VkFence>(uintptr_t{0x1000} + p.FenceCreates);
            return VK_SUCCESS;
        };
        api.vkGetFenceStatus = +[](VkDevice device, VkFence) {
            auto& p = *reinterpret_cast<FakeVkProbe*>(device);
            if (p.NotReadyBudget > 0) {
                --p.NotReadyBudget;
                return VK_NOT_READY;
            }
            return VK_SUCCESS;
        };
        api.vkResetFences = +[](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
        api.vkWaitForFences = +[](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; };
        api.vkDestroyFence = +[](VkDevice device, VkFence, const VkAllocationCallbacks*) {
            ++reinterpret_cast<FakeVkProbe*>(device)->FenceDestroys;
        };
    }

    gpu::SwapChainSurfaceSupport QuerySurfaceSupport(gpu::CommandQueue*, const gpu::NativeSurfaceHandle&) const noexcept override {
        return {.Status = gpu::SwapChainResultCode::Ok, .CanPresent = true};
    }
    gpu::SwapChainCreateResult CreateSwapChain(const gpu::SwapChainDescriptor& requested) noexcept override {
        auto desc = requested;
        desc.PresentQueue = &Queue;
        Native.PresentId = Probe.PresentWait;
        Native.PresentWait = Probe.PresentWait;
        Native.SwapChainMaintenance = Probe.Maintenance1;
        auto chain = make_unique<vk::SwapChainVulkan>(&Native, nullptr, desc);
        chain->Chain = reinterpret_cast<VkSwapchainKHR>(new FakeVkImages{desc.BackBufferCount});
        if (chain->CreateImages(VK_FORMAT_R8G8B8A8_UNORM, gpu::TextureFormat::RGBA8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != VK_SUCCESS)
            return {.Status = gpu::SwapChainResultCode::Error};
        return {.Status = gpu::SwapChainResultCode::Ok, .Value = std::move(chain)};
    }

    FakeVkProbe& Probe;
    vk::InstanceVulkanImpl Instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    vk::DeviceVulkan Native;
    vk::QueueVulkan Queue;
};

class BenchFakeFence final : public gpu::Fence {
public:
    bool Signal(uint64_t value) noexcept override {
        Value = value;
        return true;
    }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}
    gpu::FenceStatus WaitForStatus(uint64_t value, uint64_t) noexcept override {
        return Value >= value ? gpu::FenceStatus::Completed : gpu::FenceStatus::Timeout;
    }
    uint64_t GetCompletedValue() const noexcept override { return Value; }
    void Wait(uint64_t) noexcept override {}
    uint64_t Value{};
};

class BenchFakeVkDevice final : public test::FakeDevice, public test::FakeVulkanExtensionBase {
public:
    explicit BenchFakeVkDevice(FakeVkProbe& probe) : _ext(probe) { EnableTextures = true; }
    Nullable<unique_ptr<gpu::Fence>> CreateFence() noexcept override { return make_unique<BenchFakeFence>(); }
    gpu::GpuBackend GetBackend() noexcept override { return gpu::GpuBackend::Vulkan; }
    Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (name == gpu::VulkanExtension::ExtensionName()) return this;
        return name == gpu::SwapChainExtension::ExtensionName() ? &_ext : nullptr;
    }
    bool Submit(gpu::CommandQueue* queue, const gpu::CommandQueueSubmitDescriptor& desc, const gpu::VulkanSubmitDescriptor&) noexcept override {
        return queue == &Queue && queue->Submit(desc);
    }
    Nullable<unique_ptr<gpu::VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override {
        ++_semId;
        return make_unique<vk::VulkanBinarySemaphoreVulkan>(
            make_unique<vk::LegacySemaphoreVulkan>(&_ext.Native, reinterpret_cast<VkSemaphore>(uintptr_t{_semId})));
    }
    Nullable<unique_ptr<gpu::CommandBuffer>> CreateCommandBuffer(gpu::CommandAllocator*) noexcept override {
        class Cmd final : public test::FakeCommandBuffer {
            Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> BeginRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept override {
                return make_unique<test::RecordingEncoder>();
            }
        };
        return make_unique<Cmd>();
    }
    FakeVkExtension _ext;
    uint32_t _semId{};
};

class BenchPipeline final : public RenderGraphFramePipeline {
public:
    using RenderGraphFramePipeline::RenderGraphFramePipeline;
    void Wait(FrameSlot& slot) noexcept override { slot.WaitCompletion(); }
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        if (Setup) Setup(graph, slot);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        if (auto sig = slot.ReserveCompletionSignal()) plan.AddSignalFence(sig->Target, sig->Value);
        return RenderGraphFramePipeline::SubmitFrame(slot, plan);
    }
    std::function<void(RDGBuilder&, FrameSlot&)> Setup;
};

void BM_RawAcquirePresent(benchmark::State& state) {
    FakeVkProbe probe{};
    auto dev = make_shared<BenchFakeVkDevice>(probe);
    auto ext = dev->GetExtension<gpu::SwapChainExtension>();
    auto chain = ext->CreateSwapChain({
        .PresentQueue = &dev->Queue,
        .Surface = {gpu::NativeSurfaceType::Win32, nullptr, &probe},
        .Width = 256,
        .Height = 256,
        .BackBufferCount = 3,
        .Vsync = false,
    }).Value.Release();
    auto vulkan = dev->GetExtension<gpu::VulkanExtension>();
    auto acq = vulkan->CreateBinarySemaphore().Release();
    auto rel = vulkan->CreateBinarySemaphore().Release();
    for (int i = 0; i < 64; ++i) {
        (void)chain->Acquire({.TimeoutMs = 100, .VulkanAcquireSemaphore = acq.get()});
        (void)chain->Present({.Vulkan = gpu::VulkanPresentOptions{.WaitSemaphore = rel.get()}});
    }
    for (auto _ : state) {
        auto a = chain->Acquire({.TimeoutMs = 100, .VulkanAcquireSemaphore = acq.get()});
        auto p = chain->Present({.Vulkan = gpu::VulkanPresentOptions{.WaitSemaphore = rel.get()}});
        benchmark::DoNotOptimize(a.BackBufferIndex);
        benchmark::DoNotOptimize(p.Status);
    }
    state.SetItemsProcessed(state.iterations());
}

void BM_PresenterSteady(benchmark::State& state, bool vsync, bool maint1, bool explicitPacing, uint32_t burstFences) {
    FakeVkProbe probe{};
    probe.Maintenance1 = maint1;
    auto dev = make_shared<BenchFakeVkDevice>(probe);
    dev->Queue.InspectSubmit = [](const gpu::CommandQueueSubmitDescriptor& desc) {
        for (const auto& s : desc.SignalFences) s.Target->Signal(s.Value);
    };
    DeviceContext ctx{dev, &dev->Queue};
    auto pipe = make_unique<BenchPipeline>(ctx, 3);
    auto* pipePtr = pipe.get();
    auto sched = FrameScheduler::Create(ctx, std::move(pipe), 3).Unwrap();
    auto presenter = SurfacePresenter::Create(ctx, *sched, {gpu::NativeSurfaceType::Win32, nullptr, &probe}).Unwrap();
    SurfaceFrame frame;
    pipePtr->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(frame.ImportToGraph(graph), {0, 0, 0, 1});
    };
    const auto pacer = presenter->GetPacer();
    SurfaceFrameRequest req{.Width = 256, .Height = 256, .BackBufferCount = 3, .Pacing = {.Vsync = vsync}};

    auto stepOnce = [&] {
        if (explicitPacing) (void)pacer.Wait(req.Pacing);
        auto acq = presenter->AcquireFrame(req);
        frame = std::move(acq.Frame);
        (void)sched->RunFrame();
        (void)presenter->Present(std::move(frame));
    };

    stepOnce();
    if (burstFences > 0) {
        probe.NotReadyBudget = burstFences;
        for (uint32_t i = 0; i < burstFences + 4; ++i) stepOnce();
    }
    for (int i = 0; i < 64; ++i) stepOnce();

    const uint32_t createsBefore = probe.FenceCreates;
    for (auto _ : state) {
        if (explicitPacing) {
            auto pacing = pacer.Wait(req.Pacing);
            benchmark::DoNotOptimize(pacing);
        }
        auto acq = presenter->AcquireFrame(req);
        frame = std::move(acq.Frame);
        state.PauseTiming();
        (void)sched->RunFrame();
        state.ResumeTiming();
        auto pres = presenter->Present(std::move(frame));
        if (pres != SurfacePresentStatus::Presented) {
            state.SkipWithError("Expected a successful native present");
            break;
        }
    }
    state.counters["steady_fence_creates"] = static_cast<double>(probe.FenceCreates - createsBefore);
    state.counters["live_fences"] = static_cast<double>(probe.FenceCreates - probe.FenceDestroys);
    state.SetItemsProcessed(state.iterations());
    presenter->Shutdown();
}

void BM_MultiWindowSharedFence(benchmark::State& state, uint32_t windowCount) {
    FakeVkProbe probe{};
    auto dev = make_shared<BenchFakeVkDevice>(probe);
    uint32_t lastSignals = 0;
    dev->Queue.InspectSubmit = [&](const gpu::CommandQueueSubmitDescriptor& desc) {
        lastSignals = static_cast<uint32_t>(desc.SignalFences.size());
        for (const auto& s : desc.SignalFences) s.Target->Signal(s.Value);
    };
    DeviceContext ctx{dev, &dev->Queue};
    auto pipe = make_unique<BenchPipeline>(ctx, 3);
    auto* pipePtr = pipe.get();
    auto sched = FrameScheduler::Create(ctx, std::move(pipe), 3).Unwrap();
    vector<unique_ptr<SurfacePresenter>> presenters;
    vector<SurfaceFrame> frames(windowCount);
    presenters.reserve(windowCount);
    for (uint32_t i = 0; i < windowCount; ++i) {
        presenters.push_back(SurfacePresenter::Create(ctx, *sched, {gpu::NativeSurfaceType::Win32, nullptr, &probe}).Unwrap());
    }
    pipePtr->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        for (auto& f : frames) graph.AddClearColor(f.ImportToGraph(graph), {0, 0, 0, 1});
    };
    SurfaceFrameRequest req{.Width = 256, .Height = 256, .BackBufferCount = 3, .Pacing = {.Vsync = false}};

    for (int w = 0; w < 32; ++w) {
        for (uint32_t i = 0; i < windowCount; ++i) frames[i] = presenters[i]->AcquireFrame(req).Frame;
        (void)sched->RunFrame();
        for (uint32_t i = 0; i < windowCount; ++i) (void)presenters[i]->Present(std::move(frames[i]));
    }
    for (auto _ : state) {
        for (uint32_t i = 0; i < windowCount; ++i) frames[i] = presenters[i]->AcquireFrame(req).Frame;
        (void)sched->RunFrame();
        for (uint32_t i = 0; i < windowCount; ++i) {
            auto pres = presenters[i]->Present(std::move(frames[i]));
            benchmark::DoNotOptimize(pres);
        }
    }
    state.counters["signal_fences_per_submit"] = static_cast<double>(lastSignals);
    state.SetItemsProcessed(state.iterations());
    for (auto& p : presenters) p->Shutdown();
}
#endif

}  // namespace
}  // namespace radray

int main(int argc, char** argv) {
    radray::ScopedProfiler profiler;
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 2;
#ifdef RADRAY_ENABLE_VULKAN
    benchmark::RegisterBenchmark("SurfacePresenter/RawAcquirePresent", &radray::BM_RawAcquirePresent)->UseRealTime();
    benchmark::RegisterBenchmark("SurfacePresenter/Steady/VsyncOff_Maint1",
                                 [](benchmark::State& st) { radray::BM_PresenterSteady(st, false, true, false, 0); })->UseRealTime();
    benchmark::RegisterBenchmark("SurfacePresenter/Steady/VsyncOn_Maint1",
                                 [](benchmark::State& st) { radray::BM_PresenterSteady(st, true, true, false, 0); })->UseRealTime();
    benchmark::RegisterBenchmark("SurfacePresenter/Steady/PacerWait_VsyncOn",
                                 [](benchmark::State& st) { radray::BM_PresenterSteady(st, true, true, true, 0); })
        ->UseRealTime();
    benchmark::RegisterBenchmark("SurfacePresenter/Steady/After512FenceBurst",
                                 [](benchmark::State& st) { radray::BM_PresenterSteady(st, false, true, false, 512); })->UseRealTime();
    benchmark::RegisterBenchmark("SurfacePresenter/Steady/MultiWindow4_SharedFence",
                                 [](benchmark::State& st) { radray::BM_MultiWindowSharedFence(st, 4); })->UseRealTime();
#endif
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
