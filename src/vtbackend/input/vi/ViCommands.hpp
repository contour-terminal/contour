// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtbackend/core/Primitives.hpp>
#include <vtbackend/input/vi/JumpHistory.hpp>
#include <vtbackend/input/vi/ViInputHandler.hpp>
#include <vtbackend/shell/Folding.hpp>

#include <gsl/pointers>

#include <functional>
#include <list>
#include <optional>

namespace vtbackend
{

class Screen;
class Terminal;

enum class JumpOver : uint8_t
{
    Yes,
    No
};

/**
 * Implements the Vi commands for a Terminal as emitted by ViInputHandler.
 */
struct ViCommandsState;

class ViCommands: public ViInputHandler::Executor
{
  public:
    explicit ViCommands(Terminal& theTerminal);

    void scrollViewport(ScrollOffset delta) override;
    void modeChanged(ViMode mode) override;
    void reverseSearchCurrentWord() override;
    void toggleLineMark() override;
    void searchCurrentWord() override;
    void enterHintMode(HintAction action) override;
    void fold(ViFoldCommand command) override;
    void followLinkAtCursor() override;
    void execute(ViOperator op, ViMotion motion, unsigned count, char32_t lastChar = U'\0') override;
    void moveCursor(ViMotion motion, unsigned count, char32_t lastChar = U'\0') override;
    void select(TextObjectScope scope, TextObject textObject) override;
    void yank(TextObjectScope scope, TextObject textObject) override;
    void yank(ViMotion motion) override;
    void open(TextObjectScope scope, TextObject textObject) override;
    void paste(unsigned count, PasteStrip strip) override;

    void searchStart() override;

    bool jumpToNextMatch(unsigned count);
    bool jumpToPreviousMatch(unsigned count);

    void moveCursorTo(CellLocation position);

    [[nodiscard]] CellLocation translateToCellLocationAndRecord(ViMotion motion, unsigned count) noexcept;
    [[nodiscard]] CellLocationRange translateToCellRange(ViMotion motion, unsigned count) noexcept;
    [[nodiscard]] CellLocationRange translateToCellRange(TextObjectScope scope,
                                                         TextObject textObject) const noexcept;
    [[nodiscard]] CellLocation prev(CellLocation location) const noexcept;
    [[nodiscard]] CellLocation next(CellLocation location) const noexcept;
    [[nodiscard]] CellLocation findMatchingPairFrom(CellLocation location) const noexcept;
    [[nodiscard]] CellLocation findMatchingPairLeft(char32_t left,
                                                    char32_t right,
                                                    int initialDepth) const noexcept;
    [[nodiscard]] CellLocation findMatchingPairRight(char32_t left,
                                                     char32_t right,
                                                     int initialDepth) const noexcept;
    [[nodiscard]] CellLocationRange expandMatchingPair(TextObjectScope scope,
                                                       char left,
                                                       char right) const noexcept;
    [[nodiscard]] CellLocation findBeginOfWordAt(CellLocation location, JumpOver jumpOver) const noexcept;
    [[nodiscard]] CellLocation findEndOfWordAt(CellLocation location, JumpOver jumpOver) const noexcept;
    /// One VISIBLE line from @p line in @p direction, or @p line itself at the edge of the grid.
    ///
    /// The step every line-walking motion takes, so none of them can walk into a collapsed block.
    /// Returning @p line unchanged at the edge is what lets those loops end on "stopped moving"
    /// rather than each restating a bound the fold projection has already accounted for.
    [[nodiscard]] LineOffset stepVisible(LineOffset line, VerticalDirection direction) const noexcept;

    /// Moves @p line one VISIBLE line in @p direction, reporting whether it moved at all.
    ///
    /// The termination condition every line-scanning motion below shares: the walk ends when the step
    /// stalls, which is the grid's edge. One helper rather than the same three lines at each of them.
    ///
    /// @param line The line to advance, updated in place when it moves.
    /// @param direction Which way to step.
    /// @return Whether @p line changed.
    [[nodiscard]] bool tryStepVisible(LineOffset& line, VerticalDirection direction) const noexcept;

