// SPDX-License-Identifier: Apache-2.0
#include <vtrasterizer/LegacyComputingGlyphs.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

using namespace vtrasterizer;
using vtbackend::Height;
using vtbackend::ImageSize;
using vtbackend::Width;

namespace
{

constexpr auto TileSize = ImageSize { Width(32), Height(64) };

/// A point in the unit cell, y down.
struct UnitPoint
{
    double x;
    double y;
};

/// The coverage at a unit-cell point of a tile stored top row last.
uint8_t coverageAt(atlas::Buffer const& tile, ImageSize size, UnitPoint point)
{
    auto const width = unbox<size_t>(size.width);
    auto const height = unbox<size_t>(size.height);
    auto const x = std::min(width - 1, static_cast<size_t>(point.x * static_cast<double>(width)));
    auto const y = std::min(height - 1, static_cast<size_t>(point.y * static_cast<double>(height)));
    return tile[((height - 1 - y) * width) + x];
}

/// The coverage at a pixel of a tile stored top row last, y down.
uint8_t pixelAt(atlas::Buffer const& tile, ImageSize size, size_t x, size_t y)
{
    auto const width = unbox<size_t>(size.width);
    auto const height = unbox<size_t>(size.height);
    return tile[((height - 1 - y) * width) + x];
}

atlas::Buffer draw(char32_t codepoint, ImageSize size = TileSize, int lineThickness = 2)
{
    auto tile = legacyComputingGlyph(codepoint, size, lineThickness);
    REQUIRE(tile);
    return std::move(*tile);
}

TEST_CASE("LegacyComputingGlyphs spiral strokes survive small cells", "[legacy-computing]")
{
    auto constexpr Size = ImageSize { Width(8), Height(16) };
    auto const tile = draw(0x1CC7C, Size, 1);
    CHECK(pixelAt(tile, Size, 6, 4) > 0);
}

/// A glyph, a point its ink must cover and the point that would be covered were it upside down
/// or facing the other way.
struct Orientation
{
    char32_t codepoint;
    UnitPoint lit;
    UnitPoint dark;
};

// The expectations follow the character names and reference glyphs of the Unicode 17.0 code
// charts.
constexpr auto Orientations = std::array {
    Orientation { 0x1FBBE, { .25, .25 }, { .75, .75 } },     // negative diagonal middle right to lower centre
    Orientation { 0x1FBD0, { .5, .75 }, { .5, .25 } },       // diagonal middle right to lower left
    Orientation { 0x1FBD1, { .5, .25 }, { .5, .75 } },       // diagonal upper right to middle left
    Orientation { 0x1FBD2, { .5, .25 }, { .5, .75 } },       // diagonal upper left to middle right
    Orientation { 0x1FBD3, { .5, .75 }, { .5, .25 } },       // diagonal middle left to lower right
    Orientation { 0x1FBD4, { .25, .5 }, { .75, .5 } },       // diagonal upper left to lower centre
    Orientation { 0x1FBD5, { .75, .5 }, { .25, .5 } },       // diagonal upper centre to lower right
    Orientation { 0x1FBD8, { .25, .25 }, { .25, .75 } },     // upper left to middle centre to upper right
    Orientation { 0x1FBDA, { .25, .75 }, { .25, .25 } },     // lower left to middle centre to lower right
    Orientation { 0x1FBDC, { .25, .5 }, { .5, .1 } },        // upper left to lower centre to upper right
    Orientation { 0x1FBDE, { .25, .5 }, { .5, .9 } },        // lower left to upper centre to lower right
    Orientation { 0x1FBE0, { .5, .234 }, { .5, .766 } },     // top justified lower half white circle
    Orientation { 0x1FBE2, { .5, .766 }, { .5, .234 } },     // bottom justified upper half white circle
    Orientation { 0x1FBE4, { .5, .25 }, { .5, .75 } },       // upper centre one quarter block
    Orientation { 0x1FBE5, { .5, .75 }, { .5, .25 } },       // lower centre one quarter block
    Orientation { 0x1FBE6, { .25, .5 }, { .75, .5 } },       // middle left one quarter block
    Orientation { 0x1FBE8, { .5, .1 }, { .5, .9 } },         // top justified lower half black circle
    Orientation { 0x1FBEC, { .95, .05 }, { .05, .95 } },     // top right justified lower left quarter
    Orientation { 0x1FBED, { .05, .95 }, { .95, .05 } },     // bottom left justified upper right quarter
    Orientation { 0x1CC1B, { .97, .25 }, { .97, .75 } },     // horizontal and upper right
    Orientation { 0x1CC1C, { .97, .75 }, { .97, .25 } },     // horizontal and lower right
    Orientation { 0x1CC1D, { .5, .01 }, { .5, .99 } },       // top and upper left
    Orientation { 0x1CC1E, { .5, .99 }, { .5, .01 } },       // bottom and lower left
    Orientation { 0x1CC92, { .98, .4375 }, { .02, .4375 } }, // left-facing fish: the tail on the right
    Orientation { 0x1CC93, { .02, .4375 }, { .98, .4375 } }, // right-facing fish
    Orientation { 0x1FBB0, { .15, .5 }, { .85, .5 } },       // arrowhead-shaped pointer
    Orientation { 0x1CE1F, { .5, .5 }, { .5, .2 } },         // large type piece horizontal stroke
    Orientation { 0x1CC56, { .12, .5 }, { .95, .5 } },       // left-pointing rocket ship
    Orientation { 0x1CC58, { .88, .5 }, { .05, .5 } },       // right-pointing rocket ship
    Orientation { 0x1CC6B, { .85, .5 }, { .12, .5 } },       // black large circle minus left quarter
    Orientation { 0x1CC6C, { .5, .67 }, { .5, .33 } },       // black large circle minus upper quarter
    Orientation { 0x1CC70, { .9, .5 }, { .1, .5 } },         // left-facing snake head, open mouth
    Orientation { 0x1CC72, { .1, .5 }, { .9, .5 } },         // right-facing snake head, open mouth
    Orientation { 0x1CC78, { .05, .5 }, { .95, .5 } },       // left-pointing energy wave
    Orientation { 0x1CE16, { .75, .01 }, { .75, .99 } },     // vertical and top right
    Orientation { 0x1CE17, { .75, .99 }, { .75, .01 } },     // vertical and bottom right
    Orientation { 0x1CE18, { .25, .01 }, { .25, .99 } },     // vertical and top left
    Orientation { 0x1CE19, { .25, .99 }, { .25, .01 } },     // vertical and bottom left
    Orientation { 0x1CE90, { .1, .1 }, { .1, .9 } },         // upper left one sixteenth block
    Orientation { 0x1CE9F, { .9, .9 }, { .9, .1 } },         // lower right one sixteenth block
    Orientation { 0x1CEA0, { .75, .9 }, { .25, .9 } },       // right half lower one quarter block
    Orientation { 0x1CEA4, { .1, .75 }, { .1, .25 } },       // lower half left one quarter block
    Orientation { 0x1CEAC, { .9, .25 }, { .9, .75 } },       // upper half right one quarter block
};

/// Every codepoint this module draws.
std::vector<char32_t> drawnCodepoints()
{
    auto codepoints = std::vector<char32_t> {};
    for (auto const first: { char32_t { 0x1FB00 }, char32_t { 0x1CC00 } })
        for (auto const codepoint: std::views::iota(first, first + 0x300))
            if (isLegacyComputingGlyph(codepoint))
                codepoints.push_back(codepoint);
    return codepoints;
}

/// Where the second of two tiles sits relative to the first.
enum class Neighbour : uint8_t
{
    Right = 0,
    Below,
};

/// Asserts that ink leaving one tile across their shared edge enters its neighbour within a pixel.
void requireJoined(atlas::Buffer const& first,
                   atlas::Buffer const& second,
                   ImageSize size,
                   Neighbour neighbour)
{
    auto const width = unbox<size_t>(size.width);
    auto const height = unbox<size_t>(size.height);
    auto const length = neighbour == Neighbour::Right ? height : width;
    // The pixel `along` the shared edge, `across` pixels into the tile from its side of the edge.
    auto const lit = [&](atlas::Buffer const& tile, size_t along, size_t across) {
        return neighbour == Neighbour::Right ? pixelAt(tile, size, across, along) > 0x7F
                                             : pixelAt(tile, size, along, across) > 0x7F;
    };
    auto const lastAcross = neighbour == Neighbour::Right ? width - 1 : height - 1;
    for (auto const along: std::views::iota(size_t { 0 }, length))
    {
        if (!lit(first, along, lastAcross))
            continue;
        auto const from = along == 0 ? 0 : along - 1;
        auto const to = std::min(length - 1, along + 1);
        auto const met = std::ranges::any_of(std::views::iota(from, to + 1),
                                             [&](size_t other) { return lit(second, other, 0); });
        INFO(std::format("edge pixel {}", along));
        CHECK(met);
    }
}

/// Two glyphs whose drawings must continue across their shared edge.
struct Join
{
    char32_t first;
    char32_t second;
    Neighbour neighbour;
};

void requireJoins(std::span<Join const> joins)
{
    for (auto const& join: joins)
    {
        INFO(std::format(
            "U+{:X} and U+{:X}", static_cast<unsigned>(join.first), static_cast<unsigned>(join.second)));
        requireJoined(draw(join.first), draw(join.second), TileSize, join.neighbour);
    }
}

/// Asserts that two tiles share ink across their common edge somewhere. A picture's parts meet,
/// but need not continue pixel for pixel: a runner's body is wider than the legs beneath it.
void requireTouching(std::span<Join const> joins)
{
    for (auto const& join: joins)
    {
        INFO(std::format(
            "U+{:X} and U+{:X}", static_cast<unsigned>(join.first), static_cast<unsigned>(join.second)));
        auto const first = draw(join.first);
        auto const second = draw(join.second);
        auto const width = unbox<size_t>(TileSize.width);
        auto const height = unbox<size_t>(TileSize.height);
        auto const right = join.neighbour == Neighbour::Right;
        auto const touches =
            std::ranges::any_of(std::views::iota(size_t { 0 }, right ? height : width), [&](size_t along) {
                return right ? pixelAt(first, TileSize, width - 1, along) > 0x7F
                                   && pixelAt(second, TileSize, 0, along) > 0x7F
                             : pixelAt(first, TileSize, along, height - 1) > 0x7F
                                   && pixelAt(second, TileSize, along, 0) > 0x7F;
            });
        CHECK(touches);
    }
}

} // namespace

