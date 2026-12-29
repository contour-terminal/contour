// SPDX-License-Identifier: Apache-2.0
//
// The chord -> "Ctrl+Shift+P" renderer that feeds the command palette's shortcut column.
//
// The column exists to TEACH: a user who ran a command from the palette should read off the chord and
// press it next time. So these tests care about the two ways that promise can be broken — rendering a
// chord the user cannot type, and attaching a chord to the wrong command.

#include <contour/command/Command.hpp>
#include <contour/command/Shortcut.hpp>
#include <contour/config/Config.hpp>
#include <contour/test/CoreFixtures.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

using namespace contour;
using namespace contour::command;
using vtbackend::Key;
using vtbackend::Modifier;
using vtbackend::Modifiers;

TEST_CASE("shortcutText renders a chord the way a user would type it", "[contour][palette]")
{
    SECTION("modifiers render in the conventional order, not the bit order")
    {
        // std::formatter<Modifiers> would give "Shift|Control" — ascending bit order, pipe-joined.
        // Neither is what a keyboard hint looks like, which is the whole reason this renderer exists.
        CHECK(shortcutText(Modifiers { Modifier::Control, Modifier::Shift },
                           ShortcutInput { U'P' },
                           ShortcutStyle::Text)
              == "Ctrl+Shift+P");
        CHECK(shortcutText(Modifiers { Modifier::Shift, Modifier::Control },
                           ShortcutInput { U'P' },
                           ShortcutStyle::Text)
              == "Ctrl+Shift+P");
    }

    SECTION("the order is fixed regardless of how the chord was assembled")
    {
        // The key keeps the name the config gives it ("LeftArrow", via std::formatter<Key>) rather
        // than a prettier synonym: reusing that vocabulary means the shortcut column also teaches the
        // user what to write in `input_mapping:` if they want to rebind it.
        auto const expected = std::string { "Ctrl+Alt+Shift+LeftArrow" };
        CHECK(shortcutText(Modifiers { Modifier::Shift, Modifier::Alt, Modifier::Control },
                           ShortcutInput { Key::LeftArrow },
                           ShortcutStyle::Text)
              == expected);
        CHECK(shortcutText(Modifiers { Modifier::Control, Modifier::Shift, Modifier::Alt },
                           ShortcutInput { Key::LeftArrow },
                           ShortcutStyle::Text)
              == expected);
    }

    SECTION("both halves of the input mappings render: a named key and a character")
    {
        CHECK(shortcutText(Modifiers { Modifier::Alt }, ShortcutInput { Key::Enter }, ShortcutStyle::Text)
              == "Alt+Enter");
        CHECK(shortcutText(Modifiers { Modifier::Control, Modifier::Shift },
                           ShortcutInput { U'T' },
                           ShortcutStyle::Text)
              == "Ctrl+Shift+T");
    }

    SECTION("an unmodified key is just the key")
    {
        CHECK(shortcutText(Modifiers {}, ShortcutInput { Key::F3 }, ShortcutStyle::Text) == "F3");
    }
}

TEST_CASE("shortcutIndex advertises the built-in chords the user's bindings leave free", "[contour][palette]")
{
    auto const openOutput = commandId(actions::OpenCommandOutput {});

    // Ctrl+Shift+G is in no default binding, so only the fallback table can name it.
    auto defaults = config::Config {};
    defaults.keyboardPlatformKind = config::KeyboardPlatformKind::Xkb;
    auto const index = shortcutIndex(defaults, ShortcutStyle::Text);
    REQUIRE(index.contains(openOutput));
    CHECK(index.at(openOutput) == "Ctrl+Shift+G");

    // A user binding of the same chord is found first, so the built-in one never runs.
    auto mappings = defaults.inputMappings.value();
    mappings.charMappings.push_back(
        config::CharInputMapping { .modes {},
                                   .modifiers { Modifier::Control, Modifier::Shift },
                                   .input = U'G',
                                   .binding = { actions::ScrollToTop {} } });
    auto shadowing = config::Config {};
    shadowing.keyboardPlatformKind = config::KeyboardPlatformKind::Xkb;
    shadowing.inputMappings = std::move(mappings);
    auto const shadowed = shortcutIndex(shadowing, ShortcutStyle::Text);
    CHECK_FALSE(shadowed.contains(openOutput));
}

