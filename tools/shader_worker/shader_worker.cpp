#include "worker_protocol.h"

#include <cstdio>
#include <cstring>
#include <radray/binary_io.h>
#include <radray/dynamic_library.h>
#include <radray/file.h>
#include <radray/profiler.h>
#include <radray/scope_guard.h>
#include <radray/shader/shader_compiler_contract.h>
#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/platform/win32_headers.h>
#include <fcntl.h>
#include <io.h>
#include <objidl.h>
#include <unknwn.h>
#else
#include <unistd.h>
#endif
#include <dxc/dxcapi.h>
#include <dxc/dxcapi_radrayext.h>

namespace radray::shader {
namespace {
using std::string_view;
template <class T>
class DxcComPtr {
public:
    DxcComPtr() noexcept = default;
    DxcComPtr(const DxcComPtr&) = delete;
    DxcComPtr& operator=(const DxcComPtr&) = delete;
    ~DxcComPtr() { Reset(); }

    T* Get() const noexcept { return _value; }
    T* operator->() const noexcept { return Get(); }
    T** Put() noexcept {
        Reset();
        return &_value;
    }

private:
    void Reset() noexcept {
        if (_value) std::exchange(_value, nullptr)->Release();
    }

    T* _value{};
};

bool IsValidForkAbi(const shader::RadRayDxcAbiInfo& info) noexcept {
    if (info.AbiVersion != shader::kShaderCompilerAbiVersion ||
        info.MetadataSchemaVersion != shader::kShaderMetadataSchemaVersion ||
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

bool AcquireForkCompiler(
    const DynamicLibrary& library,
    DxcComPtr<shader::IRadRayDxcCompiler>& compiler,
    string& diagnostics) {
    if (!library.IsValid()) {
        AppendDiagnostic(diagnostics, "RadRay DXC compiler library is unavailable");
        return false;
    }
    using DxcCreateInstanceFunction = decltype(&DxcCreateInstance);
    const DxcCreateInstanceFunction createInstance =
        library.GetFunction<DxcCreateInstanceFunction>("DxcCreateInstance");
    if (createInstance == nullptr) {
        AppendDiagnostic(diagnostics, "RadRay DXC fork is missing DxcCreateInstance");
        return false;
    }
    const HRESULT createResult = createInstance(
        shader::CLSID_RadRayDxcCompiler,
        shader::IID_IRadRayDxcCompiler,
        reinterpret_cast<void**>(compiler.Put()));
    if (FAILED(createResult) || compiler.Get() == nullptr) {
        AppendDiagnostic(diagnostics, "RadRay DXC fork rejected its extension CLSID");
        return false;
    }
    shader::RadRayDxcAbiInfo info{};
    if (FAILED(compiler->GetAbiInfo(&info)) || !IsValidForkAbi(info)) {
        AppendDiagnostic(diagnostics, "RadRay DXC fork ABI or toolchain identity is invalid");
        return false;
    }
    return true;
}

bool AppendForkDiagnostics(
    const DxcComPtr<shader::IRadRayDxcResult>& result,
    string& diagnostics) {
    uint32_t count = 0;
    if (result.Get() == nullptr || FAILED(result->GetDiagnosticCount(&count))) {
        AppendDiagnostic(diagnostics, "RadRay DXC result did not expose diagnostics");
        return false;
    }
    for (uint32_t index = 0; index < count; ++index) {
        shader::RadRayDxcDiagnosticView diagnostic{};
        if (FAILED(result->GetDiagnostic(index, &diagnostic)) ||
            (diagnostic.MessageUtf8.Data == nullptr && diagnostic.MessageUtf8.Size != 0)) {
            AppendDiagnostic(diagnostics, "RadRay DXC result diagnostic access failed");
            return false;
        }
        if (diagnostic.MessageUtf8.Size != 0) {
            AppendDiagnostic(diagnostics, string_view{
                                              reinterpret_cast<const char*>(diagnostic.MessageUtf8.Data), diagnostic.MessageUtf8.Size});
        }
    }
    return true;
}

RadRayDxcBlobView Blob(std::span<const byte> bytes) {
    return {reinterpret_cast<const uint8_t*>(bytes.data()), static_cast<uint32_t>(bytes.size())};
}

void WriteBlob(BinaryWriter& writer, RadRayDxcBlobView blob) {
    writer.SizedBytes({reinterpret_cast<const byte*>(blob.Data), blob.Size});
}

BinaryWriter Respond(IRadRayDxcCompiler& compiler, uint32_t op, std::span<const byte> payload) {
    BinaryWriter reply;
    if (op == ipc::QueryAbi && payload.empty()) {
        RadRayDxcAbiInfo info{};
        if (SUCCEEDED(compiler.GetAbiInfo(&info))) reply.Bytes(std::as_bytes(std::span{&info, 1}));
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
    DxcComPtr<IRadRayDxcResult> result;
    HRESULT hr;
    switch (op) {
        case ipc::DiscoverContract: hr = compiler.DiscoverSourceContract(Blob(request), includes, result.Put()); break;
        case ipc::CompileVariant: hr = compiler.CompileVariant(Blob(request), includes, result.Put()); break;
        case ipc::ImportSpirv: hr = compiler.ImportSpirv(Blob(request), result.Put()); break;
        default: return {};
    }
    string diagnostics;
    RadRayDxcCompileStatus status{};
    if (FAILED(hr) || !result.Get() || FAILED(result->GetStatus(&status)) || !AppendForkDiagnostics(result, diagnostics)) {
        status = RadRayDxcCompileStatus::TargetFailure;
        AppendDiagnostic(diagnostics, "RadRay DXC call failed");
    }
    reply.U32(static_cast<uint32_t>(status));
    reply.String(diagnostics);
    if (status != RadRayDxcCompileStatus::Success) return reply;
    RadRayDxcBlobView contract{};
    if (FAILED(result->GetContractBlob(&contract))) return {};
    WriteBlob(reply, contract);
    for (auto target : {RadRayDxcTarget::DXIL, RadRayDxcTarget::SPIRV}) {
        RadRayDxcLaneView lane{};
        if (SUCCEEDED(result->GetTargetLane(target, &lane))) {
            reply.U8(static_cast<uint8_t>(target));
            WriteBlob(reply, lane.Bytecode);
            WriteBlob(reply, lane.Metadata);
        }
    }
    return reply;
}

int RunWorker(const std::filesystem::path& library) {
    // Keep the protocol independent of logging by the compiler or its dependencies.
#ifdef RADRAY_PLATFORM_WINDOWS
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
    const int output = _dup(_fileno(stdout));
    if (output < 0 || _dup2(_fileno(stderr), _fileno(stdout)) < 0) return 1;
    FILE* wire = _fdopen(output, "wb");
#else
    const int output = dup(STDOUT_FILENO);
    if (output < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    FILE* wire = fdopen(output, "wb");
#endif
    if (!wire) return 1;
    auto close = MakeScopeGuard([&]() noexcept { std::fclose(wire); });
    ScopedProfiler profiler;
    auto path = PathToUtf8(library);
    if (!path) return 1;
    DynamicLibrary dll{*path};
    DxcComPtr<IRadRayDxcCompiler> compiler;
    string diagnostics;
    if (!AcquireForkCompiler(dll, compiler, diagnostics)) return 1;
    for (;;) {
        ipc::FrameHeader frame{};
        const auto read = std::fread(&frame, 1, sizeof(frame), stdin);
        if (!read && std::feof(stdin)) return 0;
        if (read != sizeof(frame) || frame.ByteSize > ipc::MaxFrameBytes) return 1;
        vector<byte> payload(frame.ByteSize);
        if (std::fread(payload.data(), 1, payload.size(), stdin) != payload.size()) return 1;
        auto reply = Respond(*compiler.Get(), frame.Operation, payload);
        if (reply.GetSize() > ipc::MaxFrameBytes) return 1;
        frame.ByteSize = static_cast<uint32_t>(reply.GetSize());
        if (std::fwrite(&frame, 1, sizeof(frame), wire) != sizeof(frame) ||
            std::fwrite(reply.GetData().data(), 1, frame.ByteSize, wire) != frame.ByteSize || std::fflush(wire)) return 1;
    }
}
}  // namespace
}  // namespace radray::shader

#ifdef RADRAY_PLATFORM_WINDOWS
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    if (argc == 1) return radray::shader::RunWorker("dxcompiler");
    if (argc == 3 && std::filesystem::path{argv[1]} == "--compiler-library")
        return radray::shader::RunWorker(argv[2]);
    return 2;
}
