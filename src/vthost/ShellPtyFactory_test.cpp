// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/MockPty.hpp>
#include <vtpty/ProcessPlacement.hpp>
#include <vtpty/test/ProcessTesting.hpp>

#include <core/Utf8Path.hpp>
#include <core/net/EventLoop.hpp>
#include <core/net/IoBackend.hpp>
#include <core/testing/EnvHelper.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <vthost/SessionHost.hpp>
#include <vthost/ShellPtyFactory.hpp>
#include <vthost/testing/FakeProfileCatalog.hpp>

using namespace std::chrono_literals;

namespace fs = std::filesystem;

namespace
{

#if !defined(_WIN32) || defined(VTHOST_PROCESS_RUNNER_PROBE)
/// @return What @p path holds once it exists, waiting up to @p patience while @p turn runs; empty if never.
std::string awaitFile(
    fs::path const& path, std::function<void()> const& turn = [] {}, std::chrono::milliseconds patience = 10s)
{
    auto const deadline = std::chrono::steady_clock::now() + patience;
    while (!fs::exists(path) && std::chrono::steady_clock::now() < deadline)
    {
        turn();
        std::this_thread::sleep_for(10ms);
    }
    auto in = std::ifstream { path };
    return std::string { std::istreambuf_iterator<char> { in }, {} };
}
#endif

/// The names an agent's pane withholds, set in this process for its children to inherit -- and one kept.
struct InheritedRepositorySelection
{
    core::testing::ScopedEnv gitDir { "GIT_DIR", "/elsewhere/.git" };
    core::testing::ScopedEnv ghRepo { "GH_REPO", "someone/else" };
    core::testing::ScopedEnv sshCommand { "GIT_SSH_COMMAND", "ssh -i kept" };
};

#ifndef _WIN32
// The helpers of the POSIX-only cases below: a Windows build compiles none of those cases, and an unused
// helper there is a warning.
constexpr auto PageSize = vtbackend::PageSize { vtbackend::LineCount(24), vtbackend::ColumnCount(80) };

/// A directory opened by handle, then moved away with a symlink to /tmp put at its name: a child entered by
/// the path would start in /tmp, one entered by the handle starts where it went.
struct SwappedDirectory
{
    core::testing::ScopedTempDir scratch { "contour-spawn" };
    fs::path named = scratch.path() / "worktree";
    fs::path moved = scratch.path() / "moved";
    std::shared_ptr<vtpty::DirectoryHandle const> handle;

    SwappedDirectory()
    {
        fs::create_directory(named);
        auto opened = vtpty::nativeDirectoryOpener().open(named.string());
        REQUIRE(opened.has_value());
        handle = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
        fs::rename(named, moved);
        fs::create_directory_symlink("/tmp", named);
    }

    /// @return The file the child reports into.
    [[nodiscard]] fs::path report() const { return scratch.path() / "report"; }
};

/// @return An agent pane's override: a program reporting its directory and the three names into @p report,
///         started in @p directory by its handle, GIT_DIR and GH_REPO withheld.
vtpty::Process::ExecInfo agentOverride(SwappedDirectory const& directory)
{
    auto const script = std::format(
        R"sh(printf '%s|%s|%s|%s' "$(pwd -P)" "${{GIT_DIR-unset}}" "${{GH_REPO-unset}}" "${{GIT_SSH_COMMAND-unset}}" > '{0}.part' && mv '{0}.part' '{0}')sh",
        directory.report().string());
    auto exec = vtpty::testing::execInfo("/bin/sh", { "-c", script });
    exec.workingDirectory = directory.named;
    exec.removedEnvironment = { "GIT_DIR", "GH_REPO" };
    exec.directory = directory.handle;
    return exec;
}

/// @return What the agent's report must read.
std::string expectedReport(SwappedDirectory const& directory)
{
    return std::format("{}|unset|unset|ssh -i kept", fs::canonical(directory.moved).string());
}

/// The shell a host spawns when it is not told otherwise.
constexpr auto DefaultShell = "/bin/sh";
#else
/// The shell a host spawns when it is not told otherwise.
constexpr auto DefaultShell = "cmd.exe";

    #ifdef VTHOST_PROCESS_RUNNER_PROBE
// The helpers of the Windows-only cases below, which run the process runner's probe: built only where its
// target is.

/// A worktree held open, beside a `bin` holding a copy of the probe: an agent's pane is given the first as
/// its directory and the second as its PATH.
struct HeldWorktree
{
    core::testing::ScopedTempDir scratch { "contour-spawn" };
    fs::path named = scratch.path() / "worktree";
    fs::path bin = scratch.path() / "bin";
    std::shared_ptr<vtpty::DirectoryHandle const> handle;

    HeldWorktree()
    {
        fs::create_directories(named);
        fs::create_directories(bin);
        fs::copy_file(fs::path { VTHOST_PROCESS_RUNNER_PROBE }, bin / "probe.exe");
        auto opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(named));
        REQUIRE(opened.has_value());
        handle = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    }

