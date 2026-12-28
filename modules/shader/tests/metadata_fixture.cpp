#include "metadata_fixture.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <utility>

#include <gtest/gtest.h>
#include <radray/file.h>
#include <radray/hash.h>
#include <radray/platform.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <objidl.h>                // IWYU pragma: keep
#endif
#include <dxc/radray_metadata.h>

namespace radray::shader::test {
namespace {

static_assert(std::endian::native == std::endian::little);

uint32_t Directory(metadata::Section section) {
    return metadata::HeaderSize + static_cast<uint32_t>(section) * metadata::DirectoryStride;
}

uint32_t Word(std::span<const byte> bytes, uint32_t offset) {
    uint32_t value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

void SetWord(std::span<byte> bytes, uint32_t offset, uint32_t value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

}  // namespace

vector<byte> ReadMetadataFixture(std::string_view name, ShaderTarget target) {
    const auto path = std::filesystem::path{RADRAY_TEST_SHADER_DIR} / "shader_artifacts" /
                      (string{name} + (target == ShaderTarget::DXIL ? ".dxil.bin" : ".spirv.bin"));
    auto bytes = ReadBinaryFile(path);
    EXPECT_TRUE(bytes) << path.string();
    return std::move(bytes).value_or(vector<byte>{});
}

void UpdateReflectionDigest(std::span<byte> blob, uint32_t bytecodeOffset) {
    // Reader::VerifyDigests hashes the reflection region with its own digest zeroed.
    constexpr uint64_t salt = 0x5245464c;
    uint64_t low = 1469598103934665603ull ^ salt;
    uint64_t high = 1099511628211ull + salt;
    std::fill_n(blob.begin() + 104, 16, byte{});
    for (auto value : blob.first(bytecodeOffset)) {
        const auto v = std::to_integer<uint8_t>(value);
        low = (low ^ v) * 1099511628211ull;
        high = (high ^ (v + 0x9e3779b97f4a7c15ull)) * 14029467366897019727ull;
    }
    const auto digest = Hash128::FromWords(low, high);
    std::memcpy(blob.data() + 104, digest.Bytes.data(), digest.Bytes.size());
}

MetadataFixture::MetadataFixture(vector<byte> bytes) : _bytes(std::move(bytes)) {
    if (!DecodeShaderMetadataEnvelope(_bytes, _envelope)) {
        ADD_FAILURE() << "invalid metadata fixture";
        _bytes.clear();
    }
}

MetadataFixture::MetadataFixture(std::string_view name, ShaderTarget target)
    : MetadataFixture(ReadMetadataFixture(name, target)) {
    EXPECT_EQ(_envelope.Target, static_cast<uint8_t>(target));
}

std::string_view MetadataFixture::Name(metadata::Range range) const {
    const auto pool = Table(metadata::Section::Bytes);
    return {reinterpret_cast<const char*>(pool.data() + range.Offset), range.Size};
}

ShaderArtifactDecodeOptions MetadataFixture::Options() const noexcept {
    return {static_cast<ShaderTarget>(_envelope.Target), _envelope.GpuArtifact, kShaderToolchainIdentity};
}

std::span<const byte> MetadataFixture::Table(metadata::Section section) const {
    if (_bytes.empty()) return {};
    const auto dir = Directory(section);
    return std::span{_bytes}.subspan(Word(_bytes, dir + 4), Word(_bytes, dir + 8) * Word(_bytes, dir + 12));
}

void MetadataFixture::ReplaceTable(vector<byte>& bytes, metadata::Section section, std::span<const byte> data) {
    const auto dir = Directory(section);
    const auto offset = Word(bytes, dir + 4);
    const auto stride = Word(bytes, dir + 8);
    const auto oldSize = Word(bytes, dir + 12) * stride;
    const auto size = static_cast<uint32_t>(data.size());
    if (size != oldSize) {
        bytes.erase(bytes.begin() + offset, bytes.begin() + offset + oldSize);
        bytes.insert(bytes.begin() + offset, size, byte{});
        SetWord(bytes, 8, static_cast<uint32_t>(bytes.size()));
        SetWord(bytes, dir + 12, size / stride);
        for (auto next = dir + metadata::DirectoryStride; next < Directory(metadata::Section::Count); next += metadata::DirectoryStride)
            SetWord(bytes, next + 4, Word(bytes, next + 4) - oldSize + size);
    }
    std::ranges::copy(data, bytes.begin() + offset);
}

}  // namespace radray::shader::test
