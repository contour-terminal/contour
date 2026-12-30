// SPDX-License-Identifier: Apache-2.0
#include <vthost/SessionHost.hpp>

#include <vtbackend/screen/WorkspaceName.hpp>

#include <vtpty/Process.hpp>

#include <core/Assert.hpp>
#include <core/Overloaded.hpp>
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iterator>
#include <mutex>
#include <ranges>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <vtcontrol/ControlApi.hpp>
#include <vthost/CellPixelBounds.hpp>
#include <vthost/HistorySeed.hpp>
#include <vthost/HostedShell.hpp>
#include <vthost/Logging.hpp>
#include <vthost/RerunPolicy.hpp>
#include <vthost/SessionSettings.hpp>
#include <vthost/TappingPty.hpp>
#include <vthost/control/LoopControlBridge.hpp>
#include <vtworkspace/Pane.hpp>
#include <vtworkspace/PaneLayout.hpp>
#include <vtworkspace/Tab.hpp>
#include <vtworkspace/TabName.hpp>

namespace vthost
{

using vtcontrol::ObjectKind;
using vtcontrol::ObjectRef;
using vtcontrol::Uuid;
using vtworkspace::PaneId;
using vtworkspace::SessionId;
using vtworkspace::SplitState;
using vtworkspace::Tab;
using vtworkspace::TabId;
using vtworkspace::WorkspaceId;

// ---------------------------------------------------------------------------
// HostGitLookups

HostGitLookups::HostGitLookups(std::optional<vtbackend::GitHeadServices> given,
                               core::platform::FileSystem const& fileSystem):
    _fileSystem { !given && &fileSystem == &core::platform::NativeFileSystem::instance()
                      ? std::make_unique<vtbackend::NativeGitFileSystem>(fileSystem)
                      : nullptr },
    // Started here, on the thread building the host: the daemon blocks its shutdown signals before it does,
    // and the probe thread inherits that mask, as every pump thread does.
    _executor { _fileSystem ? std::make_unique<core::async::ThreadPoolExecutor>(1) : nullptr },
    _services { _fileSystem ? std::optional { vtbackend::GitHeadServices { .executor = *_executor,
                                                                           .fileSystem = *_fileSystem } }
                            : given }
{
}

// ---------------------------------------------------------------------------
// HostedSession

HostedSession::HostedSession(SessionId id,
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
                             HostedSessionExtensions extensions,
                             std::string profileName,
                             SettingsOrigin settingsOrigin,
                             std::optional<vtbackend::GitHeadServices> git,
                             std::optional<vtbackend::kitty_graphics::KittyMediumServices> kittyMedia,
                             vtbackend::ImageDecoder imageDecoder,
                             std::optional<ServedBy> servedBy):
    _id(id),
    _profileName(std::move(profileName)),
    _settingsOrigin(settingsOrigin),
    _servedBy(std::move(servedBy)),
    _statedSettings(toWireSessionSettings(settings)),
    _extensions(std::move(extensions.extensions)),
    _events(std::move(identity),
            std::move(onScreenUpdated),
            std::move(onKittyAnimationDeadlineMoved),
            std::move(onBell),
            std::move(onNotify),
            std::move(onCopyToClipboard),
            std::move(onSignal),
            // A published frame repaints the indicator, and tells the host when what the extensions follow
            // changed: the worker reads that lock-free, and hands the loop only the change.
            [this,
             published = std::move(extensions.onPublished),
             followingChanged = std::move(extensions.onForegroundFollowingChanged)] {
                if (published)
                    published();
                if (_extensions && followingChanged
                    && _foregroundFollowing.changed(_extensions->subscriptions()))
                    followingChanged();
            }),
    _terminal(_events,
              env,
              fileSystem,
              std::move(pty),
              std::move(settings),
              // The daemon runs no {Command} items: commands an extension declares run in its runtime, under
              // the user's permission.
              std::nullopt,
              clocks,
              vtbackend::randomSemanticBlockTokens(),
              std::nullopt,
              _extensions ? std::optional { _extensions->terminalServices() } : std::nullopt,
              extensions.daemonSummaries,
              git,
              std::move(kittyMedia),
              std::move(imageDecoder)),
    _onClosed(std::move(onClosed))
{
    // DECSSDT 2 only REQUESTS the host-writable status line; the frontend decides.
    // The daemon honors it (the GUI does the same), so an app's status line works.
    _events.onShowHostWritableStatusLine = [this] {
        _terminal.answerHostWritableStatusLineRequest(vtbackend::HostWritableStatusLineAnswer::Shown);
    };
    // Refused, not dropped: a client reads until the terminating chunk. No lock here -- the hook runs on the
    // parser thread with the terminal lock held -- and the pump's flushInput() after the batch writes it.
    _events.onCaptureBuffer = [this] {
        _terminal.primaryScreen().replyCaptureBufferEnd();
    };
    // Once the terminal they reach exists; they are built on another thread, and run once handed back.
    if (_extensions)
        _extensions->start();
}

namespace
{
    /// @return @p device, or what it taps; const as @p device is.
    template <typename Device>
    [[nodiscard]] Device* untapped(Device* device) noexcept
    {
        using Tapping = std::conditional_t<std::is_const_v<Device>, TappingPty const, TappingPty>;
        auto* const tapped = dynamic_cast<Tapping*>(device);
        return tapped != nullptr ? &tapped->inner() : device;
    }
} // namespace

vtpty::ChildProcess const* HostedSession::process() const noexcept
{
    return dynamic_cast<vtpty::ChildProcess const*>(untapped(&_terminal.device()));
}

vtpty::ChildProcess* HostedSession::process() noexcept
{
    return dynamic_cast<vtpty::ChildProcess*>(untapped(&_terminal.device()));
}

void HostedSession::pollForegroundProcess()
{
    if (!followsForegroundProcess())
        return;
    auto const* const child = process();
    if (child == nullptr)
        return;
    auto name = child->foregroundProcessName();
    if (!name || *name == _foregroundProcessName)
        return;
    _foregroundProcessName = std::move(*name);
    auto const guard = std::lock_guard { _terminal };
    _terminal.foregroundProcessChanged(_foregroundProcessName);
}

std::string HostedSession::processDirectory()
{
    auto const* const child = process();
    if (child == nullptr)
        return {};
    // "." is the lookup's failure value.
    auto directory = child->workingDirectory();
    return directory == "." ? std::string {} : directory;
}

ShownDirectory HostedSession::shownDirectory()
{
    {
        auto const guard = std::lock_guard { _terminal };
        if (auto resolved = _terminal.resolveWorkingDirectory(vtbackend::CwdPurpose::Display))
            return ShownDirectory { .path = std::move(resolved->path),
                                    .source = ShownDirectorySource::Reported,
                                    .locality = resolved->locality };
    }
    auto directory = processDirectory();
    if (directory.empty())
        return ShownDirectory {};
    return ShownDirectory { .path = std::move(directory),
                            .source = ShownDirectorySource::Process,
                            .locality = vtbackend::ContextLocality::Local };
}

HostedSession::~HostedSession()
{
    terminate(TerminationReason::Teardown);
    if (_pumpThread && _pumpThread->joinable())
        _pumpThread->join();
}

void HostedSession::start()
{
    if (_pumpThread)
        return;
    // start() reports a failure as a VALUE rather than throwing (it used to throw, which unwound
    // out of session setup -- issue #1711). A daemon has no screen to paint the notice on, so it
    // says so in the log, and still runs the pump: its first read on the dead device ends the loop
    // through the ordinary closed-session path, which prunes the session rather than leaving it
    // hosted and mute.
    if (auto const started = _terminal.device().start(); !started)
        errorLog()("session {}: device failed to start: {}", _id.value, started.error());
    else if (!started->diagnostic.empty())
        sessionLog()("session {}: {}", _id.value, started->diagnostic);
    _pumpThread = std::make_unique<std::thread>([this] { pumpLoop(); });
    // Named before the loop can hand it input: from now on, only the pump writes to the PTY.
    _terminal.setReaderThread(_pumpThread->get_id());
}

void HostedSession::terminate(TerminationReason reason)
{
    // A quiesced session's pump is not running, and announces nothing: asked before the close, which a
    // resume() checks for.
    auto const isQuiesced = _pumpThread && !_pumpThread->joinable() && quiesceRequested();
    _pumpEnd.store(PumpEnd::Terminated, std::memory_order_release);
    if (!_terminal.device().isClosed())
        _terminal.device().close();
    // Unconditionally, even when someone else closed the device first: close() wakes a blocked
    // reader exactly once, and the pump consumes that wakeup before it re-tests the loop condition
    // below. A second wakeup costs one eventfd write and removes the whole class of "who closed it
    // first" lost-wakeup reasoning from the teardown path.
    _terminal.device().wakeupReader();
    if (isQuiesced && reason == TerminationReason::Requested)
    {
        _endCause = SessionEnd::Requested;
        announceClosed();
    }
}

void HostedSession::announceClosed()
{
    if (_closeAnnounced.test_and_set(std::memory_order_acq_rel))
        return;
    if (_onClosed)
        _onClosed();
}

void HostedSession::pumpLoop()
{
    // Mirrors TerminalSession::mainLoop: block in the PTY read, parse, repeat,
    // until the device closes (shell exit or terminate()). Each batch flushes
    // the terminal's queued replies back into the PTY — the daemon-side stand-in
    // for the GUI's screenUpdated->flushInput hop; without it a shell blocks in
    // its startup terminal probes (DA1, OSC 11, kitty keyboard) forever.
    //
    // The device test is what LETS THIS LOOP END, and it is not redundant with
    // processInputOnce()'s own return: a read on a closed device reports EAGAIN, and
    // processInputOnce answers EAGAIN with `true` (retry) rather than `false` (done). The pump
    // reads with NO timeout, so the retry blocks in the selector forever with no further wakeup
    // coming — and HostedSession's destructor joins this thread, so the whole daemon hung on
    // SIGTERM as soon as it hosted a single session. The GUI's mainLoop ends for the same reason,
    // via its own `_terminating` flag; deriving the condition from the device instead keeps
    // one source of truth, since the device is what terminate() actually mutates.
    //
    // Before the first read, what waits already goes out: the rest of a write a capture interrupted, the
    // terminal's queued replies, then what clients handed over -- carried over from a previous process
    // (replayCarried()), or queued while quiesced. The rest first, so that no reply queued while it waited
    // lands in the middle of it. Named first, so that the flush below writes rather than wakes the reader it
    // would name otherwise.
    //
    // A capture stops it between any two of these steps: after a batch, after a delivery (what a write it
    // interrupted did not get to the PTY is queued again), after a flush (what that did not write stays the
    // terminal's). What clients handed over stays queued, and the PTY open.
    _terminal.setReaderThread(std::this_thread::get_id());
    if (deliverPending(PendingScope::InterruptedRest) == DeliveryOutcome::Stopped)
        return;
    _terminal.flushInput();
    if (quiesceRequested() || deliverPending(PendingScope::All) == DeliveryOutcome::Stopped)
        return;
    while (!_terminal.device().isClosed() && _terminal.processInputOnce())
    {
        if (quiesceRequested() || deliverPending(PendingScope::All) == DeliveryOutcome::Stopped)
            return;
        _terminal.flushInput();
        if (quiesceRequested())
            return;
    }
    // Ended on its own: a quiesce() asking from now on fails its exchange and learns the session ended. One
    // that asked first finds the PTY closed.
    auto running = PumpEnd::ProcessExited;
    _pumpEnd.compare_exchange_strong(running, PumpEnd::Ended, std::memory_order_acq_rel);
    _endCause = observeEnd();
    // Strictly before the close is announced, and only for a process that ended by itself: a close the
    // host asked for (terminate()) ends the session, and its program-status records with it.
    if (!terminateRequested())
        _terminal.markProcessExited();
    announceClosed();
}

bool HostedSession::awaitsAnnouncedStatus() const
{
    auto const* const child = process();
    return child != nullptr && !terminateRequested()
           && child->statusArrival() == vtpty::StatusArrival::Announced;
}

SessionEnd HostedSession::currentEnd() const
{
    if (!awaitsAnnouncedStatus())
        return endCause();
    return sessionEndOf(process()->checkStatus());
}

SessionEnd HostedSession::observeEnd() const
{
    // The host closing the PTY says nothing of how the program ended; and without a process there is nothing
    // to ask.
    auto const* const child = process();
    if (child == nullptr || terminateRequested())
        return SessionEnd::Exited;
    // Announced by whoever reaps it, perhaps well after the hangup: the host waits for it on the loop
    // (SessionHost::settleEnd()), not here.
    if (child->statusArrival() == vtpty::StatusArrival::Announced)
        return sessionEndOf(child->checkStatus());
    // The PTY reports its hangup before the child is necessarily reaped: give the status a moment to land.
    constexpr auto Patience = std::chrono::milliseconds { 200 };
    constexpr auto Interval = std::chrono::milliseconds { 10 };
    auto const deadline = std::chrono::steady_clock::now() + Patience;
    auto status = child->checkStatus();
    while (!status && !terminateRequested() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(Interval);
        status = child->checkStatus();
    }
    return sessionEndOf(status);
}

void HostedSession::deliverOnPump(DeliveryKind kind, std::string_view bytes)
{
    {
        auto const _ = std::scoped_lock { _pendingMutex };
        // Never into an interrupted write's rest, which goes ahead of the terminal's replies; and never for a
        // served session, whose device keeps or drops each write whole: one client input, one write.
        if (!_servedBy && !_pending.empty() && _pending.back().kind == kind
            && _pending.back().progress == DeliveryProgress::Whole)
            _pending.back().bytes.append(bytes);
        else
            _pending.push_back(CarriedDelivery { .kind = kind, .bytes = std::string { bytes } });
        _pendingBytes += bytes.size();
    }
    // Without a pump, the caller stands in for it: what the terminal queued and what was carried over go
    // first, as the pump's first steps would send them.
    if (!_pumpThread)
    {
        _terminal.flushInput();
        std::ignore = deliverPending(PendingScope::All);
        return;
    }
    // Its read returns, and it delivers what was queued before it reads again. A quiesced pump reads nothing
    // to return from: resume() starts it, which delivers this first.
    if (!quiesceRequested())
        _terminal.device().wakeupReader();
}

namespace
{
    /// Delivers @p bytes as @p kind says.
    /// @return How many of them were delivered: all, unless a PTY write was interrupted or failed.
    std::size_t deliver(vtbackend::Terminal& terminal, DeliveryKind kind, std::string_view bytes)
    {
        switch (kind)
        {
            case DeliveryKind::Pty:
                return static_cast<std::size_t>(std::max(terminal.device().write(bytes), 0));
            case DeliveryKind::Screen: terminal.writeToScreen(bytes); return bytes.size();
        }
        return bytes.size();
    }

