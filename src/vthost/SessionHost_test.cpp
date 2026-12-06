// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/core/TerminalContext.hpp>
#include <vtbackend/graphics/PngDecoding.hpp>
#include <vtbackend/screen/LocalTime.hpp>
#include <vtbackend/screen/TerminalClocks.hpp>
#include <vtbackend/shell/CommandBlock.hpp>
#include <vtbackend/testing/InMemoryGitFileSystem.hpp>
#include <vtbackend/testing/MockTerm.hpp>
#include <vtbackend/testing/PngSamples.hpp>
#include <vtbackend/testing/TestHelpers.hpp>

#include <vtpty/ChildProcess.hpp>
#include <vtpty/MockPty.hpp>
#ifndef _WIN32
    #include <vtpty/Process.hpp>
    #include <vtpty/ProcessPlacement.hpp>
    #include <vtpty/Pty.hpp>
    #include <vtpty/UnixPty.hpp>
    #include <vtpty/test/ProcessTesting.hpp>
    #include <vtpty/test/PtyReading.hpp>

    #include <sys/stat.h>

    #include <unistd.h>
#endif

#include <crispy/BufferObject.hpp>

#include <core/Base64.hpp>
#include <core/async/Task.hpp>
#include <core/async/testing/ManualExecutor.hpp>
#include <core/log/LogSink.hpp>
#include <core/net/EventLoop.hpp>
#include <core/net/IoBackend.hpp>
#include <core/net/testing/CoroTestSupport.hpp>
#include <core/net/testing/ScriptedBackend.hpp>
#include <core/platform/Clock.hpp>
#include <core/platform/NativeFileSystem.hpp>
#include <core/platform/testing/InMemoryFileSystem.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <vtcontrol/ObjectRef.hpp>
#include <vtcontrol/testing/SequentialUuidSource.hpp>

#ifdef CONTOUR_EXTENSIONS
    #include <vtextension/testing/TestModules.hpp>
    #include <vtextension/wasm/DefaultBackend.hpp>
    #include <vtextension/wasm/WasmRuntime.hpp>
    #include <vthost/DaemonExtensions.hpp>
    #include <vthost/control/ControlService.hpp>
    #include <vthost/testing/GatedFileSystem.hpp>
#endif
#include <vthost/ConfigReload.hpp>
#include <vthost/DaemonBinary.hpp>
#include <vthost/HostedShell.hpp>
#include <vthost/ObjectRegistry.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/TappingPty.hpp>
#include <vthost/ViewRouting.hpp>
#include <vthost/testing/FakeExtensionHosting.hpp>
#include <vthost/testing/FakeProfileCatalog.hpp>
#include <vthost/testing/TestHelpers.hpp>
#include <vtworkspace/LayoutTree.hpp>
#include <vtworkspace/Pane.hpp>
#include <vtworkspace/Tab.hpp>

using vthost::SessionHost;
using vthost::testing::eventually;
using vthost::testing::occurrences;
using vtworkspace::SplitState;

namespace
{

/// Records every fanned-out model event so tests can assert what subscribers saw.
struct RecordingEvents final: vtworkspace::ModelEvents
{
    std::vector<std::string> log;

    void tabAdded(vtworkspace::WorkspaceId, vtworkspace::TabId, int index) override
    {
        log.push_back(std::format("tabAdded:{}", index));
    }
    void tabClosed(vtworkspace::WorkspaceId, vtworkspace::TabId, int index) override
    {
        log.push_back(std::format("tabClosed:{}", index));
    }
    void tabMoved(vtworkspace::WorkspaceId, vtworkspace::TabId, int from, int to) override
    {
        log.push_back(std::format("tabMoved:{}->{}", from, to));
    }
    void activeTabChanged(vtworkspace::WorkspaceId, vtworkspace::TabId, int index) override
    {
        log.push_back(std::format("activeTabChanged:{}", index));
    }
    void paneSplit(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override
    {
        log.emplace_back("paneSplit");
    }
    void paneClosed(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override
    {
        log.emplace_back("paneClosed");
    }
    void activePaneChanged(vtworkspace::TabId, vtworkspace::PaneId) override
    {
        log.emplace_back("activePaneChanged");
    }
    void paneRatioChanged(vtworkspace::TabId, vtworkspace::PaneId, double) override
    {
        log.emplace_back("paneRatioChanged");
    }
    void tabAboutToBeMovedToWorkspace(vtworkspace::WorkspaceId, int, vtworkspace::WorkspaceId, int) override
    {
        log.emplace_back("tabAboutToBeMovedToWorkspace");
    }
    void tabMovedToWorkspace(
        vtworkspace::WorkspaceId, vtworkspace::TabId, int, vtworkspace::WorkspaceId, int) override
    {
        log.emplace_back("tabMovedToWorkspace");
    }
    void tabTitleChanged(vtworkspace::TabId) override { log.emplace_back("tabTitleChanged"); }
    void tabColorChanged(vtworkspace::TabId) override { log.emplace_back("tabColorChanged"); }

    [[nodiscard]] bool saw(std::string_view needle) const
    {
        return std::ranges::any_of(log, [&](auto const& entry) { return entry.starts_with(needle); });
    }
};

/// A PTY whose read BLOCKS, the way a real one does — MockPty answers every read immediately, so it
/// cannot exercise a teardown that has to interrupt a blocked reader.
///
/// It reproduces the two behaviours of `vtpty::UnixPty` that matter here: a read with no timeout
/// parks until `wakeupReader()`, and a read on a CLOSED device reports `EAGAIN` rather than EOF (the
/// selector is empty, so it parks on the break pipe). `EAGAIN` is what `Terminal::processInputOnce`
/// answers with "retry", which is how a pump with no timeout can park forever.
class BlockingPty final: public vtpty::Pty
{
  public:
    explicit BlockingPty(vtbackend::PageSize size) noexcept: _size(size) {}

    [[nodiscard]] vtpty::StartResult start() override { return vtpty::StartOutcome {}; }
    [[nodiscard]] vtpty::PtySlave& slave() noexcept override { return _slave; }
    void close() override
    {
        {
            auto const lock = std::lock_guard { _mutex };
            _closed = true;
        }
        wakeupReader();
    }
    [[nodiscard]] bool isClosed() const noexcept override
    {
        auto const lock = std::lock_guard { _mutex };
        return _closed;
    }
    void wakeupReader() override
    {
        {
            auto const lock = std::lock_guard { _mutex };
            _wakeups += 1;
            _wakeupCalls += 1;
        }
        _wake.notify_all();
    }

    [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& /*storage*/,
                                                 std::optional<std::chrono::milliseconds> timeout,
                                                 size_t /*size*/) override
    {
        auto lock = std::unique_lock { _mutex };
        _reads += 1;
        auto const woken = [this] {
            return _wakeups > 0;
        };
        if (timeout)
            std::ignore = _wake.wait_for(lock, *timeout, woken);
        else
            _wake.wait(lock, woken); // no timeout: parks until a wakeup, exactly like the real thing
        if (_wakeups > 0)
            _wakeups -= 1;
        errno = EAGAIN; // never EOF — a closed device still reports "retry"
        return std::nullopt;
    }

    [[nodiscard]] int write(std::string_view data) override { return static_cast<int>(data.size()); }
    [[nodiscard]] vtpty::PageSize pageSize() const noexcept override { return _size; }
    void resizeScreen(vtpty::PageSize size, std::optional<vtpty::ImageSize>) override { _size = size; }
    void waitForClosed() override
    {
        auto lock = std::unique_lock { _mutex };
        _wake.wait(lock, [this] { return _closed; });
    }

    /// How many reads the pump issued — proof it really parked rather than spinning.
    [[nodiscard]] int reads() const
    {
        auto const lock = std::lock_guard { _mutex };
        return _reads;
    }

    /// How often wakeupReader() was called, consumed or not.
    [[nodiscard]] int wakeupCalls() const
    {
        auto const lock = std::lock_guard { _mutex };
        return _wakeupCalls;
    }

  private:
    mutable std::mutex _mutex;
    std::condition_variable _wake;
    vtpty::PtySlaveDummy _slave;
    vtpty::PageSize _size;
    bool _closed = false;
    int _wakeups = 0;
    int _wakeupCalls = 0;
    int _reads = 0;
};

/// A PTY whose program prints @p output, then waits until it exits (EOF) or the host closes the device.
///
/// What tells a process that exited by itself from a close the host asked for: the first reads EOF, the
/// second reads `EAGAIN` on a closed device, as `BlockingPty` documents of the real thing.
class ExitingPty final: public vtpty::Pty
{
  public:
    ExitingPty(vtbackend::PageSize size, std::string output): _size(size), _output(std::move(output)) {}

    [[nodiscard]] vtpty::StartResult start() override { return vtpty::StartOutcome {}; }
    [[nodiscard]] vtpty::PtySlave& slave() noexcept override { return _slave; }
    void close() override
    {
        {
            auto const lock = std::lock_guard { _mutex };
            _closed = true;
        }
        _wake.notify_all();
    }
    [[nodiscard]] bool isClosed() const noexcept override
    {
        auto const lock = std::lock_guard { _mutex };
        return _closed;
    }
    /// Kept until a read consumes it, as a real PTY's wakeup is: one that arrives before the read waits is
    /// not lost.
    void wakeupReader() override
    {
        {
            auto const lock = std::lock_guard { _mutex };
            _wakeups += 1;
        }
        _wake.notify_all();
    }

    /// The program exits: the next read reports EOF.
    void exitProcess()
    {
        {
            auto const lock = std::lock_guard { _mutex };
            _exited = true;
        }
        _wake.notify_all();
    }

    [[nodiscard]] std::optional<ReadResult> read(crispy::BufferObject<char>& storage,
                                                 std::optional<std::chrono::milliseconds> timeout,
                                                 size_t /*size*/) override
    {
        auto lock = std::unique_lock { _mutex };
        if (!_output.empty())
        {
            auto const pooled = storage.writeAtEnd(_output);
            _output.clear();
            return ReadResult { .data = std::string_view(pooled.data(), pooled.size()),
                                .fromStdoutFastPipe = false };
        }
        // The timeout is honoured: the parser reads ahead with a zero one while another thread holds
        // the terminal, and a read that blocked there would park the pump before it parsed anything.
        auto const ended = [this] {
            return _exited || _closed || _wakeups > 0;
        };
        if (timeout)
            std::ignore = _wake.wait_for(lock, *timeout, ended);
        else
            _wake.wait(lock, ended);
        if (_wakeups > 0)
            _wakeups -= 1;
        errno = _exited ? EIO : EAGAIN;
        return std::nullopt;
    }

    [[nodiscard]] int write(std::string_view data) override
    {
        auto const lock = std::lock_guard { _mutex };
        _written += data;
        return static_cast<int>(data.size());
    }

    /// What was written to the program: the terminal's replies.
    [[nodiscard]] std::string written() const
    {
        auto const lock = std::lock_guard { _mutex };
        return _written;
    }
    [[nodiscard]] vtpty::PageSize pageSize() const noexcept override { return _size; }
    void resizeScreen(vtpty::PageSize size, std::optional<vtpty::ImageSize>) override { _size = size; }
    void waitForClosed() override
    {
        auto lock = std::unique_lock { _mutex };
        _wake.wait(lock, [this] { return _closed; });
    }

  private:
    mutable std::mutex _mutex;
    std::condition_variable _wake;
    vtpty::PtySlaveDummy _slave;
    vtpty::PageSize _size;
    std::string _output;
    std::string _written;
    bool _closed = false;
    bool _exited = false;
    int _wakeups = 0;
};

/// Stands in for one attached client. The client-area registry is keyed by stream observer, so a
/// test that reports an area has to be somebody — and these tests are about what the host does with
/// the report, not about who made it.
struct StubClient final: vthost::SessionStreamEvents
{
    void sessionResized(vtworkspace::SessionId session) override { ++resizesHeard[session.value]; }
    [[nodiscard]] bool followsDaemon() const noexcept override { return true; }

    /// How often it was told each session's grid moved.
    std::map<uint64_t, int> resizesHeard;
};

/// @return A grid of @p columns by @p lines cells.
[[nodiscard]] vtpty::PageSize cells(int columns, int lines)
{
    return vtpty::PageSize { .lines = vtpty::LineCount(lines), .columns = vtpty::ColumnCount(columns) };
}

/// A single-pane tab whose leaf runs @p command — the shape most of the new tests build on.
[[nodiscard]] vtworkspace::LayoutTab leafTab(std::string command)
{
    auto tab = vtworkspace::LayoutTab {};
    tab.root.command = std::move(command);
    return tab;
}

/// A host over MockPty sessions with pump threads disabled (tests drive the
/// model on the calling thread, which stands in for the loop thread).
struct HostHarness
{
    /// @param sizePolicy How the host resolves one client area from several reports.
    /// @param hostIdentity The machine the host says it runs on.
    explicit HostHarness(vthost::ClientSizePolicy sizePolicy = vthost::ClientSizePolicy::Latest,
                         vtbackend::HostIdentity hostIdentity = {}):
        policy { sizePolicy }, identity { std::move(hostIdentity) }
    {
        host.subscribe(&recorder);
    }

    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    RecordingEvents recorder;
    StubClient client;
    StubClient otherClient;           ///< For the multi-client policy cases.
    vthost::ClientSizePolicy policy;  // set by the constructor, before `host` reads it
    vtbackend::HostIdentity identity; // set by the constructor, before `host` reads it
    /// The override every spawn was given, in spawn order (an absent one as an empty shell).
    std::vector<vtpty::Process::ExecInfo> seen;
    SessionHost host {
        loop,
        [this](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const& spawn) {
            seen.push_back(spawn.value_or(vtpty::Process::ExecInfo {}));
            return std::make_unique<vtpty::MockPty>(size);
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                    .sizePolicy = policy,
                                    .startupLayout = vtworkspace::Layout {},
                                    .identity = identity,
                                    .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() }
    };
};

/// @param count Which identifier of a `SequentialUuidSource` (1-based).
/// @return That identifier.
[[nodiscard]] vtcontrol::Uuid seq(unsigned count)
{
    return *vtcontrol::parseUuid(std::format("00000000-0000-7000-8000-{:012x}", count));
}

/// @param kind What the id names.
/// @param count Which identifier of a `SequentialUuidSource`.
/// @return Its reference as the environment spells it, e.g. `pane:00000000-...-000000000002`.
[[nodiscard]] std::string ref(vtcontrol::ObjectKind kind, unsigned count)
{
    return vtcontrol::toString(vtcontrol::ObjectRef { kind, seq(count) });
}

} // namespace

namespace
{
/// A stand-in for an attached client that selects the workspace it is given.
class SelectingClient final: public vthost::SessionStreamEvents
{
  public:
    [[nodiscard]] uint64_t selectedWorkspace() const noexcept override { return selected; }

    [[nodiscard]] vthost::ConnectionId connectionId() const override { return id; }

    [[nodiscard]] bool followsDaemon() const noexcept override { return follows == Follows::Yes; }

    uint64_t selected = 0; ///< The workspace it selects.
    vthost::ConnectionId id {};
    /// Whether it shares Capability::DaemonFollow, as a GUI window does.
    enum class Follows : uint8_t
    {
        No = 0,
        Yes,
    };
    Follows follows = Follows::Yes;
};
} // namespace

TEST_CASE("a workspace is Shown while some connection selects it, and Hidden otherwise",
          "[vthost][host][visibility]")
{
    using vthost::WorkspaceVisibility;
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const workspace = h.host.workspaceId().value;
    CHECK(h.host.visibility(workspace) == WorkspaceVisibility::Hidden);

    auto first = SelectingClient {};
    auto second = SelectingClient {};
    first.selected = workspace;
    second.selected = workspace;
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);
    CHECK(h.host.visibility(workspace) == WorkspaceVisibility::Shown);

    // One window moving on leaves it shown by the other; the last one leaving hides it.
    first.selected = workspace + 1;
    CHECK(h.host.visibility(workspace) == WorkspaceVisibility::Shown);
    h.host.noteClientDetached(&second, vthost::DetachKind::Dropped);
    CHECK(h.host.visibility(workspace) == WorkspaceVisibility::Hidden);
    CHECK(h.host.visibility(workspace + 1) == WorkspaceVisibility::Shown);
    h.host.noteClientDetached(&first, vthost::DetachKind::Dropped);
}

TEST_CASE("a workspace whose window's connection dropped stays shown to an attach for the reconnect grace",
          "[vthost][host][visibility]")
{
    using vthost::WorkspaceVisibility;
    constexpr auto Grace = std::chrono::milliseconds { 2000 };
    auto clock = core::platform::ManualClock {};
    auto wall = core::platform::ManualWallClock {};
    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vtpty::MockPty>(size);
                       },
                       vtbackend::Settings {},
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig {
                           .pumping = vthost::SessionPumping::Manual,
                           .clocks =
                               vtbackend::TerminalClocks { .steady = clock,
                                                           .wall = wall,
                                                           .localTime = &vtbackend::fixedOffsetLocalTime<> },
                           .reconnectGrace = Grace } };
    REQUIRE(host.createTab() != nullptr);
    auto const workspace = host.workspaceId().value;

    auto window = SelectingClient {};
    window.selected = workspace;
    host.noteClientAttached(&window);
    host.noteClientDetached(&window, vthost::DetachKind::Dropped);

    // Nobody shows it, but its window is reconnecting: a new window must not take it.
    CHECK(host.visibility(workspace) == WorkspaceVisibility::Hidden);
    CHECK(host.shownForAttach().contains(workspace));
    clock.advance(Grace - std::chrono::milliseconds { 1 });
    CHECK(host.shownForAttach().contains(workspace));

    // The window drops again after reconnecting: the grace runs from that drop, and is kept once.
    host.noteClientAttached(&window);
    host.noteClientDetached(&window, vthost::DetachKind::Dropped);
    clock.advance(Grace - std::chrono::milliseconds { 1 });
    CHECK(host.shownForAttach().contains(workspace));
    clock.advance(std::chrono::milliseconds { 1 });
    CHECK_FALSE(host.shownForAttach().contains(workspace));
}

TEST_CASE("a workspace is stamped as left when its connection selects another or detaches",
          "[vthost][host][left-at]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const a = h.host.workspaceId().value;
    auto const* created = h.host.createWorkspace();
    REQUIRE(created != nullptr);
    auto const b = created->id().value;
    CHECK(h.host.leftAt(a) == 0);

    auto window = SelectingClient {};
    window.selected = a;
    h.host.noteClientAttached(&window);
    CHECK(h.host.leftAt(a) == 0);

    // Switching away leaves the old workspace, not the new one.
    window.selected = b;
    h.host.noteSelected(window);
    auto const leftA = h.host.leftAt(a);
    CHECK(leftA > 0);
    CHECK(h.host.leftAt(b) == 0);

    // Selecting the same workspace again leaves nothing.
    h.host.noteSelected(window);
    CHECK(h.host.leftAt(a) == leftA);
    CHECK(h.host.leftAt(b) == 0);

    h.host.noteClientDetached(&window, vthost::DetachKind::Closed);
    CHECK(h.host.leftAt(b) > leftA);
    CHECK(h.host.leftAt(a) == leftA);
}

TEST_CASE("a workspace two windows show is stamped again when the last one leaves", "[vthost][host][left-at]")
{
    using vthost::WorkspaceVisibility;
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const a = h.host.workspaceId().value;

    auto first = SelectingClient {};
    auto second = SelectingClient {};
    first.selected = a;
    second.selected = a;
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);

    h.host.noteClientDetached(&first, vthost::DetachKind::Closed);
    auto const firstLeft = h.host.leftAt(a);
    CHECK(firstLeft > 0);
    CHECK(h.host.visibility(a) == WorkspaceVisibility::Shown);

    h.host.noteClientDetached(&second, vthost::DetachKind::Closed);
    CHECK(h.host.leftAt(a) > firstLeft);
    CHECK(h.host.visibility(a) == WorkspaceVisibility::Hidden);
}

TEST_CASE("a dropped window's workspace carries the drop as its stamp, held for the grace",
          "[vthost][host][left-at]")
{
    constexpr auto Grace = std::chrono::milliseconds { 2000 };
    auto clock = core::platform::ManualClock {};
    auto wall = core::platform::ManualWallClock {};
    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vtpty::MockPty>(size);
                       },
                       vtbackend::Settings {},
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig {
                           .pumping = vthost::SessionPumping::Manual,
                           .clocks =
                               vtbackend::TerminalClocks { .steady = clock,
                                                           .wall = wall,
                                                           .localTime = &vtbackend::fixedOffsetLocalTime<> },
                           .reconnectGrace = Grace } };
    REQUIRE(host.createTab() != nullptr);
    auto const a = host.workspaceId().value;
    auto const* created = host.createWorkspace();
    REQUIRE(created != nullptr);
    auto const b = created->id().value;

    // B is left first, by a window that closed.
    auto other = SelectingClient {};
    other.selected = b;
    host.noteClientAttached(&other);
    host.noteClientDetached(&other, vthost::DetachKind::Closed);

    // A's window drops: A is the more recently left, yet held from an attach for the grace.
    auto window = SelectingClient {};
    window.selected = a;
    host.noteClientAttached(&window);
    host.noteClientDetached(&window, vthost::DetachKind::Dropped);
    auto const leftA = host.leftAt(a);
    CHECK(leftA > host.leftAt(b));
    CHECK(host.shownForAttach().contains(a));

    clock.advance(Grace);
    CHECK_FALSE(host.shownForAttach().contains(a));
    CHECK(host.leftAt(a) == leftA);
}

TEST_CASE("a closed workspace forgets its stamp", "[vthost][host][left-at]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const a = h.host.workspaceId().value;
    auto const* created = h.host.createWorkspace();
    REQUIRE(created != nullptr);
    auto const b = created->id().value;

    auto window = SelectingClient {};
    window.selected = b;
    h.host.noteClientAttached(&window);
    window.selected = a;
    h.host.noteSelected(window);
    REQUIRE(h.host.leftAt(b) > 0);

    REQUIRE(h.host.closeWorkspace(vtworkspace::WorkspaceId { b }).has_value());
    CHECK(h.host.leftAt(b) == 0);
    h.host.noteClientDetached(&window, vthost::DetachKind::Closed);
}

TEST_CASE("a workspace whose window closed on purpose is offered to the very next attach",
          "[vthost][host][visibility]")
{
    using vthost::DetachKind;
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const workspace = h.host.workspaceId().value;

    auto closing = SelectingClient {};
    closing.selected = workspace;
    h.host.noteClientAttached(&closing);
    h.host.noteClientDetached(&closing, DetachKind::Closed);
    CHECK_FALSE(h.host.shownForAttach().contains(workspace));

    // A drop with no word before it is a window reconnecting.
    auto dropped = SelectingClient {};
    dropped.selected = workspace;
    h.host.noteClientAttached(&dropped);
    h.host.noteClientDetached(&dropped, DetachKind::Dropped);
    CHECK(h.host.shownForAttach().contains(workspace));
}

TEST_CASE("a window that dropped, resumed and then closed on purpose leaves its workspace free at once",
          "[vthost][host][visibility]")
{
    using vthost::DetachKind;
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const workspace = h.host.workspaceId().value;

    auto window = SelectingClient {};
    window.selected = workspace;
    h.host.noteClientAttached(&window);
    h.host.noteClientDetached(&window, DetachKind::Dropped);
    REQUIRE(h.host.shownForAttach().contains(workspace)); // held for the reconnect

    // It reconnects within the grace, then says goodbye: the earlier hold must not outlive that word.
    h.host.noteClientAttached(&window);
    h.host.noteClientDetached(&window, DetachKind::Closed);
    CHECK_FALSE(h.host.shownForAttach().contains(workspace));
}

TEST_CASE("the reconnect hold outlasts the backoff ceiling by the time an attempt takes to attach",
          "[vthost][host][visibility]")
{
    using vthost::proto::HandshakeDeadline;
    using vthost::proto::ReconnectCeiling;
    using vthost::proto::ReconnectGrace;
    STATIC_CHECK(ReconnectGrace == ReconnectCeiling + HandshakeDeadline);

    auto clock = core::platform::ManualClock {};
    auto wall = core::platform::ManualWallClock {};
    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    // The default grace: nothing states one.
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vtpty::MockPty>(size);
                       },
                       vtbackend::Settings {},
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                   .clocks = vtbackend::TerminalClocks {
                                                       .steady = clock,
                                                       .wall = wall,
                                                       .localTime = &vtbackend::fixedOffsetLocalTime<> } } };
    REQUIRE(host.createTab() != nullptr);
    auto const workspace = host.workspaceId().value;
    auto window = SelectingClient {};
    window.selected = workspace;
    host.noteClientAttached(&window);
    host.noteClientDetached(&window, vthost::DetachKind::Dropped);

    // The last retry starts a ceiling after the drop and may take a whole handshake to attach.
    clock.advance(ReconnectCeiling + std::chrono::milliseconds { 1 });
    CHECK(host.shownForAttach().contains(workspace));
    clock.advance(HandshakeDeadline - std::chrono::milliseconds { 2 });
    CHECK(host.shownForAttach().contains(workspace));
    clock.advance(std::chrono::milliseconds { 1 });
    CHECK_FALSE(host.shownForAttach().contains(workspace));
}

TEST_CASE("a focus report bumps that connection's focus serial", "[vthost][host][focus]")
{
    auto h = HostHarness {};
    h.host.noteClientAttached(&h.client);
    h.host.noteClientAttached(&h.otherClient);
    auto const serialOf = [&](StubClient const& client) {
        auto const views = h.host.connectionViews();
        return views[&client == &h.client ? 0 : 1].focusSerial;
    };
    REQUIRE(serialOf(h.client) == 0);
    REQUIRE(serialOf(h.otherClient) == 0);

    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Focused);
    auto const first = serialOf(h.client);
    CHECK(first > 0);
    CHECK(serialOf(h.otherClient) == 0);

    h.host.noteFocus(h.otherClient, vthost::proto::WindowFocus::Focused);
    CHECK(serialOf(h.otherClient) > first);

    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Unfocused);
    CHECK(serialOf(h.client) == first);
}

TEST_CASE("a focus report that restates a window's focus takes no role from a window focused since",
          "[vthost][host][focus]")
{
    // A focused window restates its focus whenever the panes it shows change. Such a report, still on its way
    // over the window's own connection while the user focuses another window, is no focus move: it arrives
    // after the other window's and must not take the raise role back.
    auto h = HostHarness {};
    h.host.noteClientAttached(&h.client);
    h.host.noteClientAttached(&h.otherClient);
    auto const serialOf = [&](StubClient const& client) {
        auto const views = h.host.connectionViews();
        return views[&client == &h.client ? 0 : 1].focusSerial;
    };
    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Focused);
    h.host.noteFocus(h.otherClient, vthost::proto::WindowFocus::Focused);
    auto const other = serialOf(h.otherClient);
    REQUIRE(other > serialOf(h.client));

    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Focused);
    CHECK(serialOf(h.client) < other);

    // Focused again after losing it, the window is focused last.
    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Unfocused);
    h.host.noteFocus(h.client, vthost::proto::WindowFocus::Focused);
    CHECK(serialOf(h.client) > other);
}

TEST_CASE("connectionViews lists the attached clients in attach order with what each selects",
          "[vthost][host][selection]")
{
    auto h = HostHarness {};
    CHECK(h.host.connectionViews().empty());

    auto first = SelectingClient {};
    first.selected = 5;
    first.id = vthost::ConnectionId { .index = 1 };
    auto second = SelectingClient {};
    second.selected = 6;
    second.id = vthost::ConnectionId { .index = 2 };
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);
    auto const views = h.host.connectionViews();
    REQUIRE(views.size() == 2);
    CHECK(views[0].connection == first.id);
    CHECK(views[0].selected == 5);
    CHECK(views[1].connection == second.id);
    CHECK(views[1].selected == 6);

    h.host.noteClientDetached(&first, vthost::DetachKind::Dropped);
    REQUIRE(h.host.connectionViews().size() == 1);
    CHECK(h.host.connectionViews().front().connection == second.id);
    h.host.noteClientDetached(&second, vthost::DetachKind::Dropped);
}

TEST_CASE("a client that does not follow the daemon is in no view and never raises",
          "[vthost][host][selection]")
{
    auto h = HostHarness {};
    auto window = SelectingClient {};
    window.id = vthost::ConnectionId { .index = 1 };
    auto bench = SelectingClient {};
    bench.id = vthost::ConnectionId { .index = 2 };
    bench.follows = SelectingClient::Follows::No;
    h.host.noteClientAttached(&window);
    // Attached last, and never focused, it would have taken the role from the window.
    h.host.noteClientAttached(&bench);

    auto const views = h.host.connectionViews();
    REQUIRE(views.size() == 1);
    CHECK(views.front().connection == window.id);
    CHECK(h.host.raiseHolderNow() == std::optional { window.id });

    h.host.noteClientDetached(&bench, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("createTab seeds a backing session handed back by the allocator", "[vthost][host]")
{
    auto h = HostHarness {};

    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    REQUIRE(h.host.sessionCount() == 1);

    // The pane's session id is the pre-minted one, and it maps to a live terminal.
    auto const session = tab->rootPane()->session();
    REQUIRE(h.host.terminal(session) != nullptr);
    CHECK(h.recorder.saw("tabAdded"));
}

TEST_CASE("splitActivePane backs the new leaf with a fresh session", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);

    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);

    REQUIRE(tab->paneCount() == 2);
    REQUIRE(h.host.sessionCount() == 2);
    CHECK(h.recorder.saw("paneSplit"));

    // Both leaves resolve to distinct live terminals.
    auto* first = h.host.terminal(tab->rootPane()->first()->session());
    auto* second = h.host.terminal(tab->rootPane()->second()->session());
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    CHECK(first != second);
}

TEST_CASE("a refused split reaps the orphaned backing session", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    REQUIRE(h.host.sessionCount() == 1);

    h.host.splitActivePane(vtworkspace::TabId { 4711 }, SplitState::Vertical, 0.5);

    // The unknown tab refused the split; the pre-spawned session must not leak.
    CHECK(h.host.sessionCount() == 1);
    CHECK(tab->paneCount() == 1);
}

TEST_CASE("a session exit prunes its pane and keeps the sibling", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.splitActivePane(tab->id(), SplitState::Horizontal, 0.5);
    REQUIRE(h.host.sessionCount() == 2);

    auto const exited = tab->rootPane()->first()->session();
    auto const surviving = tab->rootPane()->second()->session();

    h.host.handleSessionExit(exited);

    CHECK(h.host.sessionCount() == 1);
    CHECK(h.host.terminal(exited) == nullptr);
    CHECK(h.host.terminal(surviving) != nullptr);
    CHECK(tab->paneCount() == 1);
    CHECK(h.recorder.saw("paneClosed"));
}

TEST_CASE("the last pane's session exit closes the whole tab", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();

    h.host.handleSessionExit(session);

    CHECK(h.host.sessionCount() == 0);
    CHECK(h.host.model().workspace(h.host.workspaceId())->tabCount() == 0);
    CHECK(h.recorder.saw("tabClosed"));
}

