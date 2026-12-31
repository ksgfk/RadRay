#include "gpu_test_fixture.h"

#include <gtest/gtest.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/factory.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/platform.h>
#include <radray/scope_guard.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#include <dxgi.h>
#endif
#if defined(RADRAY_ENABLE_D3D12)
#include <radray/gpu_impl/backend/swap_chain_d3d12.h>
#include <wrl/implements.h>
#endif

#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_TEST_LINUX_WINDOW)
namespace radray::gpu {
namespace {

bool HasImage(SwapChainResultCode status) {
    return status == SwapChainResultCode::Ok || status == SwapChainResultCode::Suboptimal;
}

class SwapChainTestResources {
public:
    explicit SwapChainTestResources(Device& device)
        : DeviceRef(device), Queue(test::DirectQueue(device)), Extension(device.GetExtension<SwapChainExtension>()),
          Vulkan(device.GetExtension<VulkanExtension>()) {}
    void Create(const SwapChainDescriptor& desc) {
        Chain.reset();
        Releases.clear();
        ASSERT_TRUE(Extension);
        const auto support = Extension->QuerySurfaceSupport(&Queue, desc.Surface);
        ASSERT_EQ(support.Status, SwapChainResultCode::Ok);
        ASSERT_TRUE(support.CanPresent);
        auto created = Extension->CreateSwapChain(desc);
        ASSERT_EQ(created.Status, SwapChainResultCode::Ok) << created.NativeStatusCode;
        Chain = created.Value.Release();
        ASSERT_TRUE(Chain);
        EXPECT_EQ(Chain->GetTag(), GpuObjectTag::UNKNOWN);
        const auto native = detail::UnwrapValidationObject(Chain.get());
        ASSERT_TRUE(native);
        EXPECT_NE(dynamic_cast<SwapChain*>(native.Get()), nullptr);
        EXPECT_EQ(native->GetTag(), GpuObjectTag::UNKNOWN);
        CreateSemaphores();
    }
    void CreateSemaphores() {
        if (DeviceRef.GetBackend() != GpuBackend::Vulkan) return;
        ASSERT_TRUE(Vulkan);
        if (!Acquire) Acquire = Vulkan->CreateBinarySemaphore().Release();
        ASSERT_TRUE(Acquire);
        for (uint32_t i = 0; i < Chain->GetBackBufferCount(); ++i) {
            Releases.push_back(Vulkan->CreateBinarySemaphore().Release());
            ASSERT_TRUE(Releases.back());
        }
    }
    void Draw(bool copy = false) {
        auto image = Chain->Acquire({2000, Acquire.get()});
        ASSERT_TRUE(HasImage(image.Status)) << format_as(image.Status) << " " << image.NativeStatusCode;
        ASSERT_NO_FATAL_FAILURE(SubmitImage(image, copy));
        ASSERT_TRUE(HasImage(LastPresent.Status) || (DeviceRef.GetBackend() == GpuBackend::D3D12 && LastPresent.Status == SwapChainResultCode::NotReady))
            << format_as(LastPresent.Status) << " " << LastPresent.NativeStatusCode;
        if (HasImage(LastPresent.Status)) ++SuccessfulPresents;
    }
    void SubmitImage(const SwapChainAcquireResult& image, bool copy = false, Nullable<Buffer*> readback = nullptr) {
        ASSERT_TRUE(image.BackBuffer);
        ASSERT_LT(image.BackBufferIndex, Chain->GetBackBufferCount());
        auto* texture = Chain->GetCurrentBackBuffer().Get();
        ASSERT_EQ(texture, image.BackBuffer.Get());
        const auto desc = texture->GetDesc();
        LastAcquiredDesc = desc;
        EXPECT_GT(desc.Width, 0u);
        EXPECT_GT(desc.Height, 0u);
        auto record = test::BeginRecording(DeviceRef);
        unique_ptr<TextureView> view;
        const bool useCopy = copy && desc.Usage.HasFlag(TextureUse::CopyDestination);
        if (useCopy) {
            test::Barrier(*record.Commands, {MakeTextureBarrier(texture, TextureSyncState::Undefined(), TextureSyncState::CopyDest())});
            test::Barrier(*record.Commands, {MakeTextureBarrier(texture, TextureSyncState::CopyDest(), TextureSyncState::Present())});
        } else {
            view = DeviceRef.CreateTextureView({.Target = texture, .Dim = TextureDimension::Dim2D, .Format = desc.Format, .Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::RenderTarget}).Release();
            ASSERT_TRUE(view);
            test::Barrier(*record.Commands, {MakeTextureBarrier(texture, TextureSyncState::Undefined(), TextureSyncState::RenderTarget())});
            const RenderPassColorAttachment color{view.get(), LoadAction::Clear, StoreAction::Store, {{0.25f, 0.5f, 0.75f, 1.0f}}};
            auto pass = record.Commands->BeginRenderPass({.Colors = std::span{&color, 1}, .Width = desc.Width, .Height = desc.Height}).Release();
            ASSERT_TRUE(pass);
            record.Commands->EndRenderPass(std::move(pass));
            auto state = TextureSyncState::RenderTarget();
            if (readback) {
                test::Barrier(*record.Commands, {MakeTextureBarrier(texture, state, TextureSyncState::CopySource())});
                record.Commands->CopyTextureToBuffer(readback.Get(), 0, texture, {0, 1, 0, 1});
                test::Barrier(*record.Commands, {MakeBufferBarrier(readback.Get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
                state = TextureSyncState::CopySource();
            }
            test::Barrier(*record.Commands, {MakeTextureBarrier(texture, state, TextureSyncState::Present())});
        }
        record.Commands->End();
        CommandBuffer* commands[]{record.Commands.get()};
        SwapChainPresentDescriptor present{};
        if (Vulkan) {
            VulkanBinarySemaphore* signal = Releases[image.BackBufferIndex].get();
            const VulkanBinarySemaphoreWaitDescriptor wait{Acquire.get(), useCopy ? PipelineStage::Copy : PipelineStage::ColorAttachment};
            ASSERT_TRUE(Vulkan->Submit(&Queue, {.CmdBuffers = commands}, {.WaitSemaphores = {&wait, 1}, .SignalSemaphores = {&signal, 1}}));
            present.Vulkan = VulkanPresentOptions{.WaitSemaphore = signal};
        } else {
            ASSERT_TRUE(Queue.Submit({.CmdBuffers = commands}));
        }
        LastPresent = Chain->Present(present);
        Queue.Wait();
        record.Allocator->Reset();
    }
    Device& DeviceRef;
    CommandQueue& Queue;
    Nullable<SwapChainExtension*> Extension;
    Nullable<VulkanExtension*> Vulkan;
    unique_ptr<VulkanBinarySemaphore> Acquire;
    vector<unique_ptr<VulkanBinarySemaphore>> Releases;
    unique_ptr<SwapChain> Chain;
    SwapChainPresentResult LastPresent{};
    TextureDescriptor LastAcquiredDesc{};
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
        _window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay WSI test",
                                  WS_OVERLAPPEDWINDOW, 0, 0, 160, 120, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ASSERT_TRUE(_window);
        ASSERT_TRUE(SetWindowPos(_window, HWND_BOTTOM, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE));
        Pump();
        _resources = make_unique<SwapChainTestResources>(GetDevice());
        _request = {.PresentQueue = &_resources->Queue, .Surface = {NativeSurfaceType::Win32, nullptr, _window}, .Width = 128, .Height = 96};
    }
    void TearDown() override {
        _resources.reset();
        if (_window) DestroyWindow(_window);
        BackendTest::TearDown();
    }
    static void Pump() {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    HWND _window{};
    SwapChainDescriptor _request;
    unique_ptr<SwapChainTestResources> _resources;
};

TEST_P(SwapChainBackBufferTest, PresentsAcrossRecreationWithPerImageSemaphores) {
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
    const auto count = _resources->Chain->GetBackBufferCount();
    for (uint32_t i = 0; i < count + 2; ++i) ASSERT_NO_FATAL_FAILURE(_resources->Draw(i % 2 == 0));
    ASSERT_TRUE(SetWindowPos(_window, nullptr, 0, 0, 240, 180, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    Pump();
    _request.Width = 220;
    _request.Height = 140;
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
    ASSERT_NO_FATAL_FAILURE(_resources->Draw());
    if (!_resources->SuccessfulPresents && (!test::IsBackendRequired(GetParam()) ||
                                            (GetParam() == GpuBackend::D3D12 && _resources->LastPresent.NativeStatusCode == DXGI_STATUS_OCCLUDED && test::IsInactiveTestDesktop())))
        GTEST_SKIP() << "Native presentation unavailable on this desktop, status " << _resources->LastPresent.NativeStatusCode;
    EXPECT_GT(_resources->SuccessfulPresents, 0u) << "Native presentation unavailable on this desktop, status " << _resources->LastPresent.NativeStatusCode;
}

TEST_P(SwapChainBackBufferTest, ValidationRejectsRawQueuesAndForeignOptionsBeforeNativeCalls) {
    const auto ext = GetDevice().GetExtension<SwapChainExtension>();
    ASSERT_TRUE(ext);
    auto request = _request;
    request.PresentQueue = static_cast<CommandQueue*>(detail::UnwrapValidationObject(_request.PresentQueue).Get());
    ASSERT_NE(request.PresentQueue, _request.PresentQueue);
    EXPECT_EQ(ext->QuerySurfaceSupport(request.PresentQueue, request.Surface).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(ext->CreateSwapChain(request).Status, SwapChainResultCode::InvalidArgument);
    request = _request;
    if (GetParam() == GpuBackend::D3D12) {
        request.Vulkan.emplace();
    } else {
        request.D3D12.emplace();
    }
    EXPECT_EQ(ext->CreateSwapChain(request).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);
}

TEST_P(SwapChainBackBufferTest, ValidatesBufferCountAndLatencyArguments) {
    auto request = _request;
    request.BackBufferCount = GetParam() == GpuBackend::D3D12 ? 1u : 0u;
    auto ext = GetDevice().GetExtension<SwapChainExtension>();
    ASSERT_TRUE(ext);
    EXPECT_EQ(ext->CreateSwapChain(request).Status, SwapChainResultCode::InvalidArgument);
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    if (const auto latency = GetDevice().GetExtension<LowLatencyExtension>()) {
        request = _request;
        if (GetParam() == GpuBackend::Vulkan) request.Vulkan = VulkanSwapChainDescriptor{.EnableLowLatency = true};
        auto created = ext->CreateSwapChain(request);
        if (created.Status == SwapChainResultCode::Unsupported) GTEST_SKIP() << "Surface lacks latency support";
        ASSERT_TRUE(created.Value);
        auto* chain = created.Value.Get();
        auto* raw = static_cast<SwapChain*>(detail::UnwrapValidationObject(chain).Get());
        auto& device = GetDevice();
        auto* native = static_cast<Device*>(detail::UnwrapValidationObject(&device).Get());
        ASSERT_NE(native, &device);
        EXPECT_FALSE(latency->Bind(raw));
        EXPECT_EQ(latency->Sleep(1).Status, SwapChainResultCode::InvalidArgument);
        EXPECT_FALSE(latency->Bind(NativeLatencySwapChain{native}));
        ASSERT_TRUE(latency->Bind(chain));
        EXPECT_TRUE(latency->IsBound());
        EXPECT_EQ(latency->Sleep(0).Status, SwapChainResultCode::InvalidArgument);
        latency->SetMarker(0, LatencyMarker::SimulationStart);
        latency->SetMarker(1, static_cast<LatencyMarker>(255));
        EXPECT_EQ(latency->GetTimings({}), 0u);
        EXPECT_EQ(TakeRhiValidationErrors(), 6u);
        EXPECT_TRUE(latency->Unbind());
        EXPECT_FALSE(latency->IsBound());
    }
}

TEST_P(SwapChainBackBufferTest, OnlyTheLiveChainPreventsDeviceDestruction) {
    ASSERT_TRUE(_resources->Extension);
    auto created = _resources->Extension->CreateSwapChain(_request);
    ASSERT_EQ(created.Status, SwapChainResultCode::Ok) << created.NativeStatusCode;
    auto chain = created.Value.Release();
    ASSERT_TRUE(chain);

    auto& device = GetDevice();
    device.Destroy();
    ASSERT_TRUE(device.IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    EXPECT_EQ(device.GetExtension<SwapChainExtension>().Get(), _resources->Extension.Get());
    EXPECT_TRUE(_resources->Extension->QuerySurfaceSupport(&_resources->Queue, _request.Surface).CanPresent);
    chain.reset();
    device.Destroy();
    EXPECT_FALSE(device.IsValid());
}

TEST_P(SwapChainBackBufferTest, CurrentBackBufferFollowsBackendAvailabilityAndSupportsViews) {
    if (GetParam() == GpuBackend::D3D12)
        _request.D3D12 = D3D12SwapChainDescriptor{.AllowTearing = true};
    else
        _request.Vulkan.emplace();
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
    auto& chain = *_resources->Chain;
    auto* rawChain = static_cast<SwapChain*>(detail::UnwrapValidationObject(&chain).Get());
    ASSERT_NE(rawChain, nullptr);

    const auto beforeAcquire = chain.GetCurrentBackBuffer();
    if (GetParam() == GpuBackend::D3D12) {
        ASSERT_TRUE(beforeAcquire);
#ifdef RADRAY_ENABLE_D3D12
        auto* native = static_cast<d3d12::SwapChainD3D12*>(rawChain);
        DXGI_SWAP_CHAIN_DESC1 desc{};
        ASSERT_EQ(native->Swapchain->GetDesc1(&desc), S_OK);
        EXPECT_EQ(beforeAcquire->GetDesc().Usage.HasFlag(TextureUse::Resource), (desc.BufferUsage & DXGI_USAGE_SHADER_INPUT) != 0);
#endif
    } else {
        EXPECT_FALSE(beforeAcquire);
    }
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);

    for (uint32_t i = 0; i < chain.GetBackBufferCount(); ++i) {
        auto image = chain.Acquire({2000, _resources->Acquire.get()});
        ASSERT_TRUE(HasImage(image.Status)) << format_as(image.Status) << " " << image.NativeStatusCode;
        ASSERT_TRUE(image.BackBuffer);
        auto current = chain.GetCurrentBackBuffer();
        ASSERT_EQ(current.Get(), image.BackBuffer.Get());
        if (GetParam() == GpuBackend::D3D12 && i == 0) EXPECT_EQ(current.Get(), beforeAcquire.Get());
        {
            auto view = GetDevice().CreateTextureView({.Target = current.Get(), .Dim = TextureDimension::Dim2D, .Format = current->GetDesc().Format, .Range = {0, 1, 0, 1}, .Usage = TextureViewUsage::RenderTarget});
            ASSERT_TRUE(view);
            EXPECT_EQ(view->GetDesc().Target, current.Get());
            if (current->GetDesc().Usage.HasFlag(TextureUse::Resource)) {
                auto srv = view->GetDesc();
                srv.Usage = TextureViewUsage::Resource;
                EXPECT_TRUE(GetDevice().CreateTextureView(srv));
            }
        }
        ASSERT_NO_FATAL_FAILURE(_resources->SubmitImage(image));
        if (GetParam() == GpuBackend::D3D12)
            EXPECT_TRUE(chain.GetCurrentBackBuffer());
        else
            EXPECT_FALSE(chain.GetCurrentBackBuffer());
        EXPECT_EQ(TakeRhiValidationErrors(), 0u);
    }
}

TEST_P(SwapChainBackBufferTest, AvailableHighPrecisionFormatsCreateTheirDefaultRenderTarget) {
    for (const auto format : {SwapChainFormat::BT709_G22_10BIT, SwapChainFormat::BT709_G10_16BIT, SwapChainFormat::BT2020_G2084_10BIT}) {
        _request.Format = format;
        auto created = _resources->Extension->CreateSwapChain(_request);
        if (created.Status == SwapChainResultCode::Unsupported) continue;
        ASSERT_TRUE(created.Value) << format_as(format) << " " << created.NativeStatusCode;
        _resources->Chain = created.Value.Release();
        ASSERT_NO_FATAL_FAILURE(_resources->CreateSemaphores());
        auto image = _resources->Chain->Acquire({2000, _resources->Acquire.get()});
        ASSERT_TRUE(HasImage(image.Status));
        const auto expected = format == SwapChainFormat::BT709_G10_16BIT ? TextureFormat::RGBA16_FLOAT : TextureFormat::RGB10A2_UNORM;
        EXPECT_EQ(image.BackBuffer->GetDesc().Format, expected);
        ASSERT_NO_FATAL_FAILURE(_resources->SubmitImage(image));
        _resources->Chain.reset();
        _resources->Releases.clear();
    }
}

TEST_P(SwapChainBackBufferTest, UnormAndSrgbViewsEncodeLinearGreenIntoDifferentBytes) {
    for (const auto format : {SwapChainFormat::BT709_G22_8BIT, SwapChainFormat::BT709_G22_8BIT_SRGB}) {
        _request.Format = format;
        ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
        auto image = _resources->Chain->Acquire({2000, _resources->Acquire.get()});
        ASSERT_TRUE(HasImage(image.Status));
        const auto desc = image.BackBuffer->GetDesc();
        if (!desc.Usage.HasFlag(TextureUse::CopySource)) {
            ASSERT_NO_FATAL_FAILURE(_resources->SubmitImage(image));
            GTEST_SKIP() << "Surface lacks transfer-source support";
        }
        const uint32_t pitch = test::CopyRowPitch(GetDevice(), desc.Width, 4);
        auto readback = test::CreateReadbackBuffer(GetDevice(), uint64_t{pitch} * desc.Height).Release();
        ASSERT_TRUE(readback);
        ASSERT_NO_FATAL_FAILURE(_resources->SubmitImage(image, false, readback.get()));
        const auto bytes = test::MapAndRead(*readback);
        ASSERT_GE(bytes.size(), 4u);
        EXPECT_NEAR(static_cast<uint8_t>(bytes[1]), format == SwapChainFormat::BT709_G22_8BIT ? 128 : 188, 1);
    }
}

#if defined(RADRAY_ENABLE_D3D12)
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

TEST_P(SwapChainBackBufferTest, DxgiInitializationReportsWindowAssociationFailure) {
    if (GetParam() != GpuBackend::D3D12) GTEST_SKIP() << "DXGI window association";
    class RejectAssociation final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDXGIFactory4> {
    public:
        explicit RejectAssociation(IDXGIFactory4& real) : _real(real) {}
        HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** chain) override {
            return _real.CreateSwapChainForHwnd(queue, window, desc, fullscreen, output, chain);
        }
        HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND, UINT) override { return E_OUTOFMEMORY; }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE EnumAdapters(UINT, IDXGIAdapter**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE, IDXGIAdapter**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT, IDXGIAdapter1**) override { return E_NOTIMPL; }
        BOOL STDMETHODCALLTYPE IsCurrent() override { return TRUE; }
        BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return FALSE; }
        HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE, LUID*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND, UINT, DWORD*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE, DWORD*) override { return E_NOTIMPL; }
        void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD) override {}
        HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND, UINT, DWORD*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE, DWORD*) override { return E_NOTIMPL; }
        void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD) override {}
        UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
        HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID, REFIID, void**) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID, void**) override { return E_NOTIMPL; }
    private:
        IDXGIFactory4& _real;
    };
    auto& device = *static_cast<d3d12::DeviceD3D12*>(detail::UnwrapValidationObject(&GetDevice()).Get());
    {
        auto real = device.DxgiFactory;
        auto restore = MakeScopeGuard([&] { device.DxgiFactory = real; });
        device.DxgiFactory = Microsoft::WRL::Make<RejectAssociation>(*real.Get());
        const auto rejected = _resources->Extension->CreateSwapChain(_request);
        EXPECT_EQ(rejected.Status, SwapChainResultCode::Error);
        EXPECT_EQ(rejected.NativeStatusCode, E_OUTOFMEMORY);
        EXPECT_FALSE(rejected.Value);
    }
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
}

