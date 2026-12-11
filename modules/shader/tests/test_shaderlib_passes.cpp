#include <radray/shader/client.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/gpu/types.h>

#include "compiler_test_utils.h"
#include "dxc_test_environment.h"

#include <gtest/gtest.h>

namespace radray::shader {
namespace {

using namespace test;
using shader::ShaderTarget;

constexpr std::string_view kDepthPass = "modules/shader/tests/data/depth.hlsl";
constexpr std::string_view kComputePass = "modules/shader/tests/data/compute.hlsl";

DiscoveryResult DiscoverPass(const Client& client, std::string_view pass) {
    return client.DiscoverSourceContract(
        shader::SourceContractRequest{.SourceName = string{pass}, .RootSource = ReadProjectFile(pass), .Defines = {}, .Targets = shader::ShaderTargetMask::All},
        ShaderlibIncludePaths());
}

TEST(RadRayShaderLibPass, DepthPassIsVertexOnlyGraphics) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = DiscoverPass(client, kDepthPass);

    ASSERT_TRUE(discovery.Succeeded()) << discovery.Diagnostics;
    EXPECT_EQ(discovery.Value->Kind, shader::ShaderKind::Graphics);
    ASSERT_EQ(discovery.Value->EntryPoints.size(), 1u);
    EXPECT_EQ(discovery.Value->EntryPoints[0].Stage, shader::ShaderStage::Vertex);
    ASSERT_EQ(discovery.Value->KeywordGroups.size(), 1u);
    EXPECT_EQ(discovery.Value->KeywordGroups[0].Name, "DEPTH_MODE");
}

TEST(RadRayShaderLibPass, DepthPassCompilesWithoutResourcesOnBothTargets) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = DiscoverAndCompile(client, {.SourceName = kDepthPass, .Source = ReadProjectFile(kDepthPass), .Assignments = {{"DEPTH_MODE", "regular"}}});

    for (const ShaderTarget target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        SCOPED_TRACE(static_cast<uint32_t>(target));
        const auto artifact = DecodeLane(result, target);
        ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
        EXPECT_TRUE(artifact.Value->Bindings().empty());
        ASSERT_EQ(artifact.Value->VertexInputs().size(), 1u);
        EXPECT_EQ(NameOf(*artifact.Value, artifact.Value->VertexInputs()[0].Semantic), "POSITION");
    }
}

TEST(RadRayShaderLibPass, ComputePassHasOneComputeEntry) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = DiscoverPass(client, kComputePass);

    ASSERT_TRUE(discovery.Succeeded()) << discovery.Diagnostics;
    EXPECT_EQ(discovery.Value->Kind, shader::ShaderKind::Compute);
    ASSERT_EQ(discovery.Value->EntryPoints.size(), 1u);
    EXPECT_EQ(discovery.Value->EntryPoints[0].Stage, shader::ShaderStage::Compute);
    ASSERT_EQ(discovery.Value->KeywordGroups.size(), 1u);
    EXPECT_EQ(discovery.Value->KeywordGroups[0].Name, "COMPUTE_MODE");
}

