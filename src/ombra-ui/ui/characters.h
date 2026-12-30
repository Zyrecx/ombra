#pragma once

// Characters outside the basic plane (emoji): two halves where wchar_t is 16 bits, one whole where it
// is 32. No half is ever seen there, so the same code serves both.

#include <cstddef>
#include <string>

namespace ombra_ui {

constexpr bool IsHighHalf(wchar_t c) { return c >= 0xD800 && c < 0xDC00; }
constexpr bool IsLowHalf(wchar_t c) { return c >= 0xDC00 && c < 0xE000; }
constexpr bool IsHalfPair(wchar_t a, wchar_t b) { return IsHighHalf(a) && IsLowHalf(b); }

// The length in UTF-8; half a pair counts as half of the pair's four.
constexpr size_t Utf8Bytes(const std::wstring& s) {
    size_t n = 0;
    for (const wchar_t w : s) {
        const char32_t c = static_cast<char32_t>(w);
        n += c < 0x80 ? 1 : c < 0x800 || IsHighHalf(w) || IsLowHalf(w) ? 2 : c < 0x10000 ? 3 : 4;
    }
    return n;
}

// `s` ends in `end`, A-Z and a-z being the same.
constexpr bool EndsWithNoCase(const std::wstring& s, const std::wstring& end) {
    const auto low = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; };
    if (s.size() < end.size()) return false;
    for (size_t i = 0; i < end.size(); ++i)
        if (low(s[s.size() - end.size() + i]) != low(end[i])) return false;
    return true;
}

}  // namespace ombra_ui
