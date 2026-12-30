// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/command/ContextMenuState.hpp>
#include <contour/config/ActionsFwd.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/ExecutionPolicy.hpp>
#include <contour/config/ScrollBarMode.hpp>
#include <contour/input/HorizontalWheelGesture.hpp>
#include <contour/input/KeyEvent.hpp>
#include <contour/input/KeyRouter.hpp>
#include <contour/input/KeyboardPlatform.hpp>
#include <contour/input/MouseMapping.hpp>
#include <contour/platform/Announcer.hpp>
#include <contour/platform/Audio.hpp>
#include <contour/platform/ColorConversion.hpp>
#include <contour/platform/FinishNotification.hpp>
#include <contour/platform/Notifier.hpp>
#include <contour/platform/QtInvoke.hpp>
#include <contour/session/DisplaySurface.hpp>
#include <contour/session/EndReason.hpp>
#include <contour/session/GutterChrome.hpp>
#include <contour/session/HostedOperation.hpp>
#include <contour/session/HyperlinkTooltip.hpp>
#include <contour/session/LocalFileAction.hpp>
#include <contour/session/MediaAccess.hpp>
#include <contour/session/PastePolicy.hpp>
#include <contour/session/PastePreview.hpp>
#include <contour/session/Permission.hpp>
#include <contour/session/PermissionPrompt.hpp>
#include <contour/session/PermissionQueue.hpp>
#include <contour/session/ScrollbarVisibility.hpp>
#include <contour/session/SearchStatus.hpp>
#include <contour/session/SessionFactory.hpp>
#include <contour/session/SessionRole.hpp>
#include <contour/session/SizeIndicator.hpp>
#include <contour/session/SwitchPermission.hpp>
#include <contour/window/ChromeKeys.hpp>
#include <contour/window/ClosePolicy.hpp>
#include <contour/window/DroppedText.hpp>
#include <contour/window/HostChipState.hpp>
#include <contour/window/PaneState.hpp>
#include <contour/window/SecureInputPolicy.hpp>
#include <contour/window/ServedChrome.hpp>
#include <contour/window/ServedChromeText.hpp>
#include <contour/window/ShellIntegrationOffer.hpp>
#include <contour/window/StickyHeaderChrome.hpp>
#include <contour/window/StickyHeaderPlacement.hpp>
#include <contour/window/TabAttention.hpp>

#include <vtbackend/core/CommandBlockId.hpp>
#include <vtbackend/core/WorkingDirectory.hpp>
#include <vtbackend/screen/GutterSettings.hpp>
#include <vtbackend/screen/Terminal.hpp>
#include <vtbackend/shell/CommandLineText.hpp>
#include <vtbackend/shell/ScrollbarMarks.hpp>

#include <vtpty/Pty.hpp>

#include <vtrasterizer/Renderer.hpp>

#include <crispy/Point.hpp>

#include <core/Flags.hpp>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QList>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/QVariant>
#include <QtCore/QVariantMap>
#include <QtQml/QJSValue>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <qcolor.h>

#include <vthost/client/ConnectionState.hpp>
#include <vtworkspace/Primitives.hpp>

namespace contour
{

namespace display
{
    class ForcedFontDpiProvider;
} // namespace display

namespace platform
{
    struct FinishNotificationRequest;
} // namespace platform

class ContourGuiApp;

} // namespace contour

namespace vtextension
{
struct Manifest;
class IGrantStore;
class SessionExtensions;
struct ExtensionConsentRequest;
enum class ConsentAnswer : uint8_t;
} // namespace vtextension

namespace contour::session
{

class TerminalSessionManager;

/// Whether the gutter took an input event, and the grid must therefore not also see it.
///
/// Named rather than left to a bool because the call sites read as a question about routing, not about
/// truth: a bare `true` there says nothing about which of the two paths it selects.
enum class ConsumedByGutter : uint8_t
{
    No = 0,
    Yes,
};

/// Whether the sticky command header took a pointer press, and the grid must therefore not also see it.
///
/// Its own type rather than ConsumedByGutter: the two route independently -- a press beside row 0 can be
/// over the gutter, which the gutter takes, or over the header -- and a shared type would let one
/// handler's answer pass for the other's.
enum class ConsumedByStickyHeader : uint8_t
{
    No = 0,
    Yes,
};

/// Who took a pointer press away from the grid, and is therefore owed its release too: a press the
/// application never saw must not be followed by a release it does see, which would leave it holding a
/// button that was never pressed.
enum class PressOwner : uint8_t
{
    None = 0,     ///< Nobody: the grid's presses and releases go the normal way.
    Gutter,       ///< The gutter took the press.
    StickyHeader, ///< The sticky command header took the press.
    FoldLabel,    ///< A collapsed fold's `N lines hidden ⌄` chip took the press, and expanded its fold.
};

/// Whether a request to run a command line again put its question to the user.
enum class RerunAsk : uint8_t
{
    Refused = 0, ///< Nothing was asked: the shell is not at a prompt, or the line cannot be typed as it is.
    Asked,       ///< The dialog is up.
};

/// Whether stepping the block focus also selects the block's output.
enum class BlockOutputSelection : uint8_t
{
    Leave = 0, ///< The selection stays as it was.
    Select,    ///< The focused block's output becomes the selection.
};

/// What became of an action that changes engine state, in a session whose terminal may be hosted elsewhere.
enum class RemoteDispatch : uint8_t
{
    RunHere = 0, ///< The terminal is this session's own: the handler runs the action itself.
    Performed,   ///< The remote end that hosts the terminal performs it.
    Refused,     ///< The remote end cannot, or cannot be reached; the user has been told.
};

/// What an opener was to open when it failed, which names the failure's notice.
enum class OpenFailure : uint8_t
{
    CommandOutput = 0, ///< OpenCommandOutput's output, in a pager.
    File,              ///< A file, with file_opener.
};

/// What the follow gesture did at a cell.
enum class LinkFollow : uint8_t
{
    NothingThere = 0, ///< No link, or one that is not opened (a path printed on another machine).
    Opened,           ///< A link was opened.
    Probing,          ///< A path is being looked for on the probe thread; it opens once found.
};

/// Who follows the program in front of a session's shell, which its foreground-process poll serves. A
/// bitmask: the two combine freely, and the poll runs while any is set (core::Flags; empty is none).
enum class ProcessNameFollower : uint8_t
{
    Extension = 0b01, ///< A status-line extension subscribed to the foreground process.
    Header = 0b10,    ///< The pane's header is visible and shows the name.
};

/// Where a pointer over the gutter is: the row it names and the segment it is over.
struct GutterHit
{
    vtbackend::LineOffset gridLine {};  ///< The grid line beside the pointer.
    vtbackend::LineOffset screenRow {}; ///< The screen row that line is drawn on, a top status line counted.
    vtbackend::GutterSegmentKind segment {}; ///< The segment under the pointer.
};

/// Whether a key event became input. @see TerminalSession::sendKeyboardEvent
enum class KeyDelivery : uint8_t
{
    Unhandled = 0, ///< The platform could not translate it: Qt routes it on.
    Handled,       ///< It was routed: a binding ran, the terminal received it, or it was consumed.
};

/**
 * Manages a single terminal session (Client, Terminal, Display)
 *
 * This class is designed to be working in:
 * - graphical displays (OpenGL, software rasterized)
 * - text based displays (think of TMUX client)
 * - headless-mode (think of TMUX server)
 */
class TerminalSession: public QAbstractItemModel, public vtbackend::Terminal::Events
{
    Q_OBJECT
    Q_PROPERTY(int id READ id)
    Q_PROPERTY(int pageLineCount READ pageLineCount NOTIFY lineCountChanged)
    Q_PROPERTY(int pageColumnsCount READ pageColumnsCount NOTIFY columnsCountChanged)
    Q_PROPERTY(int historyLineCount READ historyLineCount NOTIFY historyLineCountChanged)
    Q_PROPERTY(int scrollOffset READ scrollOffset WRITE setScrollOffset NOTIFY scrollOffsetChanged)
    Q_PROPERTY(QString title READ title WRITE setTitle NOTIFY titleChanged)
    Q_PROPERTY(float opacity READ getOpacity NOTIFY opacityChanged)
    Q_PROPERTY(float dimUnfocused READ getDimUnfocused NOTIFY dimUnfocusedChanged)
    Q_PROPERTY(QString pathToBackground READ pathToBackground NOTIFY pathToBackgroundChanged)
    Q_PROPERTY(float opacityBackground READ getOpacityBackground NOTIFY opacityBackgroundChanged)
    Q_PROPERTY(bool isImageBackground READ getIsImageBackground NOTIFY isImageBackgroundChanged)
    Q_PROPERTY(bool isBlurBackground READ getIsBlurBackground NOTIFY isBlurBackgroundChanged)
    Q_PROPERTY(QColor backgroundColor READ getBackgroundColor NOTIFY backgroundColorChanged)
    Q_PROPERTY(bool isScrollbarRight READ getIsScrollbarRight NOTIFY isScrollbarRightChanged)
    Q_PROPERTY(bool isScrollbarVisible READ getIsScrollbarVisible NOTIFY isScrollbarVisibleChanged)
    // What the size indicator says: "100 × 30" or "13 pt". Its signal fires on every request the gate lets
    // through, so the pill restarts its hold.
    Q_PROPERTY(QString sizeIndicatorText READ sizeIndicatorText NOTIFY sizeIndicatorRequested)
    Q_PROPERTY(int fontSize READ getFontSize)
    Q_PROPERTY(QString bellSource READ getBellSource NOTIFY onBell)
    // The link under the pointer, for the link pill: what it opens (linkPillText()), how a click opens it
    // (linkOpenHint()), and whether the pill shows (linkPillVisibility(); a bool, the QML carve-out). One
    // signal serves the three: they change together.
    Q_PROPERTY(QString linkTargetText READ linkTargetText NOTIFY linkTargetChanged)
    Q_PROPERTY(QString linkTargetHint READ linkTargetHint NOTIFY linkTargetChanged)
    Q_PROPERTY(bool linkTargetShown READ linkTargetShown NOTIFY linkTargetChanged)
    // Bumped while the pill shows and the page changes under it, so QML asks overlayClearance() again.
    Q_PROPERTY(int overlayClearanceRevision READ overlayClearanceRevision NOTIFY overlayClearanceChanged)
    // Where the attended block's ⋯ button sits: the rail's strip beside the block's first visible row, in the
    // display's item-local logical pixels. Empty with no block under the pointer, on the alternate screen,
    // and with nothing to anchor to.
    Q_PROPERTY(QRectF blockActionsAnchor READ blockActionsAnchor NOTIFY blockActionsAnchorChanged)
    Q_PROPERTY(QString blockActionsStatusGlyph READ blockActionsStatusGlyph NOTIFY blockActionsAnchorChanged)
    // The block the keyboard focuses (⌘↑ / ⌘↓), as its id; 0 while none is. What a focus ring binds to.
    Q_PROPERTY(qulonglong focusedCommandBlock READ focusedCommandBlock NOTIFY focusedCommandBlockChanged)
    // The block the pointer is over, as its id; 0 while none is. The block blockActionsAnchor belongs to.
    Q_PROPERTY(qulonglong hoveredCommandBlock READ hoveredCommandBlock NOTIFY blockActionsAnchorChanged)
    // The sticky command header while it lives in the chrome (@see setStickyHeaderHost): { glyph, command,
    // detail, outcome: a CommandBlockOutcome as an int, statusRole: the config::StatusColorRole that inks the
    // glyph, host: the window::StickyHeaderHost it lives in, as an int, jumpLabel }. Empty with no header,
    // and always while the header is drawn over the grid.
    Q_PROPERTY(QVariantMap stickyHeader READ stickyHeader NOTIFY stickyHeaderChanged)

    // The scrollbar's tick marks, top first: { position: 0..1 down the track, kind: a ScrollbarMarkKind as
    // an int, targetLine: what scrollToScrollbarMark() takes }. Empty with nothing to mark, on the
    // alternate screen, and while scrollbar.marks is [] or the scrollbar is hidden. The colours are indexed
    // by kind; both lists are rebuilt together, so one signal serves them.
    Q_PROPERTY(QVariantList scrollbarMarks READ scrollbarMarks NOTIFY scrollbarMarksChanged)
    Q_PROPERTY(QVariantList scrollbarMarkColors READ scrollbarMarkColors NOTIFY scrollbarMarksChanged)

    // The find bar's state. All four change together -- a new pattern re-tallies, which re-words the
    // summary and re-decides whether stepping is possible -- so one signal serves them, as the
    // hyperlink pair above does.
    Q_PROPERTY(QString searchPattern READ searchPattern NOTIFY searchStateChanged)
    Q_PROPERTY(QString searchSummary READ searchSummary NOTIFY searchStateChanged)
    Q_PROPERTY(bool searchHasMatches READ searchHasMatches NOTIFY searchStateChanged)
    Q_PROPERTY(bool searchNavigable READ searchNavigable NOTIFY searchStateChanged)
    // The find bar's toggles, one map per SearchToggleRows row: toggle (int), glyph, checked, tooltip,
    // accessibleName and objectName. Each says what it SHOWS rather than an enumerator QML would have to
    // interpret: the bar once spoke raw ints and inverted every one of them, and a glyph and a lit flag
    // cannot be read backwards. @see contour::session::SearchToggleRows.
    Q_PROPERTY(QVariantList searchToggles READ searchToggles NOTIFY searchStateChanged)
    // The viewport rows the current match covers, { first, last }; empty when there is none on screen. The
    // find bar reads it to move out of the match's way (window::placeFindBar).
    Q_PROPERTY(QVariantMap searchFocusedRows READ searchFocusedRows NOTIFY searchFocusedRowsChanged)
    // What the pane shows over and around its terminal (a window::PaneState's value, chromeStyle.paneStates
    // names them): window::paneStateOf over the session's end and its host connection, so the card's
    // reconnecting pill and the ended pane's footer read one decision instead of making it again. An int,
    // not the enum, until it is registered with the meta-object system (AGENT.md, QML-facing exception).
    Q_PROPERTY(int paneState READ getPaneState NOTIFY paneStateChanged)
    // Whether the pane shows the lock (a window::SecureIndicator's value): the program in it hides what is
    // typed. An int, not the enum, for the QML-facing exception paneState takes.
    Q_PROPERTY(int secureIndicator READ secureIndicator NOTIFY secureIndicatorChanged)
    // Who draws the pane, for its header's strip (window::servedChromeOf): empty for a pane whose terminal
    // runs a program, which is every pane but a daemon-scoped extension's served tab.
    Q_PROPERTY(QString servedStrip READ servedStrip NOTIFY servedChanged)
    // How the session ended while its pane waits (an EndReason's value; 0 while it runs) and what the pane's
    // footer says about it. Ints, not the enums, until they are registered with the meta-object system
    // (AGENT.md, QML-facing exception).
    Q_PROPERTY(int sessionEnd READ getSessionEnd NOTIFY sessionEndChanged)
    Q_PROPERTY(QString endMessage READ getEndMessage NOTIFY sessionEndChanged)
    // The footer the pane shows (a window::PaneFooterKind's value, chromeStyle.paneEnds.footer* name them)
    // and what it says and offers: window::paneFooterOf over the session's end and the interruption a restart
    // left. The action label is empty while the footer offers no primary button; the dismiss label is the
    // dismissing button's word ("Close" or "Dismiss"), without its chord; footerTakesReturn is 1 where Return
    // answers the footer (an ended pane) and 0 where it belongs to the shell.
    Q_PROPERTY(int paneFooter READ getPaneFooter NOTIFY paneFooterChanged)
    Q_PROPERTY(QString footerMessage READ getFooterMessage NOTIFY paneFooterChanged)
    Q_PROPERTY(QString footerActionLabel READ getFooterActionLabel NOTIFY paneFooterChanged)
    Q_PROPERTY(QString footerDismissLabel READ getFooterDismissLabel NOTIFY paneFooterChanged)
    Q_PROPERTY(int footerTakesReturn READ getFooterTakesReturn NOTIFY paneFooterChanged)
    // {{{ Panes
    // What the pane header shows: the directory the shell reported (OSC 7 / OSC 3008), home-abbreviated and
    // made safe to show, and this pane's own program status (a window::TabBadgeKind's value, as the tab
    // strip's BadgeRole gives it) with its text. Each is notified only when it changes.
    Q_PROPERTY(
        QString displayWorkingDirectory READ getDisplayWorkingDirectory NOTIFY displayWorkingDirectoryChanged)
    Q_PROPERTY(int programStatus READ getProgramStatus NOTIFY paneProgramStatusChanged)
    Q_PROPERTY(QString programStatusText READ getProgramStatusText NOTIFY paneProgramStatusChanged)
    // The program in front of the shell, as the foreground-process poll last read it: notified on a change,
    // and only while someone follows it (a visible header, an extension).
    Q_PROPERTY(
        QString foregroundProcessName READ getForegroundProcessName NOTIFY foregroundProcessNameChanged)
    // }}}
    // The card that offers to install shell integration, in the pane's bottom chrome (window::CardStage as an
    // int; Hidden while there is no offer) and the words of its stage.
    Q_PROPERTY(int shellIntegrationCard READ shellIntegrationCard NOTIFY shellIntegrationCardChanged)
    Q_PROPERTY(QString shellIntegrationTitle READ shellIntegrationTitle NOTIFY shellIntegrationCardChanged)
    Q_PROPERTY(QString shellIntegrationBody READ shellIntegrationBody NOTIFY shellIntegrationCardChanged)
    Q_PROPERTY(
        QString shellIntegrationPrimary READ shellIntegrationPrimary NOTIFY shellIntegrationCardChanged)
    Q_PROPERTY(
        QString shellIntegrationSecondary READ shellIntegrationSecondary NOTIFY shellIntegrationCardChanged)
    Q_PROPERTY(QString shellIntegrationError READ shellIntegrationError NOTIFY shellIntegrationCardChanged)
    // What else Add Line changes (the execution policy PowerShell needs first), under the line on Confirm.
    Q_PROPERTY(QString shellIntegrationNote READ shellIntegrationNote NOTIFY shellIntegrationCardChanged)
    // The profile's regular font family, in which the card sets the line it would add.
    Q_PROPERTY(QString fontFamily READ fontFamily NOTIFY shellIntegrationCardChanged)
    // The question this session asks its user now, as the permission dialog shows it; empty while nothing is
    // asked. See pendingPermission().
    Q_PROPERTY(QVariantMap pendingPermission READ pendingPermission NOTIFY pendingPermissionChanged)

    // Q_PROPERTY(QString profileName READ profileName NOTIFY profileNameChanged)

  public:
    // {{{ Model property helper

    /// @return Whole seconds since the session started, by the app's injected steady clock.
    int getUptime() const noexcept;

    /// What the link under the pointer opens, as the pill says it (linkPillText()); empty over none. GUI
    /// thread.
    [[nodiscard]] QString linkTargetText() const { return _linkTarget.text; }

    /// How a click opens the link under the pointer (command::linkOpenHint()); empty where no binding follows
    /// links. GUI thread.
    [[nodiscard]] QString linkTargetHint() const { return _linkTarget.hint; }

    /// Whether the link pill shows (linkPillVisibility()). A bool for QML, the documented carve-out. GUI
    /// thread.
    [[nodiscard]] bool linkTargetShown() const noexcept
    {
        return _linkTarget.visibility == LinkPillVisibility::Shown;
    }

    /// How often the page changed under a shown pill; QML re-reads overlayClearance() when it moves.
    [[nodiscard]] int overlayClearanceRevision() const noexcept { return _overlayClearanceRevision; }

    /// Where an overlay over the grid may go (vtbackend::Terminal::overlayClearance()), with the display's
    /// geometry in logical pixels: `marginLeft`, `marginTop` (the first drawn row's top), `cellWidth`,
    /// `cellHeight`, `columns`, `trailingBlank` (one entry per drawn row) and `avoidRows`. GUI thread; takes
    /// the terminal lock.
    /// @return The map window::UiStyleProvider::linkPillPlacement() reads; empty without a display.
    Q_INVOKABLE [[nodiscard]] QVariantMap overlayClearance() const;

    // {{{ Find bar
    /// The active search pattern, or empty when nothing is being searched for.
    [[nodiscard]] QString searchPattern() const { return _searchPatternText; }

    /// The label beside the field: "3 of 27", "No results", "" while idle.
    [[nodiscard]] QString searchSummary() const { return _searchSummary; }

    /// Whether the active pattern may match anything: false once proved to match nothing, or refused. Drives
    /// the field's error tint; a walk still under way is not an error.
    [[nodiscard]] bool searchHasMatches() const noexcept
    {
        return _searchStatus.outcome != SearchOutcome::NoMatch
               && _searchStatus.outcome != SearchOutcome::Invalid;
    }

    /// Whether previous/next would go anywhere. @see MatchNavigation.
    [[nodiscard]] bool searchNavigable() const noexcept
    {
        return _searchStatus.navigation == MatchNavigation::Available;
    }

    /// The find bar's toggles, as maps. @see Q_PROPERTY searchToggles
    [[nodiscard]] QVariantList searchToggles() const { return _searchToggles; }

    /// The viewport rows of the current match, { first, last }, or an empty map. @see focusedSearchMatch
    [[nodiscard]] QVariantMap searchFocusedRows() const { return _searchFocusedRows; }

    /// Installs @p pattern as the search term and moves to its nearest match, live as the user types.
    Q_INVOKABLE void setSearchPattern(QString const& pattern);

    /// Presses the find bar's toggle @p toggle (a SearchToggle's value): its option moves on, and the search
    /// re-runs as for a new pattern. Out-of-range values do nothing.
    /// @param toggle A SearchToggle, as an int (QML-facing).
    Q_INVOKABLE void toggleSearchOption(int toggle);

