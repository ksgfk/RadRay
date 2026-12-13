#include <radray/shader/client.h>
#include <radray/shader/shader_artifact.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/shader/shader_reflector.h>

#include "compiler_test_utils.h"
#include "dxc_test_environment.h"

#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>
#include <radray/file.h>
#include <radray/gpu/types.h>
#include <radray/platform.h>
#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>
#endif
#ifdef RADRAY_PLATFORM_LINUX
#include <csignal>
#include <fstream>
#endif

namespace radray::shader {
namespace {

using namespace test;

constexpr std::string_view kMissingLibrary = "radray_missing_shader_compiler_probe";

constexpr std::string_view kGraphicsSource = R"hlsl(
#pragma radray_keyword_group QUALITY "low" "high"

[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    return float4(position, 1.0);
}

[shader("pixel")]
float4 PSMain() : SV_Target0 {
#if defined(TINT_RED)
    return float4(1.0, 0.0, 0.0, 1.0);
#else
    return float4(0.0, 0.0, 1.0, 1.0);
#endif
}
)hlsl";

constexpr std::string_view kVertexOnlySource = R"hlsl(
[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    return float4(position, 1.0);
}
)hlsl";

VariantInput Graphics(shader::ShaderTargetMask targets = shader::ShaderTargetMask::All) {
    return {.SourceName = "client/graphics.hlsl", .Source = ToBytes(kGraphicsSource), .Targets = targets, .Assignments = {{"QUALITY", "low"}}};
}

VariantInput VertexOnly() {
    return {.SourceName = "client/vertex_only.hlsl", .Source = ToBytes(kVertexOnlySource), .Targets = shader::ShaderTargetMask::DXIL};
}

DiscoveryResult Discover(const Client& client, std::string_view source, std::span<const std::filesystem::path> includePaths = {}) {
    return client.DiscoverSourceContract(
        shader::SourceContractRequest{.SourceName = "client/discover.hlsl", .RootSource = ToBytes(source), .Defines = {}, .Targets = shader::ShaderTargetMask::All},
        includePaths);
}

TEST(RadRayShaderCompilerClient, ImportsValidatedSpirvAndPreservesHostState) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC disabled";
#ifdef RADRAY_PLATFORM_LINUX
    struct sigaction before[3]{};
    constexpr int signals[]{SIGSEGV, SIGBUS, SIGFPE};
    for (size_t i = 0; i < 3; ++i) ASSERT_EQ(sigaction(signals[i], nullptr, &before[i]), 0);
#endif
    Client client;
    ASSERT_TRUE(client.IsAvailable());
    constexpr std::string_view source = R"hlsl(
