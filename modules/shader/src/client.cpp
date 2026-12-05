#include <radray/shader/client.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include "worker_process.h"
#include "worker_protocol.h"
#include <radray/binary_io.h>
#include <radray/file.h>
#include <radray/logger.h>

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
    if (!reader.SizedBytes(contract)) return {std::nullopt, "truncated worker response"};
    DiscoveryResult discovery;
    if (!imported) {
        discovery = DecodeWireShaderContract(contract);
        if (!discovery.Value) return {std::nullopt, std::move(discovery.Diagnostics)};
    }
    vector<CompileTargetLane> lanes;
    uint8_t mask{};
    while (!reader.AtEnd()) {
        auto& lane = lanes.emplace_back();
        if (!ReadLane(reader, lane) || (mask & ToTargetMask(lane.Target))) return {std::nullopt, "invalid worker target lane"};
        if (discovery.Value && !std::ranges::equal(lane.Stages, discovery.Value->EntryPoints, [](const auto& output, const auto& entry) {
                return output.Stage == entry.Stage && output.EntryPoint == entry.Name;
            })) return {std::nullopt, "worker stages differ from the source contract"};
        mask |= ToTargetMask(lane.Target);
    }
    if (!mask || mask != static_cast<uint8_t>(targets)) return {std::nullopt, "missing worker target lane"};
    return {std::move(lanes), std::move(response.Diagnostics)};
}

std::filesystem::path DefaultWorker() {
#ifdef RADRAY_PLATFORM_WINDOWS
    return GetCurrentModuleDirectory() / L"radray_shader_worker.exe";
#else
    return GetCurrentModuleDirectory() / "radray_shader_worker";
#endif
}
}  // namespace

Client::Client(std::string_view name)
    : Client(ClientOptions{.CompilerLibraryPath = Utf8ToPath(name).value_or(std::filesystem::path{})}) {
    if (name.empty() || !Utf8ToPath(name)) _worker.reset();
}

Client::Client(const ClientOptions& options) {
    const auto worker = options.WorkerExecutablePath.empty() ? DefaultWorker() : options.WorkerExecutablePath;
    if (!PathToUtf8(worker) || !PathToUtf8(options.CompilerLibraryPath)) return;
    auto process = WorkerProcess::Start(worker, options.CompilerLibraryPath);
    vector<byte> reply;
    if (!process || !process->Exchange(ipc::QueryAbi, {}, reply)) return;
    BinaryReader reader{reply};
    uint32_t abi, schema, major, minor;
    std::span<const byte> identity;
    if (!reader.U32(abi) || abi != kShaderCompilerAbiVersion || !reader.U32(schema) || schema != kShaderMetadataSchemaVersion ||
        !reader.U32(major) || major != 1 || !reader.U32(minor) || minor != 10 || !reader.Bytes(16, identity) || !reader.AtEnd()) return;
    _toolchainIdentity.emplace();
    std::memcpy(_toolchainIdentity->Bytes.data(), identity.data(), identity.size());
    _worker = std::move(process);
}

Client::~Client() noexcept = default;

bool Client::IsAvailable() const noexcept {
    std::lock_guard lock{_mutex};
    return _worker != nullptr;
}

std::optional<Hash128> Client::GetToolchainIdentity() const noexcept {
    std::lock_guard lock{_mutex};
    return _worker ? _toolchainIdentity : std::nullopt;
}

DiagnosticResult<vector<byte>> Client::Exchange(uint32_t op, std::span<const byte> request,
                                                std::span<const std::filesystem::path> paths) const {
    BinaryWriter payload;
    if (request.size() > ipc::MaxFrameBytes || paths.size() > std::numeric_limits<uint32_t>::max()) return {std::nullopt, "worker request too large"};
    payload.SizedBytes(request);
    payload.Size32(paths.size());
    for (auto& path : paths) {
        const auto text = PathToUtf8(path);
        if (!text || text->size() > ipc::MaxFrameBytes) return {std::nullopt, "invalid UTF-8 include path"};
        payload.String(*text);
    }
    if (payload.GetSize() > ipc::MaxFrameBytes) return {std::nullopt, "worker request too large"};
    vector<byte> reply;
    std::lock_guard lock{_mutex};
    if (!_worker) return {std::nullopt, "shader compiler worker is unavailable"};
    if (!_worker->Exchange(op, payload.GetData(), reply)) {
        _worker.reset();
        return {std::nullopt, "shader compiler worker disconnected during request"};
    }
    BinaryReader reader{reply};
    uint32_t status;
    std::string_view message;
    if (!reader.U32(status) || !reader.String(message)) return {std::nullopt, "invalid shader worker response"};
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
