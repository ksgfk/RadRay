#include <radray/shader/shader_compiler_contract.h>

#include "metadata_fixture.h"

#include <cstring>
#include <span>

#include <gtest/gtest.h>
#include <radray/platform.h>
#include <radray/shader/shader_artifact.h>
#include <radray/types.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <objidl.h>                // IWYU pragma: keep
#endif
#include <dxc/radray_metadata.h>

namespace radray::shader {
namespace {

void ExpectRejected(std::span<const byte> blob, const ShaderArtifactDecodeOptions& options) {
    WireMetadataEnvelope output;
    output.StageMask = 0x80;
    EXPECT_FALSE(DecodeShaderMetadataEnvelope(blob, output));
    EXPECT_EQ(output.StageMask, 0x80);
    EXPECT_FALSE(ValidateWireMetadataEnvelope(blob, options.Target, options.ExpectedGpuArtifact));
    EXPECT_FALSE(DecodeShaderArtifact(blob, options).Succeeded());
}

TEST(ShaderMetadataWire, RequiresMatchingTargetAndGpuArtifact) {
    for (auto target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        const auto blob = test::ReadMetadataFixture("compute", target);
        WireMetadataEnvelope envelope;
        ASSERT_TRUE(DecodeShaderMetadataEnvelope(blob, envelope));
        EXPECT_TRUE(ValidateWireMetadataEnvelope(blob, target, envelope.GpuArtifact));
        const auto other = target == ShaderTarget::DXIL ? ShaderTarget::SPIRV : ShaderTarget::DXIL;
        EXPECT_FALSE(ValidateWireMetadataEnvelope(blob, other, envelope.GpuArtifact));
        EXPECT_FALSE(DecodeShaderArtifact(blob, {other, envelope.GpuArtifact, kShaderToolchainIdentity}).Succeeded());
        envelope.GpuArtifact.Bytes.back() ^= 1;
        EXPECT_FALSE(ValidateWireMetadataEnvelope(blob, target, envelope.GpuArtifact));
        EXPECT_FALSE(DecodeShaderArtifact(blob, {target, envelope.GpuArtifact, kShaderToolchainIdentity}).Succeeded());
    }
}

TEST(ShaderMetadataWire, RejectsTruncationAndTrailingData) {
    auto blob = test::ReadMetadataFixture("nested_types", ShaderTarget::SPIRV);
    WireMetadataEnvelope envelope;
    ASSERT_TRUE(DecodeShaderMetadataEnvelope(blob, envelope));
    const ShaderArtifactDecodeOptions options{ShaderTarget::SPIRV, envelope.GpuArtifact, kShaderToolchainIdentity};
    for (uint32_t length : {0u, 7u, metadata::HeaderSize - 1, metadata::HeaderSize,
                            envelope.EntryRecords.Offset, envelope.Bytecode.Offset, envelope.TotalSize - 1}) {
        SCOPED_TRACE(length);
        ExpectRejected(std::span{blob}.first(length), options);
    }
    blob.push_back(byte{});
    ExpectRejected(blob, options);
}

TEST(ShaderMetadataWire, RejectsUnsupportedSchemasEvenWithValidReflectionDigest) {
    auto blob = test::ReadMetadataFixture("compute", ShaderTarget::DXIL);
    WireMetadataEnvelope envelope;
    ASSERT_TRUE(DecodeShaderMetadataEnvelope(blob, envelope));
    for (uint16_t schema : {uint16_t{10}, uint16_t{11}, uint16_t{kShaderMetadataSchemaVersion + 1}}) {
        SCOPED_TRACE(schema);
        std::memcpy(blob.data() + 4, &schema, sizeof(schema));
        test::UpdateReflectionDigest(blob, envelope.Bytecode.Offset);
        ExpectRejected(blob, {ShaderTarget::DXIL, envelope.GpuArtifact, kShaderToolchainIdentity});
    }
}

TEST(ShaderMetadataWire, RejectsInvalidHeaderAndSectionDirectory) {
    const auto source = test::ReadMetadataFixture("layout_constants", ShaderTarget::SPIRV);
    WireMetadataEnvelope envelope;
    ASSERT_TRUE(DecodeShaderMetadataEnvelope(source, envelope));
    const auto reject = [&](uint32_t offset, uint32_t word) {
        SCOPED_TRACE(offset);
        auto blob = source;
        std::memcpy(blob.data() + offset, &word, sizeof(word));
        test::UpdateReflectionDigest(blob, envelope.Bytecode.Offset);
        ExpectRejected(blob, {ShaderTarget::SPIRV, envelope.GpuArtifact, kShaderToolchainIdentity});
    };
    const auto directory = [](metadata::Section id) {
        return metadata::HeaderSize + metadata::DirectoryStride * static_cast<uint32_t>(id);
    };
    reject(0, kShaderDiscoveryWireMagic);
    reject(8, envelope.TotalSize - 1);
    reject(16, 0);
    reject(20, metadata::FullReflection);
    reject(120, 1);
    reject(directory(metadata::Section::Module) + 4, 0);
    reject(directory(metadata::Section::Type) + 4, envelope.BindingRecords.Offset);
    reject(directory(metadata::Section::Binding) + 8, sizeof(metadata::Binding) - 4);
    reject(directory(metadata::Section::Bytecode) + 4, envelope.TotalSize - 1);
    reject(directory(metadata::Section::Bytecode) + 12, 0);
}

TEST(ShaderMetadataWire, DetectsCorruptReflectionAndBytecode) {
    const auto source = test::ReadMetadataFixture("nested_types", ShaderTarget::SPIRV);
    WireMetadataEnvelope envelope;
    ASSERT_TRUE(DecodeShaderMetadataEnvelope(source, envelope));
    for (uint32_t offset : {56u, 104u, envelope.TypeRecords.Offset, envelope.Bytecode.End() - 1}) {
        SCOPED_TRACE(offset);
        auto blob = source;
        blob[offset] ^= byte{1};
        ExpectRejected(blob, {ShaderTarget::SPIRV, envelope.GpuArtifact, kShaderToolchainIdentity});
    }
}

TEST(ShaderMetadataWire, AlwaysChecksSdkIdentityAndHonorsExternalExpectation) {
    for (auto target : {ShaderTarget::DXIL, ShaderTarget::SPIRV}) {
        auto blob = test::ReadMetadataFixture("compute", target);
        WireMetadataEnvelope envelope;
        ASSERT_TRUE(DecodeShaderMetadataEnvelope(blob, envelope));
        ASSERT_EQ(envelope.ToolchainIdentity, kShaderToolchainIdentity);
        const ShaderArtifactDecodeOptions options{target, envelope.GpuArtifact};
        EXPECT_TRUE(DecodeShaderArtifact(blob, options).Succeeded());
        EXPECT_FALSE(DecodeShaderArtifact(blob, {target, envelope.GpuArtifact, kShaderToolchainIdentity + 1}).Succeeded());
        blob[32] ^= byte{1};
        test::UpdateReflectionDigest(blob, envelope.Bytecode.Offset);
        ExpectRejected(blob, options);
    }
}

}  // namespace
}  // namespace radray::shader