struct Element { float4 Value; };
struct Params { float4x4 Transform; Element Entries[2]; };
[[vk::binding(0, 0)]] ConstantBuffer<Params> Constants : register(b0);
#ifdef __spirv__
struct PushData { float4 Offset; };
[[vk::push_constant]] ConstantBuffer<PushData> Push : register(b1);
#endif
[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    float4 result = mul(Constants.Transform, float4(position, 1.0)) + Constants.Entries[1].Value;
#ifdef __spirv__
    result += Push.Offset;
#endif
    return result;
}
)hlsl";
    const VariantInput variantInput{
        .SourceName = "isolation.hlsl",
        .Source = ToBytes(source),
        .Targets = ShaderTargetMask::All,
        .Policy = {.ShaderModel = 610}};
    const auto compiled = DiscoverAndCompile(client, variantInput, {});
    ASSERT_TRUE(compiled.Succeeded()) << compiled.Diagnostics;
    const auto& lanes = *compiled.Value;
    ASSERT_EQ(lanes.size(), 2u);
    for (const auto& lane : lanes) {
        SCOPED_TRACE(static_cast<uint32_t>(lane.Target));
        ASSERT_FALSE(lane.Bytecode.empty());
        ASSERT_EQ(lane.Stages.size(), 1u);
        EXPECT_EQ(lane.Stages.front().Stage, ShaderStage::Vertex);
        EXPECT_EQ(lane.Stages.front().EntryPoint, "VSMain");
        ASSERT_FALSE(lane.Stages.front().Bytecode.empty());
    }
    const auto dxLane = std::ranges::find(lanes, ShaderTarget::DXIL, &CompileTargetLane::Target);
    const auto vkLane = std::ranges::find(lanes, ShaderTarget::SPIRV, &CompileTargetLane::Target);
    ASSERT_NE(dxLane, lanes.end());
    ASSERT_NE(vkLane, lanes.end());
    const auto& stage = vkLane->Stages.front();
    SpirvImportRequest input{{{stage.Stage, stage.EntryPoint, stage.Bytecode}}, {{0, "POSITION", 0}}};
    auto imported = client.ImportSpirv(input);
    ASSERT_TRUE(imported.Succeeded()) << imported.Diagnostics;
    EXPECT_EQ(imported.Value->Bytecode, stage.Bytecode);
    ASSERT_EQ(imported.Value->Stages.size(), 1u);
    EXPECT_EQ(imported.Value->Stages.front().EntryPoint, stage.EntryPoint);
    const auto options = [](const CompileTargetLane& lane) {
        return ShaderArtifactDecodeOptions{lane.Target, lane.Envelope.GpuArtifact, kShaderToolchainIdentity};
    };
    auto dx = DecodeDxilShaderArtifact(dxLane->Metadata, options(*dxLane));
    auto vk = DecodeSpirvShaderArtifact(vkLane->Metadata, options(*vkLane));
    ASSERT_TRUE(dx.Succeeded()) << dx.Diagnostics;
    ASSERT_TRUE(vk.Succeeded()) << vk.Diagnostics;
    for (const auto* artifact : {&dx.Value->Generic(), &vk.Value->Generic()}) {
        SCOPED_TRACE(static_cast<uint32_t>(artifact->Envelope().Target));
        EXPECT_EQ(artifact->Envelope().ToolchainIdentity, kShaderToolchainIdentity);
        EXPECT_EQ(artifact->Envelope().StageMask, kVertexBit);
        const auto constants = artifact->FindBinding("Constants");
        ASSERT_TRUE(constants.has_value());
        EXPECT_EQ(DecodeBindingKind(constants->Record.Type), gpu::BindingKind::CBuffer);
        EXPECT_EQ(constants->Record.Group, 0u);
        EXPECT_EQ(constants->Record.Binding, 0u);
        EXPECT_EQ(constants->Record.StageMask, kVertexBit);
    }
    auto importedVk = DecodeSpirvShaderArtifact(imported.Value->Metadata, options(*imported.Value));
    ASSERT_TRUE(importedVk.Succeeded()) << importedVk.Diagnostics;
    ShaderVariantArtifacts variant{"Default", &*dx.Value, &*importedVk.Value};
    auto family = ReflectShaderFamily(std::span{&variant, 1}, {.AllowTargetOnlyBindings = true});
    ASSERT_TRUE(family.Succeeded()) << family.Diagnostics;
    ASSERT_EQ(family.Value->SharedLayout.PushConstants.size(), 1u);
    ASSERT_EQ(family.Value->Variants.front().SPIRV->VertexInputs.size(), 1u);
    EXPECT_EQ(family.Value->Variants.front().SPIRV->VertexInputs.front().Semantic, "POSITION");

    // Insert a standard OpExtension after the declared capabilities.
    auto extended = stage.Bytecode;
    size_t at = 20;
    while (at + 4 <= extended.size()) {
        uint32_t head{};
        std::memcpy(&head, extended.data() + at, 4);
        if ((head & 0xffffu) != 17u) break;  // OpCapability
        at += size_t(head >> 16) * 4;
    }
    constexpr char extension[] = "SPV_GOOGLE_hlsl_functionality1";
    constexpr uint32_t words = 1 + (sizeof(extension) + 3) / 4;
    const uint32_t opcode = (words << 16) | 10u;  // OpExtension
    vector<byte> declaration(words * 4);
    std::memcpy(declaration.data(), &opcode, 4);
    std::memcpy(declaration.data() + 4, extension, sizeof(extension));
    extended.insert(extended.begin() + at, declaration.begin(), declaration.end());
    auto annotated = input;
    annotated.Stages[0].Bytecode = extended;
    auto preserved = client.ImportSpirv(annotated);
    ASSERT_TRUE(preserved.Succeeded()) << preserved.Diagnostics;
    EXPECT_EQ(preserved.Value->Bytecode, extended);
    auto invalid = input;
    invalid.Stages[0].Bytecode = invalid.Stages[0].Bytecode.first(8);
    EXPECT_FALSE(client.ImportSpirv(invalid).Succeeded());
    EXPECT_TRUE(client.IsAvailable());
