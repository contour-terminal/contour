// SPDX-License-Identifier: Apache-2.0
//
// What the host does for a daemon-world extension that opens panes, end to end: Contour's probe guest
// (extensions/testing/daemon-probe) on the real daemon world, a window that granted it and opened its tab,
// and the command lines the user types there (`:proc`, `:pane`, `:key`, `:send`) -- a sequence of commands
// in a worktree, the pane that opens beside the tab, its program, directory and environment, its keys, its
// end, and what a live upgrade, a keeper recovery and a guest fault do to it. The pane's program is a fake
// (fakeAgentScript(), bound to `probe-agent`), never an agent: it reports the directory it physically
// started in and the environment it got, and the cases check both.

#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/Process.hpp>

#include <core/Environment.hpp>
#include <core/async/Task.hpp>
#include <core/net/EventLoop.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <vtcontrol/Json.hpp>
#include <vtextension/testing/FixtureProcessRunner.hpp>
#include <vtextension/testing/GuestSlowdown.hpp>
#include <vthost/ExtensionHosting.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/testing/ProbeDashboard.hpp>

using namespace vthost;
using namespace std::chrono_literals;
using vthost::testing::ClientKind;
using vthost::testing::DaemonProbeWorld;
using vthost::testing::LiveHost;
using vthost::testing::ProbeName;
using vtworkspace::SessionId;

namespace
{

/// How long a case waits for what it counts on.
constexpr auto Patience = std::chrono::seconds { 20 } * vtextension::testing::GuestSlowdown;

/// The argument values of the pane template `agent`, which the cases open panes from.
constexpr auto PaneSettings = std::string_view { R"({"permissions":{"defaultMode":"acceptEdits"}})" };
constexpr auto PaneBoard = std::string_view { "keep-STATUS.md-current" };
constexpr auto PanePrompt = std::string_view { "/probe:work" };

/// @return The session argument of the @p index-th pane: a UUID of its own.
[[nodiscard]] std::string sessionOf(std::size_t index)
{
    return std::format("00000000-0000-4000-8000-{:012}", index);
}

/// @return Whether the probe tab's screen @p page says @p text.
[[nodiscard]] bool tabSays(std::string const& page, std::string_view text)
{
    return page.contains(text);
}

/// @return The tags of the runs @p world's probe stored, with what each holds, for a failure's message.
[[nodiscard]] std::string runsOf(DaemonProbeWorld const& world)
{
    auto text = std::string {};
    for (auto const& tag: world.storedRuns())
        text += std::format("run {}: {}\n", tag, world.storedRun(tag));
    return text;
}

/// Turns @p live's loop until @p condition holds, answering every command @p world's probe runs.
/// @return Whether it held within Patience.
[[nodiscard]] bool turnUntil(LiveHost& live, DaemonProbeWorld& world, std::function<bool()> const& condition)
{
    auto const deadline = std::chrono::steady_clock::now() + Patience;
    while (true)
    {
        std::ignore = world.processRunner.answerWaiting();
        if (condition())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::ignore = live.loop.runOnce(10ms);
    }
}

/// @return The session of the pane @p pane names in @p host, if it is there.
[[nodiscard]] std::optional<SessionId> sessionOfPane(SessionHost const& host, std::string_view pane)
{
    auto const uuid = vtcontrol::parseUuid(pane);
    if (!uuid)
        return std::nullopt;
    for (auto const id: host.sessionIds())
        if (host.objects().uuidOf(id) == uuid)
            return id;
    return std::nullopt;
}

/// @return The argv of every command @p world's probe started that is not one of a poll's.
[[nodiscard]] std::vector<std::vector<std::string>> runCommands(DaemonProbeWorld const& world)
{
    auto const isPolled = [](std::vector<std::string> const& argv) {
        return std::ranges::any_of(vtextension::testing::ProbeFixtureAnswers, [&](auto const& answer) {
            return argv.size() >= 3 && argv[0] == answer.program && argv[1] == answer.verb
                   && (answer.verb != "worktree" || argv[2] == "list")
                   && (answer.verb != "pr" || argv[2] == "list");
        });
    };
    return std::ranges::to<std::vector<std::vector<std::string>>>(
        world.processRunner.started() | std::views::filter(std::not_fn(isPolled)));
}

/// @return Whether @p argv begins with @p words.
[[nodiscard]] bool beginsWith(std::vector<std::string> const& argv,
                              std::vector<std::string_view> const& words)
{
    // std::ranges::starts_with, which libstdc++ 14 lacks.
    return std::ranges::mismatch(argv, words).in2 == words.end();
}

/// @return Whether @p commands holds a command beginning with each of @p prefixes, in their order.
[[nodiscard]] bool ranInOrder(std::vector<std::vector<std::string>> const& commands,
                              std::vector<std::vector<std::string_view>> const& prefixes)
{
    auto next = commands.begin();
    for (auto const& prefix: prefixes)
    {
        next = std::ranges::find_if(
            next, commands.end(), [&](auto const& argv) { return beginsWith(argv, prefix); });
        if (next == commands.end())
            return false;
        ++next;
    }
    return true;
}

/// @return A task that awaits @p task, then marks @p done.
core::async::Task<void> tracked(core::async::Task<void> task, bool* done)
{
    co_await std::move(task);
    *done = true;
}

/// A window attached to a daemon that serves the probe, its connection run on the daemon's loop.
class Window
{
  public:
    /// Connects, and attaches.
    /// @param live The daemon.
    /// @param world Its daemon world.
    Window(LiveHost& live, DaemonProbeWorld& world):
        _live { live }, _world { world }, _window { world.connect(live.loop, live.host, ClientKind::Window) }
    {
        _live.loop.spawn(tracked(_window->server->run(), &_serverDone));
        _live.loop.spawn(tracked(_window->client->run(), &_clientDone));
        REQUIRE(until([this] { return _window->client->selectedWorkspace() != 0; }));
    }

