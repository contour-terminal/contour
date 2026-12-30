// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/testing/TestHelpers.hpp>

#include <vtrasterizer/FontDescriptions.hpp>
#include <vtrasterizer/TextClusterGrouper.hpp>

#include <core/Escape.hpp>
#include <core/Utils.hpp>

#include <libunicode/convert.h>

#include <gsl/span>
#include <gsl/span_ext>

#include <catch2/catch_test_macros.hpp>

#include <format>
#include <ranges>
#include <string_view>
#include <variant>

using namespace std::string_view_literals;

using namespace vtbackend;
using namespace vtrasterizer;

using std::vector;

namespace
{

template <typename T, std::size_t Extent, typename S = T>
std::vector<T> toVector(gsl::span<S, Extent> span)
{
    auto result = std::vector<T> {};
    result.reserve(span.size());
    for (auto const& item: span)
        result.emplace_back(item);
    return result;
}

struct TextClusterGroup
{
    std::u32string codepoints {};
    std::vector<int> clusters {};
    vtbackend::CellLocation initialPenPosition {};
    vtbackend::RGBColor color {};
    TextStyle style {};
    vtbackend::LineFlags flags = vtbackend::LineFlag::None;

    auto operator<=>(TextClusterGroup const&) const = default;
};

struct BoxDrawingCell
{
    vtbackend::CellLocation position {};
    char32_t codepoint {};
    vtbackend::RGBColor foregroundColor {};
    vtbackend::LineFlags flags = vtbackend::LineFlag::None;

    auto operator<=>(BoxDrawingCell const&) const = default;
};

using Event = std::variant<TextClusterGroup, BoxDrawingCell>;

struct FrameWriter
{
    TextClusterGrouper& grouper;
    CellLocation penPosition;

    explicit FrameWriter(TextClusterGrouper& grouper, CellLocation penPosition = {}) noexcept:
        grouper(grouper), penPosition(penPosition)
    {
        grouper.beginFrame();
    }

    ~FrameWriter() { grouper.endFrame(); }

    FrameWriter& write(std::u32string_view textCluster,
                       vtbackend::RGBColor color,
                       TextStyle style,
                       vtbackend::LineFlags flags)
    {
        for (auto const codepoint: textCluster)
        {
            grouper.renderCell(penPosition, std::u32string_view(&codepoint, 1), 1, color, style, flags);
            ++penPosition.column;
        }
        return *this;
    }
};

} // namespace

// {{{ std::formatter for cuswtom times
template <>
struct std::formatter<TextClusterGroup>: formatter<std::string>
{
    template <typename FormatContext>
    auto format(TextClusterGroup const& group, FormatContext& ctx) const
    {
        return formatter<std::string>::format(
            std::format("TextClusterGroup {{ codepoints: \"{}\", @{}, clusters={}, style: {}, color: {} }}",
                        core::escape(unicode::convert_to<char>(std::u32string_view(group.codepoints))),
                        group.initialPenPosition,
                        group.clusters | std::views::transform([](int cluster) {
                            return std::to_string(cluster);
                        }) | core::views::joinWith(", "),
                        group.style,
                        group.color,
                        group.flags),
            ctx);
    }
};

template <>
struct std::formatter<BoxDrawingCell>: formatter<std::string>
{
    template <typename FormatContext>
    auto format(BoxDrawingCell const& cell, FormatContext& ctx) const
    {
        return formatter<std::string>::format(
            std::format("BoxDrawingCell {{ position: {}, codepoint: U+{:04X}, color: {} }}",
                        cell.position,
                        (unsigned) cell.codepoint,
                        cell.foregroundColor),
            ctx);
    }
};

template <>
struct std::formatter<Event>: formatter<std::string>
{
    template <typename FormatContext>
    auto format(Event const& event, FormatContext& ctx) const
    {
        if (std::holds_alternative<TextClusterGroup>(event))
            return formatter<std::string>::format(std::format("{}", std::get<TextClusterGroup>(event)), ctx);
        else
            return formatter<std::string>::format(std::format("{}", std::get<BoxDrawingCell>(event)), ctx);
    }
};
// }}}

// {{{ EventRecorder
namespace
{
struct EventRecorder final: public TextClusterGrouper::Events
{
    std::vector<Event> events;
    std::vector<std::vector<int>> cellWidths; ///< Per text group, the cell widths it reported.

