// SPDX-License-Identifier: Apache-2.0
//
// Display-gated end-to-end rendering tests: a REAL TerminalDisplay bound to a REAL TerminalSession
// (vtpty::ChannelPty-backed, live read loop) inside a real QQuickWindow, with frames forced through
// QQuickWindow::grabWindow(). This exercises the render stack no offscreen test can reach — the
// scene graph cannot stand up a render loop under the "offscreen" QPA platform (see ROADMAP.md) —
// so every case SKIPs unless CONTOUR_TEST_DISPLAY=1 opts into the session's real windowing system
// (test_main.cpp then leaves QT_QPA_PLATFORM alone; windows flash briefly while these run).
//
// Covered end-to-end: TerminalRenderNode + RhiRenderer pipeline construction and per-frame
// prepare/record, TerminalDisplay paint/sync/geometry/screen hooks, the display-coupled
// TerminalSession paths (attachDisplay with a live window, configureDisplay, posted GUI lambdas),
// helper.cpp's key/mouse/wheel event senders against a real display, the deferred screenshot
// readback, and the display+session+window teardown ordering.
//
// Two cases at the very bottom are the exception and run UNGATED: they need a display that never had a
// window (hence never had a render target), which the offscreen platform supplies perfectly well. See
// the teardown-lifetimes section there.

#include <contour/command/MenuBarTable.hpp>
#include <contour/config/Actions.hpp>
#include <contour/display/LatencyProbeDriver.hpp>
#include <contour/display/TerminalAccessible.hpp>
#include <contour/display/TerminalDisplay.hpp>
#include <contour/geometry/WindowGeometry.hpp>
#include <contour/input/MouseMapping.hpp>
#include <contour/session/FontControl.hpp>
#include <contour/session/TerminalSession.hpp>
#include <contour/session/TerminalSessionManager.hpp>
#include <contour/test/AppFixture.hpp>
#include <contour/test/DisplayHarness.hpp>
#include <contour/test/GuiTestFixtures.hpp>
#include <contour/test/PermissionFixtures.hpp>
#include <contour/test/QmlChromeStyle.hpp>
#include <contour/test/QmlMocks.hpp>
#include <contour/test/ScopedApplicationAttribute.hpp>
#include <contour/window/WindowController.hpp>

#include <vtbackend/core/Primitives.hpp>
#include <vtbackend/graphics/KittyPlaceholders.hpp>
#include <vtbackend/screen/GutterSettings.hpp>
#include <vtbackend/testing/TestHelpers.hpp>

#include <vtpty/ChannelPty.hpp>

#include <core/Base64.hpp>
#include <core/Environment.hpp>

#include <libunicode/convert.h>

#include <QtCore/QBuffer>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QRunnable>
#include <QtCore/QSemaphore>
#include <QtGui/QClipboard>
#include <QtGui/QCloseEvent>
#include <QtGui/QColor>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <ostream>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <QtTest/QTest>
#include <vthost/latency/EchoProtocol.hpp>
#include <vthost/latency/KeystrokeProbe.hpp>
#include <vtworkspace/Pane.hpp>
#include <vtworkspace/SessionModel.hpp>
#include <vtworkspace/Tab.hpp>

using namespace std::string_view_literals;
using namespace std::chrono_literals;
using contour::session::PermissionDecision;
using contour::session::PermissionMemory;
using contour::test::DisplayHarness;
using contour::test::HarnessWindow;

namespace
{

#define REQUIRE_DISPLAY_OR_SKIP()                                                          \
    do                                                                                     \
    {                                                                                      \
        if (!contour::test::displayTestsEnabled(core::LiveEnvironment {}))                 \
        {                                                                                  \
            WARN("Skipping display test: set CONTOUR_TEST_DISPLAY=1 with a real display"); \
            return;                                                                        \
        }                                                                                  \
    } while (0)

/// Counts the accessibility events Qt is handed, and how many it would discard.
///
/// Static state in a free function because QAccessible::installUpdateHandler takes a plain function
/// pointer. @see the union hazard documented at notifyAbout() in TerminalAccessible.cpp.
struct AccessibleEventProbe
{
    static inline int Emitted = 0;
    static inline int Undeliverable = 0;

    static void reset() noexcept
    {
        Emitted = 0;
        Undeliverable = 0;
    }

    static void handle(QAccessibleEvent* event)
    {
        ++Emitted;
        // Both halves of "Qt will actually deliver this": a QObject-subject event must carry no child
        // index, and the interface it resolves to must exist.
        if ((event->object() != nullptr && event->child() != -1) || event->accessibleInterface() == nullptr)
            ++Undeliverable;
    }
};

/// Removes @p path once nothing holds it open any more, giving up after about two seconds: on Windows a
/// file still open elsewhere -- by a writer on another thread, say -- cannot be removed.
/// @param path The file.
/// @return Whether the file is gone.
[[nodiscard]] bool removeOnceReleased(std::filesystem::path const& path)
{
    for ([[maybe_unused]] auto const attempt: std::views::iota(0, 200))
    {
        auto ec = std::error_code {};
        std::filesystem::remove(path, ec);
        if (!ec)
            return true;
        QTest::qWait(10);
    }
    return false;
}

/// A font size no profile default uses, so "did the request land?" is unambiguous.
constexpr auto RequestedFontSize = 13.0;

/// An OSC 50 font request of @p size, leaving every family at "inherit" (an empty string).
[[nodiscard]] vtbackend::FontDef fontRequest(double size)
{
    return vtbackend::FontDef {
        .size = size, .regular = "", .bold = "", .italic = "", .boldItalic = "", .emoji = ""
    };
}

/// Sends the OSC 50 request for RequestedFontSize and waits until its question has reached the session.
///
/// setFontDef() posts the request through the display's GUI queue; an answer given before the post has run
/// finds nothing pending and changes no font, which a compositor that is slow to dispatch it (weston) shows.
void askedForFont(DisplayHarness const& h)
{
    auto asks = 0;
    contour::test::countAsks(
        *h.session, contour::session::PermissionAsk { contour::session::GuardedRole::ChangeFont }, asks);
    h.session->setFontDef(fontRequest(RequestedFontSize));
    REQUIRE(QTest::qWaitFor([&] { return asks != 0; }));
}

} // namespace

TEST_CASE("display: a shown session's PNG image decoder handles PNG, non-PNG and invalid data",
          "[display][image]")
{
    // A session is given the GUI build's QImage-backed PNG decoder when it is constructed (the GIP and
    // kitty `f=100` image paths). Invoke it directly through the terminal's decoder accessor: a valid PNG
    // decodes to RGBA pixels with the right size, a non-PNG format is declined, and invalid PNG bytes return
    // nullopt.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    auto const& decoder = h.session->terminal().imageDecoder();
    REQUIRE(decoder != nullptr);

    // Encode a small red PNG in-memory and decode it back through the display's decoder.
    QImage source(4, 3, QImage::Format_RGBA8888);
    source.fill(QColor(255, 0, 0, 255));
    QByteArray pngBytes;
    {
        QBuffer buffer(&pngBytes);
        buffer.open(QIODevice::WriteOnly);
        REQUIRE(source.save(&buffer, "PNG"));
    }

    vtbackend::ImageSize decodedSize;
    auto const pixels =
        decoder(vtbackend::ImageFormat::PNG,
                std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(pngBytes.constData()),
                                         static_cast<size_t>(pngBytes.size())),
                decodedSize);
    REQUIRE(pixels.has_value());
    CHECK(decodedSize.width == vtbackend::Width(4));
    CHECK(decodedSize.height == vtbackend::Height(3));
    CHECK(pixels->size() == static_cast<std::size_t>(4u * 3u * 4u)); // width * height * RGBA

    // A non-PNG format is declined outright.
    vtbackend::ImageSize ignored;
    CHECK_FALSE(decoder(vtbackend::ImageFormat::RGBA, std::span<uint8_t const> {}, ignored).has_value());

    // PNG-declared but garbage bytes: QImage fails to load -> nullopt.
    auto const garbage = std::array<uint8_t, 4> { 0x00, 0x01, 0x02, 0x03 };
    CHECK_FALSE(decoder(vtbackend::ImageFormat::PNG, std::span<uint8_t const>(garbage), ignored).has_value());
}

TEST_CASE("display: a live session renders real frames and content changes pixels", "[display][render]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    auto const before = h.pump();
    REQUIRE_FALSE(before.isNull());

    // A wall of inverse-video X's is guaranteed to differ from the initial empty grid.
    h.feedAndSettle("\033[2J\033[H\033[7m"
                    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"
                    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"
                    "\033[0m"sv);
    auto const after = h.pump();
    REQUIRE_FALSE(after.isNull());
    CHECK(before != after);
}

namespace
{
/// The bounding box of every pixel inside @p region that differs between @p before and @p after.
///
/// What a selection paints is a background change, not ink, so it cannot be found by brightness.
/// Comparing the two frames names exactly the region the selection touched and nothing else.
[[nodiscard]] QRect changedBounds(QImage const& before, QImage const& after, QRect const& region)
{
    if (before.size() != after.size())
        return {};

    auto const area = region.intersected(before.rect());
    auto left = before.width();
    auto right = -1;
    auto top = before.height();
    auto bottom = -1;

    for (auto const y: std::views::iota(area.top(), area.bottom() + 1))
        for (auto const x: std::views::iota(area.left(), area.right() + 1))
            if (before.pixel(x, y) != after.pixel(x, y))
            {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }

    if (right < 0)
        return {};
    return { QPoint(left, top), QPoint(right, bottom) };
}

/// The bounding box of every pixel that differs between @p before and @p after, anywhere in the frame.
[[nodiscard]] QRect changedBounds(QImage const& before, QImage const& after)
{
    return changedBounds(before, after, before.rect());
}

/// The part of the frame that holds the terminal grid, which excludes the status line beneath it.
///
/// The status line repaints on its own between frames, so a diff over the whole frame would count
/// its changed pixels as part of whatever the test is measuring.
[[nodiscard]] QRect pageArea(DisplayHarness const& h, QImage const& frame)
{
    auto const metrics = h.display->gridMetrics();
    auto const pageHeight =
        metrics.pageMargin.top
        + (unbox<int>(h.session->terminal().pageSize().lines) * metrics.cellSize.height.as<int>());
    return { QPoint(0, 0), QPoint(frame.width() - 1, pageHeight - 1) };
}

/// The output that shows an RGB picture through kitty Unicode placeholders at the top-left of the page.
///
/// Transmits the picture as image 42 in chunks, places it virtually over @p columns by @p rows cells, and
/// prints that many placeholder cells (U+10EEEE, a row diacritic, a column diacritic) in the foreground
/// colour that names image 42.
/// @param width   The picture's width in pixels.
/// @param height  The picture's height in pixels.
/// @param pixelAt The colour of the pixel at a given x and y.
/// @param columns The span's width in cells.
/// @param rows    The span's height in cells.
/// @return The bytes to feed the terminal.
[[nodiscard]] std::string kittyPlaceholderPicture(
    int width,
    int height,
    std::function<std::array<uint8_t, 3>(int, int)> const& pixelAt,
    int columns,
    int rows)
{
    auto pixels = std::string {};
    for (auto const y: std::views::iota(0, height))
        for (auto const x: std::views::iota(0, width))
            for (auto const channel: pixelAt(x, y))
                pixels += static_cast<char>(channel);

    // A transmission's payload arrives in chunks of at most 4096 base64 bytes, the last one with m=0.
    constexpr auto ChunkSize = size_t { 4096 };
    auto const encoded = core::base64::encode(pixels);
    auto output = std::string {};
    for (auto const offset: std::views::iota(size_t { 0 }, (encoded.size() + ChunkSize - 1) / ChunkSize)
                                | std::views::transform([&](size_t i) { return i * ChunkSize; }))
    {
        auto const isLast = offset + ChunkSize >= encoded.size();
        auto const header =
            offset == 0
                ? std::format("a=T,U=1,i=42,c={},r={},f=24,s={},v={},q=2,", columns, rows, width, height)
                : std::string {};
        output += std::format("\033_G{}m={};{}\033\\",
                              header,
                              isLast ? 0 : 1,
                              std::string_view { encoded }.substr(offset, ChunkSize));
    }

    output += "\033[H\033[38;5;42m";
    for (auto const row: std::views::iota(0, rows))
    {
        auto line = std::u32string {};
        for (auto const column: std::views::iota(0, columns))
        {
            line += vtbackend::kitty_graphics::PlaceholderCodepoint;
            line += vtbackend::kitty_graphics::diacriticOf(static_cast<uint32_t>(row) + 1);
            line += vtbackend::kitty_graphics::diacriticOf(static_cast<uint32_t>(column) + 1);
        }
        output += unicode::convert_to<char>(std::u32string_view { line });
        output += "\r\n";
    }
    output += "\033[m";
    return output;
}

/// A one-pixel red and blue checkerboard: the pattern whose every resampling mistake shows.
[[nodiscard]] std::array<uint8_t, 3> redBlueChecker(int x, int y)
{
    if ((x + y) % 2 == 0)
        return { 0xFF, 0x00, 0x00 };
    return { 0x00, 0x00, 0xFF };
}

/// Puts the X11 primary selection back as it found it.
///
/// Completing a selection copies its text to the selection clipboard, which belongs to the display
/// server and outlives the test. A later case that middle-clicks would paste what this one left behind.
class SelectionClipboardRestorer
{
  public:
    SelectionClipboardRestorer(): _saved { QGuiApplication::clipboard()->text(QClipboard::Selection) } {}
    SelectionClipboardRestorer(SelectionClipboardRestorer const&) = delete;
    SelectionClipboardRestorer(SelectionClipboardRestorer&&) = delete;
    SelectionClipboardRestorer& operator=(SelectionClipboardRestorer const&) = delete;
    SelectionClipboardRestorer& operator=(SelectionClipboardRestorer&&) = delete;
    ~SelectionClipboardRestorer() { QGuiApplication::clipboard()->setText(_saved, QClipboard::Selection); }

  private:
    QString _saved;
};
} // namespace

#ifdef CONTOUR_EXTENSIONS
namespace
{
/// One frame of a live session whose indicator status line is empty, after @p adjust had its say on the
/// profile.
[[nodiscard]] QImage statusLineFrame(std::function<void(contour::config::TerminalProfile&)> const& adjust)
{
    DisplayHarness const h { HarnessWindow::Shown, [&](contour::config::Config& config) {
                                auto& profile = config.profiles.value().at("main");
                                profile.statusLine.value().indicator = contour::config::IndicatorConfig {
                                    .left = "", .middle = "", .right = ""
                                };
                                adjust(profile);
                            } };
    return h.pump();
}
} // namespace

TEST_CASE("display: an extension that takes the status line over draws in the indicator's colours",
          "[display][render][extensions]")
{
    // R38: the take-over row is copied from the extension's own terminal, whose default colours are not the
    // indicator's. The status bar paints the row's background whatever the cells say, so it is the text that
    // shows the copy took the indicator's colours: the notice's ink is the indicator's foreground (#FFFFFF),
    // not the terminal's default one (#D0D0D0).
    REQUIRE_DISPLAY_OR_SKIP();
    auto const indicator = statusLineFrame([](contour::config::TerminalProfile&) {});
    auto const hidden = statusLineFrame([](contour::config::TerminalProfile& profile) {
        profile.statusLine.value().initialType = vtbackend::StatusDisplayType::None;
    });
    // The module is not there (the harness's filesystem is in memory), so the take-over shows the notice.
    auto const takenOver = statusLineFrame([](contour::config::TerminalProfile& profile) {
        profile.extensions.value() = { contour::config::ExtensionConfig {
            .name = "gone",
            .path = "/ext/gone.wasm",
            .config = {},
            .runCommand = contour::config::Permission::Deny } };
        profile.statusLine.value().extension = "gone";
    });

    // Where the status line is drawn: what hiding it changes.
    auto const row = changedBounds(indicator, hidden);
    REQUIRE(row.isValid());
    // The notice drew something...
    CHECK(changedBounds(indicator, takenOver).isValid());
    // ...on the indicator's background: the far right of the row, past the notice's text.
    auto const probe = QPoint { row.right() - 2, row.center().y() };
    CHECK(takenOver.pixel(probe) == indicator.pixel(probe));
    // ...in the indicator's foreground: the brightest ink of "extension module not found", a quarter to half
    // way along the row (past the warning sign, which a colour font may draw), reaches white.
    auto brightest = 0;
    for (auto const y: std::views::iota(row.top(), row.bottom() + 1))
        for (auto const x: std::views::iota(row.left() + (row.width() / 4), row.left() + (row.width() / 2)))
            brightest = std::max(brightest, qRed(takenOver.pixel(x, y)));
    INFO("brightest ink red " << brightest);
    CHECK(brightest > 0xE8);
}
#endif

TEST_CASE("display: a scaled block draws at its full height", "[display][render][textsizing]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // The property, stated so that it needs no knowledge of the font or the cell size: the same
    // glyph at `s=2` must cover about twice the height it does unscaled. Comparing the two renders
    // is what makes this immune to whichever font the test machine resolves.
    //
    // Each glyph is measured as the difference from the SAME screen without it, which isolates
    // exactly the pixels that glyph is responsible for. The cursor is hidden first, or it would
    // contribute its own block of changed pixels one cell to the right.
    //
    // The cursor is put on the LAST line before writing, which is where a terminal that has printed
    // anything actually sits -- and therefore the state nearly every block a real program writes
    // arrives in. Written at the top of a fresh screen there is always room below, so the block is
    // never asked to make any, and this passes whether or not the backend can.
    auto const measureGlyph = [&](std::string_view payload) {
        h.feedAndSettle("\033[?25l\033[2J\033[999;1H"sv);
        auto const blank = h.pump();
        h.feedAndSettle(payload);
        return changedBounds(blank, h.pump());
    };

    auto const ordinary = measureGlyph("X"sv);
    REQUIRE(ordinary.isValid());

    auto const scaled = measureGlyph("\033]66;s=2;X\a"sv);
    REQUIRE(scaled.isValid());

    INFO("ordinary " << ordinary.width() << "x" << ordinary.height() << ", scaled " << scaled.width() << "x"
                     << scaled.height());

    // Generous bounds: hinting at the larger size legitimately shifts the ink by a pixel or two, so
    // this asserts the SHAPE of the result -- roughly twice as tall and wide -- not exact geometry.
    // A block drawing only its head row lands at ~1x here, which is the failure this gates.
    CHECK(scaled.height() >= ordinary.height() * 3 / 2);
    CHECK(scaled.width() >= ordinary.width() * 3 / 2);
}

