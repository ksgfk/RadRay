#include "gpu_test_fixture.h"

#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/factory.h>
#include <radray/platform.h>
#include <radray/scope_guard.h>
#if defined(RADRAY_ENABLE_D3D12)
#include "../src/d3d12/swap_chain_d3d12.h"
#endif
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#endif

#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_TEST_LINUX_WINDOW)
namespace radray::gpu {
namespace {

bool HasImage(SwapChainStatus status) {
    return status == SwapChainStatus::Success || status == SwapChainStatus::Suboptimal;
}

class PresentationResources {
public:
    explicit PresentationResources(Device& device)
        : DeviceRef(device), Queue(test::DirectQueue(device)), Extension(device.GetExtension<SwapChainExtension>()) {}
    void Create(const SwapChainDescriptor& desc) {
        Chain.reset();
        Releases.clear();
        ASSERT_TRUE(Extension);
        const auto support = Extension->QuerySurfaceSupport(&Queue, desc.Surface);
        ASSERT_EQ(support.Status, SwapChainStatus::Success);
        ASSERT_TRUE(support.CanPresent);
        auto created = Extension->CreateSwapChain(desc);
        ASSERT_EQ(created.Status, SwapChainStatus::Success) << created.NativeStatusCode;
        Chain = created.Value.Release();
        ASSERT_TRUE(Chain);
        if (DeviceRef.GetBackend() == GpuBackend::Vulkan) {
            if (!Acquire) Acquire = DeviceRef.CreateVulkanBinarySemaphore().Release();
            ASSERT_TRUE(Acquire);
            for (uint32_t i = 0; i < Chain->GetBackBufferCount(); ++i) {
                Releases.push_back(DeviceRef.CreateVulkanBinarySemaphore().Release());
                ASSERT_TRUE(Releases.back());
            }
        }
        NextId = 0;
    }
    void Draw(bool copy = false) {
        if (Chain->GetDesc().Flags.HasFlag(SwapChainFlag::Waitable)) {
            auto wait = Chain->WaitForPresent(NextId, 2000);
            ASSERT_TRUE(HasImage(wait.Status)) << format_as(wait.Status) << " " << wait.NativeStatusCode;
        }
        auto image = Chain->AcquireNext(Acquire.get(), 2000);
        ASSERT_TRUE(HasImage(image.Status)) << format_as(image.Status) << " " << image.NativeStatusCode;
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image, copy));
        ASSERT_TRUE(HasImage(LastPresent.Status) || (DeviceRef.GetBackend() == GpuBackend::D3D12 && LastPresent.Status == SwapChainStatus::RetryLater))
            << format_as(LastPresent.Status) << " " << LastPresent.NativeStatusCode;
        if (HasImage(LastPresent.Status)) ++SuccessfulPresents;
    }
    void SubmitImage(const SwapChainAcquireResult& image, bool copy = false, Nullable<Buffer*> readback = nullptr,
                     std::optional<uint64_t> id = std::nullopt, Nullable<Fence*> renderFence = nullptr) {
        ASSERT_TRUE(image.BackBuffer);
        ASSERT_LT(image.BackBufferIndex, Chain->GetBackBufferCount());
        auto* texture = image.BackBuffer.Get();
        const auto desc = texture->GetDesc();
        const auto active = Chain->GetDesc();
        EXPECT_EQ(desc.Width, active.Width);
        EXPECT_EQ(desc.Height, active.Height);
        auto record = test::BeginRecording(DeviceRef);
        unique_ptr<TextureView> view;
        const bool useCopy = copy && desc.Usage.HasFlag(TextureUse::CopyDestination);
        if (useCopy) {
            test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = texture, .Before = TextureState::Undefined, .After = TextureState::CopyDestination}});
            test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = texture, .Before = TextureState::CopyDestination, .After = TextureState::Present}});
        } else {
            view = Chain->CreateBackBufferView({.Target = texture, .Dim = TextureDimension::Dim2D, .Format = desc.Format, .Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::RenderTarget}).Release();
            ASSERT_TRUE(view);
            test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = texture, .Before = TextureState::Undefined, .After = TextureState::RenderTarget}});
            const RenderPassColorAttachment color{view.get(), LoadAction::Clear, StoreAction::Store, {{0.25f, 0.5f, 0.75f, 1.0f}}};
            auto pass = record.Commands->BeginRenderPass({.Colors = std::span{&color, 1}, .Width = desc.Width, .Height = desc.Height}).Release();
            ASSERT_TRUE(pass);
            record.Commands->EndRenderPass(std::move(pass));
            auto state = TextureState::RenderTarget;
            if (readback) {
                test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = texture, .Before = state, .After = TextureState::CopySource}});
                record.Commands->CopyTextureToBuffer(readback.Get(), 0, texture, {0, 1, 0, 1});
                test::Barrier(*record.Commands, {BarrierBufferDescriptor{.Target = readback.Get(), .Before = BufferState::CopyDestination, .After = BufferState::HostRead}});
                state = TextureState::CopySource;
            }
            test::Barrier(*record.Commands, {BarrierTextureDescriptor{.Target = texture, .Before = state, .After = TextureState::Present}});
        }
        record.Commands->End();
        CommandBuffer* commands[]{record.Commands.get()};
        VulkanBinarySemaphore* signal = Releases.empty() ? nullptr : Releases[image.BackBufferIndex].get();
        VulkanBinarySemaphoreWaitDescriptor wait{Acquire.get(), useCopy ? PipelineStage::Copy : PipelineStage::ColorAttachment};
        const FenceSignalDescriptor rendered{renderFence.Get(), 1};
        ASSERT_TRUE(Queue.Submit({.CmdBuffers = commands, .SignalFences = {&rendered, renderFence ? 1u : 0u},
                                  .VulkanWaitSemaphores = {&wait, Acquire ? 1u : 0u}, .VulkanSignalSemaphores = {&signal, signal ? 1u : 0u}}));
        if (renderFence) renderFence->Wait(1);
        NextId = id.value_or(NextId + 1);
        LastPresent = Chain->Present(signal, NextId);
        if (!renderFence) Queue.Wait();
        record.Allocator->Reset();
    }
    Device& DeviceRef;
    CommandQueue& Queue;
    Nullable<SwapChainExtension*> Extension;
    unique_ptr<VulkanBinarySemaphore> Acquire;
    vector<unique_ptr<VulkanBinarySemaphore>> Releases;
    unique_ptr<SwapChain> Chain;
    SwapChainPresentResult LastPresent{};
    uint64_t NextId{};
    uint32_t SuccessfulPresents{};
};

}  // namespace
}  // namespace radray::gpu
#endif

