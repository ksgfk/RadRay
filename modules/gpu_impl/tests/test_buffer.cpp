#include "gpu_test_fixture.h"

#include <gtest/gtest.h>
#include <radray/gpu/types.h>
#include <radray/types.h>
#include <radray/gpu/external_resource.h>

#include <chrono>
#include <semaphore>
#include <thread>

#if defined(RADRAY_ENABLE_VULKAN)
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <vulkan/vulkan_core.h>
#include <radray/gpu_impl/rhi_validation.h>
#include <radray/scope_guard.h>
#endif

namespace radray::gpu {
namespace {

constexpr uint64_t BufferSize = 256;

vector<byte> Pattern() {
    vector<byte> bytes(BufferSize);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<byte>(i * 7 + 3);
    return bytes;
}

class BufferTest : public test::BackendTest {
protected:
    unique_ptr<Buffer> CreateMappable(MemoryType memory, ResourceHints hints = ResourceHint::None) {
        const BufferUses usage = memory == MemoryType::HostUpload ? BufferUse::MapWrite | BufferUse::CopySource
                                                              : BufferUse::MapRead | BufferUse::CopyDestination;
        return GetDevice().CreateBuffer({.Size = BufferSize, .Memory = memory, .Usage = usage, .Hints = hints}).Unwrap();
    }