    /// @return The file the child reports into.
    [[nodiscard]] fs::path report() const { return scratch.path() / "report"; }
};

/// @return An agent pane's override: the probe, found on a PATH of its `bin` alone, reporting its working
///         directory and its environment into @p worktree's report, started in @p worktree by its handle,
///         GIT_DIR and GH_REPO withheld.
vtpty::Process::ExecInfo agentOverride(HeldWorktree const& worktree)
{
    auto exec =
        vtpty::testing::execInfo("probe", { "report", core::pathToUtf8(worktree.report()), "cwd", "env" });
    exec.env = { { "Path", core::pathToUtf8(worktree.bin) } };
    exec.workingDirectory = worktree.named;
    exec.removedEnvironment = { "GIT_DIR", "GH_REPO" };
    exec.directory = worktree.handle;
    return exec;
}

/// @return The lines of @p text.
std::vector<std::string> linesOf(std::string_view text)
{
    return std::ranges::to<std::vector<std::string>>(
        text | std::views::split('\n')
        | std::views::transform([](auto const& line) { return std::string { std::string_view { line } }; }));
}

/// Checks the probe's report of an agent started in @p worktree: its directory first, GIT_DIR and GH_REPO
/// withheld, GIT_SSH_COMMAND kept.
void checkAgentReport(HeldWorktree const& worktree, std::string_view report)
{
    auto const lines = linesOf(report);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.front() == worktree.handle->resolvedPath());
    CHECK(std::ranges::none_of(lines, [](std::string_view line) { return line.starts_with("GIT_DIR="); }));
    CHECK(std::ranges::none_of(lines, [](std::string_view line) { return line.starts_with("GH_REPO="); }));
    CHECK(std::ranges::contains(lines, std::string { "GIT_SSH_COMMAND=ssh -i kept" }));
}
    #endif
#endif

/// A host spawning through the daemon's own factories, with or without a profile catalog.
struct SpawningHost
{
    std::unique_ptr<core::net::IoBackend> backend = core::net::makeDefaultBackend();
    core::net::EventLoop loop { *backend };
    vthost::SessionHost host;

    explicit SpawningHost(std::shared_ptr<vthost::ProfileCatalog const> const& profiles = {}):
        host { loop,
               vthost::makeShellPtyFactory(vtpty::testing::execInfo(DefaultShell),
                                           vthost::SandboxEscape::Contained,
                                           "/nonexistent/socket",
                                           vthost::ownShellDevices(std::make_shared<vtpty::NoPlacement>())),
               vtbackend::Settings {},
               core::defaultEnvironment(),
               vthost::SessionHostConfig {
                   .profiles = profiles,
                   .profilePtys = profiles
                                      ? vthost::makeProfilePtyFactory(
                                            vtpty::testing::execInfo(DefaultShell),
                                            "/nonexistent/socket",
                                            vthost::ownShellDevices(std::make_shared<vtpty::NoPlacement>()))
                                      : vthost::ProfilePtyFactory {} } }
    {
    }

    void turn() { std::ignore = loop.runOnce(0ms); }
};

#if !defined(_WIN32) || defined(VTHOST_PROCESS_RUNNER_PROBE)
/// Which factory a host spawns an agent through.
enum class Spawning : uint8_t
{
    WithoutProfiles = 0, ///< The daemon's shell factory: the host has no profile catalog.
    ThroughAProfile,     ///< The profile factory, for the catalog's one profile.
};

/// @param spawning Which factory the host spawns through.
/// @param shell The profile's shell.
/// @return The catalog the host is given: none, or one whose default profile runs @p shell, contained, and
///         hands its child CONTOUR_TEST_PROFILE=main.
[[nodiscard]] std::shared_ptr<vthost::ProfileCatalog const> profilesFor(Spawning spawning, std::string shell)
{
    if (spawning == Spawning::WithoutProfiles)
        return {};
    auto profile = vthost::testing::fakeProfile(std::move(shell), vtbackend::LineCount(100));
    profile.sandbox = vthost::SandboxEscape::Contained;
    profile.shell.env = { { "CONTOUR_TEST_PROFILE", "main" } };
    return std::make_shared<vthost::testing::FakeProfileCatalog>(
        std::map<std::string, vthost::ResolvedProfile> { { "main", std::move(profile) } }, "main");
}
#endif

/// A host on MockPty that records every override it was asked to spawn.
struct RecordingHost
{
    std::unique_ptr<core::net::IoBackend> backend = core::net::makeDefaultBackend();
    core::net::EventLoop loop { *backend };
    std::vector<vtpty::Process::ExecInfo> spawned;
    vthost::SessionHost host { loop,
                               [this](vtbackend::PageSize size,
                                      std::optional<vtpty::Process::ExecInfo> const& commandOverride) {
                                   spawned.push_back(commandOverride.value_or(vtpty::Process::ExecInfo {}));
                                   return std::make_unique<vtpty::MockPty>(size);
                               },
                               vtbackend::Settings {},
                               core::defaultEnvironment(),
                               vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual } };
};

} // namespace

