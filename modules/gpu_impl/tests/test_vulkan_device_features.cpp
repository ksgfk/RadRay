#include <gtest/gtest.h>

#if defined(RADRAY_ENABLE_VULKAN)
#include <algorithm>
#include <optional>

#include "gpu_test_fixture.h"
#include <radray/dynamic_library.h>
#include <radray/gpu_impl/factory.h>
#include <radray/scope_guard.h>
#include <radray/platform.h>
#include <radray/types.h>
#include <radray/gpu/types.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <vulkan/vulkan_core.h>

namespace radray::gpu::vulkan {
namespace {

class VulkanTimestampClock : public test::GpuTest {};

TEST(VulkanBorrow, ResourcesQueuesAndShutdownLeaveHostAlive) {
#ifdef RADRAY_PLATFORM_WINDOWS
    DynamicLibrary loader{"vulkan-1.dll"};
#elif defined(RADRAY_PLATFORM_LINUX)
    DynamicLibrary loader{"libvulkan.so.1"};
#else
    DynamicLibrary loader{"libvulkan.dylib"};
#endif
    if (!loader.IsValid()) GTEST_SKIP();
    const auto addr = loader.GetFunction<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
    ASSERT_NE(addr, nullptr);
    auto create = reinterpret_cast<PFN_vkCreateInstance>(addr(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS) GTEST_SKIP();
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(addr(instance, "vkDestroyInstance"));
    auto release = MakeScopeGuard([&] { destroy(instance, nullptr); });
    VulkanBorrowedInstanceDescriptor env{instance, reinterpret_cast<void*>(addr)};
    ASSERT_TRUE(BorrowVulkanEnv(env));
    auto shutdown = MakeScopeGuard([] { ShutdownVulkanEnv(); });
    EXPECT_FALSE(BorrowVulkanEnv(env));
    vector<VkPhysicalDevice> physical;
    ASSERT_EQ(EnumerateVectorFromVkFunc(physical, vkEnumeratePhysicalDevices, instance), VK_SUCCESS);
    for (auto gpu : physical) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(gpu, &props);
        if (props.apiVersion < VK_API_VERSION_1_2) continue;
        vector<VkQueueFamilyProperties> families;
        EnumerateVectorFromVkFunc(families, vkGetPhysicalDeviceQueueFamilyProperties, gpu);
        auto family = std::ranges::find_if(families, [](const auto& f) { return (f.queueFlags & 3u) == 3u; });
        if (family == families.end()) continue;
        float priority = 1;
        const uint32_t index = static_cast<uint32_t>(family - families.begin());
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, index, 1, &priority};
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, nullptr, VK_TRUE};
        VkDeviceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        ci.pNext = &timeline;
        ci.queueCreateInfoCount = 1;
        ci.pQueueCreateInfos = &queueInfo;
        VkDevice host{};
        if (vkCreateDevice(gpu, &ci, nullptr, &host) != VK_SUCCESS) continue;
        VolkDeviceTable ft{};
        volkLoadDeviceTable(&ft, host);
        auto close = MakeScopeGuard([&] { ft.vkDestroyDevice(host, nullptr); });
        VkQueue queue{};
        ft.vkGetDeviceQueue(host, index, 0, &queue);
        const VulkanBorrowedQueueDescriptor queues[]{{QueueType::Direct, queue, index, 0}, {QueueType::Copy, queue, index, 0}};
        VulkanBorrowedDeviceDescriptor desc{gpu, host, queues};
        EXPECT_FALSE(CreateDevice(desc));
        desc.Features.TimelineSemaphore = true;
        for (bool validate : {true, false}) {
            auto device = CreateDevice(desc, {.IsEnabled = validate});
            ASSERT_TRUE(device);
            ASSERT_TRUE(device->IsValid());
            EXPECT_FALSE(CreateDevice(desc));
            const auto& native = *static_cast<DeviceVulkan*>(detail::UnwrapValidationObject(device.Get()).Get());
            EXPECT_FALSE(native.EnabledFeatures.Core.samplerAnisotropy);
            EXPECT_EQ(native.Queues[0][0]->Shared, native.Queues[2][0]->Shared);
            EXPECT_TRUE(device->CreateBuffer({.Size = 256, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CopySource}));
            EXPECT_TRUE(device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1,
                                               .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource}));
            EXPECT_TRUE(device->CreateFence());
        }
        ShutdownVulkanEnv();
        shutdown.Dismiss();
        EXPECT_EQ(ft.vkDeviceWaitIdle(host), VK_SUCCESS);
        return;
    }
    GTEST_SKIP() << "Requires a Vulkan 1.2 device with timeline semaphore support";
}

