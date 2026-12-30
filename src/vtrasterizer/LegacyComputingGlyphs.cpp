// SPDX-License-Identifier: Apache-2.0
#include <vtrasterizer/LegacyComputingGlyphs.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

namespace vtrasterizer
{

namespace
{
    using vtbackend::ImageSize;

    // {{{ canvas

    /// A point; in unit coordinates (0..1, y down) before a Frame maps it, in pixels after.
    struct Vec
    {
        double x = 0.0;
        double y = 0.0;
    };

    /// Whether a shape adds coverage or cuts it away.
    enum class Ink : uint8_t
    {
        Paint = 0,
        Erase,
    };

    /// Which part of the cell a drawing's unit square is placed on.
    enum class Fit : uint8_t
    {
        /// The whole cell, stretched: for mosaics, lines and arcs that join their neighbours.
        Cell = 0,
        /// The centred square of side min(width, height): for pictures that keep their shape.
        Square,
        /// The centred box a capital letter occupies: for letters and digits.
        Letter,
        /// A picture spanning several cells, scaled alike on both axes so it keeps its shape
        /// whatever the cell's shape, and centred on the cells it spans; see pictureFrame().
        Picture,
    };

    /// Mirroring applied to a drawing before it is turned.
    enum class Mirror : uint8_t
    {
        None = 0,
        Horizontal,
    };

    /// How a drawing designed in one orientation is reused for the others.
    struct Orientation
    {
        unsigned quarterTurns = 0; ///< Clockwise quarter turns, applied after the mirror.
        Mirror mirror = Mirror::None;
    };

    /// Maps a drawing's unit square onto the pixels of a cell.
    class Frame
    {
      public:
        Frame(ImageSize size, Fit fit, Orientation orientation = {}):
            _origin { originOf(size, fit) },
            _width { extentOf(size, fit).x },
            _height { extentOf(size, fit).y },
            _orientation { orientation }
        {
        }

        /// Places the unit square on the given pixel box, which may reach beyond the tile.
        Frame(Vec origin, Vec extent, Orientation orientation = {}):
            _origin { origin }, _width { extent.x }, _height { extent.y }, _orientation { orientation }
        {
        }

        /// Maps a unit point to pixels.
        [[nodiscard]] Vec operator()(double x, double y) const noexcept
        {
            auto const p = oriented(Vec { .x = x, .y = y });
            return Vec { .x = _origin.x + (p.x * _width), .y = _origin.y + (p.y * _height) };
        }

        /// Maps unit radii to pixel radii, swapping them for an odd number of quarter turns.
        [[nodiscard]] Vec radii(double rx, double ry) const noexcept
        {
            if (_orientation.quarterTurns % 2 != 0)
                std::swap(rx, ry);
            return Vec { .x = rx * _width, .y = ry * _height };
        }

        /// Maps a direction in degrees (0 = right, 90 = down) the way the points are mapped.
        [[nodiscard]] double angle(double degrees) const noexcept
        {
            if (_orientation.mirror == Mirror::Horizontal)
                degrees = 180.0 - degrees;
            return degrees + (90.0 * _orientation.quarterTurns);
        }

      private:
        static Vec originOf(ImageSize size, Fit fit) noexcept
        {
            auto const extent = extentOf(size, fit);
            return Vec { .x = (unbox<double>(size.width) - extent.x) / 2,
                         .y = (unbox<double>(size.height) - extent.y) / 2 };
        }

        static Vec extentOf(ImageSize size, Fit fit) noexcept
        {
            auto const width = unbox<double>(size.width);
            auto const height = unbox<double>(size.height);
            switch (fit)
            {
                case Fit::Cell:
                case Fit::Picture: return Vec { .x = width, .y = height };
                case Fit::Letter: return Vec { .x = 0.7 * width, .y = 0.56 * height };
                case Fit::Square: break;
            }
            auto const side = std::min(width, height);
            return Vec { .x = side, .y = side };
        }

        [[nodiscard]] Vec oriented(Vec p) const noexcept
        {
            if (_orientation.mirror == Mirror::Horizontal)
                p.x = 1.0 - p.x;
            for ([[maybe_unused]] auto const turn: std::views::iota(0u, _orientation.quarterTurns % 4))
                p = Vec { .x = 1.0 - p.y, .y = p.x };
            return p;
        }

        Vec _origin;
        double _width;
        double _height;
        Orientation _orientation;
    };

    /// One region of a shape: a polygon, or an ellipse when the polygon is empty.
    struct Region
    {
        std::vector<Vec> polygon;
        Vec center;
        Vec radii;
    };

    /// Pixel bounds, half-open, already clipped to the tile.
    struct Bounds
    {
        int left = 0;
        int top = 0;
        int right = 0;
        int bottom = 0;
    };

    /// An anti-aliased single-channel drawing surface: every shape is a predicate over pixel
    /// coordinates, sampled 4×4 times per pixel. Shapes paint and erase samples, and take()
    /// averages them, so shapes that meet inside a pixel cover it as their union does.
    class Canvas
    {
      public:
        Canvas(ImageSize size, int lineThickness):
            _size { size },
            _width { unbox<int>(size.width) },
            _height { unbox<int>(size.height) },
            _stroke { static_cast<double>(std::max(1, lineThickness)) },
            _samples(size.area() * static_cast<size_t>(Samples * Samples), 0x00)
        {
        }

        [[nodiscard]] ImageSize size() const noexcept { return _size; }

        /// The light line width in pixels.
        [[nodiscard]] double stroke() const noexcept { return _stroke; }

        [[nodiscard]] Frame frame(Fit fit, Orientation orientation = {}) const noexcept
        {
            return Frame { _size, fit, orientation };
        }

        /// A capsule from a to b, in pixels.
        void line(Vec a, Vec b, double width, Ink ink = Ink::Paint)
        {
            auto const radius = width / 2;
            auto const dx = b.x - a.x;
            auto const dy = b.y - a.y;
            auto const lengthSquared = (dx * dx) + (dy * dy);
            cover(boundsOf(std::min(a.x, b.x) - radius,
                           std::min(a.y, b.y) - radius,
                           std::max(a.x, b.x) + radius,
                           std::max(a.y, b.y) + radius),
                  ink,
                  [=](double x, double y) {
                      auto const t =
                          lengthSquared == 0.0
                              ? 0.0
                              : std::clamp((((x - a.x) * dx) + ((y - a.y) * dy)) / lengthSquared, 0.0, 1.0);
                      auto const ex = x - (a.x + (t * dx));
                      auto const ey = y - (a.y + (t * dy));
                      return (ex * ex) + (ey * ey) <= radius * radius;
                  });
        }

        /// Consecutive capsules through the given pixel points.
        void polyline(std::span<Vec const> points, double width, Ink ink = Ink::Paint)
        {
            for (auto const index: std::views::iota(size_t { 1 }, points.size()))
                line(points[index - 1], points[index], width, ink);
        }

        /// A filled polygon (even-odd rule), in pixels.
        void polygon(std::span<Vec const> points, Ink ink = Ink::Paint)
        {
            auto left = points.front().x;
            auto top = points.front().y;
            auto right = left;
            auto bottom = top;
            for (auto const& p: points)
            {
                left = std::min(left, p.x);
                top = std::min(top, p.y);
                right = std::max(right, p.x);
                bottom = std::max(bottom, p.y);
            }
            cover(boundsOf(left, top, right, bottom), ink, [points](double x, double y) {
                return encloses(points, x, y);
            });
        }

        /// Filled regions under the even-odd rule, so a region inside another cuts a hole, in pixels.
        void regions(std::span<Region const> shapes, Ink ink = Ink::Paint)
        {
            auto bounds = Bounds { .left = _width, .top = _height, .right = 0, .bottom = 0 };
            auto const grow = [&](Bounds const& more) {
                bounds = Bounds { .left = std::min(bounds.left, more.left),
                                  .top = std::min(bounds.top, more.top),
                                  .right = std::max(bounds.right, more.right),
                                  .bottom = std::max(bounds.bottom, more.bottom) };
            };
            for (auto const& shape: shapes)
            {
                if (shape.polygon.empty())
                    grow(boundsAround(shape.center, shape.radii, 0.0));
                for (auto const& p: shape.polygon)
                    grow(boundsOf(p.x, p.y, p.x, p.y));
            }
            cover(bounds, ink, [shapes](double x, double y) {
                auto inside = false;
                for (auto const& shape: shapes)
                    if (shape.polygon.empty() ? ellipseValue(shape.center, shape.radii, x, y) <= 1.0
                                              : encloses(shape.polygon, x, y))
                        inside = !inside;
                return inside;
            });
        }

        /// A filled ellipse, in pixels.
        void ellipse(Vec center, Vec radii, Ink ink = Ink::Paint)
        {
            cover(boundsAround(center, radii, 0.0), ink, [=](double x, double y) {
                return ellipseValue(center, radii, x, y) <= 1.0;
            });
        }

        /// A filled sector of an ellipse, centred on a direction, in pixels and degrees.
        void pie(Vec center, Vec radii, double direction, double halfSweep, Ink ink = Ink::Paint)
        {
            cover(boundsAround(center, radii, 0.0), ink, [=](double x, double y) {
                return ellipseValue(center, radii, x, y) <= 1.0
                       && withinSweep(center, direction, halfSweep, x, y);
            });
        }

        /// A stroked part of an ellipse whose centre line has the given radii, in pixels and degrees.
        void arc(
            Vec center, Vec radii, double direction, double halfSweep, double width, Ink ink = Ink::Paint)
        {
            cover(boundsAround(center, radii, width), ink, [=](double x, double y) {
                return distanceToEllipse(center, radii, x, y) <= width / 2
                       && withinSweep(center, direction, halfSweep, x, y);
            });
        }

        /// A crisp rectangle snapped to whole pixels the way BoxDrawingRenderer snaps blocks.
        void block(Vec from, Vec to, Ink ink = Ink::Paint)
        {
            auto const bounds =
                Bounds { .left = std::max(0, static_cast<int>(std::min(from.x, to.x))),
                         .top = std::max(0, static_cast<int>(std::min(from.y, to.y))),
                         .right = std::min(_width, static_cast<int>(std::max(from.x, to.x))),
                         .bottom = std::min(_height, static_cast<int>(std::max(from.y, to.y))) };
            for (auto const y: std::views::iota(bounds.top, std::max(bounds.top, bounds.bottom)))
                for (auto const x: std::views::iota(bounds.left, std::max(bounds.left, bounds.right)))
                    for (auto const sy: std::views::iota(0, Samples))
                        for (auto const sx: std::views::iota(0, Samples))
                            mark((x * Samples) + sx, (y * Samples) + sy, ink);
        }

        /// Coverage wherever the predicate over unit-cell coordinates holds.
        template <typename Inside>
        void where(Inside const& inside, Ink ink = Ink::Paint)
        {
            auto const width = static_cast<double>(_width);
            auto const height = static_cast<double>(_height);
            cover(Bounds { .left = 0, .top = 0, .right = _width, .bottom = _height },
                  ink,
                  [&](double x, double y) { return inside(x / width, y / height); });
        }

        /// The drawing as coverage per pixel, the top row last as the atlas stores it.
        [[nodiscard]] atlas::Buffer take() const
        {
            auto buffer = atlas::Buffer(_size.area(), 0x00);
            for (auto const y: std::views::iota(0, _height))
                for (auto const x: std::views::iota(0, _width))
                {
                    auto hits = 0;
                    for (auto const sy: std::views::iota(0, Samples))
                        for (auto const sx: std::views::iota(0, Samples))
                            hits += _samples[sampleIndex((x * Samples) + sx, (y * Samples) + sy)];
                    buffer[(static_cast<size_t>(_height - 1 - y) * static_cast<size_t>(_width))
                           + static_cast<size_t>(x)] =
                        static_cast<uint8_t>((hits * 0xFF) / (Samples * Samples));
                }
            return buffer;
        }

      private:
        static constexpr auto Samples = 4;

        /// Whether a point lies inside a polygon, by the even-odd rule.
        static bool encloses(std::span<Vec const> points, double x, double y) noexcept
        {
            auto inside = false;
            auto previous = points.back();
            for (auto const& current: points)
            {
                if ((current.y > y) != (previous.y > y)
                    && x < previous.x
                               + (((current.x - previous.x) * (y - previous.y)) / (current.y - previous.y)))
                    inside = !inside;
                previous = current;
            }
            return inside;
        }

        static double ellipseValue(Vec center, Vec radii, double x, double y) noexcept
        {
            auto const u = (x - center.x) / radii.x;
            auto const v = (y - center.y) / radii.y;
            return (u * u) + (v * v);
        }

        /// The distance to the ellipse outline, first-order (value over gradient).
        static double distanceToEllipse(Vec center, Vec radii, double x, double y) noexcept
        {
            auto const dx = x - center.x;
            auto const dy = y - center.y;
            auto const s = std::sqrt(ellipseValue(center, radii, x, y));
            auto const gx = dx / (radii.x * radii.x);
            auto const gy = dy / (radii.y * radii.y);
            auto const gradient = std::sqrt((gx * gx) + (gy * gy));
            if (s == 0.0 || gradient == 0.0)
                return std::min(radii.x, radii.y);
            return std::abs(s - 1.0) / (gradient / s);
        }

        static bool withinSweep(Vec center, double direction, double halfSweep, double x, double y) noexcept
        {
            auto const angle = std::atan2(y - center.y, x - center.x) * 180.0 / std::numbers::pi;
            auto const delta = std::remainder(angle - direction, 360.0);
            return std::abs(delta) <= halfSweep;
        }

        [[nodiscard]] Bounds boundsOf(double left, double top, double right, double bottom) const noexcept
        {
            return Bounds { .left = std::clamp(static_cast<int>(std::floor(left)) - 1, 0, _width),
                            .top = std::clamp(static_cast<int>(std::floor(top)) - 1, 0, _height),
                            .right = std::clamp(static_cast<int>(std::ceil(right)) + 1, 0, _width),
                            .bottom = std::clamp(static_cast<int>(std::ceil(bottom)) + 1, 0, _height) };
        }

        [[nodiscard]] Bounds boundsAround(Vec center, Vec radii, double width) const noexcept
        {
            return boundsOf(center.x - radii.x - width,
                            center.y - radii.y - width,
                            center.x + radii.x + width,
                            center.y + radii.y + width);
        }

        template <typename Inside>
        void cover(Bounds bounds, Ink ink, Inside const& inside)
        {
            for (auto const y: std::views::iota(bounds.top, std::max(bounds.top, bounds.bottom)))
                for (auto const x: std::views::iota(bounds.left, std::max(bounds.left, bounds.right)))
                    for (auto const sy: std::views::iota(0, Samples))
                        for (auto const sx: std::views::iota(0, Samples))
                            if (inside(x + ((sx + 0.5) / Samples), y + ((sy + 0.5) / Samples)))
                                mark((x * Samples) + sx, (y * Samples) + sy, ink);
        }

        [[nodiscard]] size_t sampleIndex(int sampleX, int sampleY) const noexcept
        {
            return (static_cast<size_t>(sampleY) * static_cast<size_t>(_width * Samples))
                   + static_cast<size_t>(sampleX);
        }

        void mark(int sampleX, int sampleY, Ink ink)
        {
            _samples[sampleIndex(sampleX, sampleY)] = ink == Ink::Paint ? 1 : 0;
        }

        ImageSize _size;
        int _width;
        int _height;
        double _stroke;
        std::vector<uint8_t> _samples; ///< One per sample, row by row from the top: 1 painted, 0 not.
    };

    /// Maps unit points through a frame.
    template <size_t N>
    [[nodiscard]] std::array<Vec, N> mapped(Frame const& frame, std::array<Vec, N> const& points)
    {
        auto result = std::array<Vec, N> {};
        for (auto const index: std::views::iota(size_t { 0 }, N))
            result[index] = frame(points[index].x, points[index].y);
        return result;
    }

    /// A unit-space rectangle as a polygon, so that it turns and mirrors with its frame.
    void rectangle(Canvas& canvas, Frame const& frame, Vec from, Vec to, Ink ink = Ink::Paint)
    {
        auto const corners = mapped(
            frame, std::array { from, Vec { .x = to.x, .y = from.y }, to, Vec { .x = from.x, .y = to.y } });
        canvas.polygon(corners, ink);
    }

    /// A unit-space rectangle snapped to whole pixels.
    void block(Canvas& canvas, Frame const& frame, Vec from, Vec to, Ink ink = Ink::Paint)
    {
        canvas.block(frame(from.x, from.y), frame(to.x, to.y), ink);
    }

    /// A line in unit cell space that is pulled inside the cell when it runs along an edge,
    /// so a line on the cell border keeps its full width.
    void edgeLine(Canvas& canvas, Vec a, Vec b)
    {
        auto const size = canvas.size();
        auto const halfX = canvas.stroke() / 2 / unbox<double>(size.width);
        auto const halfY = canvas.stroke() / 2 / unbox<double>(size.height);
        auto const inset = [](double& first, double& second, double half) {
            if (first != second)
                return;
            if (first <= 0.0)
                first = second = half;
            else if (first >= 1.0)
                first = second = 1.0 - half;
        };
        inset(a.x, b.x, halfX);
        inset(a.y, b.y, halfY);
        auto const frame = canvas.frame(Fit::Cell);
        canvas.line(frame(a.x, a.y), frame(b.x, b.y), canvas.stroke());
    }

    // }}}
    // {{{ lines and mosaics

    /// A box-drawing path of up to three points in the unit cell.
    struct LinePath
    {
        char32_t codepoint = 0;
        std::array<Vec, 3> points {};
        size_t count = 0;
    };

