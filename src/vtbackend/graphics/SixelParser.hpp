// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtbackend/core/Color.hpp>
#include <vtbackend/core/Primitives.hpp>
#include <vtbackend/graphics/SixelPiece.hpp>

#include <vtparser/ParserExtension.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

namespace vtbackend
{

/// Bits one sixel character carries; each is one pixel row of the band.
constexpr inline unsigned SixelBitCount = 6;

/// Mask of the meaningful bits of a decoded sixel. Zero means the column paints nothing.
constexpr inline unsigned SixelBitMask = (1u << SixelBitCount) - 1u;

/// VT340 vertical aspect ratio (Pan) by sixel DCS parameter P1.
/// @see https://vt100.net/docs/vt3xx-gp/chapter14.html
constexpr inline std::array<unsigned, 10> SixelAspectVerticalByP1 = { 2, 2, 5, 3, 3, 2, 2, 1, 1, 1 };

/// Maps a sixel DCS P1 parameter to its vertical aspect ratio.
/// @param p1 the DCS P1 parameter.
/// @return the vertical aspect ratio; 1 for values outside the defined range.
[[nodiscard]] constexpr unsigned sixelAspectVertical(unsigned p1) noexcept
{
    return p1 < SixelAspectVerticalByP1.size() ? SixelAspectVerticalByP1[p1] : 1;
}

/// A sixel pixel aspect ratio, as a raster attribute states it.
///
/// One named pair rather than two adjacent unsigneds: the two differ by a factor of four when
/// exchanged and nothing diagnoses the swap.
struct SixelAspectRatio
{
    unsigned vertical = 1;   ///< Raster attribute Pan.
    unsigned horizontal = 1; ///< Raster attribute Pad.
};

/// The largest vertical scaling a sixel row can use and still fit the surface it is drawn on.
///
/// One sixel row is @c SixelBitCount pixel rows tall at scale 1, so a scale above
/// surfaceHeight/SixelBitCount makes a single row taller than that surface -- nothing can display
/// it, and on real hardware the active position would scroll past the bottom margin before the row
/// was finished. This is a renderability bound, not a protocol one: DEC STD 070 chapter 9 states no
/// maximum for the raster attribute's Pn1/Pn2 at all. Deriving it from the surface rather than
/// picking a constant is what lets a 4K display use the ratios it can actually show while a small
/// one stays correspondingly tight.
/// @param surfaceHeight the pixel height of the surface the image may occupy -- the builder's
///                      maximum image size, not the possibly smaller size a raster attribute
///                      declared.
/// @return the bound, never below 1.
[[nodiscard]] constexpr unsigned maxSixelAspectRatio(Height surfaceHeight) noexcept
{
    return std::max(1u, unbox<unsigned>(surfaceHeight) / SixelBitCount);
}

/// Resolves a raster attribute's Pan/Pad to the vertical scaling a surface can actually show.
///
/// Taking the surface rather than the bound keeps the two writers of the ratio on one rule, and
/// taking it as a @c Height makes handing it a width a compile error. Both writers still name
/// _maxSize.height themselves, so this narrows the room for drift rather than closing it.
///
/// The division is integer throughout. Computing the ratio in @c float and converting afterwards is
/// undefined for a Pan whose float rounds beyond UINT_MAX, and resolves differently per
/// architecture -- arm64 saturates, x86-64 yields zero -- so one stream rendered at two different
/// scales.
/// @param aspect the raster attribute's Pan:Pad; a zero on either side reads as 1. A raster
///               attribute never passes a zero Pad: SixelImageBuilder::setRaster() keeps the
///               previous ratio instead, as Windows Terminal does; the VT340 manual leaves a zero
///               Pad open.
/// @param surfaceHeight the pixel height of the surface the image may occupy.
/// @return the vertical scaling, in [1, maxSixelAspectRatio(surfaceHeight)].
[[nodiscard]] constexpr unsigned sixelAspectRatioFrom(SixelAspectRatio aspect, Height surfaceHeight) noexcept
{
    auto const numerator = aspect.vertical != 0 ? aspect.vertical : 1u;
    auto const denominator = aspect.horizontal != 0 ? aspect.horizontal : 1u;
    // Quotient plus remainder rather than (n + d - 1) / d: the same ceiling, but no sum to overflow.
    auto const ratio = (numerator / denominator) + (numerator % denominator != 0 ? 1u : 0u);
    return std::min(ratio, maxSixelAspectRatio(surfaceHeight));
}

/// Converts a sixel RGB colour definition, each component in percent, to a colour.
///
/// The VT340 manual gives each component as "0 to 100 percent" (vol. 2, §14.3.3,
/// https://vt100.net/docs/vt3xx-gp/chapter14.html#S14.3.3) but not how a percentage maps to a level;
/// this rounds to the nearest 0..255 step, as Windows Terminal does, so 50% is 128 rather than 127. The
/// components arrive off the wire unclamped; anything above 100 is full intensity, and the integer
/// math cannot overflow (100 * 255 + 50 fits easily).
/// @param red Red in percent.
/// @param green Green in percent.
/// @param blue Blue in percent.
/// @return the colour.
[[nodiscard]] constexpr RGBColor sixelColorFromRgb100(unsigned red, unsigned green, unsigned blue) noexcept
{
    auto constexpr Scale = [](unsigned percent) {
        return static_cast<uint8_t>(((std::min(percent, 100u) * 255u) + 50u) / 100u);
    };
    return RGBColor { Scale(red), Scale(green), Scale(blue) };
}

/// Sixel Stream Parser API.
///
/// Parses a sixel stream without any Sixel introducer CSI or ST to leave sixel mode,
/// that must be done by the parent parser.
class SixelParser: public ParserExtension
{
  public:
    /// Sixel parser states.
    ///
    /// @c Undefined is the state table's "no entry" sentinel and must remain the first enumerator:
    /// a zero-initialized table then means "nothing defined here".
    enum class State : uint8_t
    {
        Undefined = 0,    // table sentinel, never entered
        Ground,           // Sixel data
        RasterSettings,   // '"', configuring the raster
        RepeatIntroducer, // '!'
        ColorIntroducer,  // '#', color-set or color-use, and its parameters
    };