    Window(Window const&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window const&) = delete;
    Window& operator=(Window&&) = delete;

    ~Window()
    {
        if (_serverDone && _clientDone)
            return;
        _window->client->detach();
        std::ignore = until([this] { return _serverDone && _clientDone; });
    }

    /// Turns the loop until @p condition holds, answering the probe's commands.
    /// @return Whether it held within Patience.
    [[nodiscard]] bool until(std::function<bool()> const& condition)
    {
        return turnUntil(_live, _world, condition);
    }

    /// @return How many times the window was told to reveal @p session.
    [[nodiscard]] std::size_t revealsOf(SessionId session) const
    {
        return vthost::testing::revealsOf(_window->log, session);
    }

    /// @return Every link the window was asked to open (OpenUrl), in order.
    [[nodiscard]] std::vector<std::string> linksOpened() const
    {
        auto links = std::vector<std::string> {};
        for (auto const& event: _window->log.extensionEvents)
            if (auto const* const open = std::get_if<vthost::proto::OpenUrl>(&event))
                links.push_back(open->url);
        return links;
    }

    /// Detaches, and turns the loop until the connection ended.
    void leave()
    {
        _window->client->detach();
        REQUIRE(until([this] { return _serverDone && _clientDone; }));
    }

    [[nodiscard]] vthost::testing::Connection& connection() noexcept { return *_window; }

  private:
    LiveHost& _live;
    DaemonProbeWorld& _world;
    std::unique_ptr<vthost::testing::Connection> _window;
    bool _serverDone = false;
    bool _clientDone = false;
};

/// A window that granted the probe and opened its tab, and types into it while the daemon runs on -- every
/// command the probe runs answered meanwhile.
class Desk
{
  public:
    /// Connects, grants the probe if asked, and opens its tab.
    /// @param live The daemon.
    /// @param world Its daemon world.
    Desk(LiveHost& live, DaemonProbeWorld& world): _live { live }, _window { live, world }
    {
        auto& connection = _window.connection();
        auto const offered = [&] {
            return vthost::testing::offersRunning(connection.log, ProbeName, "open");
        };
        REQUIRE(until([&] { return offered() || !connection.log.requests.empty(); }));
        if (!offered())
        {
            auto const& request = connection.log.requests.front();
            connection.client->answerDaemonExtension(request.name, request.grantDigest, GrantState::Granted);
            REQUIRE(until(offered));
        }
        workspace = connection.client->selectedWorkspace();
        connection.client->invokeExtensionAction(std::string(ProbeName), "open");
        auto shown = std::string {};
        auto const opened = until([&] {
            auto const session = vthost::testing::servedIn(_live.host, workspace);
            if (session)
                shown = _live.pageText(*session);
            if (session && vthost::testing::showsProbeTab(shown))
                tab = *session;
            return tab.value != 0;
        });
        INFO("tab: " << shown);
        REQUIRE(opened);
    }

