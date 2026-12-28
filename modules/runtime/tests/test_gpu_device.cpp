#include <gtest/gtest.h>

#include <string_view>
#include <radray/gpu_impl/rhi_validation.h>
#include "../../gpu_impl/tests/gpu_test_fixture.h"

#include <radray/gpu/capabilities.h>
#include <radray/runtime/gpu_device.h>
#include <radray/gpu/swap_chain.h>
#include <radray/platform.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#include <radray/scope_guard.h>
#endif

#include "test_fakes.h"

namespace radray {
namespace {

class RecordingPipelineCache final : public gpu::PipelineCache {
public:
    RecordingPipelineCache(vector<byte> data, vector<string>& events) noexcept
        : _data(std::move(data)), _events(events) {}
    ~RecordingPipelineCache() noexcept override { _events.emplace_back("cache_destroy"); }
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    vector<byte> GetData() const noexcept override { return _data; }

private:
    vector<byte> _data;
    vector<string>& _events;
};

class CacheOrderFakeQueue final : public gpu::CommandQueue {
public:
    explicit CacheOrderFakeQueue(vector<string>& events) noexcept : _events(events) {}
    bool IsValid() const noexcept override { return true; }
    void Destroy() noexcept override {}
    bool Submit(const gpu::CommandQueueSubmitDescriptor&) noexcept override { return true; }
    uint32_t GetTimestampValidBits() const noexcept override { return 0; }
    void Wait() noexcept override { _events.emplace_back("queue_wait"); }
    gpu::QueueType GetQueueType() const noexcept override { return gpu::QueueType::Direct; }
    gpu::TimestampClockCalibrationResult GetTimestampClockCalibration() const noexcept override { return {}; }

private:
    vector<string>& _events;
};

class CacheOrderFakeDevice final : public test::FakeDevice {
public:
    CacheOrderFakeDevice(vector<byte> cacheData, vector<string>& events)
        : OrderQueue(events), _cacheData(std::move(cacheData)), _events(events) {}
    ~CacheOrderFakeDevice() noexcept override { _events.emplace_back("device_destroy"); }
    Nullable<unique_ptr<gpu::PipelineCache>> CreatePipelineCache(std::span<const byte>) noexcept override {
        return make_unique<RecordingPipelineCache>(_cacheData, _events);
    }

    CacheOrderFakeQueue OrderQueue;

private:
    vector<byte> _cacheData;
    vector<string>& _events;
};

TEST(DeviceExtensionTest, ValidationForwardsBackendExtensionsAndChecksTheirDynamicType) {
    struct BackendExtension final : gpu::DeviceExtension {
        static constexpr std::string_view ExtensionName() noexcept { return "test.backend.extension"; }
    };
    struct WrongType final : gpu::DeviceExtension {
        static constexpr std::string_view ExtensionName() noexcept { return BackendExtension::ExtensionName(); }
    };
    struct Backend final : test::FakeDevice {
        Nullable<gpu::DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
            if (name == BackendExtension::ExtensionName() || name == gpu::SwapChainExtension::ExtensionName())
                return &Extension;
            return nullptr;
        }
        BackendExtension Extension;
    };

    auto backend = make_shared<Backend>();
    auto device = gpu::detail::CreateValidationDevice(backend, {});
    ASSERT_TRUE(device);
    EXPECT_EQ(device->QueryExtension(BackendExtension::ExtensionName()).Get(), &backend->Extension);
    EXPECT_EQ(device->GetExtension<BackendExtension>().Get(), &backend->Extension);
    EXPECT_FALSE(device->GetExtension<WrongType>());
    EXPECT_FALSE(device->QueryExtension("test.backend.Extension"));
    EXPECT_FALSE(device->QueryExtension(gpu::SwapChainExtension::ExtensionName()));
    backend->Lost = true;
    EXPECT_FALSE(device->GetExtension<BackendExtension>());
}

TEST(DeviceContextTest, SupportsIndirectRequiresBothIndirectFeatures) {
    test::FakeGpu gpu;
    gpu.Device->CapabilitiesTable.Set(gpu::capabilities::IndirectDraw, true);
    EXPECT_FALSE(gpu.Context.SupportsIndirect());
    gpu.Device->CapabilitiesTable.Set(gpu::capabilities::IndirectFirstInstance, true);
    EXPECT_TRUE(gpu.Context.SupportsIndirect());
}

TEST(DeviceContextTest, NullPipelineCacheReturnsEmptyData) {
    test::FakeGpu gpu;
    EXPECT_FALSE(gpu.Context.GetPipelineCache());
    EXPECT_TRUE(gpu.Context.GetPipelineCacheData().empty());
}

TEST(DeviceContextTest, DestroysPipelineCacheBeforeExclusiveDeviceReference) {
    vector<string> events;
    const vector<byte> payload{byte{0x12}, byte{0x34}, byte{0x56}};
    {
        auto device = make_shared<CacheOrderFakeDevice>(payload, events);
        auto* queue = &device->OrderQueue;
        DeviceContext context{std::move(device), queue};
        ASSERT_TRUE(context.GetPipelineCache());
        EXPECT_EQ(context.GetPipelineCacheData(), payload);
    }
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0], "queue_wait");
    EXPECT_EQ(events[1], "cache_destroy");
    EXPECT_EQ(events[2], "device_destroy");
}

