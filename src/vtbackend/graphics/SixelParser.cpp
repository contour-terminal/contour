// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/graphics/SixelParser.hpp>

#include <vtbackend/core/ColorPalette.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <ranges>
#include <span>

using std::max;
using std::min;
using std::vector;

// VT 340 sixel protocol is defined here: https://vt100.net/docs/vt3xx-gp/chapter14.html

using namespace std;
namespace vtbackend
{

namespace
{
    constexpr bool isDigit(char value) noexcept
    {
        return value >= '0' && value <= '9';
    }

    constexpr uint8_t toDigit(char value) noexcept
    {
        return static_cast<uint8_t>(value) - '0';
    }

    constexpr bool isSixel(char value) noexcept
    {
        return value >= 63 && value <= 126;
    }

    constexpr int8_t toSixel(char value) noexcept
    {
        return static_cast<int8_t>(static_cast<int>(value) - 63);
    }

    /// The colour each sixel colour register holds before an image defines it.
    ///
    /// The VT340 has 16 colour registers (VT340 manual, vol. 2, §14.3.3.1), and the manual says nothing
    /// of the registers past them. Registers 0..15 are the VT340's sixel palette; 16..255 are, as in
    /// Windows Terminal, the xterm 256-colour cube and grey ramp, so an image that selects a high
    /// register without defining it is not painted black. Registers past 255 start black.
    constexpr auto SixelDefaultColorPalette = [] {
        auto const xterm = makeDefaultColorPalette();
        auto colors = std::array<RGBColor, 256> {};
        std::ranges::copy(VT340DefaultColorPalette, colors.begin());
        std::ranges::copy(std::span { xterm }.subspan(VT340DefaultColorPalette.size(),
                                                      colors.size() - VT340DefaultColorPalette.size()),
                          colors.begin() + std::ssize(VT340DefaultColorPalette));
        return colors;
    }();

} // namespace

// The VT340 default palette and the HLS->RGB conversion live in vtbackend/Color.h, shared verbatim
// with the ReGIS colour introducer (@ref vtbackend::VT340DefaultColorPalette, @ref decHlsToRgb).

// {{{ SixelColorPalette
SixelColorPalette::SixelColorPalette(unsigned int size, unsigned int maxSize): _maxSize { maxSize }
{
    if (size > 0)
        _palette.resize(size);

    reset();
}

void SixelColorPalette::reset()
{
    restoreDefaults(0);
}

void SixelColorPalette::setSize(unsigned int newSize)
{
    auto const oldSize = _palette.size();
    _palette.resize(static_cast<size_t>(max(0u, min(newSize, _maxSize))));
    restoreDefaults(oldSize);
}

void SixelColorPalette::restoreDefaults(size_t first) noexcept
{
    for (auto const index: std::views::iota(first, std::max(first, _palette.size())))
        _palette[index] =
            index < SixelDefaultColorPalette.size() ? SixelDefaultColorPalette[index] : RGBColor {};
}

void SixelColorPalette::setColor(unsigned int index, RGBColor const& color)
{
    if (index < _maxSize)
    {
        if (index >= size())
            setSize(index + 1);

        if (static_cast<size_t>(index) < _palette.size())
            _palette.at(index) = color;
    }
}

RGBColor SixelColorPalette::at(unsigned int index) const noexcept
{
    // A palette may legitimately be empty: SixelColorPalette(0, max) only resizes when size > 0,
    // and the register count comes from a settings value.
    if (_palette.empty())
        return RGBColor {};
    return _palette[index % _palette.size()];
}
// }}}

SixelParser::SixelParser(Events& events, OnFinalize finalizer):
    _events { events }, _finalizer { std::move(finalizer) }
{
}

namespace
{
    /// The Sixel state machine. Built once at compile time; 5 states x 256 bytes x 2 matrices is
    /// ~2.5 KB, so the whole machine stays L1-resident.
    constexpr auto SixelTable = SixelParser::Table::get();

    /// @return true if @p action asks for no work at all.
    ///
    /// Most cells of a 5-state machine are inert -- Ground has neither entry nor exit action, and an
    /// introducer's transition carries none -- so testing here keeps the dispatcher from paying a
    /// call to reach a @c break.
    constexpr bool isInert(SixelParser::Action action) noexcept
    {
        return action == SixelParser::Action::Ignore || action == SixelParser::Action::Undefined;
    }