TEST_CASE("shortcutIndex names the macOS defaults by Command", "[contour][palette]")
{
    auto const& defaults =
        config::defaultInputMappings(config::DefaultsEdition::Native2026, config::KeyboardPlatformKind::Mac);
    auto const index = shortcutIndex(defaults, ShortcutStyle::Text);

    REQUIRE(index.contains("CreateNewTab"));
    CHECK(index.at("CreateNewTab") == "Super+T");
    REQUIRE(index.contains("OpenCommandPalette"));
    CHECK(index.at("OpenCommandPalette") == "Super+P");
    // The menus show these: Control+Command+F goes full screen, Command+Y opens the URL hints.
    REQUIRE(index.contains("ToggleFullscreen"));
    CHECK(index.at("ToggleFullscreen") == "Ctrl+Super+F");
    auto const hints =
        std::ranges::find_if(index, [](auto const& entry) { return entry.first.starts_with("HintMode"); });
    REQUIRE(hints != index.end());
    CHECK(hints->second == "Super+Y");
}

TEST_CASE("shortcutIndex maps commands to the chord that runs them", "[contour][palette]")
{
    auto const& defaults =
        config::defaultInputMappings(config::DefaultsEdition::Native2026, config::KeyboardPlatformKind::Xkb);
    auto const index = shortcutIndex(defaults, ShortcutStyle::Text);

    SECTION("the default bindings are found under their command id")
    {
        REQUIRE(index.contains("CreateNewTab"));
        CHECK(index.at("CreateNewTab") == "Ctrl+Shift+T");

        REQUIRE(index.contains("SplitVertical"));
        CHECK(index.at("SplitVertical")
              == contour::test::paneChordText(
                  actions::SplitVertical {}, ShortcutStyle::Text, config::KeyboardPlatformKind::Xkb));

        // Every pane action the palette and the menus list shows the chord that runs it.
        for (auto const* id:
             { "SplitHorizontal", "FocusPaneLeft", "FocusPaneRight", "FocusPaneUp", "FocusPaneDown" })
            CHECK(index.contains(id));

        REQUIRE(index.contains("ToggleFullscreen"));
        CHECK(index.at("ToggleFullscreen") == "F11");

        // The palette's own chord, so opening the palette teaches you how to open the palette.
        REQUIRE(index.contains("OpenCommandPalette"));
        CHECK(index.at("OpenCommandPalette") == "Ctrl+Shift+P");
    }

    SECTION("a parameterized binding is indexed under its ARGUMENT-BEARING id")
    {
        // Alt+3 runs SwitchToTab{position:3}. Indexing it under a bare "SwitchToTab" would advertise
        // Alt+3 next to every tab in the list — telling the user that Alt+3 switches to tab 7.
        REQUIRE(index.contains("SwitchToTab:3"));
        CHECK(index.at("SwitchToTab:3") == "Alt+3");
        CHECK_FALSE(index.contains("SwitchToTab"));
    }

    SECTION("an action with no binding has no entry")
    {
        // Nothing binds these by default; the palette shows them with an empty shortcut column — and
        // being reachable at all despite having no chord is exactly the point of having a palette.
        CHECK_FALSE(index.contains("ClearHistoryAndReset"));
        CHECK_FALSE(index.contains("RenameTab"));
        CHECK_FALSE(index.contains("ResetConfig"));
    }

    SECTION("a multi-action chord is not advertised as any one command's shortcut")
    {
        // A chord that fires three actions is not "the" shortcut for any of them: pressing it would do
        // the other two as well, so putting it next to a single command would be a lie.
        auto mappings = config::InputMappings {};
        mappings.charMappings.push_back(
            config::CharInputMapping { .modes {},
                                       .modifiers { Modifier::Control },
                                       .input = U'Q',
                                       .binding = { actions::ScrollToTop {}, actions::CancelSelection {} } });

        auto const multi = shortcutIndex(mappings, ShortcutStyle::Text);
        CHECK_FALSE(multi.contains("ScrollToTop"));
        CHECK_FALSE(multi.contains("CancelSelection"));
    }

    SECTION("when a command is bound twice, the first binding wins")
    {
        // Otherwise the rendered hint would depend on hash/iteration order and could differ run to run.
        auto mappings = config::InputMappings {};
        mappings.charMappings.push_back(config::CharInputMapping { .modes {},
                                                                   .modifiers { Modifier::Control },
                                                                   .input = U'A',
                                                                   .binding = { actions::ScrollToTop {} } });
        mappings.charMappings.push_back(config::CharInputMapping { .modes {},
                                                                   .modifiers { Modifier::Control },
                                                                   .input = U'B',
                                                                   .binding = { actions::ScrollToTop {} } });

        auto const twice = shortcutIndex(mappings, ShortcutStyle::Text);
        CHECK(twice.at("ScrollToTop") == "Ctrl+A");
    }
}