    /// Number of @c State enumerators, including the @c Undefined sentinel. Sizes the state table.
    static constexpr size_t StateCount = 5;
    static_assert(static_cast<size_t>(State::ColorIntroducer) + 1 == StateCount,
                  "StateCount must cover every State enumerator");

    /// The work a table cell asks the dispatcher to perform.
    ///
    /// @c Undefined is the "no entry" sentinel and must remain the first enumerator.
    enum class Action : uint8_t
    {
        Undefined = 0,  ///< Table sentinel: nothing defined.
        Ignore,         ///< Consume the byte and do nothing.
        Render,         ///< Paint the byte's sixel at the cursor.
        RenderRepeated, ///< Paint the byte's sixel as many times as the first parameter says.
        Param,          ///< Fold the byte's digit into the current parameter.
        ParamSeparator, ///< Begin a new parameter.
        Rewind,         ///< Move the sixel cursor back to the left margin.
        Newline,        ///< Move the sixel cursor to the next band's left margin.
        ResetParams,    ///< Entry action: begin a fresh parameter list.
        SubmitRaster,   ///< Exit action: hand the gathered raster attributes to the sink.
        SubmitColor,    ///< Exit action: define and/or select a colour register.
    };

    /// The Sixel state machine, expressed as data.
    ///
    /// Two byte-matrices indexed by @c [state][byte] -- one naming the state to move to, one naming
    /// the action to perform -- plus one entry and one exit action per state. @c Undefined (0) means
    /// "no entry", so the dispatcher tells a transition from an in-state event by testing
    /// @c transitions[s][ch] against it. The table is total: every cell carries at least an action,
    /// so the dispatcher needs no error branch.
    ///
    /// Modelled on vtparser's @c ParserTable (src/vtparser/Parser-impl.h) with one deliberate
    /// difference: the action arrays are sized by @c State, which is what indexes them. vtparser
    /// sizes its own by @c Action and is saved only by happening to have more actions than states.
    struct Table
    {
        /// An inclusive byte range, so one builder call covers a whole class of input.
        struct Range
        {
            uint8_t first;
            uint8_t last;
        };

        /// State to move to for a given (state, byte), or @c Undefined to stay put.
        std::array<std::array<State, 256>, StateCount> transitions {};
        /// Action to perform for a given (state, byte).
        std::array<std::array<Action, 256>, StateCount> events {};
        /// Action to perform on entering a state.
        std::array<Action, StateCount> entryEvents {};
        /// Action to perform on leaving a state.
        std::array<Action, StateCount> exitEvents {};

        /// Builds the Sixel state machine table.
        [[nodiscard]] static constexpr Table get() noexcept;

