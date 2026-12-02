// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <vtcontrol/EnumTable.hpp>

namespace vtcontrol
{

/// Marks a type as a record of the control API: a request, a reply, or a vocabulary struct. Phase 7c's
/// WIT renderer recognises API records by it.
template <typename T>
concept ApiRecord = requires { typename T::ApiRecordTag; };

/// A JSON document carried verbatim inside another: written as it stands, read as the exact text of one
/// value. What a reply holds when its shape is not a C++ struct -- a schema, an example.
struct RawJson
{
    std::string text {}; ///< The JSON text.

    [[nodiscard]] bool operator==(RawJson const&) const = default;
};

// {{{ Enums
/// Whether a new tab or pane takes the focus.
enum class FocusPolicy : uint8_t
{
    Take = 0,
    Keep,
};

template <>
struct EnumTable<FocusPolicy>
{
    static constexpr std::array Rows {
        EnumName { FocusPolicy::Take, "take" },
        EnumName { FocusPolicy::Keep, "keep" },
    };
};

/// Where a new tab goes.
enum class WorkspacePlacement : uint8_t
{
    Existing = 0,
    New,
};

template <>
struct EnumTable<WorkspacePlacement>
{
    static constexpr std::array Rows {
        EnumName { WorkspacePlacement::Existing, "existing" },
        EnumName { WorkspacePlacement::New, "new" },
    };
};

/// Where the new pane goes relative to the one split.
enum class SplitDirection : uint8_t
{
    Right = 0,
    Below,
};

template <>
struct EnumTable<SplitDirection>
{
    static constexpr std::array Rows {
        EnumName { SplitDirection::Right, "right" },
        EnumName { SplitDirection::Below, "below" },
    };
};

/// What `pane.send` waits for before it replies.
enum class SendWait : uint8_t
{
    None = 0,
    CommandFinished,
};

template <>
struct EnumTable<SendWait>
{
    static constexpr std::array Rows {
        EnumName { SendWait::None, "none" },
        EnumName { SendWait::CommandFinished, "commandFinished" },
    };
};

/// How far a command block has come.
enum class BlockState : uint8_t
{
    Prompting = 0,
    Running,
    Finished,
    Superseded,
};

template <>
struct EnumTable<BlockState>
{
    static constexpr std::array Rows {
        EnumName { BlockState::Prompting, "prompting" },
        EnumName { BlockState::Running, "running" },
        EnumName { BlockState::Finished, "finished" },
        EnumName { BlockState::Superseded, "superseded" },
    };
};

/// Which part of a block to read.
enum class BlockPart : uint8_t
{
    All = 0,
    Prompt,
    Output,
};

template <>
struct EnumTable<BlockPart>
{
    static constexpr std::array Rows {
        EnumName { BlockPart::All, "all" },
        EnumName { BlockPart::Prompt, "prompt" },
        EnumName { BlockPart::Output, "output" },
    };
};

/// Which end of a reply was cut to fit the reply cap.
enum class Truncation : uint8_t
{
    None = 0,
    Head,
};

template <>
struct EnumTable<Truncation>
{
    static constexpr std::array Rows {
        EnumName { Truncation::None, "none" },
        EnumName { Truncation::Head, "head" },
    };
};

/// What a program running in a pane says it is doing.
enum class ProgramState : uint8_t
{
    Idle = 0,
    Working,
    Done,
    Blocked,
    Error,
};

template <>
struct EnumTable<ProgramState>
{
    static constexpr std::array Rows {
        EnumName { ProgramState::Idle, "idle" },   EnumName { ProgramState::Working, "working" },
        EnumName { ProgramState::Done, "done" },   EnumName { ProgramState::Blocked, "blocked" },
        EnumName { ProgramState::Error, "error" },
    };
};

/// Why a program is blocked.
enum class BlockedKind : uint8_t
{
    None = 0,
    Permission,
    Question,
    Auth,
};

template <>
struct EnumTable<BlockedKind>
{
    static constexpr std::array Rows {
        EnumName { BlockedKind::None, "none" },
        EnumName { BlockedKind::Permission, "permission" },
        EnumName { BlockedKind::Question, "question" },
        EnumName { BlockedKind::Auth, "auth" },
    };
};

/// Why a program-status record changed.
enum class ProgramStatusReason : uint8_t
{
    Report = 0,
    Prompt,
    ProcessExit,
    Reset,
    Mirror,
    UserInput,
};

template <>
struct EnumTable<ProgramStatusReason>
{
    static constexpr std::array Rows {
        EnumName { ProgramStatusReason::Report, "report" },
        EnumName { ProgramStatusReason::Prompt, "prompt" },
        EnumName { ProgramStatusReason::ProcessExit, "processExit" },
        EnumName { ProgramStatusReason::Reset, "reset" },
        EnumName { ProgramStatusReason::Mirror, "mirror" },
        EnumName { ProgramStatusReason::UserInput, "userInput" },
    };
};

/// What a workspace's git HEAD names, as vtbackend::GitHeadKind does.
enum class GitHeadKind : uint8_t
{
    Branch = 0, ///< A local branch.
    Detached,   ///< A commit, named by its abbreviated object id.
    OtherRef,   ///< Any other ref: a remote-tracking branch, a tag.
};

template <>
struct EnumTable<GitHeadKind>
{
    static constexpr std::array Rows {
        EnumName { GitHeadKind::Branch, "branch" },
        EnumName { GitHeadKind::Detached, "detached" },
        EnumName { GitHeadKind::OtherRef, "otherRef" },
    };
};

// }}}

// {{{ Vocabulary records

/// A terminal size.
struct Size
{
    using ApiRecordTag = void;

