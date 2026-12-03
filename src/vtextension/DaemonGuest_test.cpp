// SPDX-License-Identifier: Apache-2.0
//
// Contour's own daemon-world guest (extensions/testing/daemon-probe) against the host's own services:
// checked as a module, and run by a DaemonExtensionRunner over declared processes answered from recorded
// fixtures, a FileExtensionStore and a recording presence. Built only where guests are (CONTOUR_WASM_GUESTS);
// elsewhere these cases are compiled out.
#include <vtbackend/screen/LocalTime.hpp>

#include <vtpty/FileLocker.hpp>

#include <core/platform/Clock.hpp>
#include <core/platform/testing/InMemoryFileSystem.hpp>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtextension/CompiledExtension.hpp>
#include <vtextension/DaemonExtensionRunner.hpp>
#include <vtextension/DaemonInstance.hpp>
#include <vtextension/DaemonLimits.hpp>
#include <vtextension/DaemonWorld.hpp>
#include <vtextension/DeclaredProcesses.hpp>
#include <vtextension/Engine.hpp>
#include <vtextension/ExtensionStore.hpp>
#include <vtextension/FileExtensionStore.hpp>
#include <vtextension/IDaemonHostServices.hpp>
#include <vtextension/PaneService.hpp>
#include <vtextension/World.hpp>
#include <vtextension/testing/DaemonRunnerHarness.hpp>
#include <vtextension/testing/FakeDaemonHostServices.hpp>
#include <vtextension/testing/FakeDirectoryOpener.hpp>
#include <vtextension/testing/FakeFileLocker.hpp>
#include <vtextension/testing/FakeFileReadService.hpp>
#include <vtextension/testing/FixtureProcessRunner.hpp>
#include <vtextension/testing/GuestModuleCheck.hpp>
#include <vtextension/testing/Harness.hpp>
#include <vtextension/testing/ManualScheduler.hpp>
#include <vtextension/testing/RunnerHarness.hpp>
#include <vtextension/testing/TestModules.hpp>
#include <vtextension/wasm/DefaultBackend.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

#ifdef CONTOUR_DAEMON_PROBE_WASM

using namespace std::string_view_literals;
using namespace vtextension;
using core::platform::testing::InMemoryFileSystem;
using vtextension::testing::FakeDirectoryOpener;
using vtextension::testing::FakeFileLocker;
using vtextension::testing::FakeFileReadService;
using vtextension::testing::FixtureProcessRunner;
using vtextension::testing::InMemoryGrantStore;
using vtextension::testing::ManualScheduler;
using vtextension::testing::RecordingPresence;
using vtextension::testing::RetirementCollector;

namespace
{

constexpr auto WorktreeRoot = "/home/user/worktrees"sv;
constexpr auto RepoPath = "/home/user/projects/contour"sv;
constexpr auto HostId = "daemon-probe@test"sv;
constexpr auto GrantDigest = "test-digest"sv;
constexpr auto StoreDirectory = "/state/extensions/daemon-probe/store"sv;

/// The probe reads no configuration of its own: its roots come from the host's.
constexpr auto ProbeConfig = "{}"sv;

[[nodiscard]] std::vector<ResolvedRoot> probeRoots()
{
    return { ResolvedRoot { .label = "worktrees", .paths = { std::string(WorktreeRoot) } },
             ResolvedRoot { .label = "repos", .paths = { std::string(RepoPath) } } };
}

[[nodiscard]] std::vector<std::byte> probeModule()
{
    return vtextension::testing::readModuleFile(CONTOUR_DAEMON_PROBE_WASM);
}

/// The probe run by a DaemonExtensionRunner on a ManualScheduler, its processes declared over a
/// FixtureProcessRunner, its store a FileExtensionStore in memory. The processes and the store outlive the
/// runner, as the daemon's do.
class GuestRig
{
  public:
    GuestRig()
    {
        for (auto const path: { WorktreeRoot, RepoPath })
            directories.add(std::string(path));
        grants.record(HostId, GrantDigest, GrantState::Granted);
        auto store = FileExtensionStore::open(
            fileSystem, locker, std::filesystem::path(StoreDirectory), StoreLimits {});
        REQUIRE(store.has_value());
        _store.emplace(std::move(*store));
    }