    /// The find bar opened, or closed. Told rather than inferred: only the bar knows, and a tally is
    /// worth computing only while something displays it.
    Q_INVOKABLE void searchBarOpened();
    Q_INVOKABLE void searchBarClosed();

    /// The user dismissed the find bar (Escape, its close button): the search it ran ends with it -- the
    /// pattern, the match highlights and the status line's "Search:" echo, as every find bar's dismissal
    /// does. Not called when the bar is merely handed over to another session (searchBarClosed() alone),
    /// which keeps the outgoing session's search for when the user comes back to it.
    Q_INVOKABLE void endSearch();

    /// Steps to the next/previous match, updating the summary's ordinal.
    Q_INVOKABLE void searchNext();
    Q_INVOKABLE void searchPrevious();

    /// Re-derives the summary and, where the pattern, the options or the cursor changed or no walk is under
    /// way, starts the count over. Called after anything that can change either.
    void refreshSearchStatus();

    /// Reads one step of the count's walk (the terminal locked for that step only), publishes what it found,
    /// and posts the next step while rows remain. GUI thread; public so a test can drive the walk without an
    /// event loop, as refreshSearchStatus() is.
    void runSearchTallyStep();

    /// @return Whether a count is being walked.
    [[nodiscard]] bool searchTallyRunning() const noexcept { return _searchWalk.has_value(); }

    /// Re-reads the current match's viewport rows, under the terminal's lock, and notifies a change. GUI
    /// thread; the scroll callback posts it, because it runs with the lock held.
    void refreshSearchFocusedRows();

  private:
    /// Whether the count's walk has rows left after a step.
    enum class WalkStepOutcome : uint8_t
    {
        Done = 0, ///< Finished, failed, or there is no walk.
        More,     ///< Rows remain: post the next step.
    };

    /// Whether the cursor jumps once the walk ends: set when the keystroke probe found nothing (R-e).
    enum class PendingSearchJump : uint8_t
    {
        None = 0,  ///< The cursor stays.
        ToNearest, ///< To the nearest match at or before it, else the last one, if it has not moved since.
    };

    /// Which end of the scrollback a wrapped search restarts from.
    enum class SearchWrapEdge : uint8_t
    {
        Top,    ///< Next-match ran off the bottom; resume at the oldest line.
        Bottom, ///< Previous-match ran off the top; resume at the newest line.
    };

    /// The half of refreshSearchStatus() that reads the terminal, for callers already holding its
    /// lock -- so typing does not take the lock twice and walk the grid twice per keystroke.
    void refreshSearchStatusLocked();

    /// Whether a walk is under way and the vi cursor is still on the cell it began at, however output has
    /// scrolled that cell since: a pending jump applies, and a status refresh continues the walk, only then.
    /// Under the lock.
    [[nodiscard]] bool searchWalkBegunAtCursorLocked() const;

    /// Drops the count being walked: its posted steps find the ticket moved on, and the jump it was to make
    /// goes with it.
    void abandonSearchWalk();

    /// Installs what the active search's pattern and options say into the bar's state, under the lock: a
    /// refused pattern as Invalid, otherwise the bounded probe (R-e), moving the vi cursor onto what it
    /// found.
    void probeSearchLocked();

    /// Begins the count's walk at the vi cursor and reads its first step inline, so a scrollback within one
    /// step settles at once; posts the next step while rows remain. Under the lock; bar open only.
    void startSearchTallyLocked();

    /// Reads one step of _searchWalk under the lock and publishes it into _searchStatus.
    /// @return Whether more steps remain.
    [[nodiscard]] WalkStepOutcome stepSearchTallyLocked();

    /// Posts the walk's next step, guarded by the current ticket and the bar being open.
    void postSearchTallyStep();

    /// Re-derives _searchToggles and the case affordance from @p options.
    void publishSearchToggles(vtbackend::SearchOptions options);

    /// Re-derives _searchFocusedRows under the lock.
    void refreshSearchFocusedRowsLocked();

    /// Emits searchFocusedRowsChanged where the rows differ from the ones last announced. Outside the lock.
    void announceSearchFocusedRows();

    /// Emits searchStateChanged, and searchFocusedRowsChanged where the rows changed. Outside the lock.
    void publishSearchState();

    /// Renders @p status as the label the bar shows, translated.
    ///
    /// Here rather than in SearchStatus.hpp because tr() needs a QObject: that header decides WHICH
    /// thing to say, which is the part with rules worth testing, and this turns it into words.
    [[nodiscard]] QString renderSearchSummary(SearchStatus const& status) const;

    /// The case toggle's tooltip for @p mode, translated. @see describeSearchCase for the glyph.
    [[nodiscard]] QString renderSearchCaseTooltip(vtbackend::SearchCaseSensitivity mode) const;

    /// Arms the debounced tally. @see setSearchPattern for why counting is not done inline.
    void scheduleSearchTally();

    /// Restarts the search from @p edge, which is how the find bar wraps. @see searchNext.
    void wrapSearchTo(SearchWrapEdge edge);

    /// One step of the find bar's navigation, wrapping at @p edge when it cannot go further.
    void stepSearch(SearchWrapEdge edge);

    /// Find Next (@p edge Top) or Find Previous (Bottom): steps and wraps as the bar does, or, with no
    /// pattern, asks for the find bar.
    void focusOrOpenSearch(SearchWrapEdge edge);

    /// One step towards @p edge's direction, without wrapping: what vi's `n` and `N` do.
    /// @return Whether a match was stepped to; a bool, as the action handlers it backs return one.
    [[nodiscard]] bool focusAdjacentSearchMatch(SearchWrapEdge edge);

  public:
    // }}}

    /// The strip beside the first visible row of the block under the pointer, in the display's item-local
    /// logical coordinates; empty while none is (@see blockActionsAnchor above). Under the glyph column of
    /// the Terminal row it is the one cell at the block column's head.
    [[nodiscard]] QRectF blockActionsAnchor() const noexcept { return _blockActionsAnchor; }

    /// The hovered command's status glyph, or empty when status marks are disabled.
    [[nodiscard]] QString blockActionsStatusGlyph() const { return _blockActionsStatusGlyph; }

    /// @return The id of the block under the pointer; 0 while none is. GUI thread.
    [[nodiscard]] qulonglong hoveredCommandBlock() const noexcept
    {
        return _hoveredBlock ? static_cast<qulonglong>(_hoveredBlock->value) : 0;
    }

    /// Opens the menu of the block under the pointer, below its ⋯ button: what the button does.
    /// Nothing without a block under the pointer.
    Q_INVOKABLE void openBlockActions();

    /// The block the keyboard focuses, mirrored on the GUI thread from the terminal's
    /// commandBlockFocusChanged() (@see focusedCommandBlock above). GUI thread.
    /// @return Its id; 0 while none is focused.
    [[nodiscard]] qulonglong focusedCommandBlock() const noexcept
    {
        return _focusedBlock ? static_cast<qulonglong>(_focusedBlock->value) : 0;
    }

    /// Where this pane's sticky header lives (window::stickyHeaderHostFor): domain state the pane's card
    /// decides from its header policy, handed to the terminal as its presentation and kept across a
    /// configuration reload. Grid until a card says otherwise, which is the in-grid band of before. GUI
    /// thread.
    /// @param host The pane header, the title band, or the grid.
    void setStickyHeaderHost(window::StickyHeaderHost host);

    /// setStickyHeaderHost() for QML, which passes the host as its underlying value (the QML-facing carve-out
    /// of enum class over int). A value outside window::StickyHeaderHost is ignored.
    /// @param host A window::StickyHeaderHost as an int.
    Q_INVOKABLE void setStickyHeaderHost(int host);

    /// @return Where this pane's sticky header lives.
    [[nodiscard]] window::StickyHeaderHost stickyHeaderHost() const noexcept { return _stickyHeaderHost; }

    /// The sticky header as the chrome shows it; empty under window::StickyHeaderHost::Grid or with no
    /// header. @see the stickyHeader Q_PROPERTY for its keys. GUI thread.
    [[nodiscard]] QVariantMap stickyHeader() const;

    /// Scrolls the block the chrome's sticky header names to the top, as a press on the in-grid band does
    /// (vtbackend::Terminal::scrollToCommandBlockHead). Nothing without a header in the chrome.
    Q_INVOKABLE void jumpToStickyHeader();

    /// Withdraws the hyperlink tooltip, whatever the pointer is over.
    ///
    /// Called when the pointer leaves the terminal or the grid, and when the viewport scrolls: the
    /// hovered-link state tracks mouse MOVEMENT, so scrolling moves the link out from under a stationary
    /// pointer without anything noticing. Hiding is the honest answer to that; continuing to show a tooltip
    /// for a link no longer under the pointer is worse than showing none. GUI thread only.
    void clearHyperlinkHover();

  private:
    /// Announces @p message, unless the user switched announcements off.
    void announce(
        QString const& message,
        QAccessible::AnnouncementPoliteness politeness = QAccessible::AnnouncementPoliteness::Polite);

  public:
    /// The pointer left the terminal entirely.
    ///
    /// Withdraws the hyperlink tooltip and puts the mouse cursor back to its default shape. The shape
    /// is reset here rather than left alone because it is only ever changed on a cell CHANGE, so a
    /// pointer that leaves while over a link would otherwise keep the pointing hand it was given.
    void onPointerLeft();

    /// Replaces the announcer this session speaks through.
    ///
    /// Injected rather than constructed here, so the DECISIONS below (what is worth announcing) are
    /// assertable against a recording implementation with no accessibility bridge in sight.
    void setAnnouncer(std::unique_ptr<platform::Announcer> announcer) { _announcer = std::move(announcer); }

  private:
    /// Feeds the hovered-link tracker and publishes any change to QML.
    ///
    /// @param link The link under the pointer; std::monostate over none.
    void updateHyperlinkHover(HoveredLink const& link);

    /// What the pill says for the detected link under the pointer (linkPillText()). The caller holds the
    /// terminal lock.
    /// @return The text; empty over no detected link. Valid until the next call.
    [[nodiscard]] std::string const& hoveredDetectedLinkText();

    /// Re-decides whether the link pill shows and what its hint says, from the link under the pointer, the
    /// held modifiers and whether an application takes the mouse; emits linkTargetChanged on a change. GUI
    /// thread; takes the terminal lock.
    /// @param text The link target's text (linkPillText()); empty over none.
    void refreshLinkTarget(QString text);

    /// Arranges for overlayClearanceChanged on the GUI thread within a frame. Callable from the parser
    /// thread, the lock held or not: it only posts, at most one post in flight.
    void requestOverlayClearanceRefresh();

    /// Re-decides the link pill (refreshLinkTarget()), then bumps overlayClearanceRevision and emits
    /// overlayClearanceChanged: the frame timer's half of requestOverlayClearanceRefresh(). GUI thread.
    void publishOverlayClearance();

    /// Arms the once-a-second redraw while the terminal shows a running block's time, and stops it once it
    /// does not. GUI thread.
    void updateRunningStatusRefresh();

    /// Whether a running block's time should be redrawn once a second now: the terminal shows one, on a
    /// display whose window is exposed. GUI thread.
    [[nodiscard]] bool wantsRunningStatusRedraw() const;

    /// The fewest columns a click on a fold chip spans, for the display's cell: @c size.foldChipHit of the
    /// session's chrome row in cells (R-k). One without a display. GUI thread.
    [[nodiscard]] vtbackend::ColumnCount foldChipHitColumns() const;

  public:
    QString getBellSource() const
    {
        return QString::fromStdString(platform::bellSourceOf(_profile.bell.value().sound));
    }

    int getFontSize() const noexcept { return static_cast<int>(_profile.fonts.value().size.pt); }
    float getOpacity() const noexcept
    {
        return static_cast<float>(_profile.background.value().opacity) / std::numeric_limits<uint8_t>::max();
    }
    /// Blend amount (0.0 = off .. 1.0) applied by TerminalPane.qml while this pane is unfocused
    /// (dim_unfocused profile option).
    float getDimUnfocused() const noexcept { return static_cast<float>(_profile.dimUnfocused.value()); }
    QString pathToBackground() const
    {
        // backgroundImage is a shared_ptr that is null whenever no background image is configured (the
        // common case), so it must be checked before dereferencing ->location — otherwise this is a null
        // member access (undefined behavior, caught by UBSan) even though it happens not to crash in
        // practice.
        auto const& backgroundImage = _terminal.colorPalette().backgroundImage;
        if (!backgroundImage)
            return {};

        if (auto const* p = std::get_if<std::filesystem::path>(&backgroundImage->location))
            return QString("file:") + QString(p->string().c_str());

        return {};
    }
    QColor getBackgroundColor() const noexcept
    {
        auto alpha = static_cast<uint8_t>(_profile.background.value().opacity);
        return platform::toQColor(_terminal.effectiveDefaultBackground(), alpha);
    }
    float getOpacityBackground() const noexcept
    {
        if (_terminal.colorPalette().backgroundImage)
        {
            return _terminal.colorPalette().backgroundImage->opacity;
        }
        return 0.0;
    }
    bool getIsImageBackground() const noexcept
    {
        return static_cast<bool>(_terminal.colorPalette().backgroundImage);
    }

    bool getIsBlurBackground() const noexcept
    {
        if (getIsImageBackground())
        {
            return _terminal.colorPalette().backgroundImage->blur;
        }
        return false;
    }

    /// What the size indicator says, as the last request let through set it. GUI thread.
    [[nodiscard]] QString sizeIndicatorText() const { return _sizeIndicatorText; }

    /// Raises the size indicator for @p event, unless the session has no display to draw it (then no burst
    /// opens), is in its first second, or the profile turned it off (@see sizeIndicatorGate). A font zoom's
    /// text survives the page resize it causes while its burst lasts (@see nextSizeIndicatorKind). Emits
    /// sizeIndicatorRequested. GUI thread, outside the terminal lock.
    /// @param event What changed: the page, or the font size.
    void requestSizeIndicator(SizeIndicatorKind event);

    /// Ends the size indicator's burst, once its pill has been still for its hold, and announces the settled
    /// size, Polite, when @p paneActive. Does nothing outside a burst, so a burst is announced once.
    /// @param paneActive Whether the pane is the active one: only it is announced. A `bool` because QML
    ///        calls this (the documented Q_INVOKABLE carve-out).
    Q_INVOKABLE void sizeIndicatorSettled(bool paneActive);

    bool getIsScrollbarRight() const noexcept
    {
        return profile().scrollbar.value().position == config::ScrollBarPosition::Right;
    }

    /// Whether the scrollbar is drawn, decided by resolveScrollbarVisibility() and computed on every read, so
    /// it is right whether or not the change was announced yet (@see refreshScrollbarVisibility). GUI thread.
    bool getIsScrollbarVisible() const noexcept
    {
        return resolveScrollbarVisibility(scrollbarVisibilityInputs()) == ScrollbarVisibility::Shown;
    }

    /// Accumulates a wheel event towards whole-cell scroll steps.
    ///
    /// The horizontal component is dropped unless @ref HorizontalWheelGesture judges it intentional, so
    /// the sideways drift of a long vertical trackpad scroll never becomes a WheelLeft/WheelRight press
    /// in the first place — neither for the tab-switch fallback binding nor for an application that
    /// asked for mouse reporting.
    ///
    /// @param pixelDelta       Pixel-precise delta (trackpads), or {0,0}.
    /// @param angleDelta       Angle delta (wheels), or {0,0}.
    /// @param phase            The gesture phase the windowing system reported.
    /// @param platformInverted Whether the platform already flipped the delta (natural scrolling).
    void addToAccumulatedScroll(crispy::Point pixelDelta,
                                crispy::Point angleDelta,
                                vtbackend::ScrollPhase phase,
                                bool platformInverted) noexcept;

    /// Tells the horizontal-wheel gesture where a gesture begins and ends.
    ///
    /// Called for EVERY wheel event, before any of the paths that may consume one. @see
    /// HorizontalWheelGesture::notePhase for why a gesture boundary must not be missed.
    void noteScrollPhase(vtbackend::ScrollPhase phase) noexcept { _horizontalWheelGesture.notePhase(phase); }
    std::tuple<vtbackend::LineOffset, vtbackend::ColumnOffset> consumeScroll() noexcept;

    QString title() const;
    void setTitle(QString const& value) { terminal().setWindowTitle(value.toStdString()); }

    /// The main page's lines, read without the terminal lock. @see vtbackend::Terminal::mainPageSize()
    int pageLineCount() const noexcept { return unbox(_terminal.mainPageSize().lines); }

    /// The main page's columns, read without the terminal lock. @see vtbackend::Terminal::mainPageSize()
    int pageColumnsCount() const noexcept { return unbox(_terminal.mainPageSize().columns); }

    /// How far the scrollbar can scroll up, in rows the user can actually reach.
    ///
    /// The scrollable count rather than the raw history depth: collapsed folds take their output out
    /// of the scrollable range, and a scrollbar sized by the raw history would offer a stretch of
    /// travel at the top that scrolls nowhere.
    ///
    /// Reported from what announceScrollableLineCount() last published, and emphatically NOT computed
    /// here -- see there for why this property may neither compute the count nor take the lock that
    /// would make computing it safe. It is therefore also exactly what the NOTIFY signal carried.
    int historyLineCount() const noexcept { return _lastHistoryLineCount; }

    int scrollOffset() const noexcept { return unbox(terminal().viewport().scrollOffset()); }

    /// Scrolls the view to @p value rows above the bottom: the QML scrollbar's write. Under the terminal
    /// lock, as the parser thread moves the view under it too, and through runUnderStateLock(), which runs it
    /// at once where this thread holds the lock already: while hovered, the bar writes back at once the
    /// offset a scroll announces, and a Vi motion or a scroll action announces it under the lock.
    /// @param value The offset, in rows above the bottom.
    void setScrollOffset(int value)
    {
        _terminal.runUnderStateLock([&] {
            _terminal.resetSmoothScroll();
            _terminal.viewport().scrollTo(vtbackend::ScrollOffset::cast_from(value));
        });
    }

    void onScrollOffsetChanged(vtbackend::ScrollOffset value) override;

    /// The ticks the scrollbar draws. @see the scrollbarMarks Q_PROPERTY for the shape of each entry.
    [[nodiscard]] QVariantList scrollbarMarks() const { return _scrollbarMarks; }

    /// One colour per ScrollbarMarkKind, in enumerator order, resolved from the session's colour scheme.
    [[nodiscard]] QVariantList scrollbarMarkColors() const { return _scrollbarMarkColors; }

    /// Tells the session how tall the scrollbar's track is, in logical pixels.
    ///
    /// A setter, deliberately: the track's height is externally-driven geometry -- the QML layout decides
    /// it, and every window resize moves it.
    /// @param pixels The track's height; zero or less means there is no track to mark.
    Q_INVOKABLE void setScrollbarMarkTrackPixels(int pixels);

    /// Scrolls so a tick's target line is the viewport's top row, opening a collapsed fold on the way.
    ///
    /// Does nothing when the target no longer names a row -- evicted, or renamed by a reflow since the ticks
    /// were published; the refresh that change scheduled replaces the tick anyway.
    /// @param targetLine A tick's targetLine.
    Q_INVOKABLE void scrollToScrollbarMark(qint64 targetLine);
    /// Types dropped URLs at this pane's prompt, as one paste. Local files become their paths, escaped for
    /// the shell the pane runs; any other URL is its encoded form, quoted the same way, so a link a web page
    /// chose never reaches the shell as an expansion. A name that cannot be typed safely (a control
    /// character, or what the shell has no way to quote) refuses the WHOLE drop and the window says so. A
    /// pane whose session has ended takes nothing. Goes through the paste path of a clipboard paste:
    /// bracketed when the application asked for it, and with its size limits.
    /// @param urls What was dropped.
    Q_INVOKABLE void insertDroppedUrls(QList<QUrl> const& urls);
    /// Types dropped text at this pane's prompt, as one paste (see insertDroppedUrls()).
    /// @param text What was dropped.
    Q_INVOKABLE void insertDroppedText(QString const& text);

    /// The last rows with text of the page on display, oldest first: what the pane's drag card shows of its
    /// content. Leading and trailing blanks of a row are dropped; blank rows are skipped. GUI thread.
    /// @param maxRows How many rows at most.
    /// @return The rows, at most @p maxRows of them; empty while the page is blank.
    [[nodiscard]] Q_INVOKABLE QStringList visibleTextTail(int maxRows) const;

    /// Publishes the scrollbar's travel (announceScrollableLineCount()), and rebuilds the ticks if anything
    /// they depend on moved, and announces them.
    ///
    /// GUI thread only, since it takes the terminal lock. Production reaches it from the frame timer that
    /// requestScrollbarMarksRefresh() arms, so it runs at most once per frame however fast output arrives;
    /// public so a test can run it without an event loop, as refreshSearchStatus() is.
    void refreshScrollbarMarks();
    // }}}

    // {{{ QAbstractItemModel overrides
    QModelIndex index(int row, int column, QModelIndex const& parent = QModelIndex()) const override;
    QModelIndex parent(QModelIndex const& child) const override;
    int rowCount(QModelIndex const& parent = QModelIndex()) const override;
    int columnCount(QModelIndex const& parent = QModelIndex()) const override;
    QVariant data(QModelIndex const& index, int role = Qt::DisplayRole) const override;
    bool setData(QModelIndex const& index, QVariant const& value, int role = Qt::EditRole) override;
    // }}}