        /// @return @p state as an index into the table's rows.
        [[nodiscard]] static constexpr size_t index(State state) noexcept
        {
            return static_cast<size_t>(state);
        }

        constexpr void entry(State state, Action action) noexcept { entryEvents[index(state)] = action; }
        constexpr void exit(State state, Action action) noexcept { exitEvents[index(state)] = action; }

        /// Handles @p input in place: performs @p action without moving state.
        constexpr void event(State state, Action action, uint8_t input) noexcept
        {
            events[index(state)][input] = action;
            // An in-state event does not move, so it must also retract any transition a broader
            // earlier rule (such as the catch-all default) had placed on this byte.
            transitions[index(state)][input] = State::Undefined;
        }

        constexpr void event(State state, Action action, Range input) noexcept
        {
            for (auto const ch: std::views::iota(unsigned { input.first }, unsigned { input.last } + 1u))
                event(state, action, static_cast<uint8_t>(ch));
        }

        /// Moves from @p from to @p to on @p input, performing @p action between the two states'
        /// exit and entry actions.
        constexpr void transition(State from, State to, Action action, uint8_t input) noexcept
        {
            event(from, action, input);
            transitions[index(from)][input] = to;
        }

        constexpr void transition(State from, State to, Action action, Range input) noexcept
        {
            for (auto const ch: std::views::iota(unsigned { input.first }, unsigned { input.last } + 1u))
                transition(from, to, action, static_cast<uint8_t>(ch));
        }
    };

    /// SixelParser's event handler
    class Events
    {
      public:
        virtual ~Events() = default;

        /// Defines a new color at given register index.
        virtual void setColor(unsigned index, RGBColor const& color) = 0;

        /// Uses the given color for future paints
        virtual void useColor(unsigned index) = 0;

        /// moves sixel-cursor to the left border
        virtual void rewind() = 0;

        /// moves the sixel-cursorto the left border of the next sixel-band
        virtual void newline() = 0;

        /// Defines the aspect ratio (pan / pad = aspect ratio) and image dimensions in pixels for
        /// the upcoming pixel data.
        /// @param pan Raster attribute Pan; omitted reads as 0.
        /// @param pad Raster attribute Pad; 0 (or omitted) leaves the aspect ratio unchanged.
        /// @param declaredSize Raster attributes Ph and Pv. A 0 (or omitted) dimension keeps what an
        ///                     earlier raster attribute declared for it; with nothing declared before,
        ///                     the image grows as it is painted.
        virtual void setRaster(unsigned int pan, unsigned int pad, ImageSize declaredSize) = 0;

        /// renders a given sixel at the current sixel-cursor position.
        virtual void render(int8_t sixel) = 0;

        /// Renders @p sixel @p count times horizontally, starting at the sixel-cursor.
        ///
        /// The default implementation simply loops over render(). Implementers that know their
        /// canvas bounds should override it to skip repetitions that would fall outside: the
        /// repeat count comes straight off the wire, so an untrusted stream can otherwise ask for
        /// billions of no-op calls.
        /// @param sixel the six-bit vertical pixel pattern.
        /// @param count number of horizontal repetitions; 0 renders nothing.
        virtual void renderRepeated(int8_t sixel, unsigned count)
        {
            for ([[maybe_unused]] auto const repetition: std::views::iota(0u, count))
                render(sixel);
        }

        /// Renders a run of consecutive sixels, starting at the sixel-cursor.
        ///
        /// The default implementation simply loops over render(). Implementers override it to hoist
        /// whatever a single render() re-establishes per column but that cannot change within a run
        /// -- the canvas bounds, the colour, the buffer geometry, the band's rows. On a real image
        /// that setup costs several times the pixel stores it guards.
        /// @param sixels the run's raw bytes, each still biased by 63.
        virtual void renderRun(std::string_view sixels)
        {
            for (auto const ch: sixels)
                render(static_cast<int8_t>(static_cast<int>(ch) - 63));
        }

        /// Finalizes the image by optimizing the underlying storage to its minimal dimension in storage.
        virtual void finalize() = 0;
    };

    using OnFinalize = std::function<void()>;
    explicit SixelParser(Events& events, OnFinalize finalizer = {});

    // NOLINTNEXTLINE(readability-identifier-naming): standard iterator/container trait spelling.
    using iterator = char const*;

