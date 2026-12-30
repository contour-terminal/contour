#include <vtbackend/core/Color.hpp>
#include <vtbackend/shell/Folding.hpp>

#include <vtrasterizer/BoxDrawingRenderer.hpp>
#include <vtrasterizer/GridMetrics.hpp>
#include <vtrasterizer/RendererTestHelpers.hpp>
#include <vtrasterizer/TextClusterGrouper.hpp>
#include <vtrasterizer/TextureAtlas.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace vtrasterizer;
using namespace vtbackend;
using namespace std::string_view_literals;

// Forward declare the test class to match the friend declaration
namespace vtrasterizer
{
class BoxDrawingRendererTest
{
  public:
    /// Builds a box-drawing table glyph through a renderer of @p style.
    static std::optional<atlas::Buffer> buildBoxElements(BoxDrawingStyle style,
                                                         char32_t codepoint,
                                                         ImageSize size,
                                                         int lineThickness,
                                                         size_t supersampling = 1)
    {
        auto const gridMetrics = gridMetricsFor(size, lineThickness);
        auto const renderer = BoxDrawingRenderer(gridMetrics, style);
        return renderer.buildBoxElements(codepoint, size, lineThickness, supersampling);
    }

    /// Builds elements via the non-static buildElements() path through a renderer of @p style.
    static std::optional<atlas::Buffer> buildElements(BoxDrawingStyle style,
                                                      char32_t codepoint,
                                                      ImageSize size,
                                                      int lineThickness)
    {
        auto const gridMetrics = gridMetricsFor(size, lineThickness);
        auto renderer = BoxDrawingRenderer(gridMetrics, style);
        return renderer.buildElements(codepoint, size, lineThickness);
    }
};
} // namespace vtrasterizer

namespace
{
struct TestTileData
{
    vtbackend::ImageSize bitmapSize;
    vtrasterizer::atlas::Format bitmapFormat;
    std::vector<uint8_t> bitmap;
};
} // namespace

TEST_CASE("Powerline inverse dividers complement the solid dividers", "[boxdrawing][powerline]")
{
    for (auto const size: { ImageSize { Width(11), Height(21) },
                            ImageSize { Width(16), Height(32) },
                            ImageSize { Width(17), Height(33) } })
        for (auto const solid: { char32_t { 0xE0B0 }, char32_t { 0xE0B2 } })
        {
            auto const inverse = solid == 0xE0B0 ? char32_t { 0xE0D7 } : char32_t { 0xE0D6 };
            CAPTURE(unbox<int>(size.width), unbox<int>(size.height), static_cast<unsigned>(solid));
            REQUIRE(BoxDrawingRenderer::renderable(inverse));
            auto const divider = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, solid, size, 1);
            auto const cutout = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, inverse, size, 1);
            REQUIRE(divider);
            REQUIRE(cutout);
            REQUIRE(divider->size() == cutout->size());
            // Supersampling truncates each alpha average independently, losing at most one unit.
            CHECK(std::ranges::all_of(std::views::iota(size_t { 0 }, divider->size()), [&](auto index) {
                auto const coverage = static_cast<int>((*divider)[index]) + (*cutout)[index];
                return coverage >= 254 && coverage <= 255;
            }));
        }
}

/// Counts the number of non-zero pixels in a buffer.
static size_t countLitPixels(atlas::Buffer const& buffer)
{
    return static_cast<size_t>(std::ranges::count_if(buffer, [](uint8_t v) { return v > 0; }));
}

/// Computes a horizontal mirror of a buffer.
static atlas::Buffer horizontalMirror(atlas::Buffer const& buffer, ImageSize size)
{
    auto const w = unbox<size_t>(size.width);
    auto const h = unbox<size_t>(size.height);
    auto mirrored = atlas::Buffer(buffer.size());
    for (auto y: std::views::iota(0zu, h))
        for (auto x: std::views::iota(0zu, w))
            mirrored[(y * w) + x] = buffer[(y * w) + (w - 1 - x)];
    return mirrored;
}

/// Computes a vertical mirror of a buffer.
static atlas::Buffer verticalMirror(atlas::Buffer const& buffer, ImageSize size)
{
    auto const w = unbox<size_t>(size.width);
    auto const h = unbox<size_t>(size.height);
    auto mirrored = atlas::Buffer(buffer.size());
    for (auto y: std::views::iota(0zu, h))
        for (auto x: std::views::iota(0zu, w))
            mirrored[(y * w) + x] = buffer[((h - 1 - y) * w) + x];
    return mirrored;
}

/// Counts the pixels at which exactly one of the two same-sized buffers is lit.
[[nodiscard]] static size_t litMismatches(atlas::Buffer const& a, atlas::Buffer const& b)
{
    return static_cast<size_t>(std::ranges::count_if(std::views::iota(0zu, a.size()),
                                                     [&](size_t i) { return (a[i] > 0) != (b[i] > 0); }));
}

namespace
{

/// Which way a glyph is mirrored.
enum class MirrorAxis : uint8_t
{
    Vertical,   ///< Top to bottom.
    Horizontal, ///< Left to right.
};

/// Builds the glyphs @p glyph and @p mirrorOfGlyph, as every test of this file does.
/// @return How many pixels differ in being lit between @p glyph mirrored along @p axis and @p mirrorOfGlyph.
[[nodiscard]] size_t mirrorMismatches(
    MirrorAxis axis, char32_t glyph, char32_t mirrorOfGlyph, ImageSize size, int lineThickness)
{
    auto const first = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, glyph, size, lineThickness);
    auto const second =
        BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, mirrorOfGlyph, size, lineThickness);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    auto const mirrored =
        axis == MirrorAxis::Vertical ? verticalMirror(*first, size) : horizontalMirror(*first, size);
    return litMismatches(mirrored, *second);
}

} // namespace

TEST_CASE("Powerline basic separators fit their tiles and preserve diagonal aliases", "[powerline]")
{
    for (auto const size: { ImageSize { Width(11), Height(21) }, ImageSize { Width(16), Height(32) } })
    {
        for (auto const codepoint:
             { U'\uE0B1', U'\uE0B3', U'\uE0B8', U'\uE0B9', U'\uE0BB', U'\uE0BD', U'\uE0BF' })
        {
            REQUIRE(BoxDrawingRenderer::renderable(codepoint));
            auto const tile = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, size, 1);
            REQUIRE(tile);
            CHECK(tile->size() == size.area());
            CHECK(countLitPixels(*tile) > 0);
            CHECK(countLitPixels(*tile) < tile->size());
        }
        auto const lowerLeft = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, U'\uE0B8', size, 1);
        REQUIRE(lowerLeft);
        CHECK(lowerLeft->front() == 255);
        CHECK(lowerLeft->back() == 0);
        for (auto const& pair: { std::pair { U'\uE0B9', U'\uE0BF' }, std::pair { U'\uE0BB', U'\uE0BD' } })
            CHECK(BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, pair.first, size, 1)
                  == BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, pair.second, size, 1));
        for (auto const codepoint: { U'\uE0B1', U'\uE0B3' })
        {
            auto const chevron =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, size, 1);
            REQUIRE(chevron);
            auto const width = size.width.as<size_t>();
            auto const middle = size.height.as<size_t>() / 2;
            auto const edgeCoverage = [&](size_t column) {
                auto coverage = 0;
                for (auto const row: std::views::iota(middle - 1, middle + 2))
                    coverage += (*chevron)[(row * width) + column];
                return coverage;
            };
            if (codepoint == U'\uE0B1')
            {
                CHECK(edgeCoverage(0) == 0);
                CHECK(edgeCoverage(width - 1) > 0);
            }
            else
            {
                CHECK(edgeCoverage(0) > 0);
                CHECK(edgeCoverage(width - 1) == 0);
            }
        }
    }
}

