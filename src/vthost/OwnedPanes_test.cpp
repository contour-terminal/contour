// SPDX-License-Identifier: Apache-2.0
//
// The agent panes daemon-scoped extensions open (IOwnedPanes), on a SessionHost whose sessions run on devices
// that never end by themselves: where a pane opens, that it takes no focus, what it runs, when it is listed,
// whose it is, what status it shows, and what its registry file holds.

#include <vtbackend/screen/LocalTime.hpp>
#include <vtbackend/screen/TerminalClocks.hpp>
#include <vtbackend/vt/ProgramStatus.hpp>

#include <vtpty/ChannelPty.hpp>
#include <vtpty/DirectoryHandle.hpp>

#include <core/Environment.hpp>
#include <core/log/LogSink.hpp>
#include <core/net/PlatformLoop.hpp>
#include <core/platform/Clock.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <vtcontrol/testing/SequentialUuidSource.hpp>
#include <vtextension/DaemonWorld.hpp>
#include <vtextension/DeclaredPanes.hpp>
#include <vtextension/Manifest.hpp>
#include <vtextension/testing/FakeDirectoryOpener.hpp>
#include <vthost/DaemonWorldExtensions.hpp>
#include <vthost/ExtensionHosting.hpp>
#include <vthost/LoopDrain.hpp>
#include <vthost/OwnedPaneStore.hpp>
#include <vthost/OwnedPanes.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/testing/FakeDaemonWorldHosting.hpp>
#include <vthost/testing/FakeProfileCatalog.hpp>
#include <vthost/testing/RecordingDurableFiles.hpp>
#include <vthost/testing/ServedTesting.hpp>

using namespace std::chrono_literals;
using namespace vthost;
using vthost::testing::FakeWindow;
using vtworkspace::SessionId;

namespace
{

constexpr auto Example = std::string_view { "example" };
constexpr auto Other = std::string_view { "other" };

/// Where an agent pane opens.
enum class PaneLands : uint8_t
{
    WhereTheWindowLooks = 0, ///< In the workspace the window focused last selects.
    BesideTheDashboard,      ///< In its dashboard's workspace.
};

/// What became of the window an origin was minted for, by the time the pane is revealed with it.
enum class OriginFate : uint8_t
{
    Detached = 0, ///< It detached.
    HandedOn,     ///< It is attached, but the origin was minted for another extension than the revealing one.
};

/// How a bench's host spawns, as far as held directories go.
struct BenchSandbox
{
    /// Whether a spawn under a policy can enter a held directory; empty: under every one.
    std::function<vtpty::HeldDirectorySpawn(SandboxEscape)> rule {};
    SandboxEscape ptySandbox = SandboxEscape::Escapes; ///< The host's own policy.
    /// The default profile's policy, its sessions spawned through the profile factory; nullopt: no profiles.
    std::optional<SandboxEscape> profileSandbox {};
};

/// @return A rule under which only a contained spawn enters a held directory, as in a Flatpak.
[[nodiscard]] std::function<vtpty::HeldDirectorySpawn(SandboxEscape)> flatpakRule()
{
    return [](SandboxEscape escape) {
        return escape == SandboxEscape::Contained ? vtpty::HeldDirectorySpawn::Supported
                                                  : vtpty::HeldDirectorySpawn::Unsupported;
    };
}

/// A host whose sessions pump on devices that never end by themselves, recording what each spawn was asked to
/// run; the spawn of a program named `fails` fails. A fake daemon world journals the hints it is raised.
struct PanesBench
{
    explicit PanesBench(
        std::shared_ptr<IOwnedPaneStore> registry = std::make_shared<InMemoryOwnedPaneStore>(),
        BenchSandbox sandboxes = {}):
        store { std::move(registry) },
        sandbox { std::move(sandboxes) },
        host { loop,
               [this](vtbackend::PageSize size,
                      std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                   return spawnDevice(size, commandOverride);
               },
               vtbackend::Settings {},
               core::defaultEnvironment(),
               config() }
    {
        auto* const tab = host.createTab();
        REQUIRE(tab != nullptr);
        shellTab = tab->id();
        shell = tab->rootPane()->session();
        first = host.workspaceId();
        // The registry is reconciled once the constructor's posted job ran.
        REQUIRE(eventually([this] { return panes().list(Example).has_value(); }));
        // Asked before that, the extension hears Panes once reconciled: that hint is the bench's, not a
        // test's.
        REQUIRE(eventually(
            [this] { return std::ranges::contains(*journal, std::format("hint {} panes", Example)); }));
        journal->clear();
    }

    PanesBench(PanesBench const&) = delete;
    PanesBench(PanesBench&&) = delete;
    PanesBench& operator=(PanesBench const&) = delete;
    PanesBench& operator=(PanesBench&&) = delete;
    ~PanesBench() = default;

    [[nodiscard]] SessionHostConfig config()
    {
        auto config = SessionHostConfig {
            .pumping = SessionPumping::Threaded,
            .daemonWorld =
                [this](DaemonWorldEvents events, OwnerPost post, DaemonWorldWiring wiring) {
                    world = std::make_shared<vthost::testing::FakeDaemonWorldHosting>(
                        journal, std::move(post), std::move(events));
                    world->rows = { ExtensionActionRows { .extension = std::string(Example),
                                                          .title = "Agents",
                                                          .state = vtcontrol::ExtensionState::Running,
                                                          .rows = { { "open", "Open Agents" } } } };
                    tabs = &wiring.tabs;
                    input = &wiring.input;
                    return world;
                },
            .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>(),
            .servedIds = std::make_shared<vthost::testing::ServedUuids>(),
            .ownedPaneStore = store,
        };
        if (sandbox.profileSandbox)
        {
            config.profiles = profiles();
            config.profilePtys = [this](vtbackend::PageSize size,
                                        vtpty::Process::ExecInfo const& shell,
                                        SandboxEscape /*escape*/) {
                return spawnDevice(size, shell);
            };
        }
        // Whose typing a reveal may stand on, and for how long, is judged by this clock.
        config.clocks = vtbackend::TerminalClocks { .steady = clock,
                                                    .wall = core::platform::defaultSystemWallClock(),
                                                    .localTime = &vtbackend::systemLocalTime };
        config.ptySandbox = sandbox.ptySandbox;
        config.heldDirectorySpawn = sandbox.rule;
        // Only a program named `not-installed` is missing.
        config.programFound = [](vtpty::Process::ExecInfo const& exec) {
            return exec.program != "not-installed";
        };
        return config;
    }

    [[nodiscard]] OwnedPanes& panes() { return host.ownedPanes(); }

    /// Records a spawn and makes its device; none for a program named `fails`. Tells onSpawn first.
    [[nodiscard]] std::unique_ptr<vtpty::Pty> spawnDevice(vtbackend::PageSize size,
                                                          std::optional<vtpty::Process::ExecInfo> const& exec)
    {
        if (onSpawn && exec)
            onSpawn(*exec);
        auto const lock = std::lock_guard { spawnsMutex };
        spawns.push_back(exec);
        if (exec && exec->program == "fails")
            return nullptr;
        auto device = std::make_unique<vtpty::ChannelPty>(size);
        devices.push_back(device.get());
        return device;
    }

    /// @return A catalog whose one profile, the default, runs under the bench's profile policy.
    [[nodiscard]] std::shared_ptr<ProfileCatalog const> profiles() const
    {
        auto profile = vthost::testing::fakeProfile("/bin/sh", vtbackend::LineCount(100));
        profile.sandbox = *sandbox.profileSandbox;
        return std::make_shared<vthost::testing::FakeProfileCatalog>(
            std::map<std::string, ResolvedProfile> { { "main", std::move(profile) } }, "main");
    }

    /// @return A spawn of @p extension's agent, tagged @p tag, near @p nearTab, running @p program.
    [[nodiscard]] OwnedPaneSpawn spawn(std::string_view extension = Example,
                                       std::string_view tag = "run-1",
                                       std::optional<std::string> nearTab = std::nullopt,
                                       std::string program = "claude") const
    {
        return OwnedPaneSpawn {
            .extension = std::string(extension),
            .argv = { std::move(program), "--model", "opus" },
            .environment = { { "GIT_CONFIG_COUNT", "2" } },
            .removedEnvironment = { "GIT_DIR", "GH_REPO" },
            .directory = directory,
            .cwd = directory->resolvedPath(),
            .title = "run-1",
            .tag = std::string(tag),
            .nearTab = std::move(nearTab),
        };
    }