    /// Resolves a jump target that lands inside a collapsed fold, per Settings::foldJumpBehavior.
    ///
    /// Not const: FoldJumpBehavior::Expand opens the block, which is the point of it.
    ///
    /// @param position The target a jump named.
    /// @return @p position when it is visible or was revealed, the nearest visible line otherwise.
    [[nodiscard]] CellLocation revealOrSnap(CellLocation position);

    [[nodiscard]] CellLocation globalCharUp(CellLocation location, char ch, unsigned count) const noexcept;
    [[nodiscard]] CellLocation globalCharDown(CellLocation location, char ch, unsigned count) const noexcept;

    /// The start of the @p count-th visible line below @p line that @p matches accepts.
    /// @param line The line to start below.
    /// @param count How many matches to go down.
    /// @param matches Whether a line is one looked for.
    /// @return It, or the start of the page's last line when there are not that many.
    [[nodiscard]] CellLocation lineStartBelow(LineOffset line,
                                              unsigned count,
                                              std::function<bool(LineOffset)> const& matches) const noexcept;
    [[nodiscard]] std::optional<CellLocation> toCharRight(CellLocation startPosition) const noexcept;
    [[nodiscard]] std::optional<CellLocation> toCharLeft(CellLocation startPosition) const noexcept;
    [[nodiscard]] std::optional<CellLocation> toCharRight(unsigned count) const noexcept;
    [[nodiscard]] std::optional<CellLocation> toCharLeft(unsigned count) const noexcept;
    void executeYank(ViMotion motion, unsigned count);
    void executeYank(CellLocation from, CellLocation to);
    void executeOpen(ViMotion motion, unsigned count);
    void executeOpen(CellLocation from, CellLocation to);

    std::string extractTextAndHighlightRange(CellLocation from, CellLocation to);

    /// Snaps the input location to the correct cell location if the input location is part of a wide char
    /// cell but not precisely the beginning cell location.
    [[nodiscard]] CellLocation snapToCell(CellLocation location) const noexcept;

    /// Snaps the input location to the cell right next to it iff the current cell does not contain
    /// any codepoints.
    [[nodiscard]] CellLocation snapToCellRight(CellLocation location) const noexcept;

    [[nodiscard]] bool compareCellTextAt(CellLocation position, char32_t codepoint) const noexcept;
    void addLineOffsetToJumpHistory(LineOffset offset) { _jumpHistory.addOffset(offset); }
    /// @return The cursor, the last-character motion and the jump history. Defined in
    ///         state/InteractionState.cpp.
    [[nodiscard]] ViCommandsState captureState() const;

    /// @return Nothing, or InvalidValue when @p state is not one a vi session can have. Defined in
    ///         state/InteractionState.cpp.
    [[nodiscard]] static std::expected<void, StateDecodeError> validateState(ViCommandsState const& state);

    /// Puts the vi cursor and the memory of its last motions back. Defined in state/InteractionState.cpp.
    /// @return Nothing, or what validateState() refuses; the session is then unchanged.
    [[nodiscard]] std::expected<void, StateDecodeError> restoreState(ViCommandsState const& state);

    // Cursor offset into the grid.
    CellLocation cursorPosition {};

    /// Installs @p text as the search pattern and moves the cursor onto its nearest match.
    ///
    /// A member rather than an Executor hook: with the in-terminal line editor gone, ViInputHandler
    /// no longer reaches through the interface for it -- only `#` and `*` below still use it.
    void updateSearchTerm(std::u32string const& text);

  private:
    /// The page the vi cursor walks: the page on display, which the frame draws it on -- not the cursor's
    /// page, nor the status line DECSASD may have selected. Only its starting point is the terminal cursor's.
    /// @return The page on display.
    [[nodiscard]] Screen const& viewedPage() const noexcept;

    gsl::not_null<Terminal*> _terminal;
    ViMode _lastMode = ViMode::Insert;
    CursorShape _lastCursorShape = CursorShape::Block;
    mutable char32_t _lastChar = U'\0';
    std::optional<ViMotion> _lastCharMotion = std::nullopt;
    bool _lastCursorVisible = true;
    JumpHistory _jumpHistory;
};

} // namespace vtbackend
