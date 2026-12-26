// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtbackend/core/Primitives.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

/// What a sixel image is by the time it is placed on the grid, and the decisions placing it takes. Nothing in
/// here knows a screen.

namespace vtbackend
{

/// Whether a sixel image that reaches below its surface scrolls it.
enum class SixelScrolls : uint8_t
{
    No = 0, ///< Sixel display mode (DECSDM): the image is cut off there.
    Yes,    ///< The surface scrolls to make room.
};

/// What a sixel image does about the pixels it does not paint: its P2 parameter.
enum class SixelBackgroundSelect : uint8_t
{
    Keep = 0, ///< They stay as they are (P2 of 1).
    Erase,    ///< They are set to the background (any other P2).
};

/// The part of a sixel image's area its background covers, in pixels from the image's top left.
///
/// Two ranges of rows, of one width: what the background is drawn on to begin with, which need not start at
/// the top, and the rows scrolled in for bands below that. All zero for an image without a background.
struct SixelBackground
{
    unsigned width = 0;     ///< Columns covered, from the left edge on.
    unsigned from = 0;      ///< First row covered.
    unsigned to = 0;        ///< The row after the last one.
    unsigned bandsFrom = 0; ///< First row covered by bands below the surface.
    unsigned bandsTo = 0;   ///< The row after the last one.

    /// @return whether the background covers the row @p y.
    [[nodiscard]] constexpr bool coversRow(unsigned y) const noexcept
    {
        return (from <= y && y < to) || (bandsFrom <= y && y < bandsTo);
    }

    /// @return the row below the lowest one covered.
    [[nodiscard]] constexpr unsigned bottom() const noexcept
    {
        return std::max(from < to ? to : 0, bandsFrom < bandsTo ? bandsTo : 0);
    }

    /// @return the part of this background that lies above the row @p y.
    [[nodiscard]] constexpr SixelBackground above(unsigned y) const noexcept
    {
        return { .width = width,
                 .from = std::min(from, y),
                 .to = std::min(to, y),
                 .bandsFrom = std::min(bandsFrom, y),
                 .bandsTo = std::min(bandsTo, y) };
    }

    /// @return the part of this background a cell covers, in pixels from the cell's top left.
    /// @param column   the cell's column in the image.
    /// @param line     the cell's line in the image.
    /// @param cellSize the size of a cell.
    [[nodiscard]] constexpr SixelBackground within(unsigned column,
                                                   unsigned line,
                                                   ImageSize cellSize) const noexcept
    {
        auto constexpr Inside = [](unsigned value, unsigned index, unsigned extent) {
            return std::clamp(value, index * extent, (index + 1) * extent) - (index * extent);
        };
        auto const cellHeight = unbox<unsigned>(cellSize.height);
        auto const part = SixelBackground { .width = Inside(width, column, unbox<unsigned>(cellSize.width)),
                                            .from = Inside(from, line, cellHeight),
                                            .to = Inside(to, line, cellHeight),
                                            .bandsFrom = Inside(bandsFrom, line, cellHeight),
                                            .bandsTo = Inside(bandsTo, line, cellHeight) };
        if (part.empty())
            return {};
        // Ranges that touch, or one that is empty, have one spelling, so that equal parts compare equal.
        if (part.bandsFrom >= part.bandsTo)
            return { .width = part.width, .from = part.from, .to = part.to };
        if (part.from >= part.to)
            return { .width = part.width, .from = part.bandsFrom, .to = part.bandsTo };
        if (part.bandsFrom <= part.to)
            return { .width = part.width,
                     .from = std::min(part.from, part.bandsFrom),
                     .to = std::max(part.to, part.bandsTo) };
        return part;
    }

    /// @return whether it covers all of a cell, of which it is the part within() gave.
    /// @param cellSize the size of the cell.
    [[nodiscard]] constexpr bool coversCell(ImageSize cellSize) const noexcept
    {
        return width == unbox<unsigned>(cellSize.width) && from == 0
               && to == unbox<unsigned>(cellSize.height);
    }