TEST_CASE("display: the cells a sixel image only partly covers show their own background",
          "[display][render]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // Red, six pixels tall over one and a half cells. The default background then changes: a gap painted at
    // placement time would keep the old one.
    auto const metrics = h.display->gridMetrics();
    auto const cellWidth = metrics.cellSize.width.as<int>();
    auto const cellHeight = metrics.cellSize.height.as<int>();
    // In the pixels the image is laid out in, which need not be those of the frame.
    auto const layoutCellWidth = h.session->terminal().cellPixelSize().width.as<int>();
    auto const imageWidth = layoutCellWidth + (layoutCellWidth / 2);
    REQUIRE(cellHeight >= 10);
    h.feedAndSettle("\033[?25l\033[2J\033[H"sv);
    h.feedAndSettle(std::format("\033P0;1q\"1;1;{};6#1;2;100;0;0#1!{}~\033\\", imageWidth, imageWidth));
    h.feedAndSettle("\033]11;#204060\033\\"sv);
    auto const frame = h.pump();

    auto const at = [&](int x, int y) {
        return frame.pixel(metrics.pageMargin.left + x, metrics.pageMargin.top + y);
    };
    auto const background = at(5 * cellWidth, 5 * cellHeight);
    INFO("cell " << cellWidth << "x" << cellHeight << ", image width " << imageWidth);
    CHECK(qRed(at(2, 2)) > 200);
    CHECK(at((2 * cellWidth) - 2, 2) == background); // right of the image, in its last cell
    CHECK(at(2, cellHeight - 2) == background);      // below the image, in its cell
}

TEST_CASE("display: a kitty placeholder picture shows the fitted image with the cell background around it",
          "[display][render][kitty]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // An 8x4 solid red RGB image, placed virtually over 4 columns and 2 rows. The span is taller than the
    // 2:1 image fitted into it, so the picture is centred with a gap above and below it, where the cell
    // background shows.
    h.feedAndSettle("\033[?25l\033[2J\033[H"sv);
    auto const blank = h.pump();
    h.feedAndSettle(kittyPlaceholderPicture(
        8, 4, [](int, int) { return std::array<uint8_t, 3> { 0xFF, 0x00, 0x00 }; }, 4, 2));
    auto const frame = h.pump();
    REQUIRE(frame.size() == blank.size());

    // Where the span is, and where the image fitted into it lands: scaled by the smaller ratio, centred.
    auto const metrics = h.display->gridMetrics();
    auto const cellWidth = metrics.cellSize.width.as<int>();
    auto const cellHeight = metrics.cellSize.height.as<int>();
    auto const span =
        QRect { metrics.pageMargin.left, metrics.pageMargin.top, 4 * cellWidth, 2 * cellHeight };
    auto const scale = std::min(span.width() / 8.0, span.height() / 4.0);
    auto const fittedWidth = static_cast<int>(8 * scale);
    auto const fittedHeight = static_cast<int>(4 * scale);
    auto const fitted = QRect { span.left() + ((span.width() - fittedWidth) / 2),
                                span.top() + ((span.height() - fittedHeight) / 2),
                                fittedWidth,
                                fittedHeight };
    INFO("span " << span.width() << "x" << span.height() << " at " << span.left() << "," << span.top()
                 << ", fitted " << fitted.width() << "x" << fitted.height() << " at " << fitted.left() << ","
                 << fitted.top());
    // Cells about twice as tall as wide leave a gap of about a cell's height; the test means nothing without.
    REQUIRE(span.height() - fitted.height() >= 4);

    auto const isRed = [](QRgb pixel) {
        return qRed(pixel) > 200 && qGreen(pixel) < 60 && qBlue(pixel) < 60;
    };
    // Inside the fitted image, away from its edges, which a scaler may blend: red.
    auto const inside = fitted.adjusted(2, 2, -2, -2);
    auto notRed = 0;
    for (auto const y: std::views::iota(inside.top(), inside.bottom() + 1))
        for (auto const x: std::views::iota(inside.left(), inside.right() + 1))
            notRed += isRed(frame.pixel(x, y)) ? 0 : 1;
    CHECK(notRed == 0);

    // Everywhere else in the span -- the gaps -- what the cell showed before: its background, no ink of a
    // glyph for U+10EEEE, and no fill painted at placement time.
    auto const edge = fitted.adjusted(-1, -1, 1, 1);
    auto changedOutside = 0;
    auto inkInside = 0;
    for (auto const y: std::views::iota(span.top(), span.bottom() + 1))
        for (auto const x: std::views::iota(span.left(), span.right() + 1))
        {
            auto const pixel = frame.pixel(x, y);
            if (!edge.contains(x, y))
                changedOutside += pixel != blank.pixel(x, y) ? 1 : 0;
            else if (inside.contains(x, y))
                continue;
            else
                // The fitted image's rim: red blending into the background, never a glyph's (grey) ink.
                inkInside += qRed(pixel) > qGreen(pixel) || pixel == blank.pixel(x, y) ? 0 : 1;
        }
    CHECK(changedOutside == 0);
    CHECK(inkInside == 0);
}

namespace
{

/// How many pixels of a red and blue checkerboard, drawn into a 2x2-cell span, fail a check.
///
/// The checkerboard is @p numerator / @p denominator times the span's size, exactly, so it is fitted
/// into the span at that ratio with no gap.
/// @param numerator   The ratio's numerator.
/// @param denominator The ratio's denominator; the span's width and height in pixels must be divisible by
///                    it, which a 2x2-cell span is for 1 and 2.
/// @param passes      Whether the pixel at a span-local x and y passes.
/// @return The number of pixels that do not.
[[nodiscard]] int checkerPixelsFailing(int numerator,
                                       int denominator,
                                       std::function<bool(int, int, QRgb)> const& passes)
{
    DisplayHarness h;
    auto const metrics = h.display->gridMetrics();
    auto const span = QRect { metrics.pageMargin.left,
                              metrics.pageMargin.top,
                              2 * metrics.cellSize.width.as<int>(),
                              2 * metrics.cellSize.height.as<int>() };
    h.feedAndSettle("\033[?25l\033[2J\033[H"sv);
    h.feedAndSettle(kittyPlaceholderPicture(span.width() * numerator / denominator,
                                            span.height() * numerator / denominator,
                                            redBlueChecker,
                                            2,
                                            2));
    auto const frame = h.pump();

    auto failing = 0;
    for (auto const y: std::views::iota(0, span.height()))
        for (auto const x: std::views::iota(0, span.width()))
            failing += passes(x, y, frame.pixel(span.left() + x, span.top() + y)) ? 0 : 1;
    return failing;
}

} // namespace

TEST_CASE("display: a picture shown at its own size is drawn texel for texel", "[display][render][image]")
{
    REQUIRE_DISPLAY_OR_SKIP();

    // Fitted at a scale of one, filtering must leave every texel as it was: the one tap lands on a texel
    // centre. Drawing at the wrong size or offset would mix neighbours into purple.
    auto const exact = [](int x, int y, QRgb pixel) {
        auto const [r, g, b] = redBlueChecker(x, y);
        return std::abs(qRed(pixel) - r) <= 2 && qGreen(pixel) <= 2 && std::abs(qBlue(pixel) - b) <= 2;
    };
    CHECK(checkerPixelsFailing(1, 1, exact) == 0);
}

TEST_CASE("display: a shrunk picture averages its texels instead of skipping them",
          "[display][render][image]")
{
    REQUIRE_DISPLAY_OR_SKIP();

    // Every row: the ratio, then the band red and blue must each fall in for a pixel to count as a mix.
    //  - 3:2, the ratio a 2x-rendered picture (a diagram, a screenshot) usually lands at. Each pixel covers
    //    one and a half texels, so a box filter mixes red and blue in each, while nearest sampling keeps
    //    a pure texel per pixel: the doubled and dropped lines that made downscaled text look jagged.
    //  - 3:1, where every pixel centre lands on a texel centre, so a single bilinear tap keeps one texel
    //    in nine just as nearest does; only a filter over the whole footprint comes out an even purple.
    auto const [numerator, denominator, low, high] =
        GENERATE(table<int, int, int, int>({ { 3, 2, 40, 215 }, { 3, 1, 90, 165 } }));
    INFO("shrunk " << numerator << ":" << denominator);
    auto const mixed = [&](int, int, QRgb pixel) {
        auto const share = [&](int value) {
            return value >= low && value <= high;
        };
        return share(qRed(pixel)) && qGreen(pixel) <= 16 && share(qBlue(pixel));
    };
    CHECK(checkerPixelsFailing(numerator, denominator, mixed) == 0);
}

TEST_CASE("display: a scaled block is selected over its whole height", "[display][render][textsizing]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    SelectionClipboardRestorer const restoreClipboard;

    h.feedAndSettle("\033[?25l\033[2J\033[999;1H"sv);
    auto const blank = h.pump();
    h.feedAndSettle("\033]66;s=2;X\a"sv);
    auto const unselected = h.pump();
    auto const glyph = changedBounds(blank, unselected, pageArea(h, blank));
    REQUIRE(glyph.isValid());

    // Select the block by dragging across its FIRST row only. A block is indivisible, so the
    // highlight must cover both of its rows -- and therefore reach below the glyph's own ink.
    // The cursor was parked on the last line, so the two-row block ends at the bottom of the page and
    // starts one row above it.
    constexpr auto BlockRows = 2;
    h.session->terminal().markScreenDirty();
    {
        auto const _ = std::scoped_lock { h.session->terminal() };
        auto const firstRow =
            vtbackend::LineOffset(unbox<int>(h.session->terminal().pageSize().lines) - BlockRows);
        h.session->terminal().setSelector(std::make_unique<vtbackend::LinearSelection>(
            h.session->terminal().selectionHelper(),
            vtbackend::CellLocation { .line = firstRow, .column = vtbackend::ColumnOffset(0) },
            [](auto&&...) {}));
        (void) h.session->terminal().selector()->extend(
            vtbackend::CellLocation { .line = firstRow, .column = vtbackend::ColumnOffset(1) });
        h.session->terminal().selector()->complete();
    }

    auto const selected = h.pump();
    auto const highlight = changedBounds(unselected, selected);
    REQUIRE(highlight.isValid());

    INFO("glyph ink " << glyph.top() << ".." << glyph.bottom() << ", highlight " << highlight.top() << ".."
                      << highlight.bottom());

    // The highlight spans the whole block, so it reaches at least as low as the glyph's own ink --
    // the block is indivisible, and selecting its first row selects all of it.
    CHECK(highlight.bottom() >= glyph.bottom());
    CHECK(highlight.height() >= glyph.height());
}

TEST_CASE("display: keyboard, mouse and wheel events reach the PTY through the real display",
          "[display][input]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    h.display->forceActiveFocus();
    QCoreApplication::processEvents();

    QTest::keyClick(h.window.get(), Qt::Key_A);
    QTest::keyClick(h.window.get(), Qt::Key_Return);
    auto const typed = h.sentInput();
    CHECK(typed.contains('a'));
    CHECK(typed.contains('\r'));

    // Enable X10 mouse reporting, then click inside the grid: the terminal must encode a report.
    h.feedAndSettle("\033[?1000h"sv);
    QTest::mouseClick(h.window.get(), Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
    CHECK(h.sentInput().contains("\033[M"));

    // Wheel over the (alt-less) primary screen scrolls the viewport — no crash, event consumed.
    // A phase-less notch now arms an inertial glide advanced by the render loop (nextRender +
    // _updateTimer); give it scrollback so it has somewhere to go, then confirm the pump settles
    // the glide and the viewport actually advanced into history.
    for (auto i = 0; i < 40; ++i)
        h.feedAndSettle("wheel history line\r\n"sv);
    QWheelEvent wheel(QPointF(100, 100),
                      QPointF(100, 100),
                      QPoint(),
                      QPoint(0, 120),
                      Qt::NoButton,
                      Qt::NoModifier,
                      Qt::NoScrollPhase,
                      false);
    QCoreApplication::sendEvent(h.display.get(), &wheel);
    // The glide decays on real wall-clock time (tick() reads steady_clock), advanced by the
    // _updateTimer. Bound the wait by elapsed time, not iteration count: a bare pump() loop can burn
    // 60 iterations in well under the ~300ms the glide needs on a fast host, firing the timer too
    // few times and leaving the glide active. qWaitFor() lets real time pass between frames so the
    // timer runs; the generous ceiling keeps the test deterministic without being slow in the common case.
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return !h.session->terminal().isMomentumScrollActive();
    }));
    CHECK(h.session->terminal().viewport().scrollOffset().value > 0);

    // A pixel-delta wheel with a scroll phase drives the smooth-scroll / phase-mapping branches
    // (ScrollBegin/Update/End) and the Alt-modifier axis-swap path in helper's wheel handling.
    for (auto const phase: { Qt::ScrollBegin, Qt::ScrollUpdate, Qt::ScrollEnd })
    {
        QWheelEvent phased(QPointF(100, 100),
                           QPointF(100, 100),
                           QPoint(3, 9),
                           QPoint(0, 40),
                           Qt::NoButton,
                           Qt::AltModifier,
                           phase,
                           false);
        QCoreApplication::sendEvent(h.display.get(), &phased);
        h.pump();
    }

    // A hover-move event routes through helper's QHoverEvent overload (cell + pixel mapping).
    QHoverEvent hover(
        QEvent::HoverMove, QPointF(120, 120), QPointF(120, 120), QPointF(110, 110), Qt::NoModifier);
    QCoreApplication::sendEvent(h.display.get(), &hover);
    h.pump();

    // A press-drag-release inside the grid exercises the mouse move + auto-scroll info path.
    QTest::mousePress(h.window.get(), Qt::LeftButton, Qt::NoModifier, QPoint(120, 120));
    QTest::mouseMove(h.window.get(), QPoint(160, 200));
    QTest::mouseRelease(h.window.get(), Qt::LeftButton, Qt::NoModifier, QPoint(160, 200));
    h.pump();
}

TEST_CASE("display: the terminal claims a chord no menu owns ahead of any shortcut",
          "[display][shortcutoverride]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // Ctrl+Alt+K belongs to the program in the terminal on every host: the display accepts the override,
    // so no QShortcut or menu item may take it, whatever the menu bar lists or enables.
    QKeyEvent event(QEvent::ShortcutOverride, Qt::Key_K, Qt::ControlModifier | Qt::AltModifier);
    event.ignore();
    QCoreApplication::sendEvent(h.display.get(), &event);
    CHECK(event.isAccepted());
}

TEST_CASE("display: under a global menu bar the terminal refuses Command+Q and keeps the next key",
          "[display][shortcutoverride]")
{
    REQUIRE_DISPLAY_OR_SKIP();
#ifdef __APPLE__
    // As the app runs: the Control/Meta swap is off, so the Command key arrives as Qt::MetaModifier.
    auto const unswapped = contour::test::ScopedApplicationAttribute(Qt::AA_MacDontSwapCtrlAndMeta);
    DisplayHarness h;
    REQUIRE(h.testApp.app().menuBarPlacement() == contour::command::MenuBarPlacement::Global);
    h.display->forceActiveFocus();
    QCoreApplication::processEvents();

    // Command+Q is the menu's: the display leaves the override ignored, so the Quit item may take it.
    QKeyEvent quit(QEvent::ShortcutOverride, Qt::Key_Q, Qt::MetaModifier);
    quit.ignore();
    QCoreApplication::sendEvent(h.display.get(), &quit);
    CHECK_FALSE(quit.isAccepted());

    // The refusal leaves nothing behind: the next key is the program's, claimed and written to the PTY.
    QKeyEvent next(QEvent::ShortcutOverride, Qt::Key_Z, Qt::NoModifier, QStringLiteral("z"));
    next.ignore();
    QCoreApplication::sendEvent(h.display.get(), &next);
    CHECK(next.isAccepted());
    QTest::keyClick(h.window.get(), Qt::Key_Z);
    CHECK(h.sentInput().contains('z'));
#else
    SKIP("only macOS has a global menu bar, and the app's placement cannot be forced on another host");
#endif
}

TEST_CASE("display: a chord bound to a terminal action is claimed by the terminal and runs the action",
          "[display][shortcutoverride]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    // Super+C is the Command+C a global Edit menu lists for Copy. Bound here to an action whose effect the
    // PTY shows, so the case can tell the binding ran from the chord being lost to a menu or typed as text.
    DisplayHarness h(HarnessWindow::Shown, [](contour::config::Config& config) {
        config.inputMappings = contour::test::loadConfigFromYaml(R"(
default_profile: main
profiles:
    main:
        shell: /bin/sh
input_mapping:
    - { mods: [Super], key: 'C', action: SendChars, chars: "bound-action" }
)")
                                   .inputMappings;
    });
    h.display->forceActiveFocus();
    QCoreApplication::processEvents();

    QKeyEvent copy(QEvent::ShortcutOverride, Qt::Key_C, Qt::MetaModifier);
    copy.ignore();
    QCoreApplication::sendEvent(h.display.get(), &copy);
    CHECK(copy.isAccepted());

    QTest::keyClick(h.window.get(), Qt::Key_C, Qt::MetaModifier);
    CHECK(h.sentInput().contains("bound-action"));
}

