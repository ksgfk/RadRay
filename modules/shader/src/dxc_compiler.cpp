#include "dxc_compiler.h"

#include <cstring>

#include <radray/platform.h>
#include <radray/shader/shader_compiler_contract.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>
#include <objidl.h>
#include <unknwn.h>
#endif
#include <dxc/dxcapi.h>
#include <dxc/dxcapi_radrayext.h>

#include "worker_protocol.h"

namespace radray::shader {
namespace {

bool IsValidForkAbi(const RadRayDxcAbiInfo& info) noexcept {
    if (info.AbiVersion != kShaderCompilerAbiVersion ||
        (info.MetadataSchemaVersion != 10 && info.MetadataSchemaVersion != kShaderMetadataSchemaVersion) ||
        info.ToolchainMajor != 1 || info.ToolchainMinor != 10) {
        return false;
    }
    for (const uint8_t value : info.ToolchainIdentity.Bytes) {
        if (value != 0) {
            return true;
        }
    }
    return false;
}

bool AppendForkDiagnostics(IRadRayDxcResult& result, string& diagnostics) {
    uint32_t count = 0;
    if (FAILED(result.GetDiagnosticCount(&count))) {
        AppendDiagnostic(diagnostics, "RadRay DXC result did not expose diagnostics");
        return false;
    }
    for (uint32_t index = 0; index < count; ++index) {
        RadRayDxcDiagnosticView diagnostic{};
        if (FAILED(result.GetDiagnostic(index, &diagnostic)) ||
            (diagnostic.MessageUtf8.Data == nullptr && diagnostic.MessageUtf8.Size != 0)) {
            AppendDiagnostic(diagnostics, "RadRay DXC result diagnostic access failed");
            return false;
        }
        if (diagnostic.MessageUtf8.Size != 0) {
            AppendDiagnostic(diagnostics, std::string_view{
                                              reinterpret_cast<const char*>(diagnostic.MessageUtf8.Data), diagnostic.MessageUtf8.Size});
        }
    }
    return true;
}

RadRayDxcBlobView Blob(std::span<const byte> bytes) {
    return {reinterpret_cast<const uint8_t*>(bytes.data()), static_cast<uint32_t>(bytes.size())};
}

bool WriteBlob(BinaryWriter& writer, RadRayDxcBlobView blob) {
    if (blob.Data == nullptr && blob.Size != 0) return false;
    writer.SizedBytes({reinterpret_cast<const byte*>(blob.Data), blob.Size});
    return true;
}

}  // namespace

DxcCompiler::DxcCompiler(std::string_view library) : _library(library) {
    if (!_library.IsValid()) return;
    const auto createInstance = _library.GetFunction<decltype(&DxcCreateInstance)>("DxcCreateInstance");
    if (!createInstance) return;

    void* instance{};
    const HRESULT status = createInstance(CLSID_RadRayDxcCompiler, IID_IRadRayDxcCompiler, &instance);
    _compiler = static_cast<IRadRayDxcCompiler*>(instance);
    if (FAILED(status) || !_compiler) return;

    RadRayDxcAbiInfo abi{};
    if (FAILED(_compiler->GetAbiInfo(&abi)) || !IsValidForkAbi(abi)) return;
    _schema = abi.MetadataSchemaVersion;
    _identity.emplace();
    std::memcpy(_identity->Bytes.data(), abi.ToolchainIdentity.Bytes, _identity->Bytes.size());
}

DxcCompiler::~DxcCompiler() noexcept {
    if (_compiler) _compiler->Release();
}

std::optional<Hash128> DxcCompiler::GetToolchainIdentity() const noexcept {
    return _identity;
}

uint32_t DxcCompiler::GetMetadataSchema() const noexcept { return _schema; }

BinaryWriter DxcCompiler::Dispatch(uint32_t operation, std::span<const byte> payload) const {
    if (!_identity) return {};
    BinaryWriter reply;
    if (operation == ipc::QueryAbi && payload.empty()) {
        reply.U32(kShaderCompilerAbiVersion);
        reply.U32(_schema);
        reply.U32(1);
        reply.U32(10);
        reply.Bytes(std::as_bytes(std::span{_identity->Bytes}));
        return reply;
    }

    BinaryReader reader{payload};
    std::span<const byte> request;
    uint32_t count{};
    if (!reader.SizedBytes(request) || !reader.U32(count) || count > reader.Remaining() / 4) return {};
    vector<RadRayDxcBlobView> paths;
    for (uint32_t i = 0; i < count; ++i) {
        std::string_view path;
        if (!reader.String(path)) return {};
        paths.push_back(Blob(std::as_bytes(std::span{path})));
    }
    if (!reader.AtEnd()) return {};
    const RadRayDxcIncludePathListView includes{paths.data(), count};

    IRadRayDxcResult* output{};
    HRESULT hr;
    switch (operation) {
        case ipc::DiscoverContract: hr = _compiler->DiscoverSourceContract(Blob(request), includes, &output); break;
        case ipc::CompileVariant: hr = _compiler->CompileVariant(Blob(request), includes, &output); break;
        case ipc::ImportSpirv: hr = _compiler->ImportSpirv(Blob(request), &output); break;
        default: return {};
    }
    unique_ptr<IRadRayDxcResult, decltype([](IRadRayDxcResult* result) { result->Release(); })> result{output};
    string diagnostics;
    RadRayDxcCompileStatus status{};
    if (FAILED(hr) || !result || FAILED(result->GetStatus(&status)) || !AppendForkDiagnostics(*result, diagnostics)) {
        status = RadRayDxcCompileStatus::TargetFailure;
        AppendDiagnostic(diagnostics, "RadRay DXC call failed");
    }
    reply.U32(static_cast<uint32_t>(status));
    reply.String(diagnostics);
    if (status != RadRayDxcCompileStatus::Success) return reply;

    RadRayDxcBlobView contract{};
    if (FAILED(result->GetContractBlob(&contract)) || !WriteBlob(reply, contract)) return {};
    for (auto target : {RadRayDxcTarget::DXIL, RadRayDxcTarget::SPIRV}) {
        RadRayDxcLaneView lane{};
        if (SUCCEEDED(result->GetTargetLane(target, &lane))) {
            reply.U8(static_cast<uint8_t>(target));
            if (!WriteBlob(reply, lane.Bytecode) || !WriteBlob(reply, lane.Metadata)) return {};
        }
    }
    return reply;
}

}  // namespace radray::shader