    void renderTextGroup(std::u32string_view codepoints,
                         gsl::span<unsigned> clusters,
                         std::span<uint8_t const> widths,
                         vtbackend::CellLocation initialPenPosition,
                         TextStyle style,
                         vtbackend::RGBColor color,
                         vtbackend::LineFlags flags,
                         vtbackend::GlyphSizing const& sizing) override
    {
        (void) sizing;
        cellWidths.emplace_back(widths.begin(), widths.end());
        events.emplace_back(TextClusterGroup {
            .codepoints = std::u32string(codepoints),
            .clusters = toVector<int>(clusters),
            .initialPenPosition = initialPenPosition,
            .color = color,
            .style = style,
            .flags = flags,
        });
    }

    bool renderBoxDrawingCell(vtbackend::CellLocation position,
                              char32_t codepoint,
                              vtbackend::RGBColor foregroundColor,
                              vtbackend::LineFlags flags) override
    {
        events.emplace_back(BoxDrawingCell {
            .position = position,
            .codepoint = codepoint,
            .foregroundColor = foregroundColor,
            .flags = flags,
        });
        return true;
    }
};
} // namespace
// }}}

// {{{ ostream <<
namespace std
{
static ostream& operator<<(std::ostream& os, u32string_view text)
{
    return os << '"' << core::escape(unicode::convert_to<char>(text)) << '"';
}

static ostream& operator<<(std::ostream& os, TextClusterGroup const& group)
{
    return os << std::format("{}", group);
}
} // namespace std
// }}}

TEST_CASE("TextClusterGrouper.forceGroupStart: closes the group that is still open")
{
    // What TextRenderer does for the first cell of scaled text (OSC 66) that follows ordinary text.
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper { recorder };
    auto constexpr Color = 0x102030_rgb;
    auto const cellAt = [](int column) {
        return CellLocation { .line = LineOffset(0), .column = ColumnOffset(column) };
    };

    grouper.beginFrame();
    grouper.renderCell(cellAt(0), U"a", 1, Color, TextStyle::Regular, {});
    grouper.forceGroupStart();
    grouper.renderCell(cellAt(1), U"H", 1, Color, TextStyle::Regular, {});
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);
    auto const& before = std::get<TextClusterGroup>(recorder.events[0]);
    auto const& after = std::get<TextClusterGroup>(recorder.events[1]);
    CHECK(before.codepoints == U"a");
    CHECK(before.initialPenPosition == cellAt(0));
    CHECK(after.codepoints == U"H");
    CHECK(after.initialPenPosition == cellAt(1));
}

TEST_CASE("TextClusterGrouper.renderLine")
{
    // Here, we want to make sure that the text grouping does not
    // include the whitespaces, also if it's more than a single whitespace,
    // All the other callback parameters must have been passed correctly.

    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(
        U"Hello, World!", LineOffset(0), RGBColor { 0xF0, 0x80, 0x40 }, TextStyle::Regular, LineFlag::None);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);

    REQUIRE(std::holds_alternative<TextClusterGroup>(recorder.events[0]));
    auto const& clusterGroup = std::get<TextClusterGroup>(recorder.events[0]);
    CHECK(clusterGroup.codepoints == U"Hello,"sv); // FIXME should not contain space
    CHECK(clusterGroup.clusters == std::vector { 0, 1, 2, 3, 4, 5 });
    CHECK(clusterGroup.initialPenPosition == CellLocation {});
    CHECK(clusterGroup.style == TextStyle::Regular);
    CHECK(clusterGroup.color == RGBColor { 0xF0, 0x80, 0x40 });

    REQUIRE(std::holds_alternative<TextClusterGroup>(recorder.events[1]));
    auto const& clusterGroup2 = std::get<TextClusterGroup>(recorder.events[1]);
    CHECK(clusterGroup2.codepoints == U"World!"sv);
    CHECK(clusterGroup2.clusters == std::vector { 0, 1, 2, 3, 4, 5 });
    CHECK(clusterGroup2.initialPenPosition == CellLocation { LineOffset(0), ColumnOffset(7) });
    CHECK(clusterGroup2.style == TextStyle::Regular);
    CHECK(clusterGroup2.color == RGBColor { 0xF0, 0x80, 0x40 });
}

TEST_CASE("TextClusterGrouper routes unassigned legacy computing codepoints to font shaping",
          "[legacy-computing]")
{
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(
        U"\U0001CCFD", LineOffset(0), RGBColor { 0xF0, 0x80, 0x40 }, TextStyle::Regular, LineFlag::None);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 1);
    REQUIRE(std::holds_alternative<TextClusterGroup>(recorder.events.front()));
    CHECK(std::get<TextClusterGroup>(recorder.events.front()).codepoints == U"\U0001CCFD");
}

