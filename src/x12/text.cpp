#include "text.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace x12 {
namespace {

// WHATWG Windows-1252 mapping for 0x80..0x9F. Undefined slots preserve their C1 code point.
constexpr std::array<char16_t, 32> kCp1252C1Table = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

constexpr bool is_continuation(std::uint8_t b) noexcept { return (b & 0xC0u) == 0x80u; }

void encode_utf8(std::string &out, std::uint32_t cp)
{
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

} // namespace

bool is_utf8(std::string_view text) noexcept
{
    std::size_t i = 0;
    const std::size_t n = text.size();
    while (i < n) {
        const auto b0 = static_cast<std::uint8_t>(text[i]);
        if (b0 < 0x80u) {
            i += 1;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 2 > n || !is_continuation(static_cast<std::uint8_t>(text[i + 1]))) {
                return false;
            }
            i += 2;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 3 > n) {
                return false;
            }
            const auto b1 = static_cast<std::uint8_t>(text[i + 1]);
            const auto b2 = static_cast<std::uint8_t>(text[i + 2]);
            const std::uint8_t lo = b0 == 0xE0u ? 0xA0u : 0x80u;
            const std::uint8_t hi = b0 == 0xEDu ? 0x9Fu : 0xBFu;
            if (b1 < lo || b1 > hi || !is_continuation(b2)) {
                return false;
            }
            i += 3;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 4 > n) {
                return false;
            }
            const auto b1 = static_cast<std::uint8_t>(text[i + 1]);
            const auto b2 = static_cast<std::uint8_t>(text[i + 2]);
            const auto b3 = static_cast<std::uint8_t>(text[i + 3]);
            const std::uint8_t lo = b0 == 0xF0u ? 0x90u : 0x80u;
            const std::uint8_t hi = b0 == 0xF4u ? 0x8Fu : 0xBFu;
            if (b1 < lo || b1 > hi || !is_continuation(b2) || !is_continuation(b3)) {
                return false;
            }
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

void append_windows_1252(std::string &out, std::string_view text)
{
    for (const char raw : text) {
        const auto byte = static_cast<std::uint8_t>(raw);
        if (byte < 0x80u) {
            out.push_back(raw);
        } else {
            const std::uint32_t cp = byte >= 0xA0u ? byte : kCp1252C1Table[byte - 0x80u];
            encode_utf8(out, cp);
        }
    }
}

} // namespace x12
