#include "gpu_test_fixture.h"

#include <algorithm>
#include <array>
#include <latch>
#include <limits>
#include <thread>
#include <utility>
#include <gtest/gtest.h>
#include <gtest/gtest-param-test.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray::gpu {
namespace {

// Bindings of data/compute.hlsl as (D3D12 register, space) and (Vulkan set, binding).
struct ShaderSlot {
    uint32_t Register, Space, Set, Binding;
};
constexpr ShaderSlot OutputSlot{0, 0, 0, 0};
constexpr ShaderSlot InputSlot{0, 0, 0, 1};
constexpr ShaderSlot DataSlot{0, 0, 0, 2};
constexpr ShaderSlot ImageSlot{1, 0, 0, 3};
constexpr ShaderSlot SamplerSlot{0, 0, 0, 4};
constexpr ShaderSlot MaterialSlot{0, 1, 1, 0};
constexpr ShaderSlot ObjectSlot{0, 2, 2, 0};
constexpr uint32_t PushRegister = 1;

struct Constants {
    uint32_t Value, Slot;
};

BindingDescriptor MakeBinding(uint32_t id, BindingKind kind, ShaderSlot slot, bool dynamic = false) {
    return {.BindingId = id,
            .Kind = kind,
            .Count = 1,
            .Stages = ShaderStage::Compute,
            .D3D12 = D3D12BindingDescriptor{GetBindingRegisterClass(kind), slot.Register, slot.Space,
                                            dynamic ? D3D12BufferPlacement::RootDescriptor : D3D12BufferPlacement::Table},
            .Vulkan = VulkanBindingDescriptor{slot.Set, slot.Binding,
                                              dynamic ? VulkanBufferDescriptorPlacement::Dynamic : VulkanBufferDescriptorPlacement::Regular}};
}

struct Kernel {
    unique_ptr<Shader> Code;
    unique_ptr<PipelineLayout> Layout;
    unique_ptr<ComputePipelineState> Pipeline;
};

class ComputeBindingTest : public test::BackendTest {
protected:
    static constexpr uint32_t OutputId = 0;
    static constexpr uint32_t OutputCount = 4;

    Kernel CreateKernel(std::string_view entry, std::span<const PipelineLayoutGroupDescriptor> groups,
                        std::span<const PushConstantDescriptor> pushes = {}) {
        auto& device = GetDevice();
        Kernel kernel;
        kernel.Code = test::LoadShader(device, "compute", entry, ShaderStage::Compute).Unwrap();
        kernel.Layout = device.CreatePipelineLayout({groups, pushes}).Unwrap();
        kernel.Pipeline = device.CreateComputePipelineState({kernel.Layout.get(), {kernel.Code.get(), entry}}).Unwrap();
        return kernel;
    }

    unique_ptr<Buffer> CreateOutput() {
        return GetDevice().CreateBuffer({.Size = OutputCount * sizeof(uint32_t), .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::UnorderedAccess | BufferUse::CopySource}).Unwrap();
    }

    unique_ptr<Buffer> CreateInput(std::span<const uint32_t> values, BufferUses usage) {
        return test::CreateUploadBuffer(GetDevice(), std::as_bytes(values), usage).Unwrap();
    }

    unique_ptr<ShaderParameterSet> CreateSet(BindingGroupLayout& layout) {
        return GetDevice().CreateShaderParameterSet({&layout}).Unwrap();
    }

    vector<uint32_t> ReadOutput(Buffer& output) {
        return test::FromBytes<uint32_t>(test::ReadBuffer(GetDevice(), output, BufferSyncState::StorageReadWrite(), OutputCount * sizeof(uint32_t)));
    }

