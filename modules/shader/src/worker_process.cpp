#include "worker_process.h"
#include "worker_protocol.h"

#include <cerrno>
#include <chrono>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <radray/platform.h>
#include <radray/scope_guard.h>

extern char** environ;

namespace radray::shader {
namespace {
bool Transfer(int fd, void* data, size_t size, bool writing) noexcept {
    auto* next = static_cast<byte*>(data);
    while (size) {
        const auto done = writing ? write(fd, next, size) : read(fd, next, size);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return false;
        size -= static_cast<size_t>(done);
        next += done;
    }
    return true;
}

bool MakePipe(int (&ends)[2]) noexcept {
#ifdef RADRAY_PLATFORM_LINUX
    if (pipe2(ends, O_CLOEXEC) != 0) return false;
#else
    if (pipe(ends) != 0) return false;
#endif
    for (auto& fd : ends) {
        if (fd <= STDERR_FILENO) {
            const int high = fcntl(fd, F_DUPFD_CLOEXEC, 3);
            if (high < 0) return false;
            close(fd);
            fd = high;
        }
#ifndef RADRAY_PLATFORM_LINUX
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
#endif
    }
    return true;
}
}  // namespace

WorkerProcess::WorkerProcess(int pid, int input, int output) noexcept : _pid(pid), _input(input), _output(output) {}

unique_ptr<WorkerProcess> WorkerProcess::Start(const std::filesystem::path& exe, const std::filesystem::path& lib) {
    int input[]{-1, -1}, output[]{-1, -1};
    auto cleanup = MakeScopeGuard([&]() noexcept {
        for (int fd : {input[0], input[1], output[0], output[1]})
            if (fd >= 0) close(fd);
    });
    if (!MakePipe(input) || !MakePipe(output)) return {};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return {};
    auto destroy = MakeScopeGuard([&]() noexcept { posix_spawn_file_actions_destroy(&actions); });
    if (posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO)) return {};
    const char* args[]{exe.c_str(), lib.empty() ? nullptr : "--compiler-library", lib.c_str(), nullptr};
    pid_t pid;
    if (posix_spawn(&pid, exe.c_str(), &actions, nullptr, const_cast<char**>(args), environ)) return {};
    return unique_ptr<WorkerProcess>(new WorkerProcess(pid, std::exchange(input[1], -1), std::exchange(output[0], -1)));
}

WorkerProcess::~WorkerProcess() noexcept {
    close(_input);
    close(_output);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        const auto status = waitpid(_pid, nullptr, WNOHANG);
        if (status == _pid || (status < 0 && errno != EINTR)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < deadline);
    kill(_pid, SIGKILL);
    while (waitpid(_pid, nullptr, 0) < 0 && errno == EINTR) {
    }
}
bool WorkerProcess::Exchange(uint32_t operation, std::span<const byte> request, vector<byte>& reply) noexcept {
    if (request.size() > ipc::MaxFrameBytes) return false;
    ipc::FrameHeader header{operation, static_cast<uint32_t>(request.size())};
    const auto send = [&]() noexcept {
        return Transfer(_input, &header, sizeof(header), true) &&
               Transfer(_input, const_cast<byte*>(request.data()), request.size(), true);
    };
    sigset_t mask, previous, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &mask, &previous)) return false;
    sigpending(&pending);
    const bool wasPending = sigismember(&pending, SIGPIPE) == 1;
    const bool sent = send();
    if (!sent && errno == EPIPE && !wasPending) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE) == 1) {
            int signal{};
            sigwait(&mask, &signal);
        }
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    if (!sent || !Transfer(_output, &header, sizeof(header), false) || header.Operation != operation ||
        header.ByteSize > ipc::MaxFrameBytes) return false;
    reply.resize(header.ByteSize);
    return Transfer(_output, reply.data(), reply.size(), false);
}
}  // namespace radray::shader