#ifdef RADRAY_PLATFORM_WINDOWS
namespace radray::gpu {
namespace {

class SwapChainBackBufferTest : public test::BackendTest {
protected:
    void SetUp() override {
        BackendTest::SetUp();
        if (HasFatalFailure() || IsSkipped()) return;
        Window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay WSI test",
                                 WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ASSERT_TRUE(Window);
        ASSERT_TRUE(SetWindowPos(Window, HWND_BOTTOM, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE));
        Pump();
        Resources = make_unique<PresentationResources>(GetDevice());
        Request = {.PresentQueue = &Resources->Queue, .Surface = {NativeSurfaceType::Win32, nullptr, Window}, .Width = 128, .Height = 96};
    }
    void TearDown() override {
        Resources.reset();
        if (Window) DestroyWindow(Window);
        BackendTest::TearDown();
    }
    static void Pump() {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    HWND Window{};
    SwapChainDescriptor Request;
    unique_ptr<PresentationResources> Resources;
};

TEST_P(SwapChainBackBufferTest, PresentsAcrossImmutableResizeWithPerImageSemaphores) {
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    const auto count = Resources->Chain->GetBackBufferCount();
    for (uint32_t i = 0; i < count + 2; ++i) ASSERT_NO_FATAL_FAILURE(Resources->Draw(i % 2 == 0));
    ASSERT_TRUE(SetWindowPos(Window, nullptr, 0, 0, 240, 180, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    Pump();
    Request.Width = 220;
    Request.Height = 140;
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    ASSERT_NO_FATAL_FAILURE(Resources->Draw());
    if (!Resources->SuccessfulPresents && !test::IsBackendRequired(GetParam()))
        GTEST_SKIP() << "Native presentation unavailable on this desktop, status " << Resources->LastPresent.NativeStatusCode;
    EXPECT_GT(Resources->SuccessfulPresents, 0u) << "Native presentation unavailable on this desktop, status " << Resources->LastPresent.NativeStatusCode;
}

TEST_P(SwapChainBackBufferTest, OnlyTheLiveChainPreventsDeviceDestruction) {
    ASSERT_TRUE(Resources->Extension);
    auto created = Resources->Extension->CreateSwapChain(Request);
    ASSERT_EQ(created.Status, SwapChainStatus::Success) << created.NativeStatusCode;
    auto chain = created.Value.Release();
    ASSERT_TRUE(chain);

    auto& device = GetDevice();
    device.Destroy();
    ASSERT_TRUE(device.IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_EQ(device.GetExtension<SwapChainExtension>().Get(), Resources->Extension.Get());
    EXPECT_TRUE(Resources->Extension->QuerySurfaceSupport(&Resources->Queue, Request.Surface).CanPresent);
    chain.reset();
    device.Destroy();
    EXPECT_FALSE(device.IsValid());
}

TEST_P(SwapChainBackBufferTest, OnlyGpuCompletionAfterPresentRetiresTheChain) {
    if (GetParam() != GpuBackend::D3D12) GTEST_SKIP() << "DXGI presentation queue";
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    auto& chain = *Resources->Chain;
    auto& queue = Resources->Queue;
    auto fence = GetDevice().CreateFence().Unwrap();
    const auto drain = MakeScopeGuard([&] { queue.Wait(); });
    auto image = chain.AcquireNext(nullptr, 2000);
    ASSERT_TRUE(HasImage(image.Status));
    ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(image, false, nullptr, {}, fence.get()));
    if (Resources->LastPresent.Status == SwapChainStatus::RetryLater && !test::IsBackendRequired(GetParam()))
        GTEST_SKIP() << "DXGI present was not queued: " << Resources->LastPresent.NativeStatusCode;
    ASSERT_TRUE(HasImage(Resources->LastPresent.Status)) << Resources->LastPresent.NativeStatusCode;
    chain.Destroy();
    ASSERT_TRUE(chain.IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    FenceSignalDescriptor signal{fence.get(), 2};
    ASSERT_TRUE(queue.Submit({.SignalFences = {&signal, 1}}));
    ASSERT_TRUE(fence->Signal(2));
    ASSERT_EQ(fence->WaitForStatus(2, 0), FenceStatus::Completed);
    chain.Destroy();
    ASSERT_TRUE(chain.IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    signal.Value = 3;
    ASSERT_TRUE(queue.Submit({.SignalFences = {&signal, 1}}));
    ASSERT_EQ(fence->WaitForStatus(3, UINT64_MAX), FenceStatus::Completed);
    chain.Destroy();
    EXPECT_FALSE(chain.IsValid());
}

TEST_P(SwapChainBackBufferTest, CopyQueueCanRelayPresentationCompletion) {
    if (GetParam() != GpuBackend::D3D12) GTEST_SKIP() << "DXGI presentation queue";
    auto device = OpenDevice(GetParam(), 1, true, 1);
    ASSERT_TRUE(device);
    PresentationResources resources{*device.Get()};
    Request.PresentQueue = &resources.Queue;
    ASSERT_NO_FATAL_FAILURE(resources.Create(Request));
    auto copy = device->GetCommandQueue(QueueType::Copy, 0);
    ASSERT_TRUE(copy);
    auto a = device->CreateFence().Unwrap();
    auto b = device->CreateFence().Unwrap();
    const auto drain = MakeScopeGuard([&] { resources.Queue.Wait(); copy->Wait(); });
    auto image = resources.Chain->AcquireNext(nullptr, 2000);
    ASSERT_TRUE(HasImage(image.Status));
    ASSERT_NO_FATAL_FAILURE(resources.SubmitImage(image, false, nullptr, {}, a.get()));
    if (resources.LastPresent.Status == SwapChainStatus::RetryLater && !test::IsBackendRequired(GetParam()))
        GTEST_SKIP() << "DXGI present was not queued";
    ASSERT_TRUE(HasImage(resources.LastPresent.Status)) << resources.LastPresent.NativeStatusCode;
    FenceSignalDescriptor presented{a.get(), 2}, relayed{b.get(), 1};
    FenceWaitDescriptor wait{a.get(), 2};
    ASSERT_TRUE(resources.Queue.Submit({.SignalFences = {&presented, 1}}));
    ASSERT_TRUE(copy->Submit({.WaitFences = {&wait, 1}, .SignalFences = {&relayed, 1}}));
    ASSERT_TRUE(a->Signal(2));
    b->Wait(1);
    resources.Chain->Destroy();
    ASSERT_TRUE(resources.Chain->IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    presented.Value = wait.Value = 3;
    relayed.Value = 2;
    ASSERT_TRUE(resources.Queue.Submit({.SignalFences = {&presented, 1}}));
    ASSERT_TRUE(copy->Submit({.WaitFences = {&wait, 1}, .SignalFences = {&relayed, 1}}));
    b->Wait(2);
    resources.Chain->Destroy();
    EXPECT_FALSE(resources.Chain->IsValid());
}

TEST_P(SwapChainBackBufferTest, ManagedViewsAndPresentationWaitsRetainTheirOwners) {
    Request.RestrictViewCreationToSwapChain = true;
    Request.Flags = SwapChainFlag::Vsync;
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    auto& chain = *Resources->Chain;
    const auto acquired = chain.AcquireNext(Resources->Acquire.get(), 2000);
    ASSERT_TRUE(HasImage(acquired.Status));
    EXPECT_EQ(chain.AcquireNext(Resources->Acquire.get(), 0).Status, SwapChainStatus::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    const TextureViewDescriptor desc{.Target = acquired.BackBuffer.Get(), .Dim = TextureDimension::Dim2D, .Format = acquired.BackBuffer->GetDesc().Format, .Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::RenderTarget};
    EXPECT_FALSE(GetDevice().CreateTextureView(desc));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    auto held = chain.CreateBackBufferView(desc).Release();
    ASSERT_TRUE(held);
    auto recording = test::BeginRecording(GetDevice());
    test::Barrier(*recording.Commands, {BarrierTextureDescriptor{.Target = acquired.BackBuffer.Get(), .Before = TextureState::Undefined, .After = TextureState::RenderTarget}});
    recording.Commands->End();
    ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(acquired));
    EXPECT_TRUE(HasImage(Resources->LastPresent.Status) || (GetParam() == GpuBackend::D3D12 && Resources->LastPresent.Status == SwapChainStatus::RetryLater));
    EXPECT_EQ(chain.Present(nullptr, 2).Status, SwapChainStatus::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    chain.Destroy();
    EXPECT_TRUE(chain.IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    if (!Resources->Releases.empty()) {
        auto& s = Resources->Releases[acquired.BackBufferIndex];
        s->Destroy();
        EXPECT_TRUE(s->IsValid());
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    held.reset();
    chain.Destroy();
    EXPECT_TRUE(chain.IsValid());
    EXPECT_GT(TakeRhiValidationErrors(), 0u);
    recording.Allocator->Reset();
    chain.Destroy();
    EXPECT_FALSE(chain.IsValid());
}

TEST_P(SwapChainBackBufferTest, SupportsSrgbAndRejectsDuplicateSurfaceOrZeroExtent) {
    Request.Format = SwapChainFormat::BT709_G22_8BIT_SRGB;
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    EXPECT_EQ(Resources->Extension->CreateSwapChain(Request).Status, SwapChainStatus::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    ASSERT_NO_FATAL_FAILURE(Resources->Draw());
    Resources->Chain.reset();
    Request.Width = 0;
    EXPECT_EQ(Resources->Extension->CreateSwapChain(Request).Status, SwapChainStatus::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

TEST_P(SwapChainBackBufferTest, SuccessfulWaitsAndQueueIdleKeepReleaseSemaphoresBoundToTheLiveChain) {
    if (GetParam() != GpuBackend::Vulkan) GTEST_SKIP() << "Vulkan binary semaphore contract";
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    auto& chain = *Resources->Chain;
    if (!chain.GetDesc().Flags.HasFlag(SwapChainFlag::Waitable)) GTEST_SKIP() << "Driver has no presentation wait";
    for (const uint64_t id : {0u, 2u, 4u, 6u}) {
        auto acquired = chain.AcquireNext(Resources->Acquire.get(), 2000);
        ASSERT_TRUE(HasImage(acquired.Status));
        ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(acquired, false, nullptr, id));
        ASSERT_TRUE(HasImage(Resources->LastPresent.Status));
        auto& release = Resources->Releases[acquired.BackBufferIndex];
        release->Destroy();
        EXPECT_TRUE(release->IsValid());
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        ASSERT_TRUE(HasImage(chain.WaitForPresent(id, 2000).Status));
        release->Destroy();
        EXPECT_TRUE(release->IsValid());
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    for (const auto id : {2u, 4u, 6u}) EXPECT_TRUE(HasImage(chain.WaitForPresent(id, 2000).Status));
    for (const auto id : {3u, 5u}) {
        EXPECT_EQ(chain.WaitForPresent(id, 0).Status, SwapChainStatus::InvalidArgument);
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    Resources->Chain.reset();
    for (auto& release : Resources->Releases) {
        release->Destroy();
        EXPECT_FALSE(release->IsValid());
    }
}

TEST_P(SwapChainBackBufferTest, AvailableHighPrecisionFormatsCreateTheirDefaultRenderTarget) {
    for (const auto format : {SwapChainFormat::BT709_G22_10BIT, SwapChainFormat::BT709_G10_16BIT, SwapChainFormat::BT2020_G2084_10BIT}) {
        Request.Format = format;
        auto created = Resources->Extension->CreateSwapChain(Request);
        if (created.Status == SwapChainStatus::Unsupported) continue;
        ASSERT_TRUE(created.Value) << format_as(format) << " " << created.NativeStatusCode;
        Resources->Chain = created.Value.Release();
        if (GetParam() == GpuBackend::Vulkan) {
            Resources->Acquire = GetDevice().CreateVulkanBinarySemaphore().Release();
            for (uint32_t i = 0; i < Resources->Chain->GetBackBufferCount(); ++i)
                Resources->Releases.push_back(GetDevice().CreateVulkanBinarySemaphore().Release());
        }
        auto image = Resources->Chain->AcquireNext(Resources->Acquire.get(), 2000);
        ASSERT_TRUE(HasImage(image.Status));
        const auto expected = format == SwapChainFormat::BT709_G10_16BIT ? TextureFormat::RGBA16_FLOAT : TextureFormat::RGB10A2_UNORM;
        EXPECT_EQ(image.BackBuffer->GetDesc().Format, expected);
        ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(image));
        Resources->Chain.reset();
        Resources->Releases.clear();
    }
}

TEST_P(SwapChainBackBufferTest, UnormAndSrgbViewsEncodeLinearGreenIntoDifferentBytes) {
    for (const auto format : {SwapChainFormat::BT709_G22_8BIT, SwapChainFormat::BT709_G22_8BIT_SRGB}) {
        Request.Format = format;
        ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
        auto image = Resources->Chain->AcquireNext(Resources->Acquire.get(), 2000);
        ASSERT_TRUE(HasImage(image.Status));
        const auto desc = image.BackBuffer->GetDesc();
        ASSERT_TRUE(desc.Usage.HasFlag(TextureUse::CopySource));
        const uint32_t pitch = test::CopyRowPitch(GetDevice(), desc.Width, 4);
        auto readback = test::CreateReadbackBuffer(GetDevice(), uint64_t{pitch} * desc.Height).Release();
        ASSERT_TRUE(readback);
        ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(image, false, readback.get()));
        const auto bytes = test::MapAndRead(*readback);
        ASSERT_GE(bytes.size(), 4u);
        EXPECT_NEAR(static_cast<uint8_t>(bytes[1]), format == SwapChainFormat::BT709_G22_8BIT ? 128 : 188, 1);
    }
}

#if defined(RADRAY_ENABLE_D3D12)
TEST(DxgiSwapChain, TearingUsesMatchingCreationAndPresentationFlags) {
    const auto requested = SwapChainFlag::AllowTearing | SwapChainFlag::Waitable;
    const auto allowed = d3d12::GetDxgiPresentationMode(requested, true);
    EXPECT_EQ(allowed.CreateFlags, UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
    EXPECT_EQ(allowed.PresentFlags, UINT(DXGI_PRESENT_ALLOW_TEARING));
    EXPECT_EQ(allowed.SyncInterval, 0u);
    const auto unavailable = d3d12::GetDxgiPresentationMode(requested, false);
    EXPECT_FALSE(unavailable.EffectiveFlags.HasFlag(SwapChainFlag::AllowTearing));
    EXPECT_EQ(unavailable.CreateFlags, UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT));
    EXPECT_EQ(unavailable.PresentFlags, UINT(DXGI_PRESENT_DO_NOT_WAIT));
    const auto vsync = d3d12::GetDxgiPresentationMode(requested | SwapChainFlag::Vsync, true);
    EXPECT_EQ(vsync.PresentFlags, 0u);
    EXPECT_EQ(vsync.SyncInterval, 1u);
}

TEST(DxgiSwapChain, SemanticFormatsAndHdr10UseNativeColorSpacesAndLuminanceUnits) {
    for (auto format : {SwapChainFormat::BT709_G22_8BIT, SwapChainFormat::BT709_G22_8BIT_SRGB, SwapChainFormat::BT709_G22_10BIT})
        EXPECT_EQ(d3d12::GetDxgiSwapChainColorSpace(format), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    EXPECT_EQ(d3d12::GetDxgiSwapChainColorSpace(SwapChainFormat::BT709_G10_16BIT), DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    EXPECT_EQ(d3d12::GetDxgiSwapChainColorSpace(SwapChainFormat::BT2020_G2084_10BIT), DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    const auto data = d3d12::EncodeHdr10Metadata({.RedPrimary = {0.68f, 0.32f}, .MaxMasteringLuminance = 1000, .MinMasteringLuminance = 0.001f, .MaxContentLightLevel = 777, .MaxFrameAverageLightLevel = 311});
    EXPECT_EQ(data.RedPrimary[0], 34000u);
    EXPECT_EQ(data.MaxMasteringLuminance, 1000u);
    EXPECT_EQ(data.MinMasteringLuminance, 10u);
    EXPECT_EQ(data.MaxContentLightLevel, 777u);
    EXPECT_EQ(data.MaxFrameAverageLightLevel, 311u);
}

class DxgiSwapChainWindowTest : public test::GpuTest {};

TEST_F(DxgiSwapChainWindowTest, RetryingAnOccludedOrBusyPresentConsumesImageAndRetainsFirstFrameToken) {
    auto device = OpenDevice(GpuBackend::D3D12, 1, false);
    if (!device) return;
    auto hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay DXGI retry",
                                WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(hwnd);
    auto close = MakeScopeGuard([&] { DestroyWindow(hwnd); });
    auto extension = device->GetExtension<SwapChainExtension>();
    auto created = extension->CreateSwapChain({.PresentQueue = &test::DirectQueue(*device.Get()),
                                               .Surface = {NativeSurfaceType::Win32, nullptr, hwnd},
                                               .Width = 96,
                                               .Height = 64,
                                               .QueuedFrameCount = 1});
    ASSERT_EQ(created.Status, SwapChainStatus::Success) << created.NativeStatusCode;
    auto& chain = *static_cast<d3d12::SwapChainD3D12*>(created.Value.Get());
    ASSERT_EQ(chain.WaitForPresent(0, 2000).Status, SwapChainStatus::Success);
    for (const auto hr : {DXGI_ERROR_WAS_STILL_DRAWING, DXGI_STATUS_OCCLUDED}) {
        ASSERT_EQ(chain.AcquireNext(nullptr, 0).Status, SwapChainStatus::Success);
        EXPECT_EQ(chain.CompletePresent(hr).Status, SwapChainStatus::RetryLater);
        EXPECT_EQ(chain.Present(nullptr, 1).Status, SwapChainStatus::InvalidArgument);
        EXPECT_EQ(chain.WaitForPresent(987654, 0).Status, SwapChainStatus::Success);
    }
}
#endif

TEST_P(SwapChainBackBufferTest, MinimizesAndRestoresWithoutActivatingTheWindow) {
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    auto image = Resources->Chain->AcquireNext(Resources->Acquire.get(), 2000);
    ASSERT_TRUE(HasImage(image.Status));
    ShowWindow(Window, SW_SHOWMINNOACTIVE);
    Pump();
    EXPECT_TRUE(IsIconic(Window));
    ASSERT_NO_FATAL_FAILURE(Resources->SubmitImage(image));
    EXPECT_NE(Resources->LastPresent.Status, SwapChainStatus::DeviceLost);
    ShowWindow(Window, SW_SHOWNOACTIVATE);
    Pump();
    EXPECT_FALSE(IsIconic(Window));
    EXPECT_NE(GetForegroundWindow(), Window);
    ASSERT_NO_FATAL_FAILURE(Resources->Create(Request));
    ASSERT_NO_FATAL_FAILURE(Resources->Draw());
}

INSTANTIATE_TEST_SUITE_P(Backends, SwapChainBackBufferTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

}  // namespace
}  // namespace radray::gpu
#endif

#ifdef RADRAY_TEST_LINUX_WINDOW
#include <radray/window/native_window.h>
#if defined(RADRAY_ENABLE_XCB) && defined(RADRAY_ENABLE_XLIB)
#include <X11/Xlib.h>
#undef None
#undef Success
#undef Status
#undef Bool
#endif
#include <initializer_list>
#include <ostream>
#include <string>
#include <cstdlib>
#include <thread>
#include <chrono>

namespace radray::gpu {
namespace {
class LinuxPresentationTest : public test::GpuTest, public testing::WithParamInterface<NativeSurfaceType> {};

TEST_P(LinuxPresentationTest, PresentsAndRecreatesOnSelectedProtocol) {
    const bool usesXcbWindow = GetParam() != NativeSurfaceType::Wayland;
    if (!std::getenv(usesXcbWindow ? "DISPLAY" : "WAYLAND_DISPLAY")) GTEST_SKIP() << "Display unavailable";
    auto* device = OpenDevice(GpuBackend::Vulkan).Get();
    if (!device) return;
    const NativeWindowCreateDescriptor desc = usesXcbWindow
                                                  ? NativeWindowCreateDescriptor{XcbWindowCreateDescriptor{.Title = "RadRay WSI", .Width = 160, .Height = 120, .Resizable = true}}
                                                  : NativeWindowCreateDescriptor{WaylandWindowCreateDescriptor{.Title = "RadRay WSI", .Width = 160, .Height = 120, .Resizable = true}};
    auto window = NativeWindow::Create(desc).Release();
    ASSERT_TRUE(window);
    ASSERT_EQ(window->GetType(), usesXcbWindow ? NativeWindowType::Xcb : NativeWindowType::Wayland);
    auto pump = NativeEventPump::Create(window->GetType()).Release();
    ASSERT_TRUE(pump && pump->Register(window.get()));
    auto& queue = test::DirectQueue(*device);
    const auto native = window->GetNativeHandler();
    ASSERT_TRUE(native.IsValid());
    NativeSurfaceHandle surface{GetParam(), native.Display, native.Handle};
#if defined(RADRAY_ENABLE_XCB) && defined(RADRAY_ENABLE_XLIB)
    unique_ptr<::Display, decltype(&XCloseDisplay)> display{nullptr, &XCloseDisplay};
    if (GetParam() == NativeSurfaceType::Xlib) {
        display.reset(XOpenDisplay(nullptr));
        ASSERT_TRUE(display);
        surface.Display = display.get();
    }
#endif
    PresentationResources resources{*device};
    SwapChainDescriptor requested{.PresentQueue = &queue, .Surface = surface, .Width = 160, .Height = 120};
    ASSERT_NO_FATAL_FAILURE(resources.Create(requested));
    EXPECT_EQ(resources.Chain->GetDesc().Surface, surface);
    pump->DispatchEvents();
    ASSERT_NO_FATAL_FAILURE(resources.Draw());
    window->SetSize(224, 176);
    for (int i = 0; i < 100 && window->GetSize() != Eigen::Vector2i{224, 176}; ++i) {
        pump->DispatchEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(window->GetSize(), (Eigen::Vector2i{224, 176}));
    requested.Width = 224;
    requested.Height = 176;
    ASSERT_NO_FATAL_FAILURE(resources.Create(requested));
    EXPECT_EQ(resources.Chain->GetDesc().Surface, surface);
    pump->DispatchEvents();
    ASSERT_NO_FATAL_FAILURE(resources.Draw());
}
INSTANTIATE_TEST_SUITE_P(Protocols, LinuxPresentationTest,
                         testing::ValuesIn(std::initializer_list<NativeSurfaceType>{
#ifdef RADRAY_ENABLE_XCB
                             NativeSurfaceType::Xcb,
#endif
#if defined(RADRAY_ENABLE_XCB) && defined(RADRAY_ENABLE_XLIB)
                             NativeSurfaceType::Xlib,
#endif
#ifdef RADRAY_ENABLE_WAYLAND
                             NativeSurfaceType::Wayland,
#endif
                         }),
                         [](const testing::TestParamInfo<NativeSurfaceType>& param) { return std::string(format_as(param.param)); });
}  // namespace
}  // namespace radray::gpu
#endif
