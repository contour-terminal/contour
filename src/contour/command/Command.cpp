// SPDX-License-Identifier: Apache-2.0
#include <contour/command/Command.hpp>
#include <contour/config/BlockActionEnums.hpp>

#include <vtbackend/core/Color.hpp>

#include <crispy/ASCII.hpp>

#include <core/Escape.hpp>
#include <core/Utils.hpp>

#include <format>
#include <ranges>
#include <string>
#include <string_view>

namespace contour::command
{

namespace
{
    /// True when @p ch begins a new word in an upper-camel-case identifier.
    ///
    /// Two ways to begin one: a capital right after a lower-case letter ("SplitVertical" breaks before
    /// 'V'), or a capital that ENDS a run of capitals by being followed by a lower-case letter
    /// ("VTMode" breaks before 'M'). A capital in the middle of a run does neither, which is what holds
    /// an acronym together ("ScreenshotVT" stays "Screenshot VT" and does not become "Screenshot V T").
    ///
    /// @param previous The character before @p ch, or '\0' at the start.
    /// @param ch       The character being considered.
    /// @param next     The character after @p ch, or '\0' at the end.
    [[nodiscard]] constexpr bool startsWord(char previous, char ch, char next) noexcept
    {
        if (!crispy::ascii::isUpper(ch))
            return false;
        if (crispy::ascii::isLower(previous))
            return true;
        return crispy::ascii::isUpper(previous) && crispy::ascii::isLower(next);
    }

    /// What a block action's own arguments add to its identity, beside the block it addresses.
    struct OwnArguments
    {
        std::string id;      ///< Appended to the id.
        std::string name;    ///< Put before the title's parenthesis, e.g. ": wl-copy".
        std::string details; ///< Appended inside the title's parenthesis, e.g. ", tab".
    };

    /// A block action's own arguments: none, for most.
    template <actions::CommandBlockActionConcept BlockAction>
    [[nodiscard]] OwnArguments ownArguments(BlockAction const& /*action*/)
    {
        return {};
    }

    /// OpenCommandOutput's program, placement and format: every one changes what runs, or what it shows,
    /// so none of them may collapse two rows.
    [[nodiscard]] OwnArguments ownArguments(actions::OpenCommandOutput const& action)
    {
        auto const placement = config::configEnumToken(action.placement);
        return { .id = std::format(":{}:{}:{}",
                                   placement,
                                   action.format ? config::configEnumToken(*action.format)
                                                 : std::string_view {},
                                   action.program),
                 .name = action.program.empty() ? std::string {} : std::format(": {}", action.program),
                 .details = std::format(", {}", placement) };
    }

    /// What a block action adds to its command identity: nothing for its defaults, else every argument --
    /// a pinned row and an unpinned one are different commands.
    /// @param action The action.
    /// @return The id and title suffixes; both empty for the defaults.
    template <actions::CommandBlockActionConcept BlockAction>
    [[nodiscard]] CommandArguments blockArguments(BlockAction const& action)
    {
        if (action == BlockAction {})
            return {};
        auto const own = ownArguments(action);
        auto address = std::string { config::configEnumToken(action.target) };
        auto details = address;
        if constexpr (requires { action.part; })
        {
            auto const part = config::configEnumToken(action.part);
            address = std::format("{}:{}", address, part);
            details = std::format("{}, {}", part, details);
        }
        return { .id = std::format("{}:{}{}", address, action.block.value, own.id),
                 .title = std::format("{} ({}{})", own.name, details, own.details) };
    }
} // namespace

std::string splitCamelCase(std::string_view identifier)
{
    auto result = std::string {};
    result.reserve(identifier.size() + 8);

    for (auto const index: std::views::iota(std::size_t { 0 }, identifier.size()))
    {
        auto const previous = index > 0 ? identifier[index - 1] : '\0';
        auto const next = index + 1 < identifier.size() ? identifier[index + 1] : '\0';
        if (index > 0 && startsWord(previous, identifier[index], next))
            result += ' ';
        result += identifier[index];
    }

    return result;
}

namespace
{
    /// The next direction is the default, so it keeps the plain id; previous is a command of its own.
    [[nodiscard]] CommandArguments cycleArguments(actions::CycleDirection direction)
    {
        if (direction == actions::CycleDirection::Next)
            return {};
        return { .id = std::format("{}", direction), .title = std::format(" {}", direction) };
    }

