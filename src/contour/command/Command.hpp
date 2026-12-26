// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/Actions.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace contour::command
{

/// The palette group a command is listed under.
///
/// The first seven are the groups §3.10 of the redesign names; the last four follow the macOS menu
/// bar's menus, so that every catalogue action has a home. The display order is the palette's own
/// table (`PaletteGroups`), not this enum's.
enum class CommandCategory : std::uint8_t
{
    Pane = 0, ///< Splitting, focusing, moving and resizing panes.
    Tab,      ///< Creating, closing, moving and switching tabs.
    Window,   ///< The OS window: new window, full screen, minimise.
    Layouts,  ///< Saved layouts.
    Blocks,   ///< Shell-integration command blocks and their folds.
    Profiles, ///< Configured profiles.
    Hosts,    ///< Saved remote hosts.
    Daemons,  ///< Daemons and workspaces: switching a window between them.
    Edit,     ///< Selection, clipboard, hyperlinks and search.
    View,     ///< Font size, opacity and scrolling.
    Shell,    ///< The terminal session itself: resets, modes, screenshots, tracing.
    Contour,  ///< The application: configuration, about, quit.
};

/// The number of CommandCategory values.
inline constexpr std::size_t CommandCategoryCount = static_cast<std::size_t>(CommandCategory::Contour) + 1;

/// Where the palette lists a command.
enum class PalettePlacement : std::uint8_t
{
    /// A parameterised action's instance is a child of its action's drill-in row, found by its argument
    /// ("Change Profile › dark"); any other command is a row of its own.
    UnderItsAction = 0,
    /// A row of its own, found by its title, whatever its action: a source that names each row itself
    /// ("Open Panel", over an ExtensionAction) would otherwise hide it behind the action's generic name.
    OnItsOwn,
};

/// What running a command costs the user if it was picked by mistake.
enum class CommandImpact : std::uint8_t
{
    Safe = 0,    ///< Undone by running another command, or harmless: focusing, splitting, copying.
    Destructive, ///< Loses something that cannot be brought back: closes a pane, a tab, the app; resets.
};

/// How a command is presented where the title derived from its catalogue name does not read as the
/// application names it elsewhere, and the other words it is found by.
///
/// One row per command id. The menus take their default titles from commandTitle(), which reads this
/// table, so a command's name in the palette and in the menu bar cannot drift apart.
struct CommandPresentation
{
    std::string_view id {};       ///< The command id the row describes (see commandId()).
    std::string_view title {};    ///< Its title in place of the derived one; empty keeps the derived one.
    std::string_view keywords {}; ///< Space-separated words the palette also finds it by; empty for none.
};

/// The presentation rows. A command without a row keeps its derived title and has no keywords.
inline constexpr auto CommandPresentations = std::array {
    CommandPresentation {
        .id = "OpenConfiguration", .title = "Settings…", .keywords = "preferences options configuration" },
    CommandPresentation { .id = "OpenConfiguration:editor",
                          .title = "Open Configuration File",
                          .keywords = "settings preferences edit file yaml" },
};

/// The presentation row of the command whose id is @p id.
/// @param id The command id.
/// @return The row, or null when the command has none.
[[nodiscard]] constexpr CommandPresentation const* commandPresentation(std::string_view id) noexcept
{
    auto const found = std::ranges::find(CommandPresentations, id, &CommandPresentation::id);
    return found != CommandPresentations.end() ? &*found : nullptr;
}

/// The title a command is presented by: its presentation row's, where that names one, else the action's
/// name split into words and followed by the arguments' title.
/// @param presentation The command's presentation row; null for none.
/// @param actionName The action's catalog name: `OpenConfiguration`.
/// @param argumentsTitle The title its arguments append: `: dark`; empty for none.
/// @return The title.
[[nodiscard]] std::string presentedTitle(CommandPresentation const* presentation,
                                         std::string_view actionName,
                                         std::string_view argumentsTitle);

/// One entry the command palette can offer.
///
/// A Command is an action made CONCRETE and nameable: the action itself plus the identity, title and
/// description a user picks it by. Several Commands may share an action kind — "Switch To Tab 1" and
/// "Switch To Tab 2" are two Commands over one SwitchToTab — which is exactly why the palette deals
/// in Commands and not in actions.
struct Command
{
    std::string id;    ///< Stable identity, persisted in the MRU. "SplitVertical", "ChangeProfile:dark".
    std::string title; ///< Display name, e.g. "Split Vertical", "Change Profile: dark".
    std::string description;                          ///< What it does; from the action catalog.
    actions::Action action;                           ///< What to run.
    CommandCategory category = CommandCategory::Pane; ///< The palette group, from the action's catalogue row.
    std::string argument {}; ///< The title's argument suffix ("dark", "3: vim"); empty when there is none.
    PalettePlacement placement = PalettePlacement::UnderItsAction; ///< Where the palette lists it.
    CommandImpact impact = CommandImpact::Safe; ///< Whether a mistaken run loses something.
    std::string_view keywords {}; ///< Space-separated words it is also found by (CommandPresentations).
};

/// A contributor of commands to the palette.
///
/// This is the dependency-injection seam of the palette: the action catalog, the user's key bindings
/// and the live application state (configured profiles, saved layouts, open tabs) are each just a
/// source. The palette itself knows none of them — it merges whatever sources it was handed. A sixth
/// kind of command is therefore a new class, not an edit to the palette.
class CommandSource
{
  public:
    CommandSource() = default;
    CommandSource(CommandSource&&) = default;
    CommandSource(CommandSource const&) = default;
    CommandSource& operator=(CommandSource&&) = default;
    CommandSource& operator=(CommandSource const&) = default;
    virtual ~CommandSource() = default;

    /// The commands this source currently offers.
    ///
    /// Re-queried every time the palette opens, so a source backed by live state (tabs, profiles)
    /// reports what is true NOW rather than what was true at startup.
    [[nodiscard]] virtual std::vector<Command> commands() const = 0;
};

/// The arguments an action carries, rendered for both of the ways the palette needs them.
///
/// Two facets, one visitor: an id must DISTINGUISH ("SwitchToTab:3" is not "SwitchToTab:4") and a
/// title must READ ("Switch To Tab 3"). Producing them from a single traversal is what keeps the two
/// from drifting — a new argument that reaches the id but not the title would give the user two
/// identical-looking rows that behave differently.
struct CommandArguments
{
    std::string id;    ///< Appended to the action's name after a ':'. Empty when the action carries none.
    std::string title; ///< Appended to the display title verbatim. Empty when the action carries none.
};

/// The arguments @p action carries.
///
/// @param action The action to inspect.
/// @return Its arguments, or two empty strings when it has none (the common case: most actions are
///         empty structs, and their id is simply their name).
[[nodiscard]] CommandArguments commandArguments(actions::Action const& action);

/// The stable identity of the command that runs @p action — the string persisted in the MRU.
///
/// It is the action's catalog name, plus its arguments when it carries any: "SplitVertical",
/// "ChangeProfile:dark", "SwitchToTab:3". Two actions get the same id exactly when running either
/// would do the same thing.
///
/// @param action The action to identify.
/// @return Its command id.
[[nodiscard]] std::string commandId(actions::Action const& action);

/// The display title of the command that runs @p action, e.g. "Split Vertical", "Switch To Tab 3".
///
/// Derived from the catalog name: the name is split at its camel-case humps ("SplitVertical" -> "Split
/// Vertical"), acronym runs are kept whole ("ScreenshotVT" -> "Screenshot VT"), and the action's
/// arguments are appended. A command with a CommandPresentations title takes that instead
/// ("OpenConfiguration" -> "Settings…", as the menu bar names it).
///
/// @param action The action to title.
/// @return Its display title.
[[nodiscard]] std::string commandTitle(actions::Action const& action);

/// Splits an upper-camel-case identifier into space-separated words.
///
/// A space is inserted before a capital that starts a word — one following a lower-case letter
/// ("SplitVertical" -> "Split Vertical"), or one that ends a run of capitals by being followed by a
/// lower-case letter ("VTMode" -> "VT Mode"). A capital in the middle of a run is left alone, which
/// is what keeps acronyms intact ("ScreenshotVT" -> "Screenshot VT", not "Screenshot V T").
///
/// @param identifier The identifier to split, e.g. "ToggleSplitOrientation".
/// @return Its words, space-separated, e.g. "Toggle Split Orientation".
[[nodiscard]] std::string splitCamelCase(std::string_view identifier);

} // namespace contour::command
