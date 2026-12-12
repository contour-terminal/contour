// SPDX-License-Identifier: Apache-2.0
#include <contour/window/TabMarkPaint.hpp>

#include <vtbackend/core/Color.hpp>
#include <vtbackend/core/ColorPalette.hpp>

#include <catch2/catch_test_macros.hpp>

#include <utility>

using contour::window::TabColouring;
using contour::window::tabMarkPaint;
using contour::window::TabMarkTone;
using contour::window::tabMarkToneOf;
using contour::window::TabStanding;
using vtbackend::contrastRatio;
using vtbackend::RGBAColor;
using vtbackend::RGBColor;

namespace
{
/// The macOS kit's light well, and its dark one.
constexpr auto LightWell = RGBColor(0xE5, 0xE5, 0xE2);
constexpr auto DarkWell = RGBColor(0x33, 0x33, 0x33);
/// The kit's tertiary label: black at 45 % on a light chrome, white at 50 % on a dark one.
constexpr auto LightDimmedInk = RGBAColor(0x00, 0x00, 0x00, 115);
constexpr auto DarkDimmedInk = RGBAColor(0xFF, 0xFF, 0xFF, 128);

constexpr auto Black = RGBColor(0, 0, 0);
constexpr auto White = RGBColor(0xFF, 0xFF, 0xFF);
} // namespace

TEST_CASE("TabMarkPaint.toneIsTheColourThenTheAccentThenQuiet", "[contour][tabmark]")
{
    CHECK(tabMarkToneOf(TabColouring::Own, TabStanding::Active) == TabMarkTone::Own);
    CHECK(tabMarkToneOf(TabColouring::Own, TabStanding::Background) == TabMarkTone::Own);
    CHECK(tabMarkToneOf(TabColouring::None, TabStanding::Active) == TabMarkTone::Accent);
    CHECK(tabMarkToneOf(TabColouring::None, TabStanding::Background) == TabMarkTone::Quiet);
}

TEST_CASE("TabMarkPaint.quietSquareIsAWashNeverASolidBlock", "[contour][tabmark]")
{
    // The bug: the dimmed ink's alpha was dropped, so an inactive tab's square was solid black (light) or
    // white (dark) -- the heaviest mark in the band.
    for (auto const& [ink, ground]:
         { std::pair { LightDimmedInk, LightWell }, std::pair { DarkDimmedInk, DarkWell } })
    {
        auto const paint = tabMarkPaint(TabMarkTone::Quiet, ink, ground);
        CHECK(paint.fill != Black);
        CHECK(paint.fill != White);
        // Quieter than the dimmed label itself would be laid over the tab at its full alpha ...
        auto const label = contour::window::colorOver(ink, ground);
        CHECK(contrastRatio(paint.fill, ground) < contrastRatio(label, ground));
        // ... yet still there: the square is not the ground.
        CHECK(paint.fill != ground);
        // An initial set in it reads as words do.
        CHECK(contrastRatio(paint.initial, paint.fill) >= vtbackend::MinimumTextContrast);
    }
}

TEST_CASE("TabMarkPaint.accentAndOwnColourKeepTheMarkContract", "[contour][tabmark]")
{
    auto const accent = RGBAColor(RGBColor(0x2F, 0x80, 0xED));
    SECTION("an accent that stands out is itself")
    {
        auto const paint = tabMarkPaint(TabMarkTone::Accent, accent, LightWell);
        CHECK(paint.fill == accent.rgb());
        CHECK(contrastRatio(paint.initial, paint.fill) >= contrastRatio(Black, paint.fill) - 0.001);
    }
    SECTION("a colour that would vanish into the tab is shaded away from it")
    {
        auto const ground = RGBColor(0x2F, 0x80, 0xED);
        auto const paint = tabMarkPaint(TabMarkTone::Own, accent, ground);
        CHECK(contrastRatio(paint.fill, ground) >= vtbackend::MinimumMarkContrast);
    }
}