#ifdef RADRAY_PLATFORM_LINUX
    std::ifstream processMaps{"/proc/self/maps"};
    ASSERT_TRUE(processMaps);
    for (std::string mapping; std::getline(processMaps, mapping);)
        ASSERT_EQ(mapping.find("libdxcompiler.so"), std::string::npos) << mapping;
    for (size_t i = 0; i < 3; ++i) {
        struct sigaction after{};
        ASSERT_EQ(sigaction(signals[i], nullptr, &after), 0);
        EXPECT_EQ(after.sa_sigaction, before[i].sa_sigaction);
    }
#endif
}

TEST(RadRayShaderCompilerClient, ImportsGraphicsModulesInCallerOrder) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC disabled";
    Client client;
    auto input = Graphics(ShaderTargetMask::SPIRV);
    input.Policy.SpirvTargetEnv = SpirvTargetEnvironment::Vulkan1_3;
    const auto compiled = DiscoverAndCompile(client, input);
    ASSERT_TRUE(compiled.Succeeded()) << compiled.Diagnostics;
    const auto& source = compiled.Value->front();
    ASSERT_EQ(source.Stages.size(), 2u);
    EXPECT_EQ(source.Stages[0].Stage, ShaderStage::Vertex);
    EXPECT_EQ(source.Stages[1].Stage, ShaderStage::Pixel);

    SpirvImportRequest request{
        {{ShaderStage::Pixel, "PSMain", source.Stages[1].Bytecode},
         {ShaderStage::Vertex, {}, source.Stages[0].Bytecode}},
        {{0, "POSITION", 0}},
        SpirvTargetEnvironment::Vulkan1_3};
    const auto imported = client.ImportSpirv(request);
    ASSERT_TRUE(imported.Succeeded()) << imported.Diagnostics;
    const auto& lane = *imported.Value;
    EXPECT_EQ(lane.Envelope.SchemaVersion, kShaderMetadataSchemaVersion);
    EXPECT_EQ(lane.Envelope.StageMask, source.Envelope.StageMask);
    EXPECT_NE(lane.Envelope.Flags, source.Envelope.Flags);
    ASSERT_EQ(lane.Stages.size(), source.Stages.size());
    auto artifact = DecodeShaderArtifact(lane.Metadata, {lane.Target, lane.Envelope.GpuArtifact, kShaderToolchainIdentity});
    ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
    for (size_t i = 0; i < lane.Stages.size(); ++i) {
        const auto& expected = source.Stages[1 - i];
        EXPECT_EQ(lane.Stages[i].Stage, expected.Stage);
        EXPECT_EQ(lane.Stages[i].EntryPoint, expected.EntryPoint);
        EXPECT_EQ(lane.Stages[i].Bytecode, expected.Bytecode);
        const auto code = artifact.Value->FindStageBytecode(expected.Stage);
        ASSERT_TRUE(code);
        EXPECT_TRUE(std::ranges::equal(*code, expected.Bytecode));
    }

    request.Stages.front().EntryPoint = "WrongEntry";
    EXPECT_FALSE(client.ImportSpirv(request).Succeeded());
    EXPECT_TRUE(client.IsAvailable());
}