    uint32_t columns = 0; ///< Width in cells.
    uint32_t lines = 0;   ///< Height in cells.
};

/// A cursor position; `line` is negative for history.
struct Position
{
    using ApiRecordTag = void;

    int32_t line = 0;    ///< Line, 0 being the top of the page.
    uint32_t column = 0; ///< Column, 0 being the leftmost.
};

/// One OSC 7501 program-status record of a pane.
struct ProgramStatusInfo
{
    using ApiRecordTag = void;

    std::string id {};                       ///< The record's id, scoped to its pane.
    ProgramState state = ProgramState::Idle; ///< What the program is doing.
    BlockedKind kind = BlockedKind::None;    ///< Why it is blocked, when `state` is `blocked`.
    std::optional<uint8_t> progress {};      ///< Percent done, when known.
    std::string app {};                      ///< The program's name.
    std::string title {};                    ///< A short title.
    std::string message {};                  ///< A longer message.
    std::string origin {}; ///< Who reported it: `program` (OSC 7501) or `integration` (`pane.reportStatus`).
    std::string
        since {}; ///< RFC 3339 UTC with milliseconds: when it last changed state or kind; empty when unset.
    uint32_t generation = 0; ///< Raised whenever the record is new or its state or kind changes; saturates.
};

/// A command block.
struct BlockInfo
{
    using ApiRecordTag = void;

    std::string id {};                        ///< `block:<pane-uuid>/<serial>`.
    std::string pane {};                      ///< The pane's id.
    BlockState state = BlockState::Prompting; ///< How far it has come.
    std::optional<std::string> command {};    ///< The command line, when known.
    std::optional<int32_t> exitCode {};       ///< The exit status, once finished.
    std::optional<std::string> cwd {};        ///< The working directory it ran in.
    std::optional<std::string> promptAt {};   ///< RFC 3339 UTC time the prompt started.
    std::optional<std::string> startedAt {};  ///< RFC 3339 UTC time the command started.
    std::optional<uint32_t> durationMs {};    ///< How long it ran, in milliseconds.
};

/// A pane: one hosted shell.
struct PaneInfo
{
    using ApiRecordTag = void;

