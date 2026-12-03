// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Which of the links a daemon extension asked a window to open (OpenUrl) it opens: the decision, apart from
/// the launcher that carries it out, so that it is tested without one.

#include <core/platform/Clock.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <vthost/UrlToOpen.hpp>

namespace contour::remote
{

/// How many links a daemon may have a window open within UrlOpenWindow. The daemon limits an extension to the
/// window it last had input from; this bound holds even where it does not, whichever daemon (an ssh host's
/// too) the window is attached to: a daemon cannot flood the user's browser with tabs.
inline constexpr std::size_t MaxUrlOpensPerWindow = 5;

/// The span of time MaxUrlOpensPerWindow is counted over.
inline constexpr auto UrlOpenWindow = std::chrono::seconds { 10 };

/// Whether a link may be opened now.
enum class UrlOpenAllowance : uint8_t
{
    Spent = 0, ///< The window already opened as many as it may.
    Granted,   ///< It may open one more; it is counted.
};

/// What a window has opened for a daemon lately, to bound how fast it opens more.
class UrlOpenBudget
{
  public:
    /// Counts an open, if one is left.
    /// @param now The time on the controller's clock.
    /// @return Whether it may be opened.
    [[nodiscard]] UrlOpenAllowance take(core::platform::SteadyTimePoint now)
    {
        std::erase_if(_opened, [&](auto const& when) { return now - when >= UrlOpenWindow; });
        if (_opened.size() >= MaxUrlOpensPerWindow)
            return UrlOpenAllowance::Spent;
        _opened.push_back(now);
        return UrlOpenAllowance::Granted;
    }

  private:
    std::vector<core::platform::SteadyTimePoint> _opened;
};

/// Opens each link the daemon's rule takes (vthost::checkUrlToOpen()), checked again here: a daemon is not
/// trusted to have applied it. One it refuses is reported and not opened, and so is one past what @p budget
/// allows.
/// @param urls The links, oldest first.
/// @param budget What the window has opened lately; each link opened is counted against it.
/// @param now The time on the clock @p budget counts with.
/// @param open Opens one link on this machine, as following a hyperlink does.
/// @param refused Told a link that is not opened, and why.
template <typename Open, typename Refused>
void followUrlOpens(std::span<std::string const> urls,
                    UrlOpenBudget& budget,
                    core::platform::SteadyTimePoint now,
                    Open const& open,
                    Refused const& refused)
{
    for (auto const& url: urls)
    {
        if (auto const checked = vthost::checkUrlToOpen(url); !checked)
            refused(std::string_view { url }, vthost::wordsOf(checked.error()));
        else if (budget.take(now) == UrlOpenAllowance::Spent)
            refused(std::string_view { url }, "too many links asked for at once");
        else
            open(std::string_view { url });
    }
}

} // namespace contour::remote