TEST(RadRayShaderCompilerClient, PreservesIdenticallyNamedEntriesInDifferentSpirvModules) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC disabled";
    Client client;
    auto input = Graphics(ShaderTargetMask::SPIRV);
    input.Defines = {{"VSMain", "main"}};
    const auto vs = DiscoverAndCompile(client, input);
    ASSERT_TRUE(vs.Succeeded()) << vs.Diagnostics;
    input.Defines = {{"PSMain", "main"}};
    const auto ps = DiscoverAndCompile(client, input);
    ASSERT_TRUE(ps.Succeeded()) << ps.Diagnostics;
    const auto& vertex = vs.Value->front().Stages.front();
    const auto& pixel = ps.Value->front().Stages.back();
    SpirvImportRequest request{{{ShaderStage::Pixel, "main", pixel.Bytecode}}};
    const auto single = client.ImportSpirv(request);
    ASSERT_TRUE(single.Succeeded()) << single.Diagnostics;
    EXPECT_EQ(single.Value->Envelope.StageMask, kPixelBit);
    request.Stages.push_back({ShaderStage::Vertex, "main", vertex.Bytecode});
    const auto imported = client.ImportSpirv(request);
    ASSERT_TRUE(imported.Succeeded()) << imported.Diagnostics;
    const auto& lane = *imported.Value;
    const auto artifact = DecodeShaderArtifact(lane.Metadata, {lane.Target, lane.Envelope.GpuArtifact, kShaderToolchainIdentity});
    ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
    for (const auto& module : request.Stages) {
        const auto code = artifact.Value->FindStageBytecode(module.Stage);
        ASSERT_TRUE(code);
        EXPECT_TRUE(std::ranges::equal(*code, module.Bytecode));
    }
}

#ifndef RADRAY_PLATFORM_WINDOWS
TEST(RadRayShaderCompilerClient, WorkerDisconnectInvalidatesClient) {
    Client client{ClientOptions{.WorkerExecutablePath = GetExecutableDirectory() / RADRAY_DISCONNECT_WORKER}};
    ASSERT_TRUE(client.IsAvailable());
    auto result = Discover(client, kVertexOnlySource);
    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
    EXPECT_FALSE(client.IsAvailable());
    EXPECT_FALSE(client.GetToolchainIdentity());
}
#endif

// --- Loading ---

TEST(RadRayShaderCompilerClient, LoadsCanonicalCompilerLibrary) {
    const Client client;

    EXPECT_EQ(client.IsAvailable(), test::IsDxcRuntimeExpected());
    const auto identity = client.GetToolchainIdentity();
    ASSERT_EQ(identity.has_value(), test::IsDxcRuntimeExpected());
    if (identity) {
#ifdef RADRAY_PLATFORM_WINDOWS
        EXPECT_NE(GetModuleHandleW(L"dxcompiler.dll"), nullptr);
#endif
        EXPECT_EQ(identity->ToHex(), "1b020a017261647261792d312e313000");
    }
}

TEST(RadRayShaderCompilerClient, MissingLibraryIsUnavailable) {
    const Client client{kMissingLibrary};

    EXPECT_FALSE(client.IsAvailable());
    EXPECT_FALSE(client.GetToolchainIdentity().has_value());
}

TEST(RadRayShaderCompilerClient, UnavailableClientFailsWithSourceContext) {
    const Client client{kMissingLibrary};
    const VariantInput input = Graphics();

    const auto discovered = client.DiscoverSourceContract("client/graphics.hlsl", input.Source, shader::ShaderTarget::DXIL, {});
    const auto compiled = client.CompileVariant(
        shader::CompileVariantRequest{.SourceName = "client/graphics.hlsl", .RootSource = input.Source, .Defines = {}, .Assignments = {}, .Targets = shader::ShaderTargetMask::All},
        {});

    EXPECT_FALSE(discovered.Succeeded());
    EXPECT_NE(discovered.Diagnostics.find("client/graphics.hlsl"), string::npos);
    EXPECT_FALSE(compiled.Succeeded());
    EXPECT_NE(compiled.Diagnostics.find("client/graphics.hlsl"), string::npos);
}

