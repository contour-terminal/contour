// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How wide the pills of the tab well are: equal width up to the maximum, and at the minimum -- which keeps a
/// readable label -- in a well that scrolls once they no longer fit; icon-only only where not even one
/// labelled pill fits. A scrolling well shows whole pills only, never a sliver of one at its edge. Pure and
/// Qt-free.

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace contour::window
{

/// What a pill shows.
enum class TabLabelMode : uint8_t
{
    Full = 0, ///< Icon and label.
    IconOnly, ///< The icon alone (or the badge in its place).
};

/// Whether the pills fit the well.
enum class TabWellOverflow : uint8_t
{
    Fits = 0, ///< Every pill is in view.
    Scrolls,  ///< The well scrolls, keeping the active tab in view.
};

/// The widths the well is laid out with.
struct TabWellMetrics
{
    double minTab = 0;      ///< The narrowest pill that keeps its label.
    double maxTab = 0;      ///< The widest pill.
    double iconOnlyTab = 0; ///< The width of an icon-only pill, and the narrowest pill at all.
    double gap = 0;         ///< The gap between two pills.
    double padding = 0;     ///< The padding at each end of the well.
};

/// The well's layout.
struct TabWellLayout
{
    double tabWidth = 0;                              ///< Every pill's width.
    double wellWidth = 0;                             ///< The well's visible width.
    TabLabelMode label = TabLabelMode::Full;          ///< What the pills show.
    TabWellOverflow overflow = TabWellOverflow::Fits; ///< Whether the well scrolls.
    int visibleTabs = 0;                              ///< How many whole pills the well shows at once.

    bool operator==(TabWellLayout const&) const = default;
};

/// @param tabCount The number of pills; at least one.
/// @param tabWidth Every pill's width.
/// @param metrics  The widths to lay out with.
/// @return The width of a well holding @p tabCount pills of @p tabWidth: the padding at both ends, the
///         pills and the gaps between them.
[[nodiscard]] constexpr double wellWidthOf(int tabCount,
                                           double tabWidth,
                                           TabWellMetrics const& metrics) noexcept
{
    auto const n = static_cast<double>(tabCount);
    return (2 * metrics.padding) + (n * tabWidth) + ((n - 1) * metrics.gap);
}

/// @param available The width the well may take.
/// @param tabWidth  Every pill's width.
/// @param metrics   The widths to lay out with.
/// @return How many whole pills of @p tabWidth a well of @p available shows: at least one.
[[nodiscard]] constexpr int wholeTabsWithin(double available,
                                            double tabWidth,
                                            TabWellMetrics const& metrics) noexcept
{
    auto const pitch = tabWidth + metrics.gap;
    if (pitch <= 0)
        return 1;
    // n pills need 2·padding + n·tabWidth + (n-1)·gap, so n ≤ (available - 2·padding + gap) / pitch.
    auto const fits = (available - (2 * metrics.padding) + metrics.gap) / pitch;
    return std::max(1, static_cast<int>(fits));
}

/// Lays out the tab well.
/// @param available The width the band leaves the well; a negative width counts as zero.
/// @param tabCount  The number of tabs; zero or fewer gives the default layout.
/// @param metrics   The widths to lay out with.
/// @return Equal pills of min(maxTab, share) while the share reaches minTab; else labelled pills at minTab in
/// a
///         scrolling well as wide as the whole pills that fit, while one does; else icon-only pills at the
///         share while it reaches iconOnlyTab, else at iconOnlyTab in a scrolling well of whole pills.
[[nodiscard]] constexpr TabWellLayout layoutTabWell(double available,
                                                    int tabCount,
                                                    TabWellMetrics const& metrics) noexcept
{
    if (tabCount <= 0)
        return {};
    auto const n = static_cast<double>(tabCount);
    auto const width = std::max(0.0, available);
    auto const share = (width - (2 * metrics.padding) - ((n - 1) * metrics.gap)) / n;
    auto const scrolling = [&](double tabWidth, TabLabelMode label) {
        auto const shown = std::min(tabCount, wholeTabsWithin(width, tabWidth, metrics));
        return TabWellLayout { .tabWidth = tabWidth,
                               .wellWidth = std::min(width, wellWidthOf(shown, tabWidth, metrics)),
                               .label = label,
                               .overflow = TabWellOverflow::Scrolls,
                               .visibleTabs = shown };
    };
    auto const fitting = [&](double tabWidth, TabLabelMode label) {
        return TabWellLayout { .tabWidth = tabWidth,
                               .wellWidth = std::min(width, wellWidthOf(tabCount, tabWidth, metrics)),
                               .label = label,
                               .overflow = TabWellOverflow::Fits,
                               .visibleTabs = tabCount };
    };

    if (share >= metrics.minTab)
        return fitting(std::min(metrics.maxTab, share), TabLabelMode::Full);
    if (width >= wellWidthOf(1, metrics.minTab, metrics))
        return scrolling(metrics.minTab, TabLabelMode::Full);
    if (share >= metrics.iconOnlyTab)
        return fitting(share, TabLabelMode::IconOnly);
    return scrolling(metrics.iconOnlyTab, TabLabelMode::IconOnly);
}

/// @param tabCount The number of tabs.
/// @param metrics  The widths to lay out with.
/// @return The least width at which layoutTabWell() still shows every pill with its label: the padding at
///         both ends, @p tabCount pills of the minimum width and the gaps between them; 0 without tabs. What
///         the location chip leaves the tab well, so the chip gives way before the well scrolls.
[[nodiscard]] constexpr double labelledTabWellMinimum(int tabCount, TabWellMetrics const& metrics) noexcept
{
    return tabCount <= 0 ? 0 : wellWidthOf(tabCount, metrics.minTab, metrics);
}

/// @param tabCount The number of tabs.
/// @param metrics  The widths to lay out with.
/// @return The least width the tab well can be given at all: one icon-only pill, the well scrolling to the
///         active tab beyond it; 0 without tabs. What the window's minimum width keeps for the well.
[[nodiscard]] constexpr double iconOnlyTabWellMinimum(int tabCount, TabWellMetrics const& metrics) noexcept
{
    return tabCount <= 0 ? 0 : wellWidthOf(1, metrics.iconOnlyTab, metrics);
}

/// The name QML reads a label mode by.
/// @param mode The mode.
/// @return "full" or "iconOnly".
[[nodiscard]] constexpr std::string_view tabLabelModeName(TabLabelMode mode) noexcept
{
    switch (mode)
    {
        case TabLabelMode::Full: return "full";
        case TabLabelMode::IconOnly: return "iconOnly";
    }
    return "full";
}

} // namespace contour::window