    /// @see Window::until()
    [[nodiscard]] bool until(std::function<bool()> const& condition) { return _window.until(condition); }

    /// Types @p keys into the tab.
    void type(std::string_view keys)
    {
        _window.connection().client->sendInput(tab.value, keys, proto::InputKind::Keyboard);
    }

    /// Types @p line after the colon that starts a command line, and Enter.
    void command(std::string_view line) { type(std::format(":{}\r", line)); }

    /// @return The tab's screen, as text.
    [[nodiscard]] std::string page() { return _live.pageText(tab); }

    /// Clicks the left button at the 0-based cell (@p x, @p y), as a window that reports the mouse in SGR
    /// encoding does.
    void click(std::size_t x, std::size_t y)
    {
        _window.connection().client->sendInput(
            tab.value,
            std::format("\033[<0;{};{}M\033[<0;{};{}m", x + 1, y + 1, x + 1, y + 1),
            proto::InputKind::ButtonPress);
    }

    /// @see Window::revealsOf()
    [[nodiscard]] std::size_t revealsOf(SessionId session) const { return _window.revealsOf(session); }

    /// @see Window::linksOpened()
    [[nodiscard]] std::vector<std::string> linksOpened() const { return _window.linksOpened(); }

    /// @see Window::leave()
    void leave() { _window.leave(); }

    SessionId tab {};       ///< The probe tab's session.
    uint64_t workspace = 0; ///< The window's workspace, which holds the tab.