    /// @return What an agent pane runs: @p spawn's program, which must be named, in its directory.
    [[nodiscard]] vtpty::Process::ExecInfo ownedExecOf(OwnedPaneSpawn const& spawn)
    {
        return vtpty::Process::ExecInfo { .program = spawn.argv.front(),
                                          .arguments = { std::next(spawn.argv.begin()), spawn.argv.end() },
                                          .workingDirectory = spawn.cwd,
                                          .env = { spawn.environment.begin(), spawn.environment.end() },
                                          .removedEnvironment = spawn.removedEnvironment,
                                          .directory = spawn.directory };
    }
} // namespace

void HostedSession::writeInput(std::string_view bytes)
{
    deliverOnPump(DeliveryKind::Pty, bytes);
}

HostedSession::DeliveryOutcome HostedSession::deliverPending(PendingScope scope)
{
    auto pending = std::vector<CarriedDelivery> {};
    {
        auto const _ = std::scoped_lock { _pendingMutex };
        switch (scope)
        {
            case PendingScope::All: pending = std::exchange(_pending, {}); break;
            case PendingScope::InterruptedRest:
                if (_pending.empty() || _pending.front().progress != DeliveryProgress::InterruptedRest)
                    return DeliveryOutcome::Delivered;
                pending.push_back(std::move(_pending.front()));
                _pending.erase(_pending.begin());
                break;
        }
    }
    // What a capture stopped this before, from @p first on, goes back to the front: ahead of what was handed
    // over since.
    auto const stopAt = [&](std::size_t first) {
        auto const _ = std::scoped_lock { _pendingMutex };
        _pending.insert(_pending.begin(),
                        std::make_move_iterator(pending.begin() + static_cast<std::ptrdiff_t>(first)),
                        std::make_move_iterator(pending.end()));
        return DeliveryOutcome::Stopped;
    };
    for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
    {
        if (quiesceRequested())
            return stopAt(index);
        auto& delivery = pending[index];
        auto const delivered = deliver(_terminal, delivery.kind, delivery.bytes);
        if (delivered < delivery.bytes.size() && quiesceRequested())
        {
            // A write the capture interrupted: its rest goes ahead of everything after it -- and of the
            // terminal's queued replies, which this does not flush, so that none lands in the middle of it --
            // here, and in the pump that delivers it, which sends it before its first flush.
            delivery.bytes.erase(0, delivered);
            delivery.progress = DeliveryProgress::InterruptedRest;
            core::locked(_pendingMutex, [&] { _pendingBytes -= delivered; });
            return stopAt(index);
        }
        // What a parse asked to send goes out ahead of what was handed over after it.
        _terminal.flushInput();
        // Delivered; or the device failed under the write, which leaves nothing to deliver the rest to.
        core::locked(_pendingMutex, [&] { _pendingBytes -= delivery.bytes.size(); });
    }
    return DeliveryOutcome::Delivered;
}

std::expected<QuiescedSession, QuiesceError> HostedSession::quiesce()
{
    return stopForCapture().transform([this] { return captureStopped(); });
}

QuiescedSession HostedSession::captureStopped()
{
    auto state = [this] {
        auto const _ = std::lock_guard { _terminal };
        return _terminal.captureState();
    }();
    // A copy: the live session keeps its queue, for resume() to deliver should the upgrade roll back.
    auto carried = core::locked(_pendingMutex, [this] { return _pending; });
    return QuiescedSession { .terminal = std::move(state), .carried = std::move(carried) };
}

std::expected<void, QuiesceError> HostedSession::stopForCapture()
{
    // Refused before anything stops: a child that has not flushed its terminal yet would lose what is
    // written to it in between, which a capture taken now would claim to carry.
    if (auto const* const child = process();
        child != nullptr && child->spawnProgress() == vtpty::SpawnProgress::InProgress)
        return std::unexpected(QuiesceError::SpawnInProgress);

    // Restarted on a refusal below only when this call stopped it: a session quiesced already stays so.
    auto const pumpWasRunning = _pumpThread && _pumpThread->joinable();
    stopPump();
    // A pump that did not stop as asked ended on its own, or was terminated; either closed the PTY.
    if (_terminal.device().isClosed() || (_pumpThread && !quiesceRequested()))
        return std::unexpected(QuiesceError::Ended);

    // With the pump stopped nothing parses: what is in flight now is what a capture would take.
    auto const tail = [this] {
        auto const _ = std::lock_guard { _terminal };
        return _terminal.inFlightTailCompleteness();
    }();
    if (tail == vtbackend::TailCompleteness::Overflowed)
    {
        if (pumpWasRunning)
            resume();
        return std::unexpected(QuiesceError::InFlightTailOverflowed);
    }
    return {};
}

void HostedSession::stopPump()
{
    if (!_pumpThread || !_pumpThread->joinable())
        return;
    // Unless terminate() asked first, or the pump ended on its own: that pump ends for good, and is waited
    // for all the same.
    auto running = PumpEnd::ProcessExited;
    _pumpEnd.compare_exchange_strong(running, PumpEnd::Quiesced, std::memory_order_acq_rel);
    // A write it waits in returns with what it wrote, and its read returns; it stops before it delivers
    // anything more. A parse in progress ends first; a child blocked on a full PTY needs no progress for
    // that, nor one that reads nothing.
    _terminal.device().interruptWrites();
    _terminal.device().wakeupReader();
    _pumpThread->join();
}

void HostedSession::resume()
{
    // Not quiesced: never started, still running, or ended by itself (its close announced already).
    if (!_pumpThread || _pumpThread->joinable() || !quiesceRequested() || _terminal.device().isClosed())
        return;
    // Before the pump starts: it writes again, and waits for the application to read.
    _terminal.device().allowWrites();
    _pumpEnd.store(PumpEnd::ProcessExited, std::memory_order_release);
    *_pumpThread = std::thread { [this] { pumpLoop(); } };
    _terminal.setReaderThread(_pumpThread->get_id());
}

void HostedSession::replayCarried(std::vector<CarriedDelivery> carried)
{
    auto const empty =
        std::ranges::remove_if(carried, [](auto const& delivery) { return delivery.bytes.empty(); });
    carried.erase(empty.begin(), empty.end());

    auto const _ = std::scoped_lock { _pendingMutex };
    for (auto const& delivery: carried)
        _pendingBytes += delivery.bytes.size();
    _pending.insert(
        _pending.begin(), std::make_move_iterator(carried.begin()), std::make_move_iterator(carried.end()));
}

std::size_t HostedSession::inputBacklog() const
{
    auto const _ = std::scoped_lock { _pendingMutex };
    return _pendingBytes;
}

// ---------------------------------------------------------------------------
// SessionHost

SessionHost::SessionHost(core::net::EventLoop& loop,
                         PtyFactory ptyFactory,
                         vtbackend::Settings settings,
                         core::Environment const& env,
                         SessionHostConfig config):
    _loop(loop),
    _gate(std::make_shared<HostGate>(HostGate { .host = this })),
    _ptyFactory(std::move(ptyFactory)),
    _profilePtys(std::move(config.profilePtys)),
    _adoptChild(std::move(config.adoptChild)),
    _seedRecovered(std::move(config.seedRecovered)),
    // Normalized once, here, so _pageSize and every session that does not override it are derived
    // from settings a host can actually serve.
    _settings(hostedSessionSettings(std::move(settings))),
    _environment(env),
    _identity(std::move(config.identity)),
    _instance(config.instance),
    _clocks(config.clocks),
    _reconnectGrace(config.reconnectGrace),
    _pageSize(_settings.pageSize),
    _pumping(config.pumping),
    _inputWatermarks(config.inputWatermarks),
    _sizePolicy(config.sizePolicy),
    _fileSystem(config.fileSystem.get()),
    _git(config.git, config.fileSystem.get()),
    _kittyMedia(std::move(config.kittyMedia)),
    _imageDecoder(std::move(config.imageDecoder)),
    _profiles(std::move(config.profiles)),
    _ptySandbox(config.ptySandbox),
    _heldDirectorySpawn(std::move(config.heldDirectorySpawn)),
    _programFound(std::move(config.programFound)),
    _defaultCellPixelSize(config.defaultCellPixelSize),
    _nextSessionId(config.firstSessionId),
    _extensions(std::move(config.extensions)),
    _extensionActions(hintRaiser(), _clocks.steady.get()),
    // Before _objects takes config.uuids over.
    _served(config.servedIds ? config.servedIds : config.uuids,
            _extensionActions,
            _connectionWorkspaces,
            *this,
            hintRaiser(),
            loopPost(),
            *this,
            _clocks.steady.get()),
    _ownedPaneStore(config.ownedPaneStore ? std::move(config.ownedPaneStore)
                                          : std::make_shared<InMemoryOwnedPaneStore>()),
    _ownedPaneWriter(*_ownedPaneStore),
    // From the raw registry, before any restore: Unreconciled until postOwnedPaneReconciliation()'s job ran.
    // It asks heldDirectorySpawn() at once, which reads only _profiles, _profilePtys, _ptySandbox and
    // _heldDirectorySpawn, each initialized before it.
    _ownedPanes(OwnedPanesServices {
        .store = _ownedPaneWriter,
        // Minted on the extensions' lane, as the served tabs' ids are, from the same source.
        .ids = config.servedIds ? *config.servedIds : *config.uuids,
        .host = *this,
        .servedTabs = _served,
        .origins = _extensionActions,
        .workspaces = _connectionWorkspaces,
        .admission = *this,
        .tabHost = *this,
        .post = loopPost(),
        .panesChanged =
            [raise = hintRaiser()](std::string_view extension) { raise(extension, ServedHint::Panes); },
    }),
    // Once the loop and the gate exist: the factory may post to the loop already.
    _daemonWorld(makeDaemonWorld(config.daemonWorld)),
    _announcedStatusPatience(config.announcedStatusPatience),
    _consentReaskInterval(config.consentReaskInterval),
    _extensionControl(vtcontrol::nullControlApi()),
    _objects(std::move(config.uuids)),
    _tabNameMirror(_objects.onNameChanged(
        [this](vtcontrol::ObjectRef const& ref, std::string_view name) { mirrorTabName(ref, name); })),
    _model(*this,
           [this]() -> SessionId {
               // The allocator hand-back half of the pre-mint handshake (the GUI's
               // TerminalSessionManager does the same): a seeded creation returns
               // the pre-minted id; anything else mints an unbacked one.
               if (_pendingSessionId)
               {
                   auto const id = *_pendingSessionId;
                   _pendingSessionId.reset();
                   return id;
               }
               return SessionId { _nextSessionId++ };
           }),
    // A handover brings its workspaces back with the ids they had, into a model that holds none yet.
    _workspace(config.handover ? vtworkspace::WorkspaceId {} : _model.createWorkspace()->id())
{
    if (config.workspaceGit)
        _workspaceGit = std::make_unique<WorkspaceGitTracker>(
            config.workspaceGit->probe,
            config.workspaceGit->executor,
            [&loop = _loop](std::function<void()> job) { loop.post(std::move(job)); },
            [this](WorkspaceId workspace, std::optional<GitInfo> const& git) {
                auto const signal = WorkspaceGitChangedSignal { .workspace = workspace, .git = git };
                for (auto* observer: _streamSubscribers)
                    observer->workspaceGitChanged(signal);
            });
    _served.publishPageSize(_pageSize);
    // 0 is SessionId{}, the sentinel for none: a session minted with it could never be named.
    Require(config.firstSessionId != 0);
    Require(_defaultCellPixelSize.area() > 0);
    if (config.handover)
    {
        _handoverOutcome = restoreHandover(*std::move(config.handover));
        // A live upgrade or a keeper recovery: its panes came back, and with them the extensions' own.
        postOwnedPaneReconciliation();
        return;
    }
    // The first workspace is named before anything is spawned into it: its UUID is part of every pane's
    // environment.
    _objects.bind(_workspace, _objects.mint());
    // Realized here, in the BODY: _workspace is the last member to construct, so this is the
    // earliest point a tab can legally be created on it. Runs before runDaemon() binds any
    // listener, so the layout is in place before a client could possibly attach. A restored workspace
    // replaces the startup layout, unless it brought nothing back.
    if (config.restore)
        seedLearnedCellPixelSize(config.restore->snapshot.cellPixelSize, "restore");
    auto const realized = config.restore ? realizeRestoredWorkspace(*config.restore) : RealizedRestore {};
    if (realized.panes > 0)
    {
        _restoreOutcome = RestoreOutcome::Realized;
        _restoreAnnouncement = realized.workspaces;
    }
    else
        realizeStartupLayout(_workspace, config.startupLayout);
    // A cold restart restores no agent pane (the snapshot leaves them out), so this empties the registry.
    postOwnedPaneReconciliation();
}

SessionHost::~SessionHost()
{
    // Before anything else: an agent pane's creation or a served tab's, posted and run by the drain below,
    // must find the host closed rather than create a session it then tears down.
    _servedAdmission.store(ServedAdmission::Closed, std::memory_order_release);
    // No frame timer may tick a terminal the teardown below destroys, nor fire in the drain it turns.
    _animationTicks.clear();
    // Nor may a git lookup tell the host the drain below turns.
    _workspaceGitPoll.reset();
    _workspaceGit.reset();
    // Close every PTY first so all pump threads unblock and join promptly.
    for (auto& [id, session]: _sessions)
        session->terminate(TerminationReason::Teardown);
    if (_extensions || _daemonWorld)
    {
        // The drain below turns the loop: from inside a turn -- or beside one on another thread -- it would
        // re-enter it, or race it.
        Require(!_loop.running());
        // Every runner is destroyed with its session, and posts its last job to its lane; a build in flight
        // still holds the engine. Only then are the threads stopped, and what they posted dropped.
        _sessions.clear();
        if (_extensions)
            _extensions->stop();
        if (_daemonWorld)
            _daemonWorld->stop();
        std::ignore = _loop.runOnce(std::chrono::milliseconds { 0 });
    }
    _gate->host = nullptr;
}

SessionHost::ResolvedSpawn SessionHost::resolveSpawn(SessionSpawnRequest const& request, SessionId id) const
{
    // With a catalog every spawn resolves its shell in it — a named profile, or the default for none — so a
    // reloaded catalog reaches unnamed spawns too, and each shell carries its own profile's environment and
    // sandbox policy rather than the default's. A layout pane's own command and directory still overlay
    // that shell. A named profile's settings replace the requested ones; an unnamed spawn keeps the settings
    // a client stated, else takes the default profile's.
    auto const named = !request.profileName.empty();
    auto spawn = ResolvedSpawn { .settings = request.settings,
                                 .commandOverride = request.commandOverride,
                                 .settingsOrigin = !named && request.settings ? SettingsOrigin::Client
                                                                              : SettingsOrigin::Profile };
    if (!_profiles)
        return spawn;
    auto resolved = _profiles->resolve(request.profileName);
    if (named && resolved.match == ProfileMatch::Default)
        sessionLog()("session {}: profile '{}' is unknown here; using '{}'",
                     id.value,
                     request.profileName,
                     resolved.name);
    vtpty::Process::applyCommandOverride(resolved.shell, request.commandOverride);
    spawn.commandOverride = std::move(resolved.shell);
    spawn.sandbox = resolved.sandbox;
    if (named || !spawn.settings)
        spawn.settings = std::move(resolved.settings);
    // An unnamed spawn records no name: it follows whichever profile is the default, after a reload too.
    if (named)
        spawn.profileName = std::move(resolved.name);
    return spawn;
}

bool SessionHost::spawnsByProfile(ResolvedSpawn const& spawn) const noexcept
{
    return spawn.sandbox && _profilePtys && spawn.commandOverride;
}

std::unique_ptr<vtpty::Pty> SessionHost::makePty(ResolvedSpawn const& spawn) const
{
    // The profile's own sandbox policy travels with its shell: one inherited from the daemon's default
    // profile would run a contained profile's shell on the host.
    if (spawnsByProfile(spawn))
        return _profilePtys(_pageSize, *spawn.commandOverride, *spawn.sandbox);
    return _ptyFactory(_pageSize, spawn.commandOverride);
}

vtpty::HeldDirectorySpawn SessionHost::heldDirectorySpawn() const
{
    if (!_heldDirectorySpawn)
        return vtpty::HeldDirectorySpawn::Supported;
    // Decided as makePty() spawns an agent: resolved as its request is (no profile named, a program
    // overriding the shell), under its profile's policy where profiles spawn, else the host's.
    auto const spawn =
        resolveSpawn(SessionSpawnRequest { .commandOverride = vtpty::Process::ExecInfo {} }, SessionId {});
    return _heldDirectorySpawn(spawnsByProfile(spawn) ? *spawn.sandbox : _ptySandbox);
}

Uuid SessionHost::paneUuidFor(SessionSpawnRequest const& request)
{
    return request.presetIds ? request.presetIds->pane : _objects.mint();
}

Uuid SessionHost::tabUuidFor(SessionSpawnRequest const& request)
{
    if (request.presetIds && request.presetIds->tab)
        return *request.presetIds->tab;
    return _objects.mint();
}

Uuid SessionHost::workspaceUuid(WorkspaceId workspace) const
{
    return _objects.uuidOf(workspace).value_or(Uuid {});
}

void SessionHost::reapOrphan(SessionId session)
{
    eraseSession(session.value);
    _objects.forget(session);
}

std::expected<void, StartDirectoryError> SessionHost::settleStartDirectory(SessionSpawnRequest& request) const
{
    auto& exec = *request.commandOverride;
    // A pane made from another starts where that one is, unless the request named a directory itself.
    if (exec.workingDirectory.empty() && request.directoryFrom)
    {
        if (auto const inherited = workingDirectoryOf(*request.directoryFrom))
            exec.workingDirectory = *inherited;
    }
    auto const exists = !exec.workingDirectory.empty() && _fileSystem.isDirectory(exec.workingDirectory);
    if (request.startDirectory == StartDirectory::Required)
    {
        // Started there or not at all: no fallback to the profile's directory.
        if (exists)
            return {};
        sessionLog()("{} does not exist; the pane, which must start there, is not opened",
                     core::pathToUtf8(exec.workingDirectory));
        return std::unexpected(StartDirectoryError::Gone);
    }
    if (exec.workingDirectory.empty() || exists)
        return {};
    // A directory deleted or unmounted since, or never there, is no reason to lose the pane: it starts
    // where the profile says, running what the request asked.
    sessionLog()("{} no longer exists; the pane starts in the shell's default directory",
                 core::pathToUtf8(exec.workingDirectory));
    exec.workingDirectory.clear();
    return {};
}

namespace
{
    /// A served session's device, as its terminal owns it: forwards every operation to the ChannelPty it
    /// shares with ServedSessions, which buffers what the terminal writes. Closing it closes the device.
    class ServedDevicePty final: public vtpty::Pty
    {
      public:
        /// @param device The shared device; not null.
        explicit ServedDevicePty(std::shared_ptr<vtpty::ChannelPty> device): _device(std::move(device)) {}

        [[nodiscard]] vtpty::StartResult start() override { return _device->start(); }
        [[nodiscard]] vtpty::PtySlave& slave() noexcept override { return _device->slave(); }
        void close() override { _device->close(); }
        void waitForClosed() override { _device->waitForClosed(); }
        [[nodiscard]] bool isClosed() const noexcept override { return _device->isClosed(); }
        [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& storage,
                                                     std::optional<std::chrono::milliseconds> timeout,
                                                     size_t size) override
        {
            return _device->read(storage, timeout, size);
        }
        void wakeupReader() override { _device->wakeupReader(); }
        [[nodiscard]] int write(std::string_view data) override { return _device->write(data); }
        [[nodiscard]] int writeInput(std::string_view data, vtpty::InputKind kind) override
        {
            return _device->writeInput(data, kind);
        }
        [[nodiscard]] vtpty::PageSize pageSize() const noexcept override { return _device->pageSize(); }
        void resizeScreen(vtpty::PageSize cells,
                          std::optional<vtpty::ImageSize> pixels = std::nullopt) override
        {
            _device->resizeScreen(cells, pixels);
        }
        [[nodiscard]] vtpty::ReadOrigin lastReadOrigin() const override { return _device->lastReadOrigin(); }

