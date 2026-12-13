// SPDX-License-Identifier: Apache-2.0
#include <crispy/Utf8.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

using crispy::decodeUtf8;
using crispy::disguisesText;
using crispy::isValidUtf8;

static_assert(decodeUtf8("A") == std::pair { char32_t { 'A' }, std::size_t { 1 } });
static_assert(decodeUtf8("\xC3\xA4") == std::pair { char32_t { 0xE4 }, std::size_t { 2 } });
static_assert(decodeUtf8("\xE2\x82\xAC") == std::pair { char32_t { 0x20AC }, std::size_t { 3 } });
static_assert(decodeUtf8("\xF0\x9F\x98\x80") == std::pair { char32_t { 0x1F600 }, std::size_t { 4 } });

TEST_CASE("Utf8: decodeUtf8 refuses what is not well-formed", "[crispy][utf8]")
{
    auto const malformed = {
        std::string_view { "\x80" },             // a stray continuation byte
        std::string_view { "\xE2\x82" },         // truncated
        std::string_view { "\xC0\xA0" },         // overlong space
        std::string_view { "\xE0\x80\xAF" },     // overlong '/'
        std::string_view { "\xED\xA0\x80" },     // a surrogate
        std::string_view { "\xF4\x90\x80\x80" }, // above U+10FFFF
        std::string_view { "\xF8\x88\x80\x80" }, // a five-byte lead
        std::string_view { "\xC3\x28" },         // a lead without its continuation
    };
    for (auto const text: malformed)
    {
        CAPTURE(text);
        CHECK_FALSE(decodeUtf8(text));
        CHECK_FALSE(isValidUtf8(text));
    }
    CHECK(isValidUtf8(""));
    CHECK(isValidUtf8("b\xC3\xBC"
                      "cher \xF0\x9F\x98\x80"));
}

TEST_CASE("Utf8: disguisesText names what hides, reorders or breaks text", "[crispy][utf8]")
{
    auto const disguising = {
        char32_t { 0x00 },    char32_t { 0x1B },    char32_t { 0x1F },    char32_t { 0x7F },
        char32_t { 0x80 },    char32_t { 0x9B },    char32_t { 0x9F },    char32_t { 0xAD },
        char32_t { 0x61C },   char32_t { 0x180E },  char32_t { 0x200B },  char32_t { 0x200D },
        char32_t { 0x200E },  char32_t { 0x200F },  char32_t { 0x2028 },  char32_t { 0x2029 },
        char32_t { 0x202A },  char32_t { 0x202E },  char32_t { 0x2060 },  char32_t { 0x2061 },
        char32_t { 0x2064 },  char32_t { 0x2066 },  char32_t { 0x2069 },  char32_t { 0x206A },
        char32_t { 0x206F },  char32_t { 0xFEFF },  char32_t { 0xFFF9 },  char32_t { 0xFFFB },
        char32_t { 0xE0000 }, char32_t { 0xE0041 }, char32_t { 0xE007F },
    };
    for (auto const codePoint: disguising)
    {
        CAPTURE(static_cast<uint32_t>(codePoint));
        CHECK(disguisesText(codePoint));
    }
    auto const shown = {
        char32_t { ' ' },     char32_t { 'a' },     char32_t { 0xA0 },   char32_t { 0xE4 },
        char32_t { 0x2027 },  char32_t { 0x2065 },  char32_t { 0xFFFC }, char32_t { 0xFFFD },
        char32_t { 0x1F600 }, char32_t { 0xE0080 },
    };
    for (auto const codePoint: shown)
    {
        CAPTURE(static_cast<uint32_t>(codePoint));
        CHECK_FALSE(disguisesText(codePoint));
    }
}