    /**
     * Constructs a single terminal session.
     *
     * @param manager the owning session manager (may be null for a standalone/headless session).
     * @param pty a PTY object (can be process, networked, mockup, ...).
     * @param app the owning application, providing the shared config and defaults.
     * @param profileName the profile to run this session under. Empty (the default) selects the
     *        application's default profile (@c app.profileName()). Naming a profile explicitly is a
     *        composition-time choice — a session's profile is intrinsic to it — used to spawn a
     *        session under a profile other than the application default (and by tests to exercise
     *        config-driven behaviour). The name must resolve in @c app.config(); an unknown name
     *        falls back to the application default.
     * @param initialPageSize the terminal's initial total page size. Empty (the default) uses the
     *        profile's configured @c terminalSize; a new tab/split passes the live window's running
     *        page size here so the terminal grid — not just the child PTY — is born at the current
     *        window size instead of the profile default (see
     *        TerminalSessionManager::createSessionInBackground).
     * @param launchedCommand the command override this session's PTY was actually launched with, if
     *        any. Empty (the default) means the session launched the profile's configured shell.
     *        Recorded verbatim for later introspection (e.g. by layout tooling); does not affect the
     *        PTY itself, which is already spawned by the caller.
     * @param notifier how desktop notifications are raised. Null (the default) means the notifier
     *        this platform offers, per platform::makeDesktopNotifier(), with the hosting window's
     *        tray where it offers none; a test passes a recording one to assert what was raised and
     *        to drive close/activation events back.
     * @param role what the session's program is to the user (@see SessionRole). The default is a shell.
     * @param hosting where the session's program runs (@see SessionHosting).
     * @param keyboardPlatforms how the session builds the keyboard platform that decodes its key events,
     *        for its profile's policy -- and again whenever a profile change replaces that policy. Empty (the
     *        default) means the build host's, @c app.keyboardPlatformFactory(); a test passes another kind's
     *        to run that platform's key path on any machine.
     * @param mediaAccess what kitty graphics may read for the session (@see mediaAccessFor). None (the
     *        default) refuses every file medium; the manager grants local files to a local process only.
     */
    TerminalSession(TerminalSessionManager* manager,
                    std::unique_ptr<vtpty::Pty> pty,
                    ContourGuiApp& app,
                    std::string profileName = {},
                    std::optional<vtbackend::PageSize> initialPageSize = std::nullopt,
                    std::optional<vtpty::Process::ExecInfo> launchedCommand = std::nullopt,
                    std::unique_ptr<platform::Notifier> notifier = nullptr,
                    SessionRole role = SessionRole::Shell,
                    SessionHosting hosting = SessionHosting::Local,
                    input::KeyboardPlatformFactory keyboardPlatforms = {},
                    MediaAccess mediaAccess = MediaAccess::None);
    ~TerminalSession() override;

    int id() const noexcept { return _id; }

    /// What the session's program is to the user, as it was constructed.
    [[nodiscard]] SessionRole role() const noexcept { return _role; }

    /// The notifier this session raises desktop notifications through, as chosen at construction:
    /// the one it was handed, or else the platform's own.
    [[nodiscard]] platform::Notifier const& notifier() const noexcept { return *_desktopNotifier; }

    /// The command override this session was created with, if any (nullopt when it launched the
    /// profile's configured shell instead of an explicit command).
    [[nodiscard]] std::optional<vtpty::Process::ExecInfo> const& launchedCommand() const noexcept
    {
        return _launchedCommand;
    }

    /// The name of the profile this session was resolved against. Always a concrete profile: when
    /// the session was created without an explicit profile, this is the application default.
    [[nodiscard]] std::string const& profileName() const noexcept { return _profileName; }

    /// The profile name this session was EXPLICITLY created under, if any (nullopt when it runs
    /// the application's default profile). This is what SaveLayout persists: a saved pane must
    /// keep following the user's default profile unless it genuinely overrode it, so the implicit
    /// default must never be captured as if it were a per-pane choice.
    [[nodiscard]] std::optional<std::string> const& profileOverride() const noexcept
    {
        return _profileOverride;
    }

    /// The id by which the vtworkspace layout model refers to this session. Set when the manager mirrors
    /// the session into the model. Identifies the leaf pane that hosts this session.
    ///
    /// Read from any thread: the parser thread and a remote session's reactor thread key the refreshes they
    /// post to the GUI thread by it, while the GUI thread sets it.
    [[nodiscard]] vtworkspace::SessionId modelSessionId() const noexcept
    {
        return vtworkspace::SessionId { _modelSessionId.load(std::memory_order_acquire) };
    }
    void setModelSessionId(vtworkspace::SessionId id) noexcept
    {
        _modelSessionId.store(id.value, std::memory_order_release);
    }

    std::optional<std::string> name() const
    {
        // Resolve under the terminal's _stateMutex: this runs on the GUI thread (via
        // TerminalSessionManager::updateStatusLine(), reached from a posted refreshGuiTabInfoForStatusLine
        // or on tab activation) while the parser thread writes the title strings under that mutex.
        // Reading them across separate unlocked accessor calls would race the writer.
        return terminal().resolvedProgramTabTitle();
    }

    /// The raw OS-window title, for the GUI tab-label {WindowTitle} placeholder.
    ///
    /// Distinct from name(): name() goes through resolvedProgramTabTitle(), which honors TabsNamingMode and
    /// returns nullopt unless Title mode is active (the status-line {Tabs} semantics). The GUI tab
    /// label wants the raw title regardless of mode, read thread-safely.
    /// @return The raw window title (empty if none has been set).
    [[nodiscard]] std::string resolvedWindowTitle() const { return terminal().resolvedWindowTitle(); }

    /// @return The cursor's line on the cursor's page, counted from its top, read under the terminal lock:
    ///         what keeps a toast at the content's top off the prompt row. GUI thread.
    [[nodiscard]] int cursorLine() const;

    /// Starts the PTY device and, if it came up, the VT background threads.
    ///
    /// Total: a device that cannot be started is REPORTED into this session's screen, never
    /// propagated. Callers reach start() from inside Qt event handlers (see
    /// TerminalDisplay::setSession), where an escaping exception would abandon a
    /// half-constructed display — the crash of issue #1711.
    void start();

    /// Initiates termination of this session, regardless of the underlying terminal state.
    /// Works whether or not a display is attached: with a display the teardown is routed through
    /// closeDisplay(); without one the PTY device is closed directly so the same
    /// onClosed() -> sessionClosed -> TerminalSessionManager::removeSession path still runs (so a
    /// background tab/split-pane session does not leak when closed).
    void terminate();

    /// Records that this session's transport (the daemon connection) died, before the ptys it
    /// fed are closed.
    ///
    /// A daemon-hosted pane's device is a socket-backed pty, so a lost connection arrives at
    /// onClosed() looking exactly like a shell exiting. Only the caller tearing the connection
    /// down knows the difference, and it must say so BEFORE closing the device — that close is
    /// what wakes the exit watcher. Runtime state, not construction-time configuration: a
    /// session is born connected and may lose that at any point.
    void noteTransportLost() noexcept { _transportLost = true; }

    /// Tells a pane that mirrors a remote session where the connection to its host stands, so it can show
    /// that it is reconnecting rather than a grid that merely stopped. Runtime state, not configuration: the
    /// connection comes and goes while the session lives. A local session has no such connection and
    /// ignores it.
    /// @param state Where the connection stands now.
    void setHostConnection(vthost::client::ConnectionState state);

    /// Tells a pane that mirrors a remote session which daemon-scoped extension draws it, as the daemon's
    /// layout says. Runtime state, not configuration: the daemon says so with each layout it pushes. A local
    /// session is never served and ignores it. GUI thread.
    /// @param mark Who draws the pane; nullopt for a pane whose terminal runs a program.
    void setServedMark(std::optional<window::ServedMark> mark);

    /// @return Who draws the pane, as the daemon last said; nullopt for a program's pane. GUI thread.
    [[nodiscard]] std::optional<window::ServedMark> const& servedMark() const noexcept { return _servedMark; }

    /// @return The pane header's served strip, translated (window::servedStripText); empty for a program's
    ///         pane.
    [[nodiscard]] QString servedStrip() const
    {
        return window::servedStripText(window::servedChromeOf(_servedMark));
    }

    /// How the session ended, while its pane waits for Restart or Close, as an EndReason's value for QML;
    /// 0 (None) while it runs. GUI thread only (see _end).
    [[nodiscard]] int getSessionEnd() const noexcept { return static_cast<int>(_end); }

    /// How the session ended; EndReason::None while it runs. GUI thread only (see _end).
    [[nodiscard]] EndReason endReason() const noexcept { return _end; }

    // {{{ Panes
    /// @return The working directory the pane header shows, as refreshDisplayWorkingDirectory() last
    ///         computed it. GUI thread.
    [[nodiscard]] QString const& getDisplayWorkingDirectory() const noexcept
    {
        return _shownWorkingDirectory;
    }

    /// Recomputes the header's working directory (shownWorkingDirectory() against the manager's home) and
    /// notifies displayWorkingDirectoryChanged() when it differs. GUI thread; takes the terminal lock.
    void refreshDisplayWorkingDirectory();

    /// The working directory to show, abbreviated as a shell prompt writes it, but only for a directory on
    /// this machine: this machine's home says nothing about another machine's paths. Made safe to show.
    /// Takes the terminal lock.
    /// @param home The user's home directory; empty abbreviates nothing.
    /// @return The directory; empty when none can be determined.
    [[nodiscard]] std::string shownWorkingDirectory(std::string_view home) const;

    /// @return This pane's program status, a window::TabBadgeKind's value. GUI thread.
    [[nodiscard]] int getProgramStatus() const noexcept { return static_cast<int>(_paneProgramStatus); }

    /// @return What this pane's program status says (its record's title, message or app). GUI thread.
    [[nodiscard]] QString const& getProgramStatusText() const noexcept { return _paneProgramStatusText; }

    /// Sets this pane's program status, decided by the manager (window::paneStatusBadgeOf), and notifies
    /// paneProgramStatusChanged() when either part differs. Domain state, not configuration. GUI thread.
    /// @param kind The badge this pane's own records earn.
    /// @param text What it says.
    void setPaneProgramStatus(window::TabBadgeKind kind, QString text);

    /// @return The program in front of the shell, as pollForegroundProcess() last read it; empty before it
    ///         read one, and always for a remote-hosted pane. GUI thread.
    [[nodiscard]] QString getForegroundProcessName() const
    {
        return QString::fromStdString(_polledForegroundProcessName);
    }

    /// Adds @p who to those following the program in front. The first follower makes the one-second poll
    /// and polls at once, so a header never waits a second for its name. A remote-hosted pane follows
    /// nothing: its program runs on the host, which this machine's device knows nothing of. Nor does an
    /// ended pane's header, whose footer stands where the program ran. GUI thread.
    /// @param who The follower.
    void startFollowingForegroundProcess(ProcessNameFollower who);

    /// Removes @p who from those following the program in front; the poll stops with the last. GUI thread.
    /// @param who The follower.
    void stopFollowingForegroundProcess(ProcessNameFollower who);

    /// Reads the program in front of the shell from the device. On a change it remembers it, notifies
    /// foregroundProcessNameChanged() and, while an extension follows, tells the terminal. The poll's tick,
    /// public for the tests to tick it. GUI thread.
    void pollForegroundProcess();

    /// @return The program the extensions were last told is in front (once per name, only while one
    ///         follows); empty before any was told, and always in a build without extensions. GUI thread.
    [[nodiscard]] std::string_view foregroundProcessToldToExtensions() const noexcept;
    // }}}

    /// @return The ended pane's footer text; empty while the session runs.
    [[nodiscard]] QString getEndMessage() const;

    /// The primary button an ended pane offers: its end allows one and this session's hosting can do it.
    /// @return The row's action; None while the session runs.
    [[nodiscard]] FooterAction endAction() const noexcept;

    /// The page size a restart starts its session at: the pane's size once the ended pane's footer hides,
    /// which is the page now with the rows the footer took given back. GUI thread.
    /// @return The current page size, its lines grown by the footer's rows.
    [[nodiscard]] vtbackend::PageSize restartPageSize() const;

    /// Starts this ended session again in the same pane (the footer's Restart, or Return), through the
    /// manager. A no-op unless endAction() is Restart and a manager hosts the session.
    Q_INVOKABLE void restart();

    /// @return The stage of the shell-integration card as a window::CardStage; Hidden (zero) without an
    /// offer.
    [[nodiscard]] int shellIntegrationCard() const noexcept { return std::to_underlying(_shellCard.stage); }

    /// @return The card's title in its current stage; empty while hidden.
    [[nodiscard]] QString shellIntegrationTitle() const;

    /// @return The card's body: the offer's sentence, or on Confirm the exact line to be added.
    [[nodiscard]] QString shellIntegrationBody() const;

    /// @return The label of the card's accent button.
    [[nodiscard]] QString shellIntegrationPrimary() const;

    /// @return The label of the card's other button.
    [[nodiscard]] QString shellIntegrationSecondary() const;

    /// @return The profile's regular font family, in which the card sets the line on Confirm. Notified
    /// with the card, which reads it whenever it changes stage.
    [[nodiscard]] QString fontFamily() const;

    /// @return Why the last install failed, shown under the line on Confirm; empty otherwise.
    [[nodiscard]] QString shellIntegrationError() const { return QString::fromStdString(_shellCard.error); }

    /// @return What else Add Line changes, shown under the line on Confirm: window::policyNoteFor() with the
    /// shell's display name; empty on any other stage and where nothing else changes.
    [[nodiscard]] QString shellIntegrationNote() const;

    /// The card's accent button: on Offer it shows the line (Confirm); on Confirm it adds the line to the
    /// shell's startup file through the manager, which hides the card on success and keeps it, with the
    /// reason, on failure. GUI thread.
    Q_INVOKABLE void acceptShellIntegrationCard();

    /// The card's other button: on Offer it remembers "Not Now" for this shell and hides the card; on
    /// Confirm it hides the card for this run, remembering nothing. GUI thread.
    Q_INVOKABLE void declineShellIntegrationCard();

    /// Shows the card on its Offer stage. Called by the manager once it decided to offer; a no-op once the
    /// session has ended, as the footer owns the pane's bottom then. GUI thread.
    /// @param shell The shell the card names.
    /// @param rcFile The startup file the line would go into.
    /// @param line The line that would be added.
    /// @param scripts Whether the shell's execution policy lets the file run; the Confirm stage says what Add
    ///        Line changes besides the file where it does not (shellIntegrationNote()).
    void showShellIntegrationCard(config::ShellKind shell,
                                  std::filesystem::path const& rcFile,
                                  std::string line,
                                  config::ProfileScripts scripts);

    /// Closes this ended pane (the footer's Close): prunes it from the model, then lets the display go. A
    /// no-op while the session runs; idempotent once it has ended.
    Q_INVOKABLE void dismiss();

    /// Which footer the pane shows. GUI thread only (see _end).
    /// @return window::paneFooterOf over the end and the interruption.
    [[nodiscard]] window::PaneFooterKind paneFooter() const noexcept;

    /// @return paneFooter() as its enumerator value, for QML.
    [[nodiscard]] int getPaneFooter() const noexcept { return static_cast<int>(paneFooter()); }

    /// @return What the footer says: the end's message while ended, the interruption's while it stands;
    ///         empty with no footer. The command line is shown through its display form.
    [[nodiscard]] QString getFooterMessage() const;

    /// The primary button the footer offers now.
    /// @return None while no footer shows, and for an interruption until the shell has shown a prompt.
    [[nodiscard]] FooterAction footerAction() const noexcept;

    /// @return The primary button's word, glyph-free; empty while footerAction() is None.
    [[nodiscard]] QString getFooterActionLabel() const;

    /// @return The dismissing button's word, without its chord: "Close" for an ended pane, "Dismiss" over a
    ///         live shell.
    [[nodiscard]] QString getFooterDismissLabel() const;

    /// @return 1 where Return answers the footer (an ended pane), 0 where it reaches the shell.
    [[nodiscard]] int getFooterTakesReturn() const noexcept;

    /// Runs the footer's primary button: Restart restarts the pane, Run Again asks whether to type the
    /// command a restart stopped. Nothing while footerAction() is None.
    Q_INVOKABLE void runFooterAction();

    /// The footer's dismissing button: Close closes the ended pane, Dismiss takes the interruption's footer
    /// away in this client alone.
    Q_INVOKABLE void dismissFooter();

    /// Tells an ended session that a Reconnect did not bring the daemon back: its footer then says "Could not
    /// reconnect: {reason}." -- or its own words again, for an empty @p reason. GUI thread.
    /// @param reason Why it failed, as the connection says; empty for none.
    void noteReconnectFailure(std::string reason);

    /// Tells the session what a restart stopped in its shell, or that it stands no more: the command line a
    /// daemon's snapshot recorded, empty or nullopt for none. Posted to the GUI thread by whoever mirrors
    /// the daemon's session (NativeController, from the reactor); this is the thread's seam, so the
    /// interruption stays GUI-only state like _end.
    /// @param commandLine The stopped command line, untrusted; nullopt or empty for none.
    void noteInterruption(std::optional<vtbackend::CommandLineText> commandLine);

    /// Asks whether to type @p commandLine at the shell's prompt and run it, through the same dialog as
    /// RerunCommand: it shows the line, defaults to Deny, and types nothing before the answer. Not asked
    /// when the line cannot be typed as it is or the shell is not at a prompt.
    /// @param commandLine What to run; untrusted, as the shell or a snapshot reported it.
    /// @return Whether the question was asked.
    [[nodiscard]] RerunAsk requestRerun(vtbackend::CommandLineText commandLine);

    /// Whether this pane's connection to its host is being sought, folded as the window's host chip folds
    /// it (window::hostChipStateOf), so the pane's pill and the chip never disagree.
    /// @return Whether the chip would say Reconnecting.
    [[nodiscard]] bool isReconnecting() const noexcept
    {
        return window::isSeekingConnection(window::hostChipStateOf(_hostConnection));
    }

    /// What this pane shows over and around its terminal. GUI thread only (see _end).
    /// @return window::paneStateOf(_end, _hostConnection).
    [[nodiscard]] window::PaneState paneState() const noexcept
    {
        return window::paneStateOf(_end, _hostConnection);
    }

    /// @return paneState() as its enumerator value, for QML.
    [[nodiscard]] int getPaneState() const noexcept { return static_cast<int>(paneState()); }

    /// What the terminal did with typed text when last read (refreshInputEcho). GUI thread.
    /// @return The last read; Unknown before the first, after the session ended, or where the device
    ///         cannot tell.
    [[nodiscard]] vtpty::InputEcho inputEcho() const noexcept { return _inputEcho; }

    /// Whether the pane shows the lock, from the configured `secure_input` and inputEcho(). GUI thread.
    /// @return A window::SecureIndicator's value: LockedSecured only for the focused pane while the OS's
    ///         secure input is on (window::secureIndicatorUnder).
    [[nodiscard]] int secureIndicator() const noexcept;

    /// Notes that output reached the pane or a key went in, and starts the echo poll if it is not running:
    /// a local program may turn echo off after its prompt, or on again without printing, and the poll is
    /// what tells the lock then. Does nothing for a mirrored pane or under `secure_input: off`. GUI thread.
    void noteInputActivity();

    /// Re-reads what the terminal does with typed text from the device. On a change, announces the lock
    /// (secureIndicatorChanged) and tells the manager, which re-decides the OS's secure input. GUI thread
    /// only, and never under the terminal lock: the device's read takes its own. Called when output was
    /// noticed, after input reached the PTY, on focus-in, and at the session's end.
    void refreshInputEcho();

    /// One tick of the echo poll: re-reads the echo when this is the focused pane, and stops the poll once
    /// window::InputEchoPollWindow has passed since the last activity. GUI thread; public so a test can tick
    /// it on the injected clock.
    void pollInputEcho();

    /// @return Whether the echo poll's timer is running; it is not while the pane has been quiet.
    [[nodiscard]] bool inputEchoPollArmed() const noexcept { return _inputEchoPollTimer.isActive(); }

    /// The name of the program in front of this session's shell, which a tab with an empty label shows, asked
    /// of the device now (vtpty::Pty::foregroundProcessName). GUI thread. One query of the process table per
    /// call, so a caller asking often caches it, or reads the polled getForegroundProcessName().
    /// @return The name; empty for a remote-hosted pane, a device with no process group, or when unknown.
    [[nodiscard]] std::string foregroundProcessName() const;

    /// @return The base name of the program the profile's shell spawns, as the spawn reads `shell:`; what
    /// names
    ///         a pane whose foreground process is not reported. Empty when the profile names none.
    [[nodiscard]] std::string shellProgramName() const;

    /// What is in front of this session's shell, which decides if closing it asks first: as the device says
    /// (vtpty::Pty::foregroundActivity()), and as a shell with integration reports its commands where the
    /// device cannot tell or sees the shell alone. GUI thread; one query of the process table. Takes the
    /// terminal lock unless the device names a program.
    /// @return Idle for an ended session, too: nothing is lost with it. Unknown where neither can tell.
    [[nodiscard]] window::PaneProgram paneProgram() const;
    /// @return What the current command block says runs, for a shell with integration; Unknown without one.
    ///         Takes the terminal lock.
    [[nodiscard]] window::PaneProgram programOfCurrentBlock() const;
    /// @return Whether the session's program runs in this process's own device, and so ends when its window
    ///         closes; one a daemon or a tmux server hosts lives on.
    [[nodiscard]] bool endsWithThisProcess() const noexcept { return _hosting == SessionHosting::Local; }

    /// What this session's tab hover card says of its commands (tabHoverLines()): the running command as
    /// the shell reported it, else the foreground program when it is not the shell, and the last one that
    /// finished with how it ended. GUI thread; takes the terminal lock briefly.
    /// @return The lines, none when nothing is known.
    [[nodiscard]] std::vector<std::string> tabHoverLines() const;

    config::Config const& config() const noexcept { return _config; }
    config::TerminalProfile const& profile() const noexcept { return _profile; }