    std::string id {};     ///< `pane:<uuid>`.
    std::string name {};   ///< The name the user gave it, or empty.
    std::string title {};  ///< The window title the shell set.
    std::string cwd {};    ///< The shell's working directory, or empty when unknown.
    bool isActive = false; ///< Whether it is its tab's active pane.
    Size size {};          ///< Its size in cells.
    std::vector<ProgramStatusInfo> programStatus {}; ///< Its OSC 7501 program-status records.
    /// Its newest finished command block, which says how the last command ended; absent while none has
    /// finished, and without the grant program status needs.
    std::optional<BlockInfo> lastFinished {};
};

/// A tab.
struct TabInfo
{
    using ApiRecordTag = void;

    std::string id {};              ///< `tab:<uuid>`.
    std::string name {};            ///< The name the user gave it, or empty.
    std::string title {};           ///< The tab's title.
    uint32_t position = 0;          ///< 1-based position within the workspace.
    bool isActive = false;          ///< Whether it is its workspace's active tab.
    std::vector<PaneInfo> panes {}; ///< Its panes.
};

/// A workspace's git repository: where its active pane's directory is.
struct WorkspaceGitInfo
{
    using ApiRecordTag = void;

    std::string branch {};                  ///< The branch or ref name, or a detached HEAD's short object id.
    GitHeadKind kind = GitHeadKind::Branch; ///< What `branch` names.
    std::optional<uint32_t> ahead {};       ///< Commits the branch has that its upstream has not, when known.
    std::optional<uint32_t> behind {};      ///< Commits its upstream has that the branch has not, when known.
};

/// A workspace.
struct WorkspaceInfo
{
    using ApiRecordTag = void;

    std::string id {};     ///< `workspace:<uuid>`.
    std::string name {};   ///< The name the user gave it, or empty.
    uint32_t position = 0; ///< 1-based position among the daemon's workspaces.
    /// The daemon's native protocol id, which a window follows it by, in decimal: the extension vocabulary
    /// has no 64-bit integers.
    std::string native {};
    /// `shown` (some window selects it) or `hidden` (none does).
    std::string visibility {};
    uint32_t clients = 0;         ///< How many windows select it now.
    std::vector<TabInfo> tabs {}; ///< Its tabs.
    /// Its git repository, as last looked up (on a directory change, a finished command and every 30 s,
    /// window or not); absent outside one, or before its active pane's directory is known.
    std::optional<WorkspaceGitInfo> git {};
};

// }}}
// {{{ Requests and replies

/// A reply that carries nothing.
struct EmptyReply
{
    using ApiRecordTag = void;
};

/// `daemon.info` request.
struct DaemonInfoRequest
{
    using ApiRecordTag = void;
};

/// `daemon.info` reply.
struct DaemonInfoReply
{
    using ApiRecordTag = void;

    std::string version {};       ///< The release version.
    uint32_t protocolVersion = 0; ///< The native protocol version.
    std::string platform {};      ///< The operating system.
    std::string hostname {};      ///< The host's name.
    uint32_t uptimeSeconds = 0;   ///< Seconds since the daemon started.
    /// The permissions this connection holds, by name (`read`, `screen`, `input`, `write`), in that order;
    /// empty when an older daemon does not report them.
    std::vector<std::string> grants {};
};

/// `daemon.upgrade` request.
struct DaemonUpgradeRequest
{
    using ApiRecordTag = void;

    /// A staged image of the daemon's store (`<release>-<fingerprint>`) to upgrade to; empty for the daemon's
    /// own installed executable, which a package upgrade replaced.
    std::string image {};
};

/// `daemon.upgrade` reply.
struct DaemonUpgradeReply
{
    using ApiRecordTag = void;

