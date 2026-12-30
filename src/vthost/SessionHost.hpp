// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// `SessionHost` — the daemon-side owner of terminal sessions.
///
/// This is the second consumer the vtworkspace model was designed for (see
/// vtworkspace/ModelEvents.h): where the Qt GUI maps a SessionId to a TerminalSession,
/// the host maps it to an owned {Pty, Terminal} pair pumped by a dedicated
/// thread, exactly like the GUI's per-session Terminal::mainLoop split.
///
/// Threading: the vtworkspace::SessionModel and all SessionHost methods are confined
/// to the event-loop thread. Session pump threads never touch the model — they
/// marshal completion (PTY closed) through EventLoop::post().

#include <vtbackend/core/ClipboardTarget.hpp>
#include <vtbackend/core/TerminalContext.hpp>
#include <vtbackend/graphics/KittyMediumSource.hpp>
#include <vtbackend/screen/GitHead.hpp>
#include <vtbackend/screen/Settings.hpp>
#include <vtbackend/screen/Terminal.hpp>
#include <vtbackend/screen/TerminalClocks.hpp>
#include <vtbackend/state/TerminalState.hpp>

#include <vtpty/ChannelPty.hpp>
#include <vtpty/ImageSize.hpp>
#include <vtpty/PageSize.hpp>
#include <vtpty/Process.hpp>
#include <vtpty/Pty.hpp>

#include <core/Environment.hpp>
#include <core/async/ThreadPoolExecutor.hpp>
#include <core/net/DeadlineTimer.hpp>
#include <core/net/EventLoop.hpp>
#include <core/platform/Clock.hpp>
#include <core/platform/FileSystem.hpp>
#include <core/platform/NativeFileSystem.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <vtcontrol/Uuid.hpp>
// Part of this header's contract, not an implementation detail: the settings a host is constructed
// with — and any a SessionSpawnRequest carries — are normalized through hostedSessionSettings.
#include <vthost/CarriedDelivery.hpp>
#include <vthost/CellPixelBounds.hpp>
#include <vthost/ClientSizePolicy.hpp>
#include <vthost/CommandInterruption.hpp>
#include <vthost/ConnectionId.hpp>
#include <vthost/ConnectionWorkspaces.hpp>
#include <vthost/ConsentTicket.hpp>
#include <vthost/ExtensionActions.hpp>
#include <vthost/ExtensionHosting.hpp>
#include <vthost/HistorySeed.hpp>
#include <vthost/NodeMove.hpp>
#include <vthost/ObjectRegistry.hpp>
#include <vthost/OwnedPaneStore.hpp>
#include <vthost/OwnedPanes.hpp>
#include <vthost/PermissionWire.hpp>
#include <vthost/ProfileCatalog.hpp>
#include <vthost/RestoredCounts.hpp>
#include <vthost/ServedSessions.hpp>
#include <vthost/SessionEnd.hpp>
#include <vthost/SessionSettings.hpp>
#include <vthost/SessionSnapshot.hpp>
#include <vthost/SessionSnapshotStore.hpp>
#include <vthost/TabMerge.hpp>
#include <vthost/ViewRouting.hpp>
#include <vthost/WorkspaceGit.hpp>
#include <vthost/WorkspaceVisibility.hpp>
#include <vthost/handover/HandoverCodec.hpp>
#include <vthost/handover/HandoverImage.hpp>
#include <vthost/proto/Pdu.hpp>
#include <vthost/proto/ReconnectCeiling.hpp>
#include <vtworkspace/LayoutTree.hpp>
#include <vtworkspace/ModelEvents.hpp>
#include <vtworkspace/SessionModel.hpp>

// Only named by reference and pointer here; vtcontrol/ControlApi.hpp defines it.
namespace vtcontrol
{
class ControlApi;
}

namespace vthost
{

/// Creates the backing PTY for one new session. Production spawns the user's shell (or the
/// override, when a caller names one) over a real PTY (vtpty::Process); tests inject a MockPty
/// factory. The override, when engaged, replaces the daemon's configured program/arguments
/// (only when a program is actually named) and/or working directory — see
/// @ref SessionSpawnRequest::commandOverride and Daemon.cpp's makeShellPtyFactory for the exact
/// overlay rule, which mirrors AppSessionFactory::createPty's for a local session.
using PtyFactory = std::function<std::unique_ptr<vtpty::Pty>(
    vtbackend::PageSize, std::optional<vtpty::Process::ExecInfo> const& commandOverride)>;

/// Creates the backing PTY of a session a host profile was resolved for: the profile's whole shell (a layout
/// pane's command and directory already laid over it), under the profile's own sandbox policy.
/// @see SessionHostConfig::profilePtys
using ProfilePtyFactory = std::function<std::unique_ptr<vtpty::Pty>(
    vtbackend::PageSize, vtpty::Process::ExecInfo const& shell, SandboxEscape sandbox)>;

/// Whether a resize request actually moved a grid.
///
/// Reported rather than re-derived by the caller because only the terminal knows: a request
/// is clamped before it is applied (@see vtbackend::Terminal::clampedTotalPageSize), so a
/// size that differs from the current one can still land on it. Two places deciding this
/// independently is exactly how they come to disagree.
enum class SizeChange : bool
{
    Unchanged, ///< The grid already had this size; nothing was resized.
    Applied,   ///< The grid moved; mirrors of it are now stale.
};

/// Whether the daemon's cell size moved when it was last decided (@see SessionHost::cellPixelSize).
enum class CellChange : uint8_t
{
    Unchanged = 0, ///< The cell size stayed; no terminal needs it pushed.
    Moved,         ///< The cell size moved; terminals whose grid stayed must be told.
};

/// Why the host performed no engine operation a client asked for.
enum class OperationError : uint8_t
{
    UnknownSession = 0, ///< No hosted session has that id: it exited, or never existed.
    UnknownOperation,   ///< The operation is not one this host knows, as from a newer client.
    Served,             ///< It would write to a served session's grid, which only its extension draws.
};

/// Why the host closed no workspace.
enum class WorkspaceCloseError : uint8_t
{
    UnknownWorkspace = 0, ///< No workspace of the host has that id.
    LastWorkspace,        ///< It is the host's only workspace, which is never closed.
};

/// @param error The failure.
/// @return A lower-case phrase for a log line.
[[nodiscard]] constexpr std::string_view describe(WorkspaceCloseError error) noexcept
{
    switch (error)
    {
        case WorkspaceCloseError::UnknownWorkspace: return "there is no such workspace";
        case WorkspaceCloseError::LastWorkspace: return "the last workspace cannot be closed";
    }
    return "unknown error";
}

/// Why the host split no pane.
enum class SplitError : uint8_t
{
    UnknownTab = 0, ///< No tab of the host has that id.
    Served,         ///< The tab's active pane is served by an extension, and a served tab stays whole.
    SpawnFailed,    ///< The new pane's session could not be spawned.
};

/// @param error The failure.
/// @return A lower-case phrase for a log line.
[[nodiscard]] constexpr std::string_view describe(SplitError error) noexcept
{
    switch (error)
    {
        case SplitError::UnknownTab: return "unknown tab";
        case SplitError::Served: return "an extension serves the pane, which cannot be split";
        case SplitError::SpawnFailed: return "the new pane's session could not be spawned";
    }
    return "unknown error";
}

/// @param error The failure.
/// @return A lower-case phrase for a log line.
[[nodiscard]] constexpr std::string_view describe(OperationError error) noexcept
{
    switch (error)
    {
        case OperationError::UnknownSession: return "unknown session";
        case OperationError::UnknownOperation: return "unknown operation";
        case OperationError::Served: return "an extension draws the session";
    }
    return "unknown error";
}

/// A command block of a hosted session finished with a reported end.
struct CommandBlockFinishedSignal
{
    vtbackend::CommandBlockSummary summary; ///< What the terminal announced.
};

/// What a command block's record says changed: it started, finished, or a newer prompt superseded it.
struct CommandBlockChangedSignal
{
    vtbackend::CommandBlockId id; ///< The block whose record changed.
};

/// The application set the window title.
struct TitleChangedSignal
{
    std::string title; ///< The new title, as the application wrote it.
};

/// The directory a pane is shown in moved (@see SessionHost::shownWorkingDirectoryOf). Raised by the terminal
/// as the shell reports one (OSC 7) or enters a context (OSC 3008), and polled from the process where neither
/// reports; the host tells its subscribers only when the directory shown differs from the one told before.
struct WorkingDirectoryChangedSignal
{
};

/// Where the directory a pane is shown in comes from.
enum class ShownDirectorySource : uint8_t
{
    None = 0, ///< Unknown: nothing reported one, and the process said none.
    Reported, ///< The shell reported it (OSC 3008 or OSC 7), on whichever host.
    Process,  ///< The pane's process, asked: nothing reported one.
};

/// The directory a pane is shown in, and where it comes from.
struct ShownDirectory
{
    std::string path;                                         ///< UTF-8; empty for none.
    ShownDirectorySource source = ShownDirectorySource::None; ///< Where @ref path comes from.
    /// Whether @ref path names the daemon's own machine: a process's directory always does, a reported one as
    /// its OSC 7 / OSC 3008 context says. Part of equality, so the same path from another machine is a move.
    vtbackend::ContextLocality locality = vtbackend::ContextLocality::Unknown;

    bool operator==(ShownDirectory const&) const = default;
};

/// The session's program-status records (OSC 7501) changed; the records are read back under the lock.
struct ProgramStatusChangedSignal
{
    vtbackend::ProgramStatusReason reason = vtbackend::ProgramStatusReason::Report; ///< Why they changed.
};

/// How often the host looks the git state of its workspaces up again, while a window follows the daemon: a
/// change a shell reports (a directory, a finished command) is looked up at once, so this only catches what
/// no report tells, such as a fetch or a commit made elsewhere.
inline constexpr auto WorkspaceGitPollInterval = std::chrono::seconds { 30 };

/// A workspace's git state changed: it is in another branch, ahead or behind by another count, or left its
/// repository. Unlike a SessionSignal it is of a workspace, not of a session.
struct WorkspaceGitChangedSignal
{
    vtworkspace::WorkspaceId workspace {}; ///< The workspace.
    std::optional<GitInfo> git {};         ///< Its state now; nullopt when it is in no repository.
};

/// One terminal event a hosted session forwards to the host beyond the bell and notifications: a value copy,
/// made on the parser thread without reading terminal state, which the host marshals to the loop. A further
/// mirrored event is one more alternative here, not another callback.
using SessionSignal = std::variant<CommandBlockFinishedSignal,
                                   CommandBlockChangedSignal,
                                   TitleChangedSignal,
                                   WorkingDirectoryChangedSignal,
                                   ProgramStatusChangedSignal>;

/// What a hosted session hands a SessionSignal on through. Invoked on the PARSER thread with the terminal's
/// state mutex held: it must neither block nor read terminal state (the host posts it to the loop).
using SessionSignalCallback = std::function<void(SessionSignal)>;

/// How an attached connection ended, as the host takes it.
enum class DetachKind : uint8_t
{
    Dropped = 0, ///< Lost with no word: the window is reconnecting, so its workspace is held for a while.
    Closed,      ///< Ended on purpose (the client said Goodbye): its workspace is free at once.
};

/// Observer of the hosted sessions' output streams. Every callback fires on the loop thread; any
/// number of observers may subscribe concurrently, so no observer ever silences another by
/// connecting or disconnecting.
///
/// Mostly one per attached client — but NOT only: the daemon itself subscribes a single
/// LastSessionWatcher for `sessionClosed`, so the subscriber count is not a client count.
/// Whether a daemon-scoped extension's question is sent to a connection that was already sent it.
enum class ConsentOffer : uint8_t
{
    IfNotSent = 0, ///< Only to one not sent it yet: the question opened, or a client attached.
    Again,         ///< To every one that can answer: `contour extension grant` asks again.
};

/// Whether an observer sent a daemon-scoped extension's question.
enum class ConsentDelivery : uint8_t
{
    NotSent = 0, ///< It cannot ask a user, or already did.
    Sent,        ///< It sent it to a window.
};

class SessionStreamEvents
{
  public:
    virtual ~SessionStreamEvents() = default;

    /// @return Whether the observer shows sessions' screens, as a client does: only while one does is the
    ///         indicator row that sessions' extensions draw repainted, and one subscribing is handed it
    ///         current.
    ///         A tmux control-mode observer (tmux::ControlSession) keeps the default, so counts as a client
    ///         for repaints although it shows no indicator row.
    [[nodiscard]] virtual bool mirrorsScreens() const noexcept { return true; }

    /// @return The workspace whose sessions' screens the observer mirrors; 0 for none. Only a client attached
    ///         through SessionHost::noteClientAttached selects one, so the default says none.
    [[nodiscard]] virtual uint64_t selectedWorkspace() const noexcept { return 0; }

    /// @return The connection this observer is. Meaningful only for an observer attached through
    ///         SessionHost::noteClientAttached; the default is an empty id.
    [[nodiscard]] virtual ConnectionId connectionId() const { return {}; }

    /// @return Whether the observer is a window that selects one workspace and reports its focus, as a client
    ///         sharing Capability::DaemonFollow is: only such a one takes part in deciding which window
    ///         rings, lands a clipboard write or is asked to switch (SessionHost::connectionViews()), for
    ///         only it is told.
    [[nodiscard]] virtual bool followsDaemon() const noexcept { return false; }

    /// @return Whether the observer's window can be asked to switch (SwitchRequest), as the client offered
    ///         Capability::WorkspaceSwitch. Only an attached native client does.
    [[nodiscard]] virtual bool canSwitch() const noexcept { return false; }

    /// Asks the observer's window to switch (sends the SwitchRequest). Only called when canSwitch().
    /// @param request What to ask.
    virtual void requestSwitch(proto::SwitchRequest const& /*request*/) {}

    /// @p session processed new output — the delta/notification trigger.
    virtual void sessionScreenUpdated(vtworkspace::SessionId /*session*/) {}

    /// A raw PTY output chunk of @p session BEFORE the parser consumed it —
    /// the control-mode %output byte tap.
    virtual void sessionOutput(vtworkspace::SessionId /*session*/, std::string const& /*bytes*/) {}

    /// @p session was destroyed (its shell exited); fires after the host removed
    /// it. Observers holding per-session state must drop it here, or it leaks for
    /// the connection's whole lifetime.
    virtual void sessionClosed(vtworkspace::SessionId /*session*/) {}

    /// @p session is about to be reported closed, for @p cause. Fires once, on the loop thread, right before
    /// sessionClosed().
    virtual void sessionEnded(vtworkspace::SessionId /*session*/, SessionEnd /*cause*/) {}

    /// @p session is about to be destroyed: fires before the host prunes its pane from the model, the last
    /// moment its tab and workspace can be named, and is always followed by sessionClosed() for it.
    virtual void sessionClosing(vtworkspace::SessionId /*session*/) {}

    /// @p session's grid changed size, and the resize has already been applied.
    ///
    /// This exists because a resize is the one state change that reaches EVERY observer while
    /// being requested by only one: `vtbackend::Terminal::resizeScreen` raises no screen update, so
    /// a client that did not ask for the resize learns nothing until the session next produces
    /// output — and until then renders the old grid. Announcing it from the host (rather than from
    /// the connection that received the request) is what makes every path that moves a grid —
    /// a client-area re-projection, a per-pane refinement, a layout change — announce it once.
    ///
    /// Fires with the terminal lock RELEASED, because an observer will take it to snapshot.
    virtual void sessionResized(vtworkspace::SessionId /*session*/) {}

    /// The daemon decided whether this connection's window rings and raises for bells and notifications, as
    /// the most recently focused window does. Fires on the connection whose role changed, once per change.
    /// @param role The role the connection has now.
    virtual void raiseRoleChanged(proto::RaiseRole /*role*/) {}

    /// A workspace's git state changed. Fires on the loop thread, only for a host given WorkspaceGitServices.
    /// @param signal Which workspace, and its state now.
    virtual void workspaceGitChanged(WorkspaceGitChangedSignal const& /*signal*/) {}

    /// @p session rang the bell (BEL).
    virtual void sessionBell(vtworkspace::SessionId /*session*/) {}

    /// @p session raised @p signal: a command block finished or changed, its title or working directory
    /// changed. Fires on the loop thread, after the parser thread raised it; the session may have printed
    /// more since, so an observer reading terminal state reads what is there now.
    virtual void sessionSignal(vtworkspace::SessionId /*session*/, SessionSignal const& /*signal*/) {}

    /// @p session raised a desktop notification (OSC 9 / OSC 777 / OSC 99).
    /// @p occasion is what an OSC 99 notification's `o=` stated, or nullopt for OSC 9 / OSC 777.
    virtual void sessionNotify(vtworkspace::SessionId /*session*/,
                               std::string const& /*title*/,
                               std::string const& /*body*/,
                               std::optional<vtbackend::DisplayOccasion> /*occasion*/)
    {
    }

    /// @p session wrote the clipboard (OSC 52); @p data is the raw, decoded text, @p targets where it lands.
    /// The daemon forwards it unconditionally — the CLIENT applies its own
    /// clipboard-write permission, and skips a target its desktop has not got.
    virtual void sessionCopyToClipboard(vtworkspace::SessionId /*session*/,
                                        std::string const& /*data*/,
                                        vtbackend::ClipboardTargets /*targets*/)
    {
    }

    /// A status-line extension of @p session asks whether it may run its declared commands. Fires once per
    /// question while it stays open: a client attaching later is asked through
    /// SessionHost::pendingPermissionRequests() instead.
    virtual void sessionPermissionRequested(vtworkspace::SessionId /*session*/,
                                            proto::PermissionRequest const& /*request*/)
    {
    }

    /// A daemon-scoped extension waits for its user's grant: an observer that can ask a user in a window
    /// sends @p request. A client attaching later is asked through
    /// SessionHost::pendingDaemonExtensionRequests() instead.
    /// @param request The question.
    /// @param offer Whether one already sent to this observer is sent again (`contour extension grant`).
    /// @return Sent if the observer sent it.
    [[nodiscard]] virtual ConsentDelivery daemonExtensionRequested(
        proto::ExtensionPermissionRequest const& /*request*/, ConsentOffer /*offer*/)
    {
        return ConsentDelivery::NotSent;
    }

    /// A daemon-scoped extension's question was answered: an observer that sent it closes it.
    virtual void daemonExtensionSettled(proto::ExtensionPermissionSettled const& /*settled*/) {}

    /// What the palette shows of the daemon-scoped extensions changed: an observer with a palette sends
    /// @p presence, the whole set. A client attaching later is sent SessionHost::extensionPresence() instead.
    virtual void extensionPresenceChanged(proto::ExtensionPresence const& /*presence*/) {}

    /// A daemon-scoped extension revealed its served tab, which the daemon activated: the observer's window
    /// raises itself and focuses @p session's pane (sends RevealPane, to a client with a palette).
    virtual void revealPane(vtworkspace::SessionId /*session*/) {}

    /// @return Whether the observer's client opens a web link on its own machine
    /// (proto::Capability::UrlOpen):
    ///         only then is it sent openUrl().
    [[nodiscard]] virtual LinkOpening linkOpening() const noexcept { return LinkOpening::Unable; }