    static ShaderBufferBinding OutputBinding(Buffer& output) {
        return {&output, {0, OutputCount * sizeof(uint32_t)}, sizeof(uint32_t)};
    }
};

TEST_P(ComputeBindingTest, ValidationChecksNativeMappingAcrossGroupsAndPushRanges) {
    auto& device = GetDevice();
    auto first = MakeBinding(1, BindingKind::CBuffer, DataSlot);
    auto second = MakeBinding(2, BindingKind::CBuffer, DataSlot);
    auto a = device.CreateBindingGroupLayout({{&first, 1}}).Unwrap();
    auto b = device.CreateBindingGroupLayout({{&second, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, a.get()}, {1, b.get()}};
    EXPECT_FALSE(device.CreatePipelineLayout({groups, {}}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    if (GetParam() == GpuBackend::D3D12) {
        const PushConstantDescriptor push{.Size = 4, .Stages = ShaderStage::Compute, .D3D12 = PushConstantDescriptor::D3D12Location{DataSlot.Register, DataSlot.Space}};
        EXPECT_FALSE(device.CreatePipelineLayout({{groups, 1}, {&push, 1}}));
    } else {
        first.Vulkan->Set = std::numeric_limits<uint32_t>::max() - 1;
        auto tooHigh = device.CreateBindingGroupLayout({{&first, 1}}).Unwrap();
        const PipelineLayoutGroupDescriptor invalid{0, tooHigh.get()};
        EXPECT_FALSE(device.CreatePipelineLayout({{&invalid, 1}, {}}));
    }
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
}

TEST_P(ComputeBindingTest, ValidationRejectsInvalidGroupMappingsBeforeAllocation) {
    auto& device = GetDevice();
    const auto reject = [&](const BindingDescriptor& binding) {
        EXPECT_FALSE(device.CreateBindingGroupLayout({{&binding, 1}}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    };
    auto binding = MakeBinding(1, BindingKind::CBuffer, DataSlot);
    auto missing = binding;
    missing.D3D12.reset();
    missing.Vulkan.reset();
    reject(missing);
    auto empty = binding;
    empty.Count = 0;
    reject(empty);
    auto dynamic = MakeBinding(1, BindingKind::Texture, ImageSlot, true);
    reject(dynamic);
    auto immutable = binding;
    immutable.ImmutableSampler.emplace();
    reject(immutable);
    const array duplicate{binding, MakeBinding(1, BindingKind::Texture, ImageSlot)};
    EXPECT_FALSE(device.CreateBindingGroupLayout({duplicate}));
    const array conflict{binding, MakeBinding(2, BindingKind::CBuffer, DataSlot)};
    EXPECT_FALSE(device.CreateBindingGroupLayout({conflict}));
    EXPECT_EQ(TakeRhiValidationErrors(), 2u);
}

TEST_P(ComputeBindingTest, ValidationChecksResourceLifetimeBeforeFlushAndPermitsReplacement) {
    const auto binding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    auto layout = GetDevice().CreateBindingGroupLayout({{&binding, 1}}).Unwrap();
    auto set = CreateSet(*layout);
    auto old = CreateOutput();
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*old)));
    old.reset();
    EXPECT_FALSE(set->FlushWrites());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    auto current = CreateOutput();
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*current)));
    EXPECT_TRUE(set->FlushWrites());
    EXPECT_FALSE(set->Set(OutputId, 0, ShaderBufferBinding{current.get(), {0, 8}, 3}));
    EXPECT_FALSE(set->Set(OutputId, 1, OutputBinding(*current)));
    EXPECT_EQ(TakeRhiValidationErrors(), 2u);
    EXPECT_TRUE(set->FlushWrites());
}

TEST_P(ComputeBindingTest, BindingChecksLayoutPackingAndAllowsEquivalentInstances) {
    auto& device = GetDevice();
    auto outputBinding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    auto constants = MakeBinding(1, BindingKind::CBuffer, DataSlot);
    const array entries{outputBinding, constants};
    auto target = device.CreateBindingGroupLayout({entries}).Unwrap();
    const PipelineLayoutGroupDescriptor group{0, target.get()};
    auto kernel = CreateKernel("ReadConstants", {&group, 1});
    const array reversed{constants, outputBinding};
    auto compatible = device.CreateBindingGroupLayout({reversed}).Unwrap();
    constants.D3D12->Placement = D3D12BufferPlacement::RootDescriptor;
    constants.Vulkan->Binding += 1;
    const array changed{constants, outputBinding};
    auto incompatible = device.CreateBindingGroupLayout({changed}).Unwrap();
    auto output = CreateOutput();
    vector<uint32_t> values(64, 0);
    values[0] = 37;
    auto data = CreateInput(values, BufferUse::CBuffer);
    auto good = CreateSet(*compatible);
    auto bad = CreateSet(*incompatible);
    for (auto* set : {good.get(), bad.get()}) {
        ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
        ASSERT_TRUE(set->Set(1, 0, ShaderBufferBinding{data.get(), {0, 256}, 0}));
        ASSERT_TRUE(set->FlushWrites());
    }
    auto record = test::BeginRecording(device);
    test::Barrier(*record.Commands, {MakeBufferBarrier(data.get(), BufferSyncState::HostWrite(), BufferSyncState::CBuffer()),
                                     MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = record.Commands->BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, bad.get());
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    if (GetParam() == GpuBackend::D3D12) {
        ASSERT_TRUE(good->Set(OutputId, 0, OutputBinding(*output)));
        pass->BindShaderParameterSet(0, good.get());
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
        ASSERT_TRUE(good->FlushWrites());
    }
    pass->BindShaderParameterSet(0, good.get());
    pass->Dispatch(1, 1, 1);
    record.Commands->EndComputePass(std::move(pass));
    good->ResetBindingsForReuse();
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    test::SubmitAndWait(device, record);
    EXPECT_EQ(ReadOutput(*output)[0], 37u);
    record.Allocator->Reset();
    good->ResetBindingsForReuse();
    EXPECT_TRUE(good->Set(OutputId, 0, OutputBinding(*output)));
}

TEST_P(ComputeBindingTest, ConstantBufferIsVisible) {
    auto& device = GetDevice();
    const BindingDescriptor bindings[]{MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot),
                                       MakeBinding(1, BindingKind::CBuffer, DataSlot)};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    auto kernel = CreateKernel("ReadConstants", groups);
    auto cache = device.CreatePipelineCache().Unwrap();
    const ComputePipelineStateDescriptor cachedDesc{kernel.Layout.get(), {kernel.Code.get(), "ReadConstants"}, cache.get()};
    kernel.Pipeline = device.CreateComputePipelineState(cachedDesc).Unwrap();
    auto imported = device.CreatePipelineCache(cache->GetData()).Unwrap();
    kernel.Pipeline = device.CreateComputePipelineState({kernel.Layout.get(), cachedDesc.CS, imported.get()}).Unwrap();
    auto output = CreateOutput();
    vector<uint32_t> constants(64, 0);
    constants[0] = 42;
    constants[1] = 2;
    auto data = CreateInput(constants, BufferUse::CBuffer);
    auto set = CreateSet(*group);
    auto replaced = CreateOutput();
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*replaced)));
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(set->Set(1, 0, ShaderBufferBinding{data.get(), {0, 256}, 0}));
    ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeBufferBarrier(data.get(), BufferSyncState::HostWrite(), BufferSyncState::CBuffer()),
                             MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, set.get());
    pass->Dispatch(1, 1, 1);
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    EXPECT_EQ(ReadOutput(*output)[2], 42u);
}