    /// @return true if every state treats all ten digits identically.
    ///
    /// What licenses the digit-run fast path in parse(): it consults the table for the FIRST digit of a
    /// run and then scans the rest by isDigit() alone, which is only sound while '0'..'9' share one cell
    /// in every state. A table change that gave one digit its own transition would silently make that
    /// run take the wrong branch, so it is asserted here rather than left as a comment.
    consteval bool theHotRunsAreFoldable() noexcept
    {
        auto const table = SixelParser::Table::get();
        return std::ranges::all_of(std::views::iota(size_t { 0 }, SixelParser::StateCount), [&](size_t s) {
            return std::ranges::all_of(std::views::iota(uint8_t { '1' }, uint8_t { '9' + 1 }),
                                       [&](uint8_t d) {
                                           return table.transitions[s][d] == table.transitions[s]['0']
                                                  && table.events[s][d] == table.events[s]['0'];
                                       });
        });
    }
    static_assert(theHotRunsAreFoldable(), "The digit-run fast path requires '0'..'9' to share a cell.");
} // namespace

void SixelParser::parse(char value)
{
    auto const ch = static_cast<uint8_t>(value);
    auto const s = Table::index(_state);

    // The table is total -- every cell carries at least an action -- so there is no error branch.
    if (auto const next = SixelTable.transitions[s][ch]; next != State::Undefined)
    {
        if (auto const action = SixelTable.exitEvents[s]; !isInert(action))
            handle(action, ch);
        if (auto const action = SixelTable.events[s][ch]; !isInert(action))
            handle(action, ch);
        _state = next;
        if (auto const action = SixelTable.entryEvents[Table::index(next)]; !isInert(action))
            handle(action, ch);
    }
    else if (auto const action = SixelTable.events[s][ch]; !isInert(action))
        handle(action, ch);
}

void SixelParser::handle(Action action, uint8_t ch)
{
    switch (action)
    {
        case Action::Render: _events.render(toSixel(static_cast<char>(ch))); break;
        case Action::RenderRepeated:
            // A count of 0, or none, is once on a VT340
            // (https://github.com/hackerb9/vt340test/blob/main/j4james/repeat_introducer.sh).
            _events.renderRepeated(toSixel(static_cast<char>(ch)), std::max(_params[0], 1u));
            break;
        case Action::Param: paramShiftAndAddDigit(toDigit(static_cast<char>(ch))); break;
        case Action::ParamSeparator:
            // Saturates rather than grows: the new slot is zeroed either way, so a stream past the
            // sixth parameter keeps overwriting the spare one and no reader can tell.
            _paramCount = std::min(_paramCount + 1, _params.size());
            _params[_paramCount - 1] = 0;
            break;
        case Action::Rewind: _events.rewind(); break;
        case Action::Newline: _events.newline(); break;
        case Action::ResetParams:
            _paramCount = 1;
            _params[0] = 0;
            break;
        case Action::SubmitRaster: submitRaster(); break;
        case Action::SubmitColor: submitColor(); break;
        case Action::Ignore:
        case Action::Undefined: break;
    }
}

void SixelParser::done()
{
    // A sequence may end mid-introducer, so the current state's exit action still has to run: it is
    // what submits the parameters gathered so far, exactly as the next introducer would have. Not so for
    // raster attributes: they are about the sixels that follow, and none do.
    if (_state != State::RasterSettings)
        handle(SixelTable.exitEvents[Table::index(_state)], 0);
    _state = State::Ground;
    _events.finalize();
    if (_finalizer)
        _finalizer();
}

void SixelParser::paramShiftAndAddDigit(unsigned value)
{
    // _paramCount is never 0 here: a digit is only ever reachable from a state whose entry action
    // opened the list, and the count saturates one slot short of the array's end.
    unsigned& number = _params[_paramCount - 1];
    number = std::min((number * 10) + value, MaxParamValue);
}

void SixelParser::foldDigits(std::string_view digits)
{
    unsigned& number = _params[_paramCount - 1];
    auto value = number;
    for (auto const ch: digits)
        value = std::min((value * 10) + toDigit(ch), MaxParamValue);
    number = value;
}

unsigned SixelParser::param(size_t index) const noexcept
{
    return index < _paramCount ? _params[index] : 0u;
}

void SixelParser::submitRaster()
{
    // An omitted parameter reads as 0 (VT340 manual, vol. 2, §14.3.6,
    // https://vt100.net/docs/vt3xx-gp/chapter14.html#S14.3.6); setRaster() gives a 0 its meaning per
    // field. Parameters past the fourth are ignored.
    _events.setRaster(param(0), param(1), ImageSize { Width(param(2)), Height(param(3)) });
}

void SixelParser::submitColor()
{
    // A missing parameter reads as 0 (VT340 manual, vol. 2, §14.3.6), so a bare '#' selects colour 0
    // and '#1;2' defines it black. The manual has only models 1 (HLS) and 2 (RGB) (§14.3.3,
    // https://vt100.net/docs/vt3xx-gp/chapter14.html#S14.3.3) and leaves any other open: as in Windows
    // Terminal, the reference implementation, it and any parameter past the fifth are ignored, but the
    // colour is selected either way.
    auto const number = param(0);
    if (_paramCount > 1)
    {
        switch (param(1))
        {
            // decHlsToRgb saturates each parameter to its VT340 range first: they arrive off the wire
            // unclamped. The conversion is shared with the ReGIS colour introducer.
            case 1: _events.setColor(number, decHlsToRgb(param(2), param(3), param(4))); break;
            case 2: _events.setColor(number, sixelColorFromRgb100(param(2), param(3), param(4))); break;
            default: break;
        }
    }
    _events.useColor(number);
}

void SixelParser::pass(char ch)
{
    parse(ch);
}

void SixelParser::pass(std::string_view bytes)
{
    auto const* input = bytes.data();
    auto const* const end = input + bytes.size();

    while (input != end)
    {
        // In Ground state a sixel byte does nothing but render: the table names Render and does not
        // move. So a run of them goes straight to the sink, skipping the table lookup and the
        // dispatch per byte -- and, more importantly, reaching the sink as a run rather than as N
        // separate calls, so the sink can establish once what every column of it shares.
        if (_state == State::Ground)
        {
            auto const* const runBegin = input;
            while (input != end && isSixel(*input))
                ++input;
            if (input != runBegin)
                _events.renderRun(std::string_view { runBegin, static_cast<size_t>(input - runBegin) });
        }
        else if (auto const s = Table::index(_state);
                 isDigit(*input)
                 && SixelTable.transitions[s][static_cast<uint8_t>(*input)] == State::Undefined)
        {
            // The table says a digit here stays put and folds into the current parameter. That is
            // true of every parameter state, but the branch is gated on the table rather than on a
            // list of states spelled out here, so a state added later decides for itself. Scanning the rest
            // of the run by isDigit() alone is sound because all ten digits share that one cell, which
            // theHotRunsAreFoldable() asserts at compile time.
            //
            // Digits are 30% of a sixel stream and each one otherwise pays a full table dispatch to
            // do n = n*10 + d.
            auto const* const runBegin = input;
            do
                ++input;
            while (input != end && isDigit(*input));
            foldDigits(std::string_view { runBegin, static_cast<size_t>(input - runBegin) });
            continue;
        }

        if (input == end)
            break;

        parse(*input++);
    }
}

void SixelParser::finalize()
{
    done();
}

// =================================================================================

SixelImageBuilder::SixelImageBuilder(ImageSize maxSize,
                                     SixelAspectRatio aspect,
                                     SixelBackgroundSelect backgroundSelect,
                                     std::shared_ptr<SixelColorPalette> colorPalette,
                                     OnFull onFull):
    _maxSize { maxSize },
    _colors { std::move(colorPalette) },
    _registerCount { std::max(_colors->maxSize(), 1u) },
    _size { ImageSize { Width { 1 }, Height { 1 } } },
    _backgroundSelect { backgroundSelect },
    _sixelCursor {},
    _assignableCount { std::clamp(_colors->size(), 1u, _registerCount) },
    _currentColor { std::min(InitialColor, _assignableCount - 1) },
    _highestRegister { _currentColor },
    _onFull { std::move(onFull) },
    // The same call setRaster() makes, so the ratio is bounded however the builder was reached.
    _aspectRatio { sixelAspectRatioFrom(aspect, maxSize.height) }
{
}

namespace
{
    /// @return the word a pixel of @p color is in memory.
    [[nodiscard]] constexpr uint32_t pixelWord(RGBAColor color) noexcept
    {
        return std::bit_cast<uint32_t>(
            std::array<uint8_t, 4> { color.red(), color.green(), color.blue(), color.alpha() });
    }
} // namespace

void SixelImageBuilder::fillRun(std::span<uint8_t> dst, RGBAColor color) noexcept
{
    auto const word = pixelWord(color);
    for (auto const pixel: std::views::iota(size_t { 0 }, dst.size() / sizeof(word)))
        std::memcpy(dst.data() + (pixel * sizeof(word)), &word, sizeof(word));
}

SixelImageBuilder::RegisterPixels SixelImageBuilder::registerPixels() const
{
    auto result = RegisterPixels {};
    result.reserve(size_t { _highestRegister } + 1);
    for (auto const index: std::views::iota(0u, _highestRegister + 1))
        result.push_back(pixelWord(RGBAColor { _colors->at(index) }));
    return result;
}

void SixelImageBuilder::resolveRegisters(std::span<uint8_t> pixels, RegisterPixels const& registers) noexcept
{
    auto* pixel = pixels.data();
    for ([[maybe_unused]] auto const index: std::views::iota(size_t { 0 }, pixels.size() / 4))
    {
        if (pixel[3] == RegisterAlpha)
        {
            // The register's index, as currentPixel() laid it out.
            auto const reg = size_t { pixel[0] } | (size_t { pixel[1] } << 8) | (size_t { pixel[2] } << 16);
            std::memcpy(pixel, &registers[reg], sizeof(uint32_t));
        }
        pixel += 4;
    }
}

RGBAColor SixelImageBuilder::at(CellLocation coord) const
{
    // Bounded by the storage rather than by _size: the two agree only once something has painted.
    // A stream that paints nothing leaves _size at its constructed 1x1 sentinel with no buffer
    // behind it, and a raster declaring a zero dimension leaves the geometry at zero -- neither may
    // be indexed, and neither may be a modulus. For any pixel inside the image the two moduli agree,
    // because reserve() backs every paint and _stride is the row pitch _buffer is actually laid out
    // in.
    if (_stride == 0 || _allocatedHeight == 0)
        return {};

    auto const line = static_cast<size_t>(coord.line.as<unsigned>() % _allocatedHeight);
    auto const col = static_cast<size_t>(coord.column.as<unsigned>() % _stride);
    auto const base = ((line * _stride) + col) * 4;
    auto pixel = std::array { _buffer[base], _buffer[base + 1], _buffer[base + 2], _buffer[base + 3] };
    if (pixel[3] == RegisterAlpha)
        resolveRegisters(pixel, registerPixels());
    return RGBAColor { pixel[0], pixel[1], pixel[2], pixel[3] };
}

void SixelImageBuilder::setColor(unsigned index, RGBColor const& color)
{
    // Numbers past the registers wrap, for a definition as for a selection.
    auto const number = index % _registerCount;
    if (number >= _assigned.size())
        _assigned.resize(size_t { number } + 1, Unassigned);
    // Which register a number stands for is settled by the order an image defines them in: the first one
    // gets register 1, and register 0, the background, comes last, as on a VT340
    // (https://github.com/hackerb9/vt340test/blob/main/j4james/color_selection.sh). Later
    // definitions of the number in the same image keep the register.
    if (_assigned[number] == Unassigned)
    {
        // Once all are assigned, what is left of the colors cannot be defined.
        if (_assignedCount == _assignableCount)
            return;
        ++_assignedCount;
        _assigned[number] = _assignedCount % _assignableCount;
    }
    _colors->setColor(_assigned[number], color);
}

void SixelImageBuilder::useColor(unsigned index)
{
    _currentColor = registerOf(index % _registerCount);
    _highestRegister = std::max(_highestRegister, _currentColor);
}

void SixelImageBuilder::rewind()
{
    _sixelCursor.column = {};
}

void SixelImageBuilder::newline()
{
    _sixelCursor.column = {};
    auto const bandHeight = sixelBandHeight();
    auto const maxHeight = uint64_t { unbox<unsigned>(_maxSize.height) };
    _bandTop = LineOffset::cast_from(std::min(_bandTop.as<uint64_t>() + bandHeight, maxHeight));
    if (_bandTop.as<uint64_t>() + bandHeight > maxHeight && _progress != Progress::Full && _onFull)
    {
        // The band that has just ended is the last to fit, so what it completed can be taken. takeRows()
        // counts from the top of the new one.
        _sixelCursor.line = _bandTop;
        _onFull();
        if (_bandTop.as<uint64_t>() < maxHeight)
            return;
    }
    if (auto const line = _sixelCursor.line.as<uint64_t>() + bandHeight; line < maxHeight)
        _sixelCursor.line = LineOffset::cast_from(line);
    else
        _progress = Progress::Full;
}

void SixelImageBuilder::setSize(ImageSize requested) noexcept
{
    _size = vtpty::min(requested, _maxSize);
}

void SixelImageBuilder::setRaster(unsigned int pan, unsigned int pad, ImageSize declaredSize)
{
    // The VT340 manual does not say what a Pad of 0 means (vol. 2, §14.3.2); as in Windows Terminal, the
    // reference implementation, it leaves the aspect ratio as it was.
    // Against _maxSize -- Terminal::maxImageSize(), the negotiated canvas -- not
    // _declaredSize: the ceiling is what a new raster is measured by.
    if (pad != 0)
        _aspectRatio = sixelAspectRatioFrom({ .vertical = pan, .horizontal = pad }, _maxSize.height);

    // The raster attribute is also a graphics carriage return. The manual does not say so; Windows
    // Terminal does it, and its source records it as observed on a VT330.
    rewind();

    // A 0 (omitted) Ph or Pv keeps that dimension as an earlier raster attribute declared it, each one
    // on its own, as in Windows Terminal; the manual leaves it open. With nothing declared before, the
    // image is left to grow as it is painted rather than clipped to a zero-sized canvas.
    if (declaredSize.width != Width(0))
        _declaredSize.width = unbox<unsigned>(declaredSize.width);
    // Pv is in device pixels, whatever the aspect ratio: the manual only says "in pixels", and Windows
    // Terminal's source records this as observed on a VT340.
    if (declaredSize.height != Height(0))
        _declaredSize.height = unbox<unsigned>(declaredSize.height);

    if (_progress != Progress::Started)
        return;
    _backgroundSize = _declaredSize;
    if (_declaredSize.width && _declaredSize.height)
    {
        // Storage for what is declared, so that painting inside it needs no growth.
        setSize(ImageSize { Width(*_declaredSize.width), Height(*_declaredSize.height) });
        reshape(unbox<unsigned>(_size.width), unbox<unsigned>(_size.height));
    }
}

void SixelImageBuilder::render(int8_t sixel)
{
    if (!acceptSixels())
        return;
    auto const x = _sixelCursor.column.as<unsigned>();
    if (x >= unbox<unsigned>(_maxSize.width))
        return;

    auto const bits = static_cast<unsigned>(sixel) & SixelBitMask;

    // A blank sixel paints nothing, so it is only cursor movement -- and it dominates the stream.
    // Encoders emit one colour plane per pass, so on a 256-colour image roughly every column is
    // blank in all but one plane: measured on a plasma frame, 94% of all columns decoded are blank.
    if (bits == 0)
    {
        _sixelCursor.column++;
        return;
    }

    // Everything a write needs is the same for all six bits, so it is established once here rather
    // than re-derived per pixel: the column bound, the storage, and the colour.
    auto const y0 = _sixelCursor.line.as<unsigned>();
    auto const canvasHeight = unbox<unsigned>(_maxSize.height);

    // The last row this sixel actually reaches: the highest set bit whose rows all fit the canvas.
    // A bit that would overhang the bottom paints nothing and so cannot grow the image either --
    // taking the highest SET bit instead would grow it by the very rows that get clipped.
    auto const topBit = static_cast<unsigned>(std::bit_width(bits)) - 1;
    // The 64-bit width, not the bound on _aspectRatio, is what stands between this and a write past
    // _buffer: topBit is at most 5, so the product cannot wrap for any ratio a 32-bit field holds.
    auto lastRowExclusive = static_cast<uint64_t>(y0) + (static_cast<uint64_t>(topBit + 1) * _aspectRatio);
    if (lastRowExclusive > canvasHeight)
    {
        // Only when the sixel overhangs is it worth hunting for the highest bit that still fits.
        lastRowExclusive = 0;
        for (auto const bit: std::views::iota(0u, topBit + 1) | std::views::reverse)
        {
            if ((bits & (1u << bit)) == 0)
                continue;
            auto const y = static_cast<uint64_t>(y0) + (static_cast<uint64_t>(bit) * _aspectRatio);
            if (y + _aspectRatio <= canvasHeight)
            {
                lastRowExclusive = y + _aspectRatio;
                break;
            }
        }
    }

    if (lastRowExclusive == 0)
    {
        _sixelCursor.column++; // every set bit overhangs the canvas
        return;
    }

    // Narrowed back down deliberately: every path above leaves lastRowExclusive <= canvasHeight (an
    // unsigned), so this is lossless -- the 64-bit width above exists only to keep the intermediate
    // additions from wrapping, not because the final row count can legitimately exceed 32 bits.
    auto const lastRow = static_cast<unsigned>(lastRowExclusive);
    if (lastRow > unbox<unsigned>(_size.height))
        _size.height = Height::cast_from(lastRow);
    if (x >= unbox<unsigned>(_size.width))
        _size.width = Width::cast_from(x + 1);
    _paintedBottom = std::max(_paintedBottom, lastRow);
    _paintedRight = std::max(_paintedRight, x + 1);
    reserve(x + 1, lastRow);

    auto const color = currentPixel();
    auto const rowBytes = static_cast<size_t>(_stride) * 4;

    // Walk the set bits rather than all six: a column of a colour plane usually carries one or two.
    for (auto remaining = bits; remaining != 0; remaining &= remaining - 1)
    {
        auto const bit = static_cast<unsigned>(std::countr_zero(remaining));
        auto const y = static_cast<uint64_t>(y0) + (static_cast<uint64_t>(bit) * _aspectRatio);
        if (y + _aspectRatio > canvasHeight)
            break; // bits only climb, so nothing above this fits either

        paintBit(_buffer.data() + (y * rowBytes) + (static_cast<size_t>(x) * 4), rowBytes, color);
    }

    _sixelCursor.column++;
}

void SixelImageBuilder::paintBit(uint8_t* pixel, size_t rowBytes, RGBAColor color) const noexcept
{
    auto const word = pixelWord(color);
    std::memcpy(pixel, &word, sizeof(word));

    // Aspect ratio 1 is the norm and means one pixel row per bit; only a stretched image repeats,
    // and paying a loop for the common case cost more than the store it guarded.
    for ([[maybe_unused]] auto const row: std::views::iota(1u, _aspectRatio))
    {
        pixel += rowBytes;
        std::memcpy(pixel, &word, sizeof(word));
    }
}

void SixelImageBuilder::renderRun(std::string_view sixels)
{
    if (!acceptSixels())
        return;
    // A column outside the image grows it, so nothing below would be loop-invariant. Real encoders
    // declare a raster (img2sixel, chafa and termbench-pro all emit '"Pan;Pad;Ph;Pv'), so the growth path
    // keeps the per-column code and stays the simple one.
    if (!containsRun(sixels.size()))
    {
        Events::renderRun(sixels);
        return;
    }

    auto x = _sixelCursor.column.as<unsigned>();

    // Everything from here to the loop is what render() re-established on every single column, and
    // none of it can change within a run: the cursor's line, the image, the colour and the buffer's
    // geometry are all fixed until a '-', '$', '#' or '!' ends the run -- and any of those would
    // have ended it before this call. On a real frame that setup measured 9.8 instructions per
    // painted column against 2.7 for the pixel stores it guarded.
    auto const color = currentPixel();
    auto const rowBytes = static_cast<size_t>(_stride) * 4;
    auto* const base = _buffer.data();
    auto const band = bandRows();

    auto paintedBits = 0u;
    for (auto const ch: sixels)
    {
        auto const bits = static_cast<unsigned>(static_cast<int>(ch) - 63) & SixelBitMask;
        paintedBits |= bits;
        for (auto remaining = bits; remaining != 0; remaining &= remaining - 1)
        {
            auto const bit = static_cast<unsigned>(std::countr_zero(remaining));
            paintBit(base + band[bit] + (static_cast<size_t>(x) * 4), rowBytes, color);
        }
        ++x;
    }

    markPainted(paintedBits, x);
    _sixelCursor.column = ColumnOffset::cast_from(x);
}

SixelImageBuilder::BandRows SixelImageBuilder::bandRows() const noexcept
{
    auto result = BandRows {};
    auto const y0 = _sixelCursor.line.as<size_t>();
    auto const rowBytes = static_cast<size_t>(_stride) * 4;
    for (auto const bit: std::views::iota(size_t { 0 }, result.size()))
        result[bit] = (y0 + (bit * _aspectRatio)) * rowBytes;
    return result;
}

void SixelImageBuilder::markPainted(unsigned bits, unsigned right) noexcept
{
    if (bits == 0)
        return;
    auto const rows = static_cast<unsigned>(std::bit_width(bits)) * _aspectRatio;
    _paintedBottom = std::max(_paintedBottom, _sixelCursor.line.as<unsigned>() + rows);
    _paintedRight = std::max(_paintedRight, right);
}

bool SixelImageBuilder::containsRun(size_t columns) const noexcept
{
    // Storage as well as the image: before anything is painted the image is a 1x1 sentinel without any.
    auto const width = uint64_t { std::min(_stride, unbox<unsigned>(_size.width)) };
    auto const height = uint64_t { std::min(_allocatedHeight, unbox<unsigned>(_size.height)) };
    return _sixelCursor.column.as<uint64_t>() + columns <= width
           && _sixelCursor.line.as<uint64_t>() + sixelBandHeight() <= height;
}

void SixelImageBuilder::renderRepeated(int8_t sixel, unsigned count)
{
    if (!acceptSixels())
        return;
    // render() is a no-op once the cursor has reached the canvas edge, so repetitions beyond it
    // cannot change anything -- and the count is attacker-controlled: '!4294967295~' would
    // otherwise spin through four billion calls that each do nothing but fail a bounds check.
    auto const canvasWidth = unbox<unsigned>(_maxSize.width);
    auto const cursorX = _sixelCursor.column.as<unsigned>();
    if (cursorX >= canvasWidth)
        return;

    auto const run = std::min(count, canvasWidth - cursorX);

    // A run of blanks paints nothing at all, so it is exactly a cursor advance -- no need to walk
    // it. This is the common case by a wide margin: encoders emit one colour plane per pass, so a
    // 256-colour image is mostly '!<n>?' runs, and n can be a whole image width.
    auto const sixelBits = static_cast<unsigned>(sixel) & SixelBitMask;
    if (sixelBits == 0)
    {
        _sixelCursor.column = ColumnOffset::cast_from(cursorX + run);
        return;
    }

    // Outside the image each repetition may grow it, so what one column writes depends on the one before
    // it and none of the below holds. See renderRun().
    if (!containsRun(run))
    {
        for ([[maybe_unused]] auto const repetition: std::views::iota(0u, run))
            render(sixel);
        return;
    }

    // A repeat is the same bits in every column of the run, so a set bit is one *horizontal* run of
    // pixels rather than `run` separate four-byte stores at a stride. That is a different shape from
    // renderRun(), which walks distinct bytes: here the buffer is written contiguously, one fill per
    // set bit, instead of scattered per column.
    auto const color = currentPixel();
    auto const rowBytes = static_cast<size_t>(_stride) * 4;
    auto const runBytes = static_cast<size_t>(run) * 4;
    auto* const base = _buffer.data();
    auto const band = bandRows();

    for (auto remaining = sixelBits; remaining != 0; remaining &= remaining - 1)
    {
        auto const bit = static_cast<unsigned>(std::countr_zero(remaining));
        auto* dst = base + band[bit] + (static_cast<size_t>(cursorX) * 4);
        // Aspect ratio 1 is the norm: one pixel row per bit, so one fill.
        for ([[maybe_unused]] auto const row: std::views::iota(0u, _aspectRatio))
        {
            fillRun({ dst, runBytes }, color);
            dst += rowBytes;
        }
    }

    markPainted(sixelBits, cursorX + run);
    _sixelCursor.column = ColumnOffset::cast_from(cursorX + run);
}

void SixelImageBuilder::finalize()
{
    // SixelParser::done() calls this unconditionally, so it may run twice: the second run finds the image
    // sized and the buffer laid out already.
    //
    // An empty buffer means nothing painted, so the image is only what the cursor walked over.
    // _size.height cannot tell that apart: a single painted row and `"1;1;Ph;1` are a height of 1 too.
    if (_allocatedHeight == 0)
        // The cursor line is already a pixel row: newline() advances it by a whole band. See
        // unpainted_image_height_stays_within_the_canvas for the double-counting this replaced.
        setSize(ImageSize { .width = _size.width,
                            .height = Height::cast_from(_sixelCursor.line.as<unsigned>()) });

    reshape(unbox<unsigned>(_size.width), unbox<unsigned>(_size.height));

    resolvePainted(_paintedBottom);
}

void SixelImageBuilder::resolvePainted(unsigned rows)
{
    auto const registers = registerPixels();
    auto const rowBytes = size_t { _stride } * 4;
    for (auto const row:
         std::views::iota(size_t { 0 }, size_t { std::min({ rows, _paintedBottom, _allocatedHeight }) }))
        resolveRegisters(std::span { _buffer }.subspan(row * rowBytes, size_t { _paintedRight } * 4),
                         registers);
}

void SixelImageBuilder::releaseStorage() noexcept
{
    _buffer = {};
    _stride = 0;
    _allocatedHeight = 0;
    _size = {};
    _paintedBottom = 0;
    _paintedRight = 0;
}

SixelBackground SixelImageBuilder::background(ImageSize surface,
                                              Height cellHeight,
                                              SixelScrolls scrolls) const noexcept
{
    if (_backgroundSelect == SixelBackgroundSelect::Keep)
        return {};

    auto const surfaceHeight = unbox<unsigned>(surface.height);
    auto const top = backgroundTop();
    auto result = SixelBackground {
        .width = std::min(_backgroundSize.width.value_or(unbox<unsigned>(surface.width)),
                          unbox<unsigned>(surface.width)),
        .from = std::min(top, surfaceHeight),
        .to = std::min(top + std::min(_backgroundSize.height.value_or(surfaceHeight), surfaceHeight),
                       surfaceHeight),
    };

    auto const bandTop = _bandTop.as<uint64_t>();
    auto const bandHeight = sixelBandHeight();
    auto const bandBottom = bandTop + bandHeight;
    if (scrolls == SixelScrolls::Yes && (_bandsFrom || bandBottom > surfaceHeight))
    {
        auto const cell = uint64_t { unbox<unsigned>(cellHeight) };
        auto const phase = bandTop % bandHeight;
        auto const bandsThatFit = surfaceHeight > phase ? (surfaceHeight - phase) / bandHeight : 0;
        result.bandsFrom =
            _bandsFrom.value_or(std::max(top, static_cast<unsigned>(phase + (bandsThatFit * bandHeight))));
        result.bandsTo = static_cast<unsigned>((bandBottom + cell - 1) / cell * cell);
    }
    return result;
}

namespace
{
    /// @return @p pixels rounded up to whole cells of @p cell pixels.
    [[nodiscard]] constexpr unsigned wholeCells(unsigned pixels, unsigned cell) noexcept
    {
        return (pixels + cell - 1) / cell * cell;
    }