TEST_CASE("BoxDrawingRenderer", "[renderer]")
{
    // ...

    SECTION("rasterize 0x2500 (HORIZ)")
    {
        auto const codepoint = char32_t { 0x2500 };
        auto const size = ImageSize { Width(5), Height(5) }; // Smaller size for easier matching
        auto const lineThickness = 1;

        auto const buffer = vtrasterizer::BoxDrawingRendererTest::buildBoxElements(
            BoxDrawingStyle {}, codepoint, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       ".....",
                                       ".....",
                                       "#####",
                                       ".....",
                                       ".....",
                                   });
    }

    SECTION("rasterize 0x2502 (VERT)")
    {
        auto const codepoint = char32_t { 0x2502 };
        auto const size = ImageSize { Width(5), Height(5) };
        auto const lineThickness = 1;

        auto const buffer = vtrasterizer::BoxDrawingRendererTest::buildBoxElements(
            BoxDrawingStyle {}, codepoint, size, lineThickness);
        REQUIRE(buffer.has_value());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       "..#..",
                                       "..#..",
                                       "..#..",
                                       "..#..",
                                       "..#..",
                                   });
    }

    SECTION("rasterize 0x256C (DOUBLE VERT AND HORIZ)")
    {
        auto const codepoint = char32_t { 0x256C };
        auto const size = ImageSize { Width(10), Height(10) };
        auto const lineThickness = 1;

        auto const buffer = vtrasterizer::BoxDrawingRendererTest::buildBoxElements(
            BoxDrawingStyle {}, codepoint, size, lineThickness);
        REQUIRE(buffer.has_value());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       "....#.#...",
                                       "....#.#...",
                                       "....#.#...",
                                       "....#.#...",
                                       "#####.####",
                                       "..........",
                                       "#####.####",
                                       "....#.#...",
                                       "....#.#...",
                                       "....#.#...",
                                   });
    }
}

TEST_CASE("BoxDrawingRenderer.renderable.math_symbols", "[renderer]")
{
    // Parenthesis pieces must be renderable
    for (auto cp = char32_t { 0x239B }; cp <= char32_t { 0x23A0 }; ++cp)
    {
        INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
        CHECK(BoxDrawingRenderer::renderable(cp));
    }

    // All 13 new mathematical symbols must be renderable
    for (auto cp = char32_t { 0x23A7 }; cp <= char32_t { 0x23B3 }; ++cp)
    {
        INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
        CHECK(BoxDrawingRenderer::renderable(cp));
    }

    // Existing square bracket range must remain renderable
    for (auto cp = char32_t { 0x23A1 }; cp <= char32_t { 0x23A6 }; ++cp)
    {
        INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
        CHECK(BoxDrawingRenderer::renderable(cp));
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.extensions", "[renderer]")
{
    auto const size = ImageSize { Width(8), Height(16) };
    auto const lineThickness = 1;

    SECTION("0x23AA CURLY BRACKET EXTENSION produces non-empty vertical line")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x23AA }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        CHECK(litPixels > 0);

        // The vertical line should have lit pixels in every row
        auto const w = unbox<size_t>(size.width);
        auto const h = unbox<size_t>(size.height);
        for (auto y: std::views::iota(0zu, h))
        {
            auto rowLit = size_t { 0 };
            for (auto x: std::views::iota(0zu, w))
                if ((*buffer)[(y * w) + x] > 0)
                    ++rowLit;
            INFO("Row " << y << " should have lit pixels");
            CHECK(rowLit > 0);
        }
    }

    SECTION("0x23AE INTEGRAL EXTENSION produces same output as 0x23AA")
    {
        auto const extBuf = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x23AA }, size, lineThickness);
        auto const intBuf = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x23AE }, size, lineThickness);
        REQUIRE(extBuf.has_value());
        REQUIRE(intBuf.has_value());
        CHECK(*extBuf == *intBuf);
    }

    SECTION("0x23AF HORIZONTAL LINE EXTENSION produces non-empty horizontal line")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x23AF }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        CHECK(litPixels > 0);

        // The horizontal line should have lit pixels in every column
        auto const w = unbox<size_t>(size.width);
        auto const h = unbox<size_t>(size.height);
        for (auto x: std::views::iota(0zu, w))
        {
            auto colLit = size_t { 0 };
            for (auto y: std::views::iota(0zu, h))
                if ((*buffer)[(y * w) + x] > 0)
                    ++colLit;
            INFO("Column " << x << " should have lit pixels");
            CHECK(colLit > 0);
        }
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.hooks", "[renderer]")
{
    auto const size = ImageSize { Width(10), Height(20) };
    auto const lineThickness = 1;

    SECTION("all hook codepoints produce non-empty buffers of correct size")
    {
        for (auto cp: { char32_t { 0x23A7 }, char32_t { 0x23A9 }, char32_t { 0x23AB }, char32_t { 0x23AD } })
        {
            INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
            auto const buffer =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, cp, size, lineThickness);
            REQUIRE(buffer.has_value());
            REQUIRE(buffer->size() == size.area());
            CHECK(countLitPixels(*buffer) > 0);
        }
    }

    SECTION("left upper hook is vertical mirror of left lower hook")
    {
        // Due to integer rounding in arc rendering, allow small differences
        // Allow up to 10% pixel differences due to rounding
        CHECK(mirrorMismatches(
                  MirrorAxis::Vertical, char32_t { 0x23A7 }, char32_t { 0x23A9 }, size, lineThickness)
              < size.area() / 10);
    }

    SECTION("left and right upper hooks are approximate horizontal mirrors")
    {
        CHECK(mirrorMismatches(
                  MirrorAxis::Horizontal, char32_t { 0x23A7 }, char32_t { 0x23AB }, size, lineThickness)
              < size.area() / 10);
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.middle_pieces", "[renderer]")
{
    auto const size = ImageSize { Width(10), Height(20) };
    auto const lineThickness = 1;

    SECTION("middle pieces produce non-empty buffers")
    {
        for (auto cp: { char32_t { 0x23A8 }, char32_t { 0x23AC } })
        {
            INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
            auto const buffer =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, cp, size, lineThickness);
            REQUIRE(buffer.has_value());
            REQUIRE(buffer->size() == size.area());
            CHECK(countLitPixels(*buffer) > 0);
        }
    }

    SECTION("left and right middle pieces are approximate horizontal mirrors")
    {
        CHECK(mirrorMismatches(
                  MirrorAxis::Horizontal, char32_t { 0x23A8 }, char32_t { 0x23AC }, size, lineThickness)
              < size.area() / 10);
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.sections", "[renderer]")
{
    auto const size = ImageSize { Width(10), Height(20) };
    auto const lineThickness = 1;

    SECTION("bracket sections produce non-empty buffers")
    {
        for (auto cp: { char32_t { 0x23B0 }, char32_t { 0x23B1 } })
        {
            INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
            auto const buffer =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, cp, size, lineThickness);
            REQUIRE(buffer.has_value());
            REQUIRE(buffer->size() == size.area());
            CHECK(countLitPixels(*buffer) > 0);
        }
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.summation", "[renderer]")
{
    auto const size = ImageSize { Width(10), Height(20) };
    auto const lineThickness = 1;

    SECTION("summation pieces produce non-empty buffers")
    {
        for (auto cp: { char32_t { 0x23B2 }, char32_t { 0x23B3 } })
        {
            INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
            auto const buffer =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, cp, size, lineThickness);
            REQUIRE(buffer.has_value());
            REQUIRE(buffer->size() == size.area());
            CHECK(countLitPixels(*buffer) > 0);
        }
    }

    SECTION("summation top and bottom are approximate vertical mirrors")
    {
        CHECK(mirrorMismatches(
                  MirrorAxis::Vertical, char32_t { 0x23B2 }, char32_t { 0x23B3 }, size, lineThickness)
              < size.area() / 10);
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.parenthesis_hooks", "[renderer]")
{
    auto const size = ImageSize { Width(10), Height(20) };
    auto const lineThickness = 1;

    SECTION("all parenthesis hook codepoints produce non-empty buffers of correct size")
    {
        for (auto cp: { char32_t { 0x239B }, char32_t { 0x239D }, char32_t { 0x239E }, char32_t { 0x23A0 } })
        {
            INFO("Codepoint: U+" << std::hex << static_cast<uint32_t>(cp));
            auto const buffer =
                BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, cp, size, lineThickness);
            REQUIRE(buffer.has_value());
            REQUIRE(buffer->size() == size.area());
            CHECK(countLitPixels(*buffer) > 0);
        }
    }

    SECTION("left upper hook is vertical mirror of left lower hook")
    {
        // Allow up to 10% pixel differences due to rounding
        CHECK(mirrorMismatches(
                  MirrorAxis::Vertical, char32_t { 0x239B }, char32_t { 0x239D }, size, lineThickness)
              < size.area() / 10);
    }

    SECTION("left and right upper hooks are approximate horizontal mirrors")
    {
        CHECK(mirrorMismatches(
                  MirrorAxis::Horizontal, char32_t { 0x239B }, char32_t { 0x239E }, size, lineThickness)
              < size.area() / 10);
    }
}

TEST_CASE("BoxDrawingRenderer.math_symbols.parenthesis_extensions", "[renderer]")
{
    auto const size = ImageSize { Width(8), Height(16) };
    auto const lineThickness = 1;

    SECTION("left extension: non-empty, lit pixels only in left half")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x239C }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        CHECK(litPixels > 0);

        // Verify lit pixels are edge-aligned to the left
        auto const w = unbox<size_t>(size.width);
        auto const h = unbox<size_t>(size.height);
        for (auto y: std::views::iota(0zu, h))
            for (auto x: std::views::iota(w / 2, w))
            {
                INFO("Row " << y << ", Col " << x << " should be dark (right half)");
                CHECK((*buffer)[(y * w) + x] == 0);
            }
    }

    SECTION("right extension: non-empty, lit pixels only in right half")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x239F }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        CHECK(litPixels > 0);

        // Verify lit pixels are edge-aligned to the right
        auto const w = unbox<size_t>(size.width);
        auto const h = unbox<size_t>(size.height);
        for (auto y: std::views::iota(0zu, h))
            for (auto x: std::views::iota(0zu, w / 2))
            {
                INFO("Row " << y << ", Col " << x << " should be dark (left half)");
                CHECK((*buffer)[(y * w) + x] == 0);
            }
    }

    SECTION("left extension is exact horizontal mirror of right extension")
    {
        auto const leftExt = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x239C }, size, lineThickness);
        auto const rightExt = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x239F }, size, lineThickness);
        REQUIRE(leftExt.has_value());
        REQUIRE(rightExt.has_value());
        auto const mirrored = horizontalMirror(*leftExt, size);
        CHECK(mirrored == *rightExt);
    }
}

