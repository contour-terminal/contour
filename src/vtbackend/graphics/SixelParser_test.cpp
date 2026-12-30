// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/graphics/SixelParser.hpp>

#include <core/Times.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <format>
#include <ranges>
#include <string_view>
#include <tuple>

using namespace vtbackend;

namespace
{

constexpr auto Unpainted = RGBAColor { 0, 0, 0, 0 };
constexpr auto Erase = SixelBackgroundSelect::Erase;

/// A builder of @p canvas size with no raster of its own, on a fresh 16/256 colour palette.
///
/// The plain construction this file repeats; sixelImageBuilder() and buildOn() are the two
/// ready-made shapes on top of it, and cases that drive the parser themselves use it directly.
/// @param canvas the maximum image size the builder is constructed with.
/// @param background what the image does about unpainted pixels.
/// @param aspect the pixel aspect ratio to construct with; 1:1 unless a case is about the ratio.
/// @return the builder.
SixelImageBuilder rawBuilder(ImageSize canvas,
                             SixelBackgroundSelect background = Erase,
                             SixelAspectRatio aspect = {})
{
    return { canvas, aspect, background, std::make_shared<SixelColorPalette>(16, 256) };
}

SixelImageBuilder sixelImageBuilder(ImageSize size)
{
    auto ib = rawBuilder(size);
    ib.setRaster(1, 1, size);
    return ib;
}

/// Runs @p input on a fresh 1:1-aspect builder of @p canvas size and finalizes it.
///
/// Deliberately not sixelImageBuilder(), which declares an explicit raster of its own: what these
/// cases pin is what a stream that declares its own raster -- or none -- leaves behind.
/// @param canvas the maximum image size the builder is constructed with.
/// @param input the sixel fragment to parse, without the DCS introducer or ST.
/// @param pin colour register 0 is defined to this before parsing, so a painted pixel is
///            identifiable. Harmless for a stream that paints nothing.
/// @return the finalized builder.
SixelImageBuilder buildOn(ImageSize canvas, std::string_view input, RGBColor pin = {})
{
    auto ib = rawBuilder(canvas);
    ib.setColor(0, pin);
    ib.useColor(0);
    auto sp = SixelParser { ib };
    sp.parseFragment(input);
    sp.done();
    return ib;
}

/// Selects a colour, paints a single pixel with it, and reads that pixel back.
///
/// The colour registers are not observable directly, so what a definition actually meant can only be
/// seen in a pixel it painted.
/// @param colorDefinition a '#' colour-definition fragment, carrying no pixel data of its own.
/// @return the colour the painted pixel carries.
RGBColor paintOnePixelWith(std::string_view colorDefinition)
{
    auto ib = sixelImageBuilder(ImageSize { Width(4), Height(4) });
    auto sp = SixelParser { ib };
    sp.parseFragment(colorDefinition);
    sp.parseFragment("@"); // bit 0: paints pixel (0, 0) with the register just selected
    sp.done();
    return ib.at(CellLocation { .line = LineOffset(0), .column = ColumnOffset(0) }).rgb();
}

// {{{ State table properties
//
// The table is constexpr, so these cost nothing at runtime and fail the build rather than a test
// run. vtparser's equivalent table carries a standing "TODO: verify the above is correct
// (programmatically as much as possible)" and never got these; the point of writing them here is that
// a mis-tabled cell is otherwise silent.

using Table = SixelParser::Table;
using State = SixelParser::State;
using Action = SixelParser::Action;

constexpr auto TheTable = Table::get();

/// Every real state, i.e. every enumerator past the Undefined sentinel.
constexpr auto realStates() noexcept
{
    return std::views::iota(size_t { 1 }, SixelParser::StateCount)
           | std::views::transform([](size_t s) { return static_cast<State>(s); });
}

/// @return true if every (state, byte) pair names an action.
///
/// This is what lets the dispatcher omit an error branch: there is no hole to fall into.
constexpr bool isTotal() noexcept
{
    for (auto const state: realStates())
        for (auto const ch: std::views::iota(0u, 256u))
            if (TheTable.events[Table::index(state)][ch] == Action::Undefined)
                return false;
    return true;
}

/// @return true if a sixel data byte always paints and always ends up in Ground, from every state.
///
/// This is the property the old fallback()'s "test isSixel first" ordering hand-maintained. As a
/// table it is checkable rather than merely intended.
constexpr bool sixelsAlwaysPaintAndGround() noexcept
{
    for (auto const state: realStates())
    {
        for (auto const ch: std::views::iota(63u, 127u))
        {
            auto const next = TheTable.transitions[Table::index(state)][ch];
            auto const action = TheTable.events[Table::index(state)][ch];
            // Ground stays put (Undefined == no move), which is already being in Ground.
            auto const endsInGround =
                next == State::Ground || (state == State::Ground && next == State::Undefined);
            auto const paints = action == Action::Render || action == Action::RenderRepeated;
            if (!endsInGround || !paints)
                return false;
        }
    }
    return true;
}

/// @return true if every real state is entered by some (state, byte) pair, Ground aside -- it is
/// where the parser starts.
constexpr bool everyStateReachable() noexcept
{
    for (auto const target: realStates())
    {
        if (target == State::Ground)
            continue;
        auto reachable = false;
        for (auto const from: realStates())
            for (auto const ch: std::views::iota(0u, 256u))
                if (TheTable.transitions[Table::index(from)][ch] == target)
                    reachable = true;
        if (!reachable)
            return false;
    }
    return true;
}

static_assert(isTotal(), "every (state, byte) must name an action, or the dispatcher needs an error branch");
static_assert(sixelsAlwaysPaintAndGround(), "a sixel byte must paint and land in Ground from every state");
static_assert(everyStateReachable(), "a state nothing transitions to is dead weight");

// The builder writes Ground -> Ground self-transitions for '$' and '-' rather than in-state events.
// That is only equivalent to firing the action alone because Ground has neither an entry nor an exit
// action -- so pin it here rather than leave it as a silent assumption.
static_assert(TheTable.entryEvents[Table::index(State::Ground)] == Action::Undefined
                  && TheTable.exitEvents[Table::index(State::Ground)] == Action::Undefined,
              "Ground must stay action-free, or its self-transitions would fire side effects");

// The Undefined sentinel row must stay empty: it is what "no entry" means.
static_assert(TheTable.entryEvents[Table::index(State::Undefined)] == Action::Undefined
                  && TheTable.exitEvents[Table::index(State::Undefined)] == Action::Undefined,
              "the Undefined sentinel is not a state and must carry no actions");
// }}}

} // namespace

TEST_CASE("SixelParser.ground_000000", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0xFF, 0xFF, 0x42 };

    auto ib = sixelImageBuilder(ImageSize { Width(4), Height(10) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { {}, {} });

    ib.setColor(0, PinColor);
    ib.useColor(0);
    sp.parseFragment("?");

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(1) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.ground_111111", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    auto ib = sixelImageBuilder(ImageSize { Width(2), Height(8) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("~"); // 0b111111 + 63 == 126 == '~'

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(1) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            auto const pinned = x == 0 && y >= 0 && y <= 5;
            INFO(std::format("x={}, y={}, {}", x, y, pinned ? "pinned" : ""));
            if (pinned)
                CHECK(actualColor.rgb() == PinColor);
            else
                CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.ground_000001", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0xFF, 0xFF, 0x42 };

    auto ib = sixelImageBuilder(ImageSize { Width(4), Height(10) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("@");

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(1) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            INFO(std::format("x={}, y={}", x, y));
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            auto const pinned = x == 0 && y == 0;
            if (pinned)
                CHECK(actualColor.rgb() == PinColor);
            else
                CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.ground_010101", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0xFF, 0xFF, 0x42 };

    auto ib = sixelImageBuilder(ImageSize { Width(2), Height(8) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("T"); // 0b010101 + 63 == 'T'

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(1) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            INFO(std::format("x={}, y={}", x, y));
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            auto const pinned = x == 0 && (y < 6 && y % 2 == 0);
            if (pinned)
                CHECK(actualColor.rgb() == PinColor);
            else
                CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.ground_101010", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0xFF, 0xFF, 0x42 };

    auto ib = sixelImageBuilder(ImageSize { Width(2), Height(8) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("i"); // 0b101010 + 63 == 'i'

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(1) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            INFO(std::format("x={}, y={}", x, y));
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            auto const pinned = x == 0 && (y < 6 && y % 2 != 0);
            if (pinned)
                CHECK(actualColor.rgb() == PinColor);
            else
                CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.raster", "[sixel]")
{
    auto ib = sixelImageBuilder(ImageSize { Width(640), Height(480) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    sp.parseFragment("\"12;34;32;24$");
    sp.done();

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 1);
    CHECK(*ib.size().width == 32);
    CHECK(*ib.size().height == 24);
    sp.parseFragment("\"12;34$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 1);
    sp.parseFragment("\"$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 1);
    sp.parseFragment("\"0;0$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 1);
    // A zero Pad, which the VT340 manual leaves open, leaves the previous ratio untouched, as in Windows
    // Terminal. (xterm reads it as 1, which here would make `"5;0` 5:1.)
    sp.parseFragment("\"3;1\"5;0$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 3);
    sp.parseFragment("\"0;5$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 1);
    sp.parseFragment("\"15;2$");
    sp.done();
    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });
    CHECK(ib.aspectRatio() == 8);
}

TEST_CASE("SixelParser.rep", "[sixel]")
{
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x30 };
    auto ib = sixelImageBuilder(ImageSize { Width(14), Height(8) });
    auto sp = SixelParser { ib };

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(0) });

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("!12~");

    CHECK(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(12) });

    for (int x = 0; x < ib.size().width.as<int>(); ++x)
    {
        for (int y = 0; y < ib.size().height.as<int>(); ++y)
        {
            auto const& actualColor =
                ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
            auto const pinned = x < 12 && y < 6;
            if (pinned)
                CHECK(actualColor.rgb() == PinColor);
            else
                CHECK(actualColor == Unpainted);
        }
    }
}

TEST_CASE("SixelParser.setAndUseColor", "[sixel]")
{
    auto constexpr PinColors = std::array<RGBAColor, 5> { RGBAColor { 255, 255, 255, 255 },
                                                          RGBAColor { 255, 0, 0, 255 },
                                                          RGBAColor { 0, 255, 0, 255 },
                                                          RGBAColor { 0, 0, 255, 255 },
                                                          RGBAColor { 255, 255, 255, 255 } };

    auto ib = sixelImageBuilder(ImageSize { Width(5), Height(6) });
    auto sp = SixelParser { ib };

    sp.parseFragment("#1;2;100;0;0");
    sp.parseFragment("#2;2;0;100;0");
    sp.parseFragment("#3;2;0;0;100");
    sp.parseFragment("#4;2;100;100;100");

    sp.parseFragment("~"); // We paint with the last set color.
    sp.parseFragment("#1~");
    sp.parseFragment("#2~");
    sp.parseFragment("#3~");
    sp.parseFragment("#4~");
    sp.done();

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(5) });

    for (auto const [x, y]: core::times(ib.size().width.as<int>()) * core::times(ib.size().height.as<int>()))
    {
        auto const& expectedColor = x < 5 && y < 6 ? PinColors.at(static_cast<size_t>(x ? x : 4)) : Unpainted;
        auto const& actualColor = ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) });
        // INFO(std::format("at {}, expect {}, actual {}",
        //                  CellLocation { LineOffset(y), ColumnOffset(x) },
        //                  expectedColor,
        //                  actualColor));
        CHECK(actualColor == expectedColor);
    }
}

TEST_CASE("SixelParser.saturates out-of-range HLS color parameters", "[sixel]")
{
    // These parameters come straight off the wire with no bound on their magnitude, and hsl2rgb() of an
    // out-of-range value converts a double far outside 0..255 to uint8_t -- which is undefined, and
    // aborts a sanitizer build on nothing worse than a garbled sixel. Each saturates at the top of the
    // range the VT340 defines for it, exactly as the RGB parameters do.
    auto ib = sixelImageBuilder(ImageSize { Width(1), Height(6) });
    auto sp = SixelParser { ib };

    // Hue, lightness and saturation each far beyond their range -- the digits alone overflow the
    // parameter accumulator's 32 bits.
    sp.parseFragment("#1;1;4000000000;4000000000;4000000000");
    sp.parseFragment("#1~");
    sp.done();

    // Lightness saturates at 100%, which is white whatever the hue and saturation resolve to.
    CHECK(ib.at(CellLocation { .line = LineOffset(0), .column = ColumnOffset(0) })
          == RGBAColor { 255, 255, 255, 255 });
}

TEST_CASE("SixelParser.rewind", "[sixel]")
{
    auto constexpr PinColors = std::array<RGBAColor, 4> {
        Unpainted,
        RGBAColor { 255, 255, 0, 255 },
        RGBAColor { 0, 255, 255, 255 },
    };

    auto ib = sixelImageBuilder(ImageSize { Width(4), Height(6) });
    auto sp = SixelParser { ib };

    sp.parseFragment("#1;2;100;100;0");
    sp.parseFragment("#2;2;0;100;100");

    sp.parseFragment("#1~~~~"); // 4 sixels in color #1
    sp.parseFragment("$");      // rewind
    sp.parseFragment("#2~~");   // 2 sixels in color #2
    sp.done();

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(0), ColumnOffset(2) });

    for (int y = 0; y < 6; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            auto const expectedColor = x < 2 ? PinColors[2] : PinColors[1];
            auto const pos = CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) };
            auto const actualColor = ib.at(pos);

            CHECK(actualColor == expectedColor);
        }
    }
}