    /// Opens @p spawn and turns the loop until its creation ran.
    /// @return The pane's id.
    [[nodiscard]] std::string openNow(OwnedPaneSpawn spawn)
    {
        auto const extension = spawn.extension;
        auto opened = panes().open(std::move(spawn));
        REQUIRE(opened.has_value());
        REQUIRE(eventually([&] { return stateOf(extension, *opened) != OwnedPaneState::Pending; }));
        return *opened;
    }

    /// @return The listing of @p pane of @p extension; nullopt when it is not listed.
    [[nodiscard]] std::optional<OwnedPaneInfo> infoOf(std::string_view extension, std::string const& pane)
    {
        auto const listed = panes().list(extension);
        REQUIRE(listed.has_value());
        auto const found = std::ranges::find(*listed, pane, &OwnedPaneInfo::pane);
        return found != listed->end() ? std::optional { *found } : std::nullopt;
    }

    /// @return Where @p pane of @p extension stands; nullopt when it is not listed.
    [[nodiscard]] std::optional<OwnedPaneState> stateOf(std::string_view extension, std::string const& pane)
    {
        return infoOf(extension, pane).transform([](OwnedPaneInfo const& info) { return info.state; });
    }

    /// @return The session of the pane @p pane.
    [[nodiscard]] std::optional<SessionId> sessionOf(std::string const& pane) const
    {
        for (auto const session: host.sessionIds())
            if (auto const uuid = host.objects().uuidOf(session); uuid && vtcontrol::toString(*uuid) == pane)
                return session;
        return std::nullopt;
    }

    /// @return The workspace @p session's tab is in.
    [[nodiscard]] vtworkspace::WorkspaceId workspaceOf(SessionId session) const
    {
        auto const [workspace, tab, leaf] = host.model().findSessionLeaf(session);
        REQUIRE(workspace != nullptr);
        return workspace->id();
    }

    /// @return The tab @p session runs in.
    [[nodiscard]] vtworkspace::TabId tabOf(SessionId session) const
    {
        auto const [workspace, tab, leaf] = host.model().findSessionLeaf(session);
        REQUIRE(tab != nullptr);
        return tab->id();
    }

    /// @return The active tab of @p workspace.
    [[nodiscard]] vtworkspace::TabId activeTabIn(vtworkspace::WorkspaceId workspace) const
    {
        auto const* const found = host.model().workspace(workspace);
        REQUIRE(found != nullptr);
        REQUIRE(found->activeTab() != nullptr);
        return found->activeTab()->id();
    }

    /// Attaches @p window selecting @p workspace, focused, and mints its origin as invoking an action does.
    [[nodiscard]] Origin attach(FakeWindow& window, vtworkspace::WorkspaceId workspace)
    {
        window.selected = workspace.value;
        host.subscribeStream(&window);
        host.noteClientAttached(&window);
        host.noteFocus(window, proto::WindowFocus::Focused);
        REQUIRE(host.invokeExtensionAction(window.connectionId(), Example, "open")
                == InvocationEffect::Deliver);
        auto const taken = host.extensionActions().take(Example);
        REQUIRE(taken.size() == 1);
        return taken.front().second;
    }

    void detach(FakeWindow& window)
    {
        host.noteClientDetached(&window, DetachKind::Closed);
        host.forgetActionOrigin(window.connectionId());
        host.unsubscribeStream(&window);
    }

    /// @return How many times @p extension was raised ServedHint::Panes.
    [[nodiscard]] std::size_t paneHints(std::string_view extension = Example) const
    {
        return static_cast<std::size_t>(
            std::ranges::count(*journal, std::format("hint {} panes", extension)));
    }

    /// Turns the loop until @p condition holds, for at most ten seconds.
    /// @return Whether it held.
    [[nodiscard]] bool eventually(std::function<bool()> const& condition)
    {
        auto const deadline = std::chrono::steady_clock::now() + 10s;
        while (!condition())
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::ignore = loop.runOnce(10ms);
        }
        return true;
    }

    /// Turns the loop a few times, for what it has queued.
    void settle()
    {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 5))
            std::ignore = loop.runOnce(1ms);
    }

    std::shared_ptr<IOwnedPaneStore> store;
    BenchSandbox sandbox;
    std::shared_ptr<std::vector<std::string>> journal = std::make_shared<std::vector<std::string>>();
    std::shared_ptr<vthost::testing::FakeDaemonWorldHosting> world;
    IServedTabs* tabs = nullptr;
    IServedTabLookup* input = nullptr; ///< The host's record of input into served tabs.
    std::mutex spawnsMutex;
    std::vector<std::optional<vtpty::Process::ExecInfo>> spawns; ///< Every spawn's override, in order.
    std::vector<vtpty::ChannelPty*> devices;                     ///< Every session's device, in spawn order.
    /// Called on the loop as a session is spawned, before its device is made.
    std::function<void(vtpty::Process::ExecInfo const&)> onSpawn {};
    std::shared_ptr<vtpty::DirectoryHandle const> directory = std::make_shared<vtpty::DirectoryHandle const>(
        vtpty::DirectoryHandle::unbacked(std::filesystem::temp_directory_path().string()));
    core::platform::ManualClock clock; ///< The host's sessions' steady clock.
    core::net::PlatformLoop loop;
    SessionHost host;
    LoopDrain drain { loop }; ///< Declared after the host: destroyed first, as LoopDrain asks.
    vtworkspace::TabId shellTab {};
    SessionId shell {};
    vtworkspace::WorkspaceId first {};
};

/// A registry whose saves wait until released, as a disk that does not answer: its records reach the store
/// behind it only then.
struct BlockingStore final: IOwnedPaneStore
{
    [[nodiscard]] std::vector<std::pair<std::string, std::vector<OwnedPaneRecord>>> loadAll() const override
    {
        return records.loadAll();
    }

    [[nodiscard]] std::expected<void, OwnedPaneStoreError> save(
        std::string_view extension, std::span<OwnedPaneRecord const> saved) override
    {
        {
            auto lock = std::unique_lock { mutex };
            ++waiting;
            changed.notify_all();
            changed.wait(lock, [this] { return released; });
        }
        return records.save(extension, saved);
    }

    void release()
    {
        {
            auto const lock = std::scoped_lock { mutex };
            released = true;
        }
        changed.notify_all();
    }

    /// @return Whether a save is waiting for the disk, or has.
    [[nodiscard]] bool entered()
    {
        auto const lock = std::scoped_lock { mutex };
        return waiting > 0;
    }

    /// @return The records saved for @p extension.
    [[nodiscard]] std::vector<OwnedPaneRecord> savedOf(std::string_view extension) const
    {
        for (auto const& [name, saved]: records.loadAll())
            if (name == extension)
                return saved;
        return {};
    }

    InMemoryOwnedPaneStore records;
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t waiting = 0;
    bool released = false;
};

} // namespace

TEST_CASE("an agent pane opened by pane-open leaves the previous tab active", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto* const second = b.host.createTab(); // active: second; previous: the shell's
    REQUIRE(second != nullptr);
    auto const secondTab = second->id();
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    CHECK(b.workspaceOf(*session) == b.first);
    auto const* const workspace = b.host.model().workspace(b.first);
    REQUIRE(workspace != nullptr);
    CHECK(workspace->activeTab()->id() == secondTab);
    // The agent's tab was never active: "previous tab" still goes to the user's own previous one.
    REQUIRE(workspace->previousActiveTab() != nullptr);
    CHECK(workspace->previousActiveTab()->id() == b.shellTab);
}