    bool started = false;     ///< Always true: the upgrade started (a refusal is an error). Wire field.
    std::string toRelease {}; ///< The release the daemon becomes.
};

/// `list` request.
struct ListRequest
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< Restrict to this workspace; empty for all.
};

/// `list` reply.
struct ListReply
{
    using ApiRecordTag = void;

    std::vector<WorkspaceInfo> workspaces {}; ///< The workspaces.
};

/// `tab.create` request.
struct CreateTabRequest
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The workspace; empty for the primary viewer's.
    WorkspacePlacement placement = WorkspacePlacement::Existing; ///< Existing workspace or a new one.
    std::string cwd {}; ///< Working directory; empty for the calling pane's, else the default.
    std::vector<std::string> command {};   ///< Program and arguments; empty for the shell.
    std::string name {};                   ///< Name for the new tab.
    FocusPolicy focus = FocusPolicy::Take; ///< Whether the new tab takes the focus.
};

/// `tab.create` reply.
struct CreateTabReply
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The workspace id.
    std::string tab {};       ///< The new tab's id.
    std::string pane {};      ///< The new tab's pane.
};

/// `pane.split` request.
struct SplitRequest
{
    using ApiRecordTag = void;

    std::string pane {};                              ///< The pane to split.
    SplitDirection direction = SplitDirection::Right; ///< Where the new pane goes.
    std::optional<uint8_t> ratioPercent {};           ///< Share of the old pane the new one gets, in percent.
    std::string cwd {};                               ///< Working directory; empty for the split pane's.
    std::vector<std::string> command {};              ///< Program and arguments; empty for the shell.
    std::string name {};                              ///< Name for the new pane.
    FocusPolicy focus = FocusPolicy::Take;            ///< Whether the new pane takes the focus.
};

/// `pane.split` reply.
struct SplitReply
{
    using ApiRecordTag = void;

    std::string tab {};  ///< The tab id.
    std::string pane {}; ///< The new pane's id.
};

/// `pane.send` request.
struct SendRequest
{
    using ApiRecordTag = void;

    std::string pane {};            ///< The pane.
    std::string text {};            ///< The bytes to type into it.
    SendWait wait = SendWait::None; ///< What to wait for.
};

/// `pane.send` reply.
struct SendReply
{
    using ApiRecordTag = void;

    std::optional<BlockInfo> block {}; ///< The block the text started, when it waited for one.
};

/// `pane.capture` request.
struct CaptureRequest
{
    using ApiRecordTag = void;

    std::string pane {}; ///< The pane.
    int32_t scrollback =
        0; ///< 0 the page only, N history lines above it, -1 all of it; below -1 is `BadRequest`.
};

/// `pane.capture` reply.
struct CaptureReply
{
    using ApiRecordTag = void;

    std::string pane {};                     ///< The pane's id.
    std::string text {};                     ///< The captured text.
    Truncation truncated = Truncation::None; ///< `head` when the start was cut to fit the reply cap.
    Position cursor {};                      ///< The cursor.
    Size size {};                            ///< The page size.
};

/// `pane.close` request.
struct ClosePaneRequest
{
    using ApiRecordTag = void;

    std::string pane {}; ///< The pane to close.
};

/// `tab.close` request.
struct CloseTabRequest
{
    using ApiRecordTag = void;

    std::string tab {}; ///< The tab to close.
};

/// `workspace.create` request.
struct CreateWorkspaceRequest
{
    using ApiRecordTag = void;

    std::string
        cwd {}; ///< Where the first pane starts, and what the default name comes from; empty for the default.
    std::string name {}; ///< The workspace's name; empty names it after its folder.
};

/// `workspace.create` reply.
struct CreateWorkspaceReply
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The new workspace's id.
    std::string tab {};       ///< Its first tab.
    std::string pane {};      ///< Its first pane.
};

/// `workspace.close` request.
struct CloseWorkspaceRequest
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The workspace to close, with all its tabs and panes.
};