TEST_CASE("SixelParser.newline", "[sixel]")
{
    auto constexpr PinColors = std::array<RGBAColor, 4> {
        Unpainted,
        RGBAColor { 255, 255, 0, 255 },
        RGBAColor { 0, 255, 255, 255 },
    };

    auto ib = sixelImageBuilder(ImageSize { Width(5), Height(13) });
    auto sp = SixelParser { ib };

    sp.parseFragment("#1;2;100;100;0");
    sp.parseFragment("#2;2;0;100;100");

    sp.parseFragment("#1~~~~"); // 4 sixels in color #1
    sp.parseFragment("-");      // newline
    sp.parseFragment("#2~~~~"); // 4 sixels in color #2
    sp.done();

    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(6), ColumnOffset(4) });

    for (int y = 0; y < ib.size().height.as<int>(); ++y)
    {
        for (int x = 0; x < ib.size().width.as<int>(); ++x)
        {
            auto const expectedColor = [&](int x, int y) -> RGBAColor {
                if (y < 6 && x < 4)
                    return PinColors[1];
                if (y < 12 && x < 4)
                    return PinColors[2];
                return PinColors[0];
            }(x, y);

            auto const pos = CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) };
            auto const actualColor = ib.at(pos);

            CHECK(actualColor == expectedColor);
        }
    }
}

TEST_CASE("SixelParser.vertical_cursor_advance", "[sixel]")
{
    SixelImageBuilder ib({ Width(5), Height(30) }, {}, Erase, std::make_shared<SixelColorPalette>(16, 256));
    auto sp = SixelParser { ib };

    sp.parseFragment("$-$-$-$-");
    sp.done();

    REQUIRE(ib.size() == vtbackend::ImageSize { Width(1), Height(24) });
    REQUIRE(ib.sixelCursor() == CellLocation { LineOffset(24), ColumnOffset { 0 } });
    CHECK(ib.bandTop() == LineOffset(24));
}

TEST_CASE("SixelParser.band_top_counts_every_graphics_new_line", "[sixel]")
{
    // A band is started by every '-', past a declared raster height too, since Ph and Pv do not limit
    // the image (VT340 manual, vol. 2, §14.3.2), so the text cursor can follow it; only the maximum
    // image height stops it.
    SixelImageBuilder ib({ Width(5), Height(30) }, {}, Erase, std::make_shared<SixelColorPalette>(16, 256));
    auto sp = SixelParser { ib };

    SECTION("past a declared raster height")
    {
        sp.parseFragment("\"1;1;5;6~-~-");
        sp.done();
        CHECK(ib.size().height == Height(12)); // the second band paints below the declared height
        CHECK(ib.sixelCursor().line == LineOffset(12));
        CHECK(ib.bandTop() == LineOffset(12));
    }
    SECTION("stopping at the maximum image height")
    {
        sp.parseFragment("------");
        sp.done();
        CHECK(ib.bandTop() == LineOffset(30));
    }
}

TEST_CASE("SixelParser.aspect_ratio_overflow", "[sixel]")
{
    // 3x7 pixel buffer, aspect ratio 2.  '~' sets all 6 sixel bits.
    // The sixth pixel row spans rows 6-7; row 7 is past the end.
    // bit 0: rows 0,1  ok      bit 3: rows 6,7  row 7 overflows
    // bit 1: rows 2,3  ok      bit 4: rows 8,9  skipped
    // bit 2: rows 4,5  ok      bit 5: rows 10,11 skipped
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    auto ib = rawBuilder({ Width(3), Height(7) }, Erase, { .vertical = 2, .horizontal = 1 });
    ib.setRaster(2, 1, ImageSize {});

    auto sp = SixelParser { ib };

    ib.setColor(0, PinColor);
    ib.useColor(0);

    sp.parseFragment("~");
    sp.done();

    REQUIRE(ib.size().width == Width(1));
    REQUIRE(ib.size().height == Height(6));

    // bit 0: rows 0,1 ok     bit 3: rows 6,7 row 7 overflows
    // bit 1: rows 2,3 ok     bit 4: rows 8,9 skipped
    // bit 2: rows 4,5 ok     bit 5: rows 10,11 skipped
    for (int y = 0; y < 6; ++y)
    {
        auto const pos = CellLocation { .line = LineOffset(y), .column = ColumnOffset(0) };
        auto const actualColor = ib.at(pos);
        CHECK(actualColor.rgb() == PinColor);
    }
}

TEST_CASE("SixelParser.declared_size_does_not_limit_the_image", "[sixel]")
{
    // Ph and Pv "do not limit the size of the image defined by the sixel data" (VT340 manual, vol. 2,
    // §14.3.2); they only bound the background. The maximum image size still clips.
    auto constexpr Pin = RGBColor { 0x10, 0x20, 0x40 };
    auto constexpr Canvas = ImageSize { Width(64), Height(48) };
    auto const pixel = [](SixelImageBuilder const& ib, int line, int column) {
        return ib.at({ .line = LineOffset(line), .column = ColumnOffset(column) });
    };

    SECTION("below the declared height")
    {
        auto const ib = buildOn(Canvas, "\"1;1;4;1#0~", Pin);
        REQUIRE(ib.size() == ImageSize { Width(4), Height(6) });
        REQUIRE(ib.data().size() == size_t { 4 } * 6 * 4);
        CHECK(pixel(ib, 5, 0).rgb() == Pin);
        CHECK(pixel(ib, 0, 1) == Unpainted); // declared, not painted
        CHECK(pixel(ib, 1, 1) == Unpainted); // not declared, not painted
    }
    SECTION("right of the declared width, by run and by repeat")
    {
        auto const* const payload = GENERATE("\"1;1;2;6#0@@@@", "\"1;1;2;6#0!4@");
        auto const ib = buildOn(Canvas, payload, Pin);
        REQUIRE(ib.size() == ImageSize { Width(4), Height(6) });
        CHECK(pixel(ib, 0, 3).rgb() == Pin);
        CHECK(pixel(ib, 1, 1) == Unpainted);
        CHECK(pixel(ib, 1, 2) == Unpainted);
    }
    SECTION("what is not painted does not grow it")
    {
        CHECK(buildOn(Canvas, "\"1;1;4;4#0B???????", Pin).size() == ImageSize { Width(4), Height(4) });
        CHECK(buildOn(Canvas, "\"1;1;4;4#0B-", Pin).size() == ImageSize { Width(4), Height(4) });
    }
    SECTION("a later raster attribute does not crop what is painted")
    {
        auto const* const payload = GENERATE("\"1;1;8;6#0!8~\"1;1;2;2", "\"1;1;8;6#0~~~~~~~~\"1;1;2;2");
        auto const ib = buildOn(Canvas, payload, Pin);
        REQUIRE(ib.size() == ImageSize { Width(8), Height(6) });
        CHECK(pixel(ib, 5, 7).rgb() == Pin);
    }
    SECTION("the maximum image size clips")
    {
        auto const ib = buildOn({ Width(4), Height(4) }, "\"1;1;2;2#0!9~", Pin);
        REQUIRE(ib.size() == ImageSize { Width(4), Height(4) });
        CHECK(pixel(ib, 3, 3).rgb() == Pin);
    }
}

