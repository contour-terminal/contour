// SPDX-License-Identifier: Apache-2.0
#include <contour/window/ScrollTicks.hpp>

#include <catch2/catch_test_macros.hpp>

using contour::window::ScrollbarEngagement;
using contour::window::ScrollTicks;
using contour::window::scrollTicksOf;

TEST_CASE("scrollTicksOf: the ticks show with the track", "[contour][window][scrollbar]")
{
    // At rest an overlay bar is its thumb alone: a tick drawn then floats at the pane's edge with no track.
    STATIC_CHECK(scrollTicksOf(ScrollbarEngagement::Resting) == ScrollTicks::Hidden);
    // Pointed at, the track shows, and every tick on it.
    STATIC_CHECK(scrollTicksOf(ScrollbarEngagement::Engaged) == ScrollTicks::Shown);
}
