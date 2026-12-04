#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <radray/gpu/swap_chain.h>
#include <radray/logger.h>
#include <thread>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/render_graph_pipeline.h>
#include <radray/scope_guard.h>
#include "../../gpu_impl/src/rhi_validation.h"
#include "test_fakes.h"
#include <radray/platform.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#include "../../gpu_impl/tests/gpu_test_fixture.h"
#endif

namespace radray {
namespace {

using Status = gpu::SwapChainStatus;

void WriteDeathLog(LogLevel, std::string_view message, void*) {
    std::fwrite(message.data(), 1, message.size(), stderr);
    std::fflush(stderr);
}

struct TestSurface {
    Status CreateStatus{Status::Success};
    Status AcquireStatus{Status::Success};
    Status PresentStatus{Status::Success};
    std::function<Status(uint64_t)> Wait;
    std::function<void()> OnViewDestroyed;
    std::function<void()> OnChainDestroyed;
    std::function<void()> OnTextureDestroyed;
    uint32_t MaxWidth{4096}, MaxHeight{4096};
    uint32_t Creates{}, ChainsDestroyed{}, ViewsCreated{};
    vector<uint64_t> AcquireTimeouts, WaitIds, WaitTimeouts, PresentIds;
    vector<gpu::VulkanBinarySemaphore*> Releases;
};

class TestSwapChain final : public gpu::SwapChain {
public:
    TestSwapChain(gpu::SwapChainDescriptor desc, TestSurface& surface, test::FakeDevice& device)
        : _desc(desc), _surface(surface), _device(device) {
        _desc.Width = std::min(_desc.Width, surface.MaxWidth);
        _desc.Height = std::min(_desc.Height, surface.MaxHeight);
        for (uint32_t i = 0; i < desc.BackBufferCount; ++i) {
            _images.push_back(make_unique<test::FakeTexture>(gpu::TextureDescriptor{.Dim = gpu::TextureDimension::Dim2D,
                                                                                    .Width = _desc.Width,
                                                                                    .Height = _desc.Height,
                                                                                    .DepthOrArraySize = 1,
                                                                                    .MipLevels = 1,
                                                                                    .SampleCount = 1,
                                                                                    .Format = gpu::TextureFormat::RGBA8_UNORM,
                                                                                    .Usage = gpu::TextureUse::RenderTarget},
                                                             surface.OnTextureDestroyed));
        }
    }
    ~TestSwapChain() noexcept override { Destroy(); }
    bool IsValid() const noexcept override { return !_images.empty(); }
    void Destroy() noexcept override {
        if (!IsValid()) return;
        ++_surface.ChainsDestroyed;
        if (_surface.OnChainDestroyed) _surface.OnChainDestroyed();
        _images.clear();
    }
    void SetDebugName(std::string_view) noexcept override {}
    uint32_t GetBackBufferCount() const noexcept override { return _desc.BackBufferCount; }
    gpu::SwapChainDescriptor GetDesc() const noexcept override { return _desc; }
    std::optional<gpu::DisplayDescriptor> GetDisplayDesc() const noexcept override { return std::nullopt; }
    bool SetHdrMetadata(const gpu::HdrMetadataDescriptor&) noexcept override { return false; }
    Nullable<unique_ptr<gpu::TextureView>> CreateBackBufferView(const gpu::TextureViewDescriptor& desc) noexcept override {
        ++_surface.ViewsCreated;
        return make_unique<test::FakeTextureView>(desc, _surface.OnViewDestroyed);
    }
    gpu::SwapChainPresentResult WaitForPresent(uint64_t id, uint64_t timeout) noexcept override {
        _surface.WaitIds.push_back(id);
        _surface.WaitTimeouts.push_back(timeout);
        return {.Status = _surface.Wait ? _surface.Wait(timeout) : Status::Success};
    }
    gpu::SwapChainAcquireResult AcquireNext(Nullable<gpu::VulkanBinarySemaphore*>, uint64_t timeout) noexcept override {
        _surface.AcquireTimeouts.push_back(timeout);
        const auto status = _surface.AcquireStatus;
        if (status == Status::DeviceLost) _device.Lost = true;
        if (status != Status::Success && status != Status::Suboptimal) return {.Status = status};
        const auto index = _nextImage++ % GetBackBufferCount();
        return {.Status = status, .BackBuffer = _images[index].get(), .BackBufferIndex = index};
    }
    gpu::SwapChainPresentResult Present(Nullable<gpu::VulkanBinarySemaphore*> sem, uint64_t id) noexcept override {
        _surface.PresentIds.push_back(id);
        _surface.Releases.push_back(sem.Get());
        if (_surface.PresentStatus == Status::DeviceLost) _device.Lost = true;
        return {.Status = _surface.PresentStatus};
    }

private:
    gpu::SwapChainDescriptor _desc;
    TestSurface& _surface;
    test::FakeDevice& _device;
    vector<unique_ptr<test::FakeTexture>> _images;
    uint32_t _nextImage{};
};

class TestExtension final : public gpu::SwapChainExtension {
public:
    explicit TestExtension(test::FakeDevice& device) : _device(device) {}
    gpu::SwapChainSurfaceSupport QuerySurfaceSupport(gpu::CommandQueue*, const gpu::NativeSurfaceHandle&) const noexcept override {
        return {.Status = Status::Success, .CanPresent = true};
    }
    gpu::SwapChainCreateResult CreateSwapChain(const gpu::SwapChainDescriptor& desc) noexcept override {
        auto& surface = *static_cast<TestSurface*>(const_cast<void*>(desc.Surface.Handle));
        ++surface.Creates;
        if (surface.CreateStatus != Status::Success) return {.Status = surface.CreateStatus};
        return {.Status = Status::Success, .Value = make_unique<TestSwapChain>(desc, surface, _device)};
    }

private:
    test::FakeDevice& _device;
};

class TestSemaphore final : public gpu::VulkanBinarySemaphore {
public:
    explicit TestSemaphore(std::function<void(gpu::VulkanBinarySemaphore*)>& destroyed) : _destroyed(destroyed) {}
    ~TestSemaphore() noexcept override {
        if (_destroyed) _destroyed(this);
    }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    void SetDebugName(std::string_view) noexcept override {}

private:
    std::function<void(gpu::VulkanBinarySemaphore*)>& _destroyed;
};

class SurfaceDevice final : public test::FakeDevice {
public:
    gpu::GpuBackend GetBackend() noexcept override { return Backend; }
    Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (!IsDeviceLost() && name == gpu::SwapChainExtension::ExtensionName()) return &_extension;
        return nullptr;
    }
    Nullable<unique_ptr<gpu::VulkanBinarySemaphore>> CreateVulkanBinarySemaphore() noexcept override {
        if (++SemaphoreCreates == FailSemaphore) return nullptr;
        return make_unique<TestSemaphore>(OnSemaphoreDestroyed);
    }
    Nullable<unique_ptr<gpu::CommandBuffer>> CreateCommandBuffer(gpu::CommandAllocator*) noexcept override {
        class Command final : public test::FakeCommandBuffer {
            Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> BeginRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept override {
                return make_unique<test::RecordingEncoder>();
            }
        };
        return make_unique<Command>();
    }
    gpu::GpuBackend Backend{gpu::GpuBackend::D3D12};
    uint32_t SemaphoreCreates{}, FailSemaphore{};
    std::function<void(gpu::VulkanBinarySemaphore*)> OnSemaphoreDestroyed;

private:
    TestExtension _extension{*this};
};

class SurfacePipeline : public RenderGraphFramePipeline {
public:
    using RenderGraphFramePipeline::RenderGraphFramePipeline;
    void Wait(FrameSlot& slot) noexcept override {
        slot.GetQueue().Wait();
        if (OnWait) OnWait();
    }
    bool HasOffscreenWork() const noexcept override { return Offscreen || RenderGraphFramePipeline::HasOffscreenWork(); }
    bool AllowPresentWait() const noexcept override { return WaitWithOffscreenWork || RenderGraphFramePipeline::AllowPresentWait(); }
    void OnFrameSlotRetired(FrameSlot&, const RDGGpuTimingSnapshot&) noexcept override {
        if (OnRetired) OnRetired();
    }
    void ExtractFrameData(FrameSlot&) noexcept override {}
    void SetupGraph(RDGBuilder& graph, FrameSlot& slot) noexcept override {
        if (Setup) Setup(graph, slot);
    }
    bool SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept override {
        const auto submit = plan.Build();
        const auto imports = plan.GetBackBufferImports();
        LastImports.assign(imports.begin(), imports.end());
        Waits.clear();
        for (const auto& wait : submit.VulkanWaitSemaphores) Waits.push_back(wait.Target);
        Signals.assign(submit.VulkanSignalSemaphores.begin(), submit.VulkanSignalSemaphores.end());
        return RenderGraphFramePipeline::SubmitFrame(slot, plan);
    }
    vector<gpu::VulkanBinarySemaphore*> Waits, Signals;
    vector<RDGBackBufferImportDescriptor> LastImports;
    std::function<void()> OnWait, OnRetired;
    std::function<void(RDGBuilder&, FrameSlot&)> Setup;
    bool Offscreen{}, WaitWithOffscreenWork{};
};

class SurfacePresenterTest : public testing::Test {
protected:
    void SetUp() override {
        Device->EnableTextures = true;
        Device->Queue.OnSubmit = [this] { ++Submits; return true; };
        auto pipeline = make_unique<SurfacePipeline>(Context, 3);
        Pipe = pipeline.get();
        Pipe->Setup = [this](RDGBuilder& graph, FrameSlot&) {
            for (const auto* owner : {&A, &B}) {
                if (*owner && (*owner)->HasAcquiredFrame()) (*owner)->ImportBackBuffer(graph);
            }
        };
        Scheduler = FrameScheduler::Create(Context, std::move(pipeline), 3).Release();
        ASSERT_TRUE(Scheduler);
    }
    unique_ptr<SurfacePresenter> Attach(TestSurface& surface) {
        SurfacePresenterConfig config{.Surface = {gpu::NativeSurfaceType::Win32, nullptr, &surface},
                                      .BackBufferCount = 2,
                                      .QueuedFrameCount = 1,
                                      .ResizeSettleFrames = 3,
                                      .PresentWaitTimeoutMs = 40};
        auto presenter = make_unique<SurfacePresenter>(Context, config);
        presenter->UpdateHostState({1920, 1080, true});
        Pipe->RegisterPresenter(*presenter);
        return presenter;
    }
    shared_ptr<SurfaceDevice> Device{make_shared<SurfaceDevice>()};
    DeviceContext Context{Device, &Device->Queue};
    TestSurface First, Second;
    unique_ptr<SurfacePresenter> A, B;
    SurfacePipeline* Pipe{};
    uint32_t Submits{};
    unique_ptr<FrameScheduler> Scheduler;
};

TEST_F(SurfacePresenterTest, HiddenWindowsPreserveBegunDataAndReportLatchedLoss) {
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    A = Attach(First);
    A->UpdateHostState({0, 0, false});
    auto& slot = Scheduler->BeginFrame();
    const auto id = slot.GetFrameId();
    auto* value = slot.Emplace<int>(42);
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::Skipped);
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::Skipped);
    EXPECT_EQ(Scheduler->BeginFrame().GetFrameId(), id);
    EXPECT_EQ(*Scheduler->BeginFrame().Emplace<int>(*value), 42);
    Device->Lost = true;
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::DeviceLost);
    EXPECT_EQ(First.Creates, 0u);
    EXPECT_TRUE(First.AcquireTimeouts.empty());
    EXPECT_EQ(Submits, 1u);
}

