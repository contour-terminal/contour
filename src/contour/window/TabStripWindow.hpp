// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What part of a scrolled tab strip is shown: whole tabs only. A strip whose tabs outgrow it scrolls to keep
/// the active tab in view, and wherever that leaves a tab cut by the strip's edge, the cut tab is hidden
/// rather than shown as a sliver; the side it went to is marked as holding more tabs, the strip's overflow
/// cue. Pure and Qt-free.

#include <contour/window/TabBarDropPolicy.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>

namespace contour::window
{

/// Whether tabs lie past one edge of what the strip shows.
enum class TabsBeyond : uint8_t
{
    None = 0, ///< Every tab on that side is in view.
    Some,     ///< At least one tab is out of view that way.
};

/// The stretch of the strip that is shown.
struct TabStripWindow
{
    double left = 0;                      ///< Where it starts, in content coordinates.
    double right = 0;                     ///< Where it ends.
    TabsBeyond before = TabsBeyond::None; ///< Whether tabs are hidden before it.
    TabsBeyond after = TabsBeyond::None;  ///< Whether tabs are hidden after it.

    bool operator==(TabStripWindow const&) const = default;
};

/// How far a tab may poke past the view and still count as whole: under a pixel, which the scroll's own
/// rounding to whole pixels leaves.
inline constexpr double WholeTabTolerance = 1.0;

/// @param tabs      Every tab of the strip, in order, in the strip's content coordinates; an empty span for a
///                  tab the strip has not laid out (scrolled far off).
/// @param viewLeft  Where the strip's view starts, in content coordinates (the scroll position).
/// @param viewRight Where it ends.
/// @return The view, narrowed past any tab its edges cut so that only whole tabs show, and on each side
///         whether tabs lie beyond it. A view that cuts every tab it touches is left as it is: something
///         stays in view.
[[nodiscard]] constexpr TabStripWindow wholeTabWindow(std::span<TabSpan const> tabs,
                                                      double viewLeft,
                                                      double viewRight) noexcept
{
    auto const laidOut = [](TabSpan const& tab) {
        return tab.right > tab.left;
    };
    auto const isWhole = [&](TabSpan const& tab) {
        return laidOut(tab) && tab.left >= viewLeft - WholeTabTolerance
               && tab.right <= viewRight + WholeTabTolerance;
    };
    auto const firstWhole = std::ranges::find_if(tabs, isWhole);
    if (firstWhole == tabs.end())
        return {
            .left = viewLeft, .right = viewRight, .before = TabsBeyond::None, .after = TabsBeyond::None
        };
    auto const firstIndex = static_cast<size_t>(firstWhole - tabs.begin());

    auto window = TabStripWindow { .left = viewLeft, .right = viewRight };
    for (auto const index: std::views::iota(size_t { 0 }, tabs.size()))
    {
        auto const& tab = tabs[index];
        if (isWhole(tab))
            continue;
        auto const beforeIt = index < firstIndex;
        if (beforeIt)
            window.before = TabsBeyond::Some;
        else
            window.after = TabsBeyond::Some;
        if (!laidOut(tab))
            continue;
        // A tab the view cuts: the shown stretch stops short of it.
        if (beforeIt && tab.right > viewLeft)
            window.left = std::max(window.left, tab.right);
        else if (!beforeIt && tab.left < viewRight)
            window.right = std::min(window.right, tab.left);
    }
    return window;
}

} // namespace contour::window