    /// A daemon-scoped extension asked the observer's window to open @p url, just after its user typed or
    /// clicked into the extension's tab there (sends OpenUrl, to a client that opens links).
    virtual void openUrl(std::string_view /*url*/) {}
};

/// What a hosted session hands a desktop notification on as: its title, its body, and the occasion
/// an OSC 99 notification stated -- nullopt for OSC 9 / OSC 777, which state none.
using SessionNotifyCallback =
    std::function<void(std::string, std::string, std::optional<vtbackend::DisplayOccasion>)>;

/// What a hosted session hands a clipboard write (OSC 52) on as: the decoded text, and where it lands.
using SessionClipboardCallback = std::function<void(std::string, vtbackend::ClipboardTargets)>;

/// A hosted session's status-line extensions, as its host hands them to it.
struct HostedSessionExtensions
{
    /// The session's extensions; null for none, which builds its terminal without any.
    std::unique_ptr<ISessionExtensions> extensions {};
    /// An extension published a frame. Invoked on the extension's WORKER, holding no lock: it must not
    /// block, and touches no session state (the host marshals it onto the loop).
    std::function<void()> onPublished {};
    /// The extensions began or stopped following the foreground process, as a frame they published shows --
    /// what they follow is known only once they have loaded. Invoked on the extension's WORKER, holding no
    /// lock, and only on such a change: it must not block (the host marshals it onto the loop).
    std::function<void()> onForegroundFollowingChanged {};
    /// What the session's `{DaemonExtension}` items read; null without daemon-scoped extensions. Outlives the
    /// session.
    vtbackend::IDaemonExtensionSummaries const* daemonSummaries = nullptr;
};

/// Why a hosted session could not be quiesced.
enum class QuiesceError : uint8_t
{
    /// Its child has not set its terminal up yet, which flushes away input written before it: nothing written
    /// in that workspace could be carried. @see vtpty::Process::spawnProgress(). The session is left as it
    /// was, and a later quiesce() can succeed.
    SpawnInProgress,
    /// The escape sequence in flight outgrew what a capture keeps of it (Settings::inFlightTailLimit). The
    /// session is left as it was, and a later quiesce() can succeed.
    InFlightTailOverflowed,
    /// The session ended: its program exited, or the host terminated it. Its PTY is closed and its close
    /// announced (or about to be), so there is nothing to carry, and it never resumes.
    Ended,
};

/// A hosted session stopped between two batches, everything a new process needs to carry it on: its PTY and
/// child stay as they are, owned by the old one until it execs.
struct QuiescedSession
{
    /// The terminal, its queue for the PTY (the replies it has not written: DA, DSR, ...) included: a
    /// terminal restored from it writes them first, as its pump starts, ahead of @ref carried.
    vtbackend::TerminalState terminal;
    /// What clients handed over and the pump has not delivered, oldest first: what is left of a PTY write the
    /// capture interrupted comes first.
    std::vector<CarriedDelivery> carried;
};

/// Why a hosted session is terminated, which decides whether a quiesced one announces its close.
enum class TerminationReason : uint8_t
{
    /// The host ends the session: a quiesced one announces its close (onClosed), as its pump would have.
    Requested = 0,
    /// The session's owner is being destroyed: nothing is announced of a quiesced one, whose announcement
    /// would reach an owner already gone.
    Teardown,
};

/// Which extension draws a served session: a session that runs no program, whose device a daemon-scoped
/// extension feeds. Disposable by design: a live upgrade closes it (SessionEnd::Upgrade), a keeper recovery
/// drops it, and a workspace snapshot leaves its tab out; the extension opens it again.
struct ServedBy
{
    std::string extension;    ///< The extension's name.
    std::string scheme;       ///< What it serves the tab as, as the extension names it.
    std::string moduleDigest; ///< The hex SHA-256 of the module that draws it; empty when unknown.
    std::string title {}; ///< The extension's display title, which the window's chrome marks the tab with.

    bool operator==(ServedBy const&) const = default;
};

/// A served spawn: no program, but the device ServedSessions::makeDevice() built, which the session adopts.
/// The device stays shared with ServedSessions, which buffers what the session's terminal writes to it.
struct ServedSpawn
{
    ServedBy by;                                  ///< Who draws the session.
    std::shared_ptr<vtpty::ChannelPty> device {}; ///< The device; null is refused.
};

/// One hosted session: the terminal (owning its PTY) plus the pump thread
/// feeding it, mirroring the GUI's TerminalSession::mainLoop.
class HostedSession
{
  public:
    /// @param id The model-side session identity.
    /// @param pty The backing PTY (moved into the terminal).
    /// @param settings The terminal's factory settings.
    /// @param identity The machine the daemon runs on, which the terminal decides a command's working
    ///        directory's locality against.
    /// @param clocks The clocks the terminal reads. Borrowed: they must outlive the session.
    /// @param fileSystem Where the terminal looks printed paths up. Borrowed: it must outlive the session.
    /// @param onScreenUpdated Invoked on the PUMP thread after each processed
    ///        input batch (the host marshals it onto the loop).
    /// @param onKittyAnimationDeadlineMoved Invoked on ANY thread, possibly with the terminal lock held, when
    ///        the next frame of a kitty animation on display is due at another time, or no longer due. It
    ///        must read no terminal state: the host only posts it to the loop.
    /// @param onClosed Invoked on the PUMP thread once the PTY closed and the
    ///        pump loop ended (the host marshals it onto the loop).
    /// @param onSignal Invoked on the PARSER thread, with the terminal lock held, for each SessionSignal (the
    ///        host marshals it onto the loop).
    /// @param env The process environment the hosted terminal reads through.
    /// @param extensions The session's status-line extensions, started once the terminal exists; none by
    ///        default.
    /// @param profileName The host profile the session was spawned under; empty for none named.
    /// @param settingsOrigin Where @p settings came from.
    /// @param git Where the terminal's `{Git}` looks up its branch; none shows no branch.
    /// @param kittyMedia What the terminal's kitty graphics read files with; none refuses every file medium.
    ///        The source is borrowed: it must outlive the session.
    /// @param imageDecoder What the terminal decodes PNG transmissions with; none refuses them.
    /// @param servedBy The extension that draws the session; none for a session that runs a program.
    HostedSession(vtworkspace::SessionId id,
                  core::Environment const& env,
                  std::unique_ptr<vtpty::Pty> pty,
                  vtbackend::Settings settings,
                  vtbackend::HostIdentity identity,
                  vtbackend::TerminalClocks clocks,
                  core::platform::FileSystem const& fileSystem,
                  std::function<void()> onScreenUpdated,
                  std::function<void()> onKittyAnimationDeadlineMoved,
                  std::function<void()> onBell,
                  SessionNotifyCallback onNotify,
                  SessionClipboardCallback onCopyToClipboard,
                  std::function<void()> onClosed,
                  SessionSignalCallback onSignal,
                  HostedSessionExtensions extensions = {},
                  std::string profileName = {},
                  SettingsOrigin settingsOrigin = SettingsOrigin::Profile,
                  std::optional<vtbackend::GitHeadServices> git = std::nullopt,
                  std::optional<vtbackend::kitty_graphics::KittyMediumServices> kittyMedia = std::nullopt,
                  vtbackend::ImageDecoder imageDecoder = {},
                  std::optional<ServedBy> servedBy = std::nullopt);

    /// Closes the PTY, as terminate(TerminationReason::Teardown) does, and joins the pump thread.
    ~HostedSession();

    HostedSession(HostedSession const&) = delete;
    HostedSession& operator=(HostedSession const&) = delete;
    HostedSession(HostedSession&&) = delete;
    HostedSession& operator=(HostedSession&&) = delete;

    /// Starts the PTY device and the pump thread. Not started in tests that
    /// drive the terminal directly via writeToScreen.
    void start();

    /// Closes the PTY device, which ends the pump loop, whose end announces the close (onClosed). A quiesced
    /// session has no pump to announce it: terminate() does, exactly once and with SessionEnd::Requested,
    /// unless @p reason is Teardown. Any thread, but never beside quiesce() or resume(), which restart the
    /// pump thread it asks about.
    /// @param reason Why the session is terminated.
    void terminate(TerminationReason reason);

    /// Stops the pump between two batches -- after a read and its parse, or between two deliveries -- and
    /// captures the session, for a live upgrade. The PTY stays open and the child runs on; the close is not
    /// announced (onClosed). Needs no progress of the child's: a pump blocked on a full PTY, in either
    /// direction, does not hold it up; what a write it interrupts did not get to the PTY is carried. Leaves
    /// everything in place, so that resume() carries on as if nothing happened; until then what clients hand
    /// over queues, and a second call captures that too. Parses nothing: what a client handed over for the
    /// screen is carried as it is, in its place among the rest.
    /// @return The session as captured; or why it cannot be: its child is still spawning, or its escape
    ///         sequence in flight outgrew the capture (the session left as it was, running or quiesced by an
    ///         earlier call); or it ended.
    [[nodiscard]] std::expected<QuiescedSession, QuiesceError> quiesce();

    /// Stops the pump as quiesce() does, and refuses as it does, but captures nothing: for the settle ahead
    /// of a capture, which quiesce() takes once the loop worked off what the pump posted. What clients hand
    /// over meanwhile queues, as for a quiesced session; resume() or a later quiesce() carries on.
    /// @return Nothing; or why the pump cannot be stopped for a capture, as quiesce() says.
    [[nodiscard]] std::expected<void, QuiesceError> stopForCapture();

    /// Captures a session whose pump stopForCapture() stopped, as quiesce() does: its terminal, and a copy of
    /// what clients handed over and the pump has not delivered. Loop thread.
    /// @pre stopForCapture() succeeded, and nothing resumed or terminated the session since.
    /// @return The session as captured.
    [[nodiscard]] QuiescedSession captureStopped();

    /// Restarts the pump of a quiesced session, as a failed upgrade rolls back: it writes the terminal's
    /// queued replies and delivers what queued meanwhile first, each once, then reads on. Nothing for a
    /// session that is not quiesced, or whose PTY closed meanwhile.
    void resume();

    /// Queues what a quiesced session carried over ahead of everything else, for the pump to deliver before
    /// its first read, after the terminal's queued replies; whatever clients hand over follows. On a session
    /// restored from the capture, before start() in the same turn of the loop.
    /// @param carried QuiescedSession::carried.
    void replayCarried(std::vector<CarriedDelivery> carried);

    /// Hands @p bytes to the pump thread, which delivers them as @p kind says between two reads, after
    /// everything handed over before them. The loop thread handing them over must neither park on a PTY write
    /// while the application leaves its input unread nor sleep in a parse (DECSCLM). Without a pump (not
    /// started), delivered at once, the caller standing in for it: after the terminal's queued replies and
    /// whatever was carried over (@see replayCarried()). A quiesced session's are queued for resume() or a
    /// capture.
    /// @param kind What the pump does with @p bytes.
    /// @param bytes What a client handed over.
    void deliverOnPump(DeliveryKind kind, std::string_view bytes);

    /// Writes @p bytes, a client's input, to the PTY, through deliverOnPump().
    /// @param bytes The input, as the client encoded it.
    void writeInput(std::string_view bytes);

    /// @return How many bytes handed to deliverOnPump() are not yet delivered: queued, or being delivered.
    [[nodiscard]] std::size_t inputBacklog() const;

    [[nodiscard]] vtworkspace::SessionId id() const noexcept { return _id; }
    [[nodiscard]] vtbackend::Terminal& terminal() noexcept { return _terminal; }

    /// @return The host profile the session was spawned under — the one resolved, so the default's name
    ///         when the name asked for was unknown — or empty when it was spawned under none.
    [[nodiscard]] std::string const& profileName() const noexcept { return _profileName; }

    /// @return Where the session's emulation settings came from.
    [[nodiscard]] SettingsOrigin settingsOrigin() const noexcept { return _settingsOrigin; }

    /// @return The extension that draws the session; null for a session that runs a program.
    [[nodiscard]] ServedBy const* servedBy() const noexcept { return _servedBy ? &*_servedBy : nullptr; }

    /// @return The emulation settings the session's terminal runs under, as a client states them: kept apart
    ///         from the terminal, so that reading them locks nothing (a structure capture runs while a pump
    ///         may hold the terminal). Loop thread.
    [[nodiscard]] proto::WireSessionSettings const& statedSettings() const noexcept
    {
        return _statedSettings;
    }

    /// Records the settings the terminal runs under now, after the host changed them. Loop thread.
    /// @param settings The terminal's settings.
    void restateSettings(vtbackend::Settings const& settings)
    {
        _statedSettings = toWireSessionSettings(settings);
    }

    /// @return The child process behind the session's PTY; nullptr for a PTY that is no process (a test's
    ///         MockPty).
    [[nodiscard]] vtpty::ChildProcess const* process() const noexcept;

    /// @return The child process behind the session's PTY; nullptr for a PTY that is no process.
    [[nodiscard]] vtpty::ChildProcess* process() noexcept;

    /// @return The device the session runs on, as its terminal reads it: whatever wraps the PTY (a process, a
    ///         tap) forwards what a handover asks of it (vtpty::Pty::handover(), isClosed()).
    [[nodiscard]] vtpty::Pty const& pty() const noexcept { return _terminal.device(); }

    /// @return Why the session ended, as the pump saw it once its PTY closed: valid from the moment the
    ///         onClosed callback runs, Exited before.
    [[nodiscard]] SessionEnd endCause() const noexcept { return _endCause.load(); }

    /// @return Whether the session runs status-line extensions.
    [[nodiscard]] bool hasExtensions() const noexcept { return _extensions != nullptr; }

    /// @return Whether the indicator row has to be repainted here to be sent: extensions run, or its
    ///         template shows what only the terminal knows (@see
    ///         vtbackend::Terminal::indicatorStatusLineDependsOnHostState). Takes the terminal lock.
    [[nodiscard]] bool indicatorRowIsHostDrawn()
    {
        if (hasExtensions())
            return true;
        auto const guard = std::lock_guard { _terminal };
        return _terminal.indicatorStatusLineDependsOnHostState();
    }

    /// @return Whether the indicator row shows a daemon-scoped extension's summary: what a published one
    ///         repaints. Takes the terminal lock.
    [[nodiscard]] bool showsDaemonSummaries()
    {
        auto const guard = std::lock_guard { _terminal };
        return _terminal.indicatorStatusLineShowsDaemonSummaries();
    }

    /// @return Whether the session's extensions follow its foreground program.
    [[nodiscard]] bool followsForegroundProcess() const noexcept
    {
        return _extensions != nullptr
               && _extensions->subscriptions().test(vtbackend::StatusLineEventKind::ForegroundProcess);
    }

    /// Has the indicator row its extensions draw repainted on the loop, once for however many requests arrive
    /// before it is: through the same pending flag a published frame goes through. Any thread.
    void requestStatusLineRepaint() const
    {
        if (_events.onStatusLineExtensionPublished)
            _events.onStatusLineExtensionPublished();
    }

    /// Forgets what the session's extensions followed: they were replaced by ones that have not loaded yet,
    /// whose first frame that follows the foreground process must count as the change it is. Loop thread.
    void forgetForegroundFollowing() noexcept { _foregroundFollowing.reset(); }

    /// Tells the session's extensions of a new foreground program, when they follow it and it changed. Asks
    /// the PTY, so it reads `/proc` (or its platform's equivalent): loop thread, at most once a second.
    void pollForegroundProcess();

    /// @return The directory the pane's process is in, empty when unknown or without a process. Reads `/proc`
    ///         (or its platform's equivalent): loop thread.
    [[nodiscard]] std::string processDirectory();

    /// @return The directory the pane is shown in, as its pane header names it: the one its shell reported by
    ///         OSC 3008 / OSC 7 on whichever host (vtbackend::CwdPurpose::Display), else the process's. Takes
    ///         the terminal lock, then may read `/proc`: loop thread.
    [[nodiscard]] ShownDirectory shownDirectory();

    /// Notes @p now as the directory the host last told its subscribers of. Loop thread.
    /// @return The one noted before.
    ShownDirectory exchangeToldDirectory(ShownDirectory now)
    {
        return std::exchange(_toldDirectory, std::move(now));
    }

    /// @return Whether the directory shown is the pane's process's to ask: it has a process, and its shell
    ///         has not reported one. Loop thread.
    [[nodiscard]] bool followsProcessDirectory() noexcept
    {
        return _toldDirectory.source != ShownDirectorySource::Reported && process() != nullptr;
    }

  private:
    /// The Terminal::Events glue: forwards the terminal events the daemon
    /// mirrors — the per-batch screen update, the bell, desktop notifications
    /// (OSC 9/777/99) and OSC 52 clipboard writes — to the host's callbacks,
    /// and answers for the host's identity; everything else keeps the Null
    /// default. Adding a mirrored event is a callback here plus a row in
    /// SessionStreamEvents.
    struct Events final: vtbackend::Terminal::NullEvents
    {
        Events(vtbackend::HostIdentity hostIdentity,
               std::function<void()> screenUpdated,
               std::function<void()> kittyAnimationDeadlineMoved,
               std::function<void()> bell,
               SessionNotifyCallback notify,
               SessionClipboardCallback copyToClipboard,
               SessionSignalCallback signal,
               std::function<void()> extensionPublished):
            identity(std::move(hostIdentity)),
            onScreenUpdated(std::move(screenUpdated)),
            onKittyAnimationDeadlineMoved(std::move(kittyAnimationDeadlineMoved)),
            onBell(std::move(bell)),
            onNotify(std::move(notify)),
            onCopyToClipboard(std::move(copyToClipboard)),
            onSignal(std::move(signal)),
            onStatusLineExtensionPublished(std::move(extensionPublished))
        {
        }

        /// Set at construction and never reassigned: localIdentity() hands out views into it on the
        /// parser thread.
        vtbackend::HostIdentity identity;
        std::function<void()> onScreenUpdated;
        /// A kitty animation's next deadline moved: invoked on any thread, possibly under the terminal lock.
        /// Fixed at construction, as those threads read it without a lock.
        std::function<void()> onKittyAnimationDeadlineMoved;
        std::function<void()> onBell;
        SessionNotifyCallback onNotify;
        SessionClipboardCallback onCopyToClipboard;
        SessionSignalCallback onSignal;
        /// A status-line extension published a frame: invoked on its worker. Fixed at construction, as the
        /// worker reads it without a lock.
        std::function<void()> onStatusLineExtensionPublished;
        /// The app asked to show the host-writable status line (DECSSDT 2); the
        /// daemon honors it by switching the terminal's status display on (the
        /// frontend decision the GUI makes too).
        std::function<void()> onShowHostWritableStatusLine;
        /// A program asked for a buffer capture (XTCAPTURE). No one here can grant it, so the daemon refuses
        /// it as `capture_buffer: deny` does locally -- with the terminating chunk alone -- rather than
        /// leaving the program blocked on a reply that never comes. Parser thread, terminal lock held.
        std::function<void()> onCaptureBuffer;

        void requestCaptureBuffer(vtbackend::LineCount /*lines*/,
                                  vtbackend::CaptureLineMode /*mode*/) override
        {
            if (onCaptureBuffer)
                onCaptureBuffer();
        }

        void screenUpdated() override
        {
            if (onScreenUpdated)
                onScreenUpdated();
        }
        /// The daemon renders no frame of its own, so of the wakeups it hears only this one, and arms its
        /// frame timer from it. Hands it on without reading terminal state.
        void kittyAnimationDeadlineMoved() override
        {
            if (onKittyAnimationDeadlineMoved)
                onKittyAnimationDeadlineMoved();
        }
        void bell() override
        {
            if (onBell)
                onBell();
        }
        void notify(std::string_view title, std::string_view body) override
        {
            if (onNotify)
                onNotify(std::string { title }, std::string { body }, std::nullopt);
        }
        void showDesktopNotification(vtbackend::DesktopNotification const& notification) override
        {
            // The occasion travels, so the client decides it by the rule a local OSC 99 is decided by.
            if (onNotify)
                onNotify(notification.title, notification.body, notification.occasion);
        }
        void copyToClipboard(std::string_view data,
                             vtbackend::ClipboardWriter /*writer*/,
                             vtbackend::ClipboardTargets targets) override
        {
            if (onCopyToClipboard)
                onCopyToClipboard(std::string { data }, targets);
        }
        // The six below run on the parser thread under the terminal lock: each copies what it was handed
        // into a signal and reads no terminal state.
        void commandBlockFinished(vtbackend::CommandBlockSummary const& summary) override
        {
            raise(CommandBlockFinishedSignal { .summary = summary });
        }
        void commandBlockChanged(vtbackend::CommandBlockChange const& change) override
        {
            raise(CommandBlockChangedSignal { .id = change.id });
        }
        void setWindowTitle(std::string_view title) override
        {
            raise(TitleChangedSignal { .title = std::string { title } });
        }
        void workingDirectoryChanged() override { raise(WorkingDirectoryChangedSignal {}); }
        // Entering or leaving an OSC 3008 context may move the directory shown, which prefers the context's.
        void contextChanged(vtbackend::ContextId /*activeContext*/) override
        {
            raise(WorkingDirectoryChangedSignal {});
        }
        void programStatusChanged(vtbackend::ProgramStatusChange const& change) override
        {
            raise(ProgramStatusChangedSignal { .reason = change.reason });
        }
        void raise(SessionSignal signal) const
        {
            if (onSignal)
                onSignal(std::move(signal));
        }
        void requestShowHostWritableStatusLine() override
        {
            if (onShowHostWritableStatusLine)
                onShowHostWritableStatusLine();
        }
        void extensionFramePublished() override
        {
            if (onStatusLineExtensionPublished)
                onStatusLineExtensionPublished();
        }
        /// A `{Git}` lookup found another branch: the row is repainted on the loop and sent, as for an
        /// extension's frame -- through the same pending flag, so a burst costs one repaint. Without
        /// extensions the clients draw the row themselves, and nothing is to be sent.
        void indicatorStatusLineItemChanged() override
        {
            if (onStatusLineExtensionPublished)
                onStatusLineExtensionPublished();
        }
        /// The host's identity, as TerminalSession reports the GUI's: a record's working directory is
        /// local when it names the machine the daemon runs on.
        [[nodiscard]] vtbackend::LocalIdentity localIdentity() const noexcept override
        {
            return identity.view();
        }
    };

