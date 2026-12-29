// SPDX-License-Identifier: Apache-2.0
//
// The Windows normalizer and its US virtual-key table, on any host: AltGr is a layout level and not a chord,
// the lock toggles ride in the sampled native modifiers, and OEM punctuation resolves through the layout
// instead of being read as a codepoint.

#include <contour/config/Actions.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/KeyboardPlatformKind.hpp>
#include <contour/input/KeyboardLayout.hpp>
#include <contour/input/KeyboardPlatform.hpp>
#include <contour/session/KeyCharacterizationRows.hpp>
#include <contour/test/AltGrTableLayout.hpp>

#include <QtCore/Qt>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <memory>

namespace
{
using contour::config::KeyboardPlatformKind;
using contour::input::CtrlAltRole;
using contour::input::InputMethodRoute;
using contour::input::NativeKeyCode;
using contour::input::NativeKeyEvent;
using vtbackend::LockKey;
using vtbackend::LockKeys;
using vtbackend::Modifier;
using vtbackend::Modifiers;
using namespace contour::test::keybits;

constexpr auto CtrlAlt = Ctrl | Alt;

/// @return The Windows normalizer over the US virtual-key table.
[[nodiscard]] std::unique_ptr<contour::input::KeyboardPlatform> win32Platform()
{
    static auto const layout = contour::input::makeWin32UsKeyboardLayout();
    return contour::input::makeKeyboardPlatform(KeyboardPlatformKind::Win32, {}, *layout);
}

/// @param layout The layout the normalizer asks about keys.
/// @return The Windows normalizer over @p layout.
[[nodiscard]] std::unique_ptr<contour::input::KeyboardPlatform> win32PlatformOver(
    contour::input::KeyboardLayout const& layout)
{
    return contour::input::makeKeyboardPlatform(KeyboardPlatformKind::Win32, {}, layout);
}

/// The AltGr table of the tests below: a character on Swedish 8 and Shift+7, German Q and E, and a
/// dead-key accent on VK_OEM_6; nothing elsewhere.
[[nodiscard]] contour::test::AltGrTableLayout altGrTableLayout()
{
    using contour::input::ShiftLevel;
    constexpr auto Rows = std::array {
        contour::test::AltGrRow { .virtualKey = 0x38 },                               // Swedish 8 -> [
        contour::test::AltGrRow { .virtualKey = 0x37, .shift = ShiftLevel::Shifted }, // Shift+7 -> {
        contour::test::AltGrRow { .virtualKey = 0x51 },                               // German Q -> @
        contour::test::AltGrRow { .virtualKey = 0x45 },                               // E -> euro sign
        contour::test::AltGrRow { .virtualKey = 0xDD },                               // a dead-key accent
    };
    return contour::test::AltGrTableLayout { Rows };
}
} // namespace

TEST_CASE("the US VK table resolves OEM punctuation", "[input][platform][win32]")
{
    auto const layout = contour::input::makeWin32UsKeyboardLayout();
    auto const resolve = [&](uint32_t virtualKey) {
        return layout->unshiftedKeyOf(NativeKeyCode { .virtualKey = virtualKey });
    };

    CHECK(resolve(0xBA) == U';');  // VK_OEM_1
    CHECK(resolve(0xBB) == U'=');  // VK_OEM_PLUS
    CHECK(resolve(0xBC) == U',');  // VK_OEM_COMMA
    CHECK(resolve(0xBD) == U'-');  // VK_OEM_MINUS
    CHECK(resolve(0xBE) == U'.');  // VK_OEM_PERIOD
    CHECK(resolve(0xBF) == U'/');  // VK_OEM_2
    CHECK(resolve(0xC0) == U'`');  // VK_OEM_3
    CHECK(resolve(0xDB) == U'[');  // VK_OEM_4
    CHECK(resolve(0xDC) == U'\\'); // VK_OEM_5
    CHECK(resolve(0xDD) == U']');  // VK_OEM_6
    CHECK(resolve(0xDE) == U'\''); // VK_OEM_7
    CHECK(resolve(0x41) == U'a');
    CHECK(resolve(0x5A) == U'z');
    CHECK(resolve(0x30) == U'0');
    CHECK(resolve(0x39) == U'9');
    CHECK(resolve(0x20) == U' ');
    CHECK(resolve(0x65) == U'5'); // VK_NUMPAD5
    CHECK(resolve(0x6B) == U'+'); // VK_ADD
    // Keys that carry no character resolve to nothing.
    CHECK(resolve(0x70) == 0); // VK_F1
    CHECK(resolve(0x25) == 0); // VK_LEFT
    CHECK(resolve(0) == 0);
}

