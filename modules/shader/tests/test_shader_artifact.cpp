#include <radray/shader/shader_artifact.h>
#include <radray/shader/shader_compiler_contract.h>

#include "compiler_test_utils.h"
#include "layout_test_data.h"
#include "metadata_fixture.h"

#include <bit>
#include <limits>
#include <span>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>
#include <radray/gpu/types.h>
#include <radray/logger.h>
#include <radray/platform.h>
#include <radray/types.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <objidl.h>                // IWYU pragma: keep
#endif
#include <dxc/radray_metadata.h>

namespace radray::shader {
namespace {

namespace md = metadata;
using test::MetadataFixture;
using test::NameOf;

DiagnosticResult<ShaderArtifactView> DecodeFixture(std::string_view name, ShaderTarget target) {
    return MetadataFixture{name, target}.Decode();
}

void ExpectIssue(const DiagnosticResult<ShaderArtifactView>& result, std::string_view reason) {
    EXPECT_FALSE(result.Succeeded());
    EXPECT_NE(result.Diagnostics.find(reason), string::npos) << "Expected " << reason << ", got " << result.Diagnostics;
}

TEST(RadRayShaderArtifact, CompilerPublishesSchema12SectionsAndProjectsOnlyConstantTypes) {
    const auto artifact = DecodeFixture("layout_constants", ShaderTarget::SPIRV);
    ASSERT_TRUE(artifact.Succeeded()) << artifact.Diagnostics;
    const auto& envelope = artifact.Value->Envelope();
    EXPECT_EQ(envelope.SchemaVersion, kShaderMetadataSchemaVersion);
    EXPECT_EQ(envelope.HeaderSize, md::HeaderSize);
    EXPECT_EQ(envelope.ToolchainIdentity, kShaderToolchainIdentity);
    EXPECT_EQ(envelope.EntryRecords.Size, sizeof(md::Entry));
    EXPECT_EQ(envelope.BindingRecords.Size, 5 * sizeof(md::Binding));
    EXPECT_EQ(envelope.TypeRecords.Size, 6 * sizeof(md::Type));
    EXPECT_EQ(artifact.Value->Types().size(), 5u);
    EXPECT_EQ(artifact.Value->Bindings().size(), 5u);
    const auto output = artifact.Value->FindBinding("Output");
    ASSERT_TRUE(output);
    EXPECT_EQ(output->Record.TypeIndex, kShaderNoType);
    EXPECT_EQ(output->Record.BufferByteSize, 0u);
    EXPECT_FALSE(artifact.Value->FindBinding("Missing"));
    EXPECT_FALSE(artifact.Value->GetName({envelope.TotalSize, 1}));
}

TEST(RadRayShaderArtifact, TypedDecodersCheckTargetAndKeepDiagnostics) {
    const MetadataFixture dx{"compute", ShaderTarget::DXIL};
    const MetadataFixture vk{"compute", ShaderTarget::SPIRV};
    EXPECT_FALSE(DecodeDxilShaderArtifact(dx.Encode(), vk.Options()).Succeeded());
    EXPECT_FALSE(DecodeSpirvShaderArtifact(vk.Encode(), dx.Options()).Succeeded());
    const auto generic = DecodeShaderArtifact({}, dx.Options());
    const auto dxil = DecodeDxilShaderArtifact({}, dx.Options());
    EXPECT_FALSE(dxil.Succeeded());
    EXPECT_EQ(dxil.Diagnostics, generic.Diagnostics);
}

TEST(RadRayShaderArtifact, DifferentModulesMayShareAnEntryNameAndOwnSeparateBytecode) {
    const MetadataFixture fixture{"layout_vertex", ShaderTarget::SPIRV};
    auto entries = fixture.Records<md::Entry>();
    ASSERT_EQ(entries.size(), 2u);
    entries[1].Name = entries[0].Name;
    const auto decoded = fixture.Decode(entries);
    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    const auto vertex = decoded.Value->FindStageBytecode(ShaderStage::Vertex);
    const auto pixel = decoded.Value->FindStageBytecode(ShaderStage::Pixel);
    ASSERT_TRUE(vertex && pixel);
    EXPECT_EQ(vertex->data(), decoded.Value->Bytecode().data());
    EXPECT_EQ(pixel->data(), vertex->data() + vertex->size());
    EXPECT_EQ(vertex->size() + pixel->size(), decoded.Value->Bytecode().size());
    EXPECT_FALSE(decoded.Value->FindStageBytecode(ShaderStage::Compute));
    entries[1].ModuleIndex = entries[0].ModuleIndex;
    EXPECT_FALSE(fixture.Decode(entries).Succeeded());
}

TEST(RadRayShaderArtifact, RejectsInvalidModuleBytecodeRanges) {
    const MetadataFixture fixture{"compute", ShaderTarget::DXIL};
    auto modules = fixture.Records<md::Module>();
    ASSERT_EQ(modules.size(), 1u);
    ++modules.front().BytecodeOffset;
    EXPECT_FALSE(fixture.Decode(modules).Succeeded());
    modules.front().BytecodeOffset = 0;
    modules.front().BytecodeSize = 0;
    EXPECT_FALSE(fixture.Decode(modules).Succeeded());
}

TEST(RadRayShaderArtifact, RootSignatureCarrierMustMatchTarget) {
    for (auto target : {ShaderTarget::SPIRV, ShaderTarget::DXIL}) {
        const MetadataFixture fixture{"shadow_static_sampler", target};
        auto roots = fixture.Records<md::Root>();
        ASSERT_FALSE(roots.empty());
        for (auto& root : roots) root.Serialized = target == ShaderTarget::DXIL ? md::Range{} : md::Range{0, 1};
        EXPECT_FALSE(fixture.Decode(roots).Succeeded());
    }
}

TEST(RadRayShaderArtifact, MapsSupportedSdkBindingKinds) {
    using Gpu = gpu::BindingKind;
    using Sdk = md::BindingKind;
    constexpr std::pair<Sdk, Gpu> cases[]{
        {Sdk::CBuffer, Gpu::CBuffer},
        {Sdk::TypedBuffer, Gpu::TypedBuffer},
        {Sdk::RWTypedBuffer, Gpu::RWTypedBuffer},
        {Sdk::StructuredBuffer, Gpu::StructuredBuffer},
        {Sdk::RWStructuredBuffer, Gpu::RWStructuredBuffer},
        {Sdk::RawBuffer, Gpu::RawBuffer},
        {Sdk::RWRawBuffer, Gpu::RWRawBuffer},
        {Sdk::Texture, Gpu::Texture},
        {Sdk::RWTexture, Gpu::RWTexture},
        {Sdk::Sampler, Gpu::Sampler},
        {Sdk::InputAttachment, Gpu::Texture},
    };
    for (auto [sdk, gpu] : cases) EXPECT_EQ(DecodeBindingKind(static_cast<uint32_t>(sdk)), gpu);
    EXPECT_FALSE(DecodeBindingKind(static_cast<uint32_t>(Sdk::Unknown)));
    EXPECT_FALSE(DecodeBindingKind(static_cast<uint32_t>(Sdk::TextureBuffer)));
    EXPECT_FALSE(DecodeBindingKind(std::numeric_limits<uint32_t>::max()));
}

TEST(RadRayShaderArtifact, DxilRegisterNamespacesAreDistinct) {
    const MetadataFixture fixture{"texture_sampler", ShaderTarget::DXIL};
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_EQ(bindings.size(), 2u);
    ASSERT_EQ(bindings[0].Binding, bindings[1].Binding);
    ASSERT_NE(bindings[0].RegisterKind, bindings[1].RegisterKind);
    EXPECT_TRUE(fixture.Decode(bindings).Succeeded());
    bindings[0].RegisterKind = bindings[1].RegisterKind;
    ExpectIssue(fixture.Decode(bindings), "register class");
    bindings[0].Type = bindings[1].Type;
    ExpectIssue(fixture.Decode(bindings), "duplicate binding");
}

TEST(RadRayShaderArtifact, SpirvRejectsDuplicateBindingCoordinatesAndNames) {
    const MetadataFixture fixture{"texture_sampler", ShaderTarget::SPIRV};
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_EQ(bindings.size(), 2u);
    ASSERT_NE(bindings[0].Type, bindings[1].Type);
    const auto original = bindings[1];
    bindings[1].Group = bindings[0].Group;
    bindings[1].Binding = bindings[0].Binding;
    ExpectIssue(fixture.Decode(bindings), "duplicate binding");
    bindings[1] = original;
    bindings[1].Name = bindings[0].Name;
    ExpectIssue(fixture.Decode(bindings), "incompatible declarations");
}

TEST(RadRayShaderArtifact, RejectsUnknownBindingKindAndInconsistentUses) {
    const MetadataFixture fixture{"compute", ShaderTarget::SPIRV};
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_EQ(bindings.size(), 1u);
    bindings[0].Type = static_cast<uint32_t>(md::BindingKind::Unknown);
    ExpectIssue(fixture.Decode(bindings), "unsupported binding");
    auto uses = fixture.Records<md::Use>();
    ASSERT_EQ(uses.size(), 1u);
    uses.push_back(uses.front());
    ExpectIssue(fixture.Decode(uses), "duplicate binding use");
    uses.clear();
    ExpectIssue(fixture.Decode(uses), "per-entry uses");
}

TEST(RadRayShaderArtifact, RootDescriptorRequiresASingleBuffer) {
    const MetadataFixture fixture{"compute", ShaderTarget::DXIL};
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_EQ(bindings.size(), 1u);
    auto& buffer = bindings.front();
    buffer.Placement = static_cast<uint32_t>(md::Placement::RootDescriptor);
    const auto decoded = fixture.Decode(bindings);
    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    buffer.Count = 2;
    ExpectIssue(fixture.Decode(bindings), "placement");
    buffer.Count = 1;
    buffer.Type = static_cast<uint32_t>(md::BindingKind::RWTexture);
    ExpectIssue(fixture.Decode(bindings), "placement");
}

TEST(RadRayShaderArtifact, SpirvRejectsDxilStaticSamplerPlacementAndInvalidReferences) {
    const MetadataFixture fixture{"shadow_static_sampler", ShaderTarget::SPIRV};
    auto bindings = fixture.Records<md::Binding>();
    auto uses = fixture.Records<md::Use>();
    ASSERT_EQ(bindings.size(), 2u);
    ASSERT_EQ(uses.size(), 2u);
    ASSERT_EQ(fixture.Name(bindings[1].Name), "ShadowSampler");
    bindings[1].Placement = static_cast<uint32_t>(md::Placement::StaticSampler);
    ExpectIssue(fixture.Decode(bindings), "placement");
    bindings[1].Placement = static_cast<uint32_t>(md::Placement::Table);
    bindings[0].SamplerIndex = uses[0].SamplerIndex = bindings[1].SamplerIndex;
    ExpectIssue(fixture.Decode(bindings, uses), "invalid static sampler reference");
    bindings[0].SamplerIndex = uses[0].SamplerIndex = md::Unknown;
    bindings[1].SamplerIndex = uses[1].SamplerIndex = 100;
    EXPECT_FALSE(fixture.Decode(bindings, uses).Succeeded());
}

TEST(RadRayShaderArtifact, ChecksImmutableSamplerBoundsAndPreservesFloatBits) {
    const MetadataFixture fixture{"shadow_static_sampler", ShaderTarget::SPIRV};
    auto states = fixture.Records<md::Sampler>();
    ASSERT_EQ(states.size(), 2u);
    auto& state = states.back();
    state.MipLodBias = -0.0f;
    const auto decoded = fixture.Decode(states);
    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    ASSERT_EQ(decoded.Value->Samplers().size(), 1u);
    EXPECT_EQ(std::bit_cast<uint32_t>(decoded.Value->Samplers().front().MipLodBias), std::bit_cast<uint32_t>(-0.0f));
    const auto valid = state;
    state.AddressModeU = kShaderSamplerMaxAddressMode + 1;
    ExpectIssue(fixture.Decode(states), "sampler record");
    state = valid;
    state.MinLod = 2;
    state.MaxLod = 1;
    ExpectIssue(fixture.Decode(states), "LOD bounds");
}

TEST(RadRayShaderArtifact, CBuffersMayShareARootButCannotUseAMemberOrMissingType) {
    const MetadataFixture fixture{"layout_constants", ShaderTarget::DXIL};
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_GE(bindings.size(), 2u);
    ASSERT_EQ(fixture.Name(bindings[0].Name), "MatrixBlock");
    ASSERT_EQ(fixture.Name(bindings[1].Name), "MaterialBlock");
    bindings[0].TypeIndex = bindings[1].TypeIndex;
    bindings[0].BufferByteSize = bindings[1].BufferByteSize;
    const auto decoded = fixture.Decode(bindings);
    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    ASSERT_GE(decoded.Value->Bindings().size(), 2u);
    EXPECT_EQ(decoded.Value->Bindings()[0].TypeIndex, decoded.Value->Bindings()[1].TypeIndex);
    bindings[0].TypeIndex = md::Unknown;
    ExpectIssue(fixture.Decode(bindings), "incomplete cbuffer");
    bindings[0].TypeIndex = bindings[1].TypeIndex + 1;
    ExpectIssue(fixture.Decode(bindings), "constant type layout");
}

TEST(RadRayShaderArtifact, RejectsInvalidTypeShapesNamesAndRanges) {
    for (auto target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        const MetadataFixture fixture{"layout_constants", target};
        const auto records = fixture.Records<md::Type>();
        ASSERT_GE(records.size(), 5u);
        ASSERT_EQ(fixture.Name(records[3].Name), "Gain");
        ASSERT_EQ(fixture.Name(records[4].Name), "Tint");
        const auto reject = [&](auto edit, std::string_view reason) {
            auto types = records;
            edit(types[3], types[4]);
            ExpectIssue(fixture.Decode(types), reason);
        };
        reject([](auto& gain, auto&) { gain.Kind = 0; }, "type record");
        reject([](auto& gain, auto&) { gain.Flags = 2; }, "type record");
        reject([](auto& gain, auto& tint) { tint.Name = gain.Name; }, "duplicate sibling");
        reject([](auto&, auto& tint) { tint.Offset = 20; }, "member range");
        reject([](auto&, auto& tint) { tint.Offset = 0; }, "overlaps sibling");
        reject([](auto& gain, auto&) { gain.ElementSize = gain.Size = 12; }, "scalar or vector layout");
        reject([](auto&, auto& tint) { tint.ColumnCount = 3; }, "scalar or vector layout");
    }
}

TEST(RadRayShaderArtifact, ArtifactAndLayoutRejectMatrixAndArrayPadding) {
    const MetadataFixture fixture{"layout_constants", ShaderTarget::DXIL};
    auto types = fixture.Records<md::Type>();
    ASSERT_GE(types.size(), 2u);
    ASSERT_EQ(fixture.Name(types[1].Name), "Matrices");
    auto layout = radray::test::MatrixLayout();
    ASSERT_TRUE(fixture.Decode(types).Succeeded());
    ASSERT_TRUE(ValidateShaderPipelineLayoutDesc(layout));
    // Leave room in the parent for the padded array so the shape check runs.
    types[0].Size = types[0].ElementSize = 96;
    layout.Types[0].Size = layout.Types[0].ElementSize = 96;
    types[1].Size = layout.Types[1].Size = 96;
    ExpectIssue(fixture.Decode(types), "array size");
    EXPECT_FALSE(ValidateShaderPipelineLayoutDesc(layout));
    types[1].ElementSize = layout.Types[1].ElementSize = 48;
    ExpectIssue(fixture.Decode(types), "matrix layout");
    EXPECT_FALSE(ValidateShaderPipelineLayoutDesc(layout));
}

TEST(RadRayShaderArtifact, RejectsCyclicParentOfReachableType) {
    const MetadataFixture fixture{"layout_constants", ShaderTarget::SPIRV};
    auto types = fixture.Records<md::Type>();
    ASSERT_GE(types.size(), 2u);
    ASSERT_EQ(types[1].ParentIndex, 0u);
    types[0].ParentIndex = 1;
    ExpectIssue(fixture.Decode(types), "constant type layout");
}

TEST(RadRayShaderArtifact, PushRangeMustBeAlignedAndFitItsPayload) {
    const MetadataFixture fixture{"spirv_push_constant", ShaderTarget::SPIRV};
    auto pushes = fixture.Records<md::Push>();
    ASSERT_EQ(pushes.size(), 1u);
    pushes.front().Size = 18;
    ExpectIssue(fixture.Decode(pushes), "root constant");
    pushes.front().Size = 12;
    ExpectIssue(fixture.Decode(pushes), "type owner");
}

TEST(RadRayShaderArtifact, RejectsRootConstantNamedLikeBinding) {
    const MetadataFixture fixture{"spirv_push_constant", ShaderTarget::SPIRV};
    const auto pushes = fixture.Records<md::Push>();
    auto uses = fixture.Records<md::Use>();
    ASSERT_EQ(pushes.size(), 1u);
    ASSERT_EQ(uses.size(), 1u);
    auto bindings = fixture.Records<md::Binding>();
    ASSERT_TRUE(bindings.empty());
    const auto& push = pushes.front();
    bindings.push_back({.Name = push.Name,
                        .Group = 0,
                        .Binding = 0,
                        .Type = static_cast<uint32_t>(md::BindingKind::Texture),
                        .StageMask = push.StageMask,
                        .ModuleIndex = push.ModuleIndex});
    uses.push_back({.EntryIndex = uses.front().EntryIndex, .BindingIndex = 0, .ModuleIndex = push.ModuleIndex});
    ExpectIssue(fixture.Decode(bindings, uses), "duplicate declaration");
}

TEST(RadRayShaderArtifact, ArtifactAndLayoutAgreeOnVertexSignatures) {
    const MetadataFixture fixture{"layout_vertex", ShaderTarget::DXIL};
    const auto signatures = fixture.Records<md::Signature>();
    ASSERT_GE(signatures.size(), 2u);
    ASSERT_EQ(fixture.Name(signatures[0].Semantic), "POSITION");
    ASSERT_EQ(fixture.Name(signatures[1].Semantic), "COLOR");
    const auto check = [&](const auto& inputs, bool expected) {
        ShaderVariantInterfaceDesc program{.Name = "Program", .DXIL = ShaderVariantTargetInterfaceDesc{.Stages = gpu::ShaderStage::Vertex}};
        for (const auto& sig : std::span{inputs}.first(2)) {
            program.DXIL->VertexInputs.push_back({string{fixture.Name(sig.Semantic)}, sig.SemanticIndex, sig.Location,
                                                  static_cast<ShaderVertexComponentType>(sig.ScalarKind), sig.ComponentCount});
        }
        const auto decoded = fixture.Decode(inputs);
        EXPECT_EQ(decoded.Succeeded(), expected) << decoded.Diagnostics;
        EXPECT_EQ(ValidateShaderVariantInterfaceDesc(program), expected);
    };
    check(signatures, true);
    auto inputs = signatures;
    inputs[1].Semantic = inputs[0].Semantic;
    check(inputs, false);
    inputs = signatures;
    inputs[1].Location = inputs[0].Location;
    check(inputs, false);
    inputs = signatures;
    inputs[1].ComponentCount = 5;
    check(inputs, false);
}

// --- Compiler-generated fixtures ---

TEST(RadRayShaderArtifact, DecodesCompilerFixturesForBothTargets) {
    for (const std::string_view name : {"texture_sampler", "shadow_static_sampler", "spirv_push_constant", "nested_types", "compute", "layout_constants", "layout_vertex"}) {
        for (const ShaderTarget target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
            SCOPED_TRACE(radray::format("{} target={}", name, static_cast<uint32_t>(target)));

            const auto decoded = DecodeFixture(name, target);

            ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
            ASSERT_FALSE(decoded.Value->Entries().empty());
            for (const ShaderArtifactEntryRecord& entry : decoded.Value->Entries()) {
                const auto stage = decoded.Value->FindStageBytecode(static_cast<ShaderStage>(entry.Stage));
                ASSERT_TRUE(stage.has_value());
                EXPECT_FALSE(stage->empty());
            }
        }
    }
}

TEST(RadRayShaderArtifact, FixtureBindingsUseTargetCoordinates) {
    struct Expected {
        ShaderTarget Target;
        uint32_t Group;
        uint32_t Binding;
    };
    for (const Expected expected : {Expected{ShaderTarget::DXIL, 0, 0}, Expected{ShaderTarget::SPIRV, 1, 7}}) {
        const auto decoded = DecodeFixture("texture_sampler", expected.Target);

        ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
        const auto texture = decoded.Value->FindBinding("AlbedoTexture");
        ASSERT_TRUE(texture.has_value());
        EXPECT_EQ(DecodeBindingKind(texture->Record.Type), gpu::BindingKind::Texture);
        EXPECT_EQ(texture->Record.Group, expected.Group);
        EXPECT_EQ(texture->Record.Binding, expected.Binding);
        EXPECT_EQ(texture->Record.StageMask, test::kPixelBit);
    }
}

TEST(RadRayShaderArtifact, FixtureComputeArtifactHasOnlyComputeStage) {
    const auto decoded = DecodeFixture("compute", ShaderTarget::DXIL);

    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    EXPECT_TRUE(decoded.Value->FindStageBytecode(ShaderStage::Compute).has_value());
    EXPECT_FALSE(decoded.Value->FindStageBytecode(ShaderStage::Vertex).has_value());
}

TEST(RadRayShaderArtifact, FixtureDxilStaticSamplerLivesInRootSignature) {
    const auto decoded = DecodeFixture("shadow_static_sampler", ShaderTarget::DXIL);

    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    const auto sampler = decoded.Value->FindBinding("ShadowSampler");
    ASSERT_TRUE(sampler.has_value());
    EXPECT_EQ(sampler->Record.Placement, static_cast<uint32_t>(ShaderBindingPlacement::StaticSampler));
    EXPECT_FALSE(decoded.Value->SerializedRootSignature().empty());
    EXPECT_TRUE(decoded.Value->Samplers().empty());
}

TEST(RadRayShaderArtifact, FixtureSpirvStaticSamplerKeepsFullState) {
    const auto decoded = DecodeFixture("shadow_static_sampler", ShaderTarget::SPIRV);

    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    const auto sampler = decoded.Value->FindBinding("ShadowSampler");
    ASSERT_TRUE(sampler.has_value());
    EXPECT_EQ(sampler->Record.Placement, static_cast<uint32_t>(ShaderBindingPlacement::Table));
    ASSERT_LT(sampler->Record.SamplerIndex, decoded.Value->Samplers().size());
    const ShaderArtifactSamplerRecord& state = decoded.Value->Samplers()[sampler->Record.SamplerIndex];
    // FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT in Vulkan terms.
    EXPECT_EQ(state.MagFilter, 1u);
    EXPECT_EQ(state.MinFilter, 1u);
    EXPECT_EQ(state.MipmapMode, 0u);
    EXPECT_EQ(state.CompareEnable, 1u);
    EXPECT_TRUE(decoded.Value->SerializedRootSignature().empty());
}

TEST(RadRayShaderArtifact, FixtureCBufferOwnsPayloadRoot) {
    for (const ShaderTarget target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        const auto decoded = DecodeFixture("nested_types", target);

        ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
        const auto constants = decoded.Value->FindBinding("Constants");
        ASSERT_TRUE(constants.has_value());
        const auto types = decoded.Value->Types();
        ASSERT_LT(constants->Record.TypeIndex, types.size());
        EXPECT_EQ(NameOf(*decoded.Value, types[constants->Record.TypeIndex].Name), "NestedRoot");
        EXPECT_EQ(types[constants->Record.TypeIndex].ParentIndex, kShaderNoType);
    }
}

TEST(RadRayShaderArtifact, FixtureSpirvPushBlockOwnsPayloadRoot) {
    const auto decoded = DecodeFixture("spirv_push_constant", ShaderTarget::SPIRV);

    ASSERT_TRUE(decoded.Succeeded()) << decoded.Diagnostics;
    ASSERT_EQ(decoded.Value->RootConstants().size(), 1u);
    const ShaderArtifactRootConstantRecord& push = decoded.Value->RootConstants()[0];
    EXPECT_EQ(NameOf(*decoded.Value, push.Name), "PushConstants");
    EXPECT_EQ(push.StageMask, 1u << static_cast<uint8_t>(ShaderStage::Pixel));
    ASSERT_LT(push.TypeIndex, decoded.Value->Types().size());
    EXPECT_EQ(NameOf(*decoded.Value, decoded.Value->Types()[push.TypeIndex].Name), "PushData");
}

}  // namespace
}  // namespace radray::shader
