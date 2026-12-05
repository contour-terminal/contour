// SPDX-License-Identifier: Apache-2.0
//
// The macOS normalizer, on any host: the Option rule per side, ⌘ as the application modifier, and which
// keystrokes skip the input method.

#include <contour/config/KeyboardPlatformKind.hpp>
#include <contour/config/OptionAsAlt.hpp>
#include <contour/input/KeyboardLayout.hpp>
#include <contour/input/KeyboardPlatform.hpp>
#include <contour/session/KeyCharacterizationRows.hpp>

#include <QtCore/Qt>

#include <catch2/catch_test_macros.hpp>

namespace
{
using contour::config::KeyboardPlatformKind;
using contour::config::OptionAsAlt;
using contour::config::OptionKeySide;
using contour::input::AppModifier;
using contour::input::InputMethodRoute;
using contour::input::NativeKeyEvent;
using vtbackend::Key;
using vtbackend::Modifier;
using namespace contour::test::keybits;

/// @return The Mac normalizer under @p setting, reading key codes as a US ANSI keyboard does.
[[nodiscard]] std::unique_ptr<contour::input::KeyboardPlatform> macPlatform(OptionAsAlt setting)
{
    static auto const layout = contour::input::makeMacUsAnsiKeyboardLayout();
    return contour::input::makeKeyboardPlatform(
        KeyboardPlatformKind::Mac, { .optionAsAlt = setting }, *layout);
}

constexpr auto MacKeyE = uint32_t { 0x0e }; // kVK_ANSI_E
} // namespace

TEST_CASE("optionKeySideOf reads macOS's device-dependent Option bits", "[input][platform][mac]")
{
    using contour::input::optionKeySideOf;

    STATIC_CHECK(optionKeySideOf(0x20) == OptionKeySide::Left);
    STATIC_CHECK(optionKeySideOf(0x40) == OptionKeySide::Right);
    STATIC_CHECK(optionKeySideOf(0x60) == OptionKeySide::Both);
    // The device-independent Option flag says Option is held, not which one.
    STATIC_CHECK(optionKeySideOf(0x80000) == OptionKeySide::None);
    STATIC_CHECK(optionKeySideOf(0) == OptionKeySide::None);
    // The other device bits around them are not Option keys.
    STATIC_CHECK(optionKeySideOf(0x80000 | 0x20 | 0x01 | 0x08) == OptionKeySide::Left);
    STATIC_CHECK(optionKeySideOf(0x80000 | 0x40 | 0x02 | 0x10) == OptionKeySide::Right);
}

TEST_CASE("Option as Alt is per side", "[input][platform][mac]")
{
    for (auto const setting: { OptionAsAlt::Off, OptionAsAlt::Left, OptionAsAlt::Right, OptionAsAlt::Both })
    {
        for (auto const& [side, bits]: { std::pair { OptionKeySide::Left, MacLeftOption },
                                         std::pair { OptionKeySide::Right, MacRightOption } })
        {
            INFO("setting " << static_cast<int>(setting) << ", side " << static_cast<int>(side));
            auto const event =
                macPlatform(setting)->normalize(NativeKeyEvent { .qtKey = Qt::Key_E,
                                                                 .text = U"é",
                                                                 .qtModifiers = Alt,
                                                                 .nativeModifiers = bits,
                                                                 .nativeVirtualKey = MacKeyE });
            auto const isAlt =
                contour::config::optionKeyRole(setting, side) == contour::config::OptionKeyRole::Alt;
            CHECK(event.modifiers.chord.test(Modifier::Alt) == isAlt);
            // Alt sends the key's own letter; a composing Option key sends what it composed.
            CHECK(event.text == (isAlt ? U"e" : U"é"));
            CHECK(event.altSide == side);
        }
    }
}

