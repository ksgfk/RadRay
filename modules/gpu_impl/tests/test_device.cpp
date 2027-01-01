#include "gpu_test_fixture.h"

#include <gtest/gtest.h>
#include <gtest/gtest-param-test.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/types.h>

#include <radray/platform.h>

#include <string>
#include <magic_enum/magic_enum.hpp>

#include <array>
#include <barrier>
#include <latch>
#include <limits>
#include <thread>
#include <utility>
#include <radray/types.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu_impl/rhi_validation.h>

#if defined(RADRAY_ENABLE_D3D12)
#include <algorithm>
#include <radray/gpu_impl/backend/d3d12_impl.h>
#endif

namespace radray::gpu {
namespace {

#if defined(RADRAY_ENABLE_D3D12)
TEST(D3D12Sync, LegacyStatesRespectStagesAndDepthStencilPlanes) {
    using namespace d3d12;
    using P = PipelineStage;
    constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr auto compute = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    const auto reads = MergeReadOnlyBufferSync(BufferSyncState::CopySource(), BufferSyncState::ShaderRead(P::PixelShader));
    EXPECT_EQ(LegacyBufferStateD3D12(reads, direct), D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    EXPECT_EQ(LegacyBufferStateD3D12(BufferSyncState::ShaderRead(), compute), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    EXPECT_EQ(LegacyBufferStateD3D12(BufferSyncState::StorageRead(), direct), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto mixed = TextureSyncState::DepthReadStencilWrite(P::PixelShader);
    EXPECT_EQ(LegacyTextureStateD3D12(mixed, TextureAspect::Depth, direct), D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    EXPECT_EQ(LegacyTextureStateD3D12(mixed, TextureAspect::Stencil, direct), D3D12_RESOURCE_STATE_DEPTH_WRITE);
    EXPECT_EQ(LegacyTextureStateD3D12(TextureSyncState::ShaderRead(P::VertexShader), TextureAspect::Color, direct), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

TEST(D3D12Samplers, ConcurrentDirectCreationAllocatesDistinctIdentities) {
    auto factory = d3d12::CreateDXGIFactory({});
    ASSERT_TRUE(factory);
    auto device = d3d12::CreateDevice({.Factory = factory.Get(), .QueueCounts = {}});
    if (!device) GTEST_SKIP() << "D3D12 device unavailable";
    const SamplerDescriptor desc{.AddressS = AddressMode::ClampToEdge, .AddressT = AddressMode::ClampToEdge, .AddressR = AddressMode::ClampToEdge,
                                 .MinFilter = FilterMode::Nearest, .MagFilter = FilterMode::Nearest, .MipmapFilter = FilterMode::Nearest, .AnisotropyClamp = 1};
    array<uint64_t, 256> ids{};
    array<std::jthread, 4> workers;
    std::latch start{static_cast<std::ptrdiff_t>(workers.size())};
    for (size_t index = 0; index < workers.size(); ++index) {
        workers[index] = std::jthread{[&, index] {
            start.arrive_and_wait();
            for (size_t i = index; i < ids.size(); i += workers.size()) {
                auto sampler = device->CreateSampler(desc).Unwrap();
                ids[i] = static_cast<d3d12::SamplerD3D12*>(sampler.get())->SamplerId;
            }
        }};
    }
    for (auto& worker : workers) worker.join();
    std::ranges::sort(ids);
    EXPECT_NE(ids.front(), 0u);
    EXPECT_EQ(std::ranges::adjacent_find(ids), ids.end());
}

TEST(D3D12Fence, DescendingTargetsBoundRegistrationsAndRecoverFromEventAllocationFailures) {
    auto factory = d3d12::CreateDXGIFactory({});
    ASSERT_TRUE(factory);
    auto device = d3d12::CreateDevice({.Factory = factory.Get(), .QueueCounts = {}});
    ASSERT_TRUE(device);
    auto fence = device->CreateFenceD3D12(0);
    ASSERT_TRUE(fence);
    constexpr uint64_t timeoutNs = 100'000;
    const auto registerEvent = +[](ID3D12Fence* native, uint64_t value, HANDLE event) noexcept {
        return native->SetEventOnCompletion(value, event);
    };
    const auto failRegistration = +[](ID3D12Fence*, uint64_t, HANDLE) noexcept { return E_OUTOFMEMORY; };
    const auto failCreation = +[](bool) noexcept -> std::optional<d3d12::Win32Event> { return std::nullopt; };
    EXPECT_EQ(fence->WaitWithEvents(65, timeoutNs, d3d12::Win32Event::Create, failRegistration), FenceStatus::Timeout);
    ASSERT_EQ(fence->EventPool.size(), 1u);
    EXPECT_EQ(fence->EventPool.front().ArmedValue, 0u);
    EXPECT_EQ(fence->WaitForStatus(64, timeoutNs), FenceStatus::Timeout);
    EXPECT_EQ(fence->WaitWithEvents(63, timeoutNs, failCreation, registerEvent), FenceStatus::Timeout);
    EXPECT_EQ(fence->EventPool.size(), 1u);
    for (uint64_t value = 63; value != 0; --value)
        EXPECT_EQ(fence->WaitForStatus(value, timeoutNs), FenceStatus::Timeout);
    ASSERT_EQ(fence->EventPool.size(), 16u);
    const auto lower = std::ranges::find(fence->EventPool, 63u, &d3d12::FenceD3D12::WaitEvent::ArmedValue);
    ASSERT_NE(lower, fence->EventPool.end());
    ASSERT_EQ(fence->Fence->Signal(63), S_OK);
    EXPECT_EQ(::WaitForSingleObject(lower->Handle.Get(), 1000), WAIT_OBJECT_0);
    EXPECT_EQ(fence->WaitForStatus(63, 0), FenceStatus::Completed);
    ASSERT_EQ(fence->Fence->Signal(65), S_OK);
}

TEST(D3D12DeviceLoss, WaitRejectsCachedValueOnFirstAndSubsequentLoss) {
    auto factory = d3d12::CreateDXGIFactory({});
    ASSERT_TRUE(factory);
    const auto adapters = factory->GetAdapters();
    const auto software = std::ranges::find_if(adapters, [](const DXGIAdapterInfo& info) {
        return info.IsSoftware && info.IsD3D12Supported;
    });
    if (software == adapters.end()) GTEST_SKIP() << "D3D12 software adapter unavailable";
    auto device = d3d12::CreateDevice({.Factory = factory.Get(), .AdapterIndex = software->Index, .QueueCounts = {}});
    ASSERT_TRUE(device);
    auto fence = device->CreateFenceD3D12(7);
    ASSERT_TRUE(fence);
    ASSERT_EQ(fence->WaitForStatus(7, 0), FenceStatus::Completed);
    EXPECT_EQ(fence->WaitForStatus(8, 0), FenceStatus::NotReady);

    d3d12::ComPtr<ID3D12Device5> native;
    if (FAILED(device->Device.As(&native))) GTEST_SKIP() << "ID3D12Device5 unavailable";
    ASSERT_TRUE(device->GetExtension<ExternalResourceExtension>());
    ASSERT_TRUE(device->GetExtension<SwapChainExtension>());
    const auto tiled = device->GetExtension<TiledPassExtension>();
    ASSERT_TRUE(tiled);
    native->RemoveDevice();
    ASSERT_FALSE(device->IsDeviceLost());
    EXPECT_EQ(fence->WaitForStatus(7, 0), FenceStatus::DeviceLost);
    ASSERT_TRUE(device->IsDeviceLost());
    EXPECT_FALSE(device->GetExtension<ExternalResourceExtension>());
    EXPECT_FALSE(device->GetExtension<SwapChainExtension>());
    EXPECT_FALSE(device->GetExtension<TiledPassExtension>());
    EXPECT_FALSE(tiled->CreateTiledPassLayout({.Stages = {{}}}));
    EXPECT_FALSE(device->CreateBuffer({.Size = 16, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite}));
    EXPECT_EQ(fence->GetCompletedValue(), 7u);
    EXPECT_EQ(fence->WaitForStatus(7, 0), FenceStatus::DeviceLost);
}
#endif

class DeviceTest : public test::BackendTest {};

TEST_P(DeviceTest, ValidationDisablesBindingRetentionWithoutChangingNativeCapabilities) {
    auto& device = GetDevice();
    auto* native = dynamic_cast<Device*>(detail::UnwrapValidationObject(&device).Get());
    ASSERT_TRUE(native);
    ASSERT_NE(native, &device);
    const auto& capabilities = device.GetCapabilities();
    EXPECT_EQ(&capabilities, &device.GetCapabilities());
    EXPECT_FALSE(capabilities.CanRetainParameterBindings);
    EXPECT_EQ(capabilities.Detail.GpuName, native->GetCapabilities().Detail.GpuName);
    EXPECT_EQ(device.GetCapability(capabilities::MaxColorAttachments), native->GetCapability(capabilities::MaxColorAttachments));
    EXPECT_EQ(device.GetCapability(capabilities::LowLatency), native->GetCapability(capabilities::LowLatency));
#ifdef RADRAY_ENABLE_D3D12
    if (auto* dx = dynamic_cast<d3d12::DeviceD3D12*>(native)) {
        EXPECT_EQ(dx->HasLowLatency(), device.GetCapability(capabilities::LowLatency));
        if (dx->HasLowLatency()) {
            EXPECT_EQ(capabilities.Detail.VendorId, 0x10deu);
            EXPECT_EQ(dx->LatencySleep(0), SwapChainResultCode::NotReady);
        } else {
            EXPECT_FALSE(dx->SetLatencySleepMode({}));
            EXPECT_EQ(dx->LatencySleep(0), SwapChainResultCode::Unsupported);
            EXPECT_EQ(dx->GetLatencyTimings({}), 0u);
        }
    }
#endif
    EXPECT_EQ(device.GetCapability(capabilities::SupportsNativeTiledPass), native->GetCapability(capabilities::SupportsNativeTiledPass));
    const bool retain = GetParam() == GpuBackend::D3D12;
    ASSERT_EQ(native->GetCapabilities().CanRetainParameterBindings, retain);
    for (Device* owner : {&device, native}) {
        auto buffer = owner->CreateBuffer({.Size = 256, .Usage = BufferUse::CBuffer}).Unwrap();
        const TextureDescriptor desc{.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource};
        auto texture = owner->CreateTexture(desc).Unwrap();
        auto view = owner->CreateTextureView({texture.get(), desc.Dim, desc.Format, {0, 1, 0, 1}, TextureViewUsage::Resource}).Unwrap();
        auto sampler = owner->CreateSampler({.AddressS = AddressMode::ClampToEdge, .AddressT = AddressMode::ClampToEdge, .AddressR = AddressMode::ClampToEdge, .MinFilter = FilterMode::Nearest, .MagFilter = FilterMode::Nearest, .MipmapFilter = FilterMode::Nearest, .AnisotropyClamp = 1}).Unwrap();
        const IBindableGpuResource* bindings[]{buffer.get(), view.get(), sampler.get()};
        for (auto* resource : bindings) {
            const auto identity = resource->GetBindingIdentity();
            EXPECT_EQ(identity != 0, owner == native && retain);
            EXPECT_EQ(resource->GetBindingIdentity(), identity);
        }
    }
    EXPECT_EQ(native->GetCapabilities().CanRetainParameterBindings, retain);
}

TEST_P(DeviceTest, ValidationRejectsInvalidCreationDescriptors) {
    auto& device = GetDevice();
    EXPECT_FALSE(device.CreateBuffer({.Usage = BufferUse::Vertex}));
    EXPECT_FALSE(device.CreateQueryPool({.Count = 0}));
    EXPECT_FALSE(device.CreateQueryPool({.Type = static_cast<QueryType>(255), .Count = 1}));
    EXPECT_FALSE(device.CreateSampler({.LodMin = 2.0f, .LodMax = 1.0f}));
    EXPECT_FALSE(device.GetOrCreateSampler({.Compare = CompareFunction::Always, .Reduction = SamplerReductionMode::Min}));
    EXPECT_FALSE(device.CreateSampler({.AnisotropyClamp = 17}));
    EXPECT_FALSE(device.CreateSampler({.LodMax = 2.0f, .UnnormalizedCoordinates = true}));
    EXPECT_EQ(TakeRhiValidationErrors(), 7u);

    const bool vk = GetParam() == GpuBackend::Vulkan;
    const auto category = vk ? ShaderBlobCategory::SPIRV : ShaderBlobCategory::DXIL;
    const array<byte, 4> code{};
    EXPECT_FALSE(device.CreateShader({{}, category, ShaderStage::Vertex}));
    EXPECT_FALSE(device.CreateShader({code, category, ShaderStage::UNKNOWN}));
    EXPECT_FALSE(device.CreateShader({code, vk ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV, ShaderStage::Pixel}));
    if (vk) {
        EXPECT_FALSE(device.CreateShader({{code.data(), 3}, category, ShaderStage::Compute}));
    }
    EXPECT_EQ(TakeRhiValidationErrors(), vk ? 4u : 3u);
}

TEST_P(DeviceTest, HostSignalReleasesSubmittedQueueWait) {
    auto& device = GetDevice();
    auto gate = device.CreateFence().Unwrap();
    auto complete = device.CreateFence().Unwrap();
    const FenceWaitDescriptor waits[]{{gate.get(), 1, PipelineStage::TopOfPipe}};
    const FenceSignalDescriptor signals[]{{complete.get(), 1}};
    ASSERT_TRUE(test::DirectQueue(device).Submit({.WaitFences = waits, .SignalFences = signals}));
    EXPECT_EQ(complete->WaitForStatus(1, 0), FenceStatus::NotReady);
    ASSERT_TRUE(gate->Signal(1));
    EXPECT_EQ(complete->WaitForStatus(1, 5'000'000'000), FenceStatus::Completed);
}

TEST_P(DeviceTest, VulkanSubmissionSharesQueueValidationAndFenceState) {
    auto& device = GetDevice();
    const auto extension = device.GetExtension<VulkanExtension>();
    if (GetParam() == GpuBackend::D3D12) {
        EXPECT_FALSE(extension);
        return;
    }
    ASSERT_TRUE(extension);
    EXPECT_EQ(device.GetExtension<VulkanExtension>().Get(), extension.Get());
    auto& queue = test::DirectQueue(device);
    auto binary = extension->CreateBinarySemaphore().Unwrap();
    EXPECT_EQ(binary->GetTag(), GpuObjectTag::UNKNOWN);
    const auto native = detail::UnwrapValidationObject(binary.get());
    ASSERT_TRUE(native);
    EXPECT_NE(native.Get(), binary.get());
    EXPECT_NE(dynamic_cast<VulkanBinarySemaphore*>(native.Get()), nullptr);
    EXPECT_EQ(native->GetTag(), GpuObjectTag::UNKNOWN);
    EXPECT_EQ(detail::UnwrapValidationObject(native.Get()).Get(), native.Get());
    auto fence = device.CreateFence().Unwrap();
    auto recording = test::BeginRecording(device);
    recording.Commands->End();
    CommandBuffer* commands[]{recording.Commands.get()};
    VulkanBinarySemaphore* signals[]{binary.get()};
    const FenceSignalDescriptor first[]{{fence.get(), 1}};
    const CommandQueueSubmitDescriptor submit{.CmdBuffers = commands, .SignalFences = first};
    for (auto stages : {PipelineStages{}, PipelineStages{PipelineStage::Host}}) {
        const VulkanBinarySemaphoreWaitDescriptor invalid[]{{binary.get(), stages}};
        EXPECT_FALSE(extension->Submit(&queue, submit, {.WaitSemaphores = invalid}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    const VulkanBinarySemaphoreWaitDescriptor repeated[]{{binary.get()}, {binary.get()}};
    EXPECT_FALSE(extension->Submit(&queue, submit, {.WaitSemaphores = repeated}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    VulkanBinarySemaphore* duplicates[]{binary.get(), binary.get()};
    EXPECT_FALSE(extension->Submit(&queue, submit, {.SignalSemaphores = duplicates}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    // Rejections leave the command executable and the fence value available for retry.
    ASSERT_TRUE(extension->Submit(&queue, submit, {.SignalSemaphores = signals}));
    EXPECT_FALSE(queue.Submit({.CmdBuffers = commands}));
    EXPECT_FALSE(queue.Submit({.SignalFences = first}));
    EXPECT_EQ(TakeRhiValidationErrors(), 2u);
    const VulkanBinarySemaphoreWaitDescriptor waits[]{{binary.get(), PipelineStage::Copy}};
    const FenceWaitDescriptor timeline[]{{fence.get(), 1, PipelineStage::ComputeShader}};
    const FenceSignalDescriptor second[]{{fence.get(), 2}};
    ASSERT_TRUE(extension->Submit(&queue, {.WaitFences = timeline, .SignalFences = second}, {.WaitSemaphores = waits}));
    queue.Wait();
    EXPECT_EQ(fence->GetCompletedValue(), 2u);
    recording.Allocator->Reset();
    binary->Destroy();
    EXPECT_FALSE(detail::UnwrapValidationObject(binary.get()));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

class VulkanExtensionTest : public test::GpuTest {};

TEST_F(VulkanExtensionTest, RejectsNullAndForeignQueuesAndSemaphores) {
    auto validated = OpenDevice(GpuBackend::Vulkan);
    if (!validated) return;
    auto raw = OpenDevice(GpuBackend::Vulkan, 1, false);
    if (!raw) return;
    auto wrapped = validated->GetExtension<VulkanExtension>();
    auto native = raw->GetExtension<VulkanExtension>();
    ASSERT_TRUE(wrapped && native);
    auto& wrappedQueue = test::DirectQueue(*validated);
    auto& rawQueue = test::DirectQueue(*raw);
    EXPECT_FALSE(wrapped->Submit(nullptr, {}));
    EXPECT_FALSE(wrapped->Submit(&rawQueue, {}));
    auto wrappedSemaphore = wrapped->CreateBinarySemaphore().Unwrap();
    auto nativeSemaphore = native->CreateBinarySemaphore().Unwrap();
    VulkanBinarySemaphore* foreign[]{nativeSemaphore.get()};
    EXPECT_FALSE(wrapped->Submit(&wrappedQueue, {}, {.SignalSemaphores = foreign}));
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);
    VulkanBinarySemaphore* repeated[]{wrappedSemaphore.get(), wrappedSemaphore.get()};
    EXPECT_FALSE(wrapped->Submit(&wrappedQueue, {}, {.SignalSemaphores = repeated}));
    const VulkanBinarySemaphoreWaitDescriptor waits[]{{wrappedSemaphore.get()}, {wrappedSemaphore.get()}};
    EXPECT_FALSE(wrapped->Submit(&wrappedQueue, {}, {.WaitSemaphores = waits}));
    wrappedSemaphore->Destroy();
    EXPECT_FALSE(wrapped->Submit(&wrappedQueue, {}, {.SignalSemaphores = {repeated, 1}}));
    EXPECT_FALSE(wrapped->Submit(&wrappedQueue, {}, {.WaitSemaphores = {waits, 1}}));
    EXPECT_EQ(TakeRhiValidationErrors(), 4u);

    ASSERT_TRUE(native->Submit(&rawQueue, {}, {.SignalSemaphores = foreign}));
    const VulkanBinarySemaphoreWaitDescriptor wait{nativeSemaphore.get()};
    ASSERT_TRUE(native->Submit(&rawQueue, {}, {.WaitSemaphores = {&wait, 1}}));
    rawQueue.Wait();
}

TEST_P(DeviceTest, RejectsEmptyAndUnknownFenceWaitStages) {
    auto& device = GetDevice();
    auto fence = device.CreateFence().Unwrap();
    for (const auto stages : {PipelineStages{}, PipelineStages{1u << 30}}) {
        const FenceWaitDescriptor wait[]{{fence.get(), 0, stages}};
        EXPECT_FALSE(test::DirectQueue(device).Submit({.WaitFences = wait}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
}

TEST(QueueWaitStages, RestrictionsFollowTheLogicalQueueType) {
    EXPECT_TRUE(AreWaitStagesSupported(QueueType::Copy, PipelineStage::Copy | PipelineStage::BottomOfPipe));
    EXPECT_FALSE(AreWaitStagesSupported(QueueType::Copy, PipelineStage::ComputeShader));
    EXPECT_TRUE(AreWaitStagesSupported(QueueType::Compute, PipelineStage::ComputeShader | PipelineStage::DrawIndirect));
    EXPECT_FALSE(AreWaitStagesSupported(QueueType::Compute, PipelineStage::VertexInput));
    EXPECT_TRUE(AreWaitStagesSupported(QueueType::Direct, PipelineStage::VertexShader | PipelineStage::ColorAttachment));
}

TEST_P(DeviceTest, TimelineSupportsIndependentWaitersAndFiniteTimeouts) {
    auto& device = GetDevice();
    auto fence = device.CreateFence().Release();
    ASSERT_TRUE(fence);
    EXPECT_EQ(fence->WaitForStatus(0, 0), FenceStatus::Completed);
    EXPECT_EQ(fence->WaitForStatus(1, 0), FenceStatus::NotReady);
    for (const uint64_t target : {8u, 8u, 1u})
        EXPECT_EQ(fence->WaitForStatus(target, 100'000), FenceStatus::Timeout);

    array<FenceStatus, 4> results{};
    std::latch started{4};
    array<std::jthread, 4> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::jthread{[&, i] {
            started.count_down();
            results[i] = fence->WaitForStatus(i + 1, 5'000'000'000);
        }};
    }
    started.wait();
    uint64_t value = workers.size();
    FenceSignalDescriptor signal[]{{fence.get(), value}};
    ASSERT_TRUE(test::DirectQueue(device).Submit({.SignalFences = signal}));
    for (auto& worker : workers) worker.join();
    for (auto status : results) EXPECT_EQ(status, FenceStatus::Completed);
    EXPECT_EQ(fence->GetCompletedValue(), value);
}

TEST_P(DeviceTest, FailedBatchAndRecordingChecksLeaveNoPartialState) {
    auto& device = GetDevice();
    auto buffer = device.CreateBuffer({.Size = 256, .Usage = BufferUse::CopyDestination}).Unwrap();
    auto recording = test::BeginRecording(device);
    auto& command = *recording.Commands;
    command.Begin();
    command.PopDebugGroup();
    command.Destroy();
    recording.Allocator->Reset();
    EXPECT_EQ(TakeRhiValidationErrors(), 4u);
    auto encoder = command.BeginComputePass().Unwrap();
    EXPECT_FALSE(command.BeginComputePass());
    command.End();
    encoder->Dispatch(1, 1, 1);
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);
    command.EndComputePass(std::move(encoder));

    const ResourceBarrierDescriptor good = MakeBufferBarrier(buffer.get(), BufferSyncState::Undefined(), BufferSyncState::CopyDest());
    for (const auto& bad : {BarrierBufferDescriptor{}, MakeBufferBarrier(buffer.get(), BufferSyncState::Undefined(), BufferSyncState::CopyDest(), {255, 2})}) {
        const ResourceBarrierDescriptor batch[]{good, bad};
        command.ResourceBarrier(batch);
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    buffer.reset();
    command.End();
    auto& queue = test::DirectQueue(device);
    CommandBuffer* repeated[]{&command, &command};
    EXPECT_FALSE(queue.Submit({.CmdBuffers = repeated}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    ASSERT_TRUE(queue.Submit({.CmdBuffers = {repeated, 1}}));
    queue.Wait();
    recording.Allocator->Reset();
}

TEST_P(DeviceTest, SubmissionChecksRecordedTexturesAndQueryPools) {
    auto& device = GetDevice();
    for (bool destroyQueries : {false, true}) {
        auto texture = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM,
            .Usage = TextureUse::CopyDestination}).Unwrap();
        auto queries = device.CreateQueryPool({.Type = QueryType::Timestamp, .Count = 2}).Unwrap();
        auto recording = test::BeginRecording(device);
        test::Barrier(*recording.Commands, {MakeTextureBarrier(texture.get(), TextureSyncState::Undefined(),
                                                               TextureSyncState::CopyDest())});
        recording.Commands->ResetQueryPool(queries.get(), 0, 2);
        recording.Commands->End();
        if (destroyQueries) queries.reset();
        else texture.reset();
        CommandBuffer* commands[]{recording.Commands.get()};
        EXPECT_FALSE(test::DirectQueue(device).Submit({.CmdBuffers = commands}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
}

TEST_P(DeviceTest, CreatesDirectQueueAndReportsAdapter) {
    auto& device = GetDevice();
    const auto& capabilities = device.GetCapabilities();

    EXPECT_EQ(device.GetBackend(), GetParam());
    EXPECT_EQ(capabilities.Queues[static_cast<size_t>(QueueType::Direct)].CreatedCount, 1u);
    EXPECT_EQ(test::DirectQueue(device).GetQueueType(), QueueType::Direct);
    EXPECT_FALSE(capabilities.Detail.GpuName.empty());
    EXPECT_FALSE(capabilities.Detail.DriverVersion.empty());
    EXPECT_NE(capabilities.Detail.VendorId, 0u);
    EXPECT_GT(device.GetCapability(capabilities::MaxVertexInputBindings), 0u);
    EXPECT_GE(device.GetCapability(capabilities::BufferCopyOffsetAlignment), 1u);
    EXPECT_GE(device.GetCapability(capabilities::TextureDataPlacementAlignment), 1u);
    EXPECT_GE(device.GetCapability(capabilities::TextureDataPitchAlignment), 1u);
    EXPECT_GE(device.GetCapability(capabilities::CBufferOffsetAlignment), 1u);
    EXPECT_FALSE(device.QueryCapability("radray.gpu.cap.does_not_exist"));
    RecordProperty("adapter", capabilities.Detail.GpuName.c_str());
}

TEST_P(DeviceTest, ClockCalibrationBracketsARecordedTimestamp) {
    auto& device = GetDevice();
    auto& queue = test::DirectQueue(device);
    const auto first = queue.GetTimestampClockCalibration();
    if (GetParam() == GpuBackend::Vulkan && first.Status == TimestampClockCalibrationStatus::Unsupported)
        GTEST_SKIP() << "Vulkan clock calibration unavailable";
    ASSERT_EQ(first.Status, TimestampClockCalibrationStatus::Success) << first.NativeError;
    const auto bits = queue.GetTimestampValidBits();
    ASSERT_GT(bits, 0u);
    ASSERT_LE(bits, 64u);
    auto pool = device.CreateQueryPool({.Type = QueryType::Timestamp, .Count = 1}).Unwrap();
    EXPECT_EQ(first.GpuFrequencyHz, pool->GetTimestampCalibration(&queue).FrequencyHz);
    EXPECT_GT(first.GpuFrequencyHz, 0u);
    EXPECT_EQ(first.MaxDeviationNs.has_value(), GetParam() == GpuBackend::Vulkan);
    EXPECT_GE(first.CpuCallEndTick, first.CpuCallBeginTick);
#if defined(RADRAY_PLATFORM_WINDOWS)
    EXPECT_EQ(first.CpuDomain, TimestampCpuClockDomain::QueryPerformanceCounter);
    EXPECT_GT(first.CpuFrequencyHz, 0u);
#else
    EXPECT_EQ(first.CpuDomain, TimestampCpuClockDomain::ClockMonotonic);
    EXPECT_EQ(first.CpuFrequencyHz, 1'000'000'000u);
#endif

    auto readback = test::CreateReadbackBuffer(device, sizeof(uint64_t)).Unwrap();
    auto recording = test::BeginRecording(device);
    recording.Commands->ResetQueryPool(pool.get(), 0, 1);
    recording.Commands->WriteTimestamp({pool.get(), QueryPipelineStage::Bottom, 0});
    recording.Commands->ResolveQueryData({pool.get(), 0, 1, readback.get(), 0});
    test::Barrier(*recording.Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
    test::SubmitAndWait(device, recording);

    const auto last = queue.GetTimestampClockCalibration();
    ASSERT_EQ(last.Status, TimestampClockCalibrationStatus::Success) << last.NativeError;
    EXPECT_GT(last.CpuTick, first.CpuTick);
    const auto ticks = test::FromBytes<uint64_t>(test::MapAndRead(*readback));
    ASSERT_EQ(ticks.size(), 1u);
    const uint64_t mask = std::numeric_limits<uint64_t>::max() >> (64 - bits);
    EXPECT_LE((ticks.front() - first.GpuTick) & mask, (last.GpuTick - first.GpuTick) & mask);
}

TEST_P(DeviceTest, BudgetViewsFollowAdapterTopology) {
    const auto& device = GetDevice();
    const auto& memory = device.GetCapabilities().Memory;
    const auto budget = device.QueryMemoryBudget();
    EXPECT_GT(memory.DeviceLocalBytes, 0u);
    EXPECT_LE(memory.HostVisibleDeviceLocalBytes, memory.DeviceLocalBytes);
    RecordProperty("adapter", device.GetCapabilities().Detail.GpuName.c_str());
    RecordProperty("architecture", std::string{magic_enum::enum_name(memory.Architecture)});
    RecordProperty("host_visible_device_bytes", std::to_string(memory.HostVisibleDeviceLocalBytes));
    const bool uma = memory.Architecture == MemoryArchitecture::CacheCoherentUMA || memory.Architecture == MemoryArchitecture::IntegratedUMA;
    if (uma) {
        EXPECT_EQ(memory.HostSharedBytes, 0u);
        EXPECT_EQ(budget.HostShared.BudgetBytes, 0u);
        EXPECT_EQ(budget.HostShared.UsageBytes, 0u);
    }
    if (uma || (GetParam() == GpuBackend::D3D12 && memory.HostVisibleDeviceLocalBytes)) {
        EXPECT_EQ(budget.DeviceUpload.BudgetBytes, budget.DeviceLocal.BudgetBytes);
        EXPECT_EQ(budget.DeviceUpload.UsageBytes, budget.DeviceLocal.UsageBytes);
    }
    if (!memory.HostVisibleDeviceLocalBytes) {
        EXPECT_EQ(budget.DeviceUpload.BudgetBytes, 0u);
        EXPECT_EQ(budget.DeviceUpload.UsageBytes, 0u);
    }
}

TEST_P(DeviceTest, TiledExtensionKeepsThePublicOwnerForBothExecutionModes) {
    auto raw = OpenDevice(GetParam(), 1, false);
    if (!raw) return;
    for (auto* device : {&GetDevice(), raw.Get()}) {
        auto extension = device->GetExtension<TiledPassExtension>();
        ASSERT_TRUE(extension);
        TiledPassLayoutDesc desc{.Attachments = {{.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear}},
                                 .Stages = {{.Colors = {{0}}}}};
        auto automatic = extension->CreateTiledPassLayout(desc, "automatic");
        ASSERT_TRUE(automatic);
        EXPECT_EQ(&automatic->GetOwner(), device);
        EXPECT_EQ(automatic->IsNativeTiled(), GetParam() == GpuBackend::Vulkan);
        EXPECT_EQ(automatic->IsNativeTiled(), device->GetCapability(capabilities::SupportsNativeTiledPass));
        desc.Mode = TiledPassMode::ForceMultiPassLowering;
        auto lowered = extension->CreateTiledPassLayout(desc, "lowered");
        ASSERT_TRUE(lowered);
        EXPECT_EQ(&lowered->GetOwner(), device);
        EXPECT_FALSE(lowered->IsNativeTiled());
        EXPECT_EQ(automatic->StageSignature(0), lowered->StageSignature(0));
    }
}

TEST_P(DeviceTest, ValidationChecksTiledPlansWhileConstructingTheLayout) {
    auto extension = GetDevice().GetExtension<TiledPassExtension>();
    ASSERT_TRUE(extension);
    for (const auto mode : {TiledPassMode::Auto, TiledPassMode::ForceMultiPassLowering}) {
        TiledPassLayoutDesc desc{.Attachments = {{.Format = TextureFormat::RGBA8_UNORM, .Load = LoadAction::Clear}},
                                 .Stages = {{.Colors = {{1}}}},
                                 .Mode = mode};
        EXPECT_FALSE(extension->CreateTiledPassLayout(desc));
        desc.Stages.front().Colors = {{0}, {0}};
        EXPECT_FALSE(extension->CreateTiledPassLayout(desc));
        desc.Stages.front().Colors = {{.Attachment = 0, .ReadOnly = true}};
        EXPECT_FALSE(extension->CreateTiledPassLayout(desc));
        desc.Stages.front().Colors = {{0}};
        desc.Attachments.front().Store = static_cast<StoreAction>(255);
        EXPECT_FALSE(extension->CreateTiledPassLayout(desc));
        EXPECT_EQ(TakeRhiValidationErrors(), 4u);
    }
}

TEST_P(DeviceTest, ConcurrentExtensionQueriesReturnTheSameInstance) {
    auto native = OpenDevice(GetParam(), 1, false);
    if (!native) return;
    for (auto* device : {&GetDevice(), native.Get()}) {
        struct Extensions {
            Nullable<ExternalResourceExtension*> External;
            Nullable<SwapChainExtension*> SwapChain;
            bool Latency{};
            Nullable<VulkanExtension*> Vulkan;
            Nullable<TiledPassExtension*> Tiled;
        };
        array<Extensions, 4> results{};
        array<std::jthread, 4> workers;
        std::barrier start{static_cast<std::ptrdiff_t>(workers.size())};
        for (size_t i = 0; i < workers.size(); ++i) {
            workers[i] = std::jthread{[&, i] {
                start.arrive_and_wait();
                results[i].External = device->GetExtension<ExternalResourceExtension>();
                start.arrive_and_wait();
                results[i].Latency = device->GetCapability(capabilities::LowLatency);
                results[i].SwapChain = device->GetExtension<SwapChainExtension>();
                results[i].Vulkan = device->GetExtension<VulkanExtension>();
                results[i].Tiled = device->GetExtension<TiledPassExtension>();
            }};
        }
        for (auto& worker : workers) worker.join();
        const auto external = device->QueryExtension(ExternalResourceExtension::ExtensionName());
        const auto swapChain = device->QueryExtension(SwapChainExtension::ExtensionName());
        const auto vulkan = device->QueryExtension(VulkanExtension::ExtensionName());
        const auto tiled = device->QueryExtension(TiledPassExtension::ExtensionName());
        ASSERT_TRUE(tiled);
        EXPECT_EQ(vulkan.HasValue(), GetParam() == GpuBackend::Vulkan);
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
        EXPECT_TRUE(external);
#endif
        for (const auto& result : results) {
            EXPECT_EQ(result.Latency, device->GetCapability(capabilities::LowLatency));
            EXPECT_EQ(result.External.Get(), external.Get());
            EXPECT_EQ(result.SwapChain.Get(), swapChain.Get());
            EXPECT_EQ(result.Vulkan.Get(), vulkan.Get());
            EXPECT_EQ(result.Tiled.Get(), tiled.Get());
        }
        EXPECT_FALSE(device->QueryExtension("radray.gpu.Swap_Chain"));
        EXPECT_FALSE(device->QueryExtension("unknown.extension"));
    }
}

TEST_P(DeviceTest, DifferentDevicesOwnDistinctExtensions) {
    for (const bool validation : {false, true}) {
        auto first = validation ? Nullable<Device*>{&GetDevice()} : OpenDevice(GetParam(), 1, false);
        if (!first) return;
        auto second = OpenDevice(GetParam(), 1, validation);
        if (!second) return;
        if (const auto extension = first->GetExtension<VulkanExtension>()) {
            if (validation) {
                EXPECT_FALSE(extension->Submit(&test::DirectQueue(*second), {}));
                EXPECT_EQ(TakeRhiValidationErrors(), 1u);
            }
        }
        for (const auto name : {ExternalResourceExtension::ExtensionName(), SwapChainExtension::ExtensionName(), VulkanExtension::ExtensionName(), TiledPassExtension::ExtensionName()}) {
            const auto firstExtension = first->QueryExtension(name);
            const auto secondExtension = second->QueryExtension(name);
            ASSERT_EQ(firstExtension.HasValue(), secondExtension.HasValue());
            if (firstExtension) {
                EXPECT_NE(firstExtension.Get(), secondExtension.Get());
            }
        }
    }
}

TEST_P(DeviceTest, BorrowedExtensionsDoNotPreventDeviceDestruction) {
    auto& device = GetDevice();
    ASSERT_TRUE(device.GetExtension<TiledPassExtension>());
    EXPECT_EQ(device.GetExtension<VulkanExtension>().HasValue(), GetParam() == GpuBackend::Vulkan);
    (void)device.GetExtension<ExternalResourceExtension>();
    (void)device.GetExtension<SwapChainExtension>();
    device.Destroy();
    EXPECT_FALSE(device.IsValid());
    EXPECT_FALSE(device.GetExtension<TiledPassExtension>());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

INSTANTIATE_TEST_SUITE_P(Backends, DeviceTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

}  // namespace
}  // namespace radray::gpu
