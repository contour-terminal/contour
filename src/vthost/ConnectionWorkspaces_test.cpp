// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <optional>
#include <string_view>

#include <vthost/ConnectionWorkspaces.hpp>

using vthost::ConnectionId;
using vthost::ConnectionWorkspaces;
using vthost::LinkOpening;
using vtworkspace::WorkspaceId;

namespace
{

/// @return Connection @p index of the native listener.
[[nodiscard]] ConnectionId window(std::uint64_t index)
{
    return ConnectionId { .endpoint = "native", .index = index };
}

/// What becomes of the window focused last, A, before B selects a workspace too.
enum class AfterFocus : std::uint8_t
{
    Kept = 0,   ///< Nothing: A stays as it is.
    Deselected, ///< A selects no workspace for a while (its workspace went), then selects one again.
    Detached,   ///< A detaches, and attaches again as the same connection.
};

/// One row: what happens to A, and which window is then the one focused last.
struct Row
{
    std::string_view name;
    AfterFocus after = AfterFocus::Kept;
    std::uint64_t expected = 0; ///< The index of the window mostRecentlyFocused() names.
};

} // namespace

TEST_CASE("ConnectionWorkspaces keeps a focus stamp across a deselection, never across a detach",
          "[vthost][workspaces]")
{
    auto const row = GENERATE(Row { .name = "kept", .after = AfterFocus::Kept, .expected = 1 },
                              Row { .name = "deselected", .after = AfterFocus::Deselected, .expected = 1 },
                              Row { .name = "detached", .after = AfterFocus::Detached, .expected = 2 });
    INFO(row.name);
    auto workspaces = ConnectionWorkspaces {};
    workspaces.publish(window(2), WorkspaceId { 1 }, LinkOpening::Unable);
    workspaces.publish(window(1), WorkspaceId { 1 }, LinkOpening::Unable);
    workspaces.noteFocused(window(2));
    workspaces.noteFocused(window(1)); // focused last

    switch (row.after)
    {
        case AfterFocus::Kept: break;
        case AfterFocus::Deselected:
            workspaces.publish(window(1), std::nullopt, LinkOpening::Unable);
            CHECK(workspaces.mostRecentlyFocused() == window(2)); // selecting none, it is no candidate
            workspaces.publish(window(1), WorkspaceId { 2 }, LinkOpening::Unable);
            break;
        case AfterFocus::Detached:
            workspaces.forget(window(1));
            CHECK_FALSE(workspaces.selectedBy(window(1)).has_value());
            workspaces.publish(window(1), WorkspaceId { 2 }, LinkOpening::Unable);
            break;
    }

    CHECK(workspaces.mostRecentlyFocused() == window(row.expected));
}

TEST_CASE("ConnectionWorkspaces answers a window's selection and links until it selects none",
          "[vthost][workspaces]")
{
    auto workspaces = ConnectionWorkspaces {};
    CHECK_FALSE(workspaces.mostRecentlyFocused().has_value());
    workspaces.publish(window(1), WorkspaceId { 3 }, LinkOpening::Able);
    CHECK(workspaces.selectedBy(window(1)) == WorkspaceId { 3 });
    CHECK(workspaces.linkOpeningOf(window(1)) == LinkOpening::Able);

    workspaces.publish(window(1), std::nullopt, LinkOpening::Able);
    CHECK_FALSE(workspaces.selectedBy(window(1)).has_value());
    CHECK(workspaces.linkOpeningOf(window(1)) == LinkOpening::Unable);
    CHECK_FALSE(workspaces.mostRecentlyFocused().has_value());
}