    /// Consumes @p range.
    ///
    /// Defers to pass(), which is the one implementation of "consume these bytes": having a second
    /// one here meant the tests drove a different code path than a real terminal, so the bulk path
    /// production depends on was the one path nothing covered.
    void parseFragment(std::string_view range) { pass(range); }

    void parseFragment(iterator begin, iterator end)
    {
        parseFragment(std::string_view { begin, static_cast<size_t>(std::distance(begin, end)) });
    }

    /// Consumes a single byte, dispatching it through the state table.
    void parse(char value);
    void done();

    static void parse(std::string_view range, Events& events)
    {
        auto parser = SixelParser { events };
        parser.parseFragment(range);
        parser.done();
    }

    // ParserExtension overrides
    void pass(char ch) override;

    /// Consumes a whole run of sixel bytes.
    ///
    /// Overridden rather than left to the base's per-byte loop: pixel data is most of a sixel
    /// stream and needs no dispatch at all, so the run is consumed directly.
    /// @param bytes The payload bytes.
    void pass(std::string_view bytes) override;
    void finalize() override;

  private:
    /// Performs @p action for the byte @p ch.
    /// @param action the action a table cell named; @c Ignore and @c Undefined do nothing.
    /// @param ch the input byte the action applies to.
    void handle(Action action, uint8_t ch);

    void paramShiftAndAddDigit(unsigned value);

    /// Folds a whole run of digits into the current parameter.
    ///
    /// Exactly paramShiftAndAddDigit() applied to each in turn, but the parameter is kept in a
    /// register across the run rather than re-read per digit. Digits are 30% of a sixel stream.
    /// @param digits the run's raw bytes, each in '0'..'9'.
    void foldDigits(std::string_view digits);

    /// @return parameter @p index of the current introducer, or 0 if it was omitted.
    /// @param index 0-based; below MaxParams.
    [[nodiscard]] unsigned param(size_t index) const noexcept;

    /// Hands the gathered raster attributes to the sink.
    void submitRaster();

    /// Defines and/or selects a colour register from the gathered parameters.
    void submitColor();

  private:
    State _state = State::Ground;

    /// The largest value a parameter takes. A larger one reads as this.
    static constexpr unsigned MaxParamValue = 65535;

    /// The largest parameter count any sixel command tells apart.
    ///
    /// A colour definition takes five; a raster attribute four. Every reader tests the gathered
    /// count against a value no larger than this, which is what makes saturating at it safe.
    static constexpr size_t MaxParams = 5;

    /// Parameters gathered for the current introducer, plus one slot that absorbs the overflow.
    ///
    /// Fixed rather than a std::vector: the list is reset once per introducer -- over a million
    /// times on a single frame -- and a vector pays a capacity branch per digit and a pointer chase
    /// per access for a list that is never longer than six.
    std::array<unsigned, MaxParams + 1> _params {};

    /// Parameters gathered, saturating at @c MaxParams + 1.
    ///
    /// Saturating cannot change a decision. Readers only test it for @c >1 or read a slot below
    /// @c MaxParams through param(), and six answers both identically to seven, or to the thousands
    /// of ';' an untrusted stream may send. The spare slot is where a digit lands once
    /// saturated, which is what keeps a clamp off the digit path -- 30% of a sixel stream's bytes.
    size_t _paramCount = 0;