// --- Discovery ---

TEST(RadRayShaderCompilerClient, DiscoveryReportsGraphicsTopologyAndKeywordDomain) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = Discover(client, kGraphicsSource);

    ASSERT_TRUE(discovery.Succeeded()) << discovery.Diagnostics;
    const shader::ShaderContract& contract = *discovery.Value;
    EXPECT_EQ(contract.Kind, shader::ShaderKind::Graphics);
    ASSERT_EQ(contract.EntryPoints.size(), 2u);
    EXPECT_EQ(contract.EntryPoints[0].Name, "VSMain");
    EXPECT_EQ(contract.EntryPoints[0].Stage, shader::ShaderStage::Vertex);
    EXPECT_EQ(contract.EntryPoints[1].Name, "PSMain");
    EXPECT_EQ(contract.EntryPoints[1].Stage, shader::ShaderStage::Pixel);
    ASSERT_EQ(contract.KeywordGroups.size(), 1u);
    EXPECT_EQ(contract.KeywordGroups[0].Name, "QUALITY");
    EXPECT_EQ(contract.KeywordGroups[0].Values, (vector<string>{"high", "low"}));
}

TEST(RadRayShaderCompilerClient, DiscoveryReportsComputeTopology) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = Discover(client, R"hlsl(
[shader("compute")]
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {}
)hlsl");

    ASSERT_TRUE(discovery.Succeeded()) << discovery.Diagnostics;
    EXPECT_EQ(discovery.Value->Kind, shader::ShaderKind::Compute);
    ASSERT_EQ(discovery.Value->EntryPoints.size(), 1u);
    EXPECT_EQ(discovery.Value->EntryPoints[0].Stage, shader::ShaderStage::Compute);
}

TEST(RadRayShaderCompilerClient, DiscoveryRejectsMixedGraphicsAndCompute) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = Discover(client, R"hlsl(
[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

[shader("compute")]
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {}
)hlsl");

    EXPECT_FALSE(discovery.Succeeded());
    EXPECT_FALSE(discovery.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, DiscoveryRejectsTopologyThatDiffersBetweenTargets) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto discovery = Discover(client, R"hlsl(
#if defined(__spirv__)
#define PIXEL_ENTRY PSMainSpirv
#else
#define PIXEL_ENTRY PSMainDxil
#endif

[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

[shader("pixel")]
float4 PIXEL_ENTRY() : SV_Target0 { return float4(1.0, 1.0, 1.0, 1.0); }
)hlsl");

    EXPECT_FALSE(discovery.Succeeded());
    EXPECT_FALSE(discovery.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, DiscoveryUsesRequestedShaderModel) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    shader::SourceContractRequest request{
        .SourceName = "client/descriptor_heap.hlsl",
        .RootSource = ToBytes(R"hlsl(
[shader("compute")]
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    RWStructuredBuffer<uint> destination = ResourceDescriptorHeap[0];
    destination[id.x] = id.x;
}
)hlsl"),
        .Defines = {},
        .Targets = shader::ShaderTargetMask::DXIL,
        .Policy = {.ShaderModel = 66}};

    const auto supported = client.DiscoverSourceContract(request, {});
    request.Policy.ShaderModel = 60;
    const auto tooOld = client.DiscoverSourceContract(request, {});

    EXPECT_TRUE(supported.Succeeded()) << supported.Diagnostics;
    EXPECT_FALSE(tooOld.Succeeded());
}