TEST_CASE("LegacyComputingGlyphs.drawsExactlyWhatItClaims", "[legacy-computing]")
{
    for (auto const first: { char32_t { 0x1FB00 }, char32_t { 0x1CC00 } })
        for (auto const codepoint: std::views::iota(first, first + 0x300))
        {
            INFO(std::format("U+{:X}", static_cast<unsigned>(codepoint)));
            auto const tile = legacyComputingGlyph(codepoint, TileSize, 2);
            CHECK(tile.has_value() == isLegacyComputingGlyph(codepoint));
            if (tile)
            {
                CHECK(tile->size() == TileSize.area());
                CHECK(std::ranges::any_of(*tile, [](uint8_t v) { return v != 0; }));
            }
        }
}

TEST_CASE("LegacyComputingGlyphs.orientation", "[legacy-computing]")
{
    for (auto const& expectation: Orientations)
    {
        INFO(std::format("U+{:X}", static_cast<unsigned>(expectation.codepoint)));
        auto const tile = draw(expectation.codepoint);
        CHECK(coverageAt(tile, TileSize, expectation.lit) > 0x7F);
        CHECK(coverageAt(tile, TileSize, expectation.dark) == 0);
    }
}

TEST_CASE("LegacyComputingGlyphs.everyGlyphIsDistinct", "[legacy-computing]")
{
    // U+1CDF4, the forward-facing runner's straight legs, is a centred bar the height of the
    // picture's square; in a cell twice as tall as wide that is exactly U+1FBE4, UPPER CENTRE
    // ONE QUARTER BLOCK.
    constexpr auto AlikeInATallCell = char32_t { 0x1CDF4 };
    auto seen = std::map<atlas::Buffer, char32_t> {};
    for (auto const codepoint: drawnCodepoints())
    {
        if (codepoint == AlikeInATallCell)
            continue;
        auto const [it, inserted] = seen.emplace(draw(codepoint), codepoint);
        INFO(std::format(
            "U+{:X} looks like U+{:X}", static_cast<unsigned>(codepoint), static_cast<unsigned>(it->second)));
        CHECK(inserted);
    }
}