TEST_CASE("display: a phase-less wheel notch that cannot arm a glide falls through to line scrolling",
          "[display][input]")
{
    // Regression (finding #2): the NoPhase wheel path must only consume the notch when a glide was
    // actually armed. When injectWheelMomentum cannot arm — here because the alternate screen keeps
    // the legacy line-based wheel path — the helper must fall through to line-based scrolling instead
    // of silently swallowing the event. With SGR mouse reporting on, that fall-through is observable
    // as a wheel mouse report reaching the PTY.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    h.display->forceActiveFocus();
    QCoreApplication::processEvents();

    // Enter the alternate screen and enable SGR mouse reporting, so a wheel notch that falls through
    // to the line path is encoded as a mouse report (CSI < ... M) rather than scrolling local history.
    h.feedAndSettle("\033[?1049h"sv); // alt screen
    h.feedAndSettle("\033[?1000h"sv); // X10 mouse reporting
    h.feedAndSettle("\033[?1006h"sv); // SGR extended mouse encoding
    REQUIRE(h.session->terminal().isAlternateScreen());

    auto const before = h.sentInput().size();
    QWheelEvent wheel(QPointF(100, 100),
                      QPointF(100, 100),
                      QPoint(),
                      QPoint(0, 120),
                      Qt::NoButton,
                      Qt::NoModifier,
                      Qt::NoScrollPhase,
                      false);
    QCoreApplication::sendEvent(h.display.get(), &wheel);

    // The notch did not arm a glide (alt screen) and must instead have produced a mouse report.
    CHECK_FALSE(h.session->terminal().isMomentumScrollActive());
    auto const snapshot = h.sentInput();
    CHECK(snapshot.size() > before);
    // SGR wheel-up report: CSI < 64 ; col ; row M  (button code 64 == wheel up).
    CHECK(snapshot.contains("\033[<64;"));
}

TEST_CASE("display: window resize reflows the grid through the real render loop", "[display][resize]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    auto const pageBefore = h.session->terminal().pageSize();
    h.window->resize(1000, 760);
    h.display->setSize(QSizeF(1000, 760));
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return h.session->terminal().pageSize() != pageBefore;
    }));
}

TEST_CASE("display: the page leaves the configured gutter's columns left of the grid",
          "[display][geometry][gutter]")
{
    // Line numbers six columns wide beside the block column: two cells under the glyph form, the rail's strip
    // (its token's width, not a whole number of cells) under the rail form, behind the blank lead-in that
    // keeps them off the window's edge. Fitted around any other width, the grid would be drawn across the
    // numbers, or a blank strip away from them.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h { HarnessWindow::Shown, [](contour::config::Config& config) {
                                config.gutter.value().lineNumbers = vtbackend::LineNumberMode::Absolute;
                            } };
    h.pump();

    auto const metrics = h.display->gridMetrics();
    auto const cellWidth = unbox<int>(metrics.cellSize.width);
    auto const margins =
        contour::geometry::scaled(contour::session::toGeometryMargins(h.session->profile().margins.value()),
                                  h.display->devicePixelRatio());
    auto const leadIn = contour::geometry::gutterLeadIn(h.display->devicePixelRatio());
    auto const& chrome = h.session->gutterChrome();
    auto const blockColumn =
        chrome.form == vtbackend::BlockColumnForm::Rail
            ? contour::session::chromeDevicePixels(chrome.stripPoints, h.display->devicePixelRatio())
            : 2 * cellWidth;
    auto const gutter = (6 * cellWidth) + blockColumn;
    CHECK(metrics.pageMargin.left == margins.horizontal + leadIn + gutter);

    // And the extent the window is told the page needs counts the same gutter and the same lead-in.
    auto const columns = unbox<int>(h.session->terminal().totalPageSize().columns);
    CHECK(unbox<int>(h.display->pixelSize().width)
          == (2 * margins.horizontal) + leadIn + gutter + (columns * cellWidth));
}

TEST_CASE("display: a reload that widens the gutter widens the window's minimum with the page",
          "[display][geometry][gutter]")
{
    // The page is refitted around a reloaded gutter, and the window's size hints reserve the same frame. A
    // refit that left the hints behind let the window shrink to the old minimum, six cells too narrow for
    // the page the terminal still needed them for.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller = h.bindController();
    h.pump();
    controller.updateSizeHintsFor(*h.display, contour::window::WindowController::HintApplyMode::Full);
    auto const minimumBefore = h.window->minimumSize();

    contour::test::TempDir const configDir;
    REQUIRE(configDir.isValid());
    auto& config = h.testApp.app().config();
    config.configFile = configDir.path() / "contour.yml";
    contour::test::writeConfigFile(
        config.configFile,
        contour::test::profileConfigYaml(h.session->profileName(), "gutter:\n    line_numbers: absolute\n"));
    REQUIRE((*h.session)(contour::actions::ReloadConfig {}));
    h.pump();

    // The minimum is the one hint every platform applies (geometry::sizeHintsFor).
    CHECK(h.window->minimumSize().width() > minimumBefore.width());
    CHECK(h.window->minimumSize().height() == minimumBefore.height());
}

TEST_CASE("display: the deferred screenshot readback delivers a real image", "[display][screenshot]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // The deferred readback needs CONSECUTIVE live frames (capture, then delivery). grabWindow() on
    // an unexposed window won't do: each such grab renders through a throwaway context and then
    // INVALIDATES the scene graph, destroying the pending-readback state between frames. Wait for
    // real exposure, so each grab below is one of the window's own frames.
    if (!QTest::qWaitForWindowExposed(h.window.get(), 3000))
    {
        WARN("Skipping screenshot check: compositor did not expose the window");
        return;
    }
    h.feedAndSettle("screenshot content\r\n"sv);

    // Deliver to a FILE, not the clipboard: the file destination drives the identical deferred
    // readback + delivery machinery (requestScreenshot -> deliverScreenshot -> the terminal
    // callback), but without parking the ~1.9MB QImage on the session clipboard. Under a real
    // wayland compositor the QPA clipboard retains that image in its own data source until platform
    // teardown — after LeakSanitizer runs — so the clipboard sink reports a spurious leak at exit.
    auto const shotPath =
        std::filesystem::path(QDir::tempPath().toStdU16String()) / "contour-e2e-screenshot.png";
    std::filesystem::remove(shotPath);

    // CopyScreenshot arms the deferred RHI readback; keep frames flowing until it delivers. A frame is
    // forced per round rather than waited for: where the window's own frames do not come, the capture and
    // its delivery would otherwise never get the frames they need. Whether the pixels arrive still depends
    // on the compositor servicing the offscreen readback, which not every environment does, so a
    // non-delivery is an environment skip (WARN), not a failure -- the readback machinery was driven
    // regardless.
    //
    // The image is written on the render thread -- by the window's own frames too, which the cursor's
    // blink keeps scheduling -- and the file exists from the moment the writer opens it, while the image
    // is still being encoded into it. So what is waited for is a whole image in the file, and the file is
    // removed only once the writer has let go of it: Windows refuses to remove a file open elsewhere.
    h.display->setScreenshotOutput(shotPath);
    auto const shotFile = QString::fromStdU16String(shotPath.u16string());
    auto delivered = QImage {};
    // Generous: instrumented builds are slow.
    for ([[maybe_unused]] auto const round: std::views::iota(0, 300))
    {
        h.pump();
        delivered = QImage(shotFile);
        if (!delivered.isNull())
            break;
    }
    if (delivered.isNull())
        WARN("Screenshot readback did not deliver in this environment (compositor-dependent)");
    else
    {
        SUCCEED("deferred screenshot readback delivered a real image");
        CHECK(removeOnceReleased(shotPath));
    }
}

TEST_CASE("display: screenshot and debug-dump actions run through the live display", "[display][actions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    namespace actions = contour::actions;
    h.feedAndSettle("dump me\r\n"sv);

    // SaveScreenshot arms a file destination on the display; CopyScreenshot arms the clipboard
    // destination. Both post the "screenshot" notification and set _saveScreenshot — driving the
    // action handlers and the display's setScreenshotOutput path. (Delivery is exercised by the
    // dedicated readback test; here we only need the action + arming path.)
    CHECK((*h.session)(actions::SaveScreenshot {}));
    h.pump();
    CHECK((*h.session)(actions::CopyScreenshot {}));
    h.pump();

    // ScreenshotVT writes the VT dump to a file, CreateDebugDump inspects the terminal — both safe
    // with a live display.
    CHECK((*h.session)(actions::ScreenshotVT {}));
    CHECK((*h.session)(actions::CreateDebugDump {}));
    h.pump();

    // doDumpState() arms the display's state dump; the next painted frame runs doDumpStateInternal()
    // (screen-state dump to stdout + a file under the state dir). Pump a few frames to service it.
    CHECK_NOTHROW(h.display->doDumpState());
    for (int i = 0; i < 5; ++i)
        h.pump();
}

TEST_CASE("display: the permission machinery routes guarded roles end-to-end", "[display][permissions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    // ChangeFont rides the display's GUI queue: setFontDef posts requestPermission(ChangeFont). The
    // default profile says "ask", so the request surfaces as the session's question; answering with
    // allow+remember runs the whole apply-font flow, and the REMEMBERED verdict short-circuits the
    // next request without asking again.
    auto fontAsks = 0;
    contour::test::countAsks(
        *h.session, contour::session::PermissionAsk { contour::session::GuardedRole::ChangeFont }, fontAsks);

    h.session->setFontDef(fontRequest(RequestedFontSize));
    REQUIRE(QTest::qWaitFor([&] { return fontAsks != 0; }));
    REQUIRE(fontAsks == 1);
    h.session->applyPendingFontChange(PermissionDecision::Allow, PermissionMemory::Session);
    REQUIRE(QTest::qWaitFor([&] { return h.display->fontSize().pt == RequestedFontSize; }));
    h.pump();

    // Only the gate applies the next request's font, so the font applied says the gate has run.
    h.session->setFontDef(fontRequest(RequestedFontSize + 1.0));
    REQUIRE(QTest::qWaitFor([&] { return h.display->fontSize().pt == RequestedFontSize + 1.0; }));
    CHECK(fontAsks == 1); // remembered: applied without asking again

    // CaptureBuffer rides the same queue. requestCaptureBuffer() only ENQUEUES the request and posts the
    // gate, so the dialog has to be waited for and answered through it -- answering the executor before
    // the gate arrives would leave the gate to raise a dialog for a request already served.
    auto captureAsks = 0;
    contour::test::countAsks(*h.session,
                             contour::session::PermissionAsk { contour::session::GuardedRole::CaptureBuffer },
                             captureAsks);

    // The chunk that ends every answer to a capture request (Screen::replyCaptureBufferEnd), and is the
    // whole of a refusal. Only a verdict on the request writes it.
    constexpr auto CaptureAnswerEnd = "\033^314;\033\\"sv;

    h.feedAndSettle("capture me\r\n"sv);
    h.session->requestCaptureBuffer(vtbackend::LineCount(2), vtbackend::CaptureLineMode::Physical);
    REQUIRE(QTest::qWaitFor([&] { return captureAsks != 0; }));
    REQUIRE(captureAsks == 1);
    h.session->executePendingBufferCapture(PermissionDecision::Allow, PermissionMemory::Once);
    CHECK(contour::test::occurrencesOf(CaptureAnswerEnd, h.sentInput()) == 1); // allowed: answered

    // A remembered deny resolves the next request without asking again -- and still answers it, since a
    // refused capture owes its client the terminating chunk.
    h.session->requestCaptureBuffer(vtbackend::LineCount(1), vtbackend::CaptureLineMode::Logical);
    REQUIRE(QTest::qWaitFor([&] { return captureAsks != 1; }));
    REQUIRE(captureAsks == 2);
    h.session->executePendingBufferCapture(PermissionDecision::Deny, PermissionMemory::Session);
    h.session->requestCaptureBuffer(vtbackend::LineCount(1), vtbackend::CaptureLineMode::Logical);
    REQUIRE(QTest::qWaitFor(
        [&] { return contour::test::occurrencesOf(CaptureAnswerEnd, h.pty->stdinSnapshot()) == 3; }));
    CHECK(captureAsks == 2); // remembered: resolved without asking again

    // ShowHostWritableStatusLine rides the display queue too; a remembered deny resolves silently.
    h.session->executeShowHostWritableStatusLine(PermissionDecision::Deny, PermissionMemory::Session);
    h.pump();
}

TEST_CASE("display: bell rings the session signals and the alert path", "[display][bell]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    auto bells = 0;
    auto alerts = 0;
    QObject::connect(h.session.get(),
                     &contour::session::TerminalSession::onBell,
                     h.session.get(),
                     [&bells](float) { ++bells; });
    QObject::connect(h.session.get(),
                     &contour::session::TerminalSession::onAlert,
                     h.session.get(),
                     [&alerts]() { ++alerts; });

    h.feedAndSettle("\a"sv);
    CHECK(QTest::qWaitFor([&] { return bells != 0; }));
    CHECK(bells == 1);
    // The default profile bell alerts as well (bell.alert = true).
    CHECK(alerts == 1);
}

TEST_CASE("display: font-size changes re-render without crashing and publish new metrics", "[display][fonts]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // Assert the SYNCHRONOUS contract: setFontSize returns true (the size changed) and the renderer
    // immediately publishes the new font size. cellSize() is deliberately NOT asserted — the cell
    // pixel size is republished over subsequent frames (recomputeGeometryAfterFontReconfig runs
    // async), so comparing it here races the render loop and can equal the old value at some DPIs.
    // Driving frames afterward still exercises the re-render path (the point of this display test).
    REQUIRE(h.display->fontSize().pt != 14.0);
    auto const revision = h.display->cellGeometryRevision();
    CHECK(h.display->setFontSize(text::FontSize { 14.0 }));
    CHECK(h.display->fontSize().pt == 14.0);
    h.pump();
    h.pump();
    // The rows moved under an unmoved item: what binds a row band (the find bar) is told, once the new cell
    // size is live.
    CHECK(QTest::qWaitFor([&] { return h.display->cellGeometryRevision() > revision; }));
}

#ifdef CONTOUR_TEST_ECHO_WASM
TEST_CASE("display: a font change staged without a render target reaches the status-line extensions",
          "[display][fonts][extensions][guest]")
{
    // Without a render target -- a scene graph invalidated, or none yet -- a font change is only staged, and
    // the next frame's createRenderer() materializes it. The extensions must learn the cell size that leaves,
    // not keep the one they were told before. echo describes the font-changed events it follows in the
    // indicator row.
    REQUIRE_DISPLAY_OR_SKIP();
    auto h = DisplayHarness { HarnessWindow::Shown, [](contour::config::Config& config) {
                                 auto withEcho = config.profiles.value().at("main");
                                 auto echo = contour::config::ExtensionConfig {
                                     .name = "echo",
                                     .path = "/ext/echo.wasm",
                                     .config = { { "events", "describe-followed" }, { "subscribe", "font" } },
                                     .runCommand = {}
                                 };
                                 withEcho.extensions.value() = { std::move(echo) };
                                 withEcho.statusLine.value().indicator.left = "[{Extension:echo}]";
                                 config.profiles.value().insert_or_assign("echo", std::move(withEcho));
                             } };
    auto in = std::ifstream { CONTOUR_TEST_ECHO_WASM, std::ios::binary };
    REQUIRE(in.good());
    auto const module =
        std::string { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
    REQUIRE(h.testApp.fileSystem().createDirectories("/ext").has_value());
    REQUIRE(h.testApp.fileSystem().writeFile("/ext/echo.wasm", module).has_value());
    REQUIRE((*h.session)(contour::actions::ChangeProfile { .name = "echo" }));

    auto const indicator = [&] {
        h.session->terminal().refreshRenderBuffer();
        return h.session->terminal().indicatorStatusLineDisplay().renderMainPageText();
    };
    auto const toldCellSize = [&](vtbackend::ImageSize cell) {
        return std::format("pt {}x{}]", cell.width.as<int>(), cell.height.as<int>());
    };
    h.pump();
    REQUIRE(h.display->hasRenderTarget());
    auto const before = h.display->cellSize();
    REQUIRE(QTest::qWaitFor([&] { return indicator().contains(toldCellSize(before)); }, 20'000));

    // Gone the way a scene-graph invalidation takes it: on the render thread.
    QSemaphore released;
    h.window->scheduleRenderJob(QRunnable::create([display = h.display.get(), &released]() {
                                    display->releaseRenderResources();
                                    released.release();
                                }),
                                QQuickWindow::NoStage);
    released.acquire();
    REQUIRE_FALSE(h.display->hasRenderTarget());

    // Asked for and approved while there is no render target: staged only. The next sync re-enters
    // createRenderer(), which materializes it.
    REQUIRE(h.display->fontSize().pt < RequestedFontSize);
    askedForFont(h);
    h.session->applyPendingFontChange(PermissionDecision::Allow, PermissionMemory::Once);
    REQUIRE(QTest::qWaitFor([&] {
        h.pump();
        return h.display->hasRenderTarget() && h.display->fontSize().pt == RequestedFontSize;
    }));
    REQUIRE(h.display->cellSize() != before);
    auto const after = h.display->cellSize();
    INFO("indicator: " << indicator());
    CHECK(QTest::qWaitFor([&] { return indicator().contains(toldCellSize(after)); }, 20'000));
}
#else
TEST_CASE("display: a font change staged without a render target reaches the status-line extensions",
          "[display][fonts][extensions][guest]")
{
    SKIP("the echo test guest is not built (CONTOUR_EXTENSIONS_BUNDLED=OFF)");
}
#endif

TEST_CASE("display: font zoom keeps the window fixed and changes the page size instead", "[display][fonts]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    // Bind the real WindowController: it is the only QWindow mutator, so if font zoom still resized the
    // window (the removed grid-restore path), window->size() below would change. The contract is the
    // opposite: the window and pane stay fixed and the terminal's columns/lines change instead.
    h.bindController();
    h.pump();

    auto const windowSizeBefore = h.window->size();
    auto const pageBefore = h.session->terminal().pageSize();

    // A large font step forces a clearly larger cell, so the fixed pane must hold fewer columns/lines.
    REQUIRE(h.display->fontSize().pt < 24.0);
    CHECK(h.display->setFontSize(text::FontSize { 24.0 }));
    // pageSize is republished over subsequent frames (recomputeGeometryAfterFontReconfig runs async);
    // wait for it to settle, mirroring the window-resize case above.
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return h.session->terminal().pageSize() != pageBefore;
    }));

    // The window (and therefore the pane) did NOT resize...
    CHECK(h.window->size() == windowSizeBefore);
    // ...but the page shrank: a bigger font at fixed pixels yields fewer columns and/or lines.
    auto const pageAfter = h.session->terminal().pageSize();
    CHECK(pageAfter.lines <= pageBefore.lines);
    CHECK(pageAfter.columns <= pageBefore.columns);

    // Shrinking the font back grows the page again, still without touching the window.
    CHECK(h.display->setFontSize(text::FontSize { 8.0 }));
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return h.session->terminal().pageSize() != pageAfter;
    }));
    CHECK(h.window->size() == windowSizeBefore);
    CHECK(h.session->terminal().pageSize().lines >= pageAfter.lines);
    CHECK(h.session->terminal().pageSize().columns >= pageAfter.columns);
}