    /// A daemon reference is part of the identity, with its kind: a local daemon and a host may share a name.
    [[nodiscard]] CommandArguments daemonArguments(actions::DaemonRef const& daemon)
    {
        auto const kind = daemon.kind == actions::DaemonRefKind::Host ? "host" : "name";
        return { .id = std::format("{}:{}", kind, daemon.name), .title = std::format(": {}", daemon.name) };
    }
} // namespace

CommandArguments commandArguments(actions::Action const& action)
{
    // One visitor, both facets (see CommandArguments). Every action carrying an argument names it here;
    // every action that does not falls into the generic tail and gets none — so its id is just its name
    // and its title is just its words.
    //
    // NB: this cannot delegate to std::formatter<Action>. That formatter renders an action for a LOG
    // (PasteClipboard prints as "PasteClipboard" whether or not it strips), and an identity that drops
    // an argument would collapse two commands that do different things onto one row.
    using namespace actions;
    return std::visit(
        core::Overloaded {
            [](ChangeProfile const& a) -> CommandArguments {
                return { .id = a.name, .title = std::format(": {}", a.name) };
            },
            [](CreateSelection const& a) -> CommandArguments {
                return { .id = a.delimiters, .title = std::format(": {}", a.delimiters) };
            },
            [](HintMode const& a) -> CommandArguments {
                // The scope belongs in the id: two mappings that differ only by it are two commands.
                return { .id = std::format("{}:{}:{}", a.patterns, a.hintAction, a.scope),
                         .title = std::format(": {} ({}, {})", a.patterns, a.hintAction, a.scope) };
            },
            [](SendChars const& a) -> CommandArguments {
                return { .id = a.chars, .title = std::format(": {}", core::escape(a.chars)) };
            },
            [](WriteScreen const& a) -> CommandArguments {
                return { .id = a.chars, .title = std::format(": {}", core::escape(a.chars)) };
            },
            [](MoveTabTo const& a) -> CommandArguments {
                return { .id = std::format("{}", a.position), .title = std::format(" {}", a.position) };
            },
            [](SwitchToTab const& a) -> CommandArguments {
                return { .id = std::format("{}", a.position), .title = std::format(" {}", a.position) };
            },
            [](ResizePane const& a) -> CommandArguments {
                return { .id = std::format("{}:{}", a.direction, a.percent),
                         .title = std::format(" {} ({}%)", a.direction, a.percent) };
            },
            [](LaunchLayout const& a) -> CommandArguments {
                return { .id = a.name, .title = std::format(": {}", a.name) };
            },
            [](AttachToHost const& a) -> CommandArguments {
                return { .id = a.name, .title = std::format(": {}", a.name) };
            },
            [](SwitchToWorkspace const& a) -> CommandArguments {
                return { .id = std::format("{}", a.index), .title = std::format(" {}", a.index) };
            },
            [](OpenWorkspace const& a) -> CommandArguments {
                return { .id = std::format("{}", a.index), .title = std::format(" {}", a.index) };
            },
            [](MoveTabToWorkspace const& a) -> CommandArguments {
                return { .id = std::format("{}", a.index), .title = std::format(" {}", a.index) };
            },
            [](MoveToTab const& a) -> CommandArguments {
                return { .id = std::format("{}.{}", a.workspace, a.tab),
                         .title = std::format(" {}.{}", a.workspace, a.tab) };
            },
            [](CycleWorkspace const& a) -> CommandArguments { return cycleArguments(a.direction); },
            [](CycleDaemon const& a) -> CommandArguments { return cycleArguments(a.direction); },
            [](SwitchToDaemon const& a) -> CommandArguments { return daemonArguments(a.daemon); },
            [](OpenDaemon const& a) -> CommandArguments { return daemonArguments(a.daemon); },
            [](ExtensionAction const& a) -> CommandArguments {
                return { .id = std::format("{}:{}", a.extension, a.id),
                         .title = std::format(": {} {}", a.extension, a.id) };
            },
            [](ColorActionConcept auto const& a) -> CommandArguments {
                // Colorless is the DEFAULT (it opens the picker), so it carries no arguments: the row
                // keeps the plain "SetTabColor"/"SetWorkspaceColor" id, and the palette can offer it straight
                // from the catalog. A bound instance that names a color is a different command, and says so.
                if (!a.color)
                    return {};
                auto hex = vtbackend::formatColor(*a.color);
                auto title = std::format(": {}", hex);
                return { .id = std::move(hex), .title = std::move(title) };
            },
            [](SaveLayout const& a) -> CommandArguments {
                // A nameless SaveLayout opens the save-as prompt (the same shape as a colorless
                // SetTabColor above), so it carries no arguments: the row keeps the plain "SaveLayout"
                // id and the palette can offer it straight from the catalog. A bound instance that
                // already names a layout is a different command, and says so.
                if (a.name.empty())
                    return {};
                return { .id = a.name, .title = std::format(": {}", a.name) };
            },
            // The defaulted-argument actions. Their argument only enters the identity when it is NOT the
            // default, so the plain "PasteClipboard" id — and any MRU entry already written under it —
            // stays stable, while "PasteClipboard:strip" remains a distinct command.
            [](CopySelection const& a) -> CommandArguments {
                auto const defaults = CopySelection {};
                if (a.fallback == defaults.fallback)
                {
                    if (a.format == defaults.format)
                        return {};
                    return { .id = std::format("{}", a.format), .title = std::format(" as {}", a.format) };
                }
                return { .id = std::format("{}:{}", a.format, config::configEnumToken(a.fallback)),
                         .title = std::format(" as {}, else the last output", a.format) };
            },
            [](CommandBlockActionConcept auto const& a) -> CommandArguments { return blockArguments(a); },
            [](PasteClipboard const& a) -> CommandArguments {
                if (!a.strip)
                    return {};
                return { .id = "strip", .title = " (strip whitespace)" };
            },
            [](PasteSelection const& a) -> CommandArguments {
                if (!a.evaluateInShell)
                    return {};
                return { .id = "evaluate", .title = " (evaluate in shell)" };
            },
            [](NewTerminal const& a) -> CommandArguments {
                if (!a.profileName.has_value())
                    return {};
                return { .id = *a.profileName, .title = std::format(": {}", *a.profileName) };
            },
            [](OpenConfiguration const& a) -> CommandArguments {
                // The Settings window is the default; the file in an editor is a command of its own, titled
                // by its presentation row.
                if (a.target == ConfigurationTarget::SettingsWindow)
                    return {};
                return { .id = "editor", .title = {} };
            },
            [](ReloadConfig const& a) -> CommandArguments {
                if (!a.profileName.has_value())
                    return {};
                return { .id = *a.profileName, .title = std::format(": {}", *a.profileName) };
            },
            [](auto const&) -> CommandArguments { return {}; },
        },
        action);
}

std::string commandId(actions::Action const& action)
{
    auto const arguments = commandArguments(action);
    auto const actionName = actions::name(action);

    if (arguments.id.empty())
        return std::string(actionName);

    return std::format("{}:{}", actionName, arguments.id);
}

std::string presentedTitle(CommandPresentation const* presentation,
                           std::string_view actionName,
                           std::string_view argumentsTitle)
{
    if (presentation != nullptr && !presentation->title.empty())
        return std::string(presentation->title);
    return splitCamelCase(actionName) + std::string(argumentsTitle);
}

std::string commandTitle(actions::Action const& action)
{
    return presentedTitle(
        commandPresentation(commandId(action)), actions::name(action), commandArguments(action).title);
}

} // namespace contour::command
