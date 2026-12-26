// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// When a pane's scrollbar draws its tick marks (`scrollbar.marks`: where commands ran, failed or still run,
/// and the lines a vi `mm` marked). Pure and Qt-free; SessionChrome.qml binds it through
/// UiStyleProvider::scrollTicksShown.

#include <cstdint>

namespace contour::window
{

/// Whether the pointer is on the scrollbar: hovering it or dragging it.
enum class ScrollbarEngagement : uint8_t
{
    Resting = 0, ///< The pointer is elsewhere: an overlay bar draws its thumb alone, with no track.
    Engaged,     ///< Hovered or pressed: the track shows under the thumb.
};

/// Whether the tick marks are drawn.
enum class ScrollTicks : uint8_t
{
    Hidden = 0, ///< Not drawn.
    Shown,      ///< Drawn over the track.
};

/// The ticks show with the track, as an overlay scroller's markers do on macOS: a tick is a place on the
/// track, and drawn while the track is not, it floats at the pane's edge with nothing to say what it marks --
/// a lone red dash beside the prompt. At rest the bar is the thumb alone; pointing at it brings the track and
/// every tick on it, which a click then jumps to.
/// @param engagement Whether the pointer is on the bar.
/// @return Shown while it is, Hidden otherwise.
[[nodiscard]] constexpr ScrollTicks scrollTicksOf(ScrollbarEngagement engagement) noexcept
{
    switch (engagement)
    {
        case ScrollbarEngagement::Resting: return ScrollTicks::Hidden;
        case ScrollbarEngagement::Engaged: return ScrollTicks::Shown;
    }
    return ScrollTicks::Hidden;
}

} // namespace contour::window
