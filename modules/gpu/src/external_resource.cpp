#include <radray/gpu/external_resource.h>

#include <radray/platform.h>

#include <limits>
#include <utility>

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#elif defined(RADRAY_PLATFORM_POSIX)
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#endif

namespace radray::gpu {

BorrowedExternalHandle BorrowedExternalHandle::Win32(void* handle) noexcept {
    const auto value = reinterpret_cast<uintptr_t>(handle);
    if (!value || value == std::numeric_limits<uintptr_t>::max()) return {};
    return {ExternalSystemHandleKind::Win32Handle, value};
}

BorrowedExternalHandle BorrowedExternalHandle::Fd(int fd) noexcept {
    if (fd < 0) return {};
    return {ExternalSystemHandleKind::PosixFd, static_cast<uintptr_t>(fd)};
}

bool BorrowedExternalHandle::IsValid() const noexcept {
    switch (Kind) {
        case ExternalSystemHandleKind::Win32Handle:
            return Value != 0 && Value != std::numeric_limits<uintptr_t>::max();
        case ExternalSystemHandleKind::PosixFd:
            return Value <= static_cast<uintptr_t>(std::numeric_limits<int>::max());
        default:
            return false;
    }
}

OwnedExternalHandle::OwnedExternalHandle(BorrowedExternalHandle handle) noexcept {
    if (!handle.IsValid()) return;
#if defined(RADRAY_PLATFORM_WINDOWS)
    if (handle.Kind == ExternalSystemHandleKind::Win32Handle) _handle = handle;
#elif defined(RADRAY_PLATFORM_POSIX)
    if (handle.Kind == ExternalSystemHandleKind::PosixFd) _handle = handle;
#endif
}

OwnedExternalHandle::~OwnedExternalHandle() noexcept { Reset(); }

OwnedExternalHandle::OwnedExternalHandle(OwnedExternalHandle&& other) noexcept
    : _handle(std::exchange(other._handle, {})) {}

OwnedExternalHandle& OwnedExternalHandle::operator=(OwnedExternalHandle&& other) noexcept {
    if (this != &other) {
        Reset();
        _handle = std::exchange(other._handle, {});
    }
    return *this;
}

void OwnedExternalHandle::Reset() noexcept {
#if defined(RADRAY_PLATFORM_WINDOWS)
    if (_handle.Kind == ExternalSystemHandleKind::Win32Handle) CloseHandle(reinterpret_cast<HANDLE>(_handle.Value));
#elif defined(RADRAY_PLATFORM_POSIX)
    if (_handle.Kind == ExternalSystemHandleKind::PosixFd) close(static_cast<int>(_handle.Value));
#endif
    _handle = {};
}

ExternalResult<OwnedExternalHandle> OwnedExternalHandle::Duplicate() const noexcept {
#if defined(RADRAY_PLATFORM_WINDOWS)
    if (!IsValid()) return ExternalError{"Invalid Win32 handle", ExternalNativeApi::Win32, ERROR_INVALID_HANDLE};
    HANDLE result = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(_handle.Value), GetCurrentProcess(), &result, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        const auto error = GetLastError();
        return ExternalError{"DuplicateHandle failed for the external handle", ExternalNativeApi::Win32, error};
    }
    return OwnedExternalHandle{BorrowedExternalHandle::Win32(result)};
#elif defined(RADRAY_PLATFORM_POSIX)
    if (!IsValid()) return ExternalError{"Invalid file descriptor", ExternalNativeApi::Posix, EBADF};
    const int fd = fcntl(static_cast<int>(_handle.Value), F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return ExternalError{"Duplicating file descriptor failed", ExternalNativeApi::Posix, errno};
    return OwnedExternalHandle{BorrowedExternalHandle::Fd(fd)};
#else
    return ExternalError{"External system handle duplication is unavailable"};
#endif
}

BorrowedExternalHandle OwnedExternalHandle::Borrow() const noexcept {
    return _handle;
}

bool OwnedExternalHandle::IsValid() const noexcept {
    return _handle.IsValid();
}

}  // namespace radray::gpu