TEST(RadRayShaderLibPass, PixelLocalViewsReflectAsIndependentTextures) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    const auto result = DiscoverAndCompile(client, {"pixel_local.hlsl", ToBytes(R"(
#include <core/platform.hlsli>
#include <core/pixel_local.hlsli>
VK_BINDING(0, 0) Texture2D<float> A : register(t0);
VK_BINDING(1, 0) Texture2DArray<float> B : register(t1);
VK_BINDING(2, 0) Texture2DMS<float, 4> C : register(t2);
VK_BINDING(3, 0) Texture2DMSArray<float, 4> D : register(t3);
[shader("vertex")] float4 VSMain(uint id : SV_VertexID) : SV_Position { return float4(id, 0, 0, 1); }
[shader("pixel")] float4 PSMain(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    return float4(RR_LOAD_PIXEL_LOCAL(A, pos), RR_LOAD_PIXEL_LOCAL_ARRAY(B, pos),
                  RR_LOAD_PIXEL_LOCAL_MS(C, pos, s), RR_LOAD_PIXEL_LOCAL_MS_ARRAY(D, pos, s));
}
)")});
    for (auto target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        const auto artifact = DecodeLane(result, target);
        ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
        ASSERT_EQ(artifact.Value->Bindings().size(), 4u);
        for (const auto& binding : artifact.Value->Bindings())
            EXPECT_EQ(DecodeBindingKind(binding.Type), gpu::BindingKind::Texture);
    }
}

TEST(RadRayShaderLibPass, InputAttachmentSlotSurvivesCompileAndImport) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    if (!client.SupportsInputAttachments()) GTEST_SKIP() << "requires metadata schema 11";
    const auto compiled = DiscoverAndCompile(client, {"local.hlsl", ToBytes(R"(
#include <core/pixel_local.hlsli>
VK_BINDING(3, 0) RR_PIXEL_LOCAL(float4, Color, 1, t3);
[shader("vertex")] float4 VSMain(uint id : SV_VertexID) : SV_Position { return float4(id, 0, 0, 1); }
[shader("pixel")] float4 PSMain(float4 pos : SV_Position) : SV_Target { return RR_LOAD_PIXEL_LOCAL(Color, pos); }
)"),
                                                      ShaderTargetMask::SPIRV,
                                                      {{"RR_NATIVE_PIXEL_LOCAL", "1"}}});
    ASSERT_TRUE(compiled.Succeeded()) << compiled.Diagnostics;
    SpirvImportRequest request;
    for (const auto& stage : compiled.Value->front().Stages)
        request.Stages.push_back({stage.Stage, stage.EntryPoint, stage.Bytecode});
    const auto imported = client.ImportSpirv(request);
    ASSERT_TRUE(imported.Succeeded()) << imported.Diagnostics;
    for (const auto* lane : {&compiled.Value->front(), &*imported.Value}) {
        WireMetadataEnvelope env{};
        ASSERT_TRUE(DecodeShaderMetadataEnvelope(std::span{lane->Metadata}.first(sizeof(env)), env));
        const auto artifact = DecodeShaderArtifact(lane->Metadata, {ShaderTarget::SPIRV, env.GpuArtifact, env.ToolchainIdentity});
        ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
        ASSERT_EQ(artifact.Value->Bindings().size(), 1u);
        const auto& record = artifact.Value->Bindings().front();
        EXPECT_EQ(record.Binding, 3u);
        EXPECT_EQ(record.InputAttachmentIndex, 1u);
        EXPECT_EQ(record.InputScalarKind, ShaderScalarKind::Float);
    }
}

TEST(RadRayShaderLibPass, RejectsIncompleteSpirvModuleOnImport) {
    const array<uint32_t, 7> words{0x07230203, 0x10000, 0, 1, 0, (2u << 16) | 17, 40};
    const auto result = Client{}.ImportSpirv({{{ShaderStage::Pixel, "main", std::as_bytes(std::span{words})}}});
    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderLibPass, ComputePassPublishesStorageBufferPerTarget) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = DiscoverAndCompile(client, {.SourceName = kComputePass, .Source = ReadProjectFile(kComputePass), .Assignments = {{"COMPUTE_MODE", "clear"}}});

    for (const ShaderTarget target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        SCOPED_TRACE(static_cast<uint32_t>(target));
        const auto artifact = DecodeLane(result, target);
        ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
        const auto output = artifact.Value->FindBinding("Output");
        ASSERT_TRUE(output.has_value());
        EXPECT_EQ(DecodeBindingKind(output->Record.Type), gpu::BindingKind::RWStructuredBuffer);
        EXPECT_EQ(output->Record.Group, target == ShaderTarget::DXIL ? 0u : 2u);
        EXPECT_EQ(output->Record.Binding, target == ShaderTarget::DXIL ? 0u : 6u);
        EXPECT_EQ(output->Record.StageMask, kComputeBit);
    }
}

}  // namespace
}  // namespace radray::shader