TEST(RadRayShaderCompilerClient, DiscoveryAcceptsEverySupportedShaderModel) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    SourceContractRequest request{
        .SourceName = "client/vertex_only.hlsl",
        .RootSource = ToBytes(kVertexOnlySource),
        .Defines = {},
        .Targets = ShaderTargetMask::All};
    for (const uint32_t shaderModel : {60u, 61u, 62u, 63u, 64u, 65u, 66u, 67u, 68u, 69u, 610u}) {
        request.Policy.ShaderModel = shaderModel;
        const auto discovery = client.DiscoverSourceContract(request, {});
        EXPECT_TRUE(discovery.Succeeded()) << "SM " << shaderModel << ": " << discovery.Diagnostics;
    }
    for (const uint32_t shaderModel : {600u, 611u, 70u}) {
        request.Policy.ShaderModel = shaderModel;
        const auto discovery = client.DiscoverSourceContract(request, {});
        EXPECT_FALSE(discovery.Succeeded()) << "SM " << shaderModel;
        EXPECT_FALSE(discovery.Diagnostics.empty()) << "SM " << shaderModel;
    }
}

// --- Variant compilation ---

TEST(RadRayShaderCompilerClient, CompileReturnsLanePerRequestedTarget) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = DiscoverAndCompile(client, Graphics(shader::ShaderTargetMask::All));

    ASSERT_TRUE(result.Succeeded()) << result.Diagnostics;
    ASSERT_EQ(result.Value->size(), 2u);
    for (const shader::CompileTargetLane& lane : *result.Value) {
        SCOPED_TRACE(static_cast<uint32_t>(lane.Target));
        EXPECT_FALSE(lane.Bytecode.empty());
        EXPECT_FALSE(lane.Metadata.empty());
        ASSERT_EQ(lane.Stages.size(), 2u);
        EXPECT_EQ(lane.Stages[0].Stage, shader::ShaderStage::Vertex);
        EXPECT_EQ(lane.Stages[0].EntryPoint, "VSMain");
        EXPECT_FALSE(lane.Stages[0].Bytecode.empty());
        EXPECT_EQ(lane.Stages[1].Stage, shader::ShaderStage::Pixel);
        EXPECT_EQ(lane.Stages[1].EntryPoint, "PSMain");
        EXPECT_FALSE(lane.Stages[1].Bytecode.empty());
    }
    EXPECT_NE((*result.Value)[0].Target, (*result.Value)[1].Target);
}

TEST(RadRayShaderCompilerClient, CompileOmitsUnrequestedTarget) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = DiscoverAndCompile(client, Graphics(shader::ShaderTargetMask::SPIRV));

    ASSERT_TRUE(result.Succeeded()) << result.Diagnostics;
    ASSERT_EQ(result.Value->size(), 1u);
    EXPECT_EQ(result.Value->front().Target, shader::ShaderTarget::SPIRV);
}

TEST(RadRayShaderCompilerClient, CompileIsDeterministic) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto first = DiscoverAndCompile(client, Graphics());
    const auto second = DiscoverAndCompile(client, Graphics());

    ASSERT_TRUE(first.Succeeded()) << first.Diagnostics;
    ASSERT_TRUE(second.Succeeded()) << second.Diagnostics;
    ASSERT_EQ(first.Value->size(), second.Value->size());
    for (size_t index = 0; index < first.Value->size(); ++index) {
        EXPECT_EQ((*first.Value)[index].Bytecode, (*second.Value)[index].Bytecode);
        EXPECT_EQ((*first.Value)[index].Metadata, (*second.Value)[index].Metadata);
    }
}

TEST(RadRayShaderCompilerClient, DefinesReachThePreprocessor) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    VariantInput tinted = Graphics(shader::ShaderTargetMask::DXIL);
    tinted.Defines = {{"TINT_RED", "1"}};

    const auto plain = DiscoverAndCompile(client, Graphics(shader::ShaderTargetMask::DXIL));
    const auto red = DiscoverAndCompile(client, tinted);

    ASSERT_TRUE(plain.Succeeded()) << plain.Diagnostics;
    ASSERT_TRUE(red.Succeeded()) << red.Diagnostics;
    EXPECT_NE(plain.Value->front().Bytecode, red.Value->front().Bytecode);
}