TEST_CASE("an unnamed Option key stays Alt on keys that type nothing", "[input][platform][mac]")
{
    auto const platform = macPlatform(OptionAsAlt::Off);

    auto const left =
        platform->normalize({ .qtKey = Qt::Key_Left, .qtModifiers = Alt, .nativeModifiers = MacLeftOption });
    CHECK(left.key == Key::LeftArrow);
    CHECK(left.modifiers.chord == vtbackend::Modifiers { Modifier::Alt });

    auto const enter = platform->normalize(
        { .qtKey = Qt::Key_Return, .text = U"\r", .qtModifiers = Alt, .nativeModifiers = MacLeftOption });
    CHECK(enter.key == Key::Enter);
    CHECK(enter.modifiers.chord == vtbackend::Modifiers { Modifier::Alt });

    // And on a key that composes, it composes: Option+1 types ¡, with no Alt left in the chord.
    auto const inverted = platform->normalize(
        { .qtKey = Qt::Key_1, .text = U"¡", .qtModifiers = Alt, .nativeModifiers = MacLeftOption });
    CHECK(inverted.text == U"¡");
    CHECK(inverted.modifiers.chord.none());
}

TEST_CASE("a named Option key's dead key sends its letter as Alt", "[input][platform][mac]")
{
    // A dead key types nothing: the letter is the Qt key's, in the case Shift and CapsLock say.
    auto const platform = macPlatform(OptionAsAlt::Left);
    auto const dead = platform->normalize({ .qtKey = Qt::Key_E,
                                            .qtModifiers = Alt,
                                            .nativeModifiers = MacLeftOption,
                                            .nativeVirtualKey = MacKeyE });
    CHECK(dead.text == U"e");
    CHECK(dead.modifiers.chord == vtbackend::Modifiers { Modifier::Alt });

    auto const capsLocked = platform->normalize({ .qtKey = Qt::Key_E,
                                                  .qtModifiers = Alt,
                                                  .nativeModifiers = MacLeftOption | MacCapsLock,
                                                  .nativeVirtualKey = MacKeyE });
    CHECK(capsLocked.text == U"E");
}

TEST_CASE("Command is the application modifier", "[input][platform][mac]")
{
    auto const platform = macPlatform(OptionAsAlt::Off);

    auto const command = platform->normalize(
        { .qtKey = Qt::Key_C, .text = U"c", .qtModifiers = Meta, .nativeVirtualKey = 0x08 });
    CHECK(command.appModifier == AppModifier::Held);
    CHECK(command.modifiers.chord == vtbackend::Modifiers { Modifier::Super });

    auto const control = platform->normalize(
        { .qtKey = Qt::Key_C, .text = U"\x03", .qtModifiers = Ctrl, .nativeVirtualKey = 0x08 });
    CHECK(control.appModifier == AppModifier::Absent);
}

TEST_CASE("the input method is bypassed only for an Option key acting as Alt", "[input][platform][mac]")
{
    auto const left = macPlatform(OptionAsAlt::Left);
    CHECK(left->inputMethodRouteFor({ .modifiers = MacLeftOption, .virtualKey = 0 })
          == InputMethodRoute::Bypass);
    CHECK(left->inputMethodRouteFor({ .modifiers = MacRightOption, .virtualKey = 0 })
          == InputMethodRoute::ToInputMethod);
    CHECK(left->inputMethodRouteFor({ .modifiers = 0, .virtualKey = 0 }) == InputMethodRoute::ToInputMethod);
    // Option without side bits says Option is held, not which: nothing named is known to be down.
    CHECK(left->inputMethodRouteFor({ .modifiers = MacOption, .virtualKey = 0 })
          == InputMethodRoute::ToInputMethod);

    CHECK(macPlatform(OptionAsAlt::Off)->inputMethodRouteFor({ .modifiers = MacLeftOption, .virtualKey = 0 })
          == InputMethodRoute::ToInputMethod);
    CHECK(
        macPlatform(OptionAsAlt::Both)->inputMethodRouteFor({ .modifiers = MacRightOption, .virtualKey = 0 })
        == InputMethodRoute::Bypass);

    // No other platform has a keystroke to keep from its input method.
    for (auto const kind: { KeyboardPlatformKind::Xkb, KeyboardPlatformKind::Win32 })
        CHECK(contour::input::makeKeyboardPlatform(
                  kind, { .optionAsAlt = OptionAsAlt::Both }, *contour::input::makeXkbKeyboardLayout({}))
                  ->inputMethodRouteFor({ .modifiers = MacLeftOption, .virtualKey = 0 })
              == InputMethodRoute::ToInputMethod);
}

