// SPDX-License-Identifier: Apache-2.0
#include <contour/window/ExtensionRowsOf.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <string_view>

namespace contour::window
{

namespace
{
    /// Which of an extension's rows the palette shows, by where it stands.
    enum class ExtensionRowsShown : uint8_t
    {
        None = 0, ///< No row: nothing an invocation could do.
        Declared, ///< One row per declared action, under its own title.
        Single,   ///< One row naming no action, titled by ExtensionRowText::format.
    };

    /// One row of what the palette shows of an extension in one state.
    struct ExtensionRowText
    {
        vthost::proto::WirePresenceState state;
        ExtensionRowsShown shown;
        std::string_view format; ///< A format of the extension's title, for ExtensionRowsShown::Single.
    };

    constexpr auto ExtensionRowTexts = std::array {
        ExtensionRowText { .state = vthost::proto::WirePresenceState::Running,
                           .shown = ExtensionRowsShown::Declared,
                           .format = {} },
        ExtensionRowText { .state = vthost::proto::WirePresenceState::Stopped,
                           .shown = ExtensionRowsShown::Declared,
                           .format = {} },
        ExtensionRowText { .state = vthost::proto::WirePresenceState::AwaitingGrant,
                           .shown = ExtensionRowsShown::Single,
                           .format = "{}: grant access…" },
        ExtensionRowText { .state = vthost::proto::WirePresenceState::Disabled,
                           .shown = ExtensionRowsShown::Single,
                           .format = vthost::proto::RestartExtensionRowFormat },
        ExtensionRowText { .state = vthost::proto::WirePresenceState::Unavailable,
                           .shown = ExtensionRowsShown::None,
                           .format = {} },
    };
} // namespace

std::vector<command::ExtensionRow> extensionRowsOf(vthost::proto::WireExtensionPresence const& presence)
{
    auto rows = std::vector<command::ExtensionRow> {};
    auto const text = std::ranges::find(ExtensionRowTexts, presence.state, &ExtensionRowText::state);
    if (text == ExtensionRowTexts.end())
        return rows;
    switch (text->shown)
    {
        case ExtensionRowsShown::None: break;
        case ExtensionRowsShown::Declared:
            for (auto const& row: presence.rows)
                rows.push_back(command::ExtensionRow {
                    .extension = presence.extension, .id = row.id, .title = row.title });
            break;
        case ExtensionRowsShown::Single:
            rows.push_back(command::ExtensionRow {
                .extension = presence.extension,
                .id = {},
                .title = std::vformat(text->format, std::make_format_args(presence.title)) });
            break;
    }
    return rows;
}

} // namespace contour::window