      private:
        std::shared_ptr<vtpty::ChannelPty> _device;
    };

} // namespace

bool SessionHost::admitsServed(ServedSpawn const& served) const
{
    if (current() == ServedAdmission::Closed)
    {
        sessionLog()("a served tab of {} is refused while a live upgrade runs", served.by.extension);
        return false;
    }
    if (served.device == nullptr)
    {
        errorLog()("a served tab of {} names no device; no session created", served.by.extension);
        return false;
    }
    return true;
}

ServedBy const* SessionHost::servedBy(SessionId session) const noexcept
{
    auto const it = _sessions.find(session.value);
    return it != _sessions.end() ? it->second->servedBy() : nullptr;
}

void SessionHost::closeServedSessions()
{
    _servedAdmission.store(ServedAdmission::Closed, std::memory_order_release);
    // Collected first: ending a session changes the map being walked.
    auto const served = std::ranges::to<std::vector<SessionId>>(
        sessionIds() | std::views::filter([this](SessionId id) { return servedBy(id) != nullptr; }));
    for (auto const id: served)
        endSession(id, SessionEnd::Upgrade);
}

void SessionHost::admitServedSessions() noexcept
{
    _servedAdmission.store(ServedAdmission::Open, std::memory_order_release);
}

std::optional<SessionId> SessionHost::seedSession(SessionSpawnRequest const& incoming, SpawnIds const& ids)
{
    if (incoming.served && !admitsServed(*incoming.served))
        return std::nullopt;
    auto request = incoming;
    if (!request.served)
    {
        // Every shell is told where it lives, so the override is always engaged; an empty program or working
        // directory in it still means "the configured one". The ids win over anything the request's own
        // environment says.
        if (!request.commandOverride)
            request.commandOverride.emplace();
        for (auto const& [name, value]: paneEnvironment(ids.workspace, ids.tab, ids.pane))
            request.commandOverride->env.insert_or_assign(name, value);
        // Before an id is minted, as for a refused served spawn: a session never created burns none.
        if (!settleStartDirectory(request))
        {
            errorLog()("a new session's start directory is gone; no session created");
            return std::nullopt;
        }
    }
    auto const id = SessionId { _nextSessionId++ };

    auto spawn = ResolvedSpawn {};
    auto pty = std::unique_ptr<vtpty::Pty> {};
    if (request.served)
    {
        // No program, so nothing that shapes one applies: the device the extension draws through, still
        // shared with _served.
        spawn.settings = request.settings;
        spawn.settingsOrigin = request.settings ? SettingsOrigin::Client : SettingsOrigin::Profile;
        request = SessionSpawnRequest { .settings = incoming.settings,
                                        .presetIds = incoming.presetIds,
                                        .served = incoming.served };
        pty = std::make_unique<ServedDevicePty>(request.served->device);
    }
    else
    {
        spawn = resolveSpawn(request, id);
        pty = makePty(spawn);
    }
    auto& requestedSettings = spawn.settings;
    auto& profileName = spawn.profileName;
    if (!pty)
    {
        // Until this line existed, a shell that could not be spawned produced NOTHING: the
        // caller saw a null tab and the user saw a client that had simply not opened a pane.
        errorLog()("session {}: PTY factory failed; no session created", id.value);
        return std::nullopt;
    }

    // A request's settings are re-normalized rather than taken as given: they can have travelled in
    // from a client, and this is the one funnel every session passes through.
    auto settings = requestedSettings ? hostedSessionSettings(*requestedSettings) : _settings;
    // Born under the preference the latest client stated, so its very first snapshot shows the palette it
    // displays; the sessions the host builds light need no record, as it is what an absent one means.
    if (_profiles && _defaultColorPreference != HostedColorPreference)
    {
        seedColorPalette(settings, profileName, _defaultColorPreference);
        _colorPreferences.insert_or_assign(id.value, _defaultColorPreference);
    }

    // The terminal must open at the same size as its PTY: the client area, not the factory
    // settings' default — and not a size a requesting client named either, since the host projects
    // the pane tree onto the client area itself.
    settings.pageSize = _pageSize;
    // A served session draws and nothing else: what its extension writes reaches nothing past the grid, and
    // nothing of it is kept above the page.
    if (request.served)
        settings = servedSessionSettings(std::move(settings));
    if (!profileName.empty())
        sessionLog()("session {}: spawning under profile '{}'", id.value, profileName);
    else if (request.settings)
        sessionLog()("session {}: spawning with the requesting client's emulation settings ({})",
                     id.value,
                     settings.terminalId);

    auto session = makeHostedSession(id,
                                     std::move(pty),
                                     std::move(settings),
                                     std::move(profileName),
                                     spawn.settingsOrigin,
                                     request.served ? std::optional { request.served->by } : std::nullopt);

    // Before the pump starts: the seed assumes nothing else writes to the terminal.
    if (request.restoredHistory)
        seedRestoredHistory(session->terminal(), *request.restoredHistory, request.restoredDivider);
    installSession(std::move(session));
    _objects.bind(id, ids.pane);
    if (incoming.presetIds)
        _objects.setName(ObjectRef { ObjectKind::Pane, ids.pane }, incoming.presetIds->paneName);
    _pendingSessionId = id;
    if (!request.initialInput.empty())
        holdInitialInput(id, request.initialInput);
    if (!request.interruptedCommand.empty())
    {
        // The newest record is the seeded history's, every one of them finished: what the shell mints
        // next has a higher id.
        auto const after = [&] {
            auto& backing = _sessions.at(id.value)->terminal();
            auto const guard = std::lock_guard { backing };
            return backing.commandBlocks().currentId();
        }();
        _interruptions.insert_or_assign(
            id.value,
            Interruption { .commandLine = vtbackend::truncatedCommandLine(request.interruptedCommand),
                           .after = after });
    }
    sessionLog()("session {} spawned at {}x{} ({} live)",
                 id.value,
                 unbox(_pageSize.columns),
                 unbox(_pageSize.lines),
                 _sessions.size());
    return id;
}

std::unique_ptr<HostedSession> SessionHost::makeHostedSession(SessionId id,
                                                              std::unique_ptr<vtpty::Pty> device,
                                                              vtbackend::Settings settings,
                                                              std::string profileName,
                                                              SettingsOrigin origin,
                                                              std::optional<ServedBy> servedBy)
{
    // The control-mode byte tap: fires on the session's PUMP thread with a view
    // into the read buffer, so the bytes are copied before crossing to the loop.
    auto tapped = std::make_unique<TappingPty>(std::move(device), [this, id](std::string_view data) {
        postStreamEvent(id, &SessionStreamEvents::sessionOutput, std::string { data });
    });

    auto hosted = std::make_unique<HostedSession>(
        id,
        _environment,
        std::move(tapped),
        std::move(settings),
        _identity,
        _clocks,
        _fileSystem,
        /*onScreenUpdated=*/
        [this, id] {
            // Pump thread -> loop thread; the host may already be gone at
            // drain time only if the loop is too, so `this` stays valid.
            postFromPump([this, id] { onSessionScreenUpdated(id); });
        },
        /*onKittyAnimationDeadlineMoved=*/
        [this, id] {
            // Any thread, possibly under the terminal lock: only handed to the loop, which reads the
            // deadline.
            _loop.post([this, id] { armAnimationTick(id); });
        },
        /*onBell=*/
        [this, id] { postStreamEvent(id, &SessionStreamEvents::sessionBell); },
        /*onNotify=*/
        [this, id](std::string title, std::string body, std::optional<vtbackend::DisplayOccasion> occasion) {
            postStreamEvent(
                id, &SessionStreamEvents::sessionNotify, std::move(title), std::move(body), occasion);
        },
        /*onCopyToClipboard=*/
        [this, id](std::string data, vtbackend::ClipboardTargets targets) {
            postStreamEvent(id, &SessionStreamEvents::sessionCopyToClipboard, std::move(data), targets);
        },
        /*onClosed=*/
        [this, id] {
            // The pump has ended by the time this runs, so what it saw is final.
            postFromPump([this, id] { settleEnd(id); });
        },
        /*onSignal=*/
        [this, id](SessionSignal signal) {
            postFromPump([this, id, signal = std::move(signal)] {
                if (!_sessions.contains(id.value))
                    return;
                // The terminal says the directory may have moved; whether the one shown did, the host says.
                if (std::holds_alternative<WorkingDirectoryChangedSignal>(signal))
                {
                    tellDirectoryIfMoved(id);
                    return;
                }
                for (auto* observer: _streamSubscribers)
                    observer->sessionSignal(id, signal);
                // A finished command (it may have switched branch or committed) is when the workspace showing
                // this pane has its git state looked up again.
                if (std::holds_alternative<CommandBlockFinishedSignal>(signal))
                    refreshWorkspaceGitOf(id);
                if (std::holds_alternative<ProgramStatusChangedSignal>(signal))
                    noteOwnedPaneStatus(id);
            });
        },
        makeSessionExtensions(id),
        std::move(profileName),
        origin,
        _git.services(),
        _kittyMedia,
        _imageDecoder,
        std::move(servedBy));
    // Neither pumped nor restored yet, so the application's first look at its window already sees the
    // host's cell -- a handover restore keeps it, as a cell size is not part of a terminal's state.
    pushCellPixelSize(hosted->terminal());
    return hosted;
}

void SessionHost::installSession(std::unique_ptr<HostedSession> session)
{
    if (_pumping == SessionPumping::Threaded)
        session->start();
    if (session->indicatorRowIsHostDrawn())
    {
        // The row a client attaching now mirrors: the daemon renders no frame that would paint it. Nothing is
        // polled yet: what the extensions follow is known once their build lands (extensionsReplaced).
        refreshStatusLine(*session);
    }
    auto const id = session->id();
    _sessions.emplace(id.value, std::move(session));
    tellStructure(&StructureEvents::sessionCreated, id);
    // Its directory is the process's until its shell reports one.
    armForegroundPoll();
}

void SessionHost::realizeStartupLayout(vtworkspace::WorkspaceId workspace, vtworkspace::Layout const& layout)
{
    for (auto const& tabSpec: layout.tabs)
    {
        // Every pane of the tab names this tab and workspace in its environment; the tab's UUID is minted
        // with its first pane and bound when the model announces the tab.
        auto tabUuid = std::optional<Uuid> {};
        // A pane's profile (else its tab's) is resolved in the host's profile catalog; a host without
        // one has nothing to look it up in, and warns once per such pane so a user who wrote one is not
        // left guessing why it did not take effect. command/arguments/directory ARE honored: an override is
        // engaged when the pane names a program, or a directory. A directory-only pane still runs the
        // daemon's configured shell, just at a different cwd.
        //
        // The directory half deliberately DIVERGES from the local path, which routes a directory
        // through its separate `cwd` channel because engaging an empty-program override there would
        // bypass an SSH profile's SshSession. The daemon has neither that channel nor an SSH path,
        // so the override is the only way a pane's directory can reach the session at all.
        auto const seeder = [&](vtworkspace::LayoutPane const& leaf) -> bool {
            // A pane's profile wins over its tab's, as on the local path.
            auto profile = leaf.profile.or_else([&] { return tabSpec.profile; }).value_or(std::string {});
            if (!profile.empty() && !_profiles)
                sessionLog()("startup layout: ignoring profile '{}' (the host resolves none); spawning the "
                             "daemon's configured shell.",
                             profile);

            // Arguments name what @c command is run with, so without one there is nothing for them
            // to belong to. Say so rather than dropping them where nobody can see it: the local path
            // forwards them to a factory that declines an empty program just the same, so the pane
            // is malformed either way -- silence is the only part worth fixing here. An engaged but
            // EMPTY command is just as program-less as an absent one -- applyCommandOverride declines
            // to overlay program/arguments for either, so both must warn the same way.
            if ((!leaf.command || leaf.command->empty()) && !leaf.arguments.empty())
                sessionLog()("startup layout: ignoring pane arguments ({}) given without a command.",
                             leaf.arguments.size());

            auto commandOverride = std::optional<vtpty::Process::ExecInfo> {};
            if (leaf.command || leaf.directory)
            {
                commandOverride = vtpty::Process::ExecInfo {};
                if (leaf.command)
                {
                    commandOverride->program = *leaf.command;
                    commandOverride->arguments = leaf.arguments;
                }
                if (leaf.directory)
                    commandOverride->workingDirectory = *leaf.directory;
            }
            auto const pane = _objects.mint();
            if (!tabUuid)
            {
                tabUuid = _objects.mint();
                _stagedTab = StagedTab { .uuid = *tabUuid, .name = tabSpec.name.value_or(std::string {}) };
            }
            return seedSession(
                       SessionSpawnRequest { .commandOverride = std::move(commandOverride),
                                             .profileName = std::move(profile) },
                       SpawnIds { .workspace = workspaceUuid(workspace), .tab = *tabUuid, .pane = pane })
                .has_value();
        };
        std::ignore = vtworkspace::realizeLayoutTab(_model, workspace, tabSpec, seeder);
        _pendingSessionId.reset(); // consumed by the allocator; clear any leftover
        _stagedTab.reset();        // bound by tabAdded, unless the tab was never created
    }
}

namespace
{
    /// A tab of a snapshot as the layout realizer takes it, plus each of its leaves' captured data.
    struct RestoredTab
    {
        vtworkspace::LayoutTab layout;
        std::unordered_map<vtworkspace::LayoutPane const*, PaneSnapshot const*> panes {};
    };

    [[nodiscard]] vtworkspace::LayoutPane layoutPaneOf(PaneNode const& node)
    {
        auto pane = vtworkspace::LayoutPane {};
        if (node.children.empty())
        {
            pane.profile = node.pane.profile;
            return pane;
        }
        pane.orientation = node.split;
        for (auto const& child: node.children)
            pane.children.push_back(layoutPaneOf(child));
        // The realizer reads a child's share of the whole split: the first gets the ratio, the second the
        // rest.
        pane.children.front().ratio = node.ratio;
        pane.children.back().ratio = 1.0 - node.ratio;
        return pane;
    }

    /// Pairs each leaf of @p pane with the leaf of @p node it was converted from.
    void indexLeaves(vtworkspace::LayoutPane const& pane,
                     PaneNode const& node,
                     std::unordered_map<vtworkspace::LayoutPane const*, PaneSnapshot const*>& panes)
    {
        if (pane.isLeaf())
        {
            panes.emplace(&pane, &node.pane);
            return;
        }
        for (auto const index: std::views::iota(std::size_t { 0 }, pane.children.size()))
            indexLeaves(pane.children[index], node.children[index], panes);
    }

    [[nodiscard]] std::unique_ptr<RestoredTab> restoredTabOf(TabSnapshot const& tab)
    {
        // Held by pointer: the leaf index names addresses inside the layout, which must not move.
        auto restored = std::make_unique<RestoredTab>();
        restored->layout.color = tab.color;
        restored->layout.root = layoutPaneOf(tab.root);
        indexLeaves(restored->layout.root, tab.root, restored->panes);
        return restored;
    }

    /// @return The @p index-th leaf of @p pane, depth first, first child first; null past the last.
    [[nodiscard]] vtworkspace::Pane const* leafAt(vtworkspace::Pane const& pane, std::uint32_t& index)
    {
        if (pane.isLeaf())
            return index-- == 0 ? &pane : nullptr;
        if (auto const* const found = leafAt(*pane.first(), index))
            return found;
        return leafAt(*pane.second(), index);
    }

