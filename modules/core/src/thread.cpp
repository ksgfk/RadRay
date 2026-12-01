#include <radray/thread.h>

#include <radray/platform.h>
#include <radray/text_encoding.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/platform/win32_headers.h>
#else
#include <pthread.h>
#endif

namespace radray {
void SetCurrentThreadName(std::string_view name) noexcept {
    if (name.empty() || name.find(char(0)) != name.npos || !IsValidUtf8(name)) return;
#ifdef RADRAY_PLATFORM_WINDOWS
    if (auto wide = ToWideChar(name)) SetThreadDescription(GetCurrentThread(), wide->c_str());
#else
#ifdef RADRAY_PLATFORM_APPLE
    constexpr size_t limit = 63;
#else
    constexpr size_t limit = 15;
#endif
    if (name.size() > limit) {
        size_t end = limit;
        while ((static_cast<unsigned char>(name[end]) & 0xc0) == 0x80) --end;
        name = name.substr(0, end);
    }
    char buffer[limit + 1]{};
    name.copy(buffer, limit);
#ifdef RADRAY_PLATFORM_APPLE
    pthread_setname_np(buffer);
#else
    pthread_setname_np(pthread_self(), buffer);
#endif
#endif
}
}  // namespace radray
