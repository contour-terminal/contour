// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string_view>

#include <vtworkspace/TabName.hpp>

using vtworkspace::TabNameCandidates;
using vtworkspace::TabNameSource;

TEST_CASE("TabName: a tab's name wins over its first pane's", "[tab][name]")
{
    struct Row
    {
        std::string_view name;
        std::string_view firstPane;
        TabNameSource source;
        std::string_view expected;
    };
    auto const rows = std::array {
        Row { .name = "build", .firstPane = "vim", .source = TabNameSource::Name, .expected = "build" },
        Row { .name = "", .firstPane = "vim", .source = TabNameSource::Panes, .expected = "vim" },
    };
    for (auto const& row: rows)
    {
        INFO("name '" << row.name << "', first pane '" << row.firstPane << "'");
        auto const candidates = TabNameCandidates { .name = row.name };
        CHECK(vtworkspace::tabNameSourceOf(candidates) == row.source);
        CHECK(vtworkspace::tabNameOf(candidates, row.firstPane) == row.expected);
    }
}

TEST_CASE("TabName: the decision is a constant expression", "[tab][name]")
{
    STATIC_CHECK(vtworkspace::tabNameSourceOf({ .name = "a" }) == TabNameSource::Name);
    STATIC_CHECK(vtworkspace::tabNameOf({}, "pane") == "pane");
}