TEST_CASE("describeLinkGesture spells the follow gesture as the shortcut column spells a chord",
          "[contour][links]")
{
    // Classic: the edition whose follow modifier is Ctrl on every platform (Native2026's is Command on
    // macOS).
    auto const classic = config::Config { .defaultsEdition = config::DefaultsEdition::Classic };
    CHECK(describeLinkGesture(classic, ShortcutStyle::Text)
          == "Ctrl+Click (Ctrl+Shift+Click inside applications that use the mouse)");
    CHECK(describeLinkGesture(
              contour::test::loadConfigFromYaml(
                  "input_mapping:\n  - { mods: [Alt], mouse: Left, action: FollowHyperlink }\n"),
              ShortcutStyle::Text)
          == "Alt+Click (Alt+Shift+Click inside applications that use the mouse)");
    CHECK(
        describeLinkGesture(contour::test::loadConfigFromYaml(
                                "input_mapping:\n  - { mods: [Alt], mouse: Left, action: PasteClipboard }\n"),
                            ShortcutStyle::Text)
            .starts_with("No mouse binding follows links"));
}

TEST_CASE("Shortcut.macGlyphs", "[command]")
{
    using vtbackend::Modifier;
    auto const cmdShift = Modifiers { Modifier::Super, Modifier::Shift };
    CHECK(shortcutText(cmdShift, ShortcutInput { U'P' }, ShortcutStyle::MacGlyphs) == "⇧⌘P");
    CHECK(
        shortcutText(Modifiers { Modifier::Control }, ShortcutInput { Key::Enter }, ShortcutStyle::MacGlyphs)
        == "⌃↩");
    CHECK(shortcutText(cmdShift, ShortcutInput { U'P' }, ShortcutStyle::Text) == "Shift+Super+P");
    // A modifier without a glyph falls back to its name, never vanishes.
    CHECK(shortcutText(Modifiers { Modifier::Hyper }, ShortcutInput { U'K' }, ShortcutStyle::MacGlyphs)
          == "Hyper+K");
    // A key without a glyph keeps its name.
    CHECK(shortcutText(Modifiers { Modifier::Alt }, ShortcutInput { Key::F3 }, ShortcutStyle::MacGlyphs)
          == "⌥F3");
}

TEST_CASE("Shortcut.keyGlyphTable", "[command]")
{
    for (auto const& row: ShortcutKeyGlyphTable)
        CHECK(shortcutText(Modifiers {}, ShortcutInput { row.key }, ShortcutStyle::MacGlyphs) == row.glyph);
    CHECK(shortcutText(Modifiers {}, ShortcutInput { Key::PageDown }, ShortcutStyle::MacGlyphs) == "⇟");
    CHECK(shortcutText(Modifiers {}, ShortcutInput { Key::Home }, ShortcutStyle::Text) == "Home");
}

TEST_CASE("Shortcut.indexAndLinkGestureFollowStyle", "[command]")
{
    auto const index = shortcutIndex(
        config::defaultInputMappings(config::DefaultsEdition::Native2026, config::KeyboardPlatformKind::Xkb),
        ShortcutStyle::MacGlyphs);
    CHECK(index.at("CreateNewTab") == "⌃⇧T");
    auto const classic = config::Config { .defaultsEdition = config::DefaultsEdition::Classic };
    CHECK(describeLinkGesture(classic, ShortcutStyle::MacGlyphs)
          == "⌃Click (⌃⇧Click inside applications that use the mouse)");
    // The Native2026 defaults follow links with Command on macOS.
    CHECK(describeLinkGesture(config::Config { .keyboardPlatformKind = config::KeyboardPlatformKind::Mac },
                              ShortcutStyle::MacGlyphs)
          == "⌘Click (⇧⌘Click inside applications that use the mouse)");
}