TEST(RadRayShaderCompilerClient, CompileRejectsContractDrift) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const VariantInput input = Graphics();
    shader::CompileVariantRequest request{
        .SourceName = string{input.SourceName},
        .RootSource = input.Source,
        .Defines = {},
        .Assignments = input.Assignments,
        .Targets = input.Targets};
    request.ExpectedContract.Bytes.fill(0xff);

    const auto result = client.CompileVariant(request, {});

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, CompileRequiresAssignmentForEveryKeywordGroup) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    VariantInput input = Graphics();
    input.Assignments.clear();

    const auto result = DiscoverAndCompile(client, input);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, CompileRejectsValueOutsideKeywordDomain) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    VariantInput input = Graphics();
    input.Assignments = {{"QUALITY", "ultra"}};

    const auto result = DiscoverAndCompile(client, input);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, CompileRejectsAssignmentThatChangesEntryTopology) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const VariantInput input{
        .SourceName = "client/keyword_entry.hlsl",
        .Source = ToBytes(R"hlsl(
#pragma radray_keyword_group PIXEL_ENTRY "PSLow" "PSHigh"

[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position { return float4(position, 1.0); }

[shader("pixel")]
float4 PIXEL_ENTRY() : SV_Target0 { return float4(1.0, 1.0, 1.0, 1.0); }
)hlsl"),
        .Targets = shader::ShaderTargetMask::DXIL,
        .Assignments = {{"PIXEL_ENTRY", "PSLow"}}};

    const auto result = DiscoverAndCompile(client, input);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, CompileRejectsNonLogicalSourceName) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = client.CompileVariant(
        shader::CompileVariantRequest{.SourceName = "../graphics.hlsl", .RootSource = ToBytes(kVertexOnlySource), .Defines = {}, .Assignments = {}, .Targets = shader::ShaderTargetMask::DXIL},
        {});

    EXPECT_FALSE(result.Succeeded());
    EXPECT_NE(result.Diagnostics.find("SourceName"), string::npos);
}

TEST(RadRayShaderCompilerClient, InvalidSourceFailsWithoutLanes) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const VariantInput input{
        .SourceName = "client/invalid.hlsl",
        .Source = ToBytes(R"hlsl(
[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    return;
}
)hlsl")};

    const auto result = DiscoverAndCompile(client, input);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, LaneFailureFailsWholeBatch) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    // Valid for DXIL, but the SPIR-V lane rejects the missing VK_BINDING.
    const VariantInput input{
        .SourceName = "client/dxil_only_binding.hlsl",
        .Source = ToBytes(R"hlsl(
Texture2D<float4> Albedo : register(t0);

[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    return Albedo.Load(int3(0, 0, 0)) + float4(position, 1.0);
}
)hlsl")};

    const auto result = DiscoverAndCompile(client, input);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, AcceptsSupportedNonDefaultPolicy) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    VariantInput input = VertexOnly();
    input.Targets = shader::ShaderTargetMask::All;
    input.Policy = {
        .ShaderModel = 65,
        .Optimize = 0,
        .DebugInfo = 1,
        .AllResourcesBound = 1,
        .Warnings = shader::WarningPolicy::WarningsAsErrors,
        .HlslVersion = 2018};

    const auto result = DiscoverAndCompile(client, input);

    ASSERT_TRUE(result.Succeeded()) << result.Diagnostics;
    EXPECT_EQ(result.Value->size(), 2u);
}

TEST(RadRayShaderCompilerClient, AcceptsEverySupportedHlslVersion) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    for (const uint32_t version : {2016u, 2017u, 2018u, 2021u, 2029u}) {
        VariantInput input = VertexOnly();
        input.Policy.HlslVersion = version;

        const auto result = DiscoverAndCompile(client, input);

        EXPECT_TRUE(result.Succeeded()) << "HLSL " << version << ": " << result.Diagnostics;
    }
}