    /// How this session's chrome row draws the gutter's block column: what its page fit reserves, its
    /// hit-test reads and its terminal draws. Fixed at construction from ContourGuiApp::chromeStyle(),
    /// which no reload changes, so the render thread's page fit may read it without a lock.
    /// @return The session's gutter chrome.
    [[nodiscard]] GutterChrome const& gutterChrome() const noexcept { return _gutterChrome; }

    /// Resolves @p button through the BUILT-IN fallback mouse mappings alone and runs what it binds.
    ///
    /// For input that arrives over the window chrome (the tab strip) rather than the grid: there is no
    /// cell under the pointer, so neither the terminal's mouse protocol nor the user's own
    /// `input_mapping:` entries — which may bind cell-relative actions like FollowHyperlink — can
    /// meaningfully apply. Going straight to the fallback table is what keeps the tab-switch binding and
    /// its config gate defined in exactly one place rather than restated for the strip.
    ///
    /// @param button The button to resolve, matched with no modifiers.
    /// @return true when an enabled fallback row matched and its actions ran.
    bool applyFallbackMouseBinding(vtbackend::MouseButton button);

    vtpty::Pty& pty() noexcept { return _terminal.device(); }
    vtbackend::Terminal& terminal() noexcept { return _terminal; }
    vtbackend::Terminal const& terminal() const noexcept { return _terminal; }

    /// The session's current working directory, for inheritance when spawning a new tab, window or
    /// split pane from this one. On non-Windows this reads the local Process's working directory (when
    /// the device is a local process); on Windows it queries the terminal's reported cwd under the
    /// terminal lock. Falls back to "." when no working directory can be determined (e.g. an SSH
    /// session on non-Windows). Centralizing this here keeps every spawn path — new tab, new window and
    /// split pane — using the same logic, including the Windows fallback.
    /// @return The working directory path, or "." if unavailable.
    [[nodiscard]] std::string workingDirectory() const;

    /// This machine's identity, for deciding whether a context describes it.
    ///
    /// Also the vtbackend::Terminal::Events hook the terminal reads at OSC 133;C, on the parser thread:
    /// both strings are fixed at construction, so answering there needs no lock.
    [[nodiscard]] vtbackend::LocalIdentity localIdentity() const noexcept override
    {
        return _localIdentity.view();
    }

    /// The working directory for @p purpose, resolved from the OSC 3008 ancestry and then OSC 7.
    ///
    /// One resolution consulted by every caller, so "where does a new tab start" and "what does the
    /// tab tooltip say" can never disagree about the ORDER even though they deliberately disagree
    /// about the FILTER: a path worth SHOWING need not be one a child could be spawned in. The
    /// terminal's (vtbackend::Terminal::resolveWorkingDirectory), so a pane mirroring a daemon on
    /// another machine holds every directory foreign.
    ///
    /// Takes the terminal lock. A caller that already holds it must use
    /// @ref resolveWorkingDirectoryLocked instead.
    [[nodiscard]] std::optional<vtbackend::ResolvedWorkingDirectory> resolveWorkingDirectory(
        vtbackend::CwdPurpose purpose) const;

    /// As @ref resolveWorkingDirectory, for a caller that ALREADY holds the terminal lock.
    ///
    /// Two named functions rather than a `locked` flag, per the project's own rule about boolean
    /// parameters -- and the distinction is load-bearing rather than stylistic: the terminal's mutex is
    /// NOT recursive, so taking it a second time deadlocks the GUI thread outright. contextMenuState()
    /// is exactly such a caller, its whole body being one locked snapshot.
    [[nodiscard]] std::optional<vtbackend::ResolvedWorkingDirectory> resolveWorkingDirectoryLocked(
        vtbackend::CwdPurpose purpose) const;

    /// The working directory to SHOW the user, as opposed to the one to spawn a child in.
    ///
    /// Prefers what the shell reported over OSC 7, which is the only source that tracks a `cd` inside a
    /// full-screen application and the only one that is right for a remote (SSH) session. Falls back to
    /// the local process's directory — the one the session was started in — when the shell has reported
    /// nothing yet.
    ///
    /// Distinct from workingDirectory() on purpose: that one answers "where should a new tab start",
    /// must name a directory that exists on THIS machine, and says "." when it cannot tell. Neither is
    /// something to put in front of a user.
    ///
    /// Made safe to show (vtbackend::SanitizePurpose::Display): a control or bidi override a directory name
    /// holds is replaced, not shown raw.
    ///
    /// @return The directory, or an empty string when none can be determined.
    [[nodiscard]] std::string displayWorkingDirectory() const;

    /// The directory the session's process started in, as a fallback when its shell reported none; raw.
    /// @return The directory, or an empty string where it cannot be asked (Windows, a non-process device).
    [[nodiscard]] std::string startedDirectory() const;

    /// The view this session renders through (@ref DisplaySurface), or nullptr while it has none —
    /// a background tab that was never shown, or a headless test.
    [[nodiscard]] DisplaySurface* display() noexcept { return _display; }
    [[nodiscard]] DisplaySurface const* display() const noexcept { return _display; }

    /// @return The shape the application last requested via `OSC 22`, or nullopt while it has
    ///         requested none. Survives a display hand-off; see _applicationPointerShape.
    [[nodiscard]] std::optional<input::MouseCursorShape> applicationPointerShape() const noexcept
    {
        return _applicationPointerShape.load();
    }

    void attachDisplay(DisplaySurface& display);
    void detachDisplay(DisplaySurface& display);

    /// Tells the terminal's status-line extensions the font the attached display now draws in: its point
    /// size and its cell size in device pixels. The display calls it wherever a font or pixel-density change
    /// is applied -- the reconfig recompute (TerminalDisplay::recomputeGeometryAfterFontReconfig) and the
    /// setup-time materialization (TerminalDisplay::createRenderer) -- and attachDisplay() once for the
    /// display's current font. Without a display, or without extensions, it returns after one lock-free
    /// test; extensions a reload installs later are told when they are (statusLineExtensionsReplaced).
    void updateStatusLineFontMetrics();

    TerminalSessionManager* getTerminalManager() const noexcept { return _manager; }

    /// The app-wide forced-font-DPI provider (see display/ContentScale.h), for injection into the
    /// display. Routed through the session so the display layer needs no ContourGuiApp dependency.
    /// @return The provider, or nullptr when no Qt application exists (tests).
    [[nodiscard]] display::ForcedFontDpiProvider* forcedFontDpiProvider() noexcept;

    /// What this session's platform means by a key event, for the display's key path: built for the
    /// profile's policy, and replaced -- not reconfigured -- when a profile change replaces that policy. GUI
    /// thread.
    /// @return The platform; never null.
    [[nodiscard]] input::KeyboardPlatform const& keyboardPlatform() const noexcept
    {
        return *_keyboardPlatform;
    }

    // The guarded roles' executors: each answers its role's pending request, remembers the answer for the
    // session unless @p memory is Once (see executeRole()), and settles the role's question if it is asked.
    // answerPermission() reaches them for the question shown; public for the tests that answer directly.

    /// Applies the font change a program asked for, if @p decision allows it.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    void applyPendingFontChange(contour::session::permission::PermissionDecision decision,
                                contour::session::permission::PermissionMemory memory);

    /// Sends the paste that waits for the user's verdict, if @p decision allows it -- unless it is a graver
    /// matter by now than the one approved (the program turned bracketed paste off): then it asks anew.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands, for pastes that ask for the same reason.
    void applyPendingPaste(contour::session::permission::PermissionDecision decision,
                           contour::session::permission::PermissionMemory memory);

