#include <radray/shader/shader_compiler_contract.h>

#include <algorithm>
#include <iterator>
#include <span>

#include <radray/platform.h>
#ifdef RADRAY_PLATFORM_WINDOWS
// dxcapi.h expects the Win32 COM declarations to be available.
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <objidl.h>                // IWYU pragma: keep
#endif
#include <dxc/radray_metadata.h>
#include <dxc/radray_requests.h>

#include <gtest/gtest.h>

namespace radray::shader {
namespace {

CompileVariantRequest MakeVariantRequest() {
    return CompileVariantRequest{
        .SourceName = "passes/forward.hlsl",
        .RootSource = {byte{1}},
        .Defines = {{"USE_SHADOWS", "1"}, {"DEBUG_VIEW", "0"}},
        .Assignments = {{"QUALITY", "high"}, {"ALPHA_TEST", "off"}},
        .Targets = ShaderTargetMask::All};
}

SourceContractRequest MakeDiscoveryRequest() {
    return SourceContractRequest{
        .SourceName = "passes/forward.hlsl",
        .RootSource = {byte{1}},
        .Defines = {{"USE_SHADOWS", "1"}, {"DEBUG_VIEW", "0"}},
        .Targets = ShaderTargetMask::All};
}

TEST(RadRayShaderContract, BaselineRequestEncoding) {
    auto variant = MakeVariantRequest();
    variant.ExpectedContract.Bytes[0] = 0x5a;
    const auto discovery = EncodeSourceContractRequest(MakeDiscoveryRequest());
    const auto compiled = EncodeCanonicalCompileVariantRequest(variant);
    ASSERT_TRUE(discovery.Succeeded() && compiled.Succeeded());
    RadRaySourceRequest reference;
    reference.SourceName = "passes/forward.hlsl";
    reference.Source.assign(1, '\x01');
    reference.Defines = {{"DEBUG_VIEW", "0"}, {"USE_SHADOWS", "1"}};
    reference.ExpectedContract.Bytes[0] = 0x5a;
    reference.Assignments = {{"ALPHA_TEST", "off"}, {"QUALITY", "high"}};
    const auto discoveryBytes = reference.Discovery();
    const auto compileBytes = reference.Compile();
    EXPECT_TRUE(std::ranges::equal(*discovery.Value, std::as_bytes(std::span{discoveryBytes})));
    EXPECT_TRUE(std::ranges::equal(*compiled.Value, std::as_bytes(std::span{compileBytes})));
}

TEST(RadRayShaderContract, SpirvImportMatchesSdkBuilder) {
    constexpr uint8_t code[]{0x03, 0x02, 0x23, 0x07};
    SpirvImportRequest request{
        .Stages = {{ShaderStage::Vertex, "VSMain", std::as_bytes(std::span{code})}},
        .VertexSemantics = {{4, "COLOR", 2}},
        .SpirvTargetEnv = SpirvTargetEnvironment::Vulkan1_3};
    const auto encoded = EncodeSpirvImportRequest(request);
    ASSERT_TRUE(encoded.Succeeded()) << encoded.Diagnostics;
    RadRaySpirvRequest reference;
    reference.Environment = RadRayVulkanEnvironment::Vulkan13;
    reference.Mappings.push_back({4, 2, "COLOR"});
    reference.Modules.push_back({{std::begin(code), std::end(code)}, metadata::Stage::Vertex, "VSMain"});
    const auto bytes = reference.Import();
    EXPECT_TRUE(std::ranges::equal(*encoded.Value, std::as_bytes(std::span{bytes})));
    request.Stages.push_back(request.Stages.front());
    EXPECT_FALSE(EncodeSpirvImportRequest(request).Succeeded());
    request.Stages.back().Stage = ShaderStage::Compute;
    EXPECT_FALSE(EncodeSpirvImportRequest(request).Succeeded());
}

TEST(RadRayShaderContract, LogicalSourceNameAcceptsRelativePath) {
    EXPECT_TRUE(IsLogicalSourceName("forward.hlsl"));
    EXPECT_TRUE(IsLogicalSourceName("passes/forward.hlsl"));
}

TEST(RadRayShaderContract, LogicalSourceNameRejectsPhysicalOrNonCanonicalPath) {
    for (const std::string_view name : {"", "/passes/forward.hlsl", "\\forward.hlsl", "C:/forward.hlsl",
                                        "passes/../forward.hlsl", "passes/./forward.hlsl", "passes//forward.hlsl",
                                        "passes\\forward.hlsl"}) {
        EXPECT_FALSE(IsLogicalSourceName(name)) << name;
    }
}

TEST(RadRayShaderContract, CanonicalizeSortsDefinesAndAssignmentsByName) {
    const auto canonical = CanonicalizeCompileVariantRequest(MakeVariantRequest());

    ASSERT_TRUE(canonical.Succeeded()) << canonical.Diagnostics;
    ASSERT_EQ(canonical.Value->Defines.size(), 2u);
    EXPECT_EQ(canonical.Value->Defines[0].Name, "DEBUG_VIEW");
    EXPECT_EQ(canonical.Value->Defines[1].Name, "USE_SHADOWS");
    ASSERT_EQ(canonical.Value->Assignments.size(), 2u);
    EXPECT_EQ(canonical.Value->Assignments[0].Name, "ALPHA_TEST");
    EXPECT_EQ(canonical.Value->Assignments[1].Name, "QUALITY");
}

TEST(RadRayShaderContract, CanonicalizeRejectsNonLogicalSourceName) {
    CompileVariantRequest request = MakeVariantRequest();
    request.SourceName = "C:/passes/forward.hlsl";

    const auto canonical = CanonicalizeCompileVariantRequest(request);

    EXPECT_FALSE(canonical.Succeeded());
    EXPECT_NE(canonical.Diagnostics.find("SourceName"), string::npos);
}

TEST(RadRayShaderContract, CanonicalizeRejectsDuplicateDefineNames) {
    CompileVariantRequest request = MakeVariantRequest();
    request.Defines.push_back({"DEBUG_VIEW", "1"});

    const auto canonical = CanonicalizeCompileVariantRequest(request);

    EXPECT_FALSE(canonical.Succeeded());
    EXPECT_NE(canonical.Diagnostics.find("Defines"), string::npos);
}

TEST(RadRayShaderContract, CanonicalizeRejectsDuplicateKeywordAssignments) {
    CompileVariantRequest request = MakeVariantRequest();
    request.Assignments.push_back({"QUALITY", "low"});

    const auto canonical = CanonicalizeCompileVariantRequest(request);

    EXPECT_FALSE(canonical.Succeeded());
    EXPECT_NE(canonical.Diagnostics.find("Assignments"), string::npos);
}

TEST(RadRayShaderContract, CanonicalizeRejectsEmptyTargets) {
    CompileVariantRequest request = MakeVariantRequest();
    request.Targets = ShaderTargetMask::None;

    const auto canonical = CanonicalizeCompileVariantRequest(request);

    EXPECT_FALSE(canonical.Succeeded());
    EXPECT_NE(canonical.Diagnostics.find("Targets"), string::npos);
}

TEST(RadRayShaderContract, VariantEncodingIgnoresDefineAndAssignmentOrder) {
    CompileVariantRequest request = MakeVariantRequest();
    const auto first = EncodeCanonicalCompileVariantRequest(request);
    std::swap(request.Defines[0], request.Defines[1]);
    std::swap(request.Assignments[0], request.Assignments[1]);

    const auto reordered = EncodeCanonicalCompileVariantRequest(request);

    ASSERT_TRUE(first.Succeeded()) << first.Diagnostics;
    ASSERT_TRUE(reordered.Succeeded()) << reordered.Diagnostics;
    EXPECT_EQ(*first.Value, *reordered.Value);
}

TEST(RadRayShaderContract, VariantEncodingDependsOnSourceName) {
    CompileVariantRequest request = MakeVariantRequest();
    const auto first = EncodeCanonicalCompileVariantRequest(request);
    request.SourceName = "moved/forward.hlsl";

    const auto moved = EncodeCanonicalCompileVariantRequest(request);

    ASSERT_TRUE(first.Succeeded()) << first.Diagnostics;
    ASSERT_TRUE(moved.Succeeded()) << moved.Diagnostics;
    EXPECT_NE(*first.Value, *moved.Value);
}

TEST(RadRayShaderContract, VariantEncodingReportsCanonicalizationFailure) {
    CompileVariantRequest request = MakeVariantRequest();
    request.SourceName = "../forward.hlsl";

    const auto encoded = EncodeCanonicalCompileVariantRequest(request);

    EXPECT_FALSE(encoded.Succeeded());
    EXPECT_EQ(encoded.Diagnostics, CanonicalizeCompileVariantRequest(request).Diagnostics);
}

TEST(RadRayShaderContract, DiscoveryEncodingIgnoresDefineOrder) {
    SourceContractRequest request = MakeDiscoveryRequest();
    const auto first = EncodeSourceContractRequest(request);
    std::swap(request.Defines[0], request.Defines[1]);

    const auto reordered = EncodeSourceContractRequest(request);

    ASSERT_TRUE(first.Succeeded()) << first.Diagnostics;
    ASSERT_TRUE(reordered.Succeeded()) << reordered.Diagnostics;
    EXPECT_EQ(*first.Value, *reordered.Value);
}

TEST(RadRayShaderContract, DiscoveryEncodingRejectsEmptyRootSource) {
    SourceContractRequest request = MakeDiscoveryRequest();
    request.RootSource.clear();

    const auto encoded = EncodeSourceContractRequest(request);

    EXPECT_FALSE(encoded.Succeeded());
    EXPECT_NE(encoded.Diagnostics.find("RootSource"), string::npos);
}

TEST(RadRayShaderContract, DiscoveryEncodingRejectsDuplicateDefineNames) {
    SourceContractRequest request = MakeDiscoveryRequest();
    request.Defines.push_back({"DEBUG_VIEW", "1"});

    const auto encoded = EncodeSourceContractRequest(request);

    EXPECT_FALSE(encoded.Succeeded());
    EXPECT_NE(encoded.Diagnostics.find("Defines"), string::npos);
}

TEST(RadRayShaderContract, DiscoveryEncodingRejectsEmptyTargets) {
    SourceContractRequest request = MakeDiscoveryRequest();
    request.Targets = ShaderTargetMask::None;

    const auto encoded = EncodeSourceContractRequest(request);

    EXPECT_FALSE(encoded.Succeeded());
    EXPECT_NE(encoded.Diagnostics.find("Targets"), string::npos);
}

}  // namespace
}  // namespace radray::shader