TEST_CASE("BoxDrawingRenderer.shade_characters", "[renderer]")
{
    auto const size = ImageSize { Width(8), Height(8) };
    auto const lineThickness = 1;

    SECTION("shade codepoints are renderable")
    {
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x2591 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x2592 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x2593 }));
    }

    SECTION("0x2591 LIGHT SHADE produces ~25% lit pixels")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2591 }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        // 25% of 64 pixels = 16
        CHECK(litPixels == size.area() / 4);
    }

    SECTION("0x2592 MEDIUM SHADE produces ~50% lit pixels")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2592 }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        // 50% of 64 pixels = 32
        CHECK(litPixels == size.area() / 2);
    }

    SECTION("0x2593 DARK SHADE produces ~75% lit pixels")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2593 }, size, lineThickness);
        REQUIRE(buffer.has_value());
        REQUIRE(buffer->size() == size.area());
        auto const litPixels = countLitPixels(*buffer);
        // 75% of 64 pixels = 48
        CHECK(litPixels == 3 * size.area() / 4);
    }

    SECTION("LIGHT SHADE and DARK SHADE are complementary")
    {
        auto const light = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2591 }, size, lineThickness);
        auto const dark = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2593 }, size, lineThickness);
        REQUIRE(light.has_value());
        REQUIRE(dark.has_value());
        // Every pixel that is lit in light shade is dark in dark shade and vice versa
        for (auto i: std::views::iota(0zu, light->size()))
            CHECK(((*light)[i] > 0) != ((*dark)[i] > 0));
    }

    SECTION("0x2591 LIGHT SHADE bitmap pattern")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2591 }, size, lineThickness);
        REQUIRE(buffer.has_value());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       "........",
                                       "#.#.#.#.",
                                       "........",
                                       "#.#.#.#.",
                                       "........",
                                       "#.#.#.#.",
                                       "........",
                                       "#.#.#.#.",
                                   });
    }

    SECTION("0x2592 MEDIUM SHADE bitmap pattern")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2592 }, size, lineThickness);
        REQUIRE(buffer.has_value());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       ".#.#.#.#",
                                       "#.#.#.#.",
                                       ".#.#.#.#",
                                       "#.#.#.#.",
                                       ".#.#.#.#",
                                       "#.#.#.#.",
                                       ".#.#.#.#",
                                       "#.#.#.#.",
                                   });
    }

    SECTION("0x2593 DARK SHADE bitmap pattern")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x2593 }, size, lineThickness);
        REQUIRE(buffer.has_value());

        auto const tileData = TestTileData { .bitmapSize = size,
                                             .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                             .bitmap = *buffer };

        vtrasterizer::verifyBitmap(tileData,
                                   {
                                       "########",
                                       ".#.#.#.#",
                                       "########",
                                       ".#.#.#.#",
                                       "########",
                                       ".#.#.#.#",
                                       "########",
                                       ".#.#.#.#",
                                   });
    }
}

TEST_CASE("BoxDrawingRenderer.solidTriangles", "[boxdrawing]")
{
    // Contour draws these itself rather than leaving them to the font: a font's ▼/▶ are small, thin
    // and inconsistent between families, which is what made the fold-column marker hard to see and
    // hard to recognise as a control. Drawn here they are cell-proportionate in every font.
    auto constexpr Size = ImageSize { Width(8), Height(8) };
    auto constexpr LineThickness = 1;

    SECTION("every fold-column glyph is drawn here, not by the font")
    {
        // The fold column's docstring promises its glyphs come from this renderer. Nothing else
        // enforces that: a sixth FoldMarker whose glyph fell outside renderable() would silently
        // drop back to the font and look wrong at runtime, with no build or test failure.
        using vtbackend::FoldMarker;
        for (auto const marker:
             { FoldMarker::Expanded, FoldMarker::Collapsed, FoldMarker::Body, FoldMarker::BodyEnd })
        {
            INFO("marker " << std::format("{}", marker));
            CHECK(BoxDrawingRenderer::renderable(vtbackend::foldMarkerGlyph(marker)));
        }
    }

    SECTION("renderable() claims them, so the font is never consulted")
    {
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x25B6 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x25BC }));

        // Their neighbours in the U+25A0..25FF block are still on the TODO list and must keep
        // falling through to the font rather than rendering as nothing.
        CHECK(!BoxDrawingRenderer::renderable(char32_t { 0x25B2 }));
        CHECK(!BoxDrawingRenderer::renderable(char32_t { 0x25C0 }));
    }

    SECTION("0x25BC BLACK DOWN-POINTING TRIANGLE has its base on top")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x25BC }, Size, LineThickness);
        REQUIRE(buffer.has_value());

        // The atlas buffer is bottom-up -- row 0 is the BOTTOM of the glyph, as U+2580 UPPER HALF
        // BLOCK lighting rows 4..7 shows -- so the art below is upside down: its LAST line is the
        // triangle's base along the top of the cell, and its apex is four rows below that.
        vtrasterizer::verifyBitmap(TestTileData { .bitmapSize = Size,
                                                  .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                                  .bitmap = *buffer },
                                   {
                                       "........",
                                       "........",
                                       "........",
                                       "....#...",
                                       "...##...",
                                       "..####..",
                                       ".######.",
                                       "########",
                                   });
    }

    SECTION("0x25B6 BLACK RIGHT-POINTING TRIANGLE has its base on the left")
    {
        auto const buffer = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle {}, char32_t { 0x25B6 }, Size, LineThickness);
        REQUIRE(buffer.has_value());

        // Full height down the left edge, tapering to an apex at mid-width: pointing right.
        // Near-symmetric top to bottom, so the bottom-up buffer order barely shows here.
        vtrasterizer::verifyBitmap(TestTileData { .bitmapSize = Size,
                                                  .bitmapFormat = vtrasterizer::atlas::Format::Red,
                                                  .bitmap = *buffer },
                                   {
                                       "#.......",
                                       "##......",
                                       "###.....",
                                       "#####...",
                                       "####....",
                                       "###.....",
                                       "##......",
                                       "#.......",
                                   });
    }
}