  private:
    LiveHost& _live;
    Window _window;
};

/// A pane the probe opened.
struct OpenedPane
{
    std::string tag;                     ///< Its tag, which is also its run's.
    std::string session;                 ///< The session argument its program was given.
    std::string worktree;                ///< The directory it runs in.
    std::string pane;                    ///< Its id, as the probe stored it.
    SessionId agent {};                  ///< Its session in the daemon.
    vthost::testing::AgentReport report; ///< What its program reported of itself.
};

/// @return The report of the fake agent @p world spawned for @p session, once it wrote it.
[[nodiscard]] std::optional<vthost::testing::AgentReport> reportOf(DaemonProbeWorld const& world,
                                                                   std::string_view session)
{
    auto const spawned = world.spawnedAgents();
    auto const found = std::ranges::find_if(
        spawned, [&](auto const& exec) { return std::ranges::contains(exec.arguments, session); });
    if (found == spawned.end())
        return std::nullopt;
    return world.agentReport(static_cast<std::size_t>(std::distance(spawned.begin(), found)));
}

/// Checks what the program of @p pane found itself started with: in its directory, physically, its repository
/// not chosen by the daemon's environment, the pane's git settings appended to the user's own.
void checkAgentStart(vthost::testing::AgentReport const& report, OpenedPane const& pane)
{
    INFO("agent's environment: " << report.environment.size() << " entries");
    CHECK(report.cwd == pane.worktree);
    CHECK_FALSE(report.has("GIT_DIR"));
    CHECK_FALSE(report.has("GH_REPO"));
    CHECK_FALSE(report.has("GH_HOST"));
    CHECK(report.holds("GIT_SSH_COMMAND=ssh -i /keys/agents"));
    CHECK(report.holds("GIT_CONFIG_COUNT=3"));
    CHECK(report.holds("GIT_CONFIG_KEY_0=user.name"));
    CHECK(report.holds("GIT_CONFIG_VALUE_0=Agent User"));
    CHECK(report.holds("GIT_CONFIG_KEY_1=push.default"));
    CHECK(report.holds("GIT_CONFIG_VALUE_1=upstream"));
    CHECK(report.holds("GIT_CONFIG_KEY_2=push.autoSetupRemote"));
    CHECK(report.holds("GIT_CONFIG_VALUE_2=true"));
}

/// @return The tag of the pane @p pane, as @p host's probe lists it; empty if it is not listed.
[[nodiscard]] std::string tagOf(SessionHost& host, std::string_view pane)
{
    auto const listed = host.ownedPanes().list(ProbeName);
    if (!listed)
        return {};
    auto const found = std::ranges::find(*listed, pane, &OwnedPaneInfo::pane);
    return found != listed->end() ? found->tag : std::string {};
}

/// @return The value @p exec's environment gives @p name, if it gives one.
[[nodiscard]] std::optional<std::string> envOf(vtpty::Process::ExecInfo const& exec, std::string const& name)
{
    auto const found = exec.env.find(name);
    return found != exec.env.end() ? std::optional { found->second } : std::nullopt;
}

/// @return The probe's summary, as @p world's latest daemon world has it; empty if there is none.
[[nodiscard]] std::string summaryOf(DaemonProbeWorld const& world)
{
    auto const hosting = world.world();
    if (!hosting)
        return {};
    auto const status = hosting->status(ProbeName);
    return status ? status->summary : std::string {};
}

/// Makes the directory @p world's pane @p tag runs in, where `git worktree add` would.
/// @return Its path.
[[nodiscard]] std::string makeWorktree(DaemonProbeWorld const& world, std::string_view tag)
{
    auto const path = std::format("{}/contour/{}", world.worktreeRoot(), tag);
    std::filesystem::create_directories(path);
    return path;
}

/// A daemon serving the probe, and the shells the user works in beside it.
struct ProbeDaemon
{
    DaemonProbeWorld world { CONTOUR_DAEMON_PROBE_WASM, CONTOUR_DAEMON_PROBE_TESTDATA };
    std::unique_ptr<LiveHost> live = std::make_unique<LiveHost>(world.ptys(), world.hostConfig());
    std::vector<SessionId> shells = vthost::testing::spawnShells(*live);
};

/// Types the command line that opens the pane @p tag (the @p index-th) in @p worktree, from the template
/// `agent`.
void typePane(Desk& desk, std::string_view tag, std::size_t index, std::string_view worktree)
{
    desk.command(std::format("pane agent {} {} model=sonnet session={} settings={} board={} prompt={}",
                             worktree,
                             tag,
                             sessionOf(index),
                             PaneSettings,
                             PaneBoard,
                             PanePrompt));
}

/// Waits until the pane @p tag runs in its own tab, its program started and its report written.
/// @return The pane.
[[nodiscard]] OpenedPane awaitPane(
    Desk& desk, LiveHost& live, DaemonProbeWorld& world, std::string_view tag, std::size_t index)
{
    auto opened = OpenedPane { .tag = std::string(tag),
                               .session = sessionOf(index),
                               .worktree = {},
                               .pane = {},
                               .agent = {},
                               .report = {} };
    auto const running = desk.until([&] {
        auto const stored = world.storedRun(tag);
        if (!stored.starts_with("pane:"))
            return false;
        auto const pane = stored.substr(5);
        auto const agent = sessionOfPane(live.host, pane);
        if (!agent || !live.pageText(*agent).contains("agent in"))
            return false;
        auto report = reportOf(world, opened.session);
        if (!report)
            return false;
        opened.pane = pane;
        opened.agent = *agent;
        opened.report = *std::move(report);
        return true;
    });
    INFO("tab: " << desk.page());
    INFO(runsOf(world));
    REQUIRE(running);
    opened.worktree = opened.report.cwd;
    return opened;
}

/// Opens the pane @p tag (the @p index-th) in a directory of its own, and waits until it runs.
/// @return The pane.
[[nodiscard]] OpenedPane openPane(
    Desk& desk, LiveHost& live, DaemonProbeWorld& world, std::string_view tag, std::size_t index)
{
    auto const worktree = makeWorktree(world, tag);
    typePane(desk, tag, index, worktree);
    auto opened = awaitPane(desk, live, world, tag, index);
    CHECK(opened.worktree == worktree);
    checkAgentStart(opened.report, opened);
    return opened;
}

/// Checks that @p next carries the pane of @p before on: its UUID and tag, its program answering; the probe
/// tab gone, and its run still stored with nothing run -- also once a window opened the tab again.
void checkPaneCarried(LiveHost& next, DaemonProbeWorld& world, OpenedPane const& before)
{
    auto const agent = sessionOfPane(next.host, before.pane);
    REQUIRE(agent.has_value());
    CHECK(*agent == before.agent);
    REQUIRE(next.eventually([&] { return tagOf(next.host, before.pane) == before.tag; }));
    CHECK(std::ranges::none_of(next.host.sessionIds(),
                               [&](SessionId id) { return next.host.servedBy(id) != nullptr; }));
    next.host.writeInput(*agent, "still-here");
    REQUIRE(next.eventually([&] { return next.pageText(*agent).contains("still-here"); }));

    // The new guest instance listed the pane and kept the run: a second later it is still stored, and the
    // summary counts the run and the pane.
    auto const reopened = vthost::testing::openProbeTab(next, world);
    CHECK(reopened.questions == 0);
    REQUIRE(next.eventually([&] { return next.pageText(*reopened.session).contains(" probe 1/1 "); }));
    auto const settled = std::chrono::steady_clock::now() + 1s;
    std::ignore = turnUntil(next, world, [&] { return std::chrono::steady_clock::now() >= settled; });
    CHECK(world.storedRun(before.tag) == std::format("pane:{}", before.pane));
    CHECK(summaryOf(world) == "probe 1/1");
    CHECK(runCommands(world).empty());
}

} // namespace