TEST_CASE("win32VirtualKeyOf passes the VK through", "[input][platform][win32]")
{
    auto const layout = contour::input::makeWin32UsKeyboardLayout();
    CHECK(layout->win32VirtualKeyOf(NativeKeyCode { .virtualKey = 0xBA }) == 0xBA);
    CHECK(layout->win32VirtualKeyOf(NativeKeyCode { .virtualKey = 0x41, .scanCode = 0x1E }) == 0x41);
    CHECK(layout->win32VirtualKeyOf(NativeKeyCode {}) == 0);
}

TEST_CASE("ctrlAltRoleOf tells AltGr from a Ctrl+Alt chord by the text produced when the layout cannot tell",
          "[input][platform][win32]")
{
    using contour::input::AltGrLevel;
    using contour::input::ctrlAltRoleOf;
    constexpr auto Unknown = AltGrLevel::Unknown;

    // The AltGr level of a layout yields a graphical character -- ASCII or not.
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"[") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"@") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"\\") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"€") == CtrlAltRole::AltGr); // €
    CHECK(ctrlAltRoleOf(CtrlAlt | Shift, Unknown, U"{") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"\U0001F600") == CtrlAltRole::AltGr); // 😀
    // A ligature entry, or a dead key that did not combine with the next character.
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"ab") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"´e") == CtrlAltRole::AltGr);

    // A genuine chord yields nothing, or a control character (Ctrl+Alt+Esc is 0x1B).
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"\x1b") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"\x7f") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"\u009B") == CtrlAltRole::Chord); // C1 CSI
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U" ") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(CtrlAlt, Unknown, U"a\x1b") == CtrlAltRole::Chord);

    // Without both modifiers there is no AltGr to recognize.
    CHECK(ctrlAltRoleOf(Ctrl, Unknown, U"[") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(Alt, Unknown, U"[") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(0, Unknown, U"[") == CtrlAltRole::Chord);
}

TEST_CASE("ctrlAltRoleOf trusts the layout and falls back to the text only when it cannot tell",
          "[input][platform][win32]")
{
    using contour::input::AltGrLevel;
    using contour::input::ctrlAltRoleOf;
    CHECK(ctrlAltRoleOf(CtrlAlt, AltGrLevel::Character, U"[") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt | Shift, AltGrLevel::Empty, U"N") == CtrlAltRole::Chord); // the bug
    CHECK(ctrlAltRoleOf(CtrlAlt, AltGrLevel::Empty, U"\x1b") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(CtrlAlt, AltGrLevel::Unknown, U"[") == CtrlAltRole::AltGr);
    CHECK(ctrlAltRoleOf(CtrlAlt, AltGrLevel::Unknown, U"") == CtrlAltRole::Chord);
    CHECK(ctrlAltRoleOf(Ctrl, AltGrLevel::Character, U"[") == CtrlAltRole::Chord);
}

TEST_CASE("Ctrl+Shift+Alt+N is a chord where the layout has no AltGr character on N",
          "[input][platform][win32]")
{
    auto const layout = altGrTableLayout();
    auto const platform = win32PlatformOver(layout);
    // Qt reports text "N" although Windows produced none.
    auto const event = platform->normalize(
        { .qtKey = 'N', .text = U"N", .qtModifiers = CtrlAlt | Shift, .nativeVirtualKey = 0x4E });
    CHECK(event.modifiers.chord == Modifiers { Modifier::Control, Modifier::Alt, Modifier::Shift });

    // ...so the NewWorkspace char binding on Ctrl+Alt+Shift+N matches it.
    auto mappings = contour::config::InputMappings {};
    mappings.charMappings.push_back(contour::config::CharInputMapping {
        .modes {},
        .modifiers = Modifiers { Modifier::Control, Modifier::Alt, Modifier::Shift },
        .input = U'N',
        .binding = { contour::actions::NewWorkspace {} } });
    CHECK(contour::config::apply(mappings.charMappings, U'N', event.modifiers.chord, uint8_t { 0 })
          != nullptr);
}

