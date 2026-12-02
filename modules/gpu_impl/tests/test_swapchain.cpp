#include "gpu_test_fixture.h"

#include <radray/platform.h>

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>

#if defined(RADRAY_ENABLE_D3D12)
#include <d3d11.h>
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/scope_guard.h>
#endif

namespace radray::gpu {
namespace {

#if defined(RADRAY_ENABLE_D3D12)
TEST(D3D12SwapChainRecovery, InvalidPresentReturnsRecreateWithTheNativeError) {
    auto factory = d3d12::CreateDXGIFactory({}).Unwrap();
    auto device = d3d12::CreateDevice({.Factory = factory.get()}).Unwrap();
    const auto window = ::CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"RadRay DXGI present test",
                                          WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(window, nullptr);
    auto closeWindow = MakeScopeGuard([&] { ::DestroyWindow(window); });
    ::ShowWindow(window, SW_SHOWNOACTIVATE);
    auto& queue = test::DirectQueue(*device);
    device->_isAllowTearing = false;
    auto chain = device->CreateSwapChain({.PresentQueue = &queue, .Surface = {.Type = NativeSurfaceType::Win32, .Handle = window},
        .Width = 64, .Height = 64, .BackBufferCount = 3, .Format = TextureFormat::BGRA8_UNORM, .PresentMode = PresentMode::Immediate}).Unwrap();
    // Request tearing on a chain created without the flag to produce a real DXGI_ERROR_INVALID_CALL.
    device->_isAllowTearing = true;
    auto acquired = chain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    ASSERT_TRUE(queue.Submit({}));
    const auto presented = chain->Present(std::move(*acquired.Frame));
    EXPECT_EQ(presented.NativeStatusCode, DXGI_ERROR_INVALID_CALL);
    EXPECT_EQ(presented.Status, SwapChainStatus::RequireRecreate);
    const auto next = chain->AcquireNext(0);
    EXPECT_EQ(next.Status, SwapChainStatus::RequireRecreate);
    EXPECT_EQ(next.NativeStatusCode, DXGI_ERROR_INVALID_CALL);
    EXPECT_FALSE(device->IsDeviceLost());
    queue.Wait();
    EXPECT_TRUE(chain->Recreate(64, 64, TextureFormat::BGRA8_UNORM, PresentMode::FIFO));
}

TEST(D3D12SwapChainRecovery, ResizeAndBackBufferRefreshFailuresLeaveARetriableChain) {
    auto factory = d3d12::CreateDXGIFactory({}).Unwrap();
    auto device = d3d12::CreateDevice({.Factory = factory.get()}).Unwrap();
    const auto window = ::CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"RadRay DXGI recovery test",
                                          WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(window, nullptr);
    auto closeWindow = MakeScopeGuard([&] { ::DestroyWindow(window); });
    ::ShowWindow(window, SW_SHOWNOACTIVATE);
    auto chain = device->CreateSwapChain({.PresentQueue = &test::DirectQueue(*device), .Surface = {.Type = NativeSurfaceType::Win32, .Handle = window},
        .Width = 64, .Height = 64, .BackBufferCount = 3, .Format = TextureFormat::BGRA8_UNORM, .PresentMode = PresentMode::FIFO}).Unwrap();
    auto& native = *static_cast<d3d12::SwapChainD3D12*>(chain.get());
    auto resize = [&] { return chain->Recreate(64, 64, TextureFormat::BGRA8_UNORM, PresentMode::FIFO); };
    d3d12::ComPtr<ID3D12Resource> held;
    ASSERT_EQ(native._swapchain->GetBuffer(0, IID_PPV_ARGS(&held)), S_OK);
    EXPECT_FALSE(resize());
    EXPECT_TRUE(native._frames.empty());
    EXPECT_EQ(chain->AcquireNext(0).Status, SwapChainStatus::RequireRecreate);
    held.Reset();
    ASSERT_TRUE(resize());

    // A DXGI flip chain from D3D11 can resize, but GetBuffer cannot return ID3D12Resource.
    // Exercise the native refresh failure without a hook in the production backend.
    d3d12::ComPtr<ID3D11Device> otherDevice;
    ASSERT_TRUE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &otherDevice, nullptr, nullptr)));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = desc.Height = 64;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d3d12::ComPtr<IDXGISwapChain1> otherChain;
    auto* dxgi = static_cast<d3d12::DXGIFactoryImpl*>(factory.get())->_factory.Get();
    ASSERT_TRUE(SUCCEEDED(dxgi->CreateSwapChainForComposition(otherDevice.Get(), &desc, nullptr, &otherChain)));
    auto original = native._swapchain;
    ASSERT_EQ(otherChain.As(&native._swapchain), S_OK);
    EXPECT_FALSE(resize());
    EXPECT_EQ(chain->GetBackBufferCount(), 0u);
    EXPECT_EQ(chain->AcquireNext(0).Status, SwapChainStatus::RequireRecreate);
    native._swapchain = original;
    ASSERT_TRUE(resize());
    auto acquired = chain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    ASSERT_TRUE(test::DirectQueue(*device).Submit({}));
    EXPECT_EQ(chain->Present(std::move(*acquired.Frame)).Status, SwapChainStatus::Success);
    test::DirectQueue(*device).Wait();
}
#endif