TEST_CASE("opening a pane puts its tab beside the probe tab, its program in the directory it was given",
          "[daemon][e2e][guest][probe]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto const& repository = d.world.repoPath();
    auto const worktree = std::format("{}/contour/run-1", d.world.worktreeRoot());

    // A sequence of commands in their declared order: fetched, added detached, checked out as the run's
    // branch; the directory the add made is what the pane then runs in.
    desk.command(std::format("proc git-fetch run-1-fetch {} remote=origin", repository));
    desk.command(
        std::format("proc git-worktree-add run-1-add {} path={} base=origin/master", repository, worktree));
    REQUIRE(desk.until([&] { return std::filesystem::is_directory(worktree); }));
    desk.command(
        std::format("proc gh-pr-checkout run-1-checkout {} number=2375 branch=agent/run-1", worktree));
    REQUIRE(desk.until([&] { return d.world.storedRun("run-1-checkout") == "proc:gh-pr-checkout:exit 0"; }));
    INFO(runsOf(d.world));
    CHECK(ranInOrder(runCommands(d.world),
                     { { "git", "fetch", "--quiet", "origin" },
                       { "git", "worktree", "add", "--detach", worktree, "origin/master" },
                       { "gh", "pr", "checkout", "2375", "--branch", "agent/run-1" } }));
    CHECK(d.world.storedRun("run-1-fetch") == "proc:git-fetch:exit 0");
    CHECK(d.world.storedRun("run-1-add") == "proc:git-worktree-add:exit 0");

    typePane(desk, "run-1", 1, worktree);
    auto const opened = awaitPane(desk, *d.live, d.world, "run-1", 1);
    checkAgentStart(opened.report, opened);
    CHECK(opened.worktree == worktree);
    CHECK(tagOf(d.live->host, opened.pane) == "run-1");

    // Its tab opened beside the probe tab, which stayed the active tab.
    auto const [tabWorkspace, tabTab, tabLeaf] = d.live->host.model().findSessionLeaf(desk.tab);
    auto const [agentWorkspace, agentTab, agentLeaf] = d.live->host.model().findSessionLeaf(opened.agent);
    REQUIRE(tabWorkspace != nullptr);
    CHECK(agentWorkspace == tabWorkspace);
    CHECK(agentTab != tabTab);
    CHECK(tabWorkspace->activeTab() == tabTab);

    // It runs what the template declares, in the directory, entered by its handle, with the repository's
    // choosers withheld and the pane's git settings appended to the user's own.
    auto const spawned = d.world.spawnedAgents();
    REQUIRE(spawned.size() == 1);
    auto const& exec = spawned.front();
    CHECK(exec.program == "probe-agent");
    REQUIRE(exec.arguments.size() == 9);
    CHECK(std::vector(exec.arguments.begin(), exec.arguments.begin() + 5)
          == std::vector<std::string> { "--model", "sonnet", "--session-id", opened.session, "--settings" });
    CHECK(exec.arguments[5] == PaneSettings);
    CHECK(exec.arguments[6] == "--append-system-prompt");
    CHECK(exec.arguments[7] == PaneBoard);
    CHECK(exec.arguments[8] == PanePrompt);
    CHECK(exec.workingDirectory == worktree);
    REQUIRE(exec.directory != nullptr);
    CHECK(exec.directory->resolvedPath() == worktree);
    CHECK(envOf(exec, "GIT_CONFIG_COUNT") == "3");
    CHECK(envOf(exec, "GIT_CONFIG_KEY_1") == "push.default");
    CHECK(envOf(exec, "GIT_CONFIG_VALUE_1") == "upstream");
    CHECK(envOf(exec, "GIT_CONFIG_KEY_2") == "push.autoSetupRemote");
    CHECK(envOf(exec, "GIT_CONFIG_VALUE_2") == "true");
    CHECK(std::ranges::contains(exec.removedEnvironment, "GIT_DIR"));
    CHECK(std::ranges::contains(exec.removedEnvironment, "GH_REPO"));
    CHECK_FALSE(std::ranges::contains(exec.removedEnvironment, "GIT_SSH_COMMAND"));
    CHECK_FALSE(std::ranges::contains(exec.removedEnvironment, "GIT_CONFIG_KEY_0"));

    // `r` reveals the pane, to the window the probe tab was opened from -- not to another window attached
    // meanwhile.
    auto other = Window { *d.live, d.world };
    desk.type("r");
    REQUIRE(desk.until([&] { return desk.revealsOf(opened.agent) == 1; }));
    auto const settled = std::chrono::steady_clock::now() + 500ms;
    std::ignore = desk.until([&] { return std::chrono::steady_clock::now() >= settled; });
    CHECK(desk.revealsOf(opened.agent) == 1);
    CHECK(other.revealsOf(opened.agent) == 0);
    CHECK(d.world.spawnedAgents().size() == 1);
}