TEST_F(SurfacePresenterTest, FailedCreateRetriesWithoutDrainingTheOtherWindow) {
    A = Attach(First);
    B = Attach(Second);
    int waits = 0;
    Pipe->OnWait = [&] { ++waits; };
    First.CreateStatus = Status::RetryLater;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    First.CreateStatus = Status::Unsupported;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(waits, 0);
    EXPECT_EQ(First.Creates, 2u);
    EXPECT_EQ(A->GetLastStatus(), Status::Unsupported);
    A->RequestCreateRetry();
    A->RequestCreateRetry();
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 3u);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 3u);
    First.CreateStatus = Status::Success;
    A->RequestCreateRetry();
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.PresentIds.size(), 1u);
    EXPECT_EQ(Second.PresentIds.size(), 6u);
    Scheduler->WaitIdle();
}

TEST_F(SurfacePresenterTest, PartialSemaphoreFailureRollsBackOnlyThatWindow) {
    Device->Backend = gpu::GpuBackend::Vulkan;
    Device->FailSemaphore = 5;  // Three slots, then the second per-image semaphore.
    A = Attach(First);
    B = Attach(Second);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.ChainsDestroyed, 1u);
    EXPECT_TRUE(First.AcquireTimeouts.empty());
    EXPECT_EQ(A->GetLastStatus(), Status::Error);
    ASSERT_EQ(Pipe->Signals.size(), 1u);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(Pipe->Signals.size(), 2u);
    EXPECT_NE(Pipe->Signals[0], Pipe->Signals[1]);
    EXPECT_EQ(First.Releases.back(), Pipe->Signals[0]);
    EXPECT_EQ(Second.Releases.back(), Pipe->Signals[1]);
    EXPECT_NE(Pipe->Waits[0], Pipe->Waits[1]);
}