TEST_CASE("SessionHost.clientTypingUnblocksIntegrationStatus", "[vthost][host][programstatus]")
{
    auto clock = core::platform::ManualClock {};
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source, clock };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto const session = vthost::testing::newSession(host);
    auto* const terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);
    auto const block = [&] {
        std::ignore = terminal->applyIntegrationStatus(vtbackend::ProgramStatusRecord {
            .id = "claude-code",
            .state = vtbackend::ProgramState::Blocked,
            .kind = vtbackend::BlockedKind::Permission,
            .progress = std::nullopt,
            .app = {},
            .title = {},
            .message = {},
        });
    };
    auto const stateOfAgent = [&] {
        auto const guard = std::lock_guard { std::as_const(*terminal) };
        return terminal->programStatus().find("claude-code")->state;
    };

    block();
    REQUIRE(stateOfAgent() == vtbackend::ProgramState::Blocked);

    // The control API's own input (pane.send) is not a person answering.
    host.writeInput(session, "echo hi\n");
    CHECK(stateOfAgent() == vtbackend::ProgramState::Blocked);

    auto const client = vthost::ConnectionId { .endpoint = "native", .index = 1 };

    // Nor is what a window sends by itself: the focus report as its tab is switched to, a mouse report.
    host.writeInputFrom(session, "\x1b[I", client, vthost::proto::InputKind::Other);
    CHECK(stateOfAgent() == vtbackend::ProgramState::Blocked);
    host.writeInputFrom(session, "\x1b[<0;1;1M", client, vthost::proto::InputKind::Other);
    CHECK(stateOfAgent() == vtbackend::ProgramState::Blocked);

    // A client's user typing is.
    host.writeInputFrom(session, "y", client, vthost::proto::InputKind::Keyboard);
    CHECK(stateOfAgent() == vtbackend::ProgramState::Working);
}

TEST_CASE("writeInput stamps the session's last input on the loop clock", "[vthost][host][flush]")
{
    auto clock =
        core::platform::ManualClock { core::platform::SteadyTimePoint {} + std::chrono::seconds { 5 } };
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source, clock };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto const a = vthost::testing::newSession(host);
    auto const b = vthost::testing::newSession(host);

    CHECK_FALSE(host.lastInputAt(a).has_value());
    host.writeInput(a, "x");
    CHECK(host.lastInputAt(a) == clock.now());
    CHECK_FALSE(host.lastInputAt(b).has_value());
    CHECK_FALSE(host.lastInputAt(vtworkspace::SessionId { 999 }).has_value());

    // A later input moves the stamp; input for an unknown session stamps nothing.
    clock.advance(std::chrono::milliseconds { 7 });
    host.writeInput(a, "y");
    host.writeInput(vtworkspace::SessionId { 999 }, "z");
    CHECK(host.lastInputAt(a) == clock.now());
    CHECK_FALSE(host.lastInputAt(vtworkspace::SessionId { 999 }).has_value());

    host.handleSessionExit(a);
    CHECK_FALSE(host.lastInputAt(a).has_value());
}

TEST_CASE("an unsubscribed observer stops receiving events", "[vthost][host]")
{
    auto h = HostHarness {};
    h.host.unsubscribe(&h.recorder);

    REQUIRE(h.host.createTab() != nullptr);
    CHECK(h.recorder.log.empty());
}

TEST_CASE("applyClientSize reprojects the leaves onto the new client area", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);

    h.host.applyClientSize(
        &h.client,
        vtpty::PageSize { .lines = vtpty::LineCount(40), .columns = vtpty::ColumnCount(100) },
        std::nullopt);

    // The sole full-area leaf now spans the whole client width (columns are
    // unaffected by the status-line height, so this is exact).
    auto* terminal = h.host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    CHECK(terminal->totalPageSize().columns.value == 100);
}

TEST_CASE("a pane size reported for a session that ended meanwhile is no error", "[vthost][host]")
{
    // The client states a pane's grid on its own thread, and the session can end on the daemon while that
    // report is in flight: the report is stale, not malformed, and the client is told of the exit anyway.
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const ended = tab->rootPane()->second()->session();
    h.host.handleSessionExit(ended);
    REQUIRE(h.host.terminal(ended) == nullptr);

    auto errors = core::log::ScopedCapture { "error" };
    auto sessions = core::log::ScopedCapture { "vthost.session" };
    std::ignore = h.host.applyPaneSize(
        &h.client,
        ended,
        vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(40) },
        std::nullopt);
    CHECK_FALSE(errors.contains("applyPaneSize"));
    CHECK(sessions.contains(std::format("pane size for session {}", ended.value)));
}

TEST_CASE("a pane size reported for a session never minted stays an error", "[vthost][host]")
{
    // Only an id the host handed out and that ended is stale. Zero is never minted, and neither is any id
    // from the next one on: those name no session that ever existed, which is a defect of the sender.
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const live = tab->rootPane()->session();
    auto const never =
        std::array { vtworkspace::SessionId { 0 }, vtworkspace::SessionId { live.value + 1000 } };
    for (auto const session: never)
    {
        INFO("session " << session.value);
        auto errors = core::log::ScopedCapture { "error" };
        auto sessions = core::log::ScopedCapture { "vthost.session" };
        std::ignore = h.host.applyPaneSize(
            &h.client,
            session,
            vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(40) },
            std::nullopt);
        CHECK(errors.contains("applyPaneSize: unknown session"));
        CHECK_FALSE(sessions.contains("it ended"));
    }
}

TEST_CASE("applyPaneSize resizes one pane without disturbing the rest", "[vthost][host]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.applyClientSize(
        &h.client,
        vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(100) },
        std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    REQUIRE(h.host.sessionCount() == 2);

    auto const firstSession = tab->rootPane()->first()->session();
    auto const secondSession = tab->rootPane()->second()->session();
    // The projection of a 100-column area: 50 + one divider cell + 49.
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);
    REQUIRE(h.host.terminal(secondSession)->totalPageSize().columns.value == 49);

    // A client whose divider sits elsewhere than the 0.5 ratio reports what it renders.
    h.host.applyPaneSize(&h.client,
                         firstSession,
                         vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(70) },
                         std::nullopt);

    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);
    CHECK(h.host.terminal(secondSession)->totalPageSize().columns.value == 49); // untouched
    CHECK(h.host.pageSize().columns.value == 100);                              // the client area stands

    // An unknown session is ignored rather than fatal (a race with a session exit).
    h.host.applyPaneSize(&h.client,
                         vtworkspace::SessionId { 987654 },
                         vtpty::PageSize { .lines = vtpty::LineCount(1), .columns = vtpty::ColumnCount(1) },
                         std::nullopt);
    CHECK(h.host.sessionCount() == 2);
}

TEST_CASE("a re-projection discards per-pane refinements", "[vthost][host]")
{
    // The refinement is valid only for the tree it was measured on: any structural change
    // re-projects, and the client re-reports against the new shape.
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.applyClientSize(
        &h.client,
        vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(100) },
        std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    h.host.applyPaneSize(&h.client,
                         firstSession,
                         vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(70) },
                         std::nullopt);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);

    // A different area re-projects; an unchanged one would not (see the 2227 test below).
    h.host.applyClientSize(
        &h.client,
        vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(120) },
        std::nullopt);

    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 60);
}

TEST_CASE("a client reporting a different area forgets its pane refinements", "[vthost][host][size]")
{
    // The client lays its panes out anew under a new area and re-sends them: what it refined before
    // describes a layout it no longer renders, and must not come back with a later re-projection.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(100, 30), std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(70, 30), std::nullopt);

    // The resolved area stays (the other client is still the smallest), so nothing is re-projected -- but
    // the forgotten refinement was the pane's pick, so that one pane goes back to its projection at once
    // rather than at whatever re-projection comes next.
    h.client.resizesHeard.clear();
    CHECK(h.host.applyClientSize(&h.client, cells(120, 30), std::nullopt) == vthost::SizeChange::Applied);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);
    CHECK(h.client.resizesHeard.size() == 1);

    // Now the area becomes this client's: its refinement is gone, so the pane takes the projection.
    h.host.unsubscribeStream(&h.otherClient);

    CHECK(unbox<int>(h.host.pageSize().columns) == 120);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 60);

    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a structural change in one tab leaves another tab's refined panes alone", "[vthost][host][size]")
{
    // Every re-projection used to discard every refinement, so a split anywhere bounced every refined pane
    // of every tab through the ratio estimate and back once its client re-sent: two resizes per pane.
    auto h = HostHarness {};
    auto* first = h.host.createTab();
    REQUIRE(first != nullptr);
    auto const firstTab = first->id();
    h.host.subscribeStream(&h.client);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    h.host.splitActivePane(firstTab, SplitState::Vertical, 0.5);
    auto const refinedInFirst = h.host.model().findTab(firstTab)->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.client, refinedInFirst, cells(70, 30), std::nullopt);
    auto* second = h.host.createTab();
    REQUIRE(second != nullptr);
    auto const secondTab = second->id();
    h.host.splitActivePane(secondTab, SplitState::Vertical, 0.5);
    auto const refinedInSecond = h.host.model().findTab(secondTab)->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.client, refinedInSecond, cells(30, 30), std::nullopt);
    h.client.resizesHeard.clear();

    // A split in the second tab.
    h.host.splitActivePane(secondTab, SplitState::Horizontal, 0.5);

    CHECK(h.host.terminal(refinedInFirst)->totalPageSize().columns.value == 70);
    CHECK_FALSE(h.client.resizesHeard.contains(refinedInFirst.value));
    // The tab whose tree changed is re-projected: its refinement described the old tree.
    CHECK(h.host.terminal(refinedInSecond)->totalPageSize().columns.value == 50);

    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a re-projection resizes a zoomed pane once", "[vthost][host][size]")
{
    // The zoomed leaf fills the whole area: sizing it to its rect in the underlying layout first would
    // shrink and grow it in one call, two snapshots and two SIGWINCHes.
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const tabId = tab->id();
    h.host.subscribeStream(&h.client);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    h.host.splitActivePane(tabId, SplitState::Vertical, 0.5);
    h.host.model().toggleActivePaneZoom(tabId);
    auto const zoomed = h.host.model().findTab(tabId)->layoutRoot()->session();
    REQUIRE(h.host.terminal(zoomed)->totalPageSize().columns.value == 100);
    h.client.resizesHeard.clear();

    std::ignore = h.host.applyClientSize(&h.client, cells(120, 40), std::nullopt);

    CHECK(h.host.terminal(zoomed)->totalPageSize().columns.value == 120);
    CHECK(h.client.resizesHeard[zoomed.value] == 1);

    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("the client area is resolved from every attached client, by policy", "[vthost][host][size]")
{
    // One grid, several clients. Which size it is has to be a function of ALL the reports, or two
    // differently-sized clients take turns resizing every application on the daemon -- which is
    // what "the last ResizeRequest wins" meant in practice.
    auto const areaOf = [](SessionHost const& host) {
        return std::pair { unbox<int>(host.pageSize().columns), unbox<int>(host.pageSize().lines) };
    };
    auto const wide = vtpty::PageSize { .lines = vtpty::LineCount(20), .columns = vtpty::ColumnCount(200) };
    auto const tall = vtpty::PageSize { .lines = vtpty::LineCount(60), .columns = vtpty::ColumnCount(80) };

    SECTION("latest: the most recent report wins, whichever client made it")
    {
        auto h = HostHarness {}; // ClientSizePolicy::Latest is the default
        std::ignore = h.host.createTab();

        std::ignore = h.host.applyClientSize(&h.client, wide, std::nullopt);
        CHECK(areaOf(h.host) == std::pair { 200, 20 });
        std::ignore = h.host.applyClientSize(&h.otherClient, tall, std::nullopt);
        CHECK(areaOf(h.host) == std::pair { 80, 60 });
        // Re-reporting an area already held must not flip the answer back and forth: the sequence
        // moves, but the resolved size does not, so the two clients settle instead of fighting.
        std::ignore = h.host.applyClientSize(&h.otherClient, tall, std::nullopt);
        CHECK(areaOf(h.host) == std::pair { 80, 60 });
    }

    SECTION("smallest: the intersection, so neither client is asked to show more than it can")
    {
        auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
        std::ignore = h.host.createTab();

        std::ignore = h.host.applyClientSize(&h.client, wide, std::nullopt);
        std::ignore = h.host.applyClientSize(&h.otherClient, tall, std::nullopt);
        // Per axis, not per client: neither reported 80x20, but that is the largest grid BOTH can
        // display. Picking one client's whole area would hand the other a grid it cannot show.
        CHECK(areaOf(h.host) == std::pair { 80, 20 });
    }

    SECTION("largest: the union, so every client sees everything any client can")
    {
        auto h = HostHarness { vthost::ClientSizePolicy::Largest };
        std::ignore = h.host.createTab();

        std::ignore = h.host.applyClientSize(&h.client, wide, std::nullopt);
        std::ignore = h.host.applyClientSize(&h.otherClient, tall, std::nullopt);
        CHECK(areaOf(h.host) == std::pair { 200, 60 });
    }
}

TEST_CASE("a detaching client stops counting toward the client area", "[vthost][host][size]")
{
    // The case that rots silently if the registry is never pruned: a client that is GONE would keep
    // every application on the daemon at its dimensions for the daemon's whole life. The entry is
    // keyed by the stream subscription precisely so leaving drops it.
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);

    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(
        &h.client,
        vtpty::PageSize { .lines = vtpty::LineCount(50), .columns = vtpty::ColumnCount(200) },
        std::nullopt);
    std::ignore = h.host.applyClientSize(
        &h.otherClient,
        vtpty::PageSize { .lines = vtpty::LineCount(24), .columns = vtpty::ColumnCount(80) },
        std::nullopt);
    REQUIRE(unbox<int>(h.host.pageSize().columns) == 80); // latest: the small client

    h.host.unsubscribeStream(&h.otherClient);

    // Only the large client is left, so its area is the only one there is to resolve to -- and the
    // panes must have been re-projected onto it, not merely the number updated.
    CHECK(unbox<int>(h.host.pageSize().columns) == 200);
    CHECK(h.host.terminal(tab->rootPane()->session())->totalPageSize().columns.value == 200);

    h.host.unsubscribeStream(&h.client);
    // With nobody left the area STAYS: the sessions are still hosted and must be some size, and the
    // last known one beats reverting to a default nobody asked for.
    CHECK(unbox<int>(h.host.pageSize().columns) == 200);
}

TEST_CASE("a detaching client that leaves the client area unchanged keeps the per-pane refinements",
          "[vthost][host][size]")
{
    // A half-open connection: the daemon learns the OLD connection is gone only after the NEW one
    // has said hello and re-asserted its pane sizes (a remote daemon after a client's sleep). The
    // area the survivor reported is the one the departed client had, so nothing is re-decided, and
    // re-projecting anyway would put every split pane back on the ratio-derived estimate -- which
    // the client, seeing no local geometry change, never corrects.
    auto const area = vtpty::PageSize { .lines = vtpty::LineCount(30), .columns = vtpty::ColumnCount(100) };
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    std::ignore = h.host.applyClientSize(&h.client, area, std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();

    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.otherClient, area, std::nullopt);
    std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(70, 30), std::nullopt);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);

    h.host.unsubscribeStream(&h.client);

    CHECK(unbox<int>(h.host.pageSize().columns) == 100);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);

    h.host.unsubscribeStream(&h.otherClient);
}

TEST_CASE("a detaching client's pane refinements give way to the survivor's own", "[vthost][host][size]")
{
    // Both clients state the same area, but the departing one refined a pane last: the area does not
    // move, so the pane would stay at the departed client's size -- unless the host itself hands it
    // to the survivor's remembered refinement, without waiting for the survivor to re-assert.
    auto const area = cells(100, 30);
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.otherClient, area, std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(
        &h.otherClient, firstSession, cells(60, 30), std::nullopt); // the survivor's divider
    std::ignore = h.host.applyClientSize(&h.client, area, std::nullopt);
    std::ignore =
        h.host.applyPaneSize(&h.client, firstSession, cells(70, 30), std::nullopt); // the departing client's
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);

    h.host.unsubscribeStream(&h.client);

    CHECK(unbox<int>(h.host.pageSize().columns) == 100);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 60);

    h.host.unsubscribeStream(&h.otherClient);
}

TEST_CASE("a client area report that leaves the resolved area unchanged keeps every pane refinement",
          "[vthost][host][size]")
{
    // Three clients under `smallest`: the third states a larger area than the smallest, so the resolved
    // one stays. The refinement of another client is not told about the report, so a re-projection
    // would silently put its split pane back on the ratio estimate.
    auto const small = cells(100, 30);
    auto const larger = cells(140, 40);
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto third = StubClient {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    h.host.subscribeStream(&third);
    std::ignore = h.host.applyClientSize(&h.client, small, std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, small, std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(70, 30), std::nullopt);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);
    h.client.resizesHeard.clear();

    auto const change = h.host.applyClientSize(&third, larger, std::nullopt);

    CHECK(change == vthost::SizeChange::Unchanged);
    CHECK(unbox<int>(h.host.pageSize().columns) == 100);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);
    CHECK(h.client.resizesHeard.empty());

    h.host.unsubscribeStream(&third);
    h.host.unsubscribeStream(&h.otherClient);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a departure that moves the area resizes each refined pane once, to the survivor's size",
          "[vthost][host][size]")
{
    // The reprojection used to resize every pane to the ratio estimate, and the survivors' re-sent
    // pane sizes resized them again: two snapshots and two SIGWINCHes per pane. The host now keeps
    // each client's latest pane refinement and lands the surviving one in the re-projection itself.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    auto const secondSession = tab->rootPane()->second()->session();
    std::ignore = h.host.applyClientSize(
        &h.otherClient, cells(80, 30), std::nullopt); // the small client moves the area
    REQUIRE(unbox<int>(h.host.pageSize().columns) == 80);

    SECTION("a pane both clients refined takes the survivor's, one resize")
    {
        std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(65, 30), std::nullopt);
        std::ignore =
            h.host.applyPaneSize(&h.otherClient, firstSession, cells(45, 30), std::nullopt); // the later word
        h.client.resizesHeard.clear();

        h.host.unsubscribeStream(&h.otherClient);

        CHECK(unbox<int>(h.host.pageSize().columns) == 100);
        CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 65);
        CHECK(h.client.resizesHeard[firstSession.value] == 1);

        // The survivor's re-assert finds the size in place: nothing is resized or announced.
        auto const again = h.host.applyPaneSize(&h.client, firstSession, cells(65, 30), std::nullopt);
        CHECK(again == vthost::SizeChange::Unchanged);
        CHECK(h.client.resizesHeard[firstSession.value] == 1);
    }

    SECTION("a pane only the departed client refined goes back to the projection, once")
    {
        std::ignore = h.host.applyPaneSize(&h.otherClient, secondSession, cells(30, 30), std::nullopt);
        REQUIRE(h.host.terminal(secondSession)->totalPageSize().columns.value == 30);
        h.client.resizesHeard.clear();

        h.host.unsubscribeStream(&h.otherClient);

        CHECK(h.host.terminal(secondSession)->totalPageSize().columns.value == 49);
        CHECK(h.client.resizesHeard[secondSession.value] == 1);
    }

    SECTION("with three clients the most recent surviving refinement wins")
    {
        auto third = StubClient {};
        h.host.subscribeStream(&third);
        std::ignore = h.host.applyClientSize(&third, cells(90, 30), std::nullopt);
        std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(66, 30), std::nullopt);
        std::ignore = h.host.applyPaneSize(&third, firstSession, cells(55, 30), std::nullopt);
        std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(44, 30), std::nullopt);
        h.client.resizesHeard.clear();

        h.host.unsubscribeStream(&h.otherClient);

        CHECK(unbox<int>(h.host.pageSize().columns) == 90);
        CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 55);
        CHECK(h.client.resizesHeard[firstSession.value] == 1);

        h.host.unsubscribeStream(&third);
    }

    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a larger client's pane refinement is not forced into a smaller area", "[vthost][host][size]")
{
    // Under `smallest` the large client's panes were measured in an area the grid does not have. A departure
    // that leaves the area smaller than that client's must project the pane, not hand it the large size.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto third = StubClient {};
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    h.host.subscribeStream(&third);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt); // the large one
    std::ignore =
        h.host.applyClientSize(&third, cells(90, 30), std::nullopt); // what is left after the departure
    std::ignore =
        h.host.applyClientSize(&h.otherClient, cells(80, 30), std::nullopt); // the smallest, departing
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(65, 30), std::nullopt);

    h.host.unsubscribeStream(&h.otherClient);

    REQUIRE(unbox<int>(h.host.pageSize().columns) == 90);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 45);

    h.host.unsubscribeStream(&third);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("an ineligible client's pane report does not resize the pane", "[vthost][host][size]")
{
    // Under `smallest` the large client measured its pane in an area the grid does not have. Applying its
    // report anyway would size the pane by a client the next re-projection ignores: the pane would flip
    // back and forth between the two, a snapshot and a SIGWINCH each time.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt); // the resolved one
    std::ignore =
        h.host.applyClientSize(&h.otherClient, cells(140, 40), std::nullopt); // larger, so ineligible
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);

    SECTION("over the projection")
    {
        h.client.resizesHeard.clear();
        auto const change = h.host.applyPaneSize(&h.otherClient, firstSession, cells(90, 40), std::nullopt);

        CHECK(change == vthost::SizeChange::Unchanged);
        CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);
        CHECK(h.client.resizesHeard.empty());
    }

    SECTION("over an eligible client's refinement")
    {
        std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(70, 30), std::nullopt);
        REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);
        h.client.resizesHeard.clear();

        auto const change = h.host.applyPaneSize(&h.otherClient, firstSession, cells(90, 40), std::nullopt);

        CHECK(change == vthost::SizeChange::Unchanged);
        CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);
        CHECK(h.client.resizesHeard.empty());
    }

    h.host.unsubscribeStream(&h.otherClient);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("an area that matches no client lets the latest pane refinement through", "[vthost][host][size]")
{
    // Per axis, `smallest` of 100x20 and 80x30 is 80x20: an area neither client displays. With nobody
    // eligible, refusing every report would leave each pane on the ratio estimate forever, so the latest
    // refinement of any client counts, as the last writer did before eligibility.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 20), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(80, 30), std::nullopt);
    REQUIRE(h.host.pageSize() == cells(80, 20));
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();

    std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(50, 20), std::nullopt);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);
    std::ignore =
        h.host.applyPaneSize(&h.otherClient, firstSession, cells(45, 20), std::nullopt); // the later word
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 45);

    // The departure resolves to the survivor's area, where the survivor's refinement is eligible again.
    h.host.unsubscribeStream(&h.otherClient);

    CHECK(h.host.pageSize() == cells(100, 20));
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 50);

    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a client resizing its window under an area nobody displays leaves its panes still",
          "[vthost][host][size]")
{
    // Per axis, `smallest` of 100x20 and 80x30 is 80x20, which neither client displays. The first client
    // widening its window moves neither the area nor whether anyone displays it: its pane must not pass
    // through the other client's refinement on the way, only to be put back by the re-send that follows the
    // new area -- two resizes per pane, on every step of a window drag.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 20), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(80, 30), std::nullopt);
    REQUIRE(h.host.pageSize() == cells(80, 20));
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(42, 20), std::nullopt);
    std::ignore = h.host.applyPaneSize(&h.client, firstSession, cells(38, 20), std::nullopt);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 38);
    h.client.resizesHeard.clear();

    auto const change = h.host.applyClientSize(&h.client, cells(110, 20), std::nullopt);
    CHECK(change == vthost::SizeChange::Unchanged);
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 38);
    // And the client's re-send of the same size, right after its new area, moves nothing either.
    CHECK(h.host.applyPaneSize(&h.client, firstSession, cells(38, 20), std::nullopt)
          == vthost::SizeChange::Unchanged);
    CHECK(h.client.resizesHeard.empty());

    h.host.unsubscribeStream(&h.otherClient);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a departure that leaves the area matching no client applies the latest refinement",
          "[vthost][host][size]")
{
    // Under `smallest`, 80x20, 100x20 and 80x30 resolve to 80x20, which only the first client displays.
    // When it leaves, the area stays 80x20 but now matches nobody: the larger clients' refinements become
    // the pick, and the pane must take it now rather than at whatever re-projection comes next.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto third = StubClient {};
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    h.host.subscribeStream(&third);
    std::ignore = h.host.applyClientSize(&h.client, cells(80, 20), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(100, 20), std::nullopt);
    std::ignore = h.host.applyClientSize(&third, cells(80, 30), std::nullopt);
    REQUIRE(h.host.pageSize() == cells(80, 20));
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    auto const projected = h.host.terminal(firstSession)->totalPageSize().columns.value;
    std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(60, 20), std::nullopt);
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == projected);

    h.host.unsubscribeStream(&h.client);

    CHECK(h.host.pageSize() == cells(80, 20));
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 60);

    h.host.unsubscribeStream(&third);
    h.host.unsubscribeStream(&h.otherClient);
}

TEST_CASE("a client whose new area leaves the resolved one hands its panes to the next refinement",
          "[vthost][host][size]")
{
    // The reporting client's refinements are forgotten with its old area. Where one of them was a pane's
    // pick, the pane goes to the next one at once: the area did not move, so no re-projection would.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(100, 30), std::nullopt);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    auto const firstSession = tab->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.otherClient, firstSession, cells(70, 30), std::nullopt);
    std::ignore =
        h.host.applyPaneSize(&h.client, firstSession, cells(65, 30), std::nullopt); // the later word
    REQUIRE(h.host.terminal(firstSession)->totalPageSize().columns.value == 65);

    std::ignore = h.host.applyClientSize(&h.client, cells(120, 40), std::nullopt);

    CHECK(h.host.pageSize() == cells(100, 30));
    CHECK(h.host.terminal(firstSession)->totalPageSize().columns.value == 70);

    h.host.unsubscribeStream(&h.otherClient);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("a client's refinements are still forgotten after some of them were", "[vthost][host][size]")
{
    // The host counts each client's refinements to skip the walk for a client with none. A tab whose tree
    // changes forgets one of them; the client's other refinement must still be found on its next area.
    auto h = HostHarness { vthost::ClientSizePolicy::Smallest };
    auto* first = h.host.createTab();
    REQUIRE(first != nullptr);
    auto const firstTab = first->id();
    h.host.subscribeStream(&h.client);
    h.host.subscribeStream(&h.otherClient);
    std::ignore = h.host.applyClientSize(&h.client, cells(100, 30), std::nullopt);
    std::ignore = h.host.applyClientSize(&h.otherClient, cells(100, 30), std::nullopt);
    h.host.splitActivePane(firstTab, SplitState::Vertical, 0.5);
    auto* second = h.host.createTab();
    REQUIRE(second != nullptr);
    auto const secondTab = second->id();
    h.host.splitActivePane(secondTab, SplitState::Vertical, 0.5);
    auto const inFirst = h.host.model().findTab(firstTab)->rootPane()->first()->session();
    auto const inSecond = h.host.model().findTab(secondTab)->rootPane()->first()->session();
    std::ignore = h.host.applyPaneSize(&h.client, inFirst, cells(70, 30), std::nullopt);
    std::ignore = h.host.applyPaneSize(&h.client, inSecond, cells(70, 30), std::nullopt);
    REQUIRE(h.host.terminal(inSecond)->totalPageSize().columns.value == 70);

    h.host.splitActivePane(firstTab, SplitState::Horizontal, 0.5); // forgets the first tab's refinement

    std::ignore =
        h.host.applyClientSize(&h.client, cells(120, 40), std::nullopt); // the area stays the other client's

    CHECK(h.host.pageSize() == cells(100, 30));
    CHECK(h.host.terminal(inSecond)->totalPageSize().columns.value == 50);

    h.host.unsubscribeStream(&h.otherClient);
    h.host.unsubscribeStream(&h.client);
}

TEST_CASE("applyClientSize is race-free against a concurrent terminal writer", "[vthost][host][concurrency]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);
    REQUIRE(h.host.sessionCount() == 2);

    auto* firstTerm = h.host.terminal(tab->rootPane()->first()->session());
    REQUIRE(firstTerm != nullptr);

    // The writer mutates a leaf's grid under _stateMutex (writeToScreen); reproject
    // now resizes the same terminal under that lock too (the fix). Under TSan an
    // unlocked resizeScreen would be flagged racing this writer's grid mutation.
    auto stop = std::atomic<bool> { false };
    auto writer = std::thread { [&] {
        for (auto i = 0; !stop.load(std::memory_order_relaxed); ++i)
            firstTerm->writeToScreen(std::format("row-{}\r\n", i));
    } };

    for (auto const i: std::views::iota(0, 300))
        std::ignore = h.host.applyClientSize(&h.client,
                                             vtpty::PageSize { .lines = vtpty::LineCount(20 + (i % 20)),
                                                               .columns = vtpty::ColumnCount(60 + (i % 40)) },
                                             std::nullopt);

    stop.store(true, std::memory_order_relaxed);
    writer.join();

    CHECK(h.host.sessionCount() == 2); // no state torn: both sessions intact
}

namespace
{

/// Records the stream fan-out one attached client would receive.
struct StreamRecorder final: vthost::SessionStreamEvents
{
    std::vector<uint64_t> screens;
    std::vector<std::string> output;

    void sessionScreenUpdated(vtworkspace::SessionId session) override { screens.push_back(session.value); }
    void sessionOutput(vtworkspace::SessionId session, std::string const& bytes) override
    {
        output.push_back(std::format("{}:{}", session.value, bytes));
    }
};

core::async::Task<void> waitFor(core::net::EventLoop* loop, std::function<bool()> ready)
{
    using namespace std::chrono_literals;
    for (auto i = 0; i < 2000 && !ready(); ++i)
        co_await loop->delay(1ms);
}

} // namespace

TEST_CASE("stream events fan out to every subscriber independently", "[vthost][host]")
{
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto first = StreamRecorder {};
    auto second = StreamRecorder {};
    host.subscribeStream(&first);
    host.subscribeStream(&second);

    REQUIRE(host.createTab() != nullptr);
    auto const session = host.model().workspace(host.workspaceId())->activeTab()->rootPane()->session();
    auto* terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);

    // A screen update reaches BOTH subscribers.
    terminal->writeToScreen("hello");
    loop.blockOn(waitFor(&loop, [&] { return !first.screens.empty() && !second.screens.empty(); }));
    REQUIRE(!first.screens.empty());
    REQUIRE(!second.screens.empty());
    CHECK(first.screens.front() == session.value);
    CHECK(second.screens.front() == session.value);

    // The raw byte tap fans out too: drive one read through the TappingPty on
    // this thread (standing in for the session's pump thread).
    auto& tapped = dynamic_cast<vthost::TappingPty&>(terminal->device());
    auto& mock = dynamic_cast<vtpty::MockPty&>(tapped.inner());
    mock.appendStdOutBuffer("raw-bytes");
    auto pool = crispy::BufferObjectPool<char> { 4096 };
    auto const storage = pool.allocateBufferObject();
    std::ignore = tapped.read(*storage, std::nullopt, 4096);
    loop.blockOn(waitFor(&loop, [&] { return !first.output.empty() && !second.output.empty(); }));
    auto const expected = std::format("{}:raw-bytes", session.value);
    REQUIRE(!first.output.empty());
    REQUIRE(!second.output.empty());
    CHECK(first.output.front() == expected);
    CHECK(second.output.front() == expected);

    // Unsubscribing one observer must NOT silence the other — the regression
    // the single-slot handlers had (a disconnecting client nulled the shared
    // slot, muting every remaining client).
    host.unsubscribeStream(&first);
    auto const firstScreensSeen = first.screens.size();
    auto const secondScreensSeen = second.screens.size();
    terminal->writeToScreen("again");
    loop.blockOn(waitFor(&loop, [&] { return second.screens.size() > secondScreensSeen; }));
    CHECK(second.screens.size() > secondScreensSeen);
    CHECK(first.screens.size() == firstScreensSeen);
}

