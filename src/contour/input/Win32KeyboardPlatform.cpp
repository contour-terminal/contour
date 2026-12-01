// SPDX-License-Identifier: Apache-2.0
#include <contour/input/KeyMapping.hpp>
#include <contour/input/KeyTranslation.hpp>
#include <contour/input/KeyboardPlatform.hpp>

#include <QtCore/QChar>

#include <algorithm>

namespace contour::input
{

namespace
{
    /// The first codepoint beyond the Basic Multilingual Plane. What Qt delivered as a surrogate pair is one
    /// such codepoint in a UTF-32 text, and a graphical one: nothing there is a control character.
    constexpr char32_t FirstSupplementaryCodepoint = 0x10000;

    /// The Qt modifier bits that together make Windows' AltGr key, or a Ctrl+Alt chord.
    constexpr auto CtrlAltBits =
        static_cast<uint32_t>(Qt::ControlModifier) | static_cast<uint32_t>(Qt::AltModifier);

    /// Windows: the lock toggles are sampled by the capture boundary into the Win32 lock bits (ORed into Qt's
    /// mask), and the AltGr key arrives as Ctrl+Alt -- a layout level, which must not reach the encoders as
    /// modifiers, or they would Ctrl-map an AltGr '[' into ESC.
    ///
    /// Nothing in here allocates: it runs on every keystroke.
    class Win32KeyboardPlatform final: public KeyboardPlatform
    {
      public:
        explicit Win32KeyboardPlatform(KeyboardLayout const& layout): _layout { layout } {}

        [[nodiscard]] KeyEvent normalize(NativeKeyEvent const& event) const override
        {
            if (event.origin == KeyEventOrigin::InputMethodCommit)
                return detail::inputMethodCommitOf(event, win32LockKeysOf(event.nativeModifiers));

            auto chord = chordOf(qtModifiersOf(event.qtModifiers));
            if (ctrlAltRoleOf(event.qtModifiers, altGrLevelFor(event), event.text) == CtrlAltRole::AltGr)
                chord = chord.without(AltGrEquivalent);

            auto const modifiers =
                vtbackend::KeyboardModifiers { chord, win32LockKeysOf(event.nativeModifiers) };
            return detail::translateEvent(event, modifiers, _layout);
        }

        /// Every keystroke reaches the input method on Windows: no modifier there means Alt on one side and
        /// composes on the other.
        [[nodiscard]] InputMethodRoute inputMethodRouteFor(NativeChord const& /*chord*/) const override
        {
            return InputMethodRoute::ToInputMethod;
        }

      private:
        /// @return What the layout holds on the event's key at AltGr, asked only when Ctrl and Alt are both
        ///         held; Unknown otherwise, which ctrlAltRoleOf ignores without both.
        [[nodiscard]] AltGrLevel altGrLevelFor(NativeKeyEvent const& event) const noexcept
        {
            if ((event.qtModifiers & CtrlAltBits) != CtrlAltBits)
                return AltGrLevel::Unknown;
            auto const shift = (event.qtModifiers & static_cast<uint32_t>(Qt::ShiftModifier)) != 0
                                   ? ShiftLevel::Shifted
                                   : ShiftLevel::Unshifted;
            return _layout.altGrLevelOf(
                { .virtualKey = event.nativeVirtualKey, .scanCode = event.nativeScanCode }, shift);
        }

        static constexpr auto AltGrEquivalent =
            vtbackend::Modifiers { vtbackend::Modifier::Alt, vtbackend::Modifier::Control };

        KeyboardLayout const& _layout;
    };
} // namespace

CtrlAltRole ctrlAltRoleOf(uint32_t qtModifiers, AltGrLevel level, std::u32string_view text) noexcept
{
    if ((qtModifiers & CtrlAltBits) != CtrlAltBits)
        return CtrlAltRole::Chord;

    switch (level)
    {
        case AltGrLevel::Character: return CtrlAltRole::AltGr;
        case AltGrLevel::Empty: return CtrlAltRole::Chord;
        case AltGrLevel::Unknown: break;
    }

    // The layout cannot tell. A control character -- Ctrl+Alt+Esc yields 0x1B -- is a chord's product, not a
    // layout's. A layout may yield several characters (a ligature, or a dead key that did not combine).
    auto const isGraphical = [](char32_t ch) {
        return ch >= FirstSupplementaryCodepoint || (QChar::isPrint(ch) && ch != U' ');
    };
    return !text.empty() && std::ranges::all_of(text, isGraphical) ? CtrlAltRole::AltGr : CtrlAltRole::Chord;
}

std::unique_ptr<KeyboardPlatform> detail::makeWin32KeyboardPlatform(KeyboardLayout const& layout)
{
    return std::make_unique<Win32KeyboardPlatform>(layout);
}

} // namespace contour::input