TEST_F(SurfacePresenterTest, HealthyAcquireErrorSkipsOneSurfaceAndLossStopsBeforeSubmission) {
    A = Attach(First);
    B = Attach(Second);
    Second.AcquireStatus = Status::Error;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.PresentIds.size(), 1u);
    EXPECT_TRUE(Second.PresentIds.empty());
    Second.AcquireStatus = Status::DeviceLost;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::DeviceLost);
    EXPECT_TRUE(A->HasAcquiredFrame());
    EXPECT_EQ(Submits, 1u);
    Scheduler->WaitIdle();
}

TEST_F(SurfacePresenterTest, ClampedExtentAndSuboptimalResizeSettleBeforeRecreation) {
    First.MaxWidth = 1280;
    First.MaxHeight = 720;
    A = Attach(First);
    for (int i = 0; i < 6; ++i) ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(A->GetActiveSwapChainDesc().Width, 1280u);
    EXPECT_EQ(A->GetActiveSwapChainDesc().Height, 720u);
    EXPECT_EQ(First.Creates, 1u);
    for (uint32_t width : {980u, 990u, 1000u}) {
        A->UpdateHostState({width, 600, true});
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    }
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 1u);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 2u);
    First.AcquireStatus = Status::Suboptimal;
    for (int i = 0; i < 3; ++i) ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 2u);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.Creates, 3u);
}