    /// @return The name @p identity carries; empty for none.
    [[nodiscard]] std::string nameOf(std::optional<ObjectIdentityRecord> const& identity)
    {
        return identity ? identity->name.value_or(std::string {}) : std::string {};
    }
} // namespace

Uuid SessionHost::restoredUuid(ObjectKind kind, std::optional<ObjectIdentityRecord> const& identity)
{
    if (identity)
        if (auto const uuid = Uuid { .bytes = identity->uuid };
            uuid != Uuid {} && !_objects.find(ObjectRef { .kind = kind, .uuid = uuid }))
            return uuid;
    return _objects.mint();
}

SessionHost::RealizedRestore SessionHost::realizeRestoredWorkspace(WorkspaceRestore const& restore)
{
    auto realized = RealizedRestore {};
    for (auto const& workspace: restore.snapshot.workspaces)
    {
        // The first workspace that brings anything back is the host's own, which never stays empty while a
        // later one fills.
        auto const id = realized.panes == 0 ? _workspace : _model.createWorkspace()->id();
        // The host's own workspace takes the identity and the colour of each one that tries to fill it, the
        // last such one keeping them.
        auto const uuid = restoredUuid(ObjectKind::Workspace, workspace.identity);
        _objects.bind(id, uuid);
        _objects.setName(ObjectRef { .kind = ObjectKind::Workspace, .uuid = uuid },
                         nameOf(workspace.identity));
        if (workspace.color)
            _model.setWorkspaceColor(id, *workspace.color);
        else
            _model.resetWorkspaceColor(id);
        auto const inWorkspace = realizeRestoredWorkspace(id, workspace, restore);
        // A workspace none of whose panes came back is not left behind empty.
        if (inWorkspace.panes == 0 && id != _workspace)
        {
            _objects.forget(id);
            _model.removeWorkspace(id);
        }
        realized.panes += inWorkspace.panes;
        if (inWorkspace.tabs > 0)
        {
            realized.workspaces.push_back(
                RestoredWorkspace { .workspace = id.value, .tabs = inWorkspace.tabs });
        }
    }
    sessionLog()("restore: {} pane(s) of a snapshot of {} workspace(s) came back",
                 realized.panes,
                 restore.snapshot.workspaces.size());
    return realized;
}

SessionHost::RealizedWorkspace SessionHost::realizeRestoredWorkspace(WorkspaceId workspace,
                                                                     WorkspaceLayoutSnapshot const& snapshot,
                                                                     WorkspaceRestore const& restore)
{
    auto realized = RealizedWorkspace {};
    auto tabs = std::vector<Tab*> {};
    for (auto const& tabSnapshot: snapshot.tabs)
    {
        auto const panesBefore = realized.panes;
        auto const restored = restoredTabOf(tabSnapshot);
        // As for a startup layout: the tab's UUID is staged with its first pane and bound when the model
        // announces the tab. A restored object keeps the UUID and name it was captured with.
        auto tabUuid = std::optional<Uuid> {};
        auto const seeder = [&](vtworkspace::LayoutPane const& leaf) -> bool {
            auto const& pane = *restored->panes.at(&leaf);
            auto request = SessionSpawnRequest { .profileName = pane.profile.value_or(std::string {}) };
            // The host checks it still exists when the pane is seeded.
            if (pane.workingDirectory)
                startIn(request, *pane.workingDirectory);
            // Every restored pane gets the divider, one without history on its first row.
            request.restoredHistory =
                std::make_shared<proto::Delta const>(pane.history.value_or(proto::Delta {}));
            request.restoredDivider = restore.divider;
            // What the restart stopped, unless the daemon types it again itself: then there is nothing to
            // tell.
            if (auto rerun = rerunInputFor(pane, restore.rerunPrograms))
                request.initialInput = std::move(*rerun);
            else if (pane.runningCommandLine)
                request.interruptedCommand = *pane.runningCommandLine;
            auto const paneUuid = restoredUuid(ObjectKind::Pane, pane.identity);
            request.presetIds = PresetObjectIds { .pane = paneUuid, .paneName = nameOf(pane.identity) };
            if (!tabUuid)
            {
                tabUuid = restoredUuid(ObjectKind::Tab, tabSnapshot.identity);
                _stagedTab = StagedTab { .uuid = *tabUuid,
                                         // compat(0.9.0): an older image's tab carries its name as a title.
                                         .name = std::string { vtworkspace::restoredTabName(
                                             nameOf(tabSnapshot.identity), tabSnapshot.title) } };
            }
            auto const seeded =
                seedSession(
                    request,
                    SpawnIds { .workspace = workspaceUuid(workspace), .tab = *tabUuid, .pane = paneUuid })
                    .has_value();
            realized.panes += seeded ? 1 : 0;
            return seeded;
        };
        auto* const tab = vtworkspace::realizeLayoutTab(_model, workspace, restored->layout, seeder);
        _pendingSessionId.reset(); // consumed by the allocator; clear any leftover
        _stagedTab.reset();        // bound by tabAdded, unless the tab was never created
        if (tab == nullptr)
            continue;
        tabs.push_back(tab);
        realized.tabs += realized.panes > panesBefore ? 1 : 0;
        auto leaf = tabSnapshot.activeLeaf;
        if (auto const* const active = leafAt(*tab->rootPane(), leaf))
            _model.setActivePane(tab->id(), active->id());
        if (tabSnapshot.zoom == TabZoom::Zoomed && tab->paneCount() > 1)
            _model.toggleActivePaneZoom(tab->id());
    }
    if (snapshot.activeTab < tabs.size())
        _model.activateTab(workspace, tabs[snapshot.activeTab]->id());
    return realized;
}

std::optional<RestoredCounts> SessionHost::takeRestoreAnnouncement(
    std::function<bool(uint64_t)> const& follows)
{
    auto const restored = std::exchange(_restoreAnnouncement, {});
    auto counts = RestoredCounts {};
    for (auto const& entry:
         restored | std::views::filter([&](auto const& w) { return follows(w.workspace); }))
    {
        ++counts.workspaces;
        counts.tabs += entry.tabs;
    }
    return counts.workspaces > 0 ? std::optional { counts } : std::nullopt;
}

std::vector<SessionId> SessionHost::takeUnrestoredScreens(std::function<bool(SessionId)> const& follows)
{
    auto taken = std::vector<SessionId> {};
    std::erase_if(_unrestoredScreens, [&](SessionId session) {
        if (!_sessions.contains(session.value))
            return true; // Ended before any client was told: nobody is left to tell.
        if (!follows(session))
            return false;
        taken.push_back(session);
        return true;
    });
    return taken;
}

void SessionHost::announceDegradation(std::string notice)
{
    errorLog()("{}", notice);
    _degradations.push_back(std::move(notice));
}

void SessionHost::holdInitialInput(SessionId session, std::string input)
{
    auto pending = std::make_unique<PendingInitialInput>(this, session, std::move(input));
    pending->fallback.emplace(
        _loop, _loop.clock().now() + InitialInputFallback, &initialInputFallbackExpired, pending.get());
    _initialInputs.insert_or_assign(session.value, std::move(pending));
}

void SessionHost::onSessionScreenUpdated(SessionId session)
{
    auto const hosted = _sessions.find(session.value);
    if (hosted == _sessions.end())
        return;
    // What the output changed of the indicator's other items, as a frame would repaint it: for a
    // client to be sent, so not while none is attached, and once per loop turn however many
    // batches arrived meanwhile.
    if (hasScreenMirrors() && hosted->second->indicatorRowIsHostDrawn())
        hosted->second->requestStatusLineRepaint();
    typeInitialInputAtPrompt(session);
    clearInterruptionOnNextCommand(session);
    for (auto* observer: _streamSubscribers)
        observer->sessionScreenUpdated(session);
}

void SessionHost::typeInitialInputAtPrompt(SessionId session)
{
    auto const held = _initialInputs.find(session.value);
    if (held == _initialInputs.end())
        return;
    auto* const backing = terminal(session);
    if (backing == nullptr)
        return;
    auto const prompting = [&] {
        auto const guard = std::lock_guard { *backing };
        return backing->commandBlocks().current() != nullptr;
    }();
    if (prompting)
        typeInitialInput(session);
}

std::string SessionHost::interruptedCommandOf(SessionId session) const
{
    auto const it = _interruptions.find(session.value);
    return it != _interruptions.end() ? it->second.commandLine : std::string {};
}

std::optional<CommandInterruption> SessionHost::interruptionOf(SessionId session) const
{
    if (auto const it = _interruptions.find(session.value); it != _interruptions.end())
        return it->second;
    return std::nullopt;
}

void SessionHost::clearInterruptionOnNextCommand(SessionId session)
{
    auto const held = _interruptions.find(session.value);
    if (held == _interruptions.end())
        return;
    auto* const backing = terminal(session);
    if (backing == nullptr)
        return;
    auto const started = [&] {
        auto const guard = std::lock_guard { *backing };
        return std::ranges::any_of(backing->commandBlocks().records(), [&](auto const& record) {
            return record.id > held->second.after && record.state != vtbackend::CommandBlockState::Prompting;
        });
    }();
    if (started)
    {
        _interruptions.erase(held);
        tellStructure(&StructureEvents::interruptionChanged, session);
    }
}

void SessionHost::typeInitialInput(SessionId session)
{
    auto const held = _initialInputs.find(session.value);
    if (held == _initialInputs.end())
        return;
    // Out of the map first: erasing it destroys the fallback, which may be what is running this.
    auto const pending = std::move(held->second);
    _initialInputs.erase(held);
    if (auto const hosted = _sessions.find(session.value); hosted != _sessions.end())
    {
        sessionLog()("session {}: re-running its restored program", session.value);
        hosted->second->writeInput(pending->input);
    }
}

void SessionHost::initialInputFallbackExpired(void* pending)
{
    auto const& held = *static_cast<PendingInitialInput const*>(pending);
    held.host->typeInitialInput(held.session);
}

Tab* SessionHost::createTab(SessionSpawnRequest const& request, std::optional<SessionId> beside)
{
    // The workspace the request names, resolved through the session hosting it — exactly as
    // splitActivePane's caller resolves one. Falling back to `_workspace` unconditionally is what put
    // every client's "new tab" into the daemon's FIRST workspace, however many it hosts.
    auto const workspace = [&] {
        if (!beside)
            return _workspace;
        auto const [owner, tab, leaf] = _model.findSessionLeaf(*beside);
        return owner != nullptr ? owner->id() : _workspace;
    }();
    return createTabIn(workspace, request);
}

Tab* SessionHost::createTabIn(vtworkspace::WorkspaceId workspace, SessionSpawnRequest const& request)
{
    auto const pane = paneUuidFor(request);
    auto const tabUuid = tabUuidFor(request);
    auto const seeded = seedSession(
        request, SpawnIds { .workspace = workspaceUuid(workspace), .tab = tabUuid, .pane = pane });
    if (!seeded)
        return nullptr;

    _stagedTab = StagedTab { .uuid = tabUuid,
                             .name = request.presetIds ? request.presetIds->tabName : std::string {} };
    auto* tab = _model.createTab(workspace, request.activation);
    _stagedTab.reset();
    _pendingSessionId.reset(); // consumed by the allocator; clear any leftover
    if (tab == nullptr)
    {
        // The model refused: destroy the orphaned backing session.
        errorLog()("model refused createTab; reaping orphaned session {}", seeded->value);
        reapOrphan(*seeded);
        return nullptr;
    }
    return tab;
}

std::string SessionHost::defaultWorkspaceName(SessionSpawnRequest const& request, SessionId seeded) const
{
    // The directory the shell was started in, as settleStartDirectory settled it: a stated or inherited one
    // that is no directory here (a foreign path from another machine's hello) was dropped, and names nothing.
    auto start = std::optional<std::filesystem::path> {};
    auto const consider = [&](std::optional<std::filesystem::path> candidate) {
        if (!start && candidate && !candidate->empty() && _fileSystem.isDirectory(*candidate))
            start = std::move(candidate);
    };
    if (request.commandOverride)
        consider(request.commandOverride->workingDirectory);
    if (request.directoryFrom)
        consider(workingDirectoryOf(*request.directoryFrom));
    // Else where the profile starts a shell, which is settled and so cannot race the child's chdir the way
    // the child's own directory can; that one is the last resort, for a host with no profiles.
    if (!start && _profiles)
        consider(_profiles->resolve(request.profileName).shell.workingDirectory);
    if (!start && !_profiles)
        consider(workingDirectoryOf(seeded));
    if (!start)
        return {};
    // Runs on the calling thread: the walk up to the repository root is a few stats, once per creation, which
    // is acceptable where the creation itself spawns a process.
    // Where the host looks up `{Git}`, or this machine's files when it was given none.
    if (auto const services = _git.services())
        return vtbackend::defaultWorkspaceName(services->fileSystem, *start);
    return vtbackend::defaultWorkspaceName(vtbackend::NativeGitFileSystem { _fileSystem }, *start);
}

vtworkspace::Workspace* SessionHost::createWorkspace(SessionSpawnRequest const& request)
{
    auto const pane = paneUuidFor(request);
    auto const tabUuid = tabUuidFor(request);
    auto const newWorkspace =
        request.presetIds && request.presetIds->workspace ? *request.presetIds->workspace : _objects.mint();
    auto const seeded =
        seedSession(request, SpawnIds { .workspace = newWorkspace, .tab = tabUuid, .pane = pane });
    if (!seeded)
        return nullptr;

    auto* workspace = &createEmptyWorkspace(newWorkspace);
    // A restored or handed-over workspace keeps the name it had; any other is named once, after where its
    // first shell starts, and stays so after a cd.
    if (request.presetIds)
        _objects.setName(ObjectRef { ObjectKind::Workspace, newWorkspace }, request.presetIds->workspaceName);
    else if (auto name = defaultWorkspaceName(request, *seeded); !name.empty())
        _objects.setName(ObjectRef { ObjectKind::Workspace, newWorkspace }, std::move(name));
    _stagedTab = StagedTab { .uuid = tabUuid,
                             .name = request.presetIds ? request.presetIds->tabName : std::string {} };
    auto* tab = _model.createTab(workspace->id());
    _stagedTab.reset();
    _pendingSessionId.reset(); // consumed by the allocator; clear any leftover
    if (tab == nullptr)
    {
        // The model refused the tab: drop the orphaned session and the empty workspace.
        errorLog()("model refused the first tab of workspace {}; reaping orphaned session {}",
                   workspace->id().value,
                   seeded->value);
        reapOrphan(*seeded);
        discardWorkspace(workspace->id());
        return nullptr;
    }
    return workspace;
}

vtworkspace::Workspace& SessionHost::createEmptyWorkspace()
{
    return createEmptyWorkspace(_objects.mint());
}

vtworkspace::Workspace& SessionHost::createEmptyWorkspace(vtcontrol::Uuid name)
{
    auto* workspace = _model.createWorkspace();
    _objects.bind(workspace->id(), name);
    return *workspace;
}

void SessionHost::discardWorkspace(WorkspaceId workspace)
{
    auto const* found = _model.workspace(workspace);
    if (found == nullptr || found->tabCount() != 0 || _model.workspaceCount() == 1)
        return;
    _objects.forget(workspace);
    if (_workspaceGit)
        _workspaceGit->forget(workspace);
    _leftAt.erase(workspace.value);
    _model.removeWorkspace(workspace);
    // The host's own workspace is what a creation naming no workspace lands in: another takes its place. One
    // is always left, as the only one is never removed.
    if (workspace == _workspace)
        _workspace = _model.workspaceAt(0)->id();
}

void SessionHost::discardEmptyWorkspaces()
{
    // Collected first: removing one changes the order being walked. The host's own goes last, so it is the
    // one kept when none holds a tab.
    auto empty = std::ranges::to<std::vector>(
        std::views::iota(0, _model.workspaceCount())
        | std::views::transform([this](int index) { return _model.workspaceAt(index); })
        | std::views::filter([](vtworkspace::Workspace const* workspace) {
              return workspace != nullptr && workspace->tabCount() == 0;
          })
        | std::views::transform(&vtworkspace::Workspace::id));
    std::ranges::stable_partition(empty, [this](WorkspaceId id) { return id != _workspace; });
    for (auto const id: empty)
        discardWorkspace(id);
}

void SessionHost::settleSwitch(uint32_t request, proto::SwitchReply reply)
{
    auto const found = _pendingSwitches.find(request);
    if (found == _pendingSwitches.end())
        return;
    // Out of the map first: erasing it destroys the timeout, which may be what is running this.
    auto const pending = std::move(found->second);
    _pendingSwitches.erase(found);
    reply.request = request;
    pending->done(reply);
}

void SessionHost::completeSwitch(ConnectionId const& client, proto::SwitchReply const& reply)
{
    // Only the client that was asked can answer.
    if (auto const found = _pendingSwitches.find(reply.request);
        found != _pendingSwitches.end() && found->second->client == client)
        settleSwitch(reply.request, reply);
}

void SessionHost::noteClientAttached(SessionStreamEvents* client)
{
    if (std::ranges::contains(_attachedClients, client))
        return;
    _attachedClients.push_back(client);
    _selectionSeen.insert_or_assign(client, client->selectedWorkspace());
    publishSelection(*client);
    settleRaiseRole();
    // A window that follows shows the sidebar: bring it up to date now. The poll is armed by the refresh,
    // once a workspace's directory is known, follower or not.
    if (client->followsDaemon())
        refreshAllWorkspaceGit();
}

void SessionHost::noteClientDetached(SessionStreamEvents const* client, DetachKind kind)
{
    auto const counted = std::erase(_attachedClients, client) != 0;
    if (!counted)
        return;
    _focusSerials.erase(client);
    _selectionSeen.erase(client);
    _connectionWorkspaces.forget(client->connectionId());
    noteLeft(client->selectedWorkspace());
    // A window that said it closes leaves its workspace free at once, a hold from an earlier drop of the same
    // window included; a lost connection is a reconnect.
    if (auto const shown = client->selectedWorkspace(); shown != 0)
    {
        switch (kind)
        {
            case DetachKind::Closed: _reconnectHolds.erase(shown); break;
            case DetachKind::Dropped: {
                auto const now = _clocks.steady.now();
                std::erase_if(_reconnectHolds, [now](auto const& hold) { return hold.second <= now; });
                _reconnectHolds.insert_or_assign(shown, now + _reconnectGrace);
                break;
            }
        }
    }
    settleRaiseRole();
    // A switch asked of a window that is gone will never be answered.
    auto const gone = client->connectionId();
    auto abandoned = std::vector<uint32_t> {};
    for (auto const& [request, pending]: _pendingSwitches)
        if (pending->client == gone)
            abandoned.push_back(request);
    for (auto const request: abandoned)
        settleSwitch(
            request,
            proto::SwitchReply { .outcome = proto::SwitchOutcome::Failed, .detail = "the window went away" });
}

void SessionHost::noteSelected(SessionStreamEvents const& client)
{
    if (!std::ranges::contains(_attachedClients, &client))
        return;
    auto& seen = _selectionSeen[&client];
    if (auto const selected = client.selectedWorkspace(); selected != seen)
    {
        noteLeft(seen);
        seen = selected;
    }
    publishSelection(client);
    settleRaiseRole();
}

void SessionHost::publishSelection(SessionStreamEvents const& client)
{
    auto const selected = client.selectedWorkspace();
    _connectionWorkspaces.publish(client.connectionId(),
                                  selected != 0 ? std::optional { WorkspaceId { selected } } : std::nullopt,
                                  client.linkOpening());
}

void SessionHost::noteLeft(uint64_t workspace)
{
    if (workspace != 0)
        _leftAt.insert_or_assign(workspace, ++_leftClock);
}

uint64_t SessionHost::leftAt(uint64_t workspace) const noexcept
{
    auto const found = _leftAt.find(workspace);
    return found != _leftAt.end() ? found->second : 0;
}

void SessionHost::noteFocus(SessionStreamEvents const& client, proto::WindowFocus focus)
{
    if (!std::ranges::contains(_attachedClients, &client))
        return;
    if (focus == proto::WindowFocus::Focused)
    {
        _focusSerials[&client] = ++_focusCounter;
        _connectionWorkspaces.noteFocused(client.connectionId());
    }
    settleRaiseRole();
}

std::optional<ConnectionId> SessionHost::clipboardTargetOf(vtworkspace::SessionId session) const
{
    auto const [workspace, tab, leaf] = _model.findSessionLeaf(session);
    if (workspace == nullptr)
        return std::nullopt;
    auto const views = connectionViews();
    return clipboardTarget(views, workspace->id().value);
}

std::optional<ConnectionId> SessionHost::raiseHolderNow() const
{
    auto const views = connectionViews();
    return raiseHolder(views);
}

void SessionHost::settleRaiseRole()
{
    auto const holder = raiseHolderNow();
    if (holder == _raiseHolder)
        return;
    auto const previous = std::exchange(_raiseHolder, holder);
    auto const tell = [this](std::optional<ConnectionId> const& connection, proto::RaiseRole role) {
        if (!connection)
            return;
        if (auto const found = std::ranges::find_if(
                _attachedClients,
                [&](SessionStreamEvents const* client) { return client->connectionId() == *connection; });
            found != _attachedClients.end())
            (*found)->raiseRoleChanged(role);
    };
    tell(previous, proto::RaiseRole::Quiet);
    tell(holder, proto::RaiseRole::Raise);
}

WorkspaceVisibility SessionHost::visibility(uint64_t workspace) const
{
    return std::ranges::any_of(_attachedClients,
                               [workspace](SessionStreamEvents const* client) {
                                   return client->selectedWorkspace() == workspace;
                               })
               ? WorkspaceVisibility::Shown
               : WorkspaceVisibility::Hidden;
}

std::unordered_set<uint64_t> SessionHost::shownForAttach() const
{
    auto shown = std::unordered_set<uint64_t> {};
    for (auto const* client: _attachedClients)
        if (auto const selected = client->selectedWorkspace(); selected != 0)
            shown.insert(selected);
    auto const now = _clocks.steady.now();
    for (auto const& [workspace, until]: _reconnectHolds)
        if (now < until)
            shown.insert(workspace);
    return shown;
}

std::vector<ConnectionView> SessionHost::connectionViews() const
{
    // A client that is never told its role, nor asked to switch, must not hold either.
    return std::ranges::to<std::vector>(
        _attachedClients
        | std::views::filter([](SessionStreamEvents const* client) { return client->followsDaemon(); })
        | std::views::transform([this](SessionStreamEvents const* client) {
              auto const stamped = _focusSerials.find(client);
              return ConnectionView { .connection = client->connectionId(),
                                      .selected = client->selectedWorkspace(),
                                      .focusSerial = stamped != _focusSerials.end() ? stamped->second : 0 };
          }));
}

std::optional<std::string> SessionHost::servedRestructuring(SessionId source,
                                                            std::optional<TabId> targetTab) const
{
    // Every change takes the source out of its tab or into another: a served pane neither splits nor leaves
    // its tab.
    if (auto const* served = servedBy(source))
        return served->extension;
    auto const* const tab = targetTab ? _model.findTab(*targetTab) : nullptr;
    if (tab == nullptr)
        return std::nullopt;
    // Nothing enters a served tab either.
    for (auto const session: tab->leafSessions())
        if (auto const* served = servedBy(session))
            return served->extension;
    return std::nullopt;
}

std::expected<void, TabMergeError> SessionHost::mergeTabIntoSplit(proto::MergeTabIntoSplit const& request)
{
    auto const source = SessionId { request.tabSessions.empty() ? 0 : request.tabSessions.front() };
    auto const target = std::get<1>(_model.findSessionLeaf(SessionId { request.targetSession }));
    if (auto const served =
            servedRestructuring(source, target != nullptr ? std::optional { target->id() } : std::nullopt))
    {
        errorLog()("refusing to merge a tab into a split: extension '{}' serves the tab", *served);
        return std::unexpected { TabMergeError::Served };
    }
    return applyTabMerge(_model, request);
}

std::expected<vtworkspace::MoveResult, NodeMoveFailure> SessionHost::moveNode(
    vtworkspace::MoveSource const& source,
    vtworkspace::MoveTarget const& target,
    MoveWorkspaceHooks const& hooks)
{
    // A pane, or one pane of a tab: a served tab has but the one.
    auto const* const tabSource = std::get_if<vtworkspace::TabSource>(&source);
    auto const* const sourceTab = tabSource != nullptr ? _model.findTab(tabSource->tab) : nullptr;
    auto sourceSession = SessionId {};
    if (tabSource == nullptr)
        sourceSession = std::get<vtworkspace::PaneSource>(source).session;
    else if (sourceTab != nullptr)
        sourceSession = sourceTab->activePane()->session();
    // The tab the source enters; none for a tab well or a new workspace, where a whole tab stays whole.
    auto const tabOf = [this](SessionId pane) -> std::optional<TabId> {
        auto const* const tab = std::get<1>(_model.findSessionLeaf(pane));
        return tab != nullptr ? std::optional { tab->id() } : std::nullopt;
    };
    auto const targetTab = std::visit(
        [&]<typename Target>(Target const& where) -> std::optional<TabId> {
            if constexpr (std::is_same_v<Target, vtworkspace::EdgeTarget>
                          || std::is_same_v<Target, vtworkspace::SwapTarget>)
                return tabOf(where.pane);
            else if constexpr (std::is_same_v<Target, vtworkspace::TabTarget>)
                return where.tab;
            else
                return std::nullopt;
        },
        target);
    if (tabSource != nullptr && !targetTab)
        return applyMove(_model, source, target, hooks); // a whole tab to a tab well: it stays whole
    // A served tab's one pane, to a tab well or a new workspace, is its whole tab: moved as the tab, so the
    // served tabs follow it to the workspace it lands in (tabMovedToWorkspace).
    if (!targetTab && servedBy(sourceSession) != nullptr)
    {
        auto const [workspace, tab, leaf] = _model.findSessionLeaf(sourceSession);
        if (workspace != nullptr && tab != nullptr && tab->paneCount() == 1)
            return applyMove(_model,
                             vtworkspace::TabSource { .workspace = workspace->id(), .tab = tab->id() },
                             target,
                             hooks);
    }
    if (auto served = servedRestructuring(sourceSession, targetTab))
    {
        errorLog()("refusing to move a pane: extension '{}' serves its tab or the target's", *served);
        return std::unexpected { NodeMoveFailure {
            .error = NodeMoveError::Served, .model = std::nullopt, .extension = std::move(*served) } };
    }
    return applyMove(_model, source, target, hooks);
}

std::expected<SessionId, SplitError> SessionHost::splitActivePane(TabId tab,
                                                                  SplitState orientation,
                                                                  double ratio,
                                                                  SessionSpawnRequest const& request)
{
    auto const* const splitting = _model.findTab(tab);
    if (splitting == nullptr)
        return std::unexpected(SplitError::UnknownTab);
    if (auto const served = servedRestructuring(splitting->activePane()->session(), std::nullopt))
    {
        errorLog()("refusing to split a pane: extension '{}' serves it", *served);
        return std::unexpected(SplitError::Served);
    }
    auto const pane = paneUuidFor(request);
    auto const seeded = seedSession(request,
                                    SpawnIds { .workspace = workspaceUuid(_model.workspaceOfTab(tab)),
                                               .tab = _objects.uuidOf(tab).value_or(Uuid {}),
                                               .pane = pane });
    if (!seeded)
        return std::unexpected(SplitError::SpawnFailed);

    // The model splits any tab it has, a zoomed one too (it unzooms): the tab was found above.
    _model.splitActivePane(tab, orientation, ratio);
    _pendingSessionId.reset();
    return *seeded;
}

namespace
{
    /// @return The grid a leaf's cell-space rect @p rect holds.
    [[nodiscard]] vtpty::PageSize cellSize(vtworkspace::PaneCellRect const& rect)
    {
        return vtpty::PageSize { .lines = vtpty::LineCount(rect.height),
                                 .columns = vtpty::ColumnCount(rect.width) };
    }
} // namespace

SizeChange SessionHost::resolveAuthoritativeArea()
{
    auto const resolved = resolveClientArea(_sizePolicy, _clientAreas | std::views::values);
    // No client has reported one: keep what we had. The sessions still exist and must stay some
    // size, and the last attached client's area is a better guess than the settings' default.
    if (!resolved || *resolved == _pageSize)
        return SizeChange::Unchanged;
    sessionLog()("client area now {}x{} ({} of {} client(s)); reprojecting every pane",
                 unbox(resolved->columns),
                 unbox(resolved->lines),
                 nameOf(_sizePolicy),
                 _clientAreas.size());
    _pageSize = *resolved;
    _served.publishPageSize(_pageSize);
    return SizeChange::Applied;
}

template <typename Resize>
SizeChange SessionHost::resizingWithCellPixelSize(Resize&& resize)
{
    // Decided before the panes are resized, so that resizeLocked() moves each one's grid and cell at once;
    // applied after to the terminals whose grid stayed.
    auto const cell = adoptResolvedCellPixelSize();
    auto const change = std::forward<Resize>(resize)();
    settleCellPixelSize(cell);
    return change;
}

SizeChange SessionHost::applyClientSize(SessionStreamEvents* client,
                                        vtpty::PageSize size,
                                        std::optional<vtpty::ImageSize> cell)
{
    // The cell first, as it rides on the area: the settle below applies it together with the grid.
    recordCellPixelSize(client, cell);
    // A client whose area moved lays its panes out anew, and re-sends every pane's size right after this
    // report: what it refined under the old area describes a layout it no longer renders.
    auto const previous = _clientAreas.find(client);
    auto const areaMoved = previous == _clientAreas.end() || previous->second.size != size;
    auto const before = snapshotPicks(areaMoved ? client : nullptr);
    _clientAreas.insert_or_assign(client, ClientArea { .size = size, .sequence = _nextAreaSequence++ });
    // Re-project only when the resolved area moved (or whether anyone displays it), as unsubscribeStream
    // does. An unchanged area leaves every pane where it is, but for those whose pick the new area moved:
    // the reporting client needs no re-projection to be heard, since a new area makes it re-send all its
    // pane sizes, and an unchanged one changes nothing it laid out.
    //
    // Whether mirrors must resync is still not answered by the area alone: a changed area can leave a
    // given pane on the size it already had. So let the panes report, and resync only when a grid
    // genuinely moved: a resync is a full-grid snapshot, and answering a no-op with one per pane is
    // how a healthy client used to lose its connection.
    auto const resolved = resolveAuthoritativeArea();
    return resizingWithCellPixelSize([&] {
        // When the resolved area moved, every pane is re-projected, and the client's sizes for its old layout
        // must not come back with it: forgotten first. When it did not, they are forgotten only once the
        // panes are settled, and not settled again: settling without them would move a pane the client sized
        // to another client's pick (or the projection), and the client's re-sent size, in the same batch as
        // this report, would move it straight back -- two resizes for none.
        if (areaMoved && resolved == SizeChange::Applied)
            forgetClientRefinements(client);
        auto const change = settlePicks(resolved, before);
        if (areaMoved)
            forgetClientRefinements(client);
        return change;
    });
}

std::optional<vtpty::PageSize> SessionHost::refinedSize(PaneRefinements const& refinements) const
{
    // Only a client that displays the resolved area measured its panes in it.
    auto const eligible = [this](auto const& entry) {
        return displaysResolvedArea(entry.first);
    };
    if (auto const picked = resolveClientArea(
            ClientSizePolicy::Latest, refinements | std::views::filter(eligible) | std::views::values))
        return picked;
    // An area nobody displays (a per-axis `smallest` or `largest` of differently shaped clients) leaves no
    // client eligible. Refusing every refinement would pin each pane to the ratio estimate, so the latest
    // word of any client counts, as it did before eligibility.
    if (anyClientDisplaysPageSize())
        return std::nullopt;
    return resolveClientArea(ClientSizePolicy::Latest, refinements | std::views::values);
}

bool SessionHost::displaysResolvedArea(SessionStreamEvents* client) const
{
    auto const area = _clientAreas.find(client);
    return area != _clientAreas.end() && area->second.size == _pageSize;
}

bool SessionHost::anyClientDisplaysPageSize() const
{
    return std::ranges::any_of(_clientAreas | std::views::values,
                               [this](ClientArea const& area) { return area.size == _pageSize; });
}

std::optional<vtpty::PageSize> SessionHost::pickOf(SessionId session) const
{
    auto const refinements = _paneRefinements.find(session.value);
    if (refinements == _paneRefinements.end())
        return std::nullopt;
    return refinedSize(refinements->second);
}

std::optional<vtpty::PageSize> SessionHost::projectedSize(SessionId session) const
{
    auto const found = _model.findSessionLeaf(session);
    auto const* tab = std::get<vtworkspace::Tab*>(found);
    auto const* leaf = std::get<vtworkspace::Pane*>(found);
    if (tab == nullptr || leaf == nullptr)
        return std::nullopt;
    if (tab->layoutRoot() != tab->rootPane() && tab->layoutRoot() == leaf)
        return _pageSize; // zoomed: the whole area (@see reprojectTab)
    for (auto const& rect: vtworkspace::layoutInCells(*tab->rootPane(), _pageSize))
        if (rect.pane == leaf->id())
            return cellSize(rect);
    return std::nullopt;
}

SizeChange SessionHost::resizeToPick(SessionId session,
                                     vtbackend::Terminal& backing,
                                     std::optional<vtpty::PageSize> fallback)
{
    auto const target =
        pickOf(session).or_else([&] { return projectedSize(session); }).or_else([&] { return fallback; });
    if (!target)
        return SizeChange::Unchanged;
    return resizeLocked(session, backing, *target);
}

SessionHost::PickSnapshot SessionHost::snapshotPicks(SessionStreamEvents* forgotten) const
{
    auto snapshot = PickSnapshot { .isAreaDisplayed = anyClientDisplaysPageSize(), .picks = {} };
    // The count spares the walk over every pane for a client that refined none: every ResizeRequest of a
    // client that never sends ResizePane (tmux control mode), and most of the rest.
    if (forgotten == nullptr || !_refinementCounts.contains(forgotten))
        return snapshot;
    for (auto const& [session, refinements]: _paneRefinements)
        if (refinements.contains(forgotten))
            snapshot.picks.emplace_back(SessionId { session }, refinedSize(refinements));
    return snapshot;
}

SizeChange SessionHost::settlePicks(SizeChange area, PickSnapshot const& before)
{
    // Precondition (see the declaration): `_pageSize` and the refinements are final, so the picks read here
    // are the ones the panes must end on.
    if (area == SizeChange::Applied || anyClientDisplaysPageSize() != before.isAreaDisplayed)
        return reprojectLayouts();
    // Otherwise only the panes the change took a refinement from can have a new pick; each moves alone,
    // and only when its pick did.
    auto moved = false;
    for (auto const& [session, pick]: before.picks)
    {
        if (pickOf(session) == pick)
            continue;
        if (auto* backing = terminal(session))
            moved |= resizeToPick(session, *backing, std::nullopt) == SizeChange::Applied;
    }
    return moved ? SizeChange::Applied : SizeChange::Unchanged;
}

void SessionHost::recordRefinement(SessionStreamEvents* client, SessionId session, vtpty::PageSize size)
{
    auto const [_, inserted] = _paneRefinements[session.value].insert_or_assign(
        client, ClientArea { .size = size, .sequence = _nextAreaSequence++ });
    if (inserted)
        ++_refinementCounts[client];
}

void SessionHost::forgetPaneRefinements(uint64_t session)
{
    auto const found = _paneRefinements.find(session);
    if (found == _paneRefinements.end())
        return;
    for (auto* client: found->second | std::views::keys)
        if (auto const count = _refinementCounts.find(client); --count->second == 0)
            _refinementCounts.erase(count);
    _paneRefinements.erase(found);
}

void SessionHost::forgetClientRefinements(SessionStreamEvents* client)
{
    if (_refinementCounts.erase(client) == 0)
        return;
    std::erase_if(_paneRefinements, [client](auto& entry) {
        entry.second.erase(client);
        return entry.second.empty();
    });
}

SizeChange SessionHost::applyPaneSize(SessionStreamEvents* client,
                                      vtworkspace::SessionId session,
                                      vtpty::PageSize size,
                                      std::optional<vtpty::ImageSize> cell)
{
    Require(client != nullptr);
    // Recorded even for an unknown session: the cell is the client's, not the pane's.
    recordCellPixelSize(client, cell);
    auto* backing = terminal(session);
    if (backing == nullptr)
    {
        // Ids are minted in order from 1 and never reused, so a nonzero one below the next to mint names a
        // session that ended. The client states pane sizes from its own thread, so such a report can overtake
        // the exit, which the client is told of regardless: stale, and dropped. An id never minted is a
        // defect.
        if (session.value != 0 && session.value < _nextSessionId)
            sessionLog()("ignoring a pane size for session {}: it ended", session.value);
        else
            errorLog()("applyPaneSize: unknown session {}", session.value);
        // The cell just recorded is still the client's word: settle it so the host does not stay stale.
        return resizingWithCellPixelSize([] { return SizeChange::Unchanged; });
    }
    recordRefinement(client, session, size);
    // The pane's pick, not blindly @p size: an ineligible client's report is remembered (it may become the
    // pick later), but resizing to it now would be undone by the next re-projection.
    return resizingWithCellPixelSize([&] { return resizeToPick(session, *backing, size); });
}

void SessionHost::applyCellPixelSize(SessionStreamEvents* client, vtpty::ImageSize cell)
{
    Require(client != nullptr);
    recordCellPixelSize(client, cell);
    std::ignore = resizingWithCellPixelSize([] { return SizeChange::Unchanged; });
}

void SessionHost::recordCellPixelSize(SessionStreamEvents* client, std::optional<vtpty::ImageSize> cell)
{
    if (!cell)
        return;
    Require(cell->area() > 0);
    // A repeat keeps its old stamp: it is no newer word than the report of another client since.
    if (auto const previous = _clientCells.find(client);
        previous != _clientCells.end() && previous->second.cell == *cell)
        return;
    _clientCells.insert_or_assign(client, ClientCell { .cell = *cell, .sequence = _nextAreaSequence++ });
}

void SessionHost::seedLearnedCellPixelSize(std::optional<vtpty::ImageSize> stored, std::string_view source)
{
    if (!stored)
        return;
    auto const bounded = sanePixelSize(unbox<int64_t>(stored->width), unbox<int64_t>(stored->height));
    if (!bounded)
    {
        errorLog()("{}: a cell size of {} pixels is out of bounds; ignored", source, *stored);
        return;
    }
    _learnedCellPixelSize = bounded;
}

CellChange SessionHost::adoptResolvedCellPixelSize()
{
    if (_clientCells.empty())
        return CellChange::Unchanged; // every client gone, or none ever reported one: keep what was learned
    // The eligibility refinedSize() uses: a client that displays the resolved area renders the grid the
    // terminals hold, so its cell is the one that grid's images are meant for.
    auto const displaysPageSize = [this](auto const& entry) {
        return displaysResolvedArea(entry.first);
    };
    auto const bySequence = [](auto const& entry) {
        return entry.second.sequence;
    };
    auto eligible = _clientCells | std::views::filter(displaysPageSize);
    auto const latest = std::ranges::empty(eligible)
                            ? std::ranges::max_element(_clientCells, {}, bySequence)
                            : std::ranges::max_element(eligible, {}, bySequence).base();
    auto const cell = latest->second.cell;
    auto const moved = cell != cellPixelSize();
    _learnedCellPixelSize = cell;
    if (!moved)
        return CellChange::Unchanged;
    sessionLog()("cell size now {} pixels", cell);
    return CellChange::Moved;
}

void SessionHost::settleCellPixelSize(CellChange cell)
{
    if (cell == CellChange::Unchanged)
        return;
    // changeCellPixelSize() is a no-op for a terminal resizeLocked() already moved along with its grid. No
    // sessionResized() follows: no grid moved, and a mirror lays images out on its own cell anyway.
    for (auto const& session: _sessions | std::views::values)
        pushCellPixelSize(session->terminal());
}

void SessionHost::pushCellPixelSize(vtbackend::Terminal& backing) const
{
    auto const guard = std::lock_guard { backing };
    backing.changeCellPixelSize(cellPixelSize());
}

SizeChange SessionHost::resizeLocked(SessionId session, vtbackend::Terminal& backing, vtpty::PageSize size)
{
    {
        auto const guard = std::lock_guard { backing };
        // Ask the terminal what this request becomes rather than comparing the raw request:
        // resizeScreen clamps it (a total page must leave room for the status line), so a size
        // that differs from the current one can still be a no-op once clamped.
        auto const total = backing.clampedTotalPageSize(size);
        if (total == backing.totalPageSize())
            return SizeChange::Unchanged;
        // The host's cell rides along, on the total-page basis resizeScreen divides by: a report that moves
        // grid and cell at once resizes the PTY once, and a grid resize alone keeps the cell.
        backing.resizeScreen(size, cellPixelSize() * total);
        // A served page keeps no history (servedSessionSettings), but a shorter page holds the rows it pushed
        // up until the next scroll (Grid::settleHeldHistory), which a served tab need never make: its
        // extension repaints them. They go now, as ED 3 takes them, so no window shows a history for it.
        if (servedBy(session) != nullptr)
        {
            auto& grid = backing.primaryScreen().grid();
            auto const evictedBefore = grid.evictedRowCount();
            grid.clearHistory();
            if (grid.evictedRowCount() != evictedBefore)
                backing.rowsDropped(vtbackend::LineCount(0));
        }
    }

    // Outside the guard above: an observer resyncs the session, which takes the very lock this
    // function was holding. Announced unconditionally rather than by the requesting connection —
    // every attached client renders this grid, not only the one whose window moved.
    fanOutStream(&SessionStreamEvents::sessionResized, session);
    return SizeChange::Applied;
}

SizeChange SessionHost::reprojectLayouts()
{
    // `|=` rather than a short-circuiting `||`: every pane must be resized regardless of
    // what the earlier ones reported.
    auto moved = false;

    // Every workspace's panes track the (daemon-wide) client area — a client resize
    // must reach the PTYs of secondary workspaces too, or their apps keep rendering
    // at stale dimensions while the layout advertises the new geometry.
    _model.forEachTab([&](vtworkspace::Workspace&, vtworkspace::Tab& tab) {
        moved |= reprojectTab(tab) == SizeChange::Applied;
    });
    return moved ? SizeChange::Applied : SizeChange::Unchanged;
}

SizeChange SessionHost::reprojectTab(vtworkspace::Tab const& tab)
{
    auto moved = false;
    // A zoomed leaf fills the whole area (tmux's zoom model: the saved layout keeps the rest), so it is
    // sized once, after the underlying layout's other leaves.
    auto const* zoomed = tab.layoutRoot() != tab.rootPane() ? tab.layoutRoot() : nullptr;
    for (auto const& rect: vtworkspace::layoutInCells(*tab.rootPane(), _pageSize))
    {
        auto const* leaf = tab.rootPane()->findPane(rect.pane);
        if (leaf == nullptr || leaf == zoomed)
            continue;
        auto* backing = terminal(leaf->session());
        if (backing == nullptr)
            continue;
        auto const target = pickOf(leaf->session()).value_or(cellSize(rect));
        moved |= resizeLocked(leaf->session(), *backing, target) == SizeChange::Applied;
    }
    if (zoomed != nullptr)
        if (auto* backing = terminal(zoomed->session()))
            moved |= resizeLocked(zoomed->session(), *backing, pickOf(zoomed->session()).value_or(_pageSize))
                     == SizeChange::Applied;
    return moved ? SizeChange::Applied : SizeChange::Unchanged;
}

void SessionHost::reprojectTab(TabId tab)
{
    forgetRefinements(tab);
    if (auto const* found = _model.findTab(tab))
        std::ignore = reprojectTab(*found);
}

void SessionHost::forgetRefinements(TabId tab)
{
    if (auto const* found = _model.findTab(tab))
        for (auto const session: found->leafSessions())
            forgetPaneRefinements(session.value);
}

vtbackend::Terminal* SessionHost::terminal(SessionId session) noexcept
{
    auto const it = _sessions.find(session.value);
    return it != _sessions.end() ? &it->second->terminal() : nullptr;
}

HostedSession const* SessionHost::hostedSession(SessionId session) const noexcept
{
    auto const it = _sessions.find(session.value);
    return it != _sessions.end() ? it->second.get() : nullptr;
}

HostedSession* SessionHost::hostedSession(SessionId session) noexcept
{
    auto const it = _sessions.find(session.value);
    return it != _sessions.end() ? it->second.get() : nullptr;
}

void SessionHost::replaceProfiles(std::shared_ptr<ProfileCatalog const> profiles)
{
    if (!profiles)
        return;
    _profiles = std::move(profiles);
    // Every extension's breaker closes, so that a session built from here on may start an extension whose
    // host process kept dying again; a reload rebuilds no running session's extensions.
    if (_extensions)
        _extensions->configurationReloaded();
    // The default profile's sandbox policy may differ now, and with it whether an agent can start here.
    _ownedPanes.heldDirectoriesChanged();
    auto relimited = std::vector<SessionId> {};
    for (auto const& [id, session]: _sessions)
    {
        // A client that named no profile stated its own settings, which no profile of this host's replaces.
        // Nor does a served session take any profile's scrollback: it keeps none (servedSessionSettings).
        if (session->settingsOrigin() == SettingsOrigin::Client || session->servedBy() != nullptr)
            continue;
        // Normalized as a spawn's settings are, so a reload cannot hand a running session a limit no new
        // session could have.
        auto const limits =
            hostedSessionSettings(_profiles->resolve(session->profileName()).settings).historyLimits;
        auto& terminal = session->terminal();
        auto const guard = std::lock_guard { terminal };
        if (terminal.settings().historyLimits == limits)
            continue;
        terminal.setHistoryLimits(limits);
        session->restateSettings(terminal.settings());
        relimited.push_back(session->id());
    }
    sessionLog()("profiles reloaded; {} running session(s) took new scrollback limits", relimited.size());
    if (!relimited.empty())
        tellStructure(&StructureEvents::settingsChanged);
    // Outside every lock, as a resize is announced: a lowered limit evicts history, which the mirrors
    // learn from the next delta.
    for (auto const session: relimited)
        fanOutStream(&SessionStreamEvents::sessionScreenUpdated, session);
}

void SessionHost::writeInput(SessionId session, std::string_view bytes)
{
    writeInputAs(session, bytes, std::nullopt, proto::InputKind::Other);
}

void SessionHost::writeInputFrom(SessionId session,
                                 std::string_view bytes,
                                 ConnectionId const& from,
                                 proto::InputKind kind)
{
    writeInputAs(session, bytes, from, kind);
}

void SessionHost::writeInputAs(SessionId session,
                               std::string_view bytes,
                               std::optional<ConnectionId> from,
                               proto::InputKind kind)
{
    if (auto const it = _sessions.find(session.value); it != _sessions.end())
    {
        // A client's user typing answers whatever an integration was waiting on. The control API's own input
        // does not, nor does what a window sends by itself -- the focus report as it is switched to, a mouse
        // report -- which is why the client says which is which.
        auto const answersIntegration = from.has_value() && kind == proto::InputKind::Keyboard;
        // A key typed, or a mouse button pressed, into an extension's served tab may ask it to reveal
        // something there and then. Motion, wheel and focus reports are not the user asking.
        // Asked of the session first: the mirror's lock is taken for a served tab only, not for every key.
        if (from.has_value() && (kind == proto::InputKind::Keyboard || kind == proto::InputKind::ButtonPress)
            && it->second->servedBy() != nullptr)
            _served.noteUserInput(session, *from);
        _lastInput.insert_or_assign(session.value,
                                    LastInput { .at = _loop.clock().now(), .from = std::move(from) });
        if (answersIntegration)
            if (auto* const terminal = this->terminal(session))
                std::ignore = terminal->noteUserInputForProgramStatus();
        it->second->writeInput(bytes);
    }
}

std::optional<core::platform::SteadyTimePoint> SessionHost::lastInputAt(SessionId session) const
{
    if (auto const it = _lastInput.find(session.value); it != _lastInput.end())
        return it->second.at;
    return std::nullopt;
}

std::optional<ConnectionId> SessionHost::lastInputFrom(SessionId session) const
{
    if (auto const it = _lastInput.find(session.value); it != _lastInput.end())
        return it->second.from;
    return std::nullopt;
}

std::vector<ConnectionId> SessionHost::clientsShowing(uint64_t workspace) const
{
    auto showing = std::vector<ConnectionId> {};
    for (auto const* client: _attachedClients)
        if (client->selectedWorkspace() == workspace)
            showing.push_back(client->connectionId());
    return showing;
}

void SessionHost::requestSwitch(ConnectionId const& client,
                                vtworkspace::WorkspaceId workspace,
                                proto::SwitchTargetWire target,
                                SwitchCompletion done)
{
    auto const found = std::ranges::find_if(_attachedClients, [&](SessionStreamEvents const* attached) {
        return attached->connectionId() == client;
    });
    if (found == _attachedClients.end())
    {
        done(
            proto::SwitchReply { .outcome = proto::SwitchOutcome::Failed, .detail = "the window went away" });
        return;
    }
    if (!(*found)->canSwitch())
    {
        done(proto::SwitchReply { .outcome = proto::SwitchOutcome::Failed,
                                  .detail = "the window cannot switch (client too old)" });
        return;
    }
    auto const request = ++_nextSwitchRequest;
    auto pending = std::make_unique<PendingSwitch>(this, request, client, std::move(done));
    pending->timeout.emplace(
        _loop,
        _loop.clock().now() + SwitchAnswerTimeout,
        [](void* state) {
            auto const& expired = *static_cast<PendingSwitch*>(state);
            expired.host->settleSwitch(expired.request,
                                       proto::SwitchReply { .request = expired.request,
                                                            .outcome = proto::SwitchOutcome::Failed,
                                                            .detail = "no answer from the window" });
        },
        pending.get());
    _pendingSwitches.insert_or_assign(request, std::move(pending));
    (*found)->requestSwitch(proto::SwitchRequest {
        .request = request,
        .workspace = workspace.value,
        .target = std::move(target),
        .answerWithinMs = static_cast<uint32_t>(std::chrono::milliseconds { SwitchAnswerTimeout }.count()) });
}
void SessionHost::eraseSession(uint64_t session)
{
    forgetPaneRefinements(session);
    _initialInputs.erase(session);
    _interruptions.erase(session);
    _lastInput.erase(session);
    _colorPreferences.erase(session);
    // Before the terminal it ticks: no frame timer outlives its session.
    _animationTicks.erase(session);
    _endWaits.erase(session);
    _sessions.erase(session);
    _served.sessionEnded(SessionId { session });
    _ownedPanes.sessionEnded(SessionId { session });
    tellStructure(&StructureEvents::sessionClosed, SessionId { session });
}

std::size_t SessionHost::inputBacklog(SessionId session) const
{
    auto const it = _sessions.find(session.value);
    return it != _sessions.end() ? it->second->inputBacklog() : 0;
}

namespace
{
    /// Performs an engine operation on the loop thread, with everything its request names, under the terminal
    /// lock the host takes around the call: the operation mutates the grid the pump thread writes, and
    /// neither sleeps nor writes to the PTY.
    using LoopPerform = void (*)(vtbackend::Terminal& terminal, proto::PerformOperation const& request);