    void pumpLoop();

    /// Asks the child, once the PTY closed, how it ended. Pump thread.
    [[nodiscard]] SessionEnd observeEnd() const;

  public:
    /// @return Whether the session's end waits for its program's exit status to be announced
    ///         (vtpty::StatusArrival::Announced) rather than having observed it: a program someone else
    ///         reaps, and a close the host did not ask for.
    [[nodiscard]] bool awaitsAnnouncedStatus() const;

    /// @return How the session ended as far as is known now: for one whose status is announced, from that
    ///         status (Exited while none came); otherwise what its pump observed (endCause()).
    [[nodiscard]] SessionEnd currentEnd() const;

  private:
    /// @return Whether terminate() asked the pump to end.
    [[nodiscard]] bool terminateRequested() const noexcept
    {
        return _pumpEnd.load(std::memory_order_acquire) == PumpEnd::Terminated;
    }
    /// @return Whether quiesce() asked the pump to stop.
    [[nodiscard]] bool quiesceRequested() const noexcept
    {
        return _pumpEnd.load(std::memory_order_acquire) == PumpEnd::Quiesced;
    }

    /// Asks a running pump to stop between two batches, interrupting a PTY write it waits in, and waits for
    /// it. Nothing when it is not running.
    void stopPump();

    /// Announces the close (onClosed), at most once whoever asks: the pump as it ends, or terminate() of a
    /// quiesced session.
    void announceClosed();

    /// Whether deliverPending() delivered everything, or stopped for a capture.
    enum class DeliveryOutcome : uint8_t
    {
        Delivered = 0, ///< Everything queued was delivered (or dropped by a device that failed).
        Stopped,       ///< quiesce() asked: what was not delivered is queued again, at the front.
    };

    /// What of the queue deliverPending() delivers.
    enum class PendingScope : uint8_t
    {
        All = 0,         ///< Everything queued.
        InterruptedRest, ///< Only the rest of an interrupted write at its front, if there is one.
    };

    /// Delivers what deliverOnPump() queued, oldest first, on the pump thread (or the caller standing in for
    /// it), each followed by the terminal's queued replies.
    /// @param scope What of it.
    /// @return Whether it stopped for a capture.
    DeliveryOutcome deliverPending(PendingScope scope);

    vtworkspace::SessionId _id;
    std::string _profileName;                   ///< @see profileName
    SettingsOrigin _settingsOrigin;             ///< @see settingsOrigin
    std::optional<ServedBy> _servedBy;          ///< @see servedBy
    proto::WireSessionSettings _statedSettings; ///< @see statedSettings
    /// The session's status-line extensions; null without any. Declared before _terminal, which it outlives:
    /// ~Terminal revokes the sink their workers publish through before they are destroyed.
    std::unique_ptr<ISessionExtensions> _extensions;
    /// Whether the extensions follow the foreground process, as a worker last saw it. Before _events, whose
    /// published-frame callback reads it.
    vtbackend::StatusLineSubscriptionWatch _foregroundFollowing {
        vtbackend::StatusLineEventKind::ForegroundProcess
    };
    Events _events; ///< Must outlive _terminal (referenced by it).
    vtbackend::Terminal _terminal;
    /// The foreground program the extensions were last told of, so that each is told once; extensions that
    /// load or subscribe later hear it from the terminal, which remembers it. Loop thread only.
    std::string _foregroundProcessName;
    /// The directory the host last told its subscribers the pane is shown in, so a move is told once and a
    /// report that moved nothing not at all. Loop thread only.
    ShownDirectory _toldDirectory;
    std::function<void()> _onClosed;
    /// Why the pump loop ends: the process exiting by itself, terminate(), or quiesce().
    enum class PumpEnd : uint8_t
    {
        ProcessExited = 0, ///< Running, or the PTY reached its end: the process exited.
        Terminated,        ///< The host closed the PTY on purpose.
        Quiesced,          ///< The host stopped the pump, the PTY open; resume() starts it again.
        Ended, ///< The pump left its loop on its own, at the PTY's end: no quiesce() can stop it any more.
    };
    /// Written by terminate(), by quiesce() and resume() on the loop thread, and by the pump
    /// as it leaves its loop (ProcessExited to Ended, so that a quiesce() racing that end fails its own
    /// exchange); read by the pump thread. Terminated says the host closing the PTY is not the program
    /// ending, so the pump neither waits for an exit status nor drops program status. Quiesced has the pump
    /// return between two batches, leaving the PTY open and its close unannounced.
    std::atomic<PumpEnd> _pumpEnd { PumpEnd::ProcessExited };
    /// Set by the first announceClosed(): the close is announced once, by the pump or by terminate().
    std::atomic_flag _closeAnnounced {};
    std::atomic<SessionEnd> _endCause { SessionEnd::Exited }; ///< @see endCause
    /// Null until start(); joined, not reset, while quiesced, so that input keeps queueing for the pump.
    std::unique_ptr<std::thread> _pumpThread;
    /// Guards _pending and _pendingBytes: the loop thread queues, the pump thread delivers.
    mutable std::mutex _pendingMutex;
    /// What clients handed over and the pump has not taken yet, oldest first; consecutive bytes delivered
    /// alike share an entry.
    std::vector<CarriedDelivery> _pending;
    std::size_t _pendingBytes = 0; ///< What _pending holds, and what the pump took off it and is delivering.
};

/// What a pane is doing now, for a snapshot to restore it by.
struct PaneRuntime
{
    /// OSC 3008 / OSC 7 when the directory is this machine's, else the process's.
    std::optional<std::filesystem::path> workingDirectory {};
    std::optional<std::string> foregroundProcess {}; ///< As the OS names the foreground program.
    std::optional<std::string> profile {};           ///< The profile the session was spawned under, if named.
};

/// Whether a spawn may start somewhere else than the directory it names.
enum class StartDirectory : uint8_t
{
    /// A directory that is gone is dropped, and the shell starts in the profile's: a pane is worth more
    /// than its directory.
    Preferred = 0,
    /// The spawn starts there or not at all: an agent's pane, whose program must never run in another
    /// directory than the one it was given (a worktree it would otherwise write into the wrong repository).
    Required,
};

/// Why a spawn's start directory was refused.
enum class StartDirectoryError : uint8_t
{
    Gone, ///< A StartDirectory::Required directory does not exist, or names none.
};

/// What ONE session-creating request overrides about the session it spawns.
///
/// A struct rather than a parameter so a future per-spawn knob is a field here instead of a
/// fourth argument at three call sites.
struct SessionSpawnRequest
{
    /// The emulation settings for this session; nullopt uses the host's factory settings.
    ///
    /// This is how a client's own profile reaches the sessions IT creates without touching sessions
    /// that already exist — the property that keeps two clients on different profiles from fighting
    /// over one session. Whatever is supplied still goes through
    /// @ref hostedSessionSettings.
    std::optional<vtbackend::Settings> settings {};

    /// Overrides the program/arguments and/or working directory this session's shell runs —
    /// currently engaged only by @ref SessionHost::realizeStartupLayout for a startup layout
    /// pane's `command`/`arguments`/`directory`. Passed straight through to the @ref PtyFactory,
    /// which applies it with the same overlay rule as a local session's
    /// AppSessionFactory::createPty: `program`/`arguments` overlay only when `program` is
    /// non-empty (a directory-only override must not wipe the daemon's default arguments), and
    /// `workingDirectory` overlays independently whenever it is non-empty.
    std::optional<vtpty::Process::ExecInfo> commandOverride {};

    /// The host profile the session runs under, resolved through SessionHostConfig::profiles: its shell
    /// and settings replace @ref settings and the daemon's shell, and @ref commandOverride still overlays
    /// that shell. Empty names the catalog's default profile, whose shell it runs — @ref settings, when
    /// set, still shaping its emulation; without a catalog the paths above stay as they are.
    std::string profileName {};

    /// What the pane this session replaces had printed, seeded into the fresh terminal before its pump starts
    /// (@see seedRestoredHistory); null for a session that restores nothing.
    std::shared_ptr<proto::Delta const> restoredHistory {};

    /// The divider written under @ref restoredHistory (@see seedRestoredHistory); read only with history,
    /// which a restored pane without rows still carries, empty.
    RestoreDivider restoredDivider {};

    /// Typed at the session's first OSC 133 `A` (prompt start), or after InitialInputFallback: a restored
    /// pane's re-run program (@see rerunInputFor). Empty for nothing.
    std::string initialInput {};

    /// The command line the restart stopped in this session, when no re-run program retyped it: kept until
    /// the session's next command starts, and stated in every snapshot of it meanwhile
    /// (@see SessionHost::interruptedCommandOf). Empty for none.
    std::string interruptedCommand {};

    /// The UUIDs and names the objects this spawn creates come back with, instead of fresh ones: a restored
    /// workspace keeps its ids. Nullopt mints them all.
    std::optional<PresetObjectIds> presetIds {};

    /// The pane whose working directory the new shell starts in, when @ref commandOverride names no
    /// directory of its own: a tab or split made from a pane opens where that pane is. Resolved once, by
    /// the host, when the session is seeded (@see SessionHost::workingDirectoryOf); a pane whose directory
    /// is unknown, or no longer exists, leaves the profile's directory in force. Nullopt inherits nothing.
    std::optional<vtworkspace::SessionId> directoryFrom {};

    /// Whether the spawn may fall back from the directory it names (@see SessionHost::settleStartDirectory).
    StartDirectory startDirectory = StartDirectory::Preferred;

    /// Whether the tab a creation makes becomes its workspace's active one (createTabIn()).
    vtworkspace::TabActivation activation = vtworkspace::TabActivation::Activate;

    /// Engaged for a served session: it runs no program, but adopts the device named here, and every field
    /// above that shapes a program (its command, profile, directory, history and input) is ignored. Refused
    /// while the host's ServedAdmission is Closed. Nullopt spawns a program.
    std::optional<ServedSpawn> served {};
};

/// Starts @p request's shell in @p directory by a directory-only override: an empty program keeps the
/// profile's shell and its arguments, and a program or arguments the request already overrides stay.
/// Shared by every path that opens a pane beside another, so each inherits a directory the same way.
/// @param request The request to amend.
/// @param directory The directory the shell starts in.
inline void startIn(SessionSpawnRequest& request, std::filesystem::path const& directory)
{
    if (!request.commandOverride)
        request.commandOverride.emplace();
    request.commandOverride->workingDirectory = directory;
}

/// How long a restored session waits for its shell's first OSC 133 `A` before typing initialInput anyway
/// (a shell without prompt marks). Measured on the loop's injected clock.
inline constexpr auto InitialInputFallback = std::chrono::seconds { 2 };

/// How long a session whose terminal hung up waits for its program's exit status where someone else reaps the
/// program (vtpty::StatusArrival::Announced: a PTY keeper's child) before it ends as Exited without it.
inline constexpr auto DefaultAnnouncedStatusPatience = std::chrono::seconds { 5 };

/// How long a daemon-scoped extension's question, once offered to the windows, counts as outstanding: until
/// a window answers it or this passed, asking again (IDaemonExtensionControl::ask()) sends nothing. Each
/// offer pops a dialog in every window that proved the consent key, so a caller looping `extension.grant`
/// must not flood the user with them. A window's dismissal reaches the host as nothing, so the interval is
/// also what a dismissed question waits before it may be asked again. Measured on the loop's injected clock.
inline constexpr auto DefaultConsentReaskInterval = std::chrono::seconds { 10 };

/// How a wait for an announced exit status ended.
enum class StatusWait : uint8_t
{
    Answered = 0, ///< The status came, or is known never to come.
    Expired,      ///< The patience ran out first.
};

/// The shortest gap between two kitty animation frames a hosted session advances. Every advanced frame is a
/// whole image on the wire to every client, so the daemon plays no faster than this; a frame due sooner is
/// skipped, not queued -- the next tick lands on the frame its time shows, however far behind it is: whole
/// loops are skipped at once (counted towards `v=`), the rest walked frame by frame from the deadline. Local
/// playback is not throttled.
/// Measured on the loop's injected clock.
inline constexpr std::chrono::milliseconds DaemonMinimumFrameInterval { 100 };

/// A workspace snapshot for a host to bring back as it starts, and what it re-runs in it.
struct WorkspaceRestore
{
    WorkspaceSnapshot snapshot;                ///< The workspaces, tabs and panes to bring back.
    std::vector<std::string> rerunPrograms {}; ///< The programs a restored pane may re-run (rerunInputFor).
    RestoreDivider divider {}; ///< What every restored pane's divider says (@see seedRestoredHistory).
    RestoreSource source = RestoreSource::Snapshot; ///< Which file it came from, for endRestore().
};

/// Who feeds a hosted session's terminal from its PTY.
enum class SessionPumping : uint8_t
{
    Manual = 0,   ///< Nobody: the caller drives the terminals directly, as tests do.
    Threaded = 1, ///< Each session runs its own PTY pump thread, as a daemon does.
};

/// When what clients hand a session -- input for its application, text for its screen -- backs up while the
/// application leaves its input unread: the connection it comes from is read no further once the session
/// holds
/// @ref high bytes of it, and is read again once the session holds no more than @ref low. Backpressure rather
/// than a refusal: nothing is dropped, and no client but the one filling the session waits.
struct InputWatermarks
{
    std::size_t high = std::size_t { 1024 } * 1024; ///< Where a connection's reads pause.
    std::size_t low = std::size_t { 256 } * 1024;   ///< Where they resume.
};

/// Hears of every change to what the host's structure holds -- the model's, through vtworkspace::ModelEvents,
/// and the host's own beside it -- before any subscriber does: what keeps a copy of the structure that must
/// never lag what a client was told (@see SessionHost::attachStructureObserver()). Loop thread.
class StructureEvents: public vtworkspace::ModelEvents
{
  public:
    /// A session was installed; no client knows it yet. @param session The session.
    virtual void sessionCreated(vtworkspace::SessionId session) { (void) session; }
    /// A session was erased. @param session The session.
    virtual void sessionClosed(vtworkspace::SessionId session) { (void) session; }
    /// The settings sessions run under changed (a reload).
    virtual void settingsChanged() {}
    /// A session's color preference, or the host's default, changed. @param session The session.
    virtual void colorPreferenceChanged(vtworkspace::SessionId session) { (void) session; }
    /// A session's interrupted command was recorded or cleared. @param session The session.
    virtual void interruptionChanged(vtworkspace::SessionId session) { (void) session; }
};

/// Builds the device of a session a handover image names as SessionDevice::KeeperChild: the PTY it crossed
/// on, with the keeper's child bound to it.
/// @param session The session, as the image names it.
/// @param pty Its adopted PTY.
/// @return The device; null to leave the session unadopted.
using KeeperChildAdopter = std::function<std::unique_ptr<vtpty::Pty>(handover::HandoverSession const& session,
                                                                     std::unique_ptr<vtpty::Pty> pty)>;

/// Seeds a session adopted without its terminal state (a recovery, which has no checkpoint of it), before
/// its pump starts: nothing else writes to the terminal yet.
/// @param session The session, as the image names it.
/// @param terminal Its fresh terminal.
using RecoveredSeeder =
    std::function<void(handover::HandoverSession const& session, vtbackend::Terminal& terminal)>;

/// How a SessionHost is set up beyond its collaborators. Fixed at construction: two
/// differently-configured hosts are two different hosts, not one in two states.
struct SessionHostConfig
{
    /// Whether new sessions start their PTY pump thread.
    SessionPumping pumping = SessionPumping::Threaded;
    /// How the authoritative client area is resolved when several attached clients report
    /// different ones.
    ClientSizePolicy sizePolicy = ClientSizePolicy::Latest;
    /// The cell size, in pixels, every hosted terminal lays images out on until a client states its own
    /// (@see SessionHost::cellPixelSize). Each extent must be positive (Require). Never remembered as
    /// learned: a host that never saw a client follows a changed setting. The default is the VT340's text
    /// cell.
    vtpty::ImageSize defaultCellPixelSize = DefaultCellPixelSize;
    /// The profile's configured startup layout. A pane's `command`/`arguments`/`directory` are
    /// honored (see @ref SessionSpawnRequest::commandOverride), and so is its `profile` (else its tab's)
    /// when @ref profiles is set; without a catalog a pane naming one is logged and otherwise ignored.
    /// Empty `tabs` (the default) keeps today's behavior: the workspace starts with no tab at all.
    vtworkspace::Layout startupLayout {};
    /// The machine the daemon runs on, as every session it spawns reports it. The default knows
    /// nothing, so only an OSC 7 URL with no host counts as local.
    /// @see vtbackend::readHostIdentity
    vtbackend::HostIdentity identity {};
    /// The clocks every session it spawns reads: command durations, record and row times, and the session
    /// epoch, all of which travel to the clients. Borrowed: they must outlive the host. The default is the
    /// system's; tests pass manual ones to drive time. Its steady clock must be the one the host's EventLoop
    /// reads, as the kitty frame timer compares the loop's time with deadlines the terminals stamp on it.
    vtbackend::TerminalClocks clocks = vtbackend::TerminalClocks::system();
    /// Where every session it spawns looks up the paths printed on its screen. Borrowed: it must outlive
    /// the host. The default is the machine's own.
    std::reference_wrapper<core::platform::FileSystem const> fileSystem =
        core::platform::NativeFileSystem::instance();
    /// Where every session's `{Git}` looks up its branch: a row the host draws (one its extensions drive) is
    /// what its clients mirror, branch included. Borrowed: they must outlive the host. nullopt has the host
    /// run its own -- a probe thread of its own and this machine's files -- when @ref fileSystem is this
    /// machine's, and none at all for any other (a test's in-memory files are not to be paired with the real
    /// disk's).
    std::optional<vtbackend::GitHeadServices> git {};
    /// Where each workspace's git branch and ahead/behind are looked up, for a sidebar to show; nullopt for
    /// none, which tracks nothing. Borrowed: it outlives the host.
    std::optional<WorkspaceGitServices> workspaceGit {};
    /// What every session's kitty graphics read files (`t=f`, `t=t`) with, and under which policy: the
    /// daemon's own, chosen where it is composed -- files are read where the application wrote them, and no
    /// client widens it (it is never part of WireSessionSettings). nullopt refuses every file medium. The
    /// source is borrowed: it must outlive the host.
    std::optional<vtbackend::kitty_graphics::KittyMediumServices> kittyMedia {};
    /// What every session's terminal decodes PNG images (kitty `f=100`, GIP) with; none refuses them. The
    /// daemon itself is Qt-free, so its composition root supplies one where it has a decoder to give.
    vtbackend::ImageDecoder imageDecoder {};
    /// Where a connection's reads pause while its input backs up in a session, and resume.
    InputWatermarks inputWatermarks {};
    /// The status-line extensions every session it spawns runs; null for none, which constructs, polls and
    /// wakes nothing of them (A2). Shared only so that a test can keep a handle on a fake: the host destroys
    /// its share after its sessions, and nobody else is to hold one past the host. @see IExtensionHosting
    std::shared_ptr<IExtensionHosting> extensions {};
    /// Makes the daemon-scoped extensions that run beside the sessions; empty for none, which constructs
    /// nothing of them. Called once, as the host is constructed; the host stops them before it drains its
    /// loop as it goes. @see IDaemonWorldHosting
    DaemonWorldFactory daemonWorld {};
    /// The host's profiles, in which every spawn resolves its shell (SessionSpawnRequest::profileName, or the
    /// default profile for none) and passes it to the PTY factory as a whole shell; null for none, which
    /// keeps the factory settings and the PTY factory's own shell for every session.
    std::shared_ptr<ProfileCatalog const> profiles {};
    /// What spawns a session resolved through @ref profiles, so that it runs under its own profile's sandbox
    /// policy; null hands the resolved shell to the host's PtyFactory as its override instead, which knows no
    /// policy (tests that do not ask about one).
    ProfilePtyFactory profilePtys {};
    /// Which run of the daemon this host is, as every ServerHello states it
    /// (proto::ServerHello::daemonInstance): the daemon draws it at random as it starts. 0 states none, as an
    /// embedded host or a test does.
    uint64_t instance = 0;
    /// The id the first session this host mints gets; never 0, which is SessionId{}, the sentinel for none
    /// (Require). A host that takes over a previous run's sessions (a live upgrade) starts above every
    /// session id it adopted -- vtworkspace::firstUnusedSessionId() of the restored tree -- so that no new
    /// session is named as an old one.
    uint64_t firstSessionId = 1;
    /// How long a session whose program someone else reaps waits for its exit status, once its terminal hung
    /// up, before it ends without it (@see DefaultAnnouncedStatusPatience).
    std::chrono::milliseconds announcedStatusPatience = DefaultAnnouncedStatusPatience;
    /// How long an offered daemon-scoped extension's question stays outstanding (@see
    /// DefaultConsentReaskInterval).
    std::chrono::milliseconds consentReaskInterval = DefaultConsentReaskInterval;
    /// A snapshot to bring back. Wins over @ref startupLayout when it realizes at least one pane; the
    /// startup layout is realized only when it realizes none (or none is given).
    std::optional<WorkspaceRestore> restore {};
    /// What the daemon this one took over from handed over in a live upgrade (an exec in place, or a
    /// successor process): the host adopts every session's PTY and child, rebuilds each terminal from its
    /// captured state, and restores the model and the object registry with the very ids they had; then
    /// applies @ref profiles to every session as a configuration reload would (replaceProfiles()). Wins over
    /// @ref restore and @ref startupLayout, neither of which is realized, and over @ref firstSessionId.
    /// Nothing in it is refused as a whole: whatever can be adopted is (@see SessionHost::handoverOutcome()).
    std::optional<handover::HandoverImage> handover {};
    /// Builds the device of each session @ref handover names as a keeper's child; null serves such a
    /// session's PTY with no child, as one whose child is no longer this process's.
    KeeperChildAdopter adoptChild {};
    /// Seeds each session @ref handover brings back without its terminal state, before its pump starts; null
    /// for none, which leaves such a terminal fresh.
    RecoveredSeeder seedRecovered {};
    /// Where the UUIDs of workspaces, tabs and panes come from. Tests pass a sequential one.
    std::shared_ptr<vtcontrol::UuidSource> uuids = vtcontrol::systemUuidSource();
    /// Where the UUIDs of served tabs and of extensions' agent panes come from (@see ServedSessions,
    /// OwnedPanes), minted on the extensions' lane: thread-safe. Null for @ref uuids.
    std::shared_ptr<vtcontrol::UuidSource> servedIds {};
    /// The registry of the agent panes daemon-scoped extensions opened (@see OwnedPanes); null for one in
    /// memory, which no restart keeps.
    std::shared_ptr<IOwnedPaneStore> ownedPaneStore {};
    /// The sandbox policy @ref ptys spawns under (makeShellPtyFactory()'s `escape_sandbox`). A spawn through
    /// @ref profilePtys runs under its own profile's instead.
    SandboxEscape ptySandbox = SandboxEscape::Escapes;
    /// Whether a program spawned under a sandbox policy can be started in a directory held open
    /// (vtpty::Process::heldDirectorySpawn). Where an agent's spawn could not (a Flatpak whose shells run on
    /// the host), an extension's pane-open is refused not-supported-yet. Empty: everywhere, for a
    /// host whose devices start no program.
    std::function<vtpty::HeldDirectorySpawn(SandboxEscape)> heldDirectorySpawn {};
    /// Whether an agent pane's program is found where its spawn would look it up
    /// (vtpty::Process::findsProgram), so that pane-open names a missing one rather than open a tab that
    /// fails. Called on any thread. Empty: every program is, for a host whose devices start none.
    std::function<bool(vtpty::Process::ExecInfo const&)> programFound {};
    /// How long after its connection dropped a window is taken to still show its workspace, so that an
    /// attach does not take it (@see SessionHost::shownForAttach). The default is proto::ReconnectGrace: the
    /// longest wait between two reconnect attempts of a client plus the time one may take to attach.
    std::chrono::milliseconds reconnectGrace = proto::ReconnectGrace;
};

/// One session of a quiesced host.
struct QuiescedHostSession
{
    vtworkspace::SessionId id {}; ///< The session.
    QuiescedSession state;        ///< As HostedSession::quiesce() captured it.
};

/// Every session of a host stopped between two batches, and the model they are laid out in, as of the same
/// moment.
struct QuiescedHost
{
    vtworkspace::WorkspaceTreeState tree {};      ///< The workspaces, tabs and panes.
    vtworkspace::ModelIdState modelIds {};        ///< The model's id counters.
    vtworkspace::SessionId nextSessionId { 1 };   ///< The id the host mints its next session with.
    vtworkspace::WorkspaceId defaultWorkspace {}; ///< The workspace a creation naming none lands in.
    std::vector<QuiescedHostSession> sessions;    ///< Every session still running, by id ascending.
};

/// Why a host's sessions could not all be quiesced. Every session runs on as before.
enum class HostQuiesceError : uint8_t
{
    /// A session is still starting: its child has not set its terminal up yet
    /// (QuiesceError::SpawnInProgress), or the input it was spawned with waits for its prompt. Passes within
    /// moments: asking again succeeds.
    SessionStarting = 0,
    /// A session's escape sequence in flight outgrew what a capture keeps
    /// (QuiesceError::InFlightTailOverflowed).
    InFlightTailOverflowed,
};

/// Where a host's sessions look up their `{Git}` branch: the services it was given, or its own.
class HostGitLookups
{
  public:
    /// @param given The services a test or an embedder hands the host; borrowed.
    /// @param fileSystem The host's filesystem. Without @p given, the host runs lookups of its own -- one
    /// probe thread and this machine's files -- only when this is this machine's (NativeFileSystem).
    HostGitLookups(std::optional<vtbackend::GitHeadServices> given,
                   core::platform::FileSystem const& fileSystem);

