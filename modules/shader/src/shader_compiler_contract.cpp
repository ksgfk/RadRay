#include <radray/shader/shader_compiler_contract.h>

#include "dxc_metadata.h"

#include <radray/binary_io.h>
#include <radray/gpu/types.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <tuple>

namespace radray::shader {

std::optional<gpu::BindingKind> DecodeBindingKind(uint32_t wireCode) noexcept {
    using enum gpu::BindingKind;
    // SDK binding codes start at 1. An input attachment is a texture with a separate slot.
    constexpr array kinds{CBuffer, TypedBuffer, RWTypedBuffer, StructuredBuffer, RWStructuredBuffer,
                          RawBuffer, RWRawBuffer, Texture, RWTexture, Sampler, Texture};
    if (wireCode == 0 || wireCode > kinds.size()) return std::nullopt;
    return kinds[wireCode - 1];
}

bool DecodeShaderMetadataEnvelope(std::span<const byte> blob, WireMetadataEnvelope& output) noexcept {
    return detail::ReadDxcEnvelope(blob, output);
}

bool ValidateWireMetadataEnvelope(
    std::span<const byte> blob,
    ShaderTarget expectedTarget,
    const GpuArtifactHash& expectedGpuArtifact) noexcept {
    WireMetadataEnvelope envelope;
    return DecodeShaderMetadataEnvelope(blob, envelope) &&
           envelope.Target == static_cast<uint8_t>(expectedTarget) &&
           envelope.GpuArtifact == expectedGpuArtifact;
}

bool IsLogicalSourceName(std::string_view sourceName) noexcept {
    if (sourceName.empty() || sourceName.front() == '/' || sourceName.front() == '\\' ||
        (sourceName.size() > 1 && sourceName[1] == ':')) {
        return false;
    }
    size_t segmentStart = 0;
    while (segmentStart < sourceName.size()) {
        const size_t separator = sourceName.find('/', segmentStart);
        const size_t segmentEnd = separator == std::string_view::npos ? sourceName.size() : separator;
        const std::string_view segment = sourceName.substr(segmentStart, segmentEnd - segmentStart);
        if (segment.empty() || segment == "." || segment == ".." || segment.find('\\') != std::string_view::npos) {
            return false;
        }
        if (separator == std::string_view::npos) {
            break;
        }
        segmentStart = separator + 1;
    }
    return true;
}

namespace {

template <typename T>
bool HasAdjacentDuplicateNames(const vector<T>& values) noexcept {
    return std::adjacent_find(values.begin(), values.end(), [](const T& a, const T& b) {
        return a.Name == b.Name;
    }) != values.end();
}

template <typename T>
void SortByNameAndValue(vector<T>& values) {
    std::sort(values.begin(), values.end(), [](const T& a, const T& b) {
        return std::tie(a.Name, a.Value) < std::tie(b.Name, b.Value);
    });
}

template <typename T>
bool FitsWireList(const vector<T>& values) noexcept {
    constexpr auto limit = std::numeric_limits<uint32_t>::max();
    return values.size() <= limit && std::all_of(values.begin(), values.end(), [](const T& item) {
        return item.Name.size() <= limit && item.Value.size() <= limit;
    });
}

template <typename Request>
std::string_view CheckRequest(const Request& request) noexcept {
    if (!IsLogicalSourceName(request.SourceName)) return "SourceName must be a relative logical source path";
    if (request.SourceName.size() > std::numeric_limits<uint32_t>::max()) return "SourceName exceeds the wire length limit";
    if (request.RootSource.size() > std::numeric_limits<uint32_t>::max()) return "RootSource exceeds the wire length limit";
    if (request.Policy.Reserved != 0 || request.Policy.SpirvTargetEnv > SpirvTargetEnvironment::Vulkan1_3)
        return "unsupported compile policy";
    if (!FitsWireList(request.Defines)) return "Defines exceeds the wire length or count limit";
    if (request.Targets == ShaderTargetMask::None ||
        (static_cast<uint8_t>(request.Targets) & ~static_cast<uint8_t>(ShaderTargetMask::All)) != 0)
        return "Targets must select DXIL, SPIR-V, or both";
    return {};
}

template <typename Request>
void WriteRequestHeader(BinaryWriter& writer, const Request& request, uint32_t magic, uint16_t version) {
    writer.U32(magic);
    writer.U16(version);
    writer.String(request.SourceName);
    writer.Size32(request.RootSource.size());
    writer.Bytes(request.RootSource);
    writer.U8(static_cast<uint8_t>(request.Targets));
    const auto& policy = request.Policy;
    writer.U32(policy.ShaderModel);
    writer.U8(policy.Optimize);
    writer.U8(policy.DebugInfo);
    writer.U8(policy.AllResourcesBound);
    writer.U8(static_cast<uint8_t>(policy.Warnings));
    writer.U32(static_cast<uint32_t>(policy.SpirvTargetEnv));
    writer.U32(policy.HlslVersion);
    writer.U8(0);     // Strict reflection.
    writer.U8(0);     // Native 16-bit types are outside the RHI constant layout.
    writer.U8(0xff);  // Discover all [shader] entries.
    writer.U8(0);
    writer.String({});
}

template <typename T>
void WriteNameValueList(BinaryWriter& writer, const vector<T>& values) {
    writer.Size32(values.size());
    for (const auto& item : values) {
        writer.String(item.Name);
        writer.String(item.Value);
    }
}

// The seeds, multipliers and text terminator are part of the DXC contract digest.
class ContractHash128Builder {
public:
    void AddByte(uint8_t value) noexcept {
        _low ^= value;
        _low *= 1099511628211ull;
        _high ^= static_cast<uint64_t>(value) + 0x9e3779b97f4a7c15ull;
        _high *= 14029467366897019727ull;
    }