    /// What an engine operation does, and so on which thread: the loop thread's (LoopPerform), or the session
    /// pump's, between two reads, as it parses the application's output (a DeliveryKind), handed the
    /// request's text alone: a parse, which can sleep (DECSCLM) and reply.
    /// @see HostedSession::deliverOnPump()
    ///
    /// Or a light/dark preference to re-seed the session's palette under, which needs the host's profiles.
    /// @see SessionHost::applyColorPreference()
    using OperationPerform = std::variant<LoopPerform, DeliveryKind, vtbackend::ColorPreference>;

    /// What an operation does to a served session, whose grid only its extension draws.
    enum class OnServed : uint8_t
    {
        Refused = 0, ///< It writes to the grid, or resets what the extension set: refused.
        Performed,   ///< It changes only how the grid is shown.
    };

    /// One engine operation a client may ask the host to perform.
    struct OperationRow
    {
        proto::EngineOperation operation;
        OperationPerform perform;
        OnServed onServed = OnServed::Refused;
    };

    /// Has @p terminal place or take off the user mark on the row @p request names.
    /// @param change What to do to the mark.
    void placeUserMark(vtbackend::Terminal& terminal,
                       proto::PerformOperation const& request,
                       vtbackend::UserMarkChange change)
    {
        // A row the grid no longer holds, or a generation gone since the client looked, has nothing to mark:
        // no failure of the request, and nothing the mirror follows.
        terminal.placeUserMark(vtbackend::UserMarkRequest {
            .stableId = request.row.stableId, .generation = request.row.generation, .change = change });
    }

