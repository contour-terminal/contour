// SPDX-License-Identifier: Apache-2.0
#include <contour/window/ExtensionRowsOf.hpp>

#include <catch2/catch_test_macros.hpp>

#include <vector>

using contour::command::ExtensionRow;
using contour::window::extensionRowsOf;
using vthost::proto::WirePresenceState;

namespace
{

/// @return The example as its daemon reports it in @p state, declaring open, refresh and show-blocked.
[[nodiscard]] vthost::proto::WireExtensionPresence exampleIn(WirePresenceState state)
{
    return vthost::proto::WireExtensionPresence {
        .extension = "example",
        .title = "Agents",
        .state = state,
        .rows = { vthost::proto::WireActionRow { .id = "open", .title = "Open Agents" },
                  vthost::proto::WireActionRow { .id = "refresh", .title = "Refresh Agents" },
                  vthost::proto::WireActionRow { .id = "show-blocked", .title = "Show blocked runs" } },
    };
}

} // namespace

TEST_CASE("extensionRowsOf: the rows follow the extension's state", "[contour][palette][command][presence]")
{
    auto const declared = std::vector<ExtensionRow> {
        { .extension = "example", .id = "open", .title = "Open Agents" },
        { .extension = "example", .id = "refresh", .title = "Refresh Agents" },
        { .extension = "example", .id = "show-blocked", .title = "Show blocked runs" },
    };
    struct Row
    {
        WirePresenceState state;
        std::vector<ExtensionRow> rows;
    };
    for (auto const& row:
         { Row { .state = WirePresenceState::Running, .rows = declared },
           Row { .state = WirePresenceState::Stopped, .rows = declared },
           Row { .state = WirePresenceState::AwaitingGrant,
                 .rows = { { .extension = "example", .id = "", .title = "Agents: grant access…" } } },
           Row { .state = WirePresenceState::Disabled,
                 .rows = { { .extension = "example", .id = "", .title = "Agents: restart extension" } } },
           Row { .state = WirePresenceState::Unavailable, .rows = {} } })
    {
        INFO(static_cast<int>(row.state));
        CHECK(extensionRowsOf(exampleIn(row.state)) == row.rows);
    }
}