// ---------------------------------------------------------------------------
// Diagnostics. A daemon that cannot spawn a shell, or whose model refuses a
// tab, used to fail in complete silence: the caller got a null pointer and the
// user got a client that simply never opened a pane.

TEST_CASE("a failing PTY factory is reported", "[vthost][host][diagnostics]")
{
    auto capture = core::log::ScopedCapture {};

    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::unique_ptr<vtpty::Pty> {};
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };

    CHECK(host.createTab() == nullptr);
    CHECK(host.sessionCount() == 0);
    CHECK(capture.contains("PTY factory failed"));
}

TEST_CASE("reaping an orphaned session after a model refusal is reported", "[vthost][host][diagnostics]")
{
    auto capture = core::log::ScopedCapture {};
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);

    h.host.splitActivePane(vtworkspace::TabId { 4711 }, SplitState::Vertical, 0.5);

    CHECK(h.host.sessionCount() == 1); // the orphan really was reaped
    CHECK(capture.contains("model refused the split of tab 4711"));
    CHECK(capture.contains("reaping orphaned session"));
}

TEST_CASE("session spawn and exit are recorded once each", "[vthost][host][diagnostics]")
{
    auto capture = core::log::ScopedCapture { "vthost.session" };
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();

    CHECK(capture.count("spawned") == 1);

    h.host.handleSessionExit(session);
    CHECK(capture.count("exited") == 1);
    CHECK(capture.contains(std::format("session {} exited", session.value)));
}

// Regression: `contour daemon` could not be stopped once it hosted a session. SIGTERM logged "shut
// down" and then hung forever, needing SIGKILL — a service manager would escalate, and Ctrl+C looked
// like a wedged process.
//
// HostedSession's destructor joins the pump thread, and the pump reads with NO timeout. A read on a
// closed device reports EAGAIN, which processInputOnce answers with "retry", so the pump re-entered
// an untimed read and parked forever with no further wakeup coming. The loop needed an exit
// condition, which is what the GUI's mainLoop has had all along (`_terminating`).
//
// The teardown is driven through a future so a regression REPORTS itself: the wait_for below fails
// with a diagnosable assertion naming this contract. The joining thread is still stuck afterwards,
// so the process then hangs at exit and ctest's timeout ends it — a failure either way, but one that
// says what broke instead of only which test never returned.
TEST_CASE("a hosted session with a parked pump can still be torn down", "[vthost][host]")
{
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto* blocking = static_cast<BlockingPty*>(nullptr);
    auto host = std::make_unique<SessionHost>(
        loop,
        [&blocking](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
            auto pty = std::make_unique<BlockingPty>(size);
            blocking = pty.get();
            return pty;
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Threaded });

    REQUIRE(host->createTab() != nullptr);
    REQUIRE(blocking != nullptr);
    REQUIRE(host->sessionCount() == 1);

    // Let the pump reach its blocking read, so the teardown really has to interrupt a parked thread
    // rather than racing it before it ever got there.
    for (auto const _: std::views::iota(0, 200))
    {
        std::ignore = _;
        if (blocking->reads() > 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
    }
    CHECK(blocking->reads() > 0);

    auto teardown = std::async(std::launch::async, [&host] { host.reset(); });
    REQUIRE(teardown.wait_for(std::chrono::seconds { 10 }) == std::future_status::ready);
    teardown.get();
}

TEST_CASE("the loop thread leaves a resize's report to the session's reader", "[vthost][host]")
{
    // The loop thread takes a session's terminal lock to resize it, and with in-band resize reports on
    // (DECSET 2048) the resize queues a report for the application. Written where the lock is released, it
    // blocked the loop -- and every client of the daemon with it -- for as long as the application did not
    // read its input. The release wakes the session's reader instead, whose loop writes it.
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto* pty = static_cast<vthost::testing::StallingPty*>(nullptr);
    auto host =
        SessionHost { loop,
                      [&pty](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                          auto made = std::make_unique<vthost::testing::StallingPty>(size);
                          pty = made.get();
                          return made;
                      },
                      vtbackend::Settings {},
                      core::defaultEnvironment(),
                      vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Threaded } };
    auto* tab = host.createTab();
    REQUIRE(tab != nullptr);
    REQUIRE(pty != nullptr);
    auto reporter = StubClient {};
    auto const session = tab->rootPane()->session();
    auto* terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);
    terminal->writeToScreen("\033[?2048h");
    pty->stall();

    auto resize = std::async(std::launch::async, [&] {
        return host.applyPaneSize(
            &reporter,
            session,
            vtpty::PageSize { .lines = vtpty::LineCount(20), .columns = vtpty::ColumnCount(60) },
            std::nullopt);
    });
    auto const returned = resize.wait_for(std::chrono::seconds { 5 });
    pty->drain(); // whichever way it went, so that the resize can end
    CHECK(resize.get() == vthost::SizeChange::Applied);
    CHECK(returned == std::future_status::ready);
    CHECK(pty->wakeups() > 0);

    // The reader's loop sends it once woken, as a hosted session's pump flushes after every read.
    for ([[maybe_unused]] auto const tick: std::views::iota(0, 500))
    {
        if (pty->written().contains("\033[48;20;60;"))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds { 10 });
    }
    CHECK(pty->written().contains("\033[48;20;60;"));
}

#ifndef _WIN32
TEST_CASE("a hosted session whose program reads no input terminates at once", "[vthost][host]")
{
    // A client's input parks the session's pump in its PTY write once the program leaves the PTY's buffers
    // full. On a real PTY that write held the lock the PTY's close() and isClosed() take, so terminating the
    // session -- what the loop thread does as its pane closes, to be rid of the program -- waited for the
    // program forever, and every client of the daemon with it. The double the other cases stall never held
    // a lock across its parked write, so this one runs on a real PTY with no program reading it.
    auto ownedPty = std::make_unique<vtpty::UnixPty>(
        vtpty::PageSize { .lines = vtpty::LineCount(24), .columns = vtpty::ColumnCount(80) }, std::nullopt);
    auto* const pty = ownedPty.get();
    auto session = vthost::HostedSession { vtworkspace::SessionId { 1 },
                                           core::defaultEnvironment(),
                                           std::move(ownedPty),
                                           vtbackend::Settings {},
                                           vtbackend::HostIdentity {},
                                           vtbackend::TerminalClocks::system(),
                                           core::platform::NativeFileSystem::instance(),
                                           {},
                                           {},
                                           {},
                                           {},
                                           {},
                                           {},
                                           {} };
    session.start();
    // Lines, which the slave's line discipline keeps for a reader: a megabyte of them parks the pump.
    auto input = std::string {};
    for ([[maybe_unused]] auto const line: std::views::iota(0, 16 * 1024))
    {
        // GCC's link-time inlining reports a -Wstringop-overflow for the natural form of this (a string
        // temporary joined with `+`) that cannot happen, so it is built in pieces.
        input.append(63, 'a');
        input += '\n';
    }
    session.writeInput(input);
    // The pump takes the input at once; the wait makes sure its write is parked before the close.
    std::this_thread::sleep_for(std::chrono::milliseconds { 300 });

    auto terminating = std::async(std::launch::async,
                                  [&session] { session.terminate(vthost::TerminationReason::Requested); });
    auto const terminated = terminating.wait_for(std::chrono::seconds { 5 });
    // Where it waits, a reader on the slave side lets the parked write through, and it after that.
    if (terminated != std::future_status::ready)
        vtpty::testing::drainSlave(pty->handle(), [&terminating] {
            return terminating.wait_for(std::chrono::seconds { 0 }) == std::future_status::ready;
        });
    terminating.get();
    CHECK(terminated == std::future_status::ready);
}
#endif

TEST_CASE("a hosted session's process exit drops its working program status before it closes",
          "[vthost][host][programstatus]")
{
    // What the pump reads, then the exit or the close: the root is working, "lint" has failed.
    auto ownedPty = std::make_unique<ExitingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) },
        "\033]7501;state=working\033\\\033]7501;state=error:id=lint\033\\");
    auto* const pty = ownedPty.get();
    auto closed = std::promise<std::vector<std::string>> {};
    auto* session = static_cast<vthost::HostedSession*>(nullptr);
    auto hosted = vthost::HostedSession { vtworkspace::SessionId { 1 },
                                          core::defaultEnvironment(),
                                          std::move(ownedPty),
                                          vtbackend::Settings {},
                                          vtbackend::HostIdentity {},
                                          vtbackend::TerminalClocks::system(),
                                          core::platform::NativeFileSystem::instance(),
                                          {},
                                          {},
                                          {},
                                          {},
                                          {},
                                          [&] {
                                              // What the records are as the close is announced.
                                              auto& terminal = session->terminal();
                                              auto const _ = std::lock_guard { terminal };
                                              auto ids = std::vector<std::string> {};
                                              for (auto const& record: terminal.programStatus().records())
                                                  ids.push_back(record.id);
                                              closed.set_value(std::move(ids));
                                          },
                                          {} };
    session = &hosted;
    hosted.start();

    // Both records are in before the program goes.
    auto const parsed = [&] {
        auto const _ = std::lock_guard { hosted.terminal() };
        return hosted.terminal().programStatus().records().size() == 2;
    };
    for ([[maybe_unused]] auto const tick: std::views::iota(0, 500))
    {
        if (parsed())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
    }
    REQUIRE(parsed());

    auto announced = closed.get_future();
    SECTION("the program exits by itself: the working record goes, the error stays")
    {
        pty->exitProcess();
        REQUIRE(announced.wait_for(std::chrono::seconds { 10 }) == std::future_status::ready);
        CHECK(announced.get() == std::vector<std::string> { "lint" });
    }
    SECTION("the host closes the session: nothing is dropped, the records go with it")
    {
        hosted.terminate(vthost::TerminationReason::Requested);
        REQUIRE(announced.wait_for(std::chrono::seconds { 10 }) == std::future_status::ready);
        CHECK(announced.get() == std::vector<std::string> { "", "lint" });
    }
}

TEST_CASE("a hosted session refuses a buffer capture rather than dropping it", "[vthost][host][capture]")
{
    // XTCAPTURE for the whole page. Nobody on the daemon can grant it; a client reading until the terminating
    // chunk must still get that chunk, or it blocks forever.
    auto ownedPty = std::make_unique<ExitingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) },
        "capture me\r\n\033[>0,t");
    auto* const pty = ownedPty.get();
    auto closed = std::promise<void> {};
    auto hosted = vthost::HostedSession { vtworkspace::SessionId { 1 },
                                          core::defaultEnvironment(),
                                          std::move(ownedPty),
                                          vtbackend::Settings {},
                                          vtbackend::HostIdentity {},
                                          vtbackend::TerminalClocks::system(),
                                          core::platform::NativeFileSystem::instance(),
                                          {},
                                          {},
                                          {},
                                          {},
                                          {},
                                          [&] { closed.set_value(); },
                                          {} };
    hosted.start();
    pty->exitProcess();
    REQUIRE(closed.get_future().wait_for(std::chrono::seconds { 10 }) == std::future_status::ready);

    auto const written = pty->written();
    CHECK(written.contains("\033^314;\033\\"));
    CHECK_FALSE(written.contains("capture me"));
}

TEST_CASE("resizing an unknown pane is reported", "[vthost][host][diagnostics]")
{
    auto capture = core::log::ScopedCapture {};
    auto h = HostHarness {};

    h.host.applyPaneSize(&h.client,
                         vtworkspace::SessionId { 9999 },
                         vtpty::PageSize { vtpty::LineCount(24), vtpty::ColumnCount(80) },
                         std::nullopt);

    CHECK(capture.contains("applyPaneSize: unknown session 9999"));
}

TEST_CASE("an engine operation a client asks for changes the host's grid", "[vthost][host][operations]")
{
    auto h = HostHarness {};
    auto stream = StreamRecorder {};
    h.host.subscribeStream(&stream);
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();
    auto& terminal = *h.host.terminal(session);
    for (auto const row: std::views::iota(0, 40))
        terminal.writeToScreen(std::format("row {}\r\n", row));
    terminal.writeToScreen("\033]133;A\033\\$ prompt-here");
    REQUIRE(terminal.primaryScreen().historyLineCount() > vtbackend::LineCount(0));
    stream.screens.clear();

    auto const perform = [&](vthost::proto::EngineOperation operation,
                             std::string_view text = {},
                             vthost::proto::RowAddress row = {}) {
        return h.host.performOperation(vthost::proto::PerformOperation {
            .session = session.value, .operation = operation, .text = std::string { text }, .row = row });
    };

    SECTION("ClearToPrompt drops every row above the prompt, and the mirrors are told")
    {
        CHECK(perform(vthost::proto::EngineOperation::ClearToPrompt).has_value());
        CHECK(terminal.primaryScreen().historyLineCount() == vtbackend::LineCount(0));
        CHECK(
            terminal.primaryScreen().grid().lineText(vtbackend::LineOffset(0)).starts_with("$ prompt-here"));
        CHECK(std::ranges::count(stream.screens, session.value) == 1);
    }

    SECTION("ClearHistoryAndReset drops the scrollback")
    {
        CHECK(perform(vthost::proto::EngineOperation::ClearHistoryAndReset).has_value());
        CHECK(terminal.primaryScreen().historyLineCount() == vtbackend::LineCount(0));
        CHECK_FALSE(stream.screens.empty());
    }

    SECTION("SoftReset resets the modes and keeps the scrollback")
    {
        terminal.writeToScreen("\033[4h"); // IRM, which DECSTR resets
        REQUIRE(terminal.isModeEnabled(vtbackend::AnsiMode::Insert));
        CHECK(perform(vthost::proto::EngineOperation::SoftReset).has_value());
        CHECK_FALSE(terminal.isModeEnabled(vtbackend::AnsiMode::Insert));
        CHECK(terminal.primaryScreen().historyLineCount() > vtbackend::LineCount(0));
    }

    SECTION("WriteScreen parses its text as the application's output")
    {
        CHECK(
            perform(vthost::proto::EngineOperation::WriteScreen, "\r\033[2Kwritten-by-request").has_value());
        CHECK(terminal.primaryScreen()
                  .grid()
                  .lineText(terminal.primaryScreen().cursor().position.line)
                  .starts_with("written-by-request"));
    }

    SECTION("SetUserMark and ClearUserMark mark and unmark a row's logical line, in its generation")
    {
        auto const& grid = terminal.primaryScreen().grid();
        auto const promptRow = terminal.primaryScreen().cursor().position.line;
        auto const prompt = vthost::proto::RowAddress { .stableId = grid.stableLineIdOf(promptRow),
                                                        .generation = grid.stableIdGeneration() };
        auto const marked = [&] {
            return grid.lineAt(promptRow).isFlagEnabled(vtbackend::LineFlag::UserMark);
        };

        CHECK(perform(vthost::proto::EngineOperation::SetUserMark, {}, prompt).has_value());
        CHECK(marked());
        CHECK(std::ranges::count(stream.screens, session.value) == 1); // every mirror follows

        // An id taken in a generation gone since names no row the client meant.
        CHECK(perform(vthost::proto::EngineOperation::ClearUserMark,
                      {},
                      vthost::proto::RowAddress { .stableId = prompt.stableId,
                                                  .generation = prompt.generation + 1 })
                  .has_value());
        CHECK(marked());

        CHECK(perform(vthost::proto::EngineOperation::ClearUserMark, {}, prompt).has_value());
        CHECK_FALSE(marked());
    }

    SECTION("an unknown session or operation performs nothing, and says why")
    {
        auto const history = terminal.primaryScreen().historyLineCount();
        CHECK(h.host
                  .performOperation(vthost::proto::PerformOperation {
                      .session = 987654, .operation = vthost::proto::EngineOperation::ClearToPrompt })
                  .error()
              == vthost::OperationError::UnknownSession);
        CHECK(perform(static_cast<vthost::proto::EngineOperation>(200)).error()
              == vthost::OperationError::UnknownOperation);
        CHECK(terminal.primaryScreen().historyLineCount() == history);
        CHECK(stream.screens.empty());
    }

    h.host.unsubscribeStream(&stream);
}

TEST_CASE("a host normalizes settings it cannot serve sessions with", "[vthost][host]")
{
    // HostHarness hands over a bare vtbackend::Settings, whose maxHistoryLineCount is LineCount(0).
    // That is a valid terminal and a broken session HOST: with no history nothing that scrolled out
    // between two deltas can be named, so every scrolling batch is promoted to a full snapshot and no
    // client can ever be served scrollback. Enforced at the mechanism rather than only where the
    // daemon builds its configuration, because SessionHost has many callers.
    auto h = HostHarness {};
    REQUIRE(std::holds_alternative<vtbackend::LineCount>(h.host.settings().historyLimits.capacity));
    CHECK(unbox<int>(std::get<vtbackend::LineCount>(h.host.settings().historyLimits.capacity))
          == vthost::DefaultSessionHistoryLineCount);

    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto* terminal = h.host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);

    // And the session really got it: rows pushed off the page land in grid history rather than
    // vanishing, which is the whole point of the invariant.
    auto const pageLines = unbox<int>(terminal->pageSize().lines);
    for (auto const line: std::views::iota(0, pageLines + 20))
        terminal->writeToScreen(std::format("line {}\r\n", line));

    CHECK(unbox<int>(terminal->primaryScreen().grid().historyLineCount()) >= 20);
}

TEST_CASE("a spawn request's settings reach only the session it creates", "[vthost][host]")
{
    auto h = HostHarness {};

    // The host's own settings back a plain creation ...
    auto* plain = h.host.createTab();
    REQUIRE(plain != nullptr);
    auto* plainTerminal = h.host.terminal(plain->rootPane()->session());
    REQUIRE(plainTerminal != nullptr);
    CHECK(plainTerminal->terminalId() == h.host.settings().terminalId);

    // ... while a request overrides them for its session alone.
    auto requested = h.host.settings();
    requested.terminalId = vtbackend::VTType::VT340;
    requested.historyLimits = vtbackend::HistoryLimits::plain(vtbackend::LineCount(4242));
    auto* custom = h.host.createTab(vthost::SessionSpawnRequest { .settings = requested });
    REQUIRE(custom != nullptr);
    auto* customTerminal = h.host.terminal(custom->rootPane()->session());
    REQUIRE(customTerminal != nullptr);
    CHECK(customTerminal->terminalId() == vtbackend::VTType::VT340);
    CHECK(unbox<int>(customTerminal->primaryScreen().grid().maxHistoryLineCount()) == 4242);

    // The earlier session is untouched -- that is what makes two clients on different profiles
    // conflict-free rather than a race over one shared terminal.
    CHECK(plainTerminal->terminalId() == h.host.settings().terminalId);
}

TEST_CASE("a spawn request cannot talk a session out of the host invariants", "[vthost][host]")
{
    auto h = HostHarness {};

    // The request can have travelled in from a client, so seedSession re-normalizes rather than
    // trusting it: zero scrollback is not something a peer gets to ask for.
    auto requested = vtbackend::Settings {};
    requested.historyLimits = vtbackend::HistoryLimits::plain(vtbackend::LineCount(0));
    auto* tab = h.host.createTab(vthost::SessionSpawnRequest { .settings = requested });
    REQUIRE(tab != nullptr);
    auto* terminal = h.host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    CHECK(unbox<int>(terminal->primaryScreen().grid().maxHistoryLineCount())
          == vthost::DefaultSessionHistoryLineCount);
}

TEST_CASE("a spawn request never dictates the session's page size", "[vthost][host]")
{
    // The host projects the pane tree onto the client area itself, so a client's own page size is
    // not a preference it gets to state here -- it would desynchronize the terminal from its PTY.
    auto h = HostHarness {};
    std::ignore = h.host.applyClientSize(
        &h.client, vtpty::PageSize { vtpty::LineCount(30), vtpty::ColumnCount(100) }, std::nullopt);

    auto requested = h.host.settings();
    requested.pageSize = vtbackend::PageSize { vtbackend::LineCount(5), vtbackend::ColumnCount(5) };
    auto* tab = h.host.createTab(vthost::SessionSpawnRequest { .settings = requested });
    REQUIRE(tab != nullptr);
    auto* terminal = h.host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    CHECK(terminal->pageSize() == h.host.pageSize());
}

TEST_CASE("createTab honours the workspace the request names", "[vthost][host]")
{
    // The daemon really does host several workspaces, and every client→server layout verb names its
    // target by a SESSION (workspace ids are minted per model, so a client's are not the host's).
    // createTab used its own `_workspace` unconditionally, so a "+" clicked in a second attach-mode
    // workspace opened its tab in the FIRST one — and the workspace clicked in gained nothing.
    auto h = HostHarness {};
    auto* second = h.host.createWorkspace();
    REQUIRE(second != nullptr);
    REQUIRE(second->id() != h.host.workspaceId());
    auto const inSecond = second->activeTab()->rootPane()->session();

    // Unnamed: the host's own workspace, as before.
    auto* defaulted = h.host.createTab();
    REQUIRE(defaulted != nullptr);
    CHECK(h.host.model().workspaceOfTab(defaulted->id()) == h.host.workspaceId());

    // Named by a session of the SECOND workspace: the tab lands there.
    auto* targeted = h.host.createTab({}, inSecond);
    REQUIRE(targeted != nullptr);
    CHECK(h.host.model().workspaceOfTab(targeted->id()) == second->id());

    // A session this host does not hold falls back to its own workspace rather than failing.
    auto* unknown = h.host.createTab({}, vtworkspace::SessionId { 99999 });
    REQUIRE(unknown != nullptr);
    CHECK(h.host.model().workspaceOfTab(unknown->id()) == h.host.workspaceId());
}

TEST_CASE("SessionHost realizes a single-tab startup layout into its one workspace", "[vthost][host][layout]")
{
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto layout = vtworkspace::Layout { .tabs = { leafTab("nvim") } };

    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 1);
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    REQUIRE(workspace->tabCount() == 1);

    auto* tab = workspace->tabAt(0);
    REQUIRE(tab != nullptr);
    CHECK(tab->rootPane()->isLeaf());
    REQUIRE(host.terminal(tab->rootPane()->session()) != nullptr);
}

TEST_CASE("SessionHost realizes a multi-tab, multi-pane startup layout", "[vthost][host][layout]")
{
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto splitTab = vtworkspace::LayoutTab {};
    splitTab.name = "servers";
    splitTab.root.orientation = SplitState::Vertical;
    auto left = vtworkspace::LayoutPane {};
    left.command = "npm";
    left.arguments = { "run", "dev" };
    left.ratio = 0.6;
    auto right = vtworkspace::LayoutPane {};
    right.command = "htop";
    splitTab.root.children = { left, right };

    auto layout = vtworkspace::Layout { .tabs = { leafTab("nvim"), splitTab } };

    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 3); // one leaf tab + two-pane split tab
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    REQUIRE(workspace->tabCount() == 2);

    auto* editorTab = workspace->tabAt(0);
    REQUIRE(editorTab != nullptr);
    CHECK(editorTab->rootPane()->isLeaf());

    auto* serversTab = workspace->tabAt(1);
    REQUIRE(serversTab != nullptr);
    REQUIRE_FALSE(serversTab->rootPane()->isLeaf());
    REQUIRE(serversTab->rootPane()->first() != nullptr);
    REQUIRE(serversTab->rootPane()->second() != nullptr);
    CHECK(host.terminal(serversTab->rootPane()->first()->session()) != nullptr);
    CHECK(host.terminal(serversTab->rootPane()->second()->session()) != nullptr);
    // The layout's name is the tab's, in the registry that addresses it and in the model alike.
    auto const serversUuid = host.objects().uuidOf(serversTab->id());
    REQUIRE(serversUuid.has_value());
    CHECK(host.objects().nameOf({ .kind = vtcontrol::ObjectKind::Tab, .uuid = *serversUuid }) == "servers");
    CHECK(serversTab->name() == "servers");
}

TEST_CASE("SessionHost with an empty startup layout keeps today's single-default-tab behavior",
          "[vthost][host][layout]")
{
    // The default-parameter path: every existing call site (HostHarness included) that does not
    // pass a layout must be completely unaffected.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest } };

    CHECK(host.sessionCount() == 0);
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    CHECK(workspace->tabCount() == 0);
}

TEST_CASE("SessionHost honors a startup layout pane's command/arguments override, "
          "still ignoring its profile override",
          "[vthost][host][layout]")
{
    // Command/arguments/directory overrides ARE honored (mirrors AppSessionFactory::createPty's
    // program-overlay rule for the local GUI path); profile stays out of scope (the daemon has
    // no Config object to resolve an arbitrary named profile at startup) and is still ignored.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto tab = vtworkspace::LayoutTab {};
    tab.root.command = "nvim";
    tab.root.arguments = { "-R" };
    tab.root.profile = "some-other-profile"; // still not honored
    auto layout = vtworkspace::Layout { .tabs = { tab } };

    auto seen = std::optional<vtpty::Process::ExecInfo> {};
    auto host = SessionHost { loop,
                              [&](vtbackend::PageSize size,
                                  std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                                  seen = commandOverride;
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 1);
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    REQUIRE(workspace->tabCount() == 1);
    REQUIRE(host.terminal(workspace->tabAt(0)->rootPane()->session()) != nullptr);

    REQUIRE(seen.has_value());
    CHECK(seen->program == "nvim");
    REQUIRE(seen->arguments.size() == 1);
    CHECK(seen->arguments.front() == "-R");
}

TEST_CASE("SessionHost honors a startup layout pane's directory-only override, "
          "leaving its command untouched",
          "[vthost][host][layout]")
{
    // A pane can set ONLY a directory override without naming a command. Mirrors
    // AppSessionFactory::createPty: an engaged override with an empty program must not wipe the
    // profile shell's default program/arguments — only the working directory changes.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto tab = vtworkspace::LayoutTab {};
    tab.root.directory = std::filesystem::temp_directory_path();
    // command, arguments, and profile are left unset/empty
    auto layout = vtworkspace::Layout { .tabs = { tab } };

    auto seen = std::optional<vtpty::Process::ExecInfo> {};
    auto host = SessionHost { loop,
                              [&](vtbackend::PageSize size,
                                  std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                                  seen = commandOverride;
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 1);
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    REQUIRE(workspace->tabCount() == 1);
    REQUIRE(host.terminal(workspace->tabAt(0)->rootPane()->session()) != nullptr);

    REQUIRE(seen.has_value());
    CHECK(seen->program.empty()); // no command named: program/arguments stay untouched
    CHECK(seen->workingDirectory == std::filesystem::temp_directory_path());
}

TEST_CASE("SessionHost engages no override for a startup layout pane's arguments without a command",
          "[vthost][host][layout]")
{
    // Arguments name what a command is run with, so a pane carrying them without one is malformed.
    // Such a pane must not engage an override at all: an empty-program ExecInfo would tell the
    // factory this session overrides the shell while carrying nothing to run. The arguments are
    // dropped, with a log line rather than in silence.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto tab = vtworkspace::LayoutTab {};
    tab.root.arguments = { "--flag", "value" };
    // command, directory and profile are left unset/empty
    auto layout = vtworkspace::Layout { .tabs = { tab } };

    auto seen = std::optional<vtpty::Process::ExecInfo> {};
    auto host = SessionHost { loop,
                              [&](vtbackend::PageSize size,
                                  std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                                  seen = commandOverride;
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 1);

    // The pane still spawns the daemon's configured shell: the override is always engaged now (it carries
    // the pane's ids), but names no program, arguments or directory, which the factory reads as "the
    // configured one".
    REQUIRE(seen.has_value());
    CHECK(seen->program.empty());
    CHECK(seen->arguments.empty());
    CHECK(seen->workingDirectory.empty());
}

TEST_CASE("SessionHost still passes through an engaged-but-empty command with its arguments",
          "[vthost][host][layout]")
{
    // A pane whose command is an empty string is engaged -- leaf.command holds a value, just an empty one --
    // unlike the unset-command case above. SessionHost still builds and forwards the override here: it is
    // vtpty::Process::applyCommandOverride (the shared overlay both the daemon and the local-GUI
    // path use) that declines to overlay an empty program, so the arguments end up dropped
    // downstream rather than here. This pane is just as malformed as the unset-command one and
    // must log the same "ignoring pane arguments" warning (see SessionHost.cpp) -- this test
    // pins the override that reaches the factory; the warning itself has no harness to assert on.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };

    auto tab = vtworkspace::LayoutTab {};
    tab.root.command = std::string {};
    tab.root.arguments = { "--flag", "value" };
    auto layout = vtworkspace::Layout { .tabs = { tab } };

    auto seen = std::optional<vtpty::Process::ExecInfo> {};
    auto host = SessionHost { loop,
                              [&](vtbackend::PageSize size,
                                  std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                                  seen = commandOverride;
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    REQUIRE(host.sessionCount() == 1);
    REQUIRE(seen.has_value());
    CHECK(seen->program.empty());
    CHECK(seen->arguments == std::vector<std::string> { "--flag", "value" });
}

TEST_CASE("SessionHost falls back to an empty workspace when every startup-layout seed is refused",
          "[vthost][host][layout]")
{
    // A PTY factory that always fails (e.g. resource exhaustion at daemon startup) must not
    // leave a half-built or crashed host: realization produces zero tabs, and the workspace stays
    // empty -- NativeSession::completeHandshake's existing first-attach fallback is unaffected by
    // this test (it lives above SessionHost) but this confirms SessionHost itself degrades
    // gracefully.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto layout = vtworkspace::Layout { .tabs = { leafTab("nvim"), leafTab("htop") } };

    auto host = SessionHost { loop,
                              [](vtbackend::PageSize, std::optional<vtpty::Process::ExecInfo> const&)
                                  -> std::unique_ptr<vtpty::Pty> { return nullptr; },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .sizePolicy = vthost::ClientSizePolicy::Latest,
                                                          .startupLayout = layout } };

    CHECK(host.sessionCount() == 0);
    auto* workspace = host.model().workspace(host.workspaceId());
    REQUIRE(workspace != nullptr);
    CHECK(workspace->tabCount() == 0);
}

TEST_CASE("a hosted session decides a command directory's locality against the host's identity",
          "[vthost][host][blocks]")
{
    // A record's locality is decided where the command starts -- on the host -- and travels as
    // decided, so a host that does not know its own name reads every OSC 7 naming it as another
    // machine's.
    auto const localityUnder = [](vtbackend::HostIdentity identity, std::string_view reportedDirectory) {
        auto h = HostHarness { vthost::ClientSizePolicy::Latest, std::move(identity) };
        auto* tab = h.host.createTab();
        REQUIRE(tab != nullptr);
        auto* terminal = h.host.terminal(tab->rootPane()->session());
        REQUIRE(terminal != nullptr);

        terminal->writeToScreen(reportedDirectory);
        terminal->writeToScreen(vtbackend::test::typedAtPrompt("make") + "\033]133;C\033\\");
        auto const* record = terminal->commandBlocks().current();
        REQUIRE(record != nullptr);
        return record->workingDirectory.locality;
    };
    auto const zeta =
        vtbackend::HostIdentity { .machineId = "3deb5353d3ba43d08201c136a47ead7b", .hostname = "zeta" };

    SECTION("by its host name, from an OSC 7 URL")
    {
        constexpr auto Osc7 = std::string_view { "\033]7;file://zeta/home/user\033\\" };
        CHECK(localityUnder(zeta, Osc7) == vtbackend::ContextLocality::Local);
        CHECK(localityUnder(vtbackend::HostIdentity {}, Osc7) == vtbackend::ContextLocality::Foreign);
    }

    SECTION("by its machine id, from an OSC 3008 context")
    {
        constexpr auto Context = std::string_view {
            "\033]3008;start=shell-1;type=shell;machineid=3deb5353d3ba43d08201c136a47ead7b;cwd=/srv\033\\"
        };
        CHECK(localityUnder(zeta, Context) == vtbackend::ContextLocality::Local);
        // A host with no machine id of its own is not the machine a context's id names
        // (vtbackend::sameMachine): a daemon on Windows, say, under a shell in WSL.
        CHECK(localityUnder(vtbackend::HostIdentity {}, Context) == vtbackend::ContextLocality::Foreign);
    }
}

TEST_CASE("a hosted session's terminal reads the clocks the host was given", "[vthost][host][clocks]")
{
    // Record times and the session epoch travel to every client, so a test of the daemon must be able to
    // drive them as it drives a local terminal's.
    auto const start = std::chrono::sys_days { std::chrono::year { 2031 } / std::chrono::March / 4 }
                       + std::chrono::hours { 5 } + std::chrono::milliseconds { 250 };
    auto steadyClock = core::platform::ManualClock {};
    auto wallClock = core::platform::ManualWallClock { start };
    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vtpty::MockPty>(size);
                       },
                       vtbackend::Settings {},
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                   .clocks = vtbackend::TerminalClocks {
                                                       .steady = steadyClock,
                                                       .wall = wallClock,
                                                       .localTime = &vtbackend::fixedOffsetLocalTime<> } } };

    auto const* tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto const* terminal = host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);

    CHECK(terminal->sessionEpoch() == std::chrono::floor<std::chrono::seconds>(start));
    wallClock.advance(std::chrono::minutes { 3 });
    CHECK(terminal->wallTimeNow() == start + std::chrono::minutes { 3 });
}