TEST_CASE("display: a second window has its own display, session and controller", "[display][multiwindow]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness a;
    a.bindController();
    contour::test::SecondWindow b { a };
    CHECK(b.display.get() != a.display.get());
    CHECK(b.session.get() != a.session.get());
    CHECK(b.controller != a.controller);
    CHECK(b.controller->windowId() != a.controller->windowId());
    CHECK(b.display->fontSize().pt == a.display->fontSize().pt);
}

namespace
{

/// What a zoom elsewhere must leave alone.
struct PaneFontState
{
    double fontPt;
    vtbackend::ImageSize cellSize;
    vtbackend::PageSize pageSize;
    QSize windowSize;
    bool operator==(PaneFontState const&) const = default;
};

/// The font state a window's pane shows.
/// @param display The pane's display.
/// @param session The session it shows.
/// @param window  The window it sits in.
/// @return Its font size, cell size, page size and window size.
[[nodiscard]] PaneFontState paneFontState(contour::display::TerminalDisplay const& display,
                                          contour::session::TerminalSession const& session,
                                          QQuickWindow const& window)
{
    return PaneFontState { .fontPt = display.fontSize().pt,
                           .cellSize = display.cellSize(),
                           .pageSize = session.terminal().pageSize(),
                           .windowSize = window.size() };
}

[[nodiscard]] PaneFontState paneFontState(DisplayHarness const& h)
{
    return paneFontState(*h.display, *h.session, *h.window);
}

[[nodiscard]] PaneFontState paneFontState(contour::test::SecondWindow const& w)
{
    return paneFontState(*w.display, *w.session, *w.window);
}

std::ostream& operator<<(std::ostream& os, PaneFontState const& state)
{
    return os << std::format("{}pt, cell {}x{}, page {}x{}, window {}x{}",
                             state.fontPt,
                             state.cellSize.width.as<int>(),
                             state.cellSize.height.as<int>(),
                             state.pageSize.columns.value,
                             state.pageSize.lines.value,
                             state.windowSize.width(),
                             state.windowSize.height());
}

/// How many font steps a zoom takes: enough that a change elsewhere cannot hide in rounding.
constexpr auto ZoomSteps = 6;

/// Zooms @p session in ZoomSteps times, pumping both windows after each step and a few frames after the
/// last, so whatever the zoom posts has run.
void zoomIn(contour::session::TerminalSession& session,
            DisplayHarness const& a,
            contour::test::SecondWindow const& b)
{
    for ([[maybe_unused]] auto const step: std::views::iota(0, ZoomSteps))
    {
        CHECK(session(contour::actions::IncreaseFontSize {}));
        a.pump();
        std::ignore = b.pump();
    }
    for ([[maybe_unused]] auto const settle: std::views::iota(0, 5))
    {
        QTest::qWait(10);
        a.pump();
        std::ignore = b.pump();
    }
}

} // namespace

TEST_CASE("display: a font zoom in one window leaves another window's font alone",
          "[display][fonts][multiwindow]")
{
    // Pins the contract for two windows of one application, as Ctrl+Shift+N opens them: a font zoom belongs
    // to the pane it was issued in, so the other window's font, cell, page and window sizes stay as they
    // were.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness a;
    a.bindController();
    contour::test::SecondWindow const b { a };

    SECTION("zoom in B")
    {
        auto const before = paneFontState(a);
        zoomIn(*b.session, a, b);
        CHECK(paneFontState(a) == before);
        CHECK(b.display->fontSize().pt > before.fontPt);
    }

    SECTION("zoom in A")
    {
        auto const before = paneFontState(b);
        zoomIn(*a.session, a, b);
        CHECK(paneFontState(b) == before);
        CHECK(a.display->fontSize().pt > before.fontPt);
    }

    SECTION("rejected size")
    {
        auto const beforeA = paneFontState(a);
        auto const beforeB = paneFontState(b);
        CHECK_FALSE(b.display->setFontSize(text::FontSize { 300.0 }));
        a.pump();
        std::ignore = b.pump();
        CHECK(paneFontState(a) == beforeA);
        CHECK(paneFontState(b) == beforeB);
    }

    SECTION("A hidden during the zoom")
    {
        auto const before = paneFontState(a);
        a.window->hide();
        zoomIn(*b.session, a, b);
        a.window->show();
        a.pump();
        std::ignore = b.pump();
        CHECK(paneFontState(a) == before);
        CHECK(b.display->fontSize().pt > before.fontPt);
    }

    SECTION("window opened after a zoom")
    {
        zoomIn(*a.session, a, b);
        REQUIRE(a.display->fontSize().pt > a.testApp.app().config().profile().fonts.value().size.pt);
        contour::test::SecondWindow const c { a };
        CHECK(c.display->fontSize().pt == a.testApp.app().config().profile().fonts.value().size.pt);
        CHECK(c.display->fontSize().pt != a.display->fontSize().pt);
    }
}

TEST_CASE("display: a font-size change with resize reports echoed locally does not deadlock",
          "[display][fonts]")
{
    // The page a new font fits is applied under the terminal lock, and with in-band resize reports on (DECSET
    // 2048) the resize reports it. With SRM reset the report is echoed, which parses and takes that lock
    // again: the report goes out once the lock is released.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.feedAndSettle("\033[12l\033[?2048h");
    auto const pageBefore = h.session->terminal().pageSize();
    auto const reportsBefore = h.sentInput().size();

    vtbackend::test::failOnDeadlock(10s, [&] {
        REQUIRE(h.display->setFontSize(text::FontSize { 24.0 }));
        for ([[maybe_unused]] auto const round: std::views::iota(0, 50))
        {
            if (h.session->terminal().pageSize() != pageBefore)
                break;
            QTest::qWait(10);
            h.pump();
        }
    });

    auto const page = h.session->terminal().pageSize();
    REQUIRE(page != pageBefore);
    CHECK(h.sentInput()
              .substr(reportsBefore)
              .contains(std::format("\033[48;{};{};", page.lines.value, page.columns.value)));
}

TEST_CASE("display: font-size and opacity actions run through the live display", "[display][actions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    namespace actions = contour::actions;

    // Font-size actions mutate the renderer + reflow geometry against the live render target (the
    // display-less session early-returns these), so they only execute end-to-end here.
    auto const sizeStart = h.display->fontSize().pt;
    CHECK((*h.session)(actions::IncreaseFontSize {}));
    h.pump();
    CHECK(h.display->fontSize().pt > sizeStart);
    CHECK((*h.session)(actions::DecreaseFontSize {}));
    h.pump();
    CHECK((*h.session)(actions::ResetFontSize {}));
    h.pump();

    // Opacity actions clamp and re-render.
    CHECK((*h.session)(actions::IncreaseOpacity {}));
    CHECK((*h.session)(actions::DecreaseOpacity {}));
    h.pump();
}

TEST_CASE("display: a font-size change on one session does not leak to another on tab switch",
          "[display][fonts][session]")
{
    // End-to-end pin for the font-leaks-across-tabs fix (TerminalDisplay::setSession re-seeds the shared
    // renderer's font from the incoming session on the hasRenderTarget() rebind path). The single
    // display/_renderer is reused across tabs; without the re-seed it keeps whatever font the last-active
    // tab pushed, so switching back to a tab shows the OTHER tab's font. The per-session _profile
    // isolation is covered headlessly in the TerminalSession tests; this proves the RENDERER follows the
    // active session across a rebind.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    namespace actions = contour::actions;
    h.pump();

    // Session A (the harness session) is the "first tab": record the font the renderer shows for it.
    auto const fontA = h.display->fontSize().pt;

    // Session B is a "second tab": a distinct session bound onto the SAME display.
    auto secondPty = std::make_unique<vtpty::ChannelPty>(
        vtbackend::PageSize { vtbackend::LineCount(25), vtbackend::ColumnCount(80) });
    auto sessionB = contour::test::makeTestSession(
        &h.testApp.app().sessionsManager(), std::move(secondPty), h.testApp.app());

    // Switch to B, then increase B's font. The renderer now shows B's larger font.
    h.display->setSession(sessionB.get());
    h.pump();
    CHECK((*sessionB)(actions::IncreaseFontSize {}));
    CHECK((*sessionB)(actions::IncreaseFontSize {}));
    h.pump();
    auto const fontB = h.display->fontSize().pt;
    REQUIRE(fontB > fontA); // B is now clearly larger than A ever was

    // Switch BACK to A. The renderer must be re-seeded to A's own (smaller) font — the bug was that it
    // stayed at B's font.
    h.display->setSession(h.session.get());
    h.pump();
    CHECK(h.display->fontSize().pt == fontA);
    CHECK(h.display->fontSize().pt != fontB);

    // A's own profile never grew (its size is session-local), and B kept its larger size.
    CHECK(h.session->profile().fonts.value().size.pt == fontA);
    CHECK(sessionB->profile().fonts.value().size.pt == fontB);

    // Wind B down (close its PTY so the blocked reader wakes) before it is destroyed; A stays attached
    // for the harness's normal teardown.
    sessionB->terminate();
    QCoreApplication::processEvents();
    sessionB.reset();
}

TEST_CASE("display: selection, clipboard and mark actions run through the live display", "[display][actions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    namespace actions = contour::actions;

    h.feedAndSettle("alpha beta gamma\r\ndelta epsilon\r\n"sv);

    // Build a selection, copy it, then clear it — CopySelection reaches the clipboard through the
    // real QGuiApplication, CancelSelection tears the selection down.
    CHECK((*h.session)(actions::CreateSelection { .delimiters = " " }));
    CHECK((*h.session)(actions::CopySelection { .format = contour::actions::CopyFormat::Text }));
    CHECK((*h.session)(actions::CancelSelection {}));
    h.pump();

    // Mark navigation + copy-previous-mark-range over the seeded scrollback.
    CHECK((*h.session)(actions::ScrollMarkUp {}));
    CHECK((*h.session)(actions::ScrollMarkDown {}));
    CHECK((*h.session)(actions::CopyPreviousMarkRange {}));

    // Clear history + reset repaints from an empty grid.
    CHECK((*h.session)(actions::ClearHistoryAndReset {}));
    h.pump();
}

TEST_CASE("display: search and vi-mode paths render through the live display", "[display][actions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    namespace actions = contour::actions;

    h.feedAndSettle("needle in a haystack\r\nanother needle here\r\n"sv);

    // Search highlight + match navigation + clearing the highlight, each re-rendered. The match
    // navigators return whether a match was focused (false with no active search prompt); the point
    // here is that the handlers execute end-to-end without crashing, so their return is not asserted.
    CHECK((*h.session)(actions::SearchReverse {}));
    (void) (*h.session)(actions::FocusNextSearchMatch {});
    (void) (*h.session)(actions::FocusPreviousSearchMatch {});
    CHECK((*h.session)(actions::NoSearchHighlight {}));
    h.pump();
}

TEST_CASE("display: title and color-preference updates repaint the live display", "[display][state]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    // OSC 0 sets the window title; the resolved title must reflect it and the change reaches the
    // display's title signal.
    h.feedAndSettle("\033]0;coverage title\a"sv);
    CHECK(QTest::qWaitFor([&] { return h.session->title().contains(QStringLiteral("coverage title")); }));

    // A runtime color-preference flip (dark<->light) re-derives the palette and repaints.
    h.session->updateColorPreference(vtbackend::ColorPreference::Light);
    h.pump();
    h.session->updateColorPreference(vtbackend::ColorPreference::Dark);
    h.pump();
}

TEST_CASE("display: alt-screen switches drive bufferChanged through the live display", "[display][state]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;

    // Entering/leaving the alternate screen (DECSET/DECRST 1049) flips the terminal's active screen
    // type, which the terminal reports via TerminalSession::bufferChanged -> the posted display
    // update. Driving it through VT sequences exercises that primary<->alt buffer-change path and its
    // scrollbar-visibility re-evaluation end-to-end.
    REQUIRE(h.session->terminal().screenType() == vtbackend::ScreenType::Primary);
    h.feedAndSettle("\033[?1049h"sv); // enter alt screen
    CHECK(QTest::qWaitFor(
        [&] { return h.session->terminal().screenType() == vtbackend::ScreenType::Alternate; }));
    h.pump();

    h.feedAndSettle("\033[?1049l"sv); // back to primary
    CHECK(QTest::qWaitFor(
        [&] { return h.session->terminal().screenType() == vtbackend::ScreenType::Primary; }));
    h.pump();
}

TEST_CASE("display: resize-to-display and mouse-cursor-shape run through the live display",
          "[display][geometry]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // resizeTerminalToDisplaySize refits the grid to the item's current pixel extent (real renderer +
    // session present), a path only reachable with a live display.
    CHECK_NOTHROW(h.display->resizeTerminalToDisplaySize());
    h.pump();

    // The mouse-cursor-shape setter drives the QQuickItem cursor; every shape must apply cleanly.
    for (auto const shape: { contour::input::MouseCursorShape::Hidden,
                             contour::input::MouseCursorShape::PointingHand,
                             contour::input::MouseCursorShape::IBeam,
                             contour::input::MouseCursorShape::Arrow })
        CHECK_NOTHROW(h.display->setMouseCursorShape(shape));
    h.pump();
}

TEST_CASE("display: window show-mode changes run through the live display", "[display][geometry]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // Maximize/normal/fullscreen toggles drive the QWindow show mode via the WindowController choke
    // point; under a real compositor each transition executes and re-renders. (The compositor may not
    // honor every mode for a bare window, so assert only that the calls run + a frame grabs.)
    CHECK_NOTHROW(h.display->setWindowMaximized());
    h.pump();
    CHECK_NOTHROW(h.display->setWindowNormal());
    h.pump();
    CHECK_NOTHROW(h.display->toggleFullScreen());
    h.pump();
    CHECK_NOTHROW(h.display->toggleFullScreen());
    h.pump();
}

TEST_CASE("display: re-configuring a display leaves a maximized window maximized", "[display][geometry]")
{
    // Regression: maximize the window, then split — the window must STAY maximized. A split gives its
    // new leaf a fresh TerminalDisplay whose first render sync creates a renderer and POSTS
    // configureDisplay(). configureDisplay() used to re-assert the profile's (default: non-maximized)
    // window state, calling setWindowNormal() -> showNormal() and dropping the user's maximized state.
    // Here we drive the exact posted call directly on the same live session and assert the state holds.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller =
        h.bindController(); // so windowController() resolves and the show-mode actually applies

    controller.setWindowMaximized(*h.display);
    h.pump();

    // The compositor may refuse to maximize a bare window; only assert the invariant when it took hold
    // (otherwise there is no maximized state to preserve — not a failure of the fix).
    if (h.window->visibility() != QQuickWindow::Visibility::Maximized)
    {
        WARN("Compositor did not honor maximize for a bare window; skipping the invariant assertion.");
        return;
    }

    // The split-leaf renderer-setup path: re-run configureDisplay() on the already-maximized window.
    CHECK_NOTHROW(h.session->configureDisplay());
    h.pump();

    // Post-fix: configureDisplay() no longer touches window show-mode, so the window stays maximized.
    CHECK(h.window->visibility() == QQuickWindow::Visibility::Maximized);
}

TEST_CASE("display: an incidental hint refresh does not re-arm the resize grid while maximized",
          "[display][geometry]")
{
    // [P2] defense-in-depth: maximizing clears the WM size-increment (showWithoutSizeIncrements) so the
    // window fills the screen exactly. An INCIDENTAL hint refresh while maximized — a split's font
    // reconcile, a DPR settle, a title-bar toggle — must NOT re-write a non-zero increment (a sub-cell
    // gap around the maximized window on WMs honoring PResizeInc, and a potential maximize-drop).
    // Restoring to normal must, by contrast, re-arm the grid.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller = h.bindController();

    controller.setWindowMaximized(*h.display);
    h.pump();
    if (h.window->visibility() != QQuickWindow::Visibility::Maximized)
    {
        WARN("Compositor did not honor maximize for a bare window; skipping the increment assertion.");
        return;
    }
    // Maximize zeroed the increment.
    CHECK(h.window->sizeIncrement() == QSize(0, 0));

    // Incidental refresh (default RespectWindowState): the increment must stay zeroed while maximized.
    controller.updateSizeHintsFor(*h.display,
                                  contour::window::WindowController::HintApplyMode::RespectWindowState);
    h.pump();
    CHECK(h.window->sizeIncrement() == QSize(0, 0));

    // Restoring to normal re-establishes the interactive-resize grid (Full mode inside setWindowNormal).
    controller.setWindowNormal(*h.display);
    h.pump();
    CHECK(h.window->sizeIncrement() != QSize(0, 0));
}