TEST_CASE("SixelParser.background", "[sixel]")
{
    auto constexpr Canvas = ImageSize { Width(64), Height(48) };
    auto const backgroundOf = [&](std::string_view input,
                                  SixelBackgroundSelect select = Erase,
                                  SixelScrolls scrolls = SixelScrolls::Yes,
                                  ImageSize surface = { Width(40), Height(30) }) {
        auto ib = rawBuilder(Canvas, select);
        auto sp = SixelParser { ib };
        sp.parseFragment(input);
        sp.done();
        sp.done(); // changes nothing
        return ib.background(surface, Height(10), scrolls);
    };

    SECTION("to the edges of the surface when no size is declared, even when nothing is painted")
    {
        auto const* const input = GENERATE("#0~-", "", "#0", "???", "!9?", "?--");
        CHECK(backgroundOf(input) == SixelBackground { .width = 40, .to = 30 });
    }
    SECTION("in the dimension that is not declared, on its own")
    {
        CHECK(backgroundOf("\"1;1;0;12~") == SixelBackground { .width = 40, .to = 12 });
        CHECK(backgroundOf("\"1;1;8;0~") == SixelBackground { .width = 8, .to = 30 });
    }
    SECTION("as far as declared, but not past the surface")
    {
        CHECK(backgroundOf("\"1;1;8;12~") == SixelBackground { .width = 8, .to = 12 });
        CHECK(backgroundOf("\"1;1;60;40~") == SixelBackground { .width = 40, .to = 30 });
    }
    SECTION("a raster attribute after the first sixel does not change it, nor does a last one")
    {
        auto const* const input = GENERATE("~\"1;1;8;12", "?\"1;1;8;12~", "!3?\"1;1;8;12~", "\"1;1;8;12");
        CHECK(backgroundOf(input) == SixelBackground { .width = 40, .to = 30 });
        CHECK(backgroundOf("\"1;1;8;12~\"1;1;20;20~") == SixelBackground { .width = 8, .to = 12 });
    }
    SECTION("from the band the first sixel arrives on, or from the last band without any")
    {
        CHECK(backgroundOf("--?-") == SixelBackground { .width = 40, .from = 12, .to = 30 });
        CHECK(backgroundOf("--") == SixelBackground { .width = 40, .from = 12, .to = 30 });
        CHECK(backgroundOf("\"1;1;8;12--~-~") == SixelBackground { .width = 8, .from = 12, .to = 24 });
        CHECK(backgroundOf("--\"1;1;8;12~") == SixelBackground { .width = 8, .from = 12, .to = 24 });
        CHECK(backgroundOf("\"1;1;8;25--~") == SixelBackground { .width = 8, .from = 12, .to = 30 });
        CHECK(backgroundOf("\"2;1-\"1;1;8;6~") == SixelBackground { .width = 8, .from = 12, .to = 18 });
        CHECK(backgroundOf("\"1;1;8;12-?", Erase, SixelScrolls::No)
              == SixelBackground { .width = 8, .from = 6, .to = 18 });
    }
    SECTION("and not above it when that has scrolled in")
    {
        auto constexpr Short = ImageSize { Width(40), Height(15) };
        CHECK(backgroundOf("----?", Erase, SixelScrolls::Yes, Short)
              == SixelBackground { .width = 40, .from = 15, .to = 15, .bandsFrom = 24, .bandsTo = 30 });
        CHECK(backgroundOf("--?-", Erase, SixelScrolls::Yes, Short)
              == SixelBackground { .width = 40, .from = 12, .to = 15, .bandsFrom = 12, .bandsTo = 30 });
    }
    SECTION("none for a transparent image")
    {
        CHECK(backgroundOf("~-----", SixelBackgroundSelect::Keep).empty());
    }
    SECTION("from the first band that scrolls, down to a whole cell row")
    {
        // Bands at 0, 6, 12 and 18 on a surface of 15 rows: those at 12 and 18 do not fit.
        auto constexpr Short = ImageSize { Width(40), Height(15) };
        CHECK(backgroundOf("\"1;1;2;6~---", Erase, SixelScrolls::Yes, Short)
              == SixelBackground { .width = 2, .to = 6, .bandsFrom = 12, .bandsTo = 30 });
        CHECK(backgroundOf("\"1;1;2;6~---", Erase, SixelScrolls::No, Short)
              == SixelBackground { .width = 2, .to = 6 });
        CHECK(backgroundOf("\"1;1;2;6~-", Erase, SixelScrolls::Yes, Short)
              == SixelBackground { .width = 2, .to = 6 });
    }
}

TEST_CASE("SixelBackground.within", "[sixel]")
{
    auto constexpr Cell = ImageSize { Width(10), Height(20) };
    auto constexpr Area = SixelBackground { .width = 25, .to = 30, .bandsFrom = 42, .bandsTo = 80 };
    STATIC_CHECK(Area.within(0, 0, Cell) == SixelBackground { .width = 10, .to = 20 });
    STATIC_CHECK(Area.within(2, 0, Cell) == SixelBackground { .width = 5, .to = 20 });
    STATIC_CHECK(Area.within(3, 0, Cell).empty());
    STATIC_CHECK(Area.within(1, 1, Cell) == SixelBackground { .width = 10, .to = 10 });
    STATIC_CHECK(Area.within(1, 2, Cell) == SixelBackground { .width = 10, .from = 2, .to = 20 });
    STATIC_CHECK(Area.within(1, 3, Cell) == SixelBackground { .width = 10, .to = 20 });
    STATIC_CHECK(Area.within(1, 4, Cell).empty());
    STATIC_CHECK(Area.above(60) == SixelBackground { .width = 25, .to = 30, .bandsFrom = 42, .bandsTo = 60 });
}

TEST_CASE("SixelBackground.starts_below_the_top", "[sixel]")
{
    auto constexpr Cell = ImageSize { Width(10), Height(20) };
    auto constexpr Area = SixelBackground { .width = 10, .from = 24, .to = 50 };
    STATIC_CHECK_FALSE(Area.coversRow(23));
    STATIC_CHECK(Area.coversRow(24));
    STATIC_CHECK_FALSE(Area.coversRow(50));
    STATIC_CHECK(Area.within(0, 0, Cell).empty());
    STATIC_CHECK(Area.within(0, 1, Cell) == SixelBackground { .width = 10, .from = 4, .to = 20 });
    STATIC_CHECK(Area.within(0, 2, Cell) == SixelBackground { .width = 10, .to = 10 });
    STATIC_CHECK(Area.above(20).empty());
    STATIC_CHECK(Area.above(20).bottom() == 0);
    STATIC_CHECK(SixelBackground { .width = 10, .from = 12, .to = 15, .bandsFrom = 12, .bandsTo = 30 }.within(
                     0, 0, Cell)
                 == SixelBackground { .width = 10, .from = 12, .to = 20 });
}

TEST_CASE("SixelParser.color_numbers_are_assigned_registers_in_the_order_they_are_defined", "[sixel]")
{
    auto constexpr Red = RGBColor { 255, 0, 0 };
    auto constexpr Green = RGBColor { 0, 255, 0 };
    auto const palette = std::make_shared<SixelColorPalette>(16, 16);
    auto const before = palette->registers();
    auto const draw = [&](std::string_view data) {
        auto ib = SixelImageBuilder { ImageSize { Width(40), Height(6) }, {}, Erase, palette };
        SixelParser::parse(data, ib);
        return ib.at({}).rgb();
    };

    SECTION("the first takes register 1, whatever its number, and keeps it")
    {
        CHECK(draw("#9;2;100;0;0~") == Red);
        CHECK(palette->at(1) == Red);
        CHECK(palette->at(9) == before[9]);
        CHECK(draw("#9;2;100;0;0~#4;2;0;0;0#9;2;0;100;0") == Green);
        CHECK(palette->at(1) == Green);
        CHECK(palette->at(2) == RGBColor {});
    }
    SECTION("a number this image has not defined is the register of that number")
    {
        draw("#9;2;100;0;0");
        CHECK(draw("#1~") == Red);
        CHECK(draw("#9~") == before[9]);
        CHECK(draw("#17~") == Red);
    }
    SECTION("the last one takes register 0, the background")
    {
        auto data = std::string {};
        for (auto const number: std::views::iota(0, 15))
            data += std::format("#{};2;100;0;0", number);
        draw(data);
        CHECK(palette->at(0) == before[0]);
        CHECK(palette->at(15) == Red);
        CHECK(draw(data + "#15;2;0;100;0~") == Green);
        CHECK(palette->at(0) == Green);
    }
    SECTION("with a single register")
    {
        auto const single = std::make_shared<SixelColorPalette>(1, 1);
        auto ib = SixelImageBuilder { ImageSize { Width(4), Height(6) }, {}, Erase, single };
        SixelParser::parse("#5;2;100;0;0~", ib);
        CHECK(ib.at({}).rgb() == Red);
    }
}

TEST_CASE("SixelParser.takeAll", "[sixel]")
{
    auto constexpr Canvas = ImageSize { Width(640), Height(480) };
    auto constexpr Cell = ImageSize { Width(10), Height(20) };
    auto constexpr Pin = RGBColor { 0x10, 0x20, 0x40 };
    auto const take = [&](std::string_view input, SixelBackground background = {}) {
        auto ib = buildOn(Canvas, input, Pin);
        auto piece = ib.takeAll(background, Cell);
        CHECK(piece.data.size() == static_cast<size_t>(piece.size.area() * 4));
        CHECK(piece.background == background);
        return piece;
    };
    auto const pixel = [](SixelPiece const& piece, unsigned line, unsigned column) {
        auto const* const p =
            piece.data.data()
            + (((static_cast<size_t>(line) * unbox<unsigned>(piece.size.width)) + column) * 4);
        return RGBAColor { p[0], p[1], p[2], p[3] };
    };

    SECTION("no more cells than hold a painted pixel, however much is declared or covered")
    {
        auto constexpr Whole = SixelBackground { .width = 640, .to = 480 };
        auto const* const input =
            GENERATE("#0~", "\"1;1;640;480#0~", "\"1;1#0~-------", "\"1;1;640;480#0!3~????");
        CHECK(take(input, Whole).size == ImageSize { Width(10), Height(20) });
        CHECK(take("\"1;1;640;480#0!11~", Whole).size == ImageSize { Width(20), Height(20) });
        CHECK(take("\"1;1;640;480#0~-~-~-~", Whole).size == ImageSize { Width(10), Height(40) });
        CHECK(take("\"1;1;640;480", Whole).data.empty());
        CHECK(take("??"
                   "?-",
                   Whole)
                  .data.empty());
    }
    SECTION("what is not painted is transparent, covered by the background or not")
    {
        auto const piece = take("\"1;1;3;0#0~", SixelBackground { .width = 3, .to = 8 });
        CHECK(pixel(piece, 5, 0).rgb() == Pin);
        CHECK(pixel(piece, 5, 1) == Unpainted);
        CHECK(pixel(piece, 8, 2) == Unpainted);
    }
    SECTION("an image of exactly its cells is handed over as it is")
    {
        auto input = std::string { "\"1;1;10;60#0" };
        for ([[maybe_unused]] auto const band: std::views::iota(0, 10))
            input += "!10~-";
        auto ib = buildOn(Canvas, input, Pin);
        auto const* const storage = ib.data().data();
        auto const piece = ib.takeAll({ .width = 10, .to = 60 }, Cell);
        CHECK(piece.size == ImageSize { Width(10), Height(60) });
        CHECK(piece.data.data() == storage);
        CHECK(piece.lastBandTop == 60);
        CHECK(piece.bandHeight == 6);
    }
    SECTION("the bottom painted is that of the sixels, however they were painted")
    {
        auto const* const row = GENERATE("@", "@@@@", "!4@");
        CHECK(take(std::format("\"1;1;40;400#0---{}", row)).size.height == Height(20));
        CHECK(take(std::format("\"4;1;40;400#0{}", row)).size.height == Height(20));
        CHECK(take(std::format("\"21;1;40;400#0{}", row)).size.height == Height(40));
        CHECK(take(std::format("\"5;1;40;400#0{}\"1;1", row)).size.width == Width(10));
    }
}