    GuestRig(GuestRig const&) = delete;
    GuestRig(GuestRig&&) = delete;
    GuestRig& operator=(GuestRig const&) = delete;
    GuestRig& operator=(GuestRig&&) = delete;

    ~GuestRig()
    {
        stopRunner();
        _processes.reset();
    }

    /// Makes a runner on an engine of its own and runs its load.
    void startRunner()
    {
        auto engine = Engine::create(*backend, World::Daemon, daemonWorldLimits());
        REQUIRE(engine.has_value());
        auto compiled = CompiledExtension::load(**engine, {}, probeModule(), nullptr);
        REQUIRE(compiled.has_value());
        if (!_processes)
            makeProcesses(**compiled);
        _runner = std::make_unique<DaemonExtensionRunner>(
            std::move(*engine),
            std::move(*compiled),
            DaemonRunnerConfig { .name = "daemon-probe",
                                 .configJson = std::string(ProbeConfig),
                                 .roots = probeRoots(),
                                 .home = "/home/user" },
            DaemonServices {
                .processes = *_processes,
                .store = *_store,
                .presence = presence,
                .tabs = tabs,
                .files = files,
                .panes = panes,
                .scheduler = scheduler,
                .wallClock = wallClock,
                .localTime = localTime,
                .retirement = retirement,
                .onLog = [this](std::string_view /*name*/, LogLevel level, std::string_view message) {
                    logged.emplace_back(level, std::string(message));
                } });
        scheduler.runPending();
    }

    /// Destroys the runner, runs its last job, and releases what it retired.
    void stopRunner()
    {
        _runner.reset();
        scheduler.runPending();
        std::ignore = retirement.take();
    }

    /// Answers every waiting process @p holdBack does not hold back, and every process they start, until
    /// none is left to answer; each answer's `procs` hint is served as it comes.
    void pollUntilIdle(FixtureProcessRunner::HoldBack const& holdBack = {})
    {
        for ([[maybe_unused]] auto const _: std::views::iota(0, 64))
        {
            scheduler.runPending();
            if (processRunner.answerWaiting(holdBack) == 0)
                return;
        }
        FAIL("the probe kept starting processes");
    }

    [[nodiscard]] DaemonExtensionRunner const& runner() const
    {
        REQUIRE(_runner != nullptr);
        return *_runner;
    }

    /// @return The short text of the latest summary published.
    [[nodiscard]] std::string lastShortText() const
    {
        auto const published = presence.published();
        REQUIRE_FALSE(published.empty());
        return published.back().shortText;
    }