TEST_CASE("o asks the window that typed it to open the link", "[daemon][e2e][guest][probe][url-open]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto other = Window { *d.live, d.world };
    desk.type("o");
    auto const opened = desk.until([&] { return !desk.linksOpened().empty(); });
    INFO("tab: " << desk.page());
    REQUIRE(opened);
    CHECK(desk.linksOpened() == std::vector<std::string> { "https://example.com/probe" });

    // Not to another window attached meanwhile.
    auto const settled = std::chrono::steady_clock::now() + 500ms;
    std::ignore = desk.until([&] { return std::chrono::steady_clock::now() >= settled; });
    CHECK(desk.linksOpened().size() == 1);
    CHECK(other.linksOpened().empty());
}

TEST_CASE("a click reaches the guest's tab as a mouse report, and its row is marked",
          "[daemon][e2e][guest][probe][mouse]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    // The tab asks for the mouse; a click is its SGR report, typed into the tab. The marker `▍` is the first
    // cell inside the border of the row that was clicked, and follows the next click.
    auto const rowHasMarker = [&](std::size_t row) {
        auto const lines = vthost::testing::pageLines(desk.page());
        return lines.size() > row && lines.at(row).contains("▍");
    };
    auto const noMarker = [&] {
        return !std::ranges::any_of(vthost::testing::pageLines(desk.page()),
                                    [](auto const& line) { return line.contains("▍"); });
    };
    REQUIRE(noMarker());
    desk.click(3, 3);
    auto const marked = desk.until([&] { return rowHasMarker(3); });
    INFO("tab: " << desk.page());
    REQUIRE(marked);
    // The press and the release were both handled.
    CHECK(desk.page().contains("count 2"));

    desk.click(3, 5);
    auto const moved = desk.until([&] { return rowHasMarker(5) && !rowHasMarker(3); });
    INFO("tab: " << desk.page());
    CHECK(moved);
}

