// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/input/KeyboardLayout.hpp>

#include <array>
#include <cstdint>

namespace contour::input
{

/// Win32 virtual-key codes the AltGr probe names; spelled here so the header compiles on every host.
namespace win32vk
{
    constexpr auto Shift = uint8_t { 0x10 };   ///< VK_SHIFT
    constexpr auto Control = uint8_t { 0x11 }; ///< VK_CONTROL
    constexpr auto Menu = uint8_t { 0x12 };    ///< VK_MENU (Alt)
    constexpr auto Packet = uint32_t { 0xE7 }; ///< VK_PACKET: injected Unicode, no layout key
} // namespace win32vk

/// @param virtualKey The Win32 virtual-key code of the press.
/// @return Whether the layout can be asked about the key; zero is no key, and VK_PACKET carries an
///         injected character that ToUnicodeEx answers with U+0000 whatever the layout holds.
[[nodiscard]] constexpr bool win32KeyAnswersAltGr(uint32_t virtualKey) noexcept
{
    return virtualKey != 0 && virtualKey != win32vk::Packet;
}

/// @param shift The Shift level asked about.
/// @return The keyboard state that makes Ctrl+Alt (what Windows reports for AltGr) held, plus Shift
///         for the shifted level: only those bytes are non-zero, with the high bit set.
[[nodiscard]] constexpr std::array<uint8_t, 256> win32AltGrKeyState(ShiftLevel shift) noexcept
{
    constexpr auto KeyDown = uint8_t { 0x80 };
    auto state = std::array<uint8_t, 256> {};
    state[win32vk::Control] = KeyDown;
    state[win32vk::Menu] = KeyDown;
    if (shift == ShiftLevel::Shifted)
        state[win32vk::Shift] = KeyDown;
    return state;
}

/// Classifies a ToUnicodeEx result taken with the state of win32AltGrKeyState().
/// @param count ToUnicodeEx's return: negative for a dead key, zero for nothing.
/// @param codepoint The first decoded codepoint when @p count is positive.
/// @return Character for a dead key or a graphical character (a space is none); Empty otherwise,
///         which includes control characters such as Escape and Delete.
[[nodiscard]] constexpr AltGrLevel altGrLevelOfTranslation(int count, char32_t codepoint) noexcept
{
    if (count < 0)
        return AltGrLevel::Character;
    if (count > 0 && codepoint > U' ' && codepoint != char32_t { 0x7F })
        return AltGrLevel::Character;
    return AltGrLevel::Empty;
}

} // namespace contour::input
