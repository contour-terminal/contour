// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <vtworkspace/TabName.hpp>

TEST_CASE("TabName: a tab's name wins over its first pane's", "[tab][name]")
{
    STATIC_CHECK(vtworkspace::tabNameOf({ .name = "build" }, "vim") == "build");
    STATIC_CHECK(vtworkspace::tabNameOf({ .name = "" }, "vim") == "vim");
    STATIC_CHECK(vtworkspace::tabNameOf({}, "vim") == "vim");
}
