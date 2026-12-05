#include <gtest/gtest.h>

#include "test_asset_fakes.h"
#include "../../../examples/mesh_drawing_pipeline/pipeline.h"

namespace radray {
namespace {
using namespace examples::mesh_drawing;
class PublishDevice final : public test::LayoutDevice {
public:
    Nullable<unique_ptr<gpu::GraphicsPipelineState>> CreateGraphicsPipelineState(const gpu::GraphicsPipelineStateDescriptor&) noexcept override {
        if (Fail) return nullptr;
        return make_unique<test::FakePipeline>();
    }
    bool Fail{};
};

ShaderAssetDesc CubeFixture() {
    using shader::ShaderScalarKind;
    using shader::ShaderTypeKind;
    auto layout = test::MatrixLayout();
    auto& group = layout.Groups[0];
    group.GroupSlot = 0;
    auto& binding = group.Bindings[0];
    binding.Name = "Pass";
    binding.Binding.BindingId = 0;
    binding.Binding.Stages = gpu::ShaderStage::Vertex;
    binding.Binding.D3D12 = gpu::D3D12BindingDescriptor{gpu::BindingRegisterClass::CBV, 0};
    binding.BufferByteSize = 80;
    layout.Types = {
        {.Name = "PassConstants", .Size = 80, .ElementSize = 80},
        {.Name = "ViewProjection", .ParentIndex = 0, .Kind = ShaderTypeKind::Matrix, .ElementKind = ShaderTypeKind::Matrix, .Size = 64, .ElementSize = 64, .MatrixStride = 16, .ScalarKind = ShaderScalarKind::Float, .RowCount = 4, .ColumnCount = 4},
        {.Name = "LocalScale", .ParentIndex = 0, .Kind = ShaderTypeKind::Scalar, .ElementKind = ShaderTypeKind::Scalar, .Offset = 64, .Size = 4, .ElementSize = 4, .ScalarKind = ShaderScalarKind::Float, .RowCount = 1, .ColumnCount = 1},
        {.Name = "Padding", .ParentIndex = 0, .Kind = ShaderTypeKind::Vector, .ElementKind = ShaderTypeKind::Vector, .Offset = 68, .Size = 12, .ElementSize = 12, .ScalarKind = ShaderScalarKind::Float, .RowCount = 1, .ColumnCount = 3},
        {.Name = "MaterialPushData", .Size = 16, .ElementSize = 16},
        {.Name = "Color", .ParentIndex = 4, .Kind = ShaderTypeKind::Vector, .ElementKind = ShaderTypeKind::Vector, .Size = 16, .ElementSize = 16, .ScalarKind = ShaderScalarKind::Float, .RowCount = 1, .ColumnCount = 4}};
    layout.PushConstants.push_back({"MaterialPush", {.PushId = 0, .Size = 16, .Stages = gpu::ShaderStage::Vertex | gpu::ShaderStage::Pixel, .D3D12 = gpu::PushConstantDescriptor::D3D12Location{1, 0}}, 4});
    auto desc = test::MakeShaderDesc(std::move(layout));
    desc.Family.Variants[0].DXIL->ActiveBindings = {{0, 0}};
    desc.Family.Variants[0].DXIL->ActivePushConstants = {0};
    return desc;
}

class ShaderPublish : public testing::Test {
protected:
    void SetUp() override {
        _resources.Device = make_unique<DeviceContext>(_device, &_device->Queue);
        _resources.LayoutRegistry = make_unique<PipelineLayoutRegistry>(*_device);
        _resources.Assets = make_unique<AssetManager>();
        _resources.Shader = test::CreateTestShader(*_resources.Assets, *_device, CubeFixture());
        ASSERT_TRUE(_resources.Shader);
        _resources.OpaqueTag = {*_resources.MaterialTags.Intern("Surface"), *_resources.MaterialTags.Intern("Opaque")};
        _desc = test::MakeMaterialDesc(_resources.Shader, {{"Color", array<float, 4>{1, 0, 0, 1}}});
        _desc.Properties.Tags = MaterialTagSet{_resources.MaterialTags};
        ASSERT_TRUE(_desc.Properties.Tags.Set(_resources.OpaqueTag.Key, _resources.OpaqueTag.Value));
        _material = CreateMaterial(*_resources.Assets, _desc);
        ASSERT_TRUE(_material);
        ASSERT_TRUE(_resources.CreatePipelines(_input, _material));
        MaterialRenderProxy proxy;
        ASSERT_TRUE(proxy.Update(*_resources.Assets, _material.GetHandle()));
        _proxies[0] = _world.AddMaterial(std::move(proxy));
        auto primitive = _world.AddPrimitive();
        MeshBatch batch;
        batch.Material = _proxies[0];
        batch.VertexInput = &_input;
        batch.Elements.push_back({.IndexBuffer = &_indices, .IndexCount = 3});
        _policies[0] = {_world.AddMeshBatch(primitive, std::move(batch)), PassParticipation::DepthAndColor, "fixture"};
        _processor = make_unique<DepthPassProcessor>(_world, *_resources.Assets, _resources.Pipelines, _policies,
                                                    MaterialTagFilter{&_resources.MaterialTags, _resources.OpaqueTag, "opaque"});
        _scheduler = test::CreateScheduler(*_resources.Device, _callbacks, 2);
        ASSERT_TRUE(_scheduler);
        _callbacks->Passes = {{{0}, _processor.get()}};
        _callbacks->OnRecord = [&](FrameSlot& slot) {
            test::RecordingEncoder encoder;
            MeshPassFrameDrawList list;
            EXPECT_TRUE(_world.GatherVisibleMeshDrawCommands({0}, array{VisibleMeshBatch{.Batch = _policies[0].Batch}}, list));
            EXPECT_TRUE(list.Submit(encoder));
            _draws = encoder.Draws.size();
            _bound = encoder.Pipelines.empty() ? nullptr : encoder.Pipelines.front();
            EXPECT_TRUE(slot.AcquireCommandBuffer());
        };
    }
    AssetCommitResult ReplaceShader(const ShaderAssetDesc& desc, bool rebuildMaterial = false) {
        auto shader = ShaderAsset::Create(*_device, desc);
        if (!shader) return {};
        AssetTransaction tx(*_resources.Assets);
        tx.StageReplace(_resources.Shader, std::move(*shader));
        if (rebuildMaterial) StageMaterial(tx, _material, _desc);
        return _resources.Assets->Commit(std::move(tx), *_scheduler->BeginFrame().Emplace<AssetGarbageBatch>());
    }
    AssetCommitResult ReplaceMaterial() {
        AssetTransaction tx(*_resources.Assets);
        StageMaterial(tx, _material, _desc);
        return _resources.Assets->Commit(std::move(tx), *_scheduler->BeginFrame().Emplace<AssetGarbageBatch>());
    }
    void Frame(std::span<const AssetReloadEvent> events = {}) {
        _resources.SyncPipelines(_input, events, _world, _proxies, _scheduler->BeginFrame());
        _world.SyncCachedMeshDrawCommands(_callbacks->Passes);
        _scheduler->RunFrame();
    }
    shared_ptr<PublishDevice> _device{make_shared<PublishDevice>()};
    GpuResources _resources;
    MaterialAssetDesc _desc;
    AssetRef<MaterialAsset> _material;
    VertexInput _input;
    test::FakeBuffer _indices{64, gpu::BufferUse::Index};
    Scene _world;
    array<MaterialProxyHandle, 1> _proxies{};
    array<BatchPassPolicy, 1> _policies{};
    unique_ptr<DepthPassProcessor> _processor;
    Nullable<gpu::GraphicsPipelineState*> _bound{nullptr};
    size_t _draws{};
    test::CallbackPipeline* _callbacks{};
    unique_ptr<FrameScheduler> _scheduler;
};

TEST_F(ShaderPublish, CompatibleRetryRefreshesResidentCommandsWithoutAnotherEvent) {
    Frame();
    ASSERT_EQ(_draws, 1u);
    const auto old = _bound;
    const auto result = ReplaceShader(CubeFixture());
    ASSERT_TRUE(result.Succeeded);
    _device->Fail = true;
    Frame(result.Events);
    EXPECT_EQ(_bound, old);
    _device->Fail = false;
    Frame();
    const auto current = _resources.Pipelines[0].Depth.Get();
    EXPECT_NE(current, old.Get());
    EXPECT_EQ(_bound.Get(), current);
    Frame();
    Frame();
    EXPECT_EQ(_draws, 1u);
    EXPECT_EQ(_bound.Get(), current);
}

TEST_F(ShaderPublish, BreakingFailureStaysPausedAcrossCompatibleEventUntilSuccess) {
    Frame();
    _desc.Properties.RenderState.Cull = gpu::CullMode::Front;
    const auto breaking = ReplaceMaterial();
    ASSERT_TRUE(breaking.Succeeded);
    _device->Fail = true;
    Frame(breaking.Events);
    EXPECT_EQ(_draws, 0u);
    const auto compatible = ReplaceMaterial();
    ASSERT_TRUE(compatible.Succeeded);
    Frame(compatible.Events);
    EXPECT_EQ(_draws, 0u);
    _device->Fail = false;
    Frame();
    EXPECT_EQ(_draws, 1u);
    EXPECT_EQ(_resources.Pipelines[0].AppliedMaterialRevision, 3u);
}

TEST_F(ShaderPublish, TagReloadChangesDepthParticipation) {
    Frame();
    ASSERT_EQ(_draws, 1u);
    const auto setTag = [&](MaterialTagId value) {
        ASSERT_TRUE(_desc.Properties.Tags.Set(_resources.OpaqueTag.Key, value));
        const auto result = ReplaceMaterial();
        ASSERT_TRUE(result.Succeeded);
        ASSERT_EQ(result.Events.size(), 1u);
        EXPECT_EQ(result.Events.front().Kind, AssetReloadKind::Breaking);
        Frame(result.Events);
    };
    setTag(*_resources.MaterialTags.Intern("Transparent"));
    EXPECT_EQ(_draws, 0u);
    setTag(_resources.OpaqueTag.Value);
    EXPECT_EQ(_draws, 1u);
}

TEST_F(ShaderPublish, MissingEventPausesAndFixedPassAbiMustMatchToResume) {
    Frame();
    ASSERT_TRUE(ReplaceShader(CubeFixture()).Succeeded);
    _device->Fail = true;
    Frame();
    EXPECT_EQ(_draws, 0u);
    _device->Fail = false;
    auto changed = CubeFixture();
    changed.Family.SharedLayout.Types[2].Offset = 76;
    changed.Family.SharedLayout.Types[3].Offset = 64;
    auto result = ReplaceShader(changed, true);
    ASSERT_TRUE(result.Succeeded);
    Frame(result.Events);
    EXPECT_EQ(_draws, 0u);
    EXPECT_EQ(_resources.Pipelines[0].AppliedShaderRevision, 1u);
    result = ReplaceShader(CubeFixture(), true);
    ASSERT_TRUE(result.Succeeded);
    Frame(result.Events);
    EXPECT_EQ(_draws, 1u);
}

TEST_F(ShaderPublish, ExtraActiveResourcePausesDrawsUntilPassCanSupplyItsBindings) {
    Frame();
    auto changed = CubeFixture();
    auto group = test::ResourceLayout().Groups.front();
    group.GroupSlot = 1;
    group.Bindings.resize(1);
    group.Bindings[0].Binding.Vulkan.reset();
    changed.Family.SharedLayout.Groups.push_back(std::move(group));
    changed.Family.Variants[0].DXIL->ActiveBindings.push_back({1, 0});
    const auto result = ReplaceShader(changed, true);
    ASSERT_TRUE(result.Succeeded);
    Frame(result.Events);
    EXPECT_EQ(_draws, 0u);
    EXPECT_EQ(_resources.Pipelines[0].AppliedShaderRevision, 1u);
}

TEST_F(ShaderPublish, ProxyRevisionRefreshesInheritedValuesAndPreservesOverrides) {
    array instances{MaterialInstance{_material.GetHandle()}, MaterialInstance{_material.GetHandle()}};
    const array<float, 4> overrideColor{0, 1, 0, 1};
    ASSERT_TRUE(instances[1].SetParameter(*_resources.Assets, 0, overrideColor));
    array proxies{_proxies[0], _world.AddMaterial({})};
    array<uint32_t, 2> applied{};
    ASSERT_TRUE(SyncMaterialProxies(*_resources.Assets, _world, instances, proxies, applied));
    for (float value : {2.0f, 3.0f}) {
        const array<float, 4> defaultColor{0, 0, value, 1};
        _desc.Parameters[0].DefaultValue = defaultColor;
        const auto result = ReplaceMaterial();
        ASSERT_TRUE(result.Succeeded);
        if (value == 2.0f)
            Frame(result.Events);
        else
            Frame();
        ASSERT_TRUE(SyncMaterialProxies(*_resources.Assets, _world, instances, proxies, applied));
        EXPECT_EQ((std::get<array<float, 4>>(*_world.GetMaterial(proxies[0])->GetParameter(0))), defaultColor);
        EXPECT_EQ((std::get<array<float, 4>>(*_world.GetMaterial(proxies[1])->GetParameter(0))), overrideColor);
    }
}
}  // namespace
}  // namespace radray