/// Builds each of @p codepoints in every cell from 1x1 up to 11x11 device pixels, and holds the builder to a
/// buffer of exactly the cell's size: a small font at a low DPI can hand it a cell only a few pixels wide.
static void checkBuiltInTinyCells(std::span<char32_t const> codepoints)
{
    for (auto const width: std::views::iota(1, 12))
    {
        for (auto const height: std::views::iota(1, 12))
        {
            CAPTURE(width, height);
            auto const cell =
                ImageSize { Width(static_cast<unsigned>(width)), Height(static_cast<unsigned>(height)) };
            for (auto const codepoint: codepoints)
            {
                CAPTURE(static_cast<uint32_t>(codepoint));
                auto const buffer =
                    BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, cell, 1);
                REQUIRE(buffer.has_value());
                CHECK(buffer->size() == static_cast<size_t>(width * height));
            }
        }
    }
}

TEST_CASE("BoxDrawingRenderer.foldHeadGlyphsInTinyCells", "[boxdrawing]")
{
    // The box has to come out of a cell narrower than seven pixels as SOMETHING drawable rather than as
    // undefined behaviour: sizing it once clamped the desired side between a floor of 5 and a ceiling of w-2,
    // which are in the wrong order there.
    auto constexpr Codepoints = std::array { char32_t { 0x10F000 }, char32_t { 0x10F001 } };
    checkBuiltInTinyCells(Codepoints);
}

TEST_CASE("BoxDrawingRenderer.foldHeadGlyphs", "[boxdrawing]")
{
    // Contour's own private-use glyphs: the fold column's head, a box carrying a minus while the
    // block is open and a plus once it is closed. No Unicode codepoint carries the stem that ties an
    // open head to the body column below it, which is why these are drawn here rather than typed.
    //
    // A realistic cell (9x20). The art is in BUFFER order -- row 0 is the BOTTOM of the glyph -- so
    // it reads upside down; the stem is therefore at the TOP of the open head's art.
    auto constexpr Cell = ImageSize { Width(9), Height(20) };

    SECTION("renderable() claims the block, and nothing beyond it")
    {
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F000 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F001 }));

        // The reserved block is documented as F0000..F00FF, but only what is drawn may be claimed:
        // claiming the rest would swallow codepoints that must still fall through to the font.
        CHECK(!BoxDrawingRenderer::renderable(char32_t { 0xF0002 }));
        CHECK(!BoxDrawingRenderer::renderable(char32_t { 0xEFFFF }));
    }

    SECTION("U+10F000 fold head, open: a boxed minus with a stem into the body below")
    {
        auto const buffer =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F000 }, Cell, 1);
        REQUIRE(buffer.has_value());

        vtrasterizer::verifyBitmap(
            TestTileData {
                .bitmapSize = Cell, .bitmapFormat = vtrasterizer::atlas::Format::Red, .bitmap = *buffer },
            {
                "....#....", "....#....", "....#....", "....#....", "....#....", "....#....", "....#....",
                ".#######.", ".#.....#.", ".#.....#.", ".#.###.#.", ".#.....#.", ".#.....#.", ".#######.",
                ".........", ".........", ".........", ".........", ".........", ".........",
            });
    }

    SECTION("U+10F001 fold head, closed: a boxed plus, and no stem")
    {
        auto const buffer =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F001 }, Cell, 1);
        REQUIRE(buffer.has_value());

        // No stem: a collapsed block has nothing below it for the column to continue into.
        vtrasterizer::verifyBitmap(
            TestTileData {
                .bitmapSize = Cell, .bitmapFormat = vtrasterizer::atlas::Format::Red, .bitmap = *buffer },
            {
                ".........", ".........", ".........", ".........", ".........", ".........", ".........",
                ".#######.", ".#.....#.", ".#..#..#.", ".#.###.#.", ".#..#..#.", ".#.....#.", ".#######.",
                ".........", ".........", ".........", ".........", ".........", ".........",
            });
    }

    SECTION("the open head's stem meets the body column exactly")
    {
        // The stem, the body and its end share one column at one width, or the fold column steps at every
        // head -- light and heavy alike, one cell wide or two, at any stroke.
        auto const litColumns = [](atlas::Buffer const& b, ImageSize size, size_t row) {
            auto const w = unbox<size_t>(size.width);
            auto columns = std::vector<size_t> {};
            for (auto const x: std::views::iota(size_t { 0 }, w))
                if (b[(row * w) + x] > 0)
                    columns.push_back(x);
            return columns;
        };
        auto constexpr Wide = ImageSize { Width(18), Height(20) };
        for (auto const size: { Cell, Wide })
        {
            for (auto const thickness: { 1, 2 })
            {
                for (auto const& [open, body, end]: { std::tuple { 0x10F000, 0x10F006, 0x10F007 },
                                                      std::tuple { 0x10F008, 0x10F00A, 0x10F00B },
                                                      std::tuple { 0x10F00C, 0x10F00E, 0x10F00F } })
                {
                    CAPTURE(unbox<int>(size.width), thickness, open);
                    auto const headBuffer = BoxDrawingRendererTest::buildElements(
                        BoxDrawingStyle {}, char32_t(open), size, thickness);
                    auto const bodyBuffer = BoxDrawingRendererTest::buildElements(
                        BoxDrawingStyle {}, char32_t(body), size, thickness);
                    auto const endBuffer = BoxDrawingRendererTest::buildElements(
                        BoxDrawingStyle {}, char32_t(end), size, thickness);
                    REQUIRE(headBuffer.has_value());
                    REQUIRE(bodyBuffer.has_value());
                    REQUIRE(endBuffer.has_value());

                    // Buffers run bottom-up: row 0 is the cell's bottom, the last row its top.
                    auto const top = unbox<size_t>(size.height) - 1;
                    auto const stem = litColumns(*headBuffer, size, 0);
                    CHECK_FALSE(stem.empty());
                    CHECK(litColumns(*bodyBuffer, size, top) == stem);
                    CHECK(litColumns(*bodyBuffer, size, 0) == stem);
                    CHECK(litColumns(*endBuffer, size, top) == stem);
                }
            }
        }
    }

    SECTION("the heavy fold column is twice the weight, the heavier three times")
    {
        auto const light =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F006 }, Cell, 1);
        auto const heavy =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F00A }, Cell, 1);
        auto const heavier =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F00E }, Cell, 1);
        REQUIRE(light.has_value());
        REQUIRE(heavy.has_value());
        REQUIRE(heavier.has_value());
        CHECK(countLitPixels(*heavy) == 2 * countLitPixels(*light));
        CHECK(countLitPixels(*heavier) == 3 * countLitPixels(*light));
    }

    SECTION("the stem leaves the box from its centre, light or heavy, one cell wide or two")
    {
        // As many columns of box left of the stem as right of it: a heavy stem a pixel off the centre of an
        // odd box reads as a crooked control.
        auto constexpr Wide = ImageSize { Width(18), Height(20) };
        for (auto const size: { Cell, Wide })
        {
            for (auto const& [closed, open]: { std::pair { 0x10F001, 0x10F000 },
                                               std::pair { 0x10F009, 0x10F008 },
                                               std::pair { 0x10F00D, 0x10F00C } })
            {
                CAPTURE(unbox<int>(size.width), closed);
                auto const w = unbox<int>(size.width);
                auto const box =
                    BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t(closed), size, 1);
                auto const head =
                    BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t(open), size, 1);
                REQUIRE(box.has_value());
                REQUIRE(head.has_value());
                auto boxColumns = std::vector<int> {};
                for (auto const i: std::views::iota(0, w * 20))
                    if ((*box)[static_cast<size_t>(i)] > 0)
                        boxColumns.push_back(i % w);
                auto stem = std::vector<int> {}; // the head's bottom row: its stem alone
                for (auto const x: std::views::iota(0, w))
                    if ((*head)[static_cast<size_t>(x)] > 0)
                        stem.push_back(x);
                REQUIRE_FALSE(boxColumns.empty());
                REQUIRE_FALSE(stem.empty());
                CHECK(stem.front() - std::ranges::min(boxColumns)
                      == std::ranges::max(boxColumns) - stem.back());
            }
        }
    }

    SECTION("the body's end turns right at the row's middle, out to the cell's edge")
    {
        auto const end =
            BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x10F007 }, Cell, 1);
        REQUIRE(end.has_value());
        vtrasterizer::verifyBitmap(
            TestTileData {
                .bitmapSize = Cell, .bitmapFormat = vtrasterizer::atlas::Format::Red, .bitmap = *end },
            {
                ".........", ".........", ".........", ".........", ".........", ".........", ".........",
                ".........", ".........", ".........", "....#####", "....#....", "....#....", "....#....",
                "....#....", "....#....", "....#....", "....#....", "....#....", "....#....",
            });
    }
}