    Events& _events;
    OnFinalize _finalizer;
};

constexpr SixelParser::Table SixelParser::Table::get() noexcept
{
    auto t = Table {};

    auto constexpr AllBytes = Range { .first = 0x00, .last = 0xFF };
    auto constexpr Digits = Range { .first = '0', .last = '9' };
    // A sixel byte carries six pixel rows biased by 63; 63..126 is the whole of the data alphabet,
    // and every punctuation byte below names an introducer well under 63. The two cannot overlap,
    // which is why the rules below may be written in any order.
    auto constexpr Sixels = Range { .first = 63, .last = 126 };

    // The catch-all, laid down first so the specific rules below overwrite it. An unnamed byte is ignored
    // wherever it is, so that a line break an encoder puts between the digits of a parameter does not end
    // it. Nor does it on a VT340
    // (https://github.com/hackerb9/vt340test/blob/main/j4james/unexpected.sh).
    for (auto const s: std::views::iota(size_t { 1 }, StateCount))
    {
        auto const state = static_cast<State>(s);
        t.event(state, Action::Ignore, AllBytes);
    }

    // Pixel data. In Ground it paints and stays; anywhere else it first aborts the pending
    // introducer. Expressing this as table rows is what retires the old fallback()'s hand-tuned
    // "test isSixel before the five introducers" ordering: a lookup has no order to tune.
    t.event(State::Ground, Action::Render, Sixels);
    t.transition(State::RasterSettings, State::Ground, Action::Render, Sixels);
    t.transition(State::ColorIntroducer, State::Ground, Action::Render, Sixels);
    // '!' NUMBER BYTE -- the byte both closes the run and says what to paint.
    t.transition(State::RepeatIntroducer, State::Ground, Action::RenderRepeated, Sixels);

    // The introducers, reachable from every state including themselves.
    for (auto const s: std::views::iota(size_t { 1 }, StateCount))
    {
        auto const state = static_cast<State>(s);
        t.transition(state, State::ColorIntroducer, Action::Ignore, uint8_t { '#' });
        t.transition(state, State::RepeatIntroducer, Action::Ignore, uint8_t { '!' });
        t.transition(state, State::RasterSettings, Action::Ignore, uint8_t { '"' });
        t.transition(state, State::Ground, Action::Rewind, uint8_t { '$' });
        t.transition(state, State::Ground, Action::Newline, uint8_t { '-' });
    }

    // Parameters.
    t.event(State::RepeatIntroducer, Action::Param, Digits);
    t.event(State::RepeatIntroducer, Action::ParamSeparator, uint8_t { ';' }); // only the first one counts
    t.event(State::RasterSettings, Action::Param, Digits);
    t.event(State::RasterSettings, Action::ParamSeparator, uint8_t { ';' });
    t.event(State::ColorIntroducer, Action::Param, Digits);
    t.event(State::ColorIntroducer, Action::ParamSeparator, uint8_t { ';' });

    // Each introducer starts a fresh parameter list.
    t.entry(State::RasterSettings, Action::ResetParams);
    t.entry(State::RepeatIntroducer, Action::ResetParams);
    t.entry(State::ColorIntroducer, Action::ResetParams);

    // Parameters only mean something once whatever carried them ends. A bare '#' still submits: it
    // selects colour 0, its omitted parameter reading as 0 (VT340 manual, vol. 2, §14.3.6).
    t.exit(State::RasterSettings, Action::SubmitRaster);
    t.exit(State::ColorIntroducer, Action::SubmitColor);

    return t;
}

class SixelColorPalette
{
  public:
    SixelColorPalette(unsigned int size, unsigned int maxSize);

    void reset();

    [[nodiscard]] unsigned int size() const noexcept { return static_cast<unsigned int>(_palette.size()); }
    void setSize(unsigned int newSize);

    [[nodiscard]] unsigned int maxSize() const noexcept { return _maxSize; }
    void setMaxSize(unsigned int value) { _maxSize = value; }

    void setColor(unsigned int index, RGBColor const& color);
    [[nodiscard]] RGBColor at(unsigned int index) const noexcept;

    /// @return Every register, in index order.
    [[nodiscard]] std::vector<RGBColor> const& registers() const noexcept { return _palette; }

    /// Replaces every register and the size ceiling.
    /// @param registers The registers, in index order.
    /// @param maxSize   The ceiling.
    void restore(std::vector<RGBColor> registers, unsigned int maxSize)
    {
        _palette = std::move(registers);
        _maxSize = maxSize;
    }

  private:
    /// Gives the registers from @p first on the colors they start with.
    void restoreDefaults(size_t first) noexcept;

    std::vector<RGBColor> _palette;
    unsigned int _maxSize;
};

/// Sixel Image Builder API
///
/// Implements the SixelParser::Events event listener to construct a Sixel image.
class SixelImageBuilder: public SixelParser::Events
{
  public:
    using Buffer = std::vector<uint8_t>;

    /// Called when no further band fits the maximum image height, so that the receiver can make room with
    /// takeRows(). Bands are ignored if it does not.
    using OnFull = std::function<void()>;

    /// The color register an image draws with until it selects one: the last of the VT340's 16. The manual
    /// does not say which it is.
    static constexpr unsigned InitialColor = 15;

    SixelImageBuilder(ImageSize maxSize,
                      SixelAspectRatio aspect,
                      SixelBackgroundSelect backgroundSelect,
                      std::shared_ptr<SixelColorPalette> colorPalette,
                      OnFull onFull = {});

    [[nodiscard]] ImageSize maxSize() const noexcept { return _maxSize; }
    [[nodiscard]] ImageSize size() const noexcept { return _size; }