TEST_CASE("SixelParser.redefining_a_register_recolors_what_it_painted", "[sixel]")
{
    auto constexpr Canvas = ImageSize { Width(40), Height(12) };
    auto constexpr Red = RGBColor { 255, 0, 0 };
    auto constexpr Green = RGBColor { 0, 255, 0 };
    auto const pixel = [](SixelImageBuilder const& ib, int line, int column) {
        return ib.at({ .line = LineOffset(line), .column = ColumnOffset(column) });
    };
    // By column (there is no raster yet, then inside one), by run and by repeat.
    auto const* const raster = GENERATE("", "\"1;1;40;12");
    auto const* const paint = GENERATE("~", "~~~~", "!4~");
    CAPTURE(raster, paint);
    auto const build = [&](std::string_view data) {
        return buildOn(Canvas, std::format("{}{}", raster, data));
    };

    SECTION("whether selected meanwhile or not")
    {
        CHECK(pixel(build(std::format("#1;2;100;0;0{}#1;2;0;100;0", paint)), 5, 0).rgb() == Green);
        CHECK(pixel(build(std::format("#1;2;100;0;0{}#2~#1;2;0;100;0", paint)), 5, 0).rgb() == Green);
        // Register 2, which the definition assigns to 1: buildOn() has assigned the first one.
        CHECK(pixel(build(std::format("#2{}-#1;2;0;100;0{}", paint, paint)), 5, 0).rgb() == Green);
        CHECK(pixel(build(std::format("#1{}-#1;2;0;100;0{}", paint, paint)), 5, 0).rgb() != Green);
    }
    SECTION("and nothing else, even of the same color")
    {
        auto const ib = build(std::format("#1;2;100;0;0{}#2;2;100;0;0~#1;2;0;100;0", paint));
        auto const next = std::string_view { paint } == "~" ? 1 : 4;
        CHECK(pixel(ib, 5, 0).rgb() == Green);
        CHECK(pixel(ib, 5, next).rgb() == Red);
    }
    SECTION("nor what has been painted over")
    {
        auto const ib = build(std::format("#1;2;100;0;0{}$#2;2;100;0;0{}#1;2;0;100;0", paint, paint));
        CHECK(pixel(ib, 5, 0).rgb() == Red);
    }
    SECTION("nor the background, transparent or not")
    {
        CHECK(pixel(build(std::format("#0;2;100;0;0#1;2;0;0;100{}-#0;2;0;100;0", paint)), 5, 20)
              != RGBAColor { Green });
    }
    SECTION("by a number that wraps to the register, too")
    {
        CHECK(pixel(build(std::format("#257;2;100;0;0{}#1;2;0;100;0", paint)), 5, 0).rgb() == Green);
    }
    SECTION("registers past 255 are kept apart")
    {
        auto ib = SixelImageBuilder { Canvas, {}, Erase, std::make_shared<SixelColorPalette>(16384, 16384) };
        auto sp = SixelParser { ib };
        sp.parseFragment(raster);
        sp.parseFragment(std::format(
            "#1;2;100;0;0{}#257;2;100;0;0{}#16383;2;100;0;0{}#257;2;0;100;0", paint, paint, paint));
        auto const count = std::string_view { paint } == "~" ? 1 : 4;
        CHECK(pixel(ib, 5, 0).rgb() == Red);     // before the image is done, too
        CHECK(pixel(ib, 5, count).rgb() == Red); // the definition has not ended yet
        sp.done();
        CHECK(pixel(ib, 5, 0).rgb() == Red);
        CHECK(pixel(ib, 5, count).rgb() == Green);
        CHECK(pixel(ib, 5, 2 * count).rgb() == Red);
    }
    SECTION("a register limit lowered meanwhile puts none out of range")
    {
        auto palette = std::make_shared<SixelColorPalette>(256, 256);
        auto ib = SixelImageBuilder { Canvas, {}, Erase, palette };
        auto sp = SixelParser { ib };
        sp.parseFragment(std::format("{}#255{}", raster, paint));
        palette->setMaxSize(4);
        palette->setSize(4);
        sp.parseFragment(std::format("#200{}", paint));
        sp.done();
        CHECK(pixel(ib, 5, 0).rgb() == palette->at(255));
    }
    SECTION("but not an image that is done")
    {
        auto ib = build(std::format("#1;2;100;0;0{}", paint));
        ib.setColor(1, Green);
        CHECK(pixel(ib, 5, 0).rgb() == Red);
    }
}

TEST_CASE("SixelParser.is_empty_once_taken", "[sixel]")
{
    // Whether the pixels were handed over as they were or copied.
    auto const* const payload = GENERATE("\"1;1;10;20#0!10~-!10~-!10~-!10N", "#0~", "\"1;1;30;30#0~");
    auto ib = buildOn({ Width(64), Height(48) }, payload, RGBColor { 1, 2, 3 });
    auto const piece = ib.takeAll({}, ImageSize { Width(10), Height(20) });
    CHECK_FALSE(piece.data.empty());
    CHECK(ib.data().empty());
    CHECK(ib.size() == ImageSize {});
    CHECK(ib.at({}) == Unpainted);
    ib.finalize();
    CHECK(ib.takeAll({}, ImageSize { Width(10), Height(20) }).data.empty());
}

TEST_CASE("SixelParser.background_of_what_takeRows_leaves", "[sixel]")
{
    auto constexpr Cell = ImageSize { Width(10), Height(20) };
    auto constexpr Surface = ImageSize { Width(100), Height(200) };
    auto const rest = [&](std::string_view raster, ImageSize surface) {
        auto ib = rawBuilder({ Width(64), Height(48) });
        auto sp = SixelParser { ib };
        sp.parseFragment(std::format("{}~-~-~-~-~-~-~-", raster)); // bands to 42, the eighth to 48
        auto const taken = ib.takeRows(ib.background(surface, Cell.height, SixelScrolls::Yes), Cell);
        REQUIRE(taken.has_value());
        CHECK(taken->background.bottom() <= 40);
        surface.height = surface.height - Height(40);
        return ib.background(surface, Cell.height, SixelScrolls::Yes);
    };
    CHECK(rest("\"1;1;30;100", Surface) == SixelBackground { .width = 30, .to = 60 });
    // Nothing is left of it, which is not the same as none having been declared.
    CHECK(rest("\"1;1;30;40", Surface) == SixelBackground { .width = 30, .to = 0 });
    CHECK(rest("\"1;1;30;20", Surface) == SixelBackground { .width = 30, .to = 0 });
    CHECK(rest("\"1;1;30;0", Surface) == SixelBackground { .width = 30, .to = 160 });
    CHECK(rest("", Surface) == SixelBackground { .width = 100, .to = 160 });
    // A declared size is not limited by the maximum image size: it takes no pixels.
    CHECK(rest("\"1;1;90;190", Surface) == SixelBackground { .width = 90, .to = 150 });
    // Rows that have scrolled in stay covered.
    CHECK(rest("\"1;1;30;10", ImageSize { Width(100), Height(40) })
          == SixelBackground { .width = 30, .to = 0, .bandsFrom = 0, .bandsTo = 20 });
}

TEST_CASE("SixelParser.takeRows", "[sixel]")
{
    // An image may be of any height: what is complete is taken whenever the next band does not fit, and the
    // pieces are the image.
    auto constexpr Cell = ImageSize { Width(4), Height(8) };
    auto constexpr Canvas = ImageSize { Width(8), Height(40) };
    auto const colorOf = [](int band) {
        return RGBColor { static_cast<uint8_t>(band + 1), static_cast<uint8_t>(band / 2), 7 };
    };
    auto const* const raster = GENERATE("", "\"1;1;4;600", "\"1;1");
    auto const run = GENERATE(0, 1);
    CAPTURE(raster, run);

    struct Receiver
    {
        std::vector<uint8_t> pixels;
        unsigned rows = 0;
        int pieces = 0;
        void add(SixelPiece const& piece, unsigned count)
        {
            CHECK(piece.size.width == Width(4));
            pixels.resize(static_cast<size_t>(rows + count) * 4 * 4);
            auto const bytes = std::min(piece.data.size(), static_cast<size_t>(count) * 4 * 4);
            std::copy_n(piece.data.data(), bytes, pixels.data() + (static_cast<size_t>(rows) * 16));
            rows += count;
            ++pieces;
        }
    };
    auto receiver = Receiver {};
    auto* building = static_cast<SixelImageBuilder*>(nullptr);
    auto ib = SixelImageBuilder { Canvas,
                                  {},
                                  SixelBackgroundSelect::Keep,
                                  std::make_shared<SixelColorPalette>(256, 256),
                                  [&] {
                                      auto const piece = building->takeRows({}, Cell);
                                      REQUIRE(piece.has_value());
                                      CHECK(piece->lastBandTop + 6 > 40);
                                      receiver.add(*piece, unbox<unsigned>(piece->size.height));
                                  } };
    building = &ib;
    auto sp = SixelParser { ib };
    sp.parseFragment(raster);
    auto constexpr Bands = 100;
    for (auto const band: std::views::iota(0, Bands))
    {
        ib.setColor(static_cast<unsigned>(band), colorOf(band));
        ib.useColor(static_cast<unsigned>(band));
        sp.parseFragment(run != 0 ? "!4~" : "~~~~");
        if (band + 1 < Bands)
            sp.parseFragment("-");
    }
    sp.done();
    auto const last = ib.takeAll({}, Cell);
    receiver.add(last, (Bands * 6) - receiver.rows);

    CHECK(receiver.pieces > 10);
    REQUIRE(receiver.rows == Bands * 6);
    auto wrong = 0;
    for (auto const row: std::views::iota(0, Bands * 6))
        for (auto const column: std::views::iota(0, 4))
        {
            auto const* const p =
                receiver.pixels.data() + (((static_cast<size_t>(row) * 4) + static_cast<size_t>(column)) * 4);
            wrong += RGBColor { p[0], p[1], p[2] } == colorOf(row / 6) && p[3] == 0xFF ? 0 : 1;
        }
    CHECK(wrong == 0);
}

