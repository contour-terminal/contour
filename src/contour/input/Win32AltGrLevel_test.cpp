// SPDX-License-Identifier: Apache-2.0
//
// The pure half of the live Windows AltGr probe, on any host: the keyboard state it asks with and how it
// reads ToUnicodeEx's answer.

#include <contour/input/Win32AltGrLevel.hpp>

#include <core/Utils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <vector>

using contour::input::AltGrLevel;
using contour::input::ShiftLevel;

TEST_CASE("the AltGr probe holds Ctrl and Alt, and Shift for the shifted level", "[input][win32]")
{
    auto const nonZero = [](ShiftLevel shift) {
        auto const state = contour::input::win32AltGrKeyState(shift);
        auto set = std::vector<std::size_t> {};
        for (auto const [index, value]: core::views::enumerate(state))
            if (value != 0)
            {
                CHECK(value == 0x80);
                set.push_back(static_cast<std::size_t>(index));
            }
        return set;
    };
    CHECK(nonZero(ShiftLevel::Unshifted) == std::vector<std::size_t> { 0x11, 0x12 });
    CHECK(nonZero(ShiftLevel::Shifted) == std::vector<std::size_t> { 0x10, 0x11, 0x12 });
}

TEST_CASE("a ToUnicodeEx answer is read as an AltGr level", "[input][win32]")
{
    struct Row
    {
        int count;
        char32_t codepoint;
        AltGrLevel expected;
    };
    constexpr auto Rows = std::array {
        Row { -1, U'^', AltGrLevel::Character }, // dead key
        Row { -1, 0, AltGrLevel::Character },    // dead key, no decoded codepoint
        Row { 1, 0x1B, AltGrLevel::Empty },      // Escape
        Row { 1, 0x7F, AltGrLevel::Empty },      // Delete
        Row { 1, 0, AltGrLevel::Empty },         // U+0000
        Row { 0, U'a', AltGrLevel::Empty },      // nothing
        Row { 1, U' ', AltGrLevel::Empty },      // a space is no graphical character
        Row { 1, U'[', AltGrLevel::Character },
        Row { 1, U'\u20AC', AltGrLevel::Character }, // euro sign
        Row { 2, U'\uFB01', AltGrLevel::Character }, // a ligature expanding to two units
    };
    for (auto const& row: Rows)
        CHECK(contour::input::altGrLevelOfTranslation(row.count, row.codepoint) == row.expected);
}

TEST_CASE("the layout is asked about real keys only", "[input][win32]")
{
    CHECK_FALSE(contour::input::win32KeyAnswersAltGr(0));
    CHECK_FALSE(contour::input::win32KeyAnswersAltGr(0xE7)); // VK_PACKET
    CHECK(contour::input::win32KeyAnswersAltGr(0x41));
}