TEST_F(VulkanTimestampClock, UsesAdvertisedClockPairThroughValidation) {
    const auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    auto& queue = test::DirectQueue(*device);
    auto& native = *static_cast<DeviceVulkan*>(detail::UnwrapValidationObject(device.Get()).Get());
    vector<VkExtensionProperties> extensions;
    ASSERT_EQ(EnumerateVectorFromVkFunc(extensions, vkEnumerateDeviceExtensionProperties, native.PhysicalDevice, nullptr), VK_SUCCESS);
    const bool khr = IsValidateExtensions(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, extensions) && vkGetPhysicalDeviceCalibrateableTimeDomainsKHR;
    const bool ext = IsValidateExtensions(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, extensions) && vkGetPhysicalDeviceCalibrateableTimeDomainsEXT;
    vector<VkTimeDomainKHR> domains;
    if (khr || ext) {
        const auto enumerate = khr ? vkGetPhysicalDeviceCalibrateableTimeDomainsKHR : vkGetPhysicalDeviceCalibrateableTimeDomainsEXT;
        ASSERT_EQ(EnumerateVectorFromVkFunc(domains, enumerate, native.PhysicalDevice), VK_SUCCESS);
    }
#if defined(RADRAY_PLATFORM_WINDOWS)
    constexpr auto host = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
    constexpr auto host = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
    const auto result = queue.GetTimestampClockCalibration();
    if (!queue.GetTimestampValidBits() || std::ranges::find(domains, host) == domains.end() ||
        std::ranges::find(domains, VK_TIME_DOMAIN_DEVICE_KHR) == domains.end()) {
        EXPECT_EQ(result.Status, TimestampClockCalibrationStatus::Unsupported);
        EXPECT_FALSE(result.MaxDeviationNs);
        return;
    }
    ASSERT_EQ(result.Status, TimestampClockCalibrationStatus::Success) << result.NativeError;
    EXPECT_EQ(native.GetCalibratedTimestamps.Get(), khr ? native.Ftb.vkGetCalibratedTimestampsKHR : native.Ftb.vkGetCalibratedTimestampsEXT);
    EXPECT_GT(result.MaxDeviationNs.value_or(0), 0u);
    RecordProperty("extension", khr ? "KHR" : "EXT");
    RecordProperty("max_deviation_ns", result.MaxDeviationNs.value_or(0));
}

TEST_F(VulkanTimestampClock, DistinguishesUnavailableClocksInvalidSamplesAndApiErrors) {
    using Status = TimestampClockCalibrationStatus;
    VkResult response = VK_SUCCESS;
    InstanceVulkanImpl instance{VK_NULL_HANDLE, std::nullopt, {}, {}};
    DeviceVulkan device{&instance, VK_NULL_HANDLE, reinterpret_cast<VkDevice>(&response)};
    device.Ftb.vkDestroyDevice = +[](VkDevice, const VkAllocationCallbacks*) {};
    QueueVulkan queue{&device, reinterpret_cast<VkQueue>(&response), {}, QueueType::Copy, VK_QUEUE_TRANSFER_BIT, {1, 1, 1}, 64};
    EXPECT_EQ(queue.GetTimestampClockCalibration().Status, Status::Unsupported);
    device.TimestampDomainResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    const auto domainError = queue.GetTimestampClockCalibration();
    EXPECT_EQ(domainError.Status, Status::ApiFailure);
    EXPECT_EQ(domainError.NativeError, VK_ERROR_OUT_OF_HOST_MEMORY);
    device.TimestampDomainResult = VK_SUCCESS;
    device.GetCalibratedTimestamps = +[](VkDevice handle, uint32_t count, const VkCalibratedTimestampInfoKHR* clocks,
                                         uint64_t* ticks, uint64_t* deviation) -> VkResult {
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(clocks[0].timeDomain, VK_TIME_DOMAIN_DEVICE_KHR);
        ticks[0] = 123;
        ticks[1] = 456;
        *deviation = 789;
        return *reinterpret_cast<VkResult*>(handle);
    };
    device.Properties.limits.timestampPeriod = 0.0f;
    EXPECT_EQ(queue.GetTimestampClockCalibration().Status, Status::InvalidSample);
    device.Properties.limits.timestampPeriod = 2.5f;
    const auto sample = queue.GetTimestampClockCalibration();
    ASSERT_EQ(sample.Status, Status::Success);
    EXPECT_EQ(sample.GpuTick, 123u);
    EXPECT_EQ(sample.CpuTick, 456u);
    EXPECT_EQ(sample.GpuFrequencyHz, 400'000'000u);
    EXPECT_EQ(sample.MaxDeviationNs, 789u);
    response = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const auto failed = queue.GetTimestampClockCalibration();
    EXPECT_EQ(failed.Status, Status::ApiFailure);
    EXPECT_EQ(failed.NativeError, response);
    EXPECT_EQ(failed.CpuDomain, TimestampCpuClockDomain::Unknown);
    EXPECT_EQ(failed.GpuTick, 0u);
    EXPECT_EQ(failed.CpuTick, 0u);
    EXPECT_FALSE(failed.MaxDeviationNs);
    queue.TimestampValidBits = 0;
    EXPECT_EQ(queue.GetTimestampClockCalibration().Status, Status::Unsupported);
    queue.Destroy();
    EXPECT_EQ(queue.GetTimestampClockCalibration().Status, Status::InvalidQueue);
}