TEST_CASE("display: font DPI and refresh-rate/screen hooks re-derive metrics on the live display",
          "[display][metrics]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // applyFontDPI reloads the font at the current content scale; onRefreshRateChanged and
    // onScreenChanged re-derive the screen-dependent terminal facts (refresh rate, max image size).
    // All three are the per-screen hooks that fire on a monitor/DPI change; drive them directly.
    CHECK_NOTHROW(h.display->applyFontDPI());
    h.pump();
    CHECK_NOTHROW(h.display->onRefreshRateChanged());
    CHECK_NOTHROW(h.display->onScreenChanged());
    h.pump();
}

TEST_CASE("display: input-method events compose and query on the live display", "[display][ime]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.pump();

    // Preedit (composition in progress) then a committed string: both flow through inputMethodEvent,
    // and the committed text must reach the PTY.
    {
        QInputMethodEvent preedit; // preedit-only (empty commit string): the composition branch
        QCoreApplication::sendEvent(h.display.get(), &preedit);
    }
    {
        QInputMethodEvent commit;
        commit.setCommitString(QStringLiteral("Z"));
        QCoreApplication::sendEvent(h.display.get(), &commit);
    }
    CHECK(h.sentInput().contains('Z'));

    // The IME queries the display for its cursor rectangle / font / anchor — all must return
    // without crashing while a session is attached.
    CHECK_NOTHROW(h.display->inputMethodQuery(Qt::ImCursorRectangle));
    CHECK_NOTHROW(h.display->inputMethodQuery(Qt::ImFont));
    CHECK_NOTHROW(h.display->inputMethodQuery(Qt::ImAnchorRectangle));
    CHECK_NOTHROW(h.display->inputMethodQuery(Qt::ImEnabled));
}

TEST_CASE("display: the accessibility interface reports the caret", "[display][a11y]")
{
    // The event side cannot be asserted here: delivery needs an attached assistive client, and neither
    // the offscreen platform nor CI has one. So this drives the interface DIRECTLY -- which is also what
    // an AT-SPI or UIA bridge does once a client attaches. The decisions those events are built from are
    // unit-tested without Qt at all (CaretReportGate_test, CellRectangle_test, ViewportTextIndex_test).
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    contour::display::TerminalAccessible::installFactory();

    auto* accessible = QAccessible::queryAccessibleInterface(h.display.get());
    REQUIRE(accessible != nullptr);
    CHECK(accessible->role() == QAccessible::Terminal);
    CHECK(accessible->isValid());

    auto* textInterface =
        static_cast<QAccessibleTextInterface*>(accessible->interface_cast(QAccessible::TextInterface));
    REQUIRE(textInterface != nullptr);

    // The caret offset tracks what the terminal was told to draw.
    h.feedAndSettle("\033[1;1H"sv);
    auto const atOrigin = textInterface->cursorPosition();
    h.feedAndSettle("\033[3;5H"sv);
    auto const moved = textInterface->cursorPosition();
    CHECK(moved != atOrigin);

    // characterRect is what a magnifier reads to place its viewport, so it must be a real, non-empty
    // rectangle rather than a default-constructed one.
    auto const caretRect = textInterface->characterRect(moved);
    CHECK(caretRect.width() > 0);
    CHECK(caretRect.height() > 0);

    CHECK(textInterface->characterCount() > 0);
    CHECK_NOTHROW(accessible->rect());
    CHECK_NOTHROW(h.display->reportAccessibleCaret());
    CHECK_NOTHROW(h.display->resetAccessibleCaret());
}

TEST_CASE("display: the accessibility text interface reads the viewport column-aligned", "[display][a11y]")
{
    // This is the read a platform bridge issues after every caret move -- macOS turns AXValue into
    // text(0, characterCount()) -- so it runs on the GUI thread, holding the terminal lock, once per
    // keystroke. It used to call lineTextAt() once per CHARACTER, which rebuilds the whole line each
    // time: quadratic in the line length, and wrong besides, because lineTextAt() TRIMS leading
    // whitespace, so a column offset indexed into a shifted string.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    contour::display::TerminalAccessible::installFactory();
    auto* accessible = QAccessible::queryAccessibleInterface(h.display.get());
    REQUIRE(accessible != nullptr);
    auto* text =
        static_cast<QAccessibleTextInterface*>(accessible->interface_cast(QAccessible::TextInterface));
    REQUIRE(text != nullptr);

    // Read the grid width rather than assuming it: the harness reflows its page to the display's pixel
    // size, so the flat layout's stride is whatever that reflow settled on. A row is its cells, then
    // the newline that ends it.
    auto const columns = [&] {
        auto const lock = std::lock_guard { h.session->terminal() };
        return unbox<int>(h.session->terminal().pageSize().columns);
    }();
    auto const stride = columns + 1;

    // Catch2 cannot print a QString, so every comparison goes through std::string.
    auto const readAt = [&](int from, int to) {
        return text->text(from, to).toStdString();
    };

    // Two LEADING spaces on purpose -- that is the half the trimming bug destroyed.
    h.feedAndSettle("\033[2J\033[1;1H  indented\033[2;1Hsecond"sv);

    CHECK(readAt(0, 10) == "  indented");
    CHECK(readAt(0, 2) == "  ");

    // A row boundary yields the newline, and only it.
    CHECK(readAt(columns, columns + 1) == "\n");
    CHECK(readAt(columns - 1, columns + 2) == " \ns");

    // The next row starts one stride along.
    CHECK(readAt(stride, stride + 6) == "second");

    // The whole viewport is exactly as long as the offset space it is addressed by.
    auto const whole = text->text(0, text->characterCount());
    CHECK(whole.size() == text->characterCount());
    CHECK(whole.toStdString().starts_with("  indented"));

    SECTION("a wide character's continuation cell reads as one padding space")
    {
        // U+4F60 U+597D, two columns each, then an ASCII column: five columns, five codepoints.
        h.feedAndSettle("\033[2J\033[1;1H\xe4\xbd\xa0\xe5\xa5\xbdX"sv);
        CHECK(readAt(0, 5) == "\xe4\xbd\xa0 \xe5\xa5\xbd X");
    }

    SECTION("a non-BMP character survives as a whole surrogate pair")
    {
        // U+1F600, two columns wide and TWO UTF-16 code units, so a column is no longer a QChar index.
        // The old mid(column, 1) sliced the pair and handed the OS a lone high surrogate.
        h.feedAndSettle("\033[2J\033[1;1H\xf0\x9f\x98\x80"sv);
        CHECK(readAt(0, 1) == "\xf0\x9f\x98\x80");
        CHECK(text->text(0, 1).size() == 2); // both halves, not one
    }
}

TEST_CASE("display: every event a caret report emits is one Qt will deliver", "[display][a11y]")
{
    // The union hazard (see notifyAbout() in TerminalAccessible.cpp) makes a mis-subjected event fail
    // SILENTLY -- Qt drops it and prints "Invalid child in QAccessibleEvent". So assert on the whole
    // prompt lifecycle, which is what exercises every emission site: appear, move, vanish.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    contour::display::TerminalAccessible::installFactory();
    h.display->forceActiveFocus();

    auto* accessible = dynamic_cast<contour::display::TerminalAccessible*>(
        QAccessible::queryAccessibleInterface(h.display.get()));
    REQUIRE(accessible != nullptr);

    AccessibleEventProbe::reset();
    auto* const previous = QAccessible::installUpdateHandler(&AccessibleEventProbe::handle);

    // Driven directly: the production entry point gates on an attached assistive client, and neither
    // this environment nor CI has one.
    h.feedAndSettle("\033]133;A\033\\$ \033]133;B\033\\"sv); // prompt appears
    accessible->reportCaret();
    auto const afterAppear = AccessibleEventProbe::Emitted;

    h.feedAndSettle("x"sv); // caret walks the prompt
    accessible->reportCaret();

    h.feedAndSettle("\r\n"sv); // prompt scrolls / the command runs
    accessible->reportCaret();

    accessible->reportLocation();

    QAccessible::installUpdateHandler(previous);

    CHECK(afterAppear > 0); // the prompt branch really ran
    CHECK(AccessibleEventProbe::Emitted > afterAppear);
    CHECK(AccessibleEventProbe::Undeliverable == 0);
}

TEST_CASE("display: the accessible text is the page on display", "[display][a11y]")
{
    // DECPCCM reset: page 1 stays on display while the cursor writes to page 3. An assistive client reads
    // what is shown, and the caret, on another page, is not in view.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    contour::display::TerminalAccessible::installFactory();
    auto* accessible = dynamic_cast<contour::display::TerminalAccessible*>(
        QAccessible::queryAccessibleInterface(h.display.get()));
    REQUIRE(accessible != nullptr);

    h.feedAndSettle("\033[2J\033[Hpage one"sv);
    REQUIRE(accessible->text(QAccessible::Value).trimmed() == QStringLiteral("page one")); // the caret's line
    // PPA 3, coupled, two rows of text there; then back to page 1.
    h.feedAndSettle("\033[3 P\033[Hpage three\033[3;1Hrow three\033[1 P"sv);
    h.feedAndSettle("\033[?64l\033[3 P\033[3;4H"sv); // DECPCCM reset, the cursor to page 3
    REQUIRE(h.session->terminal().displayedPageIndex() == vtbackend::PageIndex(0));

    CHECK(accessible->text(0, 8) == QStringLiteral("page one"));
    CHECK(accessible->cursorPosition() == 0);
    CHECK(accessible->text(QAccessible::Value).isEmpty()); // the caret's line is on no page in view
}

TEST_CASE("display: the prompt interface leaves Qt's accessibility cache with its display", "[display][a11y]")
{
    // Issue #2015, end to end: a real session whose OSC 133 marks make the prompt genuinely appear, so
    // the interface is registered by the production path rather than by the test. ~TerminalAccessible
    // explains the ownership rule this asserts; TerminalAccessible_test.cpp gates it in CI.
    //
    // Asserting on the id rather than on the interface keeps the check itself safe: it compares
    // pointers and never dereferences a freed one.
    REQUIRE_DISPLAY_OR_SKIP();
    auto harness = std::make_unique<DisplayHarness>();

    contour::display::TerminalAccessible::installFactory();
    harness->display->forceActiveFocus();

    // OSC 133 A/B: the prompt-start / prompt-end pair that gives livePromptSpan() something to report,
    // and thus the only thing that brings the prompt child interface into existence.
    harness->feedAndSettle("\033]133;A\033\\$ \033]133;B\033\\"sv);

    auto* accessible = dynamic_cast<contour::display::TerminalAccessible*>(
        QAccessible::queryAccessibleInterface(harness->display.get()));
    REQUIRE(accessible != nullptr);

    // Driven directly: reportAccessibleCaret() gates on an attached assistive client, and neither the
    // test environment nor CI has one.
    accessible->reportCaret();
    REQUIRE(accessible->childCount() == 1); // the prompt branch really ran

    auto* prompt = accessible->child(0);
    REQUIRE(prompt != nullptr);
    auto const promptId = QAccessible::uniqueId(prompt);
    REQUIRE(QAccessible::accessibleInterface(promptId) == prompt);

    harness.reset(); // deletes the display, and with it the terminal's accessible interface

    CHECK(QAccessible::accessibleInterface(promptId) == nullptr);
}

TEST_CASE("display: mouse press/move drive selection and the cursor shape on the live display",
          "[display][mouse]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("some selectable text on the screen\r\n");

    // A press-drag-release with the left button drives the display's selection machinery and its
    // mouse-cursor-shape updates (I-beam over text) — the display-coupled mouse path.
    auto const press = [&](QEvent::Type type, QPointF pos, Qt::MouseButton btn) {
        QMouseEvent ev(type, pos, h.display->mapToGlobal(pos), btn, btn, Qt::NoModifier);
        QCoreApplication::sendEvent(h.display.get(), &ev);
    };
    press(QEvent::MouseButtonPress, QPointF(20, 20), Qt::LeftButton);
    press(QEvent::MouseMove, QPointF(120, 20), Qt::LeftButton);
    // Drag ABOVE and BELOW the content area during the selection: this is the auto-scroll trigger
    // (computeAutoScrollInfo derives direction -1/+1 from the mouse position vs the content bounds).
    press(QEvent::MouseMove, QPointF(120, -40), Qt::LeftButton); // above -> scroll up into history
    h.pump();
    press(QEvent::MouseMove, QPointF(120, 5000), Qt::LeftButton); // below -> scroll down
    h.pump();
    press(QEvent::MouseButtonRelease, QPointF(120, 20), Qt::LeftButton);
    h.pump();

    // Direct cursor-shape setter (used by hideWhileTyping and hover-over-hyperlink).
    CHECK_NOTHROW(h.display->setMouseCursorShape(contour::input::MouseCursorShape::Hidden));
    CHECK_NOTHROW(h.display->setMouseCursorShape(contour::input::MouseCursorShape::IBeam));
    CHECK_NOTHROW(h.display->setMouseCursorShape(contour::input::MouseCursorShape::PointingHand));
    h.pump();
}

namespace
{
/// Sends a synthetic QMouseEvent of @p type/@p button at the display-item-local logical position @p
/// pos, exactly as the real windowing system would deliver it to TerminalDisplay's event handlers.
void sendMouse(contour::display::TerminalDisplay* display,
               QEvent::Type type,
               QPointF pos,
               Qt::MouseButton button = Qt::LeftButton)
{
    QMouseEvent ev(type, pos, display->mapToGlobal(pos), button, button, Qt::NoModifier);
    QCoreApplication::sendEvent(display, &ev);
}

/// The item-local LOGICAL pixel position of a grid cell's top-left corner.
///
/// makeMouseCellLocation() (SessionInput.cpp) walks this mapping in reverse -- logical position *
/// devicePixelRatio -> DEVICE pixel -> minus the renderer's pageMargin -> divided by the device
/// cellSize -> grid row/column. Going forward through the identical quantities (gridMetrics(),
/// devicePixelRatio()) is what makes a synthetic drag name an EXACT cell regardless of font metrics
/// or the test machine's DPI, rather than a guessed pixel offset that happens to land inside one.
[[nodiscard]] QPointF logicalCellTopLeft(contour::display::TerminalDisplay& display,
                                         vtbackend::LineOffset line,
                                         vtbackend::ColumnOffset column)
{
    // Offset by the main page's top row, because this is the INVERSE of what the production hit-test
    // does: geometry::mainPageRowNear subtracts mainPageTopRow() to turn a pixel into a main-page
    // relative line, while mapTopLeft treats its argument as a SCREEN row. The two agree only while
    // that row is zero -- the default bottom status line -- so without this a profile with a top
    // status line would land every synthetic click statusLineHeight() rows above its target, and the
    // failure would read as a selection bug rather than a test-harness one.
    auto const screenLine = line + unbox<int>(display.session().terminal().mainPageTopRow());
    auto const devicePoint = display.gridMetrics().mapTopLeft(screenLine, column);
    auto const dpr = display.devicePixelRatio();
    return { double(devicePoint.x) / dpr, double(devicePoint.y) / dpr };
}

/// The item-local logical pixel position of a point INSIDE a grid cell (its top-left plus a half-cell
/// nudge), so a drag reliably lands inside the target cell rather than exactly on its boundary, where
/// rounding could tip it into the previous row/column.
[[nodiscard]] QPointF logicalCellCenter(contour::display::TerminalDisplay& display,
                                        vtbackend::LineOffset line,
                                        vtbackend::ColumnOffset column)
{
    auto const topLeft = logicalCellTopLeft(display, line, column);
    auto const cellSize = display.gridMetrics().cellSize;
    auto const dpr = display.devicePixelRatio();
    return topLeft
           + QPointF(double(cellSize.width.as<int>()) / dpr / 2.0,
                     double(cellSize.height.as<int>()) / dpr / 2.0);
}
} // namespace

TEST_CASE("display: FollowHyperlink over a hovered OSC-8 link opens it via the launcher",
          "[display][launcher]")
{
    // The hovered-hyperlink lookup only resolves after a real render (the hover state is updated on
    // the display), so this path is exercised here rather than headlessly. Seed an OSC-8 remote link,
    // hover its first cell, then dispatch FollowHyperlink and assert the injected launcher recorded the
    // openUrl (no browser launched).
    //
    // The cell's position comes from the display's own geometry: the grid begins right of the gutter, so a
    // pixel guessed at the top-left lands on the gutter, and the link is never hovered.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    namespace actions = contour::actions;

    h.display->forceActiveFocus();
    h.feedAndSettle("\033]8;;https://example.com/page\033\\LINK\033]8;;\033\\\r\n"sv);

    // A pointer with no button down reaches the display as a hover, through hoverMoveEvent().
    auto const onLink = logicalCellCenter(*h.display, vtbackend::LineOffset(0), vtbackend::ColumnOffset(0));
    auto hover =
        QHoverEvent(QEvent::HoverMove, onLink, h.display->mapToGlobal(onLink), onLink, Qt::NoModifier);
    QCoreApplication::sendEvent(h.display.get(), &hover);
    h.pump();
    REQUIRE(h.session->terminal().isMouseHoveringHyperlink());

    auto const before = h.testApp.launcher().openedUrls.size();
    CHECK((*h.session)(actions::FollowHyperlink {}));
    REQUIRE(h.testApp.launcher().openedUrls.size() == before + 1);
    CHECK(h.testApp.launcher().openedUrls.back().toString().toStdString() == "https://example.com/page");
}