TEST_CASE("the user closing a pane the probe owns is told to it", "[daemon][e2e][guest][probe]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto const opened = openPane(desk, *d.live, d.world, "run-1", 1);
    REQUIRE(desk.until([&] { return summaryOf(d.world) == "probe 1/1"; }));
    REQUIRE(desk.until([&] { return tabSays(desk.page(), " probe 1/1 "); }));

    // The tab is closed by the user, not by the extension: the host releases the pane, and the guest hears
    // `Panes` -- it owns none now, its run still stored.
    d.live->host.closeSession(opened.agent);
    REQUIRE(desk.until([&] { return summaryOf(d.world) == "probe 1/0"; }));
    CHECK(desk.until([&] { return tabSays(desk.page(), " probe 1/0 "); }));
    CHECK_FALSE(sessionOfPane(d.live->host, opened.pane).has_value());
    CHECK(d.live->host.ownedPanes().list(ProbeName)->empty());
    CHECK(d.world.storedRun("run-1") == std::format("pane:{}", opened.pane));
    CHECK(runCommands(d.world).empty());
}

TEST_CASE("a pane key and typed text reach the pane's real PTY", "[daemon][e2e][guest][probe]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto const opened = openPane(desk, *d.live, d.world, "run-1", 1);

    // `key` presses a digit in the pane, named by its tag: the fake agent echoes it after its greeting.
    desk.command("key run-1 1");
    REQUIRE(d.live->eventually([&] { return d.live->pageText(opened.agent).contains("ready1"); }));
    REQUIRE(desk.until([&] { return tabSays(desk.page(), "last: key run-1: ok"); }));

    // `send` types the rest of the line, into the pane that was opened last.
    desk.command("send last hi");
    REQUIRE(d.live->eventually([&] { return d.live->pageText(opened.agent).contains("ready1hi"); }));
    REQUIRE(desk.until([&] { return tabSays(desk.page(), "last: send last: ok"); }));

    // Escape is a key of its own: exactly one byte, 0x1b, reaches the PTY after what was typed before (`send`
    // arrives as a bracketed paste, which carries escapes of its own, so the file's tail is what is checked).
    // The screen shows the typed text before the agent's log holds all of the paste, so the paste's end is
    // awaited: what is taken as `before` must be everything `send` wrote.
    REQUIRE(desk.until([&] { return d.world.agentInput(0).contains("\x1b[201~"); }));
    auto const before = d.world.agentInput(0);
    desk.command("key last escape");
    REQUIRE(desk.until([&] { return tabSays(desk.page(), "last: key last: ok"); }));
    auto const received = desk.until([&] { return d.world.agentInput(0).size() > before.size(); });
    auto const after = d.world.agentInput(0);
    INFO("agent input: " << after);
    REQUIRE(received);
    CHECK(after == before + '\x1b');
    CHECK(d.world.spawnedAgents().size() == 1);
}

TEST_CASE("a pane that cannot start in its directory here is reported to the guest as not supported",
          "[daemon][e2e][guest][probe]")
{
    // A Flatpak whose programs run on the host, or Windows: no program can be started in a directory held
    // open. The pane fails at its open, by that name -- not as a pane that never reports.
    auto world = DaemonProbeWorld { CONTOUR_DAEMON_PROBE_WASM, CONTOUR_DAEMON_PROBE_TESTDATA };
    auto config = world.hostConfig();
    config.heldDirectorySpawn = [](SandboxEscape) {
        return vtpty::HeldDirectorySpawn::Unsupported;
    };
    auto live = LiveHost { world.ptys(), std::move(config) };
    std::ignore = vthost::testing::spawnShells(live);
    auto desk = Desk { live, world };

    typePane(desk, "run-1", 1, makeWorktree(world, "run-1"));
    auto const said = desk.until([&] { return tabSays(desk.page(), "last: pane run-1: not-supported-yet"); });
    INFO("tab: " << desk.page());
    INFO(runsOf(world));
    REQUIRE(said);
    // Nothing was spawned, nothing stored, and the probe owns no pane.
    CHECK(world.spawnedAgents().empty());
    CHECK(world.storedRuns().empty());
    CHECK(live.host.ownedPanes().list(ProbeName)->empty());
    CHECK(summaryOf(world).starts_with("probe 0/0"));
}