    /// Every operation the host performs, one row each. Each runs as the GUI runs the same action on a
    /// local session.
    constexpr auto OperationTable = std::array {
        OperationRow { .operation = proto::EngineOperation::ClearToPrompt,
                       // Nothing to clear (no prompt, or one that left the history) is no failure of the
                       // request: the grid simply stays as it is, and the mirror with it.
                       .perform =
                           LoopPerform { [](vtbackend::Terminal& terminal, proto::PerformOperation const&) {
                               std::ignore = terminal.clearToPrompt();
                           } } },
        OperationRow { .operation = proto::EngineOperation::ClearHistoryAndReset,
                       .perform =
                           LoopPerform { [](vtbackend::Terminal& terminal, proto::PerformOperation const&) {
                               terminal.hardReset();
                           } } },
        OperationRow { .operation = proto::EngineOperation::SoftReset,
                       .perform =
                           LoopPerform { [](vtbackend::Terminal& terminal, proto::PerformOperation const&) {
                               terminal.softReset();
                           } } },
        OperationRow { .operation = proto::EngineOperation::WriteScreen, .perform = DeliveryKind::Screen },
        // A mirror's vi marks are the session's, so every client shows them and the host's reflow carries
        // them.
        OperationRow { .operation = proto::EngineOperation::SetUserMark,
                       .perform = LoopPerform { [](vtbackend::Terminal& terminal,
                                                   proto::PerformOperation const& request) {
                           placeUserMark(terminal, request, vtbackend::UserMarkChange::Added);
                       } } },
        OperationRow { .operation = proto::EngineOperation::ClearUserMark,
                       .perform = LoopPerform { [](vtbackend::Terminal& terminal,
                                                   proto::PerformOperation const& request) {
                           placeUserMark(terminal, request, vtbackend::UserMarkChange::Removed);
                       } } },
        OperationRow { .operation = proto::EngineOperation::UseDarkColors,
                       .perform = vtbackend::ColorPreference::Dark,
                       .onServed = OnServed::Performed },
        OperationRow { .operation = proto::EngineOperation::UseLightColors,
                       .perform = vtbackend::ColorPreference::Light,
                       .onServed = OnServed::Performed },
    };
} // namespace

std::expected<void, OperationError> SessionHost::performOperation(proto::PerformOperation const& request)
{
    auto const session = SessionId { request.session };
    auto const hosted = _sessions.find(session.value);
    if (hosted == _sessions.end())
        return std::unexpected(OperationError::UnknownSession);
    auto const row = std::ranges::find(OperationTable, request.operation, &OperationRow::operation);
    if (row == OperationTable.end())
        return std::unexpected(OperationError::UnknownOperation);
    if (row->onServed == OnServed::Refused && servedBy(session) != nullptr)
        return std::unexpected(OperationError::Served);

    auto& hostedSession = *hosted->second;
    std::visit(core::Overloaded {
                   [&](LoopPerform perform) {
                       {
                           auto& terminal = hostedSession.terminal();
                           auto const guard = std::lock_guard { terminal };
                           perform(terminal, request);
                       }
                       // Outside the lock, as a resize is announced: an observer builds the delta under it.
                       // Announced by the host rather than left to the terminal, since only a parse raises a
                       // screen update of its own, and every attached client renders this grid, not only the
                       // one that asked.
                       fanOutStream(&SessionStreamEvents::sessionScreenUpdated, session);
                   },
                   // A parse, which raises a screen update of its own as the application's output does.
                   [&](DeliveryKind kind) { hostedSession.deliverOnPump(kind, request.text); },
                   [&](vtbackend::ColorPreference preference) { applyColorPreference(session, preference); },
               },
               row->perform);
    return {};
}

void SessionHost::seedColorPalette(vtbackend::Settings& settings,
                                   std::string_view profileName,
                                   vtbackend::ColorPreference preference) const
{
    if (_profiles)
        settings.colorPalette = _profiles->colorPalette(profileName, preference);
}

void SessionHost::adoptColorPreference(vtbackend::ColorPreference preference)
{
    _defaultColorPreference = preference;
}

void SessionHost::applyColorPreference(SessionId session, vtbackend::ColorPreference preference)
{
    // The latest client's statement wins for the sessions spawned from now on.
    if (std::exchange(_defaultColorPreference, preference) != preference)
        tellStructure(&StructureEvents::colorPreferenceChanged, session);
    auto const hosted = _sessions.find(session.value);
    if (hosted == _sessions.end() || !_profiles)
        return;
    auto& hostedSession = *hosted->second;
    // Only a change re-seeds: a client attaching to a session already in its preference must not wipe the
    // colors a program set there (OSC 4, 10, 11), as a local session's updateColorPreference() does not.
    auto const current = _colorPreferences.contains(session.value) ? _colorPreferences.at(session.value)
                                                                   : HostedColorPreference;
    if (current == preference)
        return;
    _colorPreferences.insert_or_assign(session.value, preference);
    tellStructure(&StructureEvents::colorPreferenceChanged, session);
    auto const palette = _profiles->colorPalette(hostedSession.profileName(), preference);
    {
        auto& terminal = hostedSession.terminal();
        auto const guard = std::lock_guard { terminal };
        terminal.resetColorPalette(palette);
    }
    // Outside the lock, as performOperation() announces any operation: every attached client's mirror
    // follows.
    fanOutStream(&SessionStreamEvents::sessionScreenUpdated, session);
}

std::optional<vtbackend::ColorPreference> SessionHost::colorPreferenceOf(SessionId session) const
{
    if (auto const it = _colorPreferences.find(session.value); it != _colorPreferences.end())
        return it->second;
    return std::nullopt;
}

void SessionHost::subscribe(vtworkspace::ModelEvents* observer)
{
    _subscribers.push_back(observer);
}

void SessionHost::unsubscribe(vtworkspace::ModelEvents* observer)
{
    std::erase(_subscribers, observer);
}

void SessionHost::subscribeStream(SessionStreamEvents* observer)
{
    _streamSubscribers.push_back(observer);
    // Nothing repainted the rows while no client was attached: one attaching is handed them current.
    if (!observer->mirrorsScreens())
        return;
    for (auto const& [id, session]: _sessions)
        if (session->indicatorRowIsHostDrawn())
            refreshStatusLine(*session);
}

bool SessionHost::hasScreenMirrors() const noexcept
{
    return std::ranges::any_of(
        _streamSubscribers, [](SessionStreamEvents const* observer) { return observer->mirrorsScreens(); });
}

void SessionHost::attachExtensionControl(vtcontrol::ControlApi* api)
{
    _extensionControl = *api;
}

void SessionHost::detachExtensionControl(vtcontrol::ControlApi* api)
{
    if (&_extensionControl.get() == api)
        _extensionControl = vtcontrol::nullControlApi();
}

void SessionHost::unsubscribeStream(SessionStreamEvents* observer)
{
    std::erase(_streamSubscribers, observer);

    // A departed client's size stops counting, and the remaining ones re-decide. Detaching the
    // large client of a `smallest` pair, or the most recent of a `latest` pair, has to give the
    // survivors their size back — otherwise a client that is gone keeps every application on the
    // daemon at its dimensions for the daemon's whole life. The reproject is what makes it visible
    // (and, through resizeLocked, announces itself to everyone still attached).
    //
    // Only when something is in need of a change, though: the area moved, whether anyone displays it
    // flipped, or the departed client's refinement was a pane's pick. Re-projecting otherwise would resize
    // nothing.
    //
    // The survivors are not asked to re-assert their panes: the re-projection hands every pane its pick
    // among the SURVIVING refinements in the same resize that moves it, so a pane is resized, and
    // snapshotted, once. With two or more survivors, their re-asserts would only fight over that pick.
    //
    // The order is settlePicks()' precondition: the picks before are taken first, then the client's
    // refinements and area go and the area is re-resolved, so the picks after are the final ones.
    auto const before = snapshotPicks(observer);
    forgetClientRefinements(observer);
    _clientAreas.erase(observer);
    // The departed client's cell stops counting too; with nobody left, the host keeps the cell it learned.
    _clientCells.erase(observer);
    auto const area = resolveAuthoritativeArea();
    std::ignore = resizingWithCellPixelSize([&] { return settlePicks(area, before); });
}

std::vector<SessionId> SessionHost::sessionIds() const
{
    auto ids = std::ranges::to<std::vector>(
        _sessions | std::views::keys | std::views::transform([](uint64_t id) { return SessionId { id }; }));
    std::ranges::sort(ids, {}, &SessionId::value);
    return ids;
}

bool SessionHost::isAnySessionStarting() const
{
    return !_initialInputs.empty()
           || std::ranges::any_of(_sessions | std::views::values, [](auto const& session) {
                  auto const* const child = session->process();
                  return child != nullptr && child->spawnProgress() == vtpty::SpawnProgress::InProgress;
              });
}

std::expected<void, HostQuiesceError> SessionHost::stopAllPumps()
{
    // Every session runs on as before, the ones stopped before this call included.
    auto const refuse = [this](HostQuiesceError reason) {
        resumeAll();
        return std::unexpected(reason);
    };
    // Input held for a prompt is the host's, not the session's: a capture would not carry it.
    if (!_initialInputs.empty())
    {
        sessionLog()("quiesce: {} session(s) still hold their initial input", _initialInputs.size());
        return refuse(HostQuiesceError::SessionStarting);
    }
    for (auto const id: sessionIds())
    {
        auto& hosted = *_sessions.at(id.value);
        auto const stopped = hosted.stopForCapture();
        if (stopped)
            continue;
        sessionLog()(
            "quiesce: session {} did not quiesce ({})", id.value, std::to_underlying(stopped.error()));
        switch (stopped.error())
        {
            case QuiesceError::SpawnInProgress: return refuse(HostQuiesceError::SessionStarting);
            case QuiesceError::InFlightTailOverflowed:
                return refuse(HostQuiesceError::InFlightTailOverflowed);
            case QuiesceError::Ended:
                // Its pump is gone, so its cause is final; the close the pump posted finds it ended already.
                endSession(id, hosted.endCause());
                break;
        }
    }
    return {};
}

std::expected<QuiescedHost, HostQuiesceError> SessionHost::quiesceAll()
{
    // Every pump stopped first, so that a refusal captured nothing; then each session still running,
    // captured.
    return stopAllPumps().transform([this] {
        auto sessions = std::ranges::to<std::vector>(
            sessionIds() | std::views::transform([this](SessionId id) {
                return QuiescedHostSession { .id = id, .state = _sessions.at(id.value)->captureStopped() };
            }));
        return QuiescedHost { .tree = _model.captureTree(),
                              .modelIds = _model.idState(),
                              .nextSessionId = SessionId { _nextSessionId },
                              .defaultWorkspace = _workspace,
                              .sessions = std::move(sessions) };
    });
}

void SessionHost::resumeAll()
{
    for (auto const& session: _sessions | std::views::values)
        session->resume();
}

void SessionHost::handleSessionExit(SessionId session)
{
    endSession(session, SessionEnd::Exited);
}

void SessionHost::closeSession(SessionId session)
{
    endSession(session, SessionEnd::Requested);
}

std::expected<void, WorkspaceCloseError> SessionHost::closeWorkspace(WorkspaceId workspace)
{
    auto const* const found = _model.workspace(workspace);
    if (found == nullptr)
        return std::unexpected(WorkspaceCloseError::UnknownWorkspace);
    // A creation naming no workspace, and an attach, need somewhere to land.
    if (_model.workspaceCount() == 1)
        return std::unexpected(WorkspaceCloseError::LastWorkspace);
    // Collected first: ending a session changes the trees being walked.
    auto sessions = std::vector<SessionId> {};
    for (auto const index: std::views::iota(0, found->tabCount()))
        found->tabAt(index)->rootPane()->walkTree([&](vtworkspace::Pane& pane) {
            if (pane.isLeaf())
                sessions.push_back(pane.session());
        });
    for (auto const session: sessions)
        endSession(session, SessionEnd::Requested);
    // The last session ending removed it already; one that held no tab goes now.
    discardWorkspace(workspace);
    return {};
}

std::optional<std::filesystem::path> SessionHost::workingDirectoryOf(SessionId session) const
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return std::nullopt;
    auto& hosted = *it->second;
    {
        auto const guard = std::lock_guard { hosted.terminal() };
        if (auto const resolved = hosted.terminal().resolveWorkingDirectory(vtbackend::CwdPurpose::Spawn))
            if (auto path = core::pathFromUtf8(resolved->path))
                return *std::move(path);
    }
    if (auto const directory = hosted.processDirectory(); !directory.empty())
        if (auto path = core::pathFromUtf8(directory))
            return *std::move(path);
    return std::nullopt;
}

std::optional<ShownDirectory> SessionHost::shownWorkingDirectoryOf(SessionId session) const
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return std::nullopt;
    auto shown = it->second->shownDirectory();
    if (shown.source == ShownDirectorySource::None)
        return std::nullopt;
    return shown;
}

void SessionHost::tellDirectoryIfMoved(SessionId session)
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return;
    auto shown = it->second->shownDirectory();
    if (it->second->exchangeToldDirectory(shown) == shown)
        return;
    for (auto* observer: _streamSubscribers)
        observer->sessionSignal(session, WorkingDirectoryChangedSignal {});
    // A new directory is when the workspace showing this pane has its git state looked up again.
    refreshWorkspaceGitOf(session);
    armForegroundPoll();
}

PaneRuntime SessionHost::paneRuntime(SessionId session) const
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return {};
    auto& hosted = *it->second;
    auto runtime = PaneRuntime { .workingDirectory = workingDirectoryOf(session) };
    if (auto const* const child = hosted.process())
        runtime.foregroundProcess = child->foregroundProcessName();
    if (!hosted.profileName().empty())
        runtime.profile = hosted.profileName();
    return runtime;
}

void SessionHost::settleEnd(SessionId session)
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return;
    auto& hosted = *it->second;
    if (!hosted.awaitsAnnouncedStatus())
    {
        endSession(session, hosted.endCause());
        return;
    }
    // Its program is gone while its session waits for the status: an agent's pane lists it so.
    _ownedPanes.programExited(session);
    // Its status comes from whoever reaps it, perhaps after the hangup by more than any moment's patience:
    // the session ends once it came, or once the patience ran out.
    auto wait = std::make_unique<EndWait>();
    wait->host = this;
    wait->session = session;
    wait->patience.emplace(
        _loop,
        _loop.clock().now() + _announcedStatusPatience,
        [](void* state) {
            auto const& expired = *static_cast<EndWait const*>(state);
            expired.host->finishEnd(expired.session, StatusWait::Expired);
        },
        wait.get());
    _endWaits.insert_or_assign(session.value, std::move(wait));
    hosted.process()->whenStatusKnown([gate = _gate, session] {
        if (gate->host != nullptr)
            gate->host->finishEnd(session, StatusWait::Answered);
    });
}