TEST_CASE("TextClusterGrouper.renderLine.DoubleWhitespace")
{
    // Here, we want to make sure that the text grouping does not
    // include the whitespaces, also if it's more than a single whitespace,
    // and that the initial pen position is advanced accordingly.

    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(
        U"Hello,  World!", LineOffset(0), RGBColor { 0xF0, 0x80, 0x40 }, TextStyle::Regular, LineFlag::None);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);

    REQUIRE(std::holds_alternative<TextClusterGroup>(recorder.events[0]));
    auto const& clusterGroup = std::get<TextClusterGroup>(recorder.events[0]);
    CHECK(clusterGroup.codepoints == U"Hello,"sv); // FIXME should not contain space
    CHECK(clusterGroup.clusters == std::vector { 0, 1, 2, 3, 4, 5 });
    CHECK(clusterGroup.initialPenPosition == CellLocation {});
    CHECK(clusterGroup.style == TextStyle::Regular);
    CHECK(clusterGroup.color == RGBColor { 0xF0, 0x80, 0x40 });

    REQUIRE(std::holds_alternative<TextClusterGroup>(recorder.events[1]));
    auto const& clusterGroup2 = std::get<TextClusterGroup>(recorder.events[1]);
    CHECK(clusterGroup2.codepoints == U"World!"sv);
    CHECK(clusterGroup2.clusters == std::vector { 0, 1, 2, 3, 4, 5 });
    CHECK(clusterGroup2.initialPenPosition == CellLocation { LineOffset(0), ColumnOffset(8) });
    CHECK(clusterGroup2.style == TextStyle::Regular);
    CHECK(clusterGroup2.color == RGBColor { 0xF0, 0x80, 0x40 });
}

TEST_CASE("TextClusterGrouper.a_wide_character_ends_its_group")
{
    // The renderer draws each glyph at its group's pen position plus cluster x cell width (RunPen), which
    // holds only while every cell of a group is exactly one column. A wide character's continuation cell
    // is what guarantees it: it is empty, and an empty cell ends the group, so the next group starts on
    // the column after the wide character with its clusters counted from zero again.
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(U"A\U0001F600B", LineOffset(0), 0x102030_rgb, TextStyle::Regular, LineFlag::None);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);

    auto const& wide = std::get<TextClusterGroup>(recorder.events[0]);
    CHECK(wide.codepoints == U"A\U0001F600"sv);
    CHECK(wide.clusters == std::vector { 0, 1 });
    CHECK(wide.initialPenPosition == CellLocation {});

    auto const& after = std::get<TextClusterGroup>(recorder.events[1]);
    CHECK(after.codepoints == U"B"sv);
    CHECK(after.clusters == std::vector { 0 });
    CHECK(after.initialPenPosition == CellLocation { LineOffset(0), ColumnOffset(3) });
}

TEST_CASE("TextClusterGrouper.clusters_count_columns_not_cells")
{
    // RenderBuffer's layoutRenderText (the sticky header's evicted command, fold labels, gutter chips)
    // writes a wide character as ONE cell two columns wide, with no empty continuation cell after it, so
    // nothing ends the group there. The renderer draws each glyph at its cluster's column, so a cluster
    // must name the column a cell starts at -- not how many cells came before it -- or every glyph after
    // a wide character is drawn a column too far left, over the wide character's right half.
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.forceGroupStart();
    auto const write = [&](int column, char32_t codepoint) {
        grouper.renderCell(CellLocation { LineOffset(0), ColumnOffset(column) },
                           std::u32string_view(&codepoint, 1),
                           1,
                           0x102030_rgb,
                           TextStyle::Regular,
                           LineFlag::None);
    };
    write(0, U'A');
    write(1, U'文'); // two columns wide
    write(3, U'档'); // two columns wide
    write(5, U'B');
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 1);
    auto const& group = std::get<TextClusterGroup>(recorder.events[0]);
    CHECK(group.clusters == std::vector { 0, 1, 3, 5 });
    CHECK(group.initialPenPosition == CellLocation {});
}