    void AddText(std::string_view text) noexcept {
        for (const char value : text) {
            AddByte(static_cast<uint8_t>(value));
        }
        AddByte(0xff);
    }

    ContractHash Finish() const noexcept {
        return ContractHash::FromWords(_low, _high);
    }

private:
    uint64_t _low{1469598103934665603ull};
    uint64_t _high{1099511628211ull};
};

ContractHash MakeContractHash(const ShaderContract& contract) noexcept {
    ContractHash128Builder hash;
    hash.AddText(contract.Kind == ShaderKind::Graphics ? "graphics" : "compute");
    for (const KeywordGroup& group : contract.KeywordGroups) {
        hash.AddText(group.Name);
        for (const string& value : group.Values) {
            hash.AddText(value);
        }
    }
    for (const EntryPoint& entry : contract.EntryPoints) {
        hash.AddText(entry.Name);
        hash.AddByte(static_cast<uint8_t>(entry.Stage));
    }
    return hash.Finish();
}

bool ReadOwnedString(BinaryReader& reader, string& value) {
    std::string_view text;
    if (!reader.String(text)) return false;
    value.assign(text);
    return true;
}

void AddWireDiagnostic(DiscoveryResult& result, std::string_view message) {
    AppendDiagnostic(result.Diagnostics, message);
}

bool IsValidContract(const ShaderContract& contract, ShaderContractOrigin origin) noexcept {
    const bool imported = origin == ShaderContractOrigin::SpirvImport;
    if (imported && !contract.KeywordGroups.empty()) return false;
    for (size_t index = 1; index < contract.KeywordGroups.size(); ++index) {
        if (contract.KeywordGroups[index - 1].Name >= contract.KeywordGroups[index].Name) {
            return false;
        }
    }
    for (const KeywordGroup& group : contract.KeywordGroups) {
        if (group.Name.empty() || group.Values.empty()) {
            return false;
        }
        for (size_t index = 1; index < group.Values.size(); ++index) {
            if (group.Values[index - 1] >= group.Values[index]) {
                return false;
            }
        }
    }
    if (!imported && !std::ranges::is_sorted(contract.EntryPoints, {}, &EntryPoint::Stage)) return false;
    uint32_t vertexCount = 0;
    uint32_t pixelCount = 0;
    uint32_t computeCount = 0;
    for (const EntryPoint& entry : contract.EntryPoints) {
        if (entry.Name.empty()) {
            return false;
        }
        switch (entry.Stage) {
            case ShaderStage::Vertex:
                ++vertexCount;
                break;
            case ShaderStage::Pixel:
                ++pixelCount;
                break;
            case ShaderStage::Compute:
                ++computeCount;
                break;
            default:
                return false;
        }
    }
    return (contract.Kind == ShaderKind::Compute && computeCount == 1 &&
            vertexCount == 0 && pixelCount == 0) ||
           (contract.Kind == ShaderKind::Graphics && computeCount == 0 && pixelCount <= 1 &&
            (vertexCount == 1 || (imported && vertexCount == 0 && pixelCount == 1)));
}

}  // namespace

bool HasDuplicateNames(const vector<Define>& values) noexcept { return HasAdjacentDuplicateNames(values); }
bool HasDuplicateNames(const vector<KeywordAssignment>& values) noexcept { return HasAdjacentDuplicateNames(values); }

DiagnosticResult<CompileVariantRequest> CanonicalizeCompileVariantRequest(const CompileVariantRequest& request) {
    if (const auto error = CheckRequest(request); !error.empty()) return {std::nullopt, string{error}};
    if (!FitsWireList(request.Assignments)) return {std::nullopt, "Assignments exceeds the wire length or count limit"};
    CompileVariantRequest canonical = request;
    SortByNameAndValue(canonical.Defines);
    SortByNameAndValue(canonical.Assignments);
    if (HasDuplicateNames(canonical.Defines)) return {std::nullopt, "Defines contains duplicate names"};
    if (HasDuplicateNames(canonical.Assignments)) return {std::nullopt, "Assignments contains duplicate keyword group names"};
    return {std::move(canonical), {}};
}

DiagnosticResult<vector<byte>> EncodeCanonicalCompileVariantRequest(const CompileVariantRequest& request) {
    const auto canonical = CanonicalizeCompileVariantRequest(request);
    if (!canonical.Succeeded()) return {std::nullopt, canonical.Diagnostics};
    const auto& value = *canonical.Value;
    BinaryWriter writer;
    WriteRequestHeader(writer, value, kShaderWireMagic, kShaderWireSchemaVersion);
    writer.Bytes(std::as_bytes(std::span{value.ExpectedContract.Bytes}));
    WriteNameValueList(writer, value.Defines);
    WriteNameValueList(writer, value.Assignments);
    return {std::move(writer).TakeData(), {}};
}

DiagnosticResult<vector<byte>> EncodeSpirvImportRequest(const SpirvImportRequest& request) {
    if (request.Stages.empty() || request.Stages.size() > 2 || request.VertexSemantics.size() > 4096)
        return {std::nullopt, "invalid SPIR-V stage or semantic count"};
    if (request.SpirvTargetEnv > SpirvTargetEnvironment::Vulkan1_3)
        return {std::nullopt, "invalid SPIR-V target environment"};
    BinaryWriter writer;
    writer.U32(0x56505352u);
    writer.U16(2);
    writer.U16(0);
    writer.U32(static_cast<uint32_t>(request.SpirvTargetEnv));
    writer.Size32(request.Stages.size());
    writer.Size32(request.VertexSemantics.size());
    for (const auto& mapping : request.VertexSemantics) {
        if (mapping.Semantic.empty() || mapping.Semantic.size() > std::numeric_limits<uint32_t>::max()) return {std::nullopt, "invalid vertex semantic"};
        writer.U32(mapping.Location);
        writer.U32(mapping.SemanticIndex);
        writer.String(mapping.Semantic);
    }
    uint32_t stages = 0;
    for (const auto& stage : request.Stages) {
        if (stage.Stage > ShaderStage::Compute) return {std::nullopt, "unsupported SPIR-V stage"};
        const auto bit = 1u << static_cast<uint8_t>(stage.Stage);
        if ((stages & bit) || (stage.Stage == ShaderStage::Compute && request.Stages.size() != 1))
            return {std::nullopt, "ambiguous SPIR-V stage selection"};
        stages |= bit;
        if (stage.Bytecode.empty() || stage.Bytecode.size() > std::numeric_limits<uint32_t>::max() || stage.EntryPoint.size() > std::numeric_limits<uint32_t>::max())
            return {std::nullopt, "invalid SPIR-V stage input"};
        writer.U8(static_cast<uint8_t>(stage.Stage));
        writer.String(stage.EntryPoint);
        writer.Size32(stage.Bytecode.size());
        writer.Bytes(stage.Bytecode);
    }
    return {std::move(writer).TakeData(), {}};
}

DiagnosticResult<vector<byte>> EncodeSourceContractRequest(const SourceContractRequest& request) {
    if (const auto error = CheckRequest(request); !error.empty()) return {std::nullopt, string{error}};
    if (request.RootSource.empty()) return {std::nullopt, "RootSource must not be empty"};
    auto defines = request.Defines;
    SortByNameAndValue(defines);
    if (HasDuplicateNames(defines)) return {std::nullopt, "Defines contains duplicate names"};
    BinaryWriter writer;
    WriteRequestHeader(writer, request, kShaderDiscoveryWireMagic, kShaderDiscoveryWireSchemaVersion);
    WriteNameValueList(writer, defines);
    return {std::move(writer).TakeData(), {}};
}

DiscoveryResult DecodeWireShaderContract(std::span<const byte> blob, ShaderContractOrigin origin) {
    DiscoveryResult result;
    ShaderContract contract;
    BinaryReader reader{blob};
    uint32_t magic = 0;
    uint16_t schema = 0;
    uint8_t kind = 0;
    uint8_t reserved = 0;
    uint16_t reserved2 = 0;
    uint32_t groupCount = 0;
    if (!reader.U32(magic) || !reader.U16(schema) || !reader.U8(kind) ||
        !reader.U8(reserved) || !reader.U16(reserved2) || !reader.U32(groupCount) ||
        magic != kShaderContractWireMagic ||
        schema != kShaderContractWireSchemaVersion || reserved != 0 || reserved2 != 0 ||
        groupCount > 1024) {
        AddWireDiagnostic(result, "contract blob header is invalid");
        return result;
    }
    if (kind > static_cast<uint8_t>(ShaderKind::Compute)) {
        AddWireDiagnostic(result, "contract blob kind is invalid");
        return result;
    }
    contract.Kind = static_cast<ShaderKind>(kind);
    for (uint32_t groupIndex = 0; groupIndex < groupCount; ++groupIndex) {
        KeywordGroup group;
        uint32_t valueCount = 0;
        if (!ReadOwnedString(reader, group.Name) || !reader.U32(valueCount) || valueCount == 0 ||
            valueCount > 1024) {
            AddWireDiagnostic(result, "contract blob keyword group is invalid");
            return result;
        }
        group.Values.reserve(valueCount);
        for (uint32_t valueIndex = 0; valueIndex < valueCount; ++valueIndex) {
            string value;
            if (!ReadOwnedString(reader, value) || value.empty()) {
                AddWireDiagnostic(result, "contract blob keyword value is invalid");
                return result;
            }
            group.Values.push_back(std::move(value));
        }
        contract.KeywordGroups.push_back(std::move(group));
    }

    uint32_t entryCount = 0;
    if (!reader.U32(entryCount) || entryCount == 0 || entryCount > 16) {
        AddWireDiagnostic(result, "contract blob entry list is invalid");
        return result;
    }
    contract.EntryPoints.reserve(entryCount);
    for (uint32_t entryIndex = 0; entryIndex < entryCount; ++entryIndex) {
        EntryPoint entry;
        uint8_t stage = 0;
        uint8_t entryReserved = 0;
        uint16_t entryReserved2 = 0;
        if (!ReadOwnedString(reader, entry.Name) || !reader.U8(stage) || !reader.U8(entryReserved) ||
            !reader.U16(entryReserved2) || entryReserved != 0 || entryReserved2 != 0 ||
            stage > static_cast<uint8_t>(ShaderStage::Compute)) {
            AddWireDiagnostic(result, "contract blob entry is invalid");
            return result;
        }
        entry.Stage = static_cast<ShaderStage>(stage);
        contract.EntryPoints.push_back(std::move(entry));
    }

    ContractHash encodedHash{};
    std::span<const byte> hashBytes;
    if (!reader.Bytes(encodedHash.Bytes.size(), hashBytes) || !reader.AtEnd() || !IsValidContract(contract, origin)) {
        AddWireDiagnostic(result, "contract blob canonical hash or topology is invalid");
        return result;
    }
    std::memcpy(encodedHash.Bytes.data(), hashBytes.data(), hashBytes.size());
    if (MakeContractHash(contract) != encodedHash) {
        AddWireDiagnostic(result, "contract blob canonical hash or topology is invalid");
        return result;
    }
    contract.Hash = encodedHash;
    result.Value = std::move(contract);
    return result;
}

}  // namespace radray::shader