    /// @return What every session's terminal is given; nullopt for none, which shows no branch.
    [[nodiscard]] std::optional<vtbackend::GitHeadServices> services() const noexcept { return _services; }

  private:
    /// Declared before the executor, so that it outlives every lookup the executor joins.
    std::unique_ptr<vtbackend::NativeGitFileSystem> _fileSystem;
    /// One thread for every session's lookups: a lookup on a hung mount stalls `{Git}` in every session of
    /// this host, and nothing else.
    std::unique_ptr<core::async::ThreadPoolExecutor> _executor;
    std::optional<vtbackend::GitHeadServices> _services;
};

/// Owns every hosted session and the authoritative vtworkspace::SessionModel,
/// fanning each completed model change out to subscribed observers.
class SessionHost final:
    public vtworkspace::ModelEvents,
    public IDaemonExtensionControl,
    private ServedTabHost,
    private OwnedPaneHost,
    private IServedAdmission
{
  public:
    /// @param loop The event loop all model mutation is confined to.
    /// @param ptyFactory Creates the backing PTY for each new session.
    /// @param settings Factory settings applied to every session's terminal, normalized through
    ///        @ref hostedSessionSettings — so a caller handing over a bare `vtbackend::Settings`
    ///        still gets a host whose sessions can be served, rather than one whose every scrolling
    ///        batch degenerates to a full snapshot.
    /// @param env The process environment every session this host spawns reads through.
    /// @param config How the host is set up: pumping, the client-area policy, the startup layout
    ///        and the machine identity.
    SessionHost(core::net::EventLoop& loop,
                PtyFactory ptyFactory,
                vtbackend::Settings settings,
                core::Environment const& env,
                SessionHostConfig config = {});

    /// Ends every session. With extensions, in the order nothing they started can outlive what it reaches:
    /// the sessions go first (every runner posts its last job), then IExtensionHosting::stop() cancels the
    /// commands in flight and joins the extension threads, then one turn of the loop drops what they posted
    /// for sessions that are gone, while what those jobs hold can still be released; the extensions go
    /// last, with the members. Not while the loop runs a turn, on any thread: with extensions that is a
    /// precondition, checked.
    ~SessionHost() override;

    SessionHost(SessionHost const&) = delete;
    SessionHost& operator=(SessionHost const&) = delete;
    SessionHost(SessionHost&&) = delete;
    SessionHost& operator=(SessionHost&&) = delete;

    /// @return The authoritative session/layout model.
    [[nodiscard]] vtworkspace::SessionModel& model() noexcept { return _model; }

    /// @return The authoritative session/layout model, to read.
    [[nodiscard]] vtworkspace::SessionModel const& model() const noexcept { return _model; }

    /// @return The id the host mints its next session with.
    [[nodiscard]] vtworkspace::SessionId nextSessionId() const noexcept
    {
        return vtworkspace::SessionId { _nextSessionId };
    }

    /// @return The normalized factory settings every session gets unless a
    ///         @ref SessionSpawnRequest overrides them. Callers layering a client's stated
    ///         preference onto the daemon's own settings need this as their base.
    [[nodiscard]] vtbackend::Settings const& settings() const noexcept { return _settings; }

    /// @return The machine the daemon runs on, as every session it spawns reports it — and as a
    ///         snapshot states it, so a client on another machine can tell "local" there from local
    ///         to itself.
    [[nodiscard]] vtbackend::HostIdentity const& identity() const noexcept { return _identity; }

    /// @return Which run of the daemon this host is; 0 when none was stated. @see SessionHostConfig::instance
    [[nodiscard]] uint64_t instance() const noexcept { return _instance; }

    /// @return The host's workspace (the daemon starts with exactly one): where a creation naming no
    /// workspace lands.
    ///         One emptied (by a move, or by its last session ending) is removed unless it is the only one,
    ///         and another workspace takes this role (@see discardWorkspace).
    [[nodiscard]] vtworkspace::WorkspaceId workspaceId() const noexcept { return _workspace; }

    /// @return The UUIDs and names of this host's workspaces, tabs and panes.
    [[nodiscard]] ObjectRegistry& objects() noexcept { return _objects; }

    /// @return The UUIDs and names of this host's workspaces, tabs and panes.
    [[nodiscard]] ObjectRegistry const& objects() const noexcept { return _objects; }

    /// @return The authoritative client area, in cells: layout projection and
    ///         PTY sizes derive from it. Starts at the settings' page size.
    [[nodiscard]] vtpty::PageSize pageSize() const noexcept { return _pageSize; }

    /// Records what @p client can display and re-resolves the authoritative client area from every
    /// attached client's report: each tab's leaves are then resized to their cell-space projection
    /// under the resolved area, and future sessions spawn at the projected sizes.
    ///
    /// A report is not an instruction. Several clients share one grid, so the size is a function of
    /// ALL of their reports under @ref ClientSizePolicy, not of the last one to arrive — which is
    /// what this used to be, and what made two differently-sized clients take turns resizing every
    /// application on the daemon.
    ///
    /// The registry is keyed by the client's stream subscription, so `unsubscribeStream` drops the
    /// entry: a client's area counts for exactly as long as the client is there to be told about
    /// the consequences.
    ///
    /// Every pane is re-projected only when the resolved area changed, or when the report changed
    /// whether ANY client displays the resolved area (which decides whose pane refinements count, @see
    /// applyPaneSize). A report of a different area than the client's previous one -- or its first --
    /// forgets that client's pane refinements, which it measured in a layout it no longer renders: before the
    /// re-projection when the resolved area moved, and otherwise after the panes are settled, so that no
    /// pane is moved for the forgetting alone -- the client re-sends every pane's size right after a new
    /// area, and that re-send sizes them.
    ///
    /// A stated @p cell is recorded first (@see applyCellPixelSize for what counts as a client's word on it)
    /// and settled with the grid: decided before the panes are resized, so a pane whose grid moves resizes
    /// its PTY once for both, then pushed into every terminal whose grid stayed.
    /// @param client The reporting client, identified by its stream observer.
    /// @param size What that client can display, in cells.
    /// @param cell The client's cell size in pixels, bounded by the caller (vthost::sanePixelSize); none when
    ///             it states none (tmux control mode, an older peer).
    /// @return Whether anything moved. Callers resync their mirrors on @c Applied only:
    ///         a resync is a full-grid snapshot, so treating a no-op as a change costs a
    ///         client its entire screen state for nothing.
    SizeChange applyClientSize(SessionStreamEvents* client,
                               vtpty::PageSize size,
                               std::optional<vtpty::ImageSize> cell);

    /// Records the grid a client actually renders ONE session's pane at, then resizes that session's
    /// terminal to the pane's pick, leaving the client area and every other pane alone.
    ///
    /// The refinement is remembered per client, and the pick -- here and in every later re-projection --
    /// is the latest ELIGIBLE refinement, recorded by a client whose own area is the resolved one; when no
    /// attached client displays the resolved area at all (a per-axis `smallest`/`largest` that matches
    /// nobody), the latest refinement of any client; else none, and the pane keeps its projected rect. So
    /// a larger client's report under `smallest` is remembered but resizes nothing, rather than sizing a
    /// pane that the next re-projection would size back.
    ///
    /// The projection `applyClientSize` performs is the host's own estimate — it must exist, since
    /// clients that never report per-pane sizes (tmux control mode) are served from it — but it
    /// divides by split RATIO, where a client laying panes out in pixels (or whose user dragged a
    /// divider) knows the real answer. This refines one leaf on top of that estimate. The next
    /// structural change of the pane's tab discards the refinement, which is correct: those sizes are
    /// stale the moment the tree changes, and the client re-reports after the layout push. So does the
    /// client's next report of a different area (applyClientSize).
    /// @param client The reporting client, identified by its stream observer (as for applyClientSize).
    ///               Must not be null, and must be subscribed (subscribeStream): its refinements are
    ///               dropped when it unsubscribes, so an unsubscribed one's would outlive it.
    /// @param session The session whose terminal to resize; unknown ids are ignored, though a stated
    ///                @p cell is still recorded.
    /// @param size The pane's grid, in cells.
    /// @param cell The client's cell size, as for applyClientSize().
    /// @return Whether that session's grid actually moved (@c Unchanged for an unknown id, and for a
    ///         report that is not the pane's pick).
    SizeChange applyPaneSize(SessionStreamEvents* client,
                             vtworkspace::SessionId session,
                             vtpty::PageSize size,
                             std::optional<vtpty::ImageSize> cell);

    /// Records the cell size, in pixels, a client renders at, and settles the daemon's one cell size (@see
    /// cellPixelSize) into every terminal -- for a report that carries no grid to apply it with, such as a
    /// hello whose client area is out of range. A report that carries one goes through applyClientSize() or
    /// applyPaneSize() instead, so a pane resizes its PTY once for both.
    ///
    /// A report counts as the client's latest word only when it differs from what the client last reported
    /// (or is its first): clients re-assert their sizes on every attach and window event, and such a
    /// repeat must not take the cell back from a client that reported a new one since. A client that never
    /// reports one (tmux control mode, an older peer) takes no part.
    /// @param client The reporting client, identified by its stream observer; must not be null, and must be
    ///               subscribed (subscribeStream), as unsubscribeStream() forgets its report.
    /// @param cell The client's cell size; each extent positive (Require), bounded by the caller
    ///             (vthost::sanePixelSize).
    void applyCellPixelSize(SessionStreamEvents* client, vtpty::ImageSize cell);

    /// @return The cell size, in pixels, every hosted terminal lays images out on: the one the latest client
    ///         that displays the resolved client area reported (else the latest of any client), kept after
    ///         that client left; @ref SessionHostConfig::defaultCellPixelSize while no client ever reported
    ///         one.
    [[nodiscard]] vtpty::ImageSize cellPixelSize() const noexcept
    {
        return _learnedCellPixelSize.value_or(_defaultCellPixelSize);
    }

    /// @return The cell size a client last decided, if any ever did: what the host remembers across a
    ///         restart. Never the configured default.
    [[nodiscard]] std::optional<vtpty::ImageSize> learnedCellPixelSize() const noexcept
    {
        return _learnedCellPixelSize;
    }

    /// Creates a tab whose first pane is backed by a freshly spawned session,
    /// using the same pre-mint handshake as the GUI: the backing session is
    /// created first, then the model's allocator hands its id back.
    /// @param request What this creation overrides about the session it spawns.
    /// @param beside  Which WORKSPACE to create the tab in, named by a session it already hosts —
    ///        the addressing every other layout verb uses (@see proto::SplitPane), because a
    ///        workspace id is minted per model and a client's are not the host's. Unset, or naming a
    ///        session this host does not hold, falls back to @ref workspaceId().
    /// @return The created tab, or nullptr on failure (nothing is leaked).
    vtworkspace::Tab* createTab(SessionSpawnRequest const& request = {},
                                std::optional<vtworkspace::SessionId> beside = std::nullopt);

    /// Creates a tab in a named workspace, backed by a freshly spawned session: what createTab() does once it
    /// knows the workspace, and the way to give one that holds no tab (so names no session) its first.
    /// @param workspace The workspace to create the tab in.
    /// @param request What this creation overrides about the session it spawns.
    /// @return The created tab, or nullptr on failure (nothing is leaked).
    vtworkspace::Tab* createTabIn(vtworkspace::WorkspaceId workspace,
                                  SessionSpawnRequest const& request = {});

    /// Creates a NEW workspace with a first tab (an empty workspace is useless), backed by
    /// a fresh session — the daemon side of a client "new workspace" (B4).
    /// @param request What this creation overrides about the session it spawns.
    /// @return The created workspace, or nullptr on failure (nothing is leaked).
    vtworkspace::Workspace* createWorkspace(SessionSpawnRequest const& request = {});

    /// Creates a NEW workspace with no tab and no session, and named: the one way every workspace of this
    /// host is made -- createWorkspace() fills it with its first tab, a move lands its source in it. The
    /// caller either fills it or hands it back to discardWorkspace().
    /// @return The created, empty workspace.
    [[nodiscard]] vtworkspace::Workspace& createEmptyWorkspace();

    /// Removes a workspace that holds no tab -- one createEmptyWorkspace() made and nothing filled, one a
    /// move emptied, or one whose last session ended -- forgetting its name. The host's own workspace
    /// (workspaceId()) removed, the first workspace left becomes it. The host's only workspace is kept,
    /// empty, so a creation naming no workspace, and an attach, still have somewhere to land.
    /// @param workspace The workspace; one that holds a tab, or the only one, is left alone.
    void discardWorkspace(vtworkspace::WorkspaceId workspace);

    /// Removes every workspace that holds no tab, as discardWorkspace() does, keeping the host's own when
    /// none holds one. Run as a handover is restored: a release before this one kept a workspace whose last
    /// session ended.
    void discardEmptyWorkspaces();

    /// Counts @p client as an attached native client (`ConnectionRole::Attach`), from its handshake on.
    /// Idempotent.
    /// @param client The connection, by its stream observer.
    void noteClientAttached(SessionStreamEvents* client);

    /// Stops counting @p client, and fails the switches asked of its window. Idempotent, and a no-op for a
    /// client never counted.
    /// @param client The connection, by its stream observer.
    /// @param kind How the connection ended: a drop keeps its workspace from a new window for the reconnect
    ///        grace (@see shownForAttach); a close frees it at once.
    void noteClientDetached(SessionStreamEvents const* client, DetachKind kind);

    /// @return How many native Attach connections are handshaken. Neither a Control connection nor a tmux
    ///         gateway counts — unlike the daemon's ClientCensus, which counts every client for idle exit.
    [[nodiscard]] std::size_t connectedClients() const noexcept { return _attachedClients.size(); }

    /// Records that the window on @p client selected a workspace, which it reports as
    /// SessionStreamEvents::selectedWorkspace: the raise role is settled again, and the workspace it selected
    /// before is stamped as left (@see leftAt). Called once selectedWorkspace() reports the new selection.
    /// @param client The attached client; one never counted (@see noteClientAttached) is ignored.
    void noteSelected(SessionStreamEvents const& client);

    /// Records that the window on @p client reported its focus. Gaining focus stamps the window with the
    /// next value of the host's counter, which the routing decisions order windows by; the raise role is
    /// then settled again.
    /// @param client The attached client; one never counted (@see noteClientAttached) is ignored.
    /// @param focus The window's focus now.
    void noteFocus(SessionStreamEvents const& client, proto::WindowFocus focus);

    /// @param session A hosted session.
    /// @return The connection a clipboard write of @p session goes to: the one focused last among those
    ///         selecting the session's workspace; nullopt when none does, or the session is in none.
    [[nodiscard]] std::optional<ConnectionId> clipboardTargetOf(vtworkspace::SessionId session) const;

    /// Closes workspace @p workspace in one step: ends every session it holds now, then removes it. The
    /// host's only workspace is never closed: a creation naming no workspace, and an attach, land in it.
    /// @param workspace The workspace.
    /// @return Nothing once it is gone; else why nothing changed.
    std::expected<void, WorkspaceCloseError> closeWorkspace(vtworkspace::WorkspaceId workspace);

    /// @param workspace A workspace.
    /// @return Shown while some attached client selects it, else Hidden.
    [[nodiscard]] WorkspaceVisibility visibility(uint64_t workspace) const;

    /// @param workspace A workspace.
    /// @return When a connection last stopped selecting @p workspace -- selecting another, or detaching --
    ///         as a count that only grows, the larger being the more recent; 0 when none has in this run of
    ///         the daemon. A launch takes the hidden workspace left most recently (pickLaunchable).
    [[nodiscard]] uint64_t leftAt(uint64_t workspace) const noexcept;

    /// What a connection that is attaching sees as shown: the workspaces some attached client selects, and
    /// those a window's connection selected when it dropped within the reconnect grace
    /// (SessionHostConfig::reconnectGrace), since that window is reconnecting to it and a new window must not
    /// take it.
    /// @return The ids of those workspaces, as of now.
    [[nodiscard]] std::unordered_set<uint64_t> shownForAttach() const;

    /// @return One view per attached client that follows the daemon (SessionStreamEvents::followsDaemon), in
    ///         attach order: the connection and what it selects. The input of the routing decisions in
    ///         ViewRouting.hpp.
    [[nodiscard]] std::vector<ConnectionView> connectionViews() const;

    /// @return The connection holding the raise role: the window focused last, else the one attached last;
    ///         nullopt with none attached. @see raiseHolder
    [[nodiscard]] std::optional<ConnectionId> raiseHolderNow() const;

    /// Splits @p tab's active pane, backing the new leaf with a fresh session. Nothing changes when it fails.
    /// @param tab The tab whose active pane splits.
    /// @param orientation The split axis.
    /// @param ratio The first child's share.
    /// @param request What this creation overrides about the session it spawns.
    /// @return The new pane's session; UnknownTab for a tab the host has not, Served when the active pane is
    ///         served (@see servedRestructuring), SpawnFailed when the new session could not be spawned.
    [[nodiscard]] std::expected<vtworkspace::SessionId, SplitError> splitActivePane(
        vtworkspace::TabId tab,
        vtworkspace::SplitState orientation,
        double ratio = 0.5,
        SessionSpawnRequest const& request = {});

    /// The one place a restructuring is judged against served tabs, which every front end -- the native
    /// protocol, the control API, tmux control mode -- reaches through splitActivePane(), mergeTabIntoSplit()
    /// and moveNode(). A whole served tab may still move to another workspace: it stays whole.
    /// @param source The pane that would split, leave its tab or enter another; for a tab, any of its panes.
    /// @param targetTab The tab the source would enter; none where it only splits or leaves its tab.
    /// @return Nothing when allowed; the served extension's name when it would split a served pane, merge or
    ///         move a foreign pane into a served tab, or move a served pane out of its tab.
    [[nodiscard]] std::optional<std::string> servedRestructuring(
        vtworkspace::SessionId source, std::optional<vtworkspace::TabId> targetTab) const;

    /// Grafts the tab a client's MergeTabIntoSplit names beside its target pane (@see applyTabMerge), unless
    /// either is served.
    /// @param request The client's request.
    /// @return Success, or why nothing changed; TabMergeError::Served for a served tab or target.
    [[nodiscard]] std::expected<void, TabMergeError> mergeTabIntoSplit(
        proto::MergeTabIntoSplit const& request);

    /// Moves @p source to @p target (@see applyMove), unless it would take a served pane out of its tab or
    /// put a pane into a served tab. A whole tab moving to a tab well or a new workspace stays whole, served
    /// or not; so does a served tab's one pane, which moves as its tab.
    /// @param source What moves.
    /// @param target Where it goes.
    /// @param hooks Makes the workspace of a NewWorkspace target, and removes a workspace the move empties.
    /// @return Where focus landed, or why nothing changed; NodeMoveError::Served naming the extension.
    [[nodiscard]] std::expected<vtworkspace::MoveResult, NodeMoveFailure> moveNode(
        vtworkspace::MoveSource const& source,
        vtworkspace::MoveTarget const& target,
        MoveWorkspaceHooks const& hooks);

    /// @return The terminal backing @p session, or nullptr if unknown.
    [[nodiscard]] vtbackend::Terminal* terminal(vtworkspace::SessionId session) noexcept;

    /// @return The hosted session @p session, or nullptr if unknown.
    [[nodiscard]] HostedSession const* hostedSession(vtworkspace::SessionId session) const noexcept;
    /// @return The hosted session @p session, or nullptr if unknown.
    [[nodiscard]] HostedSession* hostedSession(vtworkspace::SessionId session) noexcept;

    /// Swaps the host's profile catalog for @p profiles, as the host's configuration was reloaded.
    ///
    /// Live reconfiguration is the feature (AGENT.md's carve-out): a daemon outlives many edits of its
    /// configuration, and restarting it would end every session. New sessions resolve against
    /// @p profiles; every running session takes its profile's scrollback limits from it, under its
    /// terminal's lock, and its clients are told. The shell, environment and directory of a running
    /// session never change — its process already runs with them.
    /// @param profiles The new catalog; null keeps the current one.
    void replaceProfiles(std::shared_ptr<ProfileCatalog const> profiles);

    /// Hands @p bytes, a client's input, to session @p session's PTY without parking the calling loop thread:
    /// the session's pump writes them. @see HostedSession::writeInput()
    /// @param session The session the input is for; an unknown one drops it.
    /// @param bytes The input, as the client encoded it.
    void writeInput(vtworkspace::SessionId session, std::string_view bytes);

    /// writeInput() for input a connected client sent: also remembers @p from as the session's last typist
    /// (@see lastInputFrom), which is how a switch finds the window its user is looking at. Input the user
    /// typed also answers whatever an integration's status was waiting on.
    /// @param session The session the input is for; an unknown one drops it.
    /// @param bytes The input, as the client encoded it.
    /// @param from The connection the input arrived on.
    /// @param kind What the client says @p bytes carry: only Keyboard answers an integration, never a focus
    ///             or mouse report a window sends as it is switched to.
    void writeInputFrom(vtworkspace::SessionId session,
                        std::string_view bytes,
                        ConnectionId const& from,
                        proto::InputKind kind);

    /// @param session The session asked about.
    /// @return The command line a restart stopped in @p session, held until its next command starts; empty
    ///         for none, or for an unknown session. Untrusted text (it came from a snapshot).
    [[nodiscard]] std::string interruptedCommandOf(vtworkspace::SessionId session) const;

    /// @param session The session asked about.
    /// @return The command a restart stopped in @p session and the block it was restored behind, held until
    ///         its next command starts; nullopt for none, or for an unknown session. What a live upgrade
    ///         carries.
    [[nodiscard]] std::optional<CommandInterruption> interruptionOf(vtworkspace::SessionId session) const;

    /// When a client last handed @p session input, on the host loop's clock. Loop thread only.
    ///
    /// The time doubles as the input's identity (FlushInputs::answeredInput compares stamps), which holds
    /// while the loop runs on a clock that advances between inputs, as SteadyClock does. A per-turn
    /// CachedClock would give every input of one turn the same stamp and one echo flush between them.
    /// @param session The session asked about.
    /// @return The time of the session's last writeInput(); nullopt for none or an unknown session.
    [[nodiscard]] std::optional<core::platform::SteadyTimePoint> lastInputAt(
        vtworkspace::SessionId session) const;

    /// @param session The session asked about.
    /// @return The connection that typed @p session's last input; nullopt when none did (the last input came
    ///         from the control API, or there was none), or for an unknown session.
    [[nodiscard]] std::optional<ConnectionId> lastInputFrom(vtworkspace::SessionId session) const;

    /// @param workspace A workspace.
    /// @return The connections of the attached clients that select it, in attach order.
    [[nodiscard]] std::vector<ConnectionId> clientsShowing(uint64_t workspace) const;

    /// Asks the window of the client on @p client to switch to @p target, and tells
    /// @p done what came of it: the client's SwitchReply, or a Failed one when the client cannot switch, goes
    /// away, or stays silent for SwitchAnswerTimeout. @p done runs exactly once, on the loop thread, possibly
    /// before this returns.
    /// @param client An attached client, by connection.
    /// @param workspace The workspace @p client's window selects, and so leaves.
    /// @param target Where the window should go.
    /// @param done Told the outcome.
    void requestSwitch(ConnectionId const& client,
                       vtworkspace::WorkspaceId workspace,
                       proto::SwitchTargetWire target,
                       SwitchCompletion done);

    /// Completes the switch @p client was asked for as @p reply answers; a reply for no pending request is
    /// ignored. Called by the connection that received the SwitchReply.
    /// @param client The connection the reply arrived on.
    /// @param reply The client's answer.
    void completeSwitch(ConnectionId const& client, proto::SwitchReply const& reply);

    /// @param session The session asked about.
    /// @return How many bytes of a client's input @p session holds unwritten; zero for an unknown one.
    [[nodiscard]] std::size_t inputBacklog(vtworkspace::SessionId session) const;

    /// @return Where a connection's reads pause while its input backs up, and resume. @see InputWatermarks
    [[nodiscard]] InputWatermarks const& inputWatermarks() const noexcept { return _inputWatermarks; }

    /// Performs the engine operation a client asked for on the terminal of the session it names, and every
    /// attached mirror follows through its deltas: one the loop thread performs announces a screen update
    /// itself, and a write handed to the session's pump raises one as it is parsed, as the application's
    /// output does.
    ///
    /// What each operation does, and on which thread, is one row of a table in the implementation: adding an
    /// operation is a row there and an enumerator in proto::EngineOperation.
    /// @param request The session, the operation, and what it acts with: WriteScreen's text, a user
    ///        mark's row.
    /// @return Nothing on success; why nothing was performed otherwise.
    [[nodiscard]] std::expected<void, OperationError> performOperation(
        proto::PerformOperation const& request);

    /// Makes @p preference the one sessions spawned from now on are built under, without touching the
    /// running ones: what a client's hello states, before the spawn its attach causes.
    /// @param preference The light/dark preference the client shows.
    void adoptColorPreference(vtbackend::ColorPreference preference);

    /// Re-seeds @p session's palette from its profile under @p preference, when that is a change, and has
    /// every mirror follow; and makes @p preference the one later spawns are built under. Loop thread.
    /// @param session The session; ignored when unknown, or when the host has no profiles.
    /// @param preference The light/dark preference a client stated for it.
    void applyColorPreference(vtworkspace::SessionId session, vtbackend::ColorPreference preference);

    /// @param session The session asked about.
    /// @return The light/dark preference @p session's palette was last seeded under, where that is not
    ///         HostedColorPreference; nullopt otherwise, and for an unknown session. What a live upgrade
    ///         carries.
    [[nodiscard]] std::optional<vtbackend::ColorPreference> colorPreferenceOf(
        vtworkspace::SessionId session) const;

    /// @return The light/dark preference sessions spawned from now on are built under.
    [[nodiscard]] vtbackend::ColorPreference defaultColorPreference() const noexcept
    {
        return _defaultColorPreference;
    }

    /// Closes an open status-line extension's permission request with a client's answer, which is recorded
    /// for every session: from now on the extension's commands run, or are refused. A dismissed prompt
    /// (Pending) closes it and records nothing; the question is asked again when an extension next asks. An
    /// answer to no open request is ignored: only a question the host asked is a client's to answer.
    /// @param hostId The installed extension that asked.
    /// @param digest The manifest digest the answer is bound to.
    /// @param answer The answer.
    void answerPermission(std::string_view hostId, std::string_view digest, GrantState answer);

    /// @param session A hosted session.
    /// @return Whether a frame timer is armed for @p session's kitty animations: only while one on its page
    ///         on display is due to advance.
    [[nodiscard]] bool ticksKittyAnimations(vtworkspace::SessionId session) const noexcept;

    /// @return Whether the git state of the workspaces is looked up every WorkspaceGitPollInterval: once a
    ///         workspace's directory is known, while the host holds one.
    [[nodiscard]] bool pollsWorkspaceGit() const noexcept
    {
        return _workspaceGitPoll.has_value() && !_workspaceGitPoll->settled();
    }

    /// Looks the git state of @p workspace up again, for the directory of its active pane, whether or not a
    /// window follows the daemon (workspace.list states it to every client), and arms the poll. Does nothing
    /// for a host that tracks none, or for a pane whose directory is unknown. Public so tests can name it.
    /// @param workspace The workspace.
    void refreshWorkspaceGit(vtworkspace::WorkspaceId workspace);

    /// @param workspace A workspace of this host.
    /// @return Its git state as last told (@see WorkspaceGitChangedSignal), for a client attaching now;
    ///         nullopt when it is in no repository, or nothing is looked up yet, or the host tracks none.
    [[nodiscard]] std::optional<GitInfo> gitInfoOf(vtworkspace::WorkspaceId workspace) const;

    /// @return Whether the hosted programs are asked who runs in the foreground: only while a session's
    ///         extensions follow it.
    [[nodiscard]] bool pollsForegroundProcesses() const noexcept
    {
        return _foregroundPoll.has_value() && !_foregroundPoll->settled();
    }

    /// Records a window's answer to a daemon-scoped extension's question, and tells every other connection
    /// that was sent it that it is settled. The only way to IDaemonWorldHosting::answer(): a ticket is made
    /// only by a NativeSession that sent the question to a client that can answer it. An answer to a question
    /// no longer pending, or a dismissal (Pending), records nothing.
    /// @param ticket What the connection was given as it sent the question.
    /// @param answer Granted or Denied.
    void answerDaemonExtension(ConsentTicket ticket, GrantState answer);

    /// @return The daemon-scoped extensions waiting for their user's grant, as the wire carries them: what a
    ///         client that can answer, attaching now, is to be asked. None without daemon-scoped extensions.
    [[nodiscard]] std::vector<proto::ExtensionPermissionRequest> pendingDaemonExtensionRequests() const;

    /// @return The daemon-scoped extensions and their palette rows, as the wire carries them: what a client
    ///         with a palette, attaching now, is sent. Empty without daemon-scoped extensions.
    [[nodiscard]] proto::ExtensionPresence extensionPresence() const;

    /// Applies what invoking a daemon-scoped extension's palette row does, by where the extension stands
    /// (invocationEffectOf()). An unknown extension, or an action it does not declare, is dropped and logged;
    /// an empty @p action is the row that asks for a grant or restarts, and only valid in those states.
    /// @param connection The connection the user invoked it from: the action's origin.
    /// @param extension What the daemon's configuration calls the extension.
    /// @param action The declared action's id; empty for the grant or restart row.
    /// @return What it did; Ignore for an invocation dropped. For AskAgain the caller re-sends the pending
    ///         question to @p connection, which alone can tell whether its client may be asked.
    [[nodiscard]] InvocationEffect invokeExtensionAction(ConnectionId const& connection,
                                                         std::string_view extension,
                                                         std::string_view action);

    /// @return The actions the user invoked, queued per daemon-scoped extension: what an extension's
    ///         `actions-take` reads.
    [[nodiscard]] IExtensionActions& extensionActions() noexcept { return _extensionActions; }

    /// Forgets @p connection's action origin, at its detach.
    /// @param connection The connection that detached.
    void forgetActionOrigin(ConnectionId const& connection);

    /// @return What the control API may do with the daemon-scoped extensions; null without any, so that every
    ///         `extension.*` verb answers unsupported.
    [[nodiscard]] IDaemonExtensionControl* daemonExtensionControl() noexcept
    {
        return _daemonWorld ? this : nullptr;
    }

    [[nodiscard]] std::vector<DaemonExtensionListing> list() const override;
    [[nodiscard]] bool composes(std::string_view name) const override;
    [[nodiscard]] AskResult ask(std::string_view name) override;
    void revoke(std::string_view name) override;
    [[nodiscard]] std::optional<DaemonExtensionStatus> status(std::string_view name) const override;

    /// @return The permission requests no client has answered yet, oldest first: what a client attaching now
    ///         is to be asked. Valid until the host next changes them.
    [[nodiscard]] std::span<proto::PermissionRequest const> pendingPermissionRequests() const noexcept
    {
        return _pendingPermissions;
    }

    /// @return How SessionHostConfig::handover was taken over: nothing when no image was given, or when every
    ///         part of it was; Malformed when its workspace tree was refused, every adopted session then laid
    ///         out in a tab of its own.
    [[nodiscard]] std::expected<void, handover::HandoverError> handoverOutcome() const noexcept
    {
        return _handoverOutcome;
    }

    /// Hands over, once, the sessions SessionHostConfig::handover brought back without their screen, whose
    /// clients are to be told so (UnrestoredScreenNotice).
    /// @param follows Whether the asking client follows a session: only those are handed over.
    /// @return The sessions @p follows names, each handed over to no later call.
    [[nodiscard]] std::vector<vtworkspace::SessionId> takeUnrestoredScreens(
        std::function<bool(vtworkspace::SessionId)> const& follows);

    /// Keeps @p notice for the first client that attaches: what a daemon that took over from a handover but
    /// could not start as configured -- a configuration that no longer loads, an endpoint it cannot serve --
    /// serves on without, and says so. Loop thread.
    /// @param notice One sentence, for a person.
    void announceDegradation(std::string notice);

    /// Hands over, once, every notice announceDegradation() kept. Loop thread.
    /// @return The notices, oldest first; empty every time after.
    [[nodiscard]] std::vector<std::string> takeDegradations() { return std::exchange(_degradations, {}); }

    /// @return Whether SessionHostConfig::restore realized at least one pane; NothingRealized when no restore
    ///         was given.
    [[nodiscard]] RestoreOutcome restoreOutcome() const noexcept { return _restoreOutcome; }

    /// Hands over, once, what the restore realized, for the first client to be told.
    /// @param follows Whether the asking client follows a workspace, by its id: only those workspaces are
    /// counted.
    /// @return The workspaces and tabs SessionHostConfig::restore brought back that @p follows names, the
    /// first
    ///         time this is called after it brought something back, and nullopt every time after, and when it
    ///         brought nothing, or nothing @p follows names.
    [[nodiscard]] std::optional<RestoredCounts> takeRestoreAnnouncement(
        std::function<bool(uint64_t)> const& follows);

    /// @return The number of live hosted sessions.
    [[nodiscard]] std::size_t sessionCount() const noexcept { return _sessions.size(); }

    /// @return How many workspaces the host holds that hold a tab. The empty workspace a daemon starts with,
    ///         before any client attached, is not counted: nothing in it can be shown or switched to, and the
    ///         switcher lists exactly the workspaces this counts.
    [[nodiscard]] std::size_t populatedWorkspaceCount() const noexcept
    {
        auto count = std::size_t { 0 };
        for (auto const index: std::views::iota(0, _model.workspaceCount()))
            if (auto const* workspace = _model.workspaceAt(index);
                workspace != nullptr && workspace->tabCount() > 0)
                ++count;
        return count;
    }

    /// @return The id of every live hosted session, ascending.
    [[nodiscard]] std::vector<vtworkspace::SessionId> sessionIds() const;

    /// @return Whether a session is still starting: holding its initial input for a prompt, or with a child
    ///         that has not set its terminal up yet. A capture can carry no such session; quiesceAll()
    ///         refuses it (HostQuiesceError::SessionStarting). Loop thread.
    [[nodiscard]] bool isAnySessionStarting() const;

    /// Quiesces every session (HostedSession::quiesce()), for a live upgrade; again for sessions quiesced
    /// already, which captures what was handed to them since. A session that ended is ended here and now
    /// (endSession()), ahead of the close its pump posted, so that it is neither in the model nor among the
    /// sessions returned. Loop thread.
    /// @return Every session and the model, captured; or why not, every session then resumed
    ///         (resumeAll()), those quiesced before the call included.
    [[nodiscard]] std::expected<QuiescedHost, HostQuiesceError> quiesceAll();

    /// Stops every session's pump as quiesceAll() does (HostedSession::stopForCapture()), refusing and ending
    /// sessions as it does, but captures nothing: what a live upgrade does ahead of its capture, so that the
    /// loop can work off what the pumps posted, and each terminal is captured once. Loop thread.
    /// @return Nothing; or why not, every session then resumed (resumeAll()).
    [[nodiscard]] std::expected<void, HostQuiesceError> stopAllPumps();

    /// Resumes every quiesced session (HostedSession::resume()): the rollback of a live upgrade. Nothing for
    /// a session that is not quiesced. Loop thread.
    void resumeAll();

    /// @return How many events the sessions' pumps posted to the loop that it has not handled yet: their
    ///         screen updates, closes and stream events. Zero once every pump is stopped (quiesceAll()) and
    ///         the loop has turned since: nothing a pump saw is left to change the host after that. Any
    ///         thread.
    [[nodiscard]] std::size_t pumpEventsInFlight() const noexcept
    {
        return _pumpEventsInFlight.load(std::memory_order_acquire);
    }

    /// @return Whether a subscribed observer shows sessions' screens (@see
    /// SessionStreamEvents::mirrorsScreens):
    ///         whether a client is attached.
    [[nodiscard]] bool hasScreenMirrors() const noexcept;

    /// Registers @p observer for every completed model change. Not owned.
    void subscribe(vtworkspace::ModelEvents* observer);

    /// Sets the one observer that hears of every structure change before any subscriber does
    /// (StructureEvents): what keeps the structure a crash recovers from, which needs the host it observes
    /// (cyclic wiring, this one call). Not owned; null detaches it, which it does before it goes.
    /// @param observer The observer; null for none.
    void attachStructureObserver(StructureEvents* observer) noexcept { _structureObserver = observer; }

    /// Removes @p observer. Idempotent.
    void unsubscribe(vtworkspace::ModelEvents* observer);

    /// Registers @p observer for session output-stream events (screen updates
    /// and the raw byte tap). Not owned; callbacks fire on the loop thread.
    void subscribeStream(SessionStreamEvents* observer);

    /// Removes @p observer from the stream fan-out. Idempotent.
    void unsubscribeStream(SessionStreamEvents* observer);

    /// Serves the control calls of the sessions' extensions with @p api, as each extension's pane, from now
    /// on; until then, and after detachExtensionControl(), they are `unsupported`. Loop thread only.
    ///
    /// The one attach-style call of a cyclic wiring: the control API (control::ControlService) is built over
    /// this host, and the host's extensions call it. The service attaches itself for its lifetime (through
    /// ScopedExtensionControl), so no call reaches a service that is gone: a call is resolved on the loop
    /// thread, which is where the service is destroyed.
    /// @param api The control API. Not owned.
    void attachExtensionControl(vtcontrol::ControlApi* api);

    /// Stops serving extensions' control calls with @p api. Idempotent; does nothing for another API.
    void detachExtensionControl(vtcontrol::ControlApi* api);

    /// Handles a session whose PTY closed (shell exited): prunes its pane from
    /// the model (prune-then-terminate) and destroys the session. Invoked on
    /// the loop thread — by the pump's posted completion in production, or
    /// directly by tests.
    void handleSessionExit(vtworkspace::SessionId session);

    /// handleSessionExit()'s body, told why the session ended: prunes the pane, destroys the session, then
    /// fires sessionEnded() and sessionClosed() to the stream observers. Public so the pump's posted
    /// completion, and tests, name the cause.
    /// @param session The session that ended.
    /// @param cause Why.
    void endSession(vtworkspace::SessionId session, SessionEnd cause);

    /// Ends @p session, whose pump ended: at once, or for a program whose status is announced, once it is
    /// (vtpty::ChildProcess::whenStatusKnown()) or the patience ran out. Loop thread.
    void settleEnd(vtworkspace::SessionId session);

    /// Ends @p session as its status says, if it still runs and still waits. Loop thread.
    /// @param session The session.
    /// @param wait Whether the status came, or the patience ran out (logged).
    void finishEnd(vtworkspace::SessionId session, StatusWait wait);

    /// A client closed @p session's pane: endSession() with SessionEnd::Requested.
    /// @param session The session to end.
    void closeSession(vtworkspace::SessionId session);

    /// @param session A hosted session, or not.
    /// @return The extension that draws @p session; null for one that runs a program, or is unknown.
    [[nodiscard]] ServedBy const* servedBy(vtworkspace::SessionId session) const noexcept;

    /// What a live upgrade does before it checks that the sessions can be captured: latches
    /// ServedAdmission::Closed, so that no served spawn comes in its place, then ends every served session
    /// with SessionEnd::Upgrade, as no new image could adopt its device. Loop thread.
    void closeServedSessions();

    /// Clears the latch closeServedSessions() set: the upgrade ended without an exec. The served sessions it
    /// closed stay closed; their extensions open them again. Loop thread.
    void admitServedSessions() noexcept;

    /// @return Whether a served spawn is admitted now.
    [[nodiscard]] ServedAdmission servedAdmission() const noexcept { return current(); }

    /// @return The served tabs of this host, and their devices.
    [[nodiscard]] ServedSessions& served() noexcept { return _served; }

    /// @return The agent panes daemon-scoped extensions opened in this host.
    [[nodiscard]] OwnedPanes& ownedPanes() noexcept { return _ownedPanes; }
    /// Waits until the owned-pane registry saved so far reached its store, which is written off the loop.
    void flushOwnedPanes() { _ownedPaneWriter.flush(); }
    /// @copydoc ownedPanes()
    [[nodiscard]] OwnedPanes const& ownedPanes() const noexcept { return _ownedPanes; }

    /// @param session A hosted session.
    /// @return What the pane is doing now; every field empty for an unknown session.
    [[nodiscard]] PaneRuntime paneRuntime(vtworkspace::SessionId session) const;

    /// @param session A hosted session.
    /// @return The directory the pane's shell is in: the one it reported by OSC 3008 / OSC 7 when that is
    ///         this machine's, else the process's. Nullopt for an unknown session or an unknown directory.
    [[nodiscard]] std::optional<std::filesystem::path> workingDirectoryOf(
        vtworkspace::SessionId session) const;

    /// @param session A hosted session.
    /// @return The directory the pane is shown in, as its pane header names it: the one its shell reported by
    ///         OSC 3008 / OSC 7 on whichever host (vtbackend::CwdPurpose::Display), else the process's.
    ///         UTF-8, with whether it is on this machine. Nullopt for an unknown session or an unknown
    ///         directory.
    [[nodiscard]] std::optional<ShownDirectory> shownWorkingDirectoryOf(vtworkspace::SessionId session) const;

    /// Tells the subscribers that @p session's shown directory moved (WorkingDirectoryChangedSignal), and has
    /// its workspace's git state looked up again, when it differs from the one told before. Loop thread.
    void tellDirectoryIfMoved(vtworkspace::SessionId session);

    // vtworkspace::ModelEvents — every completed change fans out to subscribers.
    void tabAdded(vtworkspace::WorkspaceId workspace, vtworkspace::TabId tab, int index) override;
    void tabClosed(vtworkspace::WorkspaceId workspace, vtworkspace::TabId tab, int index) override;
    void tabMoved(vtworkspace::WorkspaceId workspace,
                  vtworkspace::TabId tab,
                  int fromIndex,
                  int toIndex) override;
    void workspaceMoved(vtworkspace::WorkspaceId workspace, int fromIndex, int toIndex) override;
    void workspaceRemoved(vtworkspace::WorkspaceId workspace, int index) override;
    void workspaceColorChanged(vtworkspace::WorkspaceId workspace) override;
    void tabAboutToBeMovedToWorkspace(vtworkspace::WorkspaceId from,
                                      int fromIndex,
                                      vtworkspace::WorkspaceId to,
                                      int toIndex) override;
    void tabMovedToWorkspace(vtworkspace::WorkspaceId from,
                             vtworkspace::TabId tab,
                             int fromIndex,
                             vtworkspace::WorkspaceId to,
                             int toIndex) override;
    void activeTabChanged(vtworkspace::WorkspaceId workspace, vtworkspace::TabId tab, int index) override;
    void paneSplit(vtworkspace::TabId tab,
                   vtworkspace::PaneId splitNode,
                   vtworkspace::PaneId newLeaf) override;
    void paneClosed(vtworkspace::TabId tab,
                    vtworkspace::PaneId closed,
                    vtworkspace::PaneId survivor) override;
    void activePaneChanged(vtworkspace::TabId tab, vtworkspace::PaneId leaf) override;
    void paneRatioChanged(vtworkspace::TabId tab, vtworkspace::PaneId splitNode, double ratio) override;
    void tabTitleChanged(vtworkspace::TabId tab) override;
    void tabColorChanged(vtworkspace::TabId tab) override;
    void paneOrientationChanged(vtworkspace::TabId tab,
                                vtworkspace::PaneId splitNode,
                                vtworkspace::SplitState state) override;
    void paneSwapped(vtworkspace::TabId tab, vtworkspace::PaneId a, vtworkspace::PaneId b) override;
    void paneZoomChanged(vtworkspace::TabId tab, std::optional<vtworkspace::PaneId> zoomedLeaf) override;
    void paneTreeRestructured(vtworkspace::TabId tab) override;

  private:
    /// createEmptyWorkspace(), named @p name.
    [[nodiscard]] vtworkspace::Workspace& createEmptyWorkspace(vtcontrol::Uuid name);
    /// Gives @p tab a name if no creation path did, as for a tab a move made.
    void bindUnnamed(vtworkspace::TabId tab);
    /// Mirrors a tab's name the registry changed into the model, so the model's observers (a tmux client, a
    /// status line) see the rename as a retitle and read it as vtworkspace::Tab::name().
    /// @param ref The object whose name changed; anything but a tab is ignored.
    /// @param name Its name now.
    void mirrorTabName(vtcontrol::ObjectRef const& ref, std::string_view name);
    /// Gives every tab a handover brought back its name in the model, as the registry holds it, migrating an
    /// older daemon's runtime title (vtworkspace::restoredTabName()) into a tab that has none.
    /// @param tree The tree the handover brought back.
    void restoreTabNames(vtworkspace::WorkspaceTreeState const& tree);

    /// Spawns and registers the backing session for the next model allocation
    /// (the pre-mint half of the handshake).
    ///
    /// The single funnel every creation path goes through, which is why the host invariants are
    /// re-applied here to a request's settings rather than trusted from the caller.
    /// The UUIDs a spawn carries into the shell's environment: the pane's own and those of the tab and
    /// workspace it lands in.
    struct SpawnIds
    {
        vtcontrol::Uuid workspace {}; ///< The workspace the pane lands in.
        vtcontrol::Uuid tab {};       ///< The tab the pane lands in.
        vtcontrol::Uuid pane {};      ///< The pane itself, bound to the session once it is spawned.
    };

    /// A tab UUID waiting for the model's `tabAdded`, which binds it before observers hear of the tab.
    struct StagedTab
    {
        vtcontrol::Uuid uuid {};
        std::string name {};
    };

    /// @param served A served spawn.
    /// @return Whether it is admitted: the host's ServedAdmission is Open, and it names a device. Logs why
    /// not.
    [[nodiscard]] bool admitsServed(ServedSpawn const& served) const;

    /// @param incoming What this creation overrides about the session.
    /// @param ids The UUIDs the shell is told, and the pane's is bound to the session.
    /// @return The minted id, or nullopt if the PTY factory failed, or a served spawn was not admitted.
    [[nodiscard]] std::optional<vtworkspace::SessionId> seedSession(SessionSpawnRequest const& incoming,
                                                                    SpawnIds const& ids);

    /// Builds the hosted session for @p device, wired to this host: its output tapped for the control-mode
    /// streams, its events posted to the loop. Neither started nor registered (@see installSession()).
    /// @param id The session's id.
    /// @param device Its PTY, or the process on it.
    /// @param settings Its terminal's settings, normalized already.
    /// @param profileName The profile it runs under; empty for none.
    /// @param origin Where @p settings came from.
    /// @param servedBy The extension that draws it; none for a session that runs a program.
    /// @return The session.
    [[nodiscard]] std::unique_ptr<HostedSession> makeHostedSession(
        vtworkspace::SessionId id,
        std::unique_ptr<vtpty::Pty> device,
        vtbackend::Settings settings,
        std::string profileName,
        SettingsOrigin origin,
        std::optional<ServedBy> servedBy = std::nullopt);

    /// Starts @p session's pump (unless the host pumps none), paints the indicator row its clients mirror,
    /// and registers it.
    /// @param session A session makeHostedSession() built, its terminal set up.
    void installSession(std::unique_ptr<HostedSession> session);

    /// Takes over what a previous image of this daemon handed over (SessionHostConfig::handover): the object
    /// registry, the model with its ids, then every session (adoptHandoverSession()), and last the host's
    /// profiles, as a configuration reload applies them (replaceProfiles()). Called once, from the
    /// constructor body, into a model holding no workspace. Defined in handover/HandoverRestore.cpp.
    /// @param image The image.
    /// @return Nothing; or Malformed when the workspace tree was refused, every session then laid out in a
    ///         tab of its own.
    [[nodiscard]] std::expected<void, handover::HandoverError> restoreHandover(handover::HandoverImage image);

    /// Adopts one session of a handover image: its PTY and child, its terminal rebuilt from the captured
    /// state over settings its profile makes up afresh, what was carried queued ahead of everything, its pump
    /// started. Never closes the PTY: a terminal state that is refused leaves the session a fresh terminal,
    /// and is announced (takeUnrestoredScreens()). A session the restored tree has no leaf for gets a tab of
    /// its own in the host's workspace. Defined in handover/HandoverRestore.cpp.
    /// @param session The session as it crossed the exec.
    void adoptHandoverSession(handover::HandoverSession& session);

    /// Waits for the child @p pid of a session a handover could not adopt, which nothing else waits for:
    /// reaped once it exits (reapOrphans()), so that it stays no zombie for the daemon's lifetime. Never
    /// blocks the loop. Loop thread. Defined in handover/HandoverRestore.cpp.
    /// @param pid The child's process id.
    void reapWhenExited(int64_t pid);

    /// Arms the poll that reaps the children reapWhenExited() was handed, unless it is armed or none is left.
    void armOrphanReap();

    /// What the poll does: reaps every child handed to reapWhenExited() that exited, forgets one that is no
    /// child of this process any more, and re-arms while any is left. @param host The SessionHost.
    static void reapOrphans(void* host);

    /// @param session A session of a handover image.
    /// @return The settings its terminal is built on: the profile it runs under, resolved in this image's
    ///         configuration (else the host's factory settings), or what its client stated for a session
    ///         whose settings are a client's own. Defined in handover/HandoverRestore.cpp.
    [[nodiscard]] vtbackend::Settings handoverBaseSettings(handover::HandoverSession const& session) const;

    /// Sets the palette a session is built under: the one its profile has for @p preference, in place of the
    /// profile's configured one, which is the light scheme's. A host with no profile catalog leaves @p
    /// settings as they are.
    /// @param settings The settings a terminal is about to be built on.
    /// @param profileName The profile the session runs under.
    /// @param preference The color preference a client stated for the session.
    void seedColorPalette(vtbackend::Settings& settings,
                          std::string_view profileName,
                          vtbackend::ColorPreference preference) const;

    /// @param request A spawn request.
    /// @return The pane's UUID: the preset one, or a fresh one.
    [[nodiscard]] vtcontrol::Uuid paneUuidFor(SessionSpawnRequest const& request);

    /// @param request A spawn request that creates a tab.
    /// @return The tab's UUID: the preset one, or a fresh one.
    [[nodiscard]] vtcontrol::Uuid tabUuidFor(SessionSpawnRequest const& request);

    /// @param workspace A workspace of the model.
    /// @return Its UUID, or the nil UUID for one the registry does not know.
    [[nodiscard]] vtcontrol::Uuid workspaceUuid(vtworkspace::WorkspaceId workspace) const;

    /// Destroys a session the model refused, and forgets its pane's UUID.
    /// @param session The session that was just seeded.
    void reapOrphan(vtworkspace::SessionId session);

    /// What a spawn runs with once the host's profiles have had their say.
    struct ResolvedSpawn
    {
        std::optional<vtbackend::Settings> settings;             ///< Nullopt for the factory settings.
        std::optional<vtpty::Process::ExecInfo> commandOverride; ///< The shell, or the pane's override.
        std::string profileName {};              ///< The named profile resolved; empty for none.
        std::optional<SandboxEscape> sandbox {}; ///< The profile's policy; nullopt without one.
        SettingsOrigin settingsOrigin {};        ///< Whether @c settings are a client's own.
    };

    /// Resolves @p request in the host's profiles (@see SessionHostConfig::profiles).
    /// @param request What the spawn asked for.
    /// @param id The session about to be spawned, for the log.
    /// @return What it runs with.
    [[nodiscard]] ResolvedSpawn resolveSpawn(SessionSpawnRequest const& request,
                                             vtworkspace::SessionId id) const;

    /// @param spawn What the spawn runs with.
    /// @return Its PTY, through the profile PTY factory when a profile was resolved and one is set; null when
    ///         the factory failed.
    [[nodiscard]] std::unique_ptr<vtpty::Pty> makePty(ResolvedSpawn const& spawn) const;

    /// @return Whether makePty() spawns @p spawn through the profile PTY factory, under its profile's sandbox
    ///         policy (else through the host's, under SessionHostConfig::ptySandbox).
    [[nodiscard]] bool spawnsByProfile(ResolvedSpawn const& spawn) const noexcept;

    /// Settles the directory @p request's shell starts in, for every way a spawn names one: the directory
    /// of @ref SessionSpawnRequest::directoryFrom when the request names none, then a check that the
    /// directory exists. One that does not (a pane's directory deleted since, a stale path, a typo) is
    /// logged and dropped, leaving the profile's directory in force and the program and arguments alone --
    /// unless the request's directory is StartDirectory::Required, which then refuses the spawn.
    /// @param request A request whose commandOverride is engaged.
    /// @return Nothing once settled; StartDirectoryError::Gone for a Required directory that is not there.
    [[nodiscard]] std::expected<void, StartDirectoryError> settleStartDirectory(
        SessionSpawnRequest& request) const;

    /// @return The name a workspace made from @p request starts with: after the folder its first shell
    ///         @p seeded starts in (@see vtbackend::defaultWorkspaceName); empty when that is unknown.
    [[nodiscard]] std::string defaultWorkspaceName(SessionSpawnRequest const& request,
                                                   vtworkspace::SessionId seeded) const;

    /// Destroys session @p session and forgets everything kept beside it, so no erase site can leave a
    /// stale entry behind.
    /// @param session The id of the session to drop; an unknown one is a no-op.
    void eraseSession(uint64_t session);

    /// Realizes @p layout's tabs into @p workspace in order, via the shared
    /// vtworkspace::realizeLayoutTab. Called once from the constructor body (never the
    /// initializer list — @c _workspace is the LAST member to construct). Each leaf's
    /// command/arguments/directory become a @ref SessionSpawnRequest::commandOverride, and its
    /// profile (else its tab's) the @ref SessionSpawnRequest::profileName.
    /// @param workspace The workspace to realize every tab into (the host's own, freshly created).
    /// @param layout The resolved startup layout; a no-op when its `tabs` is empty.
    void realizeStartupLayout(vtworkspace::WorkspaceId workspace, vtworkspace::Layout const& layout);

    /// A workspace a restore brought back.
    struct RestoredWorkspace
    {
        uint64_t workspace = 0; ///< Its id.
        uint32_t tabs = 0;      ///< The tabs of it with at least one spawned pane.
    };

    /// What realizing one workspace of a restore brought back.
    struct RealizedWorkspace
    {
        std::size_t panes = 0; ///< The panes that spawned.
        uint32_t tabs = 0;     ///< The tabs with at least one such pane.
    };

    /// What a restore realized: the panes that spawned, and the workspaces holding at least one tab of them.
    struct RealizedRestore
    {
        std::size_t panes = 0;                     ///< The panes that spawned.
        std::vector<RestoredWorkspace> workspaces; ///< Each workspace with a tab, in snapshot order.
    };

    /// Realizes @p restore's workspaces: the first into the host's own workspace, each further one into a new
    /// workspace, every tab via vtworkspace::realizeLayoutTab, then each tab's active pane and zoom and each
    /// workspace's active tab. A pane's saved directory is used only while it still exists. Called once, from
    /// the constructor body.
    /// @param restore The snapshot, and what its panes re-run.
    /// @return What was realized.
    RealizedRestore realizeRestoredWorkspace(WorkspaceRestore const& restore);

    /// Realizes one workspace of a restore into @p workspace.
    /// @return What was realized.
    RealizedWorkspace realizeRestoredWorkspace(vtworkspace::WorkspaceId workspace,
                                               WorkspaceLayoutSnapshot const& snapshot,
                                               WorkspaceRestore const& restore);

    /// @param kind What the object is.
    /// @param identity What a snapshot captured of it.
    /// @return The UUID it was captured with, or a fresh one when it has none, or when another object is
    ///         named by it already (a snapshot that repeats one).
    [[nodiscard]] vtcontrol::Uuid restoredUuid(vtcontrol::ObjectKind kind,
                                               std::optional<ObjectIdentityRecord> const& identity);

    /// A restored session's initialInput, held until its shell shows its first prompt or the fallback fires.
    struct PendingInitialInput
    {
        SessionHost* host;                                   ///< The host, for the fallback's callback.
        vtworkspace::SessionId session;                      ///< The session it is typed into.
        std::string input;                                   ///< What is typed.
        std::optional<core::net::DeadlineTimer> fallback {}; ///< Types it anyway after InitialInputFallback.
    };

    /// A restored session's interrupted command, with the newest command-block id it was restored behind.
    using Interruption = CommandInterruption;

    /// Forgets @p session's interruption once its terminal holds a command of its own: a record newer than
    /// the restored ones that is no longer at its prompt. Loop thread, after a screen update.
    void clearInterruptionOnNextCommand(vtworkspace::SessionId session);

    /// Holds @p input for @p session until its first prompt, arming the fallback. Loop thread.
    void holdInitialInput(vtworkspace::SessionId session, std::string input);

    /// Forwards a screen update of @p session to the stream subscribers, repainting the status line first
    /// when extensions draw into it and a client mirrors the screen. Loop thread, the pump's post.
    void onSessionScreenUpdated(vtworkspace::SessionId session);

    /// Types @p session's held input if its terminal shows a prompt (an unfinished command block): the seeded
    /// records are all finished, so one is the shell's own. Loop thread, after a screen update.
    void typeInitialInputAtPrompt(vtworkspace::SessionId session);

    /// Types @p session's held input now and forgets it, disarming the fallback.
    void typeInitialInput(vtworkspace::SessionId session);

    /// What the fallback timer does. @param pending The PendingInitialInput.
    static void initialInputFallbackExpired(void* pending);

    /// A session's kitty animation frame timer: armed while an animation on its page on display is due.
    struct AnimationTick
    {
        SessionHost* host;                                ///< The host, for the timer's callback.
        vtworkspace::SessionId session;                   ///< The session whose animations it advances.
        std::optional<core::net::DeadlineTimer> timer {}; ///< Fires at @ref deadline; settled when idle.
        core::platform::SteadyTimePoint deadline {};      ///< When @ref timer fires, while it is armed.
        std::optional<core::platform::SteadyTimePoint> lastTick {}; ///< When it last fired, for the throttle.

        /// @return whether the timer is waiting to fire.
        [[nodiscard]] bool isArmed() const noexcept { return timer && !timer->settled(); }
    };

    /// Arms @p session's frame timer from its terminal's kittyAnimationDue(), no sooner than
    /// DaemonMinimumFrameInterval after the last tick. Idempotent: keeps an armed timer unless the deadline
    /// moved earlier, as the terminal announces a deadline from many places. Loop thread: the post of the
    /// session's kittyAnimationDeadlineMoved(), and the timer's own callback.
    void armAnimationTick(vtworkspace::SessionId session);

    /// What the frame timer does: ticks the session's terminal at the loop's time -- which raises the
    /// screen update a client is sent, when a frame advanced -- and re-arms from the next deadline.
    /// @param tick The AnimationTick.
    static void animationTickExpired(void* tick);

    /// Resizes every leaf's terminal to its cell-space projection under the
    /// current client area — run after every layout-shape change so PTY sizes
    /// never drift from the advertised layout. A leaf some client refined takes that size instead
    /// (@see reprojectTab).
    /// @return Whether any leaf's grid moved, so callers can skip a resync of mirrors
    ///         whose grids are already correct.
    SizeChange reprojectLayouts();

    /// Resizes the terminals of @p tab's leaves to their projection under the current client area: what
    /// reprojectLayouts() does for every tab, for the one tab an event names.
    ///
    /// One rule for every re-projection: a leaf takes its pick (@see refinedSize), else its projected rect.
    /// The pick prefers a client that displays the resolved area, so a larger client's grid is not forced
    /// into a smaller area while one does; only an area nobody displays takes any client's. A zoomed leaf's
    /// projected rect is the whole area, and it is resized once.
    /// @param tab The tab to project.
    /// @return Whether any leaf's grid moved.
    SizeChange reprojectTab(vtworkspace::Tab const& tab);
    /// Forgets the refinements of the tab @p tab names, then re-projects it, if it exists: what a tab
    /// whose tree changed needs.
    void reprojectTab(vtworkspace::TabId tab);

    /// Forgets every client's refinements of @p tab's panes: they were measured against a tree that has
    /// just changed, and the clients re-send them after the layout push. Other tabs keep theirs.
    /// @param tab The tab whose tree changed.
    void forgetRefinements(vtworkspace::TabId tab);

    /// Resizes @p backing to @p size while holding its terminal lock, then announces the change to
    /// every stream subscriber (@see SessionStreamEvents::sessionResized).
    ///
    /// resizeScreen mutates shared terminal state and does NOT lock internally; the session's pump
    /// thread writes the same grid under _stateMutex. Every resize path here must therefore hold the
    /// terminal lock across the call, exactly as the GUI's sole caller does
    /// (TerminalSession::attachDisplay) — hence the one helper both of ours go through. Being that
    /// one helper is also why the announcement belongs here: no resize path can forget to make it.
    /// @param session The session whose grid this is, for the announcement.
    /// @param backing The terminal to resize.
    /// @param size The requested grid, in cells; clamped by the terminal before it is applied.
    /// @return Whether the grid moved.
    [[nodiscard]] SizeChange resizeLocked(vtworkspace::SessionId session,
                                          vtbackend::Terminal& backing,
                                          vtpty::PageSize size);

    /// Fans one completed model change out to every subscriber, invoking @p method
    /// on each with @p args. Single-sources the observer loop the ModelEvents
    /// overrides below all share.
    /// @param method A vtworkspace::ModelEvents member function pointer.
    /// @param args The event arguments (copied once here, then passed to each observer).
    template <typename Method, typename... Args>
    void fanOut(Method method, Args... args)
    {
        // The structure observer first: what it keeps must never lag what a subscriber hears.
        if (_structureObserver)
            (_structureObserver->*method)(args...);
        for (auto* observer: _subscribers)
            (observer->*method)(args...);
    }

    /// Tells the structure observer of a change of the host's own (StructureEvents), if one is attached.
    /// @param method A StructureEvents member function pointer.
    /// @param args The event arguments.
    template <typename Method, typename... Args>
    void tellStructure(Method method, Args... args)
    {
        if (_structureObserver)
            (_structureObserver->*method)(args...);
    }

    /// The same, for the session STREAM observers — the other subscriber list.
    /// @param method A SessionStreamEvents member function pointer.
    /// @param args The event arguments (copied once here, then passed to each observer).
    template <typename Method, typename... Args>
    void fanOutStream(Method method, Args... args)
    {
        for (auto* observer: _streamSubscribers)
            (observer->*method)(args...);
    }

    /// Posts @p job, an event of a session's pump, to the loop, counted in pumpEventsInFlight() until it
    /// runs.
    /// @param job What the loop does.
    template <typename Job>
    void postFromPump(Job job)
    {
        _pumpEventsInFlight.fetch_add(1, std::memory_order_acq_rel);
        _loop.post([this, job = std::move(job)] {
            // Before the job: the loop thread, the one reader that acts on the count, cannot tell the
            // difference, and a job that throws is not counted for good.
            _pumpEventsInFlight.fetch_sub(1, std::memory_order_acq_rel);
            job();
        });
    }

    /// Posts a stream event of a session to the loop, fanned out there unless the session ended meanwhile:
    /// a session's callbacks fire on its pump thread.
    /// @param session The session the event is of, passed to each observer first.
    /// @param method A SessionStreamEvents member function pointer.
    /// @param args The event arguments after the session (copied into the posted task).
    template <typename Method, typename... Args>
    void postStreamEvent(vtworkspace::SessionId session, Method method, Args... args)
    {
        postFromPump([this, session, method, ... args = std::move(args)] {
            if (!_sessions.contains(session.value))
                return;
            for (auto* observer: _streamSubscribers)
                (observer->*method)(session, args...);
        });
    }

    /// Recomputes `_pageSize` from every attached client's reported area under the configured
    /// policy. Called whenever the reported set changes — a report arriving, or a client leaving.
    /// Leaves `_pageSize` alone when no client has reported, since the hosted sessions still need
    /// to be some size.
    /// @return SizeChange::Applied when `_pageSize` moved, SizeChange::Unchanged otherwise.
    [[nodiscard]] SizeChange resolveAuthoritativeArea();

    // ServedTabHost: what the served tabs reach of the host, on the loop thread.
    [[nodiscard]] std::optional<vtworkspace::SessionId> createServedTab(vtworkspace::WorkspaceId workspace,
                                                                        SessionSpawnRequest request) override;
    void activate(vtworkspace::SessionId session) override;
    void closeServed(vtworkspace::SessionId session, SessionEnd cause) override;
    void askToSwitch(ConnectionId const& connection,
                     vtworkspace::WorkspaceId leaving,
                     proto::SwitchTargetWire target,
                     SwitchCompletion done) override;
    void revealTo(ConnectionId const& connection, vtworkspace::SessionId session) override;
    void openUrlIn(ConnectionId const& connection, std::string const& url) override;
    [[nodiscard]] std::vector<ConnectionId> showing(vtworkspace::WorkspaceId workspace) const override;
    [[nodiscard]] std::optional<vtworkspace::WorkspaceId> workspaceOf(
        vtworkspace::SessionId session) const override;
    [[nodiscard]] std::string workspaceRef(vtworkspace::WorkspaceId workspace) const override;

    // OwnedPaneHost: what the owned panes reach of the host, on the loop thread.
    [[nodiscard]] std::optional<vtworkspace::SessionId> createOwnedTab(
        OwnedPaneSpawn const& spawn, vtcontrol::Uuid pane, vtworkspace::WorkspaceId workspace) override;
    void closeOwnedSession(vtworkspace::SessionId session) override;
    void writeOwnedInput(vtworkspace::SessionId session, std::string_view bytes) override;
    [[nodiscard]] vtpty::HeldDirectorySpawn heldDirectorySpawn() const override;
    [[nodiscard]] std::optional<vtworkspace::WorkspaceId> firstWorkspace() const override;
    [[nodiscard]] bool findsProgram(OwnedPaneSpawn const& spawn) const override;

    // IServedAdmission: the upgrade latch, read from any thread.
    [[nodiscard]] ServedAdmission current() const noexcept override;

    /// Tells the owned panes which panes the host holds, once every restore path ran: posted to the loop by
    /// the constructor, on each of its exits.
    void postOwnedPaneReconciliation();

    /// Tells the owned panes @p session's status, if it runs one of theirs. Loop thread.
    void noteOwnedPaneStatus(vtworkspace::SessionId session);

    /// @return @p session's status as an agent pane shows it (paneStatusOf()); nullopt for none.
    [[nodiscard]] std::optional<PaneStatus> paneStatusOfSession(vtworkspace::SessionId session) const;

    /// Publishes the workspace @p client selects to the served tabs' mirror.
    void publishSelection(SessionStreamEvents const& client);

    /// @return What raises a hint for a daemon-scoped extension from any thread: posted to the loop, dropped
    ///         once the host or its daemon world is gone.
    [[nodiscard]] ServedSessions::Raise hintRaiser() const;

    /// @return What the served tabs post to the loop through: dropped once the host is gone.
    [[nodiscard]] OwnerPost loopPost() const;

    /// Makes the daemon-scoped extensions, their jobs run on the loop while the host lives.
    /// @param factory What makes them; empty for none.
    /// @return The extensions; null for none.
    [[nodiscard]] std::shared_ptr<IDaemonWorldHosting> makeDaemonWorld(DaemonWorldFactory const& factory);

    /// Sends every pending daemon-scoped extension's question to each connection that can answer it and was
    /// not sent it yet; one sent to any counts as offered (_consentOffers).
    void offerDaemonExtensionRequests();

    /// Repaints the indicator row of every session that shows a daemon-scoped extension's summary, and tells
    /// the attached clients: what a published summary, or a failed start, does once per loop turn.
    void daemonSummariesChanged();

    /// Sends the daemon-scoped extensions' palette rows to every client with a palette, and tells each
    /// running extension that still holds actions to take them (one that faulted before it took them, and was
    /// restarted): what a change of an extension's state or rows does once per loop turn.
    void extensionPresenceChanged();

    /// The session hooks a new session's status-line extensions reach the host through, every one of which
    /// does nothing once the session is gone.
    /// @param session The session about to be spawned.
    /// @return Its extensions; none without IExtensionHosting.
    [[nodiscard]] HostedSessionExtensions makeSessionExtensions(vtworkspace::SessionId session);

    /// Repaints @p session's indicator status line from its extensions and tells them what they newly follow,
    /// as a frame would: the daemon renders none, and its clients mirror the row. Takes the terminal lock.
    void refreshStatusLine(HostedSession& session);

    /// A frame of @p session's extensions was published: repaints the row its clients mirror, and tells them.
    void extensionFramePublished(vtworkspace::SessionId session);

    /// Other extensions run in @p session now: its terminal is told, and its clients the row they draw.
    void extensionsReplaced(vtworkspace::SessionId session);

    /// Opens @p request for every client to answer, unless it is answered or open already.
    void offerPermission(vtworkspace::SessionId session, proto::PermissionRequest request);

    /// Looks every workspace up again.
    void refreshAllWorkspaceGit();

    /// Looks up again every workspace whose active pane is in @p session.
    /// @param session The session whose directory or command state just changed.
    void refreshWorkspaceGitOf(vtworkspace::SessionId session);

    /// Arms the poll of the workspaces' git state, unless it is armed, tracked by nobody, or the host holds
    /// no workspace.
    void armWorkspaceGitPoll();

    /// What the git poll does: looks every workspace up again, and re-arms while the host holds a workspace.
    /// @param host The SessionHost.
    static void pollWorkspaceGit(void* host);

    /// Arms the once-a-second poll of the hosted programs, unless it is armed or nothing follows them: no
    /// session's extensions follow the foreground process, and every pane's directory is one its shell
    /// reports. Asked again whenever a session's extensions are replaced, a session is installed, or a
    /// directory told.
    void armForegroundPoll();

    /// Moves the open permission questions @p gone asked to another session whose extensions run, or closes
    /// them when none is left. Loop thread.
    /// @param gone The session that exited, no longer hosted.
    /// @return The questions moved, as they read now, for the observers to be told of.
    [[nodiscard]] std::vector<proto::PermissionRequest> rehomePermissionRequests(vtworkspace::SessionId gone);

    /// @return Whether some session's extensions follow the foreground process.
    [[nodiscard]] bool followsForegroundProcess() const noexcept;

    /// @return Whether some pane's shown directory is not one its shell reports, so it is the process's to
    /// ask.
    [[nodiscard]] bool followsProcessDirectory() const noexcept;

    /// What the poll does: tells every session's extensions of its foreground program, and its subscribers of
    /// a process's directory that moved, and re-arms while either is followed. @param host The SessionHost.
    static void pollForegroundProcesses(void* host);

    /// Releases what the runners of a session just destroyed retire, a second from now: a runner retires
    /// its engine only once its lane ran its last job. Only with extensions.
    void scheduleRetiredRelease();

    /// What the release timer does. @param host The SessionHost.
    static void releaseRetired(void* host);

    /// Reprojects PTY sizes onto the new layout, THEN fans the event out — the
    /// required order for every layout-shape change, so shells never see a size
    /// that lags what observers are about to advertise. Spelling the reproject at
    /// the call site keeps a newly added shape-changing event from silently
    /// forgetting it. The changed tab's refinements are forgotten first (@see forgetRefinements);
    /// every other tab keeps its own, so its panes are not bounced through the projection.
    /// @param method A vtworkspace::ModelEvents member function pointer.
    /// @param tab The tab whose tree changed.
    /// @param args The remaining event arguments (forwarded to fanOut).
    template <typename Method, typename... Args>
    void fanOutAfterReproject(Method method, vtworkspace::TabId tab, Args... args)
    {
        forgetRefinements(tab);
        std::ignore = reprojectLayouts();
        fanOut(method, tab, args...);
    }

    /// What a job another thread posts reaches the host through: revoked, on the loop thread, as the host
    /// goes, so that a job run or destroyed later finds no host rather than a dead one.
    struct HostGate
    {
        SessionHost* host = nullptr; ///< Null once the host is gone. Loop thread only.
    };

    core::net::EventLoop& _loop;
    std::shared_ptr<HostGate> _gate;
    PtyFactory _ptyFactory;
    ProfilePtyFactory _profilePtys;                ///< @see SessionHostConfig::profilePtys
    KeeperChildAdopter _adoptChild;                ///< @see SessionHostConfig::adoptChild
    RecoveredSeeder _seedRecovered;                ///< @see SessionHostConfig::seedRecovered
    StructureEvents* _structureObserver = nullptr; ///< @see attachStructureObserver
    vtbackend::Settings _settings;
    core::Environment const& _environment;
    vtbackend::HostIdentity _identity; ///< Handed to every session this host spawns.
    uint64_t _instance;                ///< @see instance()
    vtbackend::TerminalClocks _clocks; ///< Read by every session this host spawns.
    /// How long a dropped connection's workspace counts as shown to an attach. @see SessionHostConfig
    std::chrono::milliseconds _reconnectGrace;
    vtpty::PageSize _pageSize;        ///< The RESOLVED authoritative client area (see pageSize()).
    SessionPumping _pumping;          ///< Whether new sessions start their PTY pump thread.
    InputWatermarks _inputWatermarks; ///< @see SessionHostConfig::inputWatermarks
    ClientSizePolicy _sizePolicy;
    /// Where every session this host spawns looks up the paths printed on its screen.
    core::platform::FileSystem const& _fileSystem;
    /// Where every session's `{Git}` looks up its branch. Declared before _sessions, so that its probe thread
    /// is joined after every session's terminal stopped asking it.
    HostGitLookups _git;
    /// What every session's kitty file media are read with. @see SessionHostConfig::kittyMedia
    std::optional<vtbackend::kitty_graphics::KittyMediumServices> _kittyMedia;
    /// What every session's terminal decodes PNG images with. @see SessionHostConfig::imageDecoder
    vtbackend::ImageDecoder _imageDecoder;
    /// The host's profiles; null for none. @see SessionHostConfig::profiles
    std::shared_ptr<ProfileCatalog const> _profiles;
    SandboxEscape _ptySandbox; ///< @see SessionHostConfig::ptySandbox
    /// @see SessionHostConfig::heldDirectorySpawn
    std::function<vtpty::HeldDirectorySpawn(SandboxEscape)> _heldDirectorySpawn;
    /// @see SessionHostConfig::programFound
    std::function<bool(vtpty::Process::ExecInfo const&)> _programFound;
    /// What each attached client reported it can display, keyed by its stream subscription so the
    /// entry lives exactly as long as the client does (@see unsubscribeStream). `_pageSize` is
    /// resolved from these, never assigned from one of them.
    std::unordered_map<SessionStreamEvents*, ClientArea> _clientAreas;
    /// Stamps each report so `ClientSizePolicy::Latest` can order them. A counter rather than a
    /// clock, so a test can reproduce an ordering exactly.
    uint64_t _nextAreaSequence = 1;
    /// One pane's refinements: per reporting client, its latest word on the pane's grid (@see applyPaneSize),
    /// stamped from _nextAreaSequence so the most recent one can be told apart.
    using PaneRefinements = std::unordered_map<SessionStreamEvents*, ClientArea>;
    /// One client's cell size report, stamped from _nextAreaSequence when it changed (@see
    /// applyCellPixelSize).
    struct ClientCell
    {
        vtpty::ImageSize cell;
        uint64_t sequence = 0;
    };
    /// What each client last reported as its cell size; keyed and pruned as _clientAreas is.
    std::unordered_map<SessionStreamEvents*, ClientCell> _clientCells;
    /// The cell size a client last decided (@see learnedCellPixelSize); kept when every client is gone.
    std::optional<vtpty::ImageSize> _learnedCellPixelSize;
    /// @see SessionHostConfig::defaultCellPixelSize
    vtpty::ImageSize _defaultCellPixelSize;
    /// Decides the daemon's cell size from _clientCells and records it as the learned one
    /// (_learnedCellPixelSize), touching no terminal: the latest report of a client
    /// whose area is the resolved `_pageSize`, else the latest of any client; with no report at all, the cell
    /// stays what it was. Runs BEFORE the panes are resized, so that resizeLocked() moves each PTY's grid and
    /// cell at once. Precondition: `_pageSize` is already re-resolved (resolveAuthoritativeArea).
    /// @return CellChange::Moved when cellPixelSize() moved, CellChange::Unchanged otherwise.
    [[nodiscard]] CellChange adoptResolvedCellPixelSize();
    /// Takes a cell size a previous run learned (a snapshot, a handover image) as the one learned here,
    /// unless it is out of bounds, which is logged and leaves things as they were. Runs before any session
    /// is spawned or adopted, so each starts on it; only the constructor's restore paths call it.
    /// @param stored What the snapshot or image held; none for none.
    /// @param source What it came from, for the log.
    void seedLearnedCellPixelSize(std::optional<vtpty::ImageSize> stored, std::string_view source);
    /// Pushes cellPixelSize() into every terminal not already at it, when @p cell says it moved: those
    /// resizeLocked() did not reach, since their grid stayed. Announces nothing, as no grid moved. Takes each
    /// terminal's lock in turn and calls nothing that fans out while holding it.
    /// @param cell What adoptResolvedCellPixelSize() returned.
    void settleCellPixelSize(CellChange cell);
    /// The one shape every size report settles the cell size in: adoptResolvedCellPixelSize(), then @p
    /// resize, then settleCellPixelSize(). Precondition: `_pageSize` is already re-resolved
    /// (resolveAuthoritativeArea).
    /// @param resize Resizes the panes the report moves; returns whether any grid moved.
    /// @return What @p resize returned.
    template <typename Resize>
    [[nodiscard]] SizeChange resizingWithCellPixelSize(Resize&& resize);
    /// Records @p cell as @p client's latest word on its cell size, unless it repeats the client's last
    /// one (@see applyCellPixelSize). Applies nothing: the caller settles it (resizingWithCellPixelSize).
    /// @param client The reporting client.
    /// @param cell Its cell size, each extent positive (Require); none records nothing.
    void recordCellPixelSize(SessionStreamEvents* client, std::optional<vtpty::ImageSize> cell);
    /// Pushes cellPixelSize() into @p backing under its lock; calls nothing that fans out.
    /// @param backing A hosted terminal.
    void pushCellPixelSize(vtbackend::Terminal& backing) const;
    /// Per session, its pane refinements. Pruned when the client departs (unsubscribeStream) or reports a
    /// different area (applyClientSize), when the pane's tab changes its tree (forgetRefinements), or when
    /// the session is erased (eraseSession).
    std::unordered_map<uint64_t, PaneRefinements> _paneRefinements;

    /// Per client, how many panes it holds a refinement of; a client with none has no entry. Lets the
    /// paths that forget a client's refinements skip the walk over every pane when it refined none.
    std::unordered_map<SessionStreamEvents*, size_t> _refinementCounts;

    /// @param refinements One pane's refinements.
    /// @return The pane's pick: the latest ELIGIBLE one -- from a client whose own reported area is the
    ///         resolved `_pageSize` -- if there is one; else, when no client's area is `_pageSize` at all,
    ///         the latest one of any client; else none.
    [[nodiscard]] std::optional<vtpty::PageSize> refinedSize(PaneRefinements const& refinements) const;
    /// @return Whether any attached client reported the resolved `_pageSize` as its area.
    [[nodiscard]] bool anyClientDisplaysPageSize() const;
    /// @param client A reporting client.
    /// @return Whether @p client displays the resolved area (`_pageSize`): only such a client measured its
    ///         panes, and sized its cells, for the grid the terminals hold.
    [[nodiscard]] bool displaysResolvedArea(SessionStreamEvents* client) const;
    /// @param session A session.
    /// @return Its pane's pick (@see refinedSize), if it has one.
    [[nodiscard]] std::optional<vtpty::PageSize> pickOf(vtworkspace::SessionId session) const;
    /// @param session A session.
    /// @return Its pane's rect under the current area -- the whole area for a zoomed pane -- or nothing for a
    ///         session no tab shows.
    [[nodiscard]] std::optional<vtpty::PageSize> projectedSize(vtworkspace::SessionId session) const;
    /// Resizes @p session's terminal @p backing to its pane's pick, else its projection, else @p fallback;
    /// leaves it alone when there is none of the three.
    /// @return Whether its grid moved.
    SizeChange resizeToPick(vtworkspace::SessionId session,
                            vtbackend::Terminal& backing,
                            std::optional<vtpty::PageSize> fallback);

    /// What decides the picks a change of @p client's area or refinements can move, taken before it.
    struct PickSnapshot
    {
        /// anyClientDisplaysPageSize() at the time: when it flips, so does the pick of panes nobody touched.
        bool isAreaDisplayed = false;
        /// Each pane the client held a refinement of, with its pick at the time.
        std::vector<std::pair<vtworkspace::SessionId, std::optional<vtpty::PageSize>>> picks;
    };
    /// @param forgotten The client whose refinements the change is about to forget; null when it forgets
    /// none.
    /// @return What settlePicks() compares against afterwards.
    [[nodiscard]] PickSnapshot snapshotPicks(SessionStreamEvents* forgotten) const;
    /// Settles the panes after a client's area or refinements changed: re-projects every pane when the
    /// resolved area moved or whether any client displays it flipped, as both move the pick of panes the
    /// client never touched; else resizes, alone, each pane of @p before whose pick moved.
    ///
    /// Precondition: `_pageSize` is already re-resolved (resolveAuthoritativeArea) and the client's
    /// forgotten refinements already erased, so the picks compared against @p before are the final ones.
    /// @param area What resolveAuthoritativeArea() returned.
    /// @param before snapshotPicks() of the client, taken before the change.
    /// @return Whether any grid moved.
    SizeChange settlePicks(SizeChange area, PickSnapshot const& before);

    /// Records @p client's refinement of @p session's pane.
    void recordRefinement(SessionStreamEvents* client, vtworkspace::SessionId session, vtpty::PageSize size);
    /// Forgets every client's refinement of the pane of session @p session.
    void forgetPaneRefinements(uint64_t session);
    /// Forgets every refinement @p client holds.
    void forgetClientRefinements(SessionStreamEvents* client);

    uint64_t _nextSessionId;
    std::optional<vtworkspace::SessionId> _pendingSessionId; ///< Consumed by the model's allocator.
    /// The extensions every session runs; null for none. Declared before _sessions, so that it is destroyed
    /// after every session's extensions: its runtime joins the threads their runners lived on.
    std::shared_ptr<IExtensionHosting> _extensions;
    /// The actions the user invoked, queued per daemon-scoped extension, and each connection's origin. Before
    /// _served, which reads the origins, and _daemonWorld, which takes them; its hints reach the world
    /// through the loop and the gate.
    ExtensionActions _extensionActions;
    /// Whether a served or owned spawn is admitted (@see closeServedSessions): written on the loop, read from
    /// any thread (IServedAdmission).
    std::atomic<ServedAdmission> _servedAdmission { ServedAdmission::Open };
    /// Which workspace each attached window selects, and which was focused last. Before _served and
    /// _ownedPanes, which read it.
    ConnectionWorkspaces _connectionWorkspaces;
    /// The served tabs and their devices. Before _daemonWorld, whose extensions serve them, and before
    /// _sessions, which hold the devices it made.
    ServedSessions _served;
    /// The registry the owned panes are read from and written to. Before _ownedPanes.
    std::shared_ptr<IOwnedPaneStore> _ownedPaneStore;
    /// Writes _ownedPaneStore off the loop; flushed as it goes, after _ownedPanes.
    AsyncOwnedPaneStore _ownedPaneWriter;
    /// The agent panes daemon-scoped extensions opened. Built from the raw registry before the restore runs,
    /// so Unreconciled until the constructor's posted reconciliation ran; before _daemonWorld, whose boot
    /// extensions may list their panes at once.
    OwnedPanes _ownedPanes;
    /// The daemon-scoped extensions; null for none. Made by SessionHostConfig::daemonWorld in the
    /// constructor, stopped by the destructor before it drains the loop. @see makeDaemonWorld
    std::shared_ptr<IDaemonWorldHosting> _daemonWorld;
    std::unordered_map<uint64_t, std::unique_ptr<HostedSession>> _sessions;
    /// @see pumpEventsInFlight()
    std::atomic<std::size_t> _pumpEventsInFlight { 0 };
    /// When a session last got input, and from which connection (none for the control API's).
    struct LastInput
    {
        core::platform::SteadyTimePoint at;
        std::optional<ConnectionId> from;
    };
    /// When each session last got client input, on `_loop`'s clock (@see lastInputAt). Erased with the
    /// session's `_sessions` entry, by eraseSession().
    std::unordered_map<uint64_t, LastInput> _lastInput;
    /// The light/dark preference a session's palette was last seeded under, where a client changed it from
    /// HostedColorPreference; erased with the session.
    std::unordered_map<uint64_t, vtbackend::ColorPreference> _colorPreferences;
    /// The preference the latest client stated, which new sessions are built under; HostedColorPreference
    /// until one states its own.
    vtbackend::ColorPreference _defaultColorPreference = HostedColorPreference;
    /// Every permission request no client answered yet, oldest first; one per installed extension and
    /// manifest digest.
    std::vector<proto::PermissionRequest> _pendingPermissions;
    /// Asks the hosted programs who runs in the foreground, once a second; armed only while a session runs
    /// extensions.
    std::optional<core::net::DeadlineTimer> _foregroundPoll;
    /// Looks the workspaces' git state up every WorkspaceGitPollInterval, once a workspace's directory is
    /// known.
    std::optional<core::net::DeadlineTimer> _workspaceGitPoll;
    /// Looks the workspaces' git state up off the loop thread; null when the host tracks none.
    std::unique_ptr<WorkspaceGitTracker> _workspaceGit;
    /// Releases what runners retired, a while after a session with extensions went. @see
    /// scheduleRetiredRelease
    std::optional<core::net::DeadlineTimer> _retiredRelease;
    /// The children of sessions a handover could not adopt, not reaped yet. Loop thread. @see reapWhenExited
    std::vector<int64_t> _orphans;
    /// Reaps _orphans as they exit; armed only while one is left. @see armOrphanReap
    std::optional<core::net::DeadlineTimer> _orphanReap;
    std::chrono::milliseconds _announcedStatusPatience; ///< @see SessionHostConfig::announcedStatusPatience
    std::chrono::milliseconds _consentReaskInterval;    ///< @see SessionHostConfig::consentReaskInterval
    /// When each daemon-scoped extension's question was last offered to the windows, while unanswered: what
    /// ask() refuses to re-send within _consentReaskInterval. Erased as the question is answered or revoked;
    /// keyed by names that compose only. Loop thread.
    std::map<std::string, core::platform::SteadyTimePoint, std::less<>> _consentOffers;
    /// A session whose end waits for its program's announced status. @see settleEnd
    struct EndWait
    {
        SessionHost* host = nullptr;
        vtworkspace::SessionId session {};
        std::optional<core::net::DeadlineTimer> patience; ///< Ends it without the status when it fires.
    };
    /// The sessions whose end waits, by session id. Loop thread.
    std::unordered_map<uint64_t, std::unique_ptr<EndWait>> _endWaits;
    std::vector<vtworkspace::ModelEvents*> _subscribers;
    std::vector<SessionStreamEvents*> _streamSubscribers;
    /// The handshaken native Attach connections. @see connectedClients
    std::vector<SessionStreamEvents*> _attachedClients;
    /// A switch asked of a client and not yet answered. @see requestSwitch
    struct PendingSwitch
    {
        SessionHost* host;                                  ///< The host, for the timeout's callback.
        uint32_t request;                                   ///< Its request id.
        ConnectionId client;                                ///< Who was asked.
        SwitchCompletion done;                              ///< Told the outcome.
        std::optional<core::net::DeadlineTimer> timeout {}; ///< Fails the switch after SwitchAnswerTimeout.
    };
    uint32_t _nextSwitchRequest = 0; ///< The last SwitchRequest id handed out.
    /// By request id. Owned by pointer: the timeout is handed the entry's address.
    std::unordered_map<uint32_t, std::unique_ptr<PendingSwitch>> _pendingSwitches;

    /// Ends the pending switch @p request with @p reply, if it is still pending.
    void settleSwitch(uint32_t request, proto::SwitchReply reply);

    /// writeInput() and writeInputFrom(): records @p from, if any, as the session's typist.
    void writeInputAs(vtworkspace::SessionId session,
                      std::string_view bytes,
                      std::optional<ConnectionId> from,
                      proto::InputKind kind);
    /// By workspace: until when a dropped connection's selection of it counts as shown to an attach.
    std::unordered_map<uint64_t, core::platform::SteadyTimePoint> _reconnectHolds;
    /// Names the raise holder again, and tells the connection that gained the role and the one that lost it.
    void settleRaiseRole();
    /// The value the last focus report was stamped with. @see noteFocus
    uint64_t _focusCounter = 0;
    /// The stamp of each attached client's last `Focused` report; absent for one never focused.
    std::unordered_map<SessionStreamEvents const*, uint64_t> _focusSerials;
    /// Stamps @p workspace as left now; 0, a connection that selected none, is ignored. @see leftAt
    void noteLeft(uint64_t workspace);
    /// The workspace each attached client selected when the host last heard of it. @see noteSelected
    std::unordered_map<SessionStreamEvents const*, uint64_t> _selectionSeen;
    /// By workspace: when a connection last stopped selecting it. @see leftAt
    std::unordered_map<uint64_t, uint64_t> _leftAt;
    /// The stamp _leftAt handed out last.
    uint64_t _leftClock = 0;
    /// The connection holding the raise role now; nullopt while none is attached.
    std::optional<ConnectionId> _raiseHolder;
    /// What serves the extensions' control calls. @see attachExtensionControl
    std::reference_wrapper<vtcontrol::ControlApi> _extensionControl;
    /// Every restored session's input not typed yet, by session id. Erased with the session, by
    /// eraseSession(). Owned by pointer: its fallback timer is handed the entry's address.
    std::unordered_map<uint64_t, std::unique_ptr<PendingInitialInput>> _initialInputs;
    /// Every session's kitty animation frame timer, by session id, once one was armed. Erased with the
    /// session, by eraseSession(), so no timer outlives the terminal it ticks. Owned by pointer: its timer is
    /// handed the entry's address.
    std::unordered_map<uint64_t, std::unique_ptr<AnimationTick>> _animationTicks;
    /// The restored sessions whose command the restart stopped and that have run nothing since. Loop thread.
    std::unordered_map<uint64_t, Interruption> _interruptions;
    RestoreOutcome _restoreOutcome = RestoreOutcome::NothingRealized; ///< @see restoreOutcome
    std::expected<void, handover::HandoverError> _handoverOutcome {}; ///< @see handoverOutcome
    /// The sessions a handover brought back without their screen, not yet told to a client. Loop thread.
    std::vector<vtworkspace::SessionId> _unrestoredScreens;
    /// What the daemon could not start as configured, not yet told to a client. Loop thread.
    std::vector<std::string> _degradations;
    std::vector<RestoredWorkspace>
        _restoreAnnouncement {}; ///< What @ref takeRestoreAnnouncement has yet to tell.

    /// The UUIDs and names of workspaces, tabs and panes. Declared before the model, whose events bind into
    /// it.
    ObjectRegistry _objects;
    /// Mirrors every tab name the registry changes into the model (@see mirrorTabName()).
    ObjectRegistry::Subscription _tabNameMirror;
    /// The UUID of the tab a creation path is about to add; bound by `tabAdded`, then cleared.
    std::optional<StagedTab> _stagedTab;

    vtworkspace::SessionModel _model; ///< Last member: its callbacks reach into the host.
    vtworkspace::WorkspaceId _workspace;
};

/// Scoped subscription: keeps @p Observer subscribed to @p Host for this object's
/// lifetime. The Host's subscribe/unsubscribe methods are passed as callables so the
/// same template serves both stream and model-event subscriptions.
template <typename Host, typename Observer>
class ScopedSubscription
{
  public:
    using SubscribeFn = void (Host::*)(Observer*);
    using UnsubscribeFn = void (Host::*)(Observer*);