TEST_CASE("display: a mouse drag spanning multiple lines selects the exact cell range", "[display][mouse]")
{
    // The headless Selection/Selector tests (Terminal_selection_test.cpp) inject CellLocation
    // directly and never exercise the pixel math a real drag runs through -- makeMouseCellLocation's
    // device-pixel round trip via gridMetrics().pageMargin, cellSize and mainPageRowNear. Driving
    // real QMouseEvents through the live TerminalDisplay is the only path that also exercises that
    // translation, so this is where a rounding or off-by-one in the pixel->cell mapping would show up
    // for a selection spanning more than one row -- as opposed to a bug in Selector::ranges() itself,
    // which is already covered headlessly.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("0123456789\r\n"
                    "ABCDEFGHIJ\r\n"
                    "abcdefghij\r\n"
                    "9876543210\r\n");

    auto const from =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(0), .column = vtbackend::ColumnOffset(3) };
    auto const to =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(2), .column = vtbackend::ColumnOffset(4) };

    // The MouseMove before the press is what a real windowing system always delivers -- the pointer
    // arrives via motion before a button event fires -- so the drags below are written in that order
    // to stay faithful to it, not because the press needs it: sendMousePressEvent now anchors at the
    // cell it was given. The bare-press case, which a fast click really does produce, is covered by
    // its own test rather than by omitting the move here.
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, from.line, from.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, from.line, from.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseButtonRelease, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();

    REQUIRE(h.session->terminal().selectionAvailable());
    CHECK(h.session->terminal().isSelectionComplete());

    // Row 0 from column 3 to the right margin, row 1 whole, row 2 from column 0 up to column 4 --
    // exactly Selection::ranges()'s documented 3-line shape (first partial, inner full, last partial).
    CHECK(h.session->terminal().extractSelectionText()
          == "3456789\n"
             "ABCDEFGHIJ\n"
             "abcde");
}

TEST_CASE("display: a press beside the line numbers is the gutter's, and one on the block column folds",
          "[display][mouse][gutter]")
{
    // Through the real hit-test: the pixel names a gutter column, and the configured layout names the
    // segment that column belongs to -- six columns of line numbers, then the block column.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h { HarnessWindow::Shown, [](contour::config::Config& config) {
                                config.gutter.value().lineNumbers = vtbackend::LineNumberMode::Absolute;
                            } };
    h.display->forceActiveFocus();
    h.feedAndSettle("\033]133;A\033\\$ \033]133;B\033\\make\r\n\033]133;C\033\\boom\r\n\033]133;D;2\033\\");
    auto const& terminal = h.session->terminal();

    // The centre of gutter column @p column beside the first row, in the item's logical pixels. The
    // gutter ends where the grid begins, so it starts eight cells before that.
    auto const metrics = h.display->gridMetrics();
    auto const dpr = h.display->devicePixelRatio();
    auto const cellWidth = unbox<int>(metrics.cellSize.width);
    auto const gutterColumnCentre = [&](int column) {
        auto const x = metrics.pageMargin.left - (8 * cellWidth) + (column * cellWidth) + (cellWidth / 2);
        auto const y = metrics.pageMargin.top + (unbox<int>(metrics.cellSize.height) / 2);
        return QPointF { double(x) / dpr, double(y) / dpr };
    };

    // On the line numbers the press acts on nothing, and the drag into the grid that follows selects
    // nothing either: its press never reached the grid.
    auto const inGrid = logicalCellCenter(*h.display, vtbackend::LineOffset(1), vtbackend::ColumnOffset(3));
    sendMouse(h.display.get(), QEvent::MouseButtonPress, gutterColumnCentre(2));
    sendMouse(h.display.get(), QEvent::MouseMove, inGrid);
    sendMouse(h.display.get(), QEvent::MouseButtonRelease, inGrid);
    h.pump();
    CHECK(terminal.foldState().empty());
    CHECK_FALSE(terminal.selectionAvailable());

    // The block column keeps its fold control, across both of its cells: its far one, here.
    sendMouse(h.display.get(), QEvent::MouseButtonPress, gutterColumnCentre(6));
    sendMouse(h.display.get(), QEvent::MouseButtonRelease, gutterColumnCentre(6));
    h.pump();
    CHECK_FALSE(terminal.foldState().empty());
}

TEST_CASE("display: dragging a double-clicked word past its line freezes the search highlight",
          "[display][mouse]")
{
    // Regression: updateSelectionMatches() re-derives the search pattern from the CURRENT selection
    // text on every mouse-move of a WordWiseSelection, so its other-occurrences highlight tracks a
    // double-click as it grows into a longer word. But RenderBufferBuilder's search-match scanner
    // matches the pattern's bytes -- newlines included -- against the flat, single-line stream of
    // rendered cells; once the drag crosses a line boundary the "word" becomes a multi-line blob that
    // keeps changing on every further move and essentially never matches anything stable, so the
    // highlight visibly jumped around the screen for as long as the drag continued. The fix freezes
    // the pattern the moment the selection stops fitting on one line, rather than feeding the scanner
    // an ever-growing, newline-bearing target.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("hello world\r\n"
                    "second row\r\n"
                    "third here\r\n");

    // Double-click on "hello" (column 2, line 0): press, release, then a second press at the same
    // spot within the terminal's 1000ms multi-click window (Terminal::_clickCounter).
    auto const wordPos =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(0), .column = vtbackend::ColumnOffset(2) };
    sendMouse(
        h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, wordPos.line, wordPos.column));
    h.pump();
    sendMouse(h.display.get(),
              QEvent::MouseButtonPress,
              logicalCellCenter(*h.display, wordPos.line, wordPos.column));
    h.pump();
    sendMouse(h.display.get(),
              QEvent::MouseButtonRelease,
              logicalCellCenter(*h.display, wordPos.line, wordPos.column));
    h.pump();
    QTest::qWait(100);
    sendMouse(h.display.get(),
              QEvent::MouseButtonPress,
              logicalCellCenter(*h.display, wordPos.line, wordPos.column));
    h.pump();

    REQUIRE(h.session->terminal().extractSelectionText() == "hello");
    auto const patternAfterDoubleClick = h.session->terminal().search().pattern;
    CHECK(patternAfterDoubleClick == U"hello");

    // Drag across two further line boundaries (in one jump, as a fast drag would deliver it).
    auto const dragTo =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(2), .column = vtbackend::ColumnOffset(3) };
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, dragTo.line, dragTo.column));
    h.pump();

    // The selected text keeps growing normally...
    CHECK(h.session->terminal().extractSelectionText()
          == "hello world\n"
             "second row\n"
             "third");
    // ...but the search pattern must have frozen at the original single-line word, not followed it.
    CHECK(h.session->terminal().search().pattern == patternAfterDoubleClick);

    sendMouse(h.display.get(),
              QEvent::MouseButtonRelease,
              logicalCellCenter(*h.display, dragTo.line, dragTo.column));
    h.pump();
}

TEST_CASE("display: a press with no fresh preceding move still anchors at the press position",
          "[display][mouse]")
{
    // Regression for the "fast drag drifts" bug: Terminal::sendMousePressEvent has a pixelPosition
    // argument but never converts it to a cell -- handleMouseSelection() anchors on
    // _currentMousePosition, which ONLY Terminal::sendMouseMoveEvent ever writes. A real windowing
    // system usually delivers a hover/move at the click point before the press, which is why a SLOW,
    // deliberate drag hides this: the anchor is fresh. A fast flick can arrive as a bare press with the
    // pointer's last recorded position stale from wherever it idled beforehand (a prior selection, a
    // different pane, ...), so the drag then extends from that stale point instead of the actual click
    // -- the whole selected region appears to have "moved".
    //
    // This is reproduced here directly: move to one spot, then press and drag at a DIFFERENT spot with
    // no move in between -- exactly the gap between the two event types the fix must close.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("0123456789\r\n"
                    "ABCDEFGHIJ\r\n"
                    "abcdefghij\r\n"
                    "9876543210\r\n");

    auto const stalePosition =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(2), .column = vtbackend::ColumnOffset(4) };
    auto const from =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(0), .column = vtbackend::ColumnOffset(3) };
    auto const to =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(2), .column = vtbackend::ColumnOffset(4) };

    // Leave the pointer's last-known position somewhere else entirely (no press here -- this only
    // updates the hover-tracked _currentMousePosition, mirroring the pointer idling after a previous,
    // unrelated interaction).
    sendMouse(h.display.get(),
              QEvent::MouseMove,
              logicalCellCenter(*h.display, stalePosition.line, stalePosition.column));
    h.pump();

    // Press directly at `from` with NO intervening MouseMove there -- the gap a fast flick leaves.
    sendMouse(
        h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, from.line, from.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseButtonRelease, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();

    // The drag must run from the ACTUAL press position (from) to `to`, not from the stale hover
    // position -- i.e. the selection must not have silently anchored somewhere the pointer never was
    // pressed down.
    CHECK(h.session->terminal().extractSelectionText()
          == "3456789\n"
             "ABCDEFGHIJ\n"
             "abcde");
}

TEST_CASE("display: dragging upward across lines selects the same range as dragging downward",
          "[display][mouse]")
{
    // Selection::ranges() normalizes from/to by lexicographic order before building per-line ranges
    // (Selector.cpp's prepare()); the direction the mouse actually moved must not matter to the
    // resulting text. This pins that symmetry through the real pixel-driven mouse path rather than
    // through Selection::extend() called directly.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("0123456789\r\n"
                    "ABCDEFGHIJ\r\n"
                    "abcdefghij\r\n");

    auto const top =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(0), .column = vtbackend::ColumnOffset(2) };
    auto const bottom =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(2), .column = vtbackend::ColumnOffset(6) };

    // Downward: press at top, release at bottom. Every press is preceded by a MouseMove to the SAME
    // position, because that is what a real windowing system does -- the pointer arrives via motion
    // before a button event fires. (The press itself now also anchors at the cell it landed on, so
    // this sequence no longer DEPENDS on the preceding move; it stays because it is the realistic
    // event order, and the bare-press case has its own test above.)
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, bottom.line, bottom.column));
    h.pump();
    sendMouse(h.display.get(),
              QEvent::MouseButtonRelease,
              logicalCellCenter(*h.display, bottom.line, bottom.column));
    h.pump();
    auto const downward = h.session->terminal().extractSelectionText();

    sendMouse(h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonRelease, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    REQUIRE(h.session->terminal().extractSelectionText().empty()); // plain click cleared it

    // The terminal's multi-click counter (Terminal::_clickCounter, a ClickCounter on the terminal's
    // injected steady clock) counts presses within 1s of REAL elapsed time here: this session runs on
    // TerminalClocks::system(), unlike the headless MockTerm tests, whose manual clock moves only when a
    // test advances it. Without a real pause here, this press lands within that window of the deselect
    // click above and the one before it, so it reads as a double/triple-click and selects a word or a
    // whole line instead of starting a plain drag.
    QTest::qWait(1100);

    // Upward: press at bottom, release at top.
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, bottom.line, bottom.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, bottom.line, bottom.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonRelease, logicalCellCenter(*h.display, top.line, top.column));
    h.pump();
    auto const upward = h.session->terminal().extractSelectionText();

    CHECK(downward
          == "23456789\n"
             "ABCDEFGHIJ\n"
             "abcdefg");
    CHECK(upward == downward);
}

TEST_CASE("display: a multi-line drag selection extends and shrinks live as the mouse moves",
          "[display][mouse]")
{
    // A selection is a live, redrawn thing while InProgress, not just a value read once at release.
    // Each intermediate MouseMove must already report the range up to THAT point -- so this checks
    // extractSelectionText() after every move, not only after the final release.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    h.feedAndSettle("first line\r\n"
                    "second row\r\n"
                    "third here\r\n");

    auto const anchor =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(0), .column = vtbackend::ColumnOffset(0) };
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, anchor.line, anchor.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, anchor.line, anchor.column));
    h.pump();

    // Still on line 0: single-line partial selection.
    sendMouse(h.display.get(),
              QEvent::MouseMove,
              logicalCellCenter(*h.display, vtbackend::LineOffset(0), vtbackend::ColumnOffset(4)));
    h.pump();
    CHECK(h.session->terminal().extractSelectionText() == "first");

    // Extends onto line 1: two-line selection, first line taken whole to its right margin.
    sendMouse(h.display.get(),
              QEvent::MouseMove,
              logicalCellCenter(*h.display, vtbackend::LineOffset(1), vtbackend::ColumnOffset(5)));
    h.pump();
    CHECK(h.session->terminal().extractSelectionText()
          == "first line\n"
             "second");

    // Extends onto line 2: three-line selection -- first and second line each taken whole, third
    // partial. This is the "middle line(s) rendered full" branch of Selector.cpp's ranges().
    sendMouse(h.display.get(),
              QEvent::MouseMove,
              logicalCellCenter(*h.display, vtbackend::LineOffset(2), vtbackend::ColumnOffset(4)));
    h.pump();
    CHECK(h.session->terminal().extractSelectionText()
          == "first line\n"
             "second row\n"
             "third");

    // Retracting back onto line 1 must shrink the selection again, not merely stop growing it.
    sendMouse(h.display.get(),
              QEvent::MouseMove,
              logicalCellCenter(*h.display, vtbackend::LineOffset(1), vtbackend::ColumnOffset(2)));
    h.pump();
    CHECK(h.session->terminal().extractSelectionText()
          == "first line\n"
             "sec");

    sendMouse(h.display.get(),
              QEvent::MouseButtonRelease,
              logicalCellCenter(*h.display, vtbackend::LineOffset(1), vtbackend::ColumnOffset(2)));
    h.pump();
    CHECK(h.session->terminal().isSelectionComplete());
}

