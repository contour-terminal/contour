// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/graphics/SixelPiece.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <vector>

using namespace vtbackend;

namespace
{
auto constexpr Cell = ImageSize { Width(3), Height(2) };

/// A pixmap of two by two cells, every byte of a pixel its number, or transparent where @p isPainted says so.
template <typename Predicate>
std::vector<uint8_t> pixmap(Predicate isPainted)
{
    auto data = std::vector<uint8_t>(size_t { 6 } * 4 * 4);
    for (auto const pixel: std::views::iota(size_t { 0 }, size_t { 6 } * 4))
        if (isPainted(pixel % 6, pixel / 6))
            std::ranges::fill(std::span { data }.subspan(pixel * 4, 4), static_cast<uint8_t>(pixel + 1));
    return data;
}
} // namespace

TEST_CASE("SixelCellPixels.opacity", "[sixel]")
{
    auto const opacityOf = [](std::vector<uint8_t> data, int line, int column) {
        return SixelCellPixels { data, ColumnCount(2), LineOffset(line), ColumnOffset(column), Cell }
            .opacity();
    };
    auto const all = pixmap([](auto, auto) { return true; });
    auto const none = pixmap([](auto, auto) { return false; });
    auto const line = GENERATE(0, 1);
    auto const column = GENERATE(0, 1);
    CHECK(opacityOf(all, line, column) == CellOpacity::Opaque);
    CHECK(opacityOf(none, line, column) == CellOpacity::Transparent);

    // Any single pixel makes the cell it is in partial, and no other.
    for (auto const x: std::views::iota(size_t { 0 }, size_t { 6 }))
        for (auto const y: std::views::iota(size_t { 0 }, size_t { 4 }))
        {
            auto const isHere = x / 3 == static_cast<size_t>(column) && y / 2 == static_cast<size_t>(line);
            CHECK(opacityOf(pixmap([&](auto px, auto py) { return px == x && py == y; }), line, column)
                  == (isHere ? CellOpacity::Partial : CellOpacity::Transparent));
            CHECK(opacityOf(pixmap([&](auto px, auto py) { return px != x || py != y; }), line, column)
                  == (isHere ? CellOpacity::Partial : CellOpacity::Opaque));
        }
}

TEST_CASE("SixelCellPixels.underlay", "[sixel]")
{
    auto data = pixmap([](auto x, auto) { return x % 2 == 0; });
    auto const before = data;
    auto below = std::vector<uint8_t>(size_t { 3 } * 2 * 4);
    for (auto const pixel: std::views::iota(size_t { 0 }, size_t { 6 }))
        std::ranges::fill(std::span { below }.subspan(pixel * 4, 4), static_cast<uint8_t>(100 + pixel));
    // None, the second row's first two pixels, or all of it.
    auto const covered = GENERATE(SixelBackground {},
                                  SixelBackground { .width = 2, .from = 1, .to = 2 },
                                  SixelBackground { .width = 3, .to = 2 });
    SixelCellPixels { data, ColumnCount(2), LineOffset(1), ColumnOffset(1), Cell }.underlay(below, covered);
    for (auto const x: std::views::iota(size_t { 0 }, size_t { 6 }))
        for (auto const y: std::views::iota(size_t { 0 }, size_t { 4 }))
        {
            auto const index = ((y * 6) + x) * 4;
            auto const isFilled =
                x >= 3 && y >= 2 && x % 2 != 0
                && (x - 3 >= covered.width || !covered.coversRow(static_cast<unsigned>(y) - 2));
            CHECK(data[index + 3] == (isFilled ? 100 + ((y - 2) * 3) + (x - 3) : before[index + 3]));
        }
}

TEST_CASE("SixelBackground.coversCell", "[sixel]")
{
    STATIC_CHECK(SixelBackground { .width = 3, .to = 2 }.coversCell(Cell));
    STATIC_CHECK_FALSE(SixelBackground { .width = 2, .to = 2 }.coversCell(Cell));
    STATIC_CHECK_FALSE(SixelBackground { .width = 3, .to = 1 }.coversCell(Cell));
    STATIC_CHECK_FALSE(SixelBackground { .width = 3, .from = 1, .to = 2 }.coversCell(Cell));
}

TEST_CASE("sixelLinesToScroll", "[sixel]")
{
    auto const scrolled = [](uint64_t available, uint64_t lastBandTop, uint64_t bandHeight = 6) {
        return sixelLinesToScroll(
                   { .available = available, .height = 100, .cellHeight = 20 }, lastBandTop, bandHeight)
            .value;
    };
    CHECK(scrolled(20, 0) == 0);
    CHECK(scrolled(20, 12) == 0);
    CHECK(scrolled(20, 18) == 1);  // 18 to 24
    CHECK(scrolled(24, 18) == 0);  // exactly
    CHECK(scrolled(20, 36) == 2);  // 36 to 42
    CHECK(scrolled(20, 114) == 5); // 114 to 120, which fits what the bands before it have scrolled
    // One that would end on the edge it scrolls to scrolls once more.
    CHECK(scrolled(20, 0, 40) == 2);
    CHECK(scrolled(20, 0, 39) == 1);
    // A band taller than the area: its top stays on it.
    CHECK(scrolled(20, 0, 300) == 4);
}