TEST_CASE("pane-open opens near its own dashboard, never near another extension's tab", "[vthost][panes]")
{
    // Where the pane opens when its extension names the example extension's dashboard.
    struct Row
    {
        std::string_view name;
        std::string_view extension;
        PaneLands lands = PaneLands::WhereTheWindowLooks;
    };
    auto const row =
        GENERATE(Row { .name = "its own", .extension = Example, .lands = PaneLands::BesideTheDashboard },
                 Row { .name = "another's", .extension = Other, .lands = PaneLands::WhereTheWindowLooks });
    INFO(row.name);
    auto b = PanesBench {};
    auto* const second = b.host.createWorkspace();
    REQUIRE(second != nullptr);
    auto const secondId = second->id();
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, secondId);
    auto const dashboard = b.tabs->open(Example, "Agents", "", "agents", origin);
    REQUIRE(dashboard.has_value());
    // The window then looks at the first workspace.
    window.selected = b.first.value;
    b.host.noteSelected(window);

    auto const pane = b.openNow(b.spawn(row.extension, "run-1", *dashboard));
    CHECK(b.workspaceOf(*b.sessionOf(pane))
          == (row.lands == PaneLands::BesideTheDashboard ? secondId : b.first));
    b.detach(window);
}

TEST_CASE("pane-open near a closed dashboard opens in the focused workspace", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto* const second = b.host.createWorkspace();
    REQUIRE(second != nullptr);
    auto const secondId = second->id();
    auto window = FakeWindow { 1 };
    std::ignore = b.attach(window, secondId);

    auto const pane = b.openNow(b.spawn(Example, "run-1", std::string { "no-such-tab" }));
    CHECK(b.workspaceOf(*b.sessionOf(pane)) == secondId);
    b.detach(window);

    // With no window at all: the host's first workspace.
    auto const alone = b.openNow(b.spawn(Example, "run-2", std::string { "no-such-tab" }));
    CHECK(b.workspaceOf(*b.sessionOf(alone)) == b.first);
}

TEST_CASE("the agent is the pane's program", "[vthost][panes]")
{
    // What SessionHost hands the PTY factory; the daemon's applies it with ShellOverride::Overlays, the
    // program replacing the shell's (ShellPtyFactory_test pins what the child then sees).
    auto b = PanesBench {};
    std::ignore = b.openNow(b.spawn());
    auto const lock = std::lock_guard { b.spawnsMutex };
    REQUIRE(b.spawns.size() == 2);
    auto const& spawned = b.spawns.back();
    REQUIRE(spawned.has_value());
    CHECK(spawned->program == "claude");
    CHECK(spawned->arguments == std::vector<std::string> { "--model", "opus" });
    CHECK(spawned->env.at("GIT_CONFIG_COUNT") == "2");
    CHECK(spawned->env.contains("CONTOUR_PANE"));
    CHECK(spawned->removedEnvironment == std::vector<std::string> { "GIT_DIR", "GH_REPO" });
    CHECK(spawned->directory == b.directory);
    CHECK(spawned->workingDirectory == b.directory->resolvedPath());
}

TEST_CASE("a pending pane is listed", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const opened = b.panes().open(b.spawn());
    REQUIRE(opened.has_value());
    // Before the loop turns: the creation is still posted.
    auto const listed = b.panes().list(Example);
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    CHECK(listed->front()
          == OwnedPaneInfo { .pane = *opened,
                             .tag = "run-1",
                             .status = std::nullopt,
                             .program = PaneLiveness::Alive,
                             .state = OwnedPaneState::Pending });
    REQUIRE(b.eventually([&] { return b.stateOf(Example, *opened) == OwnedPaneState::Open; }));
}

TEST_CASE("closing a pending pane cancels its creation", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const opened = b.panes().open(b.spawn());
    REQUIRE(opened.has_value());
    REQUIRE(b.panes().close(Example, *opened).has_value());
    CHECK(b.stateOf(Example, *opened) == OwnedPaneState::Cancelled);

    REQUIRE(b.eventually([&] { return !b.stateOf(Example, *opened).has_value(); }));
    auto const lock = std::lock_guard { b.spawnsMutex };
    CHECK(b.spawns.size() == 1); // the shell's only: the agent was never spawned
    CHECK_FALSE(b.sessionOf(*opened).has_value());
}

TEST_CASE("a pane stays listed until its session ended", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    b.journal->clear();

    REQUIRE(b.panes().close(Example, pane).has_value());
    // Still listed, closing, until the loop ended its session.
    CHECK(b.stateOf(Example, pane) == OwnedPaneState::Closing);
    REQUIRE(b.eventually([&] { return !b.stateOf(Example, pane).has_value(); }));
    CHECK_FALSE(b.host.hostedSession(*session) != nullptr);
    CHECK(b.paneHints() == 1);
}

namespace
{

/// Captures the registry as a live upgrade does (SessionHost::flushOwnedPanes()) as an agent's session begins
/// to end, while it is still hosted.
class UpgradeCaptureOnClose final: public SessionStreamEvents
{
  public:
    UpgradeCaptureOnClose(SessionHost& host, IOwnedPaneStore const& store, SessionId shell):
        _host { host }, _store { store }, _shell { shell }
    {
    }

    void sessionClosing(SessionId session) override
    {
        if (session == _shell || captured)
            return;
        _host.flushOwnedPanes();
        captured = std::vector<OwnedPaneRecord> {};
        for (auto const& [extension, records]: _store.loadAll())
            if (extension == Example)
                captured = records;
    }

    std::optional<std::vector<OwnedPaneRecord>> captured; ///< The registry of Example, once captured.

  private:
    SessionHost& _host;
    IOwnedPaneStore const& _store;
    SessionId _shell;
};

} // namespace

TEST_CASE("a pane closed while it was created is carried by an upgrade until its session ended",
          "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const opened = b.panes().open(b.spawn());
    REQUIRE(opened.has_value());
    // Closed as its session is spawned: created, but cancelled, so its session ends at once.
    b.onSpawn = [&](vtpty::Process::ExecInfo const&) {
        CHECK(b.panes().close(Example, *opened).has_value());
    };
    auto capture = UpgradeCaptureOnClose { b.host, *b.store, b.shell };
    b.host.subscribeStream(&capture);
    REQUIRE(b.eventually([&] { return !b.stateOf(Example, *opened).has_value(); }));
    b.host.unsubscribeStream(&capture);
    b.onSpawn = {};

    // Captured while it ended, it was in the registry: the next image takes it for the agent pane it is.
    REQUIRE(capture.captured.has_value());
    REQUIRE(capture.captured->size() == 1);
    CHECK(vtcontrol::toString(capture.captured->front().pane) == *opened);
    // Its session ended, it is gone from the registry too.
    b.host.flushOwnedPanes();
    for (auto const& [extension, records]: b.store->loadAll())
        CHECK((extension != Example || records.empty()));
}

TEST_CASE("a failed creation removes the pane and raises Panes", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const opened = b.panes().open(b.spawn(Example, "run-1", std::nullopt, "fails"));
    REQUIRE(opened.has_value());
    REQUIRE(b.eventually([&] { return !b.stateOf(Example, *opened).has_value(); }));
    REQUIRE(b.eventually([&] { return b.paneHints() == 1; }));
    CHECK(b.activeTabIn(b.first) == b.shellTab);
}

