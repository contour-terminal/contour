// SPDX-License-Identifier: Apache-2.0
#include <contour/config/Config.hpp>
#include <contour/config/GeneratedProfile.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>

namespace contour::config
{

namespace
{
    /// The releases whose generated profile differs from the next one's in a value, oldest first. What was
    /// generated before 0.5.0 was a file written by hand, and is not recognised.
    enum class Release : uint8_t
    {
        Contour050 = 0, ///< 0.5.0 and 0.5.1.
        Contour060,     ///< 0.6.0 and 0.6.1.
        Contour062,     ///< 0.6.2 and 0.6.3.
        Contour070,     ///< 0.7.0.
        Contour080,     ///< 0.8.0.
        Current,        ///< This one.
    };

    /// How many releases there are.
    constexpr auto ReleaseCount = static_cast<int>(Release::Current) + 1;

    /// A default that an earlier release generated and this one does not.
    struct SupersededDefault
    {
        std::string_view key;   ///< The key's path in the profile.
        std::string_view value; ///< The value generated then, as leavesOf() spells it.
        Release lastShippedIn;  ///< The last release that generated it.
        /// The edition whose default it was. Releases up to 0.8.0 knew only what is now called Classic.
        DefaultsEdition edition = DefaultsEdition::Classic;
    };

    /// Every superseded default, those of one key oldest first. Changing a default, or removing a key, that
    /// a generated profile states takes a row here: without one, the files of the releases before are taken
    /// for hand-maintained. A default that changes for both editions takes one row for each.
    constexpr auto SupersededDefaults = std::array {
        SupersededDefault { .key = "show_title_bar", .value = "true", .lastShippedIn = Release::Contour062 },
        SupersededDefault {
            .key = "search_mode_switch", .value = "true", .lastShippedIn = Release::Contour070 },
        SupersededDefault {
            .key = "history.auto_scroll_on_update", .value = "true", .lastShippedIn = Release::Contour070 },
        SupersededDefault {
            .key = "scrollbar.position", .value = "Hidden", .lastShippedIn = Release::Contour070 },
        SupersededDefault { .key = "scrollbar.marks",
                            .value = "[failures, commands, user_marks]",
                            .lastShippedIn = Release::Contour080 },
        SupersededDefault { .key = "status_line.indicator.left",
                            .value = " {InputMode:Bold,Color=#FFFF00}"
                                     "{SearchPrompt:Left= │ }"
                                     "{TraceMode:Bold,Color=#FFFF00,Left= │ }"
                                     "{ProtectedMode:Bold,Left= │ }",
                            .lastShippedIn = Release::Contour050 },
        SupersededDefault { .key = "status_line.indicator.left",
                            .value = " {InputMode:Bold,Color=#FFFF00}"
                                     "{Tabs:ActiveColor=#FFFF00,Left= │ }"
                                     "{SearchPrompt:Left= │ }"
                                     "{TraceMode:Bold,Color=#FFFF00,Left= │ }"
                                     "{ProtectedMode:Bold,Left= │ }",
                            .lastShippedIn = Release::Contour060 },
        SupersededDefault { .key = "status_line.indicator.left",
                            .value = " {InputMode:Bold,Color=#FFFF00}"
                                     "{TraceMode:Bold,Color=#FFFF00,Left= │ }"
                                     "{Tabs:ActiveColor=#FFFF00,Left= │ }"
                                     "{ProtectedMode:Bold,Left= │ }"
                                     "{SearchPrompt:Left= │ }",
                            .lastShippedIn = Release::Contour070 },
        SupersededDefault { .key = "status_line.indicator.middle",
                            .value = "{Title:Left= « ,Right= » }",
                            .lastShippedIn = Release::Contour060 },
        // No release: only builds of master between 0.8.0 and 0.9.0 generated it. They count as 0.8.0, whose
        // other superseded defaults are Classic's.
        SupersededDefault { .key = "terminal_size.columns",
                            .value = "100",
                            .lastShippedIn = Release::Contour080,
                            .edition = DefaultsEdition::Native2026 },
    };

    /// The top-level keys every release above generated: a profile without one of them was not generated.
    constexpr auto AlwaysGeneratedKeys = std::array<std::string_view, 15> {
        "shell",       "terminal_size", "margins", "history",    "scrollbar",
        "mouse",       "permissions",   "font",    "cursor",     "normal_mode",
        "visual_mode", "status_line",   "colors",  "background", "bell",
    };