TEST_CASE("LegacyComputingGlyphs.octantsLightTheirNamedEighths", "[legacy-computing]")
{
    auto constexpr Size = ImageSize { Width(16), Height(32) };
    // U+1CD00 is BLOCK OCTANT-3: the left half of the second row of four.
    auto const octant3 = draw(0x1CD00, Size);
    CHECK(coverageAt(octant3, Size, { .25, .3 }) == 0xFF);
    CHECK(coverageAt(octant3, Size, { .75, .3 }) == 0);
    CHECK(coverageAt(octant3, Size, { .25, .1 }) == 0);
    for (auto const codepoint: std::views::iota(char32_t { 0x1CD00 }, char32_t { 0x1CDE6 }))
    {
        INFO(std::format("U+{:X}", static_cast<unsigned>(codepoint)));
        auto const tile = draw(codepoint, Size);
        auto const lit = std::ranges::count(tile, uint8_t { 0xFF });
        CHECK(lit % 64 == 0);
        CHECK(std::ranges::count(tile, uint8_t { 0 }) + lit == static_cast<long>(Size.area()));
    }
}

TEST_CASE("LegacyComputingGlyphs.twelfthCirclesTileIntoACircle", "[legacy-computing]")
{
    // A 4×4 block of cells: the twelve around the edge make one large circle, the 2×2 in the middle
    // a small one. The two circles do not touch, so only cells of the same circle must join.
    constexpr auto Joins = std::array {
        Join { 0x1CC30, 0x1CC31, Neighbour::Right }, Join { 0x1CC31, 0x1CC32, Neighbour::Right },
        Join { 0x1CC32, 0x1CC33, Neighbour::Right }, Join { 0x1CC3C, 0x1CC3D, Neighbour::Right },
        Join { 0x1CC3D, 0x1CC3E, Neighbour::Right }, Join { 0x1CC3E, 0x1CC3F, Neighbour::Right },
        Join { 0x1CC30, 0x1CC34, Neighbour::Below }, Join { 0x1CC34, 0x1CC38, Neighbour::Below },
        Join { 0x1CC38, 0x1CC3C, Neighbour::Below }, Join { 0x1CC33, 0x1CC37, Neighbour::Below },
        Join { 0x1CC37, 0x1CC3B, Neighbour::Below }, Join { 0x1CC3B, 0x1CC3F, Neighbour::Below },
        Join { 0x1CC35, 0x1CC36, Neighbour::Right }, Join { 0x1CC39, 0x1CC3A, Neighbour::Right },
        Join { 0x1CC35, 0x1CC39, Neighbour::Below }, Join { 0x1CC36, 0x1CC3A, Neighbour::Below },
    };
    requireJoins(Joins);
}