TEST_F(SurfacePresenterTest, PacingRotatesRepollsAndSharesTheWaitBudgetWithAcquire) {
    A = Attach(First);
    B = Attach(Second);
    bool ready = false;
    First.Wait = [&](uint64_t budget) {
        if (budget) ready = true;
        return Status::RetryLater;
    };
    Second.Wait = [&](uint64_t) { return ready ? Status::Success : Status::RetryLater; };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.WaitTimeouts.front(), 0u);
    EXPECT_GT(First.WaitTimeouts.back(), 0u);
    EXPECT_EQ(Second.WaitTimeouts, (vector<uint64_t>{0, 0}));
    ready = false;
    Second.Wait = [](uint64_t budget) { return budget ? Status::Success : Status::RetryLater; };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_GT(Second.WaitTimeouts.back(), 0u);
    Pipe->Offscreen = true;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(Second.WaitTimeouts.back(), 0u);
    EXPECT_EQ(First.WaitTimeouts.back(), 0u);
    Pipe->Offscreen = false;
    B.reset();
    First.Wait = [](uint64_t) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
        return Status::Success;
    };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_LE(First.AcquireTimeouts.back(), 30u);
}

TEST_F(SurfacePresenterTest, RetriedPresentationSkipsTheIdButKeepsAllSubmittedSlots) {
    A = Attach(First);
    B = Attach(Second);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    First.PresentStatus = Status::RetryLater;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    Second.PresentStatus = Status::RetryLater;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    First.PresentStatus = Status::Success;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.WaitIds, (vector<uint64_t>{0, 1, 1, 1}));
    EXPECT_EQ(First.PresentIds, (vector<uint64_t>{1, 2, 3, 4}));
    EXPECT_EQ(Second.PresentIds, First.PresentIds);
    EXPECT_TRUE(Pipe->Signals.empty());
    int retired = 0;
    Pipe->OnRetired = [&] { ++retired; };
    First.PresentStatus = Status::DeviceLost;
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::DeviceLost);
    EXPECT_EQ(Second.PresentIds.size(), 4u);
    Scheduler->WaitIdle();
    EXPECT_EQ(retired, 4);  // One reused slot, then three outstanding submissions.
}

