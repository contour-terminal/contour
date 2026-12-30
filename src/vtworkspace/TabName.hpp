// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string_view>

namespace vtworkspace
{

/// What a tab could be named by besides its panes; an empty one names nothing.
struct TabNameCandidates
{
    std::string_view name {}; ///< Its user-given name, set from the GUI and the control API alike.
};

/// What names a tab. Every place that names one (the tab strip, the sidebar, the switcher, the status line)
/// asks here, so they cannot come to disagree.
/// @param candidates What the tab could be named by besides its panes.
/// @param panes What names the tab after its panes (a title, a template), where nothing else does.
/// @return The tab's name: its user-given one, else @p panes.
[[nodiscard]] constexpr std::string_view tabNameOf(TabNameCandidates const& candidates,
                                                   std::string_view panes) noexcept
{
    return candidates.name.empty() ? panes : candidates.name;
}

} // namespace vtworkspace
