#include "compiler_test_utils.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string_view>

#include <radray/shader/client.h>
#include <radray/shader/diagnostic_result.h>
#include <radray/shader/shader_artifact.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

namespace radray::shader::test {

vector<byte> ToBytes(std::string_view text) {
    const auto* data = reinterpret_cast<const byte*>(text.data());
    return {data, data + text.size()};
}

std::filesystem::path ProjectPath(std::string_view relative) {
    return std::filesystem::path{RADRAY_PROJECT_DIR} / relative;
}

vector<byte> ReadProjectFile(std::string_view relative) {
    std::ifstream file(ProjectPath(relative), std::ios::binary | std::ios::ate);
    if (!file) {
        return {};
    }
    vector<byte> bytes(static_cast<size_t>(file.tellg()));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

vector<std::filesystem::path> ShaderlibIncludePaths() {
    return {ProjectPath("shaderlib")};
}

shader::CompileVariantResult DiscoverAndCompile(
    const Client& client,
    const VariantInput& input,
    std::span<const std::filesystem::path> includePaths) {
    const DiscoveryResult discovery = client.DiscoverSourceContract(
        shader::SourceContractRequest{
            .SourceName = string{input.SourceName},
            .RootSource = input.Source,
            .Defines = input.Defines,
            .Targets = input.Targets,
            .Policy = input.Policy},
        includePaths);
    if (!discovery.Succeeded()) {
        return {std::nullopt, discovery.Diagnostics};
    }
    return client.CompileVariant(
        shader::CompileVariantRequest{
            .SourceName = string{input.SourceName},
            .RootSource = input.Source,
            .Defines = input.Defines,
            .Assignments = input.Assignments,
            .Targets = input.Targets,
            .Policy = input.Policy,
            .ExpectedContract = discovery.Value->Hash},
        includePaths);
}

shader::CompileVariantResult DiscoverAndCompile(const Client& client, const VariantInput& input) {
    return DiscoverAndCompile(client, input, ShaderlibIncludePaths());
}

shader::DiagnosticResult<shader::ShaderArtifactView> DecodeLane(
    const shader::CompileVariantResult& result,
    shader::ShaderTarget target) {
    if (!result.Succeeded()) {
        return {std::nullopt, result.Diagnostics};
    }
    for (const shader::CompileTargetLane& lane : *result.Value) {
        if (lane.Target != target) {
            continue;
        }
        return shader::DecodeShaderArtifact(lane.Metadata, {target, lane.Envelope.GpuArtifact, kShaderToolchainIdentity});
    }
    return {std::nullopt, "compile result has no lane for the requested target"};
}

std::string_view NameOf(const shader::ShaderArtifactView& artifact, shader::WireBlobRange range) {
    return artifact.GetName(range).value_or(std::string_view{});
}

std::optional<uint32_t> FindType(const shader::ShaderArtifactView& artifact, uint32_t parent, std::string_view name) {
    const auto types = artifact.Types();
    for (uint32_t index = 0; index < types.size(); ++index) {
        if (types[index].ParentIndex == parent && NameOf(artifact, types[index].Name) == name) {
            return index;
        }
    }
    return std::nullopt;
}

}  // namespace radray::shader::test