TEST_CASE("SixelParser.takeRows clears removed pixels and keeps the remaining band", "[sixel]")
{
    auto constexpr Cell = ImageSize { Width(4), Height(8) };
    auto ib = rawBuilder(ImageSize { Width(4), Height(24) });
    auto parser = SixelParser { ib };
    parser.parseFragment("\"1;1#1;2;100;0;0#1~-~-");

    auto const first = ib.takeRows({}, Cell);
    REQUIRE(first.has_value());
    CHECK(ib.at({ .line = LineOffset(0), .column = ColumnOffset(0) }).rgb() == RGBColor { 255, 0, 0 });
    CHECK(ib.at({ .line = LineOffset(4), .column = ColumnOffset(0) }) == Unpainted);

    // Taking the retained rows leaves allocated storage behind. Subsequent empty bands must not expose
    // pixels from the earlier piece.
    parser.parseFragment("--");
    REQUIRE(ib.takeRows({}, Cell).has_value());
    CHECK(ib.at({ .line = LineOffset(0), .column = ColumnOffset(0) }) == Unpainted);
    parser.parseFragment("?~");
    CHECK(ib.at({ .line = LineOffset(0), .column = ColumnOffset(0) }) == Unpainted);
    CHECK(ib.at({ .line = LineOffset(0), .column = ColumnOffset(1) }).rgb() == RGBColor { 255, 0, 0 });
}

TEST_CASE("SixelParser.bands_past_the_maximum_height_are_ignored", "[sixel]")
{
    // With nobody to take what is complete, they once overwrote the last band that fits.
    auto constexpr Red = RGBColor { 255, 0, 0 };
    auto const ib = buildOn({ Width(4), Height(12) }, "#1;2;100;0;0#2;2;0;100;0#1~-#1~-#2~~-#2!3~");
    CHECK(ib.size() == ImageSize { Width(1), Height(12) });
    CHECK(ib.at({ .line = LineOffset(11), .column = ColumnOffset(0) }).rgb() == Red);
}

TEST_CASE("SixelParser.unnamed_bytes_do_not_end_a_parameter", "[sixel]")
{
    // An encoder may break its output into lines anywhere, the middle of a number included.
    auto const* const gap = GENERATE("\n", "\r\n", " ", "\t", "\x7F", "%", "+");
    CAPTURE(gap);
    auto constexpr Red = RGBColor { 255, 0, 0 };
    CHECK(paintOnePixelWith(std::format("#1{};2;100;0;0", gap)) == Red);
    CHECK(paintOnePixelWith(std::format("#1;2;1{}00;0;0", gap)) == Red);
    CHECK(paintOnePixelWith(std::format("#{}1;{}2;100;0;0{}", gap, gap, gap)) == Red);
    CHECK(buildOn({ Width(40), Height(6) }, std::format("!1{}2~", gap)).size().width == Width(12));
    CHECK(buildOn({ Width(40), Height(6) }, std::format("\"1;1;2{}0;6", gap) + "~").size().width
          == Width(20));
}

TEST_CASE("SixelParser.repeat_count", "[sixel]")
{
    auto const widthOf = [](std::string_view input) {
        return buildOn({ Width(70000), Height(6) }, input).size().width;
    };
    // None, or 0, is once.
    CHECK(widthOf("!~") == Width(1));
    CHECK(widthOf("!0~") == Width(1));
    CHECK(widthOf("!3~") == Width(3));
    // Only the first parameter counts.
    CHECK(widthOf("!3;9~") == Width(3));
    // Parameters saturate rather than wrap.
    CHECK(widthOf("!65536~") == Width(65535));
    CHECK(widthOf("!4294967297~") == Width(65535));
}

TEST_CASE("SixelParser.draws_with_color_15_until_one_is_selected", "[sixel]")
{
    CHECK(paintOnePixelWith("") == VT340DefaultColorPalette[15]);
    // Or with the last register there is.
    auto ib =
        SixelImageBuilder { { Width(4), Height(6) }, {}, Erase, std::make_shared<SixelColorPalette>(4, 4) };
    CHECK(ib.currentColor() == VT340DefaultColorPalette[3]);
}

TEST_CASE("SixelColorPalette.registers_wrap_and_return_to_their_defaults", "[sixel]")
{
    SECTION("a number past the registers wraps when defined as when selected")
    {
        // 16/256 registers: 257 is register 1.
        CHECK(paintOnePixelWith("#257;2;100;0;0") == RGBColor { 255, 0, 0 });
        CHECK(paintOnePixelWith("#257;2;100;0;0#1") == RGBColor { 255, 0, 0 });
    }
    SECTION("resizing")
    {
        auto palette = SixelColorPalette { 256, 256 };
        palette.setColor(196, RGBColor { 1, 2, 3 });
        palette.setColor(2, RGBColor { 4, 5, 6 });
        palette.setSize(16);
        palette.setSize(256);
        CHECK(palette.at(196) == RGBColor { 255, 0, 0 });
        CHECK(palette.at(2) == RGBColor { 4, 5, 6 });
    }
    SECTION("reset")
    {
        auto palette = SixelColorPalette { 300, 300 };
        palette.setColor(2, RGBColor { 4, 5, 6 });
        palette.setColor(299, RGBColor { 4, 5, 6 });
        palette.reset();
        CHECK(palette.at(2) == VT340DefaultColorPalette[2]);
        CHECK(palette.at(299) == RGBColor {});
    }
}

TEST_CASE("SixelParser.aspect_ratio_is_bounded_by_the_canvas", "[sixel]")
{
    // One rule -- bounded by maxSixelAspectRatio(), whose contract carries the rationale -- reached
    // through each of its three doors. What is pinned here is that no door bypasses it.
    SECTION("the bound itself")
    {
        // Compile time deliberately: constant evaluation diagnoses undefined behaviour, so a Pan of
        // UINT_MAX failing to compile is exactly the report we want.
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 4294967295u, .horizontal = 1u }, Height(600))
                     == 100u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 2147483904u, .horizontal = 1u }, Height(600))
                     == 100u);

        // Zero on either side reads as one, per STD 070's guideline for omitted parameters.
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 0u, .horizontal = 0u }, Height(600)) == 1u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 5u, .horizontal = 0u }, Height(600)) == 5u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 0u, .horizontal = 5u }, Height(600)) == 1u);

        // Rounding up is exact, where the float division could only approximate it.
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 15u, .horizontal = 2u }, Height(600)) == 8u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 16u, .horizontal = 2u }, Height(600)) == 8u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 17u, .horizontal = 2u }, Height(600)) == 9u);
        STATIC_CHECK(sixelAspectRatioFrom({ .vertical = 1u, .horizontal = 4u }, Height(600)) == 1u);

        STATIC_CHECK(maxSixelAspectRatio(Height(600)) == 100u);
        STATIC_CHECK(maxSixelAspectRatio(Height(2160)) == 360u);
        STATIC_CHECK(maxSixelAspectRatio(Height(4320)) == 720u);

        // Never zero, however small the surface -- a scale of zero would collapse every row
        // computation.
        STATIC_CHECK(maxSixelAspectRatio(Height(4)) == 1u);
        STATIC_CHECK(maxSixelAspectRatio(Height(0)) == 1u);
    }

    SECTION("through a raster attribute")
    {
        // The bound used to be a constant 255, squashing legal images on any display taller than
        // 255*6 = 1530 pixels -- every 4K panel.
        CHECK(buildOn({ Width(3840), Height(2160) }, "\"300;1$").aspectRatio() == 300u);
        CHECK(buildOn({ Width(3840), Height(2160) }, "\"360;1$").aspectRatio() == 360u);

        // And a surface that cannot show it bounds it, rather than the other way round.
        CHECK(buildOn({ Width(3840), Height(2160) }, "\"361;1$").aspectRatio() == 360u);
        CHECK(buildOn({ Width(800), Height(600) }, "\"300;1$").aspectRatio() == 100u);

        // Measured against the maximum image size, not the box a previous raster narrowed the image
        // to -- see setRaster(). Against that box this would be 1.
        CHECK(buildOn({ Width(3840), Height(2160) }, "\"1;1;10;10\"300;1$").aspectRatio() == 300u);
    }

    SECTION("through the constructor")
    {
        // It is public API: what setRaster() refuses to accept must not arrive here either.
        auto const build = [](SixelAspectRatio aspect) {
            return rawBuilder({ Width(64), Height(600) }, Erase, aspect).aspectRatio();
        };

        CHECK(build({ .vertical = 2, .horizontal = 1 }) == 2u);
        CHECK(build({ .vertical = 1000000, .horizontal = 1 }) == 100u);

        // A zero horizontal used to divide by zero and convert the resulting infinity, which is
        // undefined.
        CHECK(build({ .vertical = 5, .horizontal = 0 }) == 5u);
        CHECK(build({ .vertical = 0, .horizontal = 0 }) == 1u);
    }
}

TEST_CASE("SixelParser.raster_aspect_ratio_wraparound_is_clamped", "[sixel]")
{
    // A Pan near UINT_MAX made the then-32-bit row check wrap and pass while y stayed ~2^31, so a
    // single set bit ('A' = 63+2) wrote gigabytes past the buffer. At the bound it paints rows 100..199.
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    auto const ib = buildOn({ Width(4), Height(600) }, "\"2147483904;1A", PinColor);

    CHECK(ib.aspectRatio() == 100u);
    CHECK(ib.size() == ImageSize { Width(1), Height(200) });
    CHECK(ib.at({ .line = LineOffset(99), .column = ColumnOffset(0) }) == Unpainted);
    CHECK(ib.at({ .line = LineOffset(100), .column = ColumnOffset(0) }).rgb() == PinColor);
    CHECK(ib.at({ .line = LineOffset(199), .column = ColumnOffset(0) }).rgb() == PinColor);
}

