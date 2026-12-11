#pragma once

#include <filesystem>
#include <optional>
#include <mutex>
#include <span>
#include <string_view>

#include <radray/hash.h>
#include <radray/types.h>
#include <radray/shader/shader_compiler_contract.h>

namespace radray::shader {

struct ClientOptions {
    // Worker program for out-of-process compilation on non-Windows platforms.
    std::filesystem::path WorkerExecutablePath{};
    std::filesystem::path CompilerLibraryPath{};
};

class Client {
public:
    explicit Client(const ClientOptions& options = {});
    explicit Client(std::string_view compilerLibraryName);
    ~Client() noexcept;

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    bool IsAvailable() const noexcept;
    bool SupportsInputAttachments() const noexcept;

    // Identity of the loaded compiler toolchain, validated once at construction. A cache keys compiled
    // artifacts on it, so it has to be observable before anything is compiled.
    std::optional<radray::Hash128> GetToolchainIdentity() const noexcept;

    DiscoveryResult DiscoverSourceContract(
        std::string_view sourceName,
        std::span<const byte> source,
        shader::ShaderTarget target,
        std::span<const std::filesystem::path> includePaths) const;

    DiscoveryResult DiscoverSourceContract(
        const shader::SourceContractRequest& request,
        std::span<const std::filesystem::path> includePaths) const;

    shader::CompileVariantResult CompileVariant(
        const shader::CompileVariantRequest& request,
        std::span<const std::filesystem::path> includePaths) const;

    DiagnosticResult<CompileTargetLane> ImportSpirv(const SpirvImportRequest& request) const;

private:
    struct Backend;
    void Initialize(const ClientOptions& options);

    DiagnosticResult<vector<byte>> Exchange(uint32_t op, std::span<const byte> request,
                                            std::span<const std::filesystem::path> includePaths) const;
    uint32_t _schema{};
    mutable std::mutex _mutex;
    mutable unique_ptr<Backend> _backend;
    std::optional<radray::Hash128> _toolchainIdentity;
};

}  // namespace radray::shader