TEST_F(SurfacePresenterTest, OffscreenPassRunsOnceWhetherOrNotThePacedWindowIsReady) {
    A = Attach(First);
    Pipe->Offscreen = true;
    uint32_t recorded = 0;
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        if (A->HasAcquiredFrame()) A->ImportBackBuffer(graph);
        graph.AddCopyPass("Offscreen", &recorded, +[](uint32_t* const& count, RDGCopyPassContext&) noexcept {
            ++*count;
            return true;
        }).NeverCull();
    };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.AcquireTimeouts.back(), 0u);
    Pipe->WaitWithOffscreenWork = true;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_GT(First.AcquireTimeouts.back(), 0u);
    EXPECT_EQ(First.PresentIds.size(), 2u);
    EXPECT_EQ(Pipe->LastImports.size(), 1u);
    First.AcquireStatus = Status::RetryLater;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_GT(First.AcquireTimeouts.back(), 0u);
    EXPECT_TRUE(Pipe->LastImports.empty());
    EXPECT_EQ(First.PresentIds.size(), 2u);
    EXPECT_EQ(recorded, 3u);
}

TEST_F(SurfacePresenterTest, ExplicitRecreateReusesSlotAcquireSemaphoresAndUnblocksCreation) {
    Device->Backend = gpu::GpuBackend::Vulkan;
    A = Attach(First);
    First.CreateStatus = Status::Unsupported;
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Skipped);
    First.CreateStatus = Status::Success;
    A->RequestRecreate();
    vector<gpu::VulkanBinarySemaphore*> acquire;
    for (uint32_t i = 0; i < Scheduler->GetSlotCount(); ++i) {
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(Pipe->Waits.size(), 1u);
        acquire.push_back(Pipe->Waits.front());
    }
    A->RequestRecreate();
    for (auto* original : acquire) {
        ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
        ASSERT_EQ(Pipe->Waits.size(), 1u);
        EXPECT_EQ(Pipe->Waits.front(), original);
    }
    EXPECT_EQ(First.Creates, 3u);
    EXPECT_EQ(First.ChainsDestroyed, 1u);
    EXPECT_EQ(Device->SemaphoreCreates, Scheduler->GetSlotCount() + 2u * A->GetActiveSwapChainDesc().BackBufferCount);
}

TEST_F(SurfacePresenterTest, UnqueuedPresentCanBeDestroyedAfterRenderingCompletes) {
    auto device = gpu::detail::CreateValidationDevice(Device, {}).Unwrap();
    auto queue = device->GetCommandQueue(gpu::QueueType::Direct, 0).Unwrap();
    auto ext = device->GetExtension<gpu::SwapChainExtension>().Unwrap();
    auto chain = ext->CreateSwapChain({.PresentQueue = queue, .Surface = {gpu::NativeSurfaceType::Win32, nullptr, &First},
                                       .Width = 32, .Height = 32}).Value.Unwrap();
    First.PresentStatus = Status::RetryLater;
    ASSERT_EQ(chain->AcquireNext().Status, Status::Success);
    ASSERT_TRUE(queue->Submit({}));
    queue->Wait();
    ASSERT_EQ(chain->Present().Status, Status::RetryLater);
    chain->Destroy();
    EXPECT_FALSE(chain->IsValid());
}