TEST_CASE("SixelParser.finalize_is_idempotent", "[sixel]")
{
    // finalize() must be safe to run twice. On the implicit-raster path it compacts rows from the
    // max-canvas stride down to _size.width; re-running it would compact the already-compacted
    // buffer, reading at the wider stride past its end. SixelParser::done() calls finalize()
    // unconditionally, so a second done() reaches this.
    auto ib = rawBuilder(ImageSize { Width(64), Height(64) });
    auto sp = SixelParser { ib };
    sp.parseFragment("#1;2;100;100;0");
    sp.parseFragment("~~~-~~~");
    sp.done();

    auto const expectedSize = ib.size();
    auto const expectedPixels = ib.data();

    sp.done();

    CHECK(ib.size() == expectedSize);
    CHECK(ib.data() == expectedPixels);
}

TEST_CASE("SixelParser.finalize_compacts_rows", "[sixel]")
{
    // Implicit raster: the builder writes at the max-canvas stride and finalize() must re-lay every
    // row out at _size.width. Colors differ per (band, column) so any stride or row-offset error
    // surfaces as wrong pixel content rather than merely as wasted work.
    auto constexpr C1 = RGBAColor { 255, 255, 0, 255 };
    auto constexpr C2 = RGBAColor { 0, 255, 255, 255 };
    auto constexpr C3 = RGBAColor { 255, 0, 255, 255 };
    auto constexpr ByIndex = std::array { C1, C2, C3 };

    auto ib = rawBuilder(ImageSize { Width(64), Height(64) });
    auto sp = SixelParser { ib };
    sp.parseFragment("#1;2;100;100;0");
    sp.parseFragment("#2;2;0;100;100");
    sp.parseFragment("#3;2;100;0;100");
    sp.parseFragment("#1~#2~#3~"); // band 0, rows 0..5 : columns 0,1,2 -> C1,C2,C3
    sp.parseFragment("-");
    sp.parseFragment("#3~#2~#1~"); // band 1, rows 6..11: columns 0,1,2 -> C3,C2,C1
    sp.done();

    REQUIRE(ib.size() == ImageSize { Width(3), Height(12) });
    REQUIRE(ib.data().size() == static_cast<std::size_t>(3u * 12u * 4u)); // compacted to exactly the image

    for (auto const y: std::views::iota(0, 12))
        for (auto const x: std::views::iota(0, 3))
        {
            INFO(std::format("x={} y={}", x, y));
            auto const expected =
                y < 6 ? ByIndex.at(static_cast<size_t>(x)) : ByIndex.at(static_cast<size_t>(2 - x));
            CHECK(ib.at(CellLocation { .line = LineOffset(y), .column = ColumnOffset(x) }) == expected);
        }
}

TEST_CASE("SixelParser.at_of_an_image_that_never_painted", "[sixel]")
{
    // Storage is allocated lazily, on the first paint. A stream may define colours and never paint,
    // or paint only blank sixels -- the buffer is then still empty while _size holds its constructed
    // 1x1 sentinel, so at() may not index it and may not use _size as a modulus either.

    auto const* const payload = GENERATE("#0;2;0;0;0", // defines a colour register, paints nothing
                                         "???",        // blank sixels: cursor movement only
                                         "!100?",      // a blank run: likewise
                                         "");          // nothing at all
    INFO(std::format("payload='{}'", payload));

    auto ib = rawBuilder(ImageSize { Width(640), Height(480) });
    auto sp = SixelParser { ib };
    sp.parseFragment(std::string_view { payload });

    REQUIRE(ib.data().empty());
    CHECK(ib.at(CellLocation { .line = LineOffset(0), .column = ColumnOffset(0) }) == Unpainted);
}

TEST_CASE("SixelParser.finalize_keeps_an_explicitly_declared_single_row", "[sixel]")
{
    // `"1;1;100;1` declares a 1-pixel-tall image. finalize() compacted anything whose height read 1
    // down to the sixel cursor's line -- still 0 within the first band -- freeing every pixel and
    // leaving a zero-height image for the renderer to choke on.
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    auto const ib = buildOn({ Width(640), Height(480) }, "\"1;1;100;1@", PinColor);

    CHECK(ib.size() == ImageSize { Width(100), Height(1) });
    CHECK(ib.data().size() == static_cast<std::size_t>(100u * 1u * 4u));
    CHECK(ib.at(CellLocation { .line = LineOffset(0), .column = ColumnOffset(0) }).rgb() == PinColor);
}

TEST_CASE("SixelParser.finalize_keeps_a_single_painted_row", "[sixel]")
{
    // Without a raster the image grows as it paints, and one painted pixel row is a height of 1 --
    // which is also the constructed sentinel. Compacting on that predicate threw the row away.
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    // '@' is bit 0 only: it paints pixel row 0 and nothing else.
    auto const ib = buildOn({ Width(640), Height(480) }, "@", PinColor);

    CHECK(ib.size() == ImageSize { Width(1), Height(1) });
    CHECK(ib.at(CellLocation { .line = LineOffset(0), .column = ColumnOffset(0) }).rgb() == PinColor);
}

TEST_CASE("SixelParser.finalize_sizes_an_unpainted_image_by_the_cursor", "[sixel]")
{
    // The compaction branch exists for this: nothing painted, so the image is only what the cursor
    // walked over. Asking the storage rather than the height is what still tells this apart from the
    // two cases above. Two newlines, no pixel data -- two bands of six rows.
    CHECK(buildOn({ Width(640), Height(480) }, "--").size() == ImageSize { Width(1), Height(12) });
}

TEST_CASE("SixelParser.unpainted_image_height_stays_within_the_canvas", "[sixel]")
{
    // Nothing paints, so finalize() sizes from the cursor alone -- and it used to scale that line by
    // the ratio newline() had already applied, reporting a 58806-row image on a 600-row canvas.
    auto const heightAfter = [](ImageSize canvas, std::string_view input) {
        return buildOn(canvas, input).size().height;
    };

    // One band of 6*99 rows walked over, and that is the height -- not that number times 99 again.
    CHECK(heightAfter({ Width(800), Height(600) }, "\"99;1-") == Height(594));
    CHECK(heightAfter({ Width(3840), Height(2160) }, "\"99;1-") == Height(594));

    // A ratio the canvas cannot fit a second band of leaves the cursor where it started.
    CHECK(heightAfter({ Width(800), Height(600) }, "\"100;1-") == Height(0));

    // Further newlines cannot advance past the last band that fits, so the height stays where one
    // newline left it however many the stream sends.
    CHECK(heightAfter({ Width(800), Height(600) }, "\"99;1----------") == Height(594));
}

TEST_CASE("SixelParser.explicit_raster_height_saturates", "[sixel]")
{
    // Pv is wire-supplied. Scaled by the ratio in 32 bits it once wrapped to zero, and a zero-height canvas
    // failed every row check, so the image vanished.
    auto constexpr PinColor = RGBColor { 0x10, 0x20, 0x40 };

    auto const ib = buildOn({ Width(800), Height(600) }, "\"2;1;100;2147483648#0@", PinColor);

    CHECK(ib.size() == ImageSize { Width(100), Height(600) });
    CHECK(ib.at({ .line = LineOffset(0), .column = ColumnOffset(0) }).rgb() == PinColor);
}

TEST_CASE("SixelParser.hls_saturation_is_its_own_parameter", "[sixel]")
{
    // `#Pc;1;Ph;Pl;Ps` is hue, lightness, saturation -- three distinct slots. Reading saturation
    // from the lightness slot made Ps unobservable: both streams below painted the same washed-out
    // red regardless of what saturation they asked for.
    //
    // Hue 120 is the red axis (the parser shifts hue by 120 degrees), lightness 50%.
    CHECK(paintOnePixelWith("#0;1;120;50;100") == RGBColor { 0xFF, 0x00, 0x00 }); // saturated -> red
    CHECK(paintOnePixelWith("#0;1;120;50;0") == RGBColor { 0x80, 0x80, 0x80 });   // none -> mid grey
}

TEST_CASE("SixelParser.hls_hue_saturates", "[sixel]")
{
    STATIC_CHECK(decHlsToRgb(480, 50, 100) == decHlsToRgb(360, 50, 100));
    STATIC_CHECK(decHlsToRgb(360, 50, 100) == decHlsToRgb(0, 50, 100));
    STATIC_CHECK(decHlsToRgb(0, 50, 100) == RGBColor { 0, 0, 255 });
    STATIC_CHECK(decHlsToRgb(0, 25, 0) == RGBColor { 64, 64, 64 });
    STATIC_CHECK(decHlsToRgb(0, 4294967295u, 0) == RGBColor { 255, 255, 255 });
}

TEST_CASE("SixelParser.rgb_parameters_saturate", "[sixel]")
{
    // Colour parameters are unclamped on the wire and fold with wraparound, so a stream can hand the
    // 0..100 conversion a value near 2^32. Scaling that through a float landed outside int's range,
    // which is undefined before the conversion's own '% 256' could tame it.
    CHECK(paintOnePixelWith("#0;2;100;0;0") == RGBColor { 0xFF, 0x00, 0x00 });
    CHECK(paintOnePixelWith("#0;2;200;0;0") == RGBColor { 0xFF, 0x00, 0x00 });
    CHECK(paintOnePixelWith("#0;2;99999999999999999999;0;0") == RGBColor { 0xFF, 0x00, 0x00 });
}

TEST_CASE("SixelParser.rgb_rounds_to_nearest", "[sixel]")
{
    // 50% is 127.5, which rounds to 128 (as in Windows Terminal); truncating gave 127.
    STATIC_CHECK(sixelColorFromRgb100(0, 50, 100) == RGBColor { 0, 128, 255 });
    STATIC_CHECK(sixelColorFromRgb100(1, 99, 200) == RGBColor { 3, 252, 255 });
    CHECK(paintOnePixelWith("#0;2;50;50;50") == RGBColor { 128, 128, 128 });
}

TEST_CASE("SixelParser.colour_introducer_reads_omitted_parameters_as_zero", "[sixel]")
{
    // Register 1 starts as the VT340's blue, so a pixel painted with it shows whether it was redefined.
    auto constexpr Vt340Blue = VT340DefaultColorPalette[1];
    auto constexpr Green = RGBColor { 0, 255, 0 };

    SECTION("a model with missing components defines the rest as 0")
    {
        CHECK(paintOnePixelWith("#1;2") == RGBColor { 0, 0, 0 });
        CHECK(paintOnePixelWith("#1;2;100") == RGBColor { 255, 0, 0 });
    }

    SECTION("an unknown model selects the colour without redefining it")
    {
        CHECK(paintOnePixelWith("#1;0;100;0;0") == Vt340Blue);
        CHECK(paintOnePixelWith("#1;3;100;0;0") == Vt340Blue);
    }

    SECTION("a bare introducer selects colour 0")
    {
        CHECK(paintOnePixelWith("#0;2;0;100;0#1#") == Green);
    }
}