    /// Answers every buffer capture outstanding: with the capture if @p decision allows it, else with the
    /// terminating chunk alone.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    void executePendingBufferCapture(contour::session::permission::PermissionDecision decision,
                                     contour::session::permission::PermissionMemory memory);

    /// Shows the host-writable status line a program asked for, if @p decision allows it.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    void executeShowHostWritableStatusLine(contour::session::permission::PermissionDecision decision,
                                           contour::session::permission::PermissionMemory memory);

    /// Runs the command RerunCommand asked about, if @p decision allows it: typed at the prompt and entered
    /// -- unless the prompt went away while the dialog was up, or the line can no longer be typed as it is.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    void applyPendingRerun(contour::session::permission::PermissionDecision decision,
                           contour::session::permission::PermissionMemory memory);

    /// Runs the program followHyperlink() asked about, if @p decision allows it.
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    void applyPendingLinkedProgram(contour::session::permission::PermissionDecision decision,
                                   contour::session::permission::PermissionMemory memory);

    /// Hands the switch a program asked for its answer (SwitchAsk::answered) -- with @p memory, which the
    /// asker keeps, not the session (GuardedRole::SwitchWindow is RememberedIn::Asker).
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer is to stand.
    void applyPendingSwitch(contour::session::permission::PermissionDecision decision,
                            contour::session::permission::PermissionMemory memory);

    /// Asks the user whether a program may switch the window this session is in (GuardedRole::SwitchWindow):
    /// the prompt names @p ask's target, and its answer goes to @p ask's answered. A switch asked while
    /// another waits takes its place, and the one replaced is answered Deny for this once. Unanswered when
    /// the session goes, it is answered so too. Always asks: what a switch remembers its asker knows, and
    /// asks only when nothing is remembered. GUI thread.
    /// @param ask What to ask about, and whom to tell.
    /// @return Names this question, for withdrawSwitchAsk().
    [[nodiscard]] uint64_t askToSwitchWindow(SwitchAsk ask);

    /// Takes the switch question @p asked down, unanswered, while it is the one waiting: the program asking
    /// stopped waiting for it. No-op once answered or replaced. GUI thread.
    /// @param asked What askToSwitchWindow() named it.
    void withdrawSwitchAsk(uint64_t asked);

    /// The answer the user asked to stand for the session for @p role, if any.
    /// @param role The guarded role.
    /// @return The remembered decision; nothing when every request still asks (or follows the configuration).
    [[nodiscard]] std::optional<PermissionDecision> rememberedDecision(GuardedRole role) const;

    /// The question this session asks now, for QML: empty while nothing is asked; else `id` (int, what
    /// answerPermission() is handed back; a new one for each question shown), `title` (QString),
    /// `lines` (a list of `{text, weight, style}` maps), `denyText`, `allowText`, `rememberText`,
    /// `rememberScope`, `initialMemory`, `defaultDecision`, `allowOnce`, and each line's `weight` and `style`
    /// -- every enum as its underlying int, which QML compares with Permission.* (a uint8_t-based enum inside
    /// a QVariant does not reach JavaScript as a number) -- and `allowHeld` (AllowHeldKey), true for
    /// RepresentedAllowHold after the question is re-presented and absent otherwise. Changes are notified by
    /// pendingPermissionChanged(). GUI thread.
    /// @return The question, as the dialog shows it.
    [[nodiscard]] QVariantMap pendingPermission() const { return _pendingPermission; }

    /// Answers the question shown: runs its role with @p decision and @p memory, and, when another waits, has
    /// it shown on the next turn of the event loop, once the dialog that answered this one has closed. An
    /// answer naming any other question -- a doubled click, or one that something else settled meanwhile --
    /// is ignored: nothing is granted or refused for a question the user did not see. So is an Allow while
    /// `allowHeld` is set (RepresentedAllowHold after a re-presentation); a Deny is taken.
    /// @param questionId The `id` of the pendingPermission() answered (an int: QML passes it back).
    /// @param decision Whether the user allowed it.
    /// @param memory How long the answer stands.
    Q_INVOKABLE void answerPermission(int questionId,
                                      contour::session::permission::PermissionDecision decision,
                                      contour::session::permission::PermissionMemory memory);

    /// @return The question shown now, if any.
    [[nodiscard]] std::optional<PermissionAsk> pendingPermissionAsk() const;
    Q_INVOKABLE void resizeTerminalToDisplaySize();

    // The extension members below are declared, and the class laid out, the same with and without
    // CONTOUR_EXTENSIONS: translation units that see no such definition (ContourTerminalDisplay's) include
    // this header too. Only a build with extensions defines and calls them.

    /// Asks the user whether an extension may run its declared commands. Callable from any thread -- it is
    /// what an extension's lane calls -- and never waits: the question is posted to the GUI thread, where
    /// it waits in the session's permission queue (pendingPermission) until it is the one to show.
    /// @param hostId Which installed extension asks.
    /// @param manifest What it declares.
    void requestExtensionPermission(std::string_view hostId, vtextension::Manifest const& manifest);

    /// Asks the user whether an extension a daemon runs for this pane may run its declared commands: through
    /// the prompt this pane's own extensions ask through, its answer recorded in @p answers -- which sends it
    /// to the daemon. GUI thread.
    /// @param request The question, as the daemon asked it.
    /// @param answers Where its answer goes; it must outlive the session.
    void askForHostedExtension(vtextension::ExtensionConsentRequest request,
                               vtextension::IGrantStore& answers);

    /// @return The pane's status-line extensions, empty while the profile declares none; null only in a build
    ///         without extensions.
    [[nodiscard]] vtextension::SessionExtensions const* statusLineExtensions() const noexcept;

    /// @return Whether any status-line extension runs in the pane; false in a build without extensions.
    [[nodiscard]] bool runsStatusLineExtensions() const noexcept;

    /// @return Whether the pane polls which program is in its foreground: while one of its status-line
    ///         extensions or its visible header follows it. GUI thread.
    [[nodiscard]] bool pollsForegroundProcess() const noexcept;

    /// @return Whether the pane redraws once a second for a running block's time on display. GUI thread.
    [[nodiscard]] bool refreshesRunningStatus() const noexcept { return _runningStatusTimer.isActive(); }

    /// The display's window became visible, or stopped being: re-decides whether a running block's time is
    /// redrawn, which only an exposed display wants. Called on every window-state change. GUI thread.
    void displayExposureChanged();

    void updateColorPreference(vtbackend::ColorPreference preference);

    /// Tells the host of an attached session which palette this client shows: a daemon's session is born
    /// under a fixed preference (vthost::HostedColorPreference) and the mirror takes its default colors from
    /// it. A host that re-seeds only on a change leaves a palette alone when it already is the preference's.
    /// Nothing for a local session or a tmux tab. GUI thread.
    void stateHostedColorPreference();

    /// Applies the OS motion preference to the running terminal: under Reduce Motion the cursor glide and
    /// the screen transition take no time, otherwise they take what the profile configures. The
    /// configuration itself is left as it is.
    /// @param motion The OS motion preference.
    void applyMotionPreference(config::MotionPreference motion);

    /// Records the system's scroller style, which a `scrollbar.mode: system` profile resolves against
    /// (@see config::resolveScrollBarMode), and announces the scrollbar's visibility if that moved it. Live
    /// reconfiguration, as applyMotionPreference() is: the user switches the style, or plugs in a mouse,
    /// while the session runs. GUI thread.
    /// @param system The system's scroller style, or nullopt where the platform publishes none.
    void applySystemScrollBars(std::optional<config::ScrollBarMode> system);

    // vtbackend::Events
    //
    void requestCaptureBuffer(vtbackend::LineCount lines, vtbackend::CaptureLineMode mode) override;
    void bell() override;
    void bufferChanged(vtbackend::ScreenType) override;
    void renderBufferUpdated() override;
    void extensionFramePublished() override;
    void screenUpdated() override;
    /// A kitty animation frame advanced: raised by Terminal::tick() on the render thread, with no lock held.
    /// Only asks for a redraw -- a frame is not output, and none of what screenUpdated() does for output
    /// (input echo, activity, scrollbar marks) applies.
    void kittyFrameAdvanced() override;
    /// Posts updateRunningStatusRefresh() to the session's thread: raised by the frame build, under the lock.
    void runningStatusChanged() override;
    /// Posts refreshStickyHeader() to the session's thread: raised by the frame build, under the lock.
    void chromeStickyHeaderChanged() override;
    /// Posts the focus to the session's thread, where focusedCommandBlock() reads it: raised under the
    /// lock, on the GUI or the parser thread.
    void commandBlockFocusChanged(std::optional<vtbackend::CommandBlockId> focused) override;
    void screenReplayed() override;
    void pageResized() override;

    /// New output brings a scrolled-back view down to it, except where the user parked the view on a search
    /// match: with the find bar open, or after stepping to one. Answered from atomics, as the terminal asks
    /// under its lock on the parser thread.
    [[nodiscard]] vtbackend::OutputFollowing outputFollowing() const noexcept override;

    vtbackend::FontDef getFontDef() override;
    void setFontDef(vtbackend::FontDef const& fontDef) override;
    void copyToClipboard(std::string_view data,
                         vtbackend::ClipboardWriter writer,
                         vtbackend::ClipboardTargets targets) override;
    void setPointerShape(std::string_view cssName) override;
    void openDocument(std::string_view /*fileOrUrl*/) override;
    /// Opens a resolved link: a URL or a template's expansion as a hyperlink, a path through openLocalPath().
    /// Ctrl+click, the context menu's pinned link and hint mode's Open all end here.
    /// @param link The link; a path only once confirmed.
    void openLink(vtbackend::LinkTarget const& link) override;
    /// Opens what the follow gesture finds at @p position (vtbackend::Terminal::lookUpLinkAt()), for a caller
    /// with a cell of its own: the vi cursor's (`gx`). A path the probe has not answered is looked for on the
    /// probe thread, and opened back on the GUI thread once found; one printed on another machine is
    /// refused, and the refusal logged.
    /// @param position A cell of the page on display, in grid coordinates.
    void followLinkAt(vtbackend::CellLocation position) override;
    void inspect() override;
    void notify(std::string_view title, std::string_view content) override;
    void showDesktopNotification(vtbackend::DesktopNotification const& notification) override;
    void discardDesktopNotification(std::string_view identifier) override;
    void focusTerminalWindow() override;
    void onClosed() override;

    /// The PTY device closed. Unless this session asked for it (terminate()), the process exited by
    /// itself, so its working and blocked program-status records go (Terminal::markProcessExited()).
    /// Called by the exit watcher on its own thread, strictly before it posts onClosed().
    void deviceClosed();

    void pasteFromClipboard(unsigned count, vtbackend::PasteStrip strip) override;

    /// Pastes @p selected as the PasteSelection action pastes the primary selection, which not every platform
    /// has: asking first where `confirm_paste` says so.
    /// @param selected The text, as read.
    /// @param paste Whether the text is typed and entered rather than pasted.
    void pasteSelectedText(QString const& selected, actions::PasteSelection paste);

    /// The most a paste may hold: anything larger is refused, and the window says so.
    static constexpr auto PasteHardLimitBytes = std::size_t { 1024 } * 1024;
    void onSelectionCompleted() override;
    void requestWindowResize(vtbackend::LineCount, vtbackend::ColumnCount) override;
    void requestWindowResize(vtbackend::Width, vtbackend::Height) override;
    void setWindowTitle(std::string_view title) override;
    void setProgramTabTitle(std::string_view name) override;
    void setWindowFrameColor(vtbackend::RGBColor color) override;
    void resetWindowFrameColor() override;
    /// Runs on whichever thread holds the terminal lock (the parser thread, or the GUI thread for a
    /// re-seed); posts the change to the manager on the GUI thread either way.
    void defaultBackgroundColorChanged(vtbackend::DefaultBackground const& background) override;

    /// The terminal's current default background, OSC 11 included: what the chrome follows, so DECSCNM is
    /// not (@see vtbackend::DefaultBackground::palette). Takes the terminal lock, so it must not be called
    /// while holding it.
    /// @return The live default background.
    [[nodiscard]] vtbackend::RGBColor liveBackground() const;
    void progressChanged(vtbackend::Progress progress) override;
    /// OSC 7501: posted to the GUI thread as progressChanged() is, where the tab strip reads the records
    /// back.
    void programStatusChanged(vtbackend::ProgramStatusChange const& change) override;

    /// OSC 7 reported another directory. Parser thread, terminal lock held: only posts
    /// refreshDisplayWorkingDirectory() to the GUI thread.
    void workingDirectoryChanged() override;

    /// OSC 3008 changed the context ancestry, whose cwd the header may show. As workingDirectoryChanged().
    void contextChanged(vtbackend::ContextId activeContext) override;

    /// A shell command block finished (OSC 133;D, or an OSC 3008 end while OSC 3008 owns the marks).
    ///
    /// Raised on the parser thread with Terminal::_stateMutex held, exactly like progressChanged():
    /// this only copies the summary into the block events the GUI thread is to handle, reading no
    /// terminal state.
    /// @see handlePendingBlockEvents
    /// @param summary The finished block, as a value copy.
    void commandBlockFinished(vtbackend::CommandBlockSummary const& summary) override;

    /// Has the block tooltip re-read the block whose record changed, should it be the hovered one: the
    /// tooltip reads a block as the pointer enters it, and would go on saying what the record said then --
    /// "Running" after the command finished, or no signal after OSC 3008 named one -- under a pointer that
    /// stays. A command starting is such a change too, and the one a `clear_on: next` finish notification
    /// waits for.
    /// Gathered, as commandBlockFinished() is, for the GUI thread to handle.
    /// @see handlePendingBlockEvents
    /// @see withdrawFinishNoticeIfNextCommandStarted
    /// @param change The block whose record changed, and the newest block that ran a command.
    void commandBlockChanged(vtbackend::CommandBlockChange const& change) override;
    void setTerminalProfile(std::string const& configProfileName) override;
    void inputModeChanged(vtbackend::ViMode mode) override;
    /// Asks the session's host to place or take off the user mark the user toggled on this mirror's row
    /// (SetUserMark, ClearUserMark), on the GUI thread: the request is raised under the terminal lock, and
    /// asking reaches the remote end, which takes the mirror's lock to name the row. Where the session turns
    /// out to run here after all, the mark is placed on this terminal.
    /// @param request The row, by this terminal's stable id, and what to do to its line.
    void userMarkRequested(vtbackend::UserMarkRequest const& request) override;
    void searchPromptRequested() override;
    void searchCleared() override;
    void searchQueryEnded() override;
    void updateHighlights() override;
    void playSound(vtbackend::Sequence::Parameters const& params) override;
    void requestShowHostWritableStatusLine() override;
    void cursorPositionChanged() override;

    bool isClosed() const noexcept { return _onClosedHandled; }

    // Input Events
    using Timestamp = std::chrono::steady_clock::time_point;

    /// Routes a normalized key event and executes the route: the user's binding, then the built-in one,
    /// then the terminal. A named key goes as one key event; text goes one character event per codepoint.
    /// @param event The event, as keyboardPlatform() normalized it.
    /// @param now When it arrived.
    /// @return Unhandled for an event the platform could not translate, which Qt then routes on.
    [[nodiscard]] KeyDelivery sendKeyboardEvent(input::KeyEvent const& event, Timestamp now);

    /// Routes and executes a named key that no platform modifier rule applies to (remote input, tests): as
    /// sendKeyboardEvent() does, with the application modifier absent.
    void sendKeyEvent(vtbackend::Key key,
                      vtbackend::KeyboardModifiers modifiers,
                      vtbackend::KeyboardEventType eventType,
                      Timestamp now);
    /// Routes and executes a character, as sendKeyEvent() does a named key.
    void sendCharEvent(char32_t value,
                       vtbackend::KeyIdentity keyIdentity,
                       vtbackend::KeyboardModifiers modifiers,
                       vtbackend::KeyboardEventType eventType,
                       Timestamp now);

    void sendMousePressEvent(vtbackend::Modifiers modifiers,
                             vtbackend::MouseButton button,
                             vtbackend::CellLocation pos,
                             vtbackend::PixelCoordinate pixelPosition);
    void sendMouseMoveEvent(vtbackend::Modifiers modifiers,
                            vtbackend::CellLocation pos,
                            vtbackend::PixelCoordinate pixelPosition);

    /// Reports where the pointer is over the gutter, or that it is not over it at all.
    ///
    /// Consulted BEFORE the ordinary move path and, when it claims the event, instead of it: the
    /// gutter is not part of the grid, so a hover there must not reach the mouse protocol or hover a
    /// hyperlink at the column-0 cell it would otherwise be clamped onto. Only the block column lights
    /// a fold; beside the timestamps or the line numbers the pointer is the gutter's all the same.
    ///
    /// Not consulted for a drag the grid's own press began (@see pressOwner): that one stays the grid's
    /// over the gutter, as it does past the page's right edge, so a selection keeps extending.
    ///
    /// @param hit Where over the gutter the pointer is, or nullopt when it is not over the gutter.
    /// @return Whether the gutter consumed the event.
    ConsumedByGutter sendGutterHoverEvent(std::optional<GutterHit> hit);

    /// Acts on the press that landed on the gutter: a left one does what the block column offers beside
    /// that row (vtbackend::Terminal::blockColumnPressAt) -- toggles its fold, or opens the menu of the block
    /// whose status mark it is -- and any other button over a block runs its binding for that block, a right
    /// press opening that block's context menu.
    ///
    /// The press half of the gutter's click handshake, and the only place that arms it: a press the
    /// child never saw must be followed by a release it never sees either, and leaving that to the
    /// caller means a third event path re-deriving the rule (@see sendOwedRelease).
    ///
    /// Every left press on the gutter is consumed, one with nothing to act on included; another button is
    /// the application's anywhere but over a block on the block column.
    ///
    /// @param hit Where over the gutter the pointer is, or nullopt when it is not over the gutter.
    /// @param button The button that went down.
    /// @param modifiers The modifiers held, which pick another button's binding.
    /// @return Whether the gutter consumed the event.
    ConsumedByGutter sendGutterPressEvent(std::optional<GutterHit> hit,
                                          vtbackend::MouseButton button,
                                          vtbackend::Modifiers modifiers);

    /// Acts on the press that landed on the sticky header, for the header's command block.
    ///
    /// Consulted after the gutter and before the grid, as the gutter's press is: the header covers row 0,
    /// so a press there must not start a selection or reach the mouse protocol at a row the user cannot
    /// see. Every button is consumed while a header shows. The left one jumps to the command; a press on the
    /// evicted placeholder jumps nowhere, the command's row being gone. Any other button does what its
    /// binding does on the block's own rows -- a middle press pastes, a right press opens the block's context
    /// menu -- even while an application tracks the mouse, which never hears of the press.
    ///
    /// @param mainPageRow The main-page row under the pointer, measured WITHOUT the smooth-scroll shift
    ///                    (the header is pinned, not scrolled), or nullopt when off the page.
    /// @param button The button that went down.
    /// @param modifiers The modifiers held, which pick the button's binding.
    /// @return Whether the header consumed the event.
    [[nodiscard]] ConsumedByStickyHeader sendStickyHeaderPressEvent(
        std::optional<vtbackend::LineOffset> mainPageRow,
        vtbackend::MouseButton button,
        vtbackend::Modifiers modifiers);

    /// Swallows a release owed to whoever took its press -- the gutter or the sticky header.
    ///
    /// Owed for the button that was pressed only: another button's release, half of a chord, goes the
    /// normal way.
    /// @param button The button that went up.
    /// @return Who the release was owed to; PressOwner::None when it is the grid's.
    [[nodiscard]] PressOwner sendOwedRelease(vtbackend::MouseButton button);

    /// Who took the press whose release is still owed, if anyone did.
    /// @return PressOwner::None while no button is down, or while the one that is belongs to the grid.
    [[nodiscard]] PressOwner pressOwner() const noexcept { return _owedRelease.owner; }

    /// Forgets a release still owed: the pointer grab ended without one -- a popup, such as the context menu
    /// a right press opens, took the button's release -- so none is coming.
    void dropOwedRelease();

    /// Takes a pointer motion over the sticky header, while one shows.
    ///
    /// Consulted after the gutter and before the grid, as the press is. The header is drawn over row 0, so a
    /// motion there must not hover a link on the hidden row, show the grid's I-beam, or reach an application
    /// tracking the mouse: the pointer is off the grid, and shows the arrow. Off the header's band the motion
    /// is the grid's again.
    ///
    /// @param mainPageRow The main-page row under the pointer, measured WITHOUT the smooth-scroll shift
    ///                    (the header is pinned, not scrolled), or nullopt when off the page.
    /// @return Whether the header consumed the event.
    [[nodiscard]] ConsumedByStickyHeader sendStickyHeaderHoverEvent(
        std::optional<vtbackend::LineOffset> mainPageRow);
    void sendMouseReleaseEvent(vtbackend::Modifiers modifiers,
                               vtbackend::MouseButton button,
                               vtbackend::PixelCoordinate pixelPosition);

    /// Scrolls the viewport and extends the active selection during auto-scroll.
    ///
    /// @param direction  Negative = scroll up (into history), positive = scroll down.
    /// @param lineCount  Number of lines to scroll per tick.
    void performAutoScroll(int direction, vtbackend::LineCount lineCount);

    void sendFocusInEvent();
    void sendFocusOutEvent();

    /// The user is looking at this pane: it holds focus, in a window that is shown. A `clear_on: focus`
    /// finish notification has then done its job. Said on a focus-in, and by the session manager when
    /// the window comes back to the user without focus moving at all.
    void paneSeen();

    // Actions
    bool operator()(actions::CancelSelection);
    bool operator()(actions::ChangeProfile const&);
    bool operator()(actions::ClearHistoryAndReset);
    bool operator()(actions::ClearToPrompt);
    bool operator()(actions::CopyPreviousMarkRange);
    bool operator()(actions::CopySelection);
    bool operator()(actions::CreateDebugDump);
    bool operator()(actions::CreateSelection const&);
    bool operator()(actions::DecreaseFontSize);
    bool operator()(actions::DecreaseOpacity);
    bool operator()(actions::FollowHyperlink const& action);
    bool operator()(actions::HintMode const&);
    bool operator()(actions::FocusNextSearchMatch);
    bool operator()(actions::FocusPreviousSearchMatch);
    bool operator()(actions::IncreaseFontSize);
    bool operator()(actions::IncreaseOpacity);
    bool operator()(actions::NewTerminal const&);
    bool operator()(actions::NoSearchHighlight);
    bool operator()(actions::OpenCommandPalette);
    bool operator()(actions::NewWindowTo);
    bool operator()(actions::OpenConfiguration);
    bool operator()(actions::OpenFileManager);
    bool operator()(actions::OpenSelection);
    bool operator()(actions::PasteClipboard);
    bool operator()(actions::PasteSelection);
    bool operator()(actions::Quit);
    bool operator()(actions::ReloadConfig const&);
    bool operator()(actions::ResetConfig);
    bool operator()(actions::ResetFontSize);
    bool operator()(actions::ScreenshotVT);
    bool operator()(actions::CopyScreenshot);
    bool operator()(actions::SaveScreenshot);
    bool operator()(actions::CollapseAllFolds);
    bool operator()(actions::CollapseLastFold);
    bool operator()(actions::ExpandAllFolds);
    bool operator()(actions::ScrollDown);
    bool operator()(actions::ScrollMarkDown);
    bool operator()(actions::ScrollMarkUp);
    bool operator()(actions::ScrollOneDown);
    bool operator()(actions::ScrollOneUp);
    bool operator()(actions::ScrollPageDown);
    bool operator()(actions::ScrollPageUp);
    bool operator()(actions::ScrollToBottom);
    bool operator()(actions::ScrollToTop);
    bool operator()(actions::ToggleFold);
    bool operator()(actions::ToggleFoldAt);
    bool operator()(actions::ToggleLastFold);
    bool operator()(actions::FocusPreviousCommand);
    bool operator()(actions::FocusNextCommand);
    bool operator()(actions::SelectPreviousCommandOutput);
    bool operator()(actions::SelectNextCommandOutput);
    bool operator()(actions::OpenBlockMenu);
    bool operator()(actions::ClearCommandBlockFocus);
    bool operator()(actions::ScrollUp);
    bool operator()(actions::SearchReverse);
    bool operator()(actions::SearchSelection);
    bool operator()(actions::SendChars const& event);
    bool operator()(actions::ToggleAllKeyMaps);
    bool operator()(actions::ToggleFullscreen);
    bool operator()(actions::ToggleInputMethodHandling);
    bool operator()(actions::ToggleInputProtection);
    bool operator()(actions::ToggleMouseForwarding);
    bool operator()(actions::ToggleStatusLine);
    bool operator()(actions::ToggleTitleBar);
    bool operator()(actions::TraceBreakAtEmptyQueue);
    bool operator()(actions::TraceEnter);
    bool operator()(actions::TraceLeave);
    bool operator()(actions::TraceStep);
    bool operator()(actions::ViNormalMode);
    bool operator()(actions::WriteScreen const& event);
    bool operator()(actions::CreateNewTab const&);
    bool operator()(actions::CloseTab);
    bool operator()(actions::CloseAllTabs);
    bool operator()(actions::CloseOtherTabs const& action);
    bool operator()(actions::CloseTabsToRight const& action);
    bool operator()(actions::MoveTabToNewWindow const& action);
    bool operator()(actions::ShowAbout);
    bool operator()(actions::MinimizeWindow);
    bool operator()(actions::ZoomWindow);
    bool operator()(actions::FocusNextArea);
    bool operator()(actions::FocusPreviousArea);
    bool operator()(actions::FocusToolbar);
    bool operator()(actions::ToggleSidebar);
    bool operator()(actions::FocusSidebar);
    bool operator()(actions::FilterWorkspaces);
    bool operator()(actions::JumpToNextAttention);
    bool operator()(actions::MarkSeen);
    bool operator()(actions::RenameWorkspace);
    bool operator()(actions::MoveWorkspaceUp);
    bool operator()(actions::MoveWorkspaceDown);
    bool operator()(actions::CloseWorkspace);
    bool operator()(actions::SetWorkspaceColor const& action);
    bool operator()(actions::ResetWorkspaceColor);
    bool operator()(actions::GoToPane);
    bool operator()(actions::MoveTabToWorkspace const& event);
    bool operator()(actions::MoveToTab const& event);
    bool operator()(actions::MoveToNewTab);
    bool operator()(actions::MoveToNewWorkspace);
    bool operator()(actions::SpeakSelection);
    bool operator()(actions::StopSpeaking);
    bool operator()(actions::SetTabBarVisibility);
    bool operator()(actions::SetTabBarPosition);
    bool operator()(actions::MoveTabTo);
    bool operator()(actions::MoveTabToLeft);
    bool operator()(actions::MoveTabToRight);
    bool operator()(actions::SwitchToTab const& event);
    bool operator()(actions::SwitchToPreviousTab);
    bool operator()(actions::SwitchToTabLeft);
    bool operator()(actions::SwitchToTabRight);
    bool operator()(actions::RenameTab);
    bool operator()(actions::SetTabColor const& action);
    bool operator()(actions::ResetTabColor);
    bool operator()(actions::SplitVertical);
    bool operator()(actions::SplitHorizontal);
    bool operator()(actions::ClosePane);
    bool operator()(actions::FocusPaneLeft);
    bool operator()(actions::FocusPaneRight);
    bool operator()(actions::FocusPaneUp);
    bool operator()(actions::FocusPaneDown);
    bool operator()(actions::SwapPaneLeft);
    bool operator()(actions::SwapPaneRight);
    bool operator()(actions::SwapPaneUp);
    bool operator()(actions::SwapPaneDown);
    bool operator()(actions::MovePaneLeft);
    bool operator()(actions::MovePaneRight);
    bool operator()(actions::MovePaneUp);
    bool operator()(actions::MovePaneDown);
    bool operator()(actions::ToggleSplitOrientation);
    bool operator()(actions::TogglePaneZoom);
    bool operator()(actions::NewWorkspace);
    bool operator()(actions::ResizePane const& action);
    bool operator()(actions::LaunchLayout const& event);
    bool operator()(actions::SaveLayout const& event);
    bool operator()(actions::AttachToHost const& event);
    bool operator()(actions::SwitchToWorkspace const& event);
    bool operator()(actions::OpenWorkspace const& event);
    bool operator()(actions::CycleWorkspace const& event);
    bool operator()(actions::CycleDaemon const& event);
    bool operator()(actions::SwitchToDaemon const& event);
    bool operator()(actions::OpenDaemon const& event);
    bool operator()(actions::ShowSwitcher);
    bool operator()(actions::NewDaemon);
    bool operator()(actions::UpgradeDaemon);
    bool operator()(actions::ExtensionAction const& event);
    bool operator()(actions::OpenContextMenu);
    bool operator()(actions::SelectAll);
    bool operator()(actions::SoftReset);
    bool operator()(actions::CopyLastCommandPrompt);
    bool operator()(actions::CopyLastCommandOutput);
    bool operator()(actions::CopyLastCommandBlock);
    bool operator()(actions::CopyHyperlink const& action);
    bool operator()(actions::SelectCommandBlock const& action);
    bool operator()(actions::CopyCommandBlock const& action);
    bool operator()(actions::CopyCommandLine const& action);
    bool operator()(actions::RerunCommand const& action);
    bool operator()(actions::ToggleCommandFold const& action);
    bool operator()(actions::OpenCommandOutput const& action);

    /// The world as this pane's context menu needs to see it, snapshotted under a single terminal lock.
    ///
    /// The ONLY place that touches the ambient clipboard and the live terminal on the menu's behalf.
    /// Everything downstream (buildContextMenu) is a pure function of the plain struct it returns, which
    /// is what lets every row and every enable/hide rule be decided headlessly in ContextMenu_test.
    ///
    /// @return The snapshot, with `hasSplits` left for the window to fill in (a session does not know
    ///         whether its tab holds siblings).
    [[nodiscard]] command::ContextMenuState contextMenuState();

    /// The menu state of @p block: its header lines, and what its rows may act on. Takes the terminal lock.
    /// @param block The block, resolved from the store: it needs no rows on the grid.
    /// @return The state; nullopt where the store holds no such block (evicted, or never there).
    [[nodiscard]] std::optional<command::BlockMenuState> blockMenuState(vtbackend::CommandBlockId block);

    /// Runs @p action against this session — the same dispatch a key binding takes.
    ///
    /// Public because a key chord is no longer the only way an action is asked for: the command
    /// palette runs one the user PICKED. This widens the surface only nominally — the per-action
    /// `operator()` overloads above have always been public, so any caller could already reach every
    /// one of them; this only spares them re-implementing the visit.
    ///
    /// @param action The action to run.
    /// @return Whether the action applied. An action may decline — FollowHyperlink with no link under
    ///         the cursor returns false, which is what lets a key binding fall through to the terminal. A
    ///         path still being looked for counts as followed, as it opens once found: its key stays
    ///         claimed even should the probe then find no file.
    bool executeAction(actions::Action const& action);

    void scheduleRedraw();

    ContourGuiApp& app() noexcept { return _app; }

    std::chrono::steady_clock::time_point startTime() const noexcept { return _startTime; }

    /// @return Seconds since the session started, by the app's injected steady clock.
    float uptime() const noexcept;

    /// @return How long the session has run, by the app's injected steady clock.
    [[nodiscard]] std::chrono::steady_clock::duration elapsed() const noexcept;

    /// The permission the active profile configures for @p role.
    ///
    /// The single place that pairs a role with its configuration field, so a role's setting is named
    /// once rather than at each call site. @return Ask for a role the configuration has no field for.
    [[nodiscard]] config::Permission configuredPermissionFor(GuardedRole role) const;

    /// Hands @p role's permission decision to the GUI thread, where every guarded executor belongs.
    /// Does nothing for a display-less session, which has no queue to hand it to.
    void postPermissionRequest(GuardedRole role);

    void requestPermission(config::Permission allowedByConfig, GuardedRole role);

    /// Runs @p role's executor with the answer it was given.
    ///
    /// Once remembers nothing; Session stores @p decision in _rememberedPermissions; Persistent is stored as
    /// Session, since a guarded role has nowhere persistent to keep an answer (its prompt never offers it).
    /// A configured allow/deny, or a remembered answer, executes as (decision, Once).
    /// @param role The role to run.
    /// @param decision Whether it may run.
    /// @param memory How long the answer stands.
    void executeRole(GuardedRole role, PermissionDecision decision, PermissionMemory memory);

    /// What every executor does first: records @p decision for @p role for the rest of the session, unless
    /// @p memory is Once, and withdraws @p role's question, which this answer settles.
    void concludeRole(GuardedRole role, PermissionDecision decision, PermissionMemory memory);

    /// Puts @p ask in line: shown at once, and announced, if it is now the one to show; republished if it is
    /// the one shown, asked again.
    void offerPermissionAsk(PermissionAsk const& ask);

    /// Takes @p ask out of line, settled: the next question is shown on the next turn of the event loop.
    void withdrawPermissionAsk(PermissionAsk const& ask);

    /// Builds the prompt of the question shown, from its role's pending state; nothing while none is asked.
    [[nodiscard]] std::optional<PermissionPrompt> currentPermissionPrompt();

    /// Republishes pendingPermission() from the question shown, notifying if it changed.
    void publishPendingPermission();

    /// @return Whether Allow is withheld for the question shown now (RepresentedAllowHold).
    [[nodiscard]] bool isAllowHeld() const;

    /// Withholds Allow for the question just re-presented, and schedules its giving back.
    void holdAllow();

    /// Gives Allow back once its hold has run out on the clock, or checks again when it will have.
    void releaseAllowHoldWhenDue();

    /// Shows the question now at the front: publishes it and announces its title politely.
    void showNextPermission();

    /// Forgets the remembered answer of every role whose configured permission differs between
    /// @p previous and the active profile's, and settles a question the configuration now answers.
    /// @param previous The permission settings before the profile was replaced.
    void reconcilePermissions(config::PermissionsConfig const& previous);

    /// Copies @p text to the clipboard as an explicit copy action does, and tells the window "Copied N
    /// lines"; copying nothing posts nothing. Copy-on-select and a program's own clipboard writes do not come
    /// here.
    void copyExplicitly(std::string_view text);

    /// Pastes @p text -- the clipboard's, or what was dropped -- as one paste, repeated @p count times:
    /// refused above PasteHardLimitBytes (the window says so), else as pasteOrAsk() does.
    /// @param text The text, as read.
    /// @param count How many times to paste it.
    /// @param strip Whether whitespace runs become single spaces.
    void pasteText(QString const& text, unsigned count, vtbackend::PasteStrip strip);

    /// The quoting for the shell this pane runs: the foreground process's, or, where that is not known (a
    /// pane hosted on a daemon), the profile's shell program.
    [[nodiscard]] window::ShellQuoting dropQuoting() const;

    /// A paste on its way: sent at once, or waiting for the user's verdict.
    ///
    /// The text is stored already normalized and stripped, exactly as it is sent, rather than a
    /// @c QClipboard* re-read on approval: the clipboard may hold something
    /// else entirely by the time the dialog is answered, so re-reading would paste content the user
    /// never approved and never measured against the hard limit. It also spares a second synchronous
    /// round-trip to the clipboard's owning process. @see pasteFromClipboard.
    struct PasteRequest
    {
        std::string text;
        unsigned count = 1;                          ///< How many times; once for the primary selection.
        PasteSource source = PasteSource::Clipboard; ///< Where it comes from.
        PasteConcern concern = PasteConcern::None;   ///< Why it asks; set by pasteOrAsk().
        /// What the prompt shows of it: made once, as the paste is held, never from the whole text again.
        PastePreview preview {};
    };

    /// Why @p request asks first as things stand now, if it does (pasteConcernOf()).
    [[nodiscard]] PasteConcern concernOfPaste(PasteRequest const& request) const;

    /// Sends @p request now, or holds it for the user's answer where `confirm_paste` says so
    /// (concernOfPaste()). A remembered answer decides at once, and the window is told of a paste it drops.
    /// @param request The paste, its concern and preview yet to be found.
    void pasteOrAsk(PasteRequest request);

    /// Sends @p request to the application. Takes the terminal lock for the primary selection's.
    void deliverPaste(PasteRequest const& request);

    /// Sends @p text to the application as one paste, repeated @p count times.
    void sendPasteRepeatedly(std::string const& text, unsigned count);

    /// Derives the terminal's image canvas ceiling from the monitor the display currently sits on.
    ///
    /// The single writer of that ceiling; call it whenever the display attaches or changes monitor.
    /// The cap is the monitor rather than the window, so an ordinary resize needs no update. No-op
    /// while no window/screen is available — the caller re-runs once one is.
    void updateImageCanvasCeiling();

  signals:
    /// @see getDisplayWorkingDirectory
    void displayWorkingDirectoryChanged();
    /// @see getProgramStatus. Not programStatusChanged(), which is the terminal event this session hears.
    void paneProgramStatusChanged();
    /// @see getForegroundProcessName
    void foregroundProcessNameChanged();
    /// The shell-integration card's stage, words or error changed.
    void shellIntegrationCardChanged();
    /// The link target's text, hint or visibility changed.
    void linkTargetChanged();
    /// The page under a shown link pill changed: re-read overlayClearance().
    void overlayClearanceChanged();
    /// The block under the pointer changed, or the row its button sits beside moved: re-read
    /// blockActionsAnchor().
    void blockActionsAnchorChanged();
    /// focusedCommandBlock() changed.
    void focusedCommandBlockChanged();
    /// stickyHeader() changed.
    void stickyHeaderChanged();
    /// The find bar should open and take focus. Raised by searchPromptRequested(), the
    /// vtbackend::Terminal::Events hook -- which cannot itself be the signal, being an override.
    void searchBarRequested();
    /// The pattern, its tally, or the toggles changed.
    void searchStateChanged();
    /// searchFocusedRows() changed: the current match moved, or scrolled.
    void searchFocusedRowsChanged();
    /// isReconnecting() changed.
    void reconnectingChanged();
    /// paneState() changed: the host connection was lost or regained, or the session ended.
    void paneStateChanged();
    /// The session ended and its pane now waits (sessionEnd and endMessage changed). Raised once per end, on
    /// the GUI thread, after _onClosedMutex is released.
    void sessionEndChanged();
    /// secureIndicator() may have changed: the echo, or the configured `secure_input`. GUI thread.
    void secureIndicatorChanged();
    /// servedMark() and servedStrip() changed. GUI thread.
    void servedChanged();
    /// What paneFooter() and the footer's message and buttons say changed: the session ended, a restart's
    /// stopped command was noted or went, or its Run Again became possible. GUI thread.
    void paneFooterChanged();
    void sessionClosed(TerminalSession&);
    void profileNameChanged(QString newValue);
    void lineCountChanged(int newValue);
    void columnsCountChanged(int newValue);
    void historyLineCountChanged(int newValue);
    void scrollOffsetChanged(int newValue);
    /// The scrollbarMarks and scrollbarMarkColors properties changed.
    void scrollbarMarksChanged();
    void titleChanged(QString const& value);
    void pathToBackgroundChanged();
    void opacityBackgroundChanged();
    void isImageBackgroundChanged();
    void isBlurBackgroundChanged();
    void backgroundColorChanged();
    void isScrollbarRightChanged();
    void isScrollbarVisibleChanged();
    /// The size indicator is to show, or to restart its hold, with sizeIndicatorText().
    void sizeIndicatorRequested();
    void opacityChanged();
    void dimUnfocusedChanged();
    void onBell(float volume);
    void onAlert();
    /// pendingPermission() changed: another question is shown, the one shown was answered, or what it asks
    /// changed while it is shown.
    void pendingPermissionChanged();
    void showNotification(QString const& title, QString const& content);
    void fontSizeChanged();

    // Tab handling signals
    void createNewTab();
    void closeTab();
    void switchToPreviousTab();
    void switchToTabLeft();
    void switchToTabRight();
    void switchToTab(int position);

  public:
    /// Applies a configuration that was just reloaded -- read once, by
    /// TerminalSessionManager::reloadAllSessions, for every session -- under @p profileName.
    /// A configuration that no longer has the profile is refused and logged; the session keeps
    /// the configuration it has.
    /// @param config The reloaded configuration.
    /// @param profileName The profile to run under: the session's own, unless it is switching.
    void applyReloadedConfig(config::Config const& config, std::string const& profileName);

    /// Runs the actions of a binding the window matched for a key the chrome had focus for: what a press of
    /// the chord does in the terminal, minus the PTY. GUI thread.
    /// @param actions The bound actions.
    /// @return How many actions ran.
    [[nodiscard]] int executeBoundActions(config::ActionList const& actions);

  public slots:
    void onHighlightUpdate();
    void configureDisplay();

  private:
    // helpers

    /// Runs @p action against the terminal under the lock, republishes the scrollable count, and asks for the
    /// scrollbar's ticks to be rebuilt.
    ///
    /// The one path every action takes that moves rows into or out of the scrollable range -- the folding
    /// actions, ClearToPrompt, and the jumps that open a fold -- so that adding one is a handler rather than
    /// a handler plus a remembered step: an action that moved rows and did not say so leaves the scrollbar
    /// sized, and its ticks spread, for the range before it.
    /// Whether an action may fold at all with folding.enabled off is the terminal's to decide
    /// (vtbackend::FoldingAvailability), as it is for the vi `z` keys.
    ///
    /// @param action What to do with the terminal; its result is the action's result.
    /// @return What @p action returned.
    bool withScrollableChange(std::invocable<vtbackend::Terminal&> auto&& action);

    /// Hands @p action to the session's remote end when the terminal it changes is hosted there.
    ///
    /// The first step of every handler of an action that changes engine state (the table in
    /// HostedOperation.hpp): a pane attached to a daemon mirrors a terminal the daemon runs, so changing
    /// the local one would be undone by the next update. A refusal is told to the user.
    /// @param action The action, one the table names.
    /// @return RunHere when the handler runs the action itself; otherwise what became of it.
    template <typename Action>
    [[nodiscard]] RemoteDispatch dispatchRemotely(Action const& action);

    /// Asks where @p request runs, which sends it to the session's remote end when it runs there, and tells
    /// the user when it runs nowhere.
    /// @param request The operation.
    /// @return Where it runs: RunHere leaves it to the caller, RunOnHost has sent it, and Refused and
    ///         Unreachable did nothing but say so.
    [[nodiscard]] HostedOperationRoute routeHostedOperation(HostedOperationRequest const& request);

    /// Queues @p change to run on the manager on the GUI thread, from a callback the parser thread raises
    /// under the terminal lock.
    ///
    /// Queued on the MANAGER, not on this session, and handed nothing of the session's: a session is not
    /// deleted with its manager, so a call queued on the session could still run once the manager was gone.
    /// Qt drops a call queued on a destroyed manager, and the manager's own lookups by session id answer a
    /// session closed in the meantime.
    /// @param change Invoked with the manager; it must capture what it needs by value.
    template <typename Change>
    void postToManager(Change change);

    bool reloadConfig(config::Config newConfig, std::string const& profileName);
    int executeAllActions(actions::ActionList const& actions);
    /// Opens a new window: a new process or an in-process window, or -- attached -- one the daemon hosts.
    /// @param requestedProfile The profile the action named; std::nullopt runs this session's own locally,
    ///        and the one this client named in its hello on a daemon.
    void spawnNewTerminal(std::optional<std::string> const& requestedProfile);

    /// Writes @p lines into this session's own screen, highlighted the way onClosed()'s early-exit
    /// notice is, so the user reads them where the shell's output would have been.
    void writeNotice(std::span<std::string const> lines);

    /// Reports a PTY device that failed to start, and leaves the pane in the state an early exit
    /// defines: the end recorded as StartFailed with the reason, the device closed, and the pane waiting
    /// for Restart or Close (see dismiss, terminate).
    void reportDeviceStartFailure(vtpty::StartFailure const& failure);

    /// Handles the device's close; onClosed() with _onClosedMutex held.
    void handleDeviceClosedLocked();

    /// Records how the session ended, so its pane waits rather than closes. Caller holds _onClosedMutex.
    /// @param reason How it ended (not None).
    /// @param detail What the footer names: an exit code, a signal, a failure; empty for none.
    void recordEndLocked(EndReason reason, std::string detail);

    /// Re-decides whether the Interrupted footer can offer Run Again -- the shell has shown a prompt since
    /// it was last decided -- and notifies paneFooterChanged() when that changed. GUI thread.
    void refreshInterruptionOffer();

    /// Has refreshInterruptionOffer() run on the GUI thread, once however many updates arrive first, while an
    /// interruption stands. Called from screenUpdated() and screenReplayed(): the parser thread, maybe under
    /// the state lock, so it reads and takes nothing.
    void askAboutInterruptionOffer();

    /// @return Whether the shell has shown a prompt. Takes the terminal lock.
    [[nodiscard]] window::ShellPromptPresence shellPromptPresence() const;

    /// Runs @p fun on the GUI thread, through @p display's queue. That queue lives as long as the display,
    /// which a closed session does not: one gone by the time @p fun's turn comes drops it.
    /// @param display The display to post through.
    /// @param fun What to run; may name this session, but must look _display up anew.
    void postThrough(DisplaySurface& display, std::function<void()> fun);

    /// Announces the end recorded (sessionEndChanged()), and has the pane's header stop following the
    /// program in front, which has gone. GUI thread, outside _onClosedMutex.
    void announceSessionEnd();

    /// Ends a gutter hover, if one is in effect.
    ///
    /// The one place _gutterHovered is cleared, so the flag and the terminal's own hover line cannot
    /// disagree -- clearing one without the other left a hover the next motion had to undo.
    void clearGutterHover();

    /// Withdraws everything the pointer's position decided -- the hyperlink tooltip, the gutter's hover and
    /// the block tooltip -- for a pointer that no longer stands where it did: it left, or the content moved
    /// under it. The next move decides them afresh. GUI thread only: QML reads that state without a lock.
    void clearHovers();

    /// The pointer stands on no grid cell -- over the gutter, over the sticky header, or outside the terminal
    /// -- so nothing there is hovered: the hyperlink's tooltip goes, the terminal stops drawing the link as
    /// hovered, and the next move onto the grid decides the pointer's shape afresh, on the cell it left from
    /// too. The one place that says so, for every way off the grid.
    void leaveGrid();

    /// Points the block actions anchor at @p block, which the pointer is over at screen row @p screenRow, or
    /// withdraws it. Announces only a change of the block or of its first visible row: tracing one block's
    /// rows keeps the button where it is.
    /// @param block The block under the pointer, or nullopt when there is none.
    /// @param screenRow The screen row the pointer is at, a top status line counted.
    void updateCommandBlockHover(std::optional<vtbackend::CommandBlockId> block,
                                 vtbackend::LineOffset screenRow);

    /// Withdraws the block hover, the terminal's as well as the anchor.
    void clearBlockHover();

    /// Decides the block under @p screenRow afresh, as after a scroll slid another one under a stationary
    /// pointer, and points the anchor at it.
    /// @param screenRow The screen row the pointer stands at.
    void refreshBlockHoverAt(vtbackend::LineOffset screenRow);

    /// Moves the keyboard's block focus one block in @p step's direction, scrolls the block into view and
    /// announces how it went: the command's short name, then its status as VoiceOver says it, Polite.
    /// @param step Which way to move.
    /// @param output Whether to select the block's output as well.
    /// @return Whether a block is focused now; false where there is none that way (the focus stays).
    bool stepBlockFocus(vtbackend::BlockStep step, BlockOutputSelection output);

    /// Takes the keyboard's block focus away when typing, with the terminal locked only if there is one.
    ///
    /// Called by every key that is about to reach the PTY: the focus describes what the keyboard acts on, and
    /// typing is the keyboard acting on the shell.
    void dropBlockFocusOnInput();

    /// The anchor of @p block's button, with the terminal locked: the rail's strip beside its first visible
    /// row.
    /// @param block The block.
    /// @return The rectangle in the display's item-local logical coordinates; empty where nothing shows.
    [[nodiscard]] QRectF blockActionsAnchorLocked(vtbackend::CommandBlockId block) const;

    /// Re-binds stickyHeader() from the terminal (Terminal::stickyHeaderSnapshot, under its lock), and
    /// emits stickyHeaderChanged() when what it shows changed. Empty under the grid host. GUI thread.
    void refreshStickyHeader();

    /// The session ended -- its shell exited or was killed, its connection lost --: a command it was running
    /// will never report its end, so its block stops running (Terminal::abandonRunningCommand), and nothing
    /// wakes the session once a second for a time that can no longer move (N5, R-n). GUI thread.
    void abandonRunningCommand();

    /// Publishes @p scrollable as the scrollbar's travel, announcing it when it moved. GUI thread only.
    ///
    /// The historyLineCount property reads what this stored rather than computing a count of its
    /// own, because computing one goes through the fold projection -- a lazily built cache the
    /// render pass clears and refills under the terminal lock, so a rebuild without that lock, on any
    /// thread, races it. Taking that lock in the property instead is what cannot be done: a scroll
    /// performed under it emits scrollOffsetChanged, whose QML handler reads this very property on the
    /// same thread, and the lock is not recursive. So every caller computes the count under the lock
    /// and hands it here after releasing it -- the binding this wakes reaches back into the session.
    /// Output on the parser thread is no caller: it asks refreshScrollbarMarks() to publish instead.
    ///
    /// @param scrollable The scrollable line count, computed by the caller under the terminal lock.
    void announceScrollableLineCount(vtbackend::LineCount scrollable);

    /// What the scrollbar's visibility is decided from: the profile, the system's scroller style, the screen
    /// on display, the published history count, the scroll offset and the published marks above. GUI thread.
    [[nodiscard]] ScrollbarVisibilityInputs scrollbarVisibilityInputs() const noexcept;

    /// Emits isScrollbarVisibleChanged when the visibility moved since it was last announced. GUI thread
    /// only: a change raised on the terminal thread posts it (bufferChanged()).
    void refreshScrollbarVisibility();

    /// Arranges for refreshScrollbarMarks() to run on the GUI thread within a frame.
    ///
    /// Callable from either thread, the terminal lock held or not: it neither locks nor computes, only
    /// posts -- and at most one post is in flight, so a burst of output costs one atomic per PTY read.
    void requestScrollbarMarksRefresh();

    /// Re-announces every Q_PROPERTY whose value is derived from the profile, so the QML bindings that
    /// read them re-evaluate against the profile that was just swapped in. Call after every assignment
    /// to _profile; without it a property keeps reporting the OLD profile's value until the app is
    /// restarted (the signal is declared, simply never emitted), which is what made a reload of
    /// scrollbar.position — and still, background_image and friends — a no-op.
    void emitProfileDerivedPropertiesChanged();

    /// Whether activating a profile should also resize the window to the profile's configured
    /// terminal_size. Data-driven so the resize is tied to the *intent* of the activation, not to
    /// the activation itself: an explicit profile switch (a keybinding / OSC request) should fit the
    /// new profile's grid, but a passive config-file reload must preserve the user's live window
    /// size. See activateProfile().
    enum class ProfileWindowSizePolicy : uint8_t
    {
        Preserve, ///< Keep the current window size (config-file reload).
        Apply,    ///< Resize the window to the profile's terminal_size (explicit profile switch).
    };

    /// Activates the named profile: applies it to the terminal and, per @p windowSizePolicy,
    /// optionally resizes the window to the profile's configured terminal_size.
    /// @param newProfileName The profile to activate (tolerant of a removed profile, keeps default).
    /// @param windowSizePolicy Whether to resize the window to the profile's terminal_size.
    void activateProfile(std::string const& newProfileName,
                         ProfileWindowSizePolicy windowSizePolicy = ProfileWindowSizePolicy::Preserve);
    /// Reloads the configuration file for every session (TerminalSessionManager::reloadAllSessions),
    /// and makes sure this one runs under @p profileName afterwards.
    /// @return Why the file could not be read; nothing changed then.
    [[nodiscard]] std::expected<void, std::string> reloadAllConfigs(std::string const& profileName);

    /// After the manager reloaded every session it hosts, makes sure this one runs under @p profileName
    /// in the reloaded configuration: it is not reached when the manager does not host it, or when it
    /// is to switch profile.
    /// @param profileName The profile to run under from now on.
    void followReload(std::string const& profileName);
    bool resetConfig();
    void followHyperlink(vtbackend::HyperlinkInfo const& hyperlink);
    /// Starts another Contour, detached, on a local file a link names.
    /// @param action What is done with the file, for the message should it not start.
    /// @param path The file.
    /// @param editor What that Contour runs on the file; empty to run the file itself.
    void startOnLocalFile(LocalFileAction action, std::string_view path, QStringList const& editor);

    /// What the follow gesture finds at the pointer's cell (vtbackend::Terminal::lookUpLinkAt()), read in the
    /// same hold of the terminal lock as the cell, and acted on as followLinkAt() acts.
    /// @return What became of it; NothingThere off the grid.
    [[nodiscard]] LinkFollow followLinkUnderPointer();

    /// What a follow gesture found at a cell; defined in the .cpp.
    struct FoundLink;

    /// What lies at @p position, and what a path there would be probed with. The caller holds the terminal
    /// lock.
    /// @param position A cell of the page on display, in grid coordinates.
    /// @return What was found.
    [[nodiscard]] FoundLink findLinkAt(vtbackend::CellLocation position);

    /// Acts on what a follow gesture found, the terminal lock released: opens it, probes a path, or logs a
    /// refusal.
    /// @param found What findLinkAt() found.
    /// @return What became of it.
    [[nodiscard]] LinkFollow follow(FoundLink found);

    /// Opens a confirmed local path (§7.3): a directory in the file manager; a file with the profile's
    /// file_opener at its location -- detached, or in a split or a tab whose working directory is the one the
    /// path resolved against -- or, without one, with the application it is associated with.
    /// @param link A path link, its target the absolute place.
    void openLocalPath(vtbackend::LinkTarget const& link);

    /// Hands @p url to the desktop's handler, logging why nothing happened when it will not go.
    ///
    /// One place rather than one per action: five actions open something, they all report the same
    /// way, and openUrl() only DISPATCHES -- so what is logged here is a request that was rejected
    /// outright, never a handler that failed later. @see platform::ExternalLauncher::openUrl.
    ///
    /// @param url     The resource to open.
    /// @param what    What it is, for the log line ("document", "folder", "hyperlink", ...).
    /// @param subject How to name it -- the user's own spelling, which is not always @p url's.
    void openExternally(QUrl const& url, std::string_view what, std::string_view subject);

    /// Copies one part of a command block as plain text; refuses (and leaves the clipboard alone) when
    /// there is nothing to copy.
    /// @param target Which block.
    /// @param part Which part of it.
    /// @param block A pinned block (zero: resolve @p target).
    /// @return Nothing once copied; otherwise why nothing was -- no such block, or an empty part.
    [[nodiscard]] std::expected<void, vtbackend::CommandBlockActionError> copyCommandBlock(
        vtbackend::CommandBlockTarget target,
        vtbackend::CommandBlockPart part,
        vtbackend::CommandBlockId block);

    /// Copies text taken from a command block into the clipboard, unless there is none.
    /// @param text The text, or why there is none.
    /// @return Nothing once copied; otherwise why nothing was. Empty text is an empty part: copying it
    ///         would only destroy what the clipboard held.
    [[nodiscard]] std::expected<void, vtbackend::CommandBlockActionError> copyBlockText(
        std::expected<std::string, vtbackend::CommandBlockActionError> text);

    /// Logs why an opener showed nothing and tells the user through showNotification().
    /// @param what What it was to open.
    /// @param reason What went wrong, lower-case and without a trailing period.
    void reportOpenFailure(OpenFailure what, std::string_view reason);

    void setFontSize(text::FontSize size);

    /// Posts a refresh of the indicator status-line tab info (tab names) to the GUI thread.
    ///
    /// Called when the window title or tab name changes at runtime. Must not refresh inline: these
    /// notifications arrive on the parser thread while the terminal state mutex is held, and the
    /// refresh re-enters that non-recursive mutex (see scheduleRedraw()), so it is deferred to the GUI
    /// thread via the display's event loop.
    void refreshGuiTabInfoForStatusLine();

    /// Shows an application's notification (OSC 777, OSC 9 or OSC 99) if its occasion wants it from where
    /// this session is now, and wires the reports it asked for. GUI thread.
    /// @param notification The notification, with the occasion it is decided by.
    void raiseDesktopNotification(vtbackend::DesktopNotification const& notification);

    /// The GUI thread's half of bell(): sounds, alerts and announces the bell, unless this session's window
    /// is not the one that raises (TerminalSessionManager::raises).
    /// @param volume The bell's volume.
    void ringBell(float volume);

    /// Decides on, and delivers, the finish notification for @p summary. GUI thread.
    /// @param summary The finished block.
    void handleCommandBlockFinished(vtbackend::CommandBlockSummary const& summary);
    /// Tells the manager, on the GUI thread, that output arrived, for the tab badge's unseen-output dot.
    /// Called on the parser (or mirror) thread by screenUpdated() and screenReplayed(); at most one call is
    /// queued at a time.
    /// @param origin Whether the frame was output or a mirror's replay.
    void noteOutputForTab(window::OutputOrigin origin);
    /// Tells the manager, on the GUI thread, that the bell rang, for the tab badge's bell mark. Called on the
    /// parser thread by bell(); at most one call is queued at a time, however many bells ring meanwhile.
    void noteBellForTab();
    /// The origin a queued note reports, once on the GUI thread.
    /// @param origins The origins gathered meanwhile, one bit per window::OutputOrigin.
    /// @return Live when any was live and, for a mirror, the connection is not in its resync; Resync
    /// otherwise.
    [[nodiscard]] window::OutputOrigin resolveOutputOrigin(uint8_t origins) const;
    /// What a changed screen does to the display: the part of screenUpdated() and screenReplayed() that
    /// needs one.
    void repaintChangedScreen();

    /// Handles every block event gathered since the last call, in the order they were raised: each finish,
    /// then what the changes ask -- the hovered block's tooltip re-read, a `clear_on: next` notice
    /// withdrawn. GUI thread; takes no lock but the one guarding the gathered events.
    void handlePendingBlockEvents();

    /// Delivers @p request about @p block, remembering a raised notification for withdrawal on
    /// @p clearOn. It is raised through the session's notifier: the desktop's on Linux, elsewhere one
    /// that hands it to the hosting window's tray, as the bell always goes (a background tab has no
    /// SessionChrome to relay it).
    /// @param block The block the notification reports.
    /// @param request What to say, and how.
    /// @param clearOn What withdraws the notification.
    void deliverFinishNotice(vtbackend::CommandBlockId block,
                             platform::FinishNotificationRequest const& request,
                             config::NotifyClearOn clearOn);

    /// Withdraws this session's finish notification from the desktop, if it has one.
    void withdrawFinishNotice();

    /// Forgets this session's finish notification without withdrawing it: the desktop retired it.
    void forgetFinishNotice() noexcept;

    /// Whether this session has a finish notification out that @p trigger withdraws.
    /// @param trigger The `clear_on` event that just happened.
    /// @return True when a notification is outstanding and its `clear_on` is @p trigger.
    [[nodiscard]] bool finishNoticeClearsOn(config::NotifyClearOn trigger) const noexcept;

    /// Connects the notifier's click and close events for this session's finish notification once --
    /// every finish notification of a session carries the same identifier -- and the session's own close.
    void connectFinishNoticeEvents();

    /// Withdraws a `clear_on: next` finish notification once its block is no longer the newest that ran a
    /// command: a later command has started, or a reset forgot the block. GUI thread; takes no lock.
    /// @param lastCommand The newest record that ran a command, as a record change left the store; zero
    ///                    when none had.
    void withdrawFinishNoticeIfNextCommandStarted(vtbackend::CommandBlockId lastCommand);

    /// Hands the terminal the chord now held and, if that changes how links are presented, re-decides the
    /// pointer. GUI thread; takes the terminal lock.
    /// @param held The chord now held.
    void onHeldModifiersChanged(vtbackend::Modifiers held);

    /// Re-decides the pointer shape where the pointer rests: a held or released modifier changes it without a
    /// move. Does nothing while the pointer is off the grid. GUI thread; takes the terminal lock.
    void refreshPointerShape();

    /// Re-decides how links are presented where the pointer rests -- the pointer shape and the link target --
    /// after the terminal reported LinkRevealChange::Changed. GUI thread; takes the terminal lock.
    void refreshLinkPresentation();

    void setDefaultCursor();
    void configureTerminal();

    /// @return What the terminal shows status-line extensions through; none without extensions.
    [[nodiscard]] std::optional<vtbackend::StatusLineExtensionServices> terminalExtensionServices() noexcept;

    /// What a pane with status-line extensions keeps for them. Defined, with the extensions, in
    /// TerminalSession.cpp.
    struct ExtensionState;

    /// Owns an ExtensionState through the deleter chosen where it is made, so that this header needs it
    /// complete nowhere: the class is the same in a translation unit without CONTOUR_EXTENSIONS.
    using ExtensionStatePtr = std::unique_ptr<ExtensionState, void (*)(ExtensionState*)>;

    /// @return What the session keeps for status-line extensions, with none running yet; null without
    ///         CONTOUR_EXTENSIONS.
    [[nodiscard]] ExtensionStatePtr createExtensionState();

    /// Rebuilds the extensions when the profile now declares others (construction, a reload, a profile
    /// switch). Returns at once: they are loaded off this thread.
    void reloadExtensions();

    /// Tells the terminal that other extensions run now. On the GUI thread, holding no lock.
    void statusLineExtensionsReplaced();

    /// @return The font the attached display draws in, for the status-line extensions. Requires a display.
    [[nodiscard]] vtbackend::StatusLineFontMetrics displayFontMetrics();

    /// Queues an extension's question, and asks it if it is the one to show. GUI thread.
    /// @param request The question.
    /// @param answers Where its answer goes.
    void offerExtensionConsent(vtextension::ExtensionConsentRequest request,
                               vtextension::IGrantStore& answers);

    /// Records the answer to the extension prompt, and asks the next question, if any.
    /// Answers the extension consent shown with @p decision and @p memory (consentVerdictFor()), and puts the
    /// next extension's question in line. An answer consent cannot take is logged and changes nothing.
    void answerExtensionConsent(PermissionDecision decision, PermissionMemory memory);

    /// The prompt of the extension consent shown; nothing without one (or in a build without extensions).
    [[nodiscard]] std::optional<PermissionPrompt> consentPermissionPrompt() const;

    /// Has the extensions follow the foreground process while one subscribes to it, and stop when none does.
    /// GUI thread.
    void armForegroundProcessPoll();

    /// Tells the terminal, and so the extensions, the program in front, once per name. Without
    /// CONTOUR_EXTENSIONS, nothing. GUI thread.
    void tellExtensionsForegroundProcess();

    /// Has the engines and modules that runners retired released a moment from now, once their lanes ran
    /// their last jobs.
    void scheduleRetiredRelease();

    void configureCursor(config::CursorConfig const& cursorConfig);

    /// Scrolls up by @p lineCount lines, using smooth pixel scrolling if enabled, otherwise line-based.
    void smoothScrollUp(vtbackend::LineCount lineCount);

    /// Scrolls down by @p lineCount lines, using smooth pixel scrolling if enabled, otherwise line-based.
    void smoothScrollDown(vtbackend::LineCount lineCount);

    /// The actions a `clicks:` mouse binding has for this press: the user's mappings first, then the
    /// built-in fallbacks. Only looks: it runs under the terminal lock, inside the claimant.
    /// @param button The pressed button.
    /// @param modifiers The chord, with the bypass modifier already removed.
    /// @param clickCount The press's place in its multi-click sequence.
    /// @return The bound actions, or nullptr -- also for a binding executeAllActions() would refuse.
    [[nodiscard]] config::ActionList const* clickCountBinding(vtbackend::MouseButton button,
                                                              vtbackend::Modifiers modifiers,
                                                              uint8_t clickCount) const;

    /// The actions of the follow gesture for this press: the ordinary binding of the left @p button, when it
    /// follows links and the cell under the pointer holds one that opens at once -- an OSC 8 link or a target
    /// known now (vtbackend::Terminal::lookUpLinkAt), not a path still to be probed. Such a press is claimed,
    /// so it starts no selection: following the link takes the focus, and with it the press's release. Only
    /// looks: it runs under the terminal lock, inside the claimant.
    /// @param button The pressed button.
    /// @param modifiers The chord, with the bypass modifier already removed (@see bindingModifiers).
    /// @return The bound actions, or nullptr -- also for a binding executeAllActions() would refuse.
    [[nodiscard]] config::ActionList const* linkFollowBinding(vtbackend::MouseButton button,
                                                              vtbackend::Modifiers modifiers) const;

    /// Whether executeAllActions() would run @p actions: key mappings are on, or the binding turns them back
    /// on, the one binding still run while they are toggled off.
    /// @param actions A binding's actions.
    /// @return True when they would run.
    [[nodiscard]] bool willRun(config::ActionList const& actions) const;

    /// The actions an ordinary press of @p button is bound to: the user's mappings first, then the built-in
    /// fallbacks, as for a press the grid declined.
    /// @param button The pressed button.
    /// @param modifiers The chord, with the bypass modifier already removed (@see bindingModifiers).
    /// @return The bound actions, or nullptr.
    [[nodiscard]] config::ActionList const* mouseBinding(vtbackend::MouseButton button,
                                                         vtbackend::Modifiers modifiers) const;

    /// @p modifiers as a mouse binding matches them: without the mouse-protocol bypass modifiers, when it
    /// holds them, since those only say the press is not the application's.
    /// @param modifiers The chord held.
    /// @return The chord to match.
    [[nodiscard]] vtbackend::Modifiers bindingModifiers(vtbackend::Modifiers modifiers) const;
    void flushInput();
    void mainLoop();

    // private data
    //
    TerminalSessionManager* _manager;
    int _id;
    /// The value of modelSessionId(), atomic because it is read off the GUI thread (see there).
    std::atomic<uint64_t> _modelSessionId { 0 };
    /// When the session started, read from the app's injected steady clock (TerminalClocks::steady), which
    /// every reader of it reads too.
    std::chrono::steady_clock::time_point _startTime;
    config::Config _config;
    std::string _profileName;
    // The ctor's explicit profile choice, verbatim (nullopt when the session runs the app
    // default). Kept separate from _profileName, which always resolves to a concrete profile.
    std::optional<std::string> _profileOverride;
    std::optional<vtpty::Process::ExecInfo> _launchedCommand;
    SessionRole _role;
    /// Where the session's program runs: here, or on a daemon or tmux server the pane mirrors. A mirrored
    /// pane runs no status-line extension of its own -- they run where its terminal does, on the remote end.
    SessionHosting _hosting;
    /// What the terminal did with typed text when last read. GUI thread. @see refreshInputEcho
    vtpty::InputEcho _inputEcho = vtpty::InputEcho::Unknown;
    /// When output last reached this pane or a key last went in (the injected steady clock); none before.
    /// GUI thread. @see noteInputActivity
    std::optional<std::chrono::steady_clock::time_point> _lastInputActivity;
    /// Polls the echo while the pane is active. GUI thread. @see noteInputActivity
    QTimer _inputEchoPollTimer;
    /// Where the connection to the host stands, for a mirrored pane. @see setHostConnection
    vthost::client::ConnectionState _hostConnection = vthost::client::ConnectionState::Connected;
    /// Who draws the pane, for a mirrored one a daemon-scoped extension serves. @see setServedMark
    std::optional<window::ServedMark> _servedMark;
    /// When the resync grace ends -- armed at construction for a mirrored pane, and by each return of the
    /// connection to Connected: live-looking output before then repaints the mirror and is not news
    /// (window::outputOriginOf). The fallback behind the mirror's own marking (screenReplayed(), a pty's
    /// ReadOrigin::Replay). Runtime state, GUI thread.
    std::optional<std::chrono::steady_clock::time_point> _resyncGraceEnd;
    config::TerminalProfile _profile;
    ContourGuiApp& _app;
    /// Builds _keyboardPlatform for the profile's policy; fixed for the session's life. @see keyboardPlatform
    input::KeyboardPlatformFactory _keyboardPlatformFactory;
    /// Replaced, never reconfigured, when activateProfile() installs a profile. GUI thread.
    std::unique_ptr<input::KeyboardPlatform> _keyboardPlatform;
    vtbackend::ColorPreference _currentColorPreference;
    /// The chrome row's gutter form and rail metrics, fixed for the session's life: the chrome row is
    /// resolved before any session exists and no reload changes it. Declared before _terminal, whose
    /// settings are built from it. Read on the GUI and the render thread; never written after construction.
    GutterChrome _gutterChrome;
    /// The system's scroller style: read from the app when the session is made, then as
    /// applySystemScrollBars() reports it; nullopt where the platform publishes none. GUI thread.
    std::optional<config::ScrollBarMode> _systemScrollBars;
    /// This machine's identity, as the app read it once (ContourGuiApp::hostIdentity): neither half changes
    /// while the process runs, and both are asked on the parser thread and on the GUI thread under the
    /// terminal lock. A copy rather than a reference into the app, which a session may outlive at exit.
    ///
    /// The machine id is the STRONG half of the locality test an OSC 3008 working directory needs.
    /// Nothing emits a `remote` context for ssh today, so a remote host's own sequences look entirely
    /// local and its paths may well exist here too; comparing machine ids is the only thing that catches
    /// it, and systemd's shim emits one for free. The host name is what every file:// URL is measured
    /// against. @see vtbackend::LocalIdentity, vtbackend::isLocalHost
    vtbackend::HostIdentity _localIdentity;

    crispy::Point _accumulatedPixelScroll;
    crispy::Point _accumulatedAngleScroll;
    input::HorizontalWheelGesture _horizontalWheelGesture;
    HyperlinkHoverTracker _hyperlinkHover;
    /// The pill text last worked out for a detected link, by the link's id and the index holding it, so that
    /// tracing one link along its cells reads nothing from the index (hoveredDetectedLinkText()). GUI
    /// thread only. Also reset when a configuration reload may have replaced the detector, whose ids start
    /// over: a new index may reuse the old one's address.
    struct HoveredDetectedLink
    {
        vtbackend::LinkIndex const* index = nullptr; ///< The index it was read from; none at first.
        vtbackend::LinkId link {};                   ///< The link it was worked out for; none at first.
        /// linkPillText() of that link; empty for none.
        std::string text;
    };
    HoveredDetectedLink _hoveredDetectedLink {};
    /// Never null: a NullAnnouncer stands in wherever there is nothing to announce through, so the call
    /// sites never have to ask whether announcing is possible.
    std::unique_ptr<platform::Announcer> _announcer = std::make_unique<platform::NullAnnouncer>();

    /// What the link pill says and whether it shows. GUI thread.
    struct LinkTarget
    {
        QString text; ///< linkPillText() of the link; empty over none.
        QString hint; ///< command::linkOpenHint().
        LinkPillVisibility visibility = LinkPillVisibility::Hidden; ///< linkPillVisibility().

        [[nodiscard]] bool operator==(LinkTarget const&) const = default;
    };
    LinkTarget _linkTarget {};

    /// _linkTarget's visibility, mirrored for screenUpdated() on the parser thread, which asks for a
    /// clearance refresh only while the pill shows. Written on the GUI thread alone.
    std::atomic<LinkPillVisibility> _linkTargetVisibility = LinkPillVisibility::Hidden;

    /// Collapses repeated clearance refresh requests to at most one post in flight.
    std::atomic_flag _overlayClearancePostPending = ATOMIC_FLAG_INIT;

    /// Fires publishOverlayClearance() a frame after the first request, so a burst of output under a shown
    /// pill costs one placement per frame. GUI thread.
    QTimer _overlayClearanceTimer;

    /// Redraws once a second while a running block's time is on display -- a status chip or the sticky
    /// header -- which no output would move on (@see vtbackend::Terminal::hasVisibleRunningStatus). Armed
    /// and stopped on the session's thread only, by updateRunningStatusRefresh(). GUI thread.
    QTimer _runningStatusTimer;

    /// What overlayClearanceRevision reports. GUI thread.
    int _overlayClearanceRevision = 0;

    /// The command block under the pointer, if any (@see blockActionsAnchor). GUI thread.
    std::optional<vtbackend::CommandBlockId> _hoveredBlock {};

    /// The screen row the block hover was decided at; nullopt while the pointer is over no block. GUI thread.
    std::optional<vtbackend::LineOffset> _blockHoverRow {};

    QRectF _blockActionsAnchor {};       ///< @see blockActionsAnchor
    QString _blockActionsStatusGlyph {}; ///< @see blockActionsStatusGlyph

    /// The block the keyboard focuses, as the terminal last told (@see focusedCommandBlock). GUI thread.
    std::optional<vtbackend::CommandBlockId> _focusedBlock {};

    /// Where the sticky header lives (@see setStickyHeaderHost). GUI thread.
    window::StickyHeaderHost _stickyHeaderHost = window::StickyHeaderHost::Grid;

    /// What the chrome shows of the sticky header; nullopt for nothing (@see stickyHeader). GUI thread.
    std::optional<window::StickyHeaderChrome> _stickyHeaderChrome {};

    /// What the find bar currently shows, re-derived by refreshSearchStatus().
    SearchStatus _searchStatus;
    QString _searchPatternText;
    QString _searchSummary;
    QVariantList _searchToggles;
    /// @see searchFocusedRows. GUI thread only.
    QVariantMap _searchFocusedRows;
    /// The rows searchFocusedRowsChanged last announced: a change is told by comparing. GUI thread only.
    QVariantMap _announcedSearchFocusedRows;
    /// Collapses the scroll callback's refresh posts to at most one in flight.
    std::atomic_flag _searchFocusedRowsPostPending = ATOMIC_FLAG_INIT;
    /// The count being walked, between its steps; nothing while none is. GUI thread only.
    std::optional<vtbackend::TerminalSearchTally> _searchWalk;
    /// Bumped by every walk begun, so a posted step of an older walk does nothing.
    uint64_t _searchWalkTicket = 0;
    /// @see PendingSearchJump
    PendingSearchJump _pendingSearchJump = PendingSearchJump::None;
    /// Coalesces re-tallying while output keeps arriving: a tally walks the whole scrollback, so it
    /// must never run once per frame. Armed by screenUpdated(), and only while the bar is open.
    QTimer _searchTallyTimer;
    /// Whether the find bar is open. Two things read it: whether a tally is worth computing at all,
    /// and whether new output may auto-scroll the viewport back to the bottom -- the bar being open
    /// means the user is reading something they went looking for. @see outputFollowing.
    /// Atomic: written on the GUI thread, read on the parser thread.
    std::atomic<bool> _isSearchBarOpen { false };
    /// Whether the viewport was last moved to show a search match rather than by new output.
    ///
    /// The bar-closed half of the same rule @c _isSearchBarOpen carries: F3/Shift+F3 are bound to the
    /// Search match mode, which is "a pattern is set" and therefore outlives the bar, so a match can be
    /// stepped to with nothing on screen to say the user is searching. Set by the two
    /// Focus*SearchMatch actions before they step, and cleared by screenUpdated() the moment the
    /// viewport is back at the bottom -- so following the output again is all it takes to un-park it.
    /// Atomic for the same reason as above.
    std::atomic<bool> _searchMatchRevealed { false };
    /// Collapses repeat re-arm posts to at most one in flight, as _cursorMovedPostPending does.
    std::atomic_flag _searchTallyPostPending = ATOMIC_FLAG_INIT;

    /// Repoints renderBufferUpdated() at @p target (null: drop notifications) under _renderNotifyMutex.
    /// @param target The surface to forward to, or null.
    void setRenderNotifyTarget(DisplaySurface* target);

    /// Whether a display is attached, as any thread may ask it: through _renderNotifyTarget, not _display.
    /// @return True while a display is attached.
    [[nodiscard]] bool hasRenderNotifyTarget();

    /// Guards _renderNotifyTarget, the copy of _display that renderBufferUpdated() forwards to. That
    /// callback can run on a pool thread (the status-line command cache), so it cannot read _display
    /// itself. Lock order: the cache's mutex, then this one. Held only for the forward and the stores in
    /// attachDisplay()/detachDisplay()/~TerminalSession(); a surface's renderBufferUpdated() only posts to
    /// the GUI thread and takes no terminal or cache lock, so it cannot call back into the cache.
    /// A plain pointer under a mutex, rather than an atomic, because the lock is what keeps the surface
    /// alive for the duration of the forwarded call: a detach waits for an in-flight forward.
    /// Declared above _terminal so it outlives the cache's last callback.
    std::mutex _renderNotifyMutex;
    DisplaySurface* _renderNotifyTarget = nullptr; ///< Guarded by _renderNotifyMutex.

    /// Where a job on another thread (a follow gesture's path probe) hands its result back to this session,
    /// shared with the job: ~TerminalSession() withdraws it first, so a job that answers later posts nothing.
    std::shared_ptr<platform::PostTarget> _postTarget = std::make_shared<platform::PostTarget>(*this);

    /// The pane's status-line extensions, and what it keeps for them; null only without CONTOUR_EXTENSIONS.
    /// Made eagerly, with the session (R47), because the forwarder and the sink inside it must exist when the
    /// terminal is built; what costs is lazy: the runtime, its build thread, the engine, the workers and the
    /// foreground-process timer come only once the profile declares extensions. Until then it forwards to
    /// nothing, and every event hook of the terminal stays one untaken branch. A reload that declares some
    /// starts them here.
    ///
    /// Declared after _postTarget, which its callbacks post through, and before _terminal, which borrows its
    /// forwarder and sink: ~Terminal revokes the sink (no delivery reaches a dying terminal), then this
    /// destroys the runners -- none waits for its extension -- and the sink. ~TerminalSession holds no lock
    /// while the terminal goes (it releases _renderNotifyMutex in its body), so the revoke cannot deadlock on
    /// a delivery that takes it.
    ExtensionStatePtr _extensionState;

    vtbackend::Terminal _terminal;
    /// How the session ended while its pane stays, waiting for Restart or Close: the shell exited too
    /// early, the device never started, or the daemon connection went away; None while it runs (and for
    /// every other end, which closes the pane). It is also what makes onClosed() idempotent for those
    /// exits, which arrive from two callers (see onClosed()).
    ///
    /// Written on the GUI thread only -- onClosed() is always posted there, and start() runs there --
    /// under _onClosedMutex, which serializes onClosed() with terminate()/dismiss(). Read on the GUI
    /// thread WITHOUT the lock by the QML getters: a binding may re-read them from inside onClosed()'s
    /// locked prune, and the mutex is not recursive.
    EndReason _end = EndReason::None;
    /// What the footer names about _end: an exit code, a signal, a start failure. Guarded as _end is.
    std::string _endDetail;
    /// The page's lines when the end was announced, before the footer took any of them. GUI thread.
    std::optional<vtbackend::LineCount> _linesAtEnd;
    /// The rows the footer took, measured at the first page resize on the GUI thread after the end (the
    /// footer's own layout); none before. GUI thread: pageResized() may run on the parser thread too.
    std::optional<vtbackend::LineCount> _footerLines;
    DisplaySurface* _display = nullptr;

    std::atomic<bool> _terminating { false };

    /// Guards against piling up cursor-moved posts (IME rectangle update + accessible caret report).
    /// Set on the terminal thread when one is queued and cleared on the GUI thread when it runs, so a
    /// cursor that moves faster than the GUI thread drains its queue coalesces into one report rather
    /// than a backlog.
    std::atomic_flag _cursorMovedPostPending = ATOMIC_FLAG_INIT;
    std::thread::id _mainLoopThreadID {};
    std::unique_ptr<std::thread> _screenUpdateThread;

    // state vars
    //

    /// The cell the mouse cursor's shape was last decided for, in main-page rows.
    ///
    /// Not the pointer's position, which is the terminal's (Terminal::currentMouseGridPosition()): a press or
    /// a wheel notch moves that onto a new cell without deciding the shape, so the next move onto that cell
    /// must still decide it. Read by sendMouseMoveEvent()'s shape decision alone; @ref _isPointerShapeStale
    /// says when the shape no longer holds even for this cell.
    vtbackend::CellLocation _pointerShapeCell {};

    /// Whether the pointer was last seen over the gutter rather than over the grid.
    ///
    /// Kept here so the common case -- pointer over the grid -- can be answered without taking
    /// the terminal lock on every single motion event, while still clearing a hover that was set.
    bool _gutterHovered = false;

    /// A press taken away from the grid, whose release is owed to the same taker (@see PressOwner).
    struct OwedRelease
    {
        PressOwner owner = PressOwner::None;                          ///< Who took the press.
        vtbackend::MouseButton button = vtbackend::MouseButton::Left; ///< The button pressed.
    };

    /// This pane's press that the gutter or the sticky header took, if any. Per SESSION rather than per
    /// process: every pane and every window shares the GUI thread, so a press in one pane's gutter
    /// followed by a release delivered to another would otherwise swallow the second pane's release.
    OwedRelease _owedRelease {};

    /// The block a context menu opened over the sticky header or the gutter describes, while the press that
    /// opens it runs; zero otherwise, when the menu describes the cell under the pointer.
    vtbackend::CommandBlockId _contextMenuBlock {};

    /// Runs @p button's binding with @p modifiers for @p block, as over the block's own rows: a context menu
    /// it opens describes @p block. The sticky header's and the gutter's buttons, other than the left one.
    /// @param button The button pressed.
    /// @param modifiers The modifiers held, which pick its binding.
    /// @param block The block the press stands for.
    void runBindingForBlock(vtbackend::MouseButton button,
                            vtbackend::Modifiers modifiers,
                            vtbackend::CommandBlockId block);

    /// The bindings and terminal state a key route is decided in, read as the key arrives.
    [[nodiscard]] input::RouteContext keyRouteContext() const;

    /// sendKeyEvent(), with whether the platform's application modifier is held.
    void deliverKey(vtbackend::Key key,
                    vtbackend::KeyboardModifiers modifiers,
                    input::AppModifier appModifier,
                    vtbackend::KeyboardEventType eventType,
                    Timestamp now);

    /// sendCharEvent(), with whether the platform's application modifier is held.
    void deliverChar(char32_t value,
                     vtbackend::KeyIdentity keyIdentity,
                     vtbackend::KeyboardModifiers modifiers,
                     input::AppModifier appModifier,
                     vtbackend::KeyboardEventType eventType,
                     Timestamp now);

    /// Opens the menu of @p block at the pointer: what a click on its status mark in the gutter does.
    /// @param block The block.
    void openBlockMenu(vtbackend::CommandBlockId block);

    /// blockMenuState() for a record already found, with the terminal locked.
    /// @param block The block's record.
    /// @return The state.
    [[nodiscard]] command::BlockMenuState blockMenuStateLocked(vtbackend::CommandBlockRecord const& block);

    /// Opens the menu of @p block at @p anchor, given in this session's display's coordinates.
    /// @param block The block.
    /// @param anchor Where the menu opens; the pointer when absent.
    void openBlockMenuAt(vtbackend::CommandBlockId block, std::optional<QPointF> anchor);

    /// Runs @p action with @p block as the block a context menu it opens describes (_contextMenuBlock), and
    /// forgets it afterwards.
    /// @param block The block the sticky header's or the gutter's press stands for.
    /// @param action What the press runs.
    void withContextMenuBlock(vtbackend::CommandBlockId block, std::invocable auto&& action);

    /// Whether the mouse cursor shape must be re-decided on the next motion, even over the same cell.
    ///
    /// The move path changes the shape only when the pointer changes grid CELL, that being the only
    /// thing that can change its answer -- but the gutter sets the shape without going through
    /// it, and leaving the gutter lands the pointer back on the cell it came from. @see
    /// clearGutterHover(), which raises this.
    bool _isPointerShapeStale = false;

    /// The shape the application last asked for via `OSC 22`, or nullopt while it has asked for
    /// none. Recorded whether or not a display is attached: a session between displays -- a split
    /// hand-off, a tab whose display was released -- still has to hand the shape to whichever display
    /// attaches next, and writing it only from the lambda posted to the display dropped it entirely
    /// for the rest of the session.
    ///
    /// Atomic because it is now written on the parser thread (where `OSC 22` arrives) and read on the
    /// GUI thread in setDefaultCursor(). Caching it here rather than reading the pointer-shape stack
    /// back is still the point: that stack belongs to the parser thread.
    std::atomic<std::optional<input::MouseCursorShape>> _applicationPointerShape;
    /// The type of status display the configuration named when it was last applied; nothing before the first
    /// application. A reload or profile switch selects the type only where it changes this: a Set-Up change
    /// of the type (DEC STD 070 ch. 14 §3), which an unchanged field is not.
    std::optional<vtbackend::StatusDisplayType> _configuredStatusDisplayType;
    bool _allowKeyMappings = true;
    std::unique_ptr<platform::Audio> _audio;
    std::vector<int> _musicalNotesBuffer;

    /// The scrollable line count the historyLineCount property reports and its NOTIFY signal last
    /// carried. GUI thread only; see announceScrollableLineCount() for why the property cannot simply
    /// compute it.
    int _lastHistoryLineCount = 0;

    /// Everything the scrollbar's ticks are a function of -- the marks, as the terminal's revision of them
    /// says, and the rows they are spread over -- plus the track and what selects and colours them.
    /// Compared under the terminal lock, so a refresh that finds none of it moved neither copies the marks
    /// out nor wakes QML.
    struct ScrollbarMarksKey
    {
        uint64_t marksRevision = 0;                 ///< Terminal::scrollbarMarksRevision()
        int64_t visibleRowCount = 0;                ///< The rows the scrollbar spans
        int trackPixels = 0;                        ///< The track's height
        vtbackend::ScrollbarMarkSources sources {}; ///< The kinds drawn
        std::array<vtbackend::RGBColor, vtbackend::ScrollbarMarkKindList.size()> colors {}; ///< By kind

        [[nodiscard]] bool operator==(ScrollbarMarksKey const&) const noexcept = default;
    };

    /// What the scrollbarMarks / scrollbarMarkColors properties report. GUI thread only.
    QVariantList _scrollbarMarks;
    QVariantList _scrollbarMarkColors;

    /// The ticks _scrollbarMarks was built from, so a refresh that buckets the same ones wakes no binding.
    /// GUI thread only.
    std::vector<vtbackend::ScrollbarTick> _scrollbarTicks;

    /// The track's height in logical pixels, as the QML last reported it. GUI thread only.
    int _scrollbarMarkTrackPixels = 0;

    /// What marksAbove() was last computed from. Apart from ScrollbarMarksKey, because it does not depend on
    /// the track: the marks hold the bar before QML has published one. GUI thread only.
    struct MarksAboveKey
    {
        uint64_t marksRevision = 0;                 ///< Terminal::scrollbarMarksRevision()
        int64_t firstVisibleRow = 0;                ///< The viewport's top at the bottom: the scrollable rows
        vtbackend::ScrollbarMarkSources sources {}; ///< The kinds drawn

        [[nodiscard]] bool operator==(MarksAboveKey const&) const noexcept = default;
    };

    /// The key _marksAbove was computed from; nullopt before the first refresh. GUI thread only.
    std::optional<MarksAboveKey> _marksAboveKey;

    /// Whether a mark that holds an overlay scrollbar is above the bottom of the scrollback, as
    /// refreshScrollbarMarks() last computed it. GUI thread only.
    vtbackend::MarksAbove _marksAbove = vtbackend::MarksAbove::None;

    /// The visibility isScrollbarVisibleChanged last announced. Hidden to begin with: a new session has no
    /// history. GUI thread only.
    ScrollbarVisibility _announcedScrollbarVisibility = ScrollbarVisibility::Hidden;

    /// Whether the size indicator shows, from its first request until sizeIndicatorSettled(). GUI thread.
    SizeIndicatorBurst _sizeIndicatorBurst = SizeIndicatorBurst::Idle;

    /// What the size indicator reports during its burst. GUI thread.
    SizeIndicatorKind _sizeIndicatorKind = SizeIndicatorKind::PageSize;

    /// What the size indicator says. GUI thread.
    QString _sizeIndicatorText;

    /// The key the published ticks were built from; nullopt before the first refresh. GUI thread only.
    std::optional<ScrollbarMarksKey> _scrollbarMarksKey;

    /// The Grid::stableIdGeneration() the published ticks' target ids were read in: what a click on one hands
    /// Terminal::revealStableLineAtTop(), which refuses an id from another. GUI thread only.
    uint64_t _scrollbarTicksGeneration = 0;

    /// Fires refreshScrollbarMarks() a frame after the first request, so a burst of output costs one
    /// rebuild per frame rather than one per PTY read.
    QTimer _scrollbarMarksTimer;

    /// Collapses repeated requests to at most one post in flight, as _searchTallyPostPending does.
    std::atomic_flag _scrollbarMarksPostPending = ATOMIC_FLAG_INIT;

    struct CaptureBufferRequest
    {
        vtbackend::LineCount lines;
        vtbackend::CaptureLineMode mode;
    };

    /// Capture requests accepted but not yet answered, oldest first.
    ///
    /// A queue rather than one slot: a single slot silently dropped whichever request arrived while another
    /// was outstanding, and every dropped request is a client blocked forever -- the protocol has no way to
    /// say "no reply is coming". GUI thread only, so unlocked: requestCaptureBuffer(), a Terminal::Events
    /// hook raised on the parser thread, appends in the request it posts to the GUI thread, so a request and
    /// the question about it arrive in one step; the prompt and the executor read it there too.
    /// @see docs/vt-extensions/buffer-capture.md
    std::vector<CaptureBufferRequest> _pendingBufferCaptures;

    /// The font a program asked for, while its question waits. GUI thread only: setFontDef() writes it in the
    /// request it posts there.
    std::optional<vtbackend::FontDef> _pendingFontChange;

    /// The paste waiting for the user's verdict.
    std::optional<PasteRequest> _pendingPaste;

    /// The command line RerunCommand asked to run, while its dialog is up. Kept, not read again when the
    /// answer comes: the block's record may have gone by then, and what runs is what was shown.
    std::optional<vtbackend::CommandLineText> _pendingRerun;
    /// The path of the program a followed link names, while its dialog is up (followHyperlink()). Kept, not
    /// read again when the answer comes: what runs is what was shown. GUI thread only.
    std::optional<std::string> _pendingLinkedProgram;
    /// The switch a program asked for, while its dialog is up (askToSwitchWindow()). GUI thread only.
    std::optional<SwitchAsk> _pendingSwitch;
    /// What askToSwitchWindow() named the last question it asked; @see withdrawSwitchAsk().
    uint64_t _switchAsks = 0;
    /// The command a restart stopped in this shell, while its footer stands (noteInterruption()). GUI
    /// thread only.
    std::optional<vtbackend::CommandLineText> _interruption;
    /// Why the last Reconnect from this ended pane's footer failed; empty for none. GUI thread.
    std::string _reconnectFailure;
    /// Whether the shell had shown a prompt when the footer's buttons were last decided. GUI thread.
    window::ShellPromptPresence _interruptionPrompt = window::ShellPromptPresence::Absent;
    /// Whether an interruption stands, readable from the parser thread, which re-asks about the prompt on
    /// each screen update until it has appeared.
    std::atomic<bool> _isInterruptionStanding = false;
    /// Set while a re-ask is queued on the GUI thread, so one update's worth is one call, not one per read.
    std::atomic_flag _interruptionRefreshPosted;
    PermissionCache _rememberedPermissions;
    /// The answers to paste questions that stand for the session, by why the paste asked. GUI thread.
    std::map<PasteConcern, PermissionDecision> _rememberedPastes;
    /// The questions asked, one shown at a time. GUI thread.
    PermissionQueue _permissionQueue;
    /// @see pendingPermission. GUI thread.
    QVariantMap _pendingPermission;
    /// The id of the question at the front of _permissionQueue: a new one each time another question becomes
    /// the one to show. GUI thread.
    int _shownQuestionId = 0;
    /// The last question announced, so each is said once. GUI thread.
    int _announcedQuestionId = 0;
    /// Allow withheld after a re-presentation (RepresentedAllowHold): for which question, and until when.
    struct AllowHold
    {
        int questionId = 0;                    ///< The re-presented question's id.
        core::platform::SteadyTimePoint until; ///< When Allow is given back, on the terminal's steady clock.
    };
    /// @see AllowHold. Empty once given back. GUI thread.
    std::optional<AllowHold> _allowHold;
    std::unique_ptr<QThread> _exitWatcherThread;

    std::atomic<bool> _onClosedHandled = false;
    std::mutex _onClosedMutex;

    /// Set by terminate() before it closes the PTY: tells onClosed() (exit-watcher thread) that this
    /// close was deliberate (tab/pane/window close, at-exit dump) and must NOT be routed through the
    /// early-exit "shell terminated too quickly" notice, which exists only for shells dying on their
    /// own shortly after startup.
    std::atomic<bool> _terminationRequested = false;
    /// Whether a tab-strip refresh for this session's program status is queued on the GUI thread, so that
    /// a program reporting in a loop queues one. Set on the parser thread, cleared on the GUI thread.
    std::atomic<bool> _isProgramStatusRefreshPending = false;
    /// Whether a refreshDisplayWorkingDirectory() is queued on the GUI thread, so that OSC 7 and OSC 3008
    /// arriving together queue one. Set on the parser thread, cleared on the GUI thread.
    std::atomic<bool> _isWorkingDirectoryRefreshPending = false;
    /// @see getDisplayWorkingDirectory. GUI thread.
    QString _shownWorkingDirectory;
    /// @see getProgramStatus. GUI thread.
    window::TabBadgeKind _paneProgramStatus = window::TabBadgeKind::None;
    /// @see getProgramStatusText. GUI thread.
    QString _paneProgramStatusText;
    /// Asks the device which program is in front, once a second; exists only while someone follows it
    /// (@ref _processNameFollowers). GUI thread.
    std::unique_ptr<QTimer> _foregroundProcessTimer;
    /// Who follows the program in front. GUI thread.
    core::Flags<ProcessNameFollower> _processNameFollowers;
    /// The program in front, as the poll last read it. GUI thread.
    std::string _polledForegroundProcessName;

    /// What the shell-integration card shows. GUI thread.
    struct ShellIntegrationCardState
    {
        window::CardStage stage = window::CardStage::Hidden;
        config::ShellKind shell = config::ShellKind::Unknown;
        std::string rcDisplay {}; ///< The startup file as the user would say it, `~/.zshrc`.
        std::string line {};      ///< The line that would be added.
        std::string error {};     ///< Why the last install failed.
        /// Whether the shell's execution policy lets the file run; decides Confirm's note and primary.
        config::ProfileScripts scripts = config::ProfileScripts::Run;
    };

    /// Decides when the lack of OSC 133 marks is worth an offer. GUI thread.
    window::ShellIntegrationProbe _shellProbe;
    ShellIntegrationCardState _shellCard;

    /// Counts an unmodified Return the session is about to write to the PTY, and asks the manager to offer
    /// shell integration when the probe says so. GUI thread; takes the terminal lock briefly.
    void noteCommandEntered();

    /// Which shell this session runs, from the program in front of it; where none is named, from the
    /// profile's shell program, read as the spawn reads it (vtpty::invocationToRun()) -- but only for a pane
    /// a local daemon hosts (no process group of its own), or a local pane on a Windows shell host (which
    /// names no foreground process) whose profile opens no SSH session. Never in a window attached to another
    /// machine, and never on a POSIX host's local pane, where an empty name is a failed poll.
    ///
    /// Known limit: a pane of a local tmux server (control mode) is "hosted" the same way, and tmux runs its
    /// `default-shell` there, not the profile's. When the two differ, the card offers the profile's shell.
    /// The edit is still guarded, appended and local, so it is wrong rather than harmful; the answer would
    /// have to come from tmux (`#{pane_current_command}`).
    [[nodiscard]] config::ShellKind runningShell() const;

    /// @return The program the profile's shell spawns, read as the spawn reads it (`bash -l`, a path that
    /// holds
    ///         spaces): what names the shell where nothing reports a foreground process.
    [[nodiscard]] std::string spawnedProgram() const;

    /// @param pattern A window::CardStageRow text.
    /// @return It, filled in with the card's shell, startup file and line.
    [[nodiscard]] QString shellCardText(std::string_view pattern) const;

    /// Hides the card; emits shellIntegrationCardChanged() when it was showing. GUI thread.
    void hideShellIntegrationCard();
    /// The origins of the output gathered for the queued tab-badge notice, one bit per window::OutputOrigin;
    /// zero when none is queued (@see noteOutputForTab). Set on the parser thread, cleared on the GUI thread.
    std::atomic<uint8_t> _pendingOutputOrigins = 0;
    /// The terminal's mainDisplayOutputCount() when screenUpdated() last looked: a batch that leaves it where
    /// it was wrote to a status line alone, and raises no unseen-output mark. Parser thread only.
    uint64_t _notedMainDisplayOutput = 0;
    /// The origins of the bells gathered for the queued bell notice, like @ref _pendingOutputOrigins
    /// (@see noteBellForTab). Set on the parser thread, cleared on the GUI thread.
    std::atomic<uint8_t> _pendingBellOrigins = 0;
    /// Whether a ring of the bell is queued for the GUI thread (@see bell()): one at a time.
    enum class BellRing : uint8_t
    {
        None = 0,
        Pending,
    };
    std::atomic<BellRing> _bellRing = BellRing::None;
    /// The volume the queued ring sounds at: the latest bell's.
    std::atomic<float> _pendingBellVolume = 0.0f;

    /// @see noteTransportLost.
    std::atomic<bool> _transportLost = false;

    /// The finish notification this session has on the desktop: which block it reports and what
    /// withdraws it. At most one -- a newer finish replaces the older under the same identifier.
    /// Recorded on every platform, so withdrawal is uniform (a tray message's is a no-op).
    struct FinishNotice
    {
        vtbackend::CommandBlockId block {};                           ///< The block it reports.
        config::NotifyClearOn clearOn = config::NotifyClearOn::Focus; ///< What withdraws it.
    };
    std::optional<FinishNotice> _finishNotice;

    /// Whether gathering a block event must queue the call that hands the gathered events on.
    enum class BlockEventsCall : uint8_t
    {
        Queued = 0, ///< One is queued already, and takes this event along.
        Needed,     ///< None is: this event is the first since the last call.
    };

    /// Which records changed, as far as PendingBlockEvents keeps count.
    enum class ChangedRecords : uint8_t
    {
        None = 0, ///< No record changed.
        Listed,   ///< The records PendingBlockEvents::changed lists did.
        Unlisted, ///< More did than the list keeps: any record may have.
    };

    /// The command-block events the parser thread raised that the GUI thread has yet to handle. Gathered
    /// rather than queued one call apiece, so a flood of them -- a `cat` of a log replaying its OSC 133 --
    /// queues one call, and holds no more of them than the store holds records.
    struct PendingBlockEvents
    {
        std::deque<vtbackend::CommandBlockSummary> finished;  ///< Oldest first; the oldest go past the limit.
        std::vector<vtbackend::CommandBlockId> changed;       ///< Ascending, while ChangedRecords::Listed.
        ChangedRecords changedRecords = ChangedRecords::None; ///< How far @ref changed tells.
        vtbackend::CommandBlockId lastCommand {};             ///< As the newest change left the store.

        /// Gathers a finish.
        /// @param summary The finished block.
        /// @param limit The most finishes kept.
        /// @return Whether the call that hands the events on must be queued.
        [[nodiscard]] BlockEventsCall noteFinished(vtbackend::CommandBlockSummary const& summary,
                                                   size_t limit);

        /// Gathers a change.
        /// @param change The record that changed, and the newest command.
        /// @param limit The most changed records listed.
        /// @return Whether the call that hands the events on must be queued.
        [[nodiscard]] BlockEventsCall noteChanged(vtbackend::CommandBlockChange const& change, size_t limit);

        /// @return Whether nothing is gathered.
        [[nodiscard]] bool empty() const noexcept
        {
            return finished.empty() && changedRecords == ChangedRecords::None;
        }
    };

    /// Guards _pendingBlockEvents: the parser thread gathers, the GUI thread takes.
    std::mutex _pendingBlockEventsMutex;

    /// @see handlePendingBlockEvents
    PendingBlockEvents _pendingBlockEvents;

    /// The most finishes, and changed records, _pendingBlockEvents keeps: as many records as the terminal's
    /// store keeps, which is fixed with the terminal.
    size_t _pendingBlockEventsLimit =
        std::max(_terminal.settings().commandBlockLimits.maxRecords, size_t { 1 });

    /// How desktop notifications are raised. Never null: platform::makeDesktopNotifier() answers
    /// with a tray where there is no desktop to raise them on, so no #ifdef reaches this declaration and
    /// no call site has to check.
    std::unique_ptr<platform::Notifier> _desktopNotifier;
};

} // namespace contour::session

Q_DECLARE_INTERFACE(contour::session::TerminalSession, "org.contour.TerminalSession")
