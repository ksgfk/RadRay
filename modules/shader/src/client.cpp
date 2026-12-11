#include <radray/shader/client.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <system_error>
#include <utility>

#include <radray/binary_io.h>
#include <radray/file.h>
#include <radray/logger.h>
#include <radray/platform.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include "dxc_compiler.h"
#else
#include "worker_process.h"
#endif
#include "worker_protocol.h"
#include "record_validation.h"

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

bool ReadLane(BinaryReader& reader, CompileTargetLane& lane) {
    uint8_t target;
    std::span<const byte> bytecode, metadata;
    if (!reader.U8(target) || target > 1 || !reader.SizedBytes(bytecode) || !reader.SizedBytes(metadata) ||
        metadata.size() < sizeof(WireMetadataEnvelope)) return false;
    lane.Target = static_cast<ShaderTarget>(target);
    WireMetadataEnvelope env{};
    if (!DecodeShaderMetadataEnvelope(metadata.first(sizeof(env)), env) || env.Target != target ||
        !ValidateWireMetadataEnvelope(metadata, lane.Target, env.GpuArtifact) || env.Bytecode.Size != bytecode.size() ||
        !std::ranges::equal(bytecode, metadata.subspan(env.Bytecode.Offset, env.Bytecode.Size))) return false;
    const auto entrySize = GetShaderMetadataRecordSize(ShaderArtifactEntryRecord{});
    if (!env.EntryRecords.Size || env.EntryRecords.Size % entrySize) return false;
    for (size_t off = 0; off < env.EntryRecords.Size; off += entrySize) {
        ShaderArtifactEntryRecord record{};
        if (!DecodeShaderMetadataRecord(metadata.subspan(env.EntryRecords.Offset + off, entrySize), record) ||
            record.Stage > 2 || !record.Name.IsWithin(env.TotalSize) || record.InterfaceOffset > bytecode.size() ||
            record.InterfaceSize > bytecode.size() - record.InterfaceOffset) return false;
        auto name = metadata.subspan(record.Name.Offset, record.Name.Size);
        auto bytes = bytecode.subspan(record.InterfaceOffset, record.InterfaceSize);
        if (env.SchemaVersion == 10 && lane.Target == ShaderTarget::SPIRV && detail::HasSpirvInputAttachment(bytes)) return false;
        lane.Stages.push_back({static_cast<ShaderStage>(record.Stage),
                               string{reinterpret_cast<const char*>(name.data()), name.size()},
                               vector<byte>{bytes.begin(), bytes.end()}});
    }
    lane.Bytecode.assign(bytecode.begin(), bytecode.end());
    lane.Metadata.assign(metadata.begin(), metadata.end());
    return true;
}

CompileVariantResult DecodeLanes(DiagnosticResult<vector<byte>> response, ShaderTargetMask targets, bool imported = false) {
    if (!response.Value) return {std::nullopt, std::move(response.Diagnostics)};
    BinaryReader reader{*response.Value};
    std::span<const byte> contract;
    if (!reader.SizedBytes(contract)) return {std::nullopt, "truncated shader compiler response"};
    DiscoveryResult discovery;
    if (!imported) {
        discovery = DecodeWireShaderContract(contract);
        if (!discovery.Value) return {std::nullopt, std::move(discovery.Diagnostics)};
    }
    vector<CompileTargetLane> lanes;
    uint8_t mask{};
    while (!reader.AtEnd()) {
        auto& lane = lanes.emplace_back();
        if (!ReadLane(reader, lane) || (mask & ToTargetMask(lane.Target))) return {std::nullopt, "invalid shader compiler target lane"};
        if (discovery.Value && !std::ranges::equal(lane.Stages, discovery.Value->EntryPoints, [](const auto& output, const auto& entry) {
                return output.Stage == entry.Stage && output.EntryPoint == entry.Name;
            })) return {std::nullopt, "shader compiler stages differ from the source contract"};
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
    _schema = backend->Compiler.GetMetadataSchema();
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
    if (!reader.U32(abi) || abi != kShaderCompilerAbiVersion || !reader.U32(schema) || (schema != 10 && schema != kShaderMetadataSchemaVersion) ||
        !reader.U32(major) || major != 1 || !reader.U32(minor) || minor != 10 || !reader.Bytes(16, identity) || !reader.AtEnd()) return;
    _schema = schema;
    _toolchainIdentity.emplace();
    std::memcpy(_toolchainIdentity->Bytes.data(), identity.data(), identity.size());
    _backend = std::make_unique<Backend>(std::move(process));
#endif
}

Client::~Client() noexcept = default;

bool Client::SupportsInputAttachments() const noexcept { return _schema >= 11; }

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
        result = DecodeLanes(Exchange(ipc::CompileVariant, *encoded.Value, paths), request.Targets);
    return WithSourceContext(std::move(result), request.SourceName, "compile");
}

DiagnosticResult<CompileTargetLane> Client::ImportSpirv(const SpirvImportRequest& request) const {
    auto encoded = EncodeSpirvImportRequest(request);
    if (!encoded.Value) return {std::nullopt, std::move(encoded.Diagnostics)};
    auto lanes = DecodeLanes(Exchange(ipc::ImportSpirv, *encoded.Value, {}), ShaderTargetMask::SPIRV, true);
    if (!lanes.Value) return {std::nullopt, std::move(lanes.Diagnostics)};
    return {std::move(lanes.Value->front()), std::move(lanes.Diagnostics)};
}
}  // namespace radray::shader