class DeviceContextGpuTest : public gpu::test::BackendTest {};

TEST_P(DeviceContextGpuTest, PublicConstructorCreatesExportablePipelineCache) {
    auto& device = GetDevice();
    DeviceContext context{shared_ptr<gpu::Device>{&device, [](gpu::Device*) {}}, &gpu::test::DirectQueue(device)};
    ASSERT_TRUE(context.GetPipelineCache());
    EXPECT_TRUE(context.GetPipelineCache()->IsValid());
    const auto data = context.GetPipelineCacheData();
    EXPECT_EQ(data, context.GetPipelineCache()->GetData());
}

INSTANTIATE_TEST_SUITE_P(Backends, DeviceContextGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

class DeviceContextFactoryGpuTest : public testing::TestWithParam<gpu::GpuBackend> {};

TEST_P(DeviceContextFactoryGpuTest, DisablesValidationEvenInDebug) {
    auto env = Environment::Create(GetParam(), false, "DeviceContextFactoryGpuTest");
    if (!env && !gpu::test::IsBackendRequired(GetParam())) GTEST_SKIP() << "Backend unavailable";
    ASSERT_TRUE(env);
    auto context = DeviceContext::Create(*env);
    ASSERT_TRUE(context);
    EXPECT_EQ(gpu::detail::UnwrapValidationObject(&context->GetDevice()).Get(), &context->GetDevice());
}

TEST_P(DeviceContextFactoryGpuTest, FactoryCreatesExportablePipelineCacheAndDestroysCleanly) {
    auto env = Environment::Create(GetParam(), true, "DeviceContextFactoryGpuTest");
    if (!env) GTEST_SKIP() << "backend environment unavailable";
    auto context = DeviceContext::Create(*env);
    ASSERT_TRUE(context);
    auto owner = context.Release();
    EXPECT_NE(gpu::detail::UnwrapValidationObject(&owner->GetDevice()).Get(), &owner->GetDevice());
    ASSERT_TRUE(owner->GetPipelineCache());
    EXPECT_TRUE(owner->GetPipelineCache()->IsValid());
    const auto data = owner->GetPipelineCacheData();
    EXPECT_EQ(data, owner->GetPipelineCache()->GetData());
    // Destroying owner here releases the last shared_ptr<gpu::Device>; must destroy cache before device.
    owner.reset();
}

#if defined(RADRAY_PLATFORM_WINDOWS)
TEST_P(DeviceContextFactoryGpuTest, ChoosesAPresentQueueForTheSuppliedSurface) {
    auto environment = Environment::Create(GetParam(), true, "DeviceContext surface test");
    if (!environment && !gpu::test::IsBackendRequired(GetParam())) GTEST_SKIP() << "Backend unavailable";
    ASSERT_TRUE(environment);
    auto hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RadRay queue probe",
                                WS_OVERLAPPEDWINDOW, 0, 0, 128, 96, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(hwnd);
    auto close = MakeScopeGuard([&] { DestroyWindow(hwnd); });
    const gpu::NativeSurfaceHandle surface{gpu::NativeSurfaceType::Win32, nullptr, hwnd};
    auto context = DeviceContext::Create(*environment.Get(), surface);
    ASSERT_TRUE(context);
    auto extension = context->GetDevice().GetExtension<gpu::SwapChainExtension>();
    ASSERT_TRUE(extension);
    const auto support = extension->QuerySurfaceSupport(&context->GetQueue(), surface);
    ASSERT_EQ(support.Status, gpu::SwapChainResultCode::Ok) << support.NativeStatusCode;
    EXPECT_TRUE(support.CanPresent);
}
#endif

INSTANTIATE_TEST_SUITE_P(Backends, DeviceContextFactoryGpuTest, testing::ValuesIn(gpu::test::AllBackends), gpu::test::BackendParamName);

}  // 匿名命名空间
}  // namespace radray
