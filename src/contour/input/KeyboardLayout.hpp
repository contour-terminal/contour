// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/input/ShiftLevel.hpp>
#include <contour/input/XkbKeymap.hpp>

#include <cstdint>
#include <memory>

namespace contour::input
{

/// What the windowing system calls a physical key: the two native identifiers a key event carries.
///
/// Which of them means anything is the platform's business: X11 and Wayland report a keysym in
/// `virtualKey`, the XKB keycode in `scanCode` and the active group in `group`; Win32 a virtual-key code and
/// a scan code; macOS a Carbon key code in `virtualKey`.
struct NativeKeyCode
{
    uint32_t virtualKey = 0; ///< QKeyEvent::nativeVirtualKey().
    uint32_t scanCode = 0;   ///< QKeyEvent::nativeScanCode().
    uint32_t group = 0;      ///< X11/Wayland: the XKB group (layout index) in force; the platform decodes it.
    ShiftLevel shift = ShiftLevel::Unshifted; ///< Whether Shift was held when the event was made.
};

/// What a key's AltGr level holds in the active layout.
enum class AltGrLevel : uint8_t
{
    Unknown = 0, //!< The layout cannot tell: no native key, or not the live Windows layout.
    Empty,       //!< Nothing, or only a control character: Ctrl+Alt is a chord.
    Character,   //!< A character or a dead key: Ctrl+Alt selected the AltGr level.
};

/// Translates a windowing system's native key identifier into the vocabularies the keyboard
/// protocols transmit — neither of which it is.
///
/// What `QKeyEvent::nativeVirtualKey()` holds differs per platform, and only one of them is
/// codepoint-shaped: X11 and Wayland report a keysym, Win32 a virtual-key code, and macOS a
/// *positional* Carbon key code in which `kVK_ANSI_U` is 0x20 — the value of a space. Reading such
/// a code as a codepoint is how Ctrl+U once reached the application as Ctrl+Space.
///
/// This is an interface rather than a set of free functions because the answer comes from an ambient
/// operating-system resource: the keyboard layout the user has selected, which can change while
/// Contour is running. Tests substitute a fixed layout instead of inheriting the developer's.
class KeyboardLayout
{
  public:
    virtual ~KeyboardLayout() = default;

    /// @param key The native identifiers of the event in question. What they mean is the platform's
    ///            business and this method's to know.
    /// @return The codepoint the key produces unmodified, or 0 when it cannot be determined —
    ///         in which case the caller falls back to deriving it from the character.
    [[nodiscard]] virtual char32_t unshiftedKeyOf(NativeKeyCode key) const noexcept = 0;

    /// @param key The native identifiers of the event in question.
    /// @return The Win32 virtual-key code (`VK_*`) for the key, or 0 where there is none to give.
    ///         Only Windows has one; everywhere else this is 0, so that a native key identifier
    ///         cannot reach ConPTY's win32-input-mode disguised as a VK code.
    [[nodiscard]] virtual uint32_t win32VirtualKeyOf(NativeKeyCode key) const noexcept = 0;

    /// @param key The native identifiers of the event in question.
    /// @return The codepoint the same physical key produces unmodified on a standard US keyboard -- the Kitty
    ///         keyboard protocol's `base-layout-key` -- or 0 when it cannot be determined. It is read from
    ///         the key's *position* (an XKB keycode, a Carbon key code, a Win32 scan code), never from what
    ///         the active layout makes of it, which is what lets Ctrl+С on a Ukrainian layout be recognised
    ///         as Ctrl+C.
    [[nodiscard]] virtual char32_t baseLayoutKeyOf(NativeKeyCode key) const noexcept = 0;

    /// @param key The native identifiers of the key.
    /// @param shift The Shift level to look at.
    /// @return What the key's AltGr (Ctrl+Alt) level holds at @p shift; Unknown unless overridden.
    [[nodiscard]] virtual AltGrLevel altGrLevelOf(NativeKeyCode key, ShiftLevel shift) const noexcept;
};

/// @return The KeyboardLayout implementation for the platform this build targets.
[[nodiscard]] std::unique_ptr<KeyboardLayout> makePlatformKeyboardLayout();

/// The two keymaps an XKB keyboard layout reads a keycode against. Named rather than positional, because
/// both are the same type and exchanging them would go unnoticed by the compiler.
struct XkbKeymaps
{
    /// What the keymap in force says about a key; may be null.
    std::unique_ptr<XkbKeymap> active {};

    /// A standard US keymap, against which a keycode names the base layout key; may be null.
    std::unique_ptr<XkbKeymap> usBase {};
};

/// @param keymaps The keymap in force, and the US keymap the base layout key is read from.
/// @return A KeyboardLayout for X11 and Wayland, where a key event reports the keysym it produced -- the
///         *shifted* one when Shift was held -- and its XKB keycode.
///
/// The unshifted key is what the active keymap says the key's keycode produces at shift level 0, read through
/// the keysym table (keysymToCodepoint()). Without a keymap, or where it has nothing for the key, the event's
/// own keysym is read through the same table -- right for any key held without Shift, and for a shifted one
/// only where the shifted and unshifted characters coincide. With no active keymap at all (Wayland), the
/// keysym of an event made with Shift held that the US keymap types with Shift on the same keycode is first
/// read back through the US keymap's level 0, so Shift+3 on a US-compatible key is '3' -- while an unshifted
/// '#' on that keycode, which some layout may type there, stays '#'.
///
/// The base layout key is what the US keymap says the same keycode produces at shift level 0 of its only
/// group, read through the same table; 0 without one.
[[nodiscard]] std::unique_ptr<KeyboardLayout> makeXkbKeyboardLayout(XkbKeymaps keymaps);

/// @return A KeyboardLayout that reads native key identifiers as Windows virtual-key codes (`VK_*`) and
///         resolves them against a US keyboard, ignoring the user's actual layout; the VK code itself is
///         what win32VirtualKeyOf() reports.
///
/// This is the fallback the Windows layout composes when the live layout cannot answer, exposed on its own
/// so it can be constructed anywhere -- including on Linux CI, where it is what lets the Windows rules be
/// tested at all. Reports 0 for keys that carry no character.
///
/// Its base layout key comes from the scan code instead, which is positional where a VK code is not -- an
/// AZERTY layout moves `VK_A` to the key a US keyboard calls Q.
[[nodiscard]] std::unique_ptr<KeyboardLayout> makeWin32UsKeyboardLayout();

/// @return A KeyboardLayout that reads native key identifiers as macOS Carbon key codes (`kVK_*`)
///         and resolves them against a US ANSI keyboard, ignoring the user's actual layout.
///
/// This is the fallback the macOS layout composes when the live input source cannot answer, exposed
/// on its own so it can be constructed anywhere — including on Linux CI, where it is what lets the
/// macOS regression be tested at all. Reports 0 for keys that carry no character.
///
/// A Carbon key code is positional, so the same table is also the base layout key.
[[nodiscard]] std::unique_ptr<KeyboardLayout> makeMacUsAnsiKeyboardLayout();

} // namespace contour::input