TEST_CASE("the Win32 platform keeps typing AltGr characters the layout says exist",
          "[input][platform][win32]")
{
    auto const layout = altGrTableLayout();
    auto const platform = win32PlatformOver(layout);

    // Swedish AltGr+8, German AltGr+Q, AltGr+E and an AltGr dead key: Ctrl+Alt is the layout level.
    CHECK(
        platform->normalize({ .qtKey = '[', .text = U"[", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x38 })
            .modifiers.chord.none());
    CHECK(
        platform->normalize({ .qtKey = '@', .text = U"@", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x51 })
            .modifiers.chord.none());
    CHECK(platform
              ->normalize({ .qtKey = 0x20AC, .text = U"€", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x45 })
              .modifiers.chord.none());
    CHECK(
        platform->normalize({ .qtKey = 0xB4, .text = U"´", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0xDD })
            .modifiers.chord.none());
    // AltGr+Shift+7 keeps the Shift.
    CHECK(platform
              ->normalize(
                  { .qtKey = '{', .text = U"{", .qtModifiers = CtrlAlt | Shift, .nativeVirtualKey = 0x37 })
              .modifiers.chord
          == Modifiers { Modifier::Shift });
    // Unshifted, 7 has nothing on the AltGr level: that is a chord.
    CHECK(
        platform->normalize({ .qtKey = '7', .text = U"7", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x37 })
            .modifiers.chord
        == Modifiers { Modifier::Control, Modifier::Alt });
}

TEST_CASE("the Win32 platform asks the layout only when Ctrl and Alt are both held",
          "[input][platform][win32]")
{
    auto const layout = altGrTableLayout();
    auto const platform = win32PlatformOver(layout);

    (void) platform->normalize(
        { .qtKey = 'N', .text = U"N", .qtModifiers = Shift, .nativeVirtualKey = 0x4E });
    (void) platform->normalize({ .qtKey = 'N', .qtModifiers = Ctrl, .nativeVirtualKey = 0x4E });
    CHECK(layout.calls() == 0);

    (void) platform->normalize({ .qtKey = 'N', .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x4E });
    CHECK(layout.calls() == 1);
}

TEST_CASE("a key press without a virtual key falls back to the text rule", "[input][platform][win32]")
{
    using contour::input::chordOfKeyPress;
    // chordOfKeyPress passes no virtual key, so even this table cannot tell.
    auto const layout = altGrTableLayout();
    CHECK(chordOfKeyPress(*win32PlatformOver(layout), '[', CtrlAlt, U"[").none());
    // The US table cannot tell either.
    CHECK(chordOfKeyPress(*win32Platform(), '[', CtrlAlt, U"[").none());
}

TEST_CASE("the Win32 platform strips Ctrl+Alt only when it selected the character",
          "[input][platform][win32]")
{
    auto const platform = win32Platform();

    // Swedish AltGr+8 is '[': Ctrl and Alt are the layout level, not a chord (#2127).
    auto const altGr =
        platform->normalize({ .qtKey = '[', .text = U"[", .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x38 });
    CHECK(altGr.text == U"[");
    CHECK(altGr.modifiers.chord.none());
    CHECK(altGr.identity.nativeVirtualKey == 0x38);

    // A genuine Ctrl+Alt+A yields no text and keeps both modifiers.
    auto const chord =
        platform->normalize({ .qtKey = 'A', .qtModifiers = CtrlAlt, .nativeVirtualKey = 0x41 });
    CHECK(chord.modifiers.chord == Modifiers { Modifier::Control, Modifier::Alt });

    // AltGr with Shift keeps the Shift.
    auto const shifted = platform->normalize(
        { .qtKey = '{', .text = U"{", .qtModifiers = CtrlAlt | Shift, .nativeVirtualKey = 0x37 });
    CHECK(shifted.modifiers.chord == Modifiers { Modifier::Shift });
}

TEST_CASE("the Win32 platform decodes the lock toggles the capture sampled", "[input][platform][win32]")
{
    auto const platform = win32Platform();
    // A letter: a keypad key would infer NumLock from being a keypad digit.
    auto const letter = NativeKeyEvent { .qtKey = 'X', .text = U"x" };

    auto caps = letter;
    caps.nativeModifiers = contour::input::Win32CapsLockBit;
    CHECK(platform->normalize(caps).modifiers.locks.contains(LockKey::CapsLock));

    auto num = letter;
    num.nativeModifiers = contour::input::Win32NumLockBit;
    CHECK(platform->normalize(num).modifiers.locks.contains(LockKey::NumLock));

    // The Win32 bits are not the X11 ones: 0x10 (X11's NumLock) means nothing here.
    auto other = letter;
    other.nativeModifiers = XcbNumLock;
    CHECK(platform->normalize(other).modifiers.locks.none());

    STATIC_CHECK(
        contour::input::win32LockKeysOf(contour::input::Win32CapsLockBit | contour::input::Win32NumLockBit)
            .contains(LockKey::CapsLock));
    STATIC_CHECK(
        contour::input::win32LockKeysOf(contour::input::Win32CapsLockBit | contour::input::Win32NumLockBit)
            .contains(LockKey::NumLock));
    STATIC_CHECK(contour::input::win32LockKeysOf(0).none());
    // Qt's own Windows bits (CapsLock 0x100, NumLock 0x200, ExtendedKey 0x01000000) are not the sampled ones.
    STATIC_CHECK(contour::input::win32LockKeysOf(0x01000700).none());
}