TEST_CASE("BoxDrawingRenderer.contourGlyphsKeepTheCellsStrokeWhenDrawnTwoCellsWide", "[boxdrawing]")
{
    // A DECDWL row's text is stretched to twice its width, and its box drawing takes twice the stroke to
    // match. The gutter's glyphs are drawn two cells wide for their size: they keep a cell's stroke, so the
    // fold column reads the same in either width.
    auto const wide = vtbackend::LineFlags { vtbackend::LineFlag::DoubleWidth };
    auto const narrow = vtbackend::LineFlags {};
    CHECK(BoxDrawingRenderer::tileLineThickness(char32_t { 0x2502 }, wide, 1) == 2);
    CHECK(BoxDrawingRenderer::tileLineThickness(char32_t { 0x2502 }, narrow, 1) == 1);
    for (auto const codepoint: std::views::iota(char32_t { 0x10F000 }, char32_t { 0x10F012 }))
    {
        CAPTURE(static_cast<uint32_t>(codepoint));
        CHECK(BoxDrawingRenderer::renderable(codepoint));
        CHECK(BoxDrawingRenderer::tileLineThickness(codepoint, wide, 1) == 1);
    }
    CHECK_FALSE(BoxDrawingRenderer::isContourGlyph(char32_t { 0x10F012 }));
}

TEST_CASE("BoxDrawingRenderer.gutterStatusMarks", "[boxdrawing]")
{
    // The block column's status marks, drawn here for the reason the fold heads are: one size and weight
    // in every font, centred on the row the fold column's stem runs down. A realistic 9x20 cell.
    auto constexpr Cell = ImageSize { Width(9), Height(20) };
    auto const build = [&](char32_t codepoint) {
        auto buffer = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, Cell, 1);
        REQUIRE(buffer.has_value());
        return *std::move(buffer);
    };

    SECTION("renderable() claims them, so the font is never consulted")
    {
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F002 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F003 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F004 }));
        CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F005 }));
    }

    SECTION("the Unicode shapes they look like stay the font's")
    {
        // Program output writes these -- systemctl's ●, a prompt's ▸ or ◆, DEC Special Graphics' ` -- and
        // draws them in its font's own size and weight, as it did before the gutter had marks.
        CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x25B8 }));
        CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x25C6 }));
        CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x25CF }));
        CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x2717 }));
    }

    SECTION("each fills its cell's buffer, draws something, and sits on the row's middle")
    {
        for (auto const codepoint:
             { char32_t { 0x10F002 }, char32_t { 0x10F003 }, char32_t { 0x10F004 }, char32_t { 0x10F005 } })
        {
            CAPTURE(static_cast<uint32_t>(codepoint));
            auto const buffer = build(codepoint);
            CHECK(buffer.size() == 9zu * 20zu);
            CHECK(countLitPixels(buffer) > 0);
            CHECK(buffer == verticalMirror(buffer, Cell));
        }
    }

    SECTION("the diamond and the disc are symmetric left to right; the triangle points right")
    {
        auto const diamond = build(0x10F003);
        auto const disc = build(0x10F004);
        auto const triangle = build(0x10F002);
        CHECK(diamond == horizontalMirror(diamond, Cell));
        CHECK(disc == horizontalMirror(disc, Cell));

        auto const litInColumns = [](atlas::Buffer const& buffer, size_t from, size_t to) {
            auto lit = size_t { 0 };
            for (auto const y: std::views::iota(size_t { 0 }, size_t { 20 }))
                for (auto const x: std::views::iota(from, to))
                    lit += buffer[(y * 9) + x] > 0 ? 1 : 0;
            return lit;
        };
        // Base on the left, apex on the right: more of it lies left of the middle column.
        CHECK(litInColumns(triangle, 0, 4) > litInColumns(triangle, 5, 9));
    }

    SECTION("the disc covers more of the cell than the diamond inscribed in it")
    {
        CHECK(countLitPixels(build(0x10F004)) > countLitPixels(build(0x10F003)));
    }

    SECTION("the cross is symmetric both ways, and is not the disc")
    {
        auto const cross = build(0x10F005);
        CHECK(cross == horizontalMirror(cross, Cell));
        CHECK(cross != build(0x10F004));
        // Its centre is lit, and a corner of the disc's square is not: a cross, not a box.
        CHECK(cross[(10 * 9) + 4] > 0);
        CHECK(cross[(2 * 9) + 0] == 0);
    }
}

TEST_CASE("BoxDrawingRenderer.railMarks", "[boxdrawing][renderer]")
{
    // The rail's own marks: a light check, and the failure disc -- a disc with a cross knocked out of it, so
    // the cross is the page showing through. The Unicode shapes they look like stay the font's. Drawn two
    // cells wide, as the rail draws them, so they size to the row.
    auto constexpr Cell = ImageSize { Width(18), Height(20) };
    auto const build = [&](char32_t codepoint) {
        auto buffer = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, Cell, 1);
        REQUIRE(buffer.has_value());
        return *std::move(buffer);
    };
    CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F010 }));
    CHECK(BoxDrawingRenderer::renderable(char32_t { 0x10F011 }));
    CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x2713 }));
    CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x2717 }));

    auto const check = build(0x10F010);
    CHECK(countLitPixels(check) > 0);
    CHECK(check != build(0x10F005));

    // The failure disc: lit where the disc is and the cross is not, dark at the cross's centre.
    auto const failure = build(0x10F011);
    auto const disc = build(0x10F004);
    CHECK(countLitPixels(failure) > 0);
    CHECK(countLitPixels(failure) < countLitPixels(disc));
    CHECK(failure == horizontalMirror(failure, Cell));
    CHECK(failure[(10 * 18) + 9] == 0);
}

TEST_CASE("BoxDrawingRenderer.gutterGlyphsDrawnTwoCellsWideAreTwiceTheSize", "[boxdrawing]")
{
    // A two-cell block column draws its glyph into a buffer two cells wide (LineFlag::DoubleWidth): the fold
    // control and the marks then size themselves to the row's height rather than to one cell's width.
    auto constexpr Cell = ImageSize { Width(10), Height(19) };
    auto constexpr Wide = ImageSize { Width(20), Height(19) };
    auto const lit = [](char32_t codepoint, ImageSize size) {
        auto buffer = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, size, 1);
        REQUIRE(buffer.has_value());
        CHECK(buffer->size() == unbox<size_t>(size.width) * unbox<size_t>(size.height));
        return countLitPixels(*buffer);
    };

    for (auto const codepoint: { char32_t { 0x10F000 },
                                 char32_t { 0x10F001 },
                                 char32_t { 0x10F002 },
                                 char32_t { 0x10F003 },
                                 char32_t { 0x10F004 },
                                 char32_t { 0x10F005 } })
    {
        CAPTURE(static_cast<uint32_t>(codepoint));
        CHECK(lit(codepoint, Wide) > lit(codepoint, Cell) * 3 / 2);
    }
}

TEST_CASE("BoxDrawingRenderer.gutterStatusMarksInTinyCells", "[boxdrawing]")
{
    auto constexpr Codepoints = std::array {
        char32_t { 0x10F002 }, char32_t { 0x10F003 }, char32_t { 0x10F004 }, char32_t { 0x10F005 }
    };
    checkBuiltInTinyCells(Codepoints);
}