TEST_CASE("TextClusterGrouper.renderLine.DoubleWidth")
{
    // A double-width line's cells are display columns, two per character, exactly as
    // RenderBufferBuilder::displayColumn lays out the cells of a line that is not trivial -- so a group
    // starts, and a cluster counts, in the same unit whichever way the line arrives.
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.renderLine(U"AB CD", LineOffset(0), 0x102030_rgb, TextStyle::Regular, LineFlag::DoubleWidth);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);

    auto const& first = std::get<TextClusterGroup>(recorder.events[0]);
    CHECK(first.clusters == std::vector { 0, 2 });
    CHECK(first.initialPenPosition == CellLocation {});

    auto const& second = std::get<TextClusterGroup>(recorder.events[1]);
    CHECK(second.clusters == std::vector { 0, 2 });
    CHECK(second.initialPenPosition == CellLocation { LineOffset(0), ColumnOffset(6) });
}

TEST_CASE("TextClusterGrouper.a_group_starts_where_its_first_cell_is")
{
    // RenderBuffer's layoutRenderText (the sticky header's evicted command, fold labels, gutter chips)
    // writes a wide character as ONE cell two columns wide, with no empty continuation cell after it.
    // A color change right after it starts a new group, which must start where its first cell is: two
    // columns past the wide character's own, not one.
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    grouper.beginFrame();
    grouper.forceGroupStart();
    auto const write = [&](int column, char32_t codepoint, RGBColor color) {
        grouper.renderCell(CellLocation { LineOffset(0), ColumnOffset(column) },
                           std::u32string_view(&codepoint, 1),
                           1,
                           color,
                           TextStyle::Regular,
                           LineFlag::None);
    };
    write(0, U'A', 0x102030_rgb);
    write(1, U'文', 0x102030_rgb); // two columns wide
    write(3, U'B', 0x405060_rgb);
    grouper.endFrame();

    REQUIRE(recorder.events.size() == 2);
    CHECK(std::get<TextClusterGroup>(recorder.events[1]).initialPenPosition
          == CellLocation { LineOffset(0), ColumnOffset(3) });
}

TEST_CASE("TextClusterGrouper.SplitAtColorChange")
{
    auto recorder = EventRecorder {};
    auto grouper = TextClusterGrouper(recorder);

    FrameWriter(grouper)
        .write(U"template", 0x102030_rgb, TextStyle::Bold, LineFlag::None)
        .write(U"...", 0x405060_rgb, TextStyle::Bold, LineFlag::None);

    REQUIRE(recorder.events.size() == 2);

    CHECK(std::get<TextClusterGroup>(recorder.events[0])
          == TextClusterGroup {
              .codepoints = U"template",
              .clusters = { 0, 1, 2, 3, 4, 5, 6, 7 },
              .initialPenPosition = {},
              .color = 0x102030_rgb,
              .style = TextStyle::Bold,
              .flags = vtbackend::LineFlag::None,
          });
    CHECK(std::get<TextClusterGroup>(recorder.events[1])
          == TextClusterGroup {
              .codepoints = U"...",
              .clusters = { 0, 1, 2 },
              .initialPenPosition = CellLocation { LineOffset(0), ColumnOffset(8) },
              .color = 0x405060_rgb,
              .style = TextStyle::Bold,
              .flags = vtbackend::LineFlag::None,
          });
}

TEST_CASE("TextClusterGrouper.reports_each_cells_width")
{
    // The renderer fits an emoji sequence the font could only draw in pieces into the cells the grid gave
    // it, so it must learn how wide each cell is -- in display columns, the unit clusters count in.
    auto const run = [](LineFlags flags) {
        auto recorder = EventRecorder {};
        auto grouper = TextClusterGrouper(recorder);
        auto const scale = flags.test(LineFlag::DoubleWidth) ? 2 : 1;
        grouper.beginFrame();
        grouper.renderCell(CellLocation { LineOffset(0), ColumnOffset(0) },
                           U"\U0001F9D1\U0001F3FD"sv,
                           2,
                           0x102030_rgb,
                           TextStyle::Regular,
                           flags);
        grouper.renderCell(CellLocation { LineOffset(0), ColumnOffset(2 * scale) },
                           U"a"sv,
                           1,
                           0x102030_rgb,
                           TextStyle::Regular,
                           flags);
        grouper.endFrame();
        REQUIRE(recorder.cellWidths.size() == 1);
        return recorder.cellWidths[0];
    };

    CHECK(run(LineFlag::None) == std::vector { 2, 2, 1 });
    CHECK(run(LineFlag::DoubleWidth) == std::vector { 4, 4, 2 });
}
