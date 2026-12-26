// SPDX-License-Identifier: Apache-2.0
#include <vtrasterizer/GridMetrics.hpp>

#include <catch2/catch_test_macros.hpp>

using vtbackend::CellLocation;
using vtbackend::ColumnOffset;
using vtbackend::FractionalCellLocation;
using vtbackend::LineOffset;

TEST_CASE("GridMetrics.map.aPositionBetweenCellsMapsBetweenTheirPixels", "[vtrasterizer]")
{
    // A cursor moving between two cells is drawn part of the way along: its position maps as a cell's top
    // left does, and part of the way to the next cell is as much of the way to that cell's pixels.
    auto metrics = vtrasterizer::GridMetrics {};
    metrics.cellSize = vtbackend::ImageSize { vtbackend::Width(10), vtbackend::Height(20) };
    metrics.pageMargin = vtrasterizer::PageMargin { .left = 3, .top = 5, .bottom = 0 };

    CHECK(metrics.map(FractionalCellLocation { .line = 2.0f, .column = 4.0f })
          == metrics.map(CellLocation { .line = LineOffset(2), .column = ColumnOffset(4) }));
    CHECK(metrics.map(FractionalCellLocation { .line = 2.5f, .column = 4.75f }, 7)
          == crispy::Point { .x = 3 + 48, .y = 5 + 50 + 7 }); // 47.5 pixels to the nearest
}

TEST_CASE("GridMetrics.logicalPointsToPixels.isOneLogicalPointAtTheContentScale", "[gridmetrics]")
{
    // A logical point is Qt's device-independent pixel: Contour hands the renderer 96 DPI per unit of content
    // scale, so one point is one device pixel at 1x (96), two at 2x (192), and 1.5x (144) rounds up to two.
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 96.0) == 1);
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 144.0) == 2);
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 192.0) == 2);
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 288.0) == 3);
    // Never less than a pixel: below 1x, and with no DPI yet known.
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 72.0) == 1);
    STATIC_REQUIRE(vtrasterizer::logicalPointsToPixels(1.0, 0.0) == 1);
}

TEST_CASE("bottomStatusLineDrop.theRemainderGoesAboveTheStatusLine", "[vtrasterizer]")
{
    using vtrasterizer::bottomStatusLineDrop;
    // A 20-pixel cell, a 6-pixel top margin, 10 rows (9 of the page and the status line): 206 pixels used. A
    // surface of 220 leaves 14 over, which the status line drops by, its last row ending at the edge.
    CHECK(bottomStatusLineDrop(220, 6, 20, 10) == 14);
    CHECK(220 - (6 + (10 * 20) + bottomStatusLineDrop(220, 6, 20, 10)) == 0);
    // An exact fit leaves nothing to drop.
    CHECK(bottomStatusLineDrop(206, 6, 20, 10) == 0);
    // At most a cell and a margin: the most a fitted page can leave over.
    CHECK(bottomStatusLineDrop(232, 6, 20, 10) == 26);
}

TEST_CASE("bottomStatusLineDrop.aPageThatDoesNotFitItsSurfaceKeepsItsStatusLine", "[vtrasterizer]")
{
    using vtrasterizer::bottomStatusLineDrop;
    // A page larger than the surface (a daemon-hosted grid) or far smaller (before a resize lands): the
    // status line stays on the grid's row.
    CHECK(bottomStatusLineDrop(150, 6, 20, 10) == 0);
    CHECK(bottomStatusLineDrop(240, 6, 20, 10) == 0);
    CHECK(bottomStatusLineDrop(400, 6, 20, 10) == 0);
    // Degenerate metrics drop nothing.
    CHECK(bottomStatusLineDrop(240, 6, 0, 10) == 0);
    CHECK(bottomStatusLineDrop(240, 6, 20, 0) == 0);
}