    /// Subscribes @p observer to @p host via @p subscribe for this object's lifetime.
    ScopedSubscription(Host& host, Observer& observer, SubscribeFn subscribe, UnsubscribeFn unsubscribe):
        _host(host), _observer(observer), _unsubscribe(unsubscribe)
    {
        (_host.*subscribe)(&_observer);
    }

    ~ScopedSubscription() { (_host.*_unsubscribe)(&_observer); }

    ScopedSubscription(ScopedSubscription const&) = delete;
    ScopedSubscription& operator=(ScopedSubscription const&) = delete;
    ScopedSubscription(ScopedSubscription&&) = delete;
    ScopedSubscription& operator=(ScopedSubscription&&) = delete;

  private:
    Host& _host;
    Observer& _observer;
    UnsubscribeFn _unsubscribe;
};

/// Scoped stream subscription: connection coroutines keep one in their frame
/// so the observer is removed even when the serve loop unwinds early.
using ScopedStreamSubscription = ScopedSubscription<SessionHost, SessionStreamEvents>;

/// Scoped model-events subscription: a native client keeps one in its frame so
/// its layout observer is removed even when the serve loop unwinds early.
using ScopedModelSubscription = ScopedSubscription<SessionHost, vtworkspace::ModelEvents>;

/// Factory for stream subscriptions — avoids repeating the member-function
/// pointers at every call site.
inline ScopedStreamSubscription makeScopedStreamSubscription(SessionHost& host, SessionStreamEvents& observer)
{
    return ScopedStreamSubscription {
        host, observer, &SessionHost::subscribeStream, &SessionHost::unsubscribeStream
    };
}

/// Scoped extension-control attachment: a control API keeps one for its lifetime, serving the host's
/// extensions while it lives. @see SessionHost::attachExtensionControl
using ScopedExtensionControl = ScopedSubscription<SessionHost, vtcontrol::ControlApi>;

/// Factory for the extension-control attachment.
inline ScopedExtensionControl makeScopedExtensionControl(SessionHost& host, vtcontrol::ControlApi& api)
{
    return ScopedExtensionControl {
        host, api, &SessionHost::attachExtensionControl, &SessionHost::detachExtensionControl
    };
}

/// Factory for model-event subscriptions.
inline ScopedModelSubscription makeScopedModelSubscription(SessionHost& host,
                                                           vtworkspace::ModelEvents& observer)
{
    return ScopedModelSubscription { host, observer, &SessionHost::subscribe, &SessionHost::unsubscribe };
}

} // namespace vthost