TEST_P(ComputeBindingTest, PushConstantsAreVisible) {
    auto& device = GetDevice();
    const BindingDescriptor binding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    auto group = device.CreateBindingGroupLayout({std::span{&binding, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    const PushConstantDescriptor push{.PushId = 5, .Size = 8, .Stages = ShaderStage::Compute, .D3D12 = PushConstantDescriptor::D3D12Location{PushRegister, 0}, .Vulkan = PushConstantDescriptor::VulkanLocation{0}};
    auto kernel = CreateKernel("ReadPushConstants", groups, std::span{&push, 1});
    auto output = CreateOutput();
    auto set = CreateSet(*group);
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, set.get());
    const uint32_t values[]{11, 22};
    EXPECT_TRUE(pass->SetPushConstants(5, 0, std::as_bytes(std::span{values})));
    pass->Dispatch(1, 1, 1);
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    const auto result = ReadOutput(*output);
    EXPECT_EQ(result[0], 11u);
    EXPECT_EQ(result[1], 22u);
}

TEST_P(ComputeBindingTest, ShaderReadsResourceBufferAndWritesUnorderedAccessBuffer) {
    auto& device = GetDevice();
    const BindingDescriptor bindings[]{MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot),
                                       MakeBinding(1, BindingKind::StructuredBuffer, InputSlot)};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    auto kernel = CreateKernel("TransformInput", groups);
    auto output = CreateOutput();
    const uint32_t values[]{1, 2, 3, 4};
    auto input = CreateInput(values, BufferUse::Resource);
    auto set = CreateSet(*group);
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(set->Set(1, 0, ShaderBufferBinding{input.get(), {0, sizeof(values)}, sizeof(uint32_t)}));
    ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeBufferBarrier(input.get(), BufferSyncState::HostWrite(), BufferSyncState::ShaderRead()),
                             MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, set.get());
    pass->Dispatch(1, 1, 1);
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    EXPECT_EQ(ReadOutput(*output), (vector<uint32_t>{3, 5, 7, 9}));
}

TEST_P(ComputeBindingTest, TextureIsSampledThroughSampler) {
    auto& device = GetDevice();
    const BindingDescriptor bindings[]{MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot),
                                       MakeBinding(1, BindingKind::Texture, ImageSlot),
                                       MakeBinding(2, BindingKind::Sampler, SamplerSlot)};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    auto kernel = CreateKernel("SampleImage", groups);
    auto output = CreateOutput();
    auto texture = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 2, .Height = 2, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::Resource | TextureUse::CopyDestination})
                       .Unwrap();
    const uint32_t texels[]{0xff302010, 0xff605040, 0xff908070, 0xffc0b0a0};
    test::UploadTexture(device, *texture, TextureSyncState::Undefined(), std::as_bytes(std::span{texels}));
    auto view = device.CreateTextureView({texture.get(), TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::Resource}).Unwrap();
    auto sampler = device.CreateSampler({.AddressS = AddressMode::ClampToEdge, .AddressT = AddressMode::ClampToEdge, .AddressR = AddressMode::ClampToEdge, .MinFilter = FilterMode::Nearest, .MagFilter = FilterMode::Nearest, .MipmapFilter = FilterMode::Nearest})
                       .Unwrap();
    auto set = CreateSet(*group);
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(set->Set(1, 0, view.get()));
    ASSERT_TRUE(set->Set(2, 0, sampler.get()));
    ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeTextureBarrier(texture.get(), TextureSyncState::CopyDest(), TextureSyncState::ShaderRead()),
                             MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, set.get());
    pass->Dispatch(1, 1, 1);
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    const auto result = ReadOutput(*output);
    EXPECT_EQ(result[0], texels[0]);
    EXPECT_EQ(result[1], texels[3]);
}