TEST_CASE("SessionHost.extension.foregroundPoll", "[vthost][host][extensions]")
{
    // The hosted programs are asked who runs in the foreground once a second -- and only while an extension
    // follows it: a host whose extensions do not wakes no loop for it. Time is the loop's injected clock,
    // advanced by the case, and the loop turned a turn at a time.
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    REQUIRE(host.createTab() != nullptr);
    auto& extensions = *hosting->sessions.front();
    CHECK_FALSE(host.pollsForegroundProcesses());

    // What a build that landed with an extension following the foreground process does.
    extensions.fake.subscribe(
        vtbackend::StatusLineEventKinds { vtbackend::StatusLineEventKind::ForegroundProcess });
    extensions.replaced();
    CHECK(host.pollsForegroundProcesses());

    // A tick while it still does re-arms.
    clock.advance(std::chrono::milliseconds { 1100 });
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 3))
        std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    CHECK(host.pollsForegroundProcesses());

    // And after one that no longer does, the next tick does not.
    extensions.fake.subscribe(vtbackend::StatusLineEventKinds {});
    extensions.replaced();
    clock.advance(std::chrono::milliseconds { 1100 });
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 3))
        std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    CHECK_FALSE(host.pollsForegroundProcesses());
}

TEST_CASE("SessionHost.extension.repaintsOnlyForClients", "[vthost][host][extensions]")
{
    // The indicator row a session's extensions draw is repainted for a client to be sent: not while none is
    // attached, however much output arrives, and a client attaching is handed it as it is now.
    struct Watcher final: vthost::SessionStreamEvents
    {
        [[nodiscard]] bool mirrorsScreens() const noexcept override { return false; }
    };

    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    hosting->prepare = [](vtbackend::FakeStatusLineExtensions& fake) {
        fake.takeOver("plasma");
        fake.publish("plasma", vthost::testing::frameOf("FIRST"));
    };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    auto const* tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto* terminal = host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    auto& extensions = *hosting->sessions.front();
    auto const turn = [&] {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };
    auto const row = [&] {
        auto const _ = std::lock_guard { *terminal };
        return terminal->indicatorStatusLineDisplay().grid().lineAt(vtbackend::LineOffset(0)).toUtf8Trimmed();
    };
    turn();
    REQUIRE(row() == "FIRST");

    // Detached -- the daemon's own observers show no screen: a new frame, and output, repaint nothing.
    auto watcher = Watcher {};
    host.subscribeStream(&watcher);
    extensions.publish("plasma", vthost::testing::frameOf("SECOND", 2));
    for (auto const i: std::views::iota(0, 5))
        terminal->writeToScreen(std::format("line {}\r\n", i));
    turn();
    CHECK(row() == "FIRST");

    // A client attaching is handed the row as it is now ...
    auto mirror = vthost::SessionStreamEvents {};
    host.subscribeStream(&mirror);
    CHECK(row() == "SECOND");

    // ... and, while it is attached, the row follows the frames.
    extensions.publish("plasma", vthost::testing::frameOf("THIRD", 3));
    terminal->writeToScreen("more\r\n");
    turn();
    CHECK(row() == "THIRD");

    host.unsubscribeStream(&mirror);
    host.unsubscribeStream(&watcher);
}

TEST_CASE("SessionHost.userVar.hostRowFollowsTheVariable", "[vthost][host][uservar]")
{
    // A client runs no parser, so a {UserVar} segment is drawn here, extensions or none: the row is
    // repainted as the program's SetUserVar arrives, and sent on to an attached client.
    struct Mirror final: vthost::SessionStreamEvents
    {
        int updates = 0;
        void sessionScreenUpdated(vtworkspace::SessionId /*session*/) override { ++updates; }
    };

    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto settings = vtbackend::Settings {};
    settings.statusDisplayType = vtbackend::StatusDisplayType::Indicator;
    settings.indicatorStatusLine.left = "[{UserVar:foo}]";
    settings.indicatorStatusLine.middle.clear();
    settings.indicatorStatusLine.right.clear();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              std::move(settings),
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto const* tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto* terminal = host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    auto mirror = Mirror {};
    host.subscribeStream(&mirror);

    auto const turn = [&] {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };
    auto const row = [&] {
        auto const _ = std::lock_guard { *terminal };
        return terminal->indicatorStatusLineDisplay().grid().lineAt(vtbackend::LineOffset(0)).toUtf8Trimmed();
    };
    turn();
    CHECK(row() == "[]");

    terminal->writeToScreen("\033]1337;SetUserVar=foo=dmlt\a"); // "vim"
    turn();
    CHECK(row() == "[vim]");

    host.unsubscribeStream(&mirror);
}

TEST_CASE("SessionHost.extension.hostRowCarriesTheGitBranch", "[vthost][host][extensions][git]")
{
    // A row an extension draws is the host's, {Git} included: the client mirrors it, and for a client on
    // another machine it is the only place the branch can come from. A branch the host's lookup finds after
    // the row was drawn is repainted and sent, as an extension's frame is.
    struct Mirror final: vthost::SessionStreamEvents
    {
        int updates = 0;
        void sessionScreenUpdated(vtworkspace::SessionId /*session*/) override { ++updates; }
    };

    auto files = core::platform::testing::InMemoryFileSystem {};
    files.addFile("/r/.git/HEAD", "ref: refs/heads/main\n");
    REQUIRE(files.createDirectories("/r/src"));
    auto git = vtbackend::test::InMemoryGitFileSystem { files };
    auto lookups = core::async::testing::ManualExecutor {};

    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    hosting->prepare = [](vtbackend::FakeStatusLineExtensions& fake) {
        fake.publish("ext", vthost::testing::frameOf("E"));
    };
    auto settings = vtbackend::Settings {};
    settings.statusDisplayType = vtbackend::StatusDisplayType::Indicator;
    settings.indicatorStatusLine.left = "{Extension:ext} {Git}";
    settings.indicatorStatusLine.middle.clear();
    settings.indicatorStatusLine.right.clear();
    auto host =
        SessionHost { loop,
                      [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                          return std::make_unique<vtpty::MockPty>(size);
                      },
                      std::move(settings),
                      core::defaultEnvironment(),
                      vthost::SessionHostConfig {
                          .pumping = vthost::SessionPumping::Manual,
                          .fileSystem = files,
                          .git = vtbackend::GitHeadServices { .executor = lookups, .fileSystem = git },
                          .extensions = hosting,
                      } };
    auto const* tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto* terminal = host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    auto mirror = Mirror {};
    host.subscribeStream(&mirror);

    auto const turn = [&] {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };
    auto const row = [&] {
        auto const _ = std::lock_guard { *terminal };
        return terminal->indicatorStatusLineDisplay().grid().lineAt(vtbackend::LineOffset(0)).toUtf8Trimmed();
    };
    // The lookups the repaints asked for, run as the probe thread would, and what their answers ask of the
    // loop.
    auto const settle = [&] {
        turn();
        lookups.drain();
        turn();
    };

    terminal->writeToScreen("\033]7;file:///r/src\033\\");
    settle();
    CHECK(row() == "E main");

    // A branch switch the shell's next directory report reveals reaches the client too.
    REQUIRE(files.writeFile("/r/.git/HEAD", "ref: refs/heads/next\n"));
    terminal->writeToScreen("\033]7;file:///r/src\033\\");
    turn();
    auto const before = mirror.updates;
    CHECK(row() == "E main");
    lookups.drain();
    turn();
    CHECK(row() == "E next");
    CHECK(mirror.updates > before);

    host.unsubscribeStream(&mirror);
}

TEST_CASE("SessionHost.extension.foregroundPollFollowsLoadedSubscriptions", "[vthost][host][extensions]")
{
    // What an extension follows is known only once it has loaded on its lane -- after its build was swapped
    // in and the replace was told. The frame it publishes then is what arms the poll, and one published after
    // it stopped following disarms it at the next tick.
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    REQUIRE(host.createTab() != nullptr);
    auto& extensions = *hosting->sessions.front();
    auto const turn = [&] {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };

    // The build lands: replaced while nothing is loaded, so nothing is followed yet.
    extensions.replaced();
    turn();
    REQUIRE_FALSE(host.pollsForegroundProcesses());

    // Loaded, it follows the foreground process, and publishes its first frame.
    extensions.fake.subscribe(
        vtbackend::StatusLineEventKinds { vtbackend::StatusLineEventKind::ForegroundProcess });
    extensions.publish("echo", vthost::testing::frameOf("loaded"));
    turn();
    CHECK(host.pollsForegroundProcesses());

    // A frame published after it stopped following: the next tick does not re-arm.
    extensions.fake.subscribe(vtbackend::StatusLineEventKinds {});
    extensions.publish("echo", vthost::testing::frameOf("idle", 2));
    clock.advance(std::chrono::milliseconds { 1100 });
    turn();
    CHECK_FALSE(host.pollsForegroundProcesses());
}

TEST_CASE("SessionHost.extension.foregroundPollAfterReplace", "[vthost][host][extensions]")
{
    // A replace tells of extensions that have not loaded yet: what they follow is not what the ones before
    // them did, so the next frame that says they follow the foreground process arms the poll again.
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    REQUIRE(host.createTab() != nullptr);
    auto& extensions = *hosting->sessions.front();
    auto const turn = [&] {
        clock.advance(std::chrono::milliseconds { 1100 });
        for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };
    auto const following =
        vtbackend::StatusLineEventKinds { vtbackend::StatusLineEventKind::ForegroundProcess };
    // A set that has loaded and follows the foreground process.
    auto const loadFollowing = [&](int generation) {
        extensions.fake.subscribe(following);
        extensions.publish("echo", vthost::testing::frameOf("loaded", static_cast<uint64_t>(generation)));
        turn();
    };
    // A replace: the new set has not loaded, so it follows nothing yet.
    auto const replaceUnloaded = [&] {
        extensions.fake.subscribe(vtbackend::StatusLineEventKinds {});
        extensions.replaced();
        turn();
    };

    extensions.replaced();
    loadFollowing(1);
    REQUIRE(host.pollsForegroundProcesses());

    SECTION("a follower replaced by another follower")
    {
        replaceUnloaded();
        CHECK_FALSE(host.pollsForegroundProcesses());
        loadFollowing(2);
        CHECK(host.pollsForegroundProcesses());
    }

    SECTION("a follower replaced by none, then by a follower")
    {
        replaceUnloaded();
        CHECK_FALSE(host.pollsForegroundProcesses());
        replaceUnloaded();
        loadFollowing(2);
        CHECK(host.pollsForegroundProcesses());
    }
}

TEST_CASE("SessionHost.extension.questionOutlivesTheAskingSession", "[vthost][host][extensions]")
{
    // Two panes run the same extension, and both ask; the question is asked once, in the first. That pane
    // exits before anyone answers: a runner asks only once, so the question must not go with it. It moves to
    // the other pane whose extensions run, and is told again there.
    struct Asked final: vthost::SessionStreamEvents
    {
        void sessionPermissionRequested(vtworkspace::SessionId session,
                                        vthost::proto::PermissionRequest const& request) override
        {
            asked.emplace_back(session.value, request.session);
        }
        std::vector<std::pair<uint64_t, uint64_t>> asked; ///< The session told of, and the one it names.
    };

    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    auto const* first = host.createTab();
    REQUIRE(first != nullptr);
    auto const firstSession = first->rootPane()->session();
    auto const* second = host.createTab();
    REQUIRE(second != nullptr);
    auto const secondSession = second->rootPane()->session();
    REQUIRE(hosting->sessions.size() == 2);
    auto observer = Asked {};
    host.subscribeStream(&observer);
    auto const turn = [&] {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };

    auto const question = vthost::proto::PermissionRequest { .session = 0,
                                                             .hostId = "git@/ext/git.wasm",
                                                             .name = "git",
                                                             .version = 1,
                                                             .digest = "d1",
                                                             .commands = {} };
    hosting->sessions[0]->askPermission(question);
    hosting->sessions[1]->askPermission(question);
    turn();
    REQUIRE(host.pendingPermissionRequests().size() == 1);
    REQUIRE(host.pendingPermissionRequests().front().session == firstSession.value);

    SECTION("the asking pane exits: another pane with extensions inherits the question")
    {
        host.handleSessionExit(firstSession);
        REQUIRE(host.pendingPermissionRequests().size() == 1);
        CHECK(host.pendingPermissionRequests().front().session == secondSession.value);
        REQUIRE_FALSE(observer.asked.empty());
        CHECK(observer.asked.back() == std::pair { secondSession.value, secondSession.value });
    }

    SECTION("no pane with extensions remains: the question goes")
    {
        host.handleSessionExit(firstSession);
        host.handleSessionExit(secondSession);
        CHECK(host.pendingPermissionRequests().empty());
    }
    host.unsubscribeStream(&observer);
}

TEST_CASE("SessionHost.extension.replacedHearTheForegroundProcess", "[vthost][host][extensions]")
{
    // The poll tells each program once, so the extensions a reload brings, while the same program keeps
    // running, hear it from the terminal: what extensionsReplaced() has it replay.
    using vtbackend::StatusLineEvent;
    using vtbackend::StatusLineEvents::ForegroundProcessChanged;
    // A real backend: a replace that leaves an extension following the foreground process arms the poll.
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };
    auto const* const tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto& extensions = *hosting->sessions.front();
    auto* const terminal = host.terminal(tab->rootPane()->session());
    REQUIRE(terminal != nullptr);
    extensions.fake.subscribe(
        vtbackend::StatusLineEventKinds { vtbackend::StatusLineEventKind::ForegroundProcess });
    extensions.replaced();
    {
        // What the poll does once it saw vim: tells it, under the lock, and never again while it runs.
        auto const guard = std::lock_guard { *terminal };
        terminal->foregroundProcessChanged("vim");
    }
    auto const vim = StatusLineEvent { ForegroundProcessChanged { .name = "vim" } };
    REQUIRE(std::ranges::count(extensions.fake.posted(), vim) == 1);

    extensions.replaced();
    CHECK(std::ranges::count(extensions.fake.posted(), vim) == 2);
}

#ifdef CONTOUR_EXTENSIONS

namespace
{

/// A command capture that runs nothing: it counts the runs, and holds each until the daemon's command
/// shutdown is requested or the run's own timeout passes -- a command that would run for its timeout. A
/// run's own stop is not heeded: the case pins that the daemon's shutdown alone ends it.
class HoldingCapture final: public vtpty::CommandCapture
{
  public:
    explicit HoldingCapture(core::async::StopToken shutdown): _shutdown { std::move(shutdown) } {}

    [[nodiscard]] std::expected<std::string, vtpty::CommandCaptureError> run(
        std::string_view /*command*/,
        std::chrono::milliseconds timeout,
        core::async::StopToken /*stop*/) override
    {
        runs.fetch_add(1);
        lastTimeout.store(timeout);
        auto const until = std::chrono::steady_clock::now() + timeout;
        while (!_shutdown.stop_requested() && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        return std::unexpected(
            vtpty::CommandCaptureError { .kind = vtpty::CommandCaptureError::Kind::Cancelled, .cause = {} });
    }

    std::atomic<int> runs = 0;
    std::atomic<std::chrono::milliseconds> lastTimeout {};

  private:
    core::async::StopToken _shutdown;
};

/// What a stream observer saw of a session's status-line extensions, and when.
struct ExtensionTimeline final: vthost::SessionStreamEvents
{
    std::function<bool()> rowShowsPending;
    std::optional<std::chrono::steady_clock::time_point> asked;
    std::optional<std::chrono::steady_clock::time_point> shown;

    void sessionPermissionRequested(vtworkspace::SessionId, vthost::proto::PermissionRequest const&) override
    {
        if (!asked)
            asked = std::chrono::steady_clock::now();
    }
    void sessionScreenUpdated(vtworkspace::SessionId) override
    {
        if (!shown && rowShowsPending && rowShowsPending())
            shown = std::chrono::steady_clock::now();
    }
};

/// A daemon's extensions, on the real runtime, and a host running one session that shows them in its
/// indicator row. Declared in the order they must go: the host first, then the extensions it owns, before
/// the loop they post to.
struct DaemonExtensionsHarness
{
    /// @param module The extension's module bytes.
    /// @param permission What the user allows its commands.
    /// @param config The extension's settings.
    /// @param extensionLimits What the extension may use.
    DaemonExtensionsHarness(std::string const& module,
                            vtextension::CommandPermission permission,
                            vtextension::ConfigMap config = {},
                            vtextension::ExtensionLimits extensionLimits = {}):
        limits { extensionLimits }
    {
        REQUIRE(fileSystem.files.writeFile(modulePath, module).has_value());
        auto made = std::make_shared<vthost::DaemonExtensions>(
            vthost::DaemonExtensionsConfig {
                .declared = vtextension::DeclaredExtensions { .extensions = { vtextension::DeclaredExtension {
                                                                  .name = "spawner",
                                                                  .path = modulePath,
                                                                  .config = std::move(config),
                                                                  .runCommand = permission } },
                                                              .takeOver = std::nullopt },
                .runtime =
                    vtextension::ExtensionRuntimeConfig { .grantsFile = "/config/extension-grants.daemon.txt",
                                                          .bundledDirectories = {},
                                                          .workerCount = 1,
                                                          .limits = limits } },
            vthost::DaemonExtensionServices {
                .runtime = vtextension::ExtensionRuntimeServices { .backend = *wasmBackend,
                                                                   .capture = capture,
                                                                   .wallClock = wallClock,
                                                                   .localTime = localTime,
                                                                   .environment = core::defaultEnvironment(),
                                                                   .fileSystem = fileSystem },
                .commandShutdown = commandShutdown });
        extensions = made.get();
        auto settings = vtbackend::Settings {};
        settings.indicatorStatusLine.left = "[{Extension:spawner}]";
        settings.indicatorStatusLine.middle.clear();
        settings.indicatorStatusLine.right.clear();
        // The host is the extensions' only owner, as in a daemon: they go with it.
        host = std::make_unique<SessionHost>(
            loop,
            [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                return std::make_unique<vtpty::MockPty>(size);
            },
            std::move(settings),
            core::defaultEnvironment(),
            vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                        .extensions = std::move(made) });
    }

    /// @return The session's indicator row.
    [[nodiscard]] std::string indicatorText(vtworkspace::SessionId session) const
    {
        auto* const terminal = host->terminal(session);
        auto const guard = std::lock_guard { *terminal };
        return terminal->indicatorStatusLineDisplay().grid().lineAt(vtbackend::LineOffset(0)).toUtf8Trimmed();
    }

    /// Turns the loop until @p done holds, or for @p bound at most.
    void turnUntil(std::function<bool()> const& done,
                   std::chrono::milliseconds bound = std::chrono::seconds { 20 })
    {
        auto const deadline = std::chrono::steady_clock::now() + bound;
        loop.blockOn(core::net::pollUntil(
            &loop, [&] { return done() || std::chrono::steady_clock::now() > deadline; }));
    }

    /// What the extensions' engines are created from; first, so that it outlives them.
    std::unique_ptr<vtextension::wasm::IWasmBackend> wasmBackend =
        vtextension::wasm::makeDefaultBackend(vtextension::wasm::BackendConfig {});
    std::filesystem::path modulePath { "/extensions/spawner.wasm" };
    vthost::testing::GatedFileSystem fileSystem;
    core::async::StopSource commandShutdown;
    HoldingCapture capture { commandShutdown.get_token() };
    core::platform::SystemWallClock wallClock;
    vtbackend::LocalTimeConverter localTime { &vtbackend::fixedOffsetLocalTime<> };
    vtextension::ExtensionLimits limits {};
    std::unique_ptr<core::net::IoBackend> source = core::net::makeDefaultBackend();
    core::net::EventLoop loop { *source };
    vthost::DaemonExtensions* extensions = nullptr; ///< Owned by the host.
    std::unique_ptr<SessionHost> host;
};

} // namespace

TEST_CASE("SessionHost.extension.buildInFlightAtTeardown", "[vthost][host][extensions]")
{
    // A build still loading as the host goes finishes on the build thread and posts its result to the loop.
    // That result holds the engine, which must be released to the runtime that is still alive -- on the
    // loop, with no host it could reach. ASan is the judge.
    auto h = DaemonExtensionsHarness { "not a module", vtextension::CommandPermission::Deny };
    REQUIRE(h.host->createTab() != nullptr);
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 20 };
    while (!h.fileSystem.entered() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    REQUIRE(h.fileSystem.entered());

    // The loader is let go only while the host is being destroyed, which joins the build thread.
    auto opener = std::thread { [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds { 100 });
        h.fileSystem.open();
    } };
    h.host.reset();
    opener.join();
    // What a daemon's loop does after its host: it turns once more, then goes.
    std::ignore = h.loop.runOnce(std::chrono::milliseconds { 0 });
    SUCCEED("the build's result was released while the runtime lived");
}

TEST_CASE("SessionHost.extension.controlVerb", "[vthost][host][extensions][control][threading]")
{
    // A daemon-hosted extension calls a control verb on its worker; the daemon's loop serves it through the
    // control API, as the extension's pane, once the user granted the manifest's `control read`. The guest
    // shows what it was answered: the refusal first, then the daemon's version.
    auto const module = vtextension::testing::withManifest(
        vtextension::testing::toModule(vtextension::testing::ControlReportingModule),
        "name = reporter\nversion = 1\ncontrol read\n");
    auto h =
        DaemonExtensionsHarness { std::string(reinterpret_cast<char const*>(module.data()), module.size()),
                                  vtextension::CommandPermission::Ask };
    auto wall = core::platform::ManualWallClock {};
    auto const service = vthost::control::ControlService {
        *h.host,
        vthost::control::ControlServiceConfig { .version = "e2e-1.2.3", .socketPath = "", .clock = wall }
    };
    h.fileSystem.open();
    REQUIRE(h.host->createTab() != nullptr);
    auto const session = h.host->model().workspace(h.host->workspaceId())->activeTab()->rootPane()->session();
    auto client = vthost::SessionStreamEvents {};
    h.host->subscribeStream(&client);

    // The worker writes the indicator, the loop records the question it posts: wait for both.
    h.turnUntil([&] {
        return h.indicatorText(session).contains("not granted yet")
               && !h.host->pendingPermissionRequests().empty();
    });
    INFO(h.indicatorText(session));
    CHECK(h.indicatorText(session).contains("needs grant 'read': not granted yet"));
    REQUIRE(h.host->pendingPermissionRequests().size() == 1);
    auto const request = h.host->pendingPermissionRequests().front();
    CHECK(request.control == std::vector<std::string> { "read" });

    h.host->answerPermission(request.hostId, request.digest, vthost::GrantState::Granted);
    h.turnUntil([&] { return h.indicatorText(session).contains("e2e-1.2.3"); });
    CHECK(h.indicatorText(session).contains("e2e-1.2.3"));
    h.host->unsubscribeStream(&client);
}

TEST_CASE("SessionHost.extension.controlClosesItsOwnPane", "[vthost][host][extensions][control][threading]")
{
    // A daemon-hosted extension closes its own pane. The loop serves the close, which destroys the pane's
    // extensions -- the caller among them -- before it answers. Destroying them must not wait for the call
    // in flight: that would hold the loop, every session's, until the guest's deadline passed.
    auto const module = vtextension::testing::withManifest(
        vtextension::testing::toModule(vtextension::testing::PaneClosingModule),
        "name = closer\nversion = 1\ncontrol write\n");
    // A deadline far beyond the test's run: a loop that waits for it is told apart from one that does not.
    auto limits = vtextension::ExtensionLimits {};
    limits.callDeadline = std::chrono::seconds { 60 };
    auto h =
        DaemonExtensionsHarness { std::string(reinterpret_cast<char const*>(module.data()), module.size()),
                                  vtextension::CommandPermission::Ask,
                                  {},
                                  limits };
    auto wall = core::platform::ManualWallClock {};
    auto const service = vthost::control::ControlService {
        *h.host,
        vthost::control::ControlServiceConfig { .version = "e2e-1.2.3", .socketPath = "", .clock = wall }
    };
    h.fileSystem.open();
    REQUIRE(h.host->createTab() != nullptr);
    auto const session = h.host->model().workspace(h.host->workspaceId())->activeTab()->rootPane()->session();
    auto client = vthost::SessionStreamEvents {};
    h.host->subscribeStream(&client);

    // The worker writes the indicator, the loop records the question it posts: wait for both.
    h.turnUntil([&] {
        return h.indicatorText(session).contains("not granted yet")
               && !h.host->pendingPermissionRequests().empty();
    });
    INFO(h.indicatorText(session));
    CHECK(h.indicatorText(session).contains("needs grant 'write': not granted yet"));
    REQUIRE(h.host->pendingPermissionRequests().size() == 1);
    auto const request = h.host->pendingPermissionRequests().front();

    auto const granted = std::chrono::steady_clock::now();
    h.host->answerPermission(request.hostId, request.digest, vthost::GrantState::Granted);
    h.turnUntil([&] { return h.host->terminal(session) == nullptr; });
    CHECK(h.host->terminal(session) == nullptr);
    // Far below the deadline the loop would otherwise have been held for.
    CHECK(std::chrono::steady_clock::now() - granted < std::chrono::seconds { 30 });
    h.host->unsubscribeStream(&client);
}

    #ifdef VTHOST_TEST_ECHO_WASM