    [[nodiscard]] unsigned aspectRatio() const noexcept { return _aspectRatio; }

    /// The color pixels would currently be painted with.
    [[nodiscard]] RGBColor currentColor() const noexcept { return _colors->at(_currentColor); }

    [[nodiscard]] RGBAColor at(CellLocation coord) const;

    [[nodiscard]] Buffer const& data() const noexcept { return _buffer; }
    [[nodiscard]] Buffer& data() noexcept { return _buffer; }

    void setColor(unsigned index, RGBColor const& color) override;
    void useColor(unsigned index) override;
    void rewind() override;
    void newline() override;
    void setRaster(unsigned int pan, unsigned int pad, ImageSize declaredSize) override;
    void render(int8_t sixel) override;
    void renderRepeated(int8_t sixel, unsigned count) override;
    void renderRun(std::string_view sixels) override;
    void finalize() override;

    [[nodiscard]] CellLocation const& sixelCursor() const noexcept { return _sixelCursor; }

    /// The pixel row the last sixel band starts on: every Graphics New Line (`-`) adds one band, a
    /// trailing one included, however tall the raster attributes declared the image -- Ph and Pv "do
    /// not limit the size of the image defined by the sixel data" (VT340 manual, vol. 2, §14.3.2,
    /// https://vt100.net/docs/vt3xx-gp/chapter14.html#S14.3.2). The text cursor is placed by it once
    /// the image is done.
    /// @return The band's top pixel row, from the top of what takeRows() has left, and at most the maximum
    ///         image height.
    [[nodiscard]] LineOffset bandTop() const noexcept { return _bandTop; }

    /// The area the image's background covers.
    ///
    /// It starts on the band the first sixel arrives on, as it does on a VT340
    /// (https://github.com/hackerb9/vt340test/blob/main/j4james/background_select.sh), and is as large as
    /// raster attributes declared before the first sixel, and reaches to the edge of
    /// @p surface in a dimension they did not declare. The VT340 manual says that "the VT300 uses Ph and Pv
    /// to erase the background when P2 is set to 0 or 2" (vol. 2, §14.3.2), but not what it does without
    /// them. Then it goes to the edge of the page or the margins, even for an image with no sixels at all.
    ///
    /// The manual has scrolling occur "when the sixel active position reaches the bottom margin of the
    /// graphics page" (§14.4.1). A declared size moves no active position, so it does not scroll, and the
    /// background it asks for ends where the surface does. Bands do scroll, and the rows that exposes are
    /// covered from the first such band down to the end of a cell row.
    /// @param surface    pixels from the image's top left to the right and bottom edges, before scrolling.
    /// @param cellHeight height of a cell row in pixels; not zero.
    /// @param scrolls    whether bands that reach below the surface scroll it.
    [[nodiscard]] SixelBackground background(ImageSize surface,
                                             Height cellHeight,
                                             SixelScrolls scrolls) const noexcept;

    /// Takes the whole image. Call it after finalize().
    /// @param background the area to erase, as background() gave it.
    /// @param cellSize   the size of a cell; neither dimension zero.
    [[nodiscard]] SixelPiece takeAll(SixelBackground const& background, ImageSize cellSize);

    /// Takes the cell rows that lie above the current band, which nothing can paint on any more, and moves
    /// what is left of the image up by them.
    /// @param background the area to erase, as background() gave it.
    /// @param cellSize   the size of a cell; neither dimension zero.
    /// @return the piece, or nothing when no whole cell row is complete.
    [[nodiscard]] std::optional<SixelPiece> takeRows(SixelBackground const& background, ImageSize cellSize);

    /// @return the height of one sixel band in pixel rows.
    ///
    /// 64-bit for the same reason render() and bandRows() are: the width is what makes the
    /// arithmetic safe, not the bound on _aspectRatio. Computed in 32 bits this wrapped above a
    /// ratio of 2^32/SixelBitCount, so the bound was silently carrying a safety role here alone --
    /// and relaxing it, a legitimate rendering-policy change, would have reopened the wrap.
    [[nodiscard]] uint64_t sixelBandHeight() const noexcept
    {
        return uint64_t { SixelBitCount } * _aspectRatio;
    }