/// `workspace.move` request.
struct MoveWorkspaceRequest
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The workspace to move.
    uint32_t toPosition = 0; ///< Where it goes, counted from 1 as `position` is in `workspace.list`; clamped.
                             ///< 0, which a missing key reads as, is refused.
};

/// `tab.move` request.
struct MoveTabRequest
{
    using ApiRecordTag = void;

    std::string tab {};         ///< The tab to move.
    std::string toWorkspace {}; ///< The workspace it moves into; may be the tab's own, which reorders it.
    uint32_t toPosition =
        0; ///< Its place among that workspace's tabs, counted from 1; clamped. 0 (a missing key) is refused.
};

/// Where `pane.move` takes a pane.
enum class PaneDestination : uint8_t
{
    Tab = 0,      ///< Into another tab, as a split beside its active pane.
    Workspace,    ///< Into a workspace, as a tab of its own.
    NewWorkspace, ///< Into a new workspace, as its only tab.
};

template <>
struct EnumTable<PaneDestination>
{
    static constexpr std::array Rows {
        EnumName { PaneDestination::Tab, "tab" },
        EnumName { PaneDestination::Workspace, "workspace" },
        EnumName { PaneDestination::NewWorkspace, "newWorkspace" },
    };
};

/// `pane.move` request.
struct MovePaneRequest
{
    using ApiRecordTag = void;

    std::string pane {};                       ///< The pane to move.
    PaneDestination to = PaneDestination::Tab; ///< Where it goes.
    std::string toTab {};                      ///< `tab`: the tab it joins; empty for the caller's.
    std::string toWorkspace {}; ///< `workspace`: the workspace it joins; empty for the caller's.
    /// `workspace`: its place among that workspace's tabs, counted from 1 and clamped, as `tab.move` counts;
    /// none (a missing key) is the end, and 0 is a bad request.
    std::optional<uint32_t> toPosition {};
};

/// `pane.move` reply: where the pane is now.
struct MovePaneReply
{
    using ApiRecordTag = void;

    std::string workspace {}; ///< The workspace holding it.
    std::string tab {};       ///< The tab holding it.
};

/// `workspace.switch` request: where one window should go.
struct SwitchWorkspaceRequest
{
    using ApiRecordTag = void;

    /// The workspace whose selecting window switches (the one focused last, when several select it). Absent:
    /// the caller's pane's workspace, and with no caller pane the window that raises for the daemon.
    std::optional<std::string> workspace {};
    std::string toName {};      ///< A local daemon, by name.
    std::string toHost {};      ///< A saved host or `ssh://` URL.
    std::string toWorkspace {}; ///< A workspace spec the window resolves against the target daemon.
};

/// `workspace.switch` reply.
struct SwitchWorkspaceReply
{
    using ApiRecordTag = void;

    /// `switched`, `focused` (another window already shows the target), `picker` (the window asked its
    /// user), `refused` (the window or its user declined) or `failed`.
    std::string outcome {};
    std::string detail {}; ///< A sentence for the user; empty on success.
};

/// `extension.list` request.
struct ExtensionListRequest
{
    using ApiRecordTag = void;
};

/// One line of a daemon extension's question.
struct ExtensionQuestionLine
{
    using ApiRecordTag = void;

    std::string text {}; ///< Plain text, guest text neutralized.
    uint8_t weight = 0;  ///< 1 when the line names something that can run commands, else 0.
};

/// The question a daemon extension waits on, as a window shows it.
struct ExtensionQuestion
{
    using ApiRecordTag = void;

    std::string title {};                        ///< The question's title.
    std::vector<ExtensionQuestionLine> lines {}; ///< Its lines, in order.
};

/// Where a daemon-scoped extension stands.
enum class ExtensionState : uint8_t
{
    Stopped = 0, ///< Not running; started when asked for.
    Pending,     ///< Waits for its grant in a Contour window.
    Denied,      ///< Was denied its grant.
    Running,     ///< Runs.
    Disabled,    ///< Faulted too often, and is not run again until restarted.
    Failed,      ///< Could not run; `problem` says why.
};

