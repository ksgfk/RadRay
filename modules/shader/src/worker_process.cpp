#include "worker_process.h"
#include "worker_protocol.h"

#include <radray/scope_guard.h>
#include <algorithm>
#include <utility>
#include <limits>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/platform/win32_headers.h>
#else
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
extern char** environ;
#endif

namespace radray::shader {
namespace {
#ifdef RADRAY_PLATFORM_WINDOWS
bool Transfer(void* handle, void* data, size_t size, bool write) noexcept {
    auto* next = static_cast<byte*>(data);
    while (size) {
        DWORD done{};
        const auto n = static_cast<DWORD>(std::min<size_t>(size, MAXDWORD));
        if (!(write ? WriteFile(handle, next, n, &done, nullptr) : ReadFile(handle, next, n, &done, nullptr)) || !done) return false;
        size -= done;
        next += done;
    }
    return true;
}
#else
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
#ifdef __linux__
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
#ifndef __linux__
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
#endif
    }
    return true;
}
#endif
}  // namespace

#ifdef RADRAY_PLATFORM_WINDOWS
WorkerProcess::WorkerProcess(void* process, void* job, void* input, void* output) noexcept
    : _process(process), _job(job), _input(input), _output(output) {}

unique_ptr<WorkerProcess> WorkerProcess::Start(const std::filesystem::path& exe, const std::filesystem::path& lib) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE inRead{}, inWrite{}, outRead{}, outWrite{}, err{}, job{};
    auto cleanup = MakeScopeGuard([&]() noexcept {
        for (auto h : {inRead, inWrite, outRead, outWrite, err, job})
            if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    });
    if (!CreatePipe(&inRead, &inWrite, &sa, 0) || !CreatePipe(&outRead, &outWrite, &sa, 0) ||
        !SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0) || !SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0)) return {};
    if (!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS))
        err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (err == INVALID_HANDLE_VALUE) return {};
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return {};

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inRead;
    si.StartupInfo.hStdOutput = outWrite;
    si.StartupInfo.hStdError = err;
    SIZE_T bytes{};
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    if (!bytes) return {};
    vector<byte> storage(bytes);
    si.lpAttributeList = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return {};
    auto attributes = MakeScopeGuard([&]() noexcept { DeleteProcThreadAttributeList(si.lpAttributeList); });
    HANDLE handles[]{inRead, outWrite, err};
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr)) return {};
    std::wstring command = L"\"" + exe.native() + L"\"";
    if (!lib.empty()) command += L" --compiler-library \"" + lib.native() + L"\"";
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi)) return {};
    auto thread = MakeScopeGuard([&]() noexcept { CloseHandle(pi.hThread); });
    if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        return {};
    }
    return unique_ptr<WorkerProcess>(new WorkerProcess(pi.hProcess, std::exchange(job, nullptr),
                                                       std::exchange(inWrite, nullptr), std::exchange(outRead, nullptr)));
}

WorkerProcess::~WorkerProcess() noexcept {
    CloseHandle(_input);
    CloseHandle(_output);
    if (WaitForSingleObject(_process, 2000) == WAIT_TIMEOUT) TerminateJobObject(_job, 1);
    CloseHandle(_job);
    WaitForSingleObject(_process, INFINITE);
    CloseHandle(_process);
}
#else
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
#endif

bool WorkerProcess::Exchange(uint32_t operation, std::span<const byte> request, vector<byte>& reply) noexcept {
    if (request.size() > ipc::MaxFrameBytes) return false;
    ipc::FrameHeader header{operation, static_cast<uint32_t>(request.size())};
    const auto send = [&]() noexcept {
        return Transfer(_input, &header, sizeof(header), true) &&
               Transfer(_input, const_cast<byte*>(request.data()), request.size(), true);
    };
#ifndef RADRAY_PLATFORM_WINDOWS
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
#else
    const bool sent = send();
#endif
    if (!sent || !Transfer(_output, &header, sizeof(header), false) || header.Operation != operation ||
        header.ByteSize > ipc::MaxFrameBytes) return false;
    reply.resize(header.ByteSize);
    return Transfer(_output, reply.data(), reply.size(), false);
}
}  // namespace radray::shader