    // clang-format off
    constexpr auto LinePaths = std::array {
        LinePath { 0x1FBD0, { Vec { 1, .5 }, Vec { 0, 1 } }, 2 },  // diagonal middle right to lower left
        LinePath { 0x1FBD1, { Vec { 1, 0 }, Vec { 0, .5 } }, 2 },  // diagonal upper right to middle left
        LinePath { 0x1FBD2, { Vec { 0, 0 }, Vec { 1, .5 } }, 2 },  // diagonal upper left to middle right
        LinePath { 0x1FBD3, { Vec { 0, .5 }, Vec { 1, 1 } }, 2 },  // diagonal middle left to lower right
        LinePath { 0x1FBD4, { Vec { 0, 0 }, Vec { .5, 1 } }, 2 },  // diagonal upper left to lower centre
        LinePath { 0x1FBD5, { Vec { .5, 0 }, Vec { 1, 1 } }, 2 },  // diagonal upper centre to lower right
        LinePath { 0x1FBD6, { Vec { 1, 0 }, Vec { .5, 1 } }, 2 },  // diagonal upper right to lower centre
        LinePath { 0x1FBD7, { Vec { .5, 0 }, Vec { 0, 1 } }, 2 },  // diagonal upper centre to lower left
        LinePath { 0x1FBD8, { Vec { 0, 0 }, Vec { .5, .5 }, Vec { 1, 0 } }, 3 },
        LinePath { 0x1FBD9, { Vec { 1, 0 }, Vec { .5, .5 }, Vec { 1, 1 } }, 3 },
        LinePath { 0x1FBDA, { Vec { 0, 1 }, Vec { .5, .5 }, Vec { 1, 1 } }, 3 },
        LinePath { 0x1FBDB, { Vec { 0, 0 }, Vec { .5, .5 }, Vec { 0, 1 } }, 3 },
        LinePath { 0x1FBDC, { Vec { 0, 0 }, Vec { .5, 1 }, Vec { 1, 0 } }, 3 },
        LinePath { 0x1FBDD, { Vec { 1, 0 }, Vec { 0, .5 }, Vec { 1, 1 } }, 3 },
        LinePath { 0x1FBDE, { Vec { 0, 1 }, Vec { .5, 0 }, Vec { 1, 1 } }, 3 },
        LinePath { 0x1FBDF, { Vec { 0, 0 }, Vec { 1, .5 }, Vec { 0, 1 } }, 3 },
        LinePath { 0x1CC1B, { Vec { 0, .5 }, Vec { 1, .5 }, Vec { 1, 0 } }, 3 },  // horizontal and upper right
        LinePath { 0x1CC1C, { Vec { 0, .5 }, Vec { 1, .5 }, Vec { 1, 1 } }, 3 },  // horizontal and lower right
        LinePath { 0x1CC1D, { Vec { 1, 0 }, Vec { 0, 0 }, Vec { 0, .5 } }, 3 },   // top and upper left
        LinePath { 0x1CC1E, { Vec { 1, 1 }, Vec { 0, 1 }, Vec { 0, .5 } }, 3 },   // bottom and lower left
        LinePath { 0x1CC1F, { Vec { 0, .75 }, Vec { .75, 0 } }, 2 },              // double diagonal, upper right
        LinePath { 0x1CC1F, { Vec { .25, 1 }, Vec { 1, .25 } }, 2 },              //   to lower left
        LinePath { 0x1CC20, { Vec { .25, 0 }, Vec { 1, .75 } }, 2 },              // double diagonal, upper left
        LinePath { 0x1CC20, { Vec { 0, .25 }, Vec { .75, 1 } }, 2 },              //   to lower right
        LinePath { 0x1CE16, { Vec { .5, 1 }, Vec { .5, 0 }, Vec { 1, 0 } }, 3 },  // vertical and top right
        LinePath { 0x1CE17, { Vec { .5, 0 }, Vec { .5, 1 }, Vec { 1, 1 } }, 3 },  // vertical and bottom right
        LinePath { 0x1CE18, { Vec { .5, 1 }, Vec { .5, 0 }, Vec { 0, 0 } }, 3 },  // vertical and top left
        LinePath { 0x1CE19, { Vec { .5, 0 }, Vec { .5, 1 }, Vec { 0, 1 } }, 3 },  // vertical and bottom left
    };
    // clang-format on

    void paintLines(Canvas& canvas, char32_t codepoint)
    {
        for (auto const& path: LinePaths)
            if (path.codepoint == codepoint)
                for (auto const index: std::views::iota(size_t { 1 }, path.count))
                    edgeLine(canvas, path.points[index - 1], path.points[index]);
    }

    /// A solid block given in the unit cell.
    struct BlockRect
    {
        char32_t codepoint = 0;
        Vec from;
        Vec to;
    };

    // clang-format off
    constexpr auto BlockRects = std::array {
        BlockRect { 0x1FBCE, { 0, 0 }, { 2 / 3.0, 1 } },     // left two thirds
        BlockRect { 0x1FBCF, { 0, 0 }, { 1 / 3.0, 1 } },     // left one third
        BlockRect { 0x1FBE4, { .25, 0 }, { .75, .5 } },      // upper centre one quarter
        BlockRect { 0x1FBE5, { .25, .5 }, { .75, 1 } },      // lower centre one quarter
        BlockRect { 0x1FBE6, { 0, .25 }, { .5, .75 } },      // middle left one quarter
        BlockRect { 0x1FBE7, { .5, .25 }, { 1, .75 } },      // middle right one quarter
        BlockRect { 0x1CEA0, { .5, .75 }, { 1, 1 } },        // right half lower one quarter
        BlockRect { 0x1CEA1, { .25, .75 }, { 1, 1 } },       // right three quarters lower one quarter
        BlockRect { 0x1CEA2, { 0, .75 }, { .75, 1 } },       // left three quarters lower one quarter
        BlockRect { 0x1CEA3, { 0, .75 }, { .5, 1 } },        // left half lower one quarter
        BlockRect { 0x1CEA4, { 0, .5 }, { .25, 1 } },        // lower half left one quarter
        BlockRect { 0x1CEA5, { 0, .25 }, { .25, 1 } },       // lower three quarters left one quarter
        BlockRect { 0x1CEA6, { 0, 0 }, { .25, .75 } },       // upper three quarters left one quarter
        BlockRect { 0x1CEA7, { 0, 0 }, { .25, .5 } },        // upper half left one quarter
        BlockRect { 0x1CEA8, { 0, 0 }, { .5, .25 } },        // left half upper one quarter
        BlockRect { 0x1CEA9, { 0, 0 }, { .75, .25 } },       // left three quarters upper one quarter
        BlockRect { 0x1CEAA, { .25, 0 }, { 1, .25 } },       // right three quarters upper one quarter
        BlockRect { 0x1CEAB, { .5, 0 }, { 1, .25 } },        // right half upper one quarter
        BlockRect { 0x1CEAC, { .75, 0 }, { 1, .5 } },        // upper half right one quarter
        BlockRect { 0x1CEAD, { .75, 0 }, { 1, .75 } },       // upper three quarters right one quarter
        BlockRect { 0x1CEAE, { .75, .25 }, { 1, 1 } },       // lower three quarters right one quarter
        BlockRect { 0x1CEAF, { .75, .5 }, { 1, 1 } },        // lower half right one quarter
    };
    // clang-format on

    void paintBlockRect(Canvas& canvas, char32_t codepoint)
    {
        auto const frame = canvas.frame(Fit::Cell);
        for (auto const& rect: BlockRects)
            if (rect.codepoint == codepoint)
                block(canvas, frame, rect.from, rect.to);
    }

    /// U+1CE90..U+1CE9F: one sixteenth blocks, row-major from the upper left.
    void paintSixteenth(Canvas& canvas, char32_t codepoint)
    {
        auto const index = static_cast<unsigned>(codepoint - 0x1CE90);
        auto const column = index % 4;
        auto const row = index / 4;
        block(canvas,
              canvas.frame(Fit::Cell),
              Vec { .x = column / 4.0, .y = row / 4.0 },
              Vec { .x = (column + 1) / 4.0, .y = (row + 1) / 4.0 });
    }

    /// Lights the sub-blocks of a columns×rows grid named by a row-major mask, each inset by a gap.
    void paintBlockGrid(Canvas& canvas, unsigned mask, Vec grid, Vec gap)
    {
        auto const frame = canvas.frame(Fit::Cell);
        auto const columns = static_cast<unsigned>(grid.x);
        auto const rows = static_cast<unsigned>(grid.y);
        for (auto const position: std::views::iota(0u, columns * rows))
        {
            if ((mask & (1u << position)) == 0)
                continue;
            auto const column = position % columns;
            auto const row = position / columns;
            block(canvas,
                  frame,
                  Vec { .x = (column / grid.x) + gap.x, .y = (row / grid.y) + gap.y },
                  Vec { .x = ((column + 1) / grid.x) - gap.x, .y = ((row + 1) / grid.y) - gap.y });
        }
    }

    /// U+1CC21..U+1CC2F: separated block quadrants; the offset from U+1CC20 is the mask.
    void paintSeparatedQuadrant(Canvas& canvas, char32_t codepoint)
    {
        paintBlockGrid(
            canvas, codepoint - 0x1CC20, Vec { .x = 2, .y = 2 }, Vec { .x = 1 / 32.0, .y = 1 / 32.0 });
    }

    /// U+1CE51..U+1CE8F: separated block sextants; the offset from U+1CE50 is the mask.
    void paintSeparatedSextant(Canvas& canvas, char32_t codepoint)
    {
        paintBlockGrid(
            canvas, codepoint - 0x1CE50, Vec { .x = 2, .y = 3 }, Vec { .x = 1 / 32.0, .y = 1 / 48.0 });
    }

    // Unicode names U+1CD00..U+1CDE5 as row-major octant combinations, octant-1 the lowest bit.
    // These are the 230 combinations no earlier block element already provides.
    constexpr auto BlockOctantMasks = std::array<uint8_t, 0xE6> {
        0b0000'0100, 0b0000'0110, 0b0000'0111, 0b0000'1000, 0b0000'1001, 0b0000'1011, 0b0000'1100,
        0b0000'1101, 0b0000'1110, 0b0001'0000, 0b0001'0001, 0b0001'0010, 0b0001'0011, 0b0001'0101,
        0b0001'0110, 0b0001'0111, 0b0001'1000, 0b0001'1001, 0b0001'1010, 0b0001'1011, 0b0001'1100,
        0b0001'1101, 0b0001'1110, 0b0001'1111, 0b0010'0000, 0b0010'0001, 0b0010'0010, 0b0010'0011,
        0b0010'0100, 0b0010'0101, 0b0010'0110, 0b0010'0111, 0b0010'1001, 0b0010'1010, 0b0010'1011,
        0b0010'1100, 0b0010'1101, 0b0010'1110, 0b0010'1111, 0b0011'0000, 0b0011'0001, 0b0011'0010,
        0b0011'0011, 0b0011'0100, 0b0011'0101, 0b0011'0110, 0b0011'0111, 0b0011'1000, 0b0011'1001,
        0b0011'1010, 0b0011'1011, 0b0011'1100, 0b0011'1101, 0b0011'1110, 0b0100'0001, 0b0100'0010,
        0b0100'0011, 0b0100'0100, 0b0100'0101, 0b0100'0110, 0b0100'0111, 0b0100'1000, 0b0100'1001,
        0b0100'1010, 0b0100'1011, 0b0100'1100, 0b0100'1101, 0b0100'1110, 0b0100'1111, 0b0101'0001,
        0b0101'0010, 0b0101'0011, 0b0101'0100, 0b0101'0110, 0b0101'0111, 0b0101'1000, 0b0101'1001,
        0b0101'1011, 0b0101'1100, 0b0101'1101, 0b0101'1110, 0b0110'0000, 0b0110'0001, 0b0110'0010,
        0b0110'0011, 0b0110'0100, 0b0110'0101, 0b0110'0110, 0b0110'0111, 0b0110'1000, 0b0110'1001,
        0b0110'1010, 0b0110'1011, 0b0110'1100, 0b0110'1101, 0b0110'1110, 0b0110'1111, 0b0111'0000,
        0b0111'0001, 0b0111'0010, 0b0111'0011, 0b0111'0100, 0b0111'0101, 0b0111'0110, 0b0111'0111,
        0b0111'1000, 0b0111'1001, 0b0111'1010, 0b0111'1011, 0b0111'1100, 0b0111'1101, 0b0111'1110,
        0b0111'1111, 0b1000'0001, 0b1000'0010, 0b1000'0011, 0b1000'0100, 0b1000'0101, 0b1000'0110,
        0b1000'0111, 0b1000'1000, 0b1000'1001, 0b1000'1010, 0b1000'1011, 0b1000'1100, 0b1000'1101,
        0b1000'1110, 0b1000'1111, 0b1001'0000, 0b1001'0001, 0b1001'0010, 0b1001'0011, 0b1001'0100,
        0b1001'0101, 0b1001'0110, 0b1001'0111, 0b1001'1000, 0b1001'1001, 0b1001'1010, 0b1001'1011,
        0b1001'1100, 0b1001'1101, 0b1001'1110, 0b1001'1111, 0b1010'0001, 0b1010'0010, 0b1010'0011,
        0b1010'0100, 0b1010'0110, 0b1010'0111, 0b1010'1000, 0b1010'1001, 0b1010'1011, 0b1010'1100,
        0b1010'1101, 0b1010'1110, 0b1011'0000, 0b1011'0001, 0b1011'0010, 0b1011'0011, 0b1011'0100,
        0b1011'0101, 0b1011'0110, 0b1011'0111, 0b1011'1000, 0b1011'1001, 0b1011'1010, 0b1011'1011,
        0b1011'1100, 0b1011'1101, 0b1011'1110, 0b1011'1111, 0b1100'0001, 0b1100'0010, 0b1100'0011,
        0b1100'0100, 0b1100'0101, 0b1100'0110, 0b1100'0111, 0b1100'1000, 0b1100'1001, 0b1100'1010,
        0b1100'1011, 0b1100'1100, 0b1100'1101, 0b1100'1110, 0b1100'1111, 0b1101'0000, 0b1101'0001,
        0b1101'0010, 0b1101'0011, 0b1101'0100, 0b1101'0101, 0b1101'0110, 0b1101'0111, 0b1101'1000,
        0b1101'1001, 0b1101'1010, 0b1101'1011, 0b1101'1100, 0b1101'1101, 0b1101'1110, 0b1101'1111,
        0b1110'0000, 0b1110'0001, 0b1110'0010, 0b1110'0011, 0b1110'0100, 0b1110'0101, 0b1110'0110,
        0b1110'0111, 0b1110'1000, 0b1110'1001, 0b1110'1010, 0b1110'1011, 0b1110'1100, 0b1110'1101,
        0b1110'1110, 0b1110'1111, 0b1111'0001, 0b1111'0010, 0b1111'0011, 0b1111'0100, 0b1111'0110,
        0b1111'0111, 0b1111'1000, 0b1111'1001, 0b1111'1011, 0b1111'1101, 0b1111'1110,
    };

    void paintOctant(Canvas& canvas, char32_t codepoint)
    {
        paintBlockGrid(canvas, BlockOctantMasks[codepoint - 0x1CD00], Vec { .x = 2, .y = 4 }, Vec {});
    }

    /// U+1FBBD..U+1FBBF: a full block with a shape cut out of it.
    void paintNegative(Canvas& canvas, char32_t codepoint)
    {
        auto const frame = canvas.frame(Fit::Cell);
        auto const width = 2 * canvas.stroke();
        block(canvas, frame, Vec { .x = 0, .y = 0 }, Vec { .x = 1, .y = 1 });
        switch (codepoint)
        {
            case 0x1FBBD: // negative diagonal cross
                canvas.line(frame(0, 0), frame(1, 1), width, Ink::Erase);
                canvas.line(frame(0, 1), frame(1, 0), width, Ink::Erase);
                break;
            case 0x1FBBE: // negative diagonal middle right to lower centre
                canvas.line(frame(1, .5), frame(.5, 1), width, Ink::Erase);
                break;
            default: { // negative diagonal diamond
                auto const diamond = mapped(
                    frame,
                    std::array {
                        Vec { .5, .1 }, Vec { .9, .5 }, Vec { .5, .9 }, Vec { .1, .5 }, Vec { .5, .1 } });
                canvas.polyline(diamond, width, Ink::Erase);
                break;
            }
        }
    }

    // }}}
    // {{{ outlines

    /// Reads a decimal number such as "-0.25" or "12".
    [[nodiscard]] constexpr double parseNumber(std::string_view text) noexcept
    {
        auto value = 0.0;
        auto divisor = 0.0;
        auto sign = 1.0;
        for (auto const c: text)
        {
            if (c == '-')
                sign = -1.0;
            else if (c == '.')
                divisor = 1.0;
            else
            {
                value = (value * 10) + (c - '0');
                divisor *= 10;
            }
        }
        return sign * (divisor != 0.0 ? value / divisor : value);
    }

    /// The non-empty pieces of text between separators.
    [[nodiscard]] auto pieces(std::string_view text, char separator)
    {
        return text | std::views::split(separator) | std::views::transform([](auto&& piece) {
                   return std::string_view(piece.begin(), piece.end());
               })
               | std::views::filter([](std::string_view piece) { return !piece.empty(); });
    }

    /// The numbers of a token such as "1,2.5,-3".
    [[nodiscard]] std::array<double, 6> numbersOf(std::string_view token)
    {
        auto numbers = std::array<double, 6> {};
        auto count = size_t { 0 };
        for (auto const number: pieces(token, ','))
            if (count < numbers.size())
                numbers[count++] = parseNumber(number);
        return numbers;
    }

    /// Where a path's grid lands on the tile.
    struct Placement
    {
        Frame frame;
        Vec grid;   ///< Grid units per cell.
        Vec offset; ///< For a picture spanning several cells: this cell's column and row in it.

        /// Maps a point in grid units to pixels.
        [[nodiscard]] Vec point(double x, double y) const noexcept
        {
            return frame((x / grid.x) - offset.x, (y / grid.y) - offset.y);
        }

        /// Maps radii in grid units to pixels.
        [[nodiscard]] Vec radii(double rx, double ry) const noexcept
        {
            return frame.radii(rx / grid.x, ry / grid.y);
        }

        /// Maps a length along the grid's x axis to pixels.
        [[nodiscard]] double length(double units) const noexcept
        {
            return frame.radii(units / grid.x, units / grid.x).x;
        }
    };

    /// Straight segments a quadratic curve is flattened into.
    constexpr auto CurveSegments = 12;

    /// Appends a point to a polygon, reaching it along a quadratic curve when a control point
    /// is pending.
    void appendPoint(std::vector<Vec>& polygon, std::optional<Vec>& control, Vec point)
    {
        if (control && !polygon.empty())
        {
            auto const from = polygon.back();
            for (auto const step: std::views::iota(1, CurveSegments))
            {
                auto const t = static_cast<double>(step) / CurveSegments;
                auto const u = 1.0 - t;
                polygon.push_back(
                    Vec { .x = (u * u * from.x) + (2 * u * t * control->x) + (t * t * point.x),
                          .y = (u * u * from.y) + (2 * u * t * control->y) + (t * t * point.y) });
            }
        }
        control.reset();
        polygon.push_back(point);
    }

    /// Reads regions separated by '|': polygons of "x,y" points separated by spaces, or ellipses
    /// "@cx,cy,rx,ry". A point written "~x,y" is the control point of a quadratic curve from the
    /// point before it to the point after it, or back to the first point when it comes last.
    [[nodiscard]] std::vector<Region> parseRegions(std::string_view text, Placement const& place)
    {
        auto regions = std::vector<Region> {};
        for (auto const contour: pieces(text, '|'))
        {
            auto region = Region {};
            auto control = std::optional<Vec> {};
            for (auto const token: pieces(contour, ' '))
            {
                if (token.starts_with('@'))
                {
                    auto const n = numbersOf(token.substr(1));
                    region.center = place.point(n[0], n[1]);
                    region.radii = place.radii(n[2], n[3]);
                }
                else if (token.starts_with('~'))
                {
                    auto const n = numbersOf(token.substr(1));
                    control = place.point(n[0], n[1]);
                }
                else
                {
                    auto const n = numbersOf(token);
                    appendPoint(region.polygon, control, place.point(n[0], n[1]));
                }
            }
            if (control && !region.polygon.empty())
                appendPoint(region.polygon, control, region.polygon.front());
            regions.push_back(std::move(region));
        }
        return regions;
    }