TEST_CASE("an extension cannot close or list a pane it did not open", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());

    CHECK(b.panes().close(Other, pane)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    auto const shellPane = b.host.objects().uuidOf(b.shell);
    REQUIRE(shellPane.has_value());
    CHECK(b.panes().close(Example, vtcontrol::toString(*shellPane))
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    CHECK(b.panes().close(Example, "not-a-uuid")
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    CHECK(b.panes().list(Other)
          == std::expected<std::vector<OwnedPaneInfo>, OwnedPaneError> { std::vector<OwnedPaneInfo> {} });
    b.settle();
    CHECK(b.sessionOf(pane).has_value());
    CHECK(b.host.hostedSession(b.shell) != nullptr);
}

TEST_CASE("pane-send's bytes reach the agent's device, and only an open pane of its own", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());
    REQUIRE(b.devices.size() == 2);
    auto* const device = b.devices.back();

    constexpr auto Bytes = std::string_view { "\x1b[200~hello\x1b[201~\r" };
    REQUIRE(b.panes().write(Example, pane, Bytes).has_value());
    REQUIRE(b.eventually([&] { return device->stdinSnapshot().contains(Bytes); }));

    CHECK(b.panes().write(Other, pane, Bytes)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    CHECK(b.panes().write(Example, "not-a-uuid", Bytes)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    REQUIRE(b.panes().close(Example, pane).has_value());
    CHECK(b.panes().write(Example, pane, Bytes)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone });
}

TEST_CASE("pane-key's key reaches the agent's device alone, and never another extension's pane",
          "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());
    auto const foreign = b.openNow(b.spawn(Other, "run-2"));
    REQUIRE(b.devices.size() == 3);
    auto* const device = b.devices[1];
    auto* const foreignDevice = b.devices.back();

    // What DeclaredPanes::press() makes of `1`: the digit, with no paste around it and no Enter.
    auto const digit = vtextension::bytesOf(vtextension::PaneKeyName::Digit1);
    REQUIRE(b.panes().write(Example, pane, digit).has_value());
    REQUIRE(b.eventually([&] { return device->stdinSnapshot().contains(digit); }));
    CHECK_FALSE(device->stdinSnapshot().contains("\x1b[200~"));

    // Another extension's pane is refused, and its program reads nothing.
    CHECK(b.panes().write(Example, foreign, digit)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned });
    b.settle();
    CHECK_FALSE(foreignDevice->stdinSnapshot().contains(digit));
}

namespace
{
/// An extension that may type into its panes (`pane-input`), as the daemon's policy reads it.
[[nodiscard]] vtextension::Manifest typingManifest()
{
    auto manifest = vtextension::parseManifestText("name = example\nversion = 2\nplacement daemon\n"
                                                   "root w = config:w\npane agent @w = sh\npane-input\n");
    REQUIRE(manifest.has_value());
    return *std::move(manifest);
}
} // namespace

TEST_CASE("pane-send and pane-key type only within the grace of a key or click into the extension's own tab",
          "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first);
    auto const pane = b.openNow(b.spawn());
    auto* const device = b.devices.back();
    auto const dashboard = b.tabs->open(Example, "Agents", "", "agents", origin);
    // Another extension with a tab of its own, opened on an action the user invoked for it.
    b.world->rows.push_back(ExtensionActionRows { .extension = std::string(Other),
                                                  .title = "Others",
                                                  .state = vtcontrol::ExtensionState::Running,
                                                  .rows = { { "open", "Open Others" } } });
    REQUIRE(b.host.invokeExtensionAction(window.connectionId(), Other, "open") == InvocationEffect::Deliver);
    auto const othersOrigins = b.host.extensionActions().take(Other);
    REQUIRE(othersOrigins.size() == 1);
    auto const othersTab = b.tabs->open(Other, "Others", "", "others", othersOrigins.front().second);
    REQUIRE(dashboard.has_value());
    REQUIRE(othersTab.has_value());
    REQUIRE(b.eventually([&] { return b.sessionOf(*dashboard) && b.sessionOf(*othersTab); }));

    // The daemon's policy for the example extension, on the host's own record of the user's input.
    auto const manifest = typingManifest();
    auto directories = vtextension::testing::FakeDirectoryOpener {};
    directories.add("/w");
    auto const host = paneHostOf(
        vtextension::ServedTabOwner {
            .extension = Example, .title = "Agents", .scheme = "agents", .moduleDigest = "3f9a" },
        DaemonWorldWiring {
            .tabs = *b.tabs, .actions = b.host.extensionActions(), .panes = b.panes(), .input = *b.input });
    auto panes = vtextension::DeclaredPanes::create(
        vtextension::DeclaredPanesConfig { .manifest = manifest,
                                           .roots = { { .label = "w", .paths = { "/w" } } },
                                           .inheritedEnvironment = {} },
        directories,
        *host);
    REQUIRE(panes.has_value());
    auto const refused =
        std::expected<void, vtextension::PaneError> { std::unexpect, vtextension::PaneError::NoUserInput };
    auto const typeInto = [&](std::string const& tab) {
        b.host.writeInputFrom(*b.sessionOf(tab), "\r", window.connectionId(), proto::InputKind::Keyboard);
    };

    SECTION("with no input at all, nothing is typed")
    {
        CHECK((*panes)->send(pane, "hello") == refused);
        CHECK((*panes)->press(pane, vtextension::PaneKeyName::Digit1) == refused);
        b.settle();
        CHECK_FALSE(device->stdinSnapshot().contains("hello"));
    }
    SECTION("right after a key into its own tab, one typing is typed, each on a key of its own")
    {
        typeInto(*dashboard);
        b.clock.advance(ServedInputGrace);
        REQUIRE((*panes)->send(pane, "hello").has_value());
        typeInto(*dashboard);
        REQUIRE((*panes)->press(pane, vtextension::PaneKeyName::Escape).has_value());
        CHECK(
            b.eventually([&] { return device->stdinSnapshot().contains("\x1b[200~hello\x1b[201~\r\x1b"); }));
    }
    SECTION("one key types once: a second typing on its account is refused")
    {
        typeInto(*dashboard);
        REQUIRE((*panes)->send(pane, "hello").has_value());
        CHECK((*panes)->send(pane, "again") == refused);
        CHECK((*panes)->press(pane, vtextension::PaneKeyName::Digit1) == refused);
        CHECK(b.eventually([&] { return device->stdinSnapshot().contains("\x1b[200~hello\x1b[201~\r"); }));
        b.settle();
        CHECK_FALSE(device->stdinSnapshot().contains("again"));
    }
    SECTION("a refused text, or a write into a pane not its own, leaves the key for the next typing")
    {
        typeInto(*dashboard);
        CHECK((*panes)->send(pane, "a\x1b[201~b")
              == std::expected<void, vtextension::PaneError> { std::unexpect,
                                                               vtextension::PaneError::TextRefused });
        auto const stranger = (*panes)->send("0190a8f2-1c2d-7e3f-8a4b-000000000000", "hello");
        REQUIRE_FALSE(stranger.has_value());
        CHECK(stranger.error() != vtextension::PaneError::NoUserInput);
        REQUIRE((*panes)->send(pane, "hello").has_value());
        CHECK((*panes)->send(pane, "again") == refused);
        CHECK(b.eventually([&] { return device->stdinSnapshot().contains("\x1b[200~hello\x1b[201~\r"); }));
    }
    SECTION("past the grace, nothing is typed")
    {
        typeInto(*dashboard);
        b.clock.advance(ServedInputGrace + std::chrono::milliseconds { 1 });
        CHECK((*panes)->send(pane, "hello") == refused);
        CHECK((*panes)->press(pane, vtextension::PaneKeyName::Digit1) == refused);
        b.settle();
        CHECK_FALSE(device->stdinSnapshot().contains("hello"));
    }
    SECTION("a key into another extension's tab counts for that one only")
    {
        typeInto(*othersTab);
        CHECK((*panes)->send(pane, "hello") == refused);
        CHECK((*panes)->press(pane, vtextension::PaneKeyName::Digit1) == refused);
        b.settle();
        CHECK_FALSE(device->stdinSnapshot().contains("hello"));
    }
    b.detach(window);
}

// {{{ pane-reveal

TEST_CASE("pane-reveal in the origin's workspace activates", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first);
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    REQUIRE(b.activeTabIn(b.first) == b.shellTab);

    REQUIRE(b.panes().reveal(Example, pane, origin).has_value());

    REQUIRE(b.eventually([&] { return window.reveals == std::vector { *session }; }));
    CHECK(b.activeTabIn(b.first) == b.tabOf(*session));
    CHECK(window.switches.empty());
    b.detach(window);
}

TEST_CASE("pane-reveal tells the origin's window, not the one focused last", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto origins = FakeWindow { 1 };
    auto focused = FakeWindow { 2 };
    auto const origin = b.attach(origins, b.first);
    std::ignore = b.attach(focused, b.first); // focused last
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());

    REQUIRE(b.panes().reveal(Example, pane, origin).has_value());

    REQUIRE(b.eventually([&] { return origins.reveals == std::vector { *session }; }));
    b.settle();
    CHECK(focused.reveals.empty());
    CHECK(focused.switches.empty());
    b.detach(focused);
    b.detach(origins);
}