#endif

TEST_P(SwapChainBackBufferTest, MinimizesAndRestoresWithoutActivatingTheWindow) {
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
    auto image = _resources->Chain->Acquire({2000, _resources->Acquire.get()});
    ASSERT_TRUE(HasImage(image.Status));
    ShowWindow(_window, SW_SHOWMINNOACTIVE);
    Pump();
    EXPECT_TRUE(IsIconic(_window));
    ASSERT_NO_FATAL_FAILURE(_resources->SubmitImage(image));
    EXPECT_NE(_resources->LastPresent.Status, SwapChainResultCode::DeviceLost);
    ShowWindow(_window, SW_SHOWNOACTIVATE);
    Pump();
    EXPECT_FALSE(IsIconic(_window));
    EXPECT_NE(GetForegroundWindow(), _window);
    ASSERT_NO_FATAL_FAILURE(_resources->Create(_request));
    ASSERT_NO_FATAL_FAILURE(_resources->Draw());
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
#if defined(RADRAY_ENABLE_XCB) && defined(RADRAY_ENABLE_XLIB)
    if (GetParam() == NativeSurfaceType::Xlib) {
        ASSERT_NE(XInitThreads(), 0);
    }
#endif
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
    SwapChainTestResources resources{*device};
    SwapChainDescriptor requested{.PresentQueue = &queue, .Surface = surface, .Width = 160, .Height = 120};
    ASSERT_NO_FATAL_FAILURE(resources.Create(requested));
    pump->DispatchEvents();
    ASSERT_NO_FATAL_FAILURE(resources.Draw());
    EXPECT_EQ(resources.LastAcquiredDesc.Width, requested.Width);
    window->SetSize(224, 176);
    for (int i = 0; i < 100 && window->GetSize() != Eigen::Vector2i{224, 176}; ++i) {
        pump->DispatchEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(window->GetSize(), (Eigen::Vector2i{224, 176}));
    requested.Width = 224;
    requested.Height = 176;
    ASSERT_NO_FATAL_FAILURE(resources.Create(requested));
    pump->DispatchEvents();
    ASSERT_NO_FATAL_FAILURE(resources.Draw());
    EXPECT_EQ(resources.LastAcquiredDesc.Width, requested.Width);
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