TEST_CASE("a Primary row renders per platform", "[command][shortcut]")
{
    using config::KeyboardPlatformKind;
    auto const spelled = [](KeyboardPlatformKind kind, std::string_view command) {
        auto const configuration = config::Config { .keyboardPlatformKind = kind };
        auto const chords = chordIndex(configuration);
        auto const found = chords.find(std::string { command });
        REQUIRE(found != chords.end());
        return shortcutText(found->second, shortcutStyleFor(kind));
    };

    SECTION("macOS spells Primary as Command, in glyphs")
    {
        CHECK(spelled(KeyboardPlatformKind::Mac, "CreateNewTab") == "⌘T");
        CHECK(spelled(KeyboardPlatformKind::Mac, "OpenCommandPalette") == "⌘P");
        CHECK(spelled(KeyboardPlatformKind::Mac, "ClosePane") == "⌘W");
        CHECK(spelled(KeyboardPlatformKind::Mac, "CloseTab") == "⇧⌘W");
    }

    SECTION("the desktop spells Primary as Ctrl+Shift, in words")
    {
        CHECK(spelled(KeyboardPlatformKind::Xkb, "CreateNewTab") == "Ctrl+Shift+T");
        CHECK(spelled(KeyboardPlatformKind::Win32, "CreateNewTab") == "Ctrl+Shift+T");
        CHECK(spelled(KeyboardPlatformKind::Xkb, "OpenCommandPalette") == "Ctrl+Shift+P");
        CHECK(spelled(KeyboardPlatformKind::Xkb, "ClosePane") == "Ctrl+Shift+W");
    }

    SECTION("the keyboard's style is the platform's, the window controls' the host's")
    {
        CHECK(shortcutStyleFor(KeyboardPlatformKind::Mac) == ShortcutStyle::MacGlyphs);
        CHECK(shortcutStyleFor(KeyboardPlatformKind::Xkb) == ShortcutStyle::Text);
        CHECK(shortcutStyleFor(KeyboardPlatformKind::Win32) == ShortcutStyle::Text);
        CHECK(shortcutStyleFor(config::HostPlatform::MacOS) == ShortcutStyle::MacGlyphs);
        CHECK(chordPreferenceFor(KeyboardPlatformKind::Mac) == ChordPreference::CommandKey);
        CHECK(chordPreferenceFor(KeyboardPlatformKind::Xkb) == ChordPreference::FirstBound);
    }
}

TEST_CASE("the palette names the workspace-cycling chords in every defaults edition", "[contour][palette]")
{
    using config::KeyboardPlatformKind;
    auto const next = commandId(actions::CycleWorkspace { .direction = actions::CycleDirection::Next });
    auto const previous =
        commandId(actions::CycleWorkspace { .direction = actions::CycleDirection::Previous });
    for (auto const edition: { config::DefaultsEdition::Classic, config::DefaultsEdition::Native2026 })
    {
        auto const spelled = [edition](KeyboardPlatformKind kind) {
            return shortcutIndex(config::Config { .defaultsEdition = edition, .keyboardPlatformKind = kind },
                                 shortcutStyleFor(kind));
        };
        for (auto const kind: { KeyboardPlatformKind::Xkb, KeyboardPlatformKind::Win32 })
        {
            auto const index = spelled(kind);
            REQUIRE(index.contains(next));
            REQUIRE(index.contains(previous));
            CHECK(index.at(next) == "Ctrl+Alt+PageDown");
            CHECK(index.at(previous) == "Ctrl+Alt+PageUp");
        }
        auto const mac = spelled(KeyboardPlatformKind::Mac);
        REQUIRE(mac.contains(next));
        REQUIRE(mac.contains(previous));
        CHECK(mac.at(next) == "⌃⌘↓");
        CHECK(mac.at(previous) == "⌃⌘↑");
    }
}

TEST_CASE("shortcutIndex is the chord index rendered", "[contour][palette]")
{
    auto const configs = std::array {
        config::Config {},
        config::Config { .defaultsEdition = config::DefaultsEdition::Classic },
    };
    for (auto const& cfg: configs)
    {
        auto const chords = chordIndex(cfg);
        for (auto const style: { ShortcutStyle::Text, ShortcutStyle::MacGlyphs })
        {
            auto const rendered = shortcutIndex(cfg, style);
            REQUIRE(rendered.size() == chords.size());
            for (auto const& [id, text]: rendered)
            {
                REQUIRE(chords.contains(id));
                CHECK(text == shortcutText(chords.at(id), style));
            }
        }
    }
}

