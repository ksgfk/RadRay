#pragma once

#include <span>

#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

namespace radray::shader::detail {

// The SDK types stay private. All ranges in the projection refer to the original,
// immutable lane (including its complete reflection and bytecode pools).
struct ArtifactRecords {
    WireMetadataEnvelope& Envelope;
    vector<ShaderArtifactEntryRecord>& Entries;
    vector<ShaderArtifactBindingRecord>& Bindings;
    vector<ShaderArtifactTypeRecord>& Types;
    vector<ShaderArtifactRootConstantRecord>& RootConstants;
    vector<ShaderArtifactVertexInputRecord>& VertexInputs;
    vector<ShaderArtifactSamplerRecord>& Samplers;
};

bool ReadDxcEnvelope(std::span<const byte> blob, WireMetadataEnvelope& output) noexcept;
string ReadDxcArtifact(std::span<const byte> blob, ArtifactRecords records);
string ReadDxcLane(std::span<const byte> blob, std::span<const byte> bytecode,
                   const ContractHash& contract, ShaderContractOrigin origin, CompileTargetLane& lane);

}  // namespace radray::shader::detail