TEST_CASE("pane-reveal with no origin, just after a key typed into its dashboard, goes to that window",
          "[vthost][panes]")
{
    auto b = PanesBench {};
    auto typing = FakeWindow { 1 };
    auto focused = FakeWindow { 2 };
    std::ignore = b.attach(typing, b.first);
    auto const origin = b.attach(focused, b.first); // focused last
    auto const dashboard = b.tabs->open(Example, "Agents", "", "agents", origin);
    REQUIRE(dashboard.has_value());
    REQUIRE(b.eventually([&] { return b.sessionOf(*dashboard).has_value(); }));
    // The dashboard's open stood on the user's action just now: it was shown in the focused window.
    focused.reveals.clear();
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    auto const gone = std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone };

    // A guest restarted since: its dashboard knows no origin, but the Enter that asked was typed in it.
    b.host.writeInputFrom(*b.sessionOf(*dashboard), "\r", typing.connectionId(), proto::InputKind::Keyboard);
    REQUIRE(b.panes().reveal(Example, pane, Origin { 0 }).has_value());

    REQUIRE(b.eventually([&] { return typing.reveals == std::vector { *session }; }));
    CHECK(focused.reveals.empty());

    // Past the grace, no key stands behind it any more.
    b.clock.advance(std::chrono::seconds { 3 });
    CHECK(b.panes().reveal(Example, pane, Origin { 0 }) == gone);

    // A key typed into the example extension's dashboard asks nothing of another extension.
    auto const others = b.openNow(b.spawn(Other));
    b.host.writeInputFrom(*b.sessionOf(*dashboard), "\r", typing.connectionId(), proto::InputKind::Keyboard);
    CHECK(b.panes().reveal(Other, others, Origin { 0 }) == gone);
    // Nor does what a window sends by itself, such as a focus report.
    b.clock.advance(std::chrono::seconds { 3 });
    b.host.writeInputFrom(*b.sessionOf(*dashboard), "\x1b[I", typing.connectionId(), proto::InputKind::Other);
    CHECK(b.panes().reveal(Example, pane, Origin { 0 }) == gone);

    b.settle();
    CHECK(typing.reveals.size() == 1);
    CHECK(focused.reveals.empty());
    b.detach(focused);
    b.detach(typing);
}

TEST_CASE("pane-reveal with no origin, just after a click into its dashboard, goes to that window",
          "[vthost][panes]")
{
    auto b = PanesBench {};
    auto clicking = FakeWindow { 1 };
    auto focused = FakeWindow { 2 };
    std::ignore = b.attach(clicking, b.first);
    auto const origin = b.attach(focused, b.first); // focused last
    auto const dashboard = b.tabs->open(Example, "Agents", "", "agents", origin);
    REQUIRE(dashboard.has_value());
    REQUIRE(b.eventually([&] { return b.sessionOf(*dashboard).has_value(); }));
    // The dashboard's open stood on the user's action just now: it was shown in the focused window.
    focused.reveals.clear();
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    auto const tab = *b.sessionOf(*dashboard);
    auto const gone = std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone };

    // What the window sends as the pointer merely moves, scrolls or the tab gains focus asks for nothing.
    b.host.writeInputFrom(tab, "\x1b[<35;4;2M", clicking.connectionId(), proto::InputKind::Other);
    b.host.writeInputFrom(tab, "\x1b[<64;4;2M", clicking.connectionId(), proto::InputKind::Other);
    b.host.writeInputFrom(tab, "\x1b[I", clicking.connectionId(), proto::InputKind::Other);
    CHECK(b.panes().reveal(Example, pane, Origin { 0 }) == gone);

    // A button the user pressed on the agent's row does.
    b.host.writeInputFrom(tab, "\x1b[<0;4;2M", clicking.connectionId(), proto::InputKind::ButtonPress);
    REQUIRE(b.panes().reveal(Example, pane, Origin { 0 }).has_value());
    REQUIRE(b.eventually([&] { return clicking.reveals == std::vector { *session }; }));

    // For as long as a key would.
    b.clock.advance(std::chrono::seconds { 3 });
    CHECK(b.panes().reveal(Example, pane, Origin { 0 }) == gone);

    b.settle();
    CHECK(clicking.reveals.size() == 1);
    CHECK(focused.reveals.empty());
    b.detach(focused);
    b.detach(clicking);
}

TEST_CASE("pane-reveal with no origin raises no window", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    std::ignore = b.attach(window, b.first);
    auto const pane = b.openNow(b.spawn());

    // No user action behind it: refused, though a window is focused.
    CHECK(b.panes().reveal(Example, pane, Origin { 0 })
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone });

    b.settle();
    CHECK(window.reveals.empty());
    CHECK(window.switches.empty());
    CHECK(b.activeTabIn(b.first) == b.shellTab);
    b.detach(window);
}

TEST_CASE("pane-reveal into another workspace asks, and refused changes nothing", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn()); // in the first workspace: no window looks anywhere yet
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    auto* const second = b.host.createWorkspace();
    REQUIRE(second != nullptr);
    auto const secondId = second->id();
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, secondId);

    REQUIRE(b.panes().reveal(Example, pane, origin).has_value());

    REQUIRE(b.eventually([&] { return window.switches.size() == 1; }));
    auto const request = window.switches.front();
    // The workspace being left is the window's own; the target names the pane's workspace.
    CHECK(request.workspace == secondId.value);
    CHECK(request.target.workspace == vtcontrol::toString(*b.host.objects().uuidOf(b.first)));
    CHECK(b.activeTabIn(b.first) == b.shellTab);

    auto const answer = [&](proto::SwitchOutcome outcome) {
        b.host.completeSwitch(window.connectionId(),
                              proto::SwitchReply { .request = request.request, .outcome = outcome });
        b.settle();
    };
    SECTION("refused: nothing is activated, and the window is not told")
    {
        answer(proto::SwitchOutcome::Refused);
        CHECK(b.activeTabIn(b.first) == b.shellTab);
        CHECK(window.reveals.empty());
    }
    SECTION("switched: activated, and the window is told")
    {
        answer(proto::SwitchOutcome::Switched);
        CHECK(b.activeTabIn(b.first) == b.tabOf(*session));
        CHECK(window.reveals == std::vector { *session });
    }
    b.detach(window);
}

TEST_CASE("pane-reveal with an origin no action of its user is behind raises no window", "[vthost][panes]")
{
    struct Row
    {
        std::string_view name;
        std::string_view opener; ///< The extension that opens and reveals the pane.
        OriginFate fate = OriginFate::Detached;
    };
    // Detached: the window the user acted in went, and the one focused last is not where they asked for it.
    // Handed on: the origin was the example extension's, never this one's, for a window that shows another
    // workspace -- neither that window nor the one focused last is raised.
    auto const row = GENERATE(Row { .name = "detached", .opener = Example, .fate = OriginFate::Detached },
                              Row { .name = "handed on", .opener = Other, .fate = OriginFate::HandedOn });
    INFO(row.name);
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn(row.opener)); // in the first workspace
    REQUIRE(b.sessionOf(pane).has_value());
    auto* const second = b.host.createWorkspace();
    REQUIRE(second != nullptr);
    auto acted = FakeWindow { 1 };
    auto focused = FakeWindow { 2 };
    auto const isDetached = row.fate == OriginFate::Detached;
    auto const origin = b.attach(acted, isDetached ? b.first : second->id());
    std::ignore = b.attach(focused, isDetached ? second->id() : b.first); // focused last
    if (isDetached)
        b.detach(acted);

    CHECK(b.panes().reveal(row.opener, pane, origin)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone });

    b.settle();
    CHECK(focused.switches.empty());
    CHECK(focused.reveals.empty());
    CHECK(acted.switches.empty());
    CHECK(acted.reveals.empty());
    CHECK(b.activeTabIn(b.first) == b.shellTab);
    b.detach(focused);
    if (!isDetached)
        b.detach(acted);
}

TEST_CASE("pane-reveal with no window attached activates nothing", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    REQUIRE(b.activeTabIn(b.first) == b.shellTab);
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first);
    b.detach(window);

    CHECK(b.panes().reveal(Example, pane, origin)
          == std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone });

    b.settle();
    CHECK(b.activeTabIn(b.first) == b.shellTab);
}