void SessionHost::finishEnd(SessionId session, StatusWait wait)
{
    // Only once: the other of the two ends of the wait finds it gone.
    if (_endWaits.erase(session.value) == 0)
        return;
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return;
    if (wait == StatusWait::Expired)
        sessionLog()("session {}: no exit status came within {} ms of its hangup; it ended as exited",
                     session.value,
                     _announcedStatusPatience.count());
    endSession(session, it->second->currentEnd());
}

void SessionHost::endSession(SessionId session, SessionEnd cause)
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return;

    // Told first, while the pane still has a tab and a workspace to name.
    for (auto* observer: _streamSubscribers)
        observer->sessionClosing(session);

    // Prune the pane from the model FIRST (prune-then-terminate): closing the
    // pane may fire paneClosed or tabClosed to subscribers while the session
    // still exists; only then destroy the terminal. The session may live in ANY
    // workspace (a client-created secondary workspace included).
    if (auto const [workspace, tab, leaf] = _model.findSessionLeaf(session); leaf != nullptr)
    {
        auto const id = workspace->id();
        _model.closePane(id, tab->id(), leaf->id());
        // A workspace ends with its last tab: it goes, unless it is the only one.
        discardWorkspace(id);
    }

    auto const hadExtensions = it->second->hasExtensions();
    eraseSession(session.value);
    // Reached from the pump thread's posted completion, so this runs on the loop thread like
    // every other line in this file.
    sessionLog()("session {} {} ({} live)", session.value, describe(cause), _sessions.size());
    auto rehomed = std::vector<proto::PermissionRequest> {};
    if (hadExtensions)
    {
        rehomed = rehomePermissionRequests(session);
        scheduleRetiredRelease();
    }

    // The session is gone: tell stream observers so they drop any per-session
    // state (delta cursors, sent-hyperlink sets) instead of accumulating it.
    for (auto* observer: _streamSubscribers)
        observer->sessionEnded(session, cause);
    for (auto* observer: _streamSubscribers)
        observer->sessionClosed(session);
    // Forgotten only now: the observers above could still name the pane that closed.
    _objects.forget(session);

    // Told after the close, which drops what observers kept of the questions in the pane that is gone.
    for (auto const& request: rehomed)
        for (auto* observer: _streamSubscribers)
            observer->sessionPermissionRequested(SessionId { request.session }, request);
}

std::vector<proto::PermissionRequest> SessionHost::rehomePermissionRequests(SessionId gone)
{
    // A runner asks only once, and a question the same extension asked in another pane was not kept: dropped
    // here, it would never be asked again. So it moves to another pane whose extensions run; it goes only
    // when none is left, as no client could show it.
    auto const heir =
        std::ranges::find_if(_sessions, [](auto const& entry) { return entry.second->hasExtensions(); });
    if (heir == _sessions.end())
    {
        std::erase_if(_pendingPermissions,
                      [&](proto::PermissionRequest const& request) { return request.session == gone.value; });
        return {};
    }
    auto rehomed = std::vector<proto::PermissionRequest> {};
    for (auto& request: _pendingPermissions)
    {
        if (request.session != gone.value)
            continue;
        request.session = heir->first;
        rehomed.push_back(request);
    }
    if (!rehomed.empty())
        sessionLog()("session {} exited with {} open extension question(s): asked in session {} now",
                     gone.value,
                     rehomed.size(),
                     heir->first);
    return rehomed;
}

// ---------------------------------------------------------------------------
// Status-line extensions

std::shared_ptr<IDaemonWorldHosting> SessionHost::makeDaemonWorld(DaemonWorldFactory const& factory)
{
    if (!factory)
        return nullptr;
    auto post = loopPost();
    // A question that opens is sent to the windows that can answer it. A summary is read where it is shown,
    // and repaints the rows that show it: a burst of them costs the loop one repaint, as frames do.
    auto summaryPending = std::make_shared<std::atomic<bool>>(false);
    auto presencePending = std::make_shared<std::atomic<bool>>(false);
    auto events = DaemonWorldEvents {
        .requestsChanged =
            [&loop = _loop, gate = _gate] {
                loop.post([gate] {
                    if (gate->host != nullptr)
                        gate->host->offerDaemonExtensionRequests();
                });
            },
        .summaryChanged =
            [&loop = _loop, gate = _gate, pending = std::move(summaryPending)] {
                if (pending->exchange(true, std::memory_order_acq_rel))
                    return;
                loop.post([gate, pending] {
                    pending->store(false, std::memory_order_release);
                    if (gate->host != nullptr)
                        gate->host->daemonSummariesChanged();
                });
            },
        .presenceChanged =
            [&loop = _loop, gate = _gate, pending = std::move(presencePending)] {
                if (pending->exchange(true, std::memory_order_acq_rel))
                    return;
                loop.post([gate, pending] {
                    pending->store(false, std::memory_order_release);
                    if (gate->host != nullptr)
                        gate->host->extensionPresenceChanged();
                });
            },
    };
    return factory(
        std::move(events),
        std::move(post),
        DaemonWorldWiring {
            .tabs = _served, .actions = _extensionActions, .panes = _ownedPanes, .input = _served });
}

ServedSessions::Raise SessionHost::hintRaiser() const
{
    return [&loop = _loop, gate = _gate](std::string_view extension, ServedHint hint) {
        loop.post([gate, name = std::string(extension), hint] {
            if (gate->host != nullptr && gate->host->_daemonWorld)
                gate->host->_daemonWorld->hint(name, hint);
        });
    };
}

OwnerPost SessionHost::loopPost() const
{
    return OwnerPost { [&loop = _loop, gate = _gate](std::function<void()> job) {
        loop.post([gate, job = std::move(job)] {
            if (gate->host != nullptr)
                job();
        });
    } };
}

std::optional<SessionId> SessionHost::createServedTab(WorkspaceId workspace, SessionSpawnRequest request)
{
    auto const* const tab = createTabIn(workspace, request);
    if (tab == nullptr)
        return std::nullopt;
    return tab->rootPane()->session();
}

std::optional<SessionId> SessionHost::createOwnedTab(OwnedPaneSpawn const& spawn,
                                                     vtcontrol::Uuid pane,
                                                     WorkspaceId workspace)
{
    if (spawn.argv.empty())
        return std::nullopt;
    auto exec = ownedExecOf(spawn);
    // The agent replaces the shell's program (ShellOverride::Overlays), in its directory or nowhere, in a tab
    // opened in the background: the user's active and previous tabs stay as they were.
    auto const* const tab = createTabIn(
        workspace,
        SessionSpawnRequest { .commandOverride = std::move(exec),
                              .presetIds = PresetObjectIds { .pane = pane, .tabName = spawn.title },
                              .startDirectory = StartDirectory::Required,
                              .activation = vtworkspace::TabActivation::Background });
    if (tab == nullptr)
        return std::nullopt;
    return tab->rootPane()->session();
}

bool SessionHost::findsProgram(OwnedPaneSpawn const& spawn) const
{
    // A profile's own PATH, overlaid as the agent spawns, is not consulted: it is read on the loop alone.
    return !spawn.argv.empty() && (!_programFound || _programFound(ownedExecOf(spawn)));
}

void SessionHost::closeOwnedSession(SessionId session)
{
    endSession(session, SessionEnd::Requested);
}

void SessionHost::writeOwnedInput(SessionId session, std::string_view bytes)
{
    writeInput(session, bytes);
}

std::optional<WorkspaceId> SessionHost::firstWorkspace() const
{
    auto const* const first = _model.workspaceAt(0);
    return first != nullptr ? std::optional { first->id() } : std::nullopt;
}

ServedAdmission SessionHost::current() const noexcept
{
    return _servedAdmission.load(std::memory_order_acquire);
}

void SessionHost::postOwnedPaneReconciliation()
{
    _loop.post([gate = _gate] {
        auto* const host = gate->host;
        if (host == nullptr)
            return;
        auto hosted = std::vector<HostedPane> {};
        for (auto const session: host->sessionIds())
            if (auto const pane = host->_objects.uuidOf(session))
                hosted.push_back(HostedPane {
                    .pane = *pane, .session = session, .status = host->paneStatusOfSession(session) });
        host->_ownedPanes.reconcile(hosted);
    });
}

void SessionHost::noteOwnedPaneStatus(SessionId session)
{
    if (_ownedPanes.owns(session))
        _ownedPanes.statusChanged(session, paneStatusOfSession(session));
}

std::optional<PaneStatus> SessionHost::paneStatusOfSession(SessionId session) const
{
    auto const it = _sessions.find(session.value);
    if (it == _sessions.end())
        return std::nullopt;
    auto const& terminal = std::as_const(it->second->terminal());
    auto const guard = std::lock_guard { terminal };
    return paneStatusOf(terminal.programStatus().records());
}

void SessionHost::activate(SessionId session)
{
    auto const [workspace, tab, leaf] = _model.findSessionLeaf(session);
    if (workspace == nullptr || tab == nullptr || leaf == nullptr)
        return;
    _model.activateTab(workspace->id(), tab->id());
    _model.setActivePane(tab->id(), leaf->id());
}

void SessionHost::closeServed(SessionId session, SessionEnd cause)
{
    if (_sessions.contains(session.value))
        endSession(session, cause);
}

void SessionHost::askToSwitch(ConnectionId const& connection,
                              WorkspaceId leaving,
                              proto::SwitchTargetWire target,
                              SwitchCompletion done)
{
    requestSwitch(connection, leaving, std::move(target), std::move(done));
}

void SessionHost::revealTo(ConnectionId const& connection, SessionId session)
{
    for (auto* client: _attachedClients)
        if (client->connectionId() == connection)
            client->revealPane(session);
}

void SessionHost::openUrlIn(ConnectionId const& connection, std::string const& url)
{
    for (auto* client: _attachedClients)
        if (client->connectionId() == connection)
            client->openUrl(url);
}

std::vector<ConnectionId> SessionHost::showing(WorkspaceId workspace) const
{
    auto clients = std::ranges::to<std::vector<SessionStreamEvents*>>(
        _attachedClients | std::views::filter([&](SessionStreamEvents const* client) {
            return client->selectedWorkspace() == workspace.value;
        }));
    auto const serialOf = [this](SessionStreamEvents const* client) {
        auto const found = _focusSerials.find(client);
        return found != _focusSerials.end() ? found->second : 0;
    };
    std::ranges::stable_sort(clients, std::ranges::greater {}, serialOf);
    return std::ranges::to<std::vector<ConnectionId>>(
        clients
        | std::views::transform([](SessionStreamEvents const* client) { return client->connectionId(); }));
}

std::optional<WorkspaceId> SessionHost::workspaceOf(SessionId session) const
{
    auto const [workspace, tab, leaf] = _model.findSessionLeaf(session);
    return workspace != nullptr ? std::optional { workspace->id() } : std::nullopt;
}

std::string SessionHost::workspaceRef(WorkspaceId workspace) const
{
    return vtcontrol::toString(workspaceUuid(workspace));
}

namespace
{
    /// @return @p request as the wire carries it.
    [[nodiscard]] proto::ExtensionPermissionRequest wireRequestOf(DaemonExtensionRequest const& request)
    {
        auto wire = proto::ExtensionPermissionRequest {
            .name = request.name, .grantDigest = request.grantDigest, .title = request.title, .lines = {}
        };
        for (auto const& [text, weight]: request.lines)
            wire.lines.push_back(proto::WireConsentLine { .text = text, .weight = weight });
        return wire;
    }
} // namespace

std::vector<proto::ExtensionPermissionRequest> SessionHost::pendingDaemonExtensionRequests() const
{
    auto requests = std::vector<proto::ExtensionPermissionRequest> {};
    if (!_daemonWorld)
        return requests;
    for (auto const& request: _daemonWorld->pendingRequests())
        requests.push_back(wireRequestOf(request));
    return requests;
}

void SessionHost::offerDaemonExtensionRequests()
{
    for (auto const& request: pendingDaemonExtensionRequests())
    {
        auto offered = false;
        for (auto* observer: _streamSubscribers)
            if (observer->daemonExtensionRequested(request, ConsentOffer::IfNotSent) == ConsentDelivery::Sent)
                offered = true;
        // A dialog popped: asking again right away would pop another on top of it.
        if (offered)
            _consentOffers.insert_or_assign(request.name, _loop.clock().now());
    }
}

void SessionHost::answerDaemonExtension(ConsentTicket ticket, GrantState answer)
{
    if (!_daemonWorld || answer == GrantState::Pending)
        return;
    auto const pending = _daemonWorld->pendingRequests();
    auto const asked = std::ranges::any_of(pending, [&](DaemonExtensionRequest const& request) {
        return request.name == ticket.name() && request.grantDigest == ticket.grantDigest();
    });
    if (!asked)
    {
        sessionLog()("ignoring an answer to daemon extension {}, which waits for none", ticket.name());
        return;
    }
    sessionLog()("daemon extension {}: the user answered {}", ticket.name(), std::to_underlying(answer));
    _consentOffers.erase(ticket.name());
    _daemonWorld->answer(ticket.name(), ticket.grantDigest(), answer);
    auto const settled =
        proto::ExtensionPermissionSettled { .name = ticket.name(), .grantDigest = ticket.grantDigest() };
    for (auto* observer: _streamSubscribers)
        observer->daemonExtensionSettled(settled);
}

void SessionHost::daemonSummariesChanged()
{
    // Repainted for a client to be sent; one attaching later is handed the row current (subscribeStream).
    if (!hasScreenMirrors())
        return;
    for (auto const& [id, session]: _sessions)
    {
        if (!session->showsDaemonSummaries())
            continue;
        refreshStatusLine(*session);
        fanOutStream(&SessionStreamEvents::sessionScreenUpdated, SessionId { id });
    }
}

namespace
{
    /// One state of a daemon-scoped extension, as the palette's wire names it.
    struct PresenceRow
    {
        vtcontrol::ExtensionState state;
        proto::WirePresenceState wire;
    };

    inline constexpr auto PresenceRows = std::array {
        PresenceRow { .state = vtcontrol::ExtensionState::Running,
                      .wire = proto::WirePresenceState::Running },
        PresenceRow { .state = vtcontrol::ExtensionState::Stopped,
                      .wire = proto::WirePresenceState::Stopped },
        PresenceRow { .state = vtcontrol::ExtensionState::Pending,
                      .wire = proto::WirePresenceState::AwaitingGrant },
        PresenceRow { .state = vtcontrol::ExtensionState::Disabled,
                      .wire = proto::WirePresenceState::Disabled },
        PresenceRow { .state = vtcontrol::ExtensionState::Denied,
                      .wire = proto::WirePresenceState::Unavailable },
        PresenceRow { .state = vtcontrol::ExtensionState::Failed,
                      .wire = proto::WirePresenceState::Unavailable },
    };

    /// @return @p rows as the wire carries them.
    [[nodiscard]] proto::WireExtensionPresence wirePresenceOf(ExtensionActionRows const& rows)
    {
        auto const state = std::ranges::find(PresenceRows, rows.state, &PresenceRow::state);
        auto wire = proto::WireExtensionPresence { .extension = rows.extension,
                                                   .title = rows.title,
                                                   .state = state != PresenceRows.end()
                                                                ? state->wire
                                                                : proto::WirePresenceState::Unavailable,
                                                   .rows = {} };
        for (auto const& [id, title]: rows.rows)
            wire.rows.push_back(proto::WireActionRow { .id = id, .title = title });
        return wire;
    }
} // namespace

proto::ExtensionPresence SessionHost::extensionPresence() const
{
    auto presence = proto::ExtensionPresence {};
    if (!_daemonWorld)
        return presence;
    for (auto const& rows: _daemonWorld->actionRows())
        presence.extensions.push_back(wirePresenceOf(rows));
    return presence;
}

void SessionHost::extensionPresenceChanged()
{
    if (!_daemonWorld)
        return;
    auto const all = _daemonWorld->actionRows();
    auto presence = proto::ExtensionPresence {};
    for (auto const& rows: all)
    {
        presence.extensions.push_back(wirePresenceOf(rows));
        if (rows.state == vtcontrol::ExtensionState::Running
            && _extensionActions.holdsActionsFor(rows.extension))
            _daemonWorld->hint(rows.extension, ServedHint::Actions);
    }
    for (auto* observer: _streamSubscribers)
        observer->extensionPresenceChanged(presence);
}

InvocationEffect SessionHost::invokeExtensionAction(ConnectionId const& connection,
                                                    std::string_view extension,
                                                    std::string_view action)
{
    if (!_daemonWorld)
        return InvocationEffect::Ignore;
    auto const all = _daemonWorld->actionRows();
    auto const found = std::ranges::find(all, extension, &ExtensionActionRows::extension);
    if (found == all.end())
    {
        sessionLog()("{}: dropping an invocation of unknown daemon extension {}", connection, extension);
        return InvocationEffect::Ignore;
    }
    auto const effect = invocationEffectOf(found->state);
    // The grant and restart rows name no action; every other row names one the extension declares.
    auto const declared =
        action.empty()
            ? effect == InvocationEffect::AskAgain || effect == InvocationEffect::Restart
            : std::ranges::any_of(found->rows, [&](auto const& row) { return row.first == action; });
    if (!declared)
    {
        sessionLog()("{}: dropping an invocation of daemon extension {}: it declares no action '{}'",
                     connection,
                     extension,
                     action);
        return InvocationEffect::Ignore;
    }
    switch (effect)
    {
        case InvocationEffect::StartThenDeliver:
            _daemonWorld->startOnDemand(extension);
            _extensionActions.deliver(extension, action, _extensionActions.originOf(connection));
            break;
        case InvocationEffect::Deliver:
            _extensionActions.deliver(extension, action, _extensionActions.originOf(connection));
            break;
        case InvocationEffect::Restart: _daemonWorld->restart(extension); break;
        case InvocationEffect::AskAgain: break;
        case InvocationEffect::Ignore:
            sessionLog()("{}: daemon extension {} cannot act: ignoring '{}'", connection, extension, action);
            break;
    }
    return effect;
}

void SessionHost::forgetActionOrigin(ConnectionId const& connection)
{
    _extensionActions.forget(connection);
}

std::optional<DaemonExtensionStatus> SessionHost::status(std::string_view name) const
{
    return _daemonWorld ? _daemonWorld->status(name) : std::nullopt;
}

std::vector<DaemonExtensionListing> SessionHost::list() const
{
    return _daemonWorld ? _daemonWorld->list() : std::vector<DaemonExtensionListing> {};
}

bool SessionHost::composes(std::string_view name) const
{
    // A daemon's handful of extensions, on a cold path: IDaemonWorldHosting names no look-up of one, and
    // status() is no substitute -- it reads the extension's summary under its lock.
    return std::ranges::contains(list(), name, &DaemonExtensionListing::name);
}

AskResult SessionHost::ask(std::string_view name)
{
    auto const requests = pendingDaemonExtensionRequests();
    auto const request = std::ranges::find(requests, name, &proto::ExtensionPermissionRequest::name);
    if (request == requests.end())
        return AskResult {};
    auto const now = _loop.clock().now();
    // Still outstanding: every window that was sent it shows it, or was shown it just now.
    if (auto const offered = _consentOffers.find(name);
        offered != _consentOffers.end() && now - offered->second < _consentReaskInterval)
        return AskResult { .outcome = AskOutcome::Outstanding,
                           .windows = 0,
                           .retryIn = _consentReaskInterval - (now - offered->second) };
    auto result = AskResult { .outcome = AskOutcome::Asked, .windows = 0, .retryIn = {} };
    for (auto* observer: _streamSubscribers)
        if (observer->daemonExtensionRequested(*request, ConsentOffer::Again) == ConsentDelivery::Sent)
            ++result.windows;
    // Sent to nobody, it popped nothing: there is nothing to wait for.
    if (result.windows != 0)
        _consentOffers.insert_or_assign(request->name, now);
    return result;
}