TEST_CASE("display: a multi-line drag selecting a wrapped logical line copies it as one run",
          "[display][mouse]")
{
    // A line that wraps is still ONE logical line: dragging from inside it, across the wrap point,
    // must not insert a newline at the wrap boundary the way it does at a real row break. This drives
    // that through the same pixel-mapped mouse path as the fixed-width case above, so a regression in
    // wrappedLine() handling under the real makeMouseCellLocation() path would show up here even
    // though it is invisible to a direct-CellLocation Selection test.
    //
    // Deliberately does NOT resize the window (CSI 8 needs a bound controller and a settled OS-window
    // round trip to actually change pageSize() -- see the controller-routed resize tests above): the
    // harness reflows the profile's default page to whatever the 800x600 display and its resolved font
    // actually fit, so the column count is read back rather than assumed -- writing a line ten columns
    // longer than that is enough to get a real wrap boundary at a known column.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    // Settle any pending geometry/font reflow left over from a PREVIOUS test case before reading
    // pageSize() and deriving click positions from gridMetrics() -- both are snapshots of the live
    // renderer, and this suite runs every case in one process, so a font/DPI change a prior test made
    // can still be mid-flight (recomputeGeometryAfterFontReconfig runs async) when this one starts.
    h.pump();
    h.pump();
    auto const columns = unbox<int>(h.session->terminal().pageSize().columns);
    REQUIRE(columns > 0);

    // Row 0 fills the page exactly (built by repeating the alphabet, so it fits whatever width this
    // display/font combination actually resolves to); "mnop" is the wrapped continuation on row 1.
    auto constexpr Alphabet = "abcdefghijklmnopqrstuvwxyz"sv;
    auto rowOne = std::string {};
    while (rowOne.size() < size_t(columns))
        rowOne += Alphabet;
    rowOne.resize(size_t(columns));

    // No CR/LF between rowOne and "mnop": an autowrap only commits the Wrapped line flag
    // (Screen::crlfIfWrapPending) once the NEXT character is WRITTEN, and it does that as an IMPLICIT
    // wrap -- \r\n right after filling the last column instead runs linefeed() directly (LF is handled
    // by the parser, never reaching crlfIfWrapPending), which never sets the flag and would make this
    // a false negative rather than what it looks like it is testing.
    h.feedAndSettle(rowOne + "mnop");
    h.feedAndSettle("\r\nthird\r\n"sv);
    // isLineWrapped() marks the CONTINUATION line (row 1 here), not the line it wrapped from -- see
    // LineFlag::Wrapped, set on the chunk a wrap produces, never on the one it wrapped out of.
    REQUIRE(h.session->terminal().isLineWrapped(vtbackend::LineOffset(1)));

    // Row 0 holds `rowOne` (wrapped), row 1 holds "mnop" then a real line break, row 2 holds "third".
    auto const from = vtbackend::CellLocation { .line = vtbackend::LineOffset(0),
                                                .column = vtbackend::ColumnOffset(columns - 3) };
    auto const to =
        vtbackend::CellLocation { .line = vtbackend::LineOffset(1), .column = vtbackend::ColumnOffset(1) };

    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, from.line, from.column));
    h.pump();
    sendMouse(
        h.display.get(), QEvent::MouseButtonPress, logicalCellCenter(*h.display, from.line, from.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseMove, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();
    sendMouse(h.display.get(), QEvent::MouseButtonRelease, logicalCellCenter(*h.display, to.line, to.column));
    h.pump();

    // No newline at the wrap point: the tail of row 0 ("xyz", its last 3 columns) concatenates
    // directly with the head of row 1 ("mn", its first 2 columns of "mnop").
    auto const expectedFirstPart = rowOne.substr(size_t(columns - 3), 3);
    CHECK(h.session->terminal().extractSelectionText() == expectedFirstPart + "mn");
}

TEST_CASE("display: focus in/out toggle the terminal's focus state on the live display", "[display][focus]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller = h.bindController();
    auto& manager = h.testApp.app().sessionsManager();

    // A session is born unfocused (Settings::focused is false for every contour session) — focus is
    // granted by the manager, never assumed. @see TerminalSession's createSettingsFromConfig.
    REQUIRE_FALSE(h.session->terminal().focused());

    QFocusEvent focusIn(QEvent::FocusIn);
    QCoreApplication::sendEvent(h.display.get(), &focusIn);
    h.pump();
    // A Qt focus-in on a display routes through the manager, which is the single VT-focus authority:
    // it focuses this session AND records the display's window as the focus owner.
    CHECK(h.session->terminal().focused());
    CHECK(manager.focusedWindow() == controller.displayedWorkspace());

    QFocusEvent focusOut(QEvent::FocusOut);
    QCoreApplication::sendEvent(h.display.get(), &focusOut);
    h.pump();
    CHECK_FALSE(h.session->terminal().focused());

    // Focus events must not desync the session — it stays alive and renders.
    CHECK(h.session->terminal().pageSize().lines.value > 0);
}

TEST_CASE("display: revoking the window's focus ownership leaves its live session unfocused",
          "[display][focus][window]")
{
    // Alt-tabbing away from Contour revokes the window's focus ownership, which must unfocus the live
    // session so a DECSET 1004 application is told. (That the QWindow::activeChanged signal is wired to
    // this revoke is pinned headlessly in FocusRouting_test; here it runs against a real display.)
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller = h.bindController();
    auto& manager = h.testApp.app().sessionsManager();

    // Focus the session the way production does, through a Qt focus-in on its display.
    QFocusEvent focusIn(QEvent::FocusIn);
    QCoreApplication::sendEvent(h.display.get(), &focusIn);
    h.pump();
    REQUIRE(h.session->terminal().focused());
    REQUIRE(manager.focusedWindow() == controller.displayedWorkspace());

    manager.clearFocusedWindow(controller.displayedWorkspace());
    h.pump();
    CHECK_FALSE(manager.focusedWindow().has_value());
    CHECK_FALSE(h.session->terminal().focused());
}

TEST_CASE("display: blur-behind and programmatic resize route through the live display", "[display][window]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // setWindowFullScreen and setBlurBehind are the show-mode/decoration entry points not covered by
    // the maximize/normal toggles above; each runs its windowController() lookup + guard.
    CHECK_NOTHROW(h.display->setWindowFullScreen());
    CHECK_NOTHROW(h.display->setWindowNormal());
    CHECK_NOTHROW(h.display->setBlurBehind(true));
    CHECK_NOTHROW(h.display->setBlurBehind(false));
    h.pump();

    // Programmatic resize requests (CSI 8 t / 4 t style) route through the display to the controller.
    CHECK_NOTHROW(h.display->resizeWindow(vtbackend::LineCount(30), vtbackend::ColumnCount(100)));
    CHECK_NOTHROW(h.display->resizeWindow(vtbackend::Width(900), vtbackend::Height(700)));
    h.pump();
}

TEST_CASE("display: a display outside any window takes its blur and its diagnostics", "[display][window]")
{
    // A profile change or a focus event reaches a display its window has let go of, as a closing pane's.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto* const parent = h.display->parentItem();
    h.display->setParentItem(nullptr);
    REQUIRE(h.display->window() == nullptr);

    CHECK_NOTHROW(h.display->setBlurBehind(true));
    CHECK_NOTHROW(h.display->setBlurBehind(false));
    CHECK_NOTHROW(h.display->logDisplayInfo());

    h.display->setParentItem(parent);
    h.pump();
}

TEST_CASE("display: display-coupled session actions run against a live display", "[display][actions]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    namespace actions = contour::actions;

    // These actions forward to the attached display (fullscreen/title-bar/IME toggles) — with a real
    // display present they take the non-guard branch, unlike the display-less tests.
    CHECK((*h.session)(actions::ToggleFullscreen {}));
    CHECK((*h.session)(actions::ToggleTitleBar {}));
    CHECK((*h.session)(actions::ToggleInputMethodHandling {}));
    h.pump();

    // SaveScreenshot / CopyScreenshot arm the deferred readback on the real display.
    auto const shot = std::filesystem::temp_directory_path()
                      / std::format("contour-action-shot-{}.png", QCoreApplication::applicationPid());
    h.session->app(); // keep app alive (obvious, documents intent)
    CHECK((*h.session)(actions::CopyScreenshot {}));
    h.pump();
    std::filesystem::remove(shot);
}

TEST_CASE("display: the screen-state dump reaches paint() on the live display", "[display][dump]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.feedAndSettle("content for the state dump\r\n");

    // doDumpState arms the dump; paint() (render thread) services it on the next frame, running the
    // screen-state serialization path (terminal + renderer inspect). Pump frames so paint() consumes
    // it. (The screenshot half of the at-exit dump is a documented offscreen gap; the screen-state
    // dump itself runs here under a live render loop.)
    CHECK_NOTHROW(h.display->doDumpState());
    for (int i = 0; i < 5; ++i)
        h.pump();
}

TEST_CASE("display: buffer-change and redraw notifications run on the live display", "[display][buffer]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;

    // bufferChanged updates scrollbar visibility + repaints; drive it directly for both screen types.
    CHECK_NOTHROW(h.display->bufferChanged(vtbackend::ScreenType::Alternate));
    h.pump();
    CHECK_NOTHROW(h.display->bufferChanged(vtbackend::ScreenType::Primary));
    h.pump();

    // renderBufferUpdated / scheduleRedraw are the per-frame refresh entry points from the parser
    // thread — invoking them on a live display must schedule a repaint without crashing.
    CHECK_NOTHROW(h.display->scheduleRedraw());
    CHECK_NOTHROW(h.display->renderBufferUpdated());
    h.pump();
}

TEST_CASE("display: controller-routed window operations run against a live bound controller",
          "[display][controller]")
{
    DisplayHarness h;
    auto& controller = h.bindController();
    h.pump();

    // With a controller bound, windowController() resolves, so the display's window-geometry paths
    // route through the controller choke point instead of no-oping.

    // CSI 8 t: resize the window to a cell count (resizeWindow -> resizeWindowForPage).
    CHECK_NOTHROW(h.display->resizeWindow(vtbackend::LineCount(30), vtbackend::ColumnCount(100)));
    h.pump();

    // CSI 4 t: resize to a pixel content area (resizeWindow(Width,Height) -> resizeWindowForContentPixels).
    CHECK_NOTHROW(h.display->resizeWindow(vtbackend::Width(640), vtbackend::Height(480)));
    h.pump();

    // Show-mode transitions through the controller (maximize/normal/fullscreen), each the window
    // authority's job.
    CHECK_NOTHROW(controller.setWindowMaximized(*h.display));
    h.pump();
    CHECK_NOTHROW(controller.setWindowNormal(*h.display));
    h.pump();
    CHECK_NOTHROW(h.display->toggleFullScreen());
    h.pump();
    CHECK_NOTHROW(h.display->toggleFullScreen());
    h.pump();
}

TEST_CASE("display: VT-driven window resize requests route through the bound controller",
          "[display][controller]")
{
    DisplayHarness h;
    h.bindController();
    h.pump();

    // CSI 8 ; rows ; cols t — the application asks to resize the window in character cells.
    h.feedAndSettle("\033[8;24;100t"sv);
    h.pump();

    // CSI 4 ; height ; width t — resize in pixels.
    h.feedAndSettle("\033[4;480;640t"sv);
    h.pump();

    SUCCEED("VT resize requests routed through the controller without crashing");
}

namespace
{
/// The extent PaneNode.qml gives the FIRST card's terminal of a side-by-side split of two leaves, in a
/// window of @p windowSize drawn with @p inputs: what the app's chrome makes of the space the window-size
/// solver counted, measured from the QML itself.
/// @param sessions The `terminalSessions` the panes' chrome reads, as Main.qml's engine has it.
[[nodiscard]] QSizeF firstCardTerminalExtent(contour::window::ChromeInputs const& inputs,
                                             QSize windowSize,
                                             QObject& sessions)
{
    QQmlEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("terminalSessions"), &sessions);
    qmlRegisterType<contour::test::StubContourTerminal>("Contour.Terminal", 1, 0, "ContourTerminal");
    contour::test::installChromeStyle(engine,
                                      contour::test::ChromeSetup { .row = inputs.row,
                                                                   .font = inputs.font,
                                                                   .windowControls = {},
                                                                   .accessibility = inputs.accessibility,
                                                                   .appearance = inputs.appearance,
                                                                   .scheme = inputs.scheme,
                                                                   .density = inputs.density });
    contour::test::MockSession left;
    contour::test::MockSession right;
    auto split = contour::test::MockPaneProxy { /*leaf*/ false,
                                                new contour::test::MockPaneProxy(/*leaf*/ true),
                                                new contour::test::MockPaneProxy(/*leaf*/ true) };
    split.first()->setSession(&left);
    split.second()->setSession(&right);
    split.setOrientation(static_cast<int>(vtworkspace::SplitState::Vertical));

    QQuickWindow window;
    window.resize(windowSize);
    window.show();
    REQUIRE(QTest::qWaitForWindowExposed(&window));
    QQmlComponent component(&engine, QUrl(QStringLiteral("qrc:/qt/qml/Contour/Ui/PaneNode.qml")));
    INFO("PaneNode.qml: " << component.errorString().toStdString());
    REQUIRE(component.isReady());
    auto const paneNode = std::unique_ptr<QObject>(component.createWithInitialProperties(
        { { "node", QVariant::fromValue(static_cast<QObject*>(&split)) }, { "visiblePanes", 2 } }));
    auto* root = qobject_cast<QQuickItem*>(paneNode.get());
    REQUIRE(root != nullptr);
    root->setParentItem(window.contentItem());
    root->setSize(QSizeF(windowSize));

    // The SplitView lays out on polish: wait for the second card to be placed beside the first.
    auto const terminals = [root] {
        return root->findChildren<contour::test::StubContourTerminal*>();
    };
    REQUIRE(QTest::qWaitFor([&] {
        auto const found = terminals();
        return found.size() == 2
               && std::ranges::any_of(found, [](auto const* t) { return t->mapToScene({}).x() > 0; })
               && std::ranges::all_of(found, [](auto const* t) { return t->height() > 0; });
    }));
    auto const found = terminals();
    auto const* first = *std::ranges::min_element(
        found, {}, [](auto const* terminal) { return terminal->mapToScene({}).x(); });
    return first->size();
}
} // namespace

TEST_CASE("display: content-driven resize refuses, then resizes once the session is the active tab",
          "[display][controller][resize]")
{
    // The content-driven-resize choke point (applyContentDrivenResize) solves the pane tree against the
    // model: it resizes only if the requesting display's session is the active tab's leaf. The harness
    // builds a live session+display but does NOT register it in the controller's vtworkspace window, so the
    // resize is refused until we mint a model tab whose leaf carries this session's id. This exercises
    // BOTH the refusal branch and the real happy path (contentSizeForLeaf -> osWindow->resize()), which
    // need a live renderer (cellSize) and so are only reachable through this display-gated harness.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    auto& controller = h.bindController();
    h.pump();

    auto& model = h.testApp.app().sessionsManager().model();

    // Before registration: the session is not in any tab of the controller's window, so findLeaf misses
    // and the content-driven resize is refused (returns false, window untouched).
    auto const sizeBefore = h.window->size();
    CHECK_FALSE(controller.resizeWindowForPage(
        *h.display, vtbackend::PageSize { vtbackend::LineCount(30), vtbackend::ColumnCount(100) }));
    CHECK(h.window->size() == sizeBefore);

    // Register the harness session as the active tab's leaf: mint a model tab in the controller's window
    // and adopt its leaf's SessionId so activeModelTab()->findLeaf(session.modelSessionId()) resolves.
    auto* tab = model.createTab(controller.displayedWorkspace());
    REQUIRE(tab != nullptr);
    REQUIRE(tab->rootPane() != nullptr);
    h.session->setModelSessionId(tab->rootPane()->session());
    h.pump();

    // Now the resize is accepted: the single-pane tab is the identity case, so the window becomes the
    // leaf content requirement plus the (zero, in this harness) chrome. Assert it actually changed.
    auto const accepted = controller.resizeWindowForPage(
        *h.display, vtbackend::PageSize { vtbackend::LineCount(30), vtbackend::ColumnCount(100) });
    CHECK(accepted);
    h.pump();
    CHECK(h.window->size() != sizeBefore);

    // The pixel entry (CSI 4 t) shares the same choke point and is likewise accepted now.
    CHECK(controller.resizeWindowForContentPixels(
        *h.display, vtbackend::ImageSize { vtbackend::Width(640), vtbackend::Height(480) }));
    h.pump();

    // Split side by side at one half, the harness session staying in the FIRST card: the window must now
    // hold twice the leaf's width with its card's content inset, its header, and the cards' inset on every
    // edge. The single-pane answer
    // for the same page is the leaf's own extent (the identity case above), so it is the yardstick.
    auto const page = vtbackend::PageSize { vtbackend::LineCount(30), vtbackend::ColumnCount(100) };
    REQUIRE(controller.resizeWindowForPage(*h.display, page));
    h.pump();
    auto const leafExtent = h.window->size();

    REQUIRE(model.splitActivePane(tab->id(), vtworkspace::SplitState::Vertical, 0.5) != nullptr);
    REQUIRE(tab->rootPane()->first()->session() == h.session->modelSessionId());
    h.pump();

    auto const chrome = h.testApp.app().splitChrome(h.window->devicePixelRatio());
    REQUIRE(controller.resizeWindowForPage(*h.display, page));
    h.pump();
    CHECK(h.window->width() == (2 * (leafExtent.width() + (2 * chrome.leafInset))) + (2 * chrome.rootInset));
    CHECK(h.window->height()
          == leafExtent.height() + (2 * chrome.leafInset) + chrome.leafHeader + (2 * chrome.rootInset));

    // And what the solver counted is what the cards draw: the first card's terminal -- below its header,
    // inside the inset, beside the gap -- holds exactly the requested page.
    h.display->setSize(firstCardTerminalExtent(
        h.testApp.app().chromeInputs(), h.window->size(), h.testApp.app().sessionsManager()));
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return h.session->terminal().totalPageSize() == page;
    }));
    CHECK(h.session->terminal().totalPageSize() == page);
}

TEST_CASE("display: releaseSession detaches the live session and clears the back-pointer",
          "[display][session]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.pump();

    // Rebinding the display's session to null routes through releaseSession(): it disconnects the
    // title signal, clears the session's _display back-pointer (since it still names this display),
    // and nulls the display's own session. The session object stays alive (owned by the harness).
    REQUIRE(h.session->display() == h.display.get());
    h.display->setSession(nullptr);
    h.pump();
    CHECK(h.session->display() == nullptr);
    CHECK_FALSE(h.display->hasSession());

    // Re-attach so the harness teardown (which expects the session attached) runs its normal path.
    h.display->setSession(h.session.get());
    h.pump();
}

TEST_CASE("display: a session re-bound onto a resized display adopts the live grid, not its birth size",
          "[display][resize][session]")
{
    // End-to-end pin for the stale-tab-size fix (TerminalDisplay::setSession -> applyDisplaySizeToGrid
    // on hasRenderTarget()): after the window is resized, a session re-bound onto the ALREADY-rendering
    // display must be refit to the display's real extent, not left at the profile size it was born with
    // (the "new tab / switch to a background tab keeps 80x25 after a resize" bug). The manager's
    // spawn-time size inheritance is covered headlessly in TabSizeInheritance_test; this proves the
    // display-layer refit for a session that did NOT inherit (a background tab born at the default).
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.pump();

    // Resize the window well beyond the initial 800x600, and let the live loop reflow the first session.
    auto const pageBefore = h.session->terminal().totalPageSize();
    h.window->resize(1200, 820);
    h.display->setSize(QSizeF(1200, 820));
    // The display now fits a different grid than at startup.
    REQUIRE(QTest::qWaitFor([&] {
        h.pump();
        return h.session->terminal().totalPageSize() != pageBefore;
    }));
    auto const resizedGrid = h.session->terminal().totalPageSize();

    // A "background tab" session born at the small profile default (25x80), as createBackingSession would
    // produce for a brand-new window — deliberately NOT pre-sized to the resized display.
    auto const birthSize = vtbackend::PageSize { vtbackend::LineCount(25), vtbackend::ColumnCount(80) };
    auto secondPty = std::make_unique<vtpty::ChannelPty>(birthSize);
    auto second = contour::test::makeTestSession(
        &h.testApp.app().sessionsManager(), std::move(secondPty), h.testApp.app());
    REQUIRE(second->terminal().totalPageSize() == birthSize);

    // Bind the second session onto the SAME (already-rendering) display — the reused-display rebind path
    // a new tab / tab switch takes. The refit must bring it to the resized display's grid.
    h.display->setSession(second.get());
    h.pump();
    CHECK(second->terminal().totalPageSize() == resizedGrid);
    CHECK(second->terminal().totalPageSize() != birthSize);

    // Restore the original session for the harness's normal teardown, then wind the second one down
    // (close its PTY so the blocked reader wakes) before it is destroyed.
    h.display->setSession(h.session.get());
    h.pump();
    second->terminate();
    QCoreApplication::processEvents();
    second.reset();
}