template <>
struct EnumTable<ExtensionState>
{
    static constexpr std::array Rows {
        EnumName { ExtensionState::Stopped, "stopped" },   EnumName { ExtensionState::Pending, "pending" },
        EnumName { ExtensionState::Denied, "denied" },     EnumName { ExtensionState::Running, "running" },
        EnumName { ExtensionState::Disabled, "disabled" }, EnumName { ExtensionState::Failed, "failed" },
    };
};

/// @param wire A state as `extension.list` and `extension.status` spell it.
/// @return Its enumerator; nothing for a spelling this client has no name for (a newer daemon's), which a
///         reader prints as it came.
[[nodiscard]] constexpr std::optional<ExtensionState> extensionStateOf(std::string_view wire) noexcept
{
    return enumFromName<ExtensionState>(wire);
}

/// One daemon-scoped extension.
struct ExtensionInfo
{
    using ApiRecordTag = void;

    std::string name {}; ///< What the daemon's configuration calls it.
    /// Where it stands, as spelled on the wire (extensionStateOf() names it), kept as text so that a state a
    /// newer daemon adds is read, not refused.
    std::string state {};
    std::string grantDigest {}; ///< What its grant is recorded for: its manifest and resolved roots.
    std::optional<ExtensionQuestion> question {}; ///< Its question, while it is pending.
};

/// `extension.list` reply.
struct ExtensionListReply
{
    using ApiRecordTag = void;

    std::vector<ExtensionInfo> extensions {}; ///< In the configuration's order.
};

/// `extension.grant` request: ask the windows again. It grants nothing itself.
struct ExtensionGrantRequest
{
    using ApiRecordTag = void;

    std::string name {}; ///< The extension.
};

/// `extension.grant` reply.
struct ExtensionGrantReply
{
    using ApiRecordTag = void;

    bool asked =
        false; ///< Always true: the question was sent again (nothing pending is an error). Wire field.
    uint32_t windows = 0; ///< How many windows that can answer it were sent it.
};

/// `extension.revoke` request.
struct ExtensionRevokeRequest
{
    using ApiRecordTag = void;

    std::string name {}; ///< The extension.
};

/// `extension.revoke` reply.
struct ExtensionRevokeReply
{
    using ApiRecordTag = void;

    bool revoked = false; ///< Always true: the answer is forgotten and the extension stopped. Wire field.
};

/// `extension.status` request.
struct ExtensionStatusRequest
{
    using ApiRecordTag = void;

    std::string name {}; ///< The extension.
};

/// `extension.status` reply: what a daemon extension last published of itself (`summary-set`).
struct ExtensionStatusReply
{
    using ApiRecordTag = void;

    std::string name {};    ///< The extension.
    std::string state {};   ///< As `extension.list` names it.
    std::string summary {}; ///< Its one-line summary, neutralized; empty before the first.
    std::string
        detail {}; ///< Its longer text, neutralized, `\n` between its lines; at most 16 KiB as published.
    std::string problem {};   ///< Why it could not run, neutralized, while it is `failed`; empty otherwise.
    std::string lastFault {}; ///< Its latest fault, neutralized, one line; empty if its run never faulted.
};

/// `object.rename` request.
struct ObjectRenameRequest
{
    using ApiRecordTag = void;

    std::string object {}; ///< `<kind>:<target>`, e.g. `pane:logs`.
    std::string name {};   ///< The new name; empty clears it.
};

/// `pane.reportStatus` request: an integration (a coding agent's hook, say) states what a pane's program is
/// doing. The record is the integration's own, apart from the program's OSC 7501 records.
struct ReportStatusRequest
{
    using ApiRecordTag = void;

