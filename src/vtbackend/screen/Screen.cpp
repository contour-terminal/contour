// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/screen/Screen.hpp>

#include <vtbackend/Logging.hpp>
#include <vtbackend/core/FileUrl.hpp>
#include <vtbackend/core/LineFlags.hpp>
#include <vtbackend/core/RowMove.hpp>
#include <vtbackend/graphics/KittyInflate.hpp>
#include <vtbackend/graphics/KittyMediaPolicy.hpp>
#include <vtbackend/graphics/KittyPlaceholders.hpp>
#include <vtbackend/graphics/MessageParser.hpp>
#include <vtbackend/graphics/SixelParser.hpp>
#include <vtbackend/graphics/SixelPiece.hpp>
#include <vtbackend/graphics/regis/ReGISContext.hpp>
#include <vtbackend/graphics/regis/ReGISParser.hpp>
#include <vtbackend/graphics/regis/ReGISRasterizer.hpp>
#include <vtbackend/graphics/regis/ReGISTextRasterizer.hpp>
#include <vtbackend/grid/SoAClusterWriter.hpp>
#include <vtbackend/input/InputGenerator.hpp>
#include <vtbackend/screen/AsciiText.hpp>
#include <vtbackend/screen/Terminal.hpp>
#include <vtbackend/shell/CommandBlock.hpp>
#include <vtbackend/shell/CommandBlockRows.hpp>
#include <vtbackend/shell/CommandLineSanitizer.hpp>
#include <vtbackend/vt/Base64Validation.hpp>
#include <vtbackend/vt/ClipboardSelection.hpp>
#include <vtbackend/vt/ControlCode.hpp>
#include <vtbackend/vt/DesktopNotification.hpp>
#include <vtbackend/vt/HierarchicalContext.hpp>
#include <vtbackend/vt/JsonString.hpp>
#include <vtbackend/vt/MacroDefinition.hpp>
#include <vtbackend/vt/ModifyKeys.hpp>
#include <vtbackend/vt/ProgramStatus.hpp>
#include <vtbackend/vt/RectangularAreaChecksum.hpp>
#include <vtbackend/vt/SemanticBlockQuery.hpp>
#include <vtbackend/vt/SemanticPrompt.hpp>
#include <vtbackend/vt/ServedTabSequences.hpp>
#include <vtbackend/vt/SgrWriter.hpp>
#include <vtbackend/vt/UserVar.hpp>
#include <vtbackend/vt/VTType.hpp>
#include <vtbackend/vt/VTWriter.hpp>

#include <vtparser/Utf8Decoding.hpp>

#include <crispy/Comparison.hpp>
#include <crispy/Size.hpp>

#include <core/Base64.hpp>
#include <core/Escape.hpp>
#include <core/Times.hpp>
#include <core/Utils.hpp>
#include <core/cli/App.hpp>

#include <libunicode/convert.h>
#include <libunicode/emoji_segmenter.h>
#include <libunicode/grapheme_segmenter.h>
#include <libunicode/utf8.h>
#include <libunicode/utf8_grapheme_segmenter.h>
#include <libunicode/word_segmenter.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

#include <tracy/Tracy.hpp>

#ifdef _WIN32
    #include <Windows.h>
#endif

using namespace std::string_view_literals;

using core::escape;

using std::array;
using std::clamp;
using std::function;
using std::get;
using std::holds_alternative;
using std::make_shared;
using std::make_unique;
using std::monostate;
using std::nullopt;
using std::optional;
using std::ostringstream;
using std::pair;
using std::shared_ptr;
using std::string;
using std::string_view;
using std::tuple;
using std::unique_ptr;
using std::vector;
using std::views::iota;

namespace vtbackend
{

auto constexpr inline ColorPaletteUpdateDsrRequestId = 996;
auto constexpr inline ColorPaletteUpdateDsrReplyId = 997;

auto inline const vtCaptureBufferLog = core::log::Category("vt.ext.capturebuffer",
                                                           "Capture Buffer debug logging.",
                                                           core::log::Category::State::Disabled,
                                                           core::log::Category::Visibility::Hidden);

#define SAFE_SYS_CALL(x)                \
    while ((x) == -1 && errno == EINTR) \
    {                                   \
    }

namespace // {{{ helper
{
    /// The cells, rounded up, that an image of @p pixels covers when a cell is @p cell pixels large.
    /// An image is laid out in cells, which cannot be done before the display has reported how large one is
    /// (a headless or daemon session never does): dividing by that zero would give infinite line and column
    /// counts, and a walk over them that never ends.
    /// @param pixels The image's size in pixels.
    /// @param cell The size of a cell in pixels.
    /// @return The extent in cells, or nothing while @p cell is not known.
    [[nodiscard]] std::optional<GridSize> cellsCovering(ImageSize pixels, ImageSize cell)
    {
        if (cell.area() == 0)
            return std::nullopt;
        return GridSize {
            .lines = LineCount::cast_from(std::ceil(pixels.height.as<double>() / cell.height.as<double>())),
            .columns = ColumnCount::cast_from(std::ceil(pixels.width.as<double>() / cell.width.as<double>()))
        };
    }

    constexpr bool isLightColor(RGBColor color) noexcept
    {
        return ((5 * color.green) + (2 * color.red) + color.blue) > 8 * 128;
    }

    template <typename Rep, typename Period>
    inline void sleepFor(std::chrono::duration<Rep, Period> const& rtime)
    {
#ifdef USE_SLEEP_FOR_FROM_STD_CHRONO
        std::this_thread::sleep_for(rtime);
#else
        if (rtime.count() <= 0)
            return;
    #ifdef _WIN32
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(rtime);
        Sleep(ms.count());
    #else
        auto const s = std::chrono::duration_cast<std::chrono::seconds>(rtime);
        auto const ns = std::chrono::duration_cast<std::chrono::nanoseconds>(rtime - s);
        struct ::timespec ts = { .tv_sec = static_cast<std::time_t>(s.count()),
                                 .tv_nsec = static_cast<long>(ns.count()) };
        SAFE_SYS_CALL(::nanosleep(&ts, &ts));
    #endif
#endif
    }

    template <typename T, typename U>
    std::optional<boxed::boxed<T, U>> decr(std::optional<boxed::boxed<T, U>> v)
    {
        if (v.has_value())
            --*v;
        return v;
    }

    // optional<CharsetTable> getCharsetTableForCode(std::string const& intermediate)
    // {
    //     if (intermediate.size() != 1)
    //         return nullopt;
    //
    //     char const code = intermediate[0];
    //     switch (code)
    //     {
    //         case '(':
    //             return {CharsetTable::G0};
    //         case ')':
    //         case '-':
    //             return {CharsetTable::G1};
    //         case '*':
    //         case '.':
    //             return {CharsetTable::G2};
    //         case '+':
    //         case '/':
    //             return {CharsetTable::G3};
    //         default:
    //             return nullopt;
    //     }
    // }

    std::optional<int> toNumber(string const* value)
    {
        if (!value)
            return std::nullopt;
        return core::toInteger<10, int>(string_view(*value));
    }

    optional<ImageAlignment> toImageAlignmentPolicy(string const* value, ImageAlignment defaultValue)
    {
        if (!value)
            return defaultValue;

        if (value->size() != 1)
            return nullopt;

        switch (value->at(0))
        {
            case '1': return ImageAlignment::TopStart;
            case '2': return ImageAlignment::TopCenter;
            case '3': return ImageAlignment::TopEnd;
            case '4': return ImageAlignment::MiddleStart;
            case '5': return ImageAlignment::MiddleCenter;
            case '6': return ImageAlignment::MiddleEnd;
            case '7': return ImageAlignment::BottomStart;
            case '8': return ImageAlignment::BottomCenter;
            case '9': return ImageAlignment::BottomEnd;
            default: return nullopt;
        }
    }

    optional<ImageResize> toImageResizePolicy(string const* value, ImageResize defaultValue)
    {
        if (!value)
            return defaultValue;

        if (value->size() != 1)
            return nullopt;

        switch (value->at(0))
        {
            case '0': return ImageResize::NoResize;
            case '1': return ImageResize::ResizeToFit;
            case '2': return ImageResize::ResizeToFill;
            case '3': return ImageResize::StretchToFill;
            default: return nullopt;
        }
    }

    optional<ImageFormat> toImageFormat(string const* value)
    {
        auto constexpr DefaultFormat = ImageFormat::Auto;

        if (value)
        {
            if (value->size() == 1)
            {
                switch (value->at(0))
                {
                    case '1': return ImageFormat::Auto;
                    case '2': return ImageFormat::RGB;
                    case '3': return ImageFormat::RGBA;
                    case '4': return ImageFormat::PNG;
                    default: return nullopt;
                }
            }
            else
                return nullopt;
        }
        else
            return DefaultFormat;
    }

    /// Resolves Auto format to a concrete format by inspecting the data.
    ///
    /// @param data  The raw image data to inspect.
    /// @param size  The declared image dimensions (may be zero for self-describing formats).
    /// @return The detected format, or std::nullopt if the format cannot be determined.
    std::optional<ImageFormat> resolveAutoFormat(std::span<uint8_t const> data, ImageSize size)
    {
        // Check PNG magic bytes.
        static constexpr uint8_t PngMagic[] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
        if (data.size() >= sizeof(PngMagic) && std::memcmp(data.data(), PngMagic, sizeof(PngMagic)) == 0)
            return ImageFormat::PNG;

        // Detect RGB/RGBA from data size when dimensions are known.
        if (*size.width > 0 && *size.height > 0)
        {
            auto const pixelCount = static_cast<size_t>(*size.width) * *size.height;
            if (data.size() == pixelCount * 4)
                return ImageFormat::RGBA;
            if (data.size() == pixelCount * 3)
                return ImageFormat::RGB;
        }

        return std::nullopt;
    }

    ImageLayer toImageLayer(string const* value)
    {
        if (!value || value->empty())
            return ImageLayer::Replace;

        switch (value->at(0))
        {
            case '0': return ImageLayer::Below;
            case '1': return ImageLayer::Replace;
            case '2': return ImageLayer::Above;
            default: return ImageLayer::Replace;
        }
    }

    /// Most kitty virtual placements (`U=1`) one screen holds. A virtual placement covers no cell, so
    /// unlike a placement at the cursor nothing else bounds them: every new placement id is another one.
    constexpr auto MaxKittyVirtualPlacements = size_t { 4096 };

    /// Largest span, in cells along either axis, a kitty virtual placement may ask for. Not the page: a
    /// picture taller than the page is shown in parts as its placeholder rows scroll by.
    constexpr auto MaxKittyVirtualPlacementSpan = uint32_t { 0xFFFF };

    /// Clamps an application-supplied cell count to what the page can actually hold.
    ///
    /// Every image protocol lets the application state the display size in cells, and every one of them
    /// takes that number off the wire as an unsigned. The boxed counts are signed, so a value above
    /// INT_MAX narrows to a negative one -- and a negative extent makes `GridSize::end()` smaller than
    /// `begin()`, which the iterator can never reach. An image can never occupy more than the page, so
    /// that is the bound. Zero keeps its protocol meaning of "derive this axis from the image".
    ///
    /// @param requested the cell count the application asked for.
    /// @param limit the page's extent along the same axis.
    /// @return @p requested, never above @p limit.
    template <typename Boxed>
    [[nodiscard]] constexpr unsigned clampToPage(unsigned requested, Boxed limit) noexcept
    {
        return std::min(requested, static_cast<unsigned>(unbox(limit)));
    }

    /// Common parameters shared by GIP render and oneshot operations.
    struct GipRenderParams
    {
        LineCount screenRows {};
        ColumnCount screenCols {};
        Width imageWidth {};
        Height imageHeight {};
        ImageAlignment alignmentPolicy { ImageAlignment::MiddleCenter };
        ImageResize resizePolicy { ImageResize::NoResize };
        ImageLayer layer { ImageLayer::Replace };
        bool autoScroll {};
        ImageCursorPolicy cursorPolicy { ImageCursorPolicy::Stay };
        bool requestStatus {};
    };

    /// @param pageSize the page the image will be placed on, bounding the cell counts it may ask for.
    GipRenderParams parseGipRenderParams(Message const& message, PageSize pageSize)
    {
        return GipRenderParams {
            // `r`/`c` are wire-supplied cell counts and reach renderImage with `l=`'s autoScroll, whose
            // remainder loop performs one linefeed per row it could not draw. Bounded here, where the
            // untrusted unsigned becomes a boxed count, for the reason clampToPage() documents.
            .screenRows =
                LineCount::cast_from(clampToPage(toNumber(message.header("r")).value_or(0), pageSize.lines)),
            .screenCols = ColumnCount::cast_from(
                clampToPage(toNumber(message.header("c")).value_or(0), pageSize.columns)),
            .imageWidth = Width::cast_from(toNumber(message.header("w")).value_or(0)),
            .imageHeight = Height::cast_from(toNumber(message.header("h")).value_or(0)),
            .alignmentPolicy = toImageAlignmentPolicy(message.header("a"), ImageAlignment::MiddleCenter)
                                   .value_or(ImageAlignment::MiddleCenter),
            .resizePolicy = toImageResizePolicy(message.header("z"), ImageResize::NoResize)
                                .value_or(ImageResize::NoResize),
            .layer = toImageLayer(message.header("L")),
            .autoScroll = message.header("l") != nullptr,
            .cursorPolicy =
                message.header("u") != nullptr ? ImageCursorPolicy::BelowImage : ImageCursorPolicy::Stay,
            .requestStatus = message.header("s") != nullptr,
        };
    }

    /// The byte size of a raw @p width x @p height x @p bytesPerPixel buffer, if it is sane to hold.
    ///
    /// Dimensions come straight from the escape sequence, so the product can overflow `size_t`, and a
    /// legitimate-looking one can still name more memory than the terminal is willing to keep.
    ///
    /// @param quota Largest size to accept.
    /// @return The size, or nothing when the product overflows or exceeds @p quota.
    [[nodiscard]] std::optional<size_t> boundedRawBytes(size_t width,
                                                        size_t height,
                                                        size_t bytesPerPixel,
                                                        size_t quota) noexcept
    {
        constexpr auto Max = std::numeric_limits<size_t>::max();
        if (height != 0 && width > Max / height)
            return std::nullopt;
        auto const area = width * height;
        if (bytesPerPixel != 0 && area > Max / bytesPerPixel)
            return std::nullopt;
        auto const bytes = area * bytesPerPixel;
        if (bytes > quota)
            return std::nullopt;
        return bytes;
    }

    /// Base64-decodes @p text into bytes.
    [[nodiscard]] Image::Data decodeBase64(std::string_view text)
    {
        // Decoded into bytes rather than kept as the std::string base64::decode() returns: `char` is
        // signed here, so reading a pixel through it turns an opaque 0xFF alpha into 4294967295 and
        // the blend arithmetic into nonsense. Straight into the vector, so the payload is held once.
        auto bytes = Image::Data(core::base64::decodeLength(text));
        bytes.resize(core::base64::decode(text, bytes.data()));
        return bytes;
    }

    /// For `o=z`, inflates a kitty graphics payload's bytes (Screen::kittyPayloadBytes()).
    ///
    /// @param command The command carrying the payload.
    /// @param bytes The payload's bytes, as they arrived.
    /// @param maxInflatedBytes Largest inflated size to accept; a compressed payload claiming more is
    ///        refused before it is materialised.
    /// @param tooLargeReply Reply for a payload that inflates past @p maxInflatedBytes.
    /// @return The pixel (or PNG file) bytes, or the reply to send instead.
    [[nodiscard]] std::expected<Image::Data, std::string_view> inflateKittyPayload(
        kitty_graphics::Command const& command,
        Image::Data bytes,
        size_t maxInflatedBytes,
        std::string_view tooLargeReply)
    {
        if (command.compression == kitty_graphics::Compression::None)
            return bytes;

        return kitty_graphics::inflateZlib(std::span<uint8_t const> { bytes }, maxInflatedBytes)
            .transform_error([&](kitty_graphics::InflateError error) -> std::string_view {
                return error == kitty_graphics::InflateError::TooLarge ? tooLargeReply
                                                                       : "EINVAL:corrupt compressed payload";
            });
    }

    /// @return @p reply for a payload that came in the escape sequence; for one read from a file, the one
    ///         refusal every failure of a file medium gets, a decode failure included.
    [[nodiscard]] std::string_view payloadFailure(kitty_graphics::Command const& command,
                                                  std::string_view reply)
    {
        return command.medium == kitty_graphics::Medium::Direct ? reply : kitty_graphics::MediaRefusalReply;
    }

} // namespace

// }}}

Screen::~Screen() = default;

Screen::Screen(Terminal& terminal,
               gsl::not_null<Margin*> margin,
               PageSize pageSize,
               bool reflowOnResize,
               HistoryLimits historyLimits,
               std::string_view name):
    _terminal { &terminal },
    _settings { &terminal.settings() },
    _margin { margin },
    _grid { pageSize, reflowOnResize, historyLimits },
    _name { name }
{
    updateCursorIterator();
}

unsigned Screen::numericCapability(capabilities::Code cap) const
{
    using namespace capabilities::literals;

    switch (cap)
    {
        case "li"_tcap: return unbox<unsigned>(pageSize().lines);
        case "co"_tcap: return unbox<unsigned>(pageSize().columns);
        case "it"_tcap: return unbox<unsigned>(TabStops::DefaultInterval);
        default: return StaticDatabase::numericCapability(cap);
    }
}

void Screen::verifyState() const
{
    Require(*_cursor.position.column < *pageSize().columns);
    Require(*_cursor.position.line < *pageSize().lines);

    // verify cursor positions
    [[maybe_unused]] auto const clampedCursorPos = clampToScreen(_cursor.position);
    if (_cursor.position != clampedCursorPos)
    {
        fail(std::format("Cursor {} does not match clamp to screen {}.", _cursor.position, clampedCursorPos));
        // FIXME: the above triggers on tmux vertical screen split (cursor.column off-by-one)
    }

    _grid.verifyState();
}

void Screen::fail(std::string const& message) const
{
    inspect(message, std::cerr);
    abort();
}

void Screen::hardReset()
{
    _grid.reset();
    _cursor = {};
    // DEC STD 070 DECSC: "On initialization or reset the values of the save buffer are cleared".
    _savedCursor = {};
    _lastCursorPosition = {};
    _outputStartMarking = OutputStartMarking::Unseen;
    resetProtection();
    resetKittyState();
    updateCursorIterator();
}

void Screen::applyPageSizeToMainDisplay(PageSize mainDisplayPageSize)
{
    ZoneScoped;

    // Only reset margins when the page size actually changes (during a resize),
    // not during a simple page switch where the grid size already matches.
    auto const sizeChanged = (_grid.pageSize() != mainDisplayPageSize);
    auto const columnsChanged = _grid.pageSize().columns != mainDisplayPageSize.columns;

    // The live prompt is left for the shell to redraw at the new width, rather than reflowed under it.
    auto const prompt = columnsChanged ? unreflowedPrompt() : std::nullopt;

    // A pending wrap outlives a column change unless the cursor stays in its column (held to the page):
    // the grid moves it one column on to where the wrap was going (a widening has the room, a reflow
    // wraps the row) and puts it back when the row is cut instead, as without reflow, on the alternate
    // screen or with a row that cannot wrap. The cursor left in its column keeps its wrap, for it is still
    // on the character the wrap follows. Margins do not enter: a resize resets them.
    auto const wrapTaken = [&](Cursor const& cursor, CellLocation const& after) {
        auto const lastColumn = boxed_cast<ColumnOffset>(mainDisplayPageSize.columns) - 1;
        return columnsChanged && after.column != std::min(cursor.position.column, lastColumn);
    };

    // Ensure correct screen buffer size for the buffer we've just switched to. The cursor DECSC saved
    // goes along with the live one, so DECRC after a reflow comes back to the same text.
    auto const nextWritePosition = [&](Cursor const& cursor) {
        return _grid.nextWritePosition(
            mainDisplayPageSize, cursor.position, cursor.wrapPending ? WrapPending::Yes : WrapPending::No);
    };
    auto const widthBefore = _grid.pageSize().columns;
    auto cursors = std::array { nextWritePosition(_cursor), nextWritePosition(_savedCursor) };
    _grid.resize(mainDisplayPageSize,
                 cursors,
                 prompt ? std::optional { prompt->firstLine } : std::optional<LineOffset> {});
    if (prompt)
        renameUnreflowedPromptLines(*prompt,
                                    cursors[0].line - _cursor.position.line,
                                    WidthChange { .from = widthBefore, .to = mainDisplayPageSize.columns });
    auto const cursorPosition = clampCoordinate(cursors[0]);
    if (wrapTaken(_savedCursor, cursors[1]))
        _savedCursor.wrapPending = false;
    _savedCursor.position = cursors[1]; // restoreCursor() holds it to the page

    if (sizeChanged)
    {
        *_margin = Margin {
            .vertical = Margin::Vertical { .from = {}, .to = mainDisplayPageSize.lines.as<LineOffset>() - 1 },
            .horizontal =
                Margin::Horizontal { .from = {}, .to = mainDisplayPageSize.columns.as<ColumnOffset>() - 1 }
        };
    }

    if (wrapTaken(_cursor, cursors[0]))
        _cursor.wrapPending = false;

    // update (last-)cursor position
    _cursor.position = cursorPosition;
    _lastCursorPosition = cursorPosition;
    updateCursorIterator();

    // TODO: find out what to do with DECOM mode. Reset it to?

    // Rows the resize brought back from the history hold the frame they left with.
    if (sizeChanged)
        resyncKittyAnimations();

    // A reflow moves placeholder cells to other rows, a continuation row among them, where a cell may now
    // start its run. Resolved now: a resize is no parse batch.
    if (sizeChanged)
    {
        rescanKittyPlaceholdersEverywhere();
        resolveKittyPlaceholders();
    }

    verifyState();
}

void Screen::advanceCursorAfterWrite(ColumnCount n) noexcept
{
    assert(_cursor.position.column.value + n.value <= margin().horizontal.to.value + 1);
    //  + 1 here because `to` is inclusive.

    if (_cursor.position.column.value + n.value < pageSize().columns.value)
        _cursor.position.column.value += n.value;
    else
    {
        _cursor.position.column.value += n.value - 1;
        _cursor.wrapPending = true;
    }
}

void Screen::writeText(string_view text, size_t cellCount)
{
    ZoneScoped;
    ZoneValue(static_cast<int64_t>(cellCount));
#ifdef LIBTERMINAL_LOG_TRACE
    if (vtTraceSequenceLog)
        vtTraceSequenceLog()(
            "[{}] text: ({} bytes, {} cells): \"{}\"", _name, text.size(), cellCount, escape(text));

    // Do not log individual characters, as we already logged the whole string above
    _logCharTrace = false;
    auto const _ = core::Finally { [&]() { _logCharTrace = true; } };
#endif

    // At a pending wrap the run starts on the next row, which the gate measured in full.
    assert(std::cmp_less_equal(cellCount,
                               _cursor.wrapPending
                                   ? pageSize().columns.value
                                   : pageSize().columns.value - _cursor.position.column.value));

    // Asked once per run: nothing the run writes changes the modes or the charsets.
    auto const stretches = canBulkWriteAscii() ? AsciiStretches::InBulk : AsciiStretches::PerCodepoint;

    // Where the part of the run written in bulk ends, if it has one: the whole run, or its last interior.
    auto bulkWrittenUntil = std::optional<size_t> {};
    if (stretches == AsciiStretches::InBulk && isAsciiOnly(text))
    {
        // A run of nothing but ASCII, straight into the line's arrays. Written out here rather than as
        // a function of its own: clang inlines no function this size, and the call costs every run of
        // the ascii and tui workloads about 12 instructions.
        crlfIfWrapPending();
        // What bulkTextRunColumns() promised at a pending wrap, the wrap must now have delivered.
        assert(std::cmp_less_equal(cellCount, pageSize().columns.value - _cursor.position.column.value));

        auto& line = currentLine();
        // Text over placeholder cells changes the runs the cells after them infer their image columns from.
        if (line.isFlagEnabled(LineFlag::ImagePlaceholders)) [[unlikely]]
            notePlaceholderCell(_cursor.position.line);
        auto& soa = line.materializedStorage();
        auto const startCol = unbox<size_t>(_cursor.position.column);

        // If the cursor is at a wide-char continuation cell, erase the left half
        // of the wide character before overwriting. The bulk SoA write path does
        // not handle this, unlike the per-character writeCharToCurrentAndAdvance.
        if (startCol > 0 && soa.sgr[startCol].flags.contains(CellFlag::WideCharContinuation))
        {
            auto prevCell = line.useCellAt(_cursor.position.column - 1);
            prevCell.reset(_cursor.graphicsRendition);
        }

        auto const written = writeTextToSoA(
            soa, startCol, text, _cursor.graphicsRendition, _cursor.hyperlink, /*asciiHint=*/true);
        // The parser's gate lets a run reach the margin's column, which leaves the wrap pending. A run the
        // trace handler replays was measured before the sequences queued ahead of it moved the cursor, and
        // may reach it from further right; writeTextToSoA() clips it at the line's end. REP (CSI Ps b)
        // repeats the run's last character: the parser records it after every bulk print
        // (@see REP.after_bulk_text).
        if (written > 0)
            advanceCursorPastBulkWrite(startCol, written);
        _terminal->markCellDirty(_cursor.position);
        bulkWrittenUntil = text.size();
    }
    else
        bulkWrittenUntil = writeSegmentedText(text, cellCount, stretches);

    if (bulkWrittenUntil)
    {
        // Advance parsing buffer hot-end to match baseline's tryEmplaceChars behavior.
        // This reduces bytesAvailable(), forcing the next readFromPty() to allocate a
        // fresh buffer. Without this, the next PTY read reuses the same large buffer,
        // batching the subsequent output (e.g., shell prompt) into the same chunk —
        // preventing the display from refreshing between them.
        if (auto* const buf = _terminal->parsingBuffer())
            buf->advanceHotEndUntil(text.data() + *bulkWrittenUntil);
        _terminal->resetInstructionCounter();
    }
}

bool Screen::canBulkWriteAscii() const noexcept
{
    return !_terminal->isModeEnabled(AnsiMode::Insert) && isFullHorizontalMargins()
           && _cursor.charsets.isPlainUSASCII();
}

void Screen::advanceCursorPastBulkWrite(size_t startColumn, size_t written) noexcept
{
    // The cell a codepoint arriving in a LATER read joins -- a combining mark, a ZWJ, a variation
    // selector -- is the last one written, not the one the write started at.
    auto const lastColumn = ColumnOffset::cast_from(startColumn + written - 1);
    _lastCursorPosition = CellLocation { .line = _cursor.position.line, .column = lastColumn };

    if (std::cmp_less(startColumn + written, unbox(pageSize().columns)))
        _cursor.position.column = lastColumn + 1;
    else if (_terminal->isModeEnabled(DECMode::AutoWrap))
    {
        _cursor.position.column = lastColumn;
        _cursor.wrapPending = true;
    }
    else
        _cursor.position.column = boxed_cast<ColumnOffset>(pageSize().columns) - 1;
}

LineFeedTarget Screen::lineFeedTarget() const noexcept
{
    // Asked before the carriage-return half of a line feed moves the cursor: under LNM that half snaps it
    // into the band, which would make the margin test vacuously true. xterm keeps the same order:
    // xtermIndex() reads screen->cur_col, and CASE_VMOT applies CarriageReturn only afterwards.
    auto const line = _cursor.position.line;
    if (line == margin().vertical.to)
        // A line feed scrolls only within the left and right margins -- xterm's `!ScrnIsColInMargins`
        // guard in xtermIndex(), whose CursorDown() then clamps to the bottom margin.
        return isCursorInsideHorizontalMargins() ? LineFeedTarget::ScrollsIn : LineFeedTarget::Stays;
    if (line + 1 < boxed_cast<LineOffset>(pageSize().lines))
        return LineFeedTarget::MovesDown;
    // The last row of the page but below the scrolling region: nothing to scroll, nowhere to move.
    return LineFeedTarget::Stays;
}

size_t Screen::bulkWritableColumnsAfterPendingWrap() const noexcept
{
    // The wrap lands on column 0 of the landing row only without a left margin; isFullHorizontalMargins()
    // asks about the right one alone.
    if (!_terminal->isModeEnabled(DECMode::AutoWrap) || !isFullHorizontalMargins()
        || margin().horizontal.from != ColumnOffset(0) || _cursor.position.column != margin().horizontal.to)
        return 0;

    auto const width = unbox<size_t>(pageSize().columns);
    switch (lineFeedTarget())
    {
        case LineFeedTarget::ScrollsIn: return width;
        case LineFeedTarget::MovesDown:
            return grid().lineAt(_cursor.position.line + 1).isBulkWritable() ? width : 0;
        case LineFeedTarget::Stays: return 0;
    }
    std::unreachable();
}

bool Screen::canBulkWriteAsciiStretch(size_t length) const noexcept
{
    return length <= bulkWritableColumns();
}

void Screen::writeAsciiInterior(std::string_view interior)
{
    auto const startCol = unbox<size_t>(_cursor.position.column);
    notePlaceholderRowChanged(_cursor.position.line);
    auto const written = writeTextToSoA(currentLine().materializedStorage(),
                                        startCol,
                                        interior,
                                        _cursor.graphicsRendition,
                                        _cursor.hyperlink,
                                        /*asciiHint=*/true);
    assert(written == interior.size() && "canBulkWriteAsciiStretch() let through more than fits");
    advanceCursorPastBulkWrite(startCol, written);
    _terminal->markCellDirty(_cursor.position);
}

std::optional<size_t> Screen::writeSegmentedText(std::string_view text,
                                                 size_t cellCount,
                                                 AsciiStretches stretches)
{
    // One segmentation state for the whole run, seeded once. The planner cuts the run only at
    // character boundaries, so every part between two interiors decodes on its own.
    auto run = seedGraphemeStateFromLastCell();
    if (stretches == AsciiStretches::PerCodepoint)
    {
        writeTextPerCodepoint(text, run);
        return std::nullopt;
    }

    auto unwritten = size_t { 0 };                    // the first byte not yet written
    auto bulkWrittenUntil = std::optional<size_t> {}; // the end of the last interior written in bulk
    forEachBulkAsciiInterior(text, cellCount, [&](size_t begin, size_t end) {
        writeTextPerCodepoint(text.substr(unwritten, begin - unwritten), run);
        auto const interior = text.substr(begin, end - begin);
        if (canBulkWriteAsciiStretch(interior.size()))
        {
            writeAsciiInterior(interior);
            bulkWrittenUntil = end;
            // What seeding from the cell just written last would replay: its last letter, alone.
            run.previousCodepoint = static_cast<char32_t>(interior.back());
            unicode::grapheme_process_init(run.previousCodepoint, run.segmenter);
        }
        else
            writeTextPerCodepoint(interior, run);
        unwritten = end;
    });
    writeTextPerCodepoint(text.substr(unwritten), run);
    return bulkWrittenUntil;
}

Screen::GraphemeRun Screen::seedGraphemeStateFromLastCell() const noexcept
{
    auto run = GraphemeRun {};
    if (_lastCursorPosition.column < ColumnOffset(0) || _lastCursorPosition.line < LineOffset(0)
        || _lastCursorPosition.line >= boxed_cast<LineOffset>(pageSize().lines))
        return run;

    // A blank line has no codepoints to replay.
    auto const& lastLine = grid().lineAt(_lastCursorPosition.line);
    auto const lastColumn = unbox<size_t>(_lastCursorPosition.column);
    if (lastColumn >= unbox<size_t>(lastLine.size()) || lastLine.isBlank())
        return run;

    // All of the cell's codepoints, not just its last: GB11 (Extended_Pictographic Extend* ZWJ ×
    // Extended_Pictographic) looks back across the whole cluster.
    auto const cell = ConstCellProxy(lastLine.storage(), lastColumn);
    for (auto const i: iota(size_t { 0 }, cell.codepointCount()))
    {
        auto const codepoint = cell.codepoint(i);
        if (!run.previousCodepoint)
            unicode::grapheme_process_init(codepoint, run.segmenter);
        else
            unicode::grapheme_process_breakable(codepoint, run.segmenter);
        run.previousCodepoint = codepoint;
    }
    return run;
}

Screen::ClusterPlacement Screen::placeInRun(char32_t codepoint, GraphemeRun& run) noexcept
{
    auto placement = ClusterPlacement::StartsCluster;
    if (!run.previousCodepoint)
        unicode::grapheme_process_init(codepoint, run.segmenter);
    else if (!unicode::grapheme_process_breakable(codepoint, run.segmenter))
        placement = ClusterPlacement::JoinsLastCluster;
    run.previousCodepoint = codepoint;
    return placement;
}

bool Screen::joinsLastCluster(char32_t codepoint) const noexcept
{
    auto run = seedGraphemeStateFromLastCell();
    return placeInRun(codepoint, run) == ClusterPlacement::JoinsLastCluster;
}

void Screen::appendToLastCluster(char32_t codepoint)
{
    auto previousCell = usePreviousCell();
    // A placeholder's diacritics may arrive in a later read than the placeholder: its line is resolved
    // again once they have.
    if (previousCell.codepoint(0) == kitty_graphics::PlaceholderCodepoint) [[unlikely]]
        notePlaceholderCell(_lastCursorPosition.line);
    auto const widthChange = previousCell.appendCharacter(codepoint, clusterWidthPolicy());
    applyClusterWidthChange(widthChange);
    _terminal->markCellDirty(_lastCursorPosition);
}

void Screen::writeTextPerCodepoint(std::string_view text, GraphemeRun& run)
{
    // Decoded as the state machine decodes text, from an idle decoder: @p text is cut only at character
    // boundaries, and a byte that is not well-formed UTF-8 becomes the same U+FFFD here that it does there.
    auto utf8 = unicode::utf8_decoder_state {};
    auto const writeCodepoint = [&](char32_t const rawCp) {
        // A wrap can scroll a different line under the cell the last write ended in, which makes the
        // run's state stale: seed again after it, as writeTextInternal does.
        auto const wrapPending = _cursor.wrapPending;
        crlfIfWrapPending();
        if (wrapPending) [[unlikely]]
            run = seedGraphemeStateFromLastCell();

        if (auto const font = _cursor.charsets.activeDRCSFont();
            font.has_value() && writeSoftFontGlyph(*font, rawCp) == SoftFontGlyph::Written) [[unlikely]]
        {
            // What seeding from the glyph's cell would replay: the source character, alone.
            run.previousCodepoint = rawCp;
            unicode::grapheme_process_init(rawCp, run.segmenter);
            return;
        }

        auto const codepoint = _cursor.charsets.map(rawCp);
        if (placeInRun(codepoint, run) == ClusterPlacement::StartsCluster)
            writeCharToCurrentAndAdvance(codepoint);
        else
            appendToLastCluster(codepoint);
        _terminal->resetInstructionCounter();
    };
    for (auto const byte: text)
        vtparser::decodeUtf8Byte(utf8, static_cast<uint8_t>(byte), writeCodepoint);
}

void Screen::writeTextEnd()
{
    ZoneScoped;
#ifdef LIBTERMINAL_LOG_TRACE
    // Do not log individual characters, as we already logged the whole string above
    if (!_pendingCharTraceLog.empty())
    {
        if (vtTraceSequenceLog)
            vtTraceSequenceLog()("[{}] text: \"{}\"", _name, _pendingCharTraceLog);

        _pendingCharTraceLog.clear();
    }
#endif

    // Writing text wraps lines and scrolls the page, so a text run is held to the same invariants a
    // sequence is. Verified once per run rather than once per codepoint: the invariants describe the
    // page, not any single cell, and checking them per codepoint would make a debug build unusable.
    // Compiled out unless CONTOUR_VERIFY_STATE.
    _terminal->verifyState();
}

void Screen::writeTextFromExternal(std::string_view text)
{
#ifdef LIBTERMINAL_LOG_TRACE
    if (vtTraceSequenceLog)
        vtTraceSequenceLog()("external text: \"{}\"", text);
#endif

    for (char32_t const ch: unicode::convert_to<char32_t>(text))
        writeTextInternal(ch);
}

void Screen::crlfIfWrapPending()
{
    if (_cursor.wrapPending
        && _terminal->isModeEnabled(DECMode::AutoWrap)) // && !_terminal->isModeEnabled(DECMode::TextReflow))
    {
        bool const lineWrappable = currentLine().wrappable();
        // Asked before the line feed, which may scroll the band. Within left and right margins narrower
        // than the page a wrap only ever reaches the band of the row below: around the band that row holds
        // its own line still, cells and marks alike, and so is no continuation of the row above.
        auto const wrapsWithinBand =
            margin().horizontal.from != ColumnOffset(0) || !isFullHorizontalMargins();
        // A line feed that went nowhere -- the cursor below the scrolling region, or outside its left and
        // right margins -- leaves the text wrapping over its own row, which is no continuation either.
        if (crlf() == LineFeedTarget::Stays || !lineWrappable || wrapsWithinBand)
            return;

        // A wrap that does not scroll lands on a row already holding a line of its own, and makes it a
        // continuation of the line above. Whatever marks it carried named the line just being written
        // over, and a continuation carries none (@see HeadOnlyLineFlags): moved to the head above they
        // would name output that is not theirs, and left in place reflow finds a head's border in the
        // middle of a logical line.
        if (!currentLine().wrapped() && currentLine().isFlagEnabled(HeadOnlyLineFlags))
            shedHeadOnlyMarks();
        currentLine().setFlag(LineFlags { LineFlag::Wrappable, LineFlag::Wrapped }, true);
    }
}

void Screen::shedHeadOnlyMarks() noexcept
{
    auto const line = _cursor.position.line;
    auto const before = std::as_const(_grid).lineAt(line).flags();
    setLogicalLineFlags(line, HeadOnlyLineFlags, false);
    auto& row = _grid.changingLineAt(line);
    row.setCommandEndOffset({});
    row.setPromptEndOffset({});
    // setLogicalLineFlags() only ever stamped a head before, so it tells the block store nothing; a block
    // whose head this was is headed afresh, where its other rows lie.
    noteBlockRowChange(row.blockId(), before, row);
}

void Screen::writeText(char32_t codepoint)
{
#ifdef LIBTERMINAL_LOG_TRACE
    if (vtTraceSequenceLog && _logCharTrace.load())
        _pendingCharTraceLog += unicode::convert_to<char>(codepoint);
#endif

    writeTextInternal(codepoint);
}

Screen::SoftFontGlyph Screen::writeSoftFontGlyph(int font, char32_t sourceCodepoint)
{
    // A designated set never covers SP (0x20) or DEL (0x7F) in GL (DEC STD 070), nor anything beyond
    // ASCII: those take the ordinary path. (GR, where a 96-set would reach 0xA0..0xFF, is not routed to
    // soft fonts: the text paths ask only for the font invoked into GL.)
    if (sourceCodepoint < FirstSoftCellPosition || sourceCodepoint > LastSoftCellPosition
        || _terminal->softFonts().font(static_cast<uint8_t>(font)) == nullptr)
        return SoftFontGlyph::Absent;

    // The cell keeps the character as received, so copy, search and the accessibility tree see what the
    // application wrote; the reference makes the renderer draw the font's glyph instead. An undefined
    // position is still a reference: the renderer shows the font's error glyph. It goes through the
    // ordinary write, so insert mode and the overlap of wide and scaled cells are handled alike.
    writeCharToCurrentAndAdvance(sourceCodepoint);
    {
        // The write left the cell at _lastCursorPosition, and the cursor already past it.
        auto cell = useCellAt(_lastCursorPosition.line, _lastCursorPosition.column);
        cell.setSoftGlyph(SoftGlyphRef { .font = static_cast<uint8_t>(font),
                                         .position = static_cast<uint8_t>(sourceCodepoint) });
    }
    (void) _cursor.charsets.map(sourceCodepoint); // Consume the single shift, now that a glyph used it.
    return SoftFontGlyph::Written;
}

void Screen::writeTextInternal(char32_t sourceCodepoint)
{
    crlfIfWrapPending();

    // A soft font glyph, if the active charset is a DRCS font that defines one; otherwise fall through.
    if (auto const font = _cursor.charsets.activeDRCSFont();
        font.has_value() && writeSoftFontGlyph(*font, sourceCodepoint) == SoftFontGlyph::Written) [[unlikely]]
    {
        _terminal->resetInstructionCounter();
        return;
    }

    char32_t const codepoint = _cursor.charsets.map(sourceCodepoint);

    // Seeded after the pending wrap above, which can scroll a different line under the cell the last
    // write ended in. The parser's own state does not serve: its text scan may already have advanced
    // past this codepoint, when the bulk text path processed part of a run and fell back to the state
    // machine.
    auto run = seedGraphemeStateFromLastCell();
    if (placeInRun(codepoint, run) == ClusterPlacement::StartsCluster)
        writeCharToCurrentAndAdvance(codepoint);
    else
        appendToLastCluster(codepoint);
    _terminal->resetInstructionCounter();
}

Screen::CharacterPlacement Screen::placeWideCharacter(int width) noexcept
{
    auto const lastColumn = lastWritableColumn();
    auto const firstColumn = _terminal->isModeEnabled(DECMode::LeftRightMargin) && isCursorInsideMargins()
                                 ? margin().horizontal.from
                                 : ColumnOffset(0);
    // At the start of its row the character fits nowhere better, and is written as it is.
    if (_cursor.position.column + ColumnOffset::cast_from(width - 1) <= lastColumn
        || _cursor.position.column == firstColumn)
        return CharacterPlacement::Written;

    if (!_terminal->isModeEnabled(DECMode::AutoWrap))
        return CharacterPlacement::Dropped;

    auto& line = currentLine();
    auto const padding = _cursor.graphicsRendition.with(CellFlag::WrapPadding);
    for (auto column = _cursor.position.column; column <= lastColumn; ++column)
    {
        if (cellCouldBelongToMulticell(line.useCellAt(column)))
            eraseMulticellBlockAt(CellLocation { .line = _cursor.position.line, .column = column });
        line.useCellAt(column).reset(padding, _cursor.hyperlink);
        _terminal->markCellDirty(CellLocation { .line = _cursor.position.line, .column = column });
    }
    _cursor.wrapPending = true;
    crlfIfWrapPending();
    return CharacterPlacement::Written;
}

void Screen::writeCharToCurrentAndAdvance(char32_t codepoint) noexcept
{
    // What ordinary text pays for kitty Unicode placeholders: this comparison, and below a test of its row's
    // flag, as a character written over a placeholder cell changes the runs of the cells after it.
    auto const isPlaceholder = codepoint == kitty_graphics::PlaceholderCodepoint;

    // Measured once: the placement, the room IRM makes and the cell itself all take the same width. A
    // placeholder is one column, which its Ambiguous width only happens to measure.
    auto const width = isPlaceholder ? 1u : unicode::width(codepoint);

    // A character wider than the room left before the margin goes to the next row, as in xterm, foot
    // and kitty, or, without autowrap, is dropped, as xterm drops it (measured).
    if (width > 1 && placeWideCharacter(static_cast<int>(width)) == CharacterPlacement::Dropped)
        return;

    // IRM: shift existing cells right to make room for the new character
    if (_terminal->isModeEnabled(AnsiMode::Insert))
        insertChars(realCursorPosition().line, ColumnCount::cast_from(width));

    Line& line = currentLine();

    auto cell = line.useCellAt(_cursor.position.column);

#ifdef LINE_AVOID_CELL_RESET
    bool const consecutiveTextWrite = _terminal->instructionCounter() == 1;
    if (!consecutiveTextWrite)
        cell.reset();
#endif

    // A cell claimed by a scaled block on a line ABOVE belongs to that block; writing here destroys
    // it, exactly as writing into a horizontal continuation does.
    //
    // The block's HEAD counts too, and is the easier case to miss: overwriting it is not writing into
    // a continuation, so neither branch here used to fire and the rows below kept their
    // MulticellContinuation flag while the head that explained them was gone. Nothing could clean
    // those cells up afterwards -- multicellBlockAt walks up to an ordinary cell and answers nothing
    // -- so they stayed as orphans the renderer could not resolve and the selection extractor dropped
    // whole rows over.
    // Writing into any part of a multi-column cell destroys the WHOLE cell, not just the column being
    // written -- half a glyph is not a thing that can be drawn. That covers writing into a horizontal
    // continuation, into a row a scaled block reaches down into, and over a block's head, which is
    // the easy one to miss: overwriting the head is not writing into a continuation, so the rows
    // below kept their MulticellContinuation flag while the head explaining them was gone, and
    // nothing could clean them up afterwards.
    //
    // This used to step back exactly ONE column, which is correct only because a wide character is
    // exactly two columns. A text-sizing block (OSC 66) can be up to 49, and clearing its second
    // column while leaving the head and the rest behind leaves a corrupt block. eraseMulticellBlockAt
    // walks back to the head and clears the entire run, as kitty's nuke_multicell_char_at() does, and
    // answers nothing for a cell that stands alone -- so it needs no guard of its own beyond the
    // cheap screen, which restates its precondition rather than narrowing it.
    if (cellCouldBelongToMulticell(cell))
        eraseMulticellBlockAt(_cursor.position);

    auto const oldWidth = cell.width();

    cell.write(_cursor.graphicsRendition, codepoint, static_cast<uint8_t>(width), _cursor.hyperlink);

    _lastCursorPosition = _cursor.position;
    if (isPlaceholder || line.isFlagEnabled(LineFlag::ImagePlaceholders)) [[unlikely]]
        notePlaceholderCell(_cursor.position.line);

    clearAndAdvance(oldWidth, cell.width());

    // TODO: maybe move selector API up? So we can make this call conditional,
    //       and only call it when something is selected?
    //       Alternatively we could add a boolean to make this callback
    //       conditional, something like: setReportDamage(bool);
    //       The latter is probably the easiest.
    _terminal->markCellDirty(_cursor.position);
}

ClusterWidthPolicy Screen::clusterWidthPolicy() const noexcept
{
    return _terminal->clusterWidthPolicy();
}

void Screen::applyClusterWidthChange(int delta) noexcept
{
    if (delta == 0)
        return;

    // The cluster head is where the last write landed, NOT the cursor -- the cursor has already moved
    // past it. Anchoring on _cursor.position here would claim or release the wrong columns.
    auto const head = _lastCursorPosition;

    // The head has to be addressable before its width can be read back, let alone put back.
    if (head.line < LineOffset(0) || head.line >= boxed_cast<LineOffset>(pageSize().lines)
        || head.column < ColumnOffset(0) || head.column >= boxed_cast<ColumnOffset>(pageSize().columns))
        return;

    auto& line = _grid.lineAt(head.line);
    auto headCell = line.useCellAt(head.column);
    auto const newWidth = static_cast<int>(headCell.width());
    auto const oldWidth = newWidth - delta;

    // appendCodepointToCluster has ALREADY committed the revised width to the head cell, so every
    // path that declines to carry the change through has to put the old width back. Leaving it would
    // let a cell claim a column that holds no continuation of it: the renderer draws the glyph across
    // its neighbour, and eraseMulticellBlockAt later wipes both.
    auto const abandon = [&]() noexcept {
        headCell.setWidth(static_cast<uint8_t>(oldWidth));
    };

    // A cluster already on screen may only ever GROW. terminal-unicode-core is explicit about the
    // asymmetry: VS16 "will force the grapheme cluster's width to be 2, which may possibly cause
    // reflowing", whereas VS15 "will NOT change the underlying width but only change the display to
    // prefer textual non-colored presentation".
    //
    // The reason is mechanical rather than stylistic. Giving a column back would mean undoing work
    // that is already committed -- un-wrapping a line that has wrapped, un-scrolling content that has
    // left the screen -- so a terminal that narrows an on-screen cluster ends up with behaviour no
    // application can predict.
    //
    // The measurement in appendCodepointToCluster still reports the narrowing honestly; the screen
    // simply declines to act on it. The variation selector stays part of the cluster, so the run
    // segmenter still resolves the run to text presentation and the glyph is drawn uncolored -- which
    // is the whole of what VS15 is specified to do.
    if (delta < 0)
    {
        abandon();
        return;
    }

    // Only revise a cluster the cursor is still sitting immediately after. Anything else -- an
    // intervening CUP, a scroll that moved the head, a resize, or a deferred wrap that has already
    // carried the cursor to the next line -- means this is no longer a live cluster, and the "next"
    // cell is not ours to take. In the normal sequential flow the cursor IS the next cell, so it is
    // free by construction.
    if (head.line != _cursor.position.line
        || _cursor.position.column != head.column + ColumnOffset::cast_from(oldWidth))
    {
        abandon();
        return;
    }

    // Growing must not run past the right margin (or the page edge). Rather than reflow a cell that
    // is already committed -- which would invalidate damage tracking, selections and hyperlink spans
    // -- abandon the promotion and leave the cluster at its original width.
    if (head.column + ColumnOffset::cast_from(newWidth - 1) > lastWritableColumn())
    {
        abandon();
        return;
    }

    // Insert mode sized its shift from the first codepoint alone, so it is short by exactly the
    // columns the cluster just gained.
    if (_terminal->isModeEnabled(AnsiMode::Insert))
        insertChars(head.line, ColumnCount::cast_from(delta));

    // The continuation inherits the HEAD cell's pen, not the current one: the SGR may have changed
    // between the base codepoint and the variation selector that widened it.
    //
    // The head's own column is never a continuation, even when the cluster grows from zero columns:
    // a combining mark or a zero-width character that opened it took no column, and the cursor still
    // stands on the head. Starting at oldWidth there would turn the head into a continuation of
    // nothing, losing the cluster. Every cluster takes at least one column (appendCodepointToCluster),
    // so the continuations start one past the head, as they do for a cell written that wide.
    auto const sgr = headCell.graphicsAttributes().with(CellFlag::WideCharContinuation);
    for (auto const i: iota(std::max(oldWidth, 1), newWidth))
    {
        line.useCellAt(head.column + ColumnOffset::cast_from(i)).reset(sgr, headCell.hyperlink());
        _terminal->markCellDirty(head + ColumnOffset::cast_from(i));
    }

    // Advancing past the last writable column is the deferred-wrap case, exactly as in
    // clearAndAdvance: the cursor stays where it is and the wrap happens when the next character
    // arrives. The grow guard above only proves the cluster ITSELF fits; a cluster ending flush
    // against the last column still leaves the cursor one past it. Moving there unconditionally
    // breaks the `column < pageSize().columns` invariant verifyState() asserts, and in a build
    // without it the next write indexes the line's storage out of bounds.
    auto const landing = _cursor.position.column + ColumnOffset::cast_from(delta);
    if (landing <= lastWritableColumn())
        _cursor.position.column = landing;
    else if (_terminal->isModeEnabled(DECMode::AutoWrap))
        _cursor.wrapPending = true;
}

ColumnOffset Screen::lastWritableColumn() const noexcept
{
    // Inside the left/right band the last writable column is the right margin itself; on the full
    // page it is the last page column. The band form once carried an extra `- 1`, which made autowrap
    // fire one column early -- the char destined for the right margin wrapped instead. Extracted so
    // that the arithmetic exists exactly once.
    bool const cursorInsideMargin =
        _terminal->isModeEnabled(DECMode::LeftRightMargin) && isCursorInsideMargins();
    return cursorInsideMargin ? margin().horizontal.to : boxed_cast<ColumnOffset>(pageSize().columns) - 1;
}

void Screen::clearAndAdvance(int oldWidth, int newWidth) noexcept
{
    // Writable cells the character has to work with: the cursor's OWN column plus every writable
    // column to the right of it. Counting only the columns strictly to the right -- as though the
    // cursor's cell were not one of them -- makes a character exactly fill the remaining room look
    // one column too wide. A two-column character at the second-to-last column then gets no
    // continuation cell: the previous occupant of the last column survives underneath the wide glyph
    // and is copied out with it, and the head is left claiming a column it never took.
    auto const lastColumn = lastWritableColumn();
    auto const cellsAvailable = *(lastColumn - _cursor.position.column) + 1;

    // The same count bounds the clearing of the cell being REPLACED, so the off-by-one also used to
    // leave the old right half of an overwritten wide character behind at that column.
    auto const sgr = newWidth > 1 ? _cursor.graphicsRendition.with(CellFlag::WideCharContinuation)
                                  : _cursor.graphicsRendition;
    auto& line = currentLine();
    for (int i = 1; i < std::min(std::max(oldWidth, newWidth), cellsAvailable); ++i)
        line.useCellAt(_cursor.position.column + i).reset(sgr, _cursor.hyperlink);

    // Landing past the last writable column is the deferred-wrap case: the cursor stays where it is
    // and the wrap happens when the next character arrives. Comparing the landing column against the
    // margin says that directly, where comparing widths against a count only said it by accident.
    auto const landing = _cursor.position.column + ColumnOffset::cast_from(newWidth);
    if (landing <= lastColumn)
        _cursor.position.column = landing;
    else if (_terminal->isModeEnabled(DECMode::AutoWrap))
        _cursor.wrapPending = true;
}

std::string Screen::screenshot(function<string(LineOffset)> const& postLine) const
{
    auto result = std::stringstream {};
    auto writer = VTWriter(result);

    for (int const line: iota(0, *pageSize().lines))
    {
        // A line break between rows only: one after the last would scroll the replayed page by a row.
        if (line > 0)
            writer.crlf();
        writer.write(_grid.lineAt(LineOffset(line)));
        if (postLine)
            writer.write(postLine(LineOffset(line)));
    }

    return result.str();
}

optional<LineOffset> Screen::findMarkerUpwards(LineOffset startLine) const
{
    // XXX startLine is an absolute history line coordinate
    if (historyLineCount() == 0)
        return nullopt;
    if (*startLine <= -*historyLineCount())
        return nullopt;

    startLine = std::min(startLine, boxed_cast<LineOffset>(pageSize().lines - 1));

    for (LineOffset i = startLine - 1; i >= -boxed_cast<LineOffset>(historyLineCount()); --i)
        if (_grid.lineAt(i).isFlagEnabled(NavigationMarkFlags))
            return { i };

    return nullopt;
}

optional<LineOffset> Screen::findMarkerDownwards(LineOffset startLine) const
{
    if (historyLineCount() == 0)
        return nullopt;

    auto const top = std::clamp(startLine,
                                -boxed_cast<LineOffset>(historyLineCount()),
                                +boxed_cast<LineOffset>(pageSize().lines) - 1);

    auto const bottom = LineOffset(0);

    for (LineOffset i = top + 1; i <= bottom; ++i)
        if (_grid.lineAt(i).isFlagEnabled(NavigationMarkFlags))
            return { i };

    return nullopt;
}

// {{{ others

void Screen::moveCursorTo(LineOffset line, ColumnOffset column)
{
    // In origin mode the position is relative to the margins, and the margins are its bounds too: the
    // cursor cannot be addressed out of the scrolling region, as in xterm's CursorSet().
    auto const position = toRealCoordinate(CellLocation { .line = line, .column = column });

    _cursor.wrapPending = false;
    _cursor.position = _cursor.originMode ? clampToMargin(position) : clampToScreen(position);
    updateCursorIterator();
}

LineFeedTarget Screen::linefeed(ColumnOffset newColumn)
{
    // Decided before the carriage-return half moves the cursor (@see lineFeedTarget).
    auto const target = lineFeedTarget();

    _cursor.wrapPending = false;
    _cursor.position.column = newColumn;
    if (unbox(historyLineCount()) > 0)
        _terminal->addLineOffsetToJumpHistory(LineOffset { 1 });
    switch (target)
    {
        case LineFeedTarget::ScrollsIn:
            // TODO(perf) if we know that we text is following this LF
            // (i.e. parser state will be ground state),
            // then invoke scrollUpUninitialized instead
            // and make sure the subsequent text write will
            // possibly also reset remaining grid cells in that line
            // if the incoming text did not write to the full line
            scrollUp(LineCount(1), _cursor.graphicsRendition, margin());
            break;
        case LineFeedTarget::MovesDown:
            // Incrementally, rather than through moveCursorTo(), which recalculates every iterator.
            _cursor.position.line++;
            updateCursorIterator();
            break;
        case LineFeedTarget::Stays:
            // Never past the page: a cursor below the scrolling region used to be incremented
            // unconditionally, and every further line feed walked it further off the end of the page.
            break;
    }
    return target;
}

void Screen::followRowMove(std::optional<RowMove> const& move)
{
    if (!move)
        return;

    // The shell marks the prompt in progress on whichever screen it draws it.
    _livePromptMarks.follow(*move);

    if (this != &_terminal->primaryScreen())
        return;

    // The rows as they stand, before the scroll: what their ids name now is what moves or goes.
    auto const top = _grid.stableLineIdOf(LineOffset(0));
    auto const rows = std::views::iota(move->changed.first - top, move->changed.last - top + 1)
                      | std::views::transform([this](int64_t offset) -> Line const& {
                            return _grid.lineAt(LineOffset::cast_from(offset));
                        });
    if (std::ranges::any_of(rows, [](Line const& row) { return row.blockId() != CommandBlockId {}; }))
        _terminal->commandBlockRowsMoved(*move);
    if (std::ranges::any_of(rows, [](Line const& row) { return row.flags().any(ShellMarkLineFlags); }))
        _terminal->foldRowsMoved(*move);
    if (std::ranges::any_of(rows, [](Line const& row) { return row.isFlagEnabled(LineFlag::UserMark); }))
        _terminal->userMarkRowsMoved(*move);
}

void Screen::followScrollUp(LineCount n, Margin margin)
{
    followRowMove(_grid.rowMoveOfScrollUp(n, margin));
}

void Screen::scrollUp(LineCount n, GraphicsAttributes sgr, Margin margin)
{
    ZoneScoped;
    auto const historyBefore = _grid.historyLineCount();
    auto const isFullPageMargin =
        margin.horizontal.from.value == 0 && margin.horizontal.to.value + 1 == pageSize().columns.value
        && margin.vertical.from.value == 0 && margin.vertical.to.value + 1 == pageSize().lines.value;

    if (isFullPageMargin) [[likely]]
    {
        // A scroll of the whole page carries every row along with its id, so there is no row move to follow
        // (Grid::rowMoveOfScrollUp() says so too), and no margin for the grid to look at either: the line
        // feed that scrolls the page goes straight to the grid's whole-page scroll. The terminal moves the
        // viewport, the Normal-mode cursor and the selection with the rows, where this screen is the page on
        // display.
        auto const scrollCount = _grid.scrollUp(n, sgr);
        updateCursorIterator();
        _linesScrolledIntoHistory += unbox<uint64_t>(scrollCount);
        _terminal->onBufferScrolled(*this, scrollCount);
    }
    else
    {
        followScrollUp(n, margin);
        auto const scrollCount = _grid.scrollUp(n, sgr, margin);
        updateCursorIterator();
        // A top-anchored region (a partial DECSTBM region) feeds the history as the whole page does, and a
        // view scrolled back follows those lines too (a progress bar pinned below such a region is a common
        // case): counted here, for the terminal to read once per batch. But the live area below the region
        // did not move, so shifting the viewport, the Normal-mode cursor or the selection would be wrong.
        _linesScrolledIntoHistory += unbox<uint64_t>(scrollCount);
    }

    // After either branch, because the scrollback may have just LOST rows rather than gained them.
    // Block-atomic eviction drops a whole command at once, and it reaches this path even for a
    // partial region, where the branch above deliberately shifts nothing. Clamping is not shifting --
    // it only refuses to name a row that is gone.
    //
    // Gated for cost, not for correctness: this is the linefeed path, and reaching
    // Viewport::clampScrollOffset per line would drag Terminal::hiddenLineCount with it, which with one
    // collapsed fold rebuilds the whole fold projection on every scrolled line. Without headroom the
    // history shrinks here only when the scroll settles rows a resize held (@see
    // Grid::settleHeldHistory), and then it is seen to shrink.
    if (_grid.historyLimits().hasHeadroom() || _grid.historyLineCount() < historyBefore)
        _terminal->clampToHistory();
}

void Screen::scrollDown(LineCount n, Margin margin)
{
    ZoneScoped;
    followRowMove(_grid.rowMoveOfScrollDown(n, margin));
    _grid.scrollDown(n, cursor().graphicsRendition, margin);
    updateCursorIterator();
}

void Screen::unscroll(LineCount n)
{
    followRowMove(_grid.rowMoveOfUnscroll(n));
    _grid.unscroll(n, cursor().graphicsRendition);
    updateCursorIterator();
    // The rows brought back onto the page left the history, so a view scrolled up to them has to follow.
    _terminal->clampToHistory();
}

void Screen::setCurrentColumn(ColumnOffset n)
{
    auto const column = applyOriginMode(n);
    setCurrentAbsoluteColumn(_cursor.originMode ? margin().horizontal.clamp(column) : column);
}

void Screen::setCurrentAbsoluteColumn(ColumnOffset column)
{
    auto const clampedCol =
        std::clamp(column, ColumnOffset(0), boxed_cast<ColumnOffset>(pageSize().columns) - 1);
    _cursor.wrapPending = false;
    _cursor.position.column = clampedCol;
}

void Screen::restoreGraphicsRendition()
{
    _cursor.graphicsRendition = _savedGraphicsRenditions;
}

void Screen::saveGraphicsRendition()
{
    _savedGraphicsRenditions = _cursor.graphicsRendition;
}

string Screen::renderMainPageText() const
{
    return _grid.renderMainPageText();
}
// }}}

// {{{ ops

void Screen::linefeed()
{
    if (_terminal->isModeEnabled(DECMode::SmoothScroll)
        && _terminal->settings().smoothLineScrolling.count() != 0)
    {
        // Brought down to the output before it is shown, under the lock, as at the end of a parse batch. The
        // pause is read under it too, as a reload sets it under the lock.
        _terminal->followOutput();
        auto const pause = _terminal->settings().smoothLineScrolling;
        _terminal->runWithOwnStateLockReleased([&] {
            if (!_terminal->isRenderingSuppressed())
                _terminal->screenUpdated();
            sleepFor(pause);
        });
    }

    // If coming through stdout-fastpipe, the LF acts like CRLF.
    auto const newColumnOffset =
        _terminal->usingStdoutFastPipe() || _terminal->isModeEnabled(AnsiMode::AutomaticNewLine)
            ? margin().horizontal.from
            : _cursor.position.column;
    linefeed(newColumnOffset);
}

void Screen::backspace()
{
    // BS and CUB are the same movement, and xterm implements them with the same function.
    moveCursorBackward(ColumnCount(1));
}

void Screen::setScrollSpeed(int speed)
{
    if (speed >= 9)
    {
        // Speed value 9 defined by spec to be at maximum speed.
        _terminal->settings().smoothLineScrolling = {};
        return;
    }

    // NB: Match speeds as defined by old DEC VT1xx and VT2xx terminals.
    // See https://github.com/contour-terminal/contour/pull/1212/files#r1344674416
    std::array<float, 9> constexpr NumberOfLinesPerSecond = { {
        3,  // 0
        6,  // 1
        9,  // 2 | defined by spec to be 9 lines per second
        12, // 3
        18, // 4 | defined by spec to be 18 lines per second
        22, // 5
        27, // 6
        31, // 7
        36, // 8
    } };

    auto const index = std::clamp(speed, 0, 8);
    auto const delay = int(1000.0f / NumberOfLinesPerSecond[index]);

    _terminal->settings().smoothLineScrolling = std::chrono::milliseconds { delay };
}

void Screen::deviceStatusReport()
{
    reply("\033[0n");
}

void Screen::reportCursorPosition()
{
    reply("\033[{};{}R", logicalCursorPosition().line + 1, logicalCursorPosition().column + 1);
}

void Screen::reportMacroSpace()
{
    // DECMSR: "the number of bytes available for macro definitions divided by 16 (rounded down)".
    reply("\033[{}*{{", _terminal->macroSpaceAvailable() / 16);
}

void Screen::reportMacroSpaceChecksum(unsigned requestId)
{
    // DECCKSR: "four hexadecimal digits ... indicating the checksum" (DEC STD 070) -- and the id the request
    // was tagged with, which is how an application with several requests in flight tells the answers apart.
    reply("\033P{}!~{:04X}\033\\", requestId, _terminal->macroChecksum());
}

void Screen::reportColorPaletteUpdate()
{
    auto constexpr DarkModeHint = 1;
    auto constexpr LightModeHint = 2;

    auto const modeHint =
        isLightColor(_terminal->colorPalette().defaultForeground) ? DarkModeHint : LightModeHint;

    reply("\033[?{};{}n", ColorPaletteUpdateDsrReplyId, modeHint);
    _terminal->flushInput();
}

void Screen::reportExtendedCursorPosition()
{
    auto const pageNum = _terminal->cursorPageNumber();
    reply("\033[?{};{};{}R", logicalCursorPosition().line + 1, logicalCursorPosition().column + 1, pageNum);
}

void Screen::reportCursorInformation()
{
    // DECCIR — Cursor Information Report
    // Response: DCS 1 $ u Pr;Pc;Pp;Srend;Satt;Sflag;Pgl;Pgr;Scss;Sdesig ST
    // See: https://vt100.net/docs/vt510-rm/DECCIR.html
    auto const& cursor = _cursor;
    auto const line = *cursor.position.line + 1;
    auto const column = *cursor.position.column + 1;
    auto const page = _terminal->cursorPageNumber();

    // Srend: visual attributes bitmask (0x40 base)
    // Bit 1=Bold, Bit 2=Underline, Bit 3=Blinking, Bit 4=Inverse
    auto const& flags = cursor.graphicsRendition.flags;
    auto srendBits = 0;
    for (auto const& [bit, flag]: CursorInformationRenditions)
        if (flags.test(flag))
            srendBits |= bit;
    auto const srend = static_cast<char>(0x40 + srendBits);

    // Satt: protection attribute (Bit 1 = DECSCA protection)
    auto const satt =
        flags.test(CellFlag::CharacterProtected) ? static_cast<char>(0x41) : static_cast<char>(0x40);

    // Sflag: Bit 1=DECOM, Bit 2=SS2, Bit 3=SS3, Bit 4=wrap pending
    auto const& charsets = cursor.charsets;
    auto sflagBits = 0;
    if (cursor.originMode)
        sflagBits |= std::to_underlying(CursorInformationFlag::OriginMode);
    if (charsets.tableForNextGraphic() != charsets.selectedTable())
    {
        if (charsets.tableForNextGraphic() == CharsetTable::G2)
            sflagBits |= std::to_underlying(CursorInformationFlag::SingleShift2);
        else if (charsets.tableForNextGraphic() == CharsetTable::G3)
            sflagBits |= std::to_underlying(CursorInformationFlag::SingleShift3);
    }
    if (cursor.wrapPending)
        sflagBits |= std::to_underlying(CursorInformationFlag::WrapPending);
    auto const sflag = static_cast<char>(0x40 + sflagBits);

    // Pgl: GL charset table index (0=G0, 1=G1, 2=G2, 3=G3)
    auto const pgl = static_cast<int>(charsets.selectedTable());

    // Pgr: GR charset table index (0=G0, 1=G1, 2=G2, 3=G3; defaults to G2 per the VT standard)
    auto const pgr = static_cast<int>(charsets.selectedTableGR());

    // Scss: per-G-set character set size (base 0x40; bit g is set when G(g) holds a 96-charset).
    auto scssBits = 0x40;
    for (auto const gSet: { CharsetTable::G0, CharsetTable::G1, CharsetTable::G2, CharsetTable::G3 })
        if (charsets.is96Charset(gSet))
            scssBits |= 1 << static_cast<int>(gSet);
    auto const scss = static_cast<char>(scssBits);

    // Sdesig: SCS designation final characters for G0 through G3
    auto const sdesig = std::string { charsets.designationOf(CharsetTable::G0),
                                      charsets.designationOf(CharsetTable::G1),
                                      charsets.designationOf(CharsetTable::G2),
                                      charsets.designationOf(CharsetTable::G3) };

    reply("\033P1$u{};{};{};{};{};{};{};{};{};{}\033\\",
          line,
          column,
          page,
          srend,
          satt,
          sflag,
          pgl,
          pgr,
          scss,
          sdesig);
}

void Screen::selectConformanceLevel(VTType level)
{
    _terminal->setOperatingLevel(level);
}

void Screen::sendDeviceAttributes()
{
    // See https://vt100.net/docs/vt510-rm/DA1.html

    auto const id = [&]() -> string_view {
        switch (_terminal->terminalId())
        {
            case VTType::VT100: return "1";
            case VTType::VT220:
            case VTType::VT240: return "62";
            case VTType::VT320:
            case VTType::VT330:
            case VTType::VT340: return "63";
            case VTType::VT420: return "64";
            case VTType::VT510:
            case VTType::VT520:
            case VTType::VT525: return "65";
        }
        return "1"; // Should never be reached.
    }();

    auto da = DeviceAttributes::AnsiColor | DeviceAttributes::AnsiTextLocator
              | DeviceAttributes::CaptureScreenBuffer | DeviceAttributes::Columns132
              | DeviceAttributes::HorizontalScrolling | DeviceAttributes::NationalReplacementCharacterSets
              | DeviceAttributes::RectangularEditing | DeviceAttributes::SelectiveErase
              | DeviceAttributes::RegisGraphics | DeviceAttributes::SixelGraphics
              | DeviceAttributes::SoftCharacterSet | DeviceAttributes::StatusDisplay
              | DeviceAttributes::TechnicalCharacters | DeviceAttributes::TextMacros
              | DeviceAttributes::UserDefinedKeys | DeviceAttributes::Windowing
              | DeviceAttributes::ClipboardExtension;
    if (_terminal->settings().goodImageProtocol)
        da = da | DeviceAttributes::GoodImageProtocol;

    // Filter out extensions that are required at the current operating level.
    // Required extensions are implied by the conformance level and should not be listed.
    da = filterRequiredExtensions(da, _terminal->operatingLevel());

    auto const attrs = toParams(da);

    reply("\033[?{};{}c", id, attrs);
}

void Screen::sendTerminalId()
{
    // Note, this is "Secondary DA".
    // It requests for the terminalID

    // terminal protocol type
    auto const pp = static_cast<unsigned>(_terminal->terminalId());

    // version number
    // TODO: (PACKAGE_VERSION_MAJOR * 100 + PACKAGE_VERSION_MINOR) * 100 + PACKAGE_VERSION_MICRO
    auto constexpr Pv =
        (((LIBTERMINAL_VERSION_MAJOR * 100) + LIBTERMINAL_VERSION_MINOR) * 100) + LIBTERMINAL_VERSION_PATCH;

    // ROM cartridge registration number (always 0)
    auto constexpr Pc = 0;

    reply("\033[>{};{};{}c", pp, Pv, Pc);
}

Line& Screen::eraseRowInPlace(LineOffset line, LineFlags flags, GraphicsAttributes attributes) noexcept
{
    auto& row = _grid.lineAt(line);
    auto const block = row.blockId();
    auto const before = row.flags();
    // A derived flag describes the cells, and the erase takes them all.
    row.reset(flags.without(DerivedLineFlags), attributes);
    if (line == _cursor.position.line)
        row.adoptProvenance(_stamp);

    // The row may have headed its block, whose heads are then looked at again when next read, and it may
    // have carried a vi mark, which the scrollbar's index of them then forgets, or a shell mark a fold hung
    // off.
    noteRowRewritten(line, block, before);
    return row;
}

void Screen::noteBlockRowChange(CommandBlockId block, LineFlags flags, Line const& row) noexcept
{
    if (block != CommandBlockId {}
        && (row.blockId() != block || (row.flags() & BlockHeadLineFlags) != (flags & BlockHeadLineFlags)))
        ++_blockRowChanges;
}

void Screen::noteUserMarkChange(LineOffset line, LineFlags before) noexcept
{
    // The primary screen only: the alternate screen has no scrollback for a tick to point into.
    auto const marked = _grid.lineAt(line).isFlagEnabled(LineFlag::UserMark);
    if (marked == before.test(LineFlag::UserMark) || this != &_terminal->primaryScreen())
        return;

    _terminal->userMarkChanged(_grid.stableLineIdOf(line),
                               marked ? UserMarkChange::Added : UserMarkChange::Removed);
}

void Screen::noteRowRewritten(LineOffset line, CommandBlockId block, LineFlags before) noexcept
{
    auto const& row = std::as_const(_grid).lineAt(line);
    noteBlockRowChange(block, before, row);
    noteUserMarkChange(line, before);

    // A fold may have hung off the row, or ended on it: the cached ranges are scanned again, as a mark
    // stamped or cleared through setLogicalLineFlags() has them. Here and not in the erase alone, because
    // a daemon mirror writes the host's marks through this funnel and nowhere else.
    if ((row.flags() & ShellMarkLineFlags) != (before & ShellMarkLineFlags))
        _terminal->invalidateFoldRanges();
}

void Screen::endWrapBelow(LineOffset line) noexcept
{
    if (line + 1 < boxed_cast<LineOffset>(pageSize().lines))
        _grid.lineAt(line + 1).setWrapped(false);
}

void Screen::forgetCursorRowErasedWhole() noexcept
{
    auto& row = currentLine();
    auto const before = row.flags();
    row.flags().disable(LineRenditionFlags);
    row.flags().disable(DerivedLineFlags);
    row.flags().disable(LineFlag::UserMark);
    noteUserMarkChange(_cursor.position.line, before);
}

// {{{ ED

void Screen::clearToEndOfScreen()
{
    endWrapBelow(_cursor.position.line);

    // Under ISO protection a regular ED must spare the ISO-guarded cells -- which is the selective
    // erase sparing CharacterProtectedISO, so delegate rather than duplicate the per-cell skip logic.
    if (eraseSkipsProtectedCells())
    {
        selectiveEraseToEndOfScreen(CellFlag::CharacterProtectedISO);
        return;
    }

    clearToEndOfLine();
    // From the first column, ED erases the cursor's row whole, like every row below it.
    if (_cursor.position.column == ColumnOffset(0))
        forgetCursorRowErasedWhole();

    for (auto const lineOffset: iota(unbox(_cursor.position.line) + 1, unbox(pageSize().lines)))
        eraseRowInPlace(
            LineOffset::cast_from(lineOffset), _grid.defaultLineFlags(), _cursor.graphicsRendition);
}

void Screen::clearToBeginOfScreen()
{
    if (eraseSkipsProtectedCells())
    {
        selectiveEraseToBeginOfScreen(CellFlag::CharacterProtectedISO);
        return;
    }

    clearToBeginOfLine();
    // The row above is erased, so the cursor's row no longer continues it.
    if (_cursor.position.line > LineOffset(0))
        endWrapBelow(_cursor.position.line - 1);
    // To the last column, it erases the cursor's row whole, like every row above it.
    if (_cursor.position.column == boxed_cast<ColumnOffset>(pageSize().columns) - 1)
        forgetCursorRowErasedWhole();

    for (auto const lineOffset: iota(0, *_cursor.position.line))
        eraseRowInPlace(
            LineOffset::cast_from(lineOffset), _grid.defaultLineFlags(), _cursor.graphicsRendition);
}

void Screen::clearScreen()
{
    ZoneScoped;
    // Under ISO protection the guarded cells must stay put, so we cannot scroll the page into
    // history; erase the non-ISO-guarded cells in place instead (matching xterm's ED 2 under protection).
    if (eraseSkipsProtectedCells())
    {
        selectiveEraseScreen(CellFlag::CharacterProtectedISO);
        return;
    }

    // Instead of *just* clearing the screen, and thus, losing potential important content,
    // we scroll up by RowCount number of lines, so move it all into history, so the user can scroll
    // up in case the content is still needed.
    //
    // ED 2 erases the WHOLE screen regardless of any DECSTBM/DECSLRM scrolling region (the region is
    // ignored -- xterm), so scroll the full page into history, not just the current margin band.
    scrollUp(_grid.pageSize().lines, Terminal::makeDefaultMargin(_grid.pageSize()));
}

LineCount Screen::dropRowsAbove(LineOffset head)
{
    auto const shift = _grid.dropRowsAbove(head);
    auto const raised = [shift](LineOffset line) {
        return std::max(line - boxed_cast<LineOffset>(shift), LineOffset(0));
    };
    _cursor.position.line = raised(_cursor.position.line);
    _savedCursor.position.line = raised(_savedCursor.position.line);
    _lastCursorPosition.line = raised(_lastCursorPosition.line); // where the next chunk continues a cluster
    updateCursorIterator();
    return shift;
}
// }}}

void Screen::eraseCharacters(ColumnCount n)
{
    // Spec: https://vt100.net/docs/vt510-rm/ECH.html
    // It's not clear from the spec how to perform erase when inside margin and number of chars to be erased
    // would go outside margins.
    // TODO: See what xterm does ;-)

    // erase characters from current column to the right
    auto const columnsAvailable = pageSize().columns - boxed_cast<ColumnCount>(realCursorPosition().column);
    auto const clampedN = unbox<long>(clamp(n, ColumnCount(1), columnsAvailable));

    // Under ISO protection the ISO-guarded cells within the run must survive, so route through the
    // selective erase sparing CharacterProtectedISO, exactly as ED/EL do.
    if (eraseSkipsProtectedCells())
    {
        auto const endColumn = ColumnOffset::cast_from(_cursor.position.column.value + clampedN);
        selectiveErase(
            _cursor.position.line, _cursor.position.column, endColumn, CellFlag::CharacterProtectedISO);
        return;
    }

    eraseMulticellBlocksInRange(_cursor.position.line,
                                _cursor.position.column,
                                _cursor.position.column + ColumnOffset::cast_from(clampedN - 1));
    auto& line = currentLine();
    for (int i = 0; i < clampedN; ++i)
        line.useCellAt(_cursor.position.column + i).reset(_cursor.graphicsRendition);
    notePlaceholderRowChanged(_cursor.position.line);
}

// {{{ DECSEL

void Screen::selectiveEraseToEndOfLine(CellFlag protectedFlag)
{
    if (isFullHorizontalMargins() && _cursor.position.column.value == 0)
        selectiveEraseLine(_cursor.position.line, protectedFlag);
    else
        selectiveErase(_cursor.position.line,
                       _cursor.position.column,
                       ColumnOffset::cast_from(pageSize().columns),
                       protectedFlag);
}

void Screen::selectiveEraseToBeginOfLine(CellFlag protectedFlag)
{
    selectiveErase(_cursor.position.line, ColumnOffset(0), _cursor.position.column + 1, protectedFlag);
}

void Screen::selectiveEraseLine(LineOffset line, CellFlag protectedFlag)
{
    if (containsProtectedCharacters(
            line, ColumnOffset(0), ColumnOffset::cast_from(pageSize().columns), protectedFlag))
    {
        selectiveErase(line, ColumnOffset(0), ColumnOffset::cast_from(pageSize().columns), protectedFlag);
        return;
    }

    eraseRowInPlace(line, _grid.lineAt(line).flags(), _cursor.graphicsRendition);

    auto const left = ColumnOffset(0);
    auto const right = boxed_cast<ColumnOffset>(pageSize().columns - 1);
    auto const area = Rect { .top = unbox<Top>(line),
                             .left = unbox<Left>(left),
                             .bottom = unbox<Bottom>(line),
                             .right = unbox<Right>(right) };
    _terminal->markRegionDirty(area);
}

void Screen::selectiveErase(LineOffset line, ColumnOffset begin, ColumnOffset end, CellFlag protectedFlag)
{
    for (auto col = begin; col < end; ++col)
    {
        auto cell = at(line, col);
        if (cell.isFlagEnabled(protectedFlag))
            continue;
        if (cellCouldBelongToMulticell(cell))
        {
            eraseMulticellBlockAt({ .line = line, .column = col });
            cell = at(line, col); // Erasing the block may have moved the storage. @see selectiveEraseArea
        }
        cell.reset(_cursor.graphicsRendition);
    }
    notePlaceholderRowChanged(line);

    auto const left = begin;
    auto const right = end - 1;
    auto const area = Rect { .top = unbox<Top>(line),
                             .left = unbox<Left>(left),
                             .bottom = unbox<Bottom>(line),
                             .right = unbox<Right>(right) };
    _terminal->markRegionDirty(area);
}

bool Screen::containsProtectedCharacters(LineOffset line,
                                         ColumnOffset begin,
                                         ColumnOffset end,
                                         CellFlag protectedFlag) const
{
    for (auto col = begin; col < end; ++col)
    {
        auto cell = at(line, col);
        if (cell.isFlagEnabled(protectedFlag))
            return true;
    }
    return false;
}
// }}}
// {{{ DECSED

void Screen::selectiveEraseToEndOfScreen(CellFlag protectedFlag)
{
    selectiveEraseToEndOfLine(protectedFlag);

    auto const lineStart = unbox(_cursor.position.line) + 1;
    auto const lineEnd = unbox(pageSize().lines);

    for (auto const lineOffset: iota(lineStart, lineEnd))
        selectiveEraseLine(LineOffset::cast_from(lineOffset), protectedFlag);
}

void Screen::selectiveEraseToBeginOfScreen(CellFlag protectedFlag)
{
    selectiveEraseToBeginOfLine(protectedFlag);

    for (auto const lineOffset: iota(0, *_cursor.position.line))
        selectiveEraseLine(LineOffset::cast_from(lineOffset), protectedFlag);
}

void Screen::selectiveEraseScreen(CellFlag protectedFlag)
{
    for (auto const lineOffset: iota(0, *pageSize().lines))
        selectiveEraseLine(LineOffset::cast_from(lineOffset), protectedFlag);
}
// }}}
// {{{ DECSERA

/// Erases the cells of @p area that are not guarded by @p protectedFlag.
///
/// @param area The area to erase, as zero-based offsets already resolved against origin mode and
///             clamped to the page. @see impl::readRectangularArea().
/// @param protectedFlag The protection flag that spares a cell (DEC by default; ISO for regular erases).
void Screen::selectiveEraseArea(Rect area, CellFlag protectedFlag)
{
    auto const [top, left, bottom, right] = area;
    Require(unbox(right) < unbox(pageSize().columns));
    Require(unbox(bottom) < unbox(pageSize().lines));

    if (top.value > bottom.value || left.value > right.value)
        return;

    for (int y = top.value; y <= bottom.value; ++y)
    {
        notePlaceholderRowChanged(LineOffset::cast_from(y));
        for (int x = left.value; x <= right.value; ++x)
        {
            auto const location =
                CellLocation { .line = LineOffset::cast_from(y), .column = ColumnOffset::cast_from(x) };
            auto cell = grid().lineAt(location.line).useCellAt(location.column);
            if (cell.isFlagEnabled(protectedFlag))
                continue;

            // Erasing any part of a multi-cell character destroys all of it. writeTextOnly() below
            // deliberately preserves the cell's rendition -- that is what makes this a SELECTIVE
            // erase -- but a cell's width, scale and continuation flags are layout, not rendition.
            // Left behind, they let RenderBufferBuilder resolve the cell back to its head and re-emit
            // the very glyph DECSERA was asked to erase, and they leave continuation cells whose head
            // is gone: unresolvable by the renderer, unreachable by any later erase, and skipped by
            // the selection extractor.
            //
            // The proxy is already in hand, so the cheap screen costs nothing and spares the ordinary
            // cells that make up almost any erased area a block walk each.
            if (cellCouldBelongToMulticell(cell))
            {
                eraseMulticellBlockAt(location);
                // Re-acquire: erasing a block materializes every line it spans, which can move the
                // storage this proxy points into.
                cell = grid().lineAt(location.line).useCellAt(location.column);
            }

            cell.writeTextOnly(L' ', 1);
            cell.setHyperlink(HyperlinkId(0));
        }
    }
}
// }}}

// {{{ EL

void Screen::clearToEndOfLine()
{
    endWrapBelow(_cursor.position.line);

    if (eraseSkipsProtectedCells())
    {
        selectiveEraseToEndOfLine(CellFlag::CharacterProtectedISO);
        return;
    }

    if (isFullHorizontalMargins() && _cursor.position.column.value == 0)
    {
        eraseRowInPlace(_cursor.position.line, currentLine().flags(), _cursor.graphicsRendition);
        return;
    }

    auto& current = currentLine();
    // Skip the partial clear if the line is already blank with matching fill attrs:
    // every cell already appears to have the cursor's SGR, so the clear is a no-op
    // and materialization would only allocate without changing state.
    if (current.isBlankWithFillAttrs(_cursor.graphicsRendition))
        return;
    eraseMulticellBlockAcross(_cursor.position.line, _cursor.position.column);
    auto& storage = current.materializedStorage();
    auto const from = unbox<size_t>(_cursor.position.column);
    auto const count = unbox<size_t>(pageSize().columns) - from;
    clearRange(storage, from, count, _cursor.graphicsRendition);
    notePlaceholderRowChanged(_cursor.position.line);

    auto const line = _cursor.position.line;
    auto const left = _cursor.position.column;
    auto const right = boxed_cast<ColumnOffset>(pageSize().columns - 1);
    auto const area =
        Rect { .top = Top(*line), .left = Left(*left), .bottom = Bottom(*line), .right = Right(*right) };
    _terminal->markRegionDirty(area);
}

void Screen::clearToBeginOfLine()
{
    if (eraseSkipsProtectedCells())
    {
        selectiveEraseToBeginOfLine(CellFlag::CharacterProtectedISO);
        return;
    }

    auto& currentLineRef = _grid.lineAt(_cursor.position.line);
    if (currentLineRef.isBlankWithFillAttrs(_cursor.graphicsRendition))
        return;
    eraseMulticellBlockAcross(_cursor.position.line, _cursor.position.column + 1);
    auto& storage = currentLineRef.materializedStorage();
    auto const count = unbox<size_t>(_cursor.position.column) + 1;
    clearRange(storage, 0, count, _cursor.graphicsRendition);
    notePlaceholderRowChanged(_cursor.position.line);

    auto const line = _cursor.position.line;
    auto const left = ColumnOffset(0);
    auto const right = _cursor.position.column;
    auto const area =
        Rect { .top = Top(*line), .left = Left(*left), .bottom = Bottom(*line), .right = Right(*right) };
    _terminal->markRegionDirty(area);
}

void Screen::clearLine()
{
    if (eraseSkipsProtectedCells())
    {
        selectiveEraseLine(_cursor.position.line, CellFlag::CharacterProtectedISO);
        return;
    }

    eraseRowInPlace(_cursor.position.line, currentLine().flags(), _cursor.graphicsRendition);

    auto const line = _cursor.position.line;
    auto const left = ColumnOffset(0);
    auto const right = boxed_cast<ColumnOffset>(pageSize().columns - 1);
    auto const area =
        Rect { .top = Top(*line), .left = Left(*left), .bottom = Bottom(*line), .right = Right(*right) };
    _terminal->markRegionDirty(area);
}
// }}}

void Screen::moveCursorToNextLine(LineCount n)
{
    // CNL is cursor-down followed by a carriage return (xterm's CursorNextLine). moveCursorDown() clamps
    // at the bottom margin (or the page edge when the cursor starts below the region), and the carriage
    // return snaps to the left margin -- so CNL never scrolls and never leaves the scroll region.
    moveCursorDown(n);
    moveCursorToBeginOfLine();
}

void Screen::moveCursorToPrevLine(LineCount n)
{
    // CPL is the mirror of CNL: cursor-up clamped at the top margin, then a carriage return.
    moveCursorUp(n);
    moveCursorToBeginOfLine();
}

void Screen::insertCharacters(ColumnCount n)
{
    if (isCursorInsideMargins())
        insertChars(realCursorPosition().line, n);
}

/// Inserts @p n characters at given line @p lineNo.

void Screen::insertChars(LineOffset lineOffset, ColumnCount columnsToInsert)
{
    // There is room to make only between the cursor and the right margin, so outside the margins
    // there is none: ICH and DECIC test that before they get here, but insert mode (IRM) does not,
    // and a cursor right of the right margin would make the count below negative. As in xterm,
    // whose InsertChar() inserts nothing there.
    if (!isCursorInsideHorizontalMargins())
        return;

    // The room is counted in real columns. The logical column is measured from the left margin
    // under origin mode (DECOM), which would overstate it by that margin's width.
    auto const sanitizedN =
        std::min(*columnsToInsert, *margin().horizontal.to - *realCursorPosition().column + 1);

    // Every cell from here to the right margin is about to move sideways, the last ones out of it.
    eraseMulticellBlocksCutByShift(lineOffset,
                                   realCursorPosition().column,
                                   margin().horizontal.to,
                                   margin().horizontal.to + ColumnOffset::cast_from(1 - sanitizedN));

    auto& line = _grid.lineAt(lineOffset);
    // Insert into a blank line with matching fill attrs is a no-op: shifting "all default cells"
    // by N still leaves all default cells, and the cleared range was already default.
    if (line.isBlankWithFillAttrs(_cursor.graphicsRendition))
        return;
    auto& storage = line.materializedStorage();
    auto const cursorCol = static_cast<size_t>(*realCursorPosition().column);
    auto const marginEnd = static_cast<size_t>(*margin().horizontal.to) + 1;
    auto const moveCount = marginEnd - cursorCol - static_cast<size_t>(sanitizedN);

    if (moveCount > 0)
        moveColumns(storage, cursorCol, cursorCol + static_cast<size_t>(sanitizedN), moveCount);

    clearRange(storage, cursorCol, static_cast<size_t>(sanitizedN), _cursor.graphicsRendition);
    // Shifted cells start or join other runs than before. @see notePlaceholderRowChanged
    notePlaceholderRowChanged(lineOffset);
}

void Screen::insertLines(LineCount n)
{
    if (isCursorInsideMargins())
    {
        scrollDown(n,
                   Margin { .vertical = Margin::Vertical { .from = _cursor.position.line,
                                                           .to = margin().vertical.to },
                            .horizontal = margin().horizontal });
        updateCursorIterator();
    }
}

void Screen::insertColumns(ColumnCount n)
{
    if (isCursorInsideMargins())
        for (auto lineNo = margin().vertical.from; lineNo <= margin().vertical.to; ++lineNo)
            insertChars(lineNo, n);
}

void Screen::scrollLeft(ColumnCount n)
{
    // SL -- Scroll Left (ECMA-48)
    // For each line in the scroll margin, shift cells left by N within the horizontal margins,
    // filling vacated cells on the right with blanks.
    for (auto lineNo = margin().vertical.from; lineNo <= margin().vertical.to; ++lineNo)
    {
        auto& line = _grid.lineAt(lineNo);
        if (line.isBlankWithFillAttrs(_cursor.graphicsRendition))
            continue;
        auto const leftMargin = static_cast<size_t>(*margin().horizontal.from);
        auto const rightMargin = static_cast<size_t>(*margin().horizontal.to);
        auto const width = rightMargin - leftMargin + 1;
        auto const count = std::min(static_cast<size_t>(*n), width);
        eraseMulticellBlocksCutByShift(lineNo,
                                       margin().horizontal.from,
                                       margin().horizontal.to,
                                       ColumnOffset::cast_from(leftMargin + count));
        auto& storage = line.materializedStorage();

        if (count > 0 && count < width)
            moveColumns(storage, leftMargin + count, leftMargin, width - count);

        clearRange(storage, leftMargin + width - count, count, _cursor.graphicsRendition);
        notePlaceholderRowChanged(lineNo);
    }
}

void Screen::scrollRight(ColumnCount n)
{
    // SR -- Scroll Right (ECMA-48)
    // For each line in the scroll margin, shift cells right by N within the horizontal margins,
    // filling vacated cells on the left with blanks.
    for (auto lineNo = margin().vertical.from; lineNo <= margin().vertical.to; ++lineNo)
    {
        auto& line = _grid.lineAt(lineNo);
        if (line.isBlankWithFillAttrs(_cursor.graphicsRendition))
            continue;
        auto const leftMargin = static_cast<size_t>(*margin().horizontal.from);
        auto const rightMargin = static_cast<size_t>(*margin().horizontal.to);
        auto const width = rightMargin - leftMargin + 1;
        auto const count = std::min(static_cast<size_t>(*n), width);
        eraseMulticellBlocksCutByShift(lineNo,
                                       margin().horizontal.from,
                                       margin().horizontal.to,
                                       ColumnOffset::cast_from(rightMargin + 1 - count));
        auto& storage = line.materializedStorage();

        if (count > 0 && count < width)
            moveColumns(storage, leftMargin, leftMargin + count, width - count);

        clearRange(storage, leftMargin, count, _cursor.graphicsRendition);
        notePlaceholderRowChanged(lineNo);
    }
}

void Screen::copyArea(Rect sourceArea, int page, CellLocation targetTopLeft, int targetPage)
{
    if (*sourceArea.bottom < *sourceArea.top || *sourceArea.right < *sourceArea.left)
        return;

    // Resolve page indices: 0 means "current page", otherwise 1-based page number.
    auto const sourcePageIndex = PageIndex(page == 0 ? _terminal->cursorPageIndex().value : page - 1);
    auto const targetPageIndex =
        PageIndex(targetPage == 0 ? _terminal->cursorPageIndex().value : targetPage - 1);

    // Clamp to valid range.
    if (sourcePageIndex.value < 0 || sourcePageIndex.value >= MaxPageCount)
        return;
    if (targetPageIndex.value < 0 || targetPageIndex.value >= MaxPageCount)
        return;

    auto const samePage = (sourcePageIndex == targetPageIndex);
    if (samePage && *sourceArea.top == *targetTopLeft.line && *sourceArea.left == *targetTopLeft.column)
        return; // Copy to its own location on same page => no-op.

    auto& srcGrid = _terminal->pageAt(sourcePageIndex).grid();
    auto& targetScreen = _terminal->pageAt(targetPageIndex);
    auto& dstGrid = targetScreen.grid();

    // The copy is truncated at the target page's edge: an area that would not fit copies only the part
    // that does. Copying every cell the source names would run the write past the end of a line.
    //
    // And at the source page's edge, for the same reason on the reading side. The two are not the
    // same size as a matter of course: a resize reaches only the page the cursor is on, and every
    // other page keeps its old size until the cursor moves to it, so an area the caller clamped to
    // the current page can name cells the source page does not have.
    auto const sourcePageSize = srcGrid.pageSize();
    auto const targetPageSize = dstGrid.pageSize();
    auto const height = std::min({ *sourceArea.bottom - *sourceArea.top + 1,
                                   unbox(sourcePageSize.lines) - *sourceArea.top,
                                   unbox(targetPageSize.lines) - *targetTopLeft.line });
    auto const width = std::min({ *sourceArea.right - *sourceArea.left + 1,
                                  unbox(sourcePageSize.columns) - *sourceArea.left,
                                  unbox(targetPageSize.columns) - *targetTopLeft.column });
    if (height <= 0 || width <= 0)
        return;

    auto const [x0, xInc, xEnd] = [&]() {
        if (samePage && *targetTopLeft.column > *sourceArea.left) // moving right on same page
            return std::tuple { width - 1, -1, -1 };
        else
            return std::tuple { 0, +1, width };
    }();

    auto const [y0, yInc, yEnd] = [&]() {
        if (samePage && *targetTopLeft.line > *sourceArea.top) // moving down on same page
            return std::tuple { height - 1, -1, -1 };
        else
            return std::tuple { 0, +1, height };
    }();

    auto const holdsPlaceholders = [](Grid const& grid, LineOffset line) {
        return grid.lineAt(line).isFlagEnabled(LineFlag::ImagePlaceholders);
    };
    for (auto y = y0; y != yEnd; y += yInc)
    {
        auto const srcLine = LineOffset::cast_from(*sourceArea.top + y);
        auto const dstLine = LineOffset::cast_from(targetTopLeft.line + y);
        for (auto x = x0; x != xEnd; x += xInc)
        {
            auto const srcCol = ColumnOffset::cast_from(sourceArea.left + x);
            auto const dstCol = ColumnOffset::cast_from(targetTopLeft.column + x);

            auto sourceCell = srcGrid.at(srcLine, srcCol);
            auto targetCell = dstGrid.at(dstLine, dstCol);
            auto const attrs = extractAttributes(sourceCell);
            if (sourceCell.codepointCount() > 0)
            {
                targetCell.write(attrs, sourceCell.codepoint(0), sourceCell.width(), sourceCell.hyperlink());
                for (size_t ci = 1; ci < sourceCell.codepointCount(); ++ci)
                    // A copy reproduces the source cell; it does not re-measure it. The source's
                    // width is whatever the policy in force when it was WRITTEN decided, so
                    // re-measuring here would rewrite it under a policy the application may have
                    // since reset -- claiming a neighbouring column that holds live text, with no
                    // continuation cell to mark it. FirstCodepoint keeps the codepoints and leaves
                    // the width alone.
                    (void) targetCell.appendCharacter(sourceCell.codepoint(ci),
                                                      ClusterWidthPolicy::FirstCodepoint);
                // The write dropped any glyph the target wore; the copy wears the source's, or soft text
                // would turn into the plain characters it stands for.
                if (auto const softGlyph = sourceCell.softGlyph())
                    targetCell.setSoftGlyph(*softGlyph);
            }
            else
            {
                targetCell.reset(attrs, sourceCell.hyperlink());
            }

            // Both write() and reset() clear the sizing, but `attrs` still carries
            // MulticellContinuation to the rows a scaled block reaches into. Copying the flags
            // without the scale leaves those rows orphaned: RenderBufferBuilder sees a block of
            // height 1 whose origin is above them and redraws the head's text on each, and
            // eraseMulticellBlockAt -- also reading the scale -- never reaches them to clean up.
            targetCell.setTextScale(sourceCell.textScale());
        }

        // Only now, and on the target row alone: what the copy overwrites may be what it reads.
        targetScreen.eraseCutWideCharAt(dstLine, targetTopLeft.column);
        targetScreen.eraseCutWideCharAt(dstLine, targetTopLeft.column + ColumnOffset::cast_from(width));

        // Kitty Unicode placeholder cells resolve again on the target row: a copy of them shows the picture
        // they name, as printing them there would, and cells copied over a picture take its tiles away
        // -- re-inferring the runs either side of them.
        if (holdsPlaceholders(srcGrid, srcLine) || holdsPlaceholders(dstGrid, dstLine))
            targetScreen.notePlaceholderCell(dstLine);
    }
}

void Screen::nextPage(int count)
{
    _terminal->movePage(_terminal->cursorPageIndex().value + count, PageCursorPlacement::Home);
}

void Screen::previousPage(int count)
{
    _terminal->movePage(_terminal->cursorPageIndex().value - count, PageCursorPlacement::Home);
}

void Screen::pagePositionAbsolute(int pageNumber)
{
    _terminal->movePage(pageNumber - 1, PageCursorPlacement::SameLineAndColumn);
}

void Screen::pagePositionRelative(int count)
{
    _terminal->movePage(_terminal->cursorPageIndex().value + count, PageCursorPlacement::SameLineAndColumn);
}

void Screen::pagePositionBackward(int count)
{
    _terminal->movePage(_terminal->cursorPageIndex().value - count, PageCursorPlacement::SameLineAndColumn);
}

void Screen::requestDisplayedExtent()
{
    // DECRQDE: Reply with CSI Phe ; Pwe ; 1 ; 1 ; Pp " w
    // Phe = page height, Pwe = page width, Pp = displayed page number (1-based).
    auto const ps = pageSize();
    reply("\033[{};{};1;1;{}\"w", *ps.lines, *ps.columns, _terminal->displayedPageNumber());
}

void Screen::requestUserPreferredSupplementalSet()
{
    // DECRQUPSS: reply with a DECAUPSS-shaped DCS Ps ! u D...D ST.
    //
    // Ps is re-derived from the set's own size rather than echoed from whatever was last assigned --
    // it describes the set, so it cannot be anything else. Matches xterm, which encodes the reply's
    // Ps from the charset it is reporting.
    //
    // Written 7-bit; Terminal::reply folds the C1 controls to 8-bit under S8C1T.
    auto const& upss = _terminal->userPreferredSupplementalSet();
    auto designator = std::string {};
    if (upss.intermediate != '\0')
        designator += upss.intermediate;
    designator += upss.final;

    reply("\033P{}!u{}\033\\", upss.is96 ? '1' : '0', designator);
}

void Screen::eraseArea(int top, int left, int bottom, int right)
{
    assert(right <= unbox(pageSize().columns));
    assert(bottom <= unbox(pageSize().lines));

    if (top > bottom || left > right)
        return;

    for (int y = top; y <= bottom; ++y)
    {
        notePlaceholderRowChanged(LineOffset::cast_from(y));
        eraseMulticellBlocksInRange(
            LineOffset::cast_from(y), ColumnOffset::cast_from(left), ColumnOffset::cast_from(right));
        for (int x = left; x <= right; ++x)
        {
            auto cell = grid().lineAt(LineOffset::cast_from(y)).useCellAt(ColumnOffset::cast_from(x));
            cell.write(_cursor.graphicsRendition, L' ', 1);
        }
    }
}

void Screen::fillArea(char32_t ch, int top, int left, int bottom, int right)
{
    // "Pch can be any value from 32 to 126 or from 160 to 255."
    if ((32 > ch || ch > 126) && (160 > ch || ch > 255))
        return;

    auto const w = static_cast<uint8_t>(unicode::width(ch));
    for (int y = top; y <= bottom; ++y)
    {
        notePlaceholderRowChanged(LineOffset::cast_from(y));
        eraseMulticellBlocksInRange(
            LineOffset::cast_from(y), ColumnOffset::cast_from(left), ColumnOffset::cast_from(right));
        for (int x = left; x <= right; ++x)
        {
            auto cell = grid().lineAt(LineOffset::cast_from(y)).useCellAt(ColumnOffset::cast_from(x));
            cell.write(cursor().graphicsRendition, ch, w);
        }
    }
}

void Screen::deleteLines(LineCount n)
{
    if (isCursorInsideMargins())
    {
        scrollUp(n,
                 Margin { .vertical =
                              Margin::Vertical { .from = _cursor.position.line, .to = margin().vertical.to },
                          .horizontal = margin().horizontal });
    }
}

void Screen::deleteCharacters(ColumnCount n)
{
    // DCH works outside the top/bottom scrolling margin (xterm patch 316); it is confined only by the
    // left/right margins (DECLRMM). So gate on the horizontal margins, not isCursorInsideMargins()
    // (which would also require the cursor to be within the vertical margin).
    if (isCursorInsideHorizontalMargins() && *n != 0)
        deleteChars(realCursorPosition().line, realCursorPosition().column, n);
}

void Screen::deleteChars(LineOffset lineOffset, ColumnOffset column, ColumnCount columnsToDelete)
{
    // The cells from here to the right margin are about to move left, over those that go.
    eraseMulticellBlocksCutByShift(
        lineOffset,
        column,
        margin().horizontal.to,
        std::min(column + boxed_cast<ColumnOffset>(columnsToDelete), margin().horizontal.to + 1));

    auto& line = _grid.lineAt(lineOffset);

    // Deleting from a blank line with matching fill attrs is a no-op: shifting "all default cells" left
    // by N still leaves all default cells, and the cleared range was already default. This is not only
    // an optimization -- DECDC deletes a column from *every* line within the vertical margin, so
    // without it a single `CSI ' ~` on a fresh page would materialize every blank line on it.
    if (line.isBlankWithFillAttrs(_cursor.graphicsRendition))
        return;

    // A blank line's SoA arrays are empty; writing through them without materializing first reads and
    // writes past the end of every one of them. insertChars() has always done this; its sibling never
    // did.
    auto& storage = line.materializedStorage();
    auto const leftCol = column.as<size_t>();
    auto const rightCol = static_cast<size_t>(*margin().horizontal.to) + 1;
    auto const n =
        static_cast<size_t>(std::min(columnsToDelete.as<long>(), static_cast<long>(rightCol - leftCol)));

    if (n > 0 && leftCol + n < rightCol)
        moveColumns(storage, leftCol + n, leftCol, rightCol - leftCol - n);

    clearRange(storage, rightCol - n, n, _cursor.graphicsRendition);
    notePlaceholderRowChanged(lineOffset);
}

void Screen::deleteColumns(ColumnCount n)
{
    if (isCursorInsideMargins())
        for (auto lineNo = margin().vertical.from; lineNo <= margin().vertical.to; ++lineNo)
            deleteChars(lineNo, realCursorPosition().column, n);
}

void Screen::horizontalTabClear(HorizontalTabClear which)
{
    switch (which)
    {
        case HorizontalTabClear::AllTabs: _terminal->tabs().clearAll(); break;
        case HorizontalTabClear::UnderCursor: _terminal->tabs().clear(realCursorPosition().column); break;
    }
}

void Screen::cursorTabulationControl(CursorTabulationControl operation)
{
    switch (operation)
    {
        case CursorTabulationControl::SetUnderCursor: horizontalTabSet(); break;
        case CursorTabulationControl::ClearUnderCursor:
            horizontalTabClear(HorizontalTabClear::UnderCursor);
            break;
        case CursorTabulationControl::ClearAll: horizontalTabClear(HorizontalTabClear::AllTabs); break;
    }
}

void Screen::resetTabStops()
{
    _terminal->tabs().reset();
}

void Screen::horizontalTabSet()
{
    // A stop is recorded as a real column: the page's, not the scroll region's.
    _terminal->tabs().set(realCursorPosition().column);
}

void Screen::setCurrentWorkingDirectory(string const& url)
{
    _terminal->setCurrentWorkingDirectory(url);
}

void Screen::hyperlink(string id, string uri)
{
    if (uri.empty())
        _cursor.hyperlink = {};
    else
    {
        auto cacheId { std::move(id) };
        if (!cacheId.empty())
        {
            cacheId += uri;
            _cursor.hyperlink = _terminal->hyperlinks().hyperlinkIdByUserId(cacheId);
            if (_cursor.hyperlink != HyperlinkId {})
                return;
        }
        // We ignore the user id since we need to ensure it's unique. We generate our own.
        _cursor.hyperlink = _terminal->hyperlinks().nextHyperlinkId++;
        _terminal->hyperlinks().cache.emplace(_cursor.hyperlink,
                                              make_shared<HyperlinkInfo>(HyperlinkInfo {
                                                  .userId = std::move(cacheId), .uri = std::move(uri) }));
    }
    // TODO:
    // Care about eviction.
    // Move hyperlink store into ScreenBuffer, so it gets reset upon every switch into
    // alternate screen (not for main screen!)
}

std::shared_ptr<HyperlinkInfo const> Screen::hyperlinkAt(CellLocation pos) const noexcept
{
    return _terminal->hyperlinks().hyperlinkById(hyperlinkIdAt(pos));
}

void Screen::moveCursorUp(LineCount n)
{
    _cursor.wrapPending = false;
    _cursor.position.line = margin().vertical.contains(_cursor.position.line)
                                ? margin().vertical.clamp(_cursor.position.line - n.as<LineOffset>())
                                : clampedLine(_cursor.position.line - n.as<LineOffset>());
    updateCursorIterator();
}

void Screen::moveCursorDown(LineCount n)
{
    _cursor.wrapPending = false;
    _cursor.position.line = margin().vertical.contains(_cursor.position.line)
                                ? margin().vertical.clamp(_cursor.position.line + n.as<LineOffset>())
                                : clampedLine(_cursor.position.line + n.as<LineOffset>());
    updateCursorIterator();
}

void Screen::moveCursorForward(ColumnCount n)
{
    if (margin().horizontal.contains(_cursor.position.column))
        _cursor.position.column = margin().horizontal.clamp(_cursor.position.column + n.as<ColumnOffset>());
    else
        _cursor.position.column = clampedColumn(_cursor.position.column + boxed_cast<ColumnOffset>(n));
    _cursor.wrapPending = false;
}

void Screen::moveCursorBackward(ColumnCount n)
{
    // A port of xterm's CursorBack(), which is what both BS and CUB do.
    //
    // Three things make this more than a subtraction:
    //
    //   - The cursor stops at the *left margin*, not at the screen's edge -- unless it already sits
    //     left of the margin, in which case the margin is not holding it and the edge is its bound.
    //   - Reverse wraparound (DEC mode 45, and 1045 for the unlimited variant) carries the cursor to
    //     the right margin of the line above. Both are inert without DECAWM: a terminal that does not
    //     wrap forward has no wrap to reverse. The plain one only follows a line the text actually
    //     wrapped onto; the extended one follows any line, and comes round at the bottom of the
    //     scrolling region when it walks off the top.
    //   - A cursor in the wrap-pending position is not *past* the right margin -- it still sits on the
    //     last column -- so the first step merely clears that flag rather than moving anywhere.
    auto const autoWrap = _terminal->isModeEnabled(DECMode::AutoWrap);
    auto const reverseWrap = autoWrap && _terminal->isModeEnabled(DECMode::ReverseWraparound);
    auto const reverseWrapExtended = autoWrap && _terminal->isModeEnabled(DECMode::ReverseWraparoundExtended);

    auto const top = margin().vertical.from;
    auto const bottom = margin().vertical.to;
    auto const right = margin().horizontal.to;
    auto const left =
        _cursor.position.column < margin().horizontal.from ? ColumnOffset(0) : margin().horizontal.from;

    auto line = _cursor.position.line;
    auto column = _cursor.position.column;
    auto count = unbox(n);

    // A count of zero moves nowhere -- it only clears the wrap-pending flag.
    if (count > 0)
    {
        if ((reverseWrap || reverseWrapExtended) && _cursor.wrapPending)
            --count;
        else
            --column;
    }

    while (count > 0)
    {
        if (column < left)
        {
            if (reverseWrapExtended)
            {
                // Off the top of the scrolling region, the unlimited form comes round at the bottom.
                if (line == top)
                    line = bottom + LineOffset(1);
            }
            else if (!reverseWrap)
            {
                column = left;
                break;
            }
            else if (!_grid.lineAt(line).wrapped())
            {
                // The plain form only reverses a wrap that actually happened, and the flag for it lives
                // on the *continuation* line -- the one the cursor is leaving. (xterm marks the line
                // that wrapped; Contour marks the line that continues it. Same fact, one line apart.)
                column = left;
                break;
            }

            // There is no line above the first one to wrap onto.
            if (line == LineOffset(0))
            {
                column = left;
                break;
            }

            --line;
            column = right;
        }

        if (--count <= 0)
            break;

        --column;
    }

    _cursor.position.line = clampedLine(line);
    _cursor.position.column = clampedColumn(column);
    _cursor.wrapPending = false;
    updateCursorIterator();
}

void Screen::moveCursorToColumn(ColumnOffset column)
{
    setCurrentColumn(column);
}

void Screen::moveCursorToBeginOfLine()
{
    // A port of xterm's CarriageReturn(). The cursor snaps to the left margin, which is the left edge
    // of the page unless DECLRMM narrowed it. The one exception is a cursor already left of the margin:
    // that is only reachable outside origin mode (absolute addressing may place it there), and since the
    // margin is not holding it, it falls to the screen's left edge instead.
    auto const left = margin().horizontal.from;
    auto const target = (_cursor.originMode || _cursor.position.column >= left) ? left : ColumnOffset(0);
    _cursor.wrapPending = false;
    _cursor.position.column = target;
}

void Screen::moveCursorToLine(LineOffset n)
{
    // The column stays where it is. moveCursorTo() applies origin mode to it, so it takes the logical one.
    moveCursorTo(n, logicalCursorPosition().column);
}

void Screen::moveCursorToNextTab()
{
    // DECSET 41 (MoreFix, xterm's curses hack): when the line has just been filled to the right margin
    // (a wrap is pending) and a TAB arrives, honour the pending wrap first -- moving to the next line --
    // and then tab from its left margin. Without it (the default), the pending wrap waits for the next
    // printable character and the TAB is swallowed at the right margin.
    // @see esctest DECSETTests.test_DECSET_MoreFix.
    if (_terminal->isModeEnabled(DECMode::MoreFix))
        crlfIfWrapPending();

    // A tab stop is a real column (@see Screen::horizontalTabSet), so the cursor is compared as one
    // too: under origin mode its logical column is measured from the left margin. With no stop ahead
    // the cursor goes to the right margin, and it never goes beyond that -- as in xterm, whose
    // TabToNextStop() caps the stop it found at the margin.
    auto const column = realCursorPosition().column;
    auto const rightMost = margin().horizontal.to;
    auto const target = std::min(_terminal->tabs().nextAfter(column).value_or(rightMost), rightMost);

    // HT must NOT overwrite existing cell content — it only moves the cursor.
    if (target > column)
        moveCursorForward(boxed_cast<ColumnCount>(target - column));
}

void Screen::notify(string const& title, string const& content)
{
    _terminal->notify(title, content);
}

void Screen::captureBuffer(LineCount lineCount, CaptureLineMode mode)
{
    // TODO: when capturing lineCount < screenSize.lines, start at the lowest non-empty line.
    auto const relativeStartLine = mode == CaptureLineMode::Logical
                                       ? unbox(_grid.logicalLineFromBottom(lineCount))
                                       : unbox(pageSize().lines - lineCount);
    auto const startLine =
        LineOffset::cast_from(clamp(relativeStartLine, -unbox(historyLineCount()), unbox(pageSize().lines)));

    vtCaptureBufferLog()("Capture buffer: {} lines {}", lineCount, mode);

    size_t constexpr MaxChunkSize = 4096;
    size_t currentChunkSize = 0;
    auto const pushContent = [&](auto const& data) -> void {
        if (data.empty())
            return;
        if (currentChunkSize == 0) // initiate chunk
            reply("\033^{};", CaptureBufferCode);
        else if (currentChunkSize + data.size() >= MaxChunkSize)
        {
            vtCaptureBufferLog()("Transferred chunk of {} bytes.", currentChunkSize);
            reply("\033\\"); // ST
            reply("\033^{};", CaptureBufferCode);
            currentChunkSize = 0;
        }
        reply(data);
        currentChunkSize += data.size();
    };
    LineOffset const bottomLine = boxed_cast<LineOffset>(pageSize().lines - 1);
    vtCaptureBufferLog()("Capturing buffer. top: {}, bottom: {}", relativeStartLine, bottomLine);

    auto head = startLine;
    while (head <= bottomLine)
    {
        auto const last = mode == CaptureLineMode::Logical ? _grid.logicalLineEnd(head, bottomLine) : head;
        auto const text =
            _grid.logicalLineText(head, last, ColumnOffset(0), std::nullopt, CaptureRendition::PlainText);
        if (text.empty())
            vtCaptureBufferLog()("Skipping blank line {}", head);
        else
        {
            // Push content in chunks
            auto remaining = std::string_view(text);
            while (!remaining.empty())
            {
                auto const n = std::min(MaxChunkSize, remaining.size());
                pushContent(remaining.substr(0, n));
                remaining.remove_prefix(n);
            }
            pushContent("\n"sv);
        }
        head = last + 1;
    }

    if (currentChunkSize != 0)
        reply("\033\\"); // ST

    vtCaptureBufferLog()("Capturing buffer finished.");
    replyCaptureBufferEnd();
}

void Screen::replyCaptureBufferEnd()
{
    reply("\033^{};\033\\", CaptureBufferCode);
}

void Screen::cursorForwardTab(TabStopCount count)
{
    for (int i = 0; i < unbox(count); ++i)
        moveCursorToNextTab();
}

void Screen::cursorBackwardTab(TabStopCount count)
{
    if (!count)
        return;

    // The target is a real column -- a tab stop as HTS recorded it, or the page's first column -- so it
    // is placed with setCurrentAbsoluteColumn(). Going through moveCursorToColumn() would
    // add the left margin to it again under origin mode, landing the cursor past the tab stop. The
    // cursor is compared as a real column for the same reason.
    for ([[maybe_unused]] auto const _: core::times(unbox<unsigned>(count)))
    {
        auto const previous = _terminal->tabs().previousBefore(realCursorPosition().column);
        // No earlier tab stop: CBT ignores the left/right margin (xterm), so fall back to the first
        // column, not the left margin.
        setCurrentAbsoluteColumn(previous.value_or(ColumnOffset(0)));
        if (!previous)
            break;
    }
}

void Screen::index()
{
    // Index scrolls only at the bottom margin *and* within the left/right margins; outside that band
    // moveCursorDown() clamps at the bottom margin, so the cursor neither scrolls nor walks past it.
    if (*realCursorPosition().line == *margin().vertical.to && isCursorInsideHorizontalMargins())
        scrollUp(LineCount(1));
    else
        moveCursorDown(LineCount(1));
}

void Screen::reverseIndex()
{
    // Reverse index mirrors index() at the top margin: it reverse-scrolls only within the left/right
    // margins, and outside that band moveCursorUp() clamps at the top margin.
    if (unbox(realCursorPosition().line) == unbox(margin().vertical.from)
        && isCursorInsideHorizontalMargins())
        scrollDown(LineCount(1));
    else
        moveCursorUp(LineCount(1));
}

void Screen::backIndex()
{
    // DECBI, a port of xterm's xtermColIndex(toLeft): sitting on the left margin it scrolls the margined
    // region right by one column -- but only while the cursor also lies within the vertical margins, as
    // xterm's xtermColScroll requires -- and anywhere else it simply moves the cursor back one column
    // (no autowrap). The previous body left the scroll a TODO and, worse, moved the cursor *forward*.
    if (realCursorPosition().column == margin().horizontal.from)
    {
        if (margin().vertical.contains(realCursorPosition().line))
            scrollRight(ColumnCount(1));
    }
    else
        moveCursorBackward(ColumnCount(1));
}

void Screen::forwardIndex()
{
    // DECFI, the mirror image of DECBI (@see backIndex): sitting on the right margin it scrolls the
    // margined region left by one column, but only while the cursor also lies within the vertical margins.
    if (realCursorPosition().column == margin().horizontal.to)
    {
        if (margin().vertical.contains(realCursorPosition().line))
            scrollLeft(ColumnCount(1));
    }
    else
        moveCursorForward(ColumnCount(1));
}

void Screen::setForegroundColor(Color color)
{
    _cursor.graphicsRendition.foregroundColor = color;
}

void Screen::setBackgroundColor(Color color)
{
    _cursor.graphicsRendition.backgroundColor = color;
}

void Screen::setUnderlineColor(Color color)
{
    _cursor.graphicsRendition.underlineColor = color;
}

void Screen::setGraphicsRendition(GraphicsRendition rendition)
{
    if (rendition == GraphicsRendition::Reset)
        _cursor.graphicsRendition = {};
    else
        _cursor.graphicsRendition.flags = CellUtil::makeCellFlags(rendition, _cursor.graphicsRendition.flags);
}

namespace
{
    enum class ModeResponse : uint8_t
    { // TODO: respect response 0, 3, 4.
        NotRecognized = 0,
        Set = 1,
        Reset = 2,
        PermanentlySet = 3,
        PermanentlyReset = 4
    };
} // namespace

void Screen::requestAnsiMode(unsigned int mode)
{
    auto const modeResponse = [&]() -> ModeResponse {
        if (isValidAnsiMode(mode))
            return _terminal->isModeEnabled(static_cast<AnsiMode>(mode)) ? ModeResponse::Set
                                                                         : ModeResponse::Reset;

        // A mode the standard defines and this terminal has hard-wired off is *not* an unrecognized
        // one. @see PermanentlyResetAnsiModes.
        if (isPermanentlyResetAnsiMode(mode))
            return ModeResponse::PermanentlyReset;

        return ModeResponse::NotRecognized;
    }();

    reply("\033[{};{}$y", mode, static_cast<unsigned>(modeResponse));
}

void Screen::requestDECMode(unsigned int mode)
{
    auto const modeResponse = [this, mode]() -> ModeResponse {
        // A mode Contour recognises but hard-wires off answers 4 (PermanentlyReset), not 2 (Reset):
        // the distinction tells the host the mode can never be turned on here. @see
        // PermanentlyResetDECModes.
        if (isPermanentlyResetDECMode(mode))
            return ModeResponse::PermanentlyReset;
        auto const modeEnum = fromDECModeNum(mode);
        if (modeEnum.has_value())
        {
            // A mode above the terminal's operating level is not recognised here (DECNCSM only at
            // VT500 / level 5), matching how DECSCL gates level-specific features.
            if (conformanceLevelOf(_terminal->operatingLevel()) < minimumConformanceLevel(modeEnum.value()))
                return ModeResponse::NotRecognized;
            return _terminal->isModeEnabled(modeEnum.value()) ? ModeResponse::Set : ModeResponse::Reset;
        }
        return ModeResponse::NotRecognized;
    }();

    reply("\033[?{};{}$y", mode, static_cast<unsigned>(modeResponse));
}

void Screen::screenAlignmentPattern()
{
    // sets the margins to the extremes of the page
    margin().vertical.from = LineOffset(0);
    margin().vertical.to = boxed_cast<LineOffset>(pageSize().lines) - LineOffset(1);
    margin().horizontal.from = ColumnOffset(0);
    margin().horizontal.to = boxed_cast<ColumnOffset>(pageSize().columns) - ColumnOffset(1);

    // and moves the cursor to the home position
    moveCursorTo({}, {});

    // Fills the complete screen area with a test pattern.
    //
    // Indexed line by line rather than over a contiguous span: the grid's line storage is a ring, so
    // once lines have scrolled into history the page wraps its physical end and a span would run off
    // the buffer.
    for (auto const line: std::views::iota(0, *pageSize().lines))
    {
        auto& row = eraseRowInPlace(LineOffset(line), _grid.defaultLineFlags(), GraphicsAttributes {});
        row.fill(ColumnOffset(0), GraphicsAttributes {}, std::string(unbox<size_t>(row.size()), 'E'));
    }
}

void Screen::applicationKeypadMode(bool enable)
{
    _terminal->setApplicationkeypadMode(enable);
}

namespace
{
    /// An SCS sequence's target: the G-set, the size of the sets it holds, and the Dscs.
    struct ScsRequest
    {
        CharsetTable table;
        SoftCharsetSize size;
        std::string designator;
    };

    /// The G-set an SCS first intermediate selects, and its size:
    ///   94-charset designators:  ( = G0, ) = G1, * = G2, + = G3
    ///   96-charset designators:        - = G1, . = G2, / = G3   (G0 cannot hold a 96-charset)
    struct ScsGSet
    {
        CharsetTable table;
        SoftCharsetSize size;
    };

    constexpr std::optional<ScsGSet> scsGSetOf(char intermediate) noexcept
    {
        switch (intermediate)
        {
            case '(': return ScsGSet { CharsetTable::G0, SoftCharsetSize::Size94 };
            case ')': return ScsGSet { CharsetTable::G1, SoftCharsetSize::Size94 };
            case '*': return ScsGSet { CharsetTable::G2, SoftCharsetSize::Size94 };
            case '+': return ScsGSet { CharsetTable::G3, SoftCharsetSize::Size94 };
            case '-': return ScsGSet { CharsetTable::G1, SoftCharsetSize::Size96 };
            case '.': return ScsGSet { CharsetTable::G2, SoftCharsetSize::Size96 };
            case '/': return ScsGSet { CharsetTable::G3, SoftCharsetSize::Size96 };
            default: return std::nullopt;
        }
    }

    /// Decodes an ESC sequence as SCS.
    /// @return The request, or nullopt when the sequence names no G-set.
    std::optional<ScsRequest> decodeSCS(Sequence const& seq)
    {
        auto const& intermediates = seq.intermediateCharacters();
        if (intermediates.empty())
            return std::nullopt;
        auto const gSet = scsGSetOf(intermediates[0]);
        if (!gSet)
            return std::nullopt;

        // The designator is the remaining intermediates plus the final character: one byte for a standard
        // set, an intermediate and a final for a DRCS one.
        auto designator = std::ranges::to<std::string>(intermediates | std::views::drop(1));
        designator += seq.finalChar();
        return ScsRequest { .table = gSet->table, .size = gSet->size, .designator = std::move(designator) };
    }
} // namespace

bool Screen::tryDesignateSoftFont(Sequence const& seq)
{
    // Every ESC sequence asks first, and a terminal with no soft font (nearly all) has nothing to name.
    if (!_terminal->softFonts().hasFonts())
        return false;
    auto const request = decodeSCS(seq);
    if (!request)
        return false;
    // The SCS names the set's size (DEC STD 070: ESC ( ) * + take a 94-character set, ESC - . / a
    // 96-character one, and the same Dscs may name one of each), so a font of that size wins. Like Windows
    // Terminal, a font of the other size is taken when it is the only one under that Dscs: software
    // designates DRCS sets through either SCS, and refusing it would leave the font unreachable.
    auto const& fonts = _terminal->softFonts();
    auto const fontNumber = fonts.fontForDesignator(request->designator, request->size).or_else([&] {
        return fonts.fontForDesignator(request->designator);
    });
    if (!fontNumber)
        return false;
    _cursor.charsets.selectDRCS(request->table, *fontNumber);
    return true;
}

bool Screen::tryHandleSCS(Sequence const& seq)
{
    auto const request = decodeSCS(seq);
    if (!request)
        return false;
    auto const& designator = request->designator;

    // `<` designates the User-Preferred Supplemental Set (xterm's nrc_DEC_UPSS). It is unlike every
    // other designator in naming no fixed set: it resolves to whatever DECAUPSS last assigned.
    //
    // This is also the one sanctioned way for G0 to hold a 96-character set. DEC STD 070 tells
    // applications not to assume they may designate a 96-charset into G0, "but that it is possible to
    // do this using UPSS" (quoted in xterm's misc.c, above decode_upss) -- so the slot's own syntax
    // does not decide the size here; the resolved set's does.
    //
    // A VT320-era designator, so a terminal operating below that level does not recognise it and the
    // designation is ignored -- silently, exactly as an unknown designator is below.
    if (designator == "<")
    {
        if (conformanceLevelOf(_terminal->operatingLevel()) >= conformanceLevelOf(VTType::VT320))
            _cursor.charsets.selectUserPreferred(request->table, _terminal->userPreferredSupplementalSet());
        return true;
    }

    // Try to map the designator to a standard charset first
    auto const standardCharset = [&]() -> std::optional<CharsetId> {
        if (designator.size() != 1)
            return std::nullopt;
        if (request->size == SoftCharsetSize::Size96)
        {
            // 96-character sets (invoked into GR). Only ISO Latin-1 supplemental ('A') is defined here.
            switch (designator[0])
            {
                case 'A': return CharsetId::ISOLatin1Supplemental;
                default: return std::nullopt;
            }
        }
        switch (designator[0])
        {
            case '0': return CharsetId::Special;
            case 'A': return CharsetId::British;
            case 'B': return CharsetId::USASCII;
            case 'C': return CharsetId::Finnish;
            case '4': return CharsetId::Dutch;
            case 'E': return CharsetId::NorwegianDanish;
            case 'R': return CharsetId::French;
            case 'Q': return CharsetId::FrenchCanadian;
            case 'K': return CharsetId::German;
            case 'Z': return CharsetId::Spanish;
            case 'H': return CharsetId::Swedish;
            case '=': return CharsetId::Swiss;
            case '>': return CharsetId::Technical;
            default: return std::nullopt;
        }
    }();

    if (standardCharset)
    {
        if (request->size == SoftCharsetSize::Size96)
            _cursor.charsets.select96(request->table, *standardCharset);
        else
            designateCharset(request->table, *standardCharset);
        return true;
    }

    // Accept any other unrecognized designator silently (unknown DRCS or future extension).
    return true;
}

void Screen::designateCharset(CharsetTable table, CharsetId charset)
{
    // TODO: unit test SCS and see if they also behave well with reset/softreset
    // Also, is the cursor shared between the two buffers?
    _cursor.charsets.select(table, charset);
}

void Screen::singleShiftSelect(CharsetTable table)
{
    // TODO: unit test SS2, SS3
    _cursor.charsets.singleShift(table);
}

void Screen::logImageDroppedForUnknownCellSize(std::string_view kind, ImageSize pixelSize)
{
    if (std::exchange(_cellSizeDropLog, CellSizeDropLog::Logged) == CellSizeDropLog::Logged)
        return;
    errorLog()(
        "Dropping a {} image of {}: the cell size in pixels is not known (logged once).", kind, pixelSize);
}

std::optional<Screen::SixelSurface> Screen::sixelSurface() const
{
    auto const cellSize = _terminal->cellPixelSize();
    if (cellSize.area() == 0)
        return std::nullopt;

    // With sixel scrolling disabled, the active position begins at the upper left corner of the graphics page
    // (VT340 manual, vol. 2, §14.4.2); enabled, at that of the text cursor (§14.4.1). The manual knows the
    // bottom margin of the graphics page only, and does not say what the text margins (DECSTBM, DECSLRM) mean
    // to an image. On a VT340 the DECSTBM margins bound it, and one that starts below them is not drawn
    // (https://github.com/hackerb9/vt340test/blob/main/j4james/margin_clipping.sh). Here the
    // DECSLRM margins do the same.
    auto const scrolls =
        _terminal->isModeEnabled(DECMode::NoSixelScrolling) ? SixelScrolls::No : SixelScrolls::Yes;
    auto const page = Margin {
        .vertical = { .from = LineOffset(0), .to = boxed_cast<LineOffset>(pageSize().lines) - 1 },
        .horizontal = { .from = ColumnOffset(0), .to = boxed_cast<ColumnOffset>(pageSize().columns) - 1 },
    };
    auto const bounds = scrolls == SixelScrolls::Yes ? margin() : page;
    auto const origin = scrolls == SixelScrolls::Yes ? realCursorPosition() : CellLocation {};
    if (!bounds.horizontal.contains(origin.column) || origin.line > bounds.vertical.to)
        return std::nullopt;

    return SixelSurface { .scrolls = scrolls,
                          .bounds = bounds,
                          .origin = origin,
                          .lines = boxed_cast<LineCount>(bounds.vertical.to - origin.line) + 1,
                          .columns = boxed_cast<ColumnCount>(bounds.horizontal.to - origin.column) + 1,
                          .cellSize = cellSize };
}

ImageSize Screen::SixelSurface::pixels() const noexcept
{
    return cellSize * PageSize { .lines = lines, .columns = columns };
}

void Screen::sixelImage(SixelImageBuilder& builder)
{
    if (_terminal->cellPixelSize().area() == 0)
    {
        // Dropped while the cell size is not known, and the log says so.
        logImageDroppedForUnknownCellSize("sixel", builder.size());
        return;
    }
    if (auto const surface = sixelSurface())
        placeSixel(
            *surface,
            builder.takeAll(builder.background(surface->pixels(), surface->cellSize.height, surface->scrolls),
                            surface->cellSize));
}

void Screen::sixelImageFull(SixelImageBuilder& builder)
{
    // Without scrolling, "the terminal ignores any commands that attempt to advance the active position below
    // the bottom margin" (VT340 manual, vol. 2, §14.4.2).
    auto const surface = sixelSurface();
    if (!surface || surface->scrolls == SixelScrolls::No)
        return;
    auto piece = builder.takeRows(
        builder.background(surface->pixels(), surface->cellSize.height, surface->scrolls), surface->cellSize);
    if (!piece)
        return;
    // The cursor ends up on the row the new band starts on, which is the first row of what is left, so the
    // next piece goes on from there.
    placeSixel(*surface, std::move(*piece));
    // What is on the grid already must not be drawn again by a replay of the string.
    _terminal->abandonInFlightTail();
}

namespace
{
    /// The pixels an earlier image shows in a cell, if a sixel drawn over it keeps them: those of an image
    /// that, like a sixel, belongs to the cell. A kitty placement can be deleted or animated and a ReGIS
    /// picture redrawn, so neither may be baked into another image.
    [[nodiscard]] std::optional<Image::Data> pixelsToKeep(std::shared_ptr<ImageFragment> const& fragment,
                                                          ImageSize cellSize)
    {
        if (!fragment)
            return std::nullopt;
        auto const& raster = fragment->rasterizedImage();
        if (raster.layer() != ImageLayer::Replace || raster.origin() != ImageOrigin::Cursor
            || raster.image().format() != ImageFormat::RGBA)
            return std::nullopt;
        return raster.fragment(fragment->offset(), cellSize);
    }

    /// @return where the cell at @p line and @p column is in a list of @p cells, line by line.
    [[nodiscard]] size_t cellIndex(GridSize cells, LineOffset line, ColumnOffset column) noexcept
    {
        return (unbox<size_t>(line) * unbox<size_t>(cells.columns)) + unbox<size_t>(column);
    }

    auto constexpr OneCell = GridSize { .lines = LineCount(1), .columns = ColumnCount(1) };

    /// Whether erasing any cell on this line for a sixel with @p hyperlink would leave it unchanged.
    [[nodiscard]] bool isSixelErasedLine(Line const& line, HyperlinkId hyperlink) noexcept
    {
        if (line.isBlank())
            return hyperlink == HyperlinkId {} && line.isBlankWithFillAttrs(GraphicsAttributes {});
        if (hyperlink == HyperlinkId {})
            return false;

        auto const& cells = line.storage();
        if (cells.imageFragments || cells.softGlyphs)
            return false;
        return std::ranges::all_of(cells.hyperlinks, [hyperlink](auto id) { return id == hyperlink; })
               && std::ranges::all_of(cells.codepoints, [](auto codepoint) { return codepoint == 0; })
               && std::ranges::all_of(cells.sgr,
                                      [](auto const& attrs) { return attrs == GraphicsAttributes {}; })
               && std::ranges::all_of(cells.widths, [](auto width) { return width == 1; })
               && std::ranges::all_of(cells.scales, [](auto scale) { return scale == 1; })
               && std::ranges::all_of(cells.textScaleExtras, [](auto extra) { return extra == 0; })
               && std::ranges::all_of(cells.clusterSize, [](auto size) { return size == 0; });
    }
} // namespace

struct Screen::SixelDrawing
{
    SixelSurface surface;
    SixelBackground background;
    GridSize cells;                           ///< The cells that have pixels of the piece.
    std::vector<CellOpacity> opacity;         ///< How much of each of them the piece paints.
    shared_ptr<RasterizedImage const> raster; ///< Those pixels, if there are any.

    /// @return how much of a cell the piece paints, given by its line and column in the piece.
    [[nodiscard]] CellOpacity opacityAt(LineOffset line, ColumnOffset column) const noexcept;
};

shared_ptr<RasterizedImage const> Screen::rasterizeSixel(ImageSize size,
                                                         Image::Data&& data,
                                                         GridSize span,
                                                         ImageSize cellSize)
{
    // The pixels are whole cells, so stretching them to their cells draws each cell's pixels into that cell:
    // unscaled, unless the cell has changed size since or is drawn at another, and never enlarged to fill a
    // partly covered cell.
    return make_shared<RasterizedImage const>(uploadImage(ImageFormat::RGBA, size, std::move(data)),
                                              ImageAlignment::TopStart,
                                              ImageResize::StretchToFill,
                                              RGBAColor { 0, 0, 0, 0 },
                                              span,
                                              cellSize);
}

std::vector<CellOpacity> Screen::keepImagesBelow(SixelSurface const& surface, SixelPiece& piece)
{
    // "Pixel positions specified as 0 remain at their current color" (VT340 manual, vol. 2, §14.2.1): where
    // the image is transparent, what an earlier one shows stays. A cell it paints nothing in is left alone,
    // one it paints in part takes the earlier image's pixels over. Only lines on the page can have any: what
    // scrolls in is blank.
    auto const cells = piece.cells(surface.cellSize);
    auto result = std::vector<CellOpacity>(unbox<size_t>(cells.lines) * unbox<size_t>(cells.columns));
    for (auto const line: core::views::iotaAs<LineOffset>(*cells.lines))
        for (auto const column: core::views::iotaAs<ColumnOffset>(*cells.columns))
        {
            auto const pixels = piece.cell(line, column, surface.cellSize);
            auto const opacity = pixels.opacity();
            result[cellIndex(cells, line, column)] = opacity;

            auto const isOnPage = line < boxed_cast<LineOffset>(surface.lines)
                                  && column < boxed_cast<ColumnOffset>(surface.columns);
            if (opacity != CellOpacity::Partial || !isOnPage)
                continue;
            auto const fragment =
                at(surface.origin.line + line, surface.origin.column + column).imageFragment();
            if (auto const below = pixelsToKeep(fragment, surface.cellSize))
                pixels.underlay(*below,
                                piece.background.within(
                                    unbox<unsigned>(column), unbox<unsigned>(line), surface.cellSize));
        }
    return result;
}

void Screen::eraseForSixel(CellLocation position,
                           SixelBackground const& part,
                           CellOpacity opacity,
                           ImageSize cellSize)
{
    auto cell = at(position);
    if (part.coversCell(cellSize))
    {
        // Only this cell's image goes: a wide or tall character may reach to where there is no background.
        eraseTextAt(position);
        cell.clearImageFragment();
        if (_cursor.hyperlink != HyperlinkId {})
            cell.setHyperlink(_cursor.hyperlink);
        return;
    }
    // Of a cell covered in part there is no text to erase a part of, only pixels of an earlier image. What is
    // not covered stays, but text the earlier image hid must not come to light.
    auto below = pixelsToKeep(cell.imageFragment(), cellSize);
    if (!below)
        return;
    auto const pixelsOf = [&](Image::Data& data) {
        return SixelCellPixels { data, OneCell.columns, LineOffset(0), ColumnOffset(0), cellSize };
    };
    if (pixelsOf(*below).opacity() == CellOpacity::Opaque)
        eraseTextAt(position);
    // keepImagesBelow() has put what stays into the image already, if that paints the cell.
    if (opacity != CellOpacity::Transparent)
        return;
    auto pixels = Image::Data(below->size());
    pixelsOf(pixels).underlay(*below, part);
    cell.setImageFragment(rasterizeSixel(cellSize, std::move(pixels), OneCell, cellSize), {});
}

CellOpacity Screen::SixelDrawing::opacityAt(LineOffset line, ColumnOffset column) const noexcept
{
    return line < boxed_cast<LineOffset>(cells.lines) && column < boxed_cast<ColumnOffset>(cells.columns)
               ? opacity[cellIndex(cells, line, column)]
               : CellOpacity::Transparent;
}

void Screen::eraseSixelLine(SixelDrawing const& drawing, LineOffset imageLine, LineOffset line)
{
    // The background is the cell's own, so whatever is behind the page shows there and a changed palette
    // applies: covering a cell is erasing it. Behind opaque pixels that would not be seen.
    auto const& existing = std::as_const(_grid).lineAt(line);
    auto const defaultBlank = existing.isBlankWithFillAttrs(GraphicsAttributes {});
    if (existing.isBlank() && (defaultBlank || !drawing.raster))
    {
        // Only wholly covered cells change their rendition or receive the link. Partial cells have no image
        // or text to erase. Drawn pixels get their link in drawSixelLine(). A non-default blank line is only
        // handled here when there are no pixels, so opaque pixels still leave the rendition below intact.
        if (defaultBlank && _cursor.hyperlink == HyperlinkId {})
            return;
        auto const cellSize = drawing.surface.cellSize;
        auto const part = drawing.background.within(0, unbox<unsigned>(imageLine), cellSize);
        if (part.coversCell(cellSize))
        {
            auto const count = std::min(unbox<unsigned>(drawing.surface.columns),
                                        drawing.background.width / unbox<unsigned>(cellSize.width));
            auto& cells = _grid.changingLineAt(line).materializedStorage();
            auto const first = unbox<size_t>(drawing.surface.origin.column);
            if (!defaultBlank)
                std::ranges::fill(std::span { cells.sgr }.subspan(first, count), GraphicsAttributes {});
            std::ranges::fill(std::span { cells.hyperlinks }.subspan(first, count), _cursor.hyperlink);
            degradeShape(cells, LineShape::Mixed);
            notePlaceholderRowChanged(line);
        }
        return;
    }
    // Empty bands may revisit the same lines repeatedly. Leave an already-erased line alone, including one
    // whose cells have already received this image's hyperlink.
    if (isSixelErasedLine(existing, _cursor.hyperlink))
        return;

    for (auto const column: core::views::iotaAs<ColumnOffset>(*drawing.surface.columns))
    {
        auto const cellSize = drawing.surface.cellSize;
        auto const part =
            drawing.background.within(unbox<unsigned>(column), unbox<unsigned>(imageLine), cellSize);
        if (part.empty())
            break; // nor does it cover what is right of here
        if (auto const opacity = drawing.opacityAt(imageLine, column); opacity != CellOpacity::Opaque)
            eraseForSixel(
                { .line = line, .column = drawing.surface.origin.column + column }, part, opacity, cellSize);
    }
    notePlaceholderRowChanged(line);
}

void Screen::drawSixelLine(SixelDrawing const& drawing, LineOffset imageLine, LineOffset line)
{
    for (auto const column:
         core::views::iotaAs<ColumnOffset>(std::min(*drawing.surface.columns, *drawing.cells.columns)))
    {
        if (drawing.opacityAt(imageLine, column) == CellOpacity::Transparent)
            continue;
        auto cell = at(line, drawing.surface.origin.column + column);
        cell.setImageFragment(drawing.raster, { .line = imageLine, .column = column });
        // A cell's own hyperlink stays: an image is drawn over the text, it does not replace it.
        if (_cursor.hyperlink != HyperlinkId {})
            cell.setHyperlink(_cursor.hyperlink);
    }
}

void Screen::placeSixel(SixelSurface const& surface, SixelPiece piece)
{
    auto const cellHeight = unbox<unsigned>(surface.cellSize.height);
    auto drawing = SixelDrawing { .surface = surface,
                                  .background = piece.background,
                                  .cells = piece.cells(surface.cellSize),
                                  .opacity = keepImagesBelow(surface, piece),
                                  .raster = nullptr };
    if (!piece.data.empty())
        drawing.raster = rasterizeSixel(piece.size, std::move(piece.data), drawing.cells, surface.cellSize);

    for (auto const line: core::views::iotaAs<LineOffset>(*surface.lines))
    {
        eraseSixelLine(drawing, line, surface.origin.line + line);
        drawSixelLine(drawing, line, surface.origin.line + line);
    }

    // With sixel scrolling disabled "the text cursor does not change" (VT340 manual, vol. 2, §14.4.2).
    if (surface.scrolls == SixelScrolls::No)
        return;

    auto const bottom = surface.bounds.vertical.to;
    auto const linesToScroll =
        sixelLinesToScroll({ .available = unbox<uint64_t>(surface.lines) * cellHeight,
                             .height = unbox<uint64_t>(surface.bounds.vertical.length()) * cellHeight,
                             .cellHeight = cellHeight },
                           piece.lastBandTop,
                           piece.bandHeight);

    // Line by line, so that what leaves the page reaches the scrollback with its part of the image.
    if (linesToScroll > LineCount(0))
        placeCursor({ .line = bottom, .column = surface.origin.column });
    for (auto const scrolled: core::views::iotaAs<LineOffset>(*linesToScroll))
    {
        linefeed(surface.origin.column);
        eraseSixelLine(drawing, boxed_cast<LineOffset>(surface.lines) + scrolled, bottom);
        drawSixelLine(drawing, boxed_cast<LineOffset>(surface.lines) + scrolled, bottom);
    }

    // With sixel scrolling enabled, leaving sixel mode sets "the text cursor ... to the current sixel
    // cursor position" (VT340 manual, vol. 2, §14.4.1,
    // https://vt100.net/docs/vt3xx-gp/chapter14.html#S14.4.1). The sixel cursor sits at the top of the
    // last band, so the cursor goes to the row where that band begins, in the image's first column (the
    // manual names no column). Windows Terminal does the same.
    //
    // A band can begin a row above the image's bottom edge: with 20-pixel cells, a 21-pixel image covers
    // two rows, but its last band begins at pixel 18, in the first. The cursor then ends a row higher,
    // as measured on a real VT340 (https://github.com/hackerb9/vt340test/blob/main/glitches.md).
    auto const bandLine = LineOffset::cast_from(piece.lastBandTop / cellHeight);
    auto const imageTop = surface.origin.line - boxed_cast<LineOffset>(linesToScroll);
    placeCursor(
        { .line = std::clamp(imageTop + bandLine, LineOffset(0), bottom), .column = surface.origin.column });
}

void Screen::placeCursor(CellLocation position)
{
    _cursor.wrapPending = false;
    _cursor.position = clampToScreen(position);
    updateCursorIterator();
}

shared_ptr<Image const> Screen::uploadImage(ImageFormat format, ImageSize imageSize, Image::Data&& pixmap)
{
    return _terminal->imagePool().create(format, imageSize, std::move(pixmap));
}

void Screen::renderImage(shared_ptr<Image const> image,
                         CellLocation topLeft,
                         GridSize gridSize,
                         PixelCoordinate imageOffset,
                         ImageSize imageSize,
                         ImageAlignment alignmentPolicy,
                         ImageResize resizePolicy,
                         bool autoScroll,
                         ImageCursorPolicy cursorPolicy,
                         ImageLayer layer,
                         KittyPlacementId kittyPlacementId)
{
    // Floor both extents at the one point every image protocol funnels through, so that no caller can
    // express a size that cannot be walked. @see clampToPage, which explains how a wire-supplied
    // count becomes negative -- and which bounds the same values from ABOVE at each protocol's own
    // handler, where the page-sized ceiling belongs (a sixel legitimately asks for more rows than the
    // page has and scrolls for them).
    gridSize.lines = std::max(gridSize.lines, LineCount(0));
    gridSize.columns = std::max(gridSize.columns, ColumnCount(0));

    // An image that scrolls does so at the bottom margin, as text would, unless it starts below it. @p
    // topLeft is a place on the page, whatever the origin mode, and so is everything worked out from it.
    auto const bottom = autoScroll && topLeft.line <= margin().vertical.to
                            ? margin().vertical.to
                            : boxed_cast<LineOffset>(pageSize().lines) - 1;
    auto const linesAvailable = boxed_cast<LineCount>(bottom - topLeft.line) + 1;
    // Keep the full raster size, but bound Kitty's scroll work to a page even when its height is implicit.
    auto const placementLines = cursorPolicy == ImageCursorPolicy::AdvancePastImage
                                    ? std::min(gridSize.lines, pageSize().lines)
                                    : gridSize.lines;
    auto const linesToBeRendered = std::min(placementLines, linesAvailable);
    auto const scrollRemainingLines = autoScroll && linesToBeRendered != placementLines;
    auto const columnsAvailable = pageSize().columns - topLeft.column;
    auto const columnsToBeRendered = ColumnCount(std::min(columnsAvailable, gridSize.columns));
    // A scrolling Kitty placement must not leave fragments outside the columns that scroll with it.
    auto const columnsToDraw =
        scrollRemainingLines && cursorPolicy == ImageCursorPolicy::AdvancePastImage
                && _terminal->isModeEnabled(DECMode::LeftRightMargin) && topLeft.line <= margin().vertical.to
                && isCursorInsideHorizontalMargins()
            ? std::min(columnsToBeRendered,
                       boxed_cast<ColumnCount>(margin().horizontal.to - topLeft.column + 1))
            : columnsToBeRendered;
    // What the image leaves free of its cells is painted in the background it was placed with. The default
    // background is left to the cells instead: a background image or a translucent window shows through
    // there, where an opaque fill would stand out as a border along the image.
    auto const background = _cursor.graphicsRendition.backgroundColor;
    auto const gapColor =
        isDefaultColor(background)
            ? RGBAColor { 0, 0, 0, 0 }
            : RGBAColor { vtbackend::apply(
                  _terminal->colorPalette(), background, ColorTarget::Background, ColorMode::Normal) };

    auto const rasterizedImage = make_shared<RasterizedImage>(std::move(image),
                                                              alignmentPolicy,
                                                              resizePolicy,
                                                              gapColor,
                                                              gridSize,
                                                              _terminal->cellPixelSize(),
                                                              layer,
                                                              imageOffset,
                                                              imageSize,
                                                              kittyPlacementId);

    // Both extents have to be positive before the grid is walked: the iterator's makeOffset() divides
    // by the column count, which a cursor sitting in the pending-wrap column reduces to zero.
    if (unbox(linesToBeRendered) > 0 && unbox(columnsToDraw) > 0)
    {
        for (GridSize::Offset const gridOffset:
             GridSize { .lines = linesToBeRendered, .columns = columnsToDraw })
        {
            auto cell = at(topLeft + gridOffset);
            cell.setImageFragment(rasterizedImage,
                                  CellLocation { .line = gridOffset.line, .column = gridOffset.column });
            cell.setHyperlink(_cursor.hyperlink);
        };
        switch (cursorPolicy)
        {
            case ImageCursorPolicy::Stay: break;
            case ImageCursorPolicy::BelowImage:
                placeCursor({ .line = topLeft.line + boxed_cast<LineOffset>(linesToBeRendered),
                              .column = topLeft.column });
                break;
            case ImageCursorPolicy::AdvancePastImage:
                if (!scrollRemainingLines)
                    advanceCursorPastImage(
                        topLeft, GridSize { .lines = linesToBeRendered, .columns = columnsToBeRendered });
                break;
        }
    }

    // If there are lines remaining (image didn't fit on screen) and autoScroll is enabled,
    // scroll content up and render the remaining lines.
    if (scrollRemainingLines)
    {
        auto const remainingLineCount = placementLines - linesToBeRendered;
        auto scrolledLineCount = LineCount(0);
        // Where line feeds scroll, rather than only move the cursor.
        placeCursor({ .line = bottom, .column = topLeft.column });
        for (auto const lineOffset: core::times(*remainingLineCount))
        {
            if (lineFeedTarget() != LineFeedTarget::ScrollsIn)
                break;
            if (cursorPolicy == ImageCursorPolicy::AdvancePastImage)
                index();
            else
                linefeed(topLeft.column);
            ++scrolledLineCount;
            for (auto const columnOffset: core::views::iotaAs<ColumnOffset>(*columnsToDraw))
            {
                auto const fragOffset =
                    CellLocation { .line = boxed_cast<LineOffset>(linesToBeRendered) + lineOffset,
                                   .column = columnOffset };
                auto cell = at(bottom, topLeft.column + columnOffset);
                cell.setImageFragment(rasterizedImage, fragOffset);
                cell.setHyperlink(_cursor.hyperlink);
            };
        }
        if (cursorPolicy == ImageCursorPolicy::BelowImage)
            linefeed(topLeft.column);
        else if (cursorPolicy == ImageCursorPolicy::AdvancePastImage && unbox(columnsToBeRendered) > 0)
        {
            // Resolve the wrap edge at the original position, then walk to the last image row.
            placeCursor(topLeft);
            advanceCursorPastImage(topLeft,
                                   GridSize { .lines = boxed_cast<LineCount>(bottom - topLeft.line) + 1,
                                              .columns = columnsToBeRendered });
        }
        else
            // It stays on the text it was on, as long as that is on the page.
            placeCursor(
                { .line = std::max(topLeft.line - boxed_cast<LineOffset>(scrolledLineCount), LineOffset(0)),
                  .column = topLeft.column });
    }

    // Move ANSI text cursor to the correct column after image placement.
    if (cursorPolicy == ImageCursorPolicy::BelowImage)
        placeCursor({ .line = _cursor.position.line, .column = topLeft.column });
}

namespace
{
    /// Where a cursor advanced past an image lands relative to the edge text wraps at.
    enum class ImageEdge : uint8_t
    {
        Inside, ///< Left of the edge: immediately right of the image.
        Wrap,   ///< At or past it, DECAWM set: the next line's first column.
        Clamp,  ///< At or past it, DECAWM reset: the edge column itself.
    };
} // namespace

void Screen::advanceCursorPastImage(CellLocation topLeft, GridSize rendered)
{
    // kitty's graphics.c: `c->x += effective_num_cols; c->y += effective_num_rows - 1`, after which its
    // screen.c wraps a cursor at or past the right edge to column 0 of the next line and scrolls if that
    // left the bottom margin. Index rather than an absolute move, so the scroll region is honoured the
    // way kitty and ghostty honour it. The rows are the rendered ones, never more than the page holds, so
    // the walk is bounded and never scrolls away rows the image could not draw.
    //
    // The edge is the one text wraps at -- the right margin inside a DECLRMM band, else the last page
    // column -- and the wrap lands where a text wrap does, on the band's left margin. Both are asked
    // here, where the cursor still sits on the image's top-left cell.
    auto const lastColumn = lastWritableColumn();
    auto const firstColumn = _terminal->isModeEnabled(DECMode::LeftRightMargin) && isCursorInsideMargins()
                                 ? margin().horizontal.from
                                 : ColumnOffset(0);
    auto const targetColumn = topLeft.column + boxed_cast<ColumnOffset>(rendered.columns);
    auto const edge = [&]() -> ImageEdge {
        if (targetColumn <= lastColumn)
            return ImageEdge::Inside;
        return _terminal->isModeEnabled(DECMode::AutoWrap) ? ImageEdge::Wrap : ImageEdge::Clamp;
    }();

    auto const rowsToMove = unbox(rendered.lines) - 1 + (edge == ImageEdge::Wrap ? 1 : 0);
    for ([[maybe_unused]] auto const _: core::times(rowsToMove))
        index();

    switch (edge)
    {
        case ImageEdge::Inside: _cursor.position.column = targetColumn; break;
        case ImageEdge::Wrap: _cursor.position.column = firstColumn; break;
        case ImageEdge::Clamp: _cursor.position.column = lastColumn; break;
    }
    _cursor.wrapPending = false;
    updateCursorIterator();
}

namespace
{
    /// Resolves @p color to the concrete color a query must be answered with.
    ///
    /// A dynamic color need not name a color of its own: it may be configured to follow the cell's own
    /// foreground or background instead, which is how a selection inverts rather than tints. A query
    /// still has to be answered with one concrete color, so resolve those to the page's default
    /// foreground and background -- the colors the overwhelming majority of cells carry.
    [[nodiscard]] RGBColor resolveCellColor(CellRGBColor const& color, ColorPalette const& palette) noexcept
    {
        if (holds_alternative<CellForegroundColor>(color))
            return palette.defaultForeground;
        if (holds_alternative<CellBackgroundColor>(color))
            return palette.defaultBackground;
        return get<RGBColor>(color);
    }

    /// Applies a decoded XTMODKEYS/XTRMMODKEYS request to @p terminal.
    /// @param terminal The terminal whose input encoding the request configures.
    /// @param request What the request decoded to (@see modifyKeysRequest).
    /// @return Ok for a resource xterm defines, Unsupported for a number it does not.
    [[nodiscard]] ApplyResult applyModifyKeys(Terminal& terminal, ModifyKeysRequest const& request)
    {
        switch (request.action)
        {
            case ModifyKeysAction::SetOtherKeys:
                terminal.setModifyOtherKeys(request.otherKeysValue);
                return ApplyResult::Ok;
            case ModifyKeysAction::Ignore: return ApplyResult::Ok;
            // Unsupported rather than Invalid: the sequence parsed fine, the resource
            // it names is simply not one this terminal knows -- and xterm may define
            // another tomorrow.
            case ModifyKeysAction::Unknown: return ApplyResult::Unsupported;
        }
        core::unreachable();
    }
} // namespace

void Screen::requestDynamicColor(DynamicColorName name)
{
    auto const& palette = _terminal->colorPalette();

    auto const color = [&]() -> RGBColor {
        switch (name)
        {
            case DynamicColorName::DefaultForegroundColor: return palette.defaultForeground;
            case DynamicColorName::DefaultBackgroundColor: return palette.defaultBackground;
            case DynamicColorName::TextCursorColor: return resolveCellColor(palette.cursor.color, palette);
            case DynamicColorName::MouseForegroundColor: return palette.mouseForeground;
            case DynamicColorName::MouseBackgroundColor: return palette.mouseBackground;
            case DynamicColorName::HighlightForegroundColor:
                return resolveCellColor(palette.selection.foreground, palette);
            case DynamicColorName::HighlightBackgroundColor:
                return resolveCellColor(palette.selection.background, palette);
        }
        core::unreachable();
    }();

    // Every query is answered. Falling silent -- as the highlight colors used to, whenever they were
    // following the cell's own color rather than naming one -- leaves the application reading some
    // later sequence's reply in place of the one it is waiting for.
    reply("\033]{};{}\033\\", setDynamicColorCommand(name), colorSpecification(color));
}

void Screen::requestPixelSize(RequestPixelSize area)
{
    switch (area)
    {
        case RequestPixelSize::WindowArea: [[fallthrough]]; // Contour draws no chrome of its own.
        case RequestPixelSize::TextArea:
            reply("\033[4;{};{}t", _terminal->pixelSize().height, _terminal->pixelSize().width);
            break;
        case RequestPixelSize::ScreenArea:
            reply("\033[5;{};{}t", _terminal->screenPixelSize().height, _terminal->screenPixelSize().width);
            break;
        case RequestPixelSize::CellArea:
            reply("\033[6;{};{}t", _terminal->cellPixelSize().height, _terminal->cellPixelSize().width);
            break;
    }
}

void Screen::requestCharacterSize(RequestPixelSize area)
{
    switch (area)
    {
        case RequestPixelSize::WindowArea: [[fallthrough]]; // Contour draws no chrome of its own.
        case RequestPixelSize::TextArea: reply("\033[8;{};{}t", pageSize().lines, pageSize().columns); break;
        case RequestPixelSize::ScreenArea: {
            // `CSI 19 t` asks how large the *screen* is, in characters -- how big the window could grow,
            // not how big it currently is. Answering with the page size, as this used to, tells every
            // application that the window is already maximized.
            auto const screen = _terminal->screenPageSize();
            reply("\033[9;{};{}t", screen.lines, screen.columns);
            break;
        }
        case RequestPixelSize::CellArea:
            Guarantee(false
                      && "Screen.requestCharacterSize: Doesn't make sense, and cannot be called, therefore, "
                         "fortytwo.");
            break;
    }
}

void Screen::requestStatusString(RequestStatusString value)
{
    // xterm responds with DCS 1 $ r Pt ST for valid requests
    // or DCS 0 $ r Pt ST for invalid requests.
    auto const response = [&](RequestStatusString value) -> optional<string> {
        switch (value)
        {
            case RequestStatusString::DECSCL: {
                auto level = 61;
                switch (_terminal->operatingLevel())
                {
                    case VTType::VT525:
                    case VTType::VT520:
                    case VTType::VT510: level = 65; break;
                    case VTType::VT420: level = 64; break;
                    case VTType::VT340:
                    case VTType::VT330:
                    case VTType::VT320: level = 63; break;
                    case VTType::VT240:
                    case VTType::VT220: level = 62; break;
                    case VTType::VT100: level = 61; break;
                }

                auto const c1t = _terminal->c1TransmissionMode() == ControlTransmissionMode::S7C1T ? 1 : 0;

                return std::format("{};{}\"p", level, c1t);
            }
            case RequestStatusString::DECSCUSR: // Set cursor style (DECSCUSR), VT520
            {
                int const blinkingOrSteady = _terminal->cursorDisplay() == CursorDisplay::Steady ? 1 : 0;
                int const shape = [&]() {
                    switch (_terminal->cursorShape())
                    {
                        case CursorShape::Block: return 1;
                        case CursorShape::Underscore: return 3;
                        case CursorShape::Bar: return 5;
                        case CursorShape::Rectangle: return 7;
                    }
                    return 1;
                }();
                return std::format("{} q", shape + blinkingOrSteady);
            }
            case RequestStatusString::DECSLPP:
                // Ps >= 2 4  -> Resize to Ps lines (DECSLPP), VT340 and VT420.
                // xterm adapts this by resizing its window.
                if (*pageSize().lines >= 24)
                    return std::format("{}t", pageSize().lines);
                errorLog()("Requesting device status for {} not with line count < 24 is undefined.");
                return nullopt;
            case RequestStatusString::DECSTBM:
                // Both bounds are stored 0-based and inclusive, so both convert back to 1-based with +1.
                // The `to` used to be reported raw, one short of the value DECSTBM was given.
                return std::format("{};{}r", 1 + *margin().vertical.from, 1 + *margin().vertical.to);
            case RequestStatusString::DECSLRM:
                return std::format("{};{}s", 1 + *margin().horizontal.from, 1 + *margin().horizontal.to);
            case RequestStatusString::DECSCPP:
                // EXTENSION: Usually DECSCPP only knows about 80 and 132, but we take any.
                return std::format("{}$|", pageSize().columns);
            case RequestStatusString::DECSNLS: return std::format("{}*|", pageSize().lines);
            case RequestStatusString::SGR: {
                // Through the one shared encoder (vtbackend/SgrWriter.h), which `capture-pane -e`
                // also renders each cell with. This case used to hold a second copy of it, and the
                // two had already drifted twice: the private copy alone knew the underline styles
                // are sub-parameters, while the shared one alone was reachable from a capture — and
                // an INDEXED underline colour (SGR 58;5;n, which this terminal parses) was dropped
                // by both. A rendition is now spelled the same way wherever it is reported.
                auto params = std::string { "0" };
                appendSgrParameters(params, _cursor.graphicsRendition);
                return std::format("{}m", params);
            }
            case RequestStatusString::DECSCA: {
                auto const isProtected = _cursor.graphicsRendition.flags & CellFlag::CharacterProtected;
                return std::format("{}\"q", isProtected ? 1 : 2);
            }
            case RequestStatusString::DECSACE:
                // Ps=2 is rectangle mode; anything else (0 or 1) is stream. xterm reports the raw value,
                // but the 0-vs-1 distinction has no effect, so reporting stream as 0 is faithful enough.
                return std::format("{}*x", _rectangularAttributeMode ? 2 : 0);
            case RequestStatusString::DECELF: return std::format("{}+q", _enableLocalFunctions);
            case RequestStatusString::DECLFKC: return std::format("{}*}}", _localFunctionKeyControl);
            case RequestStatusString::DECSMKR: return std::format("{}+r", _modifierKeyReporting);
            case RequestStatusString::DECSASD:
                switch (_terminal->activeStatusDisplay())
                {
                    case ActiveStatusDisplay::Main: return "0$}";
                    case ActiveStatusDisplay::StatusLine: return "1$}";
                    case ActiveStatusDisplay::IndicatorStatusLine: return "2$}"; // XXX This is not standard
                }
                break;
            case RequestStatusString::DECSSDT:
                switch (_terminal->statusDisplayType())
                {
                    case StatusDisplayType::None: return "0$~";
                    case StatusDisplayType::Indicator: return "1$~";
                    case StatusDisplayType::HostWritable: return "2$~";
                }
                break;
        }
        return nullopt;
    }(value);

    reply("\033P{}$r{}\033\\", response.has_value() ? 1 : 0, response.value_or(""), "\"p");
}

void Screen::requestTabStops()
{
    // Response: `DCS 2 $ u Pt ST`
    ostringstream dcs;
    dcs << "\033P2$u"sv; // DCS
    auto const stops = _terminal->tabs().within(pageSize().columns);
    for (auto const [index, stop]: core::views::enumerate(stops))
    {
        if (index != 0)
            dcs << '/';
        dcs << *stop + 1;
    }
    dcs << "\033\\"sv; // ST

    reply(dcs.str());
}

void Screen::requestCapability(std::string_view name)
{
    reply(capabilities::capabilityReply(*this, name));
}

void Screen::requestCapability(capabilities::Code code)
{
    reply(capabilities::capabilityReply(*this, code));
}

void Screen::resetDynamicColor(DynamicColorName name)
{
    switch (name)
    {
        case DynamicColorName::DefaultForegroundColor:
            _terminal->colorPalette().defaultForeground = _terminal->defaultColorPalette().defaultForeground;
            break;
        case DynamicColorName::DefaultBackgroundColor:
            _terminal->colorPalette().defaultBackground = _terminal->defaultColorPalette().defaultBackground;
            break;
        case DynamicColorName::TextCursorColor:
            _terminal->colorPalette().cursor = _terminal->defaultColorPalette().cursor;
            break;
        case DynamicColorName::MouseForegroundColor:
            _terminal->colorPalette().mouseForeground = _terminal->defaultColorPalette().mouseForeground;
            break;
        case DynamicColorName::MouseBackgroundColor:
            _terminal->colorPalette().mouseBackground = _terminal->defaultColorPalette().mouseBackground;
            break;
        case DynamicColorName::HighlightForegroundColor:
            _terminal->colorPalette().selection.foreground =
                _terminal->defaultColorPalette().selection.foreground;
            break;
        case DynamicColorName::HighlightBackgroundColor:
            _terminal->colorPalette().selection.background =
                _terminal->defaultColorPalette().selection.background;
            break;
    }
    _terminal->refreshDefaultBackground(); // as setDynamicColor() says
}

void Screen::setDynamicColor(DynamicColorName name, RGBColor color)
{
    switch (name)
    {
        case DynamicColorName::DefaultForegroundColor:
            _terminal->colorPalette().defaultForeground = color;
            break;
        case DynamicColorName::DefaultBackgroundColor:
            _terminal->colorPalette().defaultBackground = color;
            break;
        case DynamicColorName::TextCursorColor: _terminal->colorPalette().cursor.color = color; break;
        case DynamicColorName::MouseForegroundColor: _terminal->colorPalette().mouseForeground = color; break;
        case DynamicColorName::MouseBackgroundColor: _terminal->colorPalette().mouseBackground = color; break;
        case DynamicColorName::HighlightForegroundColor:
            _terminal->colorPalette().selection.foreground = color;
            break;
        case DynamicColorName::HighlightBackgroundColor:
            _terminal->colorPalette().selection.background = color;
            break;
    }
    // OSC 10 matters as much as OSC 11: under DECSCNM the foreground is the background the window shows.
    _terminal->refreshDefaultBackground();
}

void Screen::inspect()
{
    _terminal->inspect();
}

void Screen::inspect(std::string const& message, std::ostream& os) const
{
    auto const hline = [&]() {
        os << std::string(static_cast<size_t>(*pageSize().columns), '=');
        os << '\n';
    };

    auto const gridInfoLine = [&](Grid const& grid) {
        return std::format("main page lines: scrollback cur {} max {}, main page lines {}, used lines "
                           "{}, zero index {}\n",
                           grid.historyLineCount(),
                           grid.maxHistoryLineCount(),
                           grid.pageSize().lines,
                           grid.linesUsed(),
                           grid.zeroIndex());
    };

    if (!message.empty())
    {
        hline();
        os << "\033[1;37;41m" << message << "\033[m" << '\n';
        hline();
    }

    os << std::format("Rendered screen at the time of failure\n");
    os << std::format("main page size       : {}\n", _settings->pageSize);
    os << std::format("history line count   : {} (max {})\n",
                      _terminal->primaryScreen().historyLineCount(),
                      _terminal->maxHistoryLineCount());
    os << std::format("cursor position      : {}\n", _cursor.position);
    os << std::format("vertical margins     : {}\n", margin().vertical);
    os << std::format("horizontal margins   : {}\n", margin().horizontal);
    os << gridInfoLine(grid());

    hline();
    os << screenshot([this](LineOffset lineNo) -> string {
        // auto const absoluteLine = _grid.toAbsoluteLine(lineNo);
        return std::format("{} {:>4}: {}", ":", lineNo.value, _grid.lineAt(lineNo).flags());
    });
    os << "\r\n"; // the screenshot ends its last row without one
    hline();
    _terminal->imagePool().inspect(os);
    hline();

    // TODO: print more useful debug information
    // - screen size
    // - left/right margin
    // - top/down margin
    // - cursor position
    // - autoWrap
    // - ... other output related modes
}

void Screen::smGraphics(XtSmGraphics::Item item, XtSmGraphics::Action action, XtSmGraphics::Value value)
{
    using Item = XtSmGraphics::Item;
    using Action = XtSmGraphics::Action;

    constexpr auto NumberOfColorRegistersItem = 1;
    constexpr auto SixelItem = 2;
    constexpr auto ReGISItem = 3;

    constexpr auto Success = 0;
    constexpr auto Failure = 3;

    switch (item)
    {
        case Item::NumberOfColorRegisters:
            switch (action)
            {
                case Action::Read: {
                    auto const value = _terminal->sixelColorPalette()->size();
                    reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Success, value);
                    break;
                }
                case Action::ReadLimit: {
                    auto const value = _terminal->sixelColorPalette()->maxSize();
                    reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Success, value);
                    break;
                }
                case Action::ResetToDefault: {
                    auto const value = _terminal->maxSixelColorRegisters();
                    _terminal->sixelColorPalette()->setSize(value);
                    reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Success, value);
                    break;
                }
                case Action::SetToValue:
                    visit(core::Overloaded {
                              [&](int number) {
                                  if (number < 0)
                                  {
                                      reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Failure, 0);
                                      return;
                                  }
                                  // The palette caps the size, and says what it took.
                                  auto& palette = *_terminal->sixelColorPalette();
                                  palette.setSize(static_cast<unsigned>(number));
                                  reply(
                                      "\033[?{};{};{}S", NumberOfColorRegistersItem, Success, palette.size());
                              },
                              [&](ImageSize) {
                                  reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Failure, 0);
                              },
                              [&](monostate) {
                                  reply("\033[?{};{};{}S", NumberOfColorRegistersItem, Failure, 0);
                              },
                          },
                          value);
                    break;
            }
            break;

        case Item::SixelGraphicsGeometry:
            switch (action)
            {
                case Action::Read: {
                    // Report the area images are actually painted into. Screen::pageSize() is the
                    // main page: Terminal::pixelSize() would span totalPageSize(), which includes
                    // the indicator status line, so an application honouring this reply would
                    // overshoot the grid by one row.
                    auto const paintableSize = _terminal->cellPixelSize() * pageSize();
                    auto const size = vtpty::min(paintableSize, _terminal->maxImageSize());
                    reply("\033[?{};{};{};{}S", SixelItem, Success, size.width, size.height);
                }
                break;
                case Action::ReadLimit: {
                    auto const ceiling = _terminal->imageCanvasCeiling();
                    reply("\033[?{};{};{};{}S", SixelItem, Success, ceiling.width, ceiling.height);
                }
                break;
                case Action::ResetToDefault: {
                    // Following the ceiling IS the default, so this drops the negotiated size rather
                    // than pinning today's ceiling as one -- the ceiling moves with the display, and
                    // a reset must not freeze the canvas at whatever monitor happened to be current.
                    // Reply, as NumberOfColorRegisters does: an application that issues this and
                    // waits would otherwise hang.
                    auto const size = _terminal->resetEffectiveImageCanvasSize();
                    reply("\033[?{};{};{};{}S", SixelItem, Success, size.width, size.height);
                }
                break;
                case Action::SetToValue:
                    if (holds_alternative<ImageSize>(value))
                    {
                        auto const size = _terminal->setEffectiveImageCanvasSize(get<ImageSize>(value));
                        reply("\033[?{};{};{};{}S", SixelItem, Success, size.width, size.height);
                    }
                    else
                        reply("\033[?{};{};{}S", SixelItem, Failure, 0);
                    break;
            }
            break;

        case Item::ReGISGraphicsGeometry: {
            // ReGIS draws into the VT340 addressing space (default 800x480 pixels), which Contour
            // rasterizes and scales into the grid. This is the logical geometry an application reasons
            // in -- the internal supersampled buffer is not reported. Unlike the Sixel canvas the
            // geometry is fixed rather than negotiable: read/limit/reset report the fixed size, while a
            // request to set it to a different value is rejected rather than falsely acknowledged.
            auto constexpr RegisCanvasSize =
                ImageSize { Width(regis::DefaultAddressWidth), Height(regis::DefaultAddressHeight) };
            switch (action)
            {
                case Action::Read:
                case Action::ReadLimit:
                case Action::ResetToDefault:
                    reply("\033[?{};{};{};{}S",
                          ReGISItem,
                          Success,
                          RegisCanvasSize.width,
                          RegisCanvasSize.height);
                    break;
                case Action::SetToValue: reply("\033[?{};{};{}S", ReGISItem, Failure, 0); break;
            }
            break;
        }
    }
}
// }}}

// {{{ impl namespace (some command generator helpers)
namespace impl
{
    namespace
    {
        /// Reads the rectangular area a DEC rectangular-area sequence names: Pt, Pl, Pb and Pr, the four
        /// parameters starting at @p firstParameter.
        ///
        /// Six sequences name an area this way -- DECCARA, DECRARA, DECCRA, DECERA, DECFRA and DECSERA
        /// -- and each carried its own copy of this arithmetic, no two of them agreeing. One clamped
        /// the bottom-right corner but not the top-left, one clamped neither, one guarded the top-left
        /// against going negative and the rest did not. The one that did not is where esctest aborted
        /// the engine: `CSI ; ; 2 ; 2 ; ; 5 ; 5 ; 1 $ v` names no source corner, and no source corner
        /// minus one is column -1.
        ///
        /// The coordinates are one-based, and each takes its default when omitted, empty or zero: the
        /// origin for the top-left corner, the page's edge for the bottom-right. They are relative to
        /// the origin, which origin mode (DECOM) moves to the scrolling region's top-left corner. A
        /// coordinate naming a cell beyond the page names the page's edge instead, as the VT520 manual
        /// requires.
        ///
        /// @param seq            The sequence to read from.
        /// @param firstParameter Index of Pt; Pl, Pb and Pr follow it.
        /// @param origin         Top-left corner coordinates are relative to. @see Screen::origin().
        /// @param page           Size of the page the area lives on.
        /// @return The area, as zero-based offsets into @p page.
        [[nodiscard]] Rect readRectangularArea(Sequence const& seq,
                                               size_t firstParameter,
                                               CellLocation origin,
                                               PageSize page) noexcept
        {
            auto const lines = static_cast<unsigned>(unbox(page.lines));
            auto const columns = static_cast<unsigned>(unbox(page.columns));

            // One-based, relative to the origin, and never past the page's edge.
            auto const resolve = [&](size_t index, unsigned fallback, unsigned limit) {
                return std::min(seq.paramPositiveOr(index, fallback), limit);
            };

            auto const top = resolve(firstParameter + 0, 1, lines);
            auto const left = resolve(firstParameter + 1, 1, columns);
            auto const bottom = resolve(firstParameter + 2, lines, lines);
            auto const right = resolve(firstParameter + 3, columns, columns);

            // Zero-based, and translated onto the page.
            auto const line = static_cast<unsigned>(unbox(origin.line));
            auto const column = static_cast<unsigned>(unbox(origin.column));

            return Rect { .top = Top::cast_from(std::min(top - 1 + line, lines - 1)),
                          .left = Left::cast_from(std::min(left - 1 + column, columns - 1)),
                          .bottom = Bottom::cast_from(std::min(bottom - 1 + line, lines - 1)),
                          .right = Right::cast_from(std::min(right - 1 + column, columns - 1)) };
        }

        /// The ANSI modes the engine actually acts on, and therefore accepts.
        ///
        /// SRM (12) is deliberately absent. Its bit would be stored and faithfully reported back by
        /// DECRQM, but nothing acts on it -- the terminal never echoes locally -- so accepting
        /// `CSI 12 l` would advertise a capability Contour does not have. Leaving it Unsupported keeps
        /// the gap visible to the conformance harness instead of quietly papering over it.
        ///
        /// Adding a mode is adding a row.
        constexpr auto SupportedAnsiModes = std::array {
            AnsiMode::KeyboardAction,   // KAM -- gates input, see Terminal::allowInput()
            AnsiMode::Insert,           // IRM
            AnsiMode::SendReceive,      // SRM -- local echo, see Terminal::flushInput()
            AnsiMode::AutomaticNewLine, // LNM
        };

        ApplyResult setAnsiMode(Sequence const& seq, size_t modeIndex, bool enable, Terminal& term)
        {
            auto const modeNumber = seq.param(modeIndex);
            if (!isValidAnsiMode(modeNumber))
                return ApplyResult::Unsupported;

            auto const mode = static_cast<AnsiMode>(modeNumber);
            if (std::ranges::find(SupportedAnsiModes, mode) == SupportedAnsiModes.end())
                return ApplyResult::Unsupported;

            term.setMode(mode, enable);
            return ApplyResult::Ok;
        }

        ApplyResult setModeDEC(Sequence const& seq, size_t modeIndex, bool enable, Terminal& term)
        {
            if (auto const modeOpt = fromDECModeNum(seq.param(modeIndex)); modeOpt.has_value())
            {
                // Ignore a mode above the terminal's operating level (DECNCSM only at VT500 / level 5),
                // so a lower-level terminal neither enables nor reports it.
                if (conformanceLevelOf(term.operatingLevel()) < minimumConformanceLevel(modeOpt.value()))
                    return ApplyResult::Ok;
                term.setMode(modeOpt.value(), enable);
                // DECOM homes the cursor to the origin it selects, set or reset. Here rather than in
                // setMode(), which DECSTR and DECRC reach as well, and those leave the cursor alone.
                if (modeOpt.value() == DECMode::Origin)
                    term.currentScreen().moveCursorTo({}, {});
                return ApplyResult::Ok;
            }
            return ApplyResult::Invalid;
        }

        /// Parses the color an SGR 38, 48 or 58 names.
        /// @param seq The SGR sequence.
        /// @param pi Index of the 38, 48 or 58; advanced to the last parameter belonging to the color.
        /// @return the color, or std::nullopt if the parameters do not name one.
        optional<Color> parseColor(Sequence const& seq, size_t* pi)
        {
            // We are at parameter index `i`.
            //
            // It may now follow:
            // - ":2::r:g:b"        RGB color
            // - ":3:F:C:M:Y"       CMY color  (F is scaling factor, what is max? 100 or 255?)
            // - ":4:F:C:M:Y:K"     CMYK color (F is scaling factor, what is max? 100 or 255?)
            // - ":5:P"
            // Sub-parameters can also be delimited with ';' and thus are no sub-parameters per-se.
            size_t i = *pi;
            auto const len = seq.subParameterCount(i);
            if (seq.subParameterCount(i) >= 1)
            {
                switch (seq.param(i + 1))
                {
                    case 2: // ":2::R:G:B" and ":2:R:G:B"
                    {
                        if (len == 4 || len == 5)
                        {
                            // NB: subparam(i, 1) may be ignored
                            auto const r = seq.subparam(i, len - 2);
                            auto const g = seq.subparam(i, len - 1);
                            auto const b = seq.subparam(i, len - 0);
                            if (r <= 255 && g <= 255 && b <= 255)
                            {
                                *pi += len;
                                return Color { RGBColor { static_cast<uint8_t>(r),
                                                          static_cast<uint8_t>(g),
                                                          static_cast<uint8_t>(b) } };
                            }
                        }
                        break;
                    }
                    case 3: // ":3:F:C:M:Y" (TODO)
                    case 4: // ":4:F:C:M:Y:K" (TODO)
                        break;
                    case 5: // ":5:P"
                        if (len >= 2 && seq.subparam(i, 2) <= 255)
                        {
                            *pi += len;
                            return static_cast<IndexedColor>(seq.subparam(i, 2));
                        }
                        break;
                    default:
                        // XXX invalid sub parameter
                        break;
                }

                // Not a color. The sub-parameters are part of this one parameter, so none of them is an
                // attribute of its own.
                *pi += len;
                return std::nullopt;
            }

            // Compatibility mode, colors using ';' instead of ':'.
            if (i + 1 < seq.parameterCount())
            {
                ++i;
                auto const mode = seq.param(i);
                if (mode == 5)
                {
                    if (i + 1 < seq.parameterCount())
                    {
                        ++i;
                        auto const value = seq.param(i);
                        if (value <= 255)
                        {
                            *pi = i;
                            return static_cast<IndexedColor>(value);
                        }
                        else
                        {
                        } // TODO: seq.logInvalidCSI("Invalid color indexing.");
                    }
                    else
                    {
                    } // TODO: seq.logInvalidCSI("Missing color index.");
                }
                else if (mode == 2)
                {
                    if (i + 3 < seq.parameterCount())
                    {
                        auto const r = seq.param(i + 1);
                        auto const g = seq.param(i + 2);
                        auto const b = seq.param(i + 3);
                        i += 3;
                        if (r <= 255 && g <= 255 && b <= 255)
                        {
                            *pi = i;
                            return RGBColor { static_cast<uint8_t>(r),
                                              static_cast<uint8_t>(g),
                                              static_cast<uint8_t>(b) };
                        }
                        else
                        {
                        } // TODO: seq.logInvalidCSI("RGB color out of range.");
                    }
                    else
                    {
                    } // TODO: seq.logInvalidCSI("Invalid color mode.");
                }
                else
                {
                } // TODO: seq.logInvalidCSI("Invalid color mode.");
            }
            else
            {
            } // TODO: seq.logInvalidCSI("Invalid color indexing.");

            // failure case, skip what was read of the color
            *pi = i;
            return std::nullopt;
        }

        ApplyResult applySGR(auto& target, Sequence const& seq, size_t parameterStart, size_t parameterEnd)
        {
            if (parameterStart == parameterEnd)
            {
                target.setGraphicsRendition(GraphicsRendition::Reset);
                return ApplyResult::Ok;
            }

            for (size_t i = parameterStart; i < parameterEnd; ++i)
            {
                switch (seq.param(i))
                {
                    case 0: target.setGraphicsRendition(GraphicsRendition::Reset); break;
                    case 1: target.setGraphicsRendition(GraphicsRendition::Bold); break;
                    case 2: target.setGraphicsRendition(GraphicsRendition::Faint); break;
                    case 3: target.setGraphicsRendition(GraphicsRendition::Italic); break;
                    case 4:
                        if (seq.subParameterCount(i) == 1)
                        {
                            switch (seq.subparam(i, 1))
                            {
                                case 0: target.setGraphicsRendition(GraphicsRendition::NoUnderline); break;
                                case 1: target.setGraphicsRendition(GraphicsRendition::Underline); break;
                                case 2:
                                    target.setGraphicsRendition(GraphicsRendition::DoublyUnderlined);
                                    break;
                                case 3:
                                    target.setGraphicsRendition(GraphicsRendition::CurlyUnderlined);
                                    break;
                                case 4:
                                    target.setGraphicsRendition(GraphicsRendition::DottedUnderline);
                                    break;
                                case 5:
                                    target.setGraphicsRendition(GraphicsRendition::DashedUnderline);
                                    break;
                                default: target.setGraphicsRendition(GraphicsRendition::Underline); break;
                            }
                            ++i;
                        }
                        else
                            target.setGraphicsRendition(GraphicsRendition::Underline);
                        break;
                    case 5: target.setGraphicsRendition(GraphicsRendition::Blinking); break;
                    case 6: target.setGraphicsRendition(GraphicsRendition::RapidBlinking); break;
                    case 7: target.setGraphicsRendition(GraphicsRendition::Inverse); break;
                    case 8: target.setGraphicsRendition(GraphicsRendition::Hidden); break;
                    case 9: target.setGraphicsRendition(GraphicsRendition::CrossedOut); break;
                    case 21: target.setGraphicsRendition(GraphicsRendition::DoublyUnderlined); break;
                    case 22: target.setGraphicsRendition(GraphicsRendition::Normal); break;
                    case 23: target.setGraphicsRendition(GraphicsRendition::NoItalic); break;
                    case 24: target.setGraphicsRendition(GraphicsRendition::NoUnderline); break;
                    case 25: target.setGraphicsRendition(GraphicsRendition::NoBlinking); break;
                    case 27: target.setGraphicsRendition(GraphicsRendition::NoInverse); break;
                    case 28: target.setGraphicsRendition(GraphicsRendition::NoHidden); break;
                    case 29: target.setGraphicsRendition(GraphicsRendition::NoCrossedOut); break;
                    case 30: target.setForegroundColor(IndexedColor::Black); break;
                    case 31: target.setForegroundColor(IndexedColor::Red); break;
                    case 32: target.setForegroundColor(IndexedColor::Green); break;
                    case 33: target.setForegroundColor(IndexedColor::Yellow); break;
                    case 34: target.setForegroundColor(IndexedColor::Blue); break;
                    case 35: target.setForegroundColor(IndexedColor::Magenta); break;
                    case 36: target.setForegroundColor(IndexedColor::Cyan); break;
                    case 37: target.setForegroundColor(IndexedColor::White); break;
                    case 38:
                        if (auto const color = parseColor(seq, &i))
                            target.setForegroundColor(*color);
                        break;
                    case 39: target.setForegroundColor(defaultColor()); break;
                    case 40: target.setBackgroundColor(IndexedColor::Black); break;
                    case 41: target.setBackgroundColor(IndexedColor::Red); break;
                    case 42: target.setBackgroundColor(IndexedColor::Green); break;
                    case 43: target.setBackgroundColor(IndexedColor::Yellow); break;
                    case 44: target.setBackgroundColor(IndexedColor::Blue); break;
                    case 45: target.setBackgroundColor(IndexedColor::Magenta); break;
                    case 46: target.setBackgroundColor(IndexedColor::Cyan); break;
                    case 47: target.setBackgroundColor(IndexedColor::White); break;
                    case 48:
                        if (auto const color = parseColor(seq, &i))
                            target.setBackgroundColor(*color);
                        break;
                    case 49: target.setBackgroundColor(defaultColor()); break;
                    case 51: target.setGraphicsRendition(GraphicsRendition::Framed); break;
                    case 53: target.setGraphicsRendition(GraphicsRendition::Overline); break;
                    case 54: target.setGraphicsRendition(GraphicsRendition::NoFramed); break;
                    case 55: target.setGraphicsRendition(GraphicsRendition::NoOverline); break;
                    // 58 is reserved, but used for setting underline/decoration colors by some other VTEs
                    // (such as mintty, kitty, libvte)
                    case 58:
                        if (auto const color = parseColor(seq, &i))
                            target.setUnderlineColor(*color);
                        break;
                    case 90: target.setForegroundColor(BrightColor::Black); break;
                    case 91: target.setForegroundColor(BrightColor::Red); break;
                    case 92: target.setForegroundColor(BrightColor::Green); break;
                    case 93: target.setForegroundColor(BrightColor::Yellow); break;
                    case 94: target.setForegroundColor(BrightColor::Blue); break;
                    case 95: target.setForegroundColor(BrightColor::Magenta); break;
                    case 96: target.setForegroundColor(BrightColor::Cyan); break;
                    case 97: target.setForegroundColor(BrightColor::White); break;
                    case 100: target.setBackgroundColor(BrightColor::Black); break;
                    case 101: target.setBackgroundColor(BrightColor::Red); break;
                    case 102: target.setBackgroundColor(BrightColor::Green); break;
                    case 103: target.setBackgroundColor(BrightColor::Yellow); break;
                    case 104: target.setBackgroundColor(BrightColor::Blue); break;
                    case 105: target.setBackgroundColor(BrightColor::Magenta); break;
                    case 106: target.setBackgroundColor(BrightColor::Cyan); break;
                    case 107: target.setBackgroundColor(BrightColor::White); break;
                    default: break; // TODO: logInvalidCSI("Invalid SGR number: {}", seq.param(i));
                }
            }
            return ApplyResult::Ok;
        }

        /// Reads the foreground/background palette indices a DEC color-assignment sequence carries in
        /// parameters 1 and 2, and resolves them against @p palette. Shared by DECAC and DECATC, which
        /// declare the same pair of indices (0..255, following Windows Terminal's extended range).
        ///
        /// Both indices are validated even when the caller consumes only one of them: DECAC's
        /// window-frame item carries a foreground of its own in the DEC model (Windows Terminal keeps a
        /// FrameForeground alias for it) though Contour's tab strip derives its label color by contrast.
        /// An out-of-range index makes the whole sequence malformed, not a parameter to ignore.
        ///
        /// @param seq The sequence being applied.
        /// @param palette The palette to resolve the indices against.
        /// @return The resolved colors, or nullopt if either index is out of range.
        [[nodiscard]] std::optional<RGBColorPair> readAssignedColorPair(Sequence const& seq,
                                                                        ColorPalette const& palette) noexcept
        {
            auto const fg = seq.param<unsigned>(1);
            auto const bg = seq.param<unsigned>(2);
            if (fg > 255 || bg > 255)
                return std::nullopt;
            return RGBColorPair { .foreground = palette.indexedColor(fg),
                                  .background = palette.indexedColor(bg) };
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult ANSIDSR(Sequence const& seq, Screen& screen)
        {
            switch (seq.param(0))
            {
                case 5: screen.deviceStatusReport(); return ApplyResult::Ok;
                case 6: screen.reportCursorPosition(); return ApplyResult::Ok;
                default: return ApplyResult::Unsupported;
            }
        }

        /// One DECDSR (`CSI ? Ps n`) request whose answer never changes.
        ///
        /// A terminal with no printer, no user-defined keys and no session multiplexer still has to *say
        /// so*, in the words the standard gives it. Most of DECDSR is exactly that: a fixed answer to a
        /// fixed question. Those that are not -- the cursor's position, the room left for macros, and the
        /// checksum of the macro definitions -- are handled apart from this table.
        ///
        /// Adding a report is adding a row.
        struct DeviceStatusReport
        {
            unsigned request; ///< The Ps that asks for it.
            std::string_view reply;
            std::string_view comment;
        };

        constexpr auto DeviceStatusReports = std::array {
            DeviceStatusReport { .request = 15, .reply = "\033[?13n", .comment = "Printer port: no printer" },
            DeviceStatusReport {
                .request = 25, .reply = "\033[?20n", .comment = "User-defined keys: unlocked" },
            DeviceStatusReport { .request = 26,
                                 .reply = "\033[?27;0;0;5n",
                                 .comment = "Keyboard: language unknown, ready, PCXAL" },
            DeviceStatusReport {
                .request = 53, .reply = "\033[?50n", .comment = "Locator: none, until DECELR is honoured" },
            DeviceStatusReport { .request = 55,
                                 .reply = "\033[?50n",
                                 .comment = "Locator, xterm's spelling of the same question" },
            DeviceStatusReport { .request = 56, .reply = "\033[?57;0n", .comment = "Locator type: unknown" },
            DeviceStatusReport { .request = 75,
                                 .reply = "\033[?70n",
                                 .comment = "Data integrity: no errors. There is no link to have any." },
            DeviceStatusReport {
                .request = 85, .reply = "\033[?83n", .comment = "Sessions: not configured for multiple" },
        };

        /// DECDSR -- `CSI ? Ps n`, the device status reports.
        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DSR(Sequence const& seq, Screen& screen, VTType operatingLevel)
        {
            auto const request = seq.paramOr(0, 0u);

            // The macro reports are Level 4 in DEC STD 070, as the macros they report on are; xterm, too,
            // leaves them unanswered below VT420.
            auto const reportsOnMacros =
                conformanceLevelOf(operatingLevel) >= conformanceLevelOf(VTType::VT420);

            switch (request)
            {
                case 6:
                    // DECXCPR: the cursor's position, and the page it is on.
                    screen.reportExtendedCursorPosition();
                    return ApplyResult::Ok;
                case 62:
                    // DECMSR: the room left for macro definitions.
                    if (!reportsOnMacros)
                        return ApplyResult::Unsupported;
                    screen.reportMacroSpace();
                    return ApplyResult::Ok;
                case 63:
                    // DECCKSR: the checksum of the macro definitions, with the id the request was tagged
                    // with, so that an application issuing several can tell the answers apart.
                    if (!reportsOnMacros)
                        return ApplyResult::Unsupported;
                    screen.reportMacroSpaceChecksum(seq.paramOr(1, 0u));
                    return ApplyResult::Ok;
                case ColorPaletteUpdateDsrRequestId:
                    screen.reportColorPaletteUpdate();
                    return ApplyResult::Ok;
                default: break;
            }

            // `auto const`, not `auto const*`: libstdc++'s array iterator is a raw pointer but MSVC's
            // is a class type. @see setDynamicColorCommand in primitives.h.
            auto const report = std::ranges::find(DeviceStatusReports, request, &DeviceStatusReport::request);
            if (report == DeviceStatusReports.end())
                return ApplyResult::Unsupported;

            screen.reply(report->reply);
            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DECRQPSR(Sequence const& seq, Screen& screen)
        {
            if (seq.parameterCount() != 1)
                return ApplyResult::Invalid; // -> error
            else if (seq.param(0) == 1)
            {
                screen.reportCursorInformation();
                return ApplyResult::Ok;
            }
            else if (seq.param(0) == 2)
            {
                screen.requestTabStops();
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Invalid;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DECSCUSR(Sequence const& seq, Terminal& terminal)
        {
            if (seq.parameterCount() <= 1)
            {
                switch (seq.paramOr(0, Sequence::Parameter { 0 }))
                {
                    case 0:
                        // NB: This deviates from DECSCUSR, which is documented to reset to blinking block.
                        terminal.setCursorStyle(terminal.factorySettings().cursorDisplay,
                                                terminal.factorySettings().cursorShape);
                        break;
                    case 1: terminal.setCursorStyle(CursorDisplay::Blink, CursorShape::Block); break;
                    case 2: terminal.setCursorStyle(CursorDisplay::Steady, CursorShape::Block); break;
                    case 3: terminal.setCursorStyle(CursorDisplay::Blink, CursorShape::Underscore); break;
                    case 4: terminal.setCursorStyle(CursorDisplay::Steady, CursorShape::Underscore); break;
                    case 5: terminal.setCursorStyle(CursorDisplay::Blink, CursorShape::Bar); break;
                    case 6: terminal.setCursorStyle(CursorDisplay::Steady, CursorShape::Bar); break;
                    default: return ApplyResult::Invalid;
                }
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Invalid;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DECSWBV(Sequence const& seq, Terminal& terminal)
        {
            if (seq.parameterCount() <= 1)
            {
                // Per the VT510 manual, an omitted Ps and 0 select high, which is also the default.
                // xterm's ctlseqs lists 0 as off, which disagrees with DEC's own manual.
                switch (seq.paramOr(0, Sequence::Parameter { 0 }))
                {
                    case 1: terminal.setWarningBellVolume(BellVolume::Off); break;
                    case 2:
                    case 3:
                    case 4: terminal.setWarningBellVolume(BellVolume::Low); break;
                    case 0:
                    case 5:
                    case 6:
                    case 7:
                    case 8: terminal.setWarningBellVolume(BellVolume::High); break;
                    default: return ApplyResult::Invalid;
                }
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Invalid;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DECSMBV(Sequence const& seq, Terminal& terminal)
        {
            if (seq.parameterCount() <= 1)
            {
                // Per the VT510 manual, an omitted Ps, 0 and 1 all select off, which is also the
                // default. xterm's ctlseqs lists 0 as high, which disagrees with DEC's own manual.
                switch (seq.paramOr(0, Sequence::Parameter { 0 }))
                {
                    case 0:
                    case 1: terminal.setMarginBellVolume(BellVolume::Off); break;
                    case 2:
                    case 3:
                    case 4: terminal.setMarginBellVolume(BellVolume::Low); break;
                    case 5:
                    case 6:
                    case 7:
                    case 8: terminal.setMarginBellVolume(BellVolume::High); break;
                    default: return ApplyResult::Invalid;
                }
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Invalid;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult EL(Sequence const& seq, Screen& screen)
        {
            switch (seq.paramOr(0, Sequence::Parameter { 0 }))
            {
                case 0: screen.clearToEndOfLine(); break;
                case 1: screen.clearToBeginOfLine(); break;
                case 2: screen.clearLine(); break;
                default: return ApplyResult::Invalid;
            }
            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult TBC(Sequence const& seq, Screen& screen)
        {
            if (seq.parameterCount() != 1)
            {
                screen.horizontalTabClear(HorizontalTabClear::UnderCursor);
                return ApplyResult::Ok;
            }

            switch (seq.param(0))
            {
                case 0: screen.horizontalTabClear(HorizontalTabClear::UnderCursor); break;
                case 3: screen.horizontalTabClear(HorizontalTabClear::AllTabs); break;
                default: return ApplyResult::Invalid;
            }
            return ApplyResult::Ok;
        }

        /// Maps one CTC parameter to the tab-stop operation it names.
        /// @return The operation, or nothing for the line (vertical) tab stops and unknown values.
        [[nodiscard]] std::optional<CursorTabulationControl> cursorTabulationControl(unsigned ps) noexcept
        {
            switch (ps)
            {
                case 0: return CursorTabulationControl::SetUnderCursor;
                case 2: return CursorTabulationControl::ClearUnderCursor;
                // Stops are shared by every line (ECMA-48 TSM single), so the active line's are all of them.
                case 4:
                case 5: return CursorTabulationControl::ClearAll;
                default: return std::nullopt;
            }
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult CTC(Sequence const& seq, Screen& screen)
        {
            if (seq.parameterCount() == 0)
            {
                screen.cursorTabulationControl(CursorTabulationControl::SetUnderCursor);
                return ApplyResult::Ok;
            }

            // Every parameter is checked before any is applied, so a bad one leaves the stops as they were.
            auto operations = std::vector<CursorTabulationControl> {};
            for (auto const index: std::views::iota(size_t { 0 }, seq.parameterCount()))
            {
                auto const operation = cursorTabulationControl(seq.param<unsigned>(index));
                if (!operation)
                    return ApplyResult::Invalid;
                operations.push_back(*operation);
            }
            for (auto const operation: operations)
                screen.cursorTabulationControl(operation);
            return ApplyResult::Ok;
        }

        inline std::unordered_map<std::string_view, std::string_view> parseSubParamKeyValuePairs(
            std::string_view const& s)
        {
            return core::splitKeyValuePairs(s, ':');
        }

        /// OSC 10..19 -- sets or queries the dynamic colors, starting at the one the sequence names.
        ///
        /// One sequence carries one specification per color, walking upward from @p firstName: a plain
        /// `OSC 10 ; fg ; bg ST` sets the foreground *and* the background. An empty specification skips
        /// its color, "?" queries it, and any other is an X11 color specification to set it to.
        ///
        /// A query is answered with the OSC command of the color it reports rather than the one the
        /// sequence began at, which is what makes `OSC 10 ; ? ; ? ST` answer with an OSC 10 *and* an
        /// OSC 11. Contour used to read the entire payload as one specification, so that sequence
        /// parsed as the color "?;?", failed, and was answered with nothing at all -- leaving the
        /// application to read some later sequence's reply in place of the two it was waiting for.
        ///
        /// @see xterm's ChangeColorsRequest() in misc.c.
        ApplyResult setOrRequestDynamicColor(Sequence const& seq, Screen& screen, DynamicColorName firstName)
        {
            auto command = setDynamicColorCommand(firstName);
            auto result = ApplyResult::Ok;

            core::split(
                std::string_view { seq.intermediateCharacters() }, ';', [&](std::string_view specification) {
                    auto const name = getChangeDynamicColorCommand(command);
                    if (command > LastDynamicColorCommand)
                        return false; // Ran past OSC 19; there is no color left to address.
                    ++command;

                    // An empty specification skips its color, as does one naming a color we do not model.
                    if (specification.empty() || !name.has_value())
                        return true;

                    if (specification == "?"sv)
                        screen.requestDynamicColor(*name);
                    else if (auto const color = vtbackend::parseColor(specification); color.has_value())
                        screen.setDynamicColor(*name, color.value());
                    else
                    {
                        // As in xterm, the first specification we cannot parse ends the sequence.
                        result = ApplyResult::Invalid;
                        return false;
                    }

                    return true;
                });

            return result;
        }

        /// How a color-palette sequence names a color, and how it reports one back.
        ///
        /// `OSC 4` and `OSC 5` are the same sequence twice over -- pairs of index and specification,
        /// answered in kind -- differing only in which colors an index reaches. So they share an
        /// implementation, and this is all that separates them.
        struct ColorPaletteSelector
        {
            /// The OSC command, which is also what a report is tagged with: 4 or 5.
            unsigned command;

            /// Maps the index an application names to the palette slot the color lives in.
            std::optional<size_t> (*slotOf)(unsigned index) noexcept;

            /// How many indices this selector reaches, i.e. what a reset with no index at all covers.
            unsigned indexCount;
        };

        constexpr auto IndexedColorSelector =
            ColorPaletteSelector { .command = 4,
                                   .slotOf = &paletteSlotOfColorIndex,
                                   .indexCount =
                                       static_cast<unsigned>(IndexedColorCount + SpecialColorCount) };
        constexpr auto SpecialColorSelector =
            ColorPaletteSelector { .command = 5,
                                   .slotOf = &paletteSlotOfSpecialColor,
                                   .indexCount = static_cast<unsigned>(SpecialColorCount) };

        /// `OSC 4` / `OSC 5` -- sets or queries palette colors, as index/specification pairs.
        ///
        /// As in xterm, the first pair that cannot be read ends the sequence: a bad index or an
        /// unparsable specification stops the walk rather than skipping to the next pair.
        ///
        /// @see xterm's ChangeAnsiColorRequest() in misc.c.
        ApplyResult setOrRequestColorPalette(Sequence const& seq,
                                             Terminal& terminal,
                                             ColorPaletteSelector const& selector)
        {
            // The index the application named, kept as it gave it: a report echoes that index, not the
            // slot we happen to keep the color in.
            auto pending = std::optional<std::pair<unsigned, size_t>> {};

            auto const ok =
                core::split(std::string_view { seq.intermediateCharacters() }, ';', [&](string_view value) {
                    // An empty field (a trailing `;`) names neither an index nor a color.
                    if (value.empty())
                        return true;

                    if (!pending.has_value())
                    {
                        auto const index = core::toInteger<10, unsigned>(value);
                        if (!index.has_value())
                            return false;

                        auto const slot = selector.slotOf(*index);
                        if (!slot.has_value())
                            return false;

                        pending = std::pair { *index, *slot };
                        return true;
                    }

                    auto const [index, slot] = *pending;

                    if (value == "?"sv)
                        terminal.reply("\033]{};{};{}\033\\",
                                       selector.command,
                                       index,
                                       colorSpecification(terminal.colorPalette().palette.at(slot)));
                    else if (auto const color = vtbackend::parseColor(value); color.has_value())
                        terminal.colorPalette().palette.at(slot) = color.value();
                    else
                        return false;

                    pending = std::nullopt;
                    return true;
                });

            return ok ? ApplyResult::Ok : ApplyResult::Invalid;
        }

        /// `OSC 104` / `OSC 105` -- resets palette colors to the ones the terminal was configured with.
        ///
        /// With no index at all, every index the selector reaches is reset -- and only those. What the
        /// sequence can *address* is what it can reset: `OSC 104` covers the indexed colors plus the
        /// special ones (xterm walks its whole `Acolors` the same way), `OSC 105` only the special ones.
        ///
        /// Notably that is not the same as the whole ColorPalette. The dynamic colors -- default
        /// foreground/background, cursor, mouse, selection -- share the struct but are addressed by
        /// `OSC 10`..`19` and reset by `OSC 110`..`119` (xterm keeps them apart as `Tcolors`). Resetting
        /// them here would withdraw a background an application set with `OSC 11` that nothing asked to
        /// reset. Otherwise the indices are a ';'-separated list.
        ApplyResult resetColorPalette(Sequence const& seq,
                                      Terminal& terminal,
                                      ColorPaletteSelector const& selector)
        {
            if (seq.intermediateCharacters().empty())
            {
                for (auto const index: std::views::iota(0u, selector.indexCount))
                    if (auto const slot = selector.slotOf(index); slot.has_value())
                        terminal.colorPalette().palette.at(*slot) =
                            terminal.defaultColorPalette().palette.at(*slot);
                return ApplyResult::Ok;
            }

            auto const ok =
                core::split(std::string_view { seq.intermediateCharacters() }, ';', [&](string_view value) {
                    // An empty field (a trailing `;`) names no index to reset.
                    if (value.empty())
                        return true;

                    auto const index = core::toInteger<10, unsigned>(value);
                    if (!index.has_value())
                        return false;

                    auto const slot = selector.slotOf(*index);
                    if (!slot.has_value())
                        return false;

                    terminal.colorPalette().palette.at(*slot) =
                        terminal.defaultColorPalette().palette.at(*slot);
                    return true;
                });

            return ok ? ApplyResult::Ok : ApplyResult::Invalid;
        }

        ApplyResult setAllFont(Sequence const& seq, Terminal& terminal)
        {
            // [read]  OSC 60 ST
            // [write] OSC 60 ; size ; regular ; bold ; italic ; bold italic ST
            auto const& params = seq.intermediateCharacters();
            auto const splits = core::split(params, ';');
            auto const param = [&](unsigned index) -> string_view {
                if (index < splits.size())
                    return splits.at(index);
                else
                    return {};
            };
            auto const emptyParams = [&]() -> bool {
                for (auto const& x: splits)
                    if (!x.empty())
                        return false;
                return true;
            }();
            if (emptyParams)
            {
                auto const fonts = terminal.getFontDef();
                terminal.reply("\033]60;{};{};{};{};{};{}\033\\",
                               int(fonts.size * 100), // precision-shift
                               fonts.regular,
                               fonts.bold,
                               fonts.italic,
                               fonts.boldItalic,
                               fonts.emoji);
            }
            else
            {
                auto const size = core::toInteger<10, int>(param(0)).value_or(0) / 100.0;
                auto const regular = string(param(1));
                auto const bold = string(param(2));
                auto const italic = string(param(3));
                auto const boldItalic = string(param(4));
                auto const emoji = string(param(5));
                terminal.setFontDef({ .size = size,
                                      .regular = regular,
                                      .bold = bold,
                                      .italic = italic,
                                      .boldItalic = boldItalic,
                                      .emoji = emoji });
            }
            return ApplyResult::Ok;
        }

        ApplyResult setFont(Sequence const& seq, Terminal& terminal)
        {
            auto const& params = seq.intermediateCharacters();
            auto const splits = core::split(params, ';');

            if (splits.size() != 1)
                return ApplyResult::Invalid;

            if (splits[0] != "?"sv)
            {
                auto fontDef = FontDef {};
                fontDef.regular = splits[0];
                terminal.setFontDef(fontDef);
            }
            else
            {
                auto const fonts = terminal.getFontDef();
                terminal.reply("\033]50;{}\033\\", fonts.regular);
            }

            return ApplyResult::Ok;
        }

        ApplyResult clipboard(Sequence const& seq, Terminal& terminal)
        {
            // OSC 52: `OSC 52 ; Pc ; Pd ST`. Pd is base64 data to store (empty clears the clipboard), or
            // "?" to read the clipboard back; Pc names where (clipboard_selection::parse).
            auto const splits = core::split(seq.intermediateCharacters(), ';');
            if (splits.size() != 2)
                return ApplyResult::Invalid;
            auto const pc = splits[0];
            auto const pd = splits[1];
            auto const targets = clipboard_selection::parse(pc);
            if (!targets)
                return ApplyResult::Invalid;

            if (pd == "?")
            {
                terminal.requestClipboardRead(pc, *targets); // gated by Settings::allowClipboardRead
                return ApplyResult::Ok;
            }
            // A byte that is not a base64 digit is skipped, as xterm skips it -- esctest's own Pd ends in a
            // stray quote. Here Contour departs from xterm: a Pd that is not empty yet carries no byte is
            // refused, where xterm clears the selection with it. It would arrive as an empty copy, the clear
            // only an empty Pd asks for, of whatever the user had copied.
            auto const data = core::base64::decode(base64DigitsOf(pd));
            if (data.empty() && !pd.empty())
                return ApplyResult::Invalid;
            terminal.copyToClipboard(data, ClipboardWriter::Program, *targets);
            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult NOTIFY(Sequence const& seq, Screen& screen)
        {
            auto const& value = seq.intermediateCharacters();
            if (auto const splits = core::split(value, ';'); splits.size() == 3 && splits[0] == "notify")
            {
                screen.notify(string(splits[1]), string(splits[2]));
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Unsupported;
        }

        /// The directory an `OSC 9 ; 9 ; <path>` names: the rest of the payload, with the double quotes
        /// ConEmu documents around it taken off. Unquoted is accepted too, as ConEmu and Windows Terminal do.
        /// @param path The payload after `9;`, which may itself hold a ';'.
        /// @return The path, or nothing when it is empty.
        [[nodiscard]] std::optional<std::string> conEmuWorkingDirectory(std::string_view path)
        {
            if (path.size() >= 2 && path.front() == '"' && path.back() == '"')
                path = path.substr(1, path.size() - 2);
            if (path.empty())
                return std::nullopt;
            return std::string { path };
        }

        /// OSC 9 — ConEmu-style notification, progress indicator, working directory and prompt mark.
        ///
        /// Simple notification: OSC 9 ; <message> ST
        /// Progress indicator:  OSC 9 ; 4 ; <State> ; <progress> ST
        /// Working directory:   OSC 9 ; 9 ; "<path>" ST   (as OSC 7)
        /// Prompt start:        OSC 9 ; 12 ST            (as OSC 133 ; A)

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult CONEMU(Sequence const& seq, Screen& screen, Terminal& terminal)
        {
            auto const& value = seq.intermediateCharacters();
            if (value.empty())
                return ApplyResult::Invalid;

            // The progress indicator is the sub-function keyed by a leading "4". Tested on the whole
            // first field rather than the first character, so that a notification whose message merely
            // STARTS with a 4 ("4 files copied") is not mistaken for one -- and so that a bare
            // `OSC 9;4 ST` reaches applyProgressSequence, which rejects it. It used to fall through to
            // the notification path below and pop a notification whose body was the literal text "4".
            auto const firstField = std::string_view { value }.substr(0, value.find(';'));
            if (firstField == "4")
            {
                return applyProgressSequence(terminal.progress(), value)
                    .transform([&](Progress const& progress) {
                        terminal.setProgress(progress);
                        return ApplyResult::Ok;
                    })
                    // A malformed payload leaves the previous indicator alone: withdrawing one the
                    // application still wants shown is worse than ignoring a sequence we cannot read.
                    .value_or(ApplyResult::Invalid);
            }

            // The sub-functions a shell's prompt emits at every prompt. A notification for either would
            // pop up each time the prompt is drawn, so even a malformed one is rejected rather than shown.
            if (firstField == "9")
            {
                auto const path =
                    value.size() > 2 ? std::string_view { value }.substr(2) : std::string_view {};
                return conEmuWorkingDirectory(path)
                    .transform([&](std::string const& directory) {
                        screen.setCurrentWorkingDirectory(directory);
                        return ApplyResult::Ok;
                    })
                    .value_or(ApplyResult::Invalid);
            }
            if (firstField == "12")
            {
                // ConEmu: "treat current cursor position as prompt start" -- OSC 133;A, as Ghostty reads it.
                screen.processShellIntegration("A");
                return ApplyResult::Ok;
            }

            // Simple notification: the payload is the notification message
            terminal.notify(string("ConEmu"), string(value));
            return ApplyResult::Ok;
        }

        /// OSC 99 — Kitty Desktop Notification protocol.
        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult DESKTOPNOTIFY(Sequence const& seq, Terminal& terminal)
        {
            auto const& value = seq.intermediateCharacters();
            terminal.desktopNotificationManager().handleOSC99(value, terminal);
            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult SETCWD(Sequence const& seq, Screen& screen)
        {
            string const& url = seq.intermediateCharacters();
            screen.setCurrentWorkingDirectory(url);
            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult CAPTURE(Sequence const& seq, Terminal& terminal)
        {
            // CSI Mode ; [; Count] t
            //
            // Mode: 0 = physical lines
            //       1 = logical lines (unwrapped)
            //
            // Count: number of lines to capture from main page aera's bottom upwards
            //        If omitted or 0, the main page area's line count will be used.

            auto mode = CaptureLineMode::Physical;
            switch (seq.paramOr(0, 0))
            {
                case 0: mode = CaptureLineMode::Physical; break;
                case 1: mode = CaptureLineMode::Logical; break;
                default: return ApplyResult::Invalid;
            }

            auto const lineCount = LineCount(seq.paramPositiveOr(1, *terminal.pageSize().lines));

            terminal.requestCaptureBuffer(lineCount, mode);

            return ApplyResult::Ok;
        }

        /// The confidence tests DECTST can be asked to run, and what each means here.
        ///
        /// Adding a test is adding a row. @see documentation::DECTST.
        struct ConfidenceTest
        {
            unsigned id;

            /// Whether running it resets the terminal.
            ///
            /// True only for the power-up self test: it is a *power-up*, and that is the one effect of
            /// any of these tests a program can observe. The rest loop data back through an RS-232
            /// port, a printer port, a modem's control lines or a parallel port -- hardware a software
            /// terminal does not have, so there is nothing to drive and nothing that can fail.
            bool resetsTerminal;
        };

        constexpr auto ConfidenceTests = std::array {
            ConfidenceTest { .id = 0, .resetsTerminal = true },  // all tests -- includes the power-up one
            ConfidenceTest { .id = 1, .resetsTerminal = true },  // power-up self test
            ConfidenceTest { .id = 2, .resetsTerminal = false }, // RS-232 data loopback
            ConfidenceTest { .id = 3, .resetsTerminal = false }, // printer port loopback
            ConfidenceTest { .id = 4, .resetsTerminal = false }, // speed select and speed indicator
            ConfidenceTest { .id = 5, .resetsTerminal = false }, // reserved -- no action
            ConfidenceTest { .id = 6, .resetsTerminal = false }, // RS-232 modem control line loopback
            ConfidenceTest { .id = 7, .resetsTerminal = false }, // EIA-423 port loopback
            ConfidenceTest { .id = 8, .resetsTerminal = false }, // parallel port loopback
            ConfidenceTest { .id = 9, .resetsTerminal = false }, // repeat (loop on) the other tests
        };

        /// The Ps1 values that mean "invoke the tests named by the rest of the parameters".
        ///
        /// Two, because the sequence changed shape between generations: a VT100 invokes with 2, a VT510
        /// and later with 4. Both are honoured -- a terminal reporting VT525 is still driven by
        /// VT100-era software, and vttest sends the VT100 form to every terminal it meets.
        constexpr auto ConfidenceTestInvokeOpcodes = std::array { 2U, 4U };

        /// DECTST: runs the built-in confidence tests.
        ///
        /// Every test passes -- there is no hardware here to fail one -- and a failure would be
        /// reported by drawing a diagnostic code rather than by replying, so a terminal that passes
        /// writes nothing. @see documentation::DECTST.
        ApplyResult invokeConfidenceTest(Sequence const& seq, Terminal& terminal)
        {
            auto const invoke = seq.paramOr(0, 0U);
            if (std::ranges::find(ConfidenceTestInvokeOpcodes, invoke) == ConfidenceTestInvokeOpcodes.end())
                return ApplyResult::Invalid;

            // No test named means no test run: DECTST invokes what it is asked for, and `CSI 2 y` asks
            // for nothing. (Ps2 defaults to 0 -- "all tests" -- only when it is present and empty.)
            auto reset = false;
            for (auto const i: std::views::iota(size_t { 1 }, seq.parameterCount()))
            {
                auto const requested = seq.paramOr(i, 0U);
                // `auto const`, not `auto const*`: libstdc++'s array iterator is a raw pointer but
                // MSVC's is a class type. @see setDynamicColorCommand in primitives.h.
                auto const test = std::ranges::find(
                    ConfidenceTests, requested, [](ConfidenceTest const& t) { return t.id; });
                if (test == ConfidenceTests.end())
                    return ApplyResult::Invalid;
                reset = reset || test->resetsTerminal;
            }

            // Deferred to after the whole string is validated, so that an invalid test later in the
            // string cannot leave the terminal half-reset by an earlier valid one.
            if (reset)
                terminal.hardReset();

            return ApplyResult::Ok;
        }

        ApplyResult setTitleModes(Sequence const& seq, Terminal& terminal, bool enable)
        {
            // XTSMTITLE (`CSI > Ps t`, enable) and XTRMTITLE (`CSI > Ps T`, disable): each parameter names
            // a title-mode feature (0..3); an out-of-range parameter is ignored, matching xterm's
            // ValidTitleMode() guard. With no parameters at all, xterm resets every title mode to its
            // default (all disabled) -- for XTSMTITLE and XTRMTITLE alike.
            if (seq.parameterCount() == 0)
            {
                terminal.resetTitleModes();
                return ApplyResult::Ok;
            }

            for (auto const i: std::views::iota(size_t { 0 }, seq.parameterCount()))
            {
                auto const value = seq.param<unsigned>(i);
                if (value < TitleModeFeatureCount)
                    terminal.setTitleModeFeature(static_cast<TitleModeFeature>(value), enable);
            }

            return ApplyResult::Ok;
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult HYPERLINK(Sequence const& seq, Screen& screen)
        {
            auto const& value = seq.intermediateCharacters();
            // hyperlink_OSC ::= OSC '8' ';' params ';' URI
            // params := pair (':' pair)*
            // pair := TEXT '=' TEXT
            if (auto const pos = value.find(';'); pos != Sequence::Intermediaries::npos)
            {
                auto const paramsStr = value.substr(0, pos);
                auto const params = parseSubParamKeyValuePairs(paramsStr);

                auto id = string {};
                if (auto const p = params.find("id"); p != params.end())
                    id = p->second;

                if (pos + 1 != value.size())
                    screen.hyperlink(std::move(id), value.substr(pos + 1));
                else
                    screen.hyperlink(std::move(id), string {});

                return ApplyResult::Ok;
            }
            else
                screen.hyperlink(string {}, string {});

            return ApplyResult::Ok;
        }

        ApplyResult saveDECModes(Sequence const& seq, Terminal& terminal)
        {
            vector<DECMode> modes;
            for (size_t i = 0; i < seq.parameterCount(); ++i)
                if (optional<DECMode> mode = fromDECModeNum(seq.param(i)); mode.has_value())
                    modes.push_back(mode.value());
            terminal.saveModes(modes);
            return ApplyResult::Ok;
        }

        ApplyResult restoreDECModes(Sequence const& seq, Terminal& terminal)
        {
            vector<DECMode> modes;
            for (size_t i = 0; i < seq.parameterCount(); ++i)
                if (optional<DECMode> mode = fromDECModeNum(seq.param(i)); mode.has_value())
                    modes.push_back(mode.value());
            terminal.restoreModes(modes);
            return ApplyResult::Ok;
        }

        /// XTWINOPS (`CSI Ps ; Ps ; Ps t`) -- the window manipulation and window report operations.
        ///
        /// The operation is named by the *first* parameter, and each operation reads the parameters that
        /// follow it. Dispatching on the parameter *count* first -- as this used to -- reads
        /// `CSI 4 ; 100 t` (resize to a height of 100 pixels) as "resize to the display's size", because
        /// that sequence happens to carry two parameters rather than three.
        ///
        /// @see xterm's ctlseqs, "Window manipulation".
        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult WINDOWMANIP(Sequence const& seq, Terminal& terminal)
        {
            // "Omitted parameters reuse the current height or width. Zero parameters use the display's
            // height or width." -- xterm's ctlseqs. So a dimension has three readings, not two, and the
            // display's size reaches the terminal only through the frontend. @see Terminal::windowState().
            auto const dimension = [&](size_t index, unsigned current, unsigned display) {
                auto const value = seq.paramOpt<unsigned>(index);
                if (!value.has_value())
                    return current;
                return *value != 0 ? *value : display;
            };

            switch (seq.paramOr(0, 0))
            {
                case 1: // De-iconify.
                    terminal.requestWindowIconify(false);
                    return ApplyResult::Ok;
                case 2: // Iconify.
                    terminal.requestWindowIconify(true);
                    return ApplyResult::Ok;
                case 3: // Move the window's top-left corner to [x, y].
                    terminal.requestWindowMove(
                        WindowPosition { .x = seq.paramOr<int>(1, 0), .y = seq.paramOr<int>(2, 0) });
                    return ApplyResult::Ok;
                case 4: { // Resize the text area, in pixels.
                    auto const current = terminal.pixelSize();
                    auto const display = terminal.screenPixelSize();
                    terminal.requestWindowResize(ImageSize {
                        Width::cast_from(dimension(2, unbox(current.width), unbox(display.width))),
                        Height::cast_from(dimension(1, unbox(current.height), unbox(display.height))),
                    });
                    return ApplyResult::Ok;
                }
                case 8: { // Resize the text area, in characters.
                    auto const current = terminal.pageSize();
                    auto const display = terminal.screenPageSize();
                    terminal.requestWindowResize(PageSize {
                        .lines =
                            LineCount::cast_from(dimension(1, unbox(current.lines), unbox(display.lines))),
                        .columns = ColumnCount::cast_from(
                            dimension(2, unbox(current.columns), unbox(display.columns))),
                    });
                    return ApplyResult::Ok;
                }
                case 9: // Maximize the window, or restore it.
                    if (auto const how = windowMaximizeOf(seq.paramOr(1, 0)); how.has_value())
                    {
                        terminal.requestWindowMaximize(*how);
                        return ApplyResult::Ok;
                    }
                    return ApplyResult::Invalid;
                case 10: // Full screen, or out of it.
                    if (auto const how = windowFullScreenOf(seq.paramOr(1, 0)); how.has_value())
                    {
                        terminal.requestWindowFullScreen(*how);
                        return ApplyResult::Ok;
                    }
                    return ApplyResult::Invalid;
                case 11: // Report whether the window is iconified.
                    terminal.reply("\033[{}t", terminal.windowState().iconified ? 2 : 1);
                    return ApplyResult::Ok;
                case 13: // Report the window's position.
                    terminal.reply("\033[3;{};{}t",
                                   terminal.windowState().position.x,
                                   terminal.windowState().position.y);
                    return ApplyResult::Ok;
                case 14: // Report the text area's size in pixels; `CSI 14 ; 2 t` the window's.
                    terminal.primaryScreen().requestPixelSize(
                        seq.paramOr(1, 0) == 2 ? RequestPixelSize::WindowArea : RequestPixelSize::TextArea);
                    return ApplyResult::Ok;
                case 15: // Report the screen's size in pixels.
                    terminal.primaryScreen().requestPixelSize(RequestPixelSize::ScreenArea);
                    return ApplyResult::Ok;
                case 16: // Report the cell's size in pixels.
                    terminal.primaryScreen().requestPixelSize(RequestPixelSize::CellArea);
                    return ApplyResult::Ok;
                case 18: // Report the text area's size in characters.
                    terminal.primaryScreen().requestCharacterSize(RequestPixelSize::TextArea);
                    return ApplyResult::Ok;
                case 19: // Report the screen's size in characters.
                    terminal.primaryScreen().requestCharacterSize(RequestPixelSize::ScreenArea);
                    return ApplyResult::Ok;
                case 20: // Report the icon's title, as OSC L <title> ST.
                    // The title is hex-encoded when the QueryHex title mode is active (XTSMTITLE).
                    terminal.reply("\033]L{}\033\\", terminal.encodeTitleForReport(terminal.iconTitle()));
                    return ApplyResult::Ok;
                case 21: // Report the window's title, as OSC l <title> ST.
                    terminal.reply("\033]l{}\033\\", terminal.encodeTitleForReport(terminal.windowTitle()));
                    return ApplyResult::Ok;
                case 22: // XTPUSHTITLE
                    if (auto const kinds = titleKindsOf(seq.paramOr(1, 0)); kinds.has_value())
                    {
                        terminal.saveTitles(*kinds);
                        return ApplyResult::Ok;
                    }
                    return ApplyResult::Invalid;
                case 23: // XTPOPTITLE
                    if (auto const kinds = titleKindsOf(seq.paramOr(1, 0)); kinds.has_value())
                    {
                        terminal.restoreTitles(*kinds);
                        return ApplyResult::Ok;
                    }
                    return ApplyResult::Invalid;
                default:
                    // DECSLPP: an operation of 24 or more sets the page's length to that many lines. It
                    // shares its final byte with XTWINOPS, and xterm resolves the collision exactly here
                    // -- by the value of the first parameter.
                    if (auto const lines = seq.paramOr(0, 0); lines >= 24)
                    {
                        terminal.requestWindowResize(
                            PageSize { .lines = LineCount::cast_from(lines),
                                       .columns = terminal.totalPageSize().columns });
                        return ApplyResult::Ok;
                    }
                    return ApplyResult::Unsupported;
            }
        }

        // NOLINTNEXTLINE(readability-identifier-naming): VT mnemonic, spelled as the standard does.
        ApplyResult XTSMGRAPHICS(Sequence const& seq, Screen& screen)
        {
            auto const pi = seq.param<unsigned>(0);
            auto const pa = seq.param<unsigned>(1);
            auto const pv = seq.paramOr<unsigned>(2, 0);
            auto const pu = seq.paramOr<unsigned>(3, 0);

            auto const item = [&]() -> optional<XtSmGraphics::Item> {
                switch (pi)
                {
                    case 1: return XtSmGraphics::Item::NumberOfColorRegisters;
                    case 2: return XtSmGraphics::Item::SixelGraphicsGeometry;
                    case 3: return XtSmGraphics::Item::ReGISGraphicsGeometry;
                    default: return nullopt;
                }
            }();
            if (!item.has_value())
                return ApplyResult::Invalid;

            auto const action = [&]() -> optional<XtSmGraphics::Action> {
                switch (pa)
                {
                    case 1: return XtSmGraphics::Action::Read;
                    case 2: return XtSmGraphics::Action::ResetToDefault;
                    case 3: return XtSmGraphics::Action::SetToValue;
                    case 4: return XtSmGraphics::Action::ReadLimit;
                    default: return nullopt;
                }
            }();
            if (!action.has_value())
                return ApplyResult::Invalid;

            if (*item != XtSmGraphics::Item::NumberOfColorRegisters
                && *action == XtSmGraphics::Action::SetToValue && (!pv || !pu))
                return ApplyResult::Invalid;

            auto const value = [&]() -> XtSmGraphics::Value {
                using Action = XtSmGraphics::Action;
                switch (*action)
                {
                    case Action::Read:
                    case Action::ResetToDefault:
                    case Action::ReadLimit: return std::monostate {};
                    case Action::SetToValue:
                        return *item == XtSmGraphics::Item::NumberOfColorRegisters
                                   ? XtSmGraphics::Value { pv }
                                   : XtSmGraphics::Value { ImageSize { Width(pv), Height(pu) } };
                }
                return std::monostate {};
            }();

            screen.smGraphics(*item, *action, value);

            return ApplyResult::Ok;
        }
    } // namespace
} // namespace impl
// }}}

void Screen::executeControlCode(char controlCode)
{
    ZoneScoped;
#ifdef LIBTERMINAL_LOG_TRACE
    // Flush any pending text trace before processing the control code.
    // Without this, when the parser's bulk text optimization processes
    // text → C0 → text inline (without leaving Ground state), writeTextEnd()
    // is never called, causing gaps in the trace log.
    writeTextEnd();
    if (vtTraceSequenceLog)
        vtTraceSequenceLog()(
            "control U+{:02X} ({})", controlCode, toString(static_cast<ControlCode::C0>(controlCode)));
#endif

    _terminal->incrementInstructionCounter();
    if (_settings->sequences == SequenceAllowance::ServedTab && !servedTabExecutesControl(controlCode))
        return;
    switch (controlCode)
    {
        case 0x00: // NUL
            break;
        case BEL.finalSymbol: _terminal->bell(); break;
        case ENQ.finalSymbol:
            if (auto const& message = _terminal->answerback(); !message.empty())
                reply(message);
            break;
        case BS.finalSymbol: backspace(); break;
        case TAB.finalSymbol: moveCursorToNextTab(); break;
        case LF.finalSymbol: linefeed(); break;
        case VT.finalSymbol:
            // VT (Vertical Tab) and FF (Form Feed) are treated exactly like LF: xterm routes all three
            // through its index-with-optional-newline path, so they index and -- in linefeed mode (LNM)
            // -- also return the carriage. linefeed() is that shared path; a bare index() would skip
            // LNM's carriage return (as well as linefeed()'s BCE scroll and below-region page clamp).
            [[fallthrough]];
        case FF.finalSymbol: linefeed(); break;
        case LS1.finalSymbol: // (SO)
            // Invokes G1 character set into GL. G1 is designated by a select-character-set (SCS) sequence.
            _cursor.charsets.lockingShift(CharsetTable::G1);
            break;
        case LS0.finalSymbol: // (SI)
            // Invoke G0 character set into GL. G0 is designated by a select-character-set sequence (SCS).
            _cursor.charsets.lockingShift(CharsetTable::G0);
            break;
        case CR.finalSymbol: moveCursorToBeginOfLine(); break;
        case 0x37: saveCursor(); break;
        case 0x38: restoreCursor(); break;
        default:
            // if (VTParserLog)
            //     VTParserLog()("Unsupported C0 sequence: {}", core::escape((uint8_t) controlCode));
            break;
    }

    // A control code moves the cursor and scrolls the page just as a sequence does -- LF below a
    // scrolling region once walked the cursor clean off the page -- so it is held to the same
    // invariants. Compiled out unless CONTOUR_VERIFY_STATE.
    _terminal->verifyState();
}

void Screen::saveCursor()
{
    // https://vt100.net/docs/vt510-rm/DECSC.html
    _savedCursor = _cursor;
    _terminal->saveCursorPage();
}

void Screen::restoreCursor()
{
    // https://vt100.net/docs/vt510-rm/DECRC.html
    // Back to the page DECSC saved, then what DECSC saved there, restored on that page.
    auto& saved = _terminal->restoreCursorPage(*this);
    saved.restoreCursor(saved.savedCursorState());
}

void Screen::restoreCursor(Cursor const& savedCursor)
{
    // DECRC restores cursor state -- position, SGR, charsets, origin mode (DECOM), and the last-column
    // (wrap-pending) flag -- but NOT the autowrap mode (DECAWM): that is a terminal mode, not cursor
    // state (DEC STD 070), so a DECRC after a DECRESET DECAWM leaves autowrap off. Matches xterm.
    adoptCursor(savedCursor);
    _terminal->setMode(DECMode::Origin, savedCursor.originMode);
    verifyState();
}

void Screen::adoptCursor(Cursor const& cursor) noexcept
{
    _cursor = cursor;
    _cursor.position = clampCoordinate(_cursor.position);
    // Writing goes through the cached cursor line, which must follow the cursor to its row here.
    updateCursorIterator();
}

void Screen::reply(std::string_view text)
{
    _terminal->reply(text);
}

void Screen::processITerm2(std::string_view payload)
{
    // OSC 1337 carries several unrelated iTerm2 extensions, told apart by the text before the first
    // '=' (or the whole payload, for the ones that take no argument).
    if (payload == "Capabilities")
    {
        reportITerm2Capabilities();
        return;
    }

    if (payload.starts_with("File="))
        renderITerm2InlineImage(payload.substr(5));
    else if (payload.starts_with("SetUserVar="))
        setITerm2UserVar(payload.substr(11));
}

void Screen::setITerm2UserVar(std::string_view argument)
{
    // `SetUserVar=<name>=<base64 value>`: the value is base64 so that it may hold anything, ';' and BEL too.
    // A rejected argument is ignored, and so is one that no longer fits.
    auto assignment = decodeUserVar(argument, _terminal->userVarLimits());
    if (!assignment)
    {
        vtParserLog()("Ignoring SetUserVar: {}", toString(assignment.error()));
        return;
    }
    auto const name = assignment->name;
    if (_terminal->userVarChanged(std::move(*assignment)) == UserVarStorage::Dropped)
        vtParserLog()(
            "Ignoring SetUserVar {}: already {} variables", name, _terminal->userVarLimits().maxCount);
}

void Screen::reportITerm2Capabilities()
{
    // Only what Contour genuinely does. Advertising a capability we do not have would make an
    // application choose a path that then fails, which is worse than it choosing a lesser path.
    //
    // Codes and their value semantics are iTerm2's: T is a bitmask (2 = full 24-bit SGR sequences),
    // Sc a bitmask of the DECSCUSR shapes understood (1 = modes 1-4, 2 = modes 5-6, 4 = reset),
    // Uw the Unicode version the width tables come from, and Ts a bitmask (1 = title stacks,
    // 2 = title setting).
    auto capabilities = std::string {};
    capabilities += "T2";   // 24-bit colour, full sequences
    capabilities += "Cw";   // clipboard writable (OSC 52)
    capabilities += "Lr";   // DECSLRM
    capabilities += "M";    // mouse
    capabilities += "Sc7";  // DECSCUSR modes 1-6 plus reset
    capabilities += "U";    // basic Unicode
    capabilities += "Uw17"; // width tables from Unicode 17
    capabilities += "Ts3";  // title stacks and title setting
    capabilities += "B";    // bracketed paste
    capabilities += "F";    // focus reporting
    capabilities += "Gs";   // strikethrough
    capabilities += "Go";   // overline
    capabilities += "Sy";   // synchronized output (mode 2026)
    capabilities += "H";    // hyperlinks (OSC 8)
    capabilities += "No";   // notifications (OSC 99)
    capabilities += "Sx";   // sixel

    reply("\033]1337;Capabilities={}\a", capabilities);
}

void Screen::renderITerm2InlineImage(std::string_view arguments)
{
    // `File=key=value;...:<base64 data>`. The colon separates the arguments from the payload.
    auto const colon = arguments.find(':');
    if (colon == std::string_view::npos)
        return;

    auto const keyValues = arguments.substr(0, colon);
    auto const encoded = arguments.substr(colon + 1);

    auto widthCells = 0u;
    auto heightCells = 0u;
    auto inlineImage = false;

    for (size_t offset = 0; offset < keyValues.size();)
    {
        auto end = keyValues.find(';', offset);
        if (end == std::string_view::npos)
            end = keyValues.size();
        auto const pair = keyValues.substr(offset, end - offset);
        offset = end + 1;

        auto const equals = pair.find('=');
        if (equals == std::string_view::npos)
            continue;
        auto const key = pair.substr(0, equals);
        auto const value = pair.substr(equals + 1);

        // Only the cell-valued forms of width/height are honoured; the "10px" and "50%" forms would
        // each need their own unit handling and are simply left at "derive from the image".
        auto const cells = [](std::string_view text) -> unsigned {
            auto result = 0u;
            // from_chars takes a [first, last) range, not a NUL-terminated string.
            auto const* const first = text.data();
            auto const* const last = first + text.size();
            auto const [ptr, ec] = std::from_chars(first, last, result);
            return (ec == std::errc {} && ptr == last) ? result : 0u;
        };

        if (key == "width")
            widthCells = cells(value);
        else if (key == "height")
            heightCells = cells(value);
        else if (key == "inline")
            inlineImage = value == "1";
    }

    // Without inline=1 the payload is a file download, not something to draw. Contour does not save
    // files an application sends, so there is nothing to do.
    if (!inlineImage)
        return;

    auto const decoded = core::base64::decode(encoded);
    if (decoded.empty())
        return;

    // iTerm2 sends whole image files rather than raw pixels, so the format is whatever the file is;
    // PNG is the one Contour can decode.
    auto pixmap = Image::Data(decoded.begin(), decoded.end());

    // `width=`/`height=` are application-supplied cell counts with no relation to the image, and they
    // reach renderImage with autoScroll set -- whose remainder loop performs one linefeed() per row it
    // could not draw. Unclamped, `height=90000000` is ninety million linefeeds: the terminal wedges
    // and the scrollback is destroyed.
    (void) renderImage(
        ImageFormat::PNG,
        ImageSize {},
        std::move(pixmap),
        GridSize { .lines = LineCount::cast_from(clampToPage(heightCells, pageSize().lines)),
                   .columns = ColumnCount::cast_from(clampToPage(widthCells, pageSize().columns)) },
        ImageAlignment::TopStart,
        ImageResize::ResizeToFit,
        /*autoScroll*/ true,
        ImageCursorPolicy::BelowImage,
        ImageLayer::Above);
}

ApplyResult Screen::processPointerShape(std::string_view payload)
{
    using namespace pointer_shape;

    // `OSC 22 ; ST` is the documented reset: "Reset the pointer to default". Rejecting the empty
    // payload as malformed left an application-set shape in place with no way to put it back.
    if (payload.empty())
    {
        _terminal->resetPointerShape();
        return ApplyResult::Ok;
    }

    // "For set operations, the optional first char can be either `=` or omitted" -- so a leading
    // byte is only an operation when it actually names one. Consuming it unconditionally turned the
    // 'p' of the spec's own first example, `OSC 22 ; pointer`, into an unknown operation and the
    // whole sequence was rejected.
    auto const leading = static_cast<Operation>(payload.front());
    auto const namesOnly = leading == Operation::Query || leading == Operation::Set
                           || leading == Operation::Push || leading == Operation::Pop;
    auto const operation = namesOnly ? leading : Operation::Set;
    auto const names = namesOnly ? payload.substr(1) : payload;

    switch (operation)
    {
        case Operation::Query: {
            // Answer one value per queried name: `1` for a shape we can display, `0` for one we
            // cannot, and the actual CSS name for the three introspection pseudo-names. Answering
            // `1` for a shape we would not actually show would be a lie an application acts on.
            auto answers = std::string {};
            for (auto const& name: core::split(names, ','))
            {
                if (!answers.empty())
                    answers += ',';
                if (isSupportedName(name))
                    answers += '1';
                else if (name == "__current__")
                    answers += _terminal->pointerShape();
                else if (name == "__default__" || name == "__grabbed__")
                    answers += DefaultName;
                else
                    answers += '0';
            }
            reply("\033]22;{}\033\\", answers);
            return ApplyResult::Ok;
        }

        case Operation::Set:
        case Operation::Push: {
            // A list is pushed left to right, so the last name given ends up current.
            for (auto const& name: core::split(names, ','))
            {
                if (!isSupportedName(name))
                    continue;
                if (operation == Operation::Push)
                    _terminal->pushPointerShape(std::string(name));
                else
                    _terminal->setPointerShape(std::string(name));
            }
            return ApplyResult::Ok;
        }

        case Operation::Pop: _terminal->popPointerShape(); return ApplyResult::Ok;
    }

    return ApplyResult::Invalid;
}

ApplyResult Screen::processKittyClipboard(std::string_view payload)
{
    using namespace kitty_clipboard;

    auto const parsed = parsePacket(payload);
    if (!parsed)
        return ApplyResult::Invalid;
    auto const& packet = *parsed;

    // The protocol answers `type=<the type asked about>:status=<code>`. Putting the status in the
    // `type=` slot -- and inventing an `id=` key the protocol does not define -- meant no conforming
    // client could parse any reply this terminal sent.
    // A status is reported against the TRANSMISSION, not against whichever packet happened to carry
    // the failure: the spec's shapes are `type=read:status=...` and `type=write:status=...`, and the
    // wdata/walias packets are steps within a write.
    auto const responseType = packet.type == PacketType::Read ? PacketType::Read : PacketType::Write;
    auto const respond = [&](std::string_view status) {
        reply("\033]5522;type={}:status={}\033\\", kitty_clipboard::typeName(responseType), status);
    };

    switch (packet.type)
    {
        case PacketType::Read: {
            // The frontend hands back the clipboard only, and the spec's answer for a location it cannot
            // serve is ENOSYS -- not silently using the system clipboard instead.
            if (packet.location == Location::PrimarySelection)
            {
                respond("ENOSYS");
                return ApplyResult::Ok;
            }

            auto const requested = core::base64::decode(packet.payload);

            // A payload of a single period asks which MIME types are on the clipboard. The spec
            // serves that WITHOUT a permission prompt, so that a client is not prompted twice: once
            // to discover the types and again to read them. Running it through the supported-type
            // check refused it, which is the one answer the form cannot mean.
            if (requested == ".")
            {
                respond("OK");
                reply("\033]5522;type=read:status=DATA:mime={};\033\\",
                      core::base64::encode(std::string_view { "text/plain" }));
                respond("DONE");
                return ApplyResult::Ok;
            }

            // Reading the clipboard lets an application exfiltrate whatever the user last copied,
            // so it is gated by the same setting OSC 52 reads are. The TARGETS probe above is
            // deliberately answered first: it reveals only which types exist, not their contents.
            if (!_terminal->settings().allowClipboardRead)
            {
                respond("EPERM");
                return ApplyResult::Ok;
            }

            // The payload lists the MIME types the application will accept. If none of them is one
            // this terminal can produce, say so rather than sending text under a type it did not ask
            // for.
            auto accepted = false;
            for (auto const& mimeType: core::split(requested, ' '))
                if (isSupportedMimeType(mimeType))
                    accepted = true;
            if (!requested.empty() && !accepted)
            {
                respond("ENOSYS");
                return ApplyResult::Ok;
            }

            // The protocol has its own reply shape: an OK, then one or more DATA packets per MIME
            // type carrying a base64 mime and base64 data, then DONE. Delegating to OSC 52 sent a
            // reply in a different protocol entirely.
            //
            // The data is chunked at 4096 bytes BEFORE encoding, as the spec requires: a client with
            // a bounded OSC buffer truncates or drops a single oversized packet, and a copied log
            // tail reaches hundreds of KiB routinely.
            auto const content = _terminal->clipboardContent();
            auto const mime = core::base64::encode(std::string_view { "text/plain" });
            respond("OK");
            for (size_t offset = 0; offset < content.size(); offset += kitty_clipboard::ReadChunkSize)
            {
                auto const chunk =
                    std::string_view { content }.substr(offset, kitty_clipboard::ReadChunkSize);
                reply("\033]5522;type=read:status=DATA:mime={};{}\033\\",
                      mime,
                      core::base64::encode(chunk.begin(), chunk.end()));
            }
            respond("DONE");
            return ApplyResult::Ok;
        }

        case PacketType::Write:
            // Only the frontend knows whether the desktop has a primary selection, and this protocol must
            // answer ENOSYS where it has none, not DONE for a write that never landed -- nor quietly write
            // the clipboard instead. OSC 52's `p`, which answers nothing, is the way to the primary
            // selection.
            if (packet.location == Location::PrimarySelection)
            {
                respond("ENOSYS");
                return ApplyResult::Ok;
            }

            // A write opens a transmission; the data arrives in the wdata packets that follow. The
            // protocol has the terminal answer only once the transmission ENDS, so there is no reply
            // here -- an extra unsolicited packet is one a strict client is not expecting.
            _terminal->kittyClipboardWrite().clear();
            _terminal->kittyClipboardWriteOpen() = true;
            return ApplyResult::Ok;

        case PacketType::WriteAlias:
            // Aliases map other MIME names onto one this terminal understands. Contour's clipboard
            // is text, so there is nothing to map them onto and nothing to record.
            return ApplyResult::Ok;

        case PacketType::WriteData: {
            if (!_terminal->kittyClipboardWriteOpen())
                return ApplyResult::Invalid;

            if (!isSupportedMimeType(packet.mimeType))
            {
                // Refuse rather than accept and drop: an application told its data was stored, which
                // then reads back something else, is worse off than one told no.
                _terminal->kittyClipboardWriteOpen() = false;
                _terminal->kittyClipboardWrite().clear();
                respond("ENOSYS");
                return ApplyResult::Ok;
            }

            // An empty chunk is the end-of-transmission marker.
            if (packet.payload.empty())
            {
                _terminal->copyToClipboard(
                    _terminal->kittyClipboardWrite(), ClipboardWriter::Program, ClipboardTarget::Clipboard);
                _terminal->kittyClipboardWrite().clear();
                _terminal->kittyClipboardWriteOpen() = false;
                respond("DONE");
                return ApplyResult::Ok;
            }

            // The stream is attacker-controlled and is only flushed by the empty end-of-transmission
            // chunk, so one that never sends it would grow this buffer until the process is killed.
            // Abandon the whole transmission rather than truncate it: a partial clipboard is not the
            // data the application asked to store. @see kitty_graphics::MaxChunkedPayloadSize, which
            // bounds the other chunked protocol the same way.
            auto const decoded = core::base64::decode(packet.payload);
            if (_terminal->kittyClipboardWrite().size() + decoded.size() > MaxClipboardWriteSize)
            {
                _terminal->kittyClipboardWriteOpen() = false;
                _terminal->kittyClipboardWrite().clear();
                _terminal->kittyClipboardWrite().shrink_to_fit();
                respond("EIO");
                return ApplyResult::Ok;
            }

            _terminal->kittyClipboardWrite() += decoded;
            return ApplyResult::Ok;
        }
    }

    return ApplyResult::Unsupported;
}

namespace
{
    /// The per-cell sizing a parsed `OSC 66` request asks for.
    ///
    /// The block's extent in cells comes from `s` alone; `n`/`d`/`v`/`h` change only how the glyph is
    /// drawn inside it, which is why they travel together but are stored apart.
    [[nodiscard]] CellScale cellScaleOf(text_sizing::Request const& request) noexcept
    {
        return CellScale { .scale = request.scale,
                           .numerator = request.numerator,
                           .denominator = request.denominator,
                           .verticalAlignment = request.verticalAlignment,
                           .horizontalAlignment = request.horizontalAlignment };
    }
} // namespace

ApplyResult Screen::processTextSizing(std::string_view payload)
{
    auto const parsed = text_sizing::parseRequest(payload);
    if (!parsed)
        return ApplyResult::Invalid;
    auto const& request = *parsed;

    if (request.text.empty())
        return ApplyResult::Ok;

    // An explicit `w` states the size the application wants regardless of what the text measures, so
    // the whole run becomes ONE cell block of that width. Without it, each cluster the text would
    // normally occupy becomes a `scale`-wide block of its own.
    if (request.width != 0)
    {
        auto const codepoints = unicode::convert_to<char32_t>(request.text);

        // The whole run is stored as ONE cell's grapheme cluster, so it can be no longer than a
        // cluster may be. Writing it anyway put the first MaxGraphemeClusterSize codepoints on
        // screen and dropped the rest on the floor -- appendCodepointToCluster() simply stops --
        // while the block went on claiming its full `scale * width` columns as though it held the
        // whole text. That is different text from the text the application asked for, arrived at
        // silently, which is precisely why a block too wide for the line is dropped rather than
        // clipped. Refusing is at least visible: the sequence is logged as invalid.
        if (codepoints.size() > MaxGraphemeClusterSize)
            return ApplyResult::Invalid;

        auto const columns = static_cast<uint8_t>(
            std::min<unsigned>(request.columnsFor(0), std::numeric_limits<uint8_t>::max()));
        writeSizedText(codepoints, columns, cellScaleOf(request));
        return ApplyResult::Ok;
    }

    // No explicit width: measure each grapheme cluster and scale it.
    auto segmenter = unicode::utf8_grapheme_segmenter(request.text);
    for (auto const& cluster: segmenter)
    {
        auto const natural = unicode::grapheme_cluster_width(cluster);
        auto const columns = static_cast<uint8_t>(
            std::min<unsigned>(request.columnsFor(natural), std::numeric_limits<uint8_t>::max()));
        writeSizedText(cluster, columns, cellScaleOf(request));
    }
    return ApplyResult::Ok;
}

std::optional<MulticellBlock> Screen::multicellBlockAt(CellLocation position) const noexcept
{
    // A line carrying a block is never trivial -- its cells hold continuation flags and a scale --
    // so a trivial line answers "no block here" without touching per-cell storage it does not have.
    auto const continuesInto = [this](CellLocation loc, CellFlag flag) noexcept {
        auto const& line = grid().lineAt(loc.line);
        return !line.isTrivialBuffer()
               && ConstCellProxy(line.storage(), unbox<size_t>(loc.column)).isFlagEnabled(flag);
    };

    // Walk to the block's head: up while this cell continues a block above, then left while it
    // continues one to its left. The axes are independent -- every column of a scaled block's
    // second row carries the vertical flag.
    // The walk stops at the first line the grid HAS, which is the top of the scrollback -- not at
    // line 0. Grid lines run negative into history, so bounding at 0 made the walk a no-op for every
    // block that had scrolled off the page: its continuation rows then reported themselves as heads,
    // which is empty, and the block stopped being drawn or erased as a whole.
    auto const topLine = -boxed_cast<LineOffset>(grid().historyLineCount());
    auto origin = position;
    while (origin.line > topLine && continuesInto(origin, CellFlag::MulticellContinuation))
        --origin.line;
    while (origin.column > ColumnOffset(0) && continuesInto(origin, CellFlag::WideCharContinuation))
        --origin.column;

    auto const& headLine = grid().lineAt(origin.line);
    if (headLine.isTrivialBuffer())
        return std::nullopt;

    auto const head = ConstCellProxy(headLine.storage(), unbox<size_t>(origin.column));
    auto const columns = std::max(1, static_cast<int>(head.width()));
    auto const rows = std::max(1, static_cast<int>(head.scale()));
    if (columns == 1 && rows == 1)
        return std::nullopt;

    return MulticellBlock { .origin = origin, .columns = columns, .rows = rows };
}

template <typename Visitor>
void Screen::forEachCellOf(MulticellBlock const& block, Visitor visit)
{
    // The extent to erase is the BLOCK's, so the only legitimate bound on it is the page. Stopping at
    // lastWritableColumn() bounded the erase by the cursor's margins instead: a block reaching past
    // the current right margin -- trivially arranged by writing it, then narrowing the margins with
    // DECLRMM -- was destroyed only up to that margin, and every column beyond it kept its
    // continuation flag and its scale while the head that explained them was gone. Those are exactly
    // the orphans this function exists to prevent, created by the cleanup itself.
    auto const lastColumn = boxed_cast<ColumnOffset>(pageSize().columns) - 1;
    for (auto const row: std::views::iota(0, block.rows))
    {
        auto const lineOffset = block.origin.line + LineOffset::cast_from(row);
        if (lineOffset >= boxed_cast<LineOffset>(pageSize().lines))
            break;
        // changingLineAt, because multicellBlockAt() deliberately walks up into the SCROLLBACK to
        // find a block's head (its top row may have scrolled off while a continuation row is still
        // on the page). A history row mutated through plain lineAt() marks itself dirty but arms
        // no history floor, so finalizeRevisions() never reaches it: the erase then never reported
        // to a daemon-attached client, which kept rendering the destroyed top half of the block in
        // its scrollback for good, while the local window showed it correctly.
        auto& target = grid().changingLineAt(lineOffset);
        for (auto const i: std::views::iota(0, block.columns))
        {
            auto const column = block.origin.column + ColumnOffset::cast_from(i);
            if (column > lastColumn)
                break;
            visit(target.useCellAt(column));
        }
    }
}

void Screen::eraseMulticellBlockAt(CellLocation position)
{
    // Half a glyph is not a thing that can be drawn, so touching any part of a block destroys all of
    // it. kitty's nuke_multicell_char_at() does the same.
    if (auto const block = multicellBlockAt(position))
        forEachCellOf(*block, [this](CellProxy cell) { cell.reset(_cursor.graphicsRendition); });
}

void Screen::eraseTextAt(CellLocation position)
{
    auto cell = at(position);
    if (cellCouldBelongToMulticell(cell))
        if (auto const block = multicellBlockAt(position))
            forEachCellOf(*block, [](CellProxy part) { part.resetKeepingImage(); });
    cell.resetKeepingImage();
}

bool Screen::cellCouldBelongToMulticell(ConstCellProxy cell) noexcept
{
    // The three states multicellBlockAt()'s walk can start from: a cell continuing a block above it,
    // one continuing a block to its left, or a head that is itself more than one cell. Anything else
    // stands alone, and the walk would only confirm as much -- at the cost of several out-of-line
    // Grid::lineAt() calls, which is why this exists to be asked first.
    return cell.isFlagEnabled(CellFlag::MulticellContinuation)
           || cell.isFlagEnabled(CellFlag::WideCharContinuation) || cell.width() > 1 || cell.scale() > 1;
}

void Screen::eraseMulticellBlocksInRange(LineOffset line, ColumnOffset from, ColumnOffset to)
{
    // Only an inflated line can carry a block: the flags and the scale that make one are per-cell
    // state a trivial line does not have.
    auto const& target = grid().lineAt(line);
    if (target.isTrivialBuffer())
        return;

    if (to < from)
        return;

    // Ask the cheap question per column and the expensive one only where it can be answered yes. The
    // guard above only excludes lines that are blank or uniformly attributed, so every line carrying
    // a colored prompt reaches here -- and a full-width walk of multicellBlockAt() per column would
    // put an order of magnitude more work in front of an erase than the erase itself.
    //
    // The scan cannot be shortened to the line's `usedColumns`: a block's continuation rows are
    // written with reset(), which stores no codepoint, so a row carrying nothing but continuations
    // reports none of its columns as used -- and those are exactly the cells that must be erased.
    for (auto const column: std::views::iota(*from, *to + 1))
    {
        auto const location = CellLocation { .line = line, .column = ColumnOffset(column) };
        if (cellCouldBelongToMulticell(ConstCellProxy(target.storage(), static_cast<size_t>(column))))
            eraseMulticellBlockAt(location);
    }
}

void Screen::eraseMulticellBlockAcross(LineOffset line, ColumnOffset column)
{
    if (column <= ColumnOffset(0) || column >= boxed_cast<ColumnOffset>(pageSize().columns))
        return;
    auto const& target = grid().lineAt(line);
    if (target.isTrivialBuffer())
        return;
    if (ConstCellProxy(target.storage(), unbox<size_t>(column)).isFlagEnabled(CellFlag::WideCharContinuation))
        eraseMulticellBlockAt({ .line = line, .column = column });
}

void Screen::eraseMulticellBlocksCutByShift(LineOffset line,
                                            ColumnOffset from,
                                            ColumnOffset to,
                                            ColumnOffset cut)
{
    auto const& target = grid().lineAt(line);
    if (target.isTrivialBuffer())
        return;

    for (auto const edge: { from, cut, to + 1 })
        eraseMulticellBlockAcross(line, edge);

    // Columns through the same cheap screen as eraseMulticellBlocksInRange().
    for (auto const column: std::views::iota(*from, *to + 1))
    {
        auto const cell = ConstCellProxy(target.storage(), static_cast<size_t>(column));
        if (cell.scale() > 1 || cell.isFlagEnabled(CellFlag::MulticellContinuation))
            eraseMulticellBlockAt({ .line = line, .column = ColumnOffset(column) });
    }
}

void Screen::eraseCutWideCharAt(LineOffset line, ColumnOffset edge)
{
    auto& target = grid().lineAt(line);
    if (target.isTrivialBuffer())
        return;

    auto const columns = boxed_cast<ColumnOffset>(pageSize().columns);
    // Not the lower rows of a block of several, which is copied with its scale, as it is. @see copyArea
    auto const continues = [&](ColumnOffset column) {
        return column < columns && target.useCellAt(column).isFlagEnabled(CellFlag::WideCharContinuation)
               && !target.useCellAt(column).isFlagEnabled(CellFlag::MulticellContinuation);
    };
    auto const resetCells = [&](ColumnOffset first, ColumnOffset last) {
        for (auto const column: std::views::iota(*first, *last))
            target.useCellAt(ColumnOffset(column)).reset(_cursor.graphicsRendition);
    };

    auto head = edge;
    while (head > ColumnOffset(0) && (head == edge || continues(head)))
        --head;
    auto const cell = target.useCellAt(head);
    if (head < edge && (cell.scale() > 1 || cell.isFlagEnabled(CellFlag::MulticellContinuation)))
        return;

    // Whole, or cut: either half goes when the other is not there.
    auto const headReachesOver = head < edge && head + ColumnOffset::cast_from(cell.width()) > edge;
    if (headReachesOver == continues(edge))
        return;
    if (headReachesOver)
        resetCells(head, edge);
    else
    {
        auto end = edge;
        while (continues(end))
            ++end;
        resetCells(edge, end);
    }
}

void Screen::writeSizedText(std::u32string_view codepoints, uint8_t columns, CellScale const& cellScale)
{
    // The run has to fit one cell's grapheme cluster, because that is where it is stored. Checked on
    // entry, before any of the scrolling and erasing below has happened -- @see processTextSizing,
    // which refuses a run it cannot hold rather than putting a shortened one on screen.
    Require(codepoints.size() <= MaxGraphemeClusterSize);

    if (columns == 0)
        return;

    // This is a second entry point into writing text, parallel to writeTextInternal, so it owes the
    // same prologue: a wrap deferred by the PREVIOUS character is still outstanding and has to be
    // taken first. Skipping it let a one-column block overwrite the character sitting in the last
    // column -- the relocation test below compares the block's own extent against the margin and a
    // one-column block always fits -- and left wrapPending set, so every following block clobbered
    // that same cell. Wider blocks did move, but via linefeed(), which does not mark the line
    // Wrappable|Wrapped the way a real deferred wrap does, so reflow and selection then treated it
    // as a hard newline.
    crlfIfWrapPending();

    // A block wider than the line can never be placed, so it is dropped rather than clipped -- a
    // clipped block is a different size from the one the application asked for. kitty drops it too.
    auto const lineWidth = lastWritableColumn() - margin().horizontal.from + 1;
    if (ColumnOffset::cast_from(columns) > lineWidth)
        return;

    // A block that merely does not fit *here* moves rather than splits. With autowrap it goes to the
    // next line; without it, it is placed flush against the right edge, which is what kitty's
    // move_cursor_past_multicell() does when DECAWM is off.
    if (_cursor.position.column + ColumnOffset::cast_from(columns - 1) > lastWritableColumn())
    {
        if (_terminal->isModeEnabled(DECMode::AutoWrap))
            linefeed(margin().horizontal.from);
        else
            _cursor.position.column = lastWritableColumn() - ColumnOffset::cast_from(columns - 1);
    }

    if (codepoints.empty())
        return;

    // A block `scale` cells tall needs that many rows BELOW the cursor. When they are not there the
    // page SCROLLS to make room, exactly as it would for text running off the bottom -- the block is
    // not clipped.
    //
    // This is the overwhelmingly common case, not an edge case: a terminal that has been printing
    // sits on its last line, so every block written by a program that has produced any output at all
    // arrives with no room beneath it. Clipping it left only the head row, and the head row is band
    // 0 -- the TOP slice of the glyph -- so all that reached the screen was a sliver of the glyph's
    // top edge, on one row, while the rest of the block did not exist to be drawn.
    //
    // kitty does the same in handle_fixed_width_multicell_command() (screen.c): it scrolls by the
    // shortfall and walks the cursor back up by as much.
    auto const height = LineCount::cast_from(std::max<uint8_t>(cellScale.scale, 1));
    if (height > LineCount(1))
    {
        // Scrolling can only make room while the cursor is INSIDE the scroll region: scrollUp moves
        // the region's rows, and the rows below it stay exactly where they are. Measuring the room
        // against the bottom margin regardless made `available` negative for a cursor beneath the
        // region, so the shortfall came out larger than the block itself and the region was scrolled
        // for a block whose rows were already free.
        auto const insideRegion =
            _cursor.position.line >= margin().vertical.from && _cursor.position.line <= margin().vertical.to;

        if (insideRegion)
        {
            // Taller than the scroll region can ever be: there is nowhere to put it, so it is dropped
            // whole rather than clipped -- a clipped block is a different size from the one asked for.
            if (height > margin().vertical.length())
                return;

            auto const available =
                LineCount::cast_from(margin().vertical.to - _cursor.position.line) + LineCount(1);
            if (height > available)
            {
                auto const shortfall = height - available;
                scrollUp(shortfall);
                // The cursor follows its content up. `currentLine()` reads a CACHED pointer, so
                // moving the cursor without refreshing it would write the block into the line the
                // cursor used to be on.
                _cursor.position.line -= LineOffset::cast_from(shortfall);
                updateCursorIterator();
            }
        }
        else
        {
            // Below the region there is nothing that can be scrolled into place, so the block is
            // dropped whole when the rows it needs are not already free -- the same answer given to a
            // block taller than the region itself.
            auto const bottom = boxed_cast<LineOffset>(pageSize().lines) - 1;
            if (height > LineCount::cast_from(bottom - _cursor.position.line) + LineCount(1))
                return;
        }
    }

    // A sized block is text, so insert mode applies to it as it does to every other write path:
    // writeCharToCurrentAndAdvance shifts the line right before writing, and applyClusterWidthChange
    // compensates for a cluster that grows.
    //
    // EVERY row the block claims shifts, not just its head: the loop below writes continuation cells
    // into each of them, so shifting only the head left the rows beneath to be overwritten -- the
    // very loss insert mode exists to prevent, fixed on one row out of the block's height.
    //
    // A tall block already sitting in the way cannot be shifted intact, so each is destroyed whole first --
    // which insertChars() does for itself, for every caller. @see eraseMulticellBlocksCutByShift.
    if (_terminal->isModeEnabled(AnsiMode::Insert))
    {
        for (auto const row: std::views::iota(0, static_cast<int>(unbox(height))))
        {
            auto const lineOffset = _cursor.position.line + LineOffset::cast_from(row);
            if (lineOffset >= boxed_cast<LineOffset>(pageSize().lines))
                break;

            insertChars(lineOffset, ColumnCount::cast_from(columns));
        }
    }

    // The cells this block is about to claim may already belong to blocks on screen -- a run that
    // wrapped lands on the very row the previous run's blocks reach down into. Each of those is
    // destroyed WHOLE before this one takes their space; overwriting only the cells that overlap
    // would leave the old block's head behind, still describing a body that is gone.
    //
    // This is the same rule the ordinary write path applies to the single cell it touches. @see
    // writeText. A block covers up to MaxWidth * MaxScale columns and MaxScale rows, so the walk is
    // bounded by the protocol, and it is reached only on an `OSC 66` write.
    auto const claimedTo =
        std::min(_cursor.position.column + ColumnOffset::cast_from(columns - 1), lastWritableColumn());
    for (auto const row: std::views::iota(0, static_cast<int>(std::max<uint8_t>(cellScale.scale, 1))))
    {
        auto const lineOffset = _cursor.position.line + LineOffset::cast_from(row);
        if (lineOffset >= boxed_cast<LineOffset>(pageSize().lines))
            break;
        eraseMulticellBlocksInRange(lineOffset, _cursor.position.column, claimedTo);
        notePlaceholderRowChanged(lineOffset);
    }

    auto& line = currentLine();
    auto cell = line.useCellAt(_cursor.position.column);
    cell.write(_cursor.graphicsRendition, codepoints[0], columns, _cursor.hyperlink);
    for (size_t i = 1; i < codepoints.size(); ++i)
        // The application stated this block's width explicitly; re-measuring the cluster would
        // silently overrule it. FirstCodepoint takes the codepoints and leaves the width write()
        // already set alone.
        (void) cell.appendCharacter(codepoints[i], ClusterWidthPolicy::FirstCodepoint);

    cell.setTextScale(cellScale);

    auto const sgr = _cursor.graphicsRendition.with(CellFlag::WideCharContinuation);
    for (uint8_t i = 1; i < columns; ++i)
    {
        auto continuation = line.useCellAt(_cursor.position.column + ColumnOffset::cast_from(i));
        continuation.reset(sgr, _cursor.hyperlink);
        continuation.setTextScale(cellScale);
    }

    // A scaled block is `scale` cells TALL as well as `columns` wide -- the first thing in this grid
    // that occupies more than one line. The rows beneath are claimed so that nothing else can be
    // written into them and so that erasing any part of the block finds the whole of it.
    for (uint8_t row = 1; row < cellScale.scale; ++row)
    {
        auto const lineOffset = _cursor.position.line + LineOffset::cast_from(row);
        if (lineOffset >= boxed_cast<LineOffset>(pageSize().lines))
            break;
        auto& below = grid().lineAt(lineOffset);
        for (uint8_t i = 0; i < columns; ++i)
        {
            auto continuation = below.useCellAt(_cursor.position.column + ColumnOffset::cast_from(i));
            continuation.reset(sgr.with(CellFlag::MulticellContinuation), _cursor.hyperlink);
            continuation.setTextScale(cellScale);
        }
    }

    _lastCursorPosition = _cursor.position;
    _terminal->markCellDirty(_cursor.position);

    // The cursor may not step past the last column -- verifyState() requires it to stay addressable.
    // A block ending exactly at the edge therefore leaves the cursor on the edge with the wrap
    // deferred, exactly as an ordinary write does. @see clearAndAdvance.
    auto const landing = _cursor.position.column + ColumnOffset::cast_from(columns);
    if (landing <= lastWritableColumn())
        _cursor.position.column = landing;
    else
    {
        _cursor.position.column = lastWritableColumn();
        if (_terminal->isModeEnabled(DECMode::AutoWrap))
            _cursor.wrapPending = true;
    }
}

void Screen::processAPC(std::string_view body)
{
    ZoneScoped;
    // APC carries application-defined protocols that share no grammar, so each is recognised by its
    // own introducer. 'G' is the kitty graphics protocol; anything else is not ours to interpret.
    if (body.empty() || body.front() != 'G' || _settings->sequences == SequenceAllowance::ServedTab)
        return;

    processKittyGraphics(body.substr(1));

    // Once here rather than at each path that starts, stops, re-arms or frees an animation: there are many,
    // and the terminal tells the display only when the deadline actually moved.
    publishKittyAnimationDue();
}

void Screen::replyKittyGraphics(kitty_graphics::Command const& command,
                                std::string_view status,
                                std::string_view keys)
{
    auto const isError = !status.starts_with("OK");
    if (command.quietAlways || (command.quietOnSuccess && !isError))
        return;

    // A command carrying no identity is never answered, not even its failure, as in kitty's
    // finish_command_response(): the application that sent it reads no reply, so one would land in
    // its input as typed keys.
    if (command.imageId == 0 && command.imageNumber == 0)
        return;

    // kitty puts the extra keys only on a success.
    auto const extra = isError ? std::string_view {} : keys;
    if (command.imageNumber != 0)
        reply("\033_Gi={},I={}{};{}\033\\", command.imageId, command.imageNumber, extra, status);
    else
        reply("\033_Gi={}{};{}\033\\", command.imageId, extra, status);
}

std::optional<std::string_view> Screen::validateKittyTransmission(
    kitty_graphics::Command const& command) noexcept
{
    using namespace kitty_graphics;

    // A raw pixel transmission has no header to carry its dimensions, so the control data must. PNG
    // is exempt: the file states its own size. Checked here rather than in the parser because a
    // continuation chunk legitimately carries no dimensions -- only the reassembled command has them.
    if (command.transmissionFormat() != Format::Png && (command.pixelWidth == 0 || command.pixelHeight == 0))
        return "EINVAL:missing image dimensions";

    return std::nullopt;
}

void Screen::updateKittyFragments(std::predicate<ImageFragment const&> auto const& selects,
                                  std::invocable<CellProxy&, ImageFragment const&> auto const& update,
                                  KittyScan scan)
{
    ++_kittyFragmentWalks;
    auto const firstLine = scan == KittyScan::PageAndHistory ? -unbox<int>(_grid.historyLineCount()) : 0;
    for (auto const line: std::views::iota(firstLine, *pageSize().lines))
    {
        // A blank line holds no cells, let alone a fragment, and reading a cell of one would
        // materialise it: every animation frame would inflate every empty line of the page.
        if (std::as_const(_grid).lineAt(LineOffset(line)).isBlank())
            continue;
        for (auto const column: std::views::iota(0, *pageSize().columns))
        {
            // Read first: only a cell the walk changes is handed out for writing, so a walk over the history
            // announces exactly the rows it changes (@see Grid::changingLineAt) to the delta stream.
            auto const fragment =
                ConstCellProxy(std::as_const(_grid).lineAt(LineOffset(line)).storage(), column)
                    .imageFragment();
            if (!fragment || !selects(*fragment))
                continue;
            auto& row = line < 0 ? _grid.changingLineAt(LineOffset(line)) : _grid.lineAt(LineOffset(line));
            auto cell = row.useCellAt(ColumnOffset(column));
            update(cell, *fragment);
            // Only the page is on display; a scrollback cell has nothing to repaint.
            if (line >= 0)
                _terminal->markCellDirty(
                    CellLocation { .line = LineOffset(line), .column = ColumnOffset(column) });
        }
    }
}

std::unordered_set<uint32_t> Screen::removeAllKittyPlacements()
{
    // Which kitty image each fragment shows, whichever of its frames the cells hold.
    auto owners = KittyFrameSwaps {};
    for (auto const imageId: _kittyImages | std::views::keys)
        addKittyFrameSwaps(owners, imageId, nullptr);

    // Only the fragments: the text sharing the cells is not the placement's to erase. And only those placed
    // at the cursor: a placeholder cell's picture is its virtual placement's, which `d=a` leaves alone, as
    // kitty's clear_filter_func_noncell does.
    auto unplaced = std::unordered_set<uint32_t> {};
    updateKittyFragments(
        [](ImageFragment const& fragment) {
            return fragment.rasterizedImage().origin() == ImageOrigin::Cursor;
        },
        [&](CellProxy& cell, ImageFragment const& fragment) {
            if (auto const owner = owners.find(fragment.rasterizedImage().imagePointer().get());
                owner != owners.end())
                unplaced.insert(owner->second.imageId);
            cell.clearImageFragment();
        },
        KittyScan::PageOnly);
    return unplaced;
}

std::expected<void, std::string_view> Screen::deleteKittyGraphics(kitty_graphics::Command const& command)
{
    // The CASE of `d=` decides how far the delete reaches: lower case removes placements and leaves
    // the transmitted data resident, upper case additionally frees it. Ignoring the distinction broke
    // the protocol's standard redraw idiom -- `a=d,d=a` to clear placements, then `a=p,i=1` to place
    // the image already transmitted -- because the data the re-placement needs had been destroyed.
    // An absent `d=` means `a`, as in kitty, where it is 0 on the wire too.
    auto const deleteTarget = command.deleteTarget != 0 ? command.deleteTarget : 'a';
    auto const freesData = static_cast<bool>(std::isupper(static_cast<unsigned char>(deleteTarget)));
    auto const target = static_cast<char>(std::tolower(static_cast<unsigned char>(deleteTarget)));

    auto const reach = freesData ? KittyDeleteReach::PlacementsAndData : KittyDeleteReach::Placements;
    auto const placementId = KittyPlacementId { command.placementId };

    switch (target)
    {
        case 'a': {
            auto const unplaced = removeAllKittyPlacements();
            if (!freesData)
                return {};
            // Only the images whose placements went, and only once none is left in the scrollback, as
            // kitty's free_only_matched has it: an image merely transmitted for a later `a=p` survives.
            // The frames go with the image they were composited from: they are full copies of it, and
            // far larger than the map holding them, so freeing the image without them reclaims almost
            // nothing.
            for (auto const imageId: unplaced)
            {
                // An image a virtual placement still shows is still in use, too.
                if (hasKittyPlacementOf(imageId) || _kittyVirtualPlacements.contains(imageId))
                    continue;
                freeKittyImage(imageId);
            }
            return {};
        }

        case 'i':
            // `d=i` with no `i=` names id 0 and so no image at all -- not every image.
            deleteKittyImages(std::array { command.imageId }, placementId, reach);
            return {};

        case 'n':
            // The newest image transmitted under that number, as kitty's img_by_client_number() finds it.
            deleteKittyImages(std::array { kittyImageIdOfNumber(command.imageNumber) }, placementId, reach);
            return {};

        case 'r': {
            // Every image whose id lies in `x=`..`y=`, both ends included. Placement ids do not enter.
            auto inRange = std::vector<uint32_t> {};
            for (auto const id: _kittyImages | std::views::keys)
                if (command.sourceX <= id && id <= command.sourceY)
                    inRange.push_back(id);
            deleteKittyImages(inRange, KittyPlacementId {}, reach);
            return {};
        }

        case 'f': {
            // `d=f`/`d=F` deletes an image's animation frames, leaving the image itself.
            auto const animation = _kittyAnimations.find(command.imageId);
            if (animation == _kittyAnimations.end())
                return {};
            // Frames only. The image and whatever is on screen survive -- this verb exists so a client
            // can reclaim frame memory while keeping the picture up, and clearing the cells would
            // force the re-transmission it is trying to avoid. What IS showing may be a frame rather
            // than the base -- the current one, since every advance replaces the frame before it --
            // so put the base back under it before the frames go.
            if (auto const stored = _kittyImages.find(command.imageId); stored != _kittyImages.end())
                showKittyFrame(command.imageId, stored->second, nullptr);
            _kittyAnimations.erase(animation);
            return {};
        }

        default:
            // The positional targets ('p', 'c', 'q', 'x', 'y', 'z') are not implemented. Doing nothing is
            // far better than the wholesale clear they once fell through to, but answering OK would tell
            // the client its placement is gone while it is still on screen. Implemented, they must skip
            // placeholder-origin fragments: kitty's positional filters never match a virtual placement or
            // the cells that show one.
            return std::unexpected { "ENOTSUP:delete target not supported" };
    }
}

bool Screen::hasKittyPlacementOf(uint32_t imageId)
{
    auto wanted = KittyFrameSwaps {};
    addKittyFrameSwaps(wanted, imageId, nullptr);

    auto const firstLine = -unbox<int>(_grid.historyLineCount());
    for (auto const line: std::views::iota(firstLine, *pageSize().lines))
    {
        // As in updateKittyFragments(): reading a cell of a blank line would materialise it.
        if (std::as_const(_grid).lineAt(LineOffset(line)).isBlank())
            continue;
        for (auto const column: std::views::iota(0, *pageSize().columns))
        {
            auto const fragment = at(LineOffset(line), ColumnOffset(column)).imageFragment();
            // A placeholder cell is the virtual placement's, which the caller asks about on its own.
            if (fragment && fragment->rasterizedImage().origin() == ImageOrigin::Cursor
                && wanted.contains(fragment->rasterizedImage().imagePointer().get()))
                return true;
        }
    }
    return false;
}

void Screen::removeKittyPlacementsOf(std::span<uint32_t const> imageIds)
{
    // Every frame counts as "this image": after an advance the cells hold a frame Image, and matching
    // only the base would skip them. One walk for all of them: a range delete may name many.
    auto wanted = KittyFrameSwaps {};
    for (auto const imageId: imageIds)
        addKittyFrameSwaps(wanted, imageId, nullptr);

    updateKittyFragments(
        [&](ImageFragment const& fragment) {
            return wanted.contains(fragment.rasterizedImage().imagePointer().get());
        },
        [](CellProxy& cell, ImageFragment const&) { cell.clearImageFragment(); },
        KittyScan::PageOnly);
}

void Screen::removeKittyPlacementOf(uint32_t imageId, KittyPlacementId placementId)
{
    auto wanted = KittyFrameSwaps {};
    addKittyFrameSwaps(wanted, imageId, nullptr);

    updateKittyFragments(
        [&](ImageFragment const& fragment) {
            // A placeholder cell's fragment is the resolver's alone: it goes by the rescan the erase of its
            // virtual placement asks for.
            return fragment.rasterizedImage().origin() == ImageOrigin::Cursor
                   && wanted.contains(fragment.rasterizedImage().imagePointer().get())
                   && fragment.rasterizedImage().kittyPlacementId() == placementId;
        },
        [](CellProxy& cell, ImageFragment const&) { cell.clearImageFragment(); },
        KittyScan::PageAndHistory);
}

void Screen::deleteKittyImages(std::span<uint32_t const> imageIds,
                               KittyPlacementId placementId,
                               KittyDeleteReach reach)
{
    // Nothing transmitted under an id, nothing placed from it either.
    auto stored = std::vector<uint32_t> {};
    for (auto const id: imageIds)
        if (_kittyImages.contains(id))
            stored.push_back(id);
    if (stored.empty())
        return;

    // Once a frame has been made current the cells hold that frame, not the base image, so matching on
    // the base alone leaves the placement on screen -- and, for an upper-case delete, leaves the frame
    // alive in the grid where no quota can see it. Virtual placements go too: the pair, or the image,
    // names them as much as the placements at the cursor. Their placeholder cells on the page go with the
    // walk; those in the history are cleared by the rescan the erase asks for.
    auto erasedVirtual = false;
    if (placementId != KittyPlacementId {})
        for (auto const id: stored)
        {
            removeKittyPlacementOf(id, placementId);
            erasedVirtual = eraseKittyVirtualPlacement(id, placementId) == Erased::Yes || erasedVirtual;
        }
    else
    {
        removeKittyPlacementsOf(stored);
        for (auto const id: stored)
            erasedVirtual = _kittyVirtualPlacements.erase(id) != 0 || erasedVirtual;
    }
    if (erasedVirtual)
        rescanKittyPlaceholdersEverywhere();

    if (reach != KittyDeleteReach::PlacementsAndData)
        return;
    // With `p=` only that placement went; the image data is freed only once no placement of it remains,
    // a virtual one included, which is what kitty's free_only_matched does.
    for (auto const id: stored)
        if (placementId == KittyPlacementId {}
            || (!hasKittyPlacementOf(id) && !_kittyVirtualPlacements.contains(id)))
            freeKittyImage(id);
}

void Screen::freeKittyImage(uint32_t imageId)
{
    _kittyImages.erase(imageId);
    _kittyAnimations.erase(imageId);
    forgetFreedKittyImageNumbers();
}

void Screen::forgetFreedKittyImageNumbers()
{
    std::erase_if(_kittyImageNumbers, [this](auto& entry) {
        std::erase_if(entry.second, [this](uint32_t id) { return !_kittyImages.contains(id); });
        return entry.second.empty();
    });
}

kitty_graphics::Command Screen::resolvedKittyImageNumber(kitty_graphics::Command command) const noexcept
{
    if (command.imageNumber != 0)
        command.imageId = kittyImageIdOfNumber(command.imageNumber);
    return command;
}

uint32_t Screen::kittyImageIdOfNumber(uint32_t imageNumber) const noexcept
{
    auto const found = _kittyImageNumbers.find(imageNumber);
    return found != _kittyImageNumbers.end() && !found->second.empty() ? found->second.back() : 0;
}

uint32_t Screen::freeKittyImageId() const
{
    // The smallest id no stored image holds, as kitty's get_free_client_id() picks it.
    return *std::ranges::find_if(std::views::iota(uint32_t { 1 }),
                                 [this](uint32_t id) { return !_kittyImages.contains(id); });
}

void Screen::resetKittyState() noexcept
{
    // RIS must not leave a half-open transmission behind: the next application's first graphics
    // command would be swallowed as a continuation chunk of the dead one, taking that command's
    // format and dimensions instead of its own. The same applies to a clipboard write left open, and
    // to images Terminal::hardReset() has already dropped from the image pool.
    _kittyChunkedPayload.clear();
    _kittyChunkedCommand.reset();
    _kittyImages.clear();
    // The frames are full copies of the image, and far larger than the map holding them. Leaving them
    // behind would make RIS reclaim the base image and none of the animation built on it.
    _kittyAnimations.clear();
    _kittyVirtualPlacements.clear();
    _kittyImageNumbers.clear();
    _terminal->kittyClipboardWrite().clear();
    _terminal->kittyClipboardWriteOpen() = false;
}

namespace
{
    /// The image format a kitty graphics `f=` value describes.
    [[nodiscard]] constexpr ImageFormat toImageFormat(kitty_graphics::Format format) noexcept
    {
        switch (format)
        {
            case kitty_graphics::Format::Rgb: return ImageFormat::RGB;
            case kitty_graphics::Format::Rgba: return ImageFormat::RGBA;
            case kitty_graphics::Format::Png: return ImageFormat::PNG;
        }
        core::unreachable();
    }
} // namespace

void Screen::processKittyGraphics(std::string_view body)
{
    using namespace kitty_graphics;

    auto parsed = parseCommand(body);
    if (!parsed)
    {
        // Control data that does not parse names no image to answer to, so it is only logged, as in kitty.
        terminalLog()("Ignoring kitty graphics command with bad control data ({}).",
                      errorCode(parsed.error()));
        return;
    }
    auto command = std::move(parsed.value());

    // An image is named by its id or by its number, never both: kitty refuses the command before anything
    // else, which could otherwise name two different images at once.
    if (command.imageId != 0 && command.imageNumber != 0)
    {
        replyKittyGraphics(command, "EINVAL:Must not specify both image id and image number");
        return;
    }

    // A feature query (`a=q,e=`) transmits nothing and performs nothing, so it is answered before the
    // chunk stitching below: kitty requires that it leave a chunked transmission in progress alone.
    if (command.action == Action::Query && command.queryFeature != 0)
    {
        replyKittyGraphics(command, "OK", supportedFeatureKeys(command));
        return;
    }

    auto const abandonChunkedTransmission = [this] {
        _kittyChunkedCommand.reset();
        _kittyChunkedPayload.clear();
        _kittyChunkedPayload.shrink_to_fit();
    };

    // A delete is never a continuation chunk: it aborts a chunked transmission in progress and is carried
    // out, as kitty's handle_delete_command() does.
    if (_kittyChunkedCommand && command.action == Action::Delete)
        abandonChunkedTransmission();

    // A chunked transmission carries its control data only in the FIRST chunk; the rest is payload
    // that has to be stitched onto it before anything can be decided.
    if (_kittyChunkedCommand)
    {
        // A chunk stream that never terminates is otherwise an unbounded allocation driven straight
        // from the wire. Abandon the whole transmission rather than truncate it: a partial image
        // decoded against its declared dimensions is not an image.
        if (_kittyChunkedPayload.size() + command.payload.size() > MaxChunkedPayloadSize)
        {
            auto const abandoned = *_kittyChunkedCommand;
            abandonChunkedTransmission();
            replyKittyGraphics(abandoned, "EINVAL:image transmission too large");
            return;
        }

        _kittyChunkedPayload += command.payload;
        if (command.moreChunksFollow)
            return;
        auto continued = *_kittyChunkedCommand;
        continued.payload = std::move(_kittyChunkedPayload);
        _kittyChunkedCommand.reset();
        _kittyChunkedPayload.clear();
        command = std::move(continued);
    }
    else if (command.moreChunksFollow)
    {
        _kittyChunkedPayload = command.payload;
        auto opener = command;
        opener.payload.clear();
        _kittyChunkedCommand = std::move(opener);
        return;
    }

    switch (command.action)
    {
        case Action::Query:
            // A query must be validated exactly as a transmission would be -- answering OK to a
            // command we could not actually honour is worse than answering the error. An application
            // probes with `a=q` precisely so that it can fall back; telling it yes and then failing
            // the real transmission leaves it with nothing to fall back to. A file is read (and a `t=t` one
            // deleted) and decoded as a transmission would, then dropped: Claude Code probes with one.
            if (command.medium == Medium::Direct)
                replyKittyGraphics(command, validateKittyTransmission(command).value_or("OK"));
            else
            {
                auto const prepared = prepareKittyImage(command);
                replyKittyGraphics(command, prepared ? "OK"sv : prepared.error());
            }
            return;
        case Action::Delete: {
            auto const deleted = deleteKittyGraphics(command);
            replyKittyGraphics(command, deleted ? "OK"sv : deleted.error());
            return;
        }
        case Action::Put: putKittyImage(resolvedKittyImageNumber(std::move(command))); return;
        case Action::Transmit:
        case Action::TransmitAndDisplay: transmitKittyImage(std::move(command)); return;
        case Action::Frame: transmitKittyFrame(resolvedKittyImageNumber(std::move(command))); return;
        case Action::Animate: controlKittyAnimation(resolvedKittyImageNumber(std::move(command))); return;
        case Action::Compose: composeKittyFrames(resolvedKittyImageNumber(std::move(command))); return;
    }
}

std::expected<Image::Data, std::string_view> Screen::kittyPayloadBytes(
    kitty_graphics::Command const& command) const
{
    using namespace kitty_graphics;

    auto bytes = decodeBase64(command.payload);
    if (command.medium == Medium::Direct)
        return bytes;

    // Any other medium names a file (or a shared-memory object): read only for bytes a local process wrote
    // to the PTY, and only through the source and under the policy the composition root gave.
    // A policy that reads no file, `t=s`, which is never read, or a path no platform could open refuses
    // before any source is asked.
    auto const* const media = _terminal->kittyMediaForCurrentBatch();
    auto const path = std::string_view { reinterpret_cast<char const*>(bytes.data()), bytes.size() };
    if (media == nullptr || !checkRequest(media->policy, command.medium, path))
        return std::unexpected(MediaRefusalReply);
    return media->source.read(path, command.medium, media->policy).transform_error([&](MediaRefusal refusal) {
        // The reason is the log's alone: the application learns only the uniform refusal.
        terminalLog()("Refused kitty file medium t={} (reason {}).",
                      static_cast<char>(command.medium),
                      static_cast<unsigned>(refusal));
        return MediaRefusalReply;
    });
}

std::expected<Screen::PreparedKittyImage, std::string_view> Screen::prepareKittyImage(
    kitty_graphics::Command const& command) const
{
    using namespace kitty_graphics;

    if (auto const rejection = validateKittyTransmission(command))
        return std::unexpected(*rejection);

    auto format = toImageFormat(command.transmissionFormat());
    auto pixelSize =
        ImageSize { Width::cast_from(command.pixelWidth), Height::cast_from(command.pixelHeight) };

    // The renderer reads width*height*bytesPerPixel from a raw buffer, so a payload that does not
    // match the declared size is a read past the end waiting to happen. That size is also the
    // exact bound for inflating one: a bomb is refused after a few KiB instead of being inflated
    // and then found to be the wrong size. A PNG states its own size only once decoded, so it is
    // bounded by what the quota still has room for instead. Declared dimensions are attacker-chosen,
    // though, so they are trusted only when they are sane: an overflowing or over-quota size is
    // refused before a single byte is inflated -- and before an uncompressed payload is compared
    // with it, since a product that wrapped compares equal to a payload it has nothing to do with.
    auto const bounded = boundedRawBytes(command.pixelWidth,
                                         command.pixelHeight,
                                         bytesPerPixel(command.transmissionFormat()),
                                         _settings->kittyImageStorageQuota);
    if (format != ImageFormat::PNG && !bounded)
        return std::unexpected("EINVAL:image dimensions too large");
    auto const expected = bounded.value_or(0);
    // Everything stored except this id's image and frames, which a re-transmission replaces.
    auto const storedByOthers = storedKittyBytes() - storedKittyBytesOf(command.imageId);
    auto const quota = _settings->kittyImageStorageQuota;

    // From here on every failure concerns the payload: for a file, the one refusal (payloadFailure()).
    auto bytes = kittyPayloadBytes(command);
    if (!bytes)
        return std::unexpected(bytes.error());
    auto payload =
        format == ImageFormat::PNG
            ? inflateKittyPayload(command,
                                  std::move(*bytes),
                                  storedByOthers < quota ? quota - storedByOthers : size_t { 0 },
                                  "ENOSPC:image storage quota exceeded")
            : inflateKittyPayload(
                  command, std::move(*bytes), expected, "EINVAL:payload size does not match dimensions");
    if (!payload)
        return std::unexpected(payloadFailure(command, payload.error()));
    auto pixmap = std::move(*payload);

    if (format != ImageFormat::PNG && pixmap.size() != expected)
        return std::unexpected(payloadFailure(command, "EINVAL:payload size does not match dimensions"));

    // A PNG is stored as the pixels it decodes to, under the size the file itself states: the bytes
    // that arrived are a file, which nothing downstream can draw, and `s=`/`v=` are optional for one
    // and unverified when given. Stored as it came, it would reach the renderer as a few bytes
    // claiming to be a `s` x `v` pixmap.
    if (format == ImageFormat::PNG)
    {
        auto decoded = decodePng(pixmap, pixelSize);
        if (!decoded)
            return std::unexpected(payloadFailure(command, "EINVAL:could not decode image"));
        pixmap = std::move(*decoded);
        format = ImageFormat::RGBA;
    }
    return PreparedKittyImage { .format = format, .size = pixelSize, .pixels = std::move(pixmap) };
}

void Screen::transmitKittyImage(kitty_graphics::Command command)
{
    using namespace kitty_graphics;

    // A transmission by number leaves the id to the terminal, which picks one no stored image holds and
    // tells it in the reply.
    if (command.imageId == 0 && command.imageNumber != 0)
        command.imageId = freeKittyImageId();

    // A virtual placement it could not make refuses the command before anything changes: storing the image
    // would replace the one the pair's placement at the cursor shows, out of reach of every later delete.
    if (command.action == Action::TransmitAndDisplay && command.placementKind == PlacementKind::Virtual)
        if (auto const refusal = validateKittyVirtualPlacement(command))
        {
            replyKittyGraphics(command, *refusal);
            return;
        }

    auto prepared = prepareKittyImage(command);
    if (!prepared)
    {
        replyKittyGraphics(command, prepared.error());
        return;
    }
    // Everything stored except this id's image and frames, which a re-transmission replaces.
    auto const storedByOthers = storedKittyBytes() - storedKittyBytesOf(command.imageId);
    auto const quota = _settings->kittyImageStorageQuota;
    auto image = _terminal->imagePool().create(prepared->format, prepared->size, std::move(prepared->pixels));

    if (command.imageId != 0)
    {
        // Ids are 32-bit, so without a quota an application can park billions of decoded images in
        // the terminal. Refusing is preferable to evicting: the whole point of storing an image is
        // that a later `a=p` can place it, and silently dropping one turns that into ENOENT.
        // The same accounting the frame path uses. Two independent sums, each blind to the other's
        // bytes, let resident memory reach roughly twice the documented cap.
        // The image being replaced and its frames are not billed against the replacement: the frames
        // were composited from that image and go with it, so charging the new one for bytes that are
        // about to be freed refuses a re-transmission that in fact fits. They are dropped only once
        // the replacement is accepted -- a refused re-transmission leaves the image as it was.
        if (storedByOthers + image->data().size() > quota)
        {
            replyKittyGraphics(command, payloadFailure(command, "ENOSPC:image storage quota exceeded"));
            return;
        }
        // Swapping the image out would leave the old placement showing a picture no id leads to, out of
        // reach of the lookup by image id, so a re-transmission that replaces a placement does it first.
        // renderKittyImage() then finds nothing of that pair left to replace.
        if (command.action == Action::TransmitAndDisplay && command.placementId != 0)
            removeKittyPlacementOf(command.imageId, KittyPlacementId { command.placementId });
        _kittyAnimations.erase(command.imageId);
        // A re-transmission ends every placement of the image it replaces that has no cell of its own,
        // as kitty's free_image_resources() does: the virtual placements were fitted to the old pixels.
        if (_kittyVirtualPlacements.erase(command.imageId) != 0)
            rescanKittyPlaceholdersEverywhere();
        // The image replaced under this id takes its number with it, as in kitty, where the number is the
        // image's: `I=` must no longer reach the new one.
        if (_kittyImages.erase(command.imageId) != 0)
            forgetFreedKittyImageNumbers();
        _kittyImages[command.imageId] = image;
        if (command.imageNumber != 0)
            _kittyImageNumbers[command.imageNumber].push_back(command.imageId);
    }

    if (command.action == Action::TransmitAndDisplay)
    {
        if (command.placementKind == PlacementKind::Virtual)
        {
            auto const created = createKittyVirtualPlacement(command, image);
            replyKittyGraphics(command, created ? "OK"sv : created.error());
            return;
        }
        if (command.imageId != 0 && command.placementId != 0)
            dropKittyVirtualPlacement(command.imageId, KittyPlacementId { command.placementId });
        renderKittyImage(command, image);
    }

    replyKittyGraphics(command, "OK");
}

void Screen::putKittyImage(kitty_graphics::Command const& command)
{
    using namespace kitty_graphics;

    auto const it = _kittyImages.find(command.imageId);
    if (it == _kittyImages.end())
    {
        replyKittyGraphics(command, "ENOENT:no such image");
        return;
    }
    // Refused before the placement of the same (i, p) is replaced below.
    if (command.placementKind == PlacementKind::Virtual)
        if (auto const refusal = validateKittyVirtualPlacement(command))
        {
            replyKittyGraphics(command, *refusal);
            return;
        }
    // The image's CURRENT frame, not its root: placing an animated image after advancing it
    // would otherwise show frame 1 while the terminal still records a later frame as current,
    // and a subsequent a=a for that same frame would be a no-op from the client's view.
    auto const animation = _kittyAnimations.find(command.imageId);
    auto const current = animation != _kittyAnimations.end() ? animation->second.currentImage() : nullptr;
    // Placing again under an existing (i, p) pair replaces that placement rather than adding one;
    // placements without `p=` are each their own, and `p=` means nothing without an `i=`. The pair
    // names one placement whichever kind it is, so a virtual one replaces one at the cursor and
    // the other way round, as in kitty.
    if (command.imageId != 0 && command.placementId != 0)
        removeKittyPlacementOf(command.imageId, KittyPlacementId { command.placementId });
    if (command.placementKind == PlacementKind::Virtual)
    {
        auto const created = createKittyVirtualPlacement(command, current ? current : it->second);
        replyKittyGraphics(command, created ? "OK"sv : created.error());
        return;
    }
    if (command.placementId != 0)
        dropKittyVirtualPlacement(command.imageId, KittyPlacementId { command.placementId });
    renderKittyImage(command, current ? current : it->second);
    // A playing animation that held for want of a placement has one again. Only here: a=T replaces
    // the image under its id, and its animation with it.
    if (animation != _kittyAnimations.end() && animation->second.isHeld())
        animation->second.arm(_terminal->steadyTimeNow());
    replyKittyGraphics(command, "OK");
}

Screen::KittyVirtualPlacement const* Screen::findKittyVirtualPlacement(uint32_t imageId,
                                                                       KittyPlacementId placementId) const
{
    auto const placements = _kittyVirtualPlacements.find(imageId);
    if (placements == _kittyVirtualPlacements.end() || placements->second.empty())
        return nullptr;
    if (placementId == KittyPlacementId {})
        return &placements->second.front();
    auto const found =
        std::ranges::find(placements->second, placementId, &KittyVirtualPlacement::placementId);
    return found != placements->second.end() ? &*found : nullptr;
}

void Screen::dropKittyVirtualPlacement(uint32_t imageId, KittyPlacementId placementId)
{
    if (eraseKittyVirtualPlacement(imageId, placementId) == Erased::Yes)
        rescanKittyPlaceholdersEverywhere();
}

Screen::Erased Screen::eraseKittyVirtualPlacement(uint32_t imageId, KittyPlacementId placementId)
{
    auto const placements = _kittyVirtualPlacements.find(imageId);
    if (placements == _kittyVirtualPlacements.end())
        return Erased::No;
    auto const erased = std::erase_if(placements->second, [&](KittyVirtualPlacement const& placement) {
        return placement.placementId == placementId;
    });
    if (placements->second.empty())
        _kittyVirtualPlacements.erase(placements);
    return erased != 0 ? Erased::Yes : Erased::No;
}

std::optional<std::string_view> Screen::validateKittyVirtualPlacement(
    kitty_graphics::Command const& command) noexcept
{
    // A placeholder cell names its image by id, so a virtual placement of an anonymous image could never
    // be shown.
    if (command.imageId == 0)
        return "EINVAL:virtual placement without image id";
    // Nor is a virtual placement part of a relative one: kitty refuses one that names a parent.
    if (command.parentImageId != 0)
        return "EINVAL:virtual placement cannot refer to a parent";
    return std::nullopt;
}

std::expected<void, std::string_view> Screen::createKittyVirtualPlacement(
    kitty_graphics::Command const& command, std::shared_ptr<Image const> const& image)
{
    if (auto const refusal = validateKittyVirtualPlacement(command))
        return std::unexpected { *refusal };

    auto const placementId = KittyPlacementId { command.placementId };
    auto& placements = _kittyVirtualPlacements[command.imageId];
    auto const existing = std::ranges::find(placements, placementId, &KittyVirtualPlacement::placementId);

    // A virtual placement occupies no cell, so nothing else bounds how many an application can make: each
    // new placement id is another one.
    if (existing == placements.end())
    {
        auto total = size_t { 0 };
        for (auto const& perImage: _kittyVirtualPlacements | std::views::values)
            total += perImage.size();
        if (total >= MaxKittyVirtualPlacements)
        {
            if (placements.empty())
                _kittyVirtualPlacements.erase(command.imageId);
            return std::unexpected { "ENOSPC:too many virtual placements"sv };
        }
    }

    // The whole image, whatever `x=`, `y=`, `w=`, `h=` say: kitty's grman_put_cell_image fits the image
    // itself into a virtual placement's cells, not a part of it.
    auto const imageWidth = unbox<uint32_t>(image->width());
    auto const imageHeight = unbox<uint32_t>(image->height());

    auto const cellSize = _terminal->cellPixelSize();
    if ((command.columns == 0 || command.rows == 0) && cellSize.area() == 0)
    {
        logImageDroppedForUnknownCellSize("kitty", image->size());
        if (placements.empty())
            _kittyVirtualPlacements.erase(command.imageId);
        return {};
    }

    // `c=`/`r=` state the span in cells; without them it follows from the image's size, rounded up. Unlike a
    // placement at the cursor the span is not bounded by the page: a picture taller than the page is shown
    // in parts as its placeholder rows scroll by. It is bounded all the same, so that the count stays a
    // positive one whatever arrived on the wire.
    auto const spanOf = [](uint32_t requested, uint32_t pixels, int cellPixels) {
        auto const derived = requested != 0 ? requested
                                            : (pixels + static_cast<uint32_t>(cellPixels) - 1)
                                                  / static_cast<uint32_t>(cellPixels);
        return std::min(derived, MaxKittyVirtualPlacementSpan);
    };
    auto const span = GridSize {
        .lines = LineCount::cast_from(spanOf(command.rows, imageHeight, unbox<int>(cellSize.height))),
        .columns = ColumnCount::cast_from(spanOf(command.columns, imageWidth, unbox<int>(cellSize.width))),
    };

    // kitty fits a virtual placement aspect-preserved and centred in its span. The gap is transparent, so
    // the cell's own background shows around the picture.
    auto raster = std::make_shared<RasterizedImage const>(image,
                                                          ImageAlignment::MiddleCenter,
                                                          ImageResize::ResizeToFit,
                                                          RGBAColor {},
                                                          span,
                                                          cellSize,
                                                          ImageLayer::Replace,
                                                          PixelCoordinate {},
                                                          ImageSize {},
                                                          placementId,
                                                          ImageOrigin::Placeholder);

    if (existing != placements.end())
        existing->raster = std::move(raster);
    else
        placements.push_back(
            KittyVirtualPlacement { .placementId = placementId, .raster = std::move(raster) });

    // Placeholder cells printed before the placement existed -- or naming the one it replaces -- may be
    // anywhere, scrolled into the history included.
    rescanKittyPlaceholdersEverywhere();
    return {};
}

void Screen::notePlaceholderCell(LineOffset line) noexcept
{
    _grid.lineAt(line).setFlag(LineFlag::ImagePlaceholders, true);
    if (_kittyPlaceholders == PlaceholderScan::Idle)
    {
        _kittyPlaceholders = PlaceholderScan::Pending;
        _kittyPlaceholderScrollMark = _linesScrolledIntoHistory;
    }
}

void Screen::notePlaceholderRowChanged(LineOffset line) noexcept
{
    if (std::as_const(_grid).lineAt(line).isFlagEnabled(LineFlag::ImagePlaceholders)) [[unlikely]]
        notePlaceholderCell(line);
}

void Screen::rescanKittyPlaceholdersEverywhere() noexcept
{
    _kittyPlaceholders = PlaceholderScan::Everywhere;
}

void Screen::resolveKittyPlaceholders()
{
    if (_kittyPlaceholders == PlaceholderScan::Idle)
        return;

    // A replica holds no virtual placements: its placeholder cells carry the fragments its host resolved,
    // which resolving here, against nothing, would wipe.
    if (_terminal->replicaRole() != ReplicaRole::None)
    {
        _kittyPlaceholders = PlaceholderScan::Idle;
        return;
    }

    // Pending walks the page and whatever scrolled off it since the first placeholder was written.
    auto const historyLines = unbox<uint64_t>(_grid.historyLineCount());
    auto const scrolledOff =
        _kittyPlaceholders == PlaceholderScan::Everywhere
            ? historyLines
            : std::min(_linesScrolledIntoHistory - _kittyPlaceholderScrollMark, historyLines);
    auto const firstLine = -static_cast<int>(scrolledOff);
    _kittyPlaceholders = PlaceholderScan::Idle;
    _kittyPlaceholderLinesWalked = static_cast<size_t>(scrolledOff) + unbox<size_t>(pageSize().lines);
    // Only the flag of each line is read: an unflagged line, the history's bulk, is never materialised.
    auto placedOnPage = Placed::No;
    for (auto const line: std::views::iota(firstLine, *pageSize().lines))
        if (std::as_const(_grid).lineAt(LineOffset(line)).isFlagEnabled(LineFlag::ImagePlaceholders)
            && resolveKittyPlaceholderLine(LineOffset(line)) == Placed::Yes)
            placedOnPage = Placed::Yes;

    // A playing animation that held for want of a placement on the page may have one again (@see
    // advanceKittyAnimations()), as when a=p places it.
    auto const isHeldPlaying = [](KittyAnimation const& animation) {
        return animation.isPlaying() && animation.isHeld();
    };
    if (placedOnPage == Placed::Yes
        && std::ranges::any_of(_kittyAnimations | std::views::values, isHeldPlaying))
        resyncKittyAnimations();
}

auto Screen::resolveKittyPlaceholderLine(LineOffset line) -> Placed
{
    using namespace kitty_graphics;

    auto const& row = std::as_const(_grid).lineAt(line);
    if (row.isBlank())
    {
        _grid.lineAt(line).setFlag(LineFlag::ImagePlaceholders, false);
        return Placed::No;
    }

    auto const columns = std::min(unbox<size_t>(row.size()), unbox<size_t>(pageSize().columns));
    auto const diacriticAt = [](ConstCellProxy const& cell, size_t index) -> uint32_t {
        return index < cell.codepointCount() ? diacriticOrdinal(cell.codepoint(index)) : 0;
    };
    auto cells = std::vector<PlaceholderCell>(columns);
    auto holdsPlaceholders = false;
    for (auto const [column, placeholder]: core::views::enumerate(cells))
    {
        auto const cell = ConstCellProxy(row.storage(), column);
        if (cell.codepointCount() == 0 || cell.codepoint(0) != PlaceholderCodepoint)
            continue;
        holdsPlaceholders = true;
        placeholder = PlaceholderCell {
            .presence = CellPresence::Placeholder,
            .idLow = placeholderIdOf(cell.foregroundColor()),
            .placementId = placeholderIdOf(cell.underlineColor()),
            .row = diacriticAt(cell, 1),
            .column = diacriticAt(cell, 2),
            .idHigh = diacriticAt(cell, 3),
        };
    }

    // What each column should show: the raster of the virtual placement its run names, and where in it.
    struct Shown
    {
        std::shared_ptr<RasterizedImage const> raster;
        CellLocation offset;
    };
    auto shown = std::vector<Shown>(columns);
    for (auto const& run: resolvePlaceholderRuns(cells))
    {
        auto const* const placement =
            findKittyVirtualPlacement(run.imageId, KittyPlacementId { run.placementId });
        if (!placement)
            continue;
        auto const span = placement->raster->cellSpan();
        for (auto const k: std::views::iota(uint32_t { 0 }, uint32_t { run.length }))
        {
            auto const imageColumn = run.imageColumn + k;
            if (std::cmp_greater_equal(run.imageRow, unbox(span.lines))
                || std::cmp_greater_equal(imageColumn, unbox(span.columns)))
                continue;
            shown[run.firstColumn + k] = Shown {
                .raster = placement->raster,
                .offset = CellLocation { .line = LineOffset::cast_from(run.imageRow),
                                         .column = ColumnOffset::cast_from(imageColumn) },
            };
        }
    }

    auto placed = Placed::No;
    for (auto const [column, wanted]: core::views::enumerate(shown))
    {
        auto const current =
            ConstCellProxy(std::as_const(_grid).lineAt(line).storage(), column).imageFragment();
        // A fragment some protocol placed at the cursor is not the placeholder's to replace or remove.
        if (current && current->rasterizedImage().origin() != ImageOrigin::Placeholder)
            continue;
        // Unchanged cells are left alone: re-attaching them would dirty every resolved line each batch.
        auto const unchanged =
            current ? wanted.raster.get() == &current->rasterizedImage() && wanted.offset == current->offset()
                    : !wanted.raster;
        if (unchanged)
            continue;
        auto const at = ColumnOffset::cast_from(column);
        // A history row is changed through the accessor that has the revision stamping and the daemon's
        // delta scan reach that deep: a late transmit resolves rows a client mirrored long ago.
        auto& changed = line < LineOffset(0) ? _grid.changingLineAt(line) : _grid.lineAt(line);
        auto cell = changed.useCellAt(at);
        if (wanted.raster)
            cell.setImageFragment(wanted.raster, wanted.offset);
        else
            cell.clearImageFragment();
        if (line >= LineOffset(0))
        {
            _terminal->markCellDirty(CellLocation { .line = line, .column = at });
            if (wanted.raster)
                placed = Placed::Yes;
        }
    }

    if (!holdsPlaceholders)
        _grid.lineAt(line).setFlag(LineFlag::ImagePlaceholders, false);
    return placed;
}

size_t Screen::storedKittyBytes() const
{
    auto total = size_t { 0 };
    for (auto const id: _kittyImages | std::views::keys)
        total += storedKittyBytesOf(id);
    // An animation outliving its image would be memory no quota sees; count it rather than trust that
    // no path ever leaves one behind.
    for (auto const id: _kittyAnimations | std::views::keys)
        if (!_kittyImages.contains(id))
            total += storedKittyBytesOf(id);
    return total;
}

size_t Screen::storedKittyBytesOf(uint32_t imageId) const
{
    auto const stored = _kittyImages.find(imageId);
    auto const image = stored != _kittyImages.end() ? stored->second : nullptr;
    auto total = image ? image->data().size() : size_t { 0 };
    // Frame 1 is the stored image itself, so charging it again would bill one image twice and refuse
    // legitimate frames with ENOSPC. Every other frame is a copy of its own: a frame can only be
    // created by compositing, and never by naming a number beyond the next.
    if (auto const animation = _kittyAnimations.find(imageId); animation != _kittyAnimations.end())
        for (auto const& frame: animation->second.frames)
            if (frame.image && frame.image != image)
                total += frame.image->data().size();
    return total;
}

KittyAnimation* Screen::kittyAnimationFor(uint32_t imageId)
{
    // Every transmitted image already has a root frame in this protocol -- frame 1 IS the image -- so
    // an animation exists as soon as the image does. Materialising it here rather than at the first
    // a=f is what makes `a=a,i=N,r=1,z=48` (the spec's own example for setting the root gap) legal
    // before any frame has been sent.
    auto const image = _kittyImages.find(imageId);
    if (image == _kittyImages.end())
        return nullptr;

    auto& animation = _kittyAnimations[imageId];
    if (animation.frames.empty())
        animation.frames.push_back({ .image = image->second, .gapMilliseconds = 0 });
    return &animation;
}

uint32_t Screen::kittyFrameCount(uint32_t imageId) const
{
    if (auto const animation = _kittyAnimations.find(imageId); animation != _kittyAnimations.end())
        return static_cast<uint32_t>(animation->second.frames.size());
    return _kittyImages.contains(imageId) ? 1 : 0;
}

KittyAnimation& Screen::storeKittyFrame(uint32_t imageId,
                                        uint32_t target,
                                        std::shared_ptr<Image const> frame,
                                        std::shared_ptr<Image const> const& previous)
{
    auto* animation = kittyAnimationFor(imageId);
    Require(animation != nullptr); // The caller found the image.
    if (target > animation->frames.size())
        animation->frames.push_back(
            { .image = std::move(frame), .gapMilliseconds = kitty_graphics::DefaultFrameGapMilliseconds });
    else
        animation->frames[target - 1].image = std::move(frame);

    // Editing the root frame must move the stored image with it, or _kittyImages keeps the pre-edit
    // copy alive: a full-size orphan that nothing can reach and no verb can free, billed against the
    // quota for as long as the image exists.
    if (target == 1)
        _kittyImages[imageId] = animation->frames[0].image;

    // Editing the frame that is currently displayed must show, or the lowest-bandwidth loop the
    // protocol offers -- keep editing the current frame, never send a=a again -- freezes on screen
    // while every later delta is silently accepted.
    if (target == animation->currentFrame)
        showKittyFrame(imageId, animation->frames[target - 1].image, previous);
    return *animation;
}

std::shared_ptr<Image const> Screen::kittyFrameImage(uint32_t imageId, uint32_t number) const
{
    if (auto const animation = _kittyAnimations.find(imageId); animation != _kittyAnimations.end())
        return animation->second.frameImage(number);
    // No animation yet: only the root frame exists, and it is the stored image.
    if (auto const image = _kittyImages.find(imageId); number == 1 && image != _kittyImages.end())
        return image->second;
    return nullptr;
}

void Screen::addKittyFrameSwaps(KittyFrameSwaps& swaps,
                                uint32_t imageId,
                                std::shared_ptr<Image const> const& next) const
{
    auto const add = [&](std::shared_ptr<Image const> const& image) {
        if (image)
            swaps.insert_or_assign(image.get(), KittyFrameSwap { .next = next, .imageId = imageId });
    };
    if (auto const image = _kittyImages.find(imageId); image != _kittyImages.end())
        add(image->second);
    if (auto const animation = _kittyAnimations.find(imageId); animation != _kittyAnimations.end())
        for (auto const& frame: animation->second.frames)
            add(frame.image);
}

auto Screen::showKittyFrame(uint32_t imageId,
                            std::shared_ptr<Image const> const& next,
                            std::shared_ptr<Image const> const& superseded) -> Placed
{
    if (!next)
        return Placed::No;
    auto swaps = KittyFrameSwaps {};
    addKittyFrameSwaps(swaps, imageId, next);
    if (superseded)
        swaps.insert_or_assign(superseded.get(), KittyFrameSwap { .next = next, .imageId = imageId });
    return showKittyFrames(swaps).empty() ? Placed::No : Placed::Yes;
}

std::shared_ptr<RasterizedImage> Screen::rasterizeKittyFrame(RasterizedImage const& previous,
                                                             std::shared_ptr<Image const> next)
{
    return std::make_shared<RasterizedImage>(std::move(next),
                                             previous.alignmentPolicy(),
                                             previous.resizePolicy(),
                                             previous.defaultColor(),
                                             previous.cellSpan(),
                                             previous.cellSize(),
                                             previous.layer(),
                                             previous.imageOffset(),
                                             previous.imageSubSize(),
                                             previous.kittyPlacementId(),
                                             previous.origin());
}

std::unordered_set<uint32_t> Screen::showKittyFrames(KittyFrameSwaps const& swaps)
{
    // Deliberately NOT driven from a recorded placement. A placement is the fragments in the cells,
    // and the cells move: they scroll in either direction, are inserted and deleted, are erased, and
    // are reflowed by a resize. Tracking coordinates alongside them meant every one of those paths
    // had to remember to keep the record in step, and the ones that did not produced frames stamped
    // over live text. Finding the fragments where they actually are cannot drift: if the image was
    // scrolled away, erased or overwritten, there is nothing to find and nothing happens.
    auto placed = std::unordered_set<uint32_t> {};
    if (swaps.empty())
        return placed;

    // One replacement per placement, not per image: the same image placed twice at different sizes is
    // two rasters, and sharing one would hand the second placement the first one's geometry. Keyed on
    // owning pointers so that a raster freed mid-walk cannot have its address reused by a replacement.
    auto replacements =
        std::unordered_map<std::shared_ptr<RasterizedImage const>, std::shared_ptr<RasterizedImage>> {};

    // A virtual placement shows the frame its cells show: the resolver attaches the placement's raster, so
    // left on the old frame it would put that frame back the next time the cells are resolved. Its raster
    // and its cells' share one replacement, as they shared the raster it replaces.
    for (auto& placement: _kittyVirtualPlacements | std::views::values | std::views::join)
    {
        auto const swap = swaps.find(placement.raster->imagePointer().get());
        if (swap == swaps.end() || placement.raster->imagePointer() == swap->second.next)
            continue;
        auto& replacement = replacements[placement.raster];
        if (!replacement)
            replacement = rasterizeKittyFrame(*placement.raster, swap->second.next);
        placement.raster = replacement;
    }

    updateKittyFragments(
        [&](ImageFragment const& fragment) {
            auto const& shown = fragment.rasterizedImage().imagePointer();
            auto const swap = swaps.find(shown.get());
            if (swap == swaps.end())
                return false;
            // On the page whichever frame it shows; replaced only when that is not already the one to show.
            placed.insert(swap->second.imageId);
            return shown != swap->second.next;
        },
        [&](CellProxy& cell, ImageFragment const& fragment) {
            auto const& next = swaps.at(fragment.rasterizedImage().imagePointer().get()).next;
            // Built from the fragment already on screen, so the new frame inherits the geometry,
            // alignment and gap colour the placement was made with -- rather than whatever the cursor
            // happens to carry now, which would repaint the letterbox in the current SGR background
            // and stamp the current hyperlink across every covered cell.
            auto const& previousRaster = fragment.rasterizedImage();
            auto& replacement = replacements[previousRaster.shared_from_this()];
            if (!replacement)
                replacement = rasterizeKittyFrame(previousRaster, next);
            cell.setImageFragment(replacement, fragment.offset());
        },
        KittyScan::PageOnly);
    return placed;
}

KittyAdvance Screen::advanceKittyAnimations(std::chrono::steady_clock::time_point now)
{
    // Every due animation advances first, and then the page is walked once for all of them: a walk per
    // animation made a page of tiny looping images cost cells times images on every frame, under the lock.
    auto advanced = std::vector<uint32_t> {};
    auto swaps = KittyFrameSwaps {};
    for (auto& [imageId, animation]: _kittyAnimations)
    {
        if (animation.advance(now) == KittyAnimation::FrameChanged::No)
            continue;
        if (auto const current = animation.currentImage())
        {
            advanced.push_back(imageId);
            addKittyFrameSwaps(swaps, imageId, current);
        }
    }
    if (advanced.empty())
        return { .shown = KittyFrameShown::No, .nextDue = nextKittyFrameDue() };

    auto const placed = showKittyFrames(swaps);
    auto shown = KittyFrameShown::No;
    for (auto const imageId: advanced)
    {
        // The frame changed and nothing on the page shows this image -- scrolled off, erased, overwritten.
        // Hold rather than wake the display for frames no one sees; a placement re-arms it (Action::Put, a
        // resize that brings it back).
        if (placed.contains(imageId))
            shown = KittyFrameShown::Yes;
        else
            _kittyAnimations.at(imageId).hold();
    }
    return { .shown = shown, .nextDue = nextKittyFrameDue() };
}

void Screen::resyncKittyAnimations()
{
    if (_kittyAnimations.empty())
        return;
    auto swaps = KittyFrameSwaps {};
    for (auto const& [imageId, animation]: _kittyAnimations)
        if (auto const current = animation.currentImage())
            addKittyFrameSwaps(swaps, imageId, current);
    auto const placed = showKittyFrames(swaps);

    auto const now = _terminal->steadyTimeNow();
    for (auto& [imageId, animation]: _kittyAnimations)
        if (animation.isPlaying() && animation.isHeld() && placed.contains(imageId))
            animation.arm(now);
    publishKittyAnimationDue();
}

std::optional<std::chrono::steady_clock::time_point> Screen::nextKittyFrameDue() const noexcept
{
    auto earliest = KittyAnimation::Held;
    for (auto const& animation: _kittyAnimations | std::views::values)
        earliest = std::min(earliest, animation.nextFrameDue);
    return toDeadline(earliest);
}

void Screen::stopKittyAnimations() noexcept
{
    for (auto& animation: _kittyAnimations | std::views::values)
    {
        animation.state = kitty_graphics::AnimationState::Stop;
        animation.hold();
    }
}

void Screen::publishKittyAnimationDue()
{
    // Each page keeps its own animations; only the one on display may wake the display. The terminal
    // republishes when another page comes on display (Terminal::showPage).
    if (&_terminal->displayedPage() == this)
        _terminal->publishKittyAnimationDeadline(nextKittyFrameDue());
}

namespace
{
    /// Where a transmitted frame rectangle lands inside the image it belongs to.
    struct KittyRectangle
    {
        size_t imageWidth;
        uint32_t x;
        uint32_t y;
        size_t width;
        size_t height;
        size_t bytesPerPixel;
    };

    /// Writes @p pixmap into @p data at @p rect, blending or overwriting per @p mode.
    void compositeKittyRectangle(Image::Data& data,
                                 Image::Data const& pixmap,
                                 KittyRectangle const& rect,
                                 kitty_graphics::CompositionMode mode)
    {
        for (auto const row: std::views::iota(size_t { 0 }, rect.height))
        {
            auto const sourceOffset = row * rect.width * rect.bytesPerPixel;
            auto const destOffset =
                ((((static_cast<size_t>(rect.y) + row) * rect.imageWidth) + rect.x) * rect.bytesPerPixel);
            if (mode == kitty_graphics::CompositionMode::Replace || rect.bytesPerPixel != 4)
            {
                std::ranges::copy(
                    std::views::counted(pixmap.begin() + static_cast<ptrdiff_t>(sourceOffset),
                                        static_cast<ptrdiff_t>(rect.width * rect.bytesPerPixel)),
                    data.begin() + static_cast<ptrdiff_t>(destOffset));
                continue;
            }
            // Source-over, which is what the protocol asks for when `X` is absent. The destination is not
            // assumed opaque: a frame's default canvas is `Y=0`, fully transparent, and the premultiplied
            // shortcut would darken every pixel composited onto it.
            for (auto const column: std::views::iota(size_t { 0 }, rect.width))
            {
                auto const src = std::span { pixmap }.subspan(sourceOffset + (column * rect.bytesPerPixel),
                                                              rect.bytesPerPixel);
                auto const dst = std::span { data }.subspan(destOffset + (column * rect.bytesPerPixel),
                                                            rect.bytesPerPixel);
                auto const srcAlpha = static_cast<unsigned>(src[3]);
                auto const dstAlpha = static_cast<unsigned>(dst[3]);
                auto const outAlpha = srcAlpha + (dstAlpha * (255u - srcAlpha) / 255u);
                for (auto const channel: std::views::iota(size_t { 0 }, size_t { 3 }))
                {
                    auto const weighted =
                        (static_cast<unsigned>(src[channel]) * srcAlpha)
                        + (static_cast<unsigned>(dst[channel]) * dstAlpha * (255u - srcAlpha) / 255u);
                    // Clamped, not merely divided: the two truncations round at different scales (alpha,
                    // and channel times alpha), so the quotient can reach 256 and wrap a near-white result
                    // to black. A faint source over an opaque base -- a fade-in -- hits this squarely.
                    dst[channel] =
                        static_cast<uint8_t>(outAlpha != 0 ? std::min(weighted / outAlpha, 255u) : 0u);
                }
                dst[3] = static_cast<uint8_t>(outAlpha);
            }
        }
    }
} // namespace

void Screen::transmitKittyFrame(kitty_graphics::Command const& command)
{
    using namespace kitty_graphics;

    // A frame carries a payload exactly as a transmission does, so it owes the same honest answers
    // about how that payload arrives: a file is read under the same policy (kittyPayloadBytes()), and a
    // compressed payload is inflated before its size is checked, never composited as if it were raw pixels.
    auto const stored = _kittyImages.find(command.imageId);
    if (stored == _kittyImages.end())
    {
        replyKittyGraphics(command, "ENOENT:no such image");
        return;
    }

    auto const& base = *stored->second;
    auto const bpp = static_cast<size_t>(bytesPerPixel(base.format()));
    if (bpp == 0)
    {
        replyKittyGraphics(command, "ENOTSUP:only raw pixel frames are supported");
        return;
    }

    // `f=` is not merely unused here, it is a claim about the payload's layout. Silently reading
    // 3-byte pixels as 4-byte ones (or a PNG file's header as pixels) is exactly the reinterpretation
    // the medium check above and the inflate below exist to prevent.
    if (command.format && toImageFormat(*command.format) != base.format())
    {
        replyKittyGraphics(command, "EINVAL:frame format does not match the image");
        return;
    }

    // Everything below indexes the frame by the image's geometry, so that geometry has to be what
    // the buffer actually holds -- checked here rather than assumed of whoever stored the image.
    if (!isConsistentPixmap(base.format(), base.size(), base.data().size()))
    {
        replyKittyGraphics(command, "EINVAL:frame does not match the image geometry");
        return;
    }

    auto const imageWidth = static_cast<size_t>(unbox<unsigned>(base.size().width));
    auto const imageHeight = static_cast<size_t>(unbox<unsigned>(base.size().height));

    // An absent `s=`/`v=` means the whole image, which is the natural spelling for a frame that
    // replaces everything -- refusing it would reject the common case.
    auto const rectWidth = command.pixelWidth != 0 ? static_cast<size_t>(command.pixelWidth) : imageWidth;
    auto const rectHeight = command.pixelHeight != 0 ? static_cast<size_t>(command.pixelHeight) : imageHeight;

    // The rectangle is written into a buffer sized for the whole image, so a rectangle that runs past
    // an edge is a write past the end rather than a clipped draw.
    if (static_cast<size_t>(command.sourceX) + rectWidth > imageWidth
        || static_cast<size_t>(command.sourceY) + rectHeight > imageHeight)
    {
        replyKittyGraphics(command, "EINVAL:frame rectangle does not fit the image");
        return;
    }

    auto const bounded = boundedRawBytes(rectWidth, rectHeight, bpp, _settings->kittyImageStorageQuota);
    if (!bounded)
    {
        replyKittyGraphics(command, "EINVAL:image dimensions too large");
        return;
    }
    auto const expectedBytes = *bounded;
    auto bytes = kittyPayloadBytes(command);
    if (!bytes)
    {
        replyKittyGraphics(command, bytes.error());
        return;
    }
    auto const payload = inflateKittyPayload(
        command, std::move(*bytes), expectedBytes, "EINVAL:payload size does not match dimensions");
    if (!payload)
    {
        replyKittyGraphics(command, payloadFailure(command, payload.error()));
        return;
    }
    auto const& pixmap = *payload;
    if (pixmap.size() != expectedBytes)
    {
        replyKittyGraphics(command, payloadFailure(command, "EINVAL:payload size does not match dimensions"));
        return;
    }

    // Frames are read without creating the animation, which happens only once every check below has
    // passed. Materialising it earlier would leave a rejected a=f having built one, which the delete
    // verbs take as proof that frames exist.
    auto const frameCount = kittyFrameCount(command.imageId);
    auto const frameAt = [&](uint32_t number) {
        return kittyFrameImage(command.imageId, number);
    };

    // `r=` names the frame being edited; absent, a new one is appended. Naming a frame beyond the
    // next would otherwise fabricate every number in between as an alias of frame 1 and report
    // success for frames the client never sent -- reaching MaxAnimationFrames in one escape sequence.
    auto const target = command.targetFrame != 0 ? command.targetFrame : frameCount + 1;
    if (target > frameCount + 1)
    {
        replyKittyGraphics(command, "ENOENT:no such frame");
        return;
    }
    if (target > MaxAnimationFrames)
    {
        replyKittyGraphics(command, "ENOSPC:too many animation frames");
        return;
    }

    if (command.baseFrame != 0 && !frameAt(command.baseFrame))
    {
        replyKittyGraphics(command, "ENOENT:no such frame");
        return;
    }

    // The canvas the rectangle is composited onto. The spec makes `c=` the source only when a frame
    // is being CREATED; when `r=` names one that already exists, that frame is the canvas. Preferring
    // `c=` there silently discards earlier blocks of a multi-rectangle frame, which is the natural
    // shape when every block comes from one template.
    auto const superseded = frameAt(target);
    auto data = Image::Data {};
    if (superseded)
        data = superseded->data();
    else if (auto const from = command.baseFrame != 0 ? frameAt(command.baseFrame) : nullptr)
        data = from->data();
    else
    {
        data.resize(imageWidth * imageHeight * bpp);
        for (auto const i: std::views::iota(size_t { 0 }, imageWidth * imageHeight))
            for (auto const channel: std::views::iota(size_t { 0 }, bpp))
                // `Y=` is a 32-bit RGBA literal, most significant byte first.
                data[(i * bpp) + channel] =
                    static_cast<uint8_t>((command.frameBackground >> (8 * (3 - channel))) & 0xFFu);
    }

    if (data.size() != imageWidth * imageHeight * bpp)
    {
        replyKittyGraphics(command, "EINVAL:frame does not match the image geometry");
        return;
    }

    compositeKittyRectangle(data,
                            pixmap,
                            KittyRectangle { .imageWidth = imageWidth,
                                             .x = command.sourceX,
                                             .y = command.sourceY,
                                             .width = rectWidth,
                                             .height = rectHeight,
                                             .bytesPerPixel = bpp },
                            command.compositionMode);

    auto frame = _terminal->imagePool().create(base.format(), base.size(), std::move(data));

    // Frames are full copies of the image, so a frame count alone bounds nothing: 128 MiB of base
    // images at 128 frames each is 16 GiB of pixels. Charged against the same quota the stored images
    // are, discounting the frame this one replaces so that editing in place -- the most
    // bandwidth-efficient thing the protocol offers -- is not billed for both copies. The root frame
    // is no exception: editing it moves the stored image along (see below), freeing the old one.
    auto const supersededBytes = superseded ? superseded->data().size() : 0;
    if (storedKittyBytes() - supersededBytes + frame->data().size() > _settings->kittyImageStorageQuota)
    {
        replyKittyGraphics(command, payloadFailure(command, "ENOSPC:image storage quota exceeded"));
        return;
    }

    auto& animation = storeKittyFrame(command.imageId, target, std::move(frame), superseded);
    if (command.frameGapMilliseconds != 0)
        animation.frames[target - 1].gapMilliseconds = command.frameGapMilliseconds;

    // A playing animation that held for want of somewhere to go -- `s=2` out of frames, `s=3` with only one
    // frame with a gap -- goes on now that this frame gives it one. At once: the frame it held on has been
    // shown since the hold began.
    if (animation.isPlaying() && animation.isHeld() && animation.successor())
        animation.nextFrameDue = _terminal->steadyTimeNow();

    replyKittyGraphics(command, "OK");
}

void Screen::composeKittyFrames(kitty_graphics::Command const& command)
{
    using namespace kitty_graphics;

    if (!_kittyImages.contains(command.imageId))
    {
        replyKittyGraphics(command, "ENOENT:no such image");
        return;
    }
    // Frame numbers are 1-based, so an absent `r=`/`c=` names no frame.
    auto const source = kittyFrameImage(command.imageId, command.composeSourceFrame);
    auto const destination = kittyFrameImage(command.imageId, command.composeDestinationFrame);
    if (!source || !destination)
    {
        replyKittyGraphics(command, "ENOENT:no such frame");
        return;
    }

    auto const bpp = static_cast<size_t>(bytesPerPixel(source->format()));
    if (bpp == 0)
    {
        replyKittyGraphics(command, "ENOTSUP:only raw pixel frames are supported");
        return;
    }

    // All frames of an image share its geometry, which the a=f path checks before storing one.
    auto const imageWidth = static_cast<size_t>(unbox<unsigned>(source->size().width));
    auto const imageHeight = static_cast<size_t>(unbox<unsigned>(source->size().height));
    auto const rectWidth = command.sourceWidth != 0 ? static_cast<size_t>(command.sourceWidth) : imageWidth;
    auto const rectHeight =
        command.sourceHeight != 0 ? static_cast<size_t>(command.sourceHeight) : imageHeight;

    // Origins and sizes are 32-bit off the wire and summed in size_t, so the sums cannot wrap.
    auto const sourceX = static_cast<size_t>(command.composeSourceX);
    auto const sourceY = static_cast<size_t>(command.composeSourceY);
    auto const destinationX = static_cast<size_t>(command.composeDestinationX);
    auto const destinationY = static_cast<size_t>(command.composeDestinationY);
    if (sourceX + rectWidth > imageWidth || sourceY + rectHeight > imageHeight
        || destinationX + rectWidth > imageWidth || destinationY + rectHeight > imageHeight)
    {
        replyKittyGraphics(command, "EINVAL:rectangle does not fit the image");
        return;
    }
    // Within one frame the two rectangles must not share a pixel: the result of blending a region
    // onto itself depends on the order the pixels are visited in.
    auto const overlaps = [](size_t a, size_t b, size_t length) {
        return a < b + length && b < a + length;
    };
    if (command.composeSourceFrame == command.composeDestinationFrame
        && overlaps(sourceX, destinationX, rectWidth) && overlaps(sourceY, destinationY, rectHeight))
    {
        replyKittyGraphics(command, "EINVAL:source and destination rectangles overlap");
        return;
    }
    if (source->data().size() != imageWidth * imageHeight * bpp
        || destination->data().size() != imageWidth * imageHeight * bpp)
    {
        replyKittyGraphics(command, "EINVAL:frame does not match the image geometry");
        return;
    }

    // The rectangle is lifted out of the source as a tightly packed pixmap, which is the shape
    // compositeKittyRectangle() takes an a=f payload in.
    auto pixmap = Image::Data {};
    pixmap.reserve(rectWidth * rectHeight * bpp);
    for (auto const row: std::views::iota(size_t { 0 }, rectHeight))
    {
        auto const offset = (((sourceY + row) * imageWidth) + sourceX) * bpp;
        std::ranges::copy(std::views::counted(source->data().begin() + static_cast<ptrdiff_t>(offset),
                                              static_cast<ptrdiff_t>(rectWidth * bpp)),
                          std::back_inserter(pixmap));
    }

    auto data = destination->data();
    compositeKittyRectangle(data,
                            pixmap,
                            KittyRectangle { .imageWidth = imageWidth,
                                             .x = command.composeDestinationX,
                                             .y = command.composeDestinationY,
                                             .width = rectWidth,
                                             .height = rectHeight,
                                             .bytesPerPixel = bpp },
                            command.compositionMode);

    // Frames are immutable and shared, so the destination is replaced rather than edited. Its size
    // is unchanged, which is why this needs no quota check (unlike a=f, which can grow the total).
    auto frame = _terminal->imagePool().create(destination->format(), destination->size(), std::move(data));

    storeKittyFrame(command.imageId, command.composeDestinationFrame, std::move(frame), destination);
    replyKittyGraphics(command, "OK");
}

void Screen::controlKittyAnimation(kitty_graphics::Command const& command)
{
    using namespace kitty_graphics;

    // Keyed on the image, not on whether any frame was transmitted: in this protocol every stored
    // image already has a root frame, and the spec's own example sets ITS gap with a=a before any a=f.
    // Answering ENOENT there tells a client its image is gone and provokes a full re-transmission --
    // the bandwidth this feature exists to save.
    auto const frameCount = kittyFrameCount(command.imageId);
    if (frameCount == 0)
    {
        replyKittyGraphics(command, "ENOENT:no such image");
        return;
    }

    // Silently ignoring a frame that does not exist and answering OK would leave the client believing
    // that frame is shown. Checked before the animation is materialised, like the frame path does.
    if (command.currentFrame > frameCount || command.targetFrame > frameCount)
    {
        replyKittyGraphics(command, "ENOENT:no such frame");
        return;
    }

    auto* animation = kittyAnimationFor(command.imageId);
    Require(animation != nullptr); // The image was found above.

    if (command.loopCount != 0)
    {
        animation->loopCount = command.loopCount;
        animation->loopsDone = 0;
    }
    if (command.targetFrame != 0 && command.frameGapMilliseconds != 0)
        animation->frames[command.targetFrame - 1].gapMilliseconds = command.frameGapMilliseconds;

    // The keys are independent, and nothing stops a client sending `a=a,c=2,s=3`: the frame is selected
    // whatever the playback state, playing or stopped.
    if (command.currentFrame != 0)
    {
        animation->currentFrame = command.currentFrame;
        showKittyFrame(command.imageId, animation->currentImage(), nullptr);
    }

    auto const stateChanged =
        command.animationState != AnimationState::Unset && command.animationState != animation->state;
    if (stateChanged)
    {
        animation->state = command.animationState;
        animation->loopsDone = 0;
    }

    // Selecting a frame starts its gap afresh, and so does a change of state (s=1 holds). A command that
    // does neither leaves a running deadline where it was, or it would stretch the frame on screen; only a
    // playing animation that holds none -- its placement had gone -- is given a fresh one to try.
    if (command.currentFrame != 0 || stateChanged || animation->isHeld())
        animation->arm(_terminal->steadyTimeNow());

    replyKittyGraphics(command, "OK");
}

void Screen::renderKittyImage(kitty_graphics::Command const& command,
                              std::shared_ptr<Image const> const& image)
{
    auto const cellSize = _terminal->cellPixelSize();
    auto const pixels = image->size();

    // A placement id only means something next to an image id (kitty ignores `p=` on an anonymous
    // image). Placing again under an existing (i, p) pair replaces that placement rather than adding
    // one; placements without `p=` are each their own.
    auto const placementId = KittyPlacementId { command.imageId != 0 ? command.placementId : 0 };

    // Without a cell size there is nothing to derive the display size from: the image is dropped, as sixel
    // is.
    if ((command.columns == 0 || command.rows == 0) && cellSize.area() == 0)
    {
        logImageDroppedForUnknownCellSize("kitty", pixels);
        return;
    }
    // `c=`/`r=` state the display size in cells; without them it follows from the pixel size, rounded
    // up so that a partial cell is still drawn rather than clipped away. Both arrive off the wire as
    // unsigned and are clamped to the page for the reason clampToPage() documents.
    auto const cellWidth = unbox<int>(cellSize.width);
    auto const cellHeight = unbox<int>(cellSize.height);
    auto const columns = command.columns != 0
                             ? ColumnCount::cast_from(clampToPage(command.columns, pageSize().columns))
                             : ColumnCount::cast_from((unbox<int>(pixels.width) + cellWidth - 1) / cellWidth);
    auto const lines = command.rows != 0
                           ? LineCount::cast_from(clampToPage(command.rows, pageSize().lines))
                           : LineCount::cast_from((unbox<int>(pixels.height) + cellHeight - 1) / cellHeight);

    renderImage(image,
                _cursor.position,
                GridSize { .lines = lines, .columns = columns },
                PixelCoordinate {},
                ImageSize {},
                ImageAlignment::TopStart,
                ImageResize::ResizeToFit,
                /*autoScroll*/ !command.doNotMoveCursor,
                command.doNotMoveCursor ? ImageCursorPolicy::Stay : ImageCursorPolicy::AdvancePastImage,
                command.zIndex < 0 ? ImageLayer::Below : ImageLayer::Above,
                placementId);
}

bool Screen::admitsDECMode(unsigned mode) const noexcept
{
    return _settings->sequences == SequenceAllowance::Everything || servedTabSetsMode(mode);
}

void Screen::processSequence(Sequence const& seq)
{
    ZoneScoped;
#ifdef LIBTERMINAL_LOG_TRACE
    if (vtTraceSequenceLog)
    {
        if (auto const* fd = seq.functionDefinition(_terminal->supportedSequences()))
        {
            vtTraceSequenceLog()("[{}] Processing {:<14} {}", _name, fd->documentation.mnemonic, seq.text());
        }
        else
            vtTraceSequenceLog()("[{}] Processing unknown sequence: {}", _name, seq.text());
    }
#endif

    // std::cerr << std::format("\t{} \t; {}\n", seq,
    //         seq.functionDefinition() ? seq.functionDefinition()->comment : ""sv);

    _terminal->incrementInstructionCounter();
    Function const* funcSpec = seq.functionDefinition(_terminal->supportedSequences());
    // A served session executes only what draws, so it is asked first: no designation, soft font or
    // level-gated sequence slips past it.
    if (_settings->sequences == SequenceAllowance::ServedTab
        && (funcSpec == nullptr || !servedTabExecutes(*funcSpec)))
        return;

    // A loaded soft font takes over its designator, a standard one included (DEC STD 070: a downloaded set
    // is selected by the Dscs it was loaded under), so it is asked before the function table is.
    if (seq.category() == FunctionCategory::ESC && tryDesignateSoftFont(seq))
        return;

    if (funcSpec != nullptr)
    {
        // Name the zone after the sequence it is executing, so the timeline reads SGR/CUP/ED rather
        // than a wall of identical processSequence rows. The mnemonic is a string_view over a
        // constexpr literal, so this hands Tracy a pointer it can keep.
        ZoneName(funcSpec->documentation.mnemonic.data(), funcSpec->documentation.mnemonic.size());
        applyAndLog(*funcSpec, seq);
    }
    else if (seq.category() == FunctionCategory::ESC && tryHandleSCS(seq))
        ; // Handled as SCS designation (e.g., DRCS two-byte designators)
    else if (auto const sel = seq.selector();
             std::ranges::any_of(_terminal->allSequences(),
                                 [&sel](Function const& fn) noexcept { return compare(sel, fn) == 0; }))
        ; // Recognised sequence, but gated out at the current operating level (set by DECSCL): a
          // terminal operating below a sequence's conformance level silently ignores it -- exactly as a
          // real VT220 ignores a VT300 query. It is NOT unknown, so it must not be logged as such; doing
          // so would report correct level-gating as an "ignored sequence" diagnostic. A linear scan is
          // required here because the full table is only partially sorted (activeSequences() is sorted
          // for select()'s binary search; the gated remainder is not), and this path is cold anyway.
    else if (vtParserLog)
        vtParserLog()("Unknown VT sequence: {}", seq);
}

namespace
{
    // DCS response status codes for SBQUERY.
    constexpr auto SBQueryResponseDisabled = std::string_view("\033P>0b\033\\");
    constexpr auto SBQueryResponseSuccess = std::string_view("\033P>1b");
    constexpr auto SBQueryResponseAuthRequired = std::string_view("\033P>2b\033\\");
    constexpr auto SBQueryResponseAuthFailed = std::string_view("\033P>3b\033\\");
    constexpr auto DcsTerminator = std::string_view("\033\\");

    /// The text of one command block as the semantic-block query reply reports it.
    struct CommandBlockText
    {
        std::string prompt;      ///< Its prompt lines, which hold the command the user typed.
        std::string output;      ///< What the command printed.
        int outputLineCount = 0; ///< The number of lines @ref output spans.
    };

    /// @return @p value, a JSON value already, or `null` when there is none.
    [[nodiscard]] std::string jsonOrNull(std::optional<std::string> value)
    {
        return std::move(value).value_or("null");
    }

    /// Formats a single command block as a JSON object.
    ///
    /// The command line is untrusted -- whatever wrote to the PTY reported it -- and the reply goes back to
    /// the PTY, so it is sanitised as for insertion first, as every other sink reads it through
    /// CommandLineText.
    /// @param block The block's record.
    /// @param text The text of its own rows.
    std::string formatBlockJson(CommandBlockRecord const& block, CommandBlockText const& text)
    {
        // Version 2 appends its keys after every key of version 1, which keep their spelling, order and
        // meaning: a reader of version 1 reads a version-2 reply as it read one before.
        return std::format(
            R"({{"command":{},"prompt":{},"output":{},"exitCode":{},"finished":{},"outputLineCount":{},)"
            R"("id":{},"cwd":{},"startedAt":{},"durationMs":{}}})",
            block.commandLineSource != CommandLineSource::None ? jsonString(block.commandLine.insertable())
                                                               : "null",
            jsonString(text.prompt),
            jsonString(text.output),
            block.exitCode.value_or(-1),
            block.state == CommandBlockState::Finished ? "true" : "false",
            text.outputLineCount,
            unbox(block.id),
            jsonOrNull(block.workingDirectory.path.empty()
                           ? std::nullopt
                           : std::optional { jsonString(block.workingDirectory.path) }),
            jsonOrNull(block.commandStartedAt.transform([](auto instant) {
                return std::format(R"("{:%FT%T}Z")", std::chrono::floor<std::chrono::milliseconds>(instant));
            })),
            jsonOrNull(block.duration.transform([](auto duration) {
                return std::format("{}",
                                   std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
            })));
    }

    /// How many columns zsh leaves between a right prompt and the right margin by default
    /// (ZLE_RPROMPT_INDENT).
    constexpr auto MaxRightPromptIndent = 1;

    /// How many blanks at least set a right prompt apart from what precedes it on its row.
    constexpr auto MinRightPromptGap = 2;

    /// Where a right prompt begins on the logical line whose rows are [@p head, @p last], guessed from its
    /// looks alone: the fallback for a line the shell marked none on (OSC 133;P;k=r), as zsh's integrations
    /// do not.
    ///
    /// zsh's RPROMPT stays beside the typed command once Enter is pressed (unless TRANSIENT_RPROMPT is set).
    /// So a run of text on the last row that ends at the right margin, or at most MaxRightPromptIndent
    /// columns short of it, and stands at least MinRightPromptGap blanks clear of what precedes it, is taken
    /// for a right prompt. The price: typed input that itself reaches the margin after such a run of blanks
    /// is cut there too.
    /// @param grid The grid the rows are in.
    /// @param head The logical line's head.
    /// @param last Its last row, where the right margin is.
    /// @param begin The logical column the input begins at; nothing before it is looked at.
    /// @return The logical column the right prompt begins at, or nullopt when there seems to be none.
    [[nodiscard]] std::optional<ColumnOffset> guessedRightPromptColumn(Grid const& grid,
                                                                       LineOffset head,
                                                                       LineOffset last,
                                                                       ColumnOffset begin)
    {
        auto const width = unbox<int>(grid.pageSize().columns);
        auto const rowStart = (unbox<int>(last) - unbox<int>(head)) * width;
        auto const& row = grid.lineAt(last);
        auto const rowEnd = std::min(width, unbox<int>(row.size()));

        auto blanks = 0;
        auto continuation = 0; // the cells a wide character covers beyond its first
        auto runStart = std::optional<int> {};
        auto runEnd = -1;
        for (auto const column: std::views::iota(std::clamp(unbox<int>(begin) - rowStart, 0, rowEnd), rowEnd))
        {
            if (continuation > 0)
            {
                --continuation;
                continue;
            }
            auto const cell = ColumnOffset::cast_from(column);
            if (row.cellEmptyAt(cell))
            {
                ++blanks;
                continue;
            }
            if (blanks >= MinRightPromptGap)
                runStart = column;
            blanks = 0;
            continuation = row.cellWidthAt(cell) - 1;
            runEnd = column + continuation;
        }

        if (!runStart || runEnd < width - 1 - MaxRightPromptIndent)
            return std::nullopt;
        return ColumnOffset::cast_from(rowStart + *runStart);
    }

    /// @return The logical line whose head is @p head, by the name a scroll keeps.
    [[nodiscard]] StableLine stableLineAt(Grid const& grid, LineOffset head) noexcept
    {
        return StableLine { .id = grid.stableLineIdOf(head), .generation = grid.stableIdGeneration() };
    }

    /// Where a right prompt begins on the logical line [@p head, @p last] of the prompt in progress, if it
    /// carries one.
    ///
    /// Where the shell marked one (OSC 133;P;k=r), there -- unless the command has been drawn over it since:
    /// zsh shows RPROMPT only while a blank at least stands between it and the command, and draws the command
    /// over it once the command reaches it. Where the shell marked none, guessedRightPromptColumn() guesses,
    /// on a line it marked the input's beginning on.
    /// @param grid The grid the rows are in.
    /// @param marks What the shell marked on the lines of the prompt in progress.
    /// @param head The logical line's head.
    /// @param last Its last row.
    /// @param promptEnd Where on this line the input begins, if the shell marked it (;B).
    /// @return The logical column the right prompt begins at, or nullopt when there is none.
    [[nodiscard]] std::optional<ColumnOffset> rightPromptColumn(Grid const& grid,
                                                                LivePromptMarks const& marks,
                                                                LineOffset head,
                                                                LineOffset last,
                                                                std::optional<ColumnOffset> promptEnd)
    {
        auto const begin = promptEnd.value_or(ColumnOffset(0));
        auto const marked = marks.rightPromptOn(stableLineAt(grid, head));
        if (!marked)
            return promptEnd ? guessedRightPromptColumn(grid, head, last, begin) : std::nullopt;
        if (*marked <= begin)
            return std::nullopt;

        // The cell left of it, which a blank must still fill; a mark past the line's rows has none.
        auto const column = *marked - ColumnOffset(1);
        auto const before = grid.cellAtLogicalColumn(head, column, last);
        if (grid.logicalColumnOf(before) != column || !grid.lineAt(before.line).cellEmptyAt(before.column))
            return std::nullopt;
        return marked;
    }

    /// Feeds a Screen's grid to the live-prompt and fold scans, walking backwards from a starting line.
    ///
    /// The adapter half of the PromptRegionLineSource and FoldLineSource seams: the scans themselves live in
    /// PromptRegion.cpp and Folding.cpp and know nothing about a Grid, which is what lets them be tested
    /// against a plain vector of lines.
    ///
    /// It presents the grid's physical lines as the LOGICAL lines the shell actually wrote: a head plus
    /// the continuations a wrap chopped it into are one line here, which is the only unit the OSC 133
    /// marks are stamped on and therefore the only unit a resize cannot disturb.
    ///
    /// The walk is LAZY, and that is the whole point of hasLineAt() being a predicate rather than a count:
    /// this runs under the terminal lock. Counting the logical lines up front would mean climbing the entire
    /// scrollback — 100'000 lines at the configurable limit — before the scan had looked at a single flag,
    /// when a scan wants the handful of lines above where it starts. So it climbs exactly as far as it is
    /// asked to, and keeps nothing but the line it is standing on: the scan is a single forward pass, so
    /// nothing older is ever needed.
    // Implements both line sources: the scans walk the same lazy, reflow-safe climb over logical lines,
    // differing only in what they ask about each one. One hasLineAt() override satisfies both.
    class GridCommandBlockLines final: public PromptRegionLineSource, public FoldLineSource
    {
      public:
        /// @param grid The grid to walk. Must outlive this source.
        /// @param fromLine The line to start at; the walk proceeds upwards from there into the history.
        GridCommandBlockLines(Grid const& grid, LineOffset fromLine):
            _grid { grid },
            _fromLine { fromLine },
            _historyTop { -boxed_cast<LineOffset>(grid.historyLineCount()) },
            _head { grid.logicalLineHead(fromLine) }
        {
        }

        [[nodiscard]] bool hasLineAt(size_t index) const override { return seekTo(index); }

        [[nodiscard]] LineFlags flagsAt(size_t index) const override { return headAt(index).flags(); }

        [[nodiscard]] LogicalLineMarks marksAt(size_t index) const override
        {
            auto const& head = headAt(index);
            return { .flags = head.flags(),
                     .promptEndOffset = head.promptEndOffset(),
                     .commandEndOffset = head.commandEndOffset() };
        }

        /// The physical lines the logical line @p index is chopped into.
        ///
        /// Public so a caller that scanned by INDEX can translate the result back into grid coordinates;
        /// the scan itself never deals in physical lines.
        [[nodiscard]] std::pair<LineOffset, LineOffset> physicalExtentOf(size_t index) const
        {
            return extentOf(index);
        }

        [[nodiscard]] int64_t stableIdAt(size_t index) const override
        {
            return _grid.stableLineIdOf(headOffsetAt(index));
        }

        [[nodiscard]] int64_t lastPhysicalStableIdAt(size_t index) const override
        {
            return _grid.stableLineIdOf(extentOf(index).second);
        }

      private:
        /// Climbs to the logical line @p index, one line at a time, and stands there.
        /// @return false once the walk has run past the top of the history — there is no such line.
        [[nodiscard]] bool seekTo(size_t index) const
        {
            Require(index >= _index); // the scan only ever walks forwards

            while (_index < index)
            {
                if (_head <= _historyTop)
                    return false;
                _previousHead = _head;
                _head = _grid.logicalLineHead(_head - LineOffset(1));
                ++_index;
            }
            return true;
        }

        [[nodiscard]] Line const& headAt(size_t index) const { return _grid.lineAt(headOffsetAt(index)); }

        /// Where the logical line @p index begins.
        [[nodiscard]] LineOffset headOffsetAt(size_t index) const
        {
            Require(index == _index); // always preceded by the hasLineAt() that walked us here
            return _head;
        }

        /// The physical lines the logical line @p index is chopped into: its head, and everything below it
        /// up to the head of the logical line after it.
        [[nodiscard]] std::pair<LineOffset, LineOffset> extentOf(size_t index) const
        {
            Require(index == _index);
            auto const last = _index == 0 ? _fromLine : _previousHead - LineOffset(1);
            return { _head, std::max(_head, last) };
        }

        Grid const& _grid;
        LineOffset _fromLine;
        LineOffset _historyTop;

        // Where the lazy walk currently stands. Mutable because the source is handed to the scan as a
        // const&: climbing is how it ANSWERS, not a change to what it says.
        mutable size_t _index = 0;        ///< The logical line _head refers to.
        mutable LineOffset _head;         ///< Its first physical line.
        mutable LineOffset _previousHead; ///< The head of the logical line below it (unused at index 0).
    };
} // namespace

void Screen::handleSemanticBlockQuery(Sequence const& seq)
{
    // If mode 2034 is disabled, reply with error DCS.
    if (!_terminal->isModeEnabled(DECMode::SemanticBlockProtocol))
    {
        reply(SBQueryResponseDisabled);
        return;
    }

    // Validate authentication token (params 2..5).
    auto const& tracker = _terminal->semanticBlockTracker();
    if (seq.parameterCount() < 6)
    {
        reply(SBQueryResponseAuthRequired);
        return;
    }

    // A part left out is not the part zero, and the parser reads every number past 65535 as 65535, which
    // therefore stands for all of them: a token never has such a part, so none out of range can match.
    auto candidateToken = SemanticBlockTracker::Token {};
    for (auto const index: std::views::iota(size_t { 0 }, candidateToken.size()))
    {
        auto const part = seq.paramOpt<uint16_t>(index + 2);
        if (!part || *part > MaxSemanticBlockTokenPart)
        {
            reply(SBQueryResponseAuthFailed);
            return;
        }
        candidateToken[index] = *part;
    }
    if (!tracker.validateToken(candidateToken))
    {
        reply(SBQueryResponseAuthFailed);
        return;
    }

    auto const& blocks = _terminal->commandBlocks();
    switch (seq.paramPositiveOr(0, SBQueryType::LastCommand)) // Ps: a zero, like none, is the default
    {
        case SBQueryType::LastCommand: replyWithBlocks(tracker.finishedBlocks(blocks, 1)); return;
        case SBQueryType::LastNumberOfCommands:
            replyWithBlocks(tracker.finishedBlocks(blocks, seq.paramPositiveOr(1, size_t { 1 }))); // Pn
            return;
        case SBQueryType::InProgress: {
            auto const* const block = tracker.inProgressBlock(blocks);
            replyWithBlocks(std::span { &block, block ? 1U : 0U }); // the one block in progress, or none
            return;
        }
        case SBQueryType::BlockById: {
            auto const* const block = tracker.blockById(blocks, sbQueryBlockId(seq));
            replyWithBlocks(std::span { &block, block ? 1U : 0U }); // the block, or none this reader may see
            return;
        }
        default:
            // A query this terminal does not know is answered as one with no data, never as another it does.
            reply(SBQueryResponseDisabled);
            return;
    }
}

void Screen::replyWithBlocks(std::span<CommandBlockRecord const* const> newestFirst)
{
    if (newestFirst.empty())
    {
        reply(SBQueryResponseDisabled);
        return;
    }

    // Each record with the text of its own rows, split into prompt and output as the block actions split it,
    // but whole: the blank lines that end a part are lines of it too. The rows are the primary screen's,
    // whichever screen the query arrived on.
    auto const& grid = _terminal->primaryScreen().grid();
    auto const linesOf = [&](LineOffset anchor, CommandBlockPart part) {
        auto const rows = _terminal->commandBlockRowsAt(anchor, part);
        if (!rows)
            return std::vector<std::string> {};
        return std::ranges::to<std::vector>(
            logicalLinesOf(grid, *rows) | std::views::transform([&grid](CommandBlockLine const& line) {
                return grid.logicalLineText(
                    line.head, line.last, line.begin, line.end, CaptureRendition::PlainText);
            }));
    };
    auto const textOf = [&](CommandBlockRecord const& block) {
        auto const anchor = _terminal->commandBlockAnchor(block);
        if (!anchor)
            return CommandBlockText {}; // every row of it has left the grid
        auto const output = linesOf(*anchor, CommandBlockPart::Output);
        return CommandBlockText {
            .prompt = core::joinWith(linesOf(*anchor, CommandBlockPart::Prompt), "\n"),
            .output = core::joinWith(output, "\n"),
            .outputLineCount = static_cast<int>(output.size()),
        };
    };

    // Oldest first.
    auto json = std::string {};
    for (auto const* const block: newestFirst | std::views::reverse)
    {
        if (!json.empty())
            json += ',';
        json += formatBlockJson(*block, textOf(*block));
    }
    reply(R"({}{{"version":2,"blocks":[{}]}}{})", SBQueryResponseSuccess, json, DcsTerminator);
}

std::expected<LivePromptSpan, PromptRegionError> Screen::livePromptSpan() const
{
    auto const cursorLine = cursor().position.line;

    return findLivePromptRegion(GridCommandBlockLines { _grid, cursorLine }, MaxPromptScanLines)
        .transform([&](PromptRegion const& region) {
            // Back from logical-line INDICES into grid coordinates, over a FRESH walk: the source climbs
            // lazily and only forwards, so it cannot be asked about an index it has already passed.
            auto translator = GridCommandBlockLines { _grid, cursorLine };

            // Ascending order, for that same reason. The prompt ends on the line ;B landed on — the
            // cursor's own line when the shell emitted no ;B at all.
            auto const inputIndex = region.inputBegin.has_value() ? region.inputBeginIndex : 0;
            [[maybe_unused]] auto const inputReachable = translator.hasLineAt(inputIndex);
            auto const lastLine = translator.physicalExtentOf(inputIndex).second;

            [[maybe_unused]] auto const startReachable = translator.hasLineAt(region.startIndex);
            auto const firstLine = translator.physicalExtentOf(region.startIndex).first;

            return LivePromptSpan {
                .firstLine = firstLine,
                .lastLine = lastLine,
                .inputBegin = region.inputBegin,
            };
        });
}

std::optional<Screen::UnreflowedPrompt> Screen::unreflowedPrompt() const
{
    if (!_grid.reflowOnResize() || _promptRedraw == PromptRedraw::Never
        || _outputStartMarking == OutputStartMarking::Unseen)
        return std::nullopt;
    auto const span = livePromptSpan();
    if (!span || span->firstLine < LineOffset(0))
        return std::nullopt;

    // A prompt drawn after output that did not end its line shares that logical line with the output, and a
    // logical line is either reflowed or left whole: kitty leaves the rows from the prompt's own on, but the
    // output's rows above it would be cut with them.
    if (auto const& head = _grid.lineAt(span->firstLine);
        head.isFlagEnabled(LineFlag::CommandEnd) && head.commandEndOffset() != ColumnOffset(0))
        return std::nullopt;

    auto prompt = UnreflowedPrompt { .firstLine = span->firstLine };
    for (auto const row: std::views::iota(unbox<int>(span->firstLine), unbox<int>(pageSize().lines)))
    {
        auto const line = LineOffset::cast_from(row);
        if (!_grid.lineAt(line).wrapped())
            prompt.lines.emplace_back(line, stableLineAt(_grid, line));
    }
    return prompt;
}

void Screen::renameUnreflowedPromptLines(UnreflowedPrompt const& prompt, LineOffset moved, WidthChange width)
{
    auto const moveColumn = [width](ColumnOffset column) {
        return unreflowedColumn(column, width);
    };
    for (auto const& [row, name]: prompt.lines)
    {
        // A blank row below the cursor may have given way to the rows above.
        if (auto const now = row + moved; now < boxed_cast<LineOffset>(pageSize().lines))
            _livePromptMarks.rename(name, stableLineAt(_grid, now), moveColumn);
    }
}

std::vector<FoldRange> Screen::foldRanges(size_t maxScanLines) const
{
    // From the bottom of the page upwards, not from the cursor: a fold may hang off a block whose output
    // is still on the page below the cursor, and the walk has to have seen the CommandEnd that closes a
    // block before it can open it.
    return computeFoldRanges(GridCommandBlockLines { _grid, boxed_cast<LineOffset>(pageSize().lines) - 1 },
                             maxScanLines);
}

void Screen::setLogicalLineFlags(LineOffset line, LineFlags flags, bool enable) noexcept
{
    auto const head = _grid.logicalLineHead(line);
    auto const before = _grid.lineAt(head).flags();
    // A head still wrapped is a continuation whose own head has left the scrollback. Marked as it is, it
    // would be a continuation carrying a head's marks (@see HeadOnlyLineFlags), which reflow refuses -- so
    // it becomes the head it is now standing in for. logicalColumnOf() already counts from this row.
    if (enable && (flags & HeadOnlyLineFlags).any() && _grid.lineAt(head).wrapped())
        _grid.changingLineAt(head).setFlag(LineFlag::Wrapped, false);
    enableLineFlags(head, flags, enable);

    // The grid's own identity cannot stand in for this: a mark arriving on a page that has not scrolled
    // moves neither the generation nor the stable base, so a cache keyed on those alone would go on
    // reporting the ranges from before the command that has just finished. Only the shell's marks: no
    // fold hangs off a user mark, so a vi `mm` keeps the cache -- and the scan it saves.
    if ((flags & ShellMarkLineFlags).any())
        _terminal->invalidateFoldRanges();

    // The scrollbar places one tick per user mark from an index of their stable ids rather than by walking
    // the scrollback, and this funnel is the only way a mark is written here -- so it is where the index
    // hears about it.
    noteUserMarkChange(head, before);
}

void Screen::markLogicalLineAtCursorWithColumn(ColumnMark mark) noexcept
{
    auto const cursorPosition = cursor().position;
    auto const flag = mark == ColumnMark::PromptEnd ? LineFlag::PromptEnd : LineFlag::CommandEnd;
    auto const column = _grid.logicalColumnOf(cursorPosition);

    setLogicalLineFlags(cursorPosition.line, flag, true);

    auto& head = _grid.changingLineAt(_grid.logicalLineHead(cursorPosition.line));
    if (mark == ColumnMark::PromptEnd)
        head.setPromptEndOffset(column);
    else
        head.setCommandEndOffset(column);
}

void Screen::setMark()
{
    markLogicalLineAtCursor(LineFlag::Marked);
    _livePromptMarks.clear(); // an earlier prompt's right prompts are not this one's

    // A ;B always follows its own ;A, so a PromptEnd the line carries already is an older prompt's -- kept
    // by an erase, which keeps a row's marks -- and would be read as where this prompt's input begins. Not so
    // a CommandEnd: the line a ;D closes is routinely the line the next ;A opens.
    auto const head = _grid.logicalLineHead(cursor().position.line);
    if (!_grid.lineAt(head).isFlagEnabled(LineFlag::PromptEnd))
        return;
    setLogicalLineFlags(head, LineFlag::PromptEnd, false);
    _grid.changingLineAt(head).setPromptEndOffset(ColumnOffset(0));
}

ApplyResult Screen::processHierarchicalContext(std::string_view payload)
{
    // The single gate. Unsupported rather than Invalid: the payload may well be perfectly formed, the
    // terminal has simply been told not to read it. Refusing HERE is what makes the feature genuinely
    // off -- the ancestry stays empty, and every consumer of it is empty in consequence.
    if (_settings->contextSignalling == ContextSignalling::Disabled)
        return ApplyResult::Unsupported;

    auto const command = parseContextSequence(payload, _contextScratch);
    if (!command)
    {
        errorLog()("Ignoring malformed OSC 3008 sequence: {}", toString(command.error()));
        return ApplyResult::Invalid;
    }

    // The stack is terminal-global rather than per-screen: the ancestry describes the APPLICATION's
    // process tree, which an alternate-screen switch or a page change does not touch.
    auto const transition = _terminal->applyContextCommand(*command);
    synthesizeSemanticMarks(transition, *command);
    return ApplyResult::Ok;
}

ApplyResult Screen::processProgramStatus(std::string_view payload)
{
    auto const report = parseProgramStatus(payload);
    if (!report)
    {
        // Discarded whole, as program-status rev 0.4 says: the records stay as they were.
        if (vtParserLog)
            vtParserLog()("Ignoring OSC 7501 report: {}", toString(report.error()));
        return ApplyResult::Invalid;
    }
    // The records are terminal-global, not per screen: an alternate-screen switch does not touch them.
    _terminal->applyProgramStatus(*report);
    return ApplyResult::Ok;
}

namespace
{
    /// The command line an OSC 3008 `type=command` start carried, when it carried a non-empty `cmdline=`.
    [[nodiscard]] std::optional<std::string> commandLineOf(ContextCommand const& command)
    {
        if (!command.present.contains(ContextField::CommandLine) || command.commandLine.empty())
            return std::nullopt;
        return std::string { command.commandLine };
    }

    /// The exit code an OSC 133;D reports: its first parameter alone, for `key=value` parameters may follow
    /// it (WezTerm sends `D;1;aid=42`).
    /// @param parameters Everything after the "D", e.g. ";1;aid=42"; empty for a bare "D".
    /// @return The exit code; zero when there is none, or it is not a number.
    [[nodiscard]] int reportedExitCode(std::string_view parameters) noexcept
    {
        if (!parameters.starts_with(';'))
            return 0;
        parameters.remove_prefix(1);
        return core::toInteger<10, int>(parameters.substr(0, parameters.find(';'))).value_or(0);
    }
} // namespace

void Screen::synthesizeSemanticMarks(ContextTransition const& transition, ContextCommand const& command)
{
    // Only the shell/command cycle carries a positional guarantee. run0's `elevate` and
    // systemd-nspawn's `container` contexts are announced wherever the cursor happens to be, so a mark
    // derived from one would land on an arbitrary line.
    if (transition.subjectType != ContextType::Shell && transition.subjectType != ContextType::Command)
        return;

    auto& arbiter = _terminal->markArbiter();
    if (transition.subjectType == ContextType::Command)
    {
        if (command.verb == ContextVerb::Start)
            arbiter.observedContextCommandStart();
        else
            arbiter.observedContextCommandEnd();
    }

    // OSC 133 owns the session, so OSC 3008 may not open or close a block -- but a command's end= still
    // knows HOW it ended (a signal, a crash), which OSC 133;D's bare number cannot say. Which block's command
    // it was, if any, the store tells by the context each command ran in: a shell nested inside one runs
    // commands whose ends are not that block's.
    if (arbiter.contextMayEnrich() && transition.subjectType == ContextType::Command && isMainDisplay())
    {
        if (command.verb == ContextVerb::Start)
            _terminal->commandContextStarted(transition.subject);
        else if (transition.kind == ContextTransitionKind::Ended)
            _terminal->enrichCommandOutcome(transition.subject, command.outcome);
    }

    if (!arbiter.contextMayMark())
        return;

    // Which OSC 133 mark each transition stands in for, and why it lands where it does. The positions
    // are not a guess: they are where systemd's own PROMPT_COMMAND/PS0 hooks put these sequences.
    //
    //   type=shell, UPDATE   -> 133;A   emitted from PROMPT_COMMAND, before the prompt is painted, so
    //                                   the cursor is where the prompt is about to begin.
    //   type=command, start  -> 133;C   emitted from PS0, after the user pressed Enter, so the cursor
    //                                   is at the start of the output area.
    //   type=command, end    -> 133;D   emitted from PROMPT_COMMAND, so the cursor is still standing
    //                                   where the output left it -- which is why the column is
    //                                   recoverable here and worth recording.
    //
    // There is deliberately NO 133;B equivalent: OSC 3008 has no event at the prompt/input border, so
    // PromptRegion::inputBegin stays nullopt -- a state PromptRegion documents as supported for shells
    // that emit only ;A.
    //
    // A type=shell PUSH marks nothing: systemd opens that context when profile.d is sourced, which can
    // be arbitrarily far above the first prompt, and a mark there would land on the motd.
    auto const mayFeedBlocks = arbiter.contextMayFeedBlocks();
    auto const feedsBlocks = mayFeedBlocks && isMainDisplay();
    switch (transition.subjectType)
    {
        case ContextType::Shell:
            if (transition.kind != ContextTransitionKind::Updated
                && transition.kind != ContextTransitionKind::ReturnedTo)
                return;
            setMark();
            if (feedsBlocks)
                _terminal->beginCommandBlock();
            if (mayFeedBlocks)
                _terminal->autoCollapseOnNewPrompt();
            return;
        case ContextType::Command:
            if (command.verb == ContextVerb::Start)
            {
                // No DepthExceeded guard here: a refused push carries no subject, so its transition
                // reports ContextType::None and the type test at the top of this function has already
                // returned. Restating it read as a second gate and was dead code.
                markOutputStart();
                if (feedsBlocks)
                {
                    auto commandLine = commandLineOf(command);
                    auto const source = commandLine ? CommandLineSource::Reported : CommandLineSource::None;
                    _terminal->beginCommand(std::move(commandLine), source);
                }
            }
            else if (transition.kind == ContextTransitionKind::Ended)
            {
                markLogicalLineAtCursorWithColumn(ColumnMark::CommandEnd);
                if (feedsBlocks)
                    _terminal->endCommand(command.outcome.asShellExitCode(), command.outcome);
            }
            return;
        default: return;
    }
}

void Screen::processShellIntegration(std::string const& cmd)
{
    if (cmd.empty())
        return;

    // The shell speaks OSC 133 itself, so it owns this session's marks from here on and OSC 3008
    // contributes metadata only. Recorded before the switch, so every sub-command counts -- a shell
    // integration that emits only ;A still settles the question.
    _terminal->markArbiter().observedShellIntegration();

    // The marks are stamped on every page; the command blocks are fed from the main display alone -- the
    // alternate screen included, for a shell can be left drawing there by a full-screen program that died
    // without leaving it. Their rows are stamped on the primary screen whichever fed them.
    auto const feedsBlocks = isMainDisplay();

    // The logical line the cursor is on, as the marks the rows have no room for name it.
    auto const cursorLine = [this] {
        return stableLineAt(_grid, _grid.logicalLineHead(cursor().position.line));
    };

    // A part of the prompt in progress, of @p kind, starts here: no prompt and no block of its own. Only a
    // right prompt (k=r) is worth remembering: where it begins, which the command line read off the grid at
    // ;C must leave out.
    auto const startPromptPart = [this, &cursorLine](PromptKind kind) {
        if (kind == PromptKind::Right)
            _livePromptMarks.markRightPrompt(cursorLine(), _grid.logicalColumnOf(cursor().position));
    };

    switch (cmd[0])
    {
        case 'A':
        case 'N': {
            // A further line of the prompt in progress (k=c or k=s: PS2, and reedline -- Nushell 0.111+ --
            // before every continuation line) or a right prompt beside it (k=r) starts no new prompt: marking
            // it a head would end the block being typed. As no A does the fresh-line here (below), such an A
            // is the ;P of its kind -- iTerm2 reads the kind off A, N and P alike -- and leaves what the
            // prompt said about redrawing itself as it was.
            if (auto const kind = promptKindOf(cmd.substr(1)); kind != PromptKind::Initial)
            {
                startPromptPart(kind);
                break;
            }

            // ;N announces a new command, which may first end the one before: what a new prompt does here
            // anyway (an unfinished command is closed at the next prompt). Neither does the fresh-line the
            // semantic-prompts proposal asks of them, for kitty, foot and Konsole do none, and a line break
            // the shell did not print would change what it drew.
            //
            // `click_events=1` (click-to-move in the prompt) is accepted and ignored: prompt editing, not
            // blocks, and a follow-up of its own.
            //
            // Each prompt says for itself whether the shell redraws it on a resize, as kitty reads it.
            _promptRedraw = promptRedrawOf(cmd.substr(1));

            // A command's output that started on this line and was never ended -- a shell that sends ;C but
            // no ;D, after a command that printed no line -- ends here, where this prompt starts, as a ;D
            // would have ended it. The line then reads as the prompt it now is: kitty reads a line by its
            // last mark.
            if (auto const& head = _grid.lineAt(_grid.logicalLineHead(cursor().position.line));
                head.isFlagEnabled(LineFlag::OutputStart) && !head.isFlagEnabled(LineFlag::CommandEnd))
                markLogicalLineAtCursorWithColumn(ColumnMark::CommandEnd);

            setMark();
            if (feedsBlocks)
                _terminal->beginCommandBlock();
            _terminal->autoCollapseOnNewPrompt();
            break;
        }
        case 'B':
        case 'I': {
            // Recorded unconditionally, for the reason given at ;C below.
            //
            // Along with WHERE the prompt stopped. The shell emits ;B the moment it has finished painting
            // and hands the line over, so the cursor stands exactly on the border between what the shell
            // wrote and what the user is about to type. That border is the only thing that can tell an
            // accessibility client — or anything else asking about the LIVE prompt — where the prompt
            // area ends, and it cannot be recovered afterwards: once the user types, the two are the same
            // run of cells.
            markLogicalLineAtCursorWithColumn(ColumnMark::PromptEnd);

            // ;I is ;B whose input ends with its line, so the command line read off the grid at ;C ends there
            // too; the later of the two said on a line counts.
            _livePromptMarks.markInputEnd(cursorLine(),
                                          cmd[0] == 'I' ? InputEnd::AtLineEnd : InputEnd::AtOutputStart);
            break;
        }
        case 'L': {
            // Fresh-line: a CR LF, unless the cursor already stands where a CR would put it (WezTerm compares
            // with the left margin the same way).
            auto const column = _cursor.position.column;
            moveCursorToBeginOfLine();
            if (_cursor.position.column != column)
                linefeed();
            break;
        }
        case 'P': startPromptPart(promptKindOf(cmd.substr(1))); break;
        case 'C': {
            // An empty command line says nothing about the command -- commandLineOf() refuses an empty OSC
            // 3008 cmdline= for the same reason -- so it is recovered as if none were sent.
            auto commandLine = reportedCommandLine(cmd.substr(1));
            auto source = commandLine ? CommandLineSource::Reported : CommandLineSource::None;

            // Read off the grid BEFORE the OutputStart below is stamped, for the reason recoverCommandLine()
            // gives.
            if (!commandLine && feedsBlocks)
            {
                commandLine = recoverCommandLine();
                if (commandLine)
                    source = CommandLineSource::Recovered;
            }

            // The line flags are terminal MEMORY, and are recorded unconditionally — exactly as OSC 133;A's
            // Marked flag always has been. The shell said where this command's output begins, so the
            // terminal remembers it. DEC mode 2034 gates the semantic-block READER PROTOCOL (the session
            // token, the DCS query), not what the terminal knows about its own scrollback or its command
            // blocks. Gating the flags too made every feature built on them — "copy last command output",
            // precise mark navigation — impossible for a shell that speaks plain OSC 133.
            markOutputStart();

            if (feedsBlocks)
                _terminal->beginCommand(std::move(commandLine), source);
            break;
        }
        case 'D': {
            // Recorded unconditionally, for the reason given at ;C above.
            //
            // Along with WHERE on that line the command's output actually stopped. The shell emits ;D from
            // its precmd hook, so the cursor is still standing wherever the output left it — and when that
            // output did not end in a newline, the prompt about to be printed lands on the very same line.
            // Remembering the column is what later tells the two apart; without it a copy of the command's
            // output either swallows the next prompt or loses its own last line.
            markLogicalLineAtCursorWithColumn(ColumnMark::CommandEnd);

            if (feedsBlocks)
                _terminal->endCommand(reportedExitCode(cmd.substr(1)), ContextOutcome {});
            break;
        }
        default: break;
    }
}

void Screen::markOutputStart()
{
    markLogicalLineAtCursor(LineFlag::OutputStart);
    _outputStartMarking = OutputStartMarking::Seen;
}

void Screen::setActiveContextId(ContextId id) noexcept
{
    _stamp.contextId = id;
    restampCursorLogicalLine(LineProvenance { .contextId = id, .blockId = {}, .bornAt = 0 });
}

void Screen::setActiveBlockId(CommandBlockId id) noexcept
{
    _stamp.blockId = id;
    restampCursorLogicalLine(LineProvenance { .contextId = {}, .blockId = id, .bornAt = 0 });
}

void Screen::forgetBlockIds() noexcept
{
    for (auto const row: std::views::iota(unbox<int>(_grid.addressableTop()), unbox<int>(pageSize().lines)))
    {
        auto const offset = LineOffset::cast_from(row);
        if (!_grid.lineAt(offset).blockId())
            continue;
        // changingLineAt(), not lineAt(): most such rows sit in the scrollback, which the delta scan only
        // covers for a row announced through it.
        _grid.changingLineAt(offset).forgetBlock();
    }
}

void Screen::restampCursorLogicalLine(LineProvenance const& transition) noexcept
{
    if (transition == LineProvenance {})
        return; // nothing to hand out, and no reason to announce a scrollback row as changing

    // Up from the cursor's row to the logical line's head, in one walk. A line a single-line `cat` of a
    // megabyte wrote is most of the history, and a prompt drawn at its end is followed by a ;C handing out
    // the same block again.
    auto const rowsUp =
        std::views::iota(-unbox<int>(_grid.historyLineCount()), unbox<int>(_cursor.position.line) + 1)
        | std::views::reverse;
    for (auto const row: rowsUp)
    {
        // changingLineAt(), not lineAt(): a logical line's head may sit in the scrollback, which the delta
        // scan only covers for a row announced through it. But only for a row the transition changes:
        // announcing one costs that deeper scan whatever then happens to it, and a context change is fanned
        // out to every screen.
        ++_restampWork;
        auto const offset = LineOffset::cast_from(row);
        auto const& line = _grid.lineAt(offset);
        if (!line.wouldRelabel(transition))
            return; // it carries the ids, and so does every row of the line above it
        auto const block = line.blockId();
        _grid.changingLineAt(offset).relabel(transition);

        // A new prompt took the row from an older block, whose head may have been on it.
        if (block != CommandBlockId {} && line.blockId() != block)
            ++_blockRowChanges;

        if (!line.wrapped())
            return; // the line's head
    }
}

std::optional<std::string> Screen::recoverCommandLine() const
{
    auto const span = livePromptSpan();
    if (!span || !span->inputBegin)
        return std::nullopt;

    // From the prompt's ;B to the cursor, line by logical line, in LOGICAL columns, so a resize in between
    // moves nothing; a line break the user typed is kept as a newline. A line carrying PromptEnd -- the
    // prompt's own, or a continuation prompt the shell marked the same way -- is read from its own ;B
    // column; any other from its start, for nothing tells a continuation prompt there from typed text.
    auto const end = cursor().position;
    auto text = std::string {};
    auto inInput = false;
    for (auto const row: std::views::iota(unbox<int>(span->firstLine), unbox<int>(end.line) + 1))
    {
        auto const head = LineOffset::cast_from(row);
        auto const& line = _grid.lineAt(head);
        if (head != span->firstLine && line.wrapped())
            continue; // read with the head it continues
        auto const marked = line.isFlagEnabled(LineFlag::PromptEnd);
        if (!inInput && !marked)
            continue; // a row of the prompt above the one its input begins on

        // Read no further than decides a truncation: the store keeps no more, and a hostile shell must not
        // make the terminal copy an unbounded region of the grid between a ;B and a ;C.
        if (text.size() > MaxRecordedCommandLineBytes)
            break;
        if (inInput)
            text += '\n';
        inInput = true;

        auto const last = _grid.logicalLineEnd(head, end.line);
        auto const promptEnd = marked ? std::optional { line.promptEndOffset() } : std::nullopt;
        auto const begin = promptEnd.value_or(ColumnOffset(0));
        auto until = last == end.line ? std::optional { _grid.logicalColumnOf(end) } : std::nullopt;
        // A prompt's line may carry a right prompt beside the input, which stays there after Enter.
        if (auto const rightPrompt = rightPromptColumn(_grid, _livePromptMarks, head, last, promptEnd))
            until = std::min(until.value_or(*rightPrompt), *rightPrompt);
        text += _grid.logicalLineText(head,
                                      last,
                                      begin,
                                      until,
                                      CaptureRendition::PlainText,
                                      MaxRecordedCommandLineBytes
                                          - std::min(text.size(), MaxRecordedCommandLineBytes));

        // A prompt that ended with ;I rather than ;B said its input ends with this line.
        if (marked && _livePromptMarks.inputEndOn(stableLineAt(_grid, head)) == InputEnd::AtLineEnd)
            break;
    }

    // The cursor at ;C may stand below rows the shell drew under its input: a spacer endo starts with U+00A0
    // so that the row is never blank. Read up to the cursor, such a row is a line break and white space, and
    // a trim that knew only ASCII's would keep both.
    text.resize(trimTrailingWhiteSpace(text).size());
    if (text.empty())
        return std::nullopt;
    return text;
}

bool Screen::isMainDisplay() const noexcept
{
    return this == &_terminal->primaryScreen() || this == &_terminal->alternateScreen();
}

void Screen::applyAndLog(Function const& function, Sequence const& seq)
{
    auto const result = apply(function, seq);
    switch (result)
    {
        case ApplyResult::Invalid: vtParserLog()("Invalid VT sequence: {}", seq); break;
        case ApplyResult::Unsupported: vtParserLog()("Unsupported VT sequence: {}", seq); break;
        case ApplyResult::Ok: break;
    }

    // Verify after *every* sequence, not only after one that reported Ok.
    //
    // A handler validates its parameters as it goes, so a sequence can mutate the screen and only then
    // decide it is Unsupported or Invalid -- and such a sequence used to escape the check entirely. The
    // damage it did then surfaced later, on whichever innocent sequence happened to come next, which is
    // exactly how a DECSNLS that resized the wrong axis got blamed on a DSR that cannot move a cursor.
    //
    // Compiled out unless CONTOUR_VERIFY_STATE, so it costs a release build nothing.
    _terminal->verifyState();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
ApplyResult Screen::apply(Function const& function, Sequence const& seq)
{
    // This function assumed that the incoming instruction has been already resolved to a given
    // FunctionDefinition
    switch (function)
    {
        // C0
        case BEL: _terminal->bell(); break;
        case BS: backspace(); break;
        case TAB: moveCursorToNextTab(); break;
        case LF: linefeed(); break;
        // VT and FF index like LF, and in linefeed mode (LNM) they too perform a carriage return.
        // Route them through linefeed() so they honour LNM (and smooth scroll) exactly as LF does.
        case VT: [[fallthrough]];
        case FF: linefeed(); break;
        case CR: moveCursorToBeginOfLine(); break;

        // ESC
        // SCS — G0
        case SCS_G0_SPECIAL: designateCharset(CharsetTable::G0, CharsetId::Special); break;
        case SCS_G0_BRITISH: designateCharset(CharsetTable::G0, CharsetId::British); break;
        case SCS_G0_USASCII: designateCharset(CharsetTable::G0, CharsetId::USASCII); break;
        case SCS_G0_FINNISH: designateCharset(CharsetTable::G0, CharsetId::Finnish); break;
        case SCS_G0_DUTCH: designateCharset(CharsetTable::G0, CharsetId::Dutch); break;
        case SCS_G0_NORWEGIAN: designateCharset(CharsetTable::G0, CharsetId::NorwegianDanish); break;
        case SCS_G0_FRENCH: designateCharset(CharsetTable::G0, CharsetId::French); break;
        case SCS_G0_FRENCHCANADIAN: designateCharset(CharsetTable::G0, CharsetId::FrenchCanadian); break;
        case SCS_G0_GERMAN: designateCharset(CharsetTable::G0, CharsetId::German); break;
        case SCS_G0_SPANISH: designateCharset(CharsetTable::G0, CharsetId::Spanish); break;
        case SCS_G0_SWEDISH: designateCharset(CharsetTable::G0, CharsetId::Swedish); break;
        case SCS_G0_SWISS: designateCharset(CharsetTable::G0, CharsetId::Swiss); break;
        case SCS_G0_TECHNICAL: designateCharset(CharsetTable::G0, CharsetId::Technical); break;
        // SCS — G1
        case SCS_G1_SPECIAL: designateCharset(CharsetTable::G1, CharsetId::Special); break;
        case SCS_G1_BRITISH: designateCharset(CharsetTable::G1, CharsetId::British); break;
        case SCS_G1_USASCII: designateCharset(CharsetTable::G1, CharsetId::USASCII); break;
        case SCS_G1_FINNISH: designateCharset(CharsetTable::G1, CharsetId::Finnish); break;
        case SCS_G1_DUTCH: designateCharset(CharsetTable::G1, CharsetId::Dutch); break;
        case SCS_G1_NORWEGIAN: designateCharset(CharsetTable::G1, CharsetId::NorwegianDanish); break;
        case SCS_G1_FRENCH: designateCharset(CharsetTable::G1, CharsetId::French); break;
        case SCS_G1_FRENCHCANADIAN: designateCharset(CharsetTable::G1, CharsetId::FrenchCanadian); break;
        case SCS_G1_GERMAN: designateCharset(CharsetTable::G1, CharsetId::German); break;
        case SCS_G1_SPANISH: designateCharset(CharsetTable::G1, CharsetId::Spanish); break;
        case SCS_G1_SWEDISH: designateCharset(CharsetTable::G1, CharsetId::Swedish); break;
        case SCS_G1_SWISS: designateCharset(CharsetTable::G1, CharsetId::Swiss); break;
        case SCS_G1_TECHNICAL: designateCharset(CharsetTable::G1, CharsetId::Technical); break;
        // SCS — G2/G3
        case SCS_G2_SPECIAL: designateCharset(CharsetTable::G2, CharsetId::Special); break;
        case SCS_G2_USASCII: designateCharset(CharsetTable::G2, CharsetId::USASCII); break;
        case SCS_G2_BRITISH: designateCharset(CharsetTable::G2, CharsetId::British); break;
        case SCS_G3_SPECIAL: designateCharset(CharsetTable::G3, CharsetId::Special); break;
        case SCS_G3_USASCII: designateCharset(CharsetTable::G3, CharsetId::USASCII); break;
        case SCS_G3_BRITISH: designateCharset(CharsetTable::G3, CharsetId::British); break;
        case DECALN: screenAlignmentPattern(); break;
        // S7C1T/S8C1T select 7- or 8-bit C1 transmission, but only from VT200 upward: at VT100 a real
        // VT500 ignores them -- xterm's `vtXX_level >= 2` guard.
        case S7C1T:
            if (_terminal->operatingLevel() != VTType::VT100)
                _terminal->setC1TransmissionMode(ControlTransmissionMode::S7C1T);
            break;
        case S8C1T:
            if (_terminal->operatingLevel() != VTType::VT100)
                _terminal->setC1TransmissionMode(ControlTransmissionMode::S8C1T);
            break;
        case DOCS_DEFAULT:
        case DOCS_UTF8:
            // Designate Other Coding System (ESC % @ selects ISO 8859-1, ESC % G selects UTF-8).
            // Contour's parser is always UTF-8, so both are accepted as no-ops for decoding: UTF-8 is
            // already the mode, and honouring the ISO 8859-1 default would need a Latin-1 decode path
            // Contour deliberately omits (remapping decoded codepoints would corrupt them -- see the
            // charset/UTF-8 constraint). Accepting them keeps applications that set their encoding at
            // startup (vttest) out of the unknown-sequence log.
            break;
        case DECID: sendDeviceAttributes(); break; // ESC Z: identify, answered like DA1
        case DECBI: backIndex(); break;
        case DECDHL_Top:
            configureCurrentLineSize({ LineFlag::DoubleWidth, LineFlag::DoubleHeightTop });
            break;
        case DECDHL_Bottom:
            configureCurrentLineSize({ LineFlag::DoubleWidth, LineFlag::DoubleHeightBottom });
            break;
        case DECDWL: //.
            configureCurrentLineSize({ LineFlag::DoubleWidth });
            break;
        case DECSWL: //.
            configureCurrentLineSize({});
            break;
        case DECFI: forwardIndex(); break;
        case DECKPAM: applicationKeypadMode(true); break;
        case DECKPNM: applicationKeypadMode(false); break;
        case DECRS: restoreCursor(); break;
        case DECSC: saveCursor(); break;
        case HTS: horizontalTabSet(); break;
        case IND: index(); break;
        case NEL:
            // Next Line is an index followed by a carriage return (xterm inlines the same pair). Both
            // now respect the left/right margins, so NEL scrolls only within the band -- and never when
            // the cursor sits outside it -- and returns the cursor to the left margin.
            index();
            moveCursorToBeginOfLine();
            break;
        case RI: reverseIndex(); break;
        case RIS: _terminal->hardReset(); break;
        case SS2: singleShiftSelect(CharsetTable::G2); break;
        case SS3: singleShiftSelect(CharsetTable::G3); break;
        case LS2: _cursor.charsets.lockingShift(CharsetTable::G2); break;
        case LS3: _cursor.charsets.lockingShift(CharsetTable::G3); break;
        case LS1R: _cursor.charsets.lockingShiftGR(CharsetTable::G1); break;
        case LS2R: _cursor.charsets.lockingShiftGR(CharsetTable::G2); break;
        case LS3R: _cursor.charsets.lockingShiftGR(CharsetTable::G3); break;
        case SPA:
            // Start of Protected Area (ISO 6429): guard cells written from here on with the ISO flag,
            // and arm ISO protection so the regular ED/EL/ECH spare those cells.
            _isoProtectionActive = true;
            _cursor.graphicsRendition.flags.enable(CellFlag::CharacterProtectedISO);
            break;
        case EPA:
            // End of Protected Area: stop guarding newly written cells. ISO protection itself stays
            // armed until a reset (matching xterm), so already-guarded cells keep surviving erases.
            _cursor.graphicsRendition.flags.disable(CellFlag::CharacterProtectedISO);
            break;

        // VT52 -- the legacy single-character escape grammar, dispatched only while the parser is in
        // VT52 mode (DECANM reset). Cursor moves and erases reuse the ANSI primitives.
        case VT52_CUU: moveCursorUp(LineCount(1)); break;
        case VT52_CUD: moveCursorDown(LineCount(1)); break;
        case VT52_CUF: moveCursorForward(ColumnCount(1)); break;
        case VT52_CUB: moveCursorBackward(ColumnCount(1)); break;
        case VT52_HOME: moveCursorTo(LineOffset(0), ColumnOffset(0)); break;
        case VT52_RI: reverseIndex(); break;
        case VT52_ED: clearToEndOfScreen(); break;
        case VT52_EL: clearToEndOfLine(); break;
        case VT52_CUP: {
            // ESC Y row col -- 1-based coordinates decoded by the parser; clamp to the page.
            auto const line = std::min(seq.paramOr(0, 1) - 1, unbox<int>(pageSize().lines) - 1);
            auto const column = std::min(seq.paramOr(1, 1) - 1, unbox<int>(pageSize().columns) - 1);
            moveCursorTo(LineOffset(std::max(0, line)), ColumnOffset(std::max(0, column)));
            break;
        }
        case VT52_GRAPHICS_ON:
            // Enter graphics mode: show the DEC special-graphics glyphs (xterm's SO). Designate G1 to
            // the special set and shift GL to it; VT52 exit / reset restores ASCII.
            designateCharset(CharsetTable::G1, CharsetId::Special);
            _cursor.charsets.lockingShift(CharsetTable::G1);
            break;
        case VT52_GRAPHICS_OFF:
            // Exit graphics mode: shift GL back to G0 (xterm's SI).
            _cursor.charsets.lockingShift(CharsetTable::G0);
            break;
        case VT52_DECID: reply("\033/Z"); break; // VT52 identify response.
        case VT52_DECKPAM: applicationKeypadMode(true); break;
        case VT52_DECKPNM: applicationKeypadMode(false); break;
        case VT52_ANSI:
            _terminal->setVT52Mode(false);
            break; // ESC < leaves VT52 for ANSI.

        // CSI
        case ANSISYSSC: restoreCursor(); break;
        case CBT:
            cursorBackwardTab(TabStopCount::cast_from(seq.paramPositiveOr(0, Sequence::Parameter { 1 })));
            break;
        case CHA: moveCursorToColumn(seq.paramPositiveOr<ColumnOffset>(0, ColumnOffset { 1 }) - 1); break;
        case CHT:
            cursorForwardTab(TabStopCount::cast_from(seq.paramPositiveOr(0, Sequence::Parameter { 1 })));
            break;
        case CNL:
            moveCursorToNextLine(LineCount::cast_from(seq.paramPositiveOr(0, Sequence::Parameter { 1 })));
            break;
        case CPL:
            moveCursorToPrevLine(LineCount::cast_from(seq.paramPositiveOr(0, Sequence::Parameter { 1 })));
            break;
        case ANSIDSR: return impl::ANSIDSR(seq, *this);
        case DSR: return impl::DSR(seq, *this, _terminal->operatingLevel());
        case CUB: moveCursorBackward(seq.paramPositiveOr<ColumnCount>(0, ColumnCount { 1 })); break;
        case CUD: moveCursorDown(seq.paramPositiveOr<LineCount>(0, LineCount { 1 })); break;
        case CUF: moveCursorForward(seq.paramPositiveOr<ColumnCount>(0, ColumnCount { 1 })); break;
        case CUP:
            moveCursorTo(LineOffset::cast_from(seq.paramPositiveOr<int>(0, 1) - 1),
                         ColumnOffset::cast_from(seq.paramPositiveOr<int>(1, 1) - 1));
            break;
        case CUU: moveCursorUp(seq.paramPositiveOr<LineCount>(0, LineCount { 1 })); break;
        case DA1: sendDeviceAttributes(); break;
        case DA2: sendTerminalId(); break;
        case DA3:
            // terminal identification, 4 hex codes
            reply("\033P!|C0000000\033\\");
            break;
        case DECREQTPARM: {
            // DECREPTPARM: CSI Psol ; Ppar ; Pnbits ; Pxspeed ; Prspeed ; Pclkmul ; Pflags x
            //
            // Psol echoes the request's Ps back, offset by 2. The rest describe a serial line that
            // has not existed for decades, so -- like every other terminal -- we report the same
            // fiction: no parity, eight bits, 38400 baud each way.
            auto constexpr NoParity = 1;
            auto constexpr EightBits = 1;
            auto constexpr Baud38400 = 128;
            auto constexpr ClockMultiplier = 1;
            auto constexpr StpFlags = 0;

            auto const ps = seq.paramOr(0, 0);
            if (ps != 0 && ps != 1)
                return ApplyResult::Invalid;

            reply("\033[{};{};{};{};{};{};{}x",
                  ps + 2,
                  NoParity,
                  EightBits,
                  Baud38400,
                  Baud38400,
                  ClockMultiplier,
                  StpFlags);
            break;
        }
        case DCH: deleteCharacters(seq.paramPositiveOr<ColumnCount>(0, ColumnCount { 1 })); break;
        case DECCARA: {
            auto const area = impl::readRectangularArea(seq, 0, origin(), pageSize());
            auto const top = LineOffset::cast_from(area.top);
            auto const left = ColumnOffset::cast_from(area.left);
            auto const bottom = LineOffset::cast_from(area.bottom);
            auto const right = ColumnOffset::cast_from(area.right);
            if (_rectangularAttributeMode)
            {
                for (auto row = top; row <= bottom; ++row)
                    for (auto column = left; column <= right; ++column)
                    {
                        auto cell = at(row, column);
                        impl::applySGR(cell, seq, 4, seq.parameterCount());
                    }
            }
            else
            {
                // Stream mode: iterate left-to-right, top-to-bottom
                for (auto row = top; row <= bottom; ++row)
                {
                    auto const colStart = (row == top) ? left : ColumnOffset(0);
                    auto const colEnd = (row == bottom) ? right : ColumnOffset(*pageSize().columns - 1);
                    for (auto column = colStart; column <= colEnd; ++column)
                    {
                        auto cell = at(row, column);
                        impl::applySGR(cell, seq, 4, seq.parameterCount());
                    }
                }
            }
        }
        break;
        case DECRARA: {
            auto const area = impl::readRectangularArea(seq, 0, origin(), pageSize());
            auto const top = LineOffset::cast_from(area.top);
            auto const left = ColumnOffset::cast_from(area.left);
            auto const bottom = LineOffset::cast_from(area.bottom);
            auto const right = ColumnOffset::cast_from(area.right);
            // Build a bitmask of CellFlags to toggle from the SGR params at position 4+
            auto flagsToToggle = CellFlags {};
            for (size_t i = 4; i < seq.parameterCount(); ++i)
            {
                switch (seq.param(i))
                {
                    case 0: break; // reset has no toggle equivalent
                    case 1: flagsToToggle.enable(CellFlag::Bold); break;
                    case 2: flagsToToggle.enable(CellFlag::Faint); break;
                    case 3: flagsToToggle.enable(CellFlag::Italic); break;
                    case 4: flagsToToggle.enable(CellFlag::Underline); break;
                    case 5: flagsToToggle.enable(CellFlag::Blinking); break;
                    case 7: flagsToToggle.enable(CellFlag::Inverse); break;
                    case 8: flagsToToggle.enable(CellFlag::Hidden); break;
                    case 9: flagsToToggle.enable(CellFlag::CrossedOut); break;
                    default: break;
                }
            }
            auto const toggleCell = [&](LineOffset row, ColumnOffset column) {
                auto cell = at(row, column);
                auto const oldFlags = cell.flags();
                auto const toggled = CellFlags::fromValue(oldFlags.value() ^ flagsToToggle.value());
                cell.resetFlags(toggled);
            };
            if (_rectangularAttributeMode)
            {
                for (auto row = top; row <= bottom; ++row)
                    for (auto column = left; column <= right; ++column)
                        toggleCell(row, column);
            }
            else
            {
                for (auto row = top; row <= bottom; ++row)
                {
                    auto const colStart = (row == top) ? left : ColumnOffset(0);
                    auto const colEnd = (row == bottom) ? right : ColumnOffset(*pageSize().columns - 1);
                    for (auto column = colStart; column <= colEnd; ++column)
                        toggleCell(row, column);
                }
            }
        }
        break;
        case DECCRA: {
            // The coordinates are affected by origin mode (DECOM), but not by the page margins.
            auto const sourceArea = impl::readRectangularArea(seq, 0, origin(), pageSize());
            auto const sourcePage = seq.paramOr(4, 0);

            // The destination is named by its top-left corner alone; its extent is the source's.
            auto const target = impl::readRectangularArea(seq, 5, origin(), pageSize());
            auto const targetTopLeft = CellLocation { .line = LineOffset::cast_from(target.top),
                                                      .column = ColumnOffset::cast_from(target.left) };
            auto const targetPage = seq.paramOr(7, 0);

            copyArea(sourceArea, sourcePage, targetTopLeft, targetPage);
        }
        break;
        case DECERA: {
            auto const area = impl::readRectangularArea(seq, 0, origin(), pageSize());
            eraseArea(unbox(area.top), unbox(area.left), unbox(area.bottom), unbox(area.right));
        }
        break;
        case DECFRA: {
            auto const ch = seq.paramOr(0, Sequence::Parameter { 0 });
            auto const area = impl::readRectangularArea(seq, 1, origin(), pageSize());
            fillArea(ch, unbox(area.top), unbox(area.left), unbox(area.bottom), unbox(area.right));
        }
        break;
        case DECDC: deleteColumns(seq.paramPositiveOr(0, ColumnCount(1))); break;
        case DECELR: _terminal->setLocatorMode(seq.paramOr(0, 0), seq.paramOr(1, 0)); break;
        case DECSLE: {
            auto params = std::vector<int> {};
            for (size_t i = 0; i < seq.parameterCount(); ++i)
                params.push_back(seq.paramOr(i, 0));
            _terminal->selectLocatorEvents(params);
            break;
        }
        case DECRQLP: _terminal->requestLocatorPosition(); break;
        case DECIC: insertColumns(seq.paramPositiveOr(0, ColumnCount(1))); break;
        case DECINVM: _terminal->invokeMacro(seq.paramOr(0, 0)); break;
        case DECSACE:
            // Ps=0 or 1 → stream mode, Ps=2 → rectangle mode
            _rectangularAttributeMode = (seq.paramOr(0, 1) == 2);
            break;
        // VT525 keyboard settings Contour remembers and reports through DECRQSS, but does not act on.
        case DECELF: _enableLocalFunctions = seq.paramOr(0, 0); break;
        case DECLFKC: _localFunctionKeyControl = seq.paramOr(0, 0); break;
        case DECSMKR: _modifierKeyReporting = seq.paramOr(0, 0); break;
        case DECSCA: {
            auto const pc = seq.paramOr(0, 0);
            // DECSCA (DEC) protection is per-cell via CellFlag::CharacterProtected; only the selective
            // erases (DECSED/DECSEL/DECSERA) spare it. It is independent of the ISO SPA/EPA guard.
            switch (pc)
            {
                case 1:
                    _cursor.graphicsRendition.flags.enable(CellFlag::CharacterProtected);
                    return ApplyResult::Ok;
                case 0:
                case 2:
                    _cursor.graphicsRendition.flags.disable(CellFlag::CharacterProtected);
                    return ApplyResult::Ok;
                default: return ApplyResult::Invalid;
            }
        }
        case DECSED: {
            switch (seq.paramOr(0, Sequence::Parameter { 0 }))
            {
                case 0: selectiveEraseToEndOfScreen(); break;
                case 1: selectiveEraseToBeginOfScreen(); break;
                case 2: selectiveEraseScreen(); break;
                default: return ApplyResult::Unsupported;
            }
            return ApplyResult::Ok;
        }
        case DECSERA:
            selectiveEraseArea(impl::readRectangularArea(seq, 0, origin(), pageSize()));
            return ApplyResult::Ok;
        case DECSEL: {
            switch (seq.paramOr(0, Sequence::Parameter { 0 }))
            {
                case 0: selectiveEraseToEndOfLine(); break;
                case 1: selectiveEraseToBeginOfLine(); break;
                case 2: selectiveEraseLine(_cursor.position.line); break;
                default: return ApplyResult::Invalid;
            }
            return ApplyResult::Ok;
        }
        case DECRM: {
            ApplyResult r = ApplyResult::Ok;
            for (auto const i: core::times(seq.parameterCount()))
                if (admitsDECMode(seq.param<unsigned>(i)))
                    r = std::max(r, impl::setModeDEC(seq, i, false, *_terminal));
            return r;
        }
        break;
        case DECRQM:
            if (seq.parameterCount() != 1)
                return ApplyResult::Invalid;
            requestDECMode(seq.param(0));
            return ApplyResult::Ok;
        case DECRQM_ANSI:
            if (seq.parameterCount() != 1)
                return ApplyResult::Invalid;
            requestAnsiMode(seq.param(0));
            return ApplyResult::Ok;
        case DECRQCRA: {
            // CSI Pid ; Pp ; Pt ; Pl ; Pb ; Pr * y
            auto const requestId = seq.paramOr(0, 0);
            // Pp is the page number; Contour has a single page, so it is echoed and ignored. The
            // rectangle (Pt;Pl;Pb;Pr, at parameter index 2) is read like every other rectangular-area
            // sequence: one-based, relative to the origin -- so in origin mode (DECOM) it is measured
            // from the scroll region's top-left, not the page's -- and clamped to the page edge.
            auto const area = impl::readRectangularArea(seq, 2, origin(), pageSize());
            auto const top = LineOffset::cast_from(area.top);
            auto const left = ColumnOffset::cast_from(area.left);
            auto const bottom = LineOffset::cast_from(area.bottom);
            auto const right = ColumnOffset::cast_from(area.right);

            auto checksum = RectangularAreaChecksum { _terminal->checksumExtension() };
            // A cell holds at most one base codepoint plus its combining marks; sized generously so
            // no realistic grapheme cluster is truncated, and without allocating per cell.
            auto codepoints = std::array<char32_t, 16> {};
            // Each corner is clamped to the page, but nothing puts them in order. A rectangle whose
            // right edge lies left of its left one (or bottom above top) holds no cells, and is
            // answered with the checksum of nothing, as xterm answers one its validRect() refuses.
            auto const holdsCells = top <= bottom && left <= right;
            for (auto const row: std::views::iota(*top, holdsCells ? *bottom + 1 : *top))
            {
                for (auto const column: std::views::iota(*left, *right + 1))
                {
                    auto const cell = at(LineOffset(row), ColumnOffset(column));
                    auto const count = std::min(cell.codepointCount(), codepoints.size());
                    for (auto const i: std::views::iota(size_t { 0 }, count))
                        codepoints[i] = cell.codepoint(i);
                    checksum.addCell(ChecksumCell {
                        .codepoints = std::span { codepoints.data(), count },
                        .flags = cell.flags(),
                    });
                }
                checksum.endOfLine();
            }

            reply("\033P{}!~{:04X}\033\\", requestId, checksum.result());
            return ApplyResult::Ok;
        }
        case DECRQPSR: return impl::DECRQPSR(seq, *this);
        case DECSCL: {
            // DECSCL — Set Conformance Level
            // CSI Ps1 ; Ps2 " p
            auto const level = seq.paramOr(0, 65);
            auto const c1Mode = seq.paramOr(1, 0);
            auto const vtType = [&]() -> std::optional<VTType> {
                switch (level)
                {
                    case 61: return VTType::VT100;
                    case 62: return VTType::VT220;
                    case 63: return VTType::VT320;
                    case 64: return VTType::VT420;
                    case 65: return VTType::VT525;
                    default: return std::nullopt;
                }
            }();
            if (!vtType)
                return ApplyResult::Invalid;

            selectConformanceLevel(*vtType);

            // DECSCL resets the terminal. The DEC manuals disagree on how much: the VT300/VT420/VT520
            // programmer manuals call it a hard reset (RIS), while the VT220 manual and DEC STD 070 (which
            // document levels 1-4 in detail) call it a soft reset. Contour takes the middle reading that
            // matches both the observable RIS effects a conformance suite checks -- the screen is erased,
            // the saved cursor returns to the origin, and insert mode (IRM) is cleared -- and xterm's
            // caution: it is a soft reset (so hardware-capability modes such as DECSET(?40) allow-80-to-132
            // are left alone, which a mere conformance-level change has no business resetting) *plus* a
            // screen erase. @see esctest DECSCLTests.test_DECSCL_RISOnChange.
            _terminal->softReset();
            clearScreen();

            // Set C1 transmission mode: Ps2=1 → 7-bit, Ps2=0 or 2 → 8-bit
            // (For level 61/VT100, C1 mode is always 7-bit)
            if (level == 61 || c1Mode == 1)
                _terminal->setC1TransmissionMode(ControlTransmissionMode::S7C1T);
            else
                _terminal->setC1TransmissionMode(ControlTransmissionMode::S8C1T);

            return ApplyResult::Ok;
        }
        case DECSCUSR: return impl::DECSCUSR(seq, *_terminal);
        case DECSMBV: return impl::DECSMBV(seq, *_terminal);
        case DECSCPP:
            if (auto const columnCount = seq.paramOr(0, 80); columnCount == 80 || columnCount == 132)
            {
                // If the cursor is beyond the width of the new page,
                // then the cursor moves to the right column of the new page.
                if (*cursor().position.column >= columnCount)
                    cursor().position.column = ColumnOffset::cast_from(columnCount) - 1;

                // The usable (main-page) line count, not the total: the frontend adds the status-line
                // height back itself (see DECCOLM / XTWINOPS `CSI 8 t`). Passing the total double-counts
                // the status line.
                _terminal->requestWindowResize(PageSize {
                    _terminal->pageSize().lines, ColumnCount::cast_from(columnCount ? columnCount : 80) });
                return ApplyResult::Ok;
            }
            else
                return ApplyResult::Invalid;
        case DECSNLS: {
            // DECSNLS selects the number of LINES per screen; the column count is left alone.
            //
            // It used to take its parameter as a column count and resize the columns instead — so
            // `CSI 24 * |` silently narrowed an 80-column page to 24. And it resized the screen
            // directly rather than asking the frontend, which is the terminal reaching around the
            // window that owns its size. DECSCPP and DECCOLM both go through requestWindowResize();
            // so does xterm, which answers DECSNLS with `RequestResize(xw, value, -1, True)` — rows
            // to `value`, columns untouched.
            auto const lines = seq.paramOr(0, 0);
            if (lines == 0)
                return ApplyResult::Ok; // Omitted or zero: no change, as in xterm.
            if (lines < 1 || lines > 255)
                return ApplyResult::Invalid;

            _terminal->requestWindowResize(
                PageSize { LineCount::cast_from(lines), _terminal->totalPageSize().columns });
            return ApplyResult::Ok;
        }
        case DECSLRM: {
            if (!_terminal->isModeEnabled(DECMode::LeftRightMargin))
                return ApplyResult::Invalid;
            if (_terminal->activeStatusDisplay() != ActiveStatusDisplay::Main)
                return ApplyResult::Ok; // As DECSTBM below.
            auto l = decr(seq.paramOpt<ColumnOffset>(0));
            auto r = decr(seq.paramOpt<ColumnOffset>(1));
            _terminal->setLeftRightMargin(l, r);
            moveCursorTo({}, {});
        }
        break;
        case DECSSCLS: setScrollSpeed(seq.paramOr(0, 2)); break;
        case DECSM: {
            ApplyResult r = ApplyResult::Ok;
            for (auto const i: core::times(seq.parameterCount()))
                if (admitsDECMode(seq.param<unsigned>(i)))
                    r = std::max(r, impl::setModeDEC(seq, i, true, *_terminal));
            return r;
        }
        case DECST8C:
            // xterm also takes an omitted (or zero) Ps for the 5 the VT510 manual names.
            if (seq.paramOr<unsigned>(0, 5) != 5)
                return ApplyResult::Invalid;
            resetTabStops();
            break;
        case DECSTBM:
            // The margins are the main display's. Received on a status line, which keeps none of its own (DEC
            // STD 070 ch. 14 §2.2) and leaves the main display's state alone (ch. 14 §2), it is ignored, as
            // xterm drops it there.
            if (_terminal->activeStatusDisplay() != ActiveStatusDisplay::Main)
                return ApplyResult::Ok;
            _terminal->setTopBottomMargin(decr(seq.paramOpt<LineOffset>(0)),
                                          decr(seq.paramOpt<LineOffset>(1)));
            moveCursorTo({}, {});
            break;
        case DECSR: {
            // DECSRC is sent after the reset, so nothing the reset clears can swallow it. Pr 0 is a valid
            // id, hence isGiven() rather than paramOpt(), which folds a lone 0 into "omitted".
            constexpr auto MaxSecureResetId = 16383;
            auto const& parameters = seq.parameters();
            auto const confirmationId = parameters.isGiven(0) && parameters.at(0) <= MaxSecureResetId
                                            ? std::optional { parameters.at(0) }
                                            : std::nullopt;
            _terminal->hardReset();
            if (confirmationId)
                reply("\033[{}*q", *confirmationId);
            break;
        }
        case DECSTR:
            // For VTType VT100 and VT52 ignore this sequence
            if (_terminal->operatingLevel() == VTType::VT100)
                return ApplyResult::Invalid;
            _terminal->softReset();
            break;
        case DECSWBV: return impl::DECSWBV(seq, *_terminal);
        case DECTST: return impl::invokeConfidenceTest(seq, *_terminal);
        case NP: nextPage(seq.paramOr(0, 1)); break;
        case PP: previousPage(seq.paramOr(0, 1)); break;
        case PPA: pagePositionAbsolute(seq.paramOr(0, 1)); break;
        case PPR: pagePositionRelative(seq.paramOr(0, 1)); break;
        case PPB: pagePositionBackward(seq.paramOr(0, 1)); break;
        case DECRQDE: requestDisplayedExtent(); break;
        case DECRQUPSS: requestUserPreferredSupplementalSet(); break;
        case DL: deleteLines(seq.paramPositiveOr(0, LineCount(1))); break;
        case ECH: eraseCharacters(seq.paramPositiveOr(0, ColumnCount(1))); break;
        case ED:
            if (seq.parameterCount() == 0)
                clearToEndOfScreen();
            else
            {
                for (size_t i = 0; i < seq.parameterCount(); ++i)
                {
                    switch (seq.param(i))
                    {
                        case 0: clearToEndOfScreen(); break;
                        case 1: clearToBeginOfScreen(); break;
                        case 2: clearScreen(); break;
                        case 3: {
                            auto const evictedBefore = _grid.evictedRowCount();
                            _grid.clearHistory();
                            if (_grid.evictedRowCount() != evictedBefore)
                                _terminal->rowsDropped(LineCount(0));
                            break;
                        }
                        default: return ApplyResult::Invalid;
                    }
                }
            }
            break;
        case EL: return impl::EL(seq, *this);
        case HPA: moveCursorToColumn(seq.paramPositiveOr<ColumnOffset>(0, ColumnOffset { 1 }) - 1); break;
        case HPR: moveCursorForward(seq.paramPositiveOr<ColumnCount>(0, ColumnCount { 1 })); break;
        case HVP:
            moveCursorTo(seq.paramPositiveOr(0, LineOffset(1)) - 1,
                         seq.paramPositiveOr(1, ColumnOffset(1)) - 1);
            break; // YES, it's like a CUP!
        case ICH: insertCharacters(seq.paramPositiveOr(0, ColumnCount { 1 })); break;
        case IL: insertLines(seq.paramPositiveOr(0, LineCount { 1 })); break;
        case REP:
            if (auto const precedingChar = _terminal->parser().precedingGraphicCharacter())
            {
                // REP repeats the last graphic character through the normal text path, so autowrap, the
                // left/right margins and scrolling at the bottom margin all apply. Clamping the count to
                // the current line -- as this once did -- defeated every one of them: past the right
                // margin the repeats must wrap to the left margin of the next line, not stop dead.
                // REP's parameter is a one-based count, so `CSI b` and `CSI 0 b` both repeat once --
                // xterm folds both with one_if_default(). paramOr() would take an explicit zero
                // literally and repeat nothing.
                auto const count = seq.paramPositiveOr<size_t>(0, 1);
                for ([[maybe_unused]] auto const _: core::times(count))
                    writeText(precedingChar);
            }
            break;
        case RM: {
            ApplyResult r = ApplyResult::Ok;
            for (auto const i: core::times(seq.parameterCount()))
                r = std::max(r, impl::setAnsiMode(seq, i, false, *_terminal));
            return r;
        }
        case SCOSC: saveCursor(); break;
        case SD: scrollDown(seq.paramPositiveOr<LineCount>(0, LineCount { 1 })); break;
        case UNSCROLL: unscroll(seq.paramOr<LineCount>(0, LineCount(1))); break;
        case SBQUERY: handleSemanticBlockQuery(seq); break;
        case SGR: return impl::applySGR(*this, seq, 0, seq.parameterCount());
        case SGRRESTORE: restoreGraphicsRendition(); return ApplyResult::Ok;
        case SGRSAVE: saveGraphicsRendition(); return ApplyResult::Ok;
        case SM: {
            ApplyResult r = ApplyResult::Ok;
            for (auto const i: core::times(seq.parameterCount()))
                r = std::max(r, impl::setAnsiMode(seq, i, true, *_terminal));
            return r;
        }
        case SL: scrollLeft(seq.paramOr<ColumnCount>(0, ColumnCount(1))); break;
        case SR: scrollRight(seq.paramOr<ColumnCount>(0, ColumnCount(1))); break;
        case SU: scrollUp(seq.paramPositiveOr<LineCount>(0, LineCount(1))); break;
        case TBC: return impl::TBC(seq, *this);
        case CTC: return impl::CTC(seq, *this);
        case VPA: moveCursorToLine(seq.paramPositiveOr<LineOffset>(0, LineOffset { 1 }) - 1); break;
        case VPR: moveCursorDown(seq.paramPositiveOr<LineCount>(0, LineCount { 1 })); break;
        case WINMANIP: return impl::WINDOWMANIP(seq, *_terminal);
        case XTRESTORE: return impl::restoreDECModes(seq, *_terminal);
        case XTSAVE: return impl::saveDECModes(seq, *_terminal);
        case DECAC: {
            // Assign Color (VT525): CSI item ; fg ; bg , |
            // item 1 = normal text (default fg/bg), item 2 = window frame (GUI tab color).
            // fg/bg are palette indices (0..255). Three forms: the item alone (1 param) resets the
            // item to its host default; item + both colors (3 params) assigns them; any other arity
            // (e.g. item + one color) is malformed and rejected rather than silently reset.
            auto const item = seq.paramOr<unsigned>(0, 0);
            if (item != 1 && item != 2)
                return ApplyResult::Invalid;
            auto const paramCount = seq.parameterCount();
            if (paramCount != 1 && paramCount != 3)
                return ApplyResult::Invalid;
            auto colors = std::optional<RGBColorPair> {};
            if (paramCount == 3)
            {
                colors = impl::readAssignedColorPair(seq, _terminal->colorPalette());
                if (!colors.has_value())
                    return ApplyResult::Invalid;
            }
            switch (item)
            {
                case 1:
                    if (colors.has_value())
                    {
                        setDynamicColor(DynamicColorName::DefaultForegroundColor, colors->foreground);
                        setDynamicColor(DynamicColorName::DefaultBackgroundColor, colors->background);
                    }
                    else
                    {
                        resetDynamicColor(DynamicColorName::DefaultForegroundColor);
                        resetDynamicColor(DynamicColorName::DefaultBackgroundColor);
                    }
                    break;
                case 2:
                    // The DEC frame carries fg+bg; Contour's tab strip is a single background swatch,
                    // so the background index is used as the tab color.
                    if (colors.has_value())
                        _terminal->setWindowFrameColor(colors->background);
                    else
                        _terminal->resetWindowFrameColor();
                    break;
                default: break; // unreachable: item is validated to 1 or 2 above.
            }
            return ApplyResult::Ok;
        }
        case DECATC: {
            // Alternate Text Color (VT525): CSI attribute ; fg ; bg , }
            // attribute is the DEC-enumerated combination index from the manual's table (0=Normal,
            // 1=Bold, 2=Reverse, 3=Underline, 4=Blink, 5=Bold reverse, ...), NOT a bitmask — see
            // alternateTextColorIndexFromMask, which owns that ordering. fg/bg are palette indices
            // (0..255). Like DECAC: the attribute alone resets that entry, attribute + both colors
            // (3 params) assigns them, and any other arity is malformed and rejected rather than
            // silently reset.
            //
            // Resetting entry 0 is why DECATC accepts a zero-parameter form: a lone `0` parameter
            // collapses to "no parameter" under the VT convention (see SequenceParameterBuilder::count),
            // so `CSI 0 , }` — the only way to spell "reset the normal-text entry" — arrives here with
            // no parameters at all. Defaulting the attribute to 0 makes that form, and the equivalent
            // `CSI , }`, reset entry 0 rather than be rejected as malformed.
            auto const attribute = seq.paramOr<unsigned>(0, 0);
            if (attribute >= ColorPalette::AlternateTextColorCount)
                return ApplyResult::Invalid;
            auto const paramCount = seq.parameterCount();
            if (paramCount > 1 && paramCount != 3)
                return ApplyResult::Invalid;
            auto& palette = _terminal->colorPalette();
            if (paramCount == 3)
            {
                auto const colors = impl::readAssignedColorPair(seq, palette);
                if (!colors.has_value())
                    return ApplyResult::Invalid;
                palette.setAlternateTextColor(attribute, *colors);
            }
            else
            {
                palette.resetAlternateTextColor(attribute);
            }
            return ApplyResult::Ok;
        }
        case DECSTGLT: {
            // Select Color Look-Up Table (VT525): CSI Ps ) {
            //   1/2 = alternate color (DECATC attribute colors; SGR colors ignored),
            //   3 = ANSI SGR color (power-up default, and what an omitted parameter selects).
            // The manual's monochrome table (Ps 0) is not supported: a lone 0 collapses to "no
            // parameter" in the parser (VT convention), making it indistinguishable from the omitted
            // form, so the table could not be selected even if there were one to select.
            switch (seq.paramOr<unsigned>(0, 3))
            {
                case 1:
                case 2: _terminal->colorPalette().colorLookupTable = ColorLookupTable::Alternate; break;
                case 3: _terminal->colorPalette().colorLookupTable = ColorLookupTable::AnsiSgr; break;
                default: return ApplyResult::Invalid;
            }
            return ApplyResult::Ok;
        }
        case XTPOPCOLORS:
            if (!seq.parameterCount())
                _terminal->popColorPalette(0);
            else
                for (size_t i = 0; i < seq.parameterCount(); ++i)
                    _terminal->popColorPalette(seq.param<size_t>(i));
            return ApplyResult::Ok;
        case XTPUSHCOLORS:
            if (!seq.parameterCount())
                _terminal->pushColorPalette(0);
            else
                for (size_t i = 0; i < seq.parameterCount(); ++i)
                    _terminal->pushColorPalette(seq.param<size_t>(i));
            return ApplyResult::Ok;
        case XTREPORTCOLORS: _terminal->reportColorPaletteStack(); return ApplyResult::Ok;
        case XTCHECKSUM:
            _terminal->setChecksumExtension(
                ChecksumFlags::fromValue(static_cast<uint8_t>(seq.paramOr(0, 0))));
            break;
        case XTSMGRAPHICS: return impl::XTSMGRAPHICS(seq, *this);
        case XTVERSION:
            reply("\033P>|{} {}\033\\", LIBTERMINAL_NAME, LIBTERMINAL_VERSION_STRING);
            return ApplyResult::Ok;
        case DECSSDT: {
            // Changes the status line display type.
            switch (seq.paramOr(0, 0))
            {
                case 0: _terminal->selectStatusDisplayByHost(StatusDisplayType::None); break;
                case 1: _terminal->selectStatusDisplayByHost(StatusDisplayType::Indicator); break;
                case 2: _terminal->selectStatusDisplayByHost(StatusDisplayType::HostWritable); break;
                default: return ApplyResult::Invalid;
            }
            break;
        }
        case DECSASD:
            // Selects whether the terminal sends data to the main display or the status line.
            switch (seq.paramOr(0, 0))
            {
                case 0: _terminal->exitStatusLine(); break;

                case 1:
                    // Only a host-writable status line DECSSDT selected (DEC STD 070 ch. 14 §3 DECSASD).
                    if (_terminal->isHostWritableStatusLineSelected())
                        _terminal->setActiveStatusDisplay(ActiveStatusDisplay::StatusLine);
                    break;
                default: return ApplyResult::Invalid;
            }
            break;

        case DECPS: _terminal->playSound(seq.parameters()); break;
        case XTMODKEYS: {
            // `CSI > Pp ; Pv m` assigns; `CSI > Pp m` resets that one resource (paramOr
            // supplies the initial value for the absent Pv); bare `CSI > m` resets ALL of
            // them, which here means modifyOtherKeys -- the only one carrying state.
            // Read Pp as an int, NOT as a uint8_t: a CSI parameter is a uint16_t, and narrowing it
            // here would wrap `CSI > 260 ; 2 m` onto resource 4 (OtherKeys) and silently enable
            // modifyOtherKeys. modifyKeysRequest() range-checks with std::cmp_equal precisely so an
            // out-of-range selector falls through to Unknown, as xterm ignores what it does not define.
            auto const resource = seq.parameterCount() == 0
                                      ? int { toModifyKeysResourceNum(ModifyKeysResource::OtherKeys) }
                                      : seq.paramOr<int>(0, 0);
            return applyModifyKeys(*_terminal,
                                   modifyKeysRequest(resource, seq.paramOr(1, InitialModifyOtherKeys)));
        }
        case XTRMMODKEYS:
            // The resource value -1 that XTMODKEYS cannot express. An omitted Ps names
            // modifyFunctionKeys, which Contour does not track -- so the common
            // `CSI > 4 n` is what actually changes anything here.
            //
            // Read as an int for the reason XTMODKEYS above does: the default value's own type must
            // not decide the parameter's width, or `CSI > 260 n` truncates onto a real resource.
            return applyModifyKeys(
                *_terminal,
                modifyKeysRequest(
                    seq.paramOr<int>(0, toModifyKeysResourceNum(ModifyKeysResource::FunctionKeys)),
                    InitialModifyOtherKeys));
        case CSIUENTER: {
            auto const flags = definedKeyboardEventFlags(seq.paramOr(0, 1));
            _terminal->changeKeyboardProtocol([&](auto& protocol) { protocol.enter(flags); });
            return ApplyResult::Ok;
        }
        case CSIUQUERY: {
            reply("\033[?{}u", _terminal->keyboardProtocol().flags().value());
            return ApplyResult::Ok;
        }
        case CSIUENHCE: {
            // Defaulting flags to 0. (Seems not to be documented by the spec, but Fish shell is doing that!)
            auto const flags = definedKeyboardEventFlags(seq.paramOr(0, 0));
            auto const mode = seq.paramOr(1, 1);
            switch (mode)
            {
                case 1:
                    _terminal->changeKeyboardProtocol([&](auto& protocol) { protocol.flags() = flags; });
                    return ApplyResult::Ok;
                case 2:
                    _terminal->changeKeyboardProtocol(
                        [&](auto& protocol) { protocol.flags().enable(flags); });
                    return ApplyResult::Ok;
                case 3:
                    _terminal->changeKeyboardProtocol(
                        [&](auto& protocol) { protocol.flags().disable(flags); });
                    return ApplyResult::Ok;
                default: break;
            }
            return ApplyResult::Invalid;
        }
        case CSIULEAVE: {
            auto const count = seq.paramOr<size_t>(0, 1);
            _terminal->changeKeyboardProtocol([&](auto& protocol) { protocol.leave(count); });
            return ApplyResult::Ok;
        }
        // OSC
        case SETTITLE: {
            // OSC 0 sets *both* titles; OSC 1 the icon's alone, OSC 2 the window's alone. The argument is
            // hex-decoded first when the SetHex title mode is active (XTSMTITLE). @see Terminal::decodeTitle.
            auto const title = _terminal->decodeTitle(seq.intermediateCharacters());
            _terminal->setIconTitle(title);
            _terminal->setWindowTitle(title);
            return ApplyResult::Ok;
        }
        case SETICON: _terminal->setIconTitle(_terminal->decodeTitle(seq.intermediateCharacters())); break;
        case SETWINTITLE:
            _terminal->setWindowTitle(_terminal->decodeTitle(seq.intermediateCharacters()));
            break;
        case SETTABNAME: _terminal->setProgramTabTitle(seq.intermediateCharacters()); break;
        case SETXPROP: return ApplyResult::Unsupported;
        case SETCOLPAL: return impl::setOrRequestColorPalette(seq, *_terminal, impl::IndexedColorSelector);
        case SETSPECIALCOLPAL:
            return impl::setOrRequestColorPalette(seq, *_terminal, impl::SpecialColorSelector);
        case RCOLPAL: return impl::resetColorPalette(seq, *_terminal, impl::IndexedColorSelector);
        case RCOLSPECIALPAL: return impl::resetColorPalette(seq, *_terminal, impl::SpecialColorSelector);
        case SETCWD: return impl::SETCWD(seq, *this);
        case HYPERLINK: return impl::HYPERLINK(seq, *this);
        case XTCAPTURE: return impl::CAPTURE(seq, *_terminal);
        case XTSMTITLE: return impl::setTitleModes(seq, *_terminal, true);
        case XTRMTITLE: return impl::setTitleModes(seq, *_terminal, false);
        case COLORFG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::DefaultForegroundColor);
        case COLORBG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::DefaultBackgroundColor);
        case COLORCURSOR:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::TextCursorColor);
        case COLORMOUSEFG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::MouseForegroundColor);
        case COLORMOUSEBG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::MouseBackgroundColor);
        case COLORHIGHLIGHTFG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::HighlightForegroundColor);
        case COLORHIGHLIGHTBG:
            return impl::setOrRequestDynamicColor(seq, *this, DynamicColorName::HighlightBackgroundColor);
        case SETFONT: return impl::setFont(seq, *_terminal);
        case SETFONTALL: return impl::setAllFont(seq, *_terminal);
        case CLIPBOARD: return impl::clipboard(seq, *_terminal);
        // TODO: case COLORSPECIAL: return impl::setOrRequestDynamicColor(seq, _output,
        // DynamicColorName::HighlightForegroundColor);
        case RCOLORFG: resetDynamicColor(DynamicColorName::DefaultForegroundColor); break;
        case RCOLORBG: resetDynamicColor(DynamicColorName::DefaultBackgroundColor); break;
        case RCOLORCURSOR: resetDynamicColor(DynamicColorName::TextCursorColor); break;
        case RCOLORMOUSEFG: resetDynamicColor(DynamicColorName::MouseForegroundColor); break;
        case RCOLORMOUSEBG: resetDynamicColor(DynamicColorName::MouseBackgroundColor); break;
        case RCOLORHIGHLIGHTFG: resetDynamicColor(DynamicColorName::HighlightForegroundColor); break;
        case RCOLORHIGHLIGHTBG: resetDynamicColor(DynamicColorName::HighlightBackgroundColor); break;
        case CONEMU: return impl::CONEMU(seq, *this, *_terminal);
        case NOTIFY: return impl::NOTIFY(seq, *this);
        case ITERM2: processITerm2(seq.intermediateCharacters()); return ApplyResult::Ok;
        case TEXTSIZING: return processTextSizing(seq.intermediateCharacters());
        case KITTYCLIPBOARD: return processKittyClipboard(seq.intermediateCharacters());
        case POINTERSHAPE: return processPointerShape(seq.intermediateCharacters());
        case HIERCONTEXT: return processHierarchicalContext(seq.intermediateCharacters());
        case PROGRAMSTATUS: return processProgramStatus(seq.intermediateCharacters());
        case DESKTOPNOTIFY: return impl::DESKTOPNOTIFY(seq, *_terminal);
        case DUMPSTATE: inspect(); break;
        case SEMA: processShellIntegration(seq.intermediateCharacters()); break;

        // hooks
        case DECAUPSS:
            // Ps names the set's size and has only two readings. A third value names nothing, so the
            // sequence is rejected outright and deliberately left un-hooked: SequenceBuilder::put
            // discards a DCS payload when no hook is installed, so the designator cannot reach the
            // screen as text.
            if (auto const ps = seq.paramOr(0, 0); ps != 0 && ps != 1)
                return ApplyResult::Invalid;
            _terminal->hookParser(hookDECAUPSS(seq));
            break;
        case DECDLD: _terminal->hookParser(hookDECDLD(seq)); break;
        case DECDMAC: _terminal->hookParser(hookDECDMAC(seq)); break;
        case DECSIXEL: _terminal->hookParser(hookSixel(seq)); break;
        case REGIS: _terminal->hookParser(hookReGIS(seq)); break;
        case STP: _terminal->hookParser(hookSTP(seq)); break;
        case DECRQSS: _terminal->hookParser(hookDECRQSS(seq)); break;
        case DECRSPS:
            // Only the two reports DECRQPSR hands out can be handed back. Any other Ps is rejected before
            // hooking, so its payload is discarded rather than written to the screen as text.
            switch (seq.paramOr(0, 0))
            {
                case std::to_underlying(PresentationStateReport::CursorInformation):
                case std::to_underlying(PresentationStateReport::TabStops):
                    _terminal->hookParser(hookDECRSPS(seq));
                    break;
                default: return ApplyResult::Invalid;
            }
            break;
        case DECUDK: _terminal->hookParser(hookDECUDK(seq)); break;
        case XTGETTCAP: _terminal->hookParser(hookXTGETTCAP(seq)); break;
        case GIP: _terminal->hookParser(hookGoodImageProtocol(seq)); break;

        default: return ApplyResult::Unsupported;
    }
    return ApplyResult::Ok;
}

// @brief Configures the current line's size attributes, used for DECDHL and related sequences.

void Screen::configureCurrentLineSize(LineFlags enabled)
{
    Require(enabled.without(LineRenditionFlags).none());

    auto& line = currentLine();

    line.flags().disable(LineRenditionFlags);
    line.flags().enable(LineRenditionFlags.intersect(enabled));

    // See:
    //     https://vt100.net/docs/vt510-rm/DECDHL.html
    //     https://vt100.net/docs/vt510-rm/DECDWL.html
    // The spec says:
    // """
    // If the line was single width and single height,
    // then all characters to the right of the screen's center are lost.
    // """
    // However, xterm seems to retain them, so we do nothing here.
    //
    // if (enabled.intersect(LineSizeAttributes).any())
    //     clearToEndOfLine();

    (void) enabled;
}

unique_ptr<ParserExtension> Screen::hookSixel(Sequence const& seq)
{
    auto const pa = seq.paramOr(0, 1);
    auto const pb = seq.paramOr(1, 2);

    // P2 0 and 2 (and an omitted one) set the pixels specified as 0 to "the current background color"; with 1
    // they "remain at their current color" (VT340 manual, vol. 2, §14.2.1). On a VT340 the background is
    // color map entry 0, and text has the same one
    // (https://github.com/hackerb9/vt340test/blob/main/j4james/color_selection.sh). Here text has a
    // background of its own, and the image is erased to that. In reverse screen mode it is therefore the
    // reversed one, where a VT340 keeps to entry 0.
    auto const backgroundSelect = pb == 1 ? SixelBackgroundSelect::Keep : SixelBackgroundSelect::Erase;

    // A string drawing with the shared registers redefines them as it goes: a replay of it after a state
    // handover starts from them as they are now.
    if (!_terminal->usePrivateColorRegisters())
        _terminal->keepSixelRegistersAtHook();

    _sixelImageBuilder = make_unique<SixelImageBuilder>(
        _terminal->maxImageSize(),
        SixelAspectRatio { .vertical = sixelAspectVertical(pa), .horizontal = 1 },
        backgroundSelect,
        _terminal->usePrivateColorRegisters()
            ? make_shared<SixelColorPalette>(_terminal->maxSixelColorRegisters(),
                                             std::clamp(_terminal->maxSixelColorRegisters(), 0u, 16384u))
            : _terminal->sixelColorPalette(),
        [this]() { sixelImageFull(*_sixelImageBuilder); });

    return make_unique<SixelParser>(*_sixelImageBuilder, [this]() {
        _terminal->dropSixelRegistersAtHook();
        sixelImage(*_sixelImageBuilder);
    });
}

void Screen::ensureReGIS()
{
    // ReGIS state persists across DCS strings, so the interpreter context and canvas live on the
    // Screen and are created once, lazily. A fresh, lightweight parser references them each hook.
    if (!_regisContext)
    {
        // Render the canvas at a supersampled resolution so ReGIS text and graphics stay crisp when
        // the fixed 800x480 logical addressing space is scaled up to the display. The context carries
        // the factor and the matching (supersampled) canvasSize -- both preserved across resets -- so
        // userToPixel maps logical coordinates onto the larger buffer automatically.
        auto const canvasSize = ImageSize { Width(regis::DefaultAddressWidth * regis::RegisSupersample),
                                            Height(regis::DefaultAddressHeight * regis::RegisSupersample) };
        _regisContext = make_unique<regis::ReGISContext>();
        _regisContext->supersample = regis::RegisSupersample;
        _regisContext->canvasSize = canvasSize;
        _regisCanvas = make_unique<regis::ReGISRasterizer>(canvasSize);
        _regisEvents = make_unique<regis::CallbackReGISEvents>(
            [this](string_view data) { reply(data); },
            [this]() -> std::optional<std::pair<int, int>> {
                // Report the current mouse position for the ReGIS interactive locator R(P(I)):
                // grid cell -> canvas pixel -> ReGIS user coordinates.
                auto const gridPosition = _terminal->currentMouseGridPosition();
                if (!gridPosition || !_regisContext || !_regisCanvas)
                    return std::nullopt;
                auto const columns = unbox<double>(pageSize().columns);
                auto const lines = unbox<double>(pageSize().lines);
                if (columns <= 0 || lines <= 0)
                    return std::nullopt;
                auto const canvasWidth = unbox<double>(_regisCanvas->size().width);
                auto const canvasHeight = unbox<double>(_regisCanvas->size().height);
                auto const pixel = crispy::Point {
                    .x = static_cast<int>((unbox<double>(gridPosition->column) / columns) * canvasWidth),
                    .y = static_cast<int>((unbox<double>(gridPosition->line) / lines) * canvasHeight),
                };
                auto const [userX, userY] = _regisContext->pixelToUser(pixel);
                return std::pair<int, int> { static_cast<int>(std::lround(userX)),
                                             static_cast<int>(std::lround(userY)) };
            });
    }
}

unique_ptr<ParserExtension> Screen::hookReGIS(Sequence const& seq)
{
    ensureReGIS();
    // Use the embedded font unless the display injected a text_shaper-backed rasterizer.
    if (!_regisTextRasterizer)
        _regisTextRasterizer = make_shared<regis::EmbeddedReGISTextRasterizer>();

    // Pass the rasterizer as a shared_ptr (not a raw reference): the parser persists across PTY read
    // chunks, and a session rebind may reassign _regisTextRasterizer between them; shared ownership
    // keeps the in-flight referent alive.
    auto parser = make_unique<regis::ReGISParser>(
        *_regisContext, *_regisCanvas, _regisTextRasterizer, *_regisEvents, [this]() { commitReGIS(); });

    // Pmode 1 or 3 resets the graphics state and clears the canvas; 0 and 2 resume the persistent
    // context (position, colours, write controls and addressing window carry over).
    auto const pMode = seq.paramOr(0, 0);
    if (pMode == 1 || pMode == 3)
    {
        _regisContext->reset();
        _regisCanvas->eraseTo(RGBAColor { 0 }); // transparent
        // Ensure the cleared canvas is published even if this DCS string draws nothing, so a
        // reset-only reset erases the previously committed graphics from the grid.
        parser->notifyCanvasCleared();
    }

    return parser;
}

void Screen::commitReGIS()
{
    if (!_regisCanvas)
        return;
    // The canvas persists across DCS strings, so publish a copy and leave the original intact for
    // subsequent drawing to build upon. One copy is unavoidable here: uploadImage() takes ownership
    // of the pixels while the canvas must retain them. The uploaded images are not leaked -- the
    // ImagePool is an LRU cache that evicts superseded ReGIS frames -- so the per-commit cost is the
    // single buffer copy, not unbounded growth.
    auto pixels = _regisCanvas->data();
    regisImage(_regisCanvas->size(), std::move(pixels));
}

void Screen::regisImage(ImageSize pixelSize, Image::Data&& rgbaData)
{
    // ReGIS graphics are a full-screen plane: scale the canvas across the whole page and place it
    // above the text, so drawn pixels overlay the cells and transparent areas reveal them.
    auto const imageRef = uploadImage(ImageFormat::RGBA, pixelSize, std::move(rgbaData));
    renderImage(imageRef,
                CellLocation {},
                GridSize { .lines = pageSize().lines, .columns = pageSize().columns },
                PixelCoordinate {},
                pixelSize,
                ImageAlignment::TopStart,
                ImageResize::ResizeToFit,
                /*autoScroll*/ false,
                ImageCursorPolicy::Stay,
                ImageLayer::Above);
}

unique_ptr<ParserExtension> Screen::hookSTP(Sequence const& /*seq*/)
{
    return make_unique<SimpleStringCollector>(
        [this](string_view const& data) { _terminal->setTerminalProfile(unicode::convert_to<char>(data)); });
}

unique_ptr<ParserExtension> Screen::hookXTGETTCAP(Sequence const& /*seq*/)
{
    // DCS + q Pt ST
    //           Request Termcap/Terminfo String (XTGETTCAP), xterm.  The
    //           string following the "q" is a list of names encoded in
    //           hexadecimal (2 digits per character) separated by ; which
    //           correspond to termcap or terminfo key names.
    //           A few special features are also recognized, which are not key
    //           names:
    //
    //           o   Co for termcap colors (or colors for terminfo colors), and
    //
    //           o   TN for termcap name (or name for terminfo name).
    //
    //           o   RGB for the ncurses direct-color extension.
    //               Only a terminfo name is provided, since termcap
    //               applications cannot use this information.
    //
    //           xterm responds with
    //           DCS 1 + r Pt ST for valid requests, adding to Pt an = , and
    //           the value of the corresponding string that xterm would send,
    //           or
    //           DCS 0 + r Pt ST for invalid requests.
    //           The strings are encoded in hexadecimal (2 digits per
    //           character).

    return make_unique<SimpleStringCollector>([this](string_view const& data) {
        auto const capsInHex = core::split(data, ';');
        for (auto hexCap: capsInHex)
        {
            if (hexCap.empty())
                continue; // a trailing `;` names no capability to answer for

            auto const hexCap8 = unicode::convert_to<char>(hexCap);
            if (auto const capOpt = core::fromHexString(string_view(hexCap8.data(), hexCap8.size())))
                requestCapability(capOpt.value());
        }
    });
}

unique_ptr<ParserExtension> Screen::hookDECRSPS(Sequence const& seq)
{
    auto const report = static_cast<PresentationStateReport>(seq.paramOr(0, 0));
    return make_unique<SimpleStringCollector>([this, report](string_view payload) {
        switch (report)
        {
            case PresentationStateReport::CursorInformation: restoreCursorInformation(payload); break;
            case PresentationStateReport::TabStops: restoreTabStops(payload); break;
        }
    });
}

void Screen::restoreCursorInformation(std::string_view payload)
{
    auto const info = decodeCursorInformation(payload);
    if (!info)
    {
        errorLog()("Ignoring DECRSPS cursor information: {}", toString(info.error()));
        return;
    }
    // Off the page is rejected rather than clamped, as xterm does: clamping would restore a cursor the
    // report never described.
    if (info->line < 1 || info->line > unbox(pageSize().lines) || info->column < 1
        || info->column > unbox(pageSize().columns) || info->page < 1)
    {
        errorLog()("Ignoring DECRSPS cursor information off the page: line {}, column {}, page {}",
                   info->line,
                   info->column,
                   info->page);
        return;
    }
    // The report names the cursor's page, which is where the rest of it is restored.
    if (info->page != _terminal->cursorPageNumber())
        pagePositionAbsolute(info->page);
    _terminal->pageAt(_terminal->cursorPageIndex()).adoptCursorInformation(*info);
}

void Screen::adoptCursorInformation(CursorInformation const& info)
{
    auto cursor = _cursor;
    // DECCIR reports the cursor's position on the page, not within the origin-mode margins.
    cursor.position =
        CellLocation { .line = LineOffset(info.line - 1), .column = ColumnOffset(info.column - 1) };

    auto const setFlag = [&](CellFlag flag, bool isSet) {
        if (isSet)
            cursor.graphicsRendition.flags.enable(flag);
        else
            cursor.graphicsRendition.flags.disable(flag);
    };
    for (auto const& [bit, flag]: CursorInformationRenditions)
        setFlag(flag, (info.rendition & bit) != 0);
    setFlag(CellFlag::CharacterProtected, info.isProtected);

    cursor.originMode = info.has(CursorInformationFlag::OriginMode);
    cursor.wrapPending = info.has(CursorInformationFlag::WrapPending);

    for (auto const table: { CharsetTable::G0, CharsetTable::G1, CharsetTable::G2, CharsetTable::G3 })
    {
        auto const& designator = info.designations[std::to_underlying(table)];
        if (designator == "<")
            cursor.charsets.selectUserPreferred(table, _terminal->userPreferredSupplementalSet());
        else if (auto const charset = charsetOfDesignator(designator, info.is96Charset(table)); !charset)
            continue; // One Contour has no map for: that G-set keeps what it holds, as in xterm.
        else if (info.is96Charset(table))
            cursor.charsets.select96(table, *charset);
        else
            cursor.charsets.select(table, *charset);
    }

    // The locking shifts first, for a locking shift into GL also ends a single shift.
    cursor.charsets.lockingShift(info.gl);
    cursor.charsets.lockingShiftGR(info.gr);
    if (info.has(CursorInformationFlag::SingleShift3))
        cursor.charsets.singleShift(CharsetTable::G3);
    else if (info.has(CursorInformationFlag::SingleShift2))
        cursor.charsets.singleShift(CharsetTable::G2);

    restoreCursor(cursor);
}

void Screen::restoreTabStops(std::string_view payload)
{
    auto stops = decodeTabStops(payload);
    if (!stops)
    {
        errorLog()("Ignoring DECRSPS tab stops: {}", toString(stops.error()));
        return;
    }
    _terminal->tabs() = TabStops::only(*std::move(stops));
}

unique_ptr<ParserExtension> Screen::hookDECRQSS(Sequence const& /*seq*/)
{
    return make_unique<SimpleStringCollector>([this](string_view data) {
        auto const s = [](string_view dataString) -> optional<RequestStatusString> {
            auto const mappings = array<pair<string_view, RequestStatusString>, 15> {
                pair { "m", RequestStatusString::SGR },       pair { "\"p", RequestStatusString::DECSCL },
                pair { " q", RequestStatusString::DECSCUSR }, pair { "\"q", RequestStatusString::DECSCA },
                pair { "*x", RequestStatusString::DECSACE },  pair { "+q", RequestStatusString::DECELF },
                pair { "*}", RequestStatusString::DECLFKC },  pair { "+r", RequestStatusString::DECSMKR },
                pair { "r", RequestStatusString::DECSTBM },   pair { "s", RequestStatusString::DECSLRM },
                pair { "t", RequestStatusString::DECSLPP },   pair { "$|", RequestStatusString::DECSCPP },
                pair { "$}", RequestStatusString::DECSASD },  pair { "$~", RequestStatusString::DECSSDT },
                pair { "*|", RequestStatusString::DECSNLS }
            };
            for (auto const& mapping: mappings)
                if (dataString == mapping.first)
                    return mapping.second;
            return nullopt;
        }(data);

        if (s.has_value())
            requestStatusString(s.value());

        // TODO: handle batching
    });
}

unique_ptr<ParserExtension> Screen::hookDECAUPSS(Sequence const& seq)
{
    // DECAUPSS — Assign User-Preferred Supplemental Set
    // DCS Ps ! u D...D ST
    //
    // Ps is the set's *size* (0 = 94-character, 1 = 96-character), not a free parameter: it must agree
    // with the designator that follows, so `DCS 0 ! u A ST` is US ASCII while `DCS 1 ! u A ST` is ISO
    // Latin-1 -- the same designator naming two different sets. A disagreeing Ps names no set at all.
    //
    // paramOr (not paramPositiveOr): zero is a legitimate value here, and is also the default.
    auto const is96 = seq.paramOr(0, 0) == 1;

    return make_unique<SimpleStringCollector>([this, is96](string_view data) {
        // The designator is either a lone final byte ("A") or an intermediate plus a final ("%5").
        auto const upss = [&]() -> std::optional<UserPreferredSupplementalSet> {
            switch (data.size())
            {
                case 1: return findUserPreferredSupplementalSet('\0', data[0], is96);
                case 2: return findUserPreferredSupplementalSet(data[0], data[1], is96);
                default: return std::nullopt;
            }
        }();

        // A set DEC introduced above the terminal's operating level is not assignable here -- the
        // DEC/ISO Greek, Hebrew, Turkish and Cyrillic sets are VT500-era, finer-grained than the VT320
        // gate DECAUPSS itself carries. Gate on conformanceLevelOf(), never on VTType ordering:
        // VTType's values are the DA2 encoding and are not level-ordered (VT330 = 18, VT340 = 19, but
        // VT320 = 24).
        if (!upss.has_value()
            || conformanceLevelOf(_terminal->operatingLevel())
                   < conformanceLevelOf(upss->minimumConformanceLevel))
            return; // Names no set we can honour: leave UPSS as it was.

        _terminal->setUserPreferredSupplementalSet(*upss);
    });
}

unique_ptr<ParserExtension> Screen::hookDECDLD(Sequence const& seq)
{
    // DECDLD — Down-Line-Load Character Set (DRCS)
    // DCS Pfn;Pcn;Pe;Pcmw;Pw;Pt;Pcmh;Pcss { Dscs Sxbp1;Sxbp2;...ST
    // Only the first eight parameters mean anything; the rest are ignored, as real fonts send a trailing `;`
    // (the vt100.net .fnt files do) and the function table admits up to sixteen.
    auto const parameters = DecdldParameters { .pfn = seq.paramOr(0, 0),
                                               .pcn = seq.paramOr(1, 0),
                                               .pe = seq.paramOr(2, 0),
                                               .pcmw = seq.paramOr(3, 0),
                                               .pss = seq.paramOr(4, 0),
                                               .pt = seq.paramOr(5, 0),
                                               .pcmh = seq.paramOr(6, 0),
                                               .pcss = seq.paramOr(7, 0) };

    // The body opens with Dscs; the store decodes it along with the glyphs.
    return make_unique<SimpleStringCollector>([this, parameters](string_view data) {
        if (auto const defined = _terminal->softFonts().define(parameters, data); !defined)
        {
            if (vtParserLog)
                vtParserLog()("Ignoring DECDLD: {}", toString(defined.error()));
            return;
        }
        _terminal->markScreenDirty();
    });
}

unique_ptr<ParserExtension> Screen::hookDECDMAC(Sequence const& seq)
{
    // DECDMAC — Define Macro
    // DCS Pid ; Pdt ; Pen ! z D...D ST

    // DEC STD 070: "Macro definitions cannot be nested." One that starts in a running macro body is ignored
    // whole, deleting nothing either, as Windows Terminal has it.
    if (_terminal->hookOrigin() == HookOrigin::MacroBody)
        return nullptr;

    // A parameter out of range has the control ignored whole as well, Pdt's deletion included.
    auto const parameters =
        decodeMacroDefinitionParameters(seq.paramOr(0, 0U), seq.paramOr(1, 0U), seq.paramOr(2, 0U));
    if (!parameters)
        return nullptr;
    auto const [macroId, deletion, encoding] = *parameters;

    // Collected only as far as the room the definition will have: a body that outgrows it is ignored whole,
    // and the rest of it consumed without being stored.
    return make_unique<MacroBodyCollector>(
        encoding,
        _terminal->macroSpaceFor(macroId, deletion),
        [this, macroId, deletion](std::expected<std::string, MacroDefinitionError> body) {
            // Too large, it defines nothing -- after the deletion Pdt asks for, as one that fits has too.
            _terminal->defineMacro(macroId, deletion, std::move(body).value_or(std::string {}));
        });
}

unique_ptr<ParserExtension> Screen::hookDECUDK(Sequence const& seq)
{
    // DECUDK — User-Defined Keys
    // DCS Pc ; Pl | Ky1/St1 ; Ky2/St2 ; ... ST
    auto const clearAll = seq.paramOr(0, 0) == 0;
    auto const locked = seq.paramOr(1, 0) == 0;

    return make_unique<SimpleStringCollector>(
        [this, clearAll, locked](string_view data) { _terminal->programUDK(clearAll, locked, data); });
}

namespace
{
    /// @p searchText as a literal query under @p mode; nothing for an empty needle, which matches nothing.
    [[nodiscard]] optional<SearchQuery> literalQuery(std::u32string_view searchText,
                                                     SearchCaseSensitivity mode)
    {
        if (searchText.empty())
            return nullopt;
        // A literal always compiles, and with no whole-word option reads no delimiter.
        return SearchQuery::compile(searchText, SearchOptions { .caseSensitivity = mode }, {}).value();
    }
} // namespace

optional<CellLocation> Screen::search(std::u32string_view searchText,
                                      CellLocation startPosition,
                                      SearchCaseSensitivity mode) const
{
    auto const query = literalQuery(searchText, mode);
    if (!query)
        return nullopt;
    // A literal never gives up: only a regex can be too complex.
    return searchFrom(*query, startPosition).value_or(nullopt);
}

optional<CellLocation> Screen::searchReverse(std::u32string_view searchText,
                                             CellLocation startPosition,
                                             SearchCaseSensitivity mode) const
{
    auto const query = literalQuery(searchText, mode);
    if (!query)
        return nullopt;
    return searchReverseFrom(*query, startPosition).value_or(nullopt);
}

std::expected<optional<CellLocation>, SearchPatternError> Screen::searchFrom(SearchQuery const& query,
                                                                             CellLocation startPosition) const
{
    // A start past the end of its row begins at the next one; the find bar steps there from a match on
    // the last column.
    if (startPosition.column >= boxed_cast<ColumnOffset>(pageSize().columns))
    {
        ++startPosition.line;
        startPosition.column = ColumnOffset(0);
    }
    auto const historyTop = -boxed_cast<LineOffset>(historyLineCount());
    if (startPosition.line < historyTop)
        startPosition = CellLocation { .line = historyTop, .column = ColumnOffset(0) };
    if (startPosition.line >= boxed_cast<LineOffset>(pageSize().lines))
        return nullopt;

    auto segment = optional { searchSegmentAt(_grid, startPosition.line, query.segmentCells()) };
    while (segment)
    {
        auto const matches = query.matchesIn(_grid, *segment);
        if (!matches)
            return std::unexpected { matches.error() };
        auto const match = std::ranges::find_if(*matches, [startPosition](CellLocationRange const& range) {
            return range.first >= startPosition;
        });
        if (match != matches->end())
            return match->first;
        segment = nextSearchSegment(_grid, *segment, query.segmentCells());
    }
    return nullopt;
}

std::expected<optional<CellLocation>, SearchPatternError> Screen::searchReverseFrom(
    SearchQuery const& query, CellLocation startPosition) const
{
    // Bounded by the grid itself: every row it has, whatever the query.
    auto read = SearchReadBudget::rowsOnly(_grid.linesUsed());
    return searchReverseFrom(query, startPosition, read);
}

std::expected<optional<CellLocation>, SearchPatternError> Screen::searchReverseFrom(
    SearchQuery const& query, CellLocation startPosition, SearchReadBudget& read) const
{
    auto const lastLine = boxed_cast<LineOffset>(pageSize().lines) - 1;
    if (startPosition.line > lastLine)
        startPosition =
            CellLocation { .line = lastLine, .column = boxed_cast<ColumnOffset>(pageSize().columns) };
    if (startPosition.line < -boxed_cast<LineOffset>(historyLineCount()))
        return nullopt;

    // Whole segments, so a match is found or missed as one; the budget refuses the next one once spent.
    auto segment = optional { searchSegmentAt(_grid, startPosition.line, query.segmentCells()) };
    while (segment
           && read.admit(*segment, boxed_cast<LineCount>(segment->last - segment->first) + LineCount(1)))
    {
        auto const matches = query.matchesIn(_grid, *segment);
        if (!matches)
            return std::unexpected { matches.error() };
        auto const backwards = *matches | std::views::reverse;
        auto const match = std::ranges::find_if(backwards, [startPosition](CellLocationRange const& range) {
            return range.first <= startPosition;
        });
        if (match != backwards.end())
            return match->first;
        segment = previousSearchSegment(_grid, *segment, query.segmentCells());
    }
    return nullopt;
}

std::expected<optional<CellLocationRange>, SearchPatternError> Screen::matchStartingAt(
    std::shared_ptr<SearchQuery const> const& query, CellLocation start, SearchMatchMemo& memo) const
{
    if (start.line < -boxed_cast<LineOffset>(historyLineCount())
        || start.line >= boxed_cast<LineOffset>(pageSize().lines))
        return nullopt;
    auto const matches =
        memo.matchesIn(query, _grid, searchSegmentAt(_grid, start.line, query->segmentCells()));
    if (!matches)
        return std::unexpected { matches.error() };
    auto const match = std::ranges::find(*matches, start, &CellLocationRange::first);
    if (match == matches->end())
        return nullopt;
    return *match;
}

SearchMatchTally Screen::tallyMatches(std::u32string_view searchText,
                                      CellLocation position,
                                      SearchCaseSensitivity mode,
                                      size_t limit) const
{
    auto literal = literalQuery(searchText, mode);
    if (!literal)
        return SearchMatchTally {};

    // A walk drained in one go: the count is the very one the find bar's stepped walk arrives at.
    auto walk =
        SearchTallyWalk { std::make_shared<SearchQuery const>(std::move(*literal)), _grid, position, limit };
    auto progress = walk.step(_grid, _grid.linesUsed());
    while (progress && *progress == WalkProgress::Running)
        progress = walk.step(_grid, _grid.linesUsed());
    // A literal never gives up: only a regex can be too complex.
    return progress ? walk.tally() : SearchMatchTally {};
}

bool Screen::isCursorInsideHorizontalMargins() const noexcept
{
    return !_terminal->isModeEnabled(DECMode::LeftRightMargin)
           || margin().horizontal.contains(_cursor.position.column);
}

bool Screen::isCursorInsideMargins() const noexcept
{
    bool const insideVerticalMargin = margin().vertical.contains(_cursor.position.line);
    return insideVerticalMargin && isCursorInsideHorizontalMargins();
}

unique_ptr<ParserExtension> Screen::hookGoodImageProtocol(Sequence const&)
{
    if (!_terminal->settings().goodImageProtocol)
        return nullptr;
    return make_unique<MessageParser>([this](Message message) {
        auto const* const operation = message.header("o");
        if (!operation || operation->empty())
            return; // Missing operation header — silently ignore.

        auto const op = (*operation)[0];
        switch (op)
        {
            case 'u': handleGipUpload(std::move(message)); break;
            case 'r': handleGipRender(message); break;
            case 'd': handleGipRelease(message); break;
            case 's': handleGipOneshot(std::move(message)); break;
            case 'q': handleGipQuery(); break;
            default: break; // Unrecognized operation — silently ignore.
        }
    });
}

void Screen::handleGipUpload(Message message)
{
    auto const* const name = message.header("n");
    auto const imageFormat = toImageFormat(message.header("f"));
    auto const width = Width::cast_from(toNumber(message.header("w")).value_or(0));
    auto const height = Height::cast_from(toNumber(message.header("h")).value_or(0));
    auto const size = ImageSize { width, height };
    auto const requestStatus = message.header("s") != nullptr;

    // Validate name: ASCII alphanumeric + underscore, 1-512 chars.
    auto const validName = [&]() -> bool {
        if (!name || name->empty() || name->size() > 512)
            return false;
        return std::ranges::all_of(*name, [](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                   || ch == '_';
        });
    }();

    // Resolve Auto format from the data before validation.
    auto const resolvedFormat = [&]() -> std::optional<ImageFormat> {
        if (imageFormat.has_value() && *imageFormat == ImageFormat::Auto)
            return resolveAutoFormat(std::span<uint8_t const>(message.body().data(), message.body().size()),
                                     size);
        return imageFormat;
    }();

    // PNG width/height are optional (extracted from PNG header).
    bool const validImage = resolvedFormat.has_value()
                            && (*resolvedFormat == ImageFormat::PNG || (*size.width > 0 && *size.height > 0));

    // Validate RGB/RGBA data size: body must equal width * height * bytes-per-pixel.
    auto const validDataSize = validImage && resolvedFormat.has_value()
                               && isConsistentPixmap(*resolvedFormat, size, message.body().size());

    if (validName && validImage && validDataSize)
    {
        uploadImage(*name, resolvedFormat.value(), size, message.takeBody());
        if (requestStatus)
            replyGipStatus(0);
    }
    else if (requestStatus)
    {
        replyGipStatus(2); // invalid image data
    }
}

void Screen::handleGipRender(Message const& message)
{
    auto const* const name = message.header("n");
    auto const params = parseGipRenderParams(message, pageSize());
    auto const x = PixelCoordinate::X { toNumber(message.header("x")).value_or(0) };
    auto const y = PixelCoordinate::Y { toNumber(message.header("y")).value_or(0) };

    renderImageByName(name ? *name : "",
                      GridSize { .lines = params.screenRows, .columns = params.screenCols },
                      PixelCoordinate { .x = x, .y = y },
                      ImageSize { params.imageWidth, params.imageHeight },
                      params.alignmentPolicy,
                      params.resizePolicy,
                      params.autoScroll,
                      params.requestStatus,
                      params.cursorPolicy,
                      params.layer);
}

void Screen::handleGipRelease(Message const& message)
{
    if (auto const* const name = message.header("n"); name)
        releaseImage(*name);
}

void Screen::handleGipQuery()
{
    auto constexpr MaxImages = 100; // matches ImagePool LRU capacity
    auto const maxSize = _terminal->maxImageSize();
    auto const maxBytes =
        static_cast<unsigned long>(*maxSize.width) * *maxSize.height * 4; // RGBA = 4 bytes per pixel
    _terminal->reply(
        "\033P!gs=8,m={},b={},w={},h={}\033\\", MaxImages, maxBytes, *maxSize.width, *maxSize.height);
    _terminal->flushInput();
}

void Screen::handleGipOneshot(Message message)
{
    auto const params = parseGipRenderParams(message, pageSize());
    auto imageFormat = toImageFormat(message.header("f"));

    // Resolve Auto format from the data before rendering.
    if (imageFormat.has_value() && *imageFormat == ImageFormat::Auto)
    {
        imageFormat =
            resolveAutoFormat(std::span<uint8_t const>(message.body().data(), message.body().size()),
                              ImageSize { params.imageWidth, params.imageHeight });
        if (!imageFormat.has_value())
        {
            if (params.requestStatus)
                replyGipStatus(2);
            return;
        }
    }

    auto const success = renderImage(imageFormat.value_or(ImageFormat::RGB),
                                     ImageSize { params.imageWidth, params.imageHeight },
                                     message.takeBody(),
                                     GridSize { .lines = params.screenRows, .columns = params.screenCols },
                                     params.alignmentPolicy,
                                     params.resizePolicy,
                                     params.autoScroll,
                                     params.cursorPolicy,
                                     params.layer);

    if (params.requestStatus)
        replyGipStatus(success ? 0 : 2);
}

void Screen::replyGipStatus(int statusCode)
{
    _terminal->reply("\033P!gs={}\033\\", statusCode);
    _terminal->flushInput();
}

std::optional<Image::Data> Screen::decodePng(std::span<uint8_t const> data, ImageSize& size) const
{
    if (!_terminal->imageDecoder())
        return std::nullopt;
    auto decoded = _terminal->imageDecoder()(ImageFormat::PNG, data, size);

    // The decoder is an injected dependency, so its output is as untrusted as wire data: the renderer
    // uploads `size` to the GPU verbatim and would read past a buffer that does not match it.
    if (decoded.has_value() && !isConsistentPixmap(ImageFormat::RGBA, size, decoded->size()))
    {
        errorLog()(
            "Rejecting decoded PNG: {} bytes do not match the decoded size {}.", decoded->size(), size);
        return std::nullopt;
    }
    return decoded;
}

void Screen::uploadImage(string const& name, ImageFormat format, ImageSize imageSize, Image::Data&& pixmap)
{
    assert(format != ImageFormat::Auto && "Auto must be resolved before upload");
    if (!isConsistentPixmap(format, imageSize, pixmap.size()))
    {
        errorLog()("Rejecting image {}: {} pixmap of {} bytes does not match declared size {}.",
                   name,
                   format,
                   pixmap.size(),
                   imageSize);
        return;
    }
    if (format == ImageFormat::PNG)
    {
        auto decodedSize = imageSize;
        if (auto decodedData = decodePng(pixmap, decodedSize))
            _terminal->imagePool().link(name,
                                        uploadImage(ImageFormat::RGBA, decodedSize, std::move(*decodedData)));
        else
            errorLog()("Failed to decode PNG image for upload.");
        return;
    }

    _terminal->imagePool().link(name, uploadImage(format, imageSize, std::move(pixmap)));
}

void Screen::renderImageByName(std::string const& name,
                               GridSize gridSize,
                               PixelCoordinate imageOffset,
                               ImageSize imageSize,
                               ImageAlignment alignmentPolicy,
                               ImageResize resizePolicy,
                               bool autoScroll,
                               bool requestStatus,
                               ImageCursorPolicy cursorPolicy,
                               ImageLayer layer)
{
    auto const imageRef = _terminal->imagePool().findImageByName(name);
    auto const topLeft = _cursor.position;

    if (imageRef)
        renderImage(imageRef,
                    topLeft,
                    gridSize,
                    imageOffset,
                    imageSize,
                    alignmentPolicy,
                    resizePolicy,
                    autoScroll,
                    cursorPolicy,
                    layer);

    if (requestStatus)
        replyGipStatus(imageRef ? 0 : 1);
}

bool Screen::renderImage(ImageFormat format,
                         ImageSize imageSize,
                         Image::Data&& pixmap,
                         GridSize gridSize,
                         ImageAlignment alignmentPolicy,
                         ImageResize resizePolicy,
                         bool autoScroll,
                         ImageCursorPolicy cursorPolicy,
                         ImageLayer layer)
{
    assert(format != ImageFormat::Auto && "Auto must be resolved before render");
    auto constexpr PixelOffset = PixelCoordinate {};
    auto constexpr PixelSize = ImageSize {};

    // The renderer uploads the declared geometry to the GPU verbatim, reading width * height * 4 bytes
    // from this buffer -- a pixmap that does not match its geometry would be read out of bounds.
    if (!isConsistentPixmap(format, imageSize, pixmap.size()))
    {
        errorLog()("Rejecting image: {} pixmap of {} bytes does not match declared size {}.",
                   format,
                   pixmap.size(),
                   imageSize);
        return false;
    }

    auto const topLeft = _cursor.position;

    // Without a grid size of its own the image is sized in cells, which needs the cell size in pixels.
    auto const needsCellSize = !(*gridSize.lines && *gridSize.columns);
    auto const computeGridSize = [&](ImageSize decodedPixelSize) -> std::optional<GridSize> {
        if (!needsCellSize)
            return gridSize;
        auto const covered = cellsCovering(decodedPixelSize, _terminal->cellPixelSize());
        if (!covered)
            return std::nullopt;
        return GridSize { .lines = *gridSize.lines ? gridSize.lines : covered->lines,
                          .columns = *gridSize.columns ? gridSize.columns : covered->columns };
    };
    auto const dropForWantOfCellSize = [&](ImageSize size) {
        logImageDroppedForUnknownCellSize("inline", size);
        return false;
    };

    if (format == ImageFormat::PNG)
    {
        auto decodedSize = imageSize;
        if (auto decodedData = decodePng(pixmap, decodedSize))
        {
            auto const effectiveGridSize = computeGridSize(decodedSize);
            if (!effectiveGridSize)
                return dropForWantOfCellSize(decodedSize);
            auto const imageRef = uploadImage(ImageFormat::RGBA, decodedSize, std::move(*decodedData));
            renderImage(imageRef,
                        topLeft,
                        *effectiveGridSize,
                        PixelOffset,
                        PixelSize,
                        alignmentPolicy,
                        resizePolicy,
                        autoScroll,
                        cursorPolicy,
                        layer);
            return true;
        }
        errorLog()("Failed to decode PNG image for oneshot render.");
        return false;
    }

    auto const effectiveGridSize = computeGridSize(imageSize);
    if (!effectiveGridSize)
        return dropForWantOfCellSize(imageSize);
    auto const imageRef = uploadImage(format, imageSize, std::move(pixmap));

    renderImage(imageRef,
                topLeft,
                *effectiveGridSize,
                PixelOffset,
                PixelSize,
                alignmentPolicy,
                resizePolicy,
                autoScroll,
                cursorPolicy,
                layer);
    return true;
}

void Screen::releaseImage(std::string const& name)
{
    _terminal->imagePool().unlink(name);
}

} // namespace vtbackend