    /// @return whether it covers nothing.
    [[nodiscard]] constexpr bool empty() const noexcept { return width == 0 || bottom() == 0; }

    [[nodiscard]] constexpr bool operator==(SixelBackground const&) const noexcept = default;
};

/// How much of a cell an image paints.
enum class CellOpacity : uint8_t
{
    Transparent = 0, ///< No pixel is painted.
    Partial,         ///< Some are.
    Opaque,          ///< Every pixel is.
};

/// The pixels of one cell in an RGBA pixmap of whole cells.
class SixelCellPixels
{
  public:
    /// @param pixmap   the pixmap; whole cells.
    /// @param columns  how many cells wide it is.
    /// @param line     the cell's line in it.
    /// @param column   the cell's column in it.
    /// @param cellSize the size of a cell.
    SixelCellPixels(std::span<uint8_t> pixmap,
                    ColumnCount columns,
                    LineOffset line,
                    ColumnOffset column,
                    ImageSize cellSize) noexcept;

    /// @return how much of the cell is painted.
    [[nodiscard]] CellOpacity opacity() const noexcept;

    /// Puts other pixels where this cell is transparent and the background does not cover it.
    /// @param below   the pixels of a cell of the same size, RGBA.
    /// @param covered the part of the background in the cell, as SixelBackground::within() gave it.
    void underlay(std::span<uint8_t const> below, SixelBackground const& covered) const noexcept;

  private:
    /// @return the bytes of one of the cell's pixel rows.
    [[nodiscard]] std::span<uint8_t> pixelRow(size_t index) const noexcept;

    std::span<uint8_t> _pixmap;
    size_t _rowBytes;   ///< Bytes per row of the pixmap.
    size_t _origin;     ///< The byte the cell's first pixel starts at.
    size_t _cellBytes;  ///< Bytes per row of the cell.
    size_t _cellHeight; ///< Rows of the cell.
};

/// What of a sixel image is ready to be placed on the grid.
struct SixelPiece
{
    /// The painted pixels, RGBA. Whole cells, and no more of them than hold a painted pixel.
    std::vector<uint8_t> data;
    ImageSize size;             ///< The size of @c data in pixels.
    SixelBackground background; ///< What the background covers, inside of @c data and outside.
    unsigned lastBandTop = 0;   ///< The row the last band starts on, whether inside the piece or below.
    uint64_t bandHeight = 0;    ///< The height of a band.

    /// @return the cells @c data has pixels for.
    /// @param cellSize the size of a cell the piece was taken with.
    [[nodiscard]] GridSize cells(ImageSize cellSize) const noexcept;

    /// @return the pixels of one of those cells.
    /// @param line     the cell's line in the piece.
    /// @param column   the cell's column in the piece.
    /// @param cellSize the size of a cell the piece was taken with.
    [[nodiscard]] SixelCellPixels cell(LineOffset line, ColumnOffset column, ImageSize cellSize);
};

/// The area a sixel image is drawn on, as far as scrolling it goes. All heights are in pixels.
struct SixelScrollArea
{
    uint64_t available = 0;  ///< From the image's top to the bottom of the area, before scrolling.
    uint64_t height = 0;     ///< Of the whole area.
    uint64_t cellHeight = 0; ///< Of a cell row; not zero.
};

/// How many lines sixel scrolling scrolls to make room for an image's bands.
///
/// A band that does not fit scrolls the page until it fits with a pixel to spare, but never so far that its
/// top leaves the page. One that would end exactly on the bottom edge after scrolling therefore scrolls once
/// more, which takes a band as tall as a cell row. The VT340 manual only says that the page scrolls.
/// hackerb9/vt340test records the extra line as seen on a VT340
/// (https://github.com/hackerb9/vt340test/blob/main/glitches.md).
/// @param area        the area scrolled.
/// @param lastBandTop the row the image's last band starts on, from the image's top.
/// @param bandHeight  the height of its bands; not zero.
[[nodiscard]] LineCount sixelLinesToScroll(SixelScrollArea const& area,
                                           uint64_t lastBandTop,
                                           uint64_t bandHeight) noexcept;

} // namespace vtbackend