TEST_CASE("every keystroke reaches the Win32 input method", "[input][platform][win32]")
{
    CHECK(win32Platform()->inputMethodRouteFor({ .modifiers = 0, .virtualKey = 0 })
          == InputMethodRoute::ToInputMethod);
    CHECK(win32Platform()->inputMethodRouteFor({ .modifiers = MacLeftOption, .virtualKey = 0 })
          == InputMethodRoute::ToInputMethod);
}

TEST_CASE("a key lookup decides AltGr as the terminal does", "[input][platform][win32]")
{
    using contour::input::chordOfKeyPress;

    // A chrome binding on Ctrl+Alt+[ .
    auto mappings = contour::config::InputMappings {};
    mappings.charMappings.push_back(
        contour::config::CharInputMapping { .modes {},
                                            .modifiers = Modifiers { Modifier::Control, Modifier::Alt },
                                            .input = U'[',
                                            .binding = { contour::actions::OpenCommandPalette {} } });
    auto const lookUp = [&](std::u32string_view text) {
        auto const chord = chordOfKeyPress(*win32Platform(), '[', CtrlAlt, text);
        return contour::config::apply(mappings.charMappings, U'[', chord, uint8_t { 0 }) != nullptr;
    };

    // Swedish AltGr+8 is '[': Ctrl+Alt is the layout level, so the chord binding does not match.
    CHECK_FALSE(lookUp(U"["));
    // A genuine Ctrl+Alt+[ yields a control character, or nothing.
    CHECK(lookUp(U"\x1b"));
    CHECK(lookUp(U""));
}

TEST_CASE("only the live Windows layout knows a key's AltGr level", "[input][platform][win32]")
{
    using contour::input::AltGrLevel;
    using contour::input::ShiftLevel;
    auto const us = contour::input::makeWin32UsKeyboardLayout();
    CHECK(us->altGrLevelOf(NativeKeyCode { .virtualKey = 0x38 }, ShiftLevel::Unshifted)
          == AltGrLevel::Unknown);
    CHECK(us->altGrLevelOf(NativeKeyCode { .virtualKey = 0x4E }, ShiftLevel::Shifted) == AltGrLevel::Unknown);
#ifdef _WIN32
    auto const live = contour::input::makePlatformKeyboardLayout();
    // No virtual key: nothing to ask the layout about.
    CHECK(live->altGrLevelOf(NativeKeyCode {}, ShiftLevel::Unshifted) == AltGrLevel::Unknown);
    // No layout puts a character on Ctrl+Alt+F1.
    CHECK(live->altGrLevelOf(NativeKeyCode { .virtualKey = 0x70 }, ShiftLevel::Unshifted)
          == AltGrLevel::Empty);
#endif
}

TEST_CASE("the base layout key is read from the scan code, not the VK code", "[input][platform][win32]")
{
    auto const layout = contour::input::makeWin32UsKeyboardLayout();

    // The key a US keyboard calls C (scan code 0x2E), wherever the layout puts VK_C.
    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x43, .scanCode = 0x2E }) == U'c');
    // AZERTY: the key at the US Q position types 'a' and reports VK_A, but its base layout key is 'q'.
    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x41, .scanCode = 0x10 }) == U'q');
    CHECK(layout->baseLayoutKeyOf({ .scanCode = 0x02 }) == U'1');
    CHECK(layout->baseLayoutKeyOf({ .scanCode = 0x28 }) == U'\'');
    CHECK(layout->baseLayoutKeyOf({ .scanCode = 0x39 }) == U' ');
    // Function keys carry no character, and an extended scan code (keypad Divide, 0xE0 0x35) is not the
    // main block's '/' key.
    CHECK(layout->baseLayoutKeyOf({ .scanCode = 0x3B }) == 0);
    CHECK(layout->baseLayoutKeyOf({ .scanCode = 0x135 }) == 0);
}