TEST_F(SurfacePresenterTest, BothTeardownOrdersDrainCommandsAndPreserveSlotOwners) {
    Device->Backend = gpu::GpuBackend::Vulkan;
    A = Attach(First);
    B = Attach(Second);
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        if (A && A->HasAcquiredFrame()) {
            const auto image = A->ImportBackBuffer(graph);
            graph.AddRasterPass("cached views", image, +[](const RDGTextureHandle& target, RDGRasterPassContext& ctx) noexcept {
                EXPECT_TRUE(ctx.ResolveView(target, gpu::TextureViewUsage::RenderTarget));
                return true; }).WriteColor(0, image, gpu::LoadAction::Clear, gpu::StoreAction::Store);
        }
        if (B && B->HasAcquiredFrame()) B->ImportBackBuffer(graph);
    };
    vector<string> order;
    Pipe->OnWait = [&] { order.push_back("wait"); };
    Pipe->OnRetired = [&] { order.push_back("retire"); };
    Device->OnAllocatorReset = [&] { order.push_back("reset"); };
    First.OnViewDestroyed = [&] { order.push_back("view"); };
    First.OnChainDestroyed = [&] { order.push_back("chain"); };
    Device->OnSemaphoreDestroyed = [&](auto* sem) {
        if (std::ranges::find(First.Releases, sem) != First.Releases.end()) order.push_back("release");
    };
    bool destroyed = false;
    auto marker = MakeScopeGuard([&]() noexcept { destroyed = true; });
    Scheduler->BeginFrame().Emplace<decltype(marker)>(std::move(marker));
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.ViewsCreated, 1u);
    Scheduler->BeginFrame().Emplace<int>(17);
    order.clear();
    A.reset();
    EXPECT_EQ(order, (vector<string>{"wait", "retire", "reset", "reset", "view", "chain", "release"}));
    EXPECT_FALSE(destroyed);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(Second.PresentIds.size(), 2u);
    Pipe->UnregisterPresenter(*B);
    const auto retirements = std::ranges::count(order, "retire");
    Scheduler.reset();
    EXPECT_TRUE(destroyed);
    B->Shutdown();
    EXPECT_EQ(std::ranges::count(order, "retire"), retirements);
    Device->OnSemaphoreDestroyed = {};
}

TEST_F(SurfacePresenterTest, ClosingAfterRejectedSubmitReleasesRecordedCommandsBeforeTheChain) {
    A = Attach(First);
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(A->ImportBackBuffer(graph), {0.2f, 0.3f, 0.4f, 1.0f});
    };
    Device->Queue.OnSubmit = [&] { Device->Lost = true; return false; };
    auto& slot = Scheduler->BeginFrame();
    int* userData = slot.Emplace<int>(56);
    EXPECT_EQ(Scheduler->RunFrame(), FrameRunResult::DeviceLost);
    uint32_t resets = 0;
    Device->OnAllocatorReset = [&] { ++resets; };
    First.OnChainDestroyed = [&] { EXPECT_EQ(resets, Scheduler->GetSlotCount()); };
    A->Shutdown();
    EXPECT_EQ(*userData, 56);
    EXPECT_EQ(First.ChainsDestroyed, 1u);
    Device->OnAllocatorReset = {};
}

TEST_F(SurfacePresenterTest, OldSlotKeepsItsOrdinaryViewsWhenAnotherSurfaceRebuilds) {
    auto ordinary = Device->CreateTexture({.Dim = gpu::TextureDimension::Dim2D, .Width = 32, .Height = 32, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = gpu::TextureFormat::RGBA8_UNORM, .Usage = gpu::TextureUse::RenderTarget}).Release();
    ASSERT_TRUE(ordinary);
    uint32_t released = 0;
    Device->OnViewDestroyed = [&] { ++released; };
    auto finish = MakeScopeGuard([&]() noexcept { Scheduler->WaitIdle(); Device->OnViewDestroyed = {}; });
    A = Attach(First);
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        const auto color = graph.ImportTexture(ordinary.get(), gpu::TextureState::Undefined, gpu::TextureState::RenderTarget);
        graph.MarkOutput(color);
        graph.AddClearColor(color, {0, 0, 0, 1});
        graph.AddClearColor(A->ImportBackBuffer(graph), {0, 0, 0, 1});
    };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    auto* current = Scheduler->BeginFrame().Emplace<int>(41);
    auto requested = SurfacePresenterConfig{.Surface = {gpu::NativeSurfaceType::Win32, nullptr, &First}, .BackBufferCount = 2};
    A->SetConfig(requested);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_EQ(First.ChainsDestroyed, 1u);
    EXPECT_EQ(released, 0u);
    EXPECT_EQ(*current, 41);
    Scheduler->WaitIdle();
    EXPECT_EQ(released, 2u);
}