TEST_CASE("SessionHost.extension.noFont", "[vthost][host][extensions][guest]")
{
    // A daemon draws in no font, and the native protocol carries no client's: its terminals are never told
    // one, so an extension's `state` reports the font as zeros, which the world documents as unknown. The
    // echo guest, as the harness's one extension, renders the state it read at load.
    auto in = std::ifstream { VTHOST_TEST_ECHO_WASM, std::ios::binary };
    REQUIRE(in.good());
    auto const module =
        std::string { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
    auto h =
        DaemonExtensionsHarness { module, vtextension::CommandPermission::Deny, { { "state", "describe" } } };
    h.fileSystem.open();
    REQUIRE(h.host->createTab() != nullptr);
    auto const session = h.host->model().workspace(h.host->workspaceId())->activeTab()->rootPane()->session();
    // A client is attached: the daemon repaints the row only for one to be sent.
    auto client = vthost::SessionStreamEvents {};
    h.host->subscribeStream(&client);

    h.turnUntil([&] { return h.indicatorText(session).contains("pt "); });
    INFO(h.indicatorText(session));
    CHECK(h.indicatorText(session).ends_with(";0pt 0x0]"));
    h.host->unsubscribeStream(&client);
}
    #else
TEST_CASE("SessionHost.extension.noFont", "[vthost][host][extensions][guest]")
{
    SKIP("the echo test guest is not built (CONTOUR_EXTENSIONS_BUNDLED=OFF)");
}
    #endif

    #ifdef VTHOST_TEST_SPAWNER_WASM

namespace
{

/// @return The bytes of the `spawner` test guest, which runs `echo {word}` and renders the outcome.
[[nodiscard]] std::string spawnerModule()
{
    auto in = std::ifstream { VTHOST_TEST_SPAWNER_WASM, std::ios::binary };
    REQUIRE(in.good());
    return std::string { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
}

} // namespace

TEST_CASE("SessionHost.extension.askNoClient", "[vthost][host][extensions][guest]")
{
    // With no client attached nobody can answer the extension's question: its command call fails as pending,
    // at once, the question waits for a client, and nothing blocks -- neither its worker nor the loop.
    auto h = DaemonExtensionsHarness { spawnerModule(), vtextension::CommandPermission::Ask };
    h.fileSystem.open();
    auto timeline = ExtensionTimeline {};
    h.host->subscribeStream(&timeline);
    REQUIRE(h.host->createTab() != nullptr);
    auto const session = h.host->model().workspace(h.host->workspaceId())->activeTab()->rootPane()->session();
    timeline.rowShowsPending = [&] {
        return h.indicatorText(session) == "[err:pending]";
    };

    // Both awaited, as they reach the loop in two posts that may arrive in either order: the question is
    // posted before the frame is published, but a repaint posted earlier -- the runner's start -- may pick
    // the frame up first, a turn ahead of the question.
    h.turnUntil([&] { return timeline.asked.has_value() && timeline.shown.has_value(); });
    h.host->unsubscribeStream(&timeline);

    CHECK(h.indicatorText(session) == "[err:pending]");
    REQUIRE(timeline.asked.has_value());
    REQUIRE(timeline.shown.has_value());
    // The question opened while the call ran, and the frame it rendered came within the call's own deadline
    // of it: a call that waited for an answer would never have rendered at all.
    CHECK(std::chrono::abs(*timeline.shown - *timeline.asked)
          < h.limits.callDeadline + std::chrono::milliseconds { 250 });
    CHECK(h.capture.runs.load() == 0);
    REQUIRE(h.host->pendingPermissionRequests().size() == 1);
    auto const& request = h.host->pendingPermissionRequests().front();
    CHECK(request.session == session.value);
    CHECK(request.name == "spawner");
    CHECK(request.hostId == "spawner@/extensions/spawner.wasm");
    REQUIRE(request.commands.size() == 1);
    CHECK(request.commands.front().argv == std::vector<std::string> { "echo", "{word}" });
    CHECK(h.extensions->lookup(request.hostId, request.digest) == vthost::GrantState::Pending);
    CHECK(h.extensions->runningWorkers() == 1);
}

TEST_CASE("SessionHost.extension.commandInFlightAtTeardown", "[vthost][host][extensions][guest]")
{
    // A command an extension runs as the host goes is cancelled, not waited out for its timeout: the
    // daemon exits when asked to.
    auto h = DaemonExtensionsHarness { spawnerModule(), vtextension::CommandPermission::Allow };
    h.fileSystem.open();
    REQUIRE(h.host->createTab() != nullptr);
    h.turnUntil([&] { return h.capture.runs.load() > 0; });
    REQUIRE(h.capture.runs.load() > 0);
    REQUIRE(h.capture.lastTimeout.load() >= std::chrono::seconds { 1 });

    auto const started = std::chrono::steady_clock::now();
    h.host.reset();
    CHECK(std::chrono::steady_clock::now() - started < h.capture.lastTimeout.load() / 2);
}

    #else

TEST_CASE("SessionHost.extension.askNoClient", "[vthost][host][extensions][guest]")
{
    SKIP("the spawner test guest is not built (CONTOUR_EXTENSIONS_BUNDLED=OFF)");
}

TEST_CASE("SessionHost.extension.commandInFlightAtTeardown", "[vthost][host][extensions][guest]")
{
    SKIP("the spawner test guest is not built (CONTOUR_EXTENSIONS_BUNDLED=OFF)");
}

    #endif
#endif

namespace
{

/// @param mainShell What the default profile "main" runs.
/// @param mainHistory The scrollback "main" keeps.
/// @return The catalog the profile cases resolve in: "main" (the default), "build" running /bin/build-shell
///         with 5000 lines, "ops" /bin/ops-shell with 2000.
std::shared_ptr<vthost::ProfileCatalog const> profileCatalog(
    std::string mainShell = "/bin/zsh", vtbackend::LineCount mainHistory = vtbackend::LineCount(1000))
{
    using vthost::testing::fakeProfile;
    auto main = fakeProfile(std::move(mainShell), mainHistory);
    main.shell.env["ONLY_MAIN"] = "1"; // set by the default profile alone
    auto ops = fakeProfile("/bin/ops-shell", vtbackend::LineCount(2000));
    ops.sandbox = vthost::SandboxEscape::Contained; // escape_sandbox: false, unlike the default
    return std::make_shared<vthost::testing::FakeProfileCatalog>(
        std::map<std::string, vthost::ResolvedProfile> {
            { "main", std::move(main) },
            { "build", fakeProfile("/bin/build-shell", vtbackend::LineCount(5000)) },
            { "ops", ops },
        },
        "main");
}

/// A host over @ref profileCatalog that records the shell every session it spawns was given, on a loop
/// timed by a clock the case advances.
struct ProfileHost
{
    explicit ProfileHost(vtworkspace::Layout layout = {},
                         std::shared_ptr<vthost::ProfileCatalog const> catalog = profileCatalog()):
        host { loop,
               [this](vtbackend::PageSize size,
                      std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                   programs.push_back(commandOverride ? commandOverride->program : std::string {});
                   shells.push_back(commandOverride.value_or(vtpty::Process::ExecInfo {}));
                   return std::make_unique<vtpty::MockPty>(size);
               },
               vtbackend::Settings {},
               core::defaultEnvironment(),
               vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                           .startupLayout = std::move(layout),
                                           .profiles = std::move(catalog),
                                           .profilePtys = recordProfileSpawn() } }
    {
    }

    core::platform::ManualClock clock { core::platform::SteadyTimePoint {} + std::chrono::seconds { 10 } };
    std::unique_ptr<core::net::IoBackend> source = core::net::makeDefaultBackend();
    core::net::EventLoop loop { *source, clock };
    std::vector<std::string> programs {};            ///< The program each spawn was given, in spawn order.
    std::vector<vtpty::Process::ExecInfo> shells {}; ///< The whole shell each spawn was given, in order.
    std::vector<vthost::SandboxEscape> sandboxes {}; ///< The sandbox policy each profile spawn was given.

    /// @return A profile PTY factory recording what each spawn was given, as the PtyFactory above does.
    [[nodiscard]] vthost::ProfilePtyFactory recordProfileSpawn()
    {
        return [this](vtbackend::PageSize size,
                      vtpty::Process::ExecInfo const& shell,
                      vthost::SandboxEscape sandbox) {
            programs.push_back(shell.program);
            shells.push_back(shell);
            sandboxes.push_back(sandbox);
            return std::make_unique<vtpty::MockPty>(size);
        };
    }
    SessionHost host;

    /// @return The session hosted in @p tab's first pane.
    [[nodiscard]] vtworkspace::SessionId sessionOf(vtworkspace::Tab const& tab) const
    {
        return tab.rootPane()->isLeaf() ? tab.rootPane()->session() : tab.rootPane()->first()->session();
    }
};

} // namespace

TEST_CASE("a session spawned under a profile name runs that profile's shell and settings",
          "[vthost][profiles]")
{
    auto h = ProfileHost {};
    auto const* tab = h.host.createTab({ .profileName = "build" });
    REQUIRE(tab != nullptr);
    auto const session = h.sessionOf(*tab);
    REQUIRE(h.programs == std::vector<std::string> { "/bin/build-shell" });
    CHECK(h.host.terminal(session)->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(5000) });
    CHECK(h.host.hostedSession(session)->profileName() == "build");
}

TEST_CASE("a client's light/dark preference re-seeds the session's palette from its profile",
          "[vthost][profiles][colors]")
{
    auto h = ProfileHost { {}, std::make_shared<vthost::testing::FakeDualPaletteCatalog>() };
    auto stream = StreamRecorder {};
    h.host.subscribeStream(&stream);
    auto const* tab = h.host.createTab({ .profileName = "main" });
    REQUIRE(tab != nullptr);
    auto const session = h.sessionOf(*tab);
    auto& terminal = *h.host.terminal(session);
    auto const perform = [&](vthost::proto::EngineOperation operation) {
        return h.host.performOperation(
            vthost::proto::PerformOperation { .session = session.value, .operation = operation });
    };
    constexpr auto OscSetBackground = std::string_view { "\033]11;rgb:12/34/56\033\\" };
    REQUIRE(terminal.colorPalette().defaultBackground
            == vthost::testing::FakeDualPaletteCatalog::LightBackground);
    stream.screens.clear();

    SECTION("dark colors swap in the profile's dark palette, and every mirror is told")
    {
        CHECK(perform(vthost::proto::EngineOperation::UseDarkColors).has_value());
        CHECK(terminal.colorPalette().defaultBackground
              == vthost::testing::FakeDualPaletteCatalog::DarkBackground);
        CHECK(std::ranges::count(stream.screens, session.value) == 1);

        CHECK(perform(vthost::proto::EngineOperation::UseLightColors).has_value());
        CHECK(terminal.colorPalette().defaultBackground
              == vthost::testing::FakeDualPaletteCatalog::LightBackground);
    }

    SECTION("the preference a session already shows leaves what a program set alone")
    {
        terminal.writeToScreen(OscSetBackground);
        auto const programBackground = terminal.colorPalette().defaultBackground;
        REQUIRE(programBackground != vthost::testing::FakeDualPaletteCatalog::LightBackground);

        // The host's own preference: a client attaching in light mode must not wipe the program's color.
        CHECK(perform(vthost::proto::EngineOperation::UseLightColors).has_value());
        CHECK(terminal.colorPalette().defaultBackground == programBackground);

        CHECK(perform(vthost::proto::EngineOperation::UseDarkColors).has_value());
        CHECK(terminal.colorPalette().defaultBackground
              == vthost::testing::FakeDualPaletteCatalog::DarkBackground);
        // Stating dark again is no change either.
        terminal.writeToScreen(OscSetBackground);
        CHECK(perform(vthost::proto::EngineOperation::UseDarkColors).has_value());
        CHECK(terminal.colorPalette().defaultBackground == programBackground);
    }
}

TEST_CASE("two sessions of a dark client keep the dark palette across tab switches",
          "[vthost][profiles][colors]")
{
    // The owner's sequence: the first tab is born under the host's light palette, a second one after the
    // client knows it is dark; switching to the first and back to the second must leave both dark.
    auto h = ProfileHost { {}, std::make_shared<vthost::testing::FakeDualPaletteCatalog>() };
    auto stream = StreamRecorder {};
    h.host.subscribeStream(&stream);
    auto const* first = h.host.createTab({ .profileName = "main" });
    REQUIRE(first != nullptr);
    auto const* second = h.host.createTab({ .profileName = "main" });
    REQUIRE(second != nullptr);
    auto const firstId = h.sessionOf(*first);
    auto const secondId = h.sessionOf(*second);
    auto const background = [&](vtworkspace::SessionId id) {
        return h.host.terminal(id)->colorPalette().defaultBackground;
    };
    auto const state = [&](vtworkspace::SessionId id, vthost::proto::EngineOperation operation) {
        REQUIRE(h.host
                    .performOperation(
                        vthost::proto::PerformOperation { .session = id.value, .operation = operation })
                    .has_value());
    };

    state(firstId, vthost::proto::EngineOperation::UseDarkColors);
    state(secondId, vthost::proto::EngineOperation::UseDarkColors);

    // Switching tabs: each pane states what it shows again as it is bound, a second client attaches and
    // the screens redraw.
    auto switching = StreamRecorder {};
    for (auto const id: { firstId, secondId, firstId, secondId })
    {
        h.host.subscribeStream(&switching);
        state(id, vthost::proto::EngineOperation::UseDarkColors);
        h.host.terminal(id)->writeToScreen("redraw\r\n");
        h.host.unsubscribeStream(&switching);
        CHECK(background(firstId) == vthost::testing::FakeDualPaletteCatalog::DarkBackground);
        CHECK(background(secondId) == vthost::testing::FakeDualPaletteCatalog::DarkBackground);
    }
}

TEST_CASE("a profile's shell still learns the pane's own ids", "[vthost][profiles][ids]")
{
    // A profile that sets a CONTOUR_PANE of its own loses to the real one, and keeps its other variables.
    auto main = vthost::testing::fakeProfile("/bin/zsh", vtbackend::LineCount(1000));
    main.shell.env["A"] = "1";
    main.shell.env["CONTOUR_PANE"] = "bogus";
    auto catalog = std::make_shared<vthost::testing::FakeProfileCatalog>(
        std::map<std::string, vthost::ResolvedProfile> { { "main", std::move(main) } }, "main");
    auto h = ProfileHost { {}, catalog };
    REQUIRE(h.host.createTab() != nullptr);
    REQUIRE(h.shells.size() == 1);
    CHECK(h.shells.back().env.at("A") == "1");
    CHECK(h.shells.back().env.at("CONTOUR_PANE").starts_with("pane:"));
    CHECK(h.shells.back().env.at("CONTOUR_TAB").starts_with("tab:"));
    CHECK(h.shells.back().env.at("CONTOUR_WORKSPACE").starts_with("workspace:"));
}

TEST_CASE("an unknown profile name runs the host's default profile", "[vthost][profiles]")
{
    // Review focus 4: a Windows laptop's pwsh profile against a Linux host -- the session still runs.
    auto h = ProfileHost {};
    auto const* tab = h.host.createTab({ .profileName = "pwsh" });
    REQUIRE(tab != nullptr);
    CHECK(h.programs == std::vector<std::string> { "/bin/zsh" });
    CHECK(h.host.hostedSession(h.sessionOf(*tab))->profileName() == "main");
}

TEST_CASE("a startup layout pane's profile is honoured", "[vthost][profiles]")
{
    auto tab = vtworkspace::LayoutTab {};
    tab.profile = "build";
    tab.root.orientation = vtworkspace::SplitState::Horizontal;
    tab.root.children.emplace_back();
    tab.root.children.emplace_back();
    tab.root.children.back().profile = "ops";
    auto h = ProfileHost { vtworkspace::Layout { .tabs = { tab } } };
    CHECK(h.programs == std::vector<std::string> { "/bin/build-shell", "/bin/ops-shell" });
}

TEST_CASE("a session named no profile runs the host's default profile", "[vthost][profiles]")
{
    auto h = ProfileHost {};
    auto const* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    CHECK(h.programs == std::vector<std::string> { "/bin/zsh" });
    CHECK(h.host.terminal(h.sessionOf(*tab))->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(1000) });
    // Unnamed, so it follows whichever profile is the default.
    CHECK(h.host.hostedSession(h.sessionOf(*tab))->profileName().empty());
}

TEST_CASE("a session spawned under another profile carries none of the default profile's environment",
          "[vthost][profiles]")
{
    auto h = ProfileHost {};
    REQUIRE(h.host.createTab({ .profileName = "build" }) != nullptr);
    REQUIRE(h.host.createTab() != nullptr);
    REQUIRE(h.shells.size() == 2);
    CHECK_FALSE(h.shells[0].env.contains("ONLY_MAIN"));
    CHECK(h.shells[1].env.at("ONLY_MAIN") == "1");
}

TEST_CASE("after a reload a spawn naming no profile runs the reloaded default", "[vthost][profiles][reload]")
{
    auto h = ProfileHost {};
    h.host.replaceProfiles(profileCatalog("/bin/zsh-next", vtbackend::LineCount(3000)));
    auto const* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    CHECK(h.programs == std::vector<std::string> { "/bin/zsh-next" });
    CHECK(h.host.terminal(h.sessionOf(*tab))->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(3000) });
}

TEST_CASE("a hosted shell replacing the daemon's carries only its own environment", "[vthost][profiles]")
{
    auto base = vtpty::Process::ExecInfo {};
    base.program = "/bin/zsh";
    base.arguments = { "-l" };
    base.env["ONLY_DEFAULT"] = "1";
    auto profile = vtpty::Process::ExecInfo {};
    profile.program = "/bin/fish";
    profile.env["ONLY_WORK"] = "1";
    profile.env["CONTOUR_MUX"] = "/elsewhere";
    auto const hosted = vtpty::Process::Environment { { "CONTOUR_MUX", "/run/contour/default" } };

    auto const replaced = vthost::hostedShellFor(base, profile, vthost::ShellOverride::Replaces, hosted);
    CHECK(replaced.program == "/bin/fish");
    CHECK(replaced.arguments.empty());
    CHECK_FALSE(replaced.env.contains("ONLY_DEFAULT"));
    CHECK(replaced.env.at("ONLY_WORK") == "1");
    CHECK(replaced.env.at("CONTOUR_MUX") == "/run/contour/default"); // the daemon's own still wins

    // A layout pane's directory-only override against a host without profiles keeps the daemon's shell.
    auto pane = vtpty::Process::ExecInfo {};
    pane.workingDirectory = "/tmp/project";
    auto const overlaid = vthost::hostedShellFor(base, pane, vthost::ShellOverride::Overlays, hosted);
    CHECK(overlaid.program == "/bin/zsh");
    CHECK(overlaid.arguments == std::vector<std::string> { "-l" });
    CHECK(overlaid.workingDirectory == "/tmp/project");
    CHECK(overlaid.env.at("ONLY_DEFAULT") == "1");
}

TEST_CASE("replaceProfiles re-limits running sessions and serves new ones from the new catalog",
          "[vthost][profiles][reload]")
{
    auto h = ProfileHost {};
    auto const* tab = h.host.createTab({ .profileName = "main" });
    REQUIRE(tab != nullptr);
    auto const running = h.sessionOf(*tab);
    auto* terminal = h.host.terminal(running);

    h.host.replaceProfiles(profileCatalog("/bin/zsh-next", vtbackend::LineCount(3000)));

    CHECK(terminal->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(3000) });
    CHECK(h.host.terminal(running) == terminal);                  // the same terminal...
    CHECK(h.programs == std::vector<std::string> { "/bin/zsh" }); // ...and no PTY respawned
    REQUIRE(h.host.createTab({ .profileName = "main" }) != nullptr);
    CHECK(h.programs == std::vector<std::string> { "/bin/zsh", "/bin/zsh-next" });
}

TEST_CASE("replaceProfiles tells the extensions of the reload", "[vthost][profiles][reload]")
{
    // A reload is what starts an extension whose host process kept dying again: the daemon's as the GUI's.
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const hosting = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .extensions = hosting } };

    // No catalog, no reload.
    host.replaceProfiles(nullptr);
    CHECK(hosting->reloads == 0);

    host.replaceProfiles(profileCatalog("/bin/zsh-next", vtbackend::LineCount(3000)));
    CHECK(hosting->reloads == 1);
}

TEST_CASE("replaceProfiles leaves the limits a client stated for an unnamed session",
          "[vthost][profiles][reload]")
{
    // A client that shares no ProfileByName states its own settings; the host's default profile is not its.
    auto h = ProfileHost {};
    auto stated = vtbackend::Settings {};
    stated.historyLimits =
        vtbackend::HistoryLimits::plain(vtbackend::MaxHistoryLineCount { vtbackend::LineCount(200) });
    auto const* tab = h.host.createTab({ .settings = stated });
    REQUIRE(tab != nullptr);
    auto* terminal = h.host.terminal(h.sessionOf(*tab));
    auto const before = terminal->settings().historyLimits;
    REQUIRE(before.guaranteed == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(200) });

    h.host.replaceProfiles(profileCatalog("/bin/zsh-next", vtbackend::LineCount(3000)));

    CHECK(terminal->settings().historyLimits == before);
}

TEST_CASE("the reload watcher hands each catalog its hook yields to the host", "[vthost][profiles][reload]")
{
    using namespace std::chrono_literals;
    auto h = ProfileHost {};
    auto const* tab = h.host.createTab({ .profileName = "main" });
    REQUIRE(tab != nullptr);
    auto* terminal = h.host.terminal(h.sessionOf(*tab));

    // A few turns: a deadline that came due is found on a turn after the one that advanced past it.
    auto const turn = [&h] {
        for ([[maybe_unused]] auto const i: std::views::iota(0, 5))
            std::ignore = h.loop.runOnce(0ms);
    };
    auto polls = 0;
    auto next = std::shared_ptr<vthost::ProfileCatalog const> {};
    auto const watcher = vthost::ConfigReloadWatcher { h.loop,
                                                       h.host,
                                                       { .poll =
                                                             [&] {
                                                                 ++polls;
                                                                 return std::exchange(next, nullptr);
                                                             },
                                                         .interval = 2000ms } };
    turn();
    CHECK(polls == 0); // not before its interval

    h.clock.advance(2000ms);
    turn();
    CHECK(polls == 1); // nothing yielded: nothing replaced
    CHECK(terminal->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(1000) });

    next = profileCatalog("/bin/zsh", vtbackend::LineCount(4000));
    h.clock.advance(2000ms);
    turn();
    CHECK(polls == 2);
    CHECK(terminal->settings().historyLimits.guaranteed
          == vtbackend::MaxHistoryLineCount { vtbackend::LineCount(4000) });
}

TEST_CASE("a session takes escape_sandbox from its own profile", "[vthost][profiles]")
{
    // A sandbox setting inherited from the default profile would run a contained profile's shell on the host.
    auto h = ProfileHost {};
    REQUIRE(h.host.createTab({ .profileName = "ops" }) != nullptr);
    REQUIRE(h.host.createTab() != nullptr);
    REQUIRE(h.host.createTab({ .profileName = "nope" }) != nullptr);
    CHECK(h.sandboxes
          == std::vector { vthost::SandboxEscape::Contained,
                           vthost::SandboxEscape::Escapes,
                           vthost::SandboxEscape::Escapes });
}

namespace
{

/// Remembers the order in which a host announced the end of its sessions.
struct EndRecorder final: vthost::SessionStreamEvents
{
    std::vector<std::pair<vtworkspace::SessionId, vthost::SessionEnd>> ended {};
    std::vector<std::string> order {};

    void sessionEnded(vtworkspace::SessionId session, vthost::SessionEnd cause) override
    {
        ended.emplace_back(session, cause);
        order.push_back(std::format("ended({})", session.value));
    }
    void sessionClosed(vtworkspace::SessionId session) override
    {
        order.push_back(std::format("closed({})", session.value));
    }
};

} // namespace

TEST_CASE("SessionHost reports why each session ended", "[vthost][snapshot]")
{
    auto h = HostHarness {};
    auto recorder = EndRecorder {};
    h.host.subscribeStream(&recorder);
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    h.host.splitActivePane(tab->id(), SplitState::Horizontal, 0.5);
    h.host.splitActivePane(tab->id(), SplitState::Horizontal, 0.5);
    REQUIRE(h.host.sessionCount() == 3);
    auto const a = tab->rootPane()->first()->session();
    auto const b = tab->rootPane()->second()->first()->session();
    auto const c = tab->rootPane()->second()->second()->session();

    h.host.closeSession(a);
    h.host.handleSessionExit(b);
    using Entry = std::pair<vtworkspace::SessionId, vthost::SessionEnd>;
    CHECK(recorder.ended
          == std::vector<Entry> { { a, vthost::SessionEnd::Requested }, { b, vthost::SessionEnd::Exited } });
    CHECK(recorder.order
          == std::vector<std::string> { std::format("ended({})", a.value),
                                        std::format("closed({})", a.value),
                                        std::format("ended({})", b.value),
                                        std::format("closed({})", b.value) });

    h.host.endSession(c, vthost::SessionEnd::Killed);
    CHECK(recorder.ended.back() == Entry { c, vthost::SessionEnd::Killed });
    h.host.unsubscribeStream(&recorder);
}

#ifndef _WIN32
namespace
{
    #ifdef __linux__
// How a shell that closed its terminal and lives on ends: the host's close of the master hangs it up.
constexpr auto ClosedTerminalEnd = std::optional { vthost::SessionEnd::Killed };
    #else
// Not asserted elsewhere. macOS detaches a terminal from its session at the terminal's last close, so the
// host's close of the master hangs nobody up, and the shell sleeps on: Exited, its end not known yet when
// the pump asks. FreeBSD ends it either way, depending on whether its hangup lands while the pump waits.
constexpr auto ClosedTerminalEnd = std::optional<vthost::SessionEnd> {};
    #endif
} // namespace

TEST_CASE("a hosted shell killed by a signal ends Killed, one that exits ends Exited",
          "[vthost][snapshot][threading]")
{
    // The PTY reports its hangup before the child is necessarily reaped; the pump's short poll of the exit
    // status is what tells a kill from an exit, and the kill-grace rule of the snapshot rests on it.
    struct Row
    {
        std::string script;
        std::optional<vthost::SessionEnd> expected; ///< Nullopt where how it ends is not asserted.
    };
    for (auto const& row: {
             Row { "kill -9 $$", vthost::SessionEnd::Killed },
             // Closing its terminal while it lives on makes the pump see the hangup first, and the host's
             // close then hangs the shell up (where it does: @see ClosedTerminalEnd): there is no status yet
             // when the pump asks, only a moment later.
             Row { "exec 0<&- 1>&- 2>&-; sleep 5", ClosedTerminalEnd },
             Row { "exit 3", vthost::SessionEnd::Exited },
         })
    {
        INFO(row.script);
        auto const backend = core::net::makeDefaultBackend();
        auto loop = core::net::EventLoop { *backend };
        auto host =
            SessionHost { loop,
                          [&row](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                              auto shell = vtpty::Process::ExecInfo {};
                              shell.program = "/bin/sh";
                              shell.arguments = { "-c", row.script };
                              return std::make_unique<vtpty::Process>(shell,
                                                                      vtpty::createPty(size, std::nullopt),
                                                                      false,
                                                                      std::make_shared<vtpty::NoPlacement>());
                          },
                          vtbackend::Settings {},
                          core::defaultEnvironment(),
                          vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Threaded } };
        auto recorder = EndRecorder {};
        host.subscribeStream(&recorder);
        REQUIRE(host.createTab() != nullptr);

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 10 };
        while (recorder.ended.empty() && std::chrono::steady_clock::now() < deadline)
            std::ignore = loop.runOnce(std::chrono::milliseconds { 10 });
        REQUIRE(recorder.ended.size() == 1);
        if (row.expected)
            CHECK(recorder.ended.front().second == *row.expected);
        host.unsubscribeStream(&recorder);
    }
}
#endif

TEST_CASE("ending a session twice reports it once", "[vthost][snapshot]")
{
    auto h = HostHarness {};
    auto recorder = EndRecorder {};
    h.host.subscribeStream(&recorder);
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();
    h.host.closeSession(session);
    h.host.handleSessionExit(session);
    CHECK(recorder.ended.size() == 1);
    h.host.unsubscribeStream(&recorder);
}

TEST_CASE("paneRuntime reports the reported directory and the spawn profile", "[vthost][snapshot]")
{
    SECTION("a directory the shell reported, on a MockPty")
    {
        auto h = HostHarness { vthost::ClientSizePolicy::Latest,
                               vtbackend::HostIdentity { .machineId = {}, .hostname = "zeta" } };
        auto* tab = h.host.createTab();
        REQUIRE(tab != nullptr);
        auto const session = tab->rootPane()->session();
        auto const before = h.host.paneRuntime(session);
        CHECK_FALSE(before.workingDirectory);
        CHECK_FALSE(before.foregroundProcess);
        CHECK_FALSE(before.profile);

        h.host.terminal(session)->writeToScreen("\033]7;file://zeta/tmp/work\033\\");
        auto const after = h.host.paneRuntime(session);
        CHECK(after.workingDirectory == std::filesystem::path { "/tmp/work" });
        CHECK_FALSE(after.foregroundProcess);
    }
    SECTION("the profile a session was spawned under")
    {
        auto h = ProfileHost {};
        auto const* const named = h.host.createTab({ .profileName = "build" });
        auto const* const unnamed = h.host.createTab();
        REQUIRE(named != nullptr);
        REQUIRE(unnamed != nullptr);
        CHECK(h.host.paneRuntime(h.sessionOf(*named)).profile == "build");
        CHECK_FALSE(h.host.paneRuntime(h.sessionOf(*unnamed)).profile);
    }
    SECTION("an unknown session")
    {
        auto h = HostHarness {};
        auto const runtime = h.host.paneRuntime(vtworkspace::SessionId { 4711 });
        CHECK_FALSE(runtime.workingDirectory);
        CHECK_FALSE(runtime.profile);
    }
}

// {{{ Object ids