TEST_P(ComputeBindingTest, RebindingOneGroupKeepsOtherGroupsBound) {
    auto& device = GetDevice();
    const BindingDescriptor outputBinding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    const BindingDescriptor materialBinding = MakeBinding(0, BindingKind::StructuredBuffer, MaterialSlot);
    const BindingDescriptor objectBinding = MakeBinding(0, BindingKind::StructuredBuffer, ObjectSlot);
    auto outputGroup = device.CreateBindingGroupLayout({std::span{&outputBinding, 1}}).Unwrap();
    auto materialGroup = device.CreateBindingGroupLayout({std::span{&materialBinding, 1}}).Unwrap();
    auto objectGroup = device.CreateBindingGroupLayout({std::span{&objectBinding, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, outputGroup.get()}, {1, materialGroup.get()}, {2, objectGroup.get()}};
    auto kernel = CreateKernel("CombineGroups", groups);
    auto output = CreateOutput();
    const uint32_t material[]{7};
    const uint32_t firstObject[]{3, 0};
    const uint32_t secondObject[]{5, 1};
    auto materialData = CreateInput(material, BufferUse::Resource);
    auto firstObjectData = CreateInput(firstObject, BufferUse::Resource);
    auto secondObjectData = CreateInput(secondObject, BufferUse::Resource);
    auto outputSet = CreateSet(*outputGroup);
    auto materialSet = CreateSet(*materialGroup);
    auto firstObjectSet = CreateSet(*objectGroup);
    auto secondObjectSet = CreateSet(*objectGroup);
    ASSERT_TRUE(outputSet->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(materialSet->Set(0, 0, ShaderBufferBinding{materialData.get(), {0, sizeof(material)}, sizeof(uint32_t)}));
    ASSERT_TRUE(firstObjectSet->Set(0, 0, ShaderBufferBinding{firstObjectData.get(), {0, sizeof(firstObject)}, sizeof(uint32_t)}));
    ASSERT_TRUE(secondObjectSet->Set(0, 0, ShaderBufferBinding{secondObjectData.get(), {0, sizeof(secondObject)}, sizeof(uint32_t)}));
    for (auto* set : {outputSet.get(), materialSet.get(), firstObjectSet.get(), secondObjectSet.get()}) ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeBufferBarrier(materialData.get(), BufferSyncState::HostWrite(), BufferSyncState::ShaderRead()),
                             MakeBufferBarrier(firstObjectData.get(), BufferSyncState::HostWrite(), BufferSyncState::ShaderRead()),
                             MakeBufferBarrier(secondObjectData.get(), BufferSyncState::HostWrite(), BufferSyncState::ShaderRead()),
                             MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    pass->BindShaderParameterSet(0, outputSet.get());
    pass->BindShaderParameterSet(1, materialSet.get());
    pass->BindShaderParameterSet(2, firstObjectSet.get());
    pass->Dispatch(1, 1, 1);
    pass->BindShaderParameterSet(2, secondObjectSet.get());
    pass->Dispatch(1, 1, 1);
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    const auto result = ReadOutput(*output);
    EXPECT_EQ(result[0], 703u);
    EXPECT_EQ(result[1], 705u);
}

TEST_P(ComputeBindingTest, DynamicOffsetSelectsConstantBufferSlice) {
    auto& device = GetDevice();
    const BindingDescriptor bindings[]{MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot),
                                       MakeBinding(1, BindingKind::CBuffer, DataSlot, true)};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    auto kernel = CreateKernel("ReadConstants", groups);
    auto output = CreateOutput();
    const auto stride = static_cast<uint32_t>(std::max<uint64_t>(256, device.GetCapability(capabilities::CBufferOffsetAlignment)));
    vector<uint32_t> slices(2 * stride / sizeof(uint32_t), 0);
    const Constants first{10, 0}, second{20, 1};
    std::memcpy(slices.data(), &first, sizeof(first));
    const size_t sliceOffset = stride / sizeof(uint32_t);
    std::memcpy(slices.data() + sliceOffset, &second, sizeof(second));
    auto data = CreateInput(slices, BufferUse::CBuffer);
    auto set = CreateSet(*group);
    ASSERT_TRUE(set->Set(OutputId, 0, OutputBinding(*output)));
    ASSERT_TRUE(set->Set(1, 0, ShaderBufferBinding{data.get(), {0, stride}, 0}));
    ASSERT_TRUE(set->FlushWrites());

    auto recording = test::BeginRecording(device);
    auto& commands = *recording.Commands;
    test::Barrier(commands, {MakeBufferBarrier(data.get(), BufferSyncState::HostWrite(), BufferSyncState::CBuffer()),
                             MakeBufferBarrier(output.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite())});
    auto pass = commands.BeginComputePass().Unwrap();
    pass->BindComputePipelineState(kernel.Pipeline.get());
    const ShaderParameterDynamicOffset duplicate[]{{1, 0, 0}, {1, 0, 0}};
    const ShaderParameterDynamicOffset pastEnd{1, 0, stride * 2};
    const ShaderParameterDynamicOffset wrongElement{1, 1, 0};
    pass->BindShaderParameterSet(0, set.get());
    pass->BindShaderParameterSet(0, set.get(), duplicate);
    pass->BindShaderParameterSet(0, set.get(), {&pastEnd, 1});
    pass->BindShaderParameterSet(0, set.get(), {&wrongElement, 1});
    EXPECT_EQ(TakeRhiValidationErrors(), 4u);
    for (const uint32_t offset : {0u, stride}) {
        const ShaderParameterDynamicOffset dynamicOffset{.BindingId = 1, .ArrayIndex = 0, .Offset = offset};
        pass->BindShaderParameterSet(0, set.get(), std::span{&dynamicOffset, 1});
        pass->Dispatch(1, 1, 1);
    }
    commands.EndComputePass(std::move(pass));
    test::SubmitAndWait(device, recording);

    const auto result = ReadOutput(*output);
    EXPECT_EQ(result[0], 10u);
    EXPECT_EQ(result[1], 20u);
}

TEST_P(ComputeBindingTest, D3D12RootSignatureOver64DwordsIsRejected) {
    if (GetParam() != GpuBackend::D3D12) GTEST_SKIP() << "D3D12 64-DWORD root signature budget test";
    auto& device = GetDevice();
    const BindingDescriptor binding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    auto group = device.CreateBindingGroupLayout({std::span{&binding, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}};
    // 1 DWORD for descriptor table + 64 DWORDs for root constants = 65 DWORDs > 64.
    const PushConstantDescriptor overBudget{
        .PushId = 0,
        .Size = 64 * 4,
        .Stages = ShaderStage::Compute,
        .D3D12 = PushConstantDescriptor::D3D12Location{0, 1},
        .Vulkan = std::nullopt};
    EXPECT_FALSE(device.CreatePipelineLayout({groups, std::span{&overBudget, 1}}));

    const PushConstantDescriptor exactBudget{
        .PushId = 0,
        .Size = 63 * 4,
        .Stages = ShaderStage::Compute,
        .D3D12 = PushConstantDescriptor::D3D12Location{0, 1},
        .Vulkan = std::nullopt};
    EXPECT_TRUE(device.CreatePipelineLayout({groups, std::span{&exactBudget, 1}}));
}

class ConcurrentQueueTest : public test::GpuTest, public testing::WithParamInterface<GpuBackend> {};

TEST_P(ConcurrentQueueTest, IndependentWorkersCreateResourcesAndSubmitSharedParameterSet) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected.Get();
    const BindingDescriptor bindings[]{MakeBinding(0, BindingKind::RWStructuredBuffer, OutputSlot),
                                       MakeBinding(1, BindingKind::CBuffer, DataSlot)};
    auto group = device.CreateBindingGroupLayout({bindings}).Unwrap();
    const BindingDescriptor sampleBinding = MakeBinding(2, BindingKind::Sampler, {0, 1, 1, 0});
    auto sampling = device.CreateBindingGroupLayout({std::span{&sampleBinding, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group.get()}, {1, sampling.get()}};
    auto layout = device.CreatePipelineLayout({groups}).Unwrap();
    auto cache = device.CreatePipelineCache().Unwrap();
    auto code = test::LoadShader(device, "compute", "ReadConstants", ShaderStage::Compute).Unwrap();
    const SamplerDescriptor desc{.AddressS = AddressMode::ClampToEdge, .AddressT = AddressMode::ClampToEdge, .AddressR = AddressMode::ClampToEdge, .MinFilter = FilterMode::Nearest, .MagFilter = FilterMode::Nearest, .MipmapFilter = FilterMode::Nearest, .AnisotropyClamp = 1};
    auto sampler = device.CreateSampler(desc).Unwrap();
    auto shared = device.CreateShaderParameterSet({sampling.get()}).Unwrap();
    ASSERT_TRUE(shared->Set(2, 0, sampler.get()));
    ASSERT_TRUE(shared->FlushWrites());

    std::latch start{2};
    array<Sampler*, 2> cached{};
    array<std::jthread, 2> workers;
    for (uint32_t index = 0; index < workers.size(); ++index) {
        workers[index] = std::jthread{[&, index] {
            start.arrive_and_wait();
            auto* queue = device.GetCommandQueue(QueueType::Direct, index).Get();
            auto allocator = device.CreateCommandAllocator(queue).Unwrap();
            auto command = device.CreateCommandBuffer(allocator.get()).Unwrap();
            for (int iteration = 0; iteration < 12; ++iteration) {
                auto buffer = device.CreateBuffer({.Size = 256, .Memory = MemoryType::DeviceLocal, .Usage = BufferUse::UnorderedAccess}).Unwrap();
                auto texture = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Memory = MemoryType::DeviceLocal, .Usage = TextureUse::Resource}).Unwrap();
                auto view = device.CreateTextureView({texture.get(), TextureDimension::Dim2D, TextureFormat::RGBA8_UNORM, {0, 1, 0, 1}, TextureViewUsage::Resource}).Unwrap();
                auto localSampler = device.CreateSampler(desc).Unwrap();
                cached[index] = device.GetOrCreateSampler(desc).Get();
                auto set = device.CreateShaderParameterSet({sampling.get()}).Unwrap();
                ASSERT_TRUE(set->Set(2, 0, localSampler.get()));
                ASSERT_TRUE(set->FlushWrites());
                auto pso = device.CreateComputePipelineState({layout.get(), {code.get(), "ReadConstants"}, cache.get()}).Unwrap();
                const array<uint32_t, 64> input{17, 0};
                auto constants = test::CreateUploadBuffer(device, test::AsBytes(input), BufferUse::CBuffer).Unwrap();
                auto local = device.CreateShaderParameterSet({group.get()}).Unwrap();
                ASSERT_TRUE(local->Set(0, 0, ShaderBufferBinding{buffer.get(), {0, 256}, 4}));
                ASSERT_TRUE(local->Set(1, 0, ShaderBufferBinding{constants.get(), {0, 256}, 0}));
                ASSERT_TRUE(local->FlushWrites());
                command->Begin();
                test::Barrier(*command, {MakeBufferBarrier(buffer.get(), BufferSyncState::Undefined(), BufferSyncState::StorageReadWrite()),
                                         MakeBufferBarrier(constants.get(), BufferSyncState::HostWrite(), BufferSyncState::CBuffer())});
                auto encoder = command->BeginComputePass().Unwrap();
                encoder->BindComputePipelineState(pso.get());
                encoder->BindShaderParameterSet(0, local.get());
                encoder->BindShaderParameterSet(1, shared.get());
                encoder->Dispatch(1, 1, 1);
                command->EndComputePass(std::move(encoder));
                command->End();
                CommandBuffer* commands[]{command.get()};
                ASSERT_TRUE(queue->Submit({.CmdBuffers = commands}));
                queue->Wait();
                allocator->Reset();
            }
        }};
    }
    for (auto& worker : workers) worker.join();
    ASSERT_NE(cached[0], nullptr);
    EXPECT_EQ(cached[0], cached[1]);
}

