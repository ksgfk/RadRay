#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <radray/binary_io.h>
#include <radray/dynamic_library.h>
#include <radray/hash.h>
#include <radray/nullable.h>

namespace radray::shader {

struct IRadRayDxcCompiler;

class DxcCompiler {
public:
    explicit DxcCompiler(std::string_view library);
    ~DxcCompiler() noexcept;
    DxcCompiler(const DxcCompiler&) = delete;
    DxcCompiler& operator=(const DxcCompiler&) = delete;

    std::optional<Hash128> GetToolchainIdentity() const noexcept;
    uint32_t GetMetadataSchema() const noexcept;
    BinaryWriter Dispatch(uint32_t operation, std::span<const byte> payload) const;

private:
    DynamicLibrary _library;
    Nullable<IRadRayDxcCompiler*> _compiler{};
    std::optional<Hash128> _identity;
    uint32_t _schema{};
};

}  // namespace radray::shader
