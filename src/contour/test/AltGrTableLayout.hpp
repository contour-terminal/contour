// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// A KeyboardLayout whose AltGr level a test spells out, so the Windows key path can be driven on any host
/// and under any keyboard layout, instead of the one the machine happens to have.

#include <contour/input/KeyboardLayout.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace contour::test
{

/// One key at one Shift state whose AltGr level holds a character.
struct AltGrRow
{
    uint32_t virtualKey = 0;                                ///< The Win32 virtual-key code.
    input::ShiftLevel shift = input::ShiftLevel::Unshifted; ///< The Shift state it holds it at.
};

/// A layout that answers keys like the US virtual-key table, and knows an AltGr table the test supplies:
/// the rows answer Character, every other key Empty, and no virtual key at all Unknown, as the live
/// Windows layout does. Counts how often it was asked.
class AltGrTableLayout final: public input::KeyboardLayout
{
  public:
    /// @param rows The keys whose AltGr level holds a character.
    explicit AltGrTableLayout(std::span<AltGrRow const> rows): _rows { rows.begin(), rows.end() } {}

    [[nodiscard]] char32_t unshiftedKeyOf(input::NativeKeyCode key) const noexcept override
    {
        return _us->unshiftedKeyOf(key);
    }

    [[nodiscard]] uint32_t win32VirtualKeyOf(input::NativeKeyCode key) const noexcept override
    {
        return _us->win32VirtualKeyOf(key);
    }

    [[nodiscard]] char32_t baseLayoutKeyOf(input::NativeKeyCode key) const noexcept override
    {
        return _us->baseLayoutKeyOf(key);
    }

    [[nodiscard]] input::AltGrLevel altGrLevelOf(input::NativeKeyCode key,
                                                 input::ShiftLevel shift) const noexcept override
    {
        ++_calls;
        if (key.virtualKey == 0)
            return input::AltGrLevel::Unknown;
        auto const holdsCharacter = std::ranges::any_of(_rows, [&](AltGrRow const& row) {
            return row.virtualKey == key.virtualKey && row.shift == shift;
        });
        return holdsCharacter ? input::AltGrLevel::Character : input::AltGrLevel::Empty;
    }

    /// @return How many times altGrLevelOf was called.
    [[nodiscard]] int calls() const noexcept { return _calls; }

  private:
    std::unique_ptr<input::KeyboardLayout> _us = input::makeWin32UsKeyboardLayout();
    std::vector<AltGrRow> _rows;
    mutable int _calls = 0;
};

} // namespace contour::test
