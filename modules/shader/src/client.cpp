#include <radray/shader/client.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <system_error>
#include <utility>

#include <radray/binary_io.h>
#include <radray/file.h>
#include <radray/logger.h>
#include <radray/platform.h>
#include <radray/shader/diagnostic_result.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include "dxc_compiler.h"
#else
#include "worker_process.h"
#endif
#include "worker_protocol.h"
#include "dxc_metadata.h"

namespace radray::shader {
namespace {
template <typename T>
shader::DiagnosticResult<T> WithSourceContext(
    shader::DiagnosticResult<T> result, std::string_view sourceName, std::string_view operation) {
    if (!result.Diagnostics.empty()) {
        result.Diagnostics = radray::format("{} '{}':\n{}", operation, sourceName, result.Diagnostics);
    }
    return result;
}

string ReadLane(BinaryReader& reader, CompileTargetLane& lane, const ContractHash& contract, ShaderContractOrigin origin) {
    uint8_t target;
    std::span<const byte> bytecode, metadata;
    if (!reader.U8(target) || target > 1 || !reader.SizedBytes(bytecode) || !reader.SizedBytes(metadata))
        return "truncated shader compiler target lane";
    lane.Target = static_cast<ShaderTarget>(target);
    return detail::ReadDxcLane(metadata, bytecode, contract, origin, lane);
}

CompileVariantResult DecodeLanes(DiagnosticResult<vector<byte>> response, ShaderTargetMask targets,
                                 ShaderContractOrigin origin, const ContractHash& expected = {}) {
    if (!response.Value) return {std::nullopt, std::move(response.Diagnostics)};
    BinaryReader reader{*response.Value};
    std::span<const byte> contract;
    if (!reader.SizedBytes(contract)) return {std::nullopt, "truncated shader compiler response"};
    auto discovery = DecodeWireShaderContract(contract, origin);
    if (!discovery.Value) return {std::nullopt, std::move(discovery.Diagnostics)};
    if (expected != ContractHash{} && discovery.Value->Hash != expected)
        return {std::nullopt, "shader compiler returned an unexpected contract"};
    vector<CompileTargetLane> lanes;
    uint8_t mask{};
    while (!reader.AtEnd()) {
        auto& lane = lanes.emplace_back();
        if (auto error = ReadLane(reader, lane, discovery.Value->Hash, origin); !error.empty()) return {std::nullopt, std::move(error)};
        if (mask & ToTargetMask(lane.Target)) return {std::nullopt, "duplicate shader compiler target lane"};
        if (origin == ShaderContractOrigin::Source) std::ranges::sort(lane.Stages, {}, &CompileStageArtifact::Stage);
        if (!std::ranges::equal(lane.Stages, discovery.Value->EntryPoints, [](const auto& output, const auto& entry) {
                return output.Stage == entry.Stage && output.EntryPoint == entry.Name;
            })) return {std::nullopt, "shader compiler stages differ from the returned contract"};
        mask |= ToTargetMask(lane.Target);
    }
    if (!mask || mask != static_cast<uint8_t>(targets)) return {std::nullopt, "missing shader compiler target lane"};
    return {std::move(lanes), std::move(response.Diagnostics)};
}

}  // namespace

struct Client::Backend {
#ifdef RADRAY_PLATFORM_WINDOWS
    explicit Backend(std::string_view library);
    DxcCompiler Compiler;
#else
    unique_ptr<WorkerProcess> Worker;
#endif
};

#ifdef RADRAY_PLATFORM_WINDOWS
Client::Backend::Backend(std::string_view library) : Compiler(library) {}
#endif

Client::Client(std::string_view name) {
    if (name.empty()) return;
    if (auto path = Utf8ToPath(name)) {
        Initialize(ClientOptions{.CompilerLibraryPath = std::move(*path)});
    }
}

Client::Client(const ClientOptions& options) {
    Initialize(options);
}

void Client::Initialize(const ClientOptions& options) {
#ifdef RADRAY_PLATFORM_WINDOWS
    auto library = options.CompilerLibraryPath;
    if (library.empty()) {
        library = "dxcompiler";
        const auto directory = GetCurrentModuleDirectory();
        if (!directory.empty()) {
            auto adjacent = directory / L"dxcompiler.dll";
            std::error_code error;
            if (std::filesystem::is_regular_file(adjacent, error)) library = std::move(adjacent);
        }
    }
    const auto name = PathToUtf8(library);
    if (!name) return;
    auto backend = std::make_unique<Backend>(*name);
    _toolchainIdentity = backend->Compiler.GetToolchainIdentity();
    if (_toolchainIdentity) _backend = std::move(backend);
#else
    const auto worker = options.WorkerExecutablePath.empty() ?
                            GetCurrentModuleDirectory() / "radray_shader_worker" :
                            options.WorkerExecutablePath;
    if (!PathToUtf8(worker) || !PathToUtf8(options.CompilerLibraryPath)) return;
    auto process = WorkerProcess::Start(worker, options.CompilerLibraryPath);
    vector<byte> reply;
    if (!process || !process->Exchange(ipc::QueryAbi, {}, reply)) return;
    BinaryReader reader{reply};
    uint32_t abi, schema, major, minor;
    std::span<const byte> identity;
    if (!reader.U32(abi) || abi != kShaderCompilerAbiVersion || !reader.U32(schema) || schema != kShaderMetadataSchemaVersion ||
        !reader.U32(major) || major != 1 || !reader.U32(minor) || minor != 10 || !reader.Bytes(16, identity) || !reader.AtEnd()) return;
    if (std::ranges::all_of(identity, [](byte value) { return value == byte{}; })) return;
    _toolchainIdentity.emplace();
    std::memcpy(_toolchainIdentity->Bytes.data(), identity.data(), identity.size());
    _backend = std::make_unique<Backend>(std::move(process));
#endif
}

Client::~Client() noexcept = default;

bool Client::IsAvailable() const noexcept {
    std::lock_guard lock{_mutex};
    return _backend != nullptr;
}

std::optional<Hash128> Client::GetToolchainIdentity() const noexcept {
    std::lock_guard lock{_mutex};
    return _backend ? _toolchainIdentity : std::nullopt;
}

DiagnosticResult<vector<byte>> Client::Exchange(uint32_t op, std::span<const byte> request,
                                                std::span<const std::filesystem::path> paths) const {
    BinaryWriter payload;
    if (request.size() > ipc::MaxFrameBytes || paths.size() > std::numeric_limits<uint32_t>::max()) return {std::nullopt, "shader compiler request too large"};
    payload.SizedBytes(request);
    payload.Size32(paths.size());
    for (auto& path : paths) {
        const auto text = PathToUtf8(path);
        if (!text || text->size() > ipc::MaxFrameBytes) return {std::nullopt, "invalid UTF-8 include path"};
        payload.String(*text);
    }
    if (payload.GetSize() > ipc::MaxFrameBytes) return {std::nullopt, "shader compiler request too large"};
    vector<byte> reply;
    std::lock_guard lock{_mutex};
    if (!_backend) return {std::nullopt, "shader compiler is unavailable"};
#ifdef RADRAY_PLATFORM_WINDOWS
    reply = _backend->Compiler.Dispatch(op, payload.GetData()).TakeData();
    if (reply.size() > ipc::MaxFrameBytes) return {std::nullopt, "shader compiler response too large"};
#else
    if (!_backend->Worker->Exchange(op, payload.GetData(), reply)) {
        _backend.reset();
        return {std::nullopt, "shader compiler worker disconnected during request"};
    }
#endif
    BinaryReader reader{reply};
    uint32_t status;
    std::string_view message;
    if (!reader.U32(status) || !reader.String(message)) return {std::nullopt, "invalid shader compiler response"};
    if (status) return {std::nullopt, message.empty() ? string{"compiler rejected request"} : string{message}};
    std::span<const byte> data;
    reader.Bytes(reader.Remaining(), data);
    return {vector<byte>(data.begin(), data.end()), string{message}};
}
DiscoveryResult Client::DiscoverSourceContract(
    std::string_view sourceName,
    std::span<const byte> source,
    shader::ShaderTarget target,
    std::span<const std::filesystem::path> includePaths) const {
    shader::SourceContractRequest discoveryRequest;
    discoveryRequest.SourceName = string{sourceName};
    discoveryRequest.RootSource.assign(source.begin(), source.end());
    discoveryRequest.Targets = static_cast<shader::ShaderTargetMask>(shader::ToTargetMask(target));
    return DiscoverSourceContract(discoveryRequest, includePaths);
}

DiscoveryResult Client::DiscoverSourceContract(
    const shader::SourceContractRequest& request,
    std::span<const std::filesystem::path> includePaths) const {
    const auto encoded = EncodeSourceContractRequest(request);
    DiscoveryResult result;
    if (!encoded.Value) {
        result.Diagnostics = encoded.Diagnostics;
    } else {
        auto response = Exchange(ipc::DiscoverContract, *encoded.Value, includePaths);
        if (response.Value) {
            BinaryReader reader{*response.Value};
            std::span<const byte> contract;
            if (reader.SizedBytes(contract) && reader.AtEnd())
                result = DecodeWireShaderContract(contract);
            else
                result.Diagnostics = "invalid discovery response";
        }
        AppendDiagnostic(result.Diagnostics, response.Diagnostics);
    }
    return WithSourceContext(std::move(result), request.SourceName, "discover");
}

CompileVariantResult Client::CompileVariant(const CompileVariantRequest& request, std::span<const std::filesystem::path> paths) const {
    const auto encoded = EncodeCanonicalCompileVariantRequest(request);
    CompileVariantResult result;
    if (!encoded.Value)
        result.Diagnostics = encoded.Diagnostics;
    else if (request.RootSource.empty())
        result.Diagnostics = "RootSource must not be empty";
    else
        result = DecodeLanes(Exchange(ipc::CompileVariant, *encoded.Value, paths), request.Targets, ShaderContractOrigin::Source, request.ExpectedContract);
    return WithSourceContext(std::move(result), request.SourceName, "compile");
}

DiagnosticResult<CompileTargetLane> Client::ImportSpirv(const SpirvImportRequest& request) const {
    auto encoded = EncodeSpirvImportRequest(request);
    if (!encoded.Value) return {std::nullopt, std::move(encoded.Diagnostics)};
    auto lanes = DecodeLanes(Exchange(ipc::ImportSpirv, *encoded.Value, {}), ShaderTargetMask::SPIRV, ShaderContractOrigin::SpirvImport);
    if (!lanes.Value) return {std::nullopt, std::move(lanes.Diagnostics)};
    auto& lane = lanes.Value->front();
    if (!std::ranges::equal(lane.Stages, request.Stages, [](const auto& output, const auto& input) {
            return output.Stage == input.Stage && (input.EntryPoint.empty() || output.EntryPoint == input.EntryPoint) &&
                   std::ranges::equal(output.Bytecode, input.Bytecode);
        })) return {std::nullopt, "SPIR-V import did not preserve the requested modules"};
    return {std::move(lane), std::move(lanes.Diagnostics)};
}
}  // namespace radray::shader