TEST_CASE("pane-reveal stands on the user's action for its grace, and once", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first); // the user invokes an action: "Agents: Refresh now"
    auto const pane = b.openNow(b.spawn());
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    auto const gone = std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone };

    SECTION("within the grace, the first reveal raises the window; a second one does not")
    {
        b.clock.advance(vthost::ServedInputGrace);
        REQUIRE(b.panes().reveal(Example, pane, origin).has_value());
        REQUIRE(b.eventually([&] { return window.reveals == std::vector { *session }; }));
        CHECK(b.panes().reveal(Example, pane, origin) == gone);
        b.settle();
        CHECK(window.reveals.size() == 1);
    }
    SECTION("hours later, while the user types elsewhere, nothing is raised or activated")
    {
        b.clock.advance(std::chrono::hours { 3 });
        CHECK(b.panes().reveal(Example, pane, origin) == gone);
        b.settle();
        CHECK(window.reveals.empty());
        CHECK(window.switches.empty());
        CHECK(b.activeTabIn(b.first) == b.shellTab);
    }
    SECTION("just past the grace, nothing either")
    {
        b.clock.advance(vthost::ServedInputGrace + std::chrono::milliseconds { 1 });
        CHECK(b.panes().reveal(Example, pane, origin) == gone);
        b.settle();
        CHECK(window.reveals.empty());
    }
    b.detach(window);
}

TEST_CASE("pane-reveal of a pending pane reveals it once created", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first);
    auto const opened = b.panes().open(b.spawn());
    REQUIRE(opened.has_value());

    REQUIRE(b.panes().reveal(Example, *opened, origin).has_value());

    REQUIRE(b.eventually([&] { return window.reveals.size() == 1; }));
    CHECK(window.reveals.front() == b.sessionOf(*opened));
    b.detach(window);
}

TEST_CASE("pane-reveal of a pane it does not own is refused", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto window = FakeWindow { 1 };
    auto const origin = b.attach(window, b.first);
    auto const pane = b.openNow(b.spawn());
    auto const notOwned = std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::NotOwned };

    CHECK(b.panes().reveal(Other, pane, origin) == notOwned);
    auto const shellPane = b.host.objects().uuidOf(b.shell);
    REQUIRE(shellPane.has_value());
    CHECK(b.panes().reveal(Example, vtcontrol::toString(*shellPane), origin) == notOwned);
    CHECK(b.panes().reveal(Example, "not-a-uuid", origin) == notOwned);
    b.settle();
    CHECK(window.reveals.empty());
    CHECK(window.switches.empty());
    CHECK(b.activeTabIn(b.first) == b.shellTab);
    b.detach(window);
}

TEST_CASE("pane-reveal of a closed pane answers gone", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const gone = std::expected<void, OwnedPaneError> { std::unexpect, OwnedPaneError::Gone };

    // Closed while open: listed until its session ended, and gone to a reveal meanwhile.
    auto const pane = b.openNow(b.spawn());
    REQUIRE(b.panes().close(Example, pane).has_value());
    CHECK(b.panes().reveal(Example, pane, Origin { 0 }) == gone);

    // Closed while pending: never created.
    auto const pending = b.panes().open(b.spawn(Example, "run-2"));
    REQUIRE(pending.has_value());
    REQUIRE(b.panes().close(Example, *pending).has_value());
    CHECK(b.panes().reveal(Example, *pending, Origin { 0 }) == gone);

    REQUIRE(b.eventually([&] { return b.panes().list(Example)->empty(); }));
    CHECK(b.activeTabIn(b.first) == b.shellTab);
}

// }}}

TEST_CASE("the pane's status follows its named records", "[vthost][panes]")
{
    using vtbackend::ProgramState;
    using vtbackend::ProgramStatusOrigin;
    auto const record = [](std::string id,
                           ProgramState state,
                           ProgramStatusOrigin origin,
                           std::chrono::seconds since,
                           std::string message = {}) {
        auto made = vtbackend::ProgramStatusRecord {};
        made.id = std::move(id);
        made.state = state;
        made.origin = origin;
        made.message = std::move(message);
        made.since = std::chrono::system_clock::time_point { since };
        return made;
    };
    struct Row
    {
        std::string_view what;
        std::vector<vtbackend::ProgramStatusRecord> records;
        std::optional<PaneStatus> status;
    };
    auto const row = GENERATE_COPY(
        Row { .what = "the hooks' blocked over the root's working",
              .records = { record("", ProgramState::Working, ProgramStatusOrigin::Program, 20s),
                           record(
                               "claude-code", ProgramState::Blocked, ProgramStatusOrigin::Integration, 10s) },
              .status = PaneStatus { .state = ProgramState::Blocked, .message = {} } },
        Row { .what = "the root's done alone",
              .records = { record("", ProgramState::Done, ProgramStatusOrigin::Program, 10s) },
              .status = PaneStatus { .state = ProgramState::Done, .message = {} } },
        Row { .what = "a stale hooks record beats a fresh root record",
              .records = { record("claude-code", ProgramState::Idle, ProgramStatusOrigin::Integration, 1s),
                           record("", ProgramState::Working, ProgramStatusOrigin::Program, 900s) },
              .status = PaneStatus { .state = ProgramState::Idle, .message = {} } },
        Row { .what = "the message is the chosen record's",
              .records = { record("", ProgramState::Working, ProgramStatusOrigin::Program, 20s, "root"),
                           record("claude-code",
                                  ProgramState::Idle,
                                  ProgramStatusOrigin::Integration,
                                  10s,
                                  "Waiting for Build pace") },
              .status = PaneStatus { .state = ProgramState::Idle, .message = "Waiting for Build pace" } },
        Row { .what = "an unrelated record only",
              .records = { record("build/test", ProgramState::Error, ProgramStatusOrigin::Program, 10s) },
              .status = std::nullopt });
    INFO(row.what);
    CHECK(paneStatusOf(row.records) == row.status);
}

TEST_CASE("each status change of a pane raises Panes once", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const pane = b.openNow(b.spawn());
    REQUIRE(b.devices.size() == 2);
    auto* const device = b.devices.back();
    REQUIRE(b.eventually([&] { return b.paneHints() >= 1; })); // its creation's
    b.journal->clear();

    device->feed("\033]7501;state=working\033\\");
    REQUIRE(b.eventually([&] {
        return b.infoOf(Example, pane)->status
               == PaneStatus { .state = vtbackend::ProgramState::Working, .message = {} };
    }));
    REQUIRE(b.eventually([&] { return b.paneHints() == 1; }));
    b.settle();
    CHECK(b.paneHints() == 1);

    // The hooks' record wins over the root's, whatever came later.
    device->feed("\033]7501;state=blocked:id=claude-code\033\\\033]7501;state=done\033\\");
    REQUIRE(b.eventually([&] {
        return b.infoOf(Example, pane)->status
               == PaneStatus { .state = vtbackend::ProgramState::Blocked, .message = {} };
    }));
    REQUIRE(b.eventually([&] { return b.paneHints() == 2; }));
    b.settle();
    CHECK(b.paneHints() == 2);

    // A record no row names changes nothing: once the terminal holds it, the pane's status is as it was.
    device->feed("\033]7501;state=error:id=lint\033\\");
    auto const session = b.sessionOf(pane);
    REQUIRE(session.has_value());
    REQUIRE(b.eventually([&] {
        auto const& terminal = std::as_const(*b.host.terminal(*session));
        auto const guard = std::lock_guard { terminal };
        return std::ranges::contains(
            terminal.programStatus().records(), "lint", &vtbackend::ProgramStatusRecord::id);
    }));
    b.settle();
    CHECK(b.infoOf(Example, pane)->status
          == PaneStatus { .state = vtbackend::ProgramState::Blocked, .message = {} });
    CHECK(b.paneHints() == 2);

    // A new reason line alone is a change: the extension shows what its agent waits for.
    device->feed("\033]7501;state=idle:id=claude-code:msg=V2FpdGluZyBmb3IgYnVpbGQ=\033\\");
    REQUIRE(b.eventually([&] {
        return b.infoOf(Example, pane)->status
               == PaneStatus { .state = vtbackend::ProgramState::Idle, .message = "Waiting for build" };
    }));
    REQUIRE(b.eventually([&] { return b.paneHints() == 3; }));
    device->feed("\033]7501;state=idle:id=claude-code:msg=V2FpdGluZyBmb3IgdGVzdHM=\033\\");
    REQUIRE(b.eventually([&] {
        return b.infoOf(Example, pane)->status
               == PaneStatus { .state = vtbackend::ProgramState::Idle, .message = "Waiting for tests" };
    }));
    REQUIRE(b.eventually([&] { return b.paneHints() == 4; }));

    // Why it is blocked travels with it: a permission is a menu the extension may answer with a key.
    device->feed("\033]7501;state=blocked:kind=permission:id=claude-code\033\\");
    REQUIRE(b.eventually([&] {
        return b.infoOf(Example, pane)->status
               == PaneStatus { .state = vtbackend::ProgramState::Blocked,
                               .kind = vtbackend::BlockedKind::Permission,
                               .message = {} };
    }));
}