namespace
{
/// How a display reaches the second session in the rebind tests.
enum class Rebind : uint8_t
{
    Direct = 0,  ///< setSession(second) straight from the first.
    ThroughNull, ///< setSession(nullptr) first, as a collapsing split's binding does.
};

/// When the second session of a rebind test gets its output.
enum class OutputAt : uint8_t
{
    AfterBind = 0, ///< Once the display shows it: its own output asks for the redraw.
    BeforeBind,    ///< Before the display ever showed it, as a background tab's: only the bind can.
};

/// A wall of inverse X's, then a status request whose answer says it was all parsed.
constexpr auto WallOfX = std::string_view { "\033[2J\033[H\033[7m"
                                            "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"
                                            "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"
                                            "\033[0m\033[5n" };

/// Writes WallOfX into @p pty and waits until its terminal parsed all of it.
void writeWallOfX(vtpty::ChannelPty& pty)
{
    pty.feed(WallOfX);
    REQUIRE(QTest::qWaitFor([&] { return pty.stdinSnapshot().contains("\033[0n"); }));
}

/// Binds a second session onto the harness's (blank) display as @p how says, with WallOfX written into it
/// at @p when.
/// @return The frame before the bind, and the one showing the second session's output.
[[nodiscard]] std::pair<QImage, QImage> framesOfRebound(DisplayHarness& h, Rebind how, OutputAt when)
{
    auto secondPty = std::make_unique<vtpty::ChannelPty>(
        vtbackend::PageSize { vtbackend::LineCount(25), vtbackend::ColumnCount(80) });
    auto* const pty = secondPty.get();
    auto second = contour::test::makeTestSession(
        &h.testApp.app().sessionsManager(), std::move(secondPty), h.testApp.app());
    second->start();
    if (when == OutputAt::BeforeBind)
        writeWallOfX(*pty);
    auto before = h.pump();
    if (how == Rebind::ThroughNull)
    {
        h.display->setSession(nullptr);
        std::ignore = h.pump();
    }
    h.display->setSession(second.get());
    std::ignore = h.pump();
    if (when == OutputAt::AfterBind)
        writeWallOfX(*pty);
    auto drawn = h.pump();

    // Back to the harness's own session for its teardown; the second is wound down before it goes.
    h.display->setSession(h.session.get());
    std::ignore = h.pump();
    second->terminate();
    QCoreApplication::processEvents();
    second.reset();
    return { std::move(before), std::move(drawn) };
}
} // namespace

TEST_CASE("display: a display rebound to another session renders that session's output",
          "[display][session][render]")
{
    // TerminalDisplay::setSession() is the documented rebinding seam (a session moving between displays);
    // the app's QML builds a display per pane, so this pins the seam itself, through a null as well.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    std::ignore = h.pump();
    auto const how = GENERATE(Rebind::Direct, Rebind::ThroughNull);
    auto const when = GENERATE(OutputAt::AfterBind, OutputAt::BeforeBind);
    CAPTURE(std::to_underlying(how), std::to_underlying(when));
    auto const [before, drawn] = framesOfRebound(h, how, when);
    REQUIRE_FALSE(before.isNull());
    REQUIRE_FALSE(drawn.isNull());
    // The wall itself, not merely a frame that differs: a cursor or status line repainting differs too,
    // over a display whose render buffer stayed empty.
    auto const metrics = h.display->gridMetrics();
    auto const wall = changedBounds(before, drawn, pageArea(h, drawn));
    CAPTURE(wall.width(), wall.height());
    CHECK(wall.width() >= 40 * unbox<int>(metrics.cellSize.width));
    CHECK(wall.height() >= 2 * unbox<int>(metrics.cellSize.height));
}

TEST_CASE("display: attaching a display to an already-closed session does not resize its dead PTY",
          "[display][session][close]")
{
    // Regression pin for the ConPTY teardown crash: closing a pane makes QML re-run the Loader
    // binding for the surviving panes, which re-enters TerminalDisplay::setSession() ->
    // TerminalSession::attachDisplay() while onClosed() is still unwinding. attachDisplay()
    // unconditionally called Terminal::resizeScreen(), so the resize reached a PTY that had already
    // been closed. On Windows that is fatal rather than merely pointless: ConPty::close()
    // invalidates the HPCON but leaves the slave alive, so the resize passed INVALID_HANDLE_VALUE
    // to ResizePseudoConsole, which dereferences it (access violation reading 0xffffffffffffffff).
    //
    // The unit-level half of this lives in vtpty's ConPty_test; here the whole GUI path is driven:
    // a real display re-attached to a real closed session must push no resize down to the device.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.pump();

    // Close the session the way the shell exiting does: terminate() closes the PTY device and drives
    // the session to its closed state.
    h.session->terminate();
    REQUIRE(QTest::qWaitFor([&] { return h.session->isClosed(); }));
    REQUIRE(h.pty->isClosed());

    // Whatever the close path itself did is not what this test is about; only what the *re-attach*
    // does after it.
    auto const resizesBeforeReattach = h.pty->resizesAfterClose();

    // The re-attach QML performs on the surviving panes. Detach first so setSession() takes the
    // full attachDisplay() path rather than an early-out on an unchanged session pointer.
    h.display->setSession(nullptr);
    h.pump();
    h.display->setSession(h.session.get());
    h.pump();

    // Attached, and no geometry was pushed into the closed device.
    CHECK(h.session->display() == h.display.get());
    CHECK(h.pty->resizesAfterClose() == resizesBeforeReattach);
}

TEST_CASE("display: IME cursor-position and surrounding-text queries read the live grid", "[display][ime]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.display->forceActiveFocus();
    // Put text on the current line and keep the cursor in the viewport so the in-viewport branches
    // of ImCursorPosition / ImSurroundingText run (returning the column and the line text).
    h.feedAndSettle("hello world"sv);

    auto const col = h.display->inputMethodQuery(Qt::ImCursorPosition);
    CHECK(col.toInt() >= 0);

    auto const surrounding = h.display->inputMethodQuery(Qt::ImSurroundingText);
    CHECK(surrounding.toString().contains(QStringLiteral("hello")));

    // Current selection is empty -> empty string.
    CHECK(h.display->inputMethodQuery(Qt::ImCurrentSelection).toString().isEmpty());
}

TEST_CASE("display: a Close event closes the PTY and emits terminated on the live display",
          "[display][close]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    h.pump();

    bool terminated = false;
    // Scope the connection to this test: the display outlives the stack `terminated` flag (harness
    // teardown emits terminated() again via closeDisplay()), so the connection MUST be severed before
    // the flag goes out of scope.
    auto const conn = QObject::connect(h.display.get(),
                                       &contour::display::TerminalDisplay::terminated,
                                       [&terminated]() { terminated = true; });

    // A QCloseEvent routed to the display closes the backing PTY and emits terminated().
    QCloseEvent closeEvent;
    QCoreApplication::sendEvent(h.display.get(), &closeEvent);
    CHECK(terminated);

    QObject::disconnect(conn);
}

// NOTE: The WindowController tab-title-edit seam (beginActiveTabTitleEdit → tabTitleEditRequested)
// is tested headlessly with real tabs in MultiWindow_test.cpp, where activeTabIndex() is populated;
// the DisplayHarness session is not registered as a model tab, so it cannot exercise that path.

// {{{ GUI-thread / render-thread teardown lifetimes
//
// Two crashes found by running the gated cases above — a resource the render thread reads mid-frame,
// torn down by the GUI thread:
//
//   Require(_renderTarget != nullptr)  in setFonts()  <- TerminalSession::applyPendingFontChange
//   assert(_session != nullptr)        in terminal()  <- paint() <- prepareFrameRhi <- prepare()
//
// The first three cases run UNGATED: a display that never had a window never had a render target, which
// reproduces the abort exactly and pins it in CI everywhere. The last two need real in-flight frames.

TEST_CASE("display: a font change approved with no render target is deferred, not fatal",
          "[display][font][teardown]")
{
    DisplayHarness const h { HarnessWindow::None };
    REQUIRE(h.display->hasSession());
    REQUIRE_FALSE(h.display->hasRenderTarget()); // never had a window, so never had one

    // OSC 50 in, permission answer back. setFonts() used to Require() a render target here and abort. The
    // request reaches the GUI thread through the display's queue, as every guarded request does.
    h.session->setFontDef(fontRequest(RequestedFontSize));
    QCoreApplication::processEvents();
    CHECK_NOTHROW(h.session->applyPendingFontChange(PermissionDecision::Allow, PermissionMemory::Once));

    // Deferred, not dropped: recorded as this session's own font, which every re-seeding path applies
    // once a render target exists again.
    CHECK(h.session->profile().fonts.value().size.pt == RequestedFontSize);
}

TEST_CASE("display: a font change approved after the pane detached is a silent no-op",
          "[display][font][teardown]")
{
    DisplayHarness h { HarnessWindow::None };

    // Request while attached (setFontDef needs a display to post through), then lose the pane before the
    // answer — a split collapse or closed tab. applyPendingFontChange() dereferenced _display blindly.
    h.session->setFontDef(fontRequest(RequestedFontSize));
    h.display->setSession(nullptr);
    REQUIRE(h.session->display() == nullptr);

    CHECK_NOTHROW(h.session->applyPendingFontChange(PermissionDecision::Allow, PermissionMemory::Once));

    // Re-attach so the fixture tears down along its normal path.
    h.display->setSession(h.session.get());
}

TEST_CASE("display: a session destroyed before its display leaves no dangling back-pointer",
          "[display][session][teardown]")
{
    // Teardown in the order no fixture used: SESSION first, while the display still names it. Only
    // ~TerminalDisplay detached, so this direction left _session dangling — and dangling is non-null, so
    // the frame path's guards pass it through. Built by hand: the harness deletes the display first.
    contour::test::TestApp testApp;
    auto display = std::make_unique<contour::display::TerminalDisplay>();
    auto session = contour::test::makeTestSession(&testApp.app().sessionsManager(),
                                                  std::make_unique<vtpty::ChannelPty>(vtbackend::PageSize {
                                                      vtbackend::LineCount(25), vtbackend::ColumnCount(80) }),
                                                  testApp.app());

    display->setSize(QSizeF(800, 600));
    display->setSession(session.get());
    REQUIRE(display->hasSession());
    REQUIRE(session->display() == display.get());

    session->terminate();
    QCoreApplication::processEvents();
    session.reset();

    // Null rather than dangling, and the display is still safe to use and to destroy.
    CHECK_FALSE(display->hasSession());
    CHECK_NOTHROW(display->scheduleRedraw());
    CHECK_NOTHROW(display.reset());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
}

TEST_CASE("display: a font change approved across a render-target teardown still lands",
          "[display][font][teardown]")
{
    // The gated half of the first case: the render target really goes and comes back. fontSize() reads
    // the *published* descriptions, so this is the only place the deferral is observable end-to-end.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness const h;
    h.pump();
    REQUIRE(h.display->hasRenderTarget());
    auto const sizeBefore = h.display->fontSize().pt;
    REQUIRE(sizeBefore < RequestedFontSize);

    askedForFont(h);

    // Destroy it the way a scene-graph invalidation does: on the render thread, where RHI resources
    // must be freed.
    QSemaphore released;
    h.window->scheduleRenderJob(QRunnable::create([display = h.display.get(), &released]() {
                                    display->releaseRenderResources();
                                    released.release();
                                }),
                                QQuickWindow::NoStage);
    released.acquire();
    REQUIRE_FALSE(h.display->hasRenderTarget());

    // The answer arrives with no render target to apply it to: staged only.
    h.session->applyPendingFontChange(PermissionDecision::Allow, PermissionMemory::Once);
    CHECK(h.display->fontSize().pt == sizeBefore); // nothing published yet

    // The next sync re-enters createRenderer(), which materializes whatever is staged.
    CHECK(QTest::qWaitFor([&] {
        h.pump();
        return h.display->fontSize().pt == RequestedFontSize;
    }));
    CHECK(h.display->hasRenderTarget());
}

TEST_CASE("display: rebinding the session under live frames does not tear a frame apart",
          "[display][session][teardown]")
{
    // The second crash: a rebinding pane torn out from under an in-flight frame. Why that races, and why
    // a fence answers it, is at TerminalDisplay::fenceRenderThread() — the correctness rests on that
    // argument, since this can only reproduce the shape, not an interleaving.
    //
    // QTest::qWait, NOT pump(): grabWindow() blocks the GUI thread for the whole frame, which is the one
    // interleaving that cannot crash. Only the free-running render loop can.
    REQUIRE_DISPLAY_OR_SKIP();
    DisplayHarness h;
    h.pump();

    auto secondPty = std::make_unique<vtpty::ChannelPty>(
        vtbackend::PageSize { vtbackend::LineCount(25), vtbackend::ColumnCount(80) });
    auto* second = secondPty.get();
    auto secondSession = contour::test::makeTestSession(
        &h.testApp.app().sessionsManager(), std::move(secondPty), h.testApp.app());

    for (auto round = 0; round < 10; ++round)
    {
        // Keep both terminals dirty so the render loop really has frames to run.
        h.pty->feed("first\r\n"sv);
        second->feed("second\r\n"sv);

        h.display->setSession(secondSession.get());
        QTest::qWait(5);
        h.display->setSession(h.session.get());
        QTest::qWait(5);
    }
    h.pump();

    // Both terminals survived, and the display ended up bound to the one it last refit.
    CHECK(h.session->display() == h.display.get());
    CHECK(h.session->terminal().totalPageSize().lines > vtbackend::LineCount(0));
    CHECK(secondSession->terminal().totalPageSize().lines > vtbackend::LineCount(0));

    secondSession->terminate();
    QCoreApplication::processEvents();
    secondSession.reset();
}
// }}}

// {{{ redraw coalescing
namespace
{

/// Counts the queued calls delivered to the object it filters: one per post() that reached it.
class QueuedCallCounter final: public QObject
{
  public:
    [[nodiscard]] int calls() const noexcept { return _calls; }

    bool eventFilter(QObject* watched, QEvent* event) override // Qt's signature, public as in QObject
    {
        if (event->type() == QEvent::MetaCall)
            ++_calls;
        return QObject::eventFilter(watched, event);
    }

  private:
    int _calls = 0;
};

} // namespace

TEST_CASE("display: redraw requests made before the event loop runs post one redraw", "[display][redraw]")
{
    // The parser thread requests a redraw after every batch it parses; under a flood that is many per
    // frame. Each used to post its own queued call to the GUI thread.
    DisplayHarness h { HarnessWindow::None };
    QCoreApplication::processEvents(); // whatever attaching the session posted

    auto counter = QueuedCallCounter {};
    h.display->installEventFilter(&counter);

    for ([[maybe_unused]] auto const request: std::views::iota(0, 100))
        h.display->scheduleRedraw();
    QCoreApplication::processEvents();
    CHECK(counter.calls() == 1);

    // Once that redraw has run, the next request posts again.
    h.display->scheduleRedraw();
    QCoreApplication::processEvents();
    CHECK(counter.calls() == 2);

    h.display->removeEventFilter(&counter);
}

TEST_CASE("display: a redraw whose queued call was dropped does not block the next one",
          "[display][redraw][teardown]")
{
    // A queued call that never runs must not leave the display waiting for it forever. The session
    // hand-off -- here a split collapse: detach, then re-attach -- is where a display starts over.
    DisplayHarness h { HarnessWindow::None };
    QCoreApplication::processEvents();

    auto counter = QueuedCallCounter {};
    h.display->installEventFilter(&counter);

    h.display->scheduleRedraw();
    QCoreApplication::removePostedEvents(h.display.get(), QEvent::MetaCall); // the queued redraw is dropped
    h.display->setSession(nullptr);
    h.display->setSession(h.session.get());
    QCoreApplication::processEvents(); // whatever re-attaching posted
    auto const before = counter.calls();

    h.display->scheduleRedraw();
    QCoreApplication::processEvents();
    CHECK(counter.calls() == before + 1);

    h.display->removeEventFilter(&counter);
}
// }}}

TEST_CASE("the probe driver measures echo through a real frame", "[contour][display]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    namespace latency = vthost::latency;
    DisplayHarness h;

    // The application the display's keys reach: the echo child, answering through the pty.
    auto written = std::string {};
    auto writtenLock = std::mutex {};
    auto echo = latency::EchoState {};
    h.pty->setWriteSink([&](std::string_view data, vtpty::InputKind /*kind*/) {
        for (auto const byte: data)
            if (auto const reply = latency::echoReply(echo, byte); !reply.bytes.empty())
                h.pty->feed(reply.bytes);
        auto const lock = std::scoped_lock { writtenLock };
        written += data;
    });
    h.pty->feed(latency::PromptText);

    auto const plan = latency::ProbePlan { .warmupKeys = 0, .measuredKeys = 3, .minGap = 1ms, .maxGap = 1ms };
    auto probe = latency::KeystrokeProbe(core::platform::defaultSteadyClock(), plan);
    auto finished = false;
    auto const driver =
        contour::display::LatencyProbeDriver(*h.window, *h.display, probe, [&] { finished = true; });

    REQUIRE(QTest::qWaitFor([&] { return finished; }, 5000));

    auto const result = probe.result();
    CHECK(result.phase == latency::ProbePhase::Finished);
    CHECK(result.firstPrompt.has_value());
    REQUIRE(result.keystrokes.size() == 3);
    for (auto const keystroke: result.keystrokes)
        CHECK(keystroke > core::platform::SteadyDuration::zero());
    REQUIRE(QTest::qWaitFor(
        [&] {
            auto const lock = std::scoped_lock { writtenLock };
            return written == std::string { "abc" } + latency::QuitByte;
        },
        2000));
}

TEST_CASE("the probe driver outlives its display", "[contour][display]")
{
    REQUIRE_DISPLAY_OR_SKIP();
    namespace latency = vthost::latency;
    DisplayHarness h;

    // No prompt is fed, so the probe waits for it until its timeout, while the window keeps swapping frames
    // with the display already gone: the driver's frame handler must not reach for it.
    auto const plan = latency::ProbePlan { .warmupKeys = 0, .measuredKeys = 1, .promptTimeout = 200ms };
    auto probe = latency::KeystrokeProbe(core::platform::defaultSteadyClock(), plan);
    auto finished = false;
    auto const driver =
        contour::display::LatencyProbeDriver(*h.window, *h.display, probe, [&] { finished = true; });
    h.display.reset();

    REQUIRE(QTest::qWaitFor(
        [&] {
            h.pump();
            return finished;
        },
        5000));
    CHECK(probe.result().phase == latency::ProbePhase::PromptTimedOut);
}