class SwapChainBackBufferTest : public test::BackendTest {
protected:
    void SetUp() override {
        BackendTest::SetUp();
        if (HasFatalFailure() || IsSkipped()) return;
        _window = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay backbuffer access test",
                                    WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
        ASSERT_NE(_window, nullptr);
        ::ShowWindow(_window, SW_SHOWNOACTIVATE);
        PumpMessages();
    }

    void TearDown() override {
        _swapchain.reset();
        if (_window) ::DestroyWindow(_window);
        BackendTest::TearDown();
    }

    static void PumpMessages() {
        MSG message;
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    }

    RECT ClientRect() const {
        RECT bounds{};
        ::GetClientRect(_window, &bounds);
        return bounds;
    }

    SwapChainDescriptor WindowSwapChainDesc(Device& device) const {
        const auto bounds = ClientRect();
        return {.PresentQueue = &test::DirectQueue(device), .Surface = {.Type = NativeSurfaceType::Win32, .Handle = _window},
                .Width = uint32_t(bounds.right), .Height = uint32_t(bounds.bottom), .BackBufferCount = 3,
                .Format = TextureFormat::BGRA8_UNORM, .PresentMode = PresentMode::FIFO};
    }

    void DrawAndPresent(SwapChainFrame frame, SwapChainPresentResult& presented) {
        auto& device = GetDevice();
        const auto desc = _swapchain->GetDesc();
        ASSERT_NE(frame.GetBackBuffer(), nullptr);
        EXPECT_EQ(frame.GetBackBuffer()->GetDesc().Width, desc.Width);
        EXPECT_EQ(frame.GetBackBuffer()->GetDesc().Height, desc.Height);
        auto view = device.CreateTextureView({frame.GetBackBuffer(), TextureDimension::Dim2D, desc.Format, {0, 1, 0, 1}, TextureViewUsage::RenderTarget}).Unwrap();
        auto recording = test::BeginRecording(device);
        test::Barrier(*recording.Commands, {BarrierTextureDescriptor{.Target = frame.GetBackBuffer(), .Before = TextureState::Undefined, .After = TextureState::RenderTarget}});
        const RenderPassColorAttachment color{view.get(), LoadAction::Clear, StoreAction::Store, {{0.25f, 0.5f, 0.75f, 1.0f}}};
        auto encoder = recording.Commands->BeginRenderPass({.Colors = std::span{&color, 1}, .Width = desc.Width, .Height = desc.Height}).Unwrap();
        recording.Commands->EndRenderPass(std::move(encoder));
        test::Barrier(*recording.Commands, {BarrierTextureDescriptor{.Target = frame.GetBackBuffer(), .Before = TextureState::RenderTarget, .After = TextureState::Present}});
        recording.Commands->End();
        CommandBuffer* commands[]{recording.Commands.get()};
        SwapChainWaitDescriptor waits[]{{frame.GetWaitToDraw(), PipelineStage::ColorAttachment}};
        SwapChainSyncObject* signals[]{frame.GetReadyToPresent()};
        auto& queue = test::DirectQueue(device);
        const bool submitted = queue.Submit({.CmdBuffers = commands,
                                             .WaitToExecute = {waits, waits[0].Target ? 1u : 0u},
                                             .ReadyToPresent = {signals, signals[0] ? 1u : 0u}});
        EXPECT_TRUE(submitted);
        presented = submitted ? _swapchain->Present(std::move(frame)) : _swapchain->DiscardAcquiredFrame(std::move(frame));
        queue.Wait();
        recording.Allocator->Reset();
        view.reset();
    }

    void PresentWithFrameView() {
        PumpMessages();
        auto acquired = _swapchain->AcquireNext(1000);
        ASSERT_TRUE(acquired.Frame);
        EXPECT_EQ(acquired.Status, SwapChainStatus::Success);
        SwapChainPresentResult presented{};
        ASSERT_NO_FATAL_FAILURE(DrawAndPresent(std::move(*acquired.Frame), presented));
        EXPECT_EQ(presented.Status, SwapChainStatus::Success);
    }