    void CopyToHost(Buffer& upload, Buffer& readback) {
        auto recording = test::BeginRecording(GetDevice());
        auto& commands = *recording.Commands;
        test::Barrier(commands, {MakeBufferBarrier(&upload, BufferSyncState::HostWrite(), BufferSyncState::CopySource())});
        commands.CopyBufferToBuffer(&readback, 0, &upload, 0, BufferSize);
        test::Barrier(commands, {MakeBufferBarrier(&readback, BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
        test::SubmitAndWait(GetDevice(), recording);
    }
};

#if defined(RADRAY_ENABLE_VULKAN)
class VulkanBufferMappingTest : public test::GpuTest {};

struct VulkanBarrierTrace {
    template <class T>
    struct Entry {
        VkPipelineStageFlags Src, Dst;
        T Barrier;
    };
    size_t Calls{};
    vector<Entry<VkBufferMemoryBarrier>> Buffers;
    vector<Entry<VkImageMemoryBarrier>> Images;
};

// The temporary dispatch consumes the trace as its opaque handle. No commands reach the driver.
template <class Record>
VulkanBarrierTrace CapturePipelineBarriers(CommandBuffer& command, Record&& record) {
    VulkanBarrierTrace trace;
    auto* native = static_cast<vulkan::CommandBufferVulkan*>(detail::UnwrapValidationObject(&command).Get());
    auto& entry = native->Device->Ftb.vkCmdPipelineBarrier;
    const auto original = entry;
    const auto handle = native->CmdBuffer;
    auto restore = MakeScopeGuard([&] {
        entry = original;
        native->CmdBuffer = handle;
    });
    native->CmdBuffer = reinterpret_cast<VkCommandBuffer>(&trace);
    entry = +[](VkCommandBuffer handle, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags,
                uint32_t memoryCount, const VkMemoryBarrier*, uint32_t bufferCount, const VkBufferMemoryBarrier* buffers,
                uint32_t imageCount, const VkImageMemoryBarrier* images) {
        auto& result = *reinterpret_cast<VulkanBarrierTrace*>(handle);
        ++result.Calls;
        EXPECT_EQ(memoryCount, 0u);
        for (uint32_t i = 0; i < bufferCount; ++i) result.Buffers.push_back({src, dst, buffers[i]});
        for (uint32_t i = 0; i < imageCount; ++i) result.Images.push_back({src, dst, images[i]});
    };
    record();
    return trace;
}

TEST_F(VulkanBufferMappingTest, StorageBarriersKeepTheirStagePairAndResourceRanges) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    auto buffer = device->CreateBuffer({.Size = BufferSize, .Usage = BufferUse::UnorderedAccess | BufferUse::CopyDestination}).Unwrap();
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 2, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::UnorderedAccess}).Unwrap();
    auto recording = test::BeginRecording(*device);
    constexpr auto compute = PipelineStage::ComputeShader;
    const ResourceBarrierDescriptor barriers[]{
        MakeBufferBarrier(buffer.get(), BufferSyncState::StorageWrite(compute), BufferSyncState::StorageRead(compute), {32, 64}),
        MakeTextureBarrier(image.get(), TextureSyncState::StorageWrite(compute), TextureSyncState::StorageReadWrite(compute), {0, 1, 1, 1}),
        MakeBufferBarrier(buffer.get(), BufferSyncState::Common(), BufferSyncState::CopyDest(), {128, 64})};
    const auto trace = CapturePipelineBarriers(*recording.Commands, [&] { recording.Commands->ResourceBarrier(barriers); });
    recording.Commands->End();
    ASSERT_EQ(trace.Buffers.size(), 2u);
    ASSERT_EQ(trace.Images.size(), 1u);
    const auto& storage = trace.Buffers[0];
    EXPECT_EQ(storage.Src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    EXPECT_EQ(storage.Dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    EXPECT_EQ(storage.Barrier.offset, 32u);
    EXPECT_EQ(storage.Barrier.size, 64u);
    EXPECT_EQ(storage.Barrier.srcAccessMask, VK_ACCESS_SHADER_WRITE_BIT);
    EXPECT_EQ(storage.Barrier.dstAccessMask, VK_ACCESS_SHADER_READ_BIT);
    const auto& texture = trace.Images[0];
    EXPECT_EQ(texture.Src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    EXPECT_EQ(texture.Dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    EXPECT_EQ(texture.Barrier.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(texture.Barrier.newLayout, VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(texture.Barrier.subresourceRange.baseMipLevel, 1u);
    EXPECT_EQ(texture.Barrier.subresourceRange.levelCount, 1u);
    EXPECT_EQ(texture.Barrier.srcAccessMask, VK_ACCESS_SHADER_WRITE_BIT);
    EXPECT_EQ(texture.Barrier.dstAccessMask, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    const auto& copy = trace.Buffers[1];
    EXPECT_EQ(copy.Src, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    EXPECT_EQ(copy.Dst, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(copy.Barrier.offset, 128u);
}

TEST_F(VulkanBufferMappingTest, WaitNarrowsGpuBarriersButPreservesHostAndOwnershipDependencies) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    auto buffer = device->CreateBuffer({.Size = BufferSize, .Usage = BufferUse::Resource}).Unwrap();
    auto upload = device->CreateBuffer({.Size = BufferSize, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CopySource}).Unwrap();
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource}).Unwrap();
    auto recording = test::BeginRecording(*device);
    constexpr auto compute = PipelineStage::ComputeShader;
    const ResourceBarrierDescriptor barriers[]{
        BarrierBufferDescriptor{.Target = buffer.get(), .Before = BufferSyncState::Common(), .After = BufferSyncState::ShaderRead(compute), .AfterQueueWait = true},
        BarrierTextureDescriptor{.Target = image.get(), .Before = TextureSyncState::Common(), .After = TextureSyncState::ShaderRead(compute), .AfterQueueWait = true},
        BarrierBufferDescriptor{.Target = upload.get(), .Before = BufferSyncState::HostWrite(), .After = BufferSyncState::CopySource(), .AfterQueueWait = true},
    };
    const ResourceBarrierDescriptor local[]{
        MakeBufferBarrier(buffer.get(), BufferSyncState::Common(), BufferSyncState::ShaderRead(compute)),
        MakeTextureBarrier(image.get(), TextureSyncState::Common(), TextureSyncState::ShaderRead(compute))};
    const ExternalResourceBarrier shared[]{ExternalBufferBarrier{buffer.get()}, ExternalTextureBarrier{image.get()}};
    const auto extension = device->GetExtension<ExternalResourceExtension>();
    ASSERT_TRUE(extension);
    const auto trace = CapturePipelineBarriers(*recording.Commands, [&] {
        recording.Commands->ResourceBarrier(barriers);
        EXPECT_TRUE(extension->AcquireOwnership(recording.Commands.get(), shared));
        recording.Commands->ResourceBarrier(local);
    });
    recording.Commands->End();
    ASSERT_EQ(trace.Buffers.size(), 4u);
    ASSERT_EQ(trace.Images.size(), 3u);
    const auto checkRead = [](const auto& entry) {
        EXPECT_EQ(entry.Src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        EXPECT_EQ(entry.Dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        EXPECT_EQ(entry.Barrier.srcAccessMask, 0u);
        EXPECT_EQ(entry.Barrier.dstAccessMask, VK_ACCESS_SHADER_READ_BIT);
    };
    checkRead(trace.Buffers[0]);
    checkRead(trace.Images[0]);
    EXPECT_EQ(trace.Images[0].Barrier.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
    const auto& host = trace.Buffers[1];
    EXPECT_EQ(host.Src, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(host.Dst, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(host.Barrier.srcAccessMask, VK_ACCESS_HOST_WRITE_BIT);
    const auto checkAcquire = [](const auto& acquire, const auto& transition) {
        EXPECT_EQ(acquire.Src, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        EXPECT_EQ(acquire.Dst, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        EXPECT_EQ(acquire.Barrier.srcQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
        EXPECT_EQ(acquire.Barrier.dstAccessMask, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        EXPECT_EQ(transition.Src, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        EXPECT_EQ(transition.Dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        EXPECT_EQ(transition.Barrier.srcQueueFamilyIndex, VK_QUEUE_FAMILY_IGNORED);
        EXPECT_EQ(transition.Barrier.srcAccessMask, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    };
    checkAcquire(trace.Buffers[2], trace.Buffers[3]);
    checkAcquire(trace.Images[1], trace.Images[2]);
    EXPECT_EQ(trace.Images[2].Barrier.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
}

TEST_F(VulkanBufferMappingTest, OwnershipValidatesTheWholeBatchAndEmitsOneCallPerDirection) {
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    auto ext = device->GetExtension<ExternalResourceExtension>();
    ASSERT_TRUE(ext);
    const TextureDescriptor desc{.Dim = TextureDimension::Dim2DArray, .Width = 4, .Height = 4, .DepthOrArraySize = 2, .MipLevels = 2, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource};
    auto a = device->CreateBuffer({.Size = BufferSize, .Usage = BufferUse::Resource}).Unwrap();
    auto b = device->CreateBuffer({.Size = BufferSize, .Usage = BufferUse::Resource}).Unwrap();
    auto x = device->CreateTexture(desc).Unwrap();
    auto y = device->CreateTexture(desc).Unwrap();
    const ExternalResourceBarrier mixed[]{ExternalBufferBarrier{a.get(), {32, 64}}, ExternalTextureBarrier{x.get(), {1, 1, 1, 1}},
                                          ExternalBufferBarrier{b.get(), {64, BufferRange::All()}}, ExternalTextureBarrier{y.get()}};
    auto recording = test::BeginRecording(*device);
    auto* cmd = recording.Commands.get();
    const auto trace = CapturePipelineBarriers(*cmd, [&] {
        const ExternalResourceBarrier invalid[]{mixed[0], mixed[1], ExternalBufferBarrier{b.get(), {BufferSize - 1, 2}}};
        EXPECT_FALSE(ext->AcquireOwnership(cmd, invalid));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        EXPECT_TRUE(ext->AcquireOwnership(cmd, {}));
        EXPECT_TRUE(ext->AcquireOwnership(cmd, mixed));
        EXPECT_TRUE(ext->ReleaseOwnership(cmd, mixed));
    });
    cmd->End();
    EXPECT_EQ(trace.Calls, 2u);
    ASSERT_EQ(trace.Buffers.size(), 4u);
    ASSERT_EQ(trace.Images.size(), 4u);
    const auto family = static_cast<vulkan::CommandBufferVulkan*>(detail::UnwrapValidationObject(cmd).Get())->CmdPool->Queue->Family.Family;
    constexpr VkAccessFlags memory = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    for (size_t i = 0; i < 4; ++i) {
        const auto check = [&](const auto& entry) {
            const bool acquire = i < 2;
            EXPECT_EQ(entry.Src, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            EXPECT_EQ(entry.Dst, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            EXPECT_EQ(entry.Barrier.srcQueueFamilyIndex, acquire ? VK_QUEUE_FAMILY_EXTERNAL : family);
            EXPECT_EQ(entry.Barrier.dstQueueFamilyIndex, acquire ? family : VK_QUEUE_FAMILY_EXTERNAL);
            EXPECT_EQ(entry.Barrier.srcAccessMask, acquire ? 0u : memory);
            EXPECT_EQ(entry.Barrier.dstAccessMask, acquire ? memory : 0u);
        };
        check(trace.Buffers[i]);
        check(trace.Images[i]);
        const auto& image = trace.Images[i].Barrier;
        EXPECT_EQ(image.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(image.newLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(image.subresourceRange.aspectMask, VK_IMAGE_ASPECT_COLOR_BIT);
        EXPECT_EQ(image.subresourceRange.baseArrayLayer, i % 2 ? 0u : 1u);
        EXPECT_EQ(image.subresourceRange.layerCount, i % 2 ? 2u : 1u);
        EXPECT_EQ(image.subresourceRange.baseMipLevel, i % 2 ? 0u : 1u);
        EXPECT_EQ(image.subresourceRange.levelCount, i % 2 ? 2u : 1u);
        EXPECT_EQ(trace.Buffers[i].Barrier.offset, i % 2 ? 64u : 32u);
        EXPECT_EQ(trace.Buffers[i].Barrier.size, i % 2 ? BufferSize - 64 : 64u);
    }
}

TEST_F(VulkanBufferMappingTest, OwnershipRejectsSplitPackedPlanesAndTracksRecordedResources) {
    DisableSeparateDepthStencilLayouts = true;
    auto device = OpenDevice(GpuBackend::Vulkan);
    if (!device) return;
    const auto extension = device->GetExtension<ExternalResourceExtension>();
    ASSERT_TRUE(extension);
    auto image = device->CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::D32_FLOAT_S8_UINT, .Usage = TextureUse::DepthStencilWrite}).Unwrap();
    auto recording = test::BeginRecording(*device);
    auto* cmd = recording.Commands.get();
    const auto trace = CapturePipelineBarriers(*cmd, [&] {
        const ExternalResourceBarrier partial[]{ExternalTextureBarrier{image.get(), {0, 1, 0, 1, TextureAspect::Depth}}};
        EXPECT_FALSE(extension->AcquireOwnership(cmd, partial));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        const ExternalResourceBarrier combined[]{ExternalTextureBarrier{image.get()}};
        EXPECT_TRUE(extension->ReleaseOwnership(cmd, combined));
    });
    cmd->End();
    ASSERT_EQ(trace.Calls, 1u);
    ASSERT_EQ(trace.Images.size(), 1u);
    EXPECT_EQ(trace.Images.front().Barrier.subresourceRange.aspectMask, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    image->Destroy();
    EXPECT_FALSE(test::DirectQueue(*device).Submit({.CmdBuffers = {&cmd, 1}}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

TEST_F(VulkanBufferMappingTest, HostUploadUsesUncachedHostMemoryWhenCompatible) {
    if (!OpenDevice(GpuBackend::Vulkan)) return;
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Direct, 1}};
    auto device = vulkan::CreateDeviceVulkan({.Queues = queues});
    ASSERT_TRUE(device);
    const auto arch = device->GetCapabilities().Memory.Architecture;
    if (arch == MemoryArchitecture::IntegratedUMA || arch == MemoryArchitecture::CacheCoherentUMA) GTEST_SKIP() << "Discrete memory required";
    auto buffer = device->CreateBuffer({.Size = BufferSize, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CopySource});
    ASSERT_TRUE(buffer);
    const auto* native = vulkan::CastVkObject(buffer.Get());
    VkMemoryRequirements requirements{};
    device->Ftb.vkGetBufferMemoryRequirements(device->Device, native->Buffer, &requirements);
    const VkPhysicalDeviceMemoryProperties* memory{};
    vmaGetMemoryProperties(device->Vma->Vma, &memory);
    constexpr auto mask = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) && (memory->memoryTypes[i].propertyFlags & mask) == VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            EXPECT_FALSE(buffer->GetMemoryProperties().IsHostCached);
            return;
        }
    }
    GTEST_SKIP() << "No compatible uncached host memory";
}

TEST_F(VulkanBufferMappingTest, NativeMapFailureRejectsBothHostMemoryTypesAtCreation) {
    if (!OpenDevice(GpuBackend::Vulkan)) return;
    const VulkanCommandQueueDescriptor queues[]{{QueueType::Direct, 1}};
    auto device = vulkan::CreateDeviceVulkan({.Queues = queues});
    ASSERT_TRUE(device);
    VmaVulkanFunctions functions{};
    VmaAllocatorCreateInfo create{};
    create.physicalDevice = device->PhysicalDevice;
    create.device = device->Device;
    create.instance = device->Instance->Instance;
    create.vulkanApiVersion = VK_API_VERSION_1_2;
    create.pVulkanFunctions = &functions;
    create.pAllocationCallbacks = device->GetAllocationCallbacks();
    ASSERT_EQ(vmaImportVulkanFunctionsFromVolk(&create, &functions), VK_SUCCESS);
    functions.vkMapMemory = +[](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void**) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    };
    VmaAllocator allocator{};
    ASSERT_EQ(vmaCreateAllocator(&create, &allocator), VK_SUCCESS);
    device->Vma = make_unique<vulkan::VMA>(allocator);
    EXPECT_FALSE(device->CreateBuffer({.Size = BufferSize, .Memory = MemoryType::HostUpload, .Usage = BufferUse::MapWrite | BufferUse::CopySource,
                                       .Hints = ResourceHint::Dedicated}));
    EXPECT_FALSE(device->CreateBuffer({.Size = BufferSize, .Memory = MemoryType::HostReadBack, .Usage = BufferUse::MapRead | BufferUse::CopyDestination,
                                       .Hints = ResourceHint::Dedicated}));
    EXPECT_FALSE(device->IsDeviceLost());
    EXPECT_TRUE(device->CreateBuffer({.Size = BufferSize, .Usage = BufferUse::CopySource}));
}
#endif

TEST_P(BufferTest, UploadPlacementMatchesPhysicalSegmentAndCopiesToHost) {
    auto& device = GetDevice();
    const auto& memory = device.GetCapabilities().Memory;
    const bool uma = memory.Architecture == MemoryArchitecture::IntegratedUMA || memory.Architecture == MemoryArchitecture::CacheCoherentUMA;
    for (auto type : {MemoryType::HostUpload, MemoryType::DeviceUpload}) {
        auto upload = device.CreateBuffer({.Size = BufferSize, .Memory = type, .Usage = BufferUse::MapWrite | BufferUse::CopySource});
        if (type == MemoryType::DeviceUpload && !memory.HostVisibleDeviceLocalBytes) {
            EXPECT_FALSE(upload);
            continue;
        }
        ASSERT_TRUE(upload);
        const auto properties = upload->GetMemoryProperties();
        EXPECT_TRUE(properties.IsHostVisible);
        EXPECT_EQ(properties.IsDeviceLocal, uma || type == MemoryType::DeviceUpload);
        if (device.GetBackend() == GpuBackend::D3D12) {
            EXPECT_TRUE(properties.IsHostCoherent);
            EXPECT_EQ(properties.IsHostCached, memory.Architecture == MemoryArchitecture::CacheCoherentUMA);
        }
        if (memory.Architecture == MemoryArchitecture::CacheCoherentUMA) {
            EXPECT_TRUE(properties.IsHostCached);
        }
        auto expected = Pattern();
        std::memcpy(upload->GetMappedData().Unwrap(), expected.data(), expected.size());
        ASSERT_TRUE(upload->FlushMappedRange({0, BufferSize}));
        auto readback = CreateMappable(MemoryType::HostReadBack);
        CopyToHost(*upload, *readback);
        EXPECT_EQ(test::MapAndRead(*readback), expected);
    }
}

TEST_P(BufferTest, UploadContentCopiesToReadback) {
    const auto expected = Pattern();
    auto upload = CreateMappable(MemoryType::HostUpload);
    auto readback = CreateMappable(MemoryType::HostReadBack);
    void* written = upload->GetMappedData().Get();
    ASSERT_NE(written, nullptr);
    std::memcpy(written, expected.data(), expected.size());
    ASSERT_TRUE(upload->FlushMappedRange({0, BufferSize}));

    CopyToHost(*upload, *readback);

    EXPECT_EQ(test::MapAndRead(*readback), expected);
}

TEST_P(BufferTest, RejectsIncompatibleMappingDescriptors) {
    auto& device = GetDevice();
    const auto rejected = [&](MemoryType memory, BufferUses usage, ResourceHints hints = {}) {
        EXPECT_FALSE(device.CreateBuffer({.Size = BufferSize, .Memory = memory, .Usage = usage, .Hints = hints}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    };
    for (auto type : {MemoryType::HostUpload, MemoryType::DeviceUpload}) {
        for (auto invalid : {BufferUse::Common, BufferUse::MapRead, BufferUse::CopyDestination, BufferUse::UnorderedAccess})
            rejected(type, BufferUse::MapWrite | invalid);
        rejected(type, BufferUse::CopySource);
    }
    rejected(MemoryType::HostReadBack, BufferUse::MapRead | BufferUse::Resource);
    rejected(MemoryType::HostReadBack, BufferUse::CopyDestination);
    rejected(MemoryType::DeviceLocal, BufferUse::MapRead);
    rejected(MemoryType::HostUpload, BufferUse::MapRead | BufferUse::MapWrite);
    rejected(MemoryType::HostUpload, BufferUse::MapWrite, ResourceHint::External);
    rejected(MemoryType::HostReadBack, BufferUse::MapRead, ResourceHints{1u << 2});
    auto local = device.CreateBuffer({.Size = BufferSize, .Usage = BufferUse::CopySource}).Unwrap();
    EXPECT_FALSE(local->GetMappedData());
}

TEST_P(BufferTest, RejectsSubmissionAfterEitherCopyResourceWasDestroyed) {
    for (bool destroySource : {false, true}) {
        auto src = GetDevice().CreateBuffer({.Size = BufferSize, .Usage = BufferUse::CopySource}).Unwrap();
        auto dst = CreateMappable(MemoryType::HostReadBack);
        auto recording = test::BeginRecording(GetDevice());
        recording.Commands->CopyBufferToBuffer(dst.get(), 0, src.get(), 0, BufferSize);
        recording.Commands->End();
        (destroySource ? src : dst).reset();
        CommandBuffer* commands[]{recording.Commands.get()};
        EXPECT_FALSE(test::DirectQueue(GetDevice()).Submit({.CmdBuffers = commands}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
}

TEST_P(BufferTest, PartialUploadFeedsAConcurrentReadbackConsumer) {
    auto& device = GetDevice();
    auto& queue = test::DirectQueue(device);
    auto upload = CreateMappable(MemoryType::HostUpload);
    auto readback = CreateMappable(MemoryType::HostReadBack);
    auto fence = device.CreateFence().Unwrap();
    const auto expected = Pattern();
    auto* mapped = upload->GetMappedData().Get();
    ASSERT_NE(mapped, nullptr);
    std::memcpy(mapped, expected.data(), BufferSize / 2);
    ASSERT_TRUE(upload->FlushMappedRange({0, BufferSize / 2}));

    std::binary_semaphore consumed{0};
    std::jthread reader{[&] {
        for (uint64_t value = 1; value <= 32; ++value) {
            const auto status = fence->WaitForStatus(value, 5'000'000'000);
            EXPECT_EQ(status, FenceStatus::Completed);
            if (status == FenceStatus::Completed) {
                auto* data = readback->GetMappedData().Get();
                EXPECT_NE(data, nullptr);
                if (data) {
                    EXPECT_TRUE(readback->InvalidateMappedRange({0, BufferSize / 2}));
                    EXPECT_EQ(std::memcmp(data, expected.data(), BufferSize / 2), 0);
                }
            }
            consumed.release();
            if (status != FenceStatus::Completed) return;
        }
    }};
    for (uint64_t value = 1; value <= 32; ++value) {
        auto recording = test::BeginRecording(device);
        recording.Commands->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, BufferSize / 2);
        test::Barrier(*recording.Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
        recording.Commands->End();
        CommandBuffer* commands[]{recording.Commands.get()};
        FenceSignalDescriptor signals[]{{fence.get(), value}};
        ASSERT_TRUE(queue.Submit({.CmdBuffers = commands, .SignalFences = signals}));
        ASSERT_TRUE(consumed.try_acquire_for(std::chrono::seconds{6}));
    }
}

TEST_P(BufferTest, PipelineReadablePersistentUploadCopiesToReadback) {
    const auto expected = Pattern();
    auto upload = GetDevice().CreateBuffer({.Size = BufferSize,
                                           .Memory = MemoryType::HostUpload,
                                           .Usage = BufferUse::MapWrite | BufferUse::CopySource | BufferUse::CBuffer | BufferUse::Vertex});
    ASSERT_TRUE(upload);
    auto readback = CreateMappable(MemoryType::HostReadBack);
    void* written = upload->GetMappedData().Get();
    ASSERT_NE(written, nullptr);
    std::memcpy(written, expected.data(), expected.size());
    ASSERT_TRUE(upload->FlushMappedRange({0, BufferSize}));
    CopyToHost(*upload, *readback);

    EXPECT_EQ(test::MapAndRead(*readback), expected);
}

TEST_P(BufferTest, CacheOperationsValidateDirectionAndRange) {
    auto upload = CreateMappable(MemoryType::HostUpload);
    auto readback = CreateMappable(MemoryType::HostReadBack);
    EXPECT_FALSE(upload->InvalidateMappedRange({0, BufferSize}));
    EXPECT_FALSE(readback->FlushMappedRange({0, BufferSize}));
    EXPECT_FALSE(upload->FlushMappedRange({1, BufferSize}));
    EXPECT_FALSE(readback->InvalidateMappedRange({1, BufferSize}));
    EXPECT_EQ(TakeRhiValidationErrors(), 4u);
}

TEST_P(BufferTest, WaitingForLaterQueueSubmissionConsumesBothOverwrites) {
    auto& device = GetDevice();
    auto& queue = test::DirectQueue(device);
    const uint32_t value = 42;
    auto upload = test::CreateUploadBuffer(device, test::AsBytes(value), BufferUse::CopySource).Unwrap();
    auto readback = test::CreateReadbackBuffer(device, sizeof(value)).Unwrap();
    auto firstFence = device.CreateFence().Unwrap();
    auto lastFence = device.CreateFence().Unwrap();
    auto first = test::BeginRecording(device);
    auto second = test::BeginRecording(device);
    for (auto* recording : {&first, &second}) {
        recording->Commands->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, sizeof(value));
        recording->Commands->End();
    }
    CommandBuffer* firstCommands[]{first.Commands.get()}, *lastCommands[]{second.Commands.get()};
    FenceSignalDescriptor firstSignal[]{{firstFence.get(), 1}}, lastSignal[]{{lastFence.get(), 3}};
    FenceWaitDescriptor wait[]{{firstFence.get(), 1, PipelineStage::Copy}};
    ASSERT_TRUE(queue.Submit({.CmdBuffers = firstCommands, .SignalFences = firstSignal}));
    ASSERT_TRUE(queue.Submit({.CmdBuffers = lastCommands, .WaitFences = wait, .SignalFences = lastSignal}));
    // The first signal on lastFence crosses the CPU's wait threshold.
    ASSERT_EQ(lastFence->WaitForStatus(1, 3'000'000'000), FenceStatus::Completed);
    ASSERT_EQ(test::FromBytes<uint32_t>(test::MapAndRead(*readback)), (vector<uint32_t>{value}));
    ASSERT_NE(readback->GetMappedData().Get(), nullptr);

    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
}

TEST_P(BufferTest, CompletedCopyAllowsIndependentBufferDestruction) {
    auto& device = GetDevice();
    const uint32_t value = 42;
    auto upload = test::CreateUploadBuffer(device, test::AsBytes(value), BufferUse::CopySource).Unwrap();
    auto readback = test::CreateReadbackBuffer(device, sizeof(value)).Unwrap();
    auto recording = test::BeginRecording(device);
    recording.Commands->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, sizeof(value));
    test::SubmitAndWait(device, recording);
    readback->Destroy();
    EXPECT_FALSE(readback->IsValid());
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Backends, BufferTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

}  // namespace
}  // namespace radray::gpu