TEST_F(SurfacePresenterTest, APreviousFrameOrIncompleteVulkanImportCannotBeSubmitted) {
    A = Attach(First);
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    ASSERT_EQ(Pipe->LastImports.size(), 1u);
    const auto stale = Pipe->LastImports.front();
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) { graph.ImportBackBuffer(stale); };
    EXPECT_DEATH({
        SetLogCallback(WriteDeathLog, nullptr);
        Scheduler->RunFrame(); }, "final submission must import every acquired surface exactly once");
    A->Shutdown();
    Device->Backend = gpu::GpuBackend::Vulkan;
    A = Attach(First);
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot&) { A->ImportBackBuffer(graph); };
    ASSERT_EQ(Scheduler->RunFrame(), FrameRunResult::Submitted);
    auto incomplete = Pipe->LastImports.front();
    ASSERT_TRUE(incomplete.VulkanReleaseSemaphore);
    incomplete.VulkanReleaseSemaphore = nullptr;
    Pipe->Setup = [&](RDGBuilder& graph, FrameSlot& slot) {
        incomplete.AcquiredFrameId = slot.GetFrameId();
        graph.ImportBackBuffer(incomplete);
    };
    EXPECT_DEATH({
        SetLogCallback(WriteDeathLog, nullptr);
        Scheduler->RunFrame(); }, "RDG compile failed");
}

TEST_F(SurfacePresenterTest, AnAbandonedGraphCannotAuthorizePresentation) {
    A = Attach(First);
    Pipe->Setup = [&](RDGBuilder&, FrameSlot& slot) {
        RDGBuilder discarded{slot, Context.GetRDGConstraints()};
        A->ImportBackBuffer(discarded);
    };
    for (auto backend : {gpu::GpuBackend::D3D12, gpu::GpuBackend::Vulkan}) {
        Device->Backend = backend;
        EXPECT_DEATH({
            SetLogCallback(WriteDeathLog, nullptr);
            Scheduler->RunFrame(); }, "final submission must import every acquired surface exactly once");
    }
}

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

TEST_P(SurfacePresenterGpuTest, TwoNativeWindowsRenderAndOneClosesBetweenFrames) {
    TestWindow first, second;
    ASSERT_TRUE(first.Show());
    ASSERT_TRUE(second.Show());
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    SurfacePresenterConfig config{.Surface = {gpu::NativeSurfaceType::Win32, nullptr, first.Handle},
                                  .Flags = gpu::SwapChainFlag::AllowTearing,
                                  .BackBufferCount = 3,
                                  .QueuedFrameCount = 2};
    SurfacePresenter a{context, config};
    config.Surface.Handle = second.Handle;
    SurfacePresenter b{context, config};
    a.UpdateHostState({128, 96, true});
    b.UpdateHostState({128, 96, true});
    auto pipeline = make_unique<SurfacePipeline>(context, 2);
    pipeline->RegisterPresenter(a);
    pipeline->RegisterPresenter(b);
    array<bool, 2> imported{};
    pipeline->Setup = [&](RDGBuilder& graph, FrameSlot&) {
        uint32_t i = 0;
        for (auto* presenter : {&a, &b}) {
            if (presenter->HasAcquiredFrame()) {
                imported[i] = true;
                graph.AddClearColor(presenter->ImportBackBuffer(graph), {0.25f, 0.5f, 0.75f, 1.0f});
            }
            ++i;
        }
    };
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Release();
    ASSERT_TRUE(scheduler);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while ((!imported[0] || !imported[1]) && std::chrono::steady_clock::now() < deadline) {
        ASSERT_NE(scheduler->RunFrame(), FrameRunResult::DeviceLost);
    }
    ASSERT_TRUE(imported[0] && imported[1]);
    const auto canPresent = [&](const SurfacePresenter& presenter) {
        const auto status = presenter.GetLastStatus();
        return status == Status::Success || status == Status::Suboptimal ||
               (device.GetBackend() == gpu::GpuBackend::D3D12 && status == Status::RetryLater);
    };
    EXPECT_TRUE(canPresent(a)) << gpu::format_as(a.GetLastStatus());
    EXPECT_TRUE(canPresent(b)) << gpu::format_as(b.GetLastStatus());
    a.Shutdown();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    EXPECT_TRUE(canPresent(b));
    scheduler.reset();
    b.Shutdown();
}