TEST_CASE("SixelParser.raster_attribute_reads_omitted_parameters_as_zero", "[sixel]")
{
    auto constexpr Canvas = ImageSize { Width(80), Height(60) };

    SECTION("a Pad of 0 leaves the aspect ratio as it was")
    {
        CHECK(buildOn(Canvas, "\"2;1\"5;0$").aspectRatio() == 2u);
        CHECK(buildOn(Canvas, "\"2;1\"5$").aspectRatio() == 2u);
        CHECK(buildOn(Canvas, "\"3;1$").aspectRatio() == 3u);
    }

    SECTION("a zero dimension declares no size, so the image grows as it is painted")
    {
        // A zero-width canvas used to clip every pixel away.
        auto constexpr Pin = RGBColor { 0x10, 0x20, 0x40 };
        auto const ib = buildOn(Canvas, "\"1;1;0;12#0~~", Pin);
        CHECK(ib.size() == ImageSize { Width(2), Height(6) });
        CHECK(ib.at({ .line = LineOffset(5), .column = ColumnOffset(1) }).rgb() == Pin);
    }

    SECTION("a zero dimension keeps what an earlier raster attribute declared for it, on its own")
    {
        CHECK(buildOn(Canvas, "\"1;1;8;12\"1;1;0;18$").size() == ImageSize { Width(8), Height(18) });
        CHECK(buildOn(Canvas, "\"1;1;8;12\"1;1;10;0$").size() == ImageSize { Width(10), Height(12) });
        CHECK(buildOn(Canvas, "\"1;1;8;12\"1;1;0;0$").size() == ImageSize { Width(8), Height(12) });
    }

    SECTION("parameters past the fourth are ignored, not the whole attribute")
    {
        auto const ib = buildOn(Canvas, "\"2;1;8;12;9$");
        CHECK(ib.aspectRatio() == 2u);
        CHECK(ib.size() == ImageSize { Width(8), Height(12) }); // device pixels, not scaled by the ratio
    }

    SECTION("it is also a graphics carriage return")
    {
        CHECK(buildOn(Canvas, "~~~\"1;1~").sixelCursor().column == ColumnOffset(1));
    }
}

TEST_CASE("SixelParser.default_palette_continues_with_the_xterm_colours", "[sixel]")
{
    // Registers an image never defines start as the VT340 sixel colours, then (as in Windows Terminal,
    // the manual saying nothing past the VT340's 16) the xterm 6x6x6 cube and grey ramp, then black.
    auto const palette = SixelColorPalette { 300, 300 };
    CHECK(palette.at(1) == VT340DefaultColorPalette[1]);
    CHECK(palette.at(21) == RGBColor { 0, 0, 255 });
    CHECK(palette.at(196) == RGBColor { 255, 0, 0 });
    CHECK(palette.at(232) == RGBColor { 8, 8, 8 });
    CHECK(palette.at(255) == RGBColor { 238, 238, 238 });
    CHECK(palette.at(256) == RGBColor { 0, 0, 0 });
}

TEST_CASE("SixelParser.sixelAspectVertical", "[sixel]")
{
    STATIC_CHECK(sixelAspectVertical(0) == 2);
    STATIC_CHECK(sixelAspectVertical(1) == 2);
    STATIC_CHECK(sixelAspectVertical(2) == 5);
    STATIC_CHECK(sixelAspectVertical(3) == 3);
    STATIC_CHECK(sixelAspectVertical(4) == 3);
    STATIC_CHECK(sixelAspectVertical(5) == 2);
    STATIC_CHECK(sixelAspectVertical(6) == 2);
    STATIC_CHECK(sixelAspectVertical(7) == 1);
    STATIC_CHECK(sixelAspectVertical(8) == 1);
    STATIC_CHECK(sixelAspectVertical(9) == 1);
    STATIC_CHECK(sixelAspectVertical(10) == 1); // out of range
    STATIC_CHECK(sixelAspectVertical(9999) == 1);
}

TEST_CASE("SixelParser.currentColor_tracks_palette", "[sixel]")
{
    auto constexpr A = RGBColor { 1, 2, 3 };
    auto constexpr B = RGBColor { 4, 5, 6 };
    auto constexpr C = RGBColor { 7, 8, 9 };
    auto ib = rawBuilder(ImageSize { Width(4), Height(6) });

    SECTION("redefining the selected register is visible immediately")
    {
        // No useColor() in between: the ground_* cases paint straight after a bare setColor().
        ib.setColor(0, A);
        ib.useColor(0);
        CHECK(ib.currentColor() == A);
        ib.setColor(0, B);
        CHECK(ib.currentColor() == B);
    }

    SECTION("useColor selects")
    {
        ib.setColor(3, C);
        ib.useColor(3);
        CHECK(ib.currentColor() == C);
        ib.setColor(2, A); // a different register must not disturb the selection
        CHECK(ib.currentColor() == C);
    }

    SECTION("useColor wraps modulo the palette size")
    {
        ib.setColor(4, A);
        ib.useColor(17); // not defined, so register 17 % 16 == 1, which number 4 was assigned
        CHECK(ib.currentColor() == A);
    }
}

TEST_CASE("SixelParser.storage_is_right_sized", "[sixel]")
{
    // Storage must track the image, never the max canvas. The builder is constructed with the
    // terminal's maximum image size -- in practice the whole monitor -- once per sixel sequence,
    // so allocating (and background-filling) that up front costs ~33 MB per image on a 4K display
    // even for a tiny one.
    auto constexpr MaxSize = ImageSize { Width(3840), Height(2160) }; // 33 MB if allocated eagerly
    SECTION("the constructor allocates nothing")
    {
        auto ib = rawBuilder(MaxSize);
        CHECK(ib.data().empty());
    }

    SECTION("an explicit raster allocates exactly")
    {
        auto ib = rawBuilder(MaxSize);
        ib.setRaster(1, 1, ImageSize { Width(20), Height(20) });
        CHECK(ib.data().size() == static_cast<std::size_t>(20u * 20u * 4u));
        CHECK(ib.size() == ImageSize { Width(20), Height(20) });
    }

    SECTION("an implicit raster grows on demand")
    {
        auto ib = rawBuilder(MaxSize);
        auto sp = SixelParser { ib };
        sp.parseFragment("#1;2;100;100;0");
        sp.parseFragment("!20~-!20~-!20~");                              // 20 x 18 pixels
        CHECK(ib.data().size() < static_cast<std::size_t>(64u * 1024u)); // peak tracks the image, not MaxSize
        sp.done();
        CHECK(ib.size() == ImageSize { Width(20), Height(18) });
        // The contract Screen::sixelImage() relies on when it moves the buffer into an Image.
        CHECK(ib.data().size() == static_cast<std::size_t>(20u * 18u * 4u));
    }
}

TEST_CASE("SixelParser.run_matches_per_byte", "[sixel]")
{
    // A run of pixel data reaches the sink as one renderRun() rather than N render()s, so the sink
    // can establish once what every column of the run shares. That is only sound if the two agree
    // byte for byte, so this drives parse() per byte as the reference and pass() as the batched
    // path, and compares the whole buffer -- not hand-computed pixels, which would stop pinning the
    // equivalence the moment either side changed.
    auto const build = [](std::string_view input, bool batched, ImageSize canvas, bool explicitRaster) {
        auto ib = rawBuilder(canvas);
        if (explicitRaster)
            ib.setRaster(1, 1, canvas);
        auto sp = SixelParser { ib };
        if (batched)
            sp.parseFragment(input); // routes through pass() -> renderRun()
        else
            for (auto const ch: input) // the per-byte reference
                sp.parse(ch);
        sp.done();
        return std::tuple { ib.size(), ib.sixelCursor(), ib.data() };
    };

    auto const agree = [&](std::string_view input, ImageSize canvas, bool explicitRaster) {
        return build(input, true, canvas, explicitRaster) == build(input, false, canvas, explicitRaster);
    };

    auto const canvas = ImageSize { Width(8), Height(12) };

    // Both rasters: the explicit path is what every real encoder emits and takes the batched code,
    // while the implicit path still has to grow the image a column at a time.
    auto const explicitRaster = GENERATE(true, false);
    CAPTURE(explicitRaster);

    SECTION("a run shorter than a band")
    {
        CHECK(agree("#1;2;100;100;0@", canvas, explicitRaster));
        CHECK(agree("#1;2;100;100;0~~~", canvas, explicitRaster));
    }
    SECTION("a run of every bit pattern")
    {
        // 63..126 is the whole data alphabet; this walks all 64 patterns through both paths.
        auto input = std::string { "#1;2;100;100;0" };
        for (auto const ch: std::views::iota(63, 127))
            input += static_cast<char>(ch);
        CHECK(agree(input, ImageSize { Width(80), Height(12) }, explicitRaster));
    }
    SECTION("a run reaching and passing the canvas edge")
    {
        CHECK(agree("#1;2;100;100;0~~~~~~~~", canvas, explicitRaster));     // exactly the width
        CHECK(agree("#1;2;100;100;0~~~~~~~~~~~~", canvas, explicitRaster)); // past it
    }
    SECTION("a run passing a declared size")
    {
        CHECK(agree("\"1;1;4;4#1;2;100;100;0~~~~~~", canvas, explicitRaster));
        CHECK(agree("\"1;1;4;4#1;2;100;100;0~~-~~~~~~", canvas, explicitRaster));
    }
    SECTION("a run spanning a colour change")
    {
        CHECK(agree("#1;2;100;100;0~~#2;2;0;100;100~~", canvas, explicitRaster));
    }
    SECTION("runs spanning bands and rewinds")
    {
        CHECK(agree("#1;2;100;100;0~~~-~~~", canvas, explicitRaster));
        CHECK(agree("#1;2;100;100;0~~~$#2;2;0;100;100@@", canvas, explicitRaster));
    }
    SECTION("runs interleaved with repeats")
    {
        CHECK(agree("#1;2;100;100;0~!3@~", canvas, explicitRaster));
        CHECK(agree("#1;2;100;100;0!3?~~", canvas, explicitRaster));
    }
    SECTION("a run overhanging the canvas bottom")
    {
        // A canvas height that is not a multiple of the six-row band is what makes bits overhang at
        // all: newline() only advances while line + bandHeight < canvasHeight, so on a 12-high
        // canvas every bit of every reachable band lands inside and nothing is ever clipped.
        auto const shortCanvas = ImageSize { Width(8), Height(9) };

        // Band 0 deliberately paints nothing. A clipped bit that wrongly painted row 0 would
        // otherwise land on pixels band 0 had already set to the very same colour, and the bug
        // would be invisible -- which is exactly what the first case below used to hide.
        CHECK(agree("#1;2;100;100;0---~~~", shortCanvas, explicitRaster));
        // And with band 0 painted, in a different colour and different columns.
        CHECK(agree("#1;2;100;100;0~~~---#2;2;0;100;100!3?~~~", shortCanvas, explicitRaster));
        CHECK(agree("#1;2;100;100;0~~~---~~~", shortCanvas, explicitRaster));
    }
}