TEST_CASE("LegacyComputingGlyphs.picturesJoinAcrossCells", "[legacy-computing]")
{
    constexpr auto Joins = std::array {
        Join { 0x1CCA4, 0x1CCA5, Neighbour::Right }, // flying saucer halves
        Join { 0x1CCA6, 0x1CCA7, Neighbour::Right }, // face, upper halves
        Join { 0x1CCA6, 0x1CCAA, Neighbour::Below }, // face, left halves
        Join { 0x1CCAA, 0x1CCAB, Neighbour::Right }, // face, lower halves
        Join { 0x1CCB2, 0x1CCB3, Neighbour::Right }, // television
        Join { 0x1CCB2, 0x1CCB4, Neighbour::Below }, //
        Join { 0x1CCB6, 0x1CCB7, Neighbour::Right }, // microcomputer
        Join { 0x1CCB6, 0x1CCB8, Neighbour::Below }, //
        Join { 0x1CCB8, 0x1CCB9, Neighbour::Right }, //
        Join { 0x1CCBA, 0x1CCBC, Neighbour::Below }, // king
        Join { 0x1CCBC, 0x1CCBD, Neighbour::Right }, //
        Join { 0x1CCCA, 0x1CCCC, Neighbour::Below }, // knight
        Join { 0x1CCD2, 0x1CCD4, Neighbour::Below }, // standing knight
        Join { 0x1CDE6, 0x1CDE7, Neighbour::Below }, // standing person
        Join { 0x1CDE8, 0x1CDE9, Neighbour::Below }, // right-facing runner
        Join { 0x1CDF0, 0x1CDF1, Neighbour::Below }, // forward-facing runner
        Join { 0x1CDF6, 0x1CDF4, Neighbour::Below }, // flailing robot on straight legs
        Join { 0x1FBB2, 0x1FBB3, Neighbour::Right }, // running man
        Join { 0x1FBC1, 0x1FBC2, Neighbour::Right }, // pointing index, left and middle thirds
        Join { 0x1FBC2, 0x1FBC3, Neighbour::Right }, // pointing index, middle and right thirds
    };
    requireTouching(Joins);
}

TEST_CASE("LegacyComputingGlyphs.outlinedCharactersAreHollow", "[legacy-computing]")
{
    // U+1CCDE is OUTLINED LATIN CAPITAL LETTER I: its stem is cut out down the middle.
    auto const letterI = draw(0x1CCDE);
    CHECK(coverageAt(letterI, TileSize, { .5, .5 }) == 0);
    CHECK(coverageAt(letterI, TileSize, { .58, .5 }) == 0xFF);
    CHECK(coverageAt(letterI, TileSize, { .1, .5 }) == 0);
}