TEST_CASE("Control+Command with a vertical arrow normalizes to the chord CycleWorkspace is bound to",
          "[input][platform][mac]")
{
    auto const platform = macPlatform(OptionAsAlt::Off);
    // Qt reports a Mac's arrow keys with the keypad modifier; the chord must not depend on it.
    for (auto const& [qtKey, key]:
         { std::pair { Qt::Key_Down, Key::DownArrow }, std::pair { Qt::Key_Up, Key::UpArrow } })
    {
        for (auto const keypad: { uint32_t { 0 }, Keypad })
        {
            INFO("key " << static_cast<int>(qtKey) << ", keypad " << keypad);
            auto const event = platform->normalize({ .qtKey = qtKey,
                                                     .text = {},
                                                     .qtModifiers = Ctrl | Meta | keypad,
                                                     .nativeVirtualKey = 0x7d });
            CHECK(event.key == key);
            CHECK(event.modifiers.chord == vtbackend::Modifiers { Modifier::Control, Modifier::Super });
        }
    }
}

TEST_CASE("the input method is bypassed for the chords macOS's input context swallows",
          "[input][platform][mac]")
{
    // StandardKeyBinding.dict's writing-direction chords (contour-terminal/contour#2356).
    using namespace contour::input;
    auto const platform = macPlatform(OptionAsAlt::Off);
    auto constexpr Space = uint32_t { 0x31 }; // kVK_Space
    auto constexpr KeyC = uint32_t { 0x08 };  // kVK_ANSI_C
    auto constexpr UpArrow = uint32_t { 0x7e };
    auto constexpr CtrlCmd = MacControlBit | MacCommandBit;
    auto constexpr CtrlOptCmd = MacControlBit | MacOptionBit | MacCommandBit;

    for (auto const key: { MacKeyDownArrow, MacKeyLeftArrow, MacKeyRightArrow })
        for (auto const flags: { CtrlCmd, CtrlOptCmd, CtrlCmd | MacLeftOption, CtrlOptCmd | MacRightOption })
        {
            INFO("key " << key << " flags " << flags);
            CHECK(platform->inputMethodRouteFor({ .modifiers = flags, .virtualKey = key })
                  == InputMethodRoute::Bypass);
        }

    // The arrows arrive with Function and NumericPad set, and every key may carry device-dependent bits
    // (here the left Control and Command keys): none of it changes the verdict.
    auto constexpr ArrowFlags = uint32_t { 0x00800000 | 0x00200000 };
    for (auto const key: { MacKeyDownArrow, MacKeyLeftArrow, MacKeyRightArrow })
        for (auto const device: { uint32_t { 0 }, uint32_t { 0x00000001 | 0x00000008 } })
        {
            INFO("key " << key << " device " << device);
            CHECK(platform->inputMethodRouteFor(
                      { .modifiers = ArrowFlags | CtrlCmd | device, .virtualKey = key })
                  == InputMethodRoute::Bypass);
            CHECK(platform->inputMethodRouteFor(
                      { .modifiers = ArrowFlags | CtrlOptCmd | device, .virtualKey = key })
                  == InputMethodRoute::Bypass);
        }

    // Everything else keeps its input method: the Character Viewer chord, a Command shortcut during
    // composition, and the arrows that reach the terminal anyway.
    CHECK(platform->inputMethodRouteFor({ .modifiers = CtrlCmd, .virtualKey = Space })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = MacCommandBit, .virtualKey = KeyC })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = MacCommandBit, .virtualKey = MacKeyDownArrow })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = CtrlCmd, .virtualKey = UpArrow })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = CtrlCmd | MacShiftBit, .virtualKey = MacKeyDownArrow })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = MacControlBit, .virtualKey = MacKeyDownArrow })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = MacOptionBit, .virtualKey = MacKeyDownArrow })
          == InputMethodRoute::ToInputMethod);
    CHECK(platform->inputMethodRouteFor({ .modifiers = 0, .virtualKey = MacKeyDownArrow })
          == InputMethodRoute::ToInputMethod);
}

TEST_CASE("the base layout key is the US ANSI key at the Carbon key code's position",
          "[input][platform][mac]")
{
    auto const layout = contour::input::makeMacUsAnsiKeyboardLayout();

    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x08 }) == U'c'); // kVK_ANSI_C
    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x29 }) == U';'); // kVK_ANSI_Semicolon
    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x7A }) == 0);    // kVK_F1
    CHECK(layout->baseLayoutKeyOf({ .virtualKey = 0x24 }) == 0);    // kVK_Return: a control character
}