namespace
{

/// Model events that do nothing, for a probe that overrides the one it watches.
struct NullModelEvents: vtworkspace::ModelEvents
{
    void tabAdded(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void tabClosed(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void tabMoved(vtworkspace::WorkspaceId, vtworkspace::TabId, int, int) override {}
    void activeTabChanged(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void paneSplit(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override {}
    void paneClosed(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override {}
    void activePaneChanged(vtworkspace::TabId, vtworkspace::PaneId) override {}
    void paneRatioChanged(vtworkspace::TabId, vtworkspace::PaneId, double) override {}
    void tabTitleChanged(vtworkspace::TabId) override {}
    void tabColorChanged(vtworkspace::TabId) override {}
};

} // namespace

TEST_CASE("createTab mints workspace, pane and tab ids and exports them to the shell", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();

    // The workspace is minted at construction, then the tab's pane, then the tab.
    CHECK(h.host.objects().uuidOf(h.host.workspaceId()) == seq(1));
    CHECK(h.host.objects().uuidOf(session) == seq(2));
    CHECK(h.host.objects().uuidOf(tab->id()) == seq(3));
    REQUIRE(h.seen.size() == 1);
    CHECK(h.seen.back().env.at("CONTOUR_PANE") == ref(vtcontrol::ObjectKind::Pane, 2));
    CHECK(h.seen.back().env.at("CONTOUR_TAB") == ref(vtcontrol::ObjectKind::Tab, 3));
    CHECK(h.seen.back().env.at("CONTOUR_WORKSPACE") == ref(vtcontrol::ObjectKind::Workspace, 1));
    // The override engaged for the ids names no program: the configured shell runs.
    CHECK(h.seen.back().program.empty());
}

TEST_CASE("the tab's id is bound before observers hear of the tab", "[vthost][host][ids]")
{
    struct Probe final: NullModelEvents
    {
        void tabAdded(vtworkspace::WorkspaceId /*workspace*/, vtworkspace::TabId tab, int /*index*/) override
        {
            uuid = host->objects().uuidOf(tab);
        }
        SessionHost* host = nullptr;
        std::optional<vtcontrol::Uuid> uuid;
    };
    auto h = HostHarness {};
    auto probe = Probe {};
    probe.host = &h.host;
    h.host.subscribe(&probe);
    REQUIRE(h.host.createTab() != nullptr);
    h.host.unsubscribe(&probe);
    CHECK(probe.uuid == seq(3));
}

TEST_CASE("a split pane gets a new id and its tab's id in CONTOUR_TAB", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);

    h.host.splitActivePane(tab->id(), SplitState::Vertical, 0.5);

    REQUIRE(h.seen.size() == 2);
    CHECK(h.seen.back().env.at("CONTOUR_PANE") == ref(vtcontrol::ObjectKind::Pane, 4));
    CHECK(h.seen.back().env.at("CONTOUR_TAB") == ref(vtcontrol::ObjectKind::Tab, 3));
    CHECK(h.seen.back().env.at("CONTOUR_WORKSPACE") == ref(vtcontrol::ObjectKind::Workspace, 1));
    CHECK(h.host.objects().uuidOf(tab->rootPane()->second()->session()) == seq(4));
    // The first pane keeps its own.
    CHECK(h.host.objects().uuidOf(tab->rootPane()->first()->session()) == seq(2));
}

TEST_CASE("a new workspace gets its own id, and its first pane lives in it", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    auto* workspace = h.host.createWorkspace();
    REQUIRE(workspace != nullptr);

    // pane, tab, workspace.
    CHECK(h.host.objects().uuidOf(workspace->id()) == seq(4));
    CHECK(h.seen.back().env.at("CONTOUR_PANE") == ref(vtcontrol::ObjectKind::Pane, 2));
    CHECK(h.seen.back().env.at("CONTOUR_TAB") == ref(vtcontrol::ObjectKind::Tab, 3));
    CHECK(h.seen.back().env.at("CONTOUR_WORKSPACE") == ref(vtcontrol::ObjectKind::Workspace, 4));
    auto const* tab = workspace->activeTab();
    REQUIRE(tab != nullptr);
    CHECK(h.host.objects().uuidOf(tab->id()) == seq(3));
}

TEST_CASE("startup layout panes share their tab's and workspace's ids", "[vthost][host][ids]")
{
    auto tab = vtworkspace::LayoutTab {};
    tab.root.orientation = vtworkspace::SplitState::Horizontal;
    tab.root.children.emplace_back();
    tab.root.children.emplace_back();
    auto seen = std::vector<vtpty::Process::ExecInfo> {};
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto host = SessionHost {
        loop,
        [&](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const& spawn) {
            seen.push_back(spawn.value_or(vtpty::Process::ExecInfo {}));
            return std::make_unique<vtpty::MockPty>(size);
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                    .startupLayout = vtworkspace::Layout { .tabs = { tab } },
                                    .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() }
    };
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].env.at("CONTOUR_WORKSPACE") == ref(vtcontrol::ObjectKind::Workspace, 1));
    CHECK(seen[1].env.at("CONTOUR_WORKSPACE") == ref(vtcontrol::ObjectKind::Workspace, 1));
    CHECK(seen[0].env.at("CONTOUR_PANE") == ref(vtcontrol::ObjectKind::Pane, 2));
    CHECK(seen[0].env.at("CONTOUR_TAB") == ref(vtcontrol::ObjectKind::Tab, 3));
    CHECK(seen[1].env.at("CONTOUR_PANE") == ref(vtcontrol::ObjectKind::Pane, 4));
    CHECK(seen[1].env.at("CONTOUR_TAB") == ref(vtcontrol::ObjectKind::Tab, 3));
}

TEST_CASE("preset ids and labels are honoured", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    auto const pane = seq(100);
    auto const tabId = seq(101);
    auto* tab = h.host.createTab(vthost::SessionSpawnRequest {
        .presetIds =
            vthost::PresetObjectIds { .pane = pane, .tab = tabId, .paneName = "logs", .tabName = "ops" } });
    REQUIRE(tab != nullptr);

    CHECK(h.host.objects().uuidOf(tab->rootPane()->session()) == pane);
    CHECK(h.host.objects().uuidOf(tab->id()) == tabId);
    CHECK(h.host.objects().nameOf(vtcontrol::ObjectRef { vtcontrol::ObjectKind::Pane, pane }) == "logs");
    CHECK(h.host.objects().nameOf(vtcontrol::ObjectRef { vtcontrol::ObjectKind::Tab, tabId }) == "ops");
    CHECK(h.seen.back().env.at("CONTOUR_PANE")
          == vtcontrol::toString(vtcontrol::ObjectRef { vtcontrol::ObjectKind::Pane, pane }));

    // The source minted nothing for them: the next ids continue from the workspace's.
    auto* next = h.host.createTab();
    REQUIRE(next != nullptr);
    CHECK(h.host.objects().uuidOf(next->rootPane()->session()) == seq(2));
    CHECK(h.host.objects().uuidOf(next->id()) == seq(3));
}

TEST_CASE("closed objects are forgotten and ids never repeat", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();
    auto const tabId = tab->id();
    auto const paneRef = vtcontrol::ObjectRef { vtcontrol::ObjectKind::Pane, seq(2) };
    auto const tabRef = vtcontrol::ObjectRef { vtcontrol::ObjectKind::Tab, seq(3) };
    REQUIRE(h.host.objects().find(paneRef));

    h.host.handleSessionExit(session);

    CHECK_FALSE(h.host.objects().uuidOf(session));
    CHECK_FALSE(h.host.objects().uuidOf(tabId));
    CHECK_FALSE(h.host.objects().find(paneRef));
    CHECK_FALSE(h.host.objects().find(tabRef));

    auto* again = h.host.createTab();
    REQUIRE(again != nullptr);
    CHECK(h.host.objects().uuidOf(again->rootPane()->session()) == seq(4));
    CHECK(h.host.objects().uuidOf(again->id()) == seq(5));
}

TEST_CASE("observers can still name what closed while they are told", "[vthost][host][ids]")
{
    struct Probe final: NullModelEvents
    {
        void tabClosed(vtworkspace::WorkspaceId /*workspace*/, vtworkspace::TabId tab, int /*index*/) override
        {
            uuid = host->objects().uuidOf(tab);
        }
        SessionHost* host = nullptr;
        std::optional<vtcontrol::Uuid> uuid;
    };
    auto h = HostHarness {};
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto probe = Probe {};
    probe.host = &h.host;
    h.host.subscribe(&probe);
    h.host.handleSessionExit(tab->rootPane()->session());
    h.host.unsubscribe(&probe);
    CHECK(probe.uuid == seq(3));
}

TEST_CASE("a refused split leaves no pane id behind", "[vthost][host][ids]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    h.host.splitActivePane(vtworkspace::TabId { 4711 }, SplitState::Vertical, 0.5);
    CHECK_FALSE(h.host.objects().find(vtcontrol::ObjectRef { vtcontrol::ObjectKind::Pane, seq(4) }));
}

TEST_CASE("applyCommandOverride overlays env entries", "[vthost][host]")
{
    auto shell = vtpty::Process::ExecInfo {};
    shell.program = "/bin/zsh";
    shell.env = { { "A", "0" }, { "B", "2" } };
    auto commandOverride = std::optional { vtpty::Process::ExecInfo {} };
    commandOverride->env = { { "A", "1" } };
    vtpty::Process::applyCommandOverride(shell, commandOverride);
    CHECK(shell.env == vtpty::Process::Environment { { "A", "1" }, { "B", "2" } });
    CHECK(shell.program == "/bin/zsh");
}

// }}}

namespace
{
/// Keeps every signal the host fans out, in order.
struct SignalRecorder final: vthost::SessionStreamEvents
{
    void sessionSignal(vtworkspace::SessionId session, vthost::SessionSignal const& signal) override
    {
        signals.emplace_back(session, signal);
    }

    template <typename T>
    [[nodiscard]] std::vector<T> all() const
    {
        auto found = std::vector<T> {};
        for (auto const& [session, signal]: signals)
            if (auto const* value = std::get_if<T>(&signal))
                found.push_back(*value);
        return found;
    }

    std::vector<std::pair<vtworkspace::SessionId, vthost::SessionSignal>> signals;
};
} // namespace

TEST_CASE("hosted sessions fan out block, title and cwd signals", "[vthost][host][signals]")
{
    auto h = HostHarness {};
    auto recorder = SignalRecorder {};
    auto const subscription = vthost::makeScopedStreamSubscription(h.host, recorder);
    auto* tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();
    auto& terminal = *h.host.terminal(session);
    auto const drain = [&] {
        std::ignore = h.loop.runUntilIdle();
    };

    terminal.writeToScreen("\033]133;A\007$ \033]133;B\007make\r\n\033]133;C\007out\r\n\033]133;D;3\007");
    // Nothing reaches an observer before the loop runs: the parser thread only posts.
    CHECK(recorder.signals.empty());
    drain();
    auto const finished = recorder.all<vthost::CommandBlockFinishedSignal>();
    REQUIRE(finished.size() == 1);
    CHECK(finished.front().summary.exitCode == 3);
    auto const changed = recorder.all<vthost::CommandBlockChangedSignal>();
    CHECK(std::ranges::any_of(changed, [&](auto const& c) { return c.id == finished.front().summary.id; }));
    CHECK(recorder.signals.front().first == session);

    terminal.writeToScreen("\033]2;hello\007");
    drain();
    auto const titles = recorder.all<vthost::TitleChangedSignal>();
    REQUIRE(titles.size() == 1);
    CHECK(titles.front().title == "hello");

    terminal.writeToScreen("\033]7;file://h/tmp\033\\");
    terminal.writeToScreen("\033]7;file://h/tmp\033\\");
    drain();
    CHECK(recorder.all<vthost::WorkingDirectoryChangedSignal>().size() == 1);
}

namespace
{
/// A pane whose process says the directory a case sets: what the host asks where no shell reports one.
class DirectoryPty final: public vtpty::MockPty, public vtpty::ChildProcess
{
  public:
    DirectoryPty(vtbackend::PageSize size, std::shared_ptr<std::string> directory):
        vtpty::MockPty { size }, _directory { std::move(directory) }
    {
    }

    [[nodiscard]] vtpty::SpawnProgress spawnProgress() const override
    {
        return vtpty::SpawnProgress::Settled;
    }
    [[nodiscard]] std::optional<vtpty::ExitStatus> checkStatus() const override { return std::nullopt; }
    [[nodiscard]] std::string workingDirectory() const override { return *_directory; }
    [[nodiscard]] std::optional<std::string> foregroundProcessName() const override { return std::nullopt; }
    void terminate(vtpty::TerminationHint /*hint*/) override {}
    [[nodiscard]] vtpty::ChildCrossing crossing() const override { return {}; }

  private:
    std::shared_ptr<std::string> _directory;
};
} // namespace

TEST_CASE("a pane whose shell reports no directory is shown in its process's, polled",
          "[vthost][host][signals][cwd]")
{
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto const directory = std::make_shared<std::string>("/srv/one");
    auto host =
        SessionHost { loop,
                      [directory](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                          return std::make_unique<DirectoryPty>(size, directory);
                      },
                      vtbackend::Settings {},
                      core::defaultEnvironment(),
                      vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto recorder = SignalRecorder {};
    auto const subscription = vthost::makeScopedStreamSubscription(host, recorder);
    auto const* const tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto const session = tab->rootPane()->session();
    auto const tick = [&] {
        clock.advance(std::chrono::seconds { 1 });
        for ([[maybe_unused]] auto const i: std::views::iota(0, 4))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    };
    auto const told = [&] {
        return recorder.all<vthost::WorkingDirectoryChangedSignal>().size();
    };

    REQUIRE(host.shownWorkingDirectoryOf(session).has_value());
    CHECK(host.shownWorkingDirectoryOf(session)->path == "/srv/one");
    // The process's own directory is on the daemon's machine by construction.
    CHECK(host.shownWorkingDirectoryOf(session)->locality == vtbackend::ContextLocality::Local);
    tick();
    CHECK(told() == 1);

    // A `cd` no shell reported is seen at the next poll, and told once.
    *directory = "/srv/two";
    tick();
    CHECK(told() == 2);
    tick();
    CHECK(told() == 2);
    CHECK(host.shownWorkingDirectoryOf(session)->path == "/srv/two");

    // Once the shell reports one, that is the directory shown, and the process is not asked any more.
    host.terminal(session)->writeToScreen("\033]7;file:///srv/reported\033\\");
    tick();
    CHECK(told() == 3);
    *directory = "/srv/three";
    tick();
    CHECK(told() == 3);
    CHECK(host.shownWorkingDirectoryOf(session)->path == "/srv/reported");
    CHECK(host.shownWorkingDirectoryOf(session)->locality == vtbackend::ContextLocality::Local);

    // The same path, reported from another machine: only the locality moved, and that is told too, so a
    // window stops abbreviating a path that is no longer this machine's.
    host.terminal(session)->writeToScreen("\033]7;file://elsewhere.example/srv/reported\033\\");
    tick();
    CHECK(told() == 4);
    CHECK(host.shownWorkingDirectoryOf(session)->path == "/srv/reported");
    CHECK(host.shownWorkingDirectoryOf(session)->locality == vtbackend::ContextLocality::Foreign);
}

TEST_CASE("a whole tab moved to another workspace reaches the subscribers, before and after",
          "[vthost][move]")
{
    auto h = HostHarness {};
    auto* const tab = h.host.createTab();
    auto* const other = h.host.createWorkspace();
    REQUIRE((tab != nullptr && other != nullptr));
    h.recorder.log.clear();

    auto const moved =
        h.host.model().moveNode(vtworkspace::TabSource { h.host.workspaceId(), tab->id() },
                                vtworkspace::TabWellTarget { .workspace = other->id(), .index = 0 });
    REQUIRE(moved.has_value());

    auto const before = std::ranges::find(h.recorder.log, "tabAboutToBeMovedToWorkspace");
    auto const after = std::ranges::find(h.recorder.log, "tabMovedToWorkspace");
    REQUIRE(before != h.recorder.log.end());
    REQUIRE(after != h.recorder.log.end());
    CHECK(before < after);
}

TEST_CASE("a workspace and tab a move creates are named, and the moved pane is re-fitted", "[vthost][move]")
{
    auto h = HostHarness {};
    auto* const tab = h.host.createTab();
    REQUIRE(tab != nullptr);
    auto const stays = tab->rootPane()->session();
    h.host.splitActivePane(tab->id(), SplitState::Vertical);
    REQUIRE(tab->paneCount() == 2);
    auto const dragged = tab->activePane()->session();
    auto const halved = h.host.terminal(dragged)->totalPageSize();

    auto const& workspace = h.host.createEmptyWorkspace();
    auto const moved =
        h.host.model().moveNode(vtworkspace::PaneSource { dragged },
                                vtworkspace::TabWellTarget { .workspace = workspace.id(), .index = 0 });
    REQUIRE(moved.has_value());

    CHECK(h.host.objects().uuidOf(workspace.id()).has_value());
    CHECK(h.host.objects().uuidOf(moved->tab).has_value());
    // The pane is no longer half of a split: its shell is told the page it now fills.
    CHECK(h.host.terminal(dragged)->totalPageSize() != halved);
    CHECK(h.host.terminal(dragged)->totalPageSize() == h.host.terminal(stays)->totalPageSize());
}

TEST_CASE("a workspace made empty for a move is named and given back when unused", "[vthost][move]")
{
    auto h = HostHarness {};
    auto const& workspace = h.host.createEmptyWorkspace();
    auto const id = workspace.id();
    CHECK(h.host.objects().uuidOf(id).has_value());

    h.host.discardWorkspace(id);
    CHECK(h.host.model().workspace(id) == nullptr);
    CHECK_FALSE(h.host.objects().uuidOf(id).has_value());
}

// ---------------------------------------------------------------------------
// Kitty animation playback. The daemon renders no frame, so nothing would tick a hosted terminal: the host
// arms a frame timer from the terminal's kitty deadline alone, and throttles it, as every advanced frame is a
// whole image on the wire to every client.

namespace
{

/// A host whose loop and terminals read ONE manual clock, so a case steps kitty playback through time, and a
/// mirror counting the screen updates a client would be sent.
struct PlaybackHarness
{
    /// @param initial The emulation settings the host spawns its session with.
    explicit PlaybackHarness(vtbackend::Settings initial = {}): settings { std::move(initial) }
    {
        auto const* tab = host.createTab();
        REQUIRE(tab != nullptr);
        session = tab->rootPane()->session();
        terminal = host.terminal(session);
        REQUIRE(terminal != nullptr);
        host.subscribeStream(&mirror);
    }

    ~PlaybackHarness() { host.unsubscribeStream(&mirror); }

    PlaybackHarness(PlaybackHarness const&) = delete;
    PlaybackHarness(PlaybackHarness&&) = delete;
    PlaybackHarness& operator=(PlaybackHarness const&) = delete;
    PlaybackHarness& operator=(PlaybackHarness&&) = delete;

    /// Turns the loop a few times without blocking: a posted deadline is armed, a due timer fires, and the
    /// screen update it raised reaches the mirror.
    void turn()
    {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    }

    /// Moves the clock on by @p duration in @p step steps, turning the loop after each.
    void play(std::chrono::milliseconds duration, std::chrono::milliseconds step)
    {
        for ([[maybe_unused]] auto const _: std::views::iota(0, static_cast<int>(duration / step)))
        {
            clock.advance(step);
            turn();
        }
    }

    /// Places a one-pixel image under id 7 at the top left, with @p count frames each shown for @p gap and
    /// telling itself apart by its red channel (@see shownFrame), and starts it looping.
    void placeLoopingFrames(int count, std::chrono::milliseconds gap)
    {
        auto const pixel = [](int frame) {
            auto const rgb = std::string { static_cast<char>(frame * 20), '\0', '\0' };
            return core::base64::encode(rgb);
        };
        terminal->writeToScreen(std::format("\033_Ga=T,f=24,i=7,s=1,v=1;{}\033\\", pixel(0)));
        terminal->writeToScreen(std::format("\033_Ga=a,i=7,r=1,z={}\033\\", gap.count()));
        for (auto const frame: std::views::iota(1, count))
            terminal->writeToScreen(
                std::format("\033_Ga=f,i=7,X=1,s=1,v=1,z={};{}\033\\", gap.count(), pixel(frame)));
        terminal->writeToScreen("\033_Ga=a,i=7,s=3\033\\");
        turn();
        mirror.screens.clear();
    }

    /// @return How many screen updates the mirror heard since placeLoopingFrames() started playback.
    [[nodiscard]] int updates() const { return static_cast<int>(mirror.screens.size()); }

    /// @return The frame the placed image shows, by the red channel placeLoopingFrames() gave it; nullopt
    ///         for none placed.
    [[nodiscard]] std::optional<int> shownFrame() const
    {
        auto const _ = std::lock_guard { *terminal };
        auto const fragment = terminal->primaryScreen()
                                  .at(vtbackend::LineOffset(0), vtbackend::ColumnOffset(0))
                                  .imageFragment();
        if (!fragment)
            return std::nullopt;
        auto const& data = fragment->rasterizedImage().image().data();
        if (data.empty())
            return std::nullopt;
        return data.front() / 20;
    }

    core::platform::ManualClock clock {};
    std::unique_ptr<core::net::IoBackend> source = core::net::makeDefaultBackend();
    core::net::EventLoop loop { *source, clock };
    vtbackend::Settings settings; ///< Set by the constructor, before `host` reads it.
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vtpty::MockPty>(size);
                       },
                       settings,
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                   .clocks = vtbackend::TerminalClocks {
                                                       .steady = clock,
                                                       .wall = core::platform::defaultSystemWallClock(),
                                                       .localTime = &vtbackend::fixedOffsetLocalTime<> } } };
    vtworkspace::SessionId session {};
    vtbackend::Terminal* terminal = nullptr;
    StreamRecorder mirror; ///< What one attached client hears: a screen update per frame it is sent.
};

/// The most screen updates a session's playback may raise over @p duration: one per minimum frame interval,
/// and the first, which is not throttled.
[[nodiscard]] constexpr int mostFramesIn(std::chrono::milliseconds duration)
{
    return static_cast<int>(duration / vthost::DaemonMinimumFrameInterval) + 1;
}

} // namespace

TEST_CASE("daemon.playback_advances_frames_for_a_hosted_session", "[vthost][host][kitty]")
{
    auto h = PlaybackHarness {};
    h.placeLoopingFrames(3, std::chrono::milliseconds { 200 });
    CHECK(h.host.ticksKittyAnimations(h.session));
    REQUIRE(h.shownFrame() == 0);

    h.clock.advance(std::chrono::milliseconds { 200 });
    h.turn();

    // The second frame is on the session's screen, and the clients were told.
    CHECK(h.shownFrame() == 1);
    CHECK(h.updates() > 0);
    // Still playing: the timer is armed for the third.
    CHECK(h.host.ticksKittyAnimations(h.session));

    h.clock.advance(std::chrono::milliseconds { 200 });
    h.turn();
    CHECK(h.shownFrame() == 2);
}

TEST_CASE("daemon.playback_is_throttled_to_the_minimum_interval", "[vthost][host][kitty]")
{
    // Three frames 10 ms apart: a 30 ms loop, shorter than the throttle, so every tick skips whole loops and
    // must still land on the frame its time shows rather than freeze on the one it started from.
    auto h = PlaybackHarness {};
    h.placeLoopingFrames(3, std::chrono::milliseconds { 10 });

    auto constexpr Duration = std::chrono::milliseconds { 1000 };
    auto timesShown = std::vector<int>(3, 0);
    for ([[maybe_unused]] auto const _: std::views::iota(0, 100))
    {
        h.play(std::chrono::milliseconds { 10 }, std::chrono::milliseconds { 10 });
        if (auto const frame = h.shownFrame(); frame && *frame >= 0 && *frame < 3)
            ++timesShown[static_cast<std::size_t>(*frame)];
    }

    // Each frame comes up in turn: a loop shorter than the throttle does not freeze on one frame.
    CHECK(std::ranges::all_of(timesShown, [](int times) { return times > 0; }));
    auto constexpr Most = mostFramesIn(Duration);
    // Every tick lands on another frame (100 ms is a third of a loop on), so each is a screen update.
    CHECK(h.updates() == Most - 1);
    // The first frame is due at 10 ms, every later tick a minimum interval after the one before: the last
    // within the second is at 910 ms, which is 10 ms into the 30 ms loop -- the second frame. Skipped, not
    // queued: a hundred frames were due meanwhile.
    CHECK(h.shownFrame() == (910 % 30) / 10);
}

TEST_CASE("daemon.two_clients_do_not_double_the_rate", "[vthost][host][kitty]")
{
    // The throttle is the session's: a frame advanced once is sent to every client, so a second client
    // attached costs the session no second tick.
    auto h = PlaybackHarness {};
    auto second = StreamRecorder {};
    h.host.subscribeStream(&second);
    h.placeLoopingFrames(3, std::chrono::milliseconds { 10 });
    second.screens.clear();

    auto constexpr Duration = std::chrono::milliseconds { 1000 };
    h.play(Duration, std::chrono::milliseconds { 10 });

    auto constexpr Most = mostFramesIn(Duration);
    CHECK(h.updates() > 0);
    CHECK(h.updates() <= Most);
    CHECK(second.screens.size() == h.mirror.screens.size());
    h.host.unsubscribeStream(&second);
}

TEST_CASE("daemon.idle_session_with_blinking_text_arms_no_animation_timer", "[vthost][host][kitty]")
{
    // Blink has the display tick the terminal (nextRender()), but the daemon draws none: it arms from the
    // kitty deadline alone, so a session that blinks stays idle. Blinking text reaches nextRender() only
    // through a render pass, which the daemon never runs; a blinking cursor reaches it always, so it carries
    // the case.
    auto settings = vtbackend::Settings {};
    settings.cursorDisplay = vtbackend::CursorDisplay::Blink;
    auto h = PlaybackHarness { std::move(settings) };
    h.terminal->writeToScreen("\033[5mblinking\033[m");
    REQUIRE(h.terminal->nextRender().has_value());
    // An animation started and stopped while the text blinks: each publishes a deadline change, so the host
    // arms -- or, as here, drops -- its timer with the blink pending. Armed from nextRender(), it would tick.
    h.placeLoopingFrames(3, std::chrono::milliseconds { 200 });
    REQUIRE(h.host.ticksKittyAnimations(h.session));
    h.terminal->writeToScreen("\033_Ga=a,i=7,s=1\033\\");
    h.turn();
    h.mirror.screens.clear();

    CHECK_FALSE(h.host.ticksKittyAnimations(h.session));
    h.play(std::chrono::milliseconds { 1000 }, std::chrono::milliseconds { 10 });
    CHECK_FALSE(h.host.ticksKittyAnimations(h.session));
    CHECK(h.updates() == 0);
}

TEST_CASE("daemon.closing_a_session_drops_its_animation_timer", "[vthost][host][kitty]")
{
    auto h = PlaybackHarness {};
    h.placeLoopingFrames(3, std::chrono::milliseconds { 200 });
    REQUIRE(h.host.ticksKittyAnimations(h.session));

    h.host.closeSession(h.session);
    CHECK_FALSE(h.host.ticksKittyAnimations(h.session));
    // Its deadline passes with the terminal gone: nothing is ticked.
    h.play(std::chrono::milliseconds { 1000 }, std::chrono::milliseconds { 100 });
    CHECK(h.updates() == 0);
}

TEST_CASE("daemon.playback_ticks_on_the_loop_while_the_parser_writes", "[vthost][host][kitty][threading]")
{
    // The loop thread ticks the terminal while another thread parses into it, as a hosted session's pump
    // does: the tick takes the terminal's lock itself, and a deadline a parse moves reaches the loop through
    // a post, read nowhere but there.
    auto h = PlaybackHarness {};
    h.placeLoopingFrames(3, std::chrono::milliseconds { 10 });

    auto writer = std::thread { [&] {
        for (auto const line: std::views::iota(0, 200))
        {
            // Beside the image, with the cursor put back: the placement stays where it is.
            h.terminal->writeToScreen(std::format("\0337line {}\0338", line));
            // Restarting playback publishes the deadline from this thread.
            if (line % 20 == 0)
                h.terminal->writeToScreen("\033_Ga=a,i=7,s=3\033\\");
        }
    } };
    h.play(std::chrono::milliseconds { 1000 }, std::chrono::milliseconds { 10 });
    writer.join();
    h.turn();

    CHECK(h.updates() > 0);
    CHECK(h.shownFrame().has_value());
    CHECK(h.host.ticksKittyAnimations(h.session));
}

TEST_CASE("the first session id a host mints is the one its config seeds", "[vthost][host]")
{
    // A host that adopts a previous run's sessions starts above every id it took over.
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig {
                                  .pumping = vthost::SessionPumping::Manual,
                                  .firstSessionId = 4242,
                                  .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() } };

    auto* const tab = host.createTab();
    REQUIRE(tab != nullptr);
    CHECK(tab->rootPane()->session().value == 4242);
}

// {{{ Quiescing a hosted session for a live upgrade
namespace
{

/// @return Whether @p future is ready within five seconds.
template <typename T>
[[nodiscard]] bool readyPromptly(std::future<T> const& future)
{
    return future.wait_for(std::chrono::seconds { 5 }) == std::future_status::ready;
}

/// @return The main page of @p session's primary screen, as text.
[[nodiscard]] std::string pageText(vthost::HostedSession& session)
{
    auto& terminal = session.terminal();
    auto const _ = std::lock_guard { terminal };
    return terminal.primaryScreen().renderMainPageText();
}

#ifndef _WIN32
/// @return Every non-empty line of @p session's primary screen, its history included, oldest first.
[[nodiscard]] std::vector<std::string> nonEmptyLines(vthost::HostedSession& session)
{
    auto& terminal = session.terminal();
    auto const _ = std::lock_guard { terminal };
    auto const& grid = terminal.primaryScreen().grid();
    auto const history = unbox<int>(grid.historyLineCount());
    auto const pageLines = unbox<int>(grid.pageSize().lines);
    auto lines = std::vector<std::string> {};
    for (auto const offset: std::views::iota(-history, pageLines))
        if (auto text = grid.lineTextTrimmed(vtbackend::LineOffset(offset)); !text.empty())
            lines.push_back(std::move(text));
    return lines;
}

/// @return A hosted session running `/bin/sh -c @p script` on a PTY of its own, not yet started.
/// @param onClosed Invoked on the pump thread once the session's close is announced.
/// @param placement Where its child is placed.
/// @param settings The terminal's settings, before the host normalizes them.
[[nodiscard]] std::unique_ptr<vthost::HostedSession> liveSession(
    std::string script,
    std::function<void()> onClosed = {},
    std::shared_ptr<vtpty::ProcessPlacement> placement = std::make_shared<vtpty::NoPlacement>(),
    vtbackend::Settings settings = {})
{
    auto const size = vtpty::PageSize { .lines = vtpty::LineCount(24), .columns = vtpty::ColumnCount(80) };
    auto process =
        std::make_unique<vtpty::Process>(vtpty::testing::execInfo("/bin/sh", { "-c", std::move(script) }),
                                         vtpty::createPty(size, std::nullopt),
                                         /*escapeSandbox=*/false,
                                         std::move(placement));
    settings.pageSize = size;
    return std::make_unique<vthost::HostedSession>(vtworkspace::SessionId { 1 },
                                                   core::defaultEnvironment(),
                                                   std::move(process),
                                                   vthost::hostedSessionSettings(std::move(settings)),
                                                   vtbackend::HostIdentity {},
                                                   vtbackend::TerminalClocks::system(),
                                                   core::platform::NativeFileSystem::instance(),
                                                   std::function<void()> {},
                                                   std::function<void()> {},
                                                   std::function<void()> {},
                                                   vthost::SessionNotifyCallback {},
                                                   vthost::SessionClipboardCallback {},
                                                   std::move(onClosed),
                                                   vthost::SessionSignalCallback {});
}
#endif

} // namespace

#ifndef _WIN32
TEST_CASE("quiesce leaves the child alive and the pty open", "[vthost][host][upgrade][threading]")
{
    auto closes = std::atomic<int> { 0 };
    auto session = liveSession("printf ready; exec cat", [&closes] { ++closes; });
    session->start();
    REQUIRE(eventually([&] { return pageText(*session).contains("ready"); }));

    auto const quiesced = session->quiesce();
    REQUIRE(quiesced.has_value());
    CHECK_FALSE(quiesced->terminal.pages.empty());
    auto const* const child = session->process();
    REQUIRE(child != nullptr);
    CHECK_FALSE(child->checkStatus().has_value());
    CHECK_FALSE(session->terminal().device().isClosed());
    CHECK(closes.load() == 0);

    // The same PTY carries input to the same child, and its output back, once the pump runs again.
    session->resume();
    session->writeInput("ping\n");
    CHECK(eventually([&] { return pageText(*session).contains("ping"); }));
    CHECK(closes.load() == 0);
}

TEST_CASE("input delivered while quiesced is carried, not lost", "[vthost][host][upgrade][threading]")
{
    // No echo by the line discipline, and cat -v makes the terminal's reply visible: each byte that reaches
    // the child is shown exactly once, in the order it arrived.
    auto session = liveSession("stty -echo; printf ready; exec cat -v");
    session->start();
    REQUIRE(eventually([&] { return pageText(*session).contains("ready"); }));
    REQUIRE(session->quiesce().has_value());

    // A client's input, then text for the screen whose parse replies (DA1): neither is delivered while
    // quiesced, nor parsed by the capture.
    session->writeInput("abc\n");
    session->deliverOnPump(vthost::DeliveryKind::Screen, "\033[c");

    auto const carried = session->quiesce();
    REQUIRE(carried.has_value());
    CHECK(carried->carried
          == std::vector<vthost::CarriedDelivery> {
              { .kind = vthost::DeliveryKind::Pty, .bytes = "abc\n" },
              { .kind = vthost::DeliveryKind::Screen, .bytes = "\033[c" },
          });
    CHECK(carried->terminal.input.pendingSequence.empty());
    CHECK_FALSE(pageText(*session).contains("abc"));

    // Rolled back, the session delivers both, each once and in the order handed over: the input, then the
    // reply the parse queues -- which the line discipline hands cat once a newline follows it.
    session->resume();
    session->writeInput("\n");
    REQUIRE(eventually([&] { return pageText(*session).contains("^[[?"); }));
    auto const text = pageText(*session);
    CHECK(occurrences(text, "abc") == 1);
    CHECK(occurrences(text, "^[[?") == 1);
    CHECK(text.find("abc") < text.find("^[[?"));
}

TEST_CASE("a pump stopped for a capture queues input, which the capture carries once",
          "[vthost][host][upgrade][threading]")
{
    auto session = liveSession("stty -echo; printf ready; exec cat -v");
    session->start();
    REQUIRE(eventually([&] { return pageText(*session).contains("ready"); }));
    REQUIRE(session->stopForCapture().has_value());

    // Stopped as quiesce() stops it: nothing handed over reaches the child, and nothing is lost.
    session->writeInput("abc\n");
    auto const quiesced = session->quiesce();
    REQUIRE(quiesced.has_value());
    CHECK(
        quiesced->carried
        == std::vector<vthost::CarriedDelivery> { { .kind = vthost::DeliveryKind::Pty, .bytes = "abc\n" } });
    CHECK_FALSE(pageText(*session).contains("abc"));

    session->resume();
    REQUIRE(eventually([&] { return pageText(*session).contains("abc"); }));
    CHECK(occurrences(pageText(*session), "abc") == 1);
}