#ifndef _WIN32
TEST_CASE("the daemon's shell factory spawns in the handle's directory with the withheld names removed",
          "[vthost][spawn]")
{
    auto const directory = SwappedDirectory {};
    auto const inherited = InheritedRepositorySelection {};
    auto const factory =
        vthost::makeShellPtyFactory(vtpty::testing::execInfo("/bin/sh", { "-l" }),
                                    vthost::SandboxEscape::Contained,
                                    "/nonexistent/socket",
                                    vthost::ownShellDevices(std::make_shared<vtpty::NoPlacement>()));

    auto const pty = factory(PageSize, agentOverride(directory));
    REQUIRE(pty != nullptr);
    REQUIRE(pty->start().has_value());

    CHECK(awaitFile(directory.report()) == expectedReport(directory));
}

TEST_CASE("a host spawns an agent in the handle's directory with the withheld names removed, profiles or not",
          "[vthost][spawn][profiles]")
{
    auto const spawning = GENERATE(Spawning::WithoutProfiles, Spawning::ThroughAProfile);
    auto const directory = SwappedDirectory {};
    auto const inherited = InheritedRepositorySelection {};
    auto h = SpawningHost { profilesFor(spawning, "/bin/sh") };

    auto const* tab = h.host.createTab(
        { .commandOverride = agentOverride(directory), .startDirectory = vthost::StartDirectory::Required });
    REQUIRE(tab != nullptr);

    CHECK(awaitFile(directory.report(), [&] { h.turn(); }) == expectedReport(directory));
}
#elifdef VTHOST_PROCESS_RUNNER_PROBE
TEST_CASE("a host spawns an agent in the handle's directory, profiles or not, on Windows",
          "[vthost][spawn][profiles]")
{
    auto const spawning = GENERATE(Spawning::WithoutProfiles, Spawning::ThroughAProfile);
    auto const worktree = HeldWorktree {};
    auto const inherited = InheritedRepositorySelection {};
    auto h = SpawningHost { profilesFor(spawning, DefaultShell) };

    auto const* tab = h.host.createTab(
        { .commandOverride = agentOverride(worktree), .startDirectory = vthost::StartDirectory::Required });
    REQUIRE(tab != nullptr);

    auto const report = awaitFile(worktree.report(), [&] { h.turn(); });
    checkAgentReport(worktree, report);
    // What only the profile's spawn hands its child: the fallback factory would start the agent as well.
    CHECK(std::ranges::contains(linesOf(report), std::string { "CONTOUR_TEST_PROFILE=main" })
          == (spawning == Spawning::ThroughAProfile));
}

// CreateProcessW takes the directory by path: a worktree renamed away, and another put at its name, is
// refused rather than entered -- the agent starts in the directory it was granted, or not at all.
TEST_CASE("a held directory replaced at its name starts no agent, on Windows", "[vthost][spawn]")
{
    auto const worktree = HeldWorktree {};
    fs::rename(worktree.named, worktree.scratch.path() / "moved");
    fs::create_directories(worktree.named);
    auto h = SpawningHost {};

    std::ignore = h.host.createTab(
        { .commandOverride = agentOverride(worktree), .startDirectory = vthost::StartDirectory::Required });

    CHECK(awaitFile(worktree.report(), [&] { h.turn(); }, 3s).empty());
}
#endif

TEST_CASE("a Required start directory that is gone fails the spawn", "[vthost][spawn]")
{
    auto h = RecordingHost {};
    auto exec = vtpty::testing::execInfo("claude");
    exec.workingDirectory = "/nonexistent/worktree";
    auto const nextId = h.host.nextSessionId().value;

    CHECK(h.host.createTab({ .commandOverride = exec, .startDirectory = vthost::StartDirectory::Required })
          == nullptr);
    CHECK(h.spawned.empty());
    // Refused before an id was minted: the next session gets the one this would have.
    CHECK(h.host.nextSessionId().value == nextId);

    // Naming no directory at all is no less gone.
    CHECK(h.host.createTab({ .commandOverride = vtpty::testing::execInfo("claude"),
                             .startDirectory = vthost::StartDirectory::Required })
          == nullptr);
    CHECK(h.spawned.empty());
}

TEST_CASE("a Preferred one still falls back", "[vthost][spawn]")
{
    auto h = RecordingHost {};
    auto exec = vtpty::testing::execInfo("/bin/sh");
    exec.workingDirectory = "/nonexistent/worktree";

    CHECK(h.host.createTab({ .commandOverride = exec }) != nullptr);
    REQUIRE(h.spawned.size() == 1);
    CHECK(h.spawned.front().program == "/bin/sh");
    CHECK(h.spawned.front().workingDirectory.empty());
}
