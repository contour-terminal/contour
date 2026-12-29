// SPDX-License-Identifier: Apache-2.0
#include <contour/window/TabStripWindow.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <ranges>

using contour::window::TabsBeyond;
using contour::window::TabSpan;
using contour::window::TabStripWindow;
using contour::window::wholeTabWindow;

TEST_CASE("TabStripWindow.everyTabInViewShowsTheWholeView", "[contour][tabstrip]")
{
    constexpr auto Tabs = std::array { TabSpan { 0, 100 }, TabSpan { 100, 200 }, TabSpan { 200, 300 } };
    CHECK(wholeTabWindow(Tabs, 0, 400) == TabStripWindow { 0, 400, TabsBeyond::None, TabsBeyond::None });
}

TEST_CASE("TabStripWindow.aTabTheEdgeCutsIsHiddenNotShownAsASliver", "[contour][tabstrip]")
{
    // Twenty tabs, scrolled to the last: the view [1015, 1600) cuts tab 10 ([1000, 1100)) at its left.
    auto tabs = std::array<TabSpan, 20> {};
    for (auto const i: std::views::iota(0, 20))
        tabs[static_cast<size_t>(i)] = TabSpan { .left = i * 100.0, .right = (i * 100.0) + 100 };
    CHECK(wholeTabWindow(tabs, 1015, 2000)
          == TabStripWindow { 1100, 2000, TabsBeyond::Some, TabsBeyond::None });
    // And at the right, scrolled to the first.
    CHECK(wholeTabWindow(tabs, 0, 650) == TabStripWindow { 0, 600, TabsBeyond::None, TabsBeyond::Some });
    // Cut at both ends.
    CHECK(wholeTabWindow(tabs, 450, 950) == TabStripWindow { 500, 900, TabsBeyond::Some, TabsBeyond::Some });
}

TEST_CASE("TabStripWindow.aTabOutOfViewIsBeyondEvenUnlaidOut", "[contour][tabstrip]")
{
    // A tab the strip has not laid out (an empty span) is out of view on its side, and narrows nothing.
    constexpr auto Tabs = std::array { TabSpan {}, TabSpan { 100, 200 }, TabSpan { 200, 300 }, TabSpan {} };
    CHECK(wholeTabWindow(Tabs, 100, 300) == TabStripWindow { 100, 300, TabsBeyond::Some, TabsBeyond::Some });
}

TEST_CASE("TabStripWindow.subPixelOverhangCountsAsWhole", "[contour][tabstrip]")
{
    // The scroll rounds to whole pixels; a tab a fraction of one past the edge is whole.
    constexpr auto Tabs = std::array { TabSpan { 0, 100.4 }, TabSpan { 100.4, 200.8 } };
    CHECK(wholeTabWindow(Tabs, 0, 200) == TabStripWindow { 0, 200, TabsBeyond::None, TabsBeyond::None });
}

TEST_CASE("TabStripWindow.aViewNarrowerThanAnyTabStaysAsItIs", "[contour][tabstrip]")
{
    constexpr auto Tabs = std::array { TabSpan { 0, 300 }, TabSpan { 300, 600 } };
    CHECK(wholeTabWindow(Tabs, 50, 250) == TabStripWindow { 50, 250, TabsBeyond::None, TabsBeyond::None });
}