void SessionHost::revoke(std::string_view name)
{
    if (!_daemonWorld)
        return;
    _daemonWorld->revoke(name);
    // A question it is asked anew, not the one answered before.
    _consentOffers.erase(std::string { name });
    offerDaemonExtensionRequests();
}

HostedSessionExtensions SessionHost::makeSessionExtensions(SessionId session)
{
    // Every hook marshals onto the loop, and does nothing there once the session or the host is gone: session
    // ids are never reused, so one no longer hosted is this one, destroyed; the gate is revoked as the host
    // goes. A job dropped that way is destroyed on the loop, which is where a dropped build must release
    // what it holds -- and ~SessionHost drains the loop before the extensions it would release to go.
    auto const hosted = [gate = _gate, session] {
        return gate->host != nullptr && gate->host->_sessions.contains(session.value);
    };
    // A burst of requests costs the loop one repaint, not one per request: the caller posts only while none
    // is pending, and the loop takes the flag down before it repaints, so one made meanwhile posts again.
    // Hooked for every session, extensions or not: output changes a `{UserVar}` row too.
    auto pending = std::make_shared<std::atomic<bool>>(false);
    auto onPublished = [&loop = _loop, gate = _gate, hosted, session, pending] {
        if (pending->exchange(true, std::memory_order_acq_rel))
            return;
        loop.post([gate, hosted, session, pending] {
            pending->store(false, std::memory_order_release);
            if (hosted())
                gate->host->extensionFramePublished(session);
        });
    };
    auto const* const daemonSummaries = _daemonWorld ? &_daemonWorld->summaries() : nullptr;
    if (!_extensions)
        return HostedSessionExtensions { .onPublished = std::move(onPublished),
                                         .daemonSummaries = daemonSummaries };
    auto post = OwnerPost { [&loop = _loop, hosted](std::function<void()> job) {
        loop.post([hosted, job = std::move(job)] {
            if (hosted())
                job();
        });
    } };
    auto events = SessionExtensionEvents {
        .onPermissionNeeded =
            [&loop = _loop, gate = _gate, hosted, session](proto::PermissionRequest request) {
                loop.post([gate, hosted, session, request = std::move(request)]() mutable {
                    if (hosted())
                        gate->host->offerPermission(session, std::move(request));
                });
            },
        // Runs from a job `post` hands to the loop, so only while the session is hosted.
        .onReplaced = [this, session] { extensionsReplaced(session); },
        // Called on the extension's worker; served on the loop, as the session's pane, by whatever control
        // API is attached when the call gets there.
        .callControl =
            [bridge =
                 control::LoopControlBridge {
                     _loop,
                     [gate = _gate, hosted, session]() -> std::optional<control::ExtensionCaller> {
                         if (!hosted())
                             return std::nullopt;
                         auto& host = *gate->host;
                         auto const uuid = host._objects.uuidOf(session);
                         if (!uuid)
                             return std::nullopt;
                         return control::ExtensionCaller {
                             .api = host._extensionControl.get(),
                             .pane = vtcontrol::toString(
                                 vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Pane, .uuid = *uuid }),
                         };
                     } }](std::string_view method,
                          std::string_view params,
                          vtcontrol::ControlGrants granted,
                          std::chrono::milliseconds timeout) {
                return bridge.call(method, params, granted, timeout);
            },
    };
    // What the extensions follow is known once they have loaded: the poll is re-checked as a frame shows it
    // changed, not only on a replace, which comes before they load.
    auto onForegroundFollowingChanged = [&loop = _loop, gate = _gate] {
        loop.post([gate] {
            if (gate->host != nullptr)
                gate->host->armForegroundPoll();
        });
    };
    return HostedSessionExtensions { .extensions =
                                         _extensions->createSession(std::move(events), std::move(post)),
                                     .onPublished = std::move(onPublished),
                                     .onForegroundFollowingChanged = std::move(onForegroundFollowingChanged),
                                     .daemonSummaries = daemonSummaries };
}

void SessionHost::refreshStatusLine(HostedSession& session)
{
    auto& terminal = session.terminal();
    auto const guard = std::lock_guard { terminal };
    terminal.refreshIndicatorStatusLine();
}

void SessionHost::extensionFramePublished(SessionId session)
{
    auto const hosted = _sessions.find(session.value);
    // Repainted for a client to be sent; one attaching later is handed the row current (subscribeStream).
    if (hosted == _sessions.end() || !hasScreenMirrors())
        return;
    refreshStatusLine(*hosted->second);
    fanOutStream(&SessionStreamEvents::sessionScreenUpdated, session);
}

void SessionHost::extensionsReplaced(SessionId session)
{
    auto const hosted = _sessions.find(session.value);
    if (hosted == _sessions.end())
        return;
    hosted->second->forgetForegroundFollowing();
    {
        auto& terminal = hosted->second->terminal();
        auto const guard = std::lock_guard { terminal };
        terminal.statusLineExtensionsReplaced();
        terminal.refreshIndicatorStatusLine();
    }
    // The extensions replaced retire their engines from their lanes.
    scheduleRetiredRelease();
    // What the new ones follow decides whether the hosted programs are asked who runs in the foreground.
    armForegroundPoll();
    fanOutStream(&SessionStreamEvents::sessionScreenUpdated, session);
}

void SessionHost::offerPermission(SessionId session, proto::PermissionRequest request)
{
    // Asked once per installed extension and manifest, however many of its calls, panes or clients run
    // into it; and not at all once answered, which another session's prompt may have done meanwhile.
    auto const sameQuestion = [&](proto::PermissionRequest const& open) {
        return open.hostId == request.hostId && open.digest == request.digest;
    };
    if (_extensions->lookup(request.hostId, request.digest) != GrantState::Pending
        || std::ranges::any_of(_pendingPermissions, sameQuestion))
        return;
    request.session = session.value;
    sessionLog()("session {}: an extension asks to run its commands ({} declared)",
                 session.value,
                 request.commands.size());
    _pendingPermissions.push_back(request);
    // Announced from the copy this keeps in hand rather than the one kept open: an observer may close the
    // question as it is told of it, and the list holding it with it.
    for (auto* observer: _streamSubscribers)
        observer->sessionPermissionRequested(session, request);
}

void SessionHost::answerPermission(std::string_view hostId, std::string_view digest, GrantState answer)
{
    if (!_extensions)
        return;
    // Only an open question is a client's to close: a peer may name any extension and digest.
    if (std::erase_if(_pendingPermissions,
                      [&](proto::PermissionRequest const& request) {
                          return request.hostId == hostId && request.digest == digest;
                      })
        == 0)
    {
        sessionLog()("ignoring an answer to no open permission request");
        return;
    }
    // A dismissal closes it as well, and records nothing: it is asked again when an extension next asks.
    if (answer != GrantState::Pending)
        _extensions->answer(hostId, digest, answer);
}

bool SessionHost::followsForegroundProcess() const noexcept
{
    return std::ranges::any_of(_sessions,
                               [](auto const& entry) { return entry.second->followsForegroundProcess(); });
}

bool SessionHost::followsProcessDirectory() const noexcept
{
    return std::ranges::any_of(_sessions,
                               [](auto const& entry) { return entry.second->followsProcessDirectory(); });
}

void SessionHost::armForegroundPoll()
{
    if ((_foregroundPoll && !_foregroundPoll->settled())
        || (!followsForegroundProcess() && !followsProcessDirectory()))
        return;
    _foregroundPoll.reset();
    _foregroundPoll.emplace(
        _loop, _loop.clock().now() + std::chrono::seconds { 1 }, &pollForegroundProcesses, this);
}

void SessionHost::pollForegroundProcesses(void* host)
{
    auto& self = *static_cast<SessionHost*>(host);
    auto unreported = std::vector<SessionId> {};
    for (auto const& [id, session]: self._sessions)
    {
        session->pollForegroundProcess();
        if (session->followsProcessDirectory())
            unreported.emplace_back(id);
    }
    // Told after the walk: a subscriber told of a directory may not change the sessions under it.
    for (auto const session: unreported)
        self.tellDirectoryIfMoved(session);
    // Re-armed from inside its own callback, which DeadlineTimer allows: it is settled before it is called.
    // Not while no extension follows the foreground process any more: a build that subscribes re-arms it.
    self._foregroundPoll.reset();
    self.armForegroundPoll();
}

std::optional<GitInfo> SessionHost::gitInfoOf(WorkspaceId workspace) const
{
    return _workspaceGit ? _workspaceGit->infoOf(workspace) : std::nullopt;
}

void SessionHost::refreshWorkspaceGit(WorkspaceId workspace)
{
    if (!_workspaceGit)
        return;
    auto const* found = _model.workspace(workspace);
    auto const* tab = found ? found->activeTab() : nullptr;
    auto const* pane = tab ? tab->activePane() : nullptr;
    if (pane == nullptr)
        return;
    if (auto directory = workingDirectoryOf(pane->session()))
    {
        _workspaceGit->refresh(workspace, *std::move(directory));
        // A workspace whose directory is known is looked up again on the poll from now on, window or not:
        // workspace.list states it to every client, and another daemon's switcher shows it.
        armWorkspaceGitPoll();
    }
}

void SessionHost::refreshAllWorkspaceGit()
{
    for (auto const index: std::views::iota(0, _model.workspaceCount()))
        refreshWorkspaceGit(_model.workspaceAt(index)->id());
}

void SessionHost::refreshWorkspaceGitOf(SessionId session)
{
    if (!_workspaceGit)
        return;
    for (auto const index: std::views::iota(0, _model.workspaceCount()))
    {
        auto const* workspace = _model.workspaceAt(index);
        auto const* tab = workspace->activeTab();
        auto const* pane = tab ? tab->activePane() : nullptr;
        if (pane != nullptr && pane->session() == session)
            refreshWorkspaceGit(workspace->id());
    }
}

void SessionHost::armWorkspaceGitPoll()
{
    if (!_workspaceGit || pollsWorkspaceGit() || _model.workspaceCount() == 0)
        return;
    _workspaceGitPoll.reset();
    _workspaceGitPoll.emplace(_loop, _loop.clock().now() + WorkspaceGitPollInterval, &pollWorkspaceGit, this);
}

void SessionHost::pollWorkspaceGit(void* host)
{
    auto& self = *static_cast<SessionHost*>(host);
    // Re-armed from inside its own callback, which DeadlineTimer allows: it is settled before it is called.
    self._workspaceGitPoll.reset();
    self.refreshAllWorkspaceGit();
    self.armWorkspaceGitPoll();
}

void SessionHost::armAnimationTick(SessionId session)
{
    auto const hosted = _sessions.find(session.value);
    if (hosted == _sessions.end())
        return;
    auto entry = _animationTicks.find(session.value);
    // The kitty deadline alone, never nextRender(): that carries the cursor and text blink and the status
    // line's minute too, which the daemon draws none of -- armed from it, an idle session would tick forever.
    auto const due = hosted->second->terminal().kittyAnimationDue();
    if (!due)
    {
        // Nothing on display plays any more.
        if (entry != _animationTicks.end())
            entry->second->timer.reset();
        return;
    }
    if (entry == _animationTicks.end())
        entry = _animationTicks.emplace(session.value, std::make_unique<AnimationTick>(this, session)).first;
    auto& tick = *entry->second;
    auto const deadline = tick.lastTick ? std::max(*due, *tick.lastTick + DaemonMinimumFrameInterval) : *due;
    // The terminal announces its deadline from many places, most of which move nothing: an armed timer stays,
    // unless the next frame is now due sooner. One due later finds nothing to advance, and re-arms.
    if (tick.isArmed() && tick.deadline <= deadline)
        return;
    tick.deadline = deadline;
    tick.timer.emplace(_loop, deadline, &animationTickExpired, &tick);
}

void SessionHost::animationTickExpired(void* tick)
{
    auto& self = *static_cast<AnimationTick*>(tick);
    auto& host = *self.host;
    // The entry is erased with its session, which disarms this timer; the lookup is the second guard.
    auto const hosted = host._sessions.find(self.session.value);
    if (hosted == host._sessions.end())
        return;
    // The loop's time, which the throttle measures. The terminal catches up from its own deadline, so the
    // frames a throttled tick skips are dropped, not queued: it lands on the frame that time shows, however
    // far behind it is, because whole loops are skipped arithmetically (KittyAnimation::advance).
    auto const now = host._loop.clock().now();
    auto& terminal = hosted->second->terminal();
    // A deadline that moved later since this was armed leaves nothing to advance, nor a tick to throttle by.
    if (auto const due = terminal.kittyAnimationDue(); due && *due <= now)
    {
        self.lastTick = now;
        // With no lock held: tick() takes the terminal's own, and raises kittyFrameAdvanced() -- which the
        // session hears as screenUpdated(), what reaches every client -- once it released it, when a frame
        // advanced.
        terminal.tick(now);
    }
    // Re-armed from inside its own callback, which DeadlineTimer allows: it is settled before it is called.
    host.armAnimationTick(self.session);
}

bool SessionHost::ticksKittyAnimations(SessionId session) const noexcept
{
    auto const it = _animationTicks.find(session.value);
    return it != _animationTicks.end() && it->second->isArmed();
}

void SessionHost::scheduleRetiredRelease()
{
    if (!_extensions || (_retiredRelease && !_retiredRelease->settled()))
        return;
    _retiredRelease.reset();
    _retiredRelease.emplace(_loop, _loop.clock().now() + std::chrono::seconds { 1 }, &releaseRetired, this);
}

void SessionHost::releaseRetired(void* host)
{
    static_cast<SessionHost*>(host)->_extensions->releaseRetired();
}

// ---------------------------------------------------------------------------
// ModelEvents fan-out

// Each override forwards to every subscriber via fanOut; the layout-shape-changing
// events use fanOutAfterReproject so PTY sizes are brought in line BEFORE observers
// project the new layout (what they advertise is what the shells experience).

void SessionHost::bindUnnamed(TabId tab)
{
    if (!_objects.uuidOf(tab))
        _objects.bind(tab, _objects.mint());
}

void SessionHost::mirrorTabName(ObjectRef const& ref, std::string_view name)
{
    if (ref.kind != ObjectKind::Tab)
        return;
    if (auto const handle = _objects.find(ref))
        _model.setTabName(std::get<TabId>(*handle), std::string { name });
}

void SessionHost::restoreTabNames(vtworkspace::WorkspaceTreeState const& tree)
{
    for (auto const& workspace: tree.workspaces)
        for (auto const& tab: workspace.tabs)
        {
            auto const uuid = _objects.uuidOf(tab.id);
            if (!uuid)
                continue;
            auto const ref = ObjectRef { .kind = ObjectKind::Tab, .uuid = *uuid };
            // compat(0.9.0): an older image's tab carries its name as a title.
            auto name = std::string { vtworkspace::restoredTabName(_objects.nameOf(ref), tab.view.title) };
            // The registry was restored before the model held the tab, so its mirror missed it.
            _objects.setName(ref, name);
            _model.setTabName(tab.id, std::move(name));
        }
}

void SessionHost::tabAdded(WorkspaceId workspace, TabId tab, int index)
{
    // Named before the fan-out, so an observer told of the tab can already look its UUID up.
    if (_stagedTab)
    {
        _objects.bind(tab, _stagedTab->uuid);
        _objects.setName(ObjectRef { ObjectKind::Tab, _stagedTab->uuid }, _stagedTab->name);
        _stagedTab.reset();
    }
    // A tab a move made (a pane extracted into a tab of its own) was named by no creation path; every
    // workspace was, a move's own included (MoveWorkspaceHooks).
    bindUnnamed(tab);
    // Re-fitted first: the pane may come from a split and be half the size its new tab gives it.
    reprojectTab(tab);
    fanOut(&vtworkspace::ModelEvents::tabAdded, workspace, tab, index);
}

void SessionHost::tabClosed(WorkspaceId workspace, TabId tab, int index)
{
    fanOut(&vtworkspace::ModelEvents::tabClosed, workspace, tab, index);
    // Forgotten after the fan-out, so an observer told of the close can still name the tab.
    _objects.forget(tab);
}

void SessionHost::tabMoved(WorkspaceId workspace, TabId tab, int fromIndex, int toIndex)
{
    fanOut(&vtworkspace::ModelEvents::tabMoved, workspace, tab, fromIndex, toIndex);
}

void SessionHost::workspaceMoved(WorkspaceId workspace, int fromIndex, int toIndex)
{
    fanOut(&vtworkspace::ModelEvents::workspaceMoved, workspace, fromIndex, toIndex);
}

void SessionHost::workspaceRemoved(WorkspaceId workspace, int index)
{
    fanOut(&vtworkspace::ModelEvents::workspaceRemoved, workspace, index);
}

void SessionHost::workspaceColorChanged(WorkspaceId workspace)
{
    fanOut(&vtworkspace::ModelEvents::workspaceColorChanged, workspace);
}

void SessionHost::tabAboutToBeMovedToWorkspace(WorkspaceId from, int fromIndex, WorkspaceId to, int toIndex)
{
    fanOut(&vtworkspace::ModelEvents::tabAboutToBeMovedToWorkspace, from, fromIndex, to, toIndex);
}

void SessionHost::tabMovedToWorkspace(WorkspaceId from, TabId tab, int fromIndex, WorkspaceId to, int toIndex)
{
    // The tab lands in a workspace of another size: its shells are resized before observers advertise it.
    reprojectTab(tab);
    // A served tab is the dashboard of the workspace it is in now: its extension's next open there finds it.
    if (auto const* const moved = _model.findTab(tab); moved != nullptr && moved->rootPane() != nullptr)
        _served.sessionMoved(moved->rootPane()->session(), to);
    fanOut(&vtworkspace::ModelEvents::tabMovedToWorkspace, from, tab, fromIndex, to, toIndex);
}

void SessionHost::activeTabChanged(WorkspaceId workspace, TabId tab, int index)
{
    refreshWorkspaceGit(workspace);
    fanOut(&vtworkspace::ModelEvents::activeTabChanged, workspace, tab, index);
}

void SessionHost::paneSplit(TabId tab, PaneId splitNode, PaneId newLeaf)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneSplit, tab, splitNode, newLeaf);
}

void SessionHost::paneClosed(TabId tab, PaneId closed, PaneId survivor)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneClosed, tab, closed, survivor);
}

void SessionHost::activePaneChanged(TabId tab, PaneId leaf)
{
    for (auto const index: std::views::iota(0, _model.workspaceCount()))
        if (auto const* active = _model.workspaceAt(index)->activeTab();
            active != nullptr && active->id() == tab)
            refreshWorkspaceGit(_model.workspaceAt(index)->id());
    fanOut(&vtworkspace::ModelEvents::activePaneChanged, tab, leaf);
}

void SessionHost::paneRatioChanged(TabId tab, PaneId splitNode, double ratio)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneRatioChanged, tab, splitNode, ratio);
}

void SessionHost::tabTitleChanged(TabId tab)
{
    fanOut(&vtworkspace::ModelEvents::tabTitleChanged, tab);
}

void SessionHost::tabColorChanged(TabId tab)
{
    fanOut(&vtworkspace::ModelEvents::tabColorChanged, tab);
}

void SessionHost::paneOrientationChanged(TabId tab, PaneId splitNode, SplitState state)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneOrientationChanged, tab, splitNode, state);
}

void SessionHost::paneSwapped(TabId tab, PaneId a, PaneId b)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneSwapped, tab, a, b);
}

void SessionHost::paneZoomChanged(TabId tab, std::optional<PaneId> zoomedLeaf)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneZoomChanged, tab, zoomedLeaf);
}

void SessionHost::paneTreeRestructured(TabId tab)
{
    fanOutAfterReproject(&vtworkspace::ModelEvents::paneTreeRestructured, tab);
}

} // namespace vthost