TEST_CASE("SixelParser.digit_runs_match_per_byte", "[sixel]")
{
    // pass() folds a run of digits into the current parameter on one dispatch rather than one per
    // digit -- digits are 30% of a sixel stream, and each otherwise paid a full table dispatch to do
    // n = n*10 + d. Pinned as an equivalence against parse() byte by byte, which still folds them one
    // at a time: comparing against hand-computed values would stop pinning it the moment the fold
    // changed. aspectRatio() is in the tuple because a raster's parameters are only visible there.
    auto const build = [](std::string_view input, bool batched) {
        auto const canvas = ImageSize { Width(8), Height(12) };
        auto ib = rawBuilder(canvas);
        auto sp = SixelParser { ib };
        if (batched)
            sp.parseFragment(input); // routes through pass() -> foldDigits()
        else
            for (auto const ch: input) // the per-byte reference
                sp.parse(ch);
        sp.done();
        return std::tuple { ib.size(), ib.sixelCursor(), ib.data(), ib.aspectRatio() };
    };
    auto const agree = [&](std::string_view s) {
        return build(s, true) == build(s, false);
    };

    SECTION("multi-digit colour parameters")
    {
        CHECK(agree("#1;2;100;50;25~"));
        CHECK(agree("#255;2;100;100;0~"));
    }
    SECTION("multi-digit repeat count")
    {
        CHECK(agree("#1;2;100;100;0!12~"));
    }
    SECTION("multi-digit raster")
    {
        CHECK(agree("\"12;34;8;12#1;2;100;100;0~"));
    }
    SECTION("leading zeros")
    {
        CHECK(agree("#1;2;007;050;000~"));
    }
    SECTION("a run long enough to overflow wraps the same way")
    {
        // The fold keeps the parameter in a register across the run; per byte it is read back each
        // time. Both are unsigned, so both wrap -- but they must wrap identically.
        CHECK(agree("#1;2;99999999999999999999;100;0~"));
        CHECK(agree("!99999999999999999999~"));
    }
    SECTION("a digit that is not part of a run still parses")
    {
        // A one-digit parameter is the shortest run the fold can see, and the case most likely to
        // be mishandled at a run's boundary.
        CHECK(agree("#1~"));
        CHECK(agree("#1;2;1;1;1~"));
    }

    SECTION("a parameter split across two calls continues rather than restarts")
    {
        // This is the production path, and the only one that can tell "continue the parameter" from
        // "start it at zero": every fold within a single call begins on a parameter that
        // ResetParams or ParamSeparator has just zeroed, so both read the same. A DCS payload
        // arrives from the PTY in whatever chunks read() returned -- a megabytes-long sixel comes in
        // tens of thousands of them -- so a parameter's digits straddling a call is routine.
        auto const buildSplit = [](std::string_view first, std::string_view second) {
            auto const canvas = ImageSize { Width(8), Height(12) };
            auto ib = rawBuilder(canvas);
            auto sp = SixelParser { ib };
            sp.parseFragment(first);
            sp.parseFragment(second);
            sp.done();
            return std::tuple { ib.size(), ib.sixelCursor(), ib.data(), ib.aspectRatio() };
        };

        // Split inside a colour parameter, a repeat count and a raster parameter in turn.
        CHECK(buildSplit("#1;2;10", "0;50;25~") == build("#1;2;100;50;25~", true));
        CHECK(buildSplit("#1;2;100;100;0!1", "2~") == build("#1;2;100;100;0!12~", true));
        CHECK(buildSplit("\"12;3", "4;8;12#1;2;100;100;0~") == build("\"12;34;8;12#1;2;100;100;0~", true));
        // And split at every position of a multi-digit parameter, so no offset is special.
        auto const whole = std::string_view { "#1;2;12345;50;25~" };
        for (auto const at: std::views::iota(size_t { 1 }, whole.size()))
        {
            CAPTURE(at);
            CHECK(buildSplit(whole.substr(0, at), whole.substr(at)) == build(whole, true));
        }
    }
}

TEST_CASE("SixelParser.param_count_saturates", "[sixel]")
{
    // The parameter list is a fixed array whose count saturates one past the five any sixel command
    // distinguishes. That is only safe because every reader tests the count against a value of at
    // most five, so six must answer identically to seven, or to the thousands an untrusted stream
    // can send. Stated as equivalences rather than against hand-computed pixels: what matters is
    // that a saturated list decides the same way a longer one would.
    auto const build = [](std::string_view input) {
        auto ib = rawBuilder(ImageSize { Width(8), Height(12) });
        auto sp = SixelParser { ib };
        sp.parseFragment(input);
        sp.done();
        return std::tuple { ib.size(), ib.sixelCursor(), ib.data() };
    };

    SECTION("a colour past five parameters reads only the first five, however far past")
    {
        // The parameters past the fifth are ignored, as in Windows Terminal. If the overflow slot
        // the saturated count writes into were one a reader used, the trailing 7s would land in the
        // blue component and these would differ.
        CHECK(build("#1;2;100;0;0;7~") == build("#1;2;100;0;0~"));
        CHECK(build("#1;2;100;0;0;7;7;7;7~") == build("#1;2;100;0;0~"));
    }

    SECTION("an untrusted flood of separators cannot corrupt the decision")
    {
        auto flood = std::string { "#1;2;100;0;0" };
        for ([[maybe_unused]] auto const i: std::views::iota(0, 5000))
            flood += ";7";
        flood += "~";
        CHECK(build(flood) == build("#1;2;100;0;0~"));
    }

    SECTION("the counts that do mean something still do")
    {
        // Guards the saturation from swallowing the real cases: five parameters define a colour, and
        // a raster attribute declares a size, so each pair must differ.
        CHECK(build("#1;2;100;0;0~") != build("~"));
        CHECK(build("\"1;1;8;12#1;2;100;0;0~") != build("#1;2;100;0;0~"));
    }
}

TEST_CASE("SixelParser.rep_matches_unrolled", "[sixel]")
{
    // The '!' repeat introducer must be exactly equivalent to writing the sixel out N times.
    //
    // The repeat path *is* batched now: with an explicit raster a repeat paints each set bit as one
    // horizontal fill, which shares no code at all with the per-column render() the unrolled side
    // drives. So the two sides are deliberately driven differently -- the repeat through
    // parseFragment(), the unrolled reference through parse() byte by byte, which is what still
    // reaches render(). Comparing whole buffers rather than hand-computed pixels is what keeps this
    // pinning the equivalence rather than one side's idea of the answer.
    auto const build = [](std::string_view input, bool batched, bool explicitRaster, ImageSize canvas) {
        auto ib = rawBuilder(canvas);
        if (explicitRaster)
            ib.setRaster(1, 1, canvas);
        auto sp = SixelParser { ib };
        sp.parseFragment("#1;2;100;100;0");
        if (batched)
            sp.parseFragment(input);
        else
            for (auto const ch: input)
                sp.parse(ch);
        sp.done();
        return std::tuple { ib.size(), ib.sixelCursor(), ib.data() };
    };

    // Both rasters: only the explicit one takes the batched fill, and it is what every real encoder
    // emits -- so without this the fill would be the one path nothing covers.
    auto const explicitRaster = GENERATE(true, false);
    CAPTURE(explicitRaster);

    // Both a canvas height that is a multiple of the six-row band and one that is not. This is not
    // decoration: newline() only advances while line + bandHeight < canvasHeight, so on a 12-high
    // canvas the sixel cursor only ever reaches y0 = 0 or 6, and from either every bit of the band
    // lands inside. The clipping that the batched paths' fitting-bit mask exists for cannot happen
    // there at all -- a 9-high canvas is what makes bits 3..5 of the second band overhang.
    auto const canvasHeight = GENERATE(12, 9);
    CAPTURE(canvasHeight);
    auto const canvas = ImageSize { Width(8), Height(canvasHeight) };

    auto const rep = [&](std::string_view s) {
        return build(s, true, explicitRaster, canvas);
    };
    auto const unrolled = [&](std::string_view s) {
        return build(s, false, explicitRaster, canvas);
    };

    SECTION("exact run")
    {
        CHECK(rep("!5~") == unrolled("~~~~~"));
    }
    SECTION("saturating run")
    {
        CHECK(rep("!99~") == unrolled("~~~~~~~~"));
    } // cursor stops at width 8
    SECTION("zero run")
    {
        CHECK(rep("!0~") == unrolled("~"));
    }
    SECTION("bare introducer")
    {
        CHECK(rep("!~") == unrolled("~"));
    }
    SECTION("blank run")
    {
        CHECK(rep("!5?") == unrolled("?????"));
    } // advances but must not widen
    SECTION("run then more")
    {
        CHECK(rep("!3~@@") == unrolled("~~~@@"));
    }
    SECTION("a huge run costs no more than the canvas width")
    {
        // The repeat count comes straight off the wire, and repetitions past the canvas edge
        // cannot change the image. Walking them anyway means four billion no-op calls -- a hang
        // from nothing but `cat`-ing a crafted file. This case would not terminate before the fix.
        CHECK(rep("!4294967295~") == unrolled("~~~~~~~~"));
    }

    SECTION("run across bands")
    {
        CHECK(rep("!3~-!3~") == unrolled("~~~-~~~"));
    }

    SECTION("every bit pattern repeats the same way it unrolls")
    {
        // Walks all 64 patterns through the fill, including the ones whose high bits overhang the
        // bottom band and must paint nothing.
        for (auto const ch: std::views::iota(63, 127))
        {
            auto const sixel = static_cast<char>(ch);
            CAPTURE(ch);
            CHECK(rep(std::string { "!4" } + sixel) == unrolled(std::string(4, sixel)));
            CHECK(rep(std::string { "--!4" } + sixel)
                  == unrolled(std::string { "--" } + std::string(4, sixel)));
        }
    }
}