TEST_P(ConcurrentQueueTest, SecondQueueSignalsWhileFirstWaitsForIdle) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected.Get();
    auto& first = test::DirectQueue(device);
    auto& second = *device.GetCommandQueue(QueueType::Direct, 1).Get();
    auto gate = device.CreateFence().Unwrap();
    FenceWaitDescriptor wait[]{{gate.get(), 1}};
    FenceSignalDescriptor signal[]{{gate.get(), 1}};
    ASSERT_TRUE(first.Submit({.WaitFences = wait}));
    std::latch started{1};
    std::jthread consumer{[&] { started.count_down(); first.Wait(); }};
    started.wait();
    EXPECT_TRUE(second.Submit({.SignalFences = signal}));
    consumer.join();
    EXPECT_EQ(gate->GetCompletedValue(), 1u);
}

TEST_P(ConcurrentQueueTest, DownstreamFenceProvesBothEarlierReadbackWritesCompleted) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected.Get();
    auto& writer = test::DirectQueue(device);
    auto& join = *device.GetCommandQueue(QueueType::Direct, 1).Get();
    const uint32_t value = 21;
    auto upload = test::CreateUploadBuffer(device, test::AsBytes(value), BufferUse::CopySource).Unwrap();
    auto readback = test::CreateReadbackBuffer(device, sizeof(value)).Unwrap();
    auto written = device.CreateFence().Unwrap();
    auto joined = device.CreateFence().Unwrap();
    FenceSignalDescriptor firstWrite[]{{written.get(), 1}}, lastWrite[]{{written.get(), 4}}, done[]{{joined.get(), 1}};
    FenceWaitDescriptor ready[]{{written.get(), 2}};
    auto first = test::BeginRecording(device);
    auto second = test::BeginRecording(device);
    for (auto* recording : {&first, &second}) {
        if (recording == &second)
            test::Barrier(*recording->Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::HostRead(), BufferSyncState::CopyDest())});
        recording->Commands->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, sizeof(value));
        test::Barrier(*recording->Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
        recording->Commands->End();
    }
    CommandBuffer *a[]{first.Commands.get()}, *b[]{second.Commands.get()};
    ASSERT_TRUE(writer.Submit({.CmdBuffers = a, .SignalFences = firstWrite}));
    ASSERT_TRUE(writer.Submit({.CmdBuffers = b, .SignalFences = lastWrite}));
    ASSERT_TRUE(join.Submit({.WaitFences = ready, .SignalFences = done}));
    ASSERT_EQ(joined->WaitForStatus(1, 3'000'000'000), FenceStatus::Completed);
    EXPECT_EQ(test::FromBytes<uint32_t>(test::MapAndRead(*readback)), (vector<uint32_t>{value}));
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
}

TEST_P(ConcurrentQueueTest, InvalidatingFirstReadbackPreservesAGatedOverwrite) {
    auto selected = OpenDevice(GetParam(), 2);
    if (!selected) return;
    auto& device = *selected.Get();
    auto& queue = test::DirectQueue(device);
    auto& producer = *device.GetCommandQueue(QueueType::Direct, 1).Get();
    uint32_t value = 37;
    auto upload = test::CreateUploadBuffer(device, test::AsBytes(value), BufferUse::CopySource).Unwrap();
    auto readback = test::CreateReadbackBuffer(device, sizeof(value)).Unwrap();
    auto gate = device.CreateFence().Unwrap();
    auto done = device.CreateFence().Unwrap();
    FenceSignalDescriptor firstDone[]{{done.get(), 1}}, lastDone[]{{done.get(), 2}}, unblock[]{{gate.get(), 1}};
    FenceWaitDescriptor wait[]{{gate.get(), 1, PipelineStage::Copy}};
    auto first = test::BeginRecording(device);
    auto second = test::BeginRecording(device);
    for (auto* recording : {&first, &second}) {
        if (recording == &second)
            test::Barrier(*recording->Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::HostRead(), BufferSyncState::CopyDest())});
        recording->Commands->CopyBufferToBuffer(readback.get(), 0, upload.get(), 0, sizeof(value));
        test::Barrier(*recording->Commands, {MakeBufferBarrier(readback.get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead())});
        recording->Commands->End();
    }
    CommandBuffer *a[]{first.Commands.get()}, *b[]{second.Commands.get()};
    ASSERT_TRUE(queue.Submit({.CmdBuffers = a, .SignalFences = firstDone}));
    ASSERT_EQ(done->WaitForStatus(1, 3'000'000'000), FenceStatus::Completed);
    // Instrumented drivers may block inside a native submit containing work.
    // Keep the host that releases its gate independent of that call.
    std::latch enteringSubmit{1};
    std::jthread writer{[&] {
        enteringSubmit.count_down();
        EXPECT_TRUE(queue.Submit({.CmdBuffers = b, .WaitFences = wait, .SignalFences = lastDone}));
    }};
    enteringSubmit.wait();
    EXPECT_EQ(test::MapAndRead(*readback).size(), sizeof(value));
    EXPECT_TRUE(producer.Submit({.SignalFences = unblock}));
    writer.join();
    ASSERT_EQ(done->WaitForStatus(2, 3'000'000'000), FenceStatus::Completed);
    EXPECT_EQ(test::FromBytes<uint32_t>(test::MapAndRead(*readback)), (vector<uint32_t>{value}));
}

TEST_P(ComputeBindingTest, BindlessVariableCountAndPartiallyBoundValidation) {
    auto& device = GetDevice();
    if (!device.GetCapability(capabilities::DescriptorIndexing)) {
        GTEST_SKIP() << "device does not support DescriptorIndexing";
    }
    const BindingFlags bindlessFlags = BindingFlags{BindingFlag::PartiallyBound} | BindingFlag::VariableCount;

    // Only SRV RawBuffer / StructuredBuffer / Texture accept bindless flags.
    auto badCbuffer = MakeBinding(0, BindingKind::CBuffer, MaterialSlot);
    badCbuffer.Flags = BindingFlag::PartiallyBound;
    EXPECT_FALSE(device.CreateBindingGroupLayout({{&badCbuffer, 1}}));
    auto badUav = MakeBinding(0, BindingKind::RWStructuredBuffer, MaterialSlot);
    badUav.Flags = bindlessFlags;
    EXPECT_FALSE(device.CreateBindingGroupLayout({{&badUav, 1}}));
    auto badRoot = MakeBinding(0, BindingKind::RawBuffer, MaterialSlot, true);
    badRoot.Flags = BindingFlag::PartiallyBound;
    EXPECT_FALSE(device.CreateBindingGroupLayout({{&badRoot, 1}}));
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);

    // At most one variable-count binding per group; Vulkan requires it at the highest binding index.
    BindingDescriptor heap{
        .BindingId = 0,
        .Kind = BindingKind::RawBuffer,
        .Count = 64,
        .Stages = ShaderStage::Compute,
        .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, 0, 1, D3D12BufferPlacement::Table},
        .Vulkan = VulkanBindingDescriptor{1, 0, VulkanBufferDescriptorPlacement::Regular},
        .Flags = bindlessFlags};
    BindingDescriptor extra{
        .BindingId = 1,
        .Kind = BindingKind::RawBuffer,
        .Count = 1,
        .Stages = ShaderStage::Compute,
        .D3D12 = D3D12BindingDescriptor{BindingRegisterClass::SRV, 0, 2, D3D12BufferPlacement::Table},
        .Vulkan = VulkanBindingDescriptor{1, 1, VulkanBufferDescriptorPlacement::Regular},
        .Flags = BindingFlag::None};
    if (GetParam() == GpuBackend::Vulkan) {
        const array wrongOrder{heap, extra};
        EXPECT_FALSE(device.CreateBindingGroupLayout({wrongOrder}));
        EXPECT_EQ(TakeRhiValidationErrors(), 1u);
    }
    extra.Flags = bindlessFlags;
    const array twoVariable{heap, extra};
    EXPECT_FALSE(device.CreateBindingGroupLayout({twoVariable}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    // Valid unbounded/variable-count bindless buffer heap group + pipeline layout.
    auto outputBinding = MakeBinding(OutputId, BindingKind::RWStructuredBuffer, OutputSlot);
    auto group0 = device.CreateBindingGroupLayout({{&outputBinding, 1}}).Unwrap();
    auto group1 = device.CreateBindingGroupLayout({{&heap, 1}}).Unwrap();
    const PipelineLayoutGroupDescriptor groups[]{{0, group0.get()}, {1, group1.get()}};
    auto pipelineLayout = device.CreatePipelineLayout({groups, {}}).Unwrap();
    ASSERT_NE(pipelineLayout, nullptr);

    // Variable descriptor count bounds check.
    EXPECT_FALSE(device.CreateShaderParameterSet({group1.get(), 0}));
    EXPECT_FALSE(device.CreateShaderParameterSet({group1.get(), 65}));
    EXPECT_FALSE(device.CreateShaderParameterSet({group0.get(), 1}));
    EXPECT_EQ(TakeRhiValidationErrors(), 3u);

    auto set = device.CreateShaderParameterSet({group1.get(), 8}).Unwrap();
    const array<uint32_t, 4> payload{11, 22, 33, 44};
    auto rawA = CreateInput(payload, BufferUse::Resource);
    auto rawB = CreateInput(payload, BufferUse::Resource);
    // Out-of-bounds against allocated variable count (8), not upper bound (64).
    EXPECT_FALSE(set->Set(0, 8, ShaderBufferBinding{rawA.get(), BufferRange::AllRange(), 0}));
    EXPECT_EQ(TakeRhiValidationErrors(), 1u);

    // Sparse writes leaving most slots unset must flush cleanly on both D3D12 and Vulkan.
    ASSERT_TRUE(set->Set(0, 1, ShaderBufferBinding{rawA.get(), BufferRange::AllRange(), 0}));
    ASSERT_TRUE(set->Set(0, 5, ShaderBufferBinding{rawB.get(), BufferRange::AllRange(), 0}));
    ASSERT_TRUE(set->FlushWrites());
    set->ResetBindingsForReuse();
    ASSERT_TRUE(set->Set(0, 3, ShaderBufferBinding{rawB.get(), BufferRange::AllRange(), 0}));
    ASSERT_TRUE(set->FlushWrites());
    EXPECT_EQ(TakeRhiValidationErrors(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Backends, ConcurrentQueueTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

INSTANTIATE_TEST_SUITE_P(Backends, ComputeBindingTest, testing::ValuesIn(test::AllBackends), test::BackendParamName);

}  // namespace
}  // namespace radray::gpu
