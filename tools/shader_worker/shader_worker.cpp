#include "dxc_compiler.h"
#include "worker_protocol.h"

#include <cstdio>

#include <unistd.h>

#include <radray/file.h>
#include <radray/profiler.h>
#include <radray/scope_guard.h>

namespace radray::shader {
namespace {

int RunWorker(const std::filesystem::path& library) {
    // Keep the protocol independent of logging by the compiler or its dependencies.
    const int output = dup(STDOUT_FILENO);
    if (output < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    FILE* wire = fdopen(output, "wb");
    if (!wire) return 1;
    auto close = MakeScopeGuard([&]() noexcept { std::fclose(wire); });
    ScopedProfiler profiler;
    auto path = PathToUtf8(library);
    if (!path) return 1;
    DxcCompiler compiler{*path};
    if (!compiler.GetToolchainIdentity()) return 1;
    for (;;) {
        ipc::FrameHeader frame{};
        const auto read = std::fread(&frame, 1, sizeof(frame), stdin);
        if (!read && std::feof(stdin)) return 0;
        if (read != sizeof(frame) || frame.ByteSize > ipc::MaxFrameBytes) return 1;
        vector<byte> payload(frame.ByteSize);
        if (std::fread(payload.data(), 1, payload.size(), stdin) != payload.size()) return 1;
        auto reply = compiler.Dispatch(frame.Operation, payload);
        if (reply.GetSize() > ipc::MaxFrameBytes) return 1;
        frame.ByteSize = static_cast<uint32_t>(reply.GetSize());
        if (std::fwrite(&frame, 1, sizeof(frame), wire) != sizeof(frame) ||
            std::fwrite(reply.GetData().data(), 1, frame.ByteSize, wire) != frame.ByteSize || std::fflush(wire)) return 1;
    }
}
}  // namespace
}  // namespace radray::shader

int main(int argc, char** argv) {
    if (argc == 1) return radray::shader::RunWorker("dxcompiler");
    if (argc == 3 && std::filesystem::path{argv[1]} == "--compiler-library")
        return radray::shader::RunWorker(argv[2]);
    return 2;
}