  private:
    /// Assigns the image's size, clamped to the maximum it may occupy.
    ///
    /// `_size <= _maxSize` is what reserve() and every write guard rest on, and _size is the choke
    /// point rather than reshape() because _size and data() leave the class together into
    /// ImagePool::create(), which checks no relationship between them. render() writes _size
    /// directly and does not come through here; its growth is bounded structurally instead, by the
    /// same _maxSize its write guard uses.
    /// @param requested the size the stream asked for, each axis already narrowed to 32 bits.
    void setSize(ImageSize requested) noexcept;

    /// Re-lays the pixel buffer out to @p newStride pixels per row and @p newRows rows.
    ///
    /// Overlapping pixel content is preserved. This is the only function that moves pixels, so the
    /// buffer's geometry can only ever change through it.
    /// @param newStride pixels per row of the new layout.
    /// @param newRows number of rows the new layout must back.
    /// What the old layout did not have is transparent.
    void reshape(unsigned newStride, unsigned newRows);

    /// Ensures the buffer physically backs pixel (@p columns - 1, @p rows - 1), growing it
    /// geometrically if not.
    ///
    /// Inside a declared raster this always early-returns, since storage covers the raster.
    void reserve(unsigned columns, unsigned rows);

    /// Fills @p dst, a run of consecutive RGBA pixels, with @p color.
    /// @param dst destination run; its size must be a multiple of 4.
    /// @param color the color to write.
    static void fillRun(std::span<uint8_t> dst, RGBAColor color) noexcept;

    /// Paints the pixel rows one set sixel bit covers, starting at @p pixel.
    ///
    /// The single pixel-writing path: both the per-column render() and the batched renderRun()
    /// reduce to this once each has worked out where the bit's first row begins. A bit covers one
    /// row at aspect ratio 1 -- the norm -- and a column of them only when the image is stretched.
    /// @param pixel the bit's first row, already offset to the target column.
    /// @param rowBytes distance between consecutive pixel rows.
    /// @param color the color to write.
    void paintBit(uint8_t* pixel, size_t rowBytes, RGBAColor color) const noexcept;

    /// Where each of a band's six bits begins: the byte offset of its first pixel row in the buffer.
    using BandRows = std::array<size_t, SixelBitCount>;

    /// @return the current band's row offsets, which hold for every column of a run.
    [[nodiscard]] BandRows bandRows() const noexcept;

    /// Copies the painted cells out of the first @p rows pixel rows, whose registers have been resolved.
    [[nodiscard]] SixelPiece copyPiece(SixelBackground const& background,
                                       ImageSize cellSize,
                                       unsigned rows) const;

    /// The alpha of a pixel that does not hold a color yet but the register it was painted with.
    ///
    /// Redefining a register recolors what the image has painted with it so far. Of the VT300's output map
    /// the manual says that "you do not have to redraw an image to change its color" (vol. 2, chapter 2).
    /// Here it goes no further than the image being drawn, so the registers
    /// an image ends with are what it keeps. The value is one no other pixel has: any
    /// other is transparent.
    static constexpr uint8_t RegisterAlpha = 0xFE;

    /// @return the pixel that stands for the register currently painted with.
    [[nodiscard]] RGBAColor currentPixel() const noexcept
    {
        return RGBAColor { static_cast<uint8_t>(_currentColor & 0xFF),
                           static_cast<uint8_t>((_currentColor >> 8) & 0xFF),
                           static_cast<uint8_t>((_currentColor >> 16) & 0xFF),
                           RegisterAlpha };
    }

    /// The pixel of every register's color, as a word in memory order.
    using RegisterPixels = std::vector<uint32_t>;

    /// @return the pixels of the current colors of the registers that have been painted with, as far as the
    ///         highest one.
    [[nodiscard]] RegisterPixels registerPixels() const;

    /// Gives each pixel that stands for a register the color the register has now.
    /// @param pixels    RGBA; consecutive pixels.
    /// @param registers as registerPixels() gave them.
    static void resolveRegisters(std::span<uint8_t> pixels, RegisterPixels const& registers) noexcept;

    /// Resolves the registers of what is painted in the rows above @p rows.
    void resolvePainted(unsigned rows);

    /// Forgets the pixels, leaving an image nothing has been painted on.
    void releaseStorage() noexcept;

    /// The entry of _assigned for a color number that this image has not defined.
    static constexpr unsigned Unassigned = std::numeric_limits<unsigned>::max();

    /// @return the register a color number stands for: the one a definition in this image assigned it, or the
    ///         one of that number.
    /// @param number the color number; less than _registerCount.
    [[nodiscard]] unsigned registerOf(unsigned number) const noexcept
    {
        return number < _assigned.size() && _assigned[number] != Unassigned ? _assigned[number] : number;
    }