TEST_CASE("LegacyComputingGlyphs.inductorThirdsJoin", "[legacy-computing]")
{
    auto const left = draw(0x1CC0B);
    auto const middle = draw(0x1CC0C);
    auto const right = draw(0x1CC0D);
    requireJoined(left, middle, TileSize, Neighbour::Right);
    requireJoined(middle, right, TileSize, Neighbour::Right);
    // The leads leave the coil at mid-height, so the coil joins a wire.
    CHECK(coverageAt(left, TileSize, { 0, .5 }) > 0x7F);
    CHECK(coverageAt(right, TileSize, { .99, .5 }) > 0x7F);
}

TEST_CASE("LegacyComputingGlyphs.edgeLinesKeepTheirWidth", "[legacy-computing]")
{
    // U+1CC1D runs along the top edge: inset, every column of the line is fully lit.
    auto const tile = draw(0x1CC1D);
    for (auto const x: std::views::iota(size_t { 4 }, size_t { 28 }))
        CHECK(pixelAt(tile, TileSize, x, 0) == 0xFF);
}

namespace
{

/// One cell of a picture: its glyph and where the cell sits in the picture.
struct PicturePart
{
    char32_t codepoint;
    size_t column;
    size_t row;
};

/// The width of a picture's ink over its height, its cells laid out at the given size.
double inkAspect(std::span<PicturePart const> parts, ImageSize size)
{
    auto const width = unbox<size_t>(size.width);
    auto const height = unbox<size_t>(size.height);
    auto left = std::numeric_limits<size_t>::max();
    auto right = size_t { 0 };
    auto top = std::numeric_limits<size_t>::max();
    auto bottom = size_t { 0 };
    for (auto const& part: parts)
    {
        auto const tile = draw(part.codepoint, size);
        for (auto const y: std::views::iota(size_t { 0 }, height))
            for (auto const x: std::views::iota(size_t { 0 }, width))
                if (pixelAt(tile, size, x, y) > 0x7F)
                {
                    left = std::min(left, (part.column * width) + x);
                    right = std::max(right, (part.column * width) + x);
                    top = std::min(top, (part.row * height) + y);
                    bottom = std::max(bottom, (part.row * height) + y);
                }
    }
    REQUIRE(left <= right);
    return static_cast<double>(right - left + 1) / static_cast<double>(bottom - top + 1);
}

} // namespace

TEST_CASE("LegacyComputingGlyphs.picturesKeepTheirShape", "[legacy-computing]")
{
    // The ink of a picture is as wide for its height in a narrow cell as in a wide one.
    auto const saucer = std::array { PicturePart { 0x1CCA4, 0, 0 }, PicturePart { 0x1CCA5, 1, 0 } };
    auto const goKart = std::array { PicturePart { 0x1CC00, 0, 0 } };
    auto const stickFigure = std::array { PicturePart { 0x1CC03, 0, 0 } };
    auto const robot = std::array { PicturePart { 0x1CC5B, 0, 0 }, PicturePart { 0x1CC5E, 0, 1 } };
    auto const pictures = std::array { std::span<PicturePart const> { saucer },
                                       std::span<PicturePart const> { goKart },
                                       std::span<PicturePart const> { stickFigure },
                                       std::span<PicturePart const> { robot } };
    for (auto const& picture: pictures)
    {
        INFO(std::format("U+{:04X}", static_cast<uint32_t>(picture.front().codepoint)));
        auto const narrow = inkAspect(picture, ImageSize { Width(20), Height(50) });
        auto const wide = inkAspect(picture, ImageSize { Width(40), Height(48) });
        CHECK(std::abs(narrow - wide) < 0.1 * narrow);
    }
}

TEST_CASE("LegacyComputingGlyphs.shapesMeetingInAPixelCoverItWhole", "[legacy-computing]")
{
    // The television's frame ends and its left leg begins at y = 26 of 32 picture units. In a
    // 20×64 cell that edge falls halfway down row 12 of U+1CCB4, so each shape covers half of the
    // pixel above the leg: together they cover all of it, with no seam between them.
    constexpr auto Size = ImageSize { Width(20), Height(64) };
    CHECK(pixelAt(draw(0x1CCB4, Size), Size, 8, 12) == 0xFF);
}

TEST_CASE("LegacyComputingGlyphs.picturesKeepTheirHoles", "[legacy-computing]")
{
    // U+1CDFB is UP-POINTING FROG: a body whose oval back is cut out, drawn in the centred square
    // of the tall tile — rows 16 to 48 of 64.
    auto const frog = draw(0x1CDFB);
    CHECK(coverageAt(frog, TileSize, { .5, .5 }) == 0);
    CHECK(coverageAt(frog, TileSize, { .5, (16 + (5.5 * 4)) / 64.0 }) == 0xFF);
    CHECK(coverageAt(frog, TileSize, { .5, .1 }) == 0);
}
