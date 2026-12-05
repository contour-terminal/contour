// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/graphics/SixelPiece.hpp>

#include <ranges>

namespace vtbackend
{

SixelCellPixels::SixelCellPixels(std::span<uint8_t> pixmap,
                                 ColumnCount columns,
                                 LineOffset line,
                                 ColumnOffset column,
                                 ImageSize cellSize) noexcept:
    _pixmap { pixmap },
    _rowBytes { unbox<size_t>(columns) * unbox<size_t>(cellSize.width) * 4 },
    _origin { (unbox<size_t>(line) * unbox<size_t>(cellSize.height) * _rowBytes)
              + (unbox<size_t>(column) * unbox<size_t>(cellSize.width) * 4) },
    _cellBytes { unbox<size_t>(cellSize.width) * 4 },
    _cellHeight { unbox<size_t>(cellSize.height) }
{
}

std::span<uint8_t> SixelCellPixels::pixelRow(size_t index) const noexcept
{
    return _pixmap.subspan(_origin + (index * _rowBytes), _cellBytes);
}

CellOpacity SixelCellPixels::opacity() const noexcept
{
    auto const isPainted = [this](size_t row, size_t column) {
        return pixelRow(row)[(column * 4) + 3] != 0;
    };
    auto const first = isPainted(0, 0);
    for (auto const row: std::views::iota(size_t { 0 }, _cellHeight))
        for (auto const column: std::views::iota(size_t { 0 }, _cellBytes / 4))
            if (isPainted(row, column) != first)
                return CellOpacity::Partial;
    return first ? CellOpacity::Opaque : CellOpacity::Transparent;
}

void SixelCellPixels::underlay(std::span<uint8_t const> below, SixelBackground const& covered) const noexcept
{
    for (auto const row: std::views::iota(size_t { 0 }, _cellHeight))
    {
        auto const bytes = pixelRow(row);
        auto const first = covered.coversRow(static_cast<unsigned>(row)) ? size_t { covered.width } : 0;
        for (auto const offset: std::views::iota(std::min(first, _cellBytes / 4), _cellBytes / 4)
                                    | std::views::transform([](size_t column) { return column * 4; }))
            if (bytes[offset + 3] == 0)
                std::ranges::copy(below.subspan((row * _cellBytes) + offset, 4),
                                  bytes.subspan(offset, 4).begin());
    }
}

GridSize SixelPiece::cells(ImageSize cellSize) const noexcept
{
    return GridSize {
        .lines = LineCount::cast_from(unbox<unsigned>(size.height) / unbox<unsigned>(cellSize.height)),
        .columns = ColumnCount::cast_from(unbox<unsigned>(size.width) / unbox<unsigned>(cellSize.width)),
    };
}

SixelCellPixels SixelPiece::cell(LineOffset line, ColumnOffset column, ImageSize cellSize)
{
    return SixelCellPixels { data, cells(cellSize).columns, line, column, cellSize };
}

LineCount sixelLinesToScroll(SixelScrollArea const& area, uint64_t lastBandTop, uint64_t bandHeight) noexcept
{
    auto available = area.available;
    for (auto const band: std::views::iota(uint64_t { 0 }, (lastBandTop / bandHeight) + 1))
    {
        auto const top = (lastBandTop % bandHeight) + (band * bandHeight);
        if (top + bandHeight <= available)
            continue;
        while (available <= top + bandHeight && available < top + area.height)
            available += area.cellHeight;
    }
    return LineCount::cast_from((available - area.available) / area.cellHeight);
}

} // namespace vtbackend
