// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/Actions.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/ModifierNames.hpp>
#include <contour/config/WindowControlStyle.hpp>

#include <vtbackend/input/InputGenerator.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

namespace contour::command
{

/// What a key binding is bound TO: a named key (F3, Enter, arrows) or a character ('P', '\\').
///
/// Mirrors the two halves of InputMappings — KeyInputMapping keys on vtbackend::Key,
/// CharInputMapping on char32_t — so one renderer can serve both without either caller unwrapping
/// its own binding first.
using ShortcutInput = std::variant<vtbackend::Key, char32_t>;

/// How a chord is spelled for the user.
enum class ShortcutStyle : uint8_t
{
    Text = 0,  ///< Spelled-out names joined by plus signs: "Ctrl+Shift+P".
    MacGlyphs, ///< Apple's modifier and key glyphs, unseparated: "⇧⌘P".
};

/// The style @p host's users expect: glyphs on macOS, spelled-out text elsewhere. For where the HOST's look
/// is meant (the window controls' chrome); the keyboard's own spelling is the KeyboardPlatformKind
/// overload's.
/// @param host The host to spell shortcuts for.
/// @return That host's shortcut style.
[[nodiscard]] constexpr ShortcutStyle shortcutStyleFor(config::HostPlatform host) noexcept
{
    switch (host)
    {
        case config::HostPlatform::MacOS: return ShortcutStyle::MacGlyphs;
        case config::HostPlatform::Windows:
        case config::HostPlatform::KdePlasma:
        case config::HostPlatform::Other: break;
    }
    return ShortcutStyle::Text;
}

/// The style @p kind's users expect: glyphs on macOS, spelled-out text elsewhere. For a decision that is
/// about the KEYBOARD (how its chords are spelled), not the window controls' look: that one is the
/// HostPlatform overload's.
/// @param kind The keyboard platform to spell shortcuts for.
/// @return That platform's shortcut style.
[[nodiscard]] constexpr ShortcutStyle shortcutStyleFor(config::KeyboardPlatformKind kind) noexcept
{
    switch (kind)
    {
        case config::KeyboardPlatformKind::Mac: return ShortcutStyle::MacGlyphs;
        case config::KeyboardPlatformKind::Win32:
        case config::KeyboardPlatformKind::Xkb: break;
    }
    return ShortcutStyle::Text;
}

/// The style the platform this was built for expects. @see shortcutStyleFor.
/// @return The platform's shortcut style.
[[nodiscard]] constexpr ShortcutStyle platformShortcutStyle() noexcept
{
    return shortcutStyleFor(config::BuildKeyboardPlatformKind);
}

/// Which of a command's chords a view shows, where the command has more than one.
enum class ChordPreference : uint8_t
{
    FirstBound = 0, ///< The first one bound, in config order then the built-in fallbacks'.
    CommandKey,     ///< One holding ⌘ (Modifier::Super), where any does: the chord a Mac menu shows.
};

/// The preference @p host's users expect: the ⌘ chord on macOS, the first bound elsewhere.
/// @param host The host the chords are shown on.
/// @return That host's preference.
[[nodiscard]] constexpr ChordPreference chordPreferenceFor(config::HostPlatform host) noexcept
{
    switch (host)
    {
        case config::HostPlatform::MacOS: return ChordPreference::CommandKey;
        case config::HostPlatform::Windows:
        case config::HostPlatform::KdePlasma:
        case config::HostPlatform::Other: break;
    }
    return ChordPreference::FirstBound;
}

/// The preference @p kind's users expect: the ⌘ chord on macOS, the first bound elsewhere.
/// @param kind The keyboard platform the chords are shown on.
/// @return That platform's preference.
[[nodiscard]] constexpr ChordPreference chordPreferenceFor(config::KeyboardPlatformKind kind) noexcept
{
    switch (kind)
    {
        case config::KeyboardPlatformKind::Mac: return ChordPreference::CommandKey;
        case config::KeyboardPlatformKind::Win32:
        case config::KeyboardPlatformKind::Xkb: break;
    }
    return ChordPreference::FirstBound;
}

/// The preference the platform this was built for expects. @see chordPreferenceFor.
/// @return The platform's chord preference.
[[nodiscard]] constexpr ChordPreference platformChordPreference() noexcept
{
    return chordPreferenceFor(config::BuildKeyboardPlatformKind);
}

/// One chord modifier and the name a UI shows it under.
///
/// Separate from vtbackend::ChordModifierTable on purpose: that table is the wire vocabulary and the
/// canonical config spelling ("Control"), this one is the user-facing vocabulary ("Ctrl"), and the
/// ORDER of the rows here is the order they are rendered in — the conventional Ctrl+Alt+Shift+Key,
/// not the bit order that std::formatter<Modifiers> would give ("Shift|Control").
///
/// The set contour.yml actually ACCEPTS is a third table, contour::ConfigModifierTable, which is
/// wider than either of these because it carries synonyms — including the "Ctrl" spelling this table
/// teaches the user. Keeping them in sync is what issue #1987 was about.
struct ShortcutModifierRow
{
    vtbackend::Modifier modifier; ///< The modifier bit.
    std::string_view name;        ///< Its display name.
    std::string_view glyph;       ///< Its ShortcutStyle::MacGlyphs symbol; empty when it has none.
};

/// The chord modifiers in display order, each with its display name.
///
/// Adding a modifier to a shortcut's rendering is adding a row here.
constexpr inline auto ShortcutModifierTable = std::array {
    ShortcutModifierRow { vtbackend::Modifier::Control, "Ctrl", "⌃" },
    ShortcutModifierRow { vtbackend::Modifier::Alt, "Alt", "⌥" },
    ShortcutModifierRow { vtbackend::Modifier::Shift, "Shift", "⇧" },
    ShortcutModifierRow { vtbackend::Modifier::Super, "Super", "⌘" },
    ShortcutModifierRow { vtbackend::Modifier::Hyper, "Hyper", "" },
    ShortcutModifierRow { vtbackend::Modifier::Meta, "Meta", "" },
};

static_assert(ShortcutModifierTable.size() == vtbackend::ChordModifierTable.size(),
              "every chord modifier must have a display name here: a modifier added to vtbackend's "
              "table but not to this one would silently stop rendering in the shortcut column");

static_assert(std::ranges::all_of(ShortcutModifierTable,
                                  [](auto const& row) {
                                      return row.modifier == config::ModifierWithoutConfigSpelling
                                             || config::parseModifierName(row.name) == row.modifier;
                                  }),
              "every name shown in the shortcut column must be a spelling contour.yml ACCEPTS: this "
              "table is what teaches a user how to write a chord, so a display name the config "
              "parser refuses sends them to a binding that silently never fires -- which is exactly "
              "what issue #1987 was. Add the spelling to contour::config::ConfigModifierTable as an alias.");

/// One named key and the symbol ShortcutStyle::MacGlyphs shows it as.
struct ShortcutKeyGlyphRow
{
    vtbackend::Key key;     ///< The key.
    std::string_view glyph; ///< Its symbol.
};

/// The keys that have a ShortcutStyle::MacGlyphs symbol; every other key keeps its name.
constexpr inline auto ShortcutKeyGlyphTable = std::array {
    ShortcutKeyGlyphRow { vtbackend::Key::Enter, "↩" },
    ShortcutKeyGlyphRow { vtbackend::Key::Escape, "⎋" },
    ShortcutKeyGlyphRow { vtbackend::Key::Tab, "⇥" },
    ShortcutKeyGlyphRow { vtbackend::Key::Backspace, "⌫" },
    ShortcutKeyGlyphRow { vtbackend::Key::Delete, "⌦" },
    ShortcutKeyGlyphRow { vtbackend::Key::LeftArrow, "←" },
    ShortcutKeyGlyphRow { vtbackend::Key::UpArrow, "↑" },
    ShortcutKeyGlyphRow { vtbackend::Key::RightArrow, "→" },
    ShortcutKeyGlyphRow { vtbackend::Key::DownArrow, "↓" },
    ShortcutKeyGlyphRow { vtbackend::Key::PageUp, "⇞" },
    ShortcutKeyGlyphRow { vtbackend::Key::PageDown, "⇟" },
    ShortcutKeyGlyphRow { vtbackend::Key::Home, "↖" },
    ShortcutKeyGlyphRow { vtbackend::Key::End, "↘" },
};

/// Renders a chord's modifiers the way a UI shows them: "Ctrl+Shift+" as text, "⌃⇧" as glyphs.
/// A modifier without a glyph keeps its "Name+" spelling in either style.
/// @param modifiers The chord modifiers (locks are not part of a binding and must not be passed).
/// @param style     How to spell them.
/// @return The rendered modifiers; empty when @p modifiers is.
[[nodiscard]] std::string modifiersText(vtbackend::Modifiers modifiers, ShortcutStyle style);

/// Renders a key chord the way a UI shows it, e.g. "Ctrl+Shift+P" or "Alt+Enter".
///
/// @param modifiers The chord modifiers (locks are not part of a binding and must not be passed).
/// @param input     The key or character the chord ends on.
/// @param style     How to spell it.
/// @return The rendered shortcut; just the key's own name when @p modifiers is empty ("F3").
[[nodiscard]] std::string shortcutText(vtbackend::Modifiers modifiers,
                                       ShortcutInput input,
                                       ShortcutStyle style);

/// A key chord: the modifiers held and the key or character it ends on.
struct ShortcutChord
{
    vtbackend::Modifiers modifiers {}; ///< The modifiers held.
    ShortcutInput input {};            ///< The key or character the chord ends on.
    [[nodiscard]] bool operator==(ShortcutChord const&) const = default;
};

/// A key of the find bar and the name a view asks for its spelling by.
struct FindBarShortcut
{
    std::string_view name {};          ///< What a view asks for it by.
    vtbackend::Modifiers modifiers {}; ///< The modifiers held.
    ShortcutInput input {};            ///< The key it ends on.
};

/// The find bar's keys, so its buttons' tooltips can show them as this host spells shortcuts. This table
/// only NAMES them: what the keys do is SearchBar.qml's own key handling, which does not read it, so a row
/// here changes a tooltip and never a binding.
inline constexpr auto FindBarShortcuts = std::array {
    FindBarShortcut { "FindPrevious",
                      vtbackend::Modifiers { vtbackend::Modifier::Shift },
                      ShortcutInput { vtbackend::Key::Enter } },
    FindBarShortcut { "FindNext", vtbackend::Modifiers {}, ShortcutInput { vtbackend::Key::Enter } },
    FindBarShortcut { "FindClose", vtbackend::Modifiers {}, ShortcutInput { vtbackend::Key::Escape } },
};

/// Command id (see commandId()) -> the chord that runs it.
using ChordIndex = std::unordered_map<std::string, ShortcutChord>;

/// Renders one of FindBarShortcuts' chords.
/// @param name  The row's name, e.g. "FindNext".
/// @param style How to spell it.
/// @return The rendered shortcut; nullopt when no row has that name.
[[nodiscard]] std::optional<std::string> findBarShortcutText(std::string_view name, ShortcutStyle style);

/// Renders @p chord the way shortcutText(modifiers, input, style) does.
/// @param chord The chord.
/// @param style How to spell it.
/// @return The rendered shortcut.
[[nodiscard]] std::string shortcutText(ShortcutChord const& chord, ShortcutStyle style);

/// Indexes every single-action key/char binding in @p mappings by the id of the command it runs; the
/// first binding of a command wins, unless @p preference prefers a later one. This is the primitive
/// shortcutIndex() renders.
/// @param mappings   The configured input mappings.
/// @param preference Which chord to show where a command has several.
/// @return Command id -> chord.
[[nodiscard]] ChordIndex chordIndex(config::InputMappings const& mappings,
                                    ChordPreference preference = platformChordPreference());

/// @copydoc chordIndex(config::InputMappings const&, ChordPreference)
///
/// Then the enabled built-in fallback rows @p config leaves unbound, as shortcutIndex(config, style) does.
/// @param config The configuration.
[[nodiscard]] ChordIndex chordIndex(config::Config const& config, ChordPreference preference);

/// @copydoc chordIndex(config::Config const&, ChordPreference)
/// The preference is the one the configuration's own keyboard platform expects (@see chordPreferenceFor), and
/// the built-in fallback rows are that platform's: a Primary row shows as ⌘ on macOS, Ctrl+Shift elsewhere.
[[nodiscard]] ChordIndex chordIndex(config::Config const& config);

/// Indexes every key/char binding in @p mappings by the id of the command it runs, so a view can ask
/// "what is the shortcut for this command?" in one lookup rather than re-scanning the bindings.
///
/// Mouse bindings are deliberately absent: a command palette teaches KEYBOARD shortcuts, and showing
/// "Ctrl+Left-click" in the shortcut column would not tell the user anything they can type.
///
/// A binding runs a LIST of actions; only single-action bindings are indexed, because a chord that
/// fires three actions is not the shortcut for any one of them. When several bindings run the same
/// command, the first wins (config order), so the rendering is stable.
///
/// @param mappings The configured input mappings.
/// @param style    How to spell the chords.
/// @return Command id (see commandId()) -> rendered shortcut.
[[nodiscard]] std::unordered_map<std::string, std::string> shortcutIndex(
    config::InputMappings const& mappings, ShortcutStyle style);

/// @copydoc shortcutIndex(config::InputMappings const&, ShortcutStyle)
///
/// Indexes the built-in fallback rows @p config enables after the user's own bindings, so a built-in
/// chord such as Ctrl+Shift+G is advertised too. A fallback row whose chord the user's table binds is
/// left out: the user's binding is found first, so that chord never reaches the fallback.
/// @param config The configuration: its input mappings and the options that enable fallback rows.
/// @param style  How to spell the chords.
[[nodiscard]] std::unordered_map<std::string, std::string> shortcutIndex(config::Config const& config,
                                                                         ShortcutStyle style);

/// How links are opened, for the settings page: "Ctrl+Click (Shift+Ctrl+Click inside applications that use
/// the mouse)". Spelled as the shortcut column spells a chord.
/// @param config The loaded configuration: its FollowHyperlink mouse binding and bypass modifiers.
/// @param style  How to spell the modifiers.
/// @return The gesture, spelled for a user.
[[nodiscard]] std::string describeLinkGesture(config::Config const& config, ShortcutStyle style);

/// The link pill's hint: how a click opens the link under the pointer, "⌘-click to open" or
/// "Ctrl+Click to open". Rendered from the configured binding, never written as a literal.
/// @param follow The FollowHyperlink binding's modifiers; nullopt when no binding follows links.
/// @param bypass What a click needs on top of @p follow: the bypass modifiers while an application takes the
///               mouse, none otherwise.
/// @param style  How to spell the modifiers.
/// @return The hint; empty when no binding follows links.
[[nodiscard]] std::string linkOpenHint(std::optional<vtbackend::Modifiers> follow,
                                       vtbackend::Modifiers bypass,
                                       ShortcutStyle style);

/// One match mode and the words a bindings list shows it under, set and unset.
struct MatchModeWordsRow
{
    vtbackend::MatchModes::Flag flag; ///< The mode.
    std::string_view whenEnabled;     ///< What a binding that needs the mode set reads as.
    std::string_view whenDisabled;    ///< What a binding that needs it unset reads as.
};

/// The match modes in the order a bindings list names them, each in words: what `~AltScreen` and
/// `Insert|Select` say, for a reader who never wrote an `input_mapping:`. Adding a mode is adding a row.
constexpr inline auto MatchModeWordsTable = std::array {
    MatchModeWordsRow {
        vtbackend::MatchModes::AlternateScreen, "Full-screen app", "Not in a full-screen app" },
    MatchModeWordsRow { vtbackend::MatchModes::AppCursor, "Application cursor keys", "Normal cursor keys" },
    MatchModeWordsRow { vtbackend::MatchModes::AppKeypad, "Application keypad", "Normal keypad" },
    MatchModeWordsRow { vtbackend::MatchModes::Insert, "Insert mode", "Vi mode" },
    MatchModeWordsRow { vtbackend::MatchModes::Select, "Selecting", "Not selecting" },
    MatchModeWordsRow { vtbackend::MatchModes::Search, "Searching", "Not searching" },
    MatchModeWordsRow { vtbackend::MatchModes::Trace, "Tracing", "Not tracing" },
    MatchModeWordsRow { vtbackend::MatchModes::BlockFocus, "A block has focus", "No block has focus" },
};

/// The modes a binding is limited to, in words: "Full-screen app", "Insert mode, Selecting".
/// @param modes The binding's match modes.
/// @return The words, comma-separated in the table's order; empty for a binding that applies always.
[[nodiscard]] std::string matchModesText(vtbackend::MatchModes modes);

/// One mouse button and the words a bindings list shows it under.
struct MouseButtonWordsRow
{
    vtbackend::MouseButton button; ///< The button, or the wheel's direction.
    std::string_view words;        ///< How it reads: "Left Click", "Wheel Up".
};

/// Every mouse button and wheel direction, in words.
constexpr inline auto MouseButtonWordsTable = std::array {
    MouseButtonWordsRow { vtbackend::MouseButton::Left, "Left Click" },
    MouseButtonWordsRow { vtbackend::MouseButton::Right, "Right Click" },
    MouseButtonWordsRow { vtbackend::MouseButton::Middle, "Middle Click" },
    MouseButtonWordsRow { vtbackend::MouseButton::Release, "Release" },
    MouseButtonWordsRow { vtbackend::MouseButton::WheelUp, "Wheel Up" },
    MouseButtonWordsRow { vtbackend::MouseButton::WheelDown, "Wheel Down" },
    MouseButtonWordsRow { vtbackend::MouseButton::WheelLeft, "Wheel Left" },
    MouseButtonWordsRow { vtbackend::MouseButton::WheelRight, "Wheel Right" },
};

/// Renders a mouse chord the way a bindings list shows it: "Ctrl+Left Click", or "⌘ Left Click" in glyphs.
/// @param modifiers The chord's modifiers.
/// @param button    The button.
/// @param style     How to spell the modifiers.
/// @return The rendered chord.
[[nodiscard]] std::string mouseChordText(vtbackend::Modifiers modifiers,
                                         vtbackend::MouseButton button,
                                         ShortcutStyle style);

} // namespace contour::command