    /// A stroke width and ink that override those a path gives, for drawing one path twice.
    struct Pen
    {
        double width = 0.0; ///< In pixels.
        Ink ink = Ink::Paint;
    };

    /// Draws a path: commands separated by ';', each a verb and its operands.
    ///
    /// - `F regions`, or regions alone, fills them by the even-odd rule, see parseRegions().
    /// - `S [width] x,y x,y ...` strokes a polyline; a point "~x,y" bends it, as in parseRegions().
    /// - `A [width] cx,cy,rx,ry,direction,halfSweep` strokes part of an ellipse's outline.
    /// - `P cx,cy,rx,ry,direction,halfSweep` fills a sector of an ellipse.
    ///
    /// A '-' before the verb erases instead of painting. Coordinates and widths are in grid units,
    /// y down; angles are in degrees, 0 = right, 90 = down. A stroke without a width is light.
    void drawPath(Canvas& canvas,
                  Placement const& place,
                  std::string_view path,
                  std::optional<Pen> const& pen = std::nullopt)
    {
        constexpr auto Verbs = std::string_view { "FSAP" };
        for (auto command: pieces(path, ';'))
        {
            command.remove_prefix(std::min(command.find_first_not_of(' '), command.size()));
            auto ink = Ink::Paint;
            if (command.size() >= 2 && command[0] == '-' && Verbs.contains(command[1]))
            {
                ink = Ink::Erase;
                command.remove_prefix(1);
            }
            auto verb = 'F';
            if (command.size() >= 2 && Verbs.contains(command[0]) && command[1] == ' ')
            {
                verb = command[0];
                command.remove_prefix(2);
            }
            auto tokens = std::vector<std::string_view> {};
            for (auto const token: pieces(command, ' '))
                tokens.push_back(token);
            auto operands = std::span<std::string_view const> { tokens };
            auto width = canvas.stroke();
            if ((verb == 'S' || verb == 'A') && !operands.empty() && !operands.front().contains(','))
            {
                width = place.length(parseNumber(operands.front()));
                operands = operands.subspan(1);
            }
            if (pen)
            {
                width = pen->width;
                ink = pen->ink;
            }
            switch (verb)
            {
                case 'S': {
                    auto points = std::vector<Vec> {};
                    auto control = std::optional<Vec> {};
                    for (auto const token: operands)
                    {
                        auto const curved = token.starts_with('~');
                        auto const n = numbersOf(curved ? token.substr(1) : token);
                        if (curved)
                            control = place.point(n[0], n[1]);
                        else
                            appendPoint(points, control, place.point(n[0], n[1]));
                    }
                    canvas.polyline(points, width, ink);
                    break;
                }
                case 'A':
                case 'P': {
                    if (operands.empty())
                        break;
                    auto const n = numbersOf(operands.front());
                    auto const center = place.point(n[0], n[1]);
                    auto const radii = place.radii(n[2], n[3]);
                    auto const direction = place.frame.angle(n[4]);
                    if (verb == 'A')
                        canvas.arc(center, radii, direction, n[5], width, ink);
                    else
                        canvas.pie(center, radii, direction, n[5], ink);
                    break;
                }
                default: canvas.regions(parseRegions(command, place), ink); break;
            }
        }
    }

    /// A shape or picture drawn from a path, see drawPath().
    struct Drawing
    {
        char32_t codepoint = 0;
        Fit fit = Fit::Cell;
        Vec grid { .x = 1, .y = 1 }; ///< Grid units per cell.
        std::string_view path;
        Vec offset {}; ///< For a picture spanning several cells: this cell's column and row in it.
        Orientation orientation {};
        Vec span { .x = 1, .y = 1 }; ///< For Fit::Picture: how many columns and rows it spans.
    };

    /// Places a picture spanning several cells so that it keeps its shape whatever the cell's shape.
    ///
    /// The picture is designed on `grid` units per cell for a cell twice as high as it is wide. It is
    /// scaled alike on both axes to the largest size its cells hold, centred on them, and shifted so
    /// that this cell shows its own part; the parts meet exactly at the shared edges.
    /// @param size The cell size in pixels.
    /// @param drawing The picture's drawing, whose offset names this cell's column and row.
    /// @return The placement of the whole picture, in this cell's pixels.
    [[nodiscard]] Placement pictureFrame(ImageSize size, Drawing const& drawing)
    {
        auto const width = unbox<double>(size.width);
        auto const height = unbox<double>(size.height);
        auto const design =
            Vec { .x = drawing.grid.x * drawing.span.x, .y = drawing.grid.y * drawing.span.y };
        auto const scale = std::min(width / drawing.grid.x, height / drawing.grid.y);
        auto const extent = Vec { .x = design.x * scale, .y = design.y * scale };
        auto const origin =
            Vec { .x = (((drawing.span.x * width) - extent.x) / 2) - (drawing.offset.x * width),
                  .y = (((drawing.span.y * height) - extent.y) / 2) - (drawing.offset.y * height) };
        return Placement { .frame = Frame { origin, extent, drawing.orientation },
                           .grid = design,
                           .offset = Vec {} };
    }

    constexpr auto Unit = Vec { .x = 1, .y = 1 };
    constexpr auto LargeType = Vec { .x = 3, .y = 5 }; ///< Large type pieces: thirds by fifths.

    /// A grid of n by n.
    constexpr Vec perSide(double n) noexcept
    {
        return Vec { .x = n, .y = n };
    }

    /// Pictures drawn after the Unicode code charts: sixteenths of a cell's centred square.
    constexpr auto Sixteenths = perSide(16);

    // clang-format off
    constexpr auto RacingCarHorizontal = std::string_view {
        "1,0.188 0.863,0.188 0.863,0.312 1,0.312 1,0.688 0.863,0.688 0.863,0.812 1,0.812 1,1 0.625,1 0.625,0.812 0.762,0.812 0.762,0.688 0.237,0.688 0.237,0.812"
        " 0.375,0.812 0.375,1 0,1 0,0.812 0.138,0.812 0.138,0.688 0,0.688 0,0.312 0.138,0.312 0.138,0.188 0,0.188 0,0 0.375,0 0.375,0.188 0.237,0.188 0.237,0.312"
        " 0.762,0.312 0.762,0.188 0.625,0.188 0.625,0 1,0" };
    constexpr auto RacingCarVertical = std::string_view {
        "0.812,1 0.812,0.863 0.688,0.863 0.688,1 0.312,1 0.312,0.863 0.188,0.863 0.188,1 0,1 0,0.625 0.188,0.625 0.188,0.762 0.312,0.762 0.312,0.237 0.188,0.237"
        " 0.188,0.375 0,0.375 0,0 0.188,0 0.188,0.138 0.312,0.138 0.312,0 0.688,0 0.688,0.138 0.812,0.138 0.812,0 1,0 1,0.375 0.812,0.375 0.812,0.237 0.688,0.237"
        " 0.688,0.762 0.812,0.762 0.812,0.625 1,0.625 1,1" };

    // Pictures across cells, in sixteenths of each cell's square.
    constexpr auto SaucerHalves = std::string_view { "A 2 16,8.6,4.8,6.4,270,90 ; 0.4,13.4 ~1.2,9.6 7,8.6 25,8.6 ~30.8,9.6 31.6,13.4 ~32,16 28,16 4,16 ~0,16 0.4,13.4" };
    constexpr auto FaceHead = std::string_view { "S 2 1.2,16 1.2,11 ~1.2,1.2 11,1.2 21,1.2 ~30.8,1.2 30.8,11 30.8,21 ~30.8,30.8 21,30.8 11,30.8 ~1.2,30.8 1.2,21 1.2,16"
                                                 " ; 16,12.8 ~17.8,12.8 18,15.4 ~18.2,17 16,17 ~13.8,17 14,15.4 ~14.2,12.8 16,12.8" };
    constexpr auto FaceRoundEyes = std::string_view { "@10.5,8.5,2.3,2.3 | @10.5,8.5,1,1 | @21.5,8.5,2.3,2.3 | @21.5,8.5,1,1" };
    constexpr auto FaceDashEyes = std::string_view { "7.3,7.8 12.7,7.8 12.7,9.4 7.3,9.4 | 19.3,7.8 24.7,7.8 24.7,9.4 19.3,9.4" };
    constexpr auto FaceSmile = std::string_view { "A 1.8 16,20.5,5.4,4.6,90,90" };
    constexpr auto FaceStraightMouth = std::string_view { "9.5,22.6 22.5,22.6 22.5,24.2 9.5,24.2" };
    constexpr auto FaceOpenMouth = std::string_view { "@16,22.8,5.2,2.1 | @16,22.8,3.4,0.9" };
    constexpr auto FaceFrown = std::string_view { "A 1.8 16,26.2,4.6,4.4,270,80" };
    constexpr auto Television = std::string_view { "0,0 32,0 32,26 0,26 | 1.8,1.8 30.2,1.8 30.2,24.2 1.8,24.2"
                                                   " ; S 1.3 5,3.6 21.5,3.6 ~23.2,3.6 23.2,5.3 23.2,19.8 ~23.2,21.5 21.5,21.5 5,21.5 ~3.3,21.5 3.3,19.8 3.3,5.3 ~3.3,3.6 5,3.6"
                                                   " ; @27.6,4.3,0.9,0.9 | @27.6,7.3,0.9,0.9 | @27.6,10.3,0.9,0.9 ; 3.5,26 9.5,26 8.3,32 4.7,32 | 22.5,26 28.5,26 27.3,32 23.7,32" };
    constexpr auto Microcomputer = std::string_view { "0,5.3 32,5.3 32,32 0,32 | 1.8,7.1 30.2,7.1 30.2,30.2 1.8,30.2 ; 1.8,12.4 30.2,12.4 30.2,14.2 1.8,14.2"
                                                      " ; 3.6,8.9 25,8.9 25,10.7 3.6,10.7 ; @27.6,9.8,0.9,0.9"
                                                      " ; 3.6,16 5.4,16 5.4,17.8 3.6,17.8 | 7.1,16 8.9,16 8.9,17.8 7.1,17.8 | 10.7,16 12.5,16 12.5,17.8 10.7,17.8"
                                                      " | 14.2,16 16,16 16,17.8 14.2,17.8 | 17.8,16 19.6,16 19.6,17.8 17.8,17.8 | 21.3,16 23.1,16 23.1,17.8 21.3,17.8 | 24.9,16 28.4,16 28.4,17.8 24.9,17.8"
                                                      " | 3.6,19.6 6.2,19.6 6.2,21.4 3.6,21.4 | 8,19.6 9.8,19.6 9.8,21.4 8,21.4 | 11.6,19.6 13.4,19.6 13.4,21.4 11.6,21.4"
                                                      " | 15.1,19.6 16.9,19.6 16.9,21.4 15.1,21.4 | 18.7,19.6 20.5,19.6 20.5,21.4 18.7,21.4 | 22.2,19.6 24,19.6 24,21.4 22.2,21.4 | 25.8,19.6 28.4,19.6 28.4,21.4 25.8,21.4"
                                                      " | 3.6,23.1 7.1,23.1 7.1,24.9 3.6,24.9 | 8.9,23.1 10.7,23.1 10.7,24.9 8.9,24.9 | 12.5,23.1 14.2,23.1 14.2,24.9 12.5,24.9"
                                                      " | 16,23.1 17.8,23.1 17.8,24.9 16,24.9 | 19.6,23.1 21.3,23.1 21.3,24.9 19.6,24.9 | 23.1,23.1 28.4,23.1 28.4,24.9 23.1,24.9"
                                                      " | 8.9,26.7 23.1,26.7 23.1,28.4 8.9,28.4" };
    constexpr auto ChessKing = std::string_view { "15,0 17,0 17,2.2 19,2.2 19,4 17,4 17,7 15,7 15,4 13,4 13,2.2 15,2.2 ; @9,14.5,7.5,6.5 ; @23,14.5,7.5,6.5 ; @16,11.5,3.6,5"
                                                  " ; 6,18 26,18 24.5,29.5 7.5,29.5 ; -A 1.1 9.4,16.4,4.8,4,270,75 ; -A 1.1 22.6,16.4,4.8,4,270,75 ; -S 1.4 9,25.6 23,25.6" };
    constexpr auto ChessQueen = std::string_view { "2.5,9 7.5,19 8.5,5.5 12.5,18 16,4 19.5,18 23.5,5.5 24.5,19 29.5,9 26,22 6,22 ; 6.5,22 25.5,22 27,29.5 5,29.5"
                                                   " ; @2.5,7.6,1.8,1.8 | @2.5,7.6,0.7,0.7 | @8.5,4.2,1.8,1.8 | @8.5,4.2,0.7,0.7 | @16,2.6,1.8,1.8 | @16,2.6,0.7,0.7"
                                                   " | @23.5,4.2,1.8,1.8 | @23.5,4.2,0.7,0.7 | @29.5,7.6,1.8,1.8 | @29.5,7.6,0.7,0.7 ; -S 1.2 8,23.8 24,23.8 ; -S 1.2 7,27 25,27" };
    constexpr auto ChessRook = std::string_view { "6.5,1 11,1 11,3.5 14,3.5 14,1 18,1 18,3.5 21,3.5 21,1 25.5,1 25.5,9 23,11 23,22 26,25 26,30 6,30 6,25 9,22 9,11 6.5,9"
                                                  " ; -F 11,12.5 21,12.5 21,14.2 11,14.2 | 11,18 21,18 21,19.7 11,19.7" };
    constexpr auto ChessBishop = std::string_view { "@16,2.2,1.8,1.8 ; @16,11.5,6,7.5 ; -F 15.1,6.4 16.9,6.4 16.9,8.4 18.8,8.4 18.8,10.2 16.9,10.2 16.9,13.4 15.1,13.4 15.1,10.2 13.2,10.2 13.2,8.4 15.1,8.4"
                                                    " ; 10,18 22,18 22,22.5 10,22.5 ; -S 1 11,20.2 21,20.2 ; 10,22.5 22,22.5 23,26 28.5,26.5 30,29.5 2,29.5 3.5,26.5 9,26" };
    constexpr auto ChessKnight = std::string_view { "13,1 ~16,0.5 19,1.8 ~26,4.5 28,13 ~29.5,21 28.5,30 9,30 ~9.5,24 15.5,19.5 14.5,16 ~11,18.5 8,19 ~5,20 4,18 ~3,16.5 4.5,14"
                                                    " ~8,8 11.5,5 12,2 ~12.5,1 13,1 ; 12.3,3 15,0 15.8,3.5 ; -F @11,9.5,1,0.9 ; -S 1.1 19.5,3.5 ~25.5,10 25.5,26" };
    constexpr auto ChessPawn = std::string_view { "@16,6.5,3.8,3.8 ; @16,14,5.2,4 ; 9.5,17 22.5,17 ~25,22 25,30 7,30 ~7,22 9.5,17" };
    constexpr auto Knight = std::string_view { "30.4,0 32,0 32,32 30.4,32 ; 21,0 24,0 27.6,3.6 30.4,0.8 30.4,4.5 27.6,7.2"
                                               " ; S 1.6 5,13.6 ~3.8,7 9,4.5 ~13,2 18,2.4 ~22,2.8 25,8 ~26,10.4 23.6,12.5"
                                               " ; S 1.3 8.4,13.6 8.4,9.5 ~8.4,6.8 10.2,6.8 ~12,6.8 12,9.5 12,13.6 ; S 1.3 12,13.6 12,9.5 ~12,6.2 14,6.2 ~16,6.2 16,9.5 16,13.6"
                                               " ; S 1.3 16,13.6 16,9.5 ~16,6.6 18,6.6 ~20,6.6 20,10 20,13.6 ; S 1.6 4.2,13.6 24,13.6"
                                               " ; S 1.6 9,18.6 ~10,15 16,15 ~22,15 23,18.6 ; S 1.6 9.6,18.6 ~7.4,25.4 16,25.4 ~24.6,25.4 22.4,18.6"
                                               " ; S 2 0.8,17 10,17 ; S 1.4 2.8,17 2.8,15.2 ; S 2 23,17 30.4,17 ; S 1.4 29.2,17 29.2,15"
                                               " ; 12,25 14,25 14,29 12,29 | 17.8,25 19.8,25 19.8,29 17.8,29 ; P 8.4,32,7,4.6,270,90 ; P 21.6,32,6.6,4.6,270,90" };
    constexpr auto PersonStanding = std::string_view { "@8,4,3.2,2.8 ; 0,12 ~0,8 4,8 12,8 ~16,8 16,12 ~16,13.4 14.4,16 1.6,16 ~0,13.4 0,12"
                                                       " ; -F 4,11.2 ~2.6,11.2 2.5,12 ~2.5,13 3.8,16 4,16 | 12,11.2 ~13.4,11.2 13.5,12 ~13.5,13 12.2,16 12,16"
                                                       " ; 1.6,16 14.4,16 13.2,18.6 16,32 12,32 9,20 7,20 4,32 0,32 2.8,18.6" };
    constexpr auto RunnerStriding = std::string_view { "@8.6,4,3.2,2.8 ; 3,8 9.6,8 ~10.8,8 10.8,9.4 ~10.8,12 12,12.8 14.2,13.4 ~15.4,13.8 15.2,15 ~15,16.2 13.6,16 3,16 ~1,16 1,12 ~1,8 3,8"
                                                       " ; S 3.6 7.6,16 7.6,30.4 ; 5.8,30 9.4,30 9.4,32 5.8,32 ; S 3.6 9.6,17.4 14.2,21.4 4,29.4" };
    constexpr auto RunnerStepping = std::string_view { "@8,4,3.2,2.8 ; 4,8 10,8 ~12,8 12,10 12,16 4,16 ~2.4,16 2.4,12 ~2.4,8 4,8 ; S 3 4,10 ~1.2,12.6 2.6,15.4 ; S 3 11,10 14.4,8.6"
                                                       " ; S 3.6 6.8,17.4 2,27.6 ; S 3.6 9.4,17.4 14,19.6 14,27.6" };
    constexpr auto RunnerTop = std::string_view { "@8,4,3.2,2.8 ; 0,12 ~0,8 4,8 12,8 ~16,8 16,12 16,16 0,16" };
    constexpr auto Robot = std::string_view { "S 1.8 5,0.9 11,0.9 ~13.1,0.9 13.1,3 ~13.1,5.1 11,5.1 5,5.1 ~2.9,5.1 2.9,3 ~2.9,0.9 5,0.9 ; @6.6,3,1,1"
                                              " ; 4,8 12,8 12,16 4,16 ; 0,6 2,6 2,10 4,10 4,12 0,12 ; 12,10 16,10 16,16 14,16 14,12 12,12" };
    constexpr auto RunningMan = std::string_view { "@12.6,2.4,2.3,2.3 ; S 1.9 12.8,5 10.2,9.6 ; S 1.9 12.6,5.6 6,5.6 4,8 ; S 1.9 12.6,5.6 18,7.4 24.4,3"
                                                   " ; S 1.9 10.2,9.6 6.2,9.6 4.4,13.2 6,15.2 ; S 1.9 10.2,9.6 16,10 19.6,15.2 24.6,15.2" };
    constexpr auto PointingIndex = std::string_view { "0,0 1.6,0 1.6,16 0,16 ; S 1.7 1.6,1.1 44,1.1 ~45.6,1.1 45.6,2.9 ~45.6,4.8 44,4.8 24,4.8"
                                                      " ; S 1.7 24,4.8 ~26,4.8 26,6.8 ~26,8.6 24,8.6 22,8.6 ; S 1.7 22,8.6 ~24.4,8.6 24.4,10.5 ~24.4,12.4 22,12.4 20,12.4"
                                                      " ; S 1.7 20,12.4 ~22,12.4 22,13.9 ~22,15.1 20,15.1 1.6,15.1 ; S 1.7 18,4.8 9,4.8 ~6.4,4.8 6.4,7.4 6.4,10 ~6.4,12.4 9,12.4 13,12.4" };