    std::string pane {};                ///< Target pane; empty = caller's pane.
    std::string integration {};         ///< Integration id: [a-z0-9-]{1,32}; becomes the record id.
    std::string state {};               ///< idle | working | done | blocked | error
    std::string kind {};                ///< none | permission | question | auth (blocked only); empty = none.
    std::string title {};               ///< Optional.
    std::string message {};             ///< Optional reason line; sanitized server-side.
    std::optional<uint8_t> progress {}; ///< Percent done, 0..100, for the states that take one.
};

/// `pane.clearStatus` request: removes the integration's own record.
struct ClearStatusRequest
{
    using ApiRecordTag = void;

    std::string pane {};        ///< Target pane; empty = caller's pane.
    std::string integration {}; ///< Integration id whose record to remove.
};

/// `block.list` request.
struct BlockListRequest
{
    using ApiRecordTag = void;

    std::string pane {}; ///< The pane.
    uint32_t limit = 20; ///< At most this many blocks, newest first.
};

/// `block.list` reply.
struct BlockListReply
{
    using ApiRecordTag = void;

    std::string pane {};              ///< The pane's id.
    std::vector<BlockInfo> blocks {}; ///< The blocks.
};

/// `block.read` request.
struct BlockReadRequest
{
    using ApiRecordTag = void;

    std::string block {};            ///< The block; empty for the last finished one in `pane`.
    std::string pane {};             ///< The pane, when `block` is empty.
    BlockPart part = BlockPart::All; ///< Which part to read.
};

/// `block.read` reply.
struct BlockReadReply
{
    using ApiRecordTag = void;

    BlockInfo block {};                      ///< The block.
    std::string prompt {};                   ///< Its prompt text.
    std::string output {};                   ///< Its output text.
    Truncation truncated = Truncation::None; ///< `head` when the start was cut to fit the reply cap.
};

/// `block.wait` request.
struct WaitRequest
{
    using ApiRecordTag = void;

    std::string block {}; ///< The block to wait for; empty for the next one to finish in `pane`.
    std::string pane {};  ///< The pane, when `block` is empty.
};

/// `block.wait` reply.
struct WaitReply
{
    using ApiRecordTag = void;

    std::optional<BlockInfo> block {}; ///< The finished block.
};

/// `events.subscribe` request.
struct SubscribeRequest
{
    using ApiRecordTag = void;

    std::vector<std::string> kinds {}; ///< Event names; empty for all.
    std::string pane {};               ///< Restrict to this pane; empty for all.
};

/// `events.subscribe` reply.
struct SubscribeReply
{
    using ApiRecordTag = void;

    uint32_t subscription = 0; ///< The subscription's id.
};

/// `events.unsubscribe` request.
struct UnsubscribeRequest
{
    using ApiRecordTag = void;

    uint32_t subscription = 0; ///< The subscription to end.
};

/// `api.list` request.
struct ApiListRequest
{
    using ApiRecordTag = void;
};

/// One method or event in `api.list`.
struct ApiEntry
{
    using ApiRecordTag = void;

    std::string name {};    ///< Its name.
    std::string summary {}; ///< A one-line summary.
};

/// `api.list` reply.
struct ApiListReply
{
    using ApiRecordTag = void;

    std::vector<ApiEntry> methods {}; ///< The methods.
    std::vector<ApiEntry> events {};  ///< The events.
};

/// `api.describe` request.
struct ApiDescribeRequest
{
    using ApiRecordTag = void;

    std::string name {}; ///< The method or event.
};

/// `api.describe` reply.
struct ApiDescription
{
    using ApiRecordTag = void;

    std::string name {};        ///< Its name.
    std::string summary {};     ///< A one-line summary.
    RawJson inputSchema {};     ///< JSON Schema of the request.
    RawJson outputSchema {};    ///< JSON Schema of the reply.
    RawJson requestExample {};  ///< An example request.
    RawJson responseExample {}; ///< An example reply.
};

// }}}

} // namespace vtcontrol