TEST_CASE("occurrences counts each occurrence once, none overlapping", "[vthost][testing]")
{
    CHECK(occurrences("", "a") == 0);
    CHECK(occurrences("xyz", "a") == 0);
    CHECK(occurrences("abab", "ab") == 2);
    CHECK(occurrences("aaa", "aa") == 1);
    CHECK(occurrences("xaby", "ab") == 1);
}

TEST_CASE("resume after quiesce continues output with no gap", "[vthost][host][upgrade][threading]")
{
    // Far more than a PTY buffers, so that the program is still printing, or blocked on the full PTY, while
    // the pump is stopped.
    constexpr auto LineTotal = 20000;
    // Where the program waits on a fifo the test writes to: released while the pump is stopped, it fills the
    // PTY the pump no longer reads, so the stop carries bytes in flight for certain.
    constexpr auto PauseAt = LineTotal / 2;
    auto const directory =
        std::filesystem::temp_directory_path() / std::format("contour-quiesce-{}", ::getpid());
    std::filesystem::create_directories(directory);
    auto const fifo = directory / "go";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    auto settings = vtbackend::Settings {};
    settings.historyLimits = vtbackend::HistoryLimits::plain(vtbackend::LineCount(LineTotal + 1000));
    auto session = liveSession(std::format("i=1; while [ $i -le {} ]; do echo $i; "
                                           "if [ $i -eq {} ]; then read go < '{}'; fi; i=$((i + 1)); done; "
                                           "printf done",
                                           LineTotal,
                                           PauseAt,
                                           fifo.string()),
                               {},
                               std::make_shared<vtpty::NoPlacement>(),
                               settings);
    session->start();

    REQUIRE(eventually([&] { return pageText(*session).contains(std::to_string(PauseAt)); }));
    REQUIRE(session->quiesce().has_value());
    // Opening blocks until the program opened its end; closing at the end of the statement releases it.
    std::ofstream { fifo } << "go\n";
    // Not asserted on: time for the program to fill the PTY while nobody reads it.
    std::this_thread::sleep_for(std::chrono::milliseconds { 100 });
    session->resume();

    REQUIRE(eventually([&] { return pageText(*session).contains("done"); }));
    auto expected = std::vector<std::string> {};
    for (auto const number: std::views::iota(1, LineTotal + 1))
        expected.push_back(std::to_string(number));
    expected.emplace_back("done");
    CHECK(nonEmptyLines(*session) == expected);
    std::filesystem::remove_all(directory);
}

TEST_CASE("quiesce of a session whose child is blocked on output returns promptly",
          "[vthost][host][upgrade][threading]")
{
    auto placement = std::make_shared<vtpty::testing::ReleasingPlacement>();
    auto session = liveSession("exec yes", {}, placement);
    session->start();
    REQUIRE(eventually([&] { return pageText(*session).contains("y"); }));

    auto first = std::async(std::launch::async, [&session] { return session->quiesce().has_value(); });
    REQUIRE(readyPromptly(first));
    CHECK(first.get());

    #ifdef __linux__
    // Nobody reads the PTY now: the child fills it and sleeps in its write, as `yes` sleeps nowhere else.
    REQUIRE(placement->pids().size() == 1);
    auto const blocked = [pid = placement->pids().front()] {
        auto stat = std::ifstream { std::format("/proc/{}/stat", pid) };
        auto line = std::string {};
        std::getline(stat, line);
        auto const end = line.rfind(')');
        return end != std::string::npos && end + 2 < line.size() && line[end + 2] == 'S';
    };
    REQUIRE(eventually(blocked));
    #endif

    // Rolled back and quiesced again with the child parked on a full PTY: the stop waits for no progress of
    // the child's.
    session->resume();
    auto second = std::async(std::launch::async, [&session] { return session->quiesce().has_value(); });
    REQUIRE(readyPromptly(second));
    CHECK(second.get());
}

TEST_CASE("quiesce refuses a session whose child is still spawning", "[vthost][host][upgrade][threading]")
{
    auto placement = std::make_shared<vtpty::testing::HoldingPlacement>();
    auto session = liveSession("printf ready; exec cat", {}, placement);
    session->start();

    // Parked before its terminal is set up: input written now is flushed away by the child.
    auto const refused = session->quiesce();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == vthost::QuiesceError::SpawnInProgress);

    // The session ran on all along.
    placement->releaseAll();
    REQUIRE(eventually([&] { return pageText(*session).contains("ready"); }));
    CHECK(session->quiesce().has_value());
}

TEST_CASE("quiesce refuses a session whose escape sequence in flight overflowed",
          "[vthost][host][upgrade][threading]")
{
    auto settings = vtbackend::Settings {};
    settings.inFlightTailLimit = 16;
    auto session =
        liveSession("stty -echo; printf '\\033]2;0123456789012345678901234567890123456789'; exec cat",
                    {},
                    std::make_shared<vtpty::NoPlacement>(),
                    settings);
    session->start();
    auto const overflowed = [&] {
        auto& terminal = session->terminal();
        auto const _ = std::lock_guard { terminal };
        return terminal.inFlightTailCompleteness() == vtbackend::TailCompleteness::Overflowed;
    };
    REQUIRE(eventually(overflowed));

    auto const refused = session->quiesce();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == vthost::QuiesceError::InFlightTailOverflowed);

    // The session runs on: the sequence ends, and a capture is complete again.
    session->writeInput("\033\\ok\n");
    REQUIRE(eventually([&] { return pageText(*session).contains("ok"); }));
    CHECK(session->quiesce().has_value());
}
#endif

namespace
{
/// @return A hosted session over @p pty, with no callbacks but @p onClosed.
[[nodiscard]] std::unique_ptr<vthost::HostedSession> mockSession(std::unique_ptr<vtpty::Pty> pty,
                                                                 std::function<void()> onClosed = {})
{
    return std::make_unique<vthost::HostedSession>(vtworkspace::SessionId { 1 },
                                                   core::defaultEnvironment(),
                                                   std::move(pty),
                                                   vtbackend::Settings {},
                                                   vtbackend::HostIdentity {},
                                                   vtbackend::TerminalClocks::system(),
                                                   core::platform::NativeFileSystem::instance(),
                                                   std::function<void()> {},
                                                   std::function<void()> {},
                                                   std::function<void()> {},
                                                   vthost::SessionNotifyCallback {},
                                                   vthost::SessionClipboardCallback {},
                                                   std::move(onClosed),
                                                   vthost::SessionSignalCallback {});
}

/// Restores into @p session's fresh terminal a state whose queue for the PTY holds @p replies, as a terminal
/// captured with replies it had not written yet.
void restoreWithQueuedReplies(vthost::HostedSession& session, std::string replies)
{
    auto& terminal = session.terminal();
    auto const _ = std::lock_guard { terminal };
    auto state = terminal.captureState();
    state.input.pendingSequence = std::move(replies);
    state.input.consumedBytes = 0;
    REQUIRE(terminal.restoreState(state).has_value());
}

} // namespace

TEST_CASE("carried replies and input reach the pty ahead of new input", "[vthost][host][upgrade][threading]")
{
    auto ownedPty = std::make_unique<ExitingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) }, "");
    auto* const pty = ownedPty.get();
    auto closed = std::promise<void> {};
    auto hosted = mockSession(std::move(ownedPty), [&] { closed.set_value(); });

    // As a new process restores a session: the terminal's queued replies, what the old one carried, then a
    // client's input arriving once the pump runs.
    restoreWithQueuedReplies(*hosted, "one");
    hosted->replayCarried({ { .kind = vthost::DeliveryKind::Pty, .bytes = "two" },
                            { .kind = vthost::DeliveryKind::Pty, .bytes = "" },
                            { .kind = vthost::DeliveryKind::Pty, .bytes = "three" } });
    // The restore's release of the terminal lock sends the replies already; what was carried waits.
    CHECK(pty->written() == "one");
    CHECK(hosted->inputBacklog() == 8);
    hosted->start();
    hosted->writeInput("four");
    CHECK(eventually([&] { return pty->written() == "onetwothreefour"; }));
    CHECK(eventually([&] { return hosted->inputBacklog() == 0; }));

    pty->exitProcess();
    REQUIRE(closed.get_future().wait_for(std::chrono::seconds { 10 }) == std::future_status::ready);
}

TEST_CASE("without a pump, carried input goes out ahead of the input that follows it",
          "[vthost][host][upgrade]")
{
    // SessionPumping::Manual: nobody ever starts a pump, so the caller stands in for it -- for what was
    // carried over too, which would otherwise wait forever, and everything behind it with it.
    auto ownedPty = std::make_unique<ExitingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) }, "");
    auto* const pty = ownedPty.get();
    auto hosted = mockSession(std::move(ownedPty));

    restoreWithQueuedReplies(*hosted, "one");
    hosted->replayCarried({ { .kind = vthost::DeliveryKind::Pty, .bytes = "two" },
                            { .kind = vthost::DeliveryKind::Screen, .bytes = "seen" } });
    hosted->writeInput("three");
    CHECK(pty->written() == "onetwothree");
    CHECK(hosted->inputBacklog() == 0);
    CHECK(pageText(*hosted).contains("seen"));

    hosted->writeInput("four");
    CHECK(pty->written() == "onetwothreefour");
}

TEST_CASE("quiesce reports a session whose program ended", "[vthost][host][upgrade][threading]")
{
    auto ownedPty = std::make_unique<ExitingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) }, "");
    auto* const pty = ownedPty.get();
    auto closes = std::atomic<int> { 0 };
    auto hosted = mockSession(std::move(ownedPty), [&] { ++closes; });
    hosted->start();

    // At the PTY's end the pump closes it, then announces the close: a capture in between, or after, holds a
    // session nobody can adopt.
    pty->exitProcess();
    REQUIRE(eventually([&] { return hosted->terminal().device().isClosed(); }));
    auto const quiesced = hosted->quiesce();
    REQUIRE_FALSE(quiesced.has_value());
    CHECK(quiesced.error() == vthost::QuiesceError::Ended);
    REQUIRE(eventually([&] { return closes.load() == 1; }));

    // Not resumed by anyone: it is gone.
    hosted->resume();
    CHECK(closes.load() == 1);
}

#ifndef _WIN32
TEST_CASE("quiesce reports a session whose child exited", "[vthost][host][upgrade][threading]")
{
    auto closes = std::atomic<int> { 0 };
    auto session = liveSession("printf ready; exit 3", [&closes] { ++closes; });
    session->start();
    REQUIRE(eventually([&] { return session->terminal().device().isClosed(); }));

    auto const quiesced = session->quiesce();
    REQUIRE_FALSE(quiesced.has_value());
    CHECK(quiesced.error() == vthost::QuiesceError::Ended);
    REQUIRE(eventually([&] { return closes.load() == 1; }));
}
#endif

TEST_CASE("quiesce reports a session the host terminated", "[vthost][host][upgrade][threading]")
{
    auto closes = std::atomic<int> { 0 };
    auto ownedPty = std::make_unique<BlockingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) });
    auto hosted = mockSession(std::move(ownedPty), [&] { ++closes; });
    hosted->start();

    // terminate() wins the pump: the quiesce's own exchange fails, and it says so.
    hosted->terminate(vthost::TerminationReason::Requested);
    auto const quiesced = hosted->quiesce();
    REQUIRE_FALSE(quiesced.has_value());
    CHECK(quiesced.error() == vthost::QuiesceError::Ended);
    REQUIRE(eventually([&] { return closes.load() == 1; }));
}

TEST_CASE("terminating a quiesced session announces its close once", "[vthost][host][upgrade][threading]")
{
    auto closes = std::atomic<int> { 0 };
    auto ownedPty = std::make_unique<BlockingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) });
    auto hosted = mockSession(std::move(ownedPty), [&] { ++closes; });
    hosted->start();
    REQUIRE(hosted->quiesce().has_value());

    SECTION("asked by the host: announced, as requested, once")
    {
        hosted->terminate(vthost::TerminationReason::Requested);
        CHECK(closes.load() == 1);
        CHECK(hosted->endCause() == vthost::SessionEnd::Requested);
        hosted->terminate(vthost::TerminationReason::Requested);
        hosted.reset();
        CHECK(closes.load() == 1);
    }
    SECTION("its owner going away: nothing announced")
    {
        hosted.reset();
        CHECK(closes.load() == 0);
    }
}

TEST_CASE("input handed to a quiesced session wakes no reader", "[vthost][host][upgrade][threading]")
{
    // The pump is stopped: a wakeup per keystroke would only fill the selector's break pipe.
    auto ownedPty = std::make_unique<BlockingPty>(
        vtbackend::PageSize { .lines = vtbackend::LineCount(5), .columns = vtbackend::ColumnCount(40) });
    auto* const pty = ownedPty.get();
    auto hosted = mockSession(std::move(ownedPty));
    hosted->start();
    REQUIRE(hosted->quiesce().has_value());

    auto const before = pty->wakeupCalls();
    for ([[maybe_unused]] auto const key: std::views::iota(0, 3))
        hosted->writeInput("x");
    CHECK(pty->wakeupCalls() == before);
    CHECK(hosted->inputBacklog() == 3);
    hosted->terminate(vthost::TerminationReason::Requested);
}

#ifndef _WIN32
namespace
{
/// @return The hosted session behind the tab @p host creates.
[[nodiscard]] vthost::HostedSession& onlySession(SessionHost& host)
{
    auto* const tab = host.createTab();
    REQUIRE(tab != nullptr);
    auto* const session = host.hostedSession(tab->rootPane()->session());
    REQUIRE(session != nullptr);
    return *session;
}

/// @return @p count bytes of lowercase letters, the line discipline's to pass through unchanged.
[[nodiscard]] std::string letterPayload(std::size_t count)
{
    auto text = std::string(count, '\0');
    for (auto const index: std::views::iota(std::size_t { 0 }, count))
        text[index] = static_cast<char>('a' + (index % 26));
    return text;
}

/// @return The contents of @p path, or empty where it cannot be read.
[[nodiscard]] std::string fileContents(std::filesystem::path const& path)
{
    auto file = std::ifstream { path, std::ios::binary };
    return std::string { std::istreambuf_iterator<char> { file }, std::istreambuf_iterator<char> {} };
}
} // namespace

TEST_CASE("quiesce interrupts a write the program never reads, and carries exactly what the pty did not take",
          "[vthost][host][upgrade][threading]")
{
    // The program reads nothing until the test lets it, and then copies every byte it reads into a file: what
    // it got before the capture, and after the resume, is exactly what was handed over -- no byte lost, none
    // twice, the screen's reply after the input it followed.
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-quiesce-{}-{}",
                                         ::getpid(),
                                         std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(directory);
    auto const flag = directory / "go";
    auto const received = directory / "received";
    auto const script = std::format("stty raw -echo; printf ready; while [ ! -e '{}' ]; do sleep 0.02; done; "
                                    "exec cat > '{}'",
                                    flag.string(),
                                    received.string());

    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto host = SessionHost {
        loop,
        [&script](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
            return std::make_unique<vtpty::Process>(vtpty::testing::execInfo("/bin/sh", { "-c", script }),
                                                    vtpty::createPty(size, std::nullopt),
                                                    /*escapeSandbox=*/false,
                                                    std::make_shared<vtpty::NoPlacement>());
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Threaded,
                                    .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() }
    };
    auto& session = onlySession(host);
    auto const id = session.id();
    REQUIRE(eventually([&] { return pageText(session).contains("ready"); }));

    // A megabyte: the pump writes what the PTY takes, then waits for a program that reads nothing. It takes
    // the input at once; the wait makes sure its write is parked. Text for the screen queues behind it while
    // it waits, as an engine operation hands it over: what the write did not get to the PTY must go back
    // ahead of that.
    auto const payload = letterPayload(std::size_t { 1024 } * 1024);
    session.writeInput(payload);
    std::this_thread::sleep_for(std::chrono::milliseconds { 300 });
    REQUIRE(host.performOperation(vthost::proto::PerformOperation {
                                      .session = id.value,
                                      .operation = vthost::proto::EngineOperation::WriteScreen,
                                      .text = "\033[c" })
                .has_value());

    auto capture = std::async(std::launch::async, [&session] { return session.quiesce(); });
    REQUIRE(readyPromptly(capture));
    auto const quiesced = capture.get();
    REQUIRE(quiesced.has_value());
    REQUIRE(quiesced->carried.size() == 2);
    auto const& rest = quiesced->carried[0];
    CHECK(rest.kind == vthost::DeliveryKind::Pty);
    REQUIRE_FALSE(rest.bytes.empty());
    REQUIRE(rest.bytes.size() < payload.size());
    CHECK(payload.ends_with(rest.bytes));
    CHECK(quiesced->carried[1]
          == vthost::CarriedDelivery { .kind = vthost::DeliveryKind::Screen, .bytes = "\033[c" });
    CHECK(session.inputBacklog() == rest.bytes.size() + 3);

    // Text for the screen handed over while quiesced is carried too, behind what waited already.
    REQUIRE(host.performOperation(vthost::proto::PerformOperation {
                                      .session = id.value,
                                      .operation = vthost::proto::EngineOperation::WriteScreen,
                                      .text = "seen" })
                .has_value());
    auto const again = session.quiesce();
    REQUIRE(again.has_value());
    REQUIRE(again->carried.size() == 2);
    CHECK(again->carried[0] == rest);
    CHECK(again->carried[1]
          == vthost::CarriedDelivery { .kind = vthost::DeliveryKind::Screen, .bytes = "\033[cseen" });

    // What the PTY took is everything before the carried rest, exactly.
    auto const taken = payload.size() - rest.bytes.size();
    std::ofstream { flag }.put('\n');
    REQUIRE(eventually([&] { return fileContents(received).size() >= taken; }));
    std::this_thread::sleep_for(std::chrono::milliseconds { 100 });
    CHECK(fileContents(received) == payload.substr(0, taken));

    // Rolled back: the rest, then the parse and its reply, each once.
    session.resume();
    REQUIRE(eventually([&] { return fileContents(received).size() > payload.size(); }));
    REQUIRE(eventually([&] { return pageText(session).contains("seen"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds { 100 });
    auto const all = fileContents(received);
    CHECK(all.starts_with(payload));
    CHECK(all.substr(payload.size()).starts_with("\033[?"));
    CHECK(occurrences(all, "\033[?") == 1);
    CHECK(session.inputBacklog() == 0);

    std::filesystem::remove_all(directory);
}

TEST_CASE("a reply queued while a write was interrupted goes out after the write's rest, not inside it",
          "[vthost][host][upgrade][threading]")
{
    // The program reads nothing until the test lets it, then copies what it reads into a file. A megabyte is
    // pasted; the capture interrupts the write. A reply the terminal queues meanwhile (a focus report, here
    // any reply) must reach the program after the paste, as it would have without the capture.
    auto const directory = std::filesystem::temp_directory_path()
                           / std::format("contour-rest-{}-{}",
                                         ::getpid(),
                                         std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(directory);
    auto const flag = directory / "go";
    auto const received = directory / "received";
    auto const script = std::format("stty raw -echo; printf ready; while [ ! -e '{}' ]; do sleep 0.02; done; "
                                    "exec cat > '{}'",
                                    flag.string(),
                                    received.string());

    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto host = SessionHost {
        loop,
        [&script](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
            return std::make_unique<vtpty::Process>(vtpty::testing::execInfo("/bin/sh", { "-c", script }),
                                                    vtpty::createPty(size, std::nullopt),
                                                    /*escapeSandbox=*/false,
                                                    std::make_shared<vtpty::NoPlacement>());
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Threaded,
                                    .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() }
    };
    auto& session = onlySession(host);
    REQUIRE(eventually([&] { return pageText(session).contains("ready"); }));

    auto const payload = letterPayload(std::size_t { 1024 } * 1024);
    session.writeInput(payload);
    std::this_thread::sleep_for(std::chrono::milliseconds { 300 });
    auto capture = std::async(std::launch::async, [&session] { return session.quiesce(); });
    REQUIRE(readyPromptly(capture));
    auto const quiesced = capture.get();
    REQUIRE(quiesced.has_value());
    REQUIRE_FALSE(quiesced->carried.empty());
    CHECK(quiesced->carried.front().progress == vthost::DeliveryProgress::InterruptedRest);

    // Queued by the terminal while the write waited.
    {
        auto& terminal = session.terminal();
        auto const _ = std::lock_guard { terminal };
        terminal.reply("<REPLY>");
    }

    // Rolled back: the rest of the paste, then the reply.
    session.resume();
    std::ofstream { flag }.put('\n');
    REQUIRE(eventually([&] { return fileContents(received).size() >= payload.size() + 7; }));
    std::this_thread::sleep_for(std::chrono::milliseconds { 100 });
    auto const all = fileContents(received);
    CHECK(all.size() == payload.size() + 7);
    CHECK(all.starts_with(payload));
    CHECK(all.ends_with("<REPLY>"));

    std::filesystem::remove_all(directory);
}

TEST_CASE("a quiesced session crosses into an adopted one, every byte exactly once",
          "[vthost][host][upgrade][threading]")
{
    // The whole hand-over in one process: the old session is quiesced and gives up its PTY and child; a new
    // one adopts them, restores the terminal, replays what was carried, and runs on. The program prints
    // numbered lines throughout and echoes what it is sent, so both directions are checked.
    constexpr auto LineTotal = 300;
    auto settings = vtbackend::Settings {};
    settings.historyLimits = vtbackend::HistoryLimits::plain(vtbackend::LineCount(LineTotal + 100));
    auto old = liveSession(
        // Paced in blocks of ten: a `sleep` process per line made the stream outlast the ten seconds the
        // test waits for it on a slow macOS runner, while a block still leaves it running when quiesced.
        std::format("stty -echo; (i=1; while [ $i -le {} ]; do echo n$i; i=$((i + 1)); "
                    "[ $((i % 10)) -eq 0 ] && sleep 0.05; done) & exec cat -v",
                    LineTotal),
        {},
        std::make_shared<vtpty::NoPlacement>(),
        settings);
    old->start();
    REQUIRE(eventually([&] { return pageText(*old).contains("n2"); }));

    // Captured mid-stream, with input and a reply-raising parse waiting.
    REQUIRE(old->quiesce().has_value());
    old->writeInput("abc\n");
    old->deliverOnPump(vthost::DeliveryKind::Screen, "\033[c");
    auto captured = old->quiesce();
    REQUIRE(captured.has_value());
    auto const lastNumbered = [](std::vector<std::string> const& lines) {
        auto last = 0;
        for (auto const& line: lines)
            if (line.starts_with("n"))
                last = std::max(last, std::stoi(line.substr(1)));
        return last;
    };
    CHECK(lastNumbered(nonEmptyLines(*old)) < LineTotal);

    // The old process lets go of the PTY and the child, and goes; neither closes nor dies with it.
    auto& oldProcess = dynamic_cast<vtpty::Process&>(old->terminal().device());
    auto const inherited = oldProcess.releaseHandover();
    REQUIRE(inherited.has_value());
    auto child = oldProcess.releaseChild();
    REQUIRE(child.has_value());
    old.reset();

    auto pty = vtpty::UnixPty::adopt(*inherited);
    REQUIRE(pty.has_value());
    auto process = vtpty::Process::adopt(*child, std::move(*pty));
    REQUIRE(process.has_value());
    auto restoredSettings =
        vtbackend::settingsFor(captured->terminal, vthost::hostedSessionSettings(settings));
    REQUIRE(restoredSettings.has_value());
    auto closes = std::atomic<int> { 0 };
    auto adopted = std::make_unique<vthost::HostedSession>(
        vtworkspace::SessionId { 1 },
        core::defaultEnvironment(),
        std::move(*process),
        std::move(*restoredSettings),
        vtbackend::HostIdentity {},
        vtbackend::TerminalClocks::system(),
        core::platform::NativeFileSystem::instance(),
        std::function<void()> {},
        std::function<void()> {},
        std::function<void()> {},
        vthost::SessionNotifyCallback {},
        vthost::SessionClipboardCallback {},
        [&closes] { ++closes; },
        vthost::SessionSignalCallback {});
    {
        auto& terminal = adopted->terminal();
        auto const _ = std::lock_guard { terminal };
        REQUIRE(terminal.restoreState(captured->terminal).has_value());
    }
    adopted->replayCarried(std::move(captured->carried));
    adopted->start();
    adopted->writeInput("xyz\n");

    // Output: every numbered line once, in order, across the hand-over.
    auto const allText = [&] {
        return std::ranges::fold_left(
            nonEmptyLines(*adopted), std::string {}, [](std::string all, std::string const& line) {
                return std::move(all) + line + "\n";
            });
    };
    REQUIRE(eventually([&] { return allText().contains("xyz"); }));
    REQUIRE(eventually([&] { return allText().contains(std::format("n{}\n", LineTotal)); }));
    auto numbered = std::vector<std::string> {};
    for (auto const& line: nonEmptyLines(*adopted))
        if (line.starts_with("n"))
            numbered.push_back(line);
    auto expected = std::vector<std::string> {};
    for (auto const number: std::views::iota(1, LineTotal + 1))
        expected.push_back(std::format("n{}", number));
    CHECK(numbered == expected);

    // Input: what was carried, then the reply its parse queued, then what came after, each once.
    auto const text = allText();
    CHECK(occurrences(text, "abc") == 1);
    CHECK(occurrences(text, "^[[?") == 1);
    CHECK(occurrences(text, "xyz") == 1);
    CHECK(text.find("abc") < text.find("^[[?"));
    CHECK(text.find("^[[?") < text.find("xyz"));
    CHECK(closes.load() == 0);
}
#endif

// }}}

// {{{ cell pixel size: one daemon-wide cell, from the latest client that displays the grid

namespace
{

/// @return A cell of @p width by @p height pixels.
[[nodiscard]] vtpty::ImageSize pixels(unsigned width, unsigned height)
{
    return vtpty::ImageSize { vtpty::Width(width), vtpty::Height(height) };
}

/// A host over CountingPty sessions, two clients subscribed to its streams, and helpers that read back
/// each session's cell and PTY.
struct CellHarness
{
    CellHarness()
    {
        host.subscribeStream(&clientA);
        host.subscribeStream(&clientB);
    }

    ~CellHarness()
    {
        host.unsubscribeStream(&clientB);
        host.unsubscribeStream(&clientA);
    }

    CellHarness(CellHarness const&) = delete;
    CellHarness(CellHarness&&) = delete;
    CellHarness& operator=(CellHarness const&) = delete;
    CellHarness& operator=(CellHarness&&) = delete;

    /// Opens one tab and returns its session.
    vtworkspace::SessionId openTab()
    {
        auto const* tab = host.createTab();
        REQUIRE(tab != nullptr);
        return tab->rootPane()->session();
    }

    /// @return @p session's terminal.
    [[nodiscard]] vtbackend::Terminal& terminal(vtworkspace::SessionId session)
    {
        auto* found = host.terminal(session);
        REQUIRE(found != nullptr);
        return *found;
    }

    /// @return The PTY under @p session's terminal.
    [[nodiscard]] vthost::testing::CountingPty& pty(vtworkspace::SessionId session)
    {
        auto& tapped = dynamic_cast<vthost::TappingPty&>(terminal(session).device());
        return dynamic_cast<vthost::testing::CountingPty&>(tapped.inner());
    }

    /// @return Whether every session's terminal lays out on @p cell, and its PTY was told @p cell × its page.
    [[nodiscard]] bool everySessionAt(vtpty::ImageSize cell)
    {
        return std::ranges::all_of(host.sessionIds(), [&](vtworkspace::SessionId session) {
            auto& backing = terminal(session);
            return backing.cellPixelSize() == cell && pty(session).pixelSize() == cell * backing.pageSize();
        });
    }

    /// @return The resizes every session's PTY has been given so far, summed.
    [[nodiscard]] int resizes()
    {
        return std::ranges::fold_left(host.sessionIds(), 0, [&](int sum, vtworkspace::SessionId session) {
            return sum + pty(session).resizes();
        });
    }

    /// @return The sessionResized() announcements both clients heard, summed.
    [[nodiscard]] int resizesHeard() const
    {
        auto sum = 0;
        for (auto const* client: { &clientA, &clientB })
            for (auto const count: client->resizesHeard | std::views::values)
                sum += count;
        return sum;
    }

    /// Reports @p cell and @p area for @p client, as a ResizeRequest carrying both does.
    void report(StubClient& client, vtpty::ImageSize cell, vtpty::PageSize area)
    {
        std::ignore = host.applyClientSize(&client, area, cell);
    }

    core::net::testing::ScriptedBackend source;
    core::net::EventLoop loop { source };
    StubClient clientA;
    StubClient clientB;
    StubClient tmuxClient; ///< A client that reports areas only, never a cell (tmux control mode).
    SessionHost host { loop,
                       [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                           return std::make_unique<vthost::testing::CountingPty>(size);
                       },
                       vtbackend::Settings {},
                       core::defaultEnvironment(),
                       vthost::SessionHostConfig {
                           .pumping = vthost::SessionPumping::Manual,
                           .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() } };
};

/// A 100 pixels wide, 96 pixels tall sixel image: sixteen full bands of one colour.
[[nodiscard]] std::string sixel100x96()
{
    auto image = std::string { "\033Pq\"1;1;100;96#0;2;100;100;100#0" };
    for ([[maybe_unused]] auto const _: std::views::iota(0, 16))
        image += "!100~-";
    image += "\033\\";
    return image;
}

/// @return How many lines and columns of @p backing's page image fragments cover, counted from the top left.
[[nodiscard]] vtpty::PageSize imageExtent(vtbackend::Terminal& backing)
{
    auto const _ = std::lock_guard { backing };
    auto extent = cells(0, 0);
    auto const page = backing.pageSize();
    for (auto const line: std::views::iota(0, unbox<int>(page.lines)))
        for (auto const column: std::views::iota(0, unbox<int>(page.columns)))
            if (backing.primaryScreen()
                    .at(vtbackend::LineOffset(line), vtbackend::ColumnOffset(column))
                    .imageFragment())
            {
                extent.lines = std::max(extent.lines, vtpty::LineCount(line + 1));
                extent.columns = std::max(extent.columns, vtpty::ColumnCount(column + 1));
            }
    return extent;
}

} // namespace

TEST_CASE("SessionHost.cellPixelSize.defaults_before_any_client", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    std::ignore = h.openTab();

    CHECK(h.host.cellPixelSize() == pixels(10, 20));
    CHECK(h.host.learnedCellPixelSize() == std::nullopt);
    CHECK(h.everySessionAt(pixels(10, 20)));
}

TEST_CASE("SessionHost.cellPixelSize.follows_the_latest_client", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    std::ignore = h.openTab();

    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    CHECK(h.everySessionAt(pixels(9, 18)));

    h.report(h.clientB, pixels(18, 36), cells(80, 24));
    CHECK(h.host.cellPixelSize() == pixels(18, 36));
    CHECK(h.host.learnedCellPixelSize() == pixels(18, 36));
    CHECK(h.everySessionAt(pixels(18, 36)));

    // A's window moves to another screen: its new cell is the latest word again.
    h.report(h.clientA, pixels(12, 24), cells(80, 24));
    CHECK(h.everySessionAt(pixels(12, 24)));
}

TEST_CASE("SessionHost.cellPixelSize.applies_a_cell_stated_without_a_grid", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    std::ignore = h.openTab();
    auto const resizesBefore = h.resizes();

    h.host.applyCellPixelSize(&h.clientA, pixels(9, 18));

    // Settled at once, each PTY told once, and nothing announced: no grid moved.
    CHECK(h.host.learnedCellPixelSize() == pixels(9, 18));
    CHECK(h.everySessionAt(pixels(9, 18)));
    CHECK(h.resizes() == resizesBefore + 2);
    CHECK(h.resizesHeard() == 0);

    // A repeat is no new word: nothing moves.
    h.host.applyCellPixelSize(&h.clientA, pixels(9, 18));
    CHECK(h.resizes() == resizesBefore + 2);
}

TEST_CASE("SessionHost.cellPixelSize.settles_a_cell_reported_for_an_unknown_session", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    std::ignore = h.openTab();

    std::ignore =
        h.host.applyPaneSize(&h.clientA, vtworkspace::SessionId { 9999 }, cells(80, 24), pixels(9, 18));

    CHECK(h.host.learnedCellPixelSize() == pixels(9, 18));
    CHECK(h.everySessionAt(pixels(9, 18)));
}

TEST_CASE("SessionHost.cellPixelSize.survives_the_client_leaving", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();

    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    h.host.unsubscribeStream(&h.clientA);

    CHECK(h.host.learnedCellPixelSize() == pixels(9, 18));
    CHECK(h.everySessionAt(pixels(9, 18)));

    std::ignore = h.openTab();
    REQUIRE(h.host.sessionCount() == 2);
    CHECK(h.everySessionAt(pixels(9, 18)));
}

TEST_CASE("SessionHost.cellPixelSize.ignores_clients_without_one", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    h.host.subscribeStream(&h.tmuxClient);

    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    std::ignore = h.host.applyClientSize(&h.tmuxClient, cells(100, 30), std::nullopt);

    CHECK(h.host.cellPixelSize() == pixels(9, 18));
    CHECK(h.everySessionAt(pixels(9, 18)));
    h.host.unsubscribeStream(&h.tmuxClient);
    CHECK(h.everySessionAt(pixels(9, 18)));
}

TEST_CASE("SessionHost.cellPixelSize.changes_without_a_grid_change", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    std::ignore = h.openTab();
    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    auto const resizesBefore = h.resizes();
    auto const heardBefore = h.resizesHeard();

    h.report(h.clientA, pixels(18, 36), cells(80, 24));

    CHECK(h.everySessionAt(pixels(18, 36)));
    CHECK(h.resizes() == resizesBefore + 2); // one per PTY
    CHECK(h.resizesHeard() == heardBefore);  // no grid moved, so nothing to resync
}

TEST_CASE("SessionHost.cellPixelSize.lays_out_a_sixel_after_the_client_left", "[vthost][host][cell][sixel]")
{
    SECTION("on the cell the departed client reported")
    {
        auto h = CellHarness {};
        auto const session = h.openTab();
        h.report(h.clientA, pixels(9, 18), cells(80, 24));
        h.host.unsubscribeStream(&h.clientA);

        h.terminal(session).writeToScreen(sixel100x96());

        // ceil(96 / 18) lines by ceil(100 / 9) columns.
        CHECK(imageExtent(h.terminal(session)) == cells(12, 6));
    }
    SECTION("on the default cell of a host no client ever touched")
    {
        auto h = CellHarness {};
        auto const session = h.openTab();

        h.terminal(session).writeToScreen(sixel100x96());

        // ceil(96 / 20) lines by ceil(100 / 10) columns.
        CHECK(imageExtent(h.terminal(session)) == cells(10, 5));
    }
}

TEST_CASE("SessionHost.cellPixelSize.an_unchanged_re_report_does_not_take_over", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    std::ignore = h.openTab();
    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    h.report(h.clientB, pixels(18, 36), cells(80, 24));
    REQUIRE(h.everySessionAt(pixels(18, 36)));
    auto const resizesBefore = h.resizes();

    // Clients re-assert their sizes on every attach and window event: a repeat is no newer word.
    h.report(h.clientA, pixels(9, 18), cells(80, 24));

    CHECK(h.everySessionAt(pixels(18, 36)));
    CHECK(h.resizes() == resizesBefore);
}

TEST_CASE("SessionHost.cellPixelSize.grid_and_cell_change_resize_once", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    auto const first = h.openTab();
    auto const second = h.openTab();
    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    auto const before = std::array { h.pty(first).resizes(), h.pty(second).resizes() };

    h.report(h.clientA, pixels(18, 36), cells(100, 30));

    CHECK(h.pty(first).resizes() == before[0] + 1);
    CHECK(h.pty(second).resizes() == before[1] + 1);
    CHECK(h.everySessionAt(pixels(18, 36)));
    CHECK(h.terminal(first).totalPageSize().columns == vtpty::ColumnCount(100));
}

TEST_CASE("SessionHost.cellPixelSize.a_departure_moving_grid_and_cell_resizes_once", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    auto const first = h.openTab();
    auto const second = h.openTab();
    h.report(h.clientA, pixels(9, 18), cells(80, 24));
    h.report(h.clientB, pixels(18, 36), cells(100, 30));
    REQUIRE(h.everySessionAt(pixels(18, 36)));
    REQUIRE(h.terminal(first).totalPageSize().columns == vtpty::ColumnCount(100));
    auto const before = std::array { h.pty(first).resizes(), h.pty(second).resizes() };

    // B held both the area and the cell; with B gone, A's take over together.
    h.host.unsubscribeStream(&h.clientB);

    CHECK(h.pty(first).resizes() == before[0] + 1);
    CHECK(h.pty(second).resizes() == before[1] + 1);
    CHECK(h.everySessionAt(pixels(9, 18)));
    CHECK(h.terminal(first).totalPageSize().columns == vtpty::ColumnCount(80));
}

TEST_CASE("SessionHost.grid_resize_keeps_the_cell_size", "[vthost][host][cell]")
{
    auto h = CellHarness {};
    auto const session = h.openTab();
    h.report(h.clientA, pixels(9, 18), cells(80, 24));

    std::ignore = h.host.applyClientSize(&h.clientA, cells(120, 40), std::nullopt);

    auto& backing = h.terminal(session);
    CHECK(backing.totalPageSize().columns == vtpty::ColumnCount(120));
    CHECK(backing.cellPixelSize() == pixels(9, 18));
    CHECK(h.pty(session).pixelSize() == pixels(9, 18) * backing.pageSize());
}

// }}}

namespace
{
/// Whether a test client offered Capability::WorkspaceSwitch.
enum class SwitchSupport : uint8_t
{
    Absent = 0,
    Offered,
};

/// An attached client that can be asked to switch, and records what it was asked.
class SwitchableClient final: public vthost::SessionStreamEvents
{
  public:
    SwitchableClient(vthost::ConnectionId id, SwitchSupport support):
        _id { std::move(id) }, _support { support }
    {
    }

    [[nodiscard]] vthost::ConnectionId connectionId() const override { return _id; }
    [[nodiscard]] bool canSwitch() const noexcept override { return _support == SwitchSupport::Offered; }
    void requestSwitch(vthost::proto::SwitchRequest const& request) override { asked.push_back(request); }

    uint64_t selected = 0; ///< The workspace it selects.
    std::vector<vthost::proto::SwitchRequest> asked;

    [[nodiscard]] uint64_t selectedWorkspace() const noexcept override { return selected; }

  private:
    vthost::ConnectionId _id;
    SwitchSupport _support;
};

vthost::ConnectionId nativeConnection(std::uint64_t index)
{
    return vthost::ConnectionId { .endpoint = "native", .index = index };
}
} // namespace

TEST_CASE("the host remembers which connection typed last", "[vthost][host][switch]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const workspace = h.host.workspaceId();
    auto const session = h.host.model().workspace(workspace)->tabAt(0)->rootPane()->session();
    auto const a = nativeConnection(1);
    auto const b = nativeConnection(2);

    CHECK_FALSE(h.host.lastInputFrom(session).has_value());

    h.host.writeInputFrom(session, "a", a, vthost::proto::InputKind::Keyboard);
    CHECK(h.host.lastInputFrom(session) == a);
    h.host.writeInputFrom(session, "b", b, vthost::proto::InputKind::Keyboard);
    CHECK(h.host.lastInputFrom(session) == b);

    // Input from nobody (the control API) leaves no typist.
    h.host.writeInput(session, "c");
    CHECK_FALSE(h.host.lastInputFrom(session).has_value());
}

TEST_CASE("clientsShowing lists the attached clients that select a workspace", "[vthost][host][switch]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const workspace = h.host.workspaceId().value;
    auto first = SwitchableClient { nativeConnection(1), SwitchSupport::Offered };
    auto second = SwitchableClient { nativeConnection(2), SwitchSupport::Offered };
    first.selected = workspace;
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);

    CHECK(h.host.clientsShowing(workspace) == std::vector { nativeConnection(1) });
    second.selected = workspace;
    CHECK(h.host.clientsShowing(workspace) == std::vector { nativeConnection(1), nativeConnection(2) });
    CHECK(h.host.clientsShowing(999).empty());
    h.host.noteClientDetached(&first, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&second, vthost::DetachKind::Dropped);
}

TEST_CASE("requestSwitch completes with the client's reply, or fails", "[vthost][host][switch]")
{
    using vthost::proto::SwitchOutcome;
    auto h = HostHarness {};
    auto window = SwitchableClient { nativeConnection(1), SwitchSupport::Offered };
    auto old = SwitchableClient { nativeConnection(2), SwitchSupport::Absent };
    h.host.noteClientAttached(&window);
    h.host.noteClientAttached(&old);
    auto outcomes = std::vector<vthost::proto::SwitchReply> {};
    auto const record = [&](vthost::proto::SwitchReply const& reply) {
        outcomes.push_back(reply);
    };
    auto const target = vthost::proto::SwitchTargetWire { .kind = vthost::proto::SwitchDaemonKind::Name,
                                                          .daemon = "admin",
                                                          .workspace = "w2" };
    auto const shown = vtworkspace::WorkspaceId { 4 };

    SECTION("the reply completes it once")
    {
        h.host.requestSwitch(nativeConnection(1), shown, target, record);
        REQUIRE(window.asked.size() == 1);
        CHECK(window.asked.front().target == target);
        CHECK(window.asked.front().workspace == shown.value);
        // It says how long it waits, so the window refuses what it could not do in time.
        CHECK(std::chrono::milliseconds { window.asked.front().answerWithinMs }
              == std::chrono::milliseconds { vthost::SwitchAnswerTimeout });
        CHECK(outcomes.empty());

        // A reply from another connection is not the answer.
        h.host.completeSwitch(
            nativeConnection(2),
            { .request = window.asked.front().request, .outcome = SwitchOutcome::Switched });
        CHECK(outcomes.empty());

        h.host.completeSwitch(nativeConnection(1),
                              { .request = window.asked.front().request,
                                .outcome = SwitchOutcome::PickerShown,
                                .detail = "asked" });
        REQUIRE(outcomes.size() == 1);
        CHECK(outcomes.front().outcome == SwitchOutcome::PickerShown);
        CHECK(outcomes.front().detail == "asked");

        h.host.completeSwitch(nativeConnection(1), { .request = window.asked.front().request });
        CHECK(outcomes.size() == 1);
    }
    SECTION("a client that did not offer the capability fails at once")
    {
        h.host.requestSwitch(nativeConnection(2), shown, target, record);
        REQUIRE(outcomes.size() == 1);
        CHECK(outcomes.front().outcome == SwitchOutcome::Failed);
        CHECK(outcomes.front().detail == "the window cannot switch (client too old)");
        CHECK(old.asked.empty());
    }
    SECTION("an unknown client fails at once")
    {
        h.host.requestSwitch(nativeConnection(9), shown, target, record);
        REQUIRE(outcomes.size() == 1);
        CHECK(outcomes.front().outcome == SwitchOutcome::Failed);
    }
    SECTION("the window going away fails it")
    {
        h.host.requestSwitch(nativeConnection(1), shown, target, record);
        h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
        REQUIRE(outcomes.size() == 1);
        CHECK(outcomes.front().outcome == SwitchOutcome::Failed);
        CHECK(outcomes.front().detail == "the window went away");
    }
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&old, vthost::DetachKind::Dropped);
}

TEST_CASE("requestSwitch fails when the window stays silent", "[vthost][host][switch]")
{
    auto clock = core::platform::ManualClock {};
    auto const source = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *source, clock };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
    auto window = SwitchableClient { nativeConnection(1), SwitchSupport::Offered };
    host.noteClientAttached(&window);
    auto outcomes = std::vector<vthost::proto::SwitchReply> {};
    host.requestSwitch(nativeConnection(1), vtworkspace::WorkspaceId { 1 }, {}, [&](auto const& reply) {
        outcomes.push_back(reply);
    });

    clock.advance(vthost::SwitchAnswerTimeout - std::chrono::seconds { 1 });
    std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    CHECK(outcomes.empty());

    clock.advance(std::chrono::seconds { 2 });
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 3))
        std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes.front().outcome == vthost::proto::SwitchOutcome::Failed);
    CHECK(outcomes.front().detail == "no answer from the window");
    host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