TEST_CASE("pane-open is refused while an upgrade runs", "[vthost][panes]")
{
    auto b = PanesBench {};
    b.host.closeServedSessions();
    CHECK(b.panes().open(b.spawn())
          == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::Upgrading });
    b.host.admitServedSessions();
    CHECK(b.panes().open(b.spawn()).has_value());
}

TEST_CASE("pane-open accepted before an upgrade's quiesce creates nothing during it", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const opened = b.panes().open(b.spawn());
    REQUIRE(opened.has_value());
    // The upgrade closes the sessions before the loop ran the creation.
    b.host.closeServedSessions();
    REQUIRE(b.eventually([&] { return !b.stateOf(Example, *opened).has_value(); }));
    CHECK_FALSE(b.sessionOf(*opened).has_value());
    CHECK(b.host.model().workspace(b.first)->tabCount() == 1);
    REQUIRE(b.eventually([&] { return b.paneHints() == 1; }));
    b.host.admitServedSessions();
}

TEST_CASE("pane-open is refused before any pane exists where no held directory can be entered",
          "[vthost][panes]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-panes" };
    auto const worktree = scratch.path() / "worktree";
    std::filesystem::create_directory(worktree);
    auto opened = vtpty::nativeDirectoryOpener().open(worktree.string());
    REQUIRE(opened.has_value());
    auto const held = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));

    auto const store = std::make_shared<InMemoryOwnedPaneStore>();
    auto refusal = OwnedPaneError {};
    auto sandbox = BenchSandbox {};
    SECTION("the program runs through flatpak-spawn, or on Windows")
    {
        sandbox.rule = [](SandboxEscape) {
            return vtpty::HeldDirectorySpawn::Unsupported;
        };
        refusal = OwnedPaneError::NotSupported;
    }
    SECTION("the worktree was removed and made again since it was opened")
    {
        std::filesystem::remove(worktree);
        std::filesystem::create_directory(worktree);
        refusal = OwnedPaneError::DirectoryGone;
    }
    auto b = PanesBench { store, sandbox };
    auto spawn = b.spawn();
    spawn.directory = held;
    spawn.cwd = held->resolvedPath();

    auto const answer = b.panes().open(std::move(spawn));
    CHECK(answer == std::expected<std::string, OwnedPaneError> { std::unexpect, refusal });
    b.settle();
    CHECK(b.panes().list(Example)->empty());
    CHECK(b.host.model().workspace(b.first)->tabCount() == 1);
    CHECK(b.spawns.size() == 1); // the shell's
    b.host.flushOwnedPanes();
    CHECK(std::ranges::all_of(store->loadAll(), [](auto const& file) { return file.second.empty(); }));
}

TEST_CASE("pane-open decides held directories by the policy the agent spawns under", "[vthost][panes]")
{
    struct Row
    {
        BenchSandbox sandbox;
        bool opens;
    };
    // The default profile's policy wins over the host's where profiles spawn, as the spawn itself takes it.
    auto const row =
        GENERATE(Row { .sandbox = BenchSandbox { .ptySandbox = SandboxEscape::Contained }, .opens = true },
                 Row { .sandbox = BenchSandbox { .ptySandbox = SandboxEscape::Escapes }, .opens = false },
                 Row { .sandbox = BenchSandbox { .ptySandbox = SandboxEscape::Escapes,
                                                 .profileSandbox = SandboxEscape::Contained },
                       .opens = true },
                 Row { .sandbox = BenchSandbox { .ptySandbox = SandboxEscape::Contained,
                                                 .profileSandbox = SandboxEscape::Escapes },
                       .opens = false });
    auto sandbox = row.sandbox;
    sandbox.rule = flatpakRule();
    auto b = PanesBench { std::make_shared<InMemoryOwnedPaneStore>(), sandbox };
    auto const opened = b.panes().open(b.spawn());
    if (row.opens)
    {
        REQUIRE(opened.has_value());
        REQUIRE(b.eventually([&] { return b.stateOf(Example, *opened) == OwnedPaneState::Open; }));
    }
    else
        CHECK(opened
              == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::NotSupported });
}

TEST_CASE("pane-open follows a profile reload's policy", "[vthost][panes]")
{
    auto sandbox =
        BenchSandbox { .ptySandbox = SandboxEscape::Contained, .profileSandbox = SandboxEscape::Contained };
    sandbox.rule = flatpakRule();
    auto b = PanesBench { std::make_shared<InMemoryOwnedPaneStore>(), sandbox };
    REQUIRE(b.panes().open(b.spawn()).has_value());

    b.sandbox.profileSandbox = SandboxEscape::Escapes;
    b.host.replaceProfiles(b.profiles());
    CHECK(b.panes().open(b.spawn(Example, "run-2"))
          == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::NotSupported });
}

TEST_CASE("the registry is written off the loop", "[vthost][panes]")
{
    auto const store = std::make_shared<BlockingStore>();
    auto b = PanesBench { store };

    // The loop creates the panes while the disk does not answer.
    auto const first = b.openNow(b.spawn(Example, "run-1"));
    REQUIRE(b.eventually([&] { return store->entered(); }));
    auto const second = b.openNow(b.spawn(Example, "run-2"));
    CHECK(b.stateOf(Example, second) == OwnedPaneState::Open);
    CHECK(store->savedOf(Example).empty());

    // Once it answers, the newest records are what it holds.
    store->release();
    b.host.flushOwnedPanes();
    CHECK(store->savedOf(Example)
          == std::vector { OwnedPaneRecord { .pane = *vtcontrol::parseUuid(first), .tag = "run-1" },
                           OwnedPaneRecord { .pane = *vtcontrol::parseUuid(second), .tag = "run-2" } });
}

TEST_CASE("a registry file past the bound is cut at it as it loads", "[vthost][panes]")
{
    auto records = std::vector<OwnedPaneRecord> {};
    // Panes no host names, unlike the sequential ids the host's objects take.
    for (auto const index: std::views::iota(std::size_t { 0 }, MaxOwnedPanesPerExtension + 3))
        records.push_back(
            OwnedPaneRecord { .pane = vtcontrol::Uuid { std::array<uint8_t, 16> {
                                  0xAB, 0xCD, static_cast<uint8_t>(index), 0, 0, 0, 0x40, 0, 0x80 } },
                              .tag = std::format("run-{}", index) });
    auto const store = std::make_shared<InMemoryOwnedPaneStore>(
        std::map<std::string, std::vector<OwnedPaneRecord>, std::less<>> {
            { std::string(Example), records } });

    // Before the loop turns, the reconciliation has not run: what is owned is what was loaded.
    auto loop = core::net::PlatformLoop {};
    auto host = std::make_unique<SessionHost>(
        loop,
        [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&)
            -> std::unique_ptr<vtpty::Pty> { return std::make_unique<vtpty::ChannelPty>(size); },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        SessionHostConfig { .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>(),
                            .ownedPaneStore = store });
    auto const drain = LoopDrain { loop }; // after the host: destroyed first, as LoopDrain asks
    CHECK(host->ownedPanes().ownsPane(records[MaxOwnedPanesPerExtension - 1].pane));
    CHECK_FALSE(host->ownedPanes().ownsPane(records[MaxOwnedPanesPerExtension].pane));
}

