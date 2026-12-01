#include <radray/file.h>

#include <radray/platform.h>
#include <radray/text_encoding.h>

#include <fstream>

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#else
#include <dlfcn.h>
#ifdef RADRAY_PLATFORM_APPLE
#include <mach-o/dyld.h>
#include <vector>
#endif
#endif

namespace radray {

std::optional<string> ReadTextFile(const std::filesystem::path& filepath) noexcept {
    std::error_code ec{};
    if (!std::filesystem::exists(filepath, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream file{filepath, std::ios::binary | std::ios::ate};
    if (!file) {
        return std::nullopt;
    }
    const std::streamsize size = file.tellg();
    if (size < 0) {
        return std::nullopt;
    }
    file.seekg(0, std::ios::beg);
    string text(static_cast<size_t>(size), '\0');
    if (size > 0 && !file.read(text.data(), size)) {
        return std::nullopt;
    }
    return text;
}

std::optional<vector<byte>> ReadBinaryFile(const std::filesystem::path& filepath) noexcept {
    std::error_code ec{};
    if (!std::filesystem::exists(filepath, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream file{filepath, std::ios::binary | std::ios::ate};
    if (!file) {
        return std::nullopt;
    }
    const std::streamsize size = file.tellg();
    if (size < 0) {
        return std::nullopt;
    }
    file.seekg(0, std::ios::beg);
    vector<byte> data(static_cast<size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(data.data()), size)) {
        return std::nullopt;
    }
    return data;
}

bool WriteTextFile(const std::filesystem::path& filepath, std::string_view content) noexcept {
    std::error_code ec{};
    if (filepath.has_parent_path()) {
        std::filesystem::create_directories(filepath.parent_path(), ec);
    }
    std::ofstream file{filepath, std::ios::binary | std::ios::trunc};
    if (!file) {
        return false;
    }
    if (!content.empty()) {
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    return static_cast<bool>(file);
}

bool WriteBinaryFile(const std::filesystem::path& filepath, std::span<const byte> data) noexcept {
    std::error_code ec{};
    if (filepath.has_parent_path()) {
        std::filesystem::create_directories(filepath.parent_path(), ec);
    }
    std::ofstream file{filepath, std::ios::binary | std::ios::trunc};
    if (!file) {
        return false;
    }
    if (!data.empty()) {
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    return static_cast<bool>(file);
}

#ifdef RADRAY_PLATFORM_WINDOWS
namespace {
std::filesystem::path ModulePath(HMODULE module) noexcept {
    std::wstring buf;
    buf.resize(MAX_PATH);
    for (;;) {
        DWORD len = ::GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size()) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);  // 路径被截断,扩容重试
    }
    return std::filesystem::path{buf};
}
}  // namespace
#endif

std::filesystem::path GetExecutableDirectory() noexcept {
#if defined(RADRAY_PLATFORM_WINDOWS)
    return ModulePath(nullptr).parent_path();
#elif defined(RADRAY_PLATFORM_APPLE)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);  // 先取所需长度
    std::vector<char> buf(size + 1, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) {
        return {};
    }
    std::filesystem::path exePath{buf.data()};
    return exePath.parent_path();
#elif defined(RADRAY_PLATFORM_LINUX)
    std::error_code error;
    return std::filesystem::read_symlink("/proc/self/exe", error).parent_path();
#else
    return {};
#endif
}

std::optional<std::filesystem::path> Utf8ToPath(std::string_view text) noexcept {
    if (text.find(char(0)) != text.npos) return std::nullopt;
#ifdef RADRAY_PLATFORM_WINDOWS
    auto wide = ToWideChar(text);
    if (!wide) return std::nullopt;
    return std::filesystem::path{*wide};
#else
    if (!IsValidUtf8(text)) return std::nullopt;
    return std::filesystem::path{text};
#endif
}

std::optional<string> PathToUtf8(const std::filesystem::path& path) noexcept {
    const auto& text = path.native();
    if (text.find(std::filesystem::path::value_type{}) != text.npos) return std::nullopt;
#ifdef RADRAY_PLATFORM_WINDOWS
    return ToMultiByte(text);
#else
    if (!IsValidUtf8(text)) return std::nullopt;
    return string{text};
#endif
}

std::filesystem::path GetCurrentModulePath() noexcept {
#ifdef RADRAY_PLATFORM_WINDOWS
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&GetCurrentModulePath), &module)) return {};
    return ModulePath(module);
#else
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void*>(&GetCurrentModulePath), &info) || !info.dli_fname) return {};
    std::error_code ec;
    return std::filesystem::canonical(info.dli_fname, ec);
#endif
}

std::filesystem::path GetCurrentModuleDirectory() noexcept {
    return GetCurrentModulePath().parent_path();
}

}  // namespace radray