namespace
{
using ArcStyle = BoxDrawingStyle::ArcStyle;
using BranchStyle = BoxDrawingStyle::GitDrawingsStyle::BranchStyle;
using BrailleStyle = BoxDrawingStyle::BrailleStyle;

auto constexpr StyleCell = ImageSize { Width(16), Height(32) };

/// A git-graph style with @p arcs and @p branch, under box-drawing arcs @p boxArcs.
BoxDrawingStyle gitStyle(ArcStyle boxArcs, ArcStyle arcs, BranchStyle branch)
{
    return BoxDrawingStyle { .arcStyle = boxArcs,
                             .gitDrawings = { .arcStyle = arcs, .branchStyle = branch } };
}

/// Draws @p codepoint from the box-drawing table as a renderer of @p style would.
std::optional<atlas::Buffer> drawn(BoxDrawingStyle style, char32_t codepoint)
{
    return BoxDrawingRendererTest::buildBoxElements(style, codepoint, StyleCell, 1, 4);
}

/// A BoxDrawingRenderer drawing through a real texture atlas onto a recording backend, so a test sees
/// which tile each glyph samples -- the lookup a style change must not alias.
///
/// The atlas must outlive the renderer's use of it and the render target must outlive the atlas, which is
/// why these are members rather than locals in a helper function.
class AtlasProbe
{
  public:
    /// @param style The style the renderer starts with.
    explicit AtlasProbe(BoxDrawingStyle style):
        _gridMetrics { gridMetricsFor(StyleCell, 1) }, _renderer { _gridMetrics, style }
    {
        _renderer.setRenderTarget(_renderTarget, _allocator);
        _atlas = makeTestAtlas(
            _renderTarget, _allocator, StyleCell, atlas::Format::RGBA, crispy::LRUCapacity { 64 });
        _renderer.setTextureAtlas(*_atlas);
    }

    /// The renderer under test.
    [[nodiscard]] BoxDrawingRenderer& renderer() noexcept { return _renderer; }

    /// One drawn cell: the tile it sampled and the pixels that tile was uploaded with.
    struct DrawnTile
    {
        std::pair<uint32_t, uint32_t> location; ///< The tile's place in the atlas.
        atlas::Buffer bitmap;                   ///< What was uploaded there.
    };

    /// Renders @p codepoint at the origin on a row with @p flags.
    /// @return What render() returned, and every tile it drew, in order.
    [[nodiscard]] std::pair<bool, std::vector<DrawnTile>> render(char32_t codepoint, LineFlags flags = {})
    {
        auto& backend = _renderTarget.getMockBackend();
        auto const before = backend.renderCommands.size();
        auto const drew = _renderer.render(LineOffset(0), ColumnOffset(0), codepoint, flags, RGBColor {});

        auto tiles = std::vector<DrawnTile> {};
        for (auto const& command: std::span(backend.renderCommands).subspan(before))
        {
            auto const location = std::pair { command.tileLocation.x.value, command.tileLocation.y.value };
            // The latest upload to a location is what it holds now.
            auto const upload = std::ranges::find_if(
                backend.uploadCommands | std::views::reverse, [&location](atlas::UploadTile const& tile) {
                    return std::pair { tile.location.x.value, tile.location.y.value } == location;
                });
            REQUIRE(upload != (backend.uploadCommands | std::views::reverse).end());
            tiles.push_back(DrawnTile { .location = location, .bitmap = upload->bitmap });
        }
        return { drew, std::move(tiles) };
    }

    /// How many tiles have been uploaded so far.
    [[nodiscard]] size_t uploadCount() { return _renderTarget.getMockBackend().uploadCommands.size(); }

    /// How many tiles have been drawn so far.
    [[nodiscard]] size_t renderCount() { return _renderTarget.getMockBackend().renderCommands.size(); }

  private:
    GridMetrics _gridMetrics;
    MockRenderTarget _renderTarget;
    Renderable::DirectMappingAllocator _allocator {};
    BoxDrawingRenderer _renderer;
    std::unique_ptr<Renderable::TextureAtlas> _atlas;
};
} // namespace

TEST_CASE("BoxDrawingStyle: git arcs keep their own style only on thin branches", "[boxdrawing]")
{
    // Elliptic arcs are drawn thin only, so `arc_style` has effect only where `branch_style` is `thin` --
    // whatever the box-drawing arc style, which the git arcs do not consult.
    struct Row
    {
        BranchStyle branch;
        ArcStyle boxArcs;
        ArcStyle effective; ///< The arc style an elliptic git arc is drawn with.
    };
    static constexpr auto Rows = std::array {
        Row { .branch = BranchStyle::Thin, .boxArcs = ArcStyle::Round, .effective = ArcStyle::Elliptic },
        Row { .branch = BranchStyle::Thin, .boxArcs = ArcStyle::Elliptic, .effective = ArcStyle::Elliptic },
        Row { .branch = BranchStyle::Thick, .boxArcs = ArcStyle::Round, .effective = ArcStyle::Round },
        Row { .branch = BranchStyle::Thick, .boxArcs = ArcStyle::Elliptic, .effective = ArcStyle::Round },
        Row { .branch = BranchStyle::Double, .boxArcs = ArcStyle::Round, .effective = ArcStyle::Round },
        Row { .branch = BranchStyle::Double, .boxArcs = ArcStyle::Elliptic, .effective = ArcStyle::Round },
    };
    auto constexpr Arc = char32_t { 0xF5D6 }; // git graph: arc down and right

    for (auto const& row: Rows)
    {
        CAPTURE(static_cast<int>(row.branch), static_cast<int>(row.boxArcs));
        auto const elliptic = gitStyle(row.boxArcs, ArcStyle::Elliptic, row.branch);
        auto const round = gitStyle(row.boxArcs, ArcStyle::Round, row.branch);
        CHECK(elliptic.effectiveGitArcStyle() == row.effective);
        CHECK(round.effectiveGitArcStyle() == ArcStyle::Round);

        // The probe engages: where the elliptic arc is kept, it is visibly different from the round one.
        auto const asDrawn = drawn(elliptic, Arc);
        REQUIRE(asDrawn.has_value());
        CHECK((asDrawn == drawn(round, Arc)) == (row.effective == ArcStyle::Round));
    }
}

TEST_CASE("BoxDrawingRenderer renders every legacy computing block octant", "[boxdrawing][legacy-computing]")
{
    auto constexpr Size = ImageSize { Width(16), Height(32) };
    auto const first =
        BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x1CD00 }, Size, 1);
    REQUIRE(first);
    CHECK(first->size() == Size.area());
    CHECK(countLitPixels(*first) == 64);
    CHECK((*first)[(23 * 16) + 0] == 255);
    CHECK((*first)[(23 * 16) + 8] == 0);
    CHECK((*first)[0] == 0);
    auto const second =
        BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, char32_t { 0x1CD01 }, Size, 1);
    REQUIRE(second);
    CHECK(countLitPixels(*second) == 128);
    CHECK((*second)[(31 * 16) + 8] == 255);
    CHECK((*second)[(23 * 16) + 0] == 255);
    CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x1FBFB }));
    CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x1CCFF }));
    CHECK_FALSE(BoxDrawingRenderer::renderable(char32_t { 0x1FB93 }));
}