// Every feature in the RHI request table, plus features the RHI never requests.
DeviceFeaturesVulkan SupportEverything() {
    DeviceFeaturesVulkan features;
    auto& core = features.Core;
    core.fullDrawIndexUint32 = core.imageCubeArray = core.depthClamp = core.depthBiasClamp = VK_TRUE;
    core.fillModeNonSolid = core.independentBlend = core.dualSrcBlend = core.sampleRateShading = VK_TRUE;
    core.multiDrawIndirect = core.drawIndirectFirstInstance = core.samplerAnisotropy = VK_TRUE;
    core.vertexPipelineStoresAndAtomics = core.fragmentStoresAndAtomics = core.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    core.shaderInt16 = core.shaderInt64 = VK_TRUE;
    core.shaderSampledImageArrayDynamicIndexing = core.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
    core.robustBufferAccess = core.shaderStorageImageReadWithoutFormat = VK_TRUE;
    features.Vulkan11.multiview = features.Vulkan11.storageBuffer16BitAccess = VK_TRUE;
    auto& v12 = features.Vulkan12;
    v12.timelineSemaphore = v12.samplerMirrorClampToEdge = v12.samplerFilterMinmax = VK_TRUE;
    v12.imagelessFramebuffer = v12.separateDepthStencilLayouts = VK_TRUE;
    v12.shaderFloat16 = v12.shaderInt8 = v12.storageBuffer8BitAccess = VK_TRUE;
    v12.shaderBufferInt64Atomics = v12.shaderSharedInt64Atomics = VK_TRUE;
    v12.shaderSampledImageArrayNonUniformIndexing = v12.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
    v12.runtimeDescriptorArray = v12.descriptorBindingPartiallyBound = v12.descriptorBindingVariableDescriptorCount = VK_TRUE;
    v12.shaderOutputLayer = v12.descriptorIndexing = v12.bufferDeviceAddress = VK_TRUE;
    features.RectangularLines = VK_TRUE;
    features.ShaderDemoteToHelperInvocation = VK_TRUE;
    return features;
}

TEST(VulkanDeviceFeaturePolicy, IndirectCountRequiresExplicitDeviceSupport) {
    auto features = SupportEverything();
    auto requests = GetRhiFeatureRequestsVulkan();
    EXPECT_FALSE(SelectDeviceFeaturesVulkan(features, requests).Enabled.Vulkan12.drawIndirectCount);
    features.Vulkan12.drawIndirectCount = VK_TRUE;
    EXPECT_TRUE(SelectDeviceFeaturesVulkan(features, requests).Enabled.Vulkan12.drawIndirectCount);
    requests.DrawIndirectCount = FeatureRequirementVulkan::Disabled;
    EXPECT_FALSE(SelectDeviceFeaturesVulkan(features, requests).Enabled.Vulkan12.drawIndirectCount);
}