    /// @return @p value less @p amount, but not below zero.
    [[nodiscard]] constexpr unsigned less(unsigned value, unsigned amount) noexcept
    {
        return value - std::min(value, amount);
    }
} // namespace

SixelPiece SixelImageBuilder::copyPiece(SixelBackground const& background,
                                        ImageSize cellSize,
                                        unsigned rows) const
{
    auto const copiedRows = std::min(_paintedBottom, rows);
    auto const width = wholeCells(_paintedRight, unbox<unsigned>(cellSize.width));
    auto const height = width != 0 ? wholeCells(copiedRows, unbox<unsigned>(cellSize.height)) : 0;
    auto piece = SixelPiece { .data = Buffer(static_cast<size_t>(width) * height * 4),
                              .size = ImageSize { Width(width), Height(height) },
                              .background = background,
                              .lastBandTop = _bandTop.as<unsigned>(),
                              .bandHeight = sixelBandHeight() };
    if (height == 0)
        piece.size = ImageSize {};

    auto const pixels = std::span { piece.data };
    for (auto const row: std::views::iota(0u, height != 0 ? copiedRows : 0))
        std::copy_n(_buffer.data() + (static_cast<size_t>(row) * _stride * 4),
                    static_cast<size_t>(std::min(width, _stride)) * 4,
                    pixels.subspan(static_cast<size_t>(row) * width * 4).data());
    return piece;
}

SixelPiece SixelImageBuilder::takeAll(SixelBackground const& background, ImageSize cellSize)
{
    // What is drawn already has the image's layout, so nothing needs to be copied.
    auto const isWholeCells =
        wholeCells(_paintedRight, unbox<unsigned>(cellSize.width)) == _paintedRight
        && wholeCells(_paintedBottom, unbox<unsigned>(cellSize.height)) == _paintedBottom;
    auto const hasLayout =
        isWholeCells && _paintedBottom != 0 && _stride == _paintedRight && _allocatedHeight == _paintedBottom;
    auto piece = hasLayout ? SixelPiece { .data = std::move(_buffer),
                                          .size = _size,
                                          .background = background,
                                          .lastBandTop = _bandTop.as<unsigned>(),
                                          .bandHeight = sixelBandHeight() }
                           : copyPiece(background, cellSize, _paintedBottom);
    releaseStorage();
    return piece;
}

std::optional<SixelPiece> SixelImageBuilder::takeRows(SixelBackground const& background, ImageSize cellSize)
{
    auto const cellHeight = unbox<unsigned>(cellSize.height);
    auto const rows = _bandTop.as<unsigned>() / cellHeight * cellHeight;
    if (rows == 0)
        return std::nullopt;

    resolvePainted(rows);
    auto piece = copyPiece(background.above(rows), cellSize, rows);

    // The storage stays as it is, so that painting on goes as fast as before.
    auto const rowBytes = static_cast<size_t>(_stride) * 4;
    // Rows below the painted extent are already clear. In particular, a run of empty bands must not
    // copy and clear the whole canvas each time the receiver takes a piece.
    auto const paintedRows = std::min(_paintedBottom, _allocatedHeight);
    auto const removed = std::min(rows, paintedRows);
    auto const retained = paintedRows - removed;
    auto const pixels = std::span { _buffer };
    std::ranges::copy(pixels.subspan(removed * rowBytes, retained * rowBytes), pixels.begin());
    std::ranges::fill(pixels.subspan(retained * rowBytes, removed * rowBytes), uint8_t { 0 });

    _paintedBottom = less(_paintedBottom, rows);
    _bandTop = LineOffset::cast_from(less(_bandTop.as<unsigned>(), rows));
    _sixelCursor.line = LineOffset::cast_from(less(_sixelCursor.line.as<unsigned>(), rows));
    // Until the first sixel there is no background to take any of.
    if (_backgroundTop)
    {
        if (_backgroundSize.height)
            _backgroundSize.height = less(*_backgroundSize.height, less(rows, *_backgroundTop));
        _backgroundTop = less(*_backgroundTop, rows);
    }
    if (_backgroundTop && background.bandsFrom < background.bandsTo)
        _bandsFrom = less(background.bandsFrom, rows);
    return piece;
}

void SixelImageBuilder::reshape(unsigned newStride, unsigned newRows)
{
    if (newStride == _stride && newRows == _allocatedHeight)
        return;

    auto tempBuffer = Buffer(static_cast<size_t>(newStride) * newRows * 4);
    auto const rowsToCopy = std::min(newRows, _allocatedHeight);
    auto const pixelsPerRow = std::min(newStride, _stride);
    auto const rowBytes = static_cast<size_t>(newStride) * 4;

    for (auto const row: std::views::iota(0u, rowsToCopy))
    {
        auto* const dst = tempBuffer.data() + (row * rowBytes);
        std::copy_n(_buffer.data() + (static_cast<size_t>(row) * _stride * 4),
                    static_cast<size_t>(pixelsPerRow) * 4,
                    dst);
    }

    _buffer.swap(tempBuffer);
    _stride = newStride;
    _allocatedHeight = newRows;
}

namespace
{
    /// Rounds @p required up to the next geometric growth step, capped at @p limit.
    constexpr unsigned grownTo(unsigned current, unsigned required, unsigned limit) noexcept
    {
        auto constexpr MinGrowth = 16u;
        auto value = std::max(current, MinGrowth);
        while (value < required)
            value *= 2;
        return std::min(value, limit);
    }
} // namespace

void SixelImageBuilder::reserve(unsigned columns, unsigned rows)
{
    if (columns <= _stride && rows <= _allocatedHeight)
        return;

    reshape(std::max(_stride, grownTo(_stride, columns, unbox<unsigned>(_maxSize.width))),
            std::max(_allocatedHeight, grownTo(_allocatedHeight, rows, unbox<unsigned>(_maxSize.height))));
}

} // namespace vtbackend
