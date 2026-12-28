#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>

#include <radray/shader/diagnostic_result.h>
#include <radray/types.h>
#include <radray/shader/shader_artifact.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/shader/client.h>

namespace radray::shader::test {

inline constexpr uint32_t kVertexBit = 1u << static_cast<uint8_t>(shader::ShaderStage::Vertex);
inline constexpr uint32_t kPixelBit = 1u << static_cast<uint8_t>(shader::ShaderStage::Pixel);
inline constexpr uint32_t kComputeBit = 1u << static_cast<uint8_t>(shader::ShaderStage::Compute);

vector<byte> ToBytes(std::string_view text);

std::filesystem::path ProjectPath(std::string_view relative);

vector<byte> ReadProjectFile(std::string_view relative);

vector<std::filesystem::path> ShaderlibIncludePaths();

struct VariantInput {
    std::string_view SourceName;
    vector<byte> Source;
    shader::ShaderTargetMask Targets{shader::ShaderTargetMask::All};
    vector<shader::Define> Defines{};
    vector<shader::KeywordAssignment> Assignments{};
    shader::CompilePolicy Policy{};
};

// Compile only after successful discovery and forward its diagnostics on failure.
shader::CompileVariantResult DiscoverAndCompile(
    const Client& client,
    const VariantInput& input,
    std::span<const std::filesystem::path> includePaths);

shader::CompileVariantResult DiscoverAndCompile(const Client& client, const VariantInput& input);

// Decodes one lane of a compile result with the shader module decoder, trusting the lane's own GPU
// artifact hash.
shader::DiagnosticResult<shader::ShaderArtifactView> DecodeLane(
    const shader::CompileVariantResult& result,
    shader::ShaderTarget target);

std::string_view NameOf(const shader::ShaderArtifactView& artifact, shader::WireBlobRange range);

std::optional<uint32_t> FindType(const shader::ShaderArtifactView& artifact, uint32_t parent, std::string_view name);

}  // namespace radray::shader::test