namespace
{
/// A folder tree on this machine's disk: a repository `repo` with a `src` in it, and a plain `plain`.
struct NamedFolders
{
    NamedFolders()
    {
        std::filesystem::create_directories(root / "repo" / ".git");
        std::filesystem::create_directories(root / "repo" / "src");
        std::filesystem::create_directories(root / "plain");
        std::ofstream { root / "repo" / ".git" / "HEAD" } << "ref: refs/heads/main\n";
    }

    NamedFolders(NamedFolders const&) = delete;
    NamedFolders(NamedFolders&&) = delete;
    NamedFolders& operator=(NamedFolders const&) = delete;
    NamedFolders& operator=(NamedFolders&&) = delete;

    ~NamedFolders()
    {
        auto ignored = std::error_code {};
        std::filesystem::remove_all(root, ignored);
    }

    std::filesystem::path root = std::filesystem::temp_directory_path()
                                 / std::format("contour-workspace-name-{}", vthost::currentProcessId());
};

/// @return The name of the workspace @p workspace of @p host.
std::string nameOfWorkspace(SessionHost const& host, vtworkspace::WorkspaceId workspace)
{
    auto const uuid = host.objects().uuidOf(workspace);
    REQUIRE(uuid.has_value());
    return std::string { host.objects().nameOf(
        vtcontrol::ObjectRef { vtcontrol::ObjectKind::Workspace, *uuid }) };
}

/// @return A request whose first shell starts in @p directory.
vthost::SessionSpawnRequest startingIn(std::filesystem::path directory)
{
    auto request = vthost::SessionSpawnRequest {};
    request.commandOverride.emplace();
    request.commandOverride->workingDirectory = std::move(directory);
    return request;
}
} // namespace

TEST_CASE("a created workspace gets its default label once and keeps it after a cd",
          "[vthost][host][workspace-name]")
{
    auto const folders = NamedFolders {};
    auto h = HostHarness {};
    auto const* const workspace = h.host.createWorkspace(startingIn(folders.root / "repo" / "src"));
    REQUIRE(workspace != nullptr);
    CHECK(nameOfWorkspace(h.host, workspace->id()) == "repo");

    // The shell moves on: the name was written once, at creation.
    auto* const terminal = h.host.terminal(workspace->activeTab()->activePane()->session());
    REQUIRE(terminal != nullptr);
    terminal->writeToScreen(
        std::format("\033]7;{}\033\\", vtbackend::test::fileUrlOf(folders.root / "plain")));
    CHECK(nameOfWorkspace(h.host, workspace->id()) == "repo");

    auto const* const plain = h.host.createWorkspace(startingIn(folders.root / "plain"));
    REQUIRE(plain != nullptr);
    CHECK(nameOfWorkspace(h.host, plain->id()) == "plain");
}

TEST_CASE("a preset label wins over the default", "[vthost][host][workspace-name]")
{
    auto const folders = NamedFolders {};
    auto h = HostHarness {};
    auto request = startingIn(folders.root / "repo");
    request.presetIds = vthost::PresetObjectIds { .workspaceName = "restored" };
    auto const* const workspace = h.host.createWorkspace(request);
    REQUIRE(workspace != nullptr);
    CHECK(nameOfWorkspace(h.host, workspace->id()) == "restored");
}

TEST_CASE("a workspace made from a session starts in that session's cwd", "[vthost][host][workspace-name]")
{
    auto const folders = NamedFolders {};
    auto h = HostHarness {};
    auto const* const first = h.host.createWorkspace(startingIn(folders.root / "plain"));
    REQUIRE(first != nullptr);
    auto const from = first->activeTab()->activePane()->session();
    auto* const terminal = h.host.terminal(from);
    REQUIRE(terminal != nullptr);
    terminal->writeToScreen(
        std::format("\033]7;{}\033\\", vtbackend::test::fileUrlOf(folders.root / "repo" / "src")));

    auto request = vthost::SessionSpawnRequest {};
    request.directoryFrom = from;
    auto const* const created = h.host.createWorkspace(request);

    REQUIRE(created != nullptr);
    CHECK(h.seen.back().workingDirectory == folders.root / "repo" / "src");
    CHECK(nameOfWorkspace(h.host, created->id()) == "repo");
}

TEST_CASE("a start directory that is no directory here names no workspace", "[vthost][host][workspace-name]")
{
    auto const folders = NamedFolders {};
    auto h = HostHarness {};
    // As a foreign path from another machine's hello: settled away, so it names nothing either.
    auto const* const workspace = h.host.createWorkspace(startingIn(folders.root / "not" / "here" / "repo"));
    REQUIRE(workspace != nullptr);
    CHECK(h.seen.back().workingDirectory.empty());
    CHECK(nameOfWorkspace(h.host, workspace->id()).empty());
}

namespace
{
/// A kitty medium source that serves one 1x1 RGBA pixel for any path, and counts what it was asked.
class OnePixelMediumSource final: public vtbackend::kitty_graphics::KittyMediumSource
{
  public:
    mutable int reads = 0;

    [[nodiscard]] std::expected<std::vector<uint8_t>, vtbackend::kitty_graphics::MediaRefusal> read(
        std::string_view /*path*/,
        vtbackend::kitty_graphics::Medium /*medium*/,
        vtbackend::kitty_graphics::MediaPolicy const& /*policy*/) const override
    {
        ++reads;
        return std::vector<uint8_t> { 1, 2, 3, 255 };
    }
};
} // namespace

TEST_CASE("a hosted session reads kitty file media with the host's own services", "[vthost][host][media]")
{
    // The daemon's sessions run local processes: what the host was composed with reaches every terminal it
    // spawns, and nothing else grants it.
    auto const source = OnePixelMediumSource {};
    struct Row
    {
        bool granted;
        std::optional<std::string_view> foreground;
        bool read;
    };
    auto const row = GENERATE(Row { .granted = true, .foreground = "bash", .read = true },
                              Row { .granted = true, .foreground = "ssh", .read = false },
                              Row { .granted = true, .foreground = std::nullopt, .read = false },
                              Row { .granted = false, .foreground = "bash", .read = false });
    auto const granted = row.granted;
    auto const services = vtbackend::kitty_graphics::KittyMediumServices {
        .source = source,
        .policy = { .transmission = vtbackend::kitty_graphics::FileTransmission::Enabled,
                    .temporaryRoots = { "/tmp" },
                    .temporaryFileOnlyRoots = {},
                    .allowedRoots = {},
                    .sizeLimit = 1024,
                    .pathCase = vtbackend::kitty_graphics::PathCase::Sensitive }
    };
    auto config =
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                    .kittyMedia = granted ? std::optional { services } : std::nullopt };
    auto const backend = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *backend };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              std::move(config) };

    REQUIRE(host.createTab() != nullptr);
    auto const session = host.model().workspace(host.workspaceId())->activeTab()->rootPane()->session();
    auto* terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);
    auto& mock = dynamic_cast<vtpty::MockPty&>(dynamic_cast<vthost::TappingPty&>(terminal->device()).inner());

    // The foreground process reaches the terminal through the host's byte tap.
    mock.setForegroundProcessName(
        row.foreground.transform([](std::string_view name) { return std::string { name }; }));
    mock.appendStdOutBuffer(std::format("\033_Ga=q,i=31,s=1,v=1,t=f,f=32;{}\033\\",
                                        core::base64::encode("/tmp/tty-graphics-protocol-probe.rgba")));
    REQUIRE(terminal->processInputOnce());

    using namespace std::string_view_literals;
    CHECK(terminal->peekInput()
          == (row.read ? "\033_Gi=31;OK\033\\"sv : "\033_Gi=31;EBADF:file not readable\033\\"sv));
    CHECK(source.reads == (row.read ? 1 : 0));
}

namespace
{
/// The eight bytes every PNG file starts with, and some more: what the fakes below stand a PNG with.
constexpr auto FakePng = std::string_view { "\x89PNG\r\n\x1a\nIHDR" };

/// A kitty medium source that serves FakePng for any path.
class PngMediumSource final: public vtbackend::kitty_graphics::KittyMediumSource
{
  public:
    [[nodiscard]] std::expected<std::vector<uint8_t>, vtbackend::kitty_graphics::MediaRefusal> read(
        std::string_view /*path*/,
        vtbackend::kitty_graphics::Medium /*medium*/,
        vtbackend::kitty_graphics::MediaPolicy const& /*policy*/) const override
    {
        return std::vector<uint8_t>(FakePng.begin(), FakePng.end());
    }
};

/// A decoder that takes any PNG for one opaque white pixel, and counts its calls.
struct OnePixelDecoder
{
    std::shared_ptr<int> calls = std::make_shared<int>(0);

    [[nodiscard]] vtbackend::ImageDecoder decoder() const
    {
        return [calls = calls](vtbackend::ImageFormat format,
                               std::span<uint8_t const> /*data*/,
                               vtbackend::ImageSize& size) -> std::optional<vtbackend::Image::Data> {
            ++*calls;
            if (format != vtbackend::ImageFormat::PNG)
                return std::nullopt;
            size = vtbackend::ImageSize { vtbackend::Width(1), vtbackend::Height(1) };
            return vtbackend::Image::Data { 255, 255, 255, 255 };
        };
    }
};
} // namespace

TEST_CASE("a hosted session decodes PNG images with the host's decoder", "[vthost][host][media]")
{
    // vthost decodes no file format: the daemon's composition root hands its sessions the GUI build's
    // decoder. Without one, a PNG is refused as before -- the file medium's one refusal, or the direct one's
    // EINVAL.
    auto const source = PngMediumSource {};
    auto const decoder = OnePixelDecoder {};
    auto const given = GENERATE(true, false);
    auto config = vthost::SessionHostConfig {
        .pumping = vthost::SessionPumping::Manual,
        .kittyMedia =
            vtbackend::kitty_graphics::KittyMediumServices {
                .source = source,
                .policy = { .transmission = vtbackend::kitty_graphics::FileTransmission::Enabled,
                            .temporaryRoots = { "/tmp" },
                            .temporaryFileOnlyRoots = {},
                            .allowedRoots = {},
                            .sizeLimit = 1024,
                            .pathCase = vtbackend::kitty_graphics::PathCase::Sensitive } },
        .imageDecoder = given ? decoder.decoder() : vtbackend::ImageDecoder {}
    };
    auto const backend = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *backend };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              std::move(config) };

    REQUIRE(host.createTab() != nullptr);
    auto const session = host.model().workspace(host.workspaceId())->activeTab()->rootPane()->session();
    auto* terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);
    auto& mock = dynamic_cast<vtpty::MockPty&>(dynamic_cast<vthost::TappingPty&>(terminal->device()).inner());
    mock.setForegroundProcessName("bash");

    using namespace std::string_view_literals;
    SECTION("from a file")
    {
        mock.appendStdOutBuffer(
            std::format("\033_Ga=t,i=5,f=100,t=f;{}\033\\", core::base64::encode("/tmp/picture.png")));
        REQUIRE(terminal->processInputOnce());
        CHECK(terminal->peekInput()
              == (given ? "\033_Gi=5;OK\033\\"sv : "\033_Gi=5;EBADF:file not readable\033\\"sv));
    }
    SECTION("sent directly")
    {
        mock.appendStdOutBuffer(std::format("\033_Ga=t,i=5,f=100;{}\033\\", core::base64::encode(FakePng)));
        REQUIRE(terminal->processInputOnce());
        CHECK(terminal->peekInput()
              == (given ? "\033_Gi=5;OK\033\\"sv : "\033_Gi=5;EINVAL:could not decode image\033\\"sv));
    }
    CHECK(*decoder.calls == (given ? 1 : 0));
}

TEST_CASE("a hosted session of a build without Qt decodes PNG images with libpng", "[vthost][host][image]")
{
    // What `contour daemon` hosts its sessions with when it is built with CONTOUR_FRONTEND_GUI=OFF: no Qt,
    // and still a PNG decoder, so a headless server shows the PNG a program sends as a desktop's daemon does.
    auto const backend = core::net::makeDefaultBackend();
    auto loop = core::net::EventLoop { *backend };
    auto host = SessionHost { loop,
                              [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
                                  return std::make_unique<vtpty::MockPty>(size);
                              },
                              vtbackend::Settings {},
                              core::defaultEnvironment(),
                              vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                                          .imageDecoder = vtbackend::PngDecoder {} } };

    REQUIRE(host.createTab() != nullptr);
    auto const session = host.model().workspace(host.workspaceId())->activeTab()->rootPane()->session();
    auto* terminal = host.terminal(session);
    REQUIRE(terminal != nullptr);
    auto& mock = dynamic_cast<vtpty::MockPty&>(dynamic_cast<vthost::TappingPty&>(terminal->device()).inner());

    using namespace std::string_view_literals;
    auto const& png = vtbackend::test::png_samples::Rgb8Png;
    mock.appendStdOutBuffer(std::format(
        "_Ga=T,i=5,f=100;{}\\",
        core::base64::encode(std::string_view { reinterpret_cast<char const*>(png.data()), png.size() })));
    REQUIRE(terminal->processInputOnce());
    CHECK(terminal->peekInput() == "_Gi=5;OK\\"sv);
    auto const fragment =
        terminal->primaryScreen().at(vtbackend::LineOffset(0), vtbackend::ColumnOffset(0)).imageFragment();
    REQUIRE(fragment);
    CHECK(fragment->rasterizedImage().image().size()
          == vtbackend::ImageSize { vtbackend::Width(2), vtbackend::Height(2) });
}

// {{{ daemon attention
namespace
{
/// Records what the host states of each pane's attention, in the order it does.
class AttentionRecorder final: public vthost::SessionStreamEvents
{
  public:
    void paneAttentionChanged(uint64_t session, vthost::PaneAttention const& attention) override
    {
        told.emplace_back(session, attention);
    }

    std::vector<std::pair<uint64_t, vthost::PaneAttention>> told;
};

/// Turns @p loop until nothing it was posted is left.
void drainHost(core::net::EventLoop& loop)
{
    for ([[maybe_unused]] auto const turn: std::views::iota(0, 20))
        std::ignore = loop.runOnce(std::chrono::milliseconds { 0 });
}
} // namespace

TEST_CASE("SessionHost.attention.watched_pane", "[vthost][host][daemon-attention]")
{
    auto h = HostHarness {};
    REQUIRE(h.host.createTab() != nullptr);
    auto const session = h.host.model().workspace(h.host.workspaceId())->activeTab()->rootPane()->session();
    auto recorder = AttentionRecorder {};
    h.host.subscribeStream(&recorder);
    auto window = SelectingClient {};
    window.id = vthost::ConnectionId { .endpoint = "test", .index = 1 };
    h.host.noteClientAttached(&window);
    auto const shown = std::vector { session.value };

    SECTION("a bell outside the watched set is noted and told")
    {
        h.host.terminal(session)->writeToScreen("\a");
        drainHost(h.loop);
        REQUIRE_FALSE(recorder.told.empty());
        CHECK(recorder.told.back().first == session.value);
        CHECK(recorder.told.back().second.bell == vthost::proto::PaneBell::Rang);
    }
    SECTION("an unfocused window's shown pane is not watched")
    {
        h.host.noteShown(window.id, vthost::proto::WindowFocus::Unfocused, shown);
        CHECK_FALSE(h.host.isWatched(session.value));
    }
    SECTION("a pane entering the watched set is cleared, and bells there mark nothing")
    {
        h.host.terminal(session)->writeToScreen("\a");
        drainHost(h.loop);
        REQUIRE(recorder.told.back().second.bell == vthost::proto::PaneBell::Rang);
        auto const serial = h.host.attentionLastSerial();

        h.host.noteShown(window.id, vthost::proto::WindowFocus::Focused, shown);
        CHECK(h.host.isWatched(session.value));
        CHECK(recorder.told.back().second.bell == vthost::proto::PaneBell::Silent);
        auto const toldBefore = recorder.told.size();

        h.host.terminal(session)->writeToScreen("\a");
        drainHost(h.loop);
        CHECK(recorder.told.size() == toldBefore);
        CHECK(h.host.attentionLastSerial() == serial);
    }
    SECTION("a detached window's report stops watching")
    {
        h.host.noteShown(window.id, vthost::proto::WindowFocus::Focused, shown);
        REQUIRE(h.host.isWatched(session.value));
        h.host.noteClientDetached(&window, vthost::DetachKind::Closed);
        CHECK_FALSE(h.host.isWatched(session.value));
    }
    SECTION("a later report replaces the connection's earlier one")
    {
        h.host.noteShown(window.id, vthost::proto::WindowFocus::Focused, shown);
        h.host.noteShown(window.id, vthost::proto::WindowFocus::Focused, {});
        CHECK_FALSE(h.host.isWatched(session.value));
    }
    SECTION("a MarkSeen of a session the host does not hold changes nothing")
    {
        auto const unknown = session.value + 1000;
        CHECK(h.host.markPaneSeen(unknown, vthost::SeenSerials { .statusGeneration = 4 })
              == vthost::AttentionChange::Unchanged);
        CHECK(std::ranges::none_of(h.host.paneAttention(),
                                   [unknown](auto const& entry) { return entry.first == unknown; }));
    }
    SECTION("a closed pane leaves the ledger")
    {
        REQUIRE(std::ranges::any_of(h.host.paneAttention(),
                                    [&](auto const& entry) { return entry.first == session.value; }));
        h.host.closeSession(session);
        drainHost(h.loop);
        CHECK(std::ranges::none_of(h.host.paneAttention(),
                                   [&](auto const& entry) { return entry.first == session.value; }));
    }

    h.host.noteClientDetached(&window, vthost::DetachKind::Closed);
    h.host.unsubscribeStream(&recorder);
}
// }}}