TEST(VulkanColorWriteMask, PreservesAllSixteenChannelSubsets) {
    auto target = ColorTargetState::Default(TextureFormat::RGBA8_UNORM);
    const GraphicsPipelineStateDescriptor desc{.ColorTargets = {&target, 1}};
    const auto features = SupportEverything();
    for (uint32_t bits = 0; bits <= uint32_t(ColorWrite::All); ++bits) {
        target.WriteMask = static_cast<ColorWrite>(bits);
        EXPECT_EQ(MapType(target.WriteMask), bits);
        EXPECT_FALSE(GetUnsupportedGraphicsStateVulkan(desc, features, false, false));
    }
}

TEST(VulkanDeviceFeaturePolicy, RectangularLinesOnlyEnableTheAdvertisedExtensionFeature) {
    auto requests = GetRhiFeatureRequestsVulkan();
    ASSERT_EQ(requests.RectangularLines, FeatureRequirementVulkan::Optional);
    for (bool advertised : {false, true}) {
        FeatureChainVulkan query{{}, advertised};
        query.Vulkan12.timelineSemaphore = VK_TRUE;
        EXPECT_EQ(query.Vulkan12.pNext, advertised ? &query.LineRasterization : nullptr);
        if (advertised) query.LineRasterization.rectangularLines = VK_TRUE;
        const auto selection = SelectDeviceFeaturesVulkan(query.Snapshot(), requests);
        EXPECT_TRUE(selection.MissingRequired.empty());
        EXPECT_EQ(selection.Enabled.RectangularLines, advertised);
        FeatureChainVulkan enable{selection.Enabled};
        EXPECT_EQ(enable.Vulkan12.pNext, advertised ? &enable.LineRasterization : nullptr);
        EXPECT_EQ(enable.LineRasterization.rectangularLines, advertised);
    }
    requests.RectangularLines = FeatureRequirementVulkan::Disabled;
    EXPECT_FALSE(SelectDeviceFeaturesVulkan(SupportEverything(), requests).Enabled.RectangularLines);
}

TEST(VulkanDeviceFeaturePolicy, DemoteToHelperInvocationChainsAndRoundTripsThroughSnapshot) {
    auto requests = GetRhiFeatureRequestsVulkan();
    ASSERT_EQ(requests.ShaderDemoteToHelperInvocation, FeatureRequirementVulkan::Optional);
    for (bool lineExt : {false, true}) {
        for (bool demoteExt : {false, true}) {
            FeatureChainVulkan query{{}, lineExt, demoteExt};
            query.Vulkan12.timelineSemaphore = VK_TRUE;
            if (lineExt) query.LineRasterization.rectangularLines = VK_TRUE;
            if (demoteExt) query.ShaderDemoteToHelperInvocation.shaderDemoteToHelperInvocation = VK_TRUE;
            const auto snapshot = query.Snapshot();
            EXPECT_EQ(snapshot.RectangularLines, lineExt);
            EXPECT_EQ(snapshot.ShaderDemoteToHelperInvocation, demoteExt);
            const auto selection = SelectDeviceFeaturesVulkan(snapshot, requests);
            EXPECT_TRUE(selection.MissingRequired.empty());
            EXPECT_EQ(selection.Enabled.RectangularLines, lineExt);
            EXPECT_EQ(selection.Enabled.ShaderDemoteToHelperInvocation, demoteExt);
            FeatureChainVulkan enable{selection.Enabled};
            if (lineExt) {
                EXPECT_EQ(enable.Vulkan12.pNext, &enable.LineRasterization);
                EXPECT_EQ(enable.LineRasterization.pNext, demoteExt ? &enable.ShaderDemoteToHelperInvocation : nullptr);
            } else {
                EXPECT_EQ(enable.Vulkan12.pNext, demoteExt ? &enable.ShaderDemoteToHelperInvocation : nullptr);
            }
            EXPECT_EQ(enable.ShaderDemoteToHelperInvocation.shaderDemoteToHelperInvocation, demoteExt);
        }
    }
    requests.ShaderDemoteToHelperInvocation = FeatureRequirementVulkan::Disabled;
    EXPECT_FALSE(SelectDeviceFeaturesVulkan(SupportEverything(), requests).Enabled.ShaderDemoteToHelperInvocation);
}

TEST(VulkanDeviceFeaturePolicy, NarrowLinesRequireCoreStrictLinesOrEnabledRectangularLines) {
    auto features = SupportEverything();
    GraphicsPipelineStateDescriptor desc{};
    for (bool strict : {false, true}) {
        for (bool rectangular : {false, true}) {
            features.RectangularLines = rectangular;
            desc.Primitive.LineRasterization = LineRasterizationMode::Default;
            EXPECT_FALSE(GetUnsupportedGraphicsStateVulkan(desc, features, false, strict));
            desc.Primitive.LineRasterization = LineRasterizationMode::RectangularNarrow;
            EXPECT_EQ(GetUnsupportedGraphicsStateVulkan(desc, features, false, strict).has_value(), !strict && !rectangular);
        }
    }
}