TEST_P(SurfacePresenterGpuTest, ResizeAndImmediateShutdownRetirePresentAfterSlotFences) {
    TestWindow window;
    ASSERT_TRUE(window.Show());
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    SurfacePresenter presenter{context, {.Surface = {gpu::NativeSurfaceType::Win32, nullptr, window.Handle},
                                        .Flags = gpu::SwapChainFlag::Vsync, .ResizeSettleFrames = 2}};
    auto pipeline = make_unique<FencedSurfacePipeline>(context, 2);
    auto& pipe = *pipeline;
    pipe.RegisterPresenter(presenter);
    pipe.Setup = [&](RDGBuilder& graph, FrameSlot&) {
        graph.AddClearColor(presenter.ImportBackBuffer(graph), {0.25f, 0.5f, 0.75f, 1.0f});
    };
    const array payload{byte{1}, byte{2}, byte{3}, byte{4}};
    auto upload = gpu::test::CreateUploadBuffer(device, payload, gpu::BufferUse::CopySource).Unwrap();
    auto readback = gpu::test::CreateReadbackBuffer(device, payload.size()).Unwrap();
    auto scheduler = FrameScheduler::Create(context, std::move(pipeline), 2).Unwrap();
    for (int width : {160, 192, 224}) {
        ASSERT_TRUE(SetWindowPos(window.Handle, nullptr, 0, 0, width, 140, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        RECT rect{};
        ASSERT_TRUE(GetClientRect(window.Handle, &rect));
        const auto clientWidth = static_cast<uint32_t>(rect.right);
        presenter.UpdateHostState({clientWidth, static_cast<uint32_t>(rect.bottom), true});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        do {
            const auto frame = scheduler->RunFrame();
            ASSERT_NE(frame, FrameRunResult::DeviceLost);
            if (frame == FrameRunResult::Submitted && presenter.GetLastStatus() == Status::RetryLater) {
                context.GetQueue().Wait();
                if (!gpu::test::IsBackendRequired(GetParam())) GTEST_SKIP() << "Native presentation unavailable on this desktop";
                FAIL() << "A presentable desktop is required for the resize regression";
            }
        } while (presenter.GetActiveSwapChainDesc().Width != clientWidth && std::chrono::steady_clock::now() < deadline);
        ASSERT_EQ(presenter.GetActiveSwapChainDesc().Width, clientWidth);
    }
    auto command = scheduler->BeginFrame().AcquireCommandBuffer();
    ASSERT_TRUE(command);
    command->Begin();
    gpu::test::Barrier(*command.Get(), {gpu::BarrierBufferDescriptor{upload.get(), gpu::BufferState::HostWrite, gpu::BufferState::CopySource},
                                       gpu::BarrierBufferDescriptor{readback.get(), gpu::BufferState::Undefined, gpu::BufferState::CopyDestination}});
    command->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, payload.size());
    gpu::test::Barrier(*command.Get(), {gpu::BarrierBufferDescriptor{readback.get(), gpu::BufferState::CopyDestination, gpu::BufferState::HostRead}});
    command->End();
    pipe.BeforeGraph = command;
    presenter.RequestRecreate();
    ASSERT_EQ(scheduler->RunFrame(), FrameRunResult::Submitted);
    const auto status = presenter.GetLastStatus();
    if (status == Status::RetryLater) context.GetQueue().Wait();
    presenter.Shutdown();
    EXPECT_EQ(gpu::test::MapAndRead(*readback), (vector<byte>{payload.begin(), payload.end()}));
    if (status == Status::RetryLater && !gpu::test::IsBackendRequired(GetParam()))
        GTEST_SKIP() << "Native presentation unavailable on this desktop";
    EXPECT_TRUE(status == Status::Success || status == Status::Suboptimal) << gpu::format_as(status);
}

INSTANTIATE_TEST_SUITE_P(Backends, SurfacePresenterGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);
#endif

}  // namespace
}  // namespace radray