    /// The values of a YAML mapping, by the path of their key: `font.regular.family`.
    using Leaves = std::map<std::string, std::string, std::less<>>;

    /// @param node A value that is no mapping.
    /// @return Its text, whatever style it is written in; a sequence on one line.
    [[nodiscard]] std::string leafText(YAML::Node const& node)
    {
        if (node.IsScalar())
            return node.Scalar();
        if (!node.IsSequence())
            return YAML::Dump(node);
        auto text = std::string {};
        for (auto const& element: node)
        {
            if (!text.empty())
                text += ", ";
            text += leafText(element);
        }
        return std::format("[{}]", text);
    }

    /// Adds the values of @p node, which is at @p path, to @p leaves.
    void collectLeaves(YAML::Node const& node, std::string const& path, Leaves& leaves)
    {
        if (!node.IsMap())
        {
            leaves.emplace(path, leafText(node));
            return;
        }
        for (auto const& entry: node)
        {
            auto const key = leafText(entry.first);
            collectLeaves(entry.second, path.empty() ? key : std::format("{}.{}", path, key), leaves);
        }
    }

    /// @param node A profile's body.
    /// @return Its values.
    [[nodiscard]] Leaves leavesOf(YAML::Node const& node)
    {
        auto leaves = Leaves {};
        collectLeaves(node, {}, leaves);
        return leaves;
    }

    /// @return The value of @p key in @p leaves; nothing when they have none.
    [[nodiscard]] std::optional<std::string_view> valueOf(Leaves const& leaves, std::string_view key)
    {
        auto const found = leaves.find(key);
        return found != leaves.end() ? std::optional<std::string_view> { found->second } : std::nullopt;
    }

    /// What @p release generated for @p key under @p edition.
    /// @param current What this release generates under it.
    /// @return The value; nothing for a key it did not generate.
    [[nodiscard]] std::optional<std::string_view> generatedValue(Leaves const& current,
                                                                 std::string_view key,
                                                                 Release release,
                                                                 DefaultsEdition edition)
    {
        auto const superseded =
            std::ranges::find_if(SupersededDefaults, [&](SupersededDefault const& candidate) {
                return candidate.key == key && candidate.edition == edition
                       && release <= candidate.lastShippedIn;
            });
        return superseded != SupersededDefaults.end() ? std::optional { superseded->value }
                                                      : valueOf(current, key);
    }
} // namespace

SettingsOrigin statedProfileOrigin(std::string_view name,
                                   YAML::Node const& stated,
                                   TerminalProfile const& loaded,
                                   DefaultsEdition writtenFor)
{
    if (name != GeneratedProfileName || !stated.IsMap())
        return SettingsOrigin::MainConfig;

    try
    {
        if (!std::ranges::all_of(AlwaysGeneratedKeys, [&stated](std::string_view key) {
                return static_cast<bool>(stated[std::string { key }]);
            }))
            return SettingsOrigin::MainConfig;

        auto const written = leavesOf(stated);
        auto const current =
            leavesOf(YAML::Load(emitProfileYaml(TerminalProfile { .defaultsEdition = writtenFor })));

        // Written back, a value is spelled as Contour spells it, however the file does. Only a file that
        // spells one otherwise needs it.
        auto normalized = std::optional<Leaves> {};
        auto const normalizedValueOf = [&](std::string_view key) {
            if (!normalized)
                normalized = leavesOf(YAML::Load(emitProfileYaml(loaded)));
            return valueOf(*normalized, key);
        };

        // One release for the whole profile: a mix of two releases' defaults is a change made by hand. The
        // newest first, as most files match it at once.
        auto const generatedBy = [&](int index) {
            auto const release = static_cast<Release>(index);
            return std::ranges::all_of(written, [&](auto const& leaf) {
                auto const& [key, value] = leaf;
                auto const expected = generatedValue(current, key, release, writtenFor);
                return expected && (value == *expected || normalizedValueOf(key) == expected);
            });
        };
        return std::ranges::any_of(std::views::iota(0, ReleaseCount) | std::views::reverse, generatedBy)
                   ? SettingsOrigin::Generated
                   : SettingsOrigin::MainConfig;
    }
    catch (YAML::Exception const&)
    {
        return SettingsOrigin::MainConfig;
    }
}

} // namespace contour::config