TEST(VulkanDeviceFeaturePolicy, EnablesRequestedFeaturesOnly) {
    const auto selection = SelectDeviceFeaturesVulkan(SupportEverything(), GetRhiFeatureRequestsVulkan());

    EXPECT_TRUE(selection.MissingRequired.empty());
    EXPECT_TRUE(selection.Enabled.Vulkan12.timelineSemaphore);
    EXPECT_TRUE(selection.Enabled.Core.samplerAnisotropy);
    EXPECT_TRUE(selection.Enabled.Core.shaderInt16);
    EXPECT_TRUE(selection.Enabled.Core.shaderInt64);
    EXPECT_TRUE(selection.Enabled.Core.shaderSampledImageArrayDynamicIndexing);
    EXPECT_TRUE(selection.Enabled.Core.shaderStorageBufferArrayDynamicIndexing);
    EXPECT_TRUE(selection.Enabled.Vulkan11.storageBuffer16BitAccess);
    EXPECT_TRUE(selection.Enabled.Vulkan12.imagelessFramebuffer);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderFloat16);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderInt8);
    EXPECT_TRUE(selection.Enabled.Vulkan12.storageBuffer8BitAccess);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderBufferInt64Atomics);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderSharedInt64Atomics);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderSampledImageArrayNonUniformIndexing);
    EXPECT_TRUE(selection.Enabled.Vulkan12.shaderStorageBufferArrayNonUniformIndexing);
    EXPECT_TRUE(selection.Enabled.Vulkan12.runtimeDescriptorArray);
    EXPECT_TRUE(selection.Enabled.Vulkan12.descriptorBindingPartiallyBound);
    EXPECT_TRUE(selection.Enabled.Vulkan12.descriptorBindingVariableDescriptorCount);
    EXPECT_TRUE(selection.Enabled.ShaderDemoteToHelperInvocation);
    EXPECT_FALSE(selection.Enabled.Core.robustBufferAccess);
    EXPECT_FALSE(selection.Enabled.Core.shaderStorageImageReadWithoutFormat);
    EXPECT_TRUE(selection.Enabled.Vulkan11.multiview);
    EXPECT_FALSE(selection.Enabled.Vulkan12.shaderOutputLayer);
    EXPECT_FALSE(selection.Enabled.Vulkan12.descriptorIndexing);
    EXPECT_FALSE(selection.Enabled.Vulkan12.bufferDeviceAddress);
}

TEST(VulkanDeviceFeaturePolicy, MissingOptionalFeatureStaysDisabled) {
    auto supported = SupportEverything();
    supported.Core.samplerAnisotropy = VK_FALSE;

    const auto selection = SelectDeviceFeaturesVulkan(supported, GetRhiFeatureRequestsVulkan());

    EXPECT_TRUE(selection.MissingRequired.empty());
    EXPECT_FALSE(selection.Enabled.Core.samplerAnisotropy);
}

TEST(VulkanDeviceFeaturePolicy, MissingTimelineSemaphoreIsReportedAsRequired) {
    auto supported = SupportEverything();
    supported.Vulkan12.timelineSemaphore = VK_FALSE;

    const auto selection = SelectDeviceFeaturesVulkan(supported, GetRhiFeatureRequestsVulkan());

    EXPECT_EQ(selection.MissingRequired, vector<std::string_view>{"timelineSemaphore"});
}

TEST(VulkanDeviceFeaturePolicy, DisabledRequestIsNotEnabledWhenSupported) {
    auto requests = GetRhiFeatureRequestsVulkan();
    requests.ImagelessFramebuffer = FeatureRequirementVulkan::Disabled;
    requests.Multiview = FeatureRequirementVulkan::Disabled;

    const auto selection = SelectDeviceFeaturesVulkan(SupportEverything(), requests);

    EXPECT_FALSE(selection.Enabled.Vulkan12.imagelessFramebuffer);
    EXPECT_FALSE(selection.Enabled.Vulkan11.multiview);
}

}  // namespace
}  // namespace radray::gpu::vulkan
#endif
