#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

#include <dxc/radray_records.h>
#include <radray/shader/diagnostic_result.h>
#include <radray/shader/shader_artifact.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

namespace radray::shader::test {

vector<byte> ReadMetadataFixture(std::string_view name, ShaderTarget target);
void UpdateReflectionDigest(std::span<byte> blob, uint32_t bytecodeOffset);

// Edit tables in a validated compiler fixture. Keep the original identity and
// bytecode so semantic tests can get past the SDK's integrity checks.
class MetadataFixture {
public:
    explicit MetadataFixture(vector<byte> bytes);
    MetadataFixture(std::string_view name, ShaderTarget target);

    std::string_view Name(metadata::Range range) const;
    ShaderArtifactDecodeOptions Options() const noexcept;

    template <typename T>
    vector<T> Records() const {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto bytes = Table(T::Table);
        if (bytes.size() % sizeof(T) != 0) return {};
        vector<T> records(bytes.size() / sizeof(T));
        if (!bytes.empty()) std::memcpy(records.data(), bytes.data(), bytes.size());
        return records;
    }

    template <typename... T>
    vector<byte> Encode(const vector<T>&... tables) const {
        if (_bytes.empty()) return {};
        auto bytes = _bytes;
        (ReplaceTable(bytes, T::Table, std::as_bytes(std::span{tables})), ...);
        UpdateReflectionDigest(bytes, static_cast<uint32_t>(bytes.size()) - _envelope.Bytecode.Size);
        return bytes;
    }

    template <typename... T>
    DiagnosticResult<ShaderArtifactView> Decode(const vector<T>&... tables) const {
        if constexpr (sizeof...(T) == 0) return DecodeShaderArtifact(_bytes, Options());
        return DecodeShaderArtifact(Encode(tables...), Options());
    }

private:
    std::span<const byte> Table(metadata::Section section) const;
    static void ReplaceTable(vector<byte>& bytes, metadata::Section section, std::span<const byte> data);

    vector<byte> _bytes;
    WireMetadataEnvelope _envelope;
};

}  // namespace radray::shader::test