    HWND _window{nullptr};
    unique_ptr<SwapChain> _swapchain;
};

TEST_P(SwapChainBackBufferTest, FrameViewsSurviveSubmissionAndRecreate) {
    auto& device = GetDevice();
    EXPECT_NE(device.GetCapabilities().Detail.VendorId, 0u);
    EXPECT_FALSE(device.GetCapabilities().Detail.DriverVersion.empty());
    _swapchain = device.CreateSwapChain(WindowSwapChainDesc(device)).Unwrap();
    ASSERT_FALSE(HasFatalFailure());
    for (int frame = 0; frame < 3; ++frame) PresentWithFrameView();

    auto acquired = _swapchain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    EXPECT_TRUE(::SetWindowPos(_window, nullptr, 0, 0, 240, 180, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    PumpMessages();
    SwapChainPresentResult presented{};
    ASSERT_NO_FATAL_FAILURE(DrawAndPresent(std::move(*acquired.Frame), presented));
    EXPECT_NE(presented.Status, SwapChainStatus::DeviceLost);
    const auto resized = ClientRect();
    ASSERT_TRUE(_swapchain->Recreate(uint32_t(resized.right), uint32_t(resized.bottom), TextureFormat::BGRA8_UNORM, PresentMode::FIFO));
    ASSERT_FALSE(HasFatalFailure());
    for (int frame = 0; frame < 3; ++frame) PresentWithFrameView();
}

TEST_P(SwapChainBackBufferTest, MinimizingAfterAcquireStillAllowsSubmitAndPresent) {
    auto& device = GetDevice();
    const auto desc = WindowSwapChainDesc(device);
    _swapchain = device.CreateSwapChain(desc).Unwrap();
    auto acquired = _swapchain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    ::ShowWindow(_window, SW_MINIMIZE);
    PumpMessages();
    EXPECT_TRUE(::IsIconic(_window));

    SwapChainPresentResult presented{};
    ASSERT_NO_FATAL_FAILURE(DrawAndPresent(std::move(*acquired.Frame), presented));
    EXPECT_NE(presented.Status, SwapChainStatus::DeviceLost);
    EXPECT_FALSE(device.IsDeviceLost());
    ::ShowWindow(_window, SW_RESTORE);
    PumpMessages();
    ASSERT_TRUE(_swapchain->Recreate(desc.Width, desc.Height, desc.Format, desc.PresentMode));
    PresentWithFrameView();
}

TEST_P(SwapChainBackBufferTest, DiscardBeforeSubmitAllowsRecreateAndPresent) {
    auto& device = GetDevice();
    const auto desc = WindowSwapChainDesc(device);
    _swapchain = device.CreateSwapChain(desc).Unwrap();
    auto acquired = _swapchain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    EXPECT_EQ(_swapchain->DiscardAcquiredFrame(std::move(*acquired.Frame)).Status, SwapChainStatus::Success);
    EXPECT_EQ(_swapchain->AcquireNext(0).Status, SwapChainStatus::RequireRecreate);
    ASSERT_TRUE(_swapchain->Recreate(desc.Width, desc.Height, desc.Format, desc.PresentMode));
    PresentWithFrameView();
}

TEST_P(SwapChainBackBufferTest, ReportsBackBufferExtentWhenTheWindowOutgrowsTheRequestedSize) {
    auto& device = GetDevice();
    const auto requested = WindowSwapChainDesc(device);
    ASSERT_TRUE(::SetWindowPos(_window, nullptr, 0, 0, 240, 180, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    PumpMessages();
    _swapchain = device.CreateSwapChain(requested).Unwrap();
    PresentWithFrameView();
    ASSERT_TRUE(_swapchain->Recreate(requested.Width, requested.Height, requested.Format, requested.PresentMode));
    PresentWithFrameView();
}

TEST_P(SwapChainBackBufferTest, NativeBackendRejectsZeroWidthOrHeight) {
    auto device = OpenDevice(GetParam(), 1, false);
    ASSERT_TRUE(device);
    const auto desc = WindowSwapChainDesc(*device.Get());
    auto zeroWidth = desc;
    zeroWidth.Width = 0;
    auto zeroHeight = desc;
    zeroHeight.Height = 0;
    EXPECT_FALSE(device->CreateSwapChain(zeroWidth));
    EXPECT_FALSE(device->CreateSwapChain(zeroHeight));

    _swapchain = device->CreateSwapChain(desc).Unwrap();
    EXPECT_FALSE(_swapchain->Recreate(0, desc.Height, desc.Format, desc.PresentMode));
    EXPECT_FALSE(_swapchain->Recreate(desc.Width, 0, desc.Format, desc.PresentMode));
    EXPECT_TRUE(_swapchain->Recreate(desc.Width, desc.Height, desc.Format, desc.PresentMode));
}

TEST_P(SwapChainBackBufferTest, CopyWaitOrdersFirstLayoutTransitionInMixedBarrierBatch) {
    auto& device = GetDevice();
    auto& queue = test::DirectQueue(device);
    _swapchain = device.CreateSwapChain(WindowSwapChainDesc(device)).Unwrap();
    auto acquired = _swapchain->AcquireNext(1000);
    ASSERT_TRUE(acquired.Frame);
    auto& frame = *acquired.Frame;
    auto* image = frame.GetBackBuffer();
    const auto desc = image->GetDesc();
    if (!desc.Usage.HasFlag(TextureUse::CopyDestination)) {
        _swapchain->DiscardAcquiredFrame(std::move(frame));
        GTEST_SKIP() << "Surface does not support transfer destinations";
    }
    const auto pitch = test::CopyRowPitch(device, desc.Width, 4);
    vector<byte> pixels(size_t{pitch} * desc.Height, byte{0x7f});
    auto upload = test::CreateUploadBuffer(device, pixels, BufferUse::CopySource).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& cmd = *recording.Commands;
    test::Barrier(cmd, {BarrierBufferDescriptor{upload.get(), BufferState::HostWrite, BufferState::CopySource},
                        BarrierTextureDescriptor{image, TextureState::Undefined, TextureState::CopyDestination}});
    cmd.CopyBufferToTexture(image, {0, 1, 0, 1}, upload.get(), 0);
    test::Barrier(cmd, {BarrierTextureDescriptor{image, TextureState::CopyDestination, TextureState::Present}});
    cmd.End();
    CommandBuffer* commands[]{&cmd};
    const SwapChainWaitDescriptor waits[]{{frame.GetWaitToDraw(), PipelineStage::Copy}};
    SwapChainSyncObject* signals[]{frame.GetReadyToPresent()};
    ASSERT_TRUE(queue.Submit({.CmdBuffers = commands, .WaitToExecute = {waits, waits[0].Target ? 1u : 0u},
                              .ReadyToPresent = {signals, signals[0] ? 1u : 0u}}));
    EXPECT_EQ(_swapchain->Present(std::move(frame)).Status, SwapChainStatus::Success);
    queue.Wait();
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
    auto chain = device->CreateSwapChain({.PresentQueue = &queue, .Surface = surface, .Width = 160, .Height = 120, .BackBufferCount = 3, .Format = TextureFormat::BGRA8_UNORM, .PresentMode = PresentMode::FIFO}).Release();
    ASSERT_TRUE(chain);
    EXPECT_EQ(chain->GetDesc().Surface, surface);
    auto present = [&] {
        pump->DispatchEvents();
        auto acquired = chain->AcquireNext(1000);
        ASSERT_TRUE(acquired.Frame);
        auto frame = std::move(*acquired.Frame);
        auto recording = test::BeginRecording(*device);
        test::Barrier(*recording.Commands, {BarrierTextureDescriptor{.Target = frame.GetBackBuffer(), .Before = TextureState::Undefined, .After = TextureState::Present}});
        recording.Commands->End();
        CommandBuffer* commands[]{recording.Commands.get()};
        SwapChainWaitDescriptor waits[]{{frame.GetWaitToDraw(), PipelineStage::BottomOfPipe}};
        SwapChainSyncObject* signals[]{frame.GetReadyToPresent()};
        queue.Submit({.CmdBuffers = commands, .WaitToExecute = waits, .ReadyToPresent = signals});
        auto status = chain->Present(std::move(frame)).Status;
        queue.Wait();
        EXPECT_TRUE(status == SwapChainStatus::Success || status == SwapChainStatus::Suboptimal);
    };
    ASSERT_NO_FATAL_FAILURE(present());
    window->SetSize(224, 176);
    for (int i = 0; i < 100 && window->GetSize() != Eigen::Vector2i{224, 176}; ++i) {
        pump->DispatchEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(window->GetSize(), (Eigen::Vector2i{224, 176}));
    ASSERT_TRUE(chain->Recreate(224, 176, TextureFormat::BGRA8_UNORM, PresentMode::FIFO));
    EXPECT_EQ(chain->GetDesc().Surface, surface);
    ASSERT_NO_FATAL_FAILURE(present());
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