namespace
{

/// Whether a codepoint of the two legacy computing blocks is assigned in Unicode 17.0.
bool isAssignedLegacyComputing(char32_t codepoint)
{
    auto const within = [codepoint](char32_t first, char32_t last) {
        return first <= codepoint && codepoint <= last;
    };
    return (within(0x1FB00, 0x1FBFA) && codepoint != 0x1FB93) || within(0x1CC00, 0x1CCFC)
           || within(0x1CD00, 0x1CEB3) || within(0x1CEBA, 0x1CEBF);
}

/// Requires every assigned codepoint in [first, last) to be drawn natively, and every unassigned
/// one to be left to the font; returns how many were drawn.
int requireNativeLegacyComputing(char32_t first, char32_t last)
{
    auto constexpr Size = ImageSize { Width(32), Height(64) };
    auto native = 0;
    for (auto const codepoint: std::views::iota(first, last))
    {
        CAPTURE(static_cast<unsigned>(codepoint));
        if (!isAssignedLegacyComputing(codepoint))
        {
            CHECK_FALSE(BoxDrawingRenderer::renderable(codepoint));
            CHECK_FALSE(BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, Size, 1));
            continue;
        }
        REQUIRE(BoxDrawingRenderer::renderable(codepoint));
        auto const tile = BoxDrawingRendererTest::buildElements(BoxDrawingStyle {}, codepoint, Size, 1);
        REQUIRE(tile);
        CHECK(tile->size() == Size.area());
        CHECK(countLitPixels(*tile) > 0);
        ++native;
    }
    return native;
}

} // namespace

TEST_CASE("BoxDrawingRenderer natively renders every legacy computing glyph",
          "[boxdrawing][legacy-computing]")
{
    // Unicode 17.0 leaves U+1FB93 and U+1FBFB..U+1FBFF unassigned.
    CHECK(requireNativeLegacyComputing(0x1FB00, 0x1FC00) == 250);
}

TEST_CASE("BoxDrawingRenderer natively renders every legacy computing supplement glyph",
          "[boxdrawing][legacy-computing]")
{
    // Unicode 17.0 leaves U+1CCFD..U+1CCFF and U+1CEB4..U+1CEB9 unassigned.
    CHECK(requireNativeLegacyComputing(0x1CC00, 0x1CEC0) == 695);
}

TEST_CASE("BoxDrawingRenderer: renderers of different styles coexist", "[boxdrawing]")
{
    // Nothing about the style is process-wide: building one renderer leaves another's glyphs alone. Both
    // are built before either draws, so a style the later one leaked into the earlier would show.
    auto constexpr Corner = char32_t { 0x256D };      // ╭
    auto constexpr OtherCorner = char32_t { 0x256E }; // ╮
    auto round = AtlasProbe(BoxDrawingStyle { .arcStyle = ArcStyle::Round });
    auto elliptic = AtlasProbe(BoxDrawingStyle { .arcStyle = ArcStyle::Elliptic });

    auto const [roundDrew, roundTiles] = round.render(Corner);
    auto const [ellipticDrew, ellipticTiles] = elliptic.render(Corner);
    REQUIRE(roundDrew);
    REQUIRE(ellipticDrew);
    REQUIRE(roundTiles.size() == 1);
    REQUIRE(ellipticTiles.size() == 1);
    CHECK(roundTiles[0].bitmap != ellipticTiles[0].bitmap);

    // The first renderer draws again after the second one drew, a glyph not yet in its atlas so it is
    // rasterized afresh: a style leaked through shared state after construction would show here too.
    auto const [roundAgainDrew, roundAgainTiles] = round.render(OtherCorner);
    auto const [ellipticAgainDrew, ellipticAgainTiles] = elliptic.render(OtherCorner);
    auto reference = AtlasProbe(BoxDrawingStyle { .arcStyle = ArcStyle::Round });
    auto const [referenceDrew, referenceTiles] = reference.render(OtherCorner);
    REQUIRE(roundAgainDrew);
    REQUIRE(ellipticAgainDrew);
    REQUIRE(referenceDrew);
    REQUIRE(roundAgainTiles.size() == 1);
    REQUIRE(ellipticAgainTiles.size() == 1);
    REQUIRE(referenceTiles.size() == 1);
    CHECK(roundAgainTiles[0].bitmap == referenceTiles[0].bitmap);
    CHECK(roundAgainTiles[0].bitmap != ellipticAgainTiles[0].bitmap);
}

TEST_CASE("BoxDrawingRenderer: a style that leaves glyphs to the font declines them", "[boxdrawing]")
{
    auto constexpr BrailleDots = char32_t { 0x28FF };
    auto constexpr GitLine = char32_t { 0xF5D0 };
    auto constexpr Horizontal = char32_t { 0x2500 };

    // Claimed whatever the style, so the cluster grouper can ask without a renderer at hand.
    CHECK(BoxDrawingRenderer::renderable(BrailleDots));
    CHECK(BoxDrawingRenderer::renderable(GitLine));

    /// Renders @p codepoint under @p style: whether render() took it, and how many tiles it touched.
    auto const rendered = [](BoxDrawingStyle style, char32_t codepoint) {
        auto probe = AtlasProbe(style);
        auto const [drew, tiles] = probe.render(codepoint);
        return std::tuple { drew, probe.renderCount(), probe.uploadCount() };
    };

    SECTION("Braille")
    {
        auto const font = BoxDrawingStyle { .brailleStyle = BrailleStyle::Font };
        CHECK(BoxDrawingRenderer(gridMetricsFor(StyleCell, 1), font).leavesToFont(BrailleDots));
        CHECK(rendered(font, BrailleDots) == std::tuple { false, 0zu, 0zu });
        CHECK(rendered(BoxDrawingStyle { .brailleStyle = BrailleStyle::Solid }, BrailleDots)
              == std::tuple { true, 1zu, 1zu });

        // A style touches only the glyphs it names.
        CHECK(rendered(font, Horizontal) == std::tuple { true, 1zu, 1zu });
        CHECK(rendered(font, GitLine) == std::tuple { true, 1zu, 1zu });
    }

    SECTION("Braille styles draw differently")
    {
        auto const solidDots = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle { .brailleStyle = BrailleStyle::Solid }, BrailleDots, StyleCell, 1);
        auto const circleDots = BoxDrawingRendererTest::buildElements(
            BoxDrawingStyle { .brailleStyle = BrailleStyle::Circle }, BrailleDots, StyleCell, 1);
        REQUIRE(solidDots.has_value());
        REQUIRE(circleDots.has_value());
        CHECK(solidDots != circleDots);
    }

    SECTION("git graph")
    {
        auto const none = gitStyle(ArcStyle::Round, ArcStyle::Round, BranchStyle::None);
        CHECK(rendered(none, GitLine) == std::tuple { false, 0zu, 0zu });
        CHECK(rendered(gitStyle(ArcStyle::Round, ArcStyle::Round, BranchStyle::Thin), GitLine)
              == std::tuple { true, 1zu, 1zu });
        CHECK(rendered(none, BrailleDots) == std::tuple { true, 1zu, 1zu });
    }
}

TEST_CASE("BoxDrawingRenderer: a glyph the style declines is drawn as text", "[boxdrawing]")
{
    // The cluster grouper hands every glyph renderable() claims to the box-drawing renderer first, and
    // what render() declines falls through to the text path -- which is how a style leaves a glyph to the
    // font. Wired here the way TextRenderer wires the two.
    struct Recorder final: TextClusterGrouper::Events
    {
        BoxDrawingRenderer* boxDrawing = nullptr;
        std::u32string text;
        std::u32string boxDrawn;

        void renderTextGroup(std::u32string_view codepoints,
                             gsl::span<unsigned> /*clusters*/,
                             std::span<uint8_t const> /*cellWidths*/,
                             CellLocation /*initialPenPosition*/,
                             TextStyle /*style*/,
                             RGBColor /*color*/,
                             LineFlags /*flags*/,
                             GlyphSizing const& /*sizing*/) override
        {
            text += codepoints;
        }

        bool renderBoxDrawingCell(CellLocation position,
                                  char32_t codepoint,
                                  RGBColor foregroundColor,
                                  LineFlags flags) override
        {
            if (!boxDrawing->render(position.line, position.column, codepoint, flags, foregroundColor))
                return false;
            boxDrawn += codepoint;
            return true;
        }
    };

    auto constexpr Line = U"⣿─⣿"sv; // ⣿─⣿
    auto const brailleStyle = GENERATE(BrailleStyle::Font, BrailleStyle::Solid);
    CAPTURE(static_cast<int>(brailleStyle));

    auto probe = AtlasProbe(BoxDrawingStyle { .brailleStyle = brailleStyle });
    auto recorder = Recorder {};
    recorder.boxDrawing = &probe.renderer();
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(Line, LineOffset(0), RGBColor {}, TextStyle::Regular, LineFlag::None);
    grouper.endFrame();

    if (brailleStyle == BrailleStyle::Font)
    {
        CHECK(recorder.text == U"⣿⣿"sv);
        CHECK(recorder.boxDrawn == U"─"sv);
    }
    else
    {
        CHECK(recorder.text.empty());
        CHECK(recorder.boxDrawn == Line);
    }
}

