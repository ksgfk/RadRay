#pragma once

#include <filesystem>
#include <span>
#include <radray/types.h>

namespace radray::shader {
class WorkerProcess {
public:
    static unique_ptr<WorkerProcess> Start(const std::filesystem::path& executable, const std::filesystem::path& library);
    ~WorkerProcess() noexcept;
    WorkerProcess(const WorkerProcess&) = delete;
    WorkerProcess& operator=(const WorkerProcess&) = delete;
    bool Exchange(uint32_t operation, std::span<const byte> request, vector<byte>& reply) noexcept;

private:
    WorkerProcess(int pid, int input, int output) noexcept;
    int _pid;
    int _input;
    int _output;
};
}  // namespace radray::shader