    // Pictures of one cell, in sixteenths.
    constexpr auto Fish = std::string_view { "0,8 ~3.5,2.5 7.5,2.7 ~10.5,3 12.8,6.8 ~14.5,4.2 16,3.7 16,12.3 ~14.5,11.8 12.8,9.2 ~10.5,13 7.5,13.3 ~3.5,13.5 0,8 ; -F @4.3,6.1,0.8,0.8" };
    constexpr auto FishWithOpenMouth = std::string_view { "0,8 ~3.5,2.5 7.5,2.7 ~10.5,3 12.8,6.8 ~14.5,4.2 16,3.7 16,12.3 ~14.5,11.8 12.8,9.2 ~10.5,13 7.5,13.3 ~3.5,13.5 0,8"
                                                          " ; -F @4.3,6.1,0.8,0.8 ; -F -0.5,6.9 5.2,8.1 -0.5,9.6" };
    constexpr auto Tank = std::string_view { "3,7.5 15,7.5 ~16,7.5 16,9.2 ~16,10.2 15.2,11 12.8,13.9 4.3,13.9 1.9,11.4 ~1.3,10.7 1.3,9.6 ~1.3,7.5 3,7.5 ; 5.2,3.7 12.3,3.7 12.3,7.6 5.2,7.6"
                                             " ; 0,3.7 5.3,3.7 5.3,5.3 0,5.3 ; -S 1.8 7.6,10.6 10.7,10.6" };
    constexpr auto Airplane = std::string_view { "S 1.4 8,3.2 8,13.6 ; 8,6.8 13.8,10 13.8,11.3 8,9.6 2.2,11.3 2.2,10 ; 8,12 10.4,13.4 10.4,14.5 8,13.8 5.6,14.5 5.6,13.4"
                                                 " ; S 0.5 4,9.4 4,8.6 ; S 0.5 5.7,8.6 5.7,7.8 ; S 0.5 10.3,8.6 10.3,7.8 ; S 0.5 12,9.4 12,8.6" };
    constexpr auto Frog = std::string_view { "@7.75,8.4,5.65,3.75 | @8.1,8.4,4,2.1 ; @8,3.75,1.9,1.9 | @2,6.4,2,2 | @14,6.4,2,2 | @4,12.5,2,2 | @12,12.5,2,2" };
    constexpr auto StickFigureHead = std::string_view { "@8,2.5,2.3,2.3 | @8,2.5,0.9,0.9" };
    constexpr auto StickFigureLeaning = std::string_view { "S 1.3 8,4.4 8,10.2 ; S 1.4 2.4,9.2 13.6,4.6 ; S 1.4 8,10 4,15 ; S 1.4 8,10 12.6,14.8 ; @8,2.5,2.3,2.3 | @8,2.5,0.9,0.9" };
    // clang-format off
    constexpr auto Drawings = std::array {
        // U+1CC80..U+1CC91: striped triangles, ladders, wedges and corner patterns.
        Drawing { 0x1CC80, Fit::Cell, perSide(18), "2,10 2,8 4,7 4,11 | 8,5 8,13 6,12 6,6 | 12,3 12,15 10,14 10,4 | 16,1 16,17 14,16 14,2" },
        Drawing { 0x1CC81, Fit::Cell, perSide(18), "8,2 10,2 11,4 7,4 | 13,8 5,8 6,6 12,6 | 15,12 3,12 4,10 14,10 | 17,16 1,16 2,14 16,14" },
        Drawing { 0x1CC82, Fit::Cell, perSide(18), "16,8 16,10 14,11 14,7 | 10,13 10,5 12,6 12,12 | 6,15 6,3 8,4 8,14 | 2,17 2,1 4,2 4,16" },
        Drawing { 0x1CC83, Fit::Cell, perSide(18), "10,16 8,16 7,14 11,14 | 5,10 13,10 12,12 6,12 | 3,6 15,6 14,8 4,8 | 1,2 17,2 16,4 2,4" },
        Drawing { 0x1CC84, Fit::Cell, perSide(16), "12,0 14,0 14,16 12,16 12,15 4,15 4,16 2,16 2,0 4,0 4,1 12,1 | 12,3 4,3 4,5 12,5 | 12,7 4,7 4,9 12,9 | 4,13 12,13 12,11 4,11" },
        Drawing { 0x1CC85, Fit::Cell, perSide(16), "16,12 16,14 0,14 0,12 1,12 1,4 0,4 0,2 16,2 16,4 15,4 15,12 | 13,12 13,4 11,4 11,12 | 9,12 9,4 7,4 7,12 | 3,4 3,12 5,12 5,4" },
        Drawing { 0x1CC86, Fit::Cell, Unit, "0.111,0.679 0.111,0.889 0.529,0.889 | 0,0.5 1,1 0,1" },
        Drawing { 0x1CC87, Fit::Cell, Unit, "0.889,0.679 0.471,0.889 0.889,0.889 | 1,0.5 1,1 0,1" },
        Drawing { 0x1CC88, Fit::Cell, perSide(16), "@3,8,3,3 | @3,8,1,1 | @13,8,3,3 | @13,8,1,1" },
        Drawing { 0x1CC89, Fit::Cell, Unit, "0.724,0.188 0.625,0.0889 0.625,0 0.714,0 0.812,0.0986 0.911,0 1,0 1,0.0889 0.901,0.188 1,0.286 1,0.375 0.911,0.375 0.812,0.276 0.714,0.375 0.625,0.375 0.625,0.286"
                                            " | 0.0986,0.188 0,0.0889 0,0 0.0889,0 0.188,0.0986 0.286,0 0.375,0 0.375,0.0889 0.276,0.188 0.375,0.286 0.375,0.375 0.286,0.375 0.188,0.276 0.0889,0.375 0,0.375 0,0.286"
                                            " | 0.276,0.812 0.375,0.911 0.375,1 0.286,1 0.188,0.901 0.0889,1 0,1 0,0.911 0.0986,0.812 0,0.714 0,0.625 0.0889,0.625 0.188,0.724 0.286,0.625 0.375,0.625 0.375,0.714"
                                            " | 0.901,0.812 1,0.911 1,1 0.911,1 0.812,0.901 0.714,1 0.625,1 0.625,0.911 0.724,0.812 0.625,0.714 0.625,0.625 0.714,0.625 0.812,0.724 0.911,0.625 1,0.625 1,0.714" },
        Drawing { 0x1CC8A, Fit::Cell, Unit, "0.286,0 0.464,0 0,0.464 0,0.286 | 1,0.286 1,0.464 0.536,0 0.714,0 | 0,0.714 0,0.536 0.464,1 0.286,1 | 1,0.714 0.714,1 0.536,1 1,0.536" },
        Drawing { 0x1CC8B, Fit::Cell, perSide(18), "0,18 0,11 7,18 | 18,0 18,7 11,0 | 18,18 11,18 18,11 | 0,0 7,0 0,7" },
        Drawing { 0x1CC8C, Fit::Cell, Unit, "0,0 1,0 1,1 0,1 | 0.412,0.889 0.889,0.889 0.889,0.746 0.517,0.372 0.594,0.294 0.889,0.588 0.889,0.111 0.746,0.111 0.372,0.483"
                                            " 0.294,0.406 0.588,0.111 0.111,0.111 0.111,0.254 0.483,0.628 0.406,0.706 0.111,0.412 0.111,0.889 0.254,0.889 0.628,0.517 0.706,0.594" },
        Drawing { 0x1CC8D, Fit::Cell, perSide(2), "0,1 1,2 0,2 | 0,1 0,0 1,0 | 1,2 2,1 2,2 | 2,1 1,0 2,0" },
        Drawing { 0x1CC8E, Fit::Cell, perSide(8), "3,3 6,3 6,6 3,6 | 8,0 8,1 1,1 1,8 0,8 0,0" },
        Drawing { 0x1CC8F, Fit::Cell, perSide(8), "3,3 3,6 6,6 6,3 | 0,0 8,0 8,8 0,8" },
        Drawing { 0x1CC90, Fit::Cell, perSide(36), "24,4 20,4 20,9 24,9 24,13 20,13 20,18 24,18 24,22 20,22 20,27 24,27 24,31 20,31 20,36 16,36 16,31 12,31"
                                                " 12,27 16,27 16,22 12,22 12,18 16,18 16,13 12,13 12,9 16,9 16,4 12,4 12,0 24,0" },
        Drawing { 0x1CC91, Fit::Cell, perSide(36), "4,12 4,16 9,16 9,12 13,12 13,16 18,16 18,12 22,12 22,16 27,16 27,12 31,12 31,16 36,16 36,20 31,20 31,24"
                                                " 27,24 27,20 22,20 22,24 18,24 18,20 13,20 13,24 9,24 9,20 4,20 4,24 0,24 0,12" },
        // U+1CE02..U+1CE15: frames, chevrons, dashes and ticked lines.
        Drawing { 0x1CE02, Fit::Cell, Unit, "0,0.889 0,0.778 1,0.778 1,0.889 | 0.226,0.242 0.329,0.203 0.496,0.647 0.393,0.686 | 0.504,0.647 0.671,0.203 0.774,0.242 0.607,0.686"
                                            " | 0.0722,0.594 0.15,0.517 0.317,0.683 0.239,0.761 | 0.683,0.683 0.85,0.517 0.928,0.594 0.761,0.761" },
        Drawing { 0x1CE03, Fit::Cell, perSide(10), "0,0 10,0 10,5 8,5 8,2 2,2 2,5 0,5" },
        Drawing { 0x1CE04, Fit::Cell, perSide(10), "2,5 2,8 8,8 8,5 10,5 10,10 0,10 0,5" },
        Drawing { 0x1CE05, Fit::Cell, perSide(10), "4,4 6,4 6,6 4,6 | 2,2 2,8 8,8 8,2 | 0,0 10,0 10,10 0,10" },
        Drawing { 0x1CE06, Fit::Square, perSide(9), "8,4 8,5 6,5 6,8 3,8 3,5 1,5 1,4 3,4 3,1 6,1 6,4 | 4,2 4,4 5,4 5,2 | 5,7 5,5 4,5 4,7" },
        Drawing { 0x1CE07, Fit::Cell, perSide(4), "2,0 2,2 0,1" },
        Drawing { 0x1CE08, Fit::Square, Unit, "0.944,0.111 0.556,0.629 0.556,1 0.444,1 0.444,0.629 0.0556,0.111 | 0.722,0.222 0.278,0.222 0.5,0.518" },
        Drawing { 0x1CE09, Fit::Cell, Unit, "0.5,-0.0792 1.04,0.461 0.961,0.539 0.5,0.0792 0.0389,0.539 -0.0389,0.461 | 0.5,0.421 1.04,0.961 0.961,1.04 0.5,0.579 0.0389,1.04 -0.0389,0.961" },
        Drawing { 0x1CE0A, Fit::Cell, Unit, "-0.0389,0.539 0.0389,0.461 0.5,0.921 0.961,0.461 1.04,0.539 0.5,1.08 | -0.0389,0.0389 0.0389,-0.0389 0.5,0.421 0.961,-0.0389 1.04,0.0389 0.5,0.579" },
        Drawing { 0x1CE0D, Fit::Cell, perSide(9), "6,4 9,4 9,5 6,5 | 0,4 3,4 3,5 0,5" },
        Drawing { 0x1CE0E, Fit::Cell, perSide(9), "3,4 6,4 6,5 3,5" },
        Drawing { 0x1CE0F, Fit::Cell, perSide(9), "8,5 0,5 0,4 9,4 9,8 8,8" },
        Drawing { 0x1CE10, Fit::Cell, perSide(9), "5,5 0,5 0,4 9,4 9,5 6,5 6,8 5,8" },
        Drawing { 0x1CE11, Fit::Cell, perSide(9), "8,5 3,5 3,8 2,8 2,5 0,5 0,4 9,4 9,8 8,8" },
        Drawing { 0x1CE12, Fit::Cell, perSide(9), "8,5 6,5 6,8 5,8 5,5 3,5 3,8 2,8 2,5 0,5 0,4 9,4 9,8 8,8" },
        Drawing { 0x1CE13, Fit::Cell, perSide(9), "4,0 5,0 5,9 4,9 4,4 1,4 1,3 4,3" },
        Drawing { 0x1CE14, Fit::Cell, perSide(9), "4,1 1,1 1,0 5,0 5,9 4,9 4,7 1,7 1,6 4,6" },
        Drawing { 0x1CE15, Fit::Cell, perSide(9), "4,1 1,1 1,0 5,0 5,9 4,9 4,7 1,7 1,6 4,6 4,4 1,4 1,3 4,3" },
        // U+1CE1A..U+1CE50: large type pieces on a grid of thirds by fifths.
        Drawing { 0x1CE1A, Fit::Cell, LargeType, "3,2 3,3 2,4 2,5 1,5 1,4" },
        Drawing { 0x1CE1B, Fit::Cell, LargeType, "2,3 2,5 1,5 1,2 3,2 3,3" },
        Drawing { 0x1CE1C, Fit::Cell, LargeType, "1,2 2,2 2,5 1,5" },
        Drawing { 0x1CE1D, Fit::Cell, LargeType, "2,3 2,5 1,5 1,2 2,2 3,3 3,4" },
        Drawing { 0x1CE1E, Fit::Cell, LargeType, "1,2 3,2 3,3 1,3" },
        Drawing { 0x1CE1F, Fit::Cell, LargeType, "0,2 3,2 3,3 0,3" },
        Drawing { 0x1CE20, Fit::Cell, LargeType, "0,2 3,2 3,3 2,3 2,5 1,5 1,3 0,3" },
        Drawing { 0x1CE21, Fit::Cell, LargeType, "0,4 0,3 1.5,4.5 3,3 3,4 2,5 1,5" },
        Drawing { 0x1CE22, Fit::Cell, LargeType, "0,4 0,3 2,5 1,5" },
        Drawing { 0x1CE23, Fit::Cell, LargeType, "1,4 2,4 2,5 1,5" },
        Drawing { 0x1CE24, Fit::Cell, LargeType, "0,3 0,2 2,4 2,5 1,5 1,4" },
        Drawing { 0x1CE25, Fit::Cell, LargeType, "0,2 2,2 2,3 0,3" },
        Drawing { 0x1CE26, Fit::Cell, LargeType, "1,3 0,4 0,3 1,2 2,2 2,5 1,5" },
        Drawing { 0x1CE27, Fit::Cell, LargeType, "1,3 0,3 0,2 2,2 2,5 1,5" },
        Drawing { 0x1CE28, Fit::Cell, LargeType, "1,0 2,0 2,2 3,2 3,3 2,3 2,5 1,5" },
        Drawing { 0x1CE29, Fit::Cell, LargeType, "1,0 2,0 2,5 1,5" },
        Drawing { 0x1CE2A, Fit::Cell, LargeType, "1,0 2,0 3,1 3,2 | 3,3 3,4 2,5 1,5" },
        Drawing { 0x1CE2B, Fit::Cell, LargeType, "1,0 2,0 3,1 3,2" },
        Drawing { 0x1CE2C, Fit::Cell, LargeType, "3,3 3,4 2,5 1,5" },
        Drawing { 0x1CE2D, Fit::Cell, LargeType, "1,0 2,0 2,1 1,1" },
        Drawing { 0x1CE2E, Fit::Cell, LargeType, "1,0 2,0 2,1 3,2 3,3 2,4 2,5 1,5 1,4 2.5,2.5 1,1" },
        Drawing { 0x1CE2F, Fit::Cell, LargeType, "2.25,2.5 3,3 3,4 1.5,3 0,3 0,2 1.5,2 3,1 3,2" },
        Drawing { 0x1CE30, Fit::Cell, LargeType, "1,0 2,0 1.5,0.5" },
        Drawing { 0x1CE31, Fit::Cell, LargeType, "1,5 1.5,4.5 2,5" },
        Drawing { 0x1CE32, Fit::Cell, LargeType, "2.25,2.5 3,3 3,4 1.5,3 0,4 0,3 0.75,2.5 0,2 0,1 1.5,2 3,1 3,2" },
        Drawing { 0x1CE33, Fit::Cell, LargeType, "3,1 3,2 2,3 2,5 1,5 1,3 0,2 0,1 1.5,2.5" },
        Drawing { 0x1CE34, Fit::Cell, LargeType, "1.5,3 0,4 0,2 1.5,2 3,1 3,3" },
        Drawing { 0x1CE35, Fit::Cell, LargeType, "3,1 3,2 2,3 2,5 1,5 1,3" },
        Drawing { 0x1CE36, Fit::Cell, LargeType, "1,0 2,0 2,5 1,5 1,3 0,3 0,2 1,2" },
        Drawing { 0x1CE37, Fit::Cell, LargeType, "1,0 2,0 2,1 0.5,2.5 2,4 2,5 1,5 1,4 0,3 0,2 1,1" },
        Drawing { 0x1CE38, Fit::Cell, LargeType, "0,3 2,5 1,5 0,4 | 1,0 2,0 0,2 0,1" },
        Drawing { 0x1CE39, Fit::Cell, LargeType, "1,0 2,0 2,5 1,5 1,3 0,2 0,1 1,2" },
        Drawing { 0x1CE3A, Fit::Cell, LargeType, "1,0 2,0 2,2 3,2 3,3 2,3 2,5 1,5 1,3 0,3 0,2 1,2" },
        Drawing { 0x1CE3B, Fit::Cell, LargeType, "1,0 2,0 0,2 0,1" },
        Drawing { 0x1CE3C, Fit::Cell, LargeType, "1,0 2,0 2,3 1,3" },
        Drawing { 0x1CE3D, Fit::Cell, LargeType, "1,0 2,0 2,2 3,2 3,3 1,3" },
        Drawing { 0x1CE3E, Fit::Cell, LargeType, "1,0 2,0 2,1 3,2 3,3 1,1" },
        Drawing { 0x1CE3F, Fit::Cell, LargeType, "1,0 2,0 2,2 3,1 3,2 2,3 1,3" },
        Drawing { 0x1CE40, Fit::Cell, LargeType, "1,0 2,0 2,2 3,2 3,3 0,3 0,2 1,2" },
        Drawing { 0x1CE41, Fit::Cell, LargeType, "1.5,3.5 0,2 0,1 1.5,2.5 3,1 3,2" },
        Drawing { 0x1CE42, Fit::Cell, LargeType, "1.5,0.5 0,2 0,1 1,0 2,0 3,1 3,2" },
        Drawing { 0x1CE43, Fit::Cell, LargeType, "1,0 2,0 2,1 0,3 0,2 1,1" },
        Drawing { 0x1CE44, Fit::Cell, LargeType, "1,0 2,0 2,3 0,3 0,2 1,2" },
        Drawing { 0x1CE45, Fit::Cell, LargeType, "1,0 2,0 2,1 1.5,1.5 2,2 2,3 1,2 0,3 0,2 0.5,1.5 0,1 0,0 1,1" },
        Drawing { 0x1CE46, Fit::Cell, LargeType, "1,0 2,0 2,3 1,3 0,2 0,1 1,2" },
        Drawing { 0x1CE47, Fit::Cell, LargeType, "1,3 2,3 2,5 1,5" },
        Drawing { 0x1CE48, Fit::Cell, LargeType, "1,1 2,1 2,5 1,5" },
        Drawing { 0x1CE49, Fit::Cell, LargeType, "1,3 2,3 2,4 1,4" },
        Drawing { 0x1CE4A, Fit::Cell, LargeType, "1,2 2,2 2,4 1,4" },
        Drawing { 0x1CE4B, Fit::Cell, LargeType, "1,1 2,1 2,4 1,4" },
        Drawing { 0x1CE4C, Fit::Cell, LargeType, "1,0 2,0 2,4 1,4" },
        Drawing { 0x1CE4D, Fit::Cell, LargeType, "1,2 2,2 2,3 1,3" },
        Drawing { 0x1CE4E, Fit::Cell, LargeType, "1,1 2,1 2,3 1,3" },
        Drawing { 0x1CE4F, Fit::Cell, LargeType, "1,1 2,1 2,2 1,2" },
        Drawing { 0x1CE50, Fit::Cell, LargeType, "1,0 2,0 2,2 1,2" },
        // U+1CEB0, U+1CEB3, U+1CEBB: zigzag, wedge, building.
        Drawing { 0x1CEB0, Fit::Cell, Unit, "0.808,0.65 0.719,0.562 0.632,0.65 0.544,0.562 0.456,0.65 0.368,0.562 0.281,0.65 0.192,0.562 0.104,0.65 0.0722,0.619 0.192,0.5"
                                            " 0.281,0.588 0.368,0.5 0.456,0.588 0.544,0.5 0.632,0.588 0.719,0.5 0.808,0.588 0.896,0.5 0.928,0.531" },
        Drawing { 0x1CEB3, Fit::Cell, Unit, "0,0.778 0.778,1 0,1" },
        Drawing { 0x1CEBB, Fit::Square, perSide(9), "0,0 9,0 9,9 0,9 | 8,8 8,1 1,1 1,8 4,8 4,6 5,6 5,8 | 2,3 2,2 3,2 3,3 | 4,3 4,2 5,2 5,3 | 6,3 6,2 7,2 7,3"
                                                 " | 2,5 2,4 3,4 3,5 | 4,5 4,4 5,4 5,5 | 6,5 6,4 7,4 7,5 | 2,7 2,6 3,6 3,7 | 6,7 6,6 7,6 7,7" },
        // U+1FBB0..U+1FBCD: pointer, check mark, arrows on block edges, folder, crosses and brackets.
        Drawing { 0x1FBB0, Fit::Square, perSide(16), "2,16 2,0 14,11 7,11" },
        Drawing { 0x1FBB1, Fit::Cell, Unit, "0.0875,0.611 0.397,0.921 0.91,0.151 0.818,0.0903 0.381,0.746 0.167,0.532 | 0,0 1,0 1,1 0,1" },
        Drawing { 0x1FBB4, Fit::Cell, Unit, "0.35,0.294 0.0319,0.611 0.35,0.928 0.428,0.85 0.246,0.667 0.889,0.667 0.889,0.111 0.778,0.111 0.778,0.556 0.246,0.556 0.428,0.372 | 0,0 1,0 1,1 0,1" },
        Drawing { 0x1FBB5, Fit::Cell, Unit, "0.625,1 0.625,0.875 1,0.875 1,1 | 0.625,0.125 0.625,0 1,0 1,0.125 | 0.435,0 0.31,0.125 0,0.125 0,0 | 0.31,0.875 0.435,1 0,1 0,0.875"
                                            " | 0.5,0.875 0.125,0.5 0.5,0.125 0.5,0.438 0.889,0.438 0.889,0.562 0.5,0.562" },
        Drawing { 0x1FBB6, Fit::Cell, Unit, "0.375,0 0.375,0.125 0,0.125 0,0 | 0.375,0.875 0.375,1 0,1 0,0.875 | 0.565,1 0.69,0.875 1,0.875 1,1 | 0.69,0.125 0.565,0 1,0 1,0.125"
                                            " | 0.5,0.125 0.875,0.5 0.5,0.875 0.5,0.562 0.111,0.562 0.111,0.438 0.5,0.438" },
        Drawing { 0x1FBB7, Fit::Cell, Unit, "1,0.375 0.875,0.375 0.875,0 1,0 | 0.875,0.69 1,0.565 1,1 0.875,1 | 0.875,0.5 0.5,0.875 0.125,0.5 0.438,0.5 0.438,0.111 0.562,0.111 0.562,0.5" },
        Drawing { 0x1FBB8, Fit::Cell, Unit, "0.875,0.625 1,0.625 1,1 0.875,1 | 1,0.435 0.875,0.31 0.875,0 1,0 | 0.125,0.5 0.5,0.125 0.875,0.5 0.562,0.5 0.562,0.889 0.438,0.889 0.438,0.5" },
        Drawing { 0x1FBB9, Fit::Cell, Unit, "0.111,0.889 0.111,0.365 0.365,0.111 0.746,0.111 0.968,0.333 1,0.333 1,0.444 0.921,0.444 0.699,0.222 0.412,0.222 0.222,0.412 0.222,0.778 1,0.778 1,0.889" },
        Drawing { 0x1FBBA, Fit::Cell, Unit, "0,0.778 0.778,0.778 0.778,0.524 0.699,0.444 0,0.444 0,0.333 0.746,0.333 0.889,0.476 0.889,0.889 0,0.889" },
        Drawing { 0x1FBBB, Fit::Square, perSide(9), "5,5 8,5 8,6 6,6 6,8 5,8 | 1,5 4,5 4,8 3,8 3,6 1,6 | 5,1 6,1 6,3 8,3 8,4 5,4 | 3,1 4,1 4,4 1,4 1,3 3,3" },
        Drawing { 0x1FBBC, Fit::Cell, perSide(24), "24,0 24,24 0,24 0,21 21,21 21,3 0,3 0,0 | @12,12,4,4" },
        Drawing { 0x1FBCA, Fit::Square, Unit, "0.375,0.315 0.375,0.601 0.5,0.476 0.625,0.601 0.625,0.315 0.5,0.19 | 0.25,0.282 0.5,0.0319 0.75,0.282 0.75,0.885 0.5,0.635 0.25,0.885" },
        Drawing { 0x1FBCB, Fit::Square, Unit, "0.667,0.912 0.5,0.746 0.333,0.912 0.0875,0.667 0.254,0.5 0.0875,0.333 0.333,0.0875 0.5,0.254 0.667,0.0875 0.912,0.333 0.746,0.5 0.912,0.667"
                                              " | 0.5,0.588 0.667,0.754 0.754,0.667 0.588,0.5 0.754,0.333 0.667,0.246 0.5,0.412 0.333,0.246 0.246,0.333 0.412,0.5 0.246,0.667 0.333,0.754" },
        Drawing { 0x1FBCC, Fit::Cell, perSide(9), "5,1 8,1 8,2 6,2 6,4 8,4 8,5 5,5" },
        Drawing { 0x1FBCD, Fit::Square, Unit, "0.375,0.315 0.5,0.19 0.625,0.315 0.625,0.601 0.5,0.476 0.375,0.601" },

        // U+1CC97..U+1CC9D: racing cars and a go-kart, kept square; U+1CCA0..U+1CCA3: rocket boosters
        // and roller coaster cars, stretched so a train of them joins.
        Drawing { 0x1CC97, Fit::Square, Unit, RacingCarHorizontal },
        Drawing { 0x1CC97, Fit::Square, Unit, "-F 0.375,0.562 0.375,0.438 0.125,0.438 0.125,0.562" },
        Drawing { 0x1CC98, Fit::Square, Unit, RacingCarVertical },
        Drawing { 0x1CC98, Fit::Square, Unit, "-F 0.438,0.375 0.562,0.375 0.562,0.125 0.438,0.125" },
        Drawing { 0x1CC99, Fit::Square, Unit, RacingCarHorizontal },
        Drawing { 0x1CC99, Fit::Square, Unit, "-F 0.625,0.438 0.625,0.562 0.875,0.562 0.875,0.438" },
        Drawing { 0x1CC9A, Fit::Square, Unit, RacingCarVertical },
        Drawing { 0x1CC9A, Fit::Square, Unit, "-F 0.562,0.625 0.438,0.625 0.438,0.875 0.562,0.875" },
        Drawing { 0x1CC9B, Fit::Square, Unit, RacingCarHorizontal },
        Drawing { 0x1CC9C, Fit::Square, Unit, RacingCarVertical },
        Drawing { 0x1CC9D, Fit::Square, Unit, "0.812,1 0.812,0.863 0.188,0.863 0.188,1 0,1 0,0.625 0.188,0.625 0.188,0.762 0.312,0.762 0.312,0.237 0.188,0.237 0.188,0.375 0,0.375 0,0"
                                            " 0.188,0 0.188,0.138 0.812,0.138 0.812,0 1,0 1,0.375 0.812,0.375 0.812,0.237 0.688,0.237 0.688,0.762 0.812,0.762 0.812,0.625 1,0.625 1,1" },
        Drawing { 0x1CCA0, Fit::Cell, Unit, "0,0.5 0.5,0.5 1,0 1,1 0,1" },
        Drawing { 0x1CCA1, Fit::Cell, Unit, "1,0.5 1,1 0,1 0,0 0.5,0.5" },
        Drawing { 0x1CCA2, Fit::Cell, Unit, "1,0.339 0.839,0.5 1,0.5 1,1 0,1 0,0.5 0.661,0.5 1,0.161 | 0.75,0.875 0.75,0.625 0.25,0.625 0.25,0.875" },
        Drawing { 0x1CCA3, Fit::Cell, Unit, "0,0.339 0,0.161 0.339,0.5 1,0.5 1,1 0,1 0,0.5 0.161,0.5 | 0.25,0.875 0.75,0.875 0.75,0.625 0.25,0.625" },

        // Pictures of one cell, drawn after the Unicode code charts in sixteenths of the
        // centred square.
        Drawing { 0x1CC92, Fit::Square, Sixteenths, Fish },
        Drawing { 0x1CC93, Fit::Square, Sixteenths, Fish, {}, { 0, Mirror::Horizontal } },
        Drawing { 0x1CC94, Fit::Square, Sixteenths, FishWithOpenMouth },
        Drawing { 0x1CC95, Fit::Square, Sixteenths, FishWithOpenMouth, {}, { 0, Mirror::Horizontal } },
        Drawing { 0x1CC96, Fit::Square, Sixteenths, "S 1.3 6.3,0.7 ~9.6,0.7 9.6,2.5 ~9.6,4.4 6.3,4.4 ; S 1.3 6.3,0.7 6.3,5.5 ; 2,8.6 ~2,4.8 6,4.8 ~8.8,4.8 10.8,8.4 ~8.8,12.4 6,12.4 ~2,12.4 2,8.6"
                                                    " ; 10,8.4 14.4,6 14.4,10.8 ; -F @4.2,7.4,0.7,0.7 ; S 0.9 6.8,12 7.6,14.2 ; P 7.6,16,2.3,2.1,270,90" },
        Drawing { 0x1CC9E, Fit::Square, Sixteenths, Tank },
        Drawing { 0x1CC9F, Fit::Square, Sixteenths, Tank, {}, { 0, Mirror::Horizontal } },
        Drawing { 0x1CCFA, Fit::Square, Sixteenths, "S 1.5 1.5,4.6 1.5,3.2 ~1.5,1.6 3.1,1.6 ~4.7,1.6 4.7,3.2 4.7,12.1 ~4.7,13.7 6.25,13.7 ~7.8,13.7 7.8,12.1 7.8,6.3 ~7.8,4.7 9.6,4.7"
                                                    " ~11.4,4.7 11.4,6.3 11.4,12.1 ~11.4,13.7 13,13.7 ~14.6,13.7 14.6,12.1 14.6,9.6 ; S 0.7 14.6,9.6 13.9,8 ; S 0.7 14.6,9.6 15.4,8.1" },
        Drawing { 0x1CCFB, Fit::Square, Sixteenths, "@5.5,11,2.5,2.5 ; @10.9,11,2.5,2.5 ; -P 5.5,10.7,0.9,1.1,90,90 ; -P 10.9,10.7,0.9,1.1,90,90"
                                                    " ; 0.2,10 ~4,5.4 8,5.4 ~12,5.4 15.9,10 ~16.1,10.7 15,10.7 1,10.7 ~-0.1,10.7 0.2,10 ; A 1.8 8.1,6.6,3.5,3.5,270,95" },
        Drawing { 0x1CCFC, Fit::Square, Sixteenths, "S 1.4 5.6,6 5.6,3.4 ~5.6,0.9 8,0.9 ~10.4,0.9 10.4,3.4 10.4,6 ~10.4,8 12.8,9.3 ~15.2,10.5 15.2,12.2 ~15.2,14 13.2,14 ~11.4,14 10.4,13.2"
                                                    " ~8,12 5.6,13.2 ~4.6,14 2.8,14 ~0.8,14 0.8,12.2 ~0.8,10.5 3.2,9.3 ~5.6,8 5.6,6" },
        Drawing { 0x1CDF5, Fit::Square, Sixteenths, "6.1,0 10.1,0 15,6.2 1.1,6.2 ; 4.1,6.2 11.9,6.2 11.9,9.8 10,16 6,16 4.1,9.8 ; -F 7,4.2 9.2,4.2 10.1,5.3 10.1,10 6.1,10 6.1,5.3"
                                                    " ; 0,9.2 4.1,7.2 4.1,9.6 2,10.6 2,14 4,14 4,16 0,16 | 16,9.2 11.9,7.2 11.9,9.6 14,10.6 14,14 12,14 12,16 16,16" },
        Drawing { 0x1CDF8, Fit::Square, Sixteenths, Airplane, {}, { 2, Mirror::None } },
        Drawing { 0x1CDF9, Fit::Square, Sixteenths, Airplane, {}, { 3, Mirror::None } },
        Drawing { 0x1CDFA, Fit::Square, perSide(24), Airplane, { -1 / 6.0, -1 / 3.0 } },
        Drawing { 0x1CDFB, Fit::Square, Sixteenths, Frog },
        Drawing { 0x1CDFC, Fit::Square, Sixteenths, Frog, {}, { 2, Mirror::None } },
        Drawing { 0x1CDFD, Fit::Square, Sixteenths, "@7,2.9,1,1 | @5,4.9,1,1 | @9,4.9,1,1 | @11,4.9,1,1 | @3,6.9,1,1 | @7,6.9,1,1 | @9,6.9,1,1 | @13,6.9,1,1"
                                                    " | @5,8.9,1,1 | @7,8.9,1,1 | @11,8.9,1,1 | @3,10.9,1,1 | @9,10.9,1,1 | @11,10.9,1,1 | @7,12.9,1,1" },
        Drawing { 0x1CDFE, Fit::Square, Sixteenths, "@2.2,1,1,1 | @6.6,1,1,1 | @12.4,1,1,1 | @4.4,3,1,1 | @9.6,3,1,1 | @14.6,3.2,1,1 | @1,5.4,1,1 | @7,5.2,1,1 | @11.4,5.6,1,1"
                                                    " | @3.4,7.6,1,1 | @9,8,1,1 | @14.6,8,1,1 | @1,10.2,1,1 | @6,10.4,1,1 | @11.8,10.6,1,1 | @3.8,12.8,1,1 | @8.6,13,1,1 | @14,13.2,1,1"
                                                    " | @1.6,15,1,1 | @6.8,15,1,1 | @11.6,15,1,1" },
        Drawing { 0x1CDFF, Fit::Square, Sixteenths, "@3.6,1.2,1,1 | @9,0.9,1,1 | @14.8,1.4,1,1 | @1,6.6,1,1 | @6.4,5.6,1,1 | @12.6,6.2,1,1 | @3.6,11,1,1 | @9.4,10.4,1,1"
                                                    " | @15,11.2,1,1 | @6.6,15,1,1 | @12.4,15.1,1,1" },
        Drawing { 0x1CEB1, Fit::Square, Sixteenths, "A 1.2 8,4.4,2.4,2.4,270,148 ; S 1.2 6.7,6.5 5.6,14.2 10.4,14.2 9.3,6.5" },
        Drawing { 0x1CEB2, Fit::Square, Sixteenths, "S 1.1 4.7,0.6 11.3,0.6 ~11.9,0.6 11.9,1.2 11.9,9.9 ~11.9,10.5 11.3,10.5 4.7,10.5 ~4.1,10.5 4.1,9.9 4.1,1.2 ~4.1,0.6 4.7,0.6"
                                                    " ; S 1 4.1,7.2 0.6,10.7 0.6,12.6 2,12.6 ; S 1 11.9,7.2 15.4,10.7 15.4,12.6 14,12.6 ; 2.2,11.2 13.8,11.2 14.6,12.6 11.5,15.8 4.5,15.8 1.4,12.6"
                                                    " ; -F 4,11.7 4.6,12.3 4,12.9 3.4,12.3 | 5.6,11.7 6.2,12.3 5.6,12.9 5,12.3 | 7.2,11.7 7.8,12.3 7.2,12.9 6.6,12.3 | 8.8,11.7 9.4,12.3 8.8,12.9 8.2,12.3"
                                                    " | 10.4,11.7 11,12.3 10.4,12.9 9.8,12.3 | 12,11.7 12.6,12.3 12,12.9 11.4,12.3 | 4.8,13 5.4,13.6 4.8,14.2 4.2,13.6 | 6.4,13 7,13.6 6.4,14.2 5.8,13.6"
                                                    " | 8,13 8.6,13.6 8,14.2 7.4,13.6 | 9.6,13 10.2,13.6 9.6,14.2 9,13.6 | 11.2,13 11.8,13.6 11.2,14.2 10.6,13.6 | 5.6,14.3 6.2,14.9 5.6,15.5 5,14.9"
                                                    " | 7.2,14.3 7.8,14.9 7.2,15.5 6.6,14.9 | 8.8,14.3 9.4,14.9 8.8,15.5 8.2,14.9 | 10.4,14.3 11,14.9 10.4,15.5 9.8,14.9" },
        Drawing { 0x1CEBA, Fit::Square, Sixteenths, "S 1.3 2.4,0.7 13.6,0.7 ; S 1.3 2.4,0.7 2.4,2.5 ~2.4,7 8,7 ~13.6,7 13.6,2.5 13.6,0.7 ; S 1.3 8,7 8,14 ; 2,13.6 14,13.6 14,15.2 2,15.2" },
        Drawing { 0x1CEBC, Fit::Square, Sixteenths, "@2.4,5.6,2.3,2.1 ; @13.6,5.6,2.3,2.1 ; @5.2,3,2.4,2.2 ; @10.8,3,2.4,2.2 ; @8,2.2,2.6,2.2 ; 2.5,4 13.5,4 13.5,6.3 2.5,6.3"
                                                    " ; S 1.4 8,5 8,16 ; S 1.2 8,10.3 4.6,7 ; S 1.2 8,10.3 11.4,7" },
        Drawing { 0x1CEBD, Fit::Square, Sixteenths, "@4.9,9.7,4.9,5.8 ; @11.1,9.7,4.9,5.8 ; S 1 8,4.5 ~8.2,1.8 10.5,0.3" },
        Drawing { 0x1CEBE, Fit::Square, Sixteenths, "@5.5,11.3,4.2,4.2 ; S 1.3 6.8,7.5 ~8.5,2.5 14,0.8" },
        Drawing { 0x1CEBF, Fit::Square, Sixteenths, "S 1.3 8,4.6 ~10,2.4 12.2,2.6 ~15,3 15,6.5 ~15,9.5 8,14.4 ~1,9.5 1,6.5 ~1,3 3.8,2.6 ~6,2.4 8,4.6 ; S 1.2 8,4 ~8.6,1.6 10.5,0.2"
                                                    " ; @4.3,5.8,0.8,0.8 | @6.6,6.4,0.8,0.8 | @9.4,6.4,0.8,0.8 | @11.7,5.8,0.8,0.8 | @5.2,8.4,0.8,0.8 | @8,8.6,0.8,0.8 | @10.8,8.4,0.8,0.8"
                                                    " | @6.6,10.6,0.8,0.8 | @9.4,10.6,0.8,0.8 | @8,12.4,0.8,0.8 | @3.6,8,0.6,0.6 | @12.4,8,0.6,0.6 | @8,4.2,0.6,0.6" },
        Drawing { 0x1FBC0, Fit::Square, Sixteenths, "S 5.2 3.4,3.4 12.6,12.6 ; S 5.2 12.6,3.4 3.4,12.6 ; -S 2.8 3.4,3.4 12.6,12.6 ; -S 2.8 12.6,3.4 3.4,12.6" },
        Drawing { 0x1FBC4, Fit::Square, Sixteenths, "2,2 14,2 14,14 2,14 ; -A 1.7 8,5.7,2.2,1.9,300,150 ; -S 1.7 9.9,6.3 8,8 8,9.6 ; -F 7.1,10.8 8.9,10.8 8.9,12.6 7.1,12.6" },
        Drawing { 0x1FBC5, Fit::Square, Sixteenths, StickFigureHead },
        Drawing { 0x1FBC5, Fit::Square, Sixteenths, "S 1.3 8,4.4 8,10.2 ; 2.6,6.3 13.4,6.3 13.4,7.6 2.6,7.6 ; S 1.4 8,10 3,15 ; S 1.4 8,10 13,15" },
        Drawing { 0x1FBC6, Fit::Square, Sixteenths, StickFigureHead },
        Drawing { 0x1FBC6, Fit::Square, Sixteenths, "S 1.3 8,4.4 8,10.5 ; S 1.4 2.6,5 8,7.6 13.4,5 ; S 1.4 8,10.3 5,15.4 ; S 1.4 8,10.3 11,15.4" },
        Drawing { 0x1FBC7, Fit::Square, Sixteenths, StickFigureLeaning },
        Drawing { 0x1FBC8, Fit::Square, Sixteenths, StickFigureLeaning, {}, { 0, Mirror::Horizontal } },
        Drawing { 0x1FBC9, Fit::Square, Sixteenths, StickFigureHead },
        Drawing { 0x1FBC9, Fit::Square, Sixteenths, "S 1.3 8,4.4 8,7.6 ; 2.8,6.3 13.2,6.3 13.2,7.6 2.8,7.6 ; 8,7.6 13.6,13 2.4,13 ; -F 8,9.3 9.4,10.9 6.6,10.9"
                                                    " ; 6,13 7.3,13 7.3,15.4 6,15.4 | 8.7,13 10,13 10,15.4 8.7,15.4" },
        Drawing { 0x1FBFA, Fit::Square, Sixteenths, "P 8,8.5,5,6,270,90 ; 3,8.5 13,8.5 14.5,12 1.5,12 ; @8,13.4,1.5,1.3 ; @8,2.2,1,1 ; S 1 1.5,3.2 2.8,5.4 ; S 1 14.5,3.2 13.2,5.4" },

        // Pictures spanning several cells, each cell showing its part, in sixteenths of a cell's square.
        Drawing { 0x1CCA4, Fit::Picture, Sixteenths, SaucerHalves, { 0, 0 }, {}, { 2, 1 } },
        Drawing { 0x1CCA5, Fit::Picture, Sixteenths, SaucerHalves, { 1, 0 }, {}, { 2, 1 } },
        Drawing { 0x1CCA6, Fit::Picture, Sixteenths, FaceHead, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA6, Fit::Picture, Sixteenths, FaceRoundEyes, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA7, Fit::Picture, Sixteenths, FaceHead, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA7, Fit::Picture, Sixteenths, FaceRoundEyes, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA8, Fit::Picture, Sixteenths, FaceHead, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA8, Fit::Picture, Sixteenths, FaceDashEyes, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA9, Fit::Picture, Sixteenths, FaceHead, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCA9, Fit::Picture, Sixteenths, FaceDashEyes, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCAA, Fit::Picture, Sixteenths, FaceHead, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAA, Fit::Picture, Sixteenths, FaceSmile, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAB, Fit::Picture, Sixteenths, FaceHead, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAB, Fit::Picture, Sixteenths, FaceSmile, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAC, Fit::Picture, Sixteenths, FaceHead, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAC, Fit::Picture, Sixteenths, FaceStraightMouth, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAD, Fit::Picture, Sixteenths, FaceHead, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAD, Fit::Picture, Sixteenths, FaceStraightMouth, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAE, Fit::Picture, Sixteenths, FaceHead, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAE, Fit::Picture, Sixteenths, FaceOpenMouth, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAF, Fit::Picture, Sixteenths, FaceHead, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCAF, Fit::Picture, Sixteenths, FaceOpenMouth, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB0, Fit::Picture, Sixteenths, FaceHead, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB0, Fit::Picture, Sixteenths, FaceFrown, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB1, Fit::Picture, Sixteenths, FaceHead, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB1, Fit::Picture, Sixteenths, FaceFrown, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB2, Fit::Picture, Sixteenths, Television, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCB3, Fit::Picture, Sixteenths, Television, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCB4, Fit::Picture, Sixteenths, Television, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB5, Fit::Picture, Sixteenths, Television, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB6, Fit::Picture, Sixteenths, Microcomputer, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCB7, Fit::Picture, Sixteenths, Microcomputer, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCB8, Fit::Picture, Sixteenths, Microcomputer, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCB9, Fit::Picture, Sixteenths, Microcomputer, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCBA, Fit::Picture, Sixteenths, ChessKing, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCBB, Fit::Picture, Sixteenths, ChessKing, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCBC, Fit::Picture, Sixteenths, ChessKing, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCBD, Fit::Picture, Sixteenths, ChessKing, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCBE, Fit::Picture, Sixteenths, ChessQueen, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCBF, Fit::Picture, Sixteenths, ChessQueen, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCC0, Fit::Picture, Sixteenths, ChessQueen, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCC1, Fit::Picture, Sixteenths, ChessQueen, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCC2, Fit::Picture, Sixteenths, ChessRook, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCC3, Fit::Picture, Sixteenths, ChessRook, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCC4, Fit::Picture, Sixteenths, ChessRook, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCC5, Fit::Picture, Sixteenths, ChessRook, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCC6, Fit::Picture, Sixteenths, ChessBishop, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCC7, Fit::Picture, Sixteenths, ChessBishop, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCC8, Fit::Picture, Sixteenths, ChessBishop, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCC9, Fit::Picture, Sixteenths, ChessBishop, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCCA, Fit::Picture, Sixteenths, ChessKnight, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCCB, Fit::Picture, Sixteenths, ChessKnight, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCCC, Fit::Picture, Sixteenths, ChessKnight, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCCD, Fit::Picture, Sixteenths, ChessKnight, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCCE, Fit::Picture, Sixteenths, ChessPawn, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCCF, Fit::Picture, Sixteenths, ChessPawn, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCD0, Fit::Picture, Sixteenths, ChessPawn, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCD1, Fit::Picture, Sixteenths, ChessPawn, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCD2, Fit::Picture, Sixteenths, Knight, { 0, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCD3, Fit::Picture, Sixteenths, Knight, { 1, 0 }, {}, { 2, 2 } },
        Drawing { 0x1CCD4, Fit::Picture, Sixteenths, Knight, { 0, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CCD5, Fit::Picture, Sixteenths, Knight, { 1, 1 }, {}, { 2, 2 } },
        Drawing { 0x1CDE6, Fit::Picture, Sixteenths, PersonStanding, { 0, 0 }, {}, { 1, 2 } },
        Drawing { 0x1CDE7, Fit::Picture, Sixteenths, PersonStanding, { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDE8, Fit::Picture, Sixteenths, RunnerStriding, { 0, 0 }, {}, { 1, 2 } },
        Drawing { 0x1CDE9, Fit::Picture, Sixteenths, RunnerStriding, { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDEA, Fit::Picture, Sixteenths, RunnerStepping, { 0, 0 }, {}, { 1, 2 } },
        Drawing { 0x1CDEB, Fit::Picture, Sixteenths, RunnerStepping, { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDEC, Fit::Picture, Sixteenths, RunnerStriding, { 0, 0 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1CDED, Fit::Picture, Sixteenths, RunnerStriding, { 0, 1 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1CDEE, Fit::Picture, Sixteenths, RunnerStepping, { 0, 0 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1CDEF, Fit::Picture, Sixteenths, RunnerStepping, { 0, 1 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1CDF0, Fit::Picture, Sixteenths, RunnerTop, { 0, 0 }, {}, { 1, 2 } },
        Drawing { 0x1CDF1, Fit::Picture, Sixteenths, "0,16 12,16 12,22 8,22 8,32 4,32 4,20 0,20", { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDF2, Fit::Picture, Sixteenths, "0,16 16,16 16,18 12,18 12,26 4,26 4,18 0,18", { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDF3, Fit::Picture, Sixteenths, "0,16 12,16 12,22 8,22 8,32 4,32 4,20 0,20", { 0, 1 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1CDF4, Fit::Picture, Sixteenths, "4,16 12,16 12,32 4,32", { 0, 1 }, {}, { 1, 2 } },
        Drawing { 0x1CDF6, Fit::Picture, Sixteenths, Robot, { 0, 0 }, {}, { 1, 2 } },
        Drawing { 0x1CDF7, Fit::Picture, Sixteenths, Robot, { 0, 0 }, { 0, Mirror::Horizontal }, { 1, 2 } },
        Drawing { 0x1FBB2, Fit::Picture, Sixteenths, RunningMan, { 0, 0 }, {}, { 2, 1 } },
        Drawing { 0x1FBB3, Fit::Picture, Sixteenths, RunningMan, { 1, 0 }, {}, { 2, 1 } },
        Drawing { 0x1FBC1, Fit::Picture, Sixteenths, PointingIndex, { 0, 0 }, {}, { 3, 1 } },
        Drawing { 0x1FBC2, Fit::Picture, Sixteenths, PointingIndex, { 1, 0 }, {}, { 3, 1 } },
        Drawing { 0x1FBC3, Fit::Picture, Sixteenths, PointingIndex, { 2, 0 }, {}, { 3, 1 } },
    };
    // clang-format on

    void paintDrawing(Canvas& canvas, char32_t codepoint)
    {
        for (auto const& drawing: Drawings)
            if (drawing.codepoint == codepoint)
                drawPath(canvas,
                         drawing.fit == Fit::Picture
                             ? pictureFrame(canvas.size(), drawing)
                             : Placement { .frame = canvas.frame(drawing.fit, drawing.orientation),
                                           .grid = drawing.grid,
                                           .offset = drawing.offset },
                         drawing.path);
    }

    // clang-format off
    /// U+1CCD6..U+1CCF9: the strokes of the outlined Latin capital letters A to Z and digits 0 to 9,
    /// in a box six wide and ten high.
    constexpr auto OutlinedCharacters = std::array<std::string_view, 36> {
        "S 0,10 3,0 6,10 ; S 1,6.7 5,6.7",                                                     // A
        "S 3.5,0 0,0 0,10 3.5,10 ; S 0,5 3.5,5 ; A 3.5,2.5,2.5,2.5,0,90 ; A 3.5,7.5,2.5,2.5,0,90", // B
        "A 3,5,3,5,180,140",                                                                   // C
        "S 2,0 0,0 0,10 2,10 ; A 2,5,4,5,0,90",                                                // D
        "S 6,0 0,0 0,10 6,10 ; S 0,5 4.5,5",                                                   // E
        "S 6,0 0,0 0,10 ; S 0,5 4.5,5",                                                        // F
        "A 3,5,3,5,180,140 ; S 3.5,5.5 6,5.5 6,8.5",                                           // G
        "S 0,0 0,10 ; S 6,0 6,10 ; S 0,5 6,5",                                                 // H
        "S 3,0 3,10 ; S 1,0 5,0 ; S 1,10 5,10",                                                // I
        "S 5,0 5,7 ; A 2.5,7,2.5,3,90,90",                                                     // J
        "S 0,0 0,10 ; S 6,0 0,6 ; S 2,4.2 6,10",                                               // K
        "S 0,0 0,10 6,10",                                                                     // L
        "S 0,10 0,0 3,6 6,0 6,10",                                                             // M
        "S 0,10 0,0 6,10 6,0",                                                                 // N
        "A 3,5,3,5,0,180",                                                                     // O
        "S 0,10 0,0 3.5,0 ; S 0,5.5 3.5,5.5 ; A 3.5,2.75,2.5,2.75,0,90",                       // P
        "A 3,5,3,5,0,180 ; S 3.5,7 6,10.5",                                                    // Q
        "S 0,10 0,0 3.5,0 ; S 0,5.5 3.5,5.5 ; A 3.5,2.75,2.5,2.75,0,90 ; S 3,5.5 6,10",        // R
        "A 3,2.5,3,2.5,210,120 ; A 3,7.5,3,2.5,30,120",                                        // S
        "S 0,0 6,0 ; S 3,0 3,10",                                                              // T
        "S 0,0 0,7 ; S 6,0 6,7 ; A 3,7,3,3,90,90",                                             // U
        "S 0,0 3,10 6,0",                                                                      // V
        "S 0,0 1.5,10 3,4 4.5,10 6,0",                                                         // W
        "S 0,0 6,10 ; S 6,0 0,10",                                                             // X
        "S 0,0 3,5 6,0 ; S 3,5 3,10",                                                          // Y
        "S 0,0 6,0 0,10 6,10",                                                                 // Z
        "A 3,5,2.3,5,0,180 ; S 4.3,2 1.7,8",                                                   // 0
        "S 1,2 3.5,0 3.5,10 ; S 1,10 6,10",                                                    // 1
        "A 3,3,3,3,285,105 ; S 5.6,4.5 0,10 6,10",                                             // 2
        "A 3,2.5,3,2.5,325,125 ; A 3,7.5,3,2.5,35,125",                                        // 3
        "S 4.5,10 4.5,0 0,7 6,7",                                                              // 4
        "S 5.5,0 0.5,0 0,4.5 ; A 3,6.8,3,3.2,5,135",                                           // 5
        "A 3,6.8,3,3.2,0,180 ; A 4,6.8,4,6.8,235,55",                                          // 6
        "S 0,0 6,0 2,10",                                                                      // 7
        "A 3,2.5,2.6,2.5,0,180 ; A 3,7.4,3,2.6,0,180",                                         // 8
        "A 3,3.2,3,3.2,0,180 ; A 2,3.2,4,6.8,55,55",                                           // 9
    };
    // clang-format on

    /// U+1CCD6..U+1CCF9: letters and digits drawn as a thick stroke with a thin one cut out of it.
    void paintOutlinedCharacter(Canvas& canvas, char32_t codepoint)
    {
        auto const place = Placement { .frame = canvas.frame(Fit::Letter),
                                       .grid = Vec { .x = 6, .y = 10 },
                                       .offset = Vec {} };
        auto const strokes = OutlinedCharacters.at(codepoint - 0x1CCD6);
        drawPath(canvas, place, strokes, Pen { .width = 3 * canvas.stroke(), .ink = Ink::Paint });
        drawPath(canvas, place, strokes, Pen { .width = canvas.stroke(), .ink = Ink::Erase });
    }

    // }}}
    // {{{ circles

    /// How an arc's unit radii become pixels.
    enum class RadiusScale : uint8_t
    {
        /// Relative to the cell's width and height: an ellipse that tiles with its neighbours.
        Cell = 0,
        /// Relative to the cell's width on both axes: a true circle.
        Round,
    };

    enum class ArcFill : uint8_t
    {
        Outline = 0,
        Solid,
    };

    /// A part of a circle or ellipse, centred anywhere relative to the unit cell.
    struct ArcPart
    {
        char32_t codepoint = 0;
        Vec center;
        Vec radii;                             ///< Outer radii, in units of RadiusScale.
        double direction = 0.0;                ///< Degrees; 0 = right, 90 = down.
        double halfSweep = 0.0;                ///< Degrees to either side of the direction.
        RadiusScale scale = RadiusScale::Cell; ///< How the radii become pixels.
        ArcFill fill = ArcFill::Outline;       ///< Whether the part is stroked or filled.
    };

    // clang-format off
    constexpr auto ArcParts = std::array {
        // A circle spanning a 4×4 block of cells, one twelfth per cell, around a circle spanning the
        // 2×2 cells in its middle, one quarter per cell.
        ArcPart { 0x1CC30, {  2,  2 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC31, {  1,  2 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC32, {  0,  2 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC33, { -1,  2 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC34, {  2,  1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC35, {  1,  1 }, { 1, 1 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC36, {  0,  1 }, { 1, 1 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC37, { -1,  1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC38, {  2,  0 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC39, {  1,  0 }, { 1, 1 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3A, {  0,  0 }, { 1, 1 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3B, { -1,  0 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3C, {  2, -1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3D, {  1, -1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3E, {  0, -1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CC3F, { -1, -1 }, { 2, 2 }, 0, 180, RadiusScale::Cell, ArcFill::Outline },
        // Halves of circles and ellipses that close up with the neighbouring cell.
        ArcPart { 0x1CE00, {  0, .5 }, { .45, .5 },   0, 90, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CE00, {  1, .5 }, { .45, .5 }, 180, 90, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CE01, { .5,  0 }, { .5, .45 },  90, 90, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CE01, { .5,  1 }, { .5, .45 }, 270, 90, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CE0B, {  1, .5 }, { 1, .5 },   180, 90, RadiusScale::Cell, ArcFill::Outline },
        ArcPart { 0x1CE0C, {  0, .5 }, { 1, .5 },     0, 90, RadiusScale::Cell, ArcFill::Outline },
        // Justified half and quarter circles, flat side on the named edge.
        ArcPart { 0x1FBE0, { .5,  0 }, { .5, .5 },  90, 90, RadiusScale::Round, ArcFill::Outline },
        ArcPart { 0x1FBE1, {  1, .5 }, { .5, .5 }, 180, 90, RadiusScale::Round, ArcFill::Outline },
        ArcPart { 0x1FBE2, { .5,  1 }, { .5, .5 }, 270, 90, RadiusScale::Round, ArcFill::Outline },
        ArcPart { 0x1FBE3, {  0, .5 }, { .5, .5 },   0, 90, RadiusScale::Round, ArcFill::Outline },
        ArcPart { 0x1FBE8, { .5,  0 }, { .5, .5 },  90, 90, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBE9, {  1, .5 }, { .5, .5 }, 180, 90, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBEA, { .5,  1 }, { .5, .5 }, 270, 90, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBEB, {  0, .5 }, { .5, .5 },   0, 90, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBEC, {  1,  0 }, { .5, .5 }, 135, 45, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBED, {  0,  1 }, { .5, .5 }, 315, 45, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBEE, {  1,  1 }, { .5, .5 }, 225, 45, RadiusScale::Round, ArcFill::Solid },
        ArcPart { 0x1FBEF, {  0,  0 }, { .5, .5 },  45, 45, RadiusScale::Round, ArcFill::Solid },
    };
    // clang-format on

    void paintArcs(Canvas& canvas, char32_t codepoint)
    {
        auto const frame = canvas.frame(Fit::Cell);
        auto const size = canvas.size();
        auto const width = unbox<double>(size.width);
        auto const height = unbox<double>(size.height);
        auto const stroke = canvas.stroke();
        for (auto const& part: ArcParts)
        {
            if (part.codepoint != codepoint)
                continue;
            auto const center = frame(part.center.x, part.center.y);
            auto const radii = part.scale == RadiusScale::Cell
                                   ? Vec { .x = part.radii.x * width, .y = part.radii.y * height }
                                   : Vec { .x = part.radii.x * width, .y = part.radii.y * width };
            switch (part.fill)
            {
                case ArcFill::Outline:
                    canvas.arc(center,
                               Vec { .x = radii.x - (stroke / 2), .y = radii.y - (stroke / 2) },
                               part.direction,
                               part.halfSweep,
                               stroke);
                    break;
                case ArcFill::Solid: canvas.pie(center, radii, part.direction, part.halfSweep); break;
            }
        }
    }

    // }}}
    // {{{ fill patterns

    /// Distance of v from the nearest multiple of period, as a fraction of the period.
    [[nodiscard]] double phase(double v, double period) noexcept
    {
        auto const f = (v / period) - std::floor(v / period);
        return std::abs(f - 0.5);
    }

    /// U+1CC40..U+1CC47: fills that tile seamlessly across cells.
    void paintFillPattern(Canvas& canvas, char32_t codepoint)
    {
        auto const bar = [](double v, double period, double thickness) {
            return phase(v, period) < thickness / period / 2;
        };
        switch (codepoint)
        {
            case 0x1CC40: canvas.where([&](double, double y) { return bar(y, .5, .14); }); break;
            case 0x1CC41: canvas.where([&](double x, double) { return bar(x, .5, .14); }); break;
            case 0x1CC42:
                canvas.where([&](double x, double y) { return bar(x, .5, .14) || bar(y, .5, .14); });
                break;
            case 0x1CC43:
                canvas.where([&](double x, double y) { return bar(x + y, .5, .16) || bar(x - y, .5, .16); });
                break;
            case 0x1CC44: canvas.where([&](double x, double) { return bar(x, .25, .11); }); break;
            case 0x1CC45: canvas.where([&](double, double y) { return bar(y, .25, .11); }); break;
            default: {
                // Two speckle frames that interleave: each lights the dots the other leaves dark.
                auto const frame = canvas.frame(Fit::Cell);
                auto const radius = 0.08 * unbox<double>(canvas.size().width);
                auto const shift = codepoint == 0x1CC47 ? 0.25 : 0.0;
                for (auto const row: std::views::iota(0, 4))
                    for (auto const column: std::views::iota(0, 2))
                    {
                        auto const x = 0.125 + (0.5 * column) + ((row % 2) * 0.25) + shift;
                        canvas.ellipse(frame(x - std::floor(x), 0.125 + (0.25 * row)),
                                       Vec { .x = radius, .y = radius });
                    }
                break;
            }
        }
    }

    // }}}
    // {{{ electrical and logic symbols

    /// Samples a quadratic Bézier curve, in unit space, into a pixel polyline.
    [[nodiscard]] std::vector<Vec> bezier(Frame const& frame, Vec from, Vec control, Vec to)
    {
        constexpr auto Steps = 24;
        auto points = std::vector<Vec> {};
        points.reserve(Steps + 1);
        for (auto const step: std::views::iota(0, Steps + 1))
        {
            auto const t = static_cast<double>(step) / Steps;
            auto const u = 1.0 - t;
            points.push_back(frame((u * u * from.x) + (2 * u * t * control.x) + (t * t * to.x),
                                   (u * u * from.y) + (2 * u * t * control.y) + (t * t * to.y)));
        }
        return points;
    }

    /// A filled arrowhead with its tip at `tip`, pointing away from `from`, in unit space.
    void arrowhead(Canvas& canvas, Frame const& frame, Vec from, Vec tip)
    {
        auto const dx = tip.x - from.x;
        auto const dy = tip.y - from.y;
        auto const length = std::hypot(dx, dy);
        auto const ux = dx / length;
        auto const uy = dy / length;
        auto const back = Vec { .x = tip.x - (ux * 0.22), .y = tip.y - (uy * 0.22) };
        canvas.polygon(mapped(frame,
                              std::array { tip,
                                           Vec { .x = back.x - (uy * 0.1), .y = back.y + (ux * 0.1) },
                                           Vec { .x = back.x + (uy * 0.1), .y = back.y - (ux * 0.1) } }));
    }

    /// A small open circle (an inversion bubble or a head) of a radius relative to the cell's shorter
    /// side, so it stays round and fits a square frame whatever the cell's shape.
    void bubble(Canvas& canvas, Frame const& frame, Vec center, double radius)
    {
        auto const pixels =
            radius * std::min(unbox<double>(canvas.size().width), unbox<double>(canvas.size().height));
        canvas.arc(frame(center.x, center.y), Vec { .x = pixels, .y = pixels }, 0, 180, canvas.stroke());
    }

    template <size_t N>
    void stroke(Canvas& canvas, Frame const& frame, std::array<Vec, N> const& points)
    {
        canvas.polyline(mapped(frame, points), canvas.stroke());
    }

    /// U+1CC0B..U+1CC0D: an inductor coil drawn across three cells, one third per cell.
    void paintInductor(Canvas& canvas, char32_t codepoint)
    {
        // A prolate trochoid with three loops, laid out over x = 0..3; each cell shows its third.
        constexpr auto Loops = 3;
        constexpr auto StepsPerLoop = 48;
        auto const offset = static_cast<double>(codepoint - 0x1CC0B);
        auto const frame = canvas.frame(Fit::Cell);
        auto const advance = 2.1 / (2 * Loops * std::numbers::pi);
        auto points = std::vector<Vec> { frame(0 - offset, .5) };
        for (auto const step: std::views::iota(0, (Loops * StepsPerLoop) + (StepsPerLoop / 2) + 1))
        {
            auto const t = (-std::numbers::pi / 2) + ((2 * std::numbers::pi * step) / StepsPerLoop);
            points.push_back(
                frame(0.45 + (advance * t) + (0.2 * std::sin(t)) - offset, 0.5 - (0.3 * std::cos(t))));
        }
        points.push_back(frame(3 - offset, .5));
        canvas.polyline(points, canvas.stroke());
    }

    void paintElectrical(Canvas& canvas, char32_t codepoint)
    {
        auto const cell = canvas.frame(Fit::Cell);
        switch (codepoint)
        {
            case 0x1CC00: // up-pointing go-kart
            case 0x1CC01: // right-pointing go-kart
            {
                auto const frame =
                    canvas.frame(Fit::Square, Orientation { .quarterTurns = codepoint - 0x1CC00u });
                stroke(canvas, frame, std::array { Vec { .5, .25 }, Vec { .5, .8 } });
                stroke(canvas, frame, std::array { Vec { .3, .25 }, Vec { .7, .25 } });
                stroke(canvas, frame, std::array { Vec { .3, .08 }, Vec { .3, .42 } });
                stroke(canvas, frame, std::array { Vec { .7, .08 }, Vec { .7, .42 } });
                stroke(canvas, frame, std::array { Vec { .12, .8 }, Vec { .88, .8 } });
                stroke(canvas, frame, std::array { Vec { .12, .62 }, Vec { .12, .96 } });
                stroke(canvas, frame, std::array { Vec { .88, .62 }, Vec { .88, .96 } });
                break;
            }
            case 0x1CC02: // left-pointing stick figure
            case 0x1CC03: // right-pointing stick figure
            case 0x1CC04: // down-pointing stick figure
            {
                // Drawn pointing down, head at the bottom, then turned.
                constexpr auto Turns = std::array { 1u, 3u, 0u };
                auto const frame =
                    canvas.frame(Fit::Square, Orientation { .quarterTurns = Turns[codepoint - 0x1CC02] });
                stroke(canvas, frame, std::array { Vec { .15, .02 }, Vec { .5, .36 }, Vec { .85, .02 } });
                stroke(canvas, frame, std::array { Vec { .5, .36 }, Vec { .5, .72 } });
                stroke(canvas, frame, std::array { Vec { .15, .55 }, Vec { .85, .55 } });
                bubble(canvas, frame, Vec { .5, .84 }, .12);
                break;
            }
            case 0x1CC05: // lower horizontal ruler segment
                stroke(canvas, cell, std::array { Vec { 0, .85 }, Vec { 1, .85 } });
                stroke(canvas, cell, std::array { Vec { .75, .68 }, Vec { .75, 1 } });
                break;
            case 0x1CC06: // right vertical ruler segment
                stroke(canvas, cell, std::array { Vec { .85, 0 }, Vec { .85, 1 } });
                stroke(canvas, cell, std::array { Vec { .65, .85 }, Vec { 1, .85 } });
                break;
            case 0x1CC07: // lower right ruler segment
                stroke(canvas, cell, std::array { Vec { 0, .85 }, Vec { 1, .85 } });
                stroke(canvas, cell, std::array { Vec { .85, 0 }, Vec { .85, 1 } });
                break;
            case 0x1CC08: // antenna
                stroke(canvas, cell, std::array { Vec { .5, 0 }, Vec { .5, 1 } });
                stroke(canvas, cell, std::array { Vec { .08, 0 }, Vec { .5, .45 }, Vec { .92, 0 } });
                break;
            case 0x1CC09: // horizontal resistor segment
                stroke(canvas,
                       cell,
                       std::array { Vec { 0, .45 }, Vec { .3, .2 }, Vec { .75, .7 }, Vec { 1, .45 } });
                break;
            case 0x1CC0A: // vertical resistor segment
                stroke(canvas,
                       cell,
                       std::array { Vec { .45, 0 }, Vec { .2, .3 }, Vec { .7, .75 }, Vec { .45, 1 } });
                break;
            case 0x1CC0E: // left-pointing diode
            case 0x1CC0F: // right-pointing diode
            {
                auto const frame = canvas.frame(
                    Fit::Cell,
                    Orientation { .mirror = codepoint == 0x1CC0F ? Mirror::Horizontal : Mirror::None });
                stroke(canvas, frame, std::array { Vec { 0, .5 }, Vec { .12, .5 } });
                stroke(canvas, frame, std::array { Vec { .12, .05 }, Vec { .12, .95 } });
                stroke(canvas,
                       frame,
                       std::array { Vec { .12, .5 }, Vec { .88, .08 }, Vec { .88, .92 }, Vec { .12, .5 } });
                stroke(canvas, frame, std::array { Vec { .88, .5 }, Vec { 1, .5 } });
                break;
            }
            case 0x1CC10: // NPN transistor: the emitter arrow points away from the base
                stroke(canvas, cell, std::array { Vec { .12, .05 }, Vec { .12, .95 } });
                stroke(canvas, cell, std::array { Vec { .12, .4 }, Vec { .6, 0 } });
                stroke(canvas, cell, std::array { Vec { .12, .6 }, Vec { .6, 1 } });
                arrowhead(canvas, cell, Vec { .12, .6 }, Vec { .55, .96 });
                break;
            case 0x1CC11: // PNP transistor: the emitter arrow points towards the base
                stroke(canvas, cell, std::array { Vec { .12, .05 }, Vec { .12, .95 } });
                stroke(canvas, cell, std::array { Vec { .12, .4 }, Vec { .6, 0 } });
                stroke(canvas, cell, std::array { Vec { .12, .6 }, Vec { .6, 1 } });
                arrowhead(canvas, cell, Vec { .6, 0 }, Vec { .2, .33 });
                break;
            case 0x1CC12: // receptacle
                stroke(canvas, cell, std::array { Vec { .05, .05 }, Vec { .45, .5 }, Vec { .05, .95 } });
                stroke(canvas, cell, std::array { Vec { .45, .5 }, Vec { 1, .5 } });
                break;
            case 0x1CC13: // horizontal capacitor
                stroke(canvas, cell, std::array { Vec { 0, .5 }, Vec { .4, .5 } });
                stroke(canvas, cell, std::array { Vec { .4, .18 }, Vec { .4, .82 } });
                stroke(canvas, cell, std::array { Vec { .6, .18 }, Vec { .6, .82 } });
                stroke(canvas, cell, std::array { Vec { .6, .5 }, Vec { 1, .5 } });
                break;
            case 0x1CC14: // vertical capacitor
                stroke(canvas, cell, std::array { Vec { .5, 0 }, Vec { .5, .4 } });
                stroke(canvas, cell, std::array { Vec { .1, .4 }, Vec { .9, .4 } });
                stroke(canvas, cell, std::array { Vec { .1, .6 }, Vec { .9, .6 } });
                stroke(canvas, cell, std::array { Vec { .5, .6 }, Vec { .5, 1 } });
                break;
            case 0x1CC15: // logic gate OR
                canvas.polyline(bezier(cell, Vec { .05, .05 }, Vec { .35, .5 }, Vec { .05, .95 }),
                                canvas.stroke());
                canvas.polyline(bezier(cell, Vec { .05, .05 }, Vec { .65, .05 }, Vec { .95, .5 }),
                                canvas.stroke());
                canvas.polyline(bezier(cell, Vec { .05, .95 }, Vec { .65, .95 }, Vec { .95, .5 }),
                                canvas.stroke());
                break;
            case 0x1CC16: // logic gate AND
            {
                auto const width = unbox<double>(canvas.size().width);
                auto const height = unbox<double>(canvas.size().height);
                stroke(canvas,
                       cell,
                       std::array { Vec { .5, .05 }, Vec { .05, .05 }, Vec { .05, .95 }, Vec { .5, .95 } });
                canvas.arc(cell(.5, .5), Vec { .x = .45 * width, .y = .45 * height }, 0, 90, canvas.stroke());
                break;
            }
            case 0x1CC17: // logic gate inverted inputs
                stroke(canvas, cell, std::array { Vec { 0, .12 }, Vec { .7, .12 } });
                stroke(canvas, cell, std::array { Vec { 0, .88 }, Vec { .7, .88 } });
                bubble(canvas, cell, Vec { .82, .12 }, .12);
                bubble(canvas, cell, Vec { .82, .88 }, .12);
                break;
            case 0x1CC18: // logic gate inverted output
                bubble(canvas, cell, Vec { .18, .5 }, .12);
                stroke(canvas, cell, std::array { Vec { .3, .5 }, Vec { 1, .5 } });
                break;
            case 0x1CC19: // logic gate buffer
                stroke(canvas, cell, std::array { Vec { 0, .5 }, Vec { .45, .5 } });
                stroke(canvas,
                       cell,
                       std::array { Vec { .45, .1 }, Vec { .95, .5 }, Vec { .45, .9 }, Vec { .45, .1 } });
                break;
            default: // logic gate buffer with inverted input
                bubble(canvas, cell, Vec { .14, .5 }, .12);
                stroke(canvas, cell, std::array { Vec { .26, .5 }, Vec { .45, .5 } });
                stroke(canvas,
                       cell,
                       std::array { Vec { .45, .1 }, Vec { .95, .5 }, Vec { .45, .9 }, Vec { .45, .1 } });
                break;
        }
    }

    // }}}
    // {{{ sprites

    /// An 8×8 sprite, '#' lit, top row first.
    using Bitmap = std::array<std::string_view, 8>;

    struct Sprite
    {
        char32_t codepoint = 0;
        Fit fit = Fit::Cell;
        Mirror mirror = Mirror::None;
        Bitmap rows {};
        int half = 0; ///< For Fit::Picture, a sprite one cell above another: 0 the top, 1 the bottom.
    };

    // clang-format off
    constexpr auto RobotTopLeft = Bitmap {
        ".######.",
        ".#..####",
        ".######.",
        "...##...",
        "..#####.",
        ".######.",
        "#..####.",
        "#..####.",
    };
    constexpr auto RobotBottomLeft = Bitmap {
        ".######.",
        ".######.",
        "..##.##.",
        "..##.##.",
        "..##.##.",
        "..##.##.",
        "..##.##.",
        "####.###",
    };
    constexpr auto AlienCrab = Bitmap {
        ".#....#.",
        "..#..#..",
        ".######.",
        "##.##.##",
        "########",
        "#.####.#",
        "#.#..#.#",
        "...##.##",
    };

    constexpr auto Sprites = std::array {
        Sprite { 0x1CC4C, Fit::Square, Mirror::None, Bitmap {   // alien monster open jaws
            "..####..",
            ".######.",
            "##.##.##",
            "########",
            "..#..#..",
            ".#.##.#.",
            "#......#",
            ".#....#.",
        } },
        Sprite { 0x1CC4D, Fit::Square, Mirror::None, Bitmap {   // alien monster closed jaws
            "..####..",
            ".######.",
            "##.##.##",
            "########",
            ".##..##.",
            "..#..#..",
            "..#..#..",
            ".##..##.",
        } },
        Sprite { 0x1CC4E, Fit::Square, Mirror::None, Bitmap {   // alien squid open tentacles
            "...##...",
            "..####..",
            ".######.",
            "##.##.##",
            "########",
            "..#..#..",
            ".#.##.#.",
            "#.#..#.#",
        } },
        Sprite { 0x1CC4F, Fit::Square, Mirror::None, Bitmap {   // alien squid closed tentacles
            "...##...",
            "..####..",
            ".######.",
            "##.##.##",
            "########",
            ".#.##.#.",
            "#......#",
            ".#....#.",
        } },
        Sprite { 0x1CC50, Fit::Square, Mirror::None, AlienCrab },        // alien crab stepping right
        Sprite { 0x1CC51, Fit::Square, Mirror::Horizontal, AlienCrab },  // alien crab stepping left
        Sprite { 0x1CC52, Fit::Square, Mirror::None, Bitmap {   // alien spider crouching
            "........",
            "........",
            "..####..",
            ".######.",
            "##.##.##",
            "########",
            "#.#..#.#",
            "#.#..#.#",
        } },
        Sprite { 0x1CC53, Fit::Square, Mirror::None, Bitmap {   // alien spider spread
            "#......#",
            ".#.##.#.",
            "..####..",
            ".#.##.#.",
            "########",
            "..####..",
            ".#....#.",
            "#......#",
        } },
        Sprite { 0x1CC54, Fit::Square, Mirror::None, Bitmap {   // alien monster step-1
            "..#..#..",
            "...##...",
            ".######.",
            "##.##.##",
            "########",
            ".######.",
            ".#....#.",
            "#......#",
        } },
        Sprite { 0x1CC55, Fit::Square, Mirror::None, Bitmap {   // alien monster step-2
            "..#..#..",
            "#..##..#",
            "#######.",
            "##.##.##",
            "########",
            ".######.",
            "..#..#..",
            ".##..##.",
        } },
        Sprite { 0x1CC5A, Fit::Picture, Mirror::None, RobotTopLeft, 0 },        // top half left-facing robot
        Sprite { 0x1CC5B, Fit::Picture, Mirror::None, Bitmap {  // top half forward-facing robot
            ".######.",
            ".#.##.#.",
            ".######.",
            "...##...",
            ".######.",
            "########",
            "##.##.##",
            "##.##.##",
        }, 0 },
        Sprite { 0x1CC5C, Fit::Picture, Mirror::Horizontal, RobotTopLeft, 0 },  // top half right-facing robot
        Sprite { 0x1CC5D, Fit::Picture, Mirror::None, RobotBottomLeft, 1 },     // bottom half left-facing robot
        Sprite { 0x1CC5E, Fit::Picture, Mirror::None, Bitmap {  // bottom half forward-facing robot
            "########",
            ".######.",
            ".##..##.",
            ".##..##.",
            ".##..##.",
            ".##..##.",
            ".##..##.",
            "###..###",
        }, 1 },
        Sprite { 0x1CC5F, Fit::Picture, Mirror::Horizontal, RobotBottomLeft, 1 }, // bottom half right-facing robot
    };
    // clang-format on

    void paintSprite(Canvas& canvas, char32_t codepoint)
    {
        for (auto const& sprite: Sprites)
        {
            if (sprite.codepoint != codepoint)
                continue;
            auto const orientation = Orientation { .mirror = sprite.mirror };
            // A two-cell sprite is one picture of 8×16 square pixels, each cell showing its half.
            auto const isHalf = sprite.fit == Fit::Picture;
            auto const frame =
                isHalf
                    ? pictureFrame(canvas.size(),
                                   Drawing { .fit = Fit::Picture,
                                             .path = {},
                                             .offset = Vec { .x = 0, .y = static_cast<double>(sprite.half) },
                                             .orientation = orientation,
                                             .span = Vec { .x = 1, .y = 2 } })
                          .frame
                    : canvas.frame(sprite.fit, orientation);
            auto const rowsTall = isHalf ? 16.0 : 8.0;
            auto const firstRow = isHalf ? 8 * sprite.half : 0;
            for (auto const row: std::views::iota(0, 8))
                for (auto const column: std::views::iota(0, 8))
                    if (sprite.rows.at(static_cast<size_t>(row)).at(static_cast<size_t>(column)) == '#')
                        block(canvas,
                              frame,
                              Vec { .x = column / 8.0, .y = (firstRow + row) / rowsTall },
                              Vec { .x = (column + 1) / 8.0, .y = (firstRow + row + 1) / rowsTall });
        }
    }

    /// A saucer with its rim centred at the given height.
    void saucer(Canvas& canvas, Frame const& frame, double y)
    {
        canvas.ellipse(frame(.5, y), frame.radii(.46, .13));
        canvas.pie(frame(.5, y), frame.radii(.3, .24), frame.angle(270), 90);
        rectangle(canvas, frame, Vec { .x = .35, .y = y - .15 }, Vec { .x = .45, .y = y - .05 }, Ink::Erase);
        rectangle(canvas, frame, Vec { .x = .55, .y = y - .15 }, Vec { .x = .65, .y = y - .05 }, Ink::Erase);
    }

    /// The pictures of U+1CC48..U+1CC7F that are drawn from shapes rather than sprites.
    void paintPicture(Canvas& canvas, char32_t codepoint)
    {
        auto const square = canvas.frame(Fit::Square);
        auto const thick = 2 * canvas.stroke();
        switch (codepoint)
        {
            case 0x1CC48: // left-facing bassinet
            case 0x1CC49: // right-facing bassinet
            {
                auto const frame = canvas.frame(
                    Fit::Square,
                    Orientation { .mirror = codepoint == 0x1CC49 ? Mirror::Horizontal : Mirror::None });
                canvas.polygon(mapped(frame,
                                      std::array { Vec { .02, .55 },
                                                   Vec { .98, .55 },
                                                   Vec { .92, .72 },
                                                   Vec { .8, .8 },
                                                   Vec { .2, .8 },
                                                   Vec { .08, .72 } }));
                canvas.polyline(
                    mapped(frame, std::array { Vec { .1, .55 }, Vec { .12, .2 }, Vec { .48, .55 } }), thick);
                break;
            }
            case 0x1CC4A: // flying saucer with beams
                saucer(canvas, square, .3);
                canvas.line(square(.3, .42), square(.12, .95), thick);
                canvas.line(square(.43, .44), square(.38, .95), thick);
                canvas.line(square(.57, .44), square(.62, .95), thick);
                canvas.line(square(.7, .42), square(.88, .95), thick);
                break;
            case 0x1CC4B: // flying saucer without beams
                saucer(canvas, square, .55);
                break;
            case 0x1CC56: // left-pointing rocket ship
            case 0x1CC57: // up-pointing rocket ship
            case 0x1CC58: // right-pointing rocket ship
            case 0x1CC59: // down-pointing rocket ship
            {
                auto const frame =
                    canvas.frame(Fit::Square, Orientation { .quarterTurns = codepoint - 0x1CC56u });
                canvas.polygon(mapped(frame,
                                      std::array { Vec { 0, .5 },
                                                   Vec { .22, .36 },
                                                   Vec { .7, .36 },
                                                   Vec { .94, .06 },
                                                   Vec { 1, .14 },
                                                   Vec { .84, .5 },
                                                   Vec { 1, .86 },
                                                   Vec { .94, .94 },
                                                   Vec { .7, .64 },
                                                   Vec { .22, .64 } }));
                break;
            }
            case 0x1CC60: // left-pointing atomic bomb
            case 0x1CC61: // up-pointing atomic bomb
            case 0x1CC62: // right-pointing atomic bomb
            case 0x1CC63: // down-pointing atomic bomb
            {
                auto const frame =
                    canvas.frame(Fit::Square, Orientation { .quarterTurns = codepoint - 0x1CC60u });
                canvas.ellipse(frame(.42, .5), frame.radii(.38, .3));
                canvas.polygon(mapped(
                    frame,
                    std::array { Vec { .66, .36 }, Vec { .96, .18 }, Vec { .96, .82 }, Vec { .66, .64 } }));
                rectangle(canvas, frame, Vec { .x = .84, .y = .42 }, Vec { .x = 1, .y = .58 }, Ink::Erase);
                break;
            }
            case 0x1CC64: // mushroom cloud
            {
                constexpr auto Puffs = std::array {
                    std::array { .24, .24, .15 }, std::array { .44, .16, .17 }, std::array { .64, .18, .16 },
                    std::array { .82, .26, .13 }, std::array { .52, .32, .16 }, std::array { .5, .48, .07 },
                    std::array { .46, .6, .07 },  std::array { .52, .72, .07 }, std::array { .47, .84, .07 },
                    std::array { .5, .94, .06 },
                };
                for (auto const& [x, y, r]: Puffs)
                    canvas.ellipse(square(x, y), square.radii(r, r));
                break;
            }
            case 0x1CC65: // left-pointing rifle
            case 0x1CC66: // up-pointing rifle
            case 0x1CC67: // right-pointing rifle
            case 0x1CC68: // down-pointing rifle
            {
                constexpr auto Orientations = std::array {
                    Orientation {},
                    Orientation { .quarterTurns = 1 },
                    Orientation { .mirror = Mirror::Horizontal },
                    Orientation { .quarterTurns = 3 },
                };
                auto const frame = canvas.frame(Fit::Square, Orientations[codepoint - 0x1CC65]);
                rectangle(canvas, frame, Vec { .x = 0, .y = .3 }, Vec { .x = 1, .y = .4 });
                rectangle(canvas, frame, Vec { .x = .05, .y = .22 }, Vec { .x = .12, .y = .3 });
                canvas.polygon(mapped(frame,
                                      std::array { Vec { .62, .4 },
                                                   Vec { 1, .4 },
                                                   Vec { 1, .74 },
                                                   Vec { .84, .74 },
                                                   Vec { .8, .52 },
                                                   Vec { .62, .52 } }));
                canvas.arc(frame(.5, .4), frame.radii(.1, .1), frame.angle(90), 90, canvas.stroke());
                break;
            }
            case 0x1CC69: // eight rays inward
            case 0x1CC6A: // eight rays outward
            {
                auto const [inner, outer] =
                    codepoint == 0x1CC69 ? std::pair { .1, .26 } : std::pair { .3, .48 };
                for (auto const ray: std::views::iota(0, 8))
                {
                    auto const angle = ray * std::numbers::pi / 4;
                    canvas.line(square(.5 + (inner * std::cos(angle)), .5 + (inner * std::sin(angle))),
                                square(.5 + (outer * std::cos(angle)), .5 + (outer * std::sin(angle))),
                                thick);
                }
                break;
            }
            case 0x1CC6B: // black large circle minus left quarter section
            case 0x1CC6C: // black large circle minus upper quarter section
            case 0x1CC6D: // black large circle minus right quarter section
            case 0x1CC6E: // black large circle minus lower quarter section
            {
                constexpr auto Missing = std::array { 180.0, 270.0, 0.0, 90.0 };
                canvas.pie(square(.5, .5), square.radii(.5, .5), Missing[codepoint - 0x1CC6B] + 180, 135);
                break;
            }
            case 0x1CC6F: // black neutral face
                canvas.ellipse(square(.5, .5), square.radii(.38, .38));
                canvas.ellipse(square(.38, .4), square.radii(.05, .05), Ink::Erase);
                canvas.ellipse(square(.62, .4), square.radii(.05, .05), Ink::Erase);
                rectangle(canvas, square, Vec { .x = .38, .y = .6 }, Vec { .x = .62, .y = .65 }, Ink::Erase);
                break;
            default: break;
        }
    }

    /// U+1CC70..U+1CC77: snake heads, open then closed mouths, each left, up, right, down.
    void paintSnakeHead(Canvas& canvas, char32_t codepoint)
    {
        constexpr auto Orientations = std::array {
            Orientation {},
            Orientation { .quarterTurns = 1 },
            Orientation { .mirror = Mirror::Horizontal },
            Orientation { .quarterTurns = 3 },
        };
        auto const index = static_cast<unsigned>(codepoint - 0x1CC70);
        auto const frame = canvas.frame(Fit::Square, Orientations[index % 4]);
        canvas.ellipse(frame(.5, .5), frame.radii(.45, .45));
        rectangle(canvas, frame, Vec { .x = .8, .y = .4 }, Vec { .x = 1, .y = .6 });
        canvas.ellipse(frame(.42, .27), frame.radii(.07, .07), Ink::Erase);
        if (index < 4)
            canvas.pie(frame(.5, .5), frame.radii(.5, .5), frame.angle(180), 32, Ink::Erase);
    }

    /// U+1CC78..U+1CC7B: energy waves, left, up, right, down: a crescent open behind it.
    void paintEnergyWave(Canvas& canvas, char32_t codepoint)
    {
        auto const frame = canvas.frame(Fit::Cell, Orientation { .quarterTurns = codepoint - 0x1CC78u });
        rectangle(canvas, frame, Vec { .x = .5, .y = 0 }, Vec { .x = 1, .y = 1 });
        canvas.ellipse(frame(.5, .5), frame.radii(.5, .5));
        canvas.ellipse(frame(.78, .5), frame.radii(.3, .3), Ink::Erase);
        rectangle(canvas, frame, Vec { .x = .78, .y = .2 }, Vec { .x = 1, .y = .8 }, Ink::Erase);
    }

    /// U+1CC7C..U+1CC7F: square spirals winding inwards from the top left, top right, bottom
    /// right and bottom left corner.
    void paintSquareSpiral(Canvas& canvas, char32_t codepoint)
    {
        constexpr auto Band = 1.0 / 11;
        auto const frame = canvas.frame(Fit::Cell, Orientation { .quarterTurns = codepoint - 0x1CC7Cu });
        auto left = Band / 2;
        auto top = Band / 2;
        auto right = 1 - (Band / 2);
        auto bottom = 1 - (Band / 2);
        auto path = std::vector<Vec> { Vec { .x = left, .y = top } };
        for ([[maybe_unused]] auto const lap: std::views::iota(0, 4))
        {
            if (right <= left)
                break;
            path.push_back(Vec { .x = right, .y = top });
            path.push_back(Vec { .x = right, .y = bottom });
            path.push_back(Vec { .x = left, .y = bottom });
            top += 2 * Band;
            path.push_back(Vec { .x = left, .y = top });
            left += 2 * Band;
            right -= 2 * Band;
            bottom -= 2 * Band;
        }
        for (auto const index: std::views::iota(size_t { 1 }, path.size()))
        {
            auto const& a = path[index - 1];
            auto const& b = path[index];
            rectangle(canvas,
                      frame,
                      Vec { .x = std::min(a.x, b.x) - (Band / 2), .y = std::min(a.y, b.y) - (Band / 2) },
                      Vec { .x = std::max(a.x, b.x) + (Band / 2), .y = std::max(a.y, b.y) + (Band / 2) });
        }
    }

    // }}}
    // {{{ dispatch

    using Painter = void (*)(Canvas&, char32_t);

    /// A run of codepoints drawn by one painter.
    struct GlyphRange
    {
        char32_t first = 0;
        char32_t last = 0;
        Painter paint = nullptr;
    };

    // clang-format off
    constexpr auto GlyphRanges = std::array {
        GlyphRange { 0x1FBB0, 0x1FBBC, &paintDrawing },
        GlyphRange { 0x1FBBD, 0x1FBBF, &paintNegative },
        GlyphRange { 0x1FBC0, 0x1FBCD, &paintDrawing },
        GlyphRange { 0x1FBCE, 0x1FBCF, &paintBlockRect },
        GlyphRange { 0x1FBD0, 0x1FBDF, &paintLines },
        GlyphRange { 0x1FBE0, 0x1FBE3, &paintArcs },
        GlyphRange { 0x1FBE4, 0x1FBE7, &paintBlockRect },
        GlyphRange { 0x1FBE8, 0x1FBEF, &paintArcs },
        GlyphRange { 0x1FBFA, 0x1FBFA, &paintDrawing },
        GlyphRange { 0x1CC00, 0x1CC0A, &paintElectrical },
        GlyphRange { 0x1CC0B, 0x1CC0D, &paintInductor },
        GlyphRange { 0x1CC0E, 0x1CC1A, &paintElectrical },
        GlyphRange { 0x1CC1B, 0x1CC20, &paintLines },
        GlyphRange { 0x1CC21, 0x1CC2F, &paintSeparatedQuadrant },
        GlyphRange { 0x1CC30, 0x1CC3F, &paintArcs },
        GlyphRange { 0x1CC40, 0x1CC47, &paintFillPattern },
        GlyphRange { 0x1CC48, 0x1CC4B, &paintPicture },
        GlyphRange { 0x1CC4C, 0x1CC55, &paintSprite },
        GlyphRange { 0x1CC56, 0x1CC59, &paintPicture },
        GlyphRange { 0x1CC5A, 0x1CC5F, &paintSprite },
        GlyphRange { 0x1CC60, 0x1CC6F, &paintPicture },
        GlyphRange { 0x1CC70, 0x1CC77, &paintSnakeHead },
        GlyphRange { 0x1CC78, 0x1CC7B, &paintEnergyWave },
        GlyphRange { 0x1CC7C, 0x1CC7F, &paintSquareSpiral },
        GlyphRange { 0x1CC80, 0x1CCD5, &paintDrawing },
        GlyphRange { 0x1CCD6, 0x1CCF9, &paintOutlinedCharacter },
        GlyphRange { 0x1CCFA, 0x1CCFC, &paintDrawing },
        GlyphRange { 0x1CD00, 0x1CDE5, &paintOctant },
        GlyphRange { 0x1CDE6, 0x1CDFF, &paintDrawing },
        GlyphRange { 0x1CE00, 0x1CE01, &paintArcs },
        GlyphRange { 0x1CE02, 0x1CE0A, &paintDrawing },
        GlyphRange { 0x1CE0B, 0x1CE0C, &paintArcs },
        GlyphRange { 0x1CE0D, 0x1CE15, &paintDrawing },
        GlyphRange { 0x1CE16, 0x1CE19, &paintLines },
        GlyphRange { 0x1CE1A, 0x1CE50, &paintDrawing },
        GlyphRange { 0x1CE51, 0x1CE8F, &paintSeparatedSextant },
        GlyphRange { 0x1CE90, 0x1CE9F, &paintSixteenth },
        GlyphRange { 0x1CEA0, 0x1CEAF, &paintBlockRect },
        GlyphRange { 0x1CEB0, 0x1CEB3, &paintDrawing },
        GlyphRange { 0x1CEBA, 0x1CEBF, &paintDrawing },
    };
    // clang-format on

    [[nodiscard]] GlyphRange const* findRange(char32_t codepoint) noexcept
    {
        // Asked for every cell of ordinary text too, so most codepoints leave before the table.
        if ((codepoint < 0x1CC00 || 0x1CEBF < codepoint) && (codepoint < 0x1FB00 || 0x1FBFF < codepoint))
            return nullptr;
        auto const it = std::ranges::find_if(GlyphRanges, [codepoint](GlyphRange const& range) {
            return range.first <= codepoint && codepoint <= range.last;
        });
        return it != GlyphRanges.end() ? &*it : nullptr;
    }

    // }}}

} // namespace

bool isLegacyComputingGlyph(char32_t codepoint) noexcept
{
    return findRange(codepoint) != nullptr;
}

std::optional<atlas::Buffer> legacyComputingGlyph(char32_t codepoint, ImageSize size, int lineThickness)
{
    auto const* range = findRange(codepoint);
    if (!range)
        return std::nullopt;
    auto canvas = Canvas { size, lineThickness };
    range->paint(canvas, codepoint);
    return canvas.take();
}

} // namespace vtrasterizer
