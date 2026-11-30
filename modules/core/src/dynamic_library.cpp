#include <radray/dynamic_library.h>

#include <radray/platform.h>

#include <radray/file.h>
#include <radray/logger.h>
#include <radray/types.h>
#include <radray/text_encoding.h>

namespace radray {

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept : _handle(other._handle) {
    other._handle = nullptr;
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
    DynamicLibrary temp{std::move(other)};
    swap(*this, temp);
    return *this;
}

bool DynamicLibrary::IsValid() const noexcept {
    return _handle != nullptr;
}

}  // namespace radray

#ifdef RADRAY_PLATFORM_WINDOWS

#include <radray/platform/win32_headers.h>

namespace radray {

static_assert(sizeof(HMODULE) == sizeof(void*), "size of HMODULE not equal ptr?");
static_assert(sizeof(FARPROC) == sizeof(void*), "size of FARPROC not equal ptr?");

static auto Win32LastErrorMessage() {
    wchar_t* buffer = nullptr;
    const auto errCode = ::GetLastError();
    const auto size = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        errCode,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer),
        0, nullptr);
    if (!size) return radray::format("code = 0x{:x}", errCode);
    auto message = ToMultiByte({buffer, size});
    ::LocalFree(buffer);
    if (!message) return radray::format("code = 0x{:x}", errCode);
    return radray::format("{} (code = 0x{:x})", *message, errCode);
}

DynamicLibrary::DynamicLibrary(std::string_view name_) noexcept {
    if (name_.empty() || name_.find('\0') != std::string_view::npos) return;
    const bool bareName = name_.find_first_of("\\/:") == std::string_view::npos;
    string name{name_};
    if (bareName && !name_.ends_with(".dll")) {
        name += ".dll";
    }
    auto nameW = ToWideChar(name);
    if (!nameW.has_value()) return;
    HMODULE m = nullptr;
    if (bareName) {
        const auto exeDir = GetExecutableDirectory();
        if (!exeDir.empty()) {
            m = ::LoadLibraryExW((exeDir / *nameW).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
    if (m == nullptr) m = ::LoadLibraryW(nameW->c_str());
    if (m == nullptr) {
        RADRAY_ERR_LOG("LoadLibraryW failed: {}", Win32LastErrorMessage());
    } else {
        _handle = m;
    }
}

DynamicLibrary::~DynamicLibrary() noexcept {
    Destroy();
}

void* DynamicLibrary::GetSymbol(std::string_view name_) const noexcept {
    string name{name_};
    auto symbol = ::GetProcAddress(std::bit_cast<HMODULE>(_handle), name.c_str());
    if (symbol == nullptr) {
        RADRAY_ERR_LOG("GetProcAddress failed: {}", Win32LastErrorMessage());
    }
    return std::bit_cast<void*>(symbol);
}

void DynamicLibrary::Destroy() noexcept {
    if (_handle != nullptr) {
        ::FreeLibrary(std::bit_cast<HMODULE>(_handle));
        _handle = nullptr;
    }
}

}  // namespace radray
#else
#include <dlfcn.h>

namespace radray {

DynamicLibrary::DynamicLibrary(std::string_view requested) noexcept {
    if (requested.empty() || requested.find('\0') != std::string_view::npos) return;
    const std::filesystem::path path{requested};
    string name{requested};
    if (!path.has_parent_path()) {
#if defined(RADRAY_PLATFORM_APPLE)
        constexpr std::string_view suffix = ".dylib";
#else
        constexpr std::string_view suffix = ".so";
#endif
        const bool hasSuffix = requested.ends_with(".so") || requested.find(".so.") != std::string_view::npos ||
                               requested.ends_with(".dylib");
        if (!requested.starts_with("lib")) name.insert(0, "lib");
        if (!hasSuffix) name.append(suffix);
        const auto directory = GetExecutableDirectory();
        if (!directory.empty()) {
            _handle = dlopen((directory / name).c_str(), RTLD_LAZY | RTLD_LOCAL);
            if (_handle) return;
        }
    }
    auto h = dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (h == nullptr) {
        RADRAY_ERR_LOG("dlopen failed: {}", dlerror());
    }
    _handle = h;
}

DynamicLibrary::~DynamicLibrary() noexcept {
    Destroy();
}

void* DynamicLibrary::GetSymbol(std::string_view name_) const noexcept {
    string name{name_};
    dlerror();
    auto symbol = dlsym(_handle, name.c_str());
    if (const char* error = dlerror()) {
        RADRAY_ERR_LOG("dlsym failed: {}", error);
    }
    return symbol;
}

void DynamicLibrary::Destroy() noexcept {
    if (_handle != nullptr) {
        dlclose(_handle);
        _handle = nullptr;
    }
}

}  // namespace radray
#endif