TEST_CASE("BoxDrawingRenderer: a style change never aliases another tile of the same glyph", "[boxdrawing]")
{
    // Through the atlas, which outlives the style change: the tiles drawn under the old style are still
    // there, and only the style in their key keeps the new one from finding them. A double-width row draws
    // a glyph as two tiles, its halves, told apart in the atlas key by subIndex and the row's flags. The
    // style must take bits of its own: folded into the same bits, one style's left half was the other
    // style's right half, and a reload drew the halves of a gutter glyph swapped.
    auto constexpr Corner = char32_t { 0x256D };
    auto const doubleWidth = LineFlags { LineFlag::DoubleWidth };
    auto const [from, to, flags] =
        GENERATE_COPY(std::tuple { BoxDrawingStyle { .arcStyle = ArcStyle::Round },
                                   BoxDrawingStyle { .arcStyle = ArcStyle::Elliptic },
                                   LineFlags {} },
                      std::tuple { BoxDrawingStyle { .arcStyle = ArcStyle::Round },
                                   BoxDrawingStyle { .arcStyle = ArcStyle::Elliptic },
                                   doubleWidth },
                      std::tuple { BoxDrawingStyle { .brailleStyle = BrailleStyle::Circle },
                                   BoxDrawingStyle { .brailleStyle = BrailleStyle::Solid },
                                   doubleWidth },
                      std::tuple { BoxDrawingStyle { .brailleStyle = BrailleStyle::Font },
                                   BoxDrawingStyle { .brailleStyle = BrailleStyle::AASquareEmpty },
                                   doubleWidth });
    auto const tileCount = flags.contains(LineFlag::DoubleWidth) ? 2zu : 1zu;

    auto probe = AtlasProbe(from);
    auto const [fromDrew, before] = probe.render(Corner, flags);
    REQUIRE(fromDrew);
    REQUIRE(before.size() == tileCount);

    probe.renderer().setStyle(to);
    auto const [toDrew, after] = probe.render(Corner, flags);
    REQUIRE(toDrew);
    REQUIRE(after.size() == tileCount);

    // All tiles distinct: no tile under the new style is found under the old one.
    for (auto const& tile: after)
        for (auto const& old: before)
            CHECK(tile.location != old.location);

    // Each tile is the one a renderer built with the new style draws, in its place.
    auto fresh = AtlasProbe(to);
    auto const [freshDrew, expected] = fresh.render(Corner, flags);
    REQUIRE(freshDrew);
    REQUIRE(expected.size() == tileCount);
    for (auto const index: std::views::iota(0zu, tileCount))
        CHECK(after[index].bitmap == expected[index].bitmap);

    // The halves differ, so the comparison above would see them swapped.
    if (tileCount == 2)
        CHECK(after[0].bitmap != after[1].bitmap);
}

namespace
{
/// A side of a cell.
enum class Edge : uint8_t
{
    Left,
    Right,
    Top,
    Bottom,
};

/// The side of the neighbouring cell that touches @p edge.
[[nodiscard]] constexpr Edge facing(Edge edge) noexcept
{
    switch (edge)
    {
        case Edge::Left: return Edge::Right;
        case Edge::Right: return Edge::Left;
        case Edge::Top: return Edge::Bottom;
        case Edge::Bottom: return Edge::Top;
    }
    return edge;
}

/// The outermost pixels of a glyph along one side of its cell.
/// @param buffer The glyph's alpha buffer, bottom-up.
/// @param size The glyph's size.
/// @param edge The side to read.
/// @return The alpha of each pixel along @p edge, bottom to top or left to right.
[[nodiscard]] std::vector<uint8_t> edgeAlphas(atlas::Buffer const& buffer, ImageSize size, Edge edge)
{
    auto const width = unbox<size_t>(size.width);
    auto const height = unbox<size_t>(size.height);
    auto const vertical = edge == Edge::Left || edge == Edge::Right;
    auto const pixelAt = [&](size_t index) -> uint8_t {
        switch (edge)
        {
            case Edge::Left: return buffer[index * width];
            case Edge::Right: return buffer[(index * width) + width - 1];
            // Atlas buffers run bottom-up: row 0 is the cell's bottom, the last row its top.
            case Edge::Top: return buffer[((height - 1) * width) + index];
            case Edge::Bottom: return buffer[index];
        }
        return 0;
    };
    return std::ranges::to<std::vector<uint8_t>>(
        std::views::transform(std::views::iota(0zu, vertical ? height : width), pixelAt));
}
} // namespace

TEST_CASE("BoxDrawingRenderer.arcsMeetTheirLines", "[boxdrawing]")
{
    // A rounded corner is drawn in one cell and the line it continues into in the next: on the edge the two
    // cells share, the arc's end must lie exactly over the line's end, or the box shows a step or a notch.
    struct Corner
    {
        char32_t codepoint;
        Edge towardsHorizontal; ///< The edge it shares with the ─ it continues into.
        Edge towardsVertical;   ///< The edge it shares with the │ it continues into.
    };
    // ╭ ╮ ╯ ╰, in that order.
    static constexpr auto Corners = std::array {
        Corner { .codepoint = 0x256D, .towardsHorizontal = Edge::Right, .towardsVertical = Edge::Bottom },
        Corner { .codepoint = 0x256E, .towardsHorizontal = Edge::Left, .towardsVertical = Edge::Bottom },
        Corner { .codepoint = 0x256F, .towardsHorizontal = Edge::Left, .towardsVertical = Edge::Top },
        Corner { .codepoint = 0x2570, .towardsHorizontal = Edge::Right, .towardsVertical = Edge::Top },
    };
    static constexpr auto ArcStyles = std::array { ArcStyle::Elliptic, ArcStyle::Round };
    // The cell's light line thickness, which grows with the DPR and doubles on DECDWL/DECDHL rows; both
    // arc styles draw with it.
    static constexpr auto Thicknesses = std::array { 1, 2, 3 };
    // 1×, an odd size, 2× and 3× device pixel ratios.
    static constexpr auto CellSizes = std::array {
        ImageSize { Width(8), Height(16) },
        ImageSize { Width(10), Height(21) },
        ImageSize { Width(16), Height(32) },
        ImageSize { Width(24), Height(48) },
    };
    auto constexpr Supersampling = size_t { 4 };     // As the renderer draws arcs.
    auto constexpr Horizontal = char32_t { 0x2500 }; // ─
    auto constexpr Vertical = char32_t { 0x2502 };   // │

    for (auto const arcStyle: ArcStyles)
        for (auto const size: CellSizes)
            for (auto const thickness: Thicknesses)
            {
                auto const style = BoxDrawingStyle { .arcStyle = arcStyle };
                auto const build = [&](char32_t codepoint) {
                    return BoxDrawingRendererTest::buildBoxElements(
                        style, codepoint, size, thickness, Supersampling);
                };
                auto const horizontal = build(Horizontal);
                auto const vertical = build(Vertical);
                REQUIRE(horizontal);
                REQUIRE(vertical);

                for (auto const& corner: Corners)
                {
                    CAPTURE(static_cast<int>(arcStyle),
                            unbox<int>(size.width),
                            unbox<int>(size.height),
                            thickness,
                            static_cast<uint32_t>(corner.codepoint));
                    auto const arc = build(corner.codepoint);
                    REQUIRE(arc);

                    // Exact alphas, not a coverage threshold: a faint extra row is a half-step too.
                    CHECK(edgeAlphas(*arc, size, corner.towardsHorizontal)
                          == edgeAlphas(*horizontal, size, facing(corner.towardsHorizontal)));
                    CHECK(edgeAlphas(*arc, size, corner.towardsVertical)
                          == edgeAlphas(*vertical, size, facing(corner.towardsVertical)));
                }
            }
}