TEST(RadRayShaderCompilerClient, RejectsUnsupportedPolicyValues) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const auto discovery = client.DiscoverSourceContract("client/vertex_only.hlsl", ToBytes(kVertexOnlySource), shader::ShaderTarget::DXIL, {});
    ASSERT_TRUE(discovery.Succeeded()) << discovery.Diagnostics;
    const shader::CompilePolicy invalid[] = {
        {.ShaderModel = 59},
        {.Optimize = 2},
        {.DebugInfo = 2},
        {.AllResourcesBound = 2},
        {.Warnings = static_cast<shader::WarningPolicy>(2)},
        {.SpirvTargetEnv = static_cast<shader::SpirvTargetEnvironment>(2)},
        {.HlslVersion = 2020},
        {.Reserved = 1},
    };

    for (size_t index = 0; index < std::size(invalid); ++index) {
        const auto result = client.CompileVariant(
            shader::CompileVariantRequest{
                .SourceName = "client/vertex_only.hlsl",
                .RootSource = ToBytes(kVertexOnlySource),
                .Defines = {},
                .Assignments = {},
                .Targets = shader::ShaderTargetMask::DXIL,
                .Policy = invalid[index],
                .ExpectedContract = discovery.Value->Hash},
            {});

        EXPECT_FALSE(result.Succeeded()) << "policy case " << index;
        EXPECT_FALSE(result.Diagnostics.empty()) << "policy case " << index;
    }
}

// --- Include paths ---

// includes/first and includes/second both provide shadow.hlsli with a different register.
constexpr std::string_view kShadowIncludeSource = R"hlsl(
#include <shadow.hlsli>

Texture2D<float4> ShadowTexture : register(SHADOW_REGISTER);

[shader("vertex")]
float4 VSMain(float3 position : POSITION) : SV_Position {
    return ShadowTexture.Load(int3(0, 0, 0)) + float4(position, 1.0);
}
)hlsl";

TEST(RadRayShaderCompilerClient, EarlierIncludePathShadowsLater) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const vector<std::filesystem::path> firstThenSecond{
        ProjectPath("modules/shader/tests/data/includes/first"),
        ProjectPath("modules/shader/tests/data/includes/second")};
    const vector<std::filesystem::path> secondThenFirst{firstThenSecond[1], firstThenSecond[0]};
    const VariantInput input{
        .SourceName = "client/shadow.hlsl",
        .Source = ToBytes(kShadowIncludeSource),
        .Targets = shader::ShaderTargetMask::DXIL};

    const auto first = DecodeLane(DiscoverAndCompile(client, input, firstThenSecond), shader::ShaderTarget::DXIL);
    const auto second = DecodeLane(DiscoverAndCompile(client, input, secondThenFirst), shader::ShaderTarget::DXIL);

    ASSERT_TRUE(first.Succeeded()) << first.Diagnostics;
    ASSERT_TRUE(second.Succeeded()) << second.Diagnostics;
    const auto firstTexture = first.Value->FindBinding("ShadowTexture");
    const auto secondTexture = second.Value->FindBinding("ShadowTexture");
    ASSERT_TRUE(firstTexture.has_value() && secondTexture.has_value());
    EXPECT_EQ(firstTexture->Record.Binding, 1u);
    EXPECT_EQ(secondTexture->Record.Binding, 2u);
}

TEST(RadRayShaderCompilerClient, MissingIncludeFails) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const VariantInput input{
        .SourceName = "client/shadow.hlsl",
        .Source = ToBytes(kShadowIncludeSource),
        .Targets = shader::ShaderTargetMask::DXIL};

    const auto result = DiscoverAndCompile(client, input, {});

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

TEST(RadRayShaderCompilerClient, EmptyIncludePathListCompilesIncludeFreeSource) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());

    const auto result = DiscoverAndCompile(client, VertexOnly(), {});

    EXPECT_TRUE(result.Succeeded()) << result.Diagnostics;
}

TEST(RadRayShaderCompilerClient, RejectsEmptyIncludePath) {
    if (!test::IsDxcRuntimeExpected()) GTEST_SKIP() << "DXC runtime intentionally absent";
    const Client client;
    ASSERT_TRUE(client.IsAvailable());
    const vector<std::filesystem::path> includePaths{std::filesystem::path{}};

    const auto result = DiscoverAndCompile(client, VertexOnly(), includePaths);

    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.Diagnostics.empty());
}

}  // namespace
}  // namespace radray::shader
