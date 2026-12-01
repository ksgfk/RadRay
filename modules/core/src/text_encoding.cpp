#include <radray/text_encoding.h>

#include <bit>
#include <cstddef>
#include <cstring>

namespace radray {
namespace {

static_assert(sizeof(wchar_t) == 2 || sizeof(wchar_t) == 4);

// Packed transitions for orlp's UTF-8 shift-DFA: https://orlp.net/blog/utf8-dfa/
consteval auto MakeUtf8TransitionTable() noexcept {
    array<uint32_t, 256> table{};
    const auto setRange = [&](size_t first, size_t last, uint32_t word) {
        for (size_t i = first; i <= last; ++i) table[i] = word;
    };
    setRange(0x00, 0x7F, 0xCAE2BB8A);
    setRange(0x80, 0x8F, 0xAEF05F22);
    setRange(0x90, 0x9F, 0xBFF05F22);
    setRange(0xA0, 0xBF, 0xBF905F22);
    setRange(0xC0, 0xC1, 0xC6318CBB);
    setRange(0xC2, 0xDF, 0xCB8DC637);
    table[0xE0] = 0xC6565DD9;
    setRange(0xE1, 0xEC, 0xC8C7771D);
    table[0xED] = 0xC63318CC;
    setRange(0xEE, 0xEF, 0xC8C7771D);
    table[0xF0] = 0xCBBAEEEB;
    setRange(0xF1, 0xF3, 0xC8C97725);
    table[0xF4] = 0xC6546551;
    setRange(0xF5, 0xFF, 0xC6318CBB);
    return table;
}

class Utf8Dfa {
public:
    enum StartState : uint32_t { Accept = 2, Sync = 16 };

    explicit Utf8Dfa(StartState start = Accept) noexcept : _state{start} {}

    void Advance(uint8_t byte) noexcept {
        _state = (kTransitions[byte] >> _state) & 31u;
    }

    bool IsAccepting() const noexcept { return _state == Accept; }

    bool IsError() const noexcept {
        constexpr uint32_t kValidStates = 0x4459A285;
        return ((kValidStates >> _state) & 1u) == 0;
    }

private:
    static constexpr auto kTransitions = MakeUtf8TransitionTable();
    uint32_t _state;
};

bool IsSurrogate(char32_t scalar) noexcept {
    return scalar >= 0xD800 && scalar <= 0xDFFF;
}

bool ReadUtf8(std::string_view& input, char32_t& scalar) noexcept {
    const auto lead = static_cast<uint8_t>(input.front());
    if (lead < 0x80) {
        input.remove_prefix(1);
        scalar = lead;
        return true;
    }

    Utf8Dfa state;
    state.Advance(lead);
    scalar = lead & (0x7Fu >> std::countl_one(lead));
    size_t size = 1;
    while (!state.IsAccepting()) {
        if (state.IsError() || size == input.size()) return false;
        const auto next = static_cast<uint8_t>(input[size++]);
        state.Advance(next);
        scalar = (scalar << 6) | (next & 0x3F);
    }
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
    uint64_t words[4];
    constexpr size_t kBlockSize = sizeof(words);
    constexpr size_t kOverlap = 4;
    constexpr size_t kLaneSize = (kBlockSize + kOverlap) / 2;
    constexpr size_t kSecondStart = kBlockSize - kLaneSize;
    Utf8Dfa state;
    for (; str.size() >= kBlockSize; str.remove_prefix(kBlockSize)) {
        std::memcpy(words, str.data(), sizeof(words));
        if (((words[0] | words[1] | words[2] | words[3]) & 0x8080808080808080ULL) == 0) {
            if (!state.IsAccepting()) return false;
            continue;
        }

        // The first lane validates the four bytes the second lane uses to synchronize.
        Utf8Dfa second{Utf8Dfa::Sync};
        for (size_t i = 0; i < kLaneSize; ++i) {
            state.Advance(static_cast<uint8_t>(str[i]));
            second.Advance(static_cast<uint8_t>(str[kSecondStart + i]));
        }
        if (state.IsError() || second.IsError()) return false;
        state = second;
    }
    for (char byte : str) state.Advance(static_cast<uint8_t>(byte));
    return state.IsAccepting();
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