    /// Records that a sixel has arrived.
    /// @return whether there is anywhere to paint it.
    [[nodiscard]] bool acceptSixels() noexcept
    {
        if (_progress == Progress::Started)
        {
            _progress = Progress::Painting;
            _backgroundTop = _bandTop.as<unsigned>();
        }
        return _progress != Progress::Full;
    }

    /// @return the row the background starts on, as far as it is known.
    [[nodiscard]] unsigned backgroundTop() const noexcept
    {
        return _backgroundTop.value_or(_bandTop.as<unsigned>());
    }

    /// Records that sixels were painted on the sixel cursor's band.
    /// @param bits  the sixel bits painted, in any of their columns.
    /// @param right the column right of the last one.
    void markPainted(unsigned bits, unsigned right) noexcept;

    /// Tests whether @p columns columns at the sixel cursor lie inside the image with all six bits, so
    /// that painting them can neither grow nor clip anything.
    ///
    /// This is what the batched paths require. A run it does not hold for goes through render(), one
    /// column at a time.
    /// @param columns number of columns the run covers.
    [[nodiscard]] bool containsRun(size_t columns) const noexcept;

  private:
    ImageSize const _maxSize;
    std::shared_ptr<SixelColorPalette> _colors;
    /// How many registers color numbers are taken modulo. Not zero, and the palette's limit as it was when
    /// the image began: pixels hold registers, so a changed limit may not put one out of range.
    unsigned const _registerCount;
    ImageSize _size;
    Buffer _buffer; /// RGBA buffer
    /// Pixels per buffer row. The single authority for "where does row y start?".
    /// Invariant: _buffer.size() == _stride * _allocatedHeight * 4.
    unsigned _stride = 0;
    /// Rows currently backed by _buffer. The single authority for what storage exists.
    unsigned _allocatedHeight = 0;
    /// Whether the image has a background.
    SixelBackgroundSelect const _backgroundSelect;
    CellLocation _sixelCursor {};
    /// The pixel row the current band starts on, advanced by every Graphics New Line. Unlike
    /// _sixelCursor it is not held inside the canvas, and it stops only at the maximum image height. Counts
    /// from the top of what takeRows() has left.
    LineOffset _bandTop {};
    /// The register each color number has been assigned by a definition in this image, or Unassigned. As long
    /// as the highest number defined needs.
    std::vector<unsigned> _assigned;
    /// How many color numbers have been assigned a register.
    unsigned _assignedCount = 0;
    /// How many registers there are to assign. Not zero, and no more than _registerCount. An application sets
    /// it (XTSMGRAPHICS).
    unsigned const _assignableCount;
    /// The register currently painted with.
    unsigned _currentColor = 0;
    /// The highest register painted with, or about to be.
    unsigned _highestRegister = 0;
    /// A size raster attributes declare, each dimension on its own.
    struct DeclaredSize
    {
        std::optional<unsigned> width;
        std::optional<unsigned> height;
    };
    /// The size declared so far. Bounds the background, not what may be painted.
    DeclaredSize _declaredSize {};
    /// What _declaredSize was when the first sixel arrived, less what takeRows() took. The background is
    /// drawn then, and a raster attribute after it has no effect on it.
    DeclaredSize _backgroundSize {};
    /// The row the first sixel arrived on, less what takeRows() took. The background starts there.
    std::optional<unsigned> _backgroundTop;
    /// Once takeRows() has taken rows of the background's bands: the row the rest of them starts on.
    std::optional<unsigned> _bandsFrom;

    /// How far along the image is.
    enum class Progress : uint8_t
    {
        Started = 0, ///< No sixel has arrived, not even a blank one.
        Painting,    ///< Sixels arrive.
        Full,        ///< The last band did not fit the maximum image height: sixels have nowhere to go.
    };
    Progress _progress = Progress::Started;
    /// The pixel row below the lowest one painted, or zero.
    unsigned _paintedBottom = 0;
    /// The pixel column right of the rightmost one painted, or zero.
    unsigned _paintedRight = 0;
    OnFull _onFull;
    /// Vertical scaling in pixel rows per sixel bit, bounded by maxSixelAspectRatio(): vt3xx rounds
    /// the given pan/pad up to the nearest integer, so 1:3 = 0.33 becomes 1.
    unsigned _aspectRatio;
};

} // namespace vtbackend
