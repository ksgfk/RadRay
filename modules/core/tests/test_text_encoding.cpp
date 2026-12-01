#include <array>
#include <string_view>

#include <gtest/gtest.h>

#include <radray/text_encoding.h>

using namespace radray;

TEST(TextEncodingTest, AsciiConvertsBothWays) {
    EXPECT_EQ(ToWideChar("abc 123"), wstring{L"abc 123"});
    EXPECT_EQ(ToMultiByte(L"abc 123"), string{"abc 123"});
}

TEST(TextEncodingTest, Utf8NonAsciiConvertsBothWays) {
    const string utf8{"\xE4\xB8\xAD\xE6\x96\x87\xC3\xA9"};
    const wstring wide{L"\u4E2D\u6587\u00E9"};
    EXPECT_EQ(ToWideChar(utf8), wide);
    EXPECT_EQ(ToMultiByte(wide), utf8);
}

TEST(TextEncodingTest, AcceptsBoundaryScalarsAndEmptyText) {
    constexpr auto utf8 = "\x7f\xc2\x80\xdf\xbf\xe0\xa0\x80\xed\x9f\xbf\xee\x80\x80\xef\xbf\xbf"
                          "\xf0\x90\x80\x80\xf4\x8f\xbf\xbf";
    const wstring wide{L"\x7f\u0080\u07ff\u0800\ud7ff\ue000\uffff\U00010000\U0010ffff"};
    EXPECT_TRUE(IsValidUtf8(utf8));
    EXPECT_TRUE(IsValidUtf8(""));
    EXPECT_EQ(ToWideChar(utf8), wide);
    EXPECT_EQ(ToMultiByte(wide), string{utf8});
    EXPECT_EQ(ToWideChar(""), wstring{});
    EXPECT_EQ(ToMultiByte(L""), string{});
}

TEST(TextEncodingTest, RejectsMalformedUtf8) {
    constexpr std::array<std::string_view, 10> invalid{
        "\x80", "\xc0\x80", "\xe0\x80\x80", "\xf0\x80\x80\x80", "\xed\xa0\x80",
        "\xed\xbf\xbf", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xe2\x82", "\xc2" "x"};
    for (auto text : invalid) {
        EXPECT_FALSE(IsValidUtf8(text));
        EXPECT_EQ(ToWideChar(text), std::nullopt);
    }
}

TEST(TextEncodingTest, ChecksFourByteScalarsAtEveryAlignment) {
    for (size_t offset = 0; offset < 64; ++offset) {
        SCOPED_TRACE(offset);
        string text(offset, 'a');
        text.append("\xf4\x8f\xbf\xbf");
        text.append(64, 'a');
        EXPECT_TRUE(IsValidUtf8(text));

        text[offset + 4] = '\x80';
        EXPECT_FALSE(IsValidUtf8(text));
    }
}

TEST(TextEncodingTest, RejectsMissingContinuationAtEndOrBeforeAscii) {
    string text(31, 'a');
    text.push_back('\xf0');
    EXPECT_FALSE(IsValidUtf8(text));
    EXPECT_EQ(ToWideChar(text), std::nullopt);

    text.append(32, 'a');
    EXPECT_FALSE(IsValidUtf8(text));
    text.append("\x90\x80\x80");
    EXPECT_FALSE(IsValidUtf8(text));
    EXPECT_EQ(ToWideChar(text), std::nullopt);
}

TEST(TextEncodingTest, RejectsInvalidWideScalars) {
    EXPECT_EQ(ToMultiByte(wstring(1, static_cast<wchar_t>(0xD800))), std::nullopt);
    EXPECT_EQ(ToMultiByte(wstring(1, static_cast<wchar_t>(0xDC00))), std::nullopt);
    if constexpr (sizeof(wchar_t) == 4) {
        EXPECT_EQ(ToMultiByte(wstring(1, static_cast<wchar_t>(0x110000))), std::nullopt);
    } else {
        const wchar_t malformed[]{static_cast<wchar_t>(0xDBFF), L'x'};
        EXPECT_EQ(ToMultiByte(std::wstring_view{malformed, 2}), std::nullopt);
    }
}

TEST(TextEncodingTest, RoundTripPreservesEmbeddedNull) {
    const string text{"a\0b", 3};
    EXPECT_TRUE(IsValidUtf8(text));
    const auto wide = ToWideChar(text);
    ASSERT_TRUE(wide.has_value());
    EXPECT_EQ(wide->size(), 3u);
    EXPECT_EQ(ToMultiByte(*wide), text);
}