    /// What the engines are created from. First: it outlives every engine and the scheduler that prepares
    /// threads for it.
    std::unique_ptr<wasm::IWasmBackend> backend = wasm::makeDefaultBackend(wasm::BackendConfig {});
    FixtureProcessRunner processRunner { CONTOUR_DAEMON_PROBE_TESTDATA };
    FakeDirectoryOpener directories;
    InMemoryGrantStore grants;
    InMemoryFileSystem fileSystem;
    FakeFileLocker locker;
    RecordingPresence presence;
    UnservedTabs tabs;         ///< This guest serves no tab here: its tab imports answer not-supported-yet.
    FakeFileReadService files; ///< It reads no file here: `file-read` answers not-supported-yet.
    UnservedPanes panes;       ///< It opens no pane here: the pane imports answer not-supported-yet.
    ManualScheduler scheduler { *backend };
    core::platform::ManualWallClock wallClock { std::chrono::system_clock::time_point {
        std::chrono::hours { 500'000 } } };
    vtbackend::LocalTimeConverter localTime { &vtbackend::systemLocalTime };
    RetirementCollector retirement;
    std::vector<std::pair<LogLevel, std::string>> logged; ///< Every message the extension logged.

  private:
    void makeProcesses(CompiledExtension const& compiled)
    {
        REQUIRE(compiled.manifest().has_value());
        auto processes = DeclaredProcesses::create(
            DeclaredProcessesConfig { .manifest = *compiled.manifest(),
                                      .roots = probeRoots(),
                                      .inheritedEnvironment = { "PATH=/usr/bin" },
                                      .hostId = std::string(HostId),
                                      .grantDigest = std::string(GrantDigest) },
            DeclaredProcessesServices {
                .runner = processRunner, .directories = directories, .grants = grants, .onFinished = [this] {
                    if (_runner)
                        _runner->hint(DaemonHint::Procs);
                } });
        REQUIRE(processes.has_value());
        _processes = std::move(*processes);
    }

    std::optional<FileExtensionStore> _store;
    std::unique_ptr<DeclaredProcesses> _processes;
    std::unique_ptr<DaemonExtensionRunner> _runner; ///< Last: destroyed before what it reaches.
};

/// @return Whether @p argv runs `gh pr`: the pull request list.
[[nodiscard]] bool isPullRequestList(std::vector<std::string> const& argv)
{
    return argv.size() >= 2 && argv[0] == "gh" && argv[1] == "pr";
}

/// @return The short text a whole poll over the fixtures publishes.
[[nodiscard]] std::string summaryOfWholePoll()
{
    auto rig = GuestRig {};
    rig.startRunner();
    rig.pollUntilIdle();
    return rig.lastShortText();
}

} // namespace

TEST_CASE("DaemonGuest: the probe is a well-formed daemon module", "[daemon][guest][probe]")
{
    auto const module = probeModule();
    CHECK(vtextension::testing::daemonGuestModuleProblems(module).empty());

    auto const backend = wasm::makeDefaultBackend(wasm::BackendConfig {});
    auto const limits = daemonWorldLimits();
    auto const engine = Engine::create(*backend, World::Daemon, limits);
    REQUIRE(engine.has_value());
    auto const thread = vtextension::testing::preparedThread(*backend);
    auto const compiled = CompiledExtension::load(**engine, {}, module, nullptr);
    REQUIRE(compiled.has_value());
    REQUIRE((*compiled)->manifest().has_value());
    CHECK((*compiled)->manifest()->name == "daemon-probe");

    auto services = vtextension::testing::FakeDaemonHostServices {};
    services.clock = ClockReading { .monotonicMs = 1'000, .wallMs = 1'794'582'527'000 };
    auto const instance = DaemonInstance::create(*compiled, services, **engine, limits);
    REQUIRE(instance.has_value());
    REQUIRE((*instance)
                ->load(ProbeConfig, DaemonHostInfo { .roots = probeRoots(), .home = "/home/user" })
                .has_value());
    // It read the store and the processes, and started its first poll.
    CHECK(std::ranges::contains(services.calls, DaemonImport::StoreKeys));
    CHECK(std::ranges::contains(services.calls, DaemonImport::Procs));
    CHECK(std::ranges::contains(
        services.procStarts, "gh-auth"sv, &vtextension::testing::ProcStartCall::command));
}

TEST_CASE("DaemonGuest: a restarted runner picks a finished command up by tag", "[daemon][guest][probe]")
{
    auto const expected = summaryOfWholePoll();
    auto rig = GuestRig {};
    rig.startRunner();
    rig.pollUntilIdle(isPullRequestList);
    REQUIRE(rig.processRunner.waiting() == 1);
    REQUIRE(rig.processRunner.startsOf("gh", "pr") == 1);

    // The runner goes while `gh pr list` runs; the list finishes with no runner to tell.
    rig.stopRunner();
    REQUIRE(rig.processRunner.answerWaiting() == 1);

    rig.startRunner();
    rig.pollUntilIdle();

    CHECK(rig.processRunner.startsOf("gh", "pr") == 1);
    CHECK(rig.lastShortText() == expected);
}

#endif