TEST_CASE("linkOpenHint names the configured gesture", "[contour][palette]")
{
    using vtbackend::Modifier;
    CHECK(linkOpenHint(Modifiers { Modifier::Super }, Modifiers {}, ShortcutStyle::MacGlyphs)
          == "⌘-click to open");
    CHECK(linkOpenHint(Modifiers { Modifier::Control }, Modifiers {}, ShortcutStyle::Text)
          == "Ctrl+Click to open");
    // While an application takes the clicks, the hint names the bypass chord too.
    CHECK(linkOpenHint(Modifiers { Modifier::Super }, Modifiers { Modifier::Shift }, ShortcutStyle::MacGlyphs)
          == "⇧⌘-click to open");
    CHECK(linkOpenHint(Modifiers { Modifier::Control }, Modifiers { Modifier::Shift }, ShortcutStyle::Text)
          == "Ctrl+Shift+Click to open");
    // One set: the follow and bypass modifiers read in the table's order, and one held by both reads once.
    CHECK(linkOpenHint(Modifiers { Modifier::Control, Modifier::Shift },
                       Modifiers { Modifier::Shift },
                       ShortcutStyle::Text)
          == "Ctrl+Shift+Click to open");
    // No binding follows links: no hint at all.
    CHECK(linkOpenHint(std::nullopt, Modifiers {}, ShortcutStyle::Text).empty());
    CHECK(linkOpenHint(std::nullopt, Modifiers { Modifier::Shift }, ShortcutStyle::MacGlyphs).empty());
}

TEST_CASE("findBarShortcutText spells the find bar's own keys in either style", "[contour][palette]")
{
    CHECK(findBarShortcutText("FindPrevious", ShortcutStyle::Text) == "Shift+Enter");
    CHECK(findBarShortcutText("FindNext", ShortcutStyle::Text) == "Enter");
    CHECK(findBarShortcutText("FindClose", ShortcutStyle::Text) == "Escape");

    CHECK(findBarShortcutText("FindPrevious", ShortcutStyle::MacGlyphs) == "⇧↩");
    CHECK(findBarShortcutText("FindNext", ShortcutStyle::MacGlyphs) == "↩");
    CHECK(findBarShortcutText("FindClose", ShortcutStyle::MacGlyphs) == "⎋");

    CHECK_FALSE(findBarShortcutText("NoSuchKey", ShortcutStyle::Text).has_value());
}

TEST_CASE("matchModesText says the modes a binding needs in words", "[contour][settings]")
{
    using vtbackend::MatchModes;
    CHECK(matchModesText(MatchModes {}).empty());

    auto offAltScreen = MatchModes {};
    offAltScreen.disable(MatchModes::AlternateScreen);
    CHECK(matchModesText(offAltScreen) == "Not in a full-screen app");

    // In the table's order, whatever order they were set in, and never the config's spelling.
    auto insertOrSelect = MatchModes {};
    insertOrSelect.enable(MatchModes::Select);
    insertOrSelect.enable(MatchModes::Insert);
    auto const words = matchModesText(insertOrSelect);
    CHECK(words == "Insert mode, Selecting");
    CHECK(!words.contains('~'));
    CHECK(!words.contains('|'));
}

TEST_CASE("matchModesText names every mode, set and unset, apart", "[contour][settings]")
{
    // Two modes that read the same would make two different bindings look alike.
    for (auto const& row: MatchModeWordsTable)
    {
        CHECK(!row.whenEnabled.empty());
        CHECK(!row.whenDisabled.empty());
        CHECK(row.whenEnabled != row.whenDisabled);
        for (auto const& other: MatchModeWordsTable)
            if (other.flag != row.flag)
                CHECK(other.whenEnabled != row.whenEnabled);
    }
}

TEST_CASE("mouseChordText spells a mouse chord as the shortcut column spells a key", "[contour][settings]")
{
    using vtbackend::MouseButton;
    CHECK(mouseChordText(Modifiers {}, MouseButton::Right, ShortcutStyle::Text) == "Right Click");
    CHECK(mouseChordText(Modifiers { Modifier::Control }, MouseButton::Left, ShortcutStyle::Text)
          == "Ctrl+Left Click");
    CHECK(mouseChordText(Modifiers { Modifier::Super }, MouseButton::Left, ShortcutStyle::MacGlyphs)
          == "⌘ Left Click");
    CHECK(mouseChordText(Modifiers {}, MouseButton::WheelUp, ShortcutStyle::MacGlyphs) == "Wheel Up");
    // Every button has words of its own.
    for (auto const& row: MouseButtonWordsTable)
        CHECK(!row.words.empty());
}