TEST_CASE("a pane-open posted before the host stops creates nothing as it stops", "[vthost][panes]")
{
    auto loop = core::net::PlatformLoop {};
    auto const agents = std::make_shared<std::vector<std::string>>(); // every agent spawned
    auto const journal = std::make_shared<std::vector<std::string>>();
    auto host = std::make_unique<SessionHost>(
        loop,
        [agents](vtbackend::PageSize size,
                 std::optional<vtpty::Process::ExecInfo> const& exec) -> std::unique_ptr<vtpty::Pty> {
            if (exec && exec->program == "claude")
                agents->push_back(exec->program);
            return std::make_unique<vtpty::ChannelPty>(size);
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        SessionHostConfig {
            .daemonWorld =
                [journal](DaemonWorldEvents events, OwnerPost post, DaemonWorldWiring /*wiring*/) {
                    return std::make_shared<vthost::testing::FakeDaemonWorldHosting>(
                        journal, std::move(post), std::move(events));
                },
            .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>(),
            .ownedPaneStore = std::make_shared<InMemoryOwnedPaneStore>() });
    auto const drain = LoopDrain { loop }; // after the host: destroyed first, as LoopDrain asks
    REQUIRE(host->createTab() != nullptr);
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    while (!host->ownedPanes().list(Example).has_value() && std::chrono::steady_clock::now() < deadline)
        std::ignore = loop.runOnce(10ms);
    REQUIRE(host->ownedPanes().list(Example).has_value());

    auto const directory = std::make_shared<vtpty::DirectoryHandle const>(
        vtpty::DirectoryHandle::unbacked(std::filesystem::temp_directory_path().string()));
    // Accepted, its creation posted to the loop -- which turns next in the host's own teardown.
    REQUIRE(host->ownedPanes()
                .open(OwnedPaneSpawn { .extension = std::string(Example),
                                       .argv = { "claude" },
                                       .directory = directory,
                                       .cwd = directory->resolvedPath(),
                                       .title = "run-1",
                                       .tag = "run-1" })
                .has_value());
    host.reset();
    CHECK(agents->empty());
}

TEST_CASE("pane-open is refused past the most panes an extension may have", "[vthost][panes]")
{
    auto b = PanesBench {};
    for (auto const index: std::views::iota(std::size_t { 0 }, MaxOwnedPanesPerExtension))
        REQUIRE(b.panes().open(b.spawn(Example, std::format("run-{}", index))).has_value());
    CHECK(b.panes().open(b.spawn())
          == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::TooMany });
    // Another extension's count is its own.
    CHECK(b.panes().open(b.spawn(Other)).has_value());
}

TEST_CASE("pane-open of a program that is not there is refused by name, and opens nothing", "[vthost][panes]")
{
    auto b = PanesBench {};
    CHECK(b.panes().open(b.spawn(Example, "run-1", std::nullopt, "not-installed"))
          == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::ProgramMissing });
    auto const listed = b.panes().list(Example);
    REQUIRE(listed.has_value());
    CHECK(listed->empty());
    b.settle();
    CHECK(b.host.model().workspace(b.first)->tabCount() == 1);
}

TEST_CASE("the registry file is written whole and durably", "[vthost][panes]")
{
    using vthost::testing::DurableOp;
    auto files = vthost::testing::RecordingDurableFiles {};
    auto const file = std::filesystem::path { "/state/extensions/default/example/owned-panes" };
    auto b = PanesBench { std::make_shared<FileOwnedPaneStore>(
        files,
        std::map<std::string, std::filesystem::path, std::less<>> { { std::string(Example), file } }) };
    b.host.flushOwnedPanes();
    files.calls.clear();

    auto const pane = b.openNow(b.spawn());
    b.host.flushOwnedPanes();
    auto temporary = file;
    temporary += ".tmp";
    auto const content = std::format("{} run-1\n", pane);
    CHECK(files.calls
          == std::vector<vthost::testing::RecordedDurableCall> {
              { .op = DurableOp::CreateExclusive, .path = temporary, .content = {} },
              { .op = DurableOp::SyncFile, .path = temporary, .content = content },
              { .op = DurableOp::Replace, .path = temporary, .content = content },
              { .op = DurableOp::SyncDirectory, .path = file.parent_path(), .content = {} },
          });
    CHECK(files.readFile(file) == content);
    CHECK(parseOwnedPanes(content)
          == std::vector { OwnedPaneRecord { .pane = *vtcontrol::parseUuid(pane), .tag = "run-1" } });

    // Its session ended: the file holds none.
    REQUIRE(b.panes().close(Example, pane).has_value());
    REQUIRE(b.eventually([&] { return !b.stateOf(Example, pane).has_value(); }));
    b.host.flushOwnedPanes();
    CHECK(files.readFile(file) == std::string {});
}

TEST_CASE("a tag that would read back as another record is never written", "[vthost][panes]")
{
    auto const own = *vtcontrol::parseUuid("00000000-0000-7000-8000-000000000001");
    // The first names another pane -- a user's shell -- on a line of its own.
    auto const tag = GENERATE(std::string { "run\n00000000-0000-7000-8000-000000000002 run" },
                              std::string { "run\r" },
                              std::string { "run\x7f" },
                              std::string {});
    auto const records = std::vector { OwnedPaneRecord { .pane = own, .tag = "run-1" },
                                       OwnedPaneRecord { .pane = own, .tag = tag } };
    auto const capture = core::log::ScopedCapture {};

    // Read back, the file names only the pane the extension opened, under the tag it gave; the one left out
    // is said so.
    CHECK(parseOwnedPanes(formatOwnedPanes(records))
          == std::vector { OwnedPaneRecord { .pane = own, .tag = "run-1" } });
    CHECK(capture.contains("is not recorded: its tag is empty or holds a control character"));
    CHECK_FALSE(isRecordableTag(tag));
}

TEST_CASE("pane-open refuses a tag the registry could not record", "[vthost][panes]")
{
    auto b = PanesBench {};
    auto const tag = GENERATE(std::string_view { "run\n00000000-0000-7000-8000-000000000002 run" },
                              std::string_view { "run\t1" },
                              std::string_view {});

    CHECK(b.panes().open(b.spawn(Example, tag))
          == std::expected<std::string, OwnedPaneError> { std::unexpect, OwnedPaneError::BadTag });
    auto const listed = b.panes().list(Example);
    REQUIRE(listed.has_value());
    CHECK(listed->empty()); // refused before any pane exists
}

TEST_CASE("pane-open from the lane races the loop's session end", "[vthost][panes][threading]")
{
    auto b = PanesBench {};
    constexpr auto Rounds = 40;
    auto opened = std::vector<std::string> {};
    auto openedMutex = std::mutex {};
    auto done = std::atomic<bool> { false };
    auto lane = std::thread { [&] {
        for (auto const index: std::views::iota(0, Rounds))
        {
            auto const tag = std::format("run-{}", index);
            if (auto const pane = b.panes().open(b.spawn(Example, tag)); pane)
            {
                auto const lock = std::lock_guard { openedMutex };
                opened.push_back(*pane);
            }
            std::ignore = b.panes().list(Example);
            auto pane = std::optional<std::string> {};
            {
                auto const lock = std::lock_guard { openedMutex };
                // Every position in turn, not only the oldest: the newest is the one most likely pending.
                if (!opened.empty() && index % 2 == 0)
                    pane = opened[static_cast<std::size_t>(index / 2) % opened.size()];
            }
            if (pane)
                std::ignore = b.panes().close(Example, *pane);
        }
        done = true;
    } };
    // The loop creates what the lane opens and ends what it closes, meanwhile.
    while (!done)
        std::ignore = b.loop.runOnce(1ms);
    lane.join();
    // Once settled, every pane listed is hosted, and every agent hosted is listed.
    auto const listedOnly = [&] {
        auto const listed = b.panes().list(Example);
        REQUIRE(listed.has_value());
        return std::ranges::count_if(*listed, [&](OwnedPaneInfo const& info) {
            return info.state != OwnedPaneState::Open || !b.sessionOf(info.pane).has_value();
        });
    };
    auto const hostedOnly = [&] {
        auto const listed = b.panes().list(Example);
        REQUIRE(listed.has_value());
        return std::ranges::count_if(b.host.sessionIds(), [&](SessionId session) {
            auto const uuid = b.host.objects().uuidOf(session);
            return session != b.shell
                   && (!uuid
                       || !std::ranges::contains(*listed, vtcontrol::toString(*uuid), &OwnedPaneInfo::pane));
        });
    };
    REQUIRE(b.eventually([&] { return listedOnly() == 0 && hostedOnly() == 0; }));
    CHECK(listedOnly() == 0);
    CHECK(hostedOnly() == 0);
}
