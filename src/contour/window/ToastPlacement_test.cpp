// SPDX-License-Identifier: Apache-2.0
#include <contour/window/ToastPlacement.hpp>

#include <catch2/catch_test_macros.hpp>

#include <ranges>

using contour::window::PaneFooter;
using contour::window::placeToast;
using contour::window::ToastCoveredRows;
using contour::window::ToastHost;
using contour::window::ToastPlacementInputs;

namespace
{

[[nodiscard]] constexpr ToastPlacementInputs inputs(int cursorRow, PaneFooter footer = PaneFooter::Hidden)
{
    return { .cursorRow = cursorRow, .footer = footer, .coveredRows = ToastCoveredRows };
}

} // namespace

TEST_CASE("placeToast: it keeps off the prompt row", "[toastplacement]")
{
    for (auto const row: std::views::iota(0, ToastCoveredRows))
        CHECK(placeToast(inputs(row)) == ToastHost::ContentBottom);
    CHECK(placeToast(inputs(ToastCoveredRows)) == ToastHost::ContentTop);
    CHECK(placeToast(inputs(ToastCoveredRows + 5)) == ToastHost::ContentTop);
}

TEST_CASE("placeToast: an ended session's footer keeps it at the top", "[toastplacement]")
{
    CHECK(placeToast(inputs(0, PaneFooter::Shown)) == ToastHost::ContentTop);
}

TEST_CASE("placeToast: each host has its own name", "[toastplacement]")
{
    using contour::window::placeToastNamed;
    using contour::window::toastHostName;
    CHECK(toastHostName(ToastHost::ContentTop) == "contentTop");
    CHECK(toastHostName(ToastHost::ContentBottom) == "contentBottom");
    CHECK(placeToastNamed(0, PaneFooter::Hidden) == "contentBottom");
    CHECK(placeToastNamed(ToastCoveredRows, PaneFooter::Hidden) == "contentTop");
}