TEST_CASE("a live upgrade mid-run keeps the pane", "[daemon][e2e][guest][probe][upgrade]")
{
    auto world = DaemonProbeWorld { CONTOUR_DAEMON_PROBE_WASM, CONTOUR_DAEMON_PROBE_TESTDATA };
    auto u = vthost::testing::ServedUpgrade { world.ptys(), world.hostConfig() };
    std::ignore = vthost::testing::spawnShells(*u.live);
    auto opened = OpenedPane {};
    auto tab = SessionId {};
    {
        auto desk = Desk { *u.live, world };
        opened = openPane(desk, *u.live, world, "run-1", 1);
        tab = desk.tab;
        desk.leave();
    }

    auto image = vthost::testing::upgradeWithProbeTab(u, tab);
    CHECK(std::ranges::contains(image.sessions, opened.agent, &handover::HandoverSession::id));
    u.acceptor.reset();
    u.live.reset();

    auto const next = vthost::testing::takeOver(std::move(image), world);
    checkPaneCarried(*next, world, opened);
}

TEST_CASE("a keeper recovery mid-run keeps the pane", "[daemon][e2e][guest][probe][keeper]")
{
    auto d = ProbeDaemon {};
    auto opened = OpenedPane {};
    auto tab = SessionId {};
    {
        auto desk = Desk { *d.live, d.world };
        opened = openPane(desk, *d.live, d.world, "run-1", 1);
        tab = desk.tab;
        desk.leave();
    }
    // The registry was written well before the daemon died.
    d.live->host.flushOwnedPanes();

    auto kept = d.shells;
    kept.push_back(opened.agent);
    auto image = vthost::testing::recoverFromKeeper(d.live, kept, tab);
    auto const next = vthost::testing::takeOver(std::move(image), d.world);
    checkPaneCarried(*next, d.world, opened);
}

TEST_CASE("a guest fault mid-open adopts the pane by tag", "[daemon][e2e][guest][probe]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto const worktree = makeWorktree(d.world, "run-1");

    // The host opens the pane, but the guest hears of it only after its deadline: it faults before it could
    // store that its run runs. The guest that replaces it finds the pane by its tag.
    d.world.stallNextPaneOpen();
    typePane(desk, "run-1", 1, worktree);
    auto const opened = awaitPane(desk, *d.live, d.world, "run-1", 1);
    auto const hosting = d.world.world();
    REQUIRE(hosting != nullptr);
    auto const status = hosting->status(ProbeName);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->lastFault.empty());
    CHECK(d.world.spawnedAgents().size() == 1);
    CHECK(tagOf(d.live->host, opened.pane) == "run-1");
    CHECK(d.world.storedRun("run-1") == std::format("pane:{}", opened.pane));
}

TEST_CASE("a pane whose program is bound to nothing is caught by the world's guard",
          "[daemon][e2e][guest][probe]")
{
    auto d = ProbeDaemon {};
    auto desk = Desk { *d.live, d.world };
    auto const worktree = makeWorktree(d.world, "run-1");

    // `copilot` runs `probe-copilot`, which no world binds: the spawn is recorded as an escape, and the
    // agent's script is not started for it.
    desk.command(std::format("pane copilot {} run-1 model=sonnet prompt={}", worktree, PanePrompt));
    REQUIRE(desk.until([&] { return !d.world.escapedSpawns().empty(); }));
    CHECK(d.world.escapedSpawns() == std::vector<std::string> { "probe-copilot" });
    CHECK(d.world.spawnedAgents().empty());

    // Expected here, so that the world's own check at its end stays meaningful for every other case.
    CHECK(d.world.takeEscapedSpawns() == std::vector<std::string> { "probe-copilot" });
}
