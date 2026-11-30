#include <radray/text_encoding.h>

#include <cstddef>
#include <cstdint>

namespace radray {
namespace {

static_assert(sizeof(wchar_t) == 2 || sizeof(wchar_t) == 4);

bool IsSurrogate(char32_t scalar) noexcept {
    return scalar >= 0xD800 && scalar <= 0xDFFF;
}

bool ReadUtf8(std::string_view& input, char32_t& scalar) noexcept {
    constexpr char32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    const auto lead = static_cast<uint8_t>(input.front());
    size_t size;
    if (lead < 0x80) {
        size = 1;
        scalar = lead;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
        size = 2;
        scalar = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        size = 3;
        scalar = lead & 0x0F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        size = 4;
        scalar = lead & 0x07;
    } else {
        return false;
    }
    if (input.size() < size) return false;
    for (size_t i = 1; i < size; ++i) {
        const auto next = static_cast<uint8_t>(input[i]);
        if ((next & 0xC0) != 0x80) return false;
        scalar = (scalar << 6) | (next & 0x3F);
    }
    if (scalar < minimum[size - 1] || scalar > 0x10FFFF || IsSurrogate(scalar)) return false;
    input.remove_prefix(size);
    return true;
}

bool ReadWide(std::wstring_view& input, char32_t& scalar) noexcept {
    if constexpr (sizeof(wchar_t) == 2) {
        scalar = static_cast<uint16_t>(input.front());
        input.remove_prefix(1);
        if (!IsSurrogate(scalar)) return true;
        if (scalar >= 0xDC00 || input.empty()) return false;
        const auto low = static_cast<uint16_t>(input.front());
        if (low < 0xDC00 || low > 0xDFFF) return false;
        scalar = 0x10000 + ((scalar - 0xD800) << 10) + (low - 0xDC00);
        input.remove_prefix(1);
        return true;
    } else {
        scalar = static_cast<char32_t>(input.front());
        input.remove_prefix(1);
        return scalar <= 0x10FFFF && !IsSurrogate(scalar);
    }
}

void AppendUtf8(string& output, char32_t scalar) {
    if (scalar < 0x80) {
        output.push_back(static_cast<char>(scalar));
        return;
    }
    unsigned shift;
    uint8_t lead;
    if (scalar < 0x800) {
        shift = 6;
        lead = 0xC0;
    } else if (scalar < 0x10000) {
        shift = 12;
        lead = 0xE0;
    } else {
        shift = 18;
        lead = 0xF0;
    }
    output.push_back(static_cast<char>(lead | (scalar >> shift)));
    do {
        shift -= 6;
        output.push_back(static_cast<char>(0x80 | ((scalar >> shift) & 0x3F)));
    } while (shift != 0);
}

}  // namespace

bool IsValidUtf8(std::string_view str) noexcept {
    while (!str.empty()) {
        char32_t scalar;
        if (!ReadUtf8(str, scalar)) return false;
    }
    return true;
}

std::optional<wstring> ToWideChar(std::string_view str) noexcept {
    wstring output;
    if (str.size() > output.max_size()) return std::nullopt;
    output.reserve(str.size());
    while (!str.empty()) {
        char32_t scalar;
        if (!ReadUtf8(str, scalar)) return std::nullopt;
        if constexpr (sizeof(wchar_t) == 2) {
            if (scalar >= 0x10000) {
                scalar -= 0x10000;
                output.push_back(static_cast<wchar_t>(0xD800 + (scalar >> 10)));
                scalar = 0xDC00 + (scalar & 0x3FF);
            }
        }
        output.push_back(static_cast<wchar_t>(scalar));
    }
    return output;
}

std::optional<string> ToMultiByte(std::wstring_view str) noexcept {
    string output;
    if (str.size() > output.max_size() / 4) return std::nullopt;
    output.reserve(str.size());
    while (!str.empty()) {
        char32_t scalar;
        if (!ReadWide(str, scalar)) return std::nullopt;
        AppendUtf8(output, scalar);
    }
    return output;
}

}  // namespace radray
