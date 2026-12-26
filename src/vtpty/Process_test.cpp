// SPDX-License-Identifier: Apache-2.0
#include <vtpty/DetachedProcess.hpp>
#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/MockPty.hpp>
#include <vtpty/Process.hpp>
#include <vtpty/ProcessPlacement.hpp>
#include <vtpty/test/ProcessTesting.hpp>
#include <vtpty/test/PtyReading.hpp>

#include <core/Environment.hpp>
#include <core/Utf8Path.hpp>
#include <core/platform/Clock.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
    #include <vtpty/PreparedSpawn.hpp>
    #include <vtpty/SpawnSpec.hpp>
    #include <vtpty/UnixPty.hpp>

    #include <sys/wait.h>

    #include <unistd.h>
#endif

using namespace std::chrono_literals;
using vtpty::testing::execInfo;
#ifndef _WIN32
using vtpty::testing::printed;
#endif

namespace
{

/// A PTY that refuses to start, as one does when the system has run out of them.
class UnstartablePty final: public vtpty::MockPty
{
  public:
    using vtpty::MockPty::MockPty;

    [[nodiscard]] vtpty::StartResult start() override
    {
        return std::unexpected(vtpty::StartFailure { .error = vtpty::StartError::PtyAllocationFailed,
                                                     .detail = "No PTY left." });
    }
};

/// @return A Process for a shell on @p pty, not yet started.
vtpty::Process shellOn(std::unique_ptr<vtpty::Pty> pty)
{
    return vtpty::Process { execInfo("/bin/sh"),
                            std::move(pty),
                            vtpty::SandboxEscape::Contained,
                            std::make_shared<vtpty::NoPlacement>() };
}

auto constexpr PageSize = vtpty::PageSize { vtpty::LineCount(24), vtpty::ColumnCount(80) };

#ifndef _WIN32
/// Holds every child it is handed, parked, until the test lets it go.
class RecordingPlacement final: public vtpty::ProcessPlacement
{
  public:
    /// @param childOomScoreAdjust What each child is to set its oom_score_adj to, if anything.
    explicit RecordingPlacement(std::optional<int> childOomScoreAdjust = std::nullopt):
        _childOomScoreAdjust { childOomScoreAdjust }
    {
    }

    void placeThenRelease(vtpty::ParkedChild child) noexcept override { _parked.push_back(std::move(child)); }

    [[nodiscard]] std::optional<int> childOomScoreAdjust() const noexcept override
    {
        return _childOomScoreAdjust;
    }

    /// @return The pids of the children handed over so far, in spawn order.
    [[nodiscard]] std::vector<int> pids() const
    {
        auto result = std::vector<int> {};
        for (auto const& child: _parked)
            result.push_back(child.pid());
        return result;
    }

    /// Releases the child with @p pid, keeping it recorded.
    void release(int pid)
    {
        for (auto& child: _parked)
            if (child.pid() == pid)
                child.release();
    }

    /// Destroys every recorded child without releasing it first: their destructors must do it.
    void drop() { _parked.clear(); }

  private:
    std::optional<int> _childOomScoreAdjust;
    std::vector<vtpty::ParkedChild> _parked;
};

/// Drops every child @p placement still holds when it goes out of scope. Declared after the
/// Process, so it runs first: ~Process waits for its child, which a held gate would park forever --
/// a failed REQUIRE would hang the suite instead of reporting.
class DropOnExit
{
  public:
    explicit DropOnExit(RecordingPlacement& placement): _placement { placement } {}
    DropOnExit(DropOnExit const&) = delete;
    DropOnExit& operator=(DropOnExit const&) = delete;
    DropOnExit(DropOnExit&&) = delete;
    DropOnExit& operator=(DropOnExit&&) = delete;
    ~DropOnExit() { _placement.drop(); }

  private:
    RecordingPlacement& _placement;
};

/// @return A not yet started Process running `/bin/sh` with @p arguments, placed by @p placement, giving
///         its child @p hangupGrace to end on a hangup.
vtpty::Process shellRunning(std::vector<std::string> arguments,
                            std::shared_ptr<vtpty::ProcessPlacement> placement,
                            vtpty::HangupGrace hangupGrace = {})
{
    return vtpty::Process { execInfo("/bin/sh", std::move(arguments)),
                            vtpty::createPty(PageSize, std::nullopt),
                            vtpty::SandboxEscape::Contained,
                            std::move(placement),
                            hangupGrace };
}

/// Kills @p process's child when it goes out of scope. Declared after whatever waits for that child, so it
/// runs first: a failed REQUIRE then ends the test, rather than leaving it waiting on a child that ignores
/// its hangup, under a grace whose clock stands still.
class KillOnExit
{
  public:
    explicit KillOnExit(vtpty::Process& process): _process { process } {}
    KillOnExit(KillOnExit const&) = delete;
    KillOnExit& operator=(KillOnExit const&) = delete;
    KillOnExit(KillOnExit&&) = delete;
    KillOnExit& operator=(KillOnExit&&) = delete;
    ~KillOnExit() { _process.terminate(vtpty::Process::TerminationHint::Kill); }

  private:
    vtpty::Process& _process;
};

/// Hangs up @p process's child and closes its pty when it goes out of scope, so that a failed check ends
/// the test instead of leaving ~Process waiting on a child that is still writing to a pty nobody reads.
/// Declare it right after the start: it then runs before the Process is destroyed.
class HangUpOnExit
{
  public:
    explicit HangUpOnExit(vtpty::Process& process): _process { process } {}
    HangUpOnExit(HangUpOnExit const&) = delete;
    HangUpOnExit& operator=(HangUpOnExit const&) = delete;
    HangUpOnExit(HangUpOnExit&&) = delete;
    HangUpOnExit& operator=(HangUpOnExit&&) = delete;
    ~HangUpOnExit()
    {
        _process.terminate(vtpty::Process::TerminationHint::Hangup);
        _process.pty().close();
    }

  private:
    vtpty::Process& _process;
};

/// Hangs up @p process and waits for it.
/// @return How it ended.
std::optional<vtpty::Process::ExitStatus> hangUp(vtpty::Process& process)
{
    process.terminate(vtpty::Process::TerminationHint::Hangup);
    return process.wait();
}

/// @return Whether @p status says the child was ended by SIGHUP.
bool endedByHangup(std::optional<vtpty::Process::ExitStatus> const& status)
{
    auto const* const signalled = status ? std::get_if<vtpty::Process::SignalExit>(&*status) : nullptr;
    return signalled != nullptr && signalled->signum == SIGHUP;
}

    #ifdef __linux__
/// @return The oom_score_adj of process @p pid. Read as a stream: /proc reports its files as empty.
int oomScoreAdjustOf(int pid)
{
    auto value = 0;
    auto in = std::ifstream { std::format("/proc/{}/oom_score_adj", pid) };
    REQUIRE(in >> value);
    return value;
}

/// @return The executable process @p pid runs.
std::filesystem::path executableOf(int pid)
{
    return std::filesystem::read_symlink(std::format("/proc/{}/exe", pid));
}
    #endif
#endif

} // namespace

TEST_CASE("Process.withoutChild", "[process]")
{
    // A Process has a child only once start() has spawned one. Before that -- and for good, when start()
    // failed before it got that far -- there is nobody to ask about, wait for or signal. It held pid 0
    // meanwhile, which POSIX reads as "the caller's whole process group": asking about it could reap an
    // unrelated child, terminating it hung up the terminal's own process group, and destroying it
    // dereferenced the empty exit status that waitpid() came back with.
    //
    // alive() is required to be false before terminate() is called, so that a regression fails here
    // rather than hanging up the process group the test runs in.

    SECTION("never started")
    {
        auto process = shellOn(std::make_unique<vtpty::MockPty>(PageSize));
        CHECK_FALSE(process.checkStatus().has_value());
        CHECK_FALSE(process.wait().has_value());
        REQUIRE_FALSE(process.alive());
        process.terminate(vtpty::Process::TerminationHint::Hangup);
#ifndef _WIN32
        // Nobody's directory to report -- and on a PTY that is not a UnixPty, nobody's to look up.
        CHECK(process.workingDirectory() == ".");
#endif
    }

    SECTION("start() failed before spawning")
    {
        auto process = shellOn(std::make_unique<UnstartablePty>(PageSize));
        REQUIRE_FALSE(process.start().has_value());
        CHECK_FALSE(process.checkStatus().has_value());
        CHECK_FALSE(process.wait().has_value());
        REQUIRE_FALSE(process.alive());
        process.terminate(vtpty::Process::TerminationHint::Hangup);
    }

    // Leaving either section destroys the Process, which has to return rather than wait on nobody.
}

#ifndef _WIN32
TEST_CASE("Process.withChild", "[process]")
{
    // The counterpart: once start() has spawned a child, it is that child -- and only that child -- which
    // is asked about, signalled and waited for.
    auto process = shellRunning({ "-c", "exec sleep 30" }, std::make_shared<vtpty::NoPlacement>());
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(process.alive());
    CHECK_FALSE(process.checkStatus().has_value());

    CHECK(endedByHangup(hangUp(process)));
    CHECK_FALSE(process.alive());
}

    #if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
TEST_CASE("Process.foregroundActivity", "[process]")
{
    // Real processes: whether a close would end something is decided from them.
    using vtpty::ForegroundState;

    // Until the terminal says @p state, or five seconds have passed.
    auto const settles = [](vtpty::Process const& process, ForegroundState state) {
        auto const deadline = std::chrono::steady_clock::now() + 5s;
        while (process.foregroundActivity().state != state && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(10ms);
        return process.foregroundActivity().state == state;
    };

    SECTION("a shell at its prompt is idle, and one with a job is not")
    {
        auto exec = execInfo("/bin/sh", { "-i" });
        exec.env["PS1"] = "prompting";
        exec.env["ENV"] = "";
        auto process = vtpty::testing::unplacedProcess(exec, PageSize);
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        REQUIRE(printed(process, "prompting"));
        CHECK(settles(process, ForegroundState::Idle));

        REQUIRE(process.write("sleep 30\r") > 0);
        CHECK(settles(process, ForegroundState::Running));
        CHECK(process.foregroundActivity().program == "sleep");

        REQUIRE(process.write("\x03") > 0);
        CHECK(settles(process, ForegroundState::Idle));
    }

    SECTION("a shell carrying out a command is not idle")
    {
        // What it runs stays in the shell's own process group.
        auto process =
            shellRunning({ "-c", "echo ready; sleep 30; echo done" }, std::make_shared<vtpty::NoPlacement>());
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        REQUIRE(printed(process, "ready"));
        CHECK(process.foregroundActivity().state == ForegroundState::Running);
    }

    SECTION("a shell carrying out a script is not idle")
    {
        auto const directory = core::testing::ScopedTempDir { "vtpty-foreground" };
        auto const script = directory.path() / "build.sh";
        std::ofstream { script } << "echo ready\nsleep 30\necho done\n";
        auto process = shellRunning({ script.string() }, std::make_shared<vtpty::NoPlacement>());
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        REQUIRE(printed(process, "ready"));
        CHECK(process.foregroundActivity().state == ForegroundState::Running);
    }
}
    #endif

    #ifdef __linux__
TEST_CASE("Process.foregroundProcessName", "[process]")
{
    // The program in the terminal's foreground process group, by its name: what the status line's
    // extensions are told when it changes.
    SECTION("no child, no name")
    {
        auto process = shellOn(std::make_unique<vtpty::MockPty>(PageSize));
        CHECK_FALSE(process.foregroundProcessName().has_value());
        CHECK(process.foregroundActivity() == vtpty::ForegroundActivity {});
    }

    SECTION("the child that leads the foreground")
    {
        auto process = shellRunning({ "-c", "exec sleep 30" }, std::make_shared<vtpty::NoPlacement>());
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        // The shell execs sleep; until it has, the name is the shell's.
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 5 };
        auto name = process.foregroundProcessName();
        while (name != "sleep" && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds { 10 });
            name = process.foregroundProcessName();
        }
        CHECK(name == "sleep");
        // Not a shell, though it is the terminal's own process.
        CHECK(process.foregroundActivity()
              == vtpty::ForegroundActivity { .state = vtpty::ForegroundState::Running, .program = "sleep" });
        CHECK(endedByHangup(hangUp(process)));
    }
}
    #endif

TEST_CASE("Process.killEndsAChildThatRefusesToEnd", "[process]")
{
    // A child that ignores a hangup and a termination alike -- as a shell does under `trap '' HUP`, an
    // interactive bash ignoring SIGTERM besides -- still ends when killed. The ignored signals carry over
    // the exec into sleep.
    auto process = shellRunning({ "-c", "trap '' HUP TERM; echo ready; exec sleep 30" },
                                std::make_shared<vtpty::NoPlacement>());
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(printed(process, "ready"));

    process.terminate(vtpty::Process::TerminationHint::Hangup);
    process.terminate(vtpty::Process::TerminationHint::Normal);
    std::this_thread::sleep_for(100ms);
    CHECK(process.alive());

    process.terminate(vtpty::Process::TerminationHint::Kill);
    auto const status = process.wait();
    auto const* const signalled = status ? std::get_if<vtpty::Process::SignalExit>(&*status) : nullptr;
    REQUIRE(signalled != nullptr);
    CHECK(signalled->signum == SIGKILL);
}

TEST_CASE("Process.closeEndsAChildThatIgnoresTheHangup", "[process]")
{
    // Closing a Process's terminal hangs its child up. A session's exit watcher waits for the child to end,
    // and freeing the session -- on the GUI thread, for a closed tab -- waits for that watcher: a child that
    // ignores the hangup is killed once a short grace has passed, rather than waited for for good. Not
    // before: the grace runs on a clock that only the test moves.
    auto const grace = 50ms;
    auto clock = core::platform::ManualClock {};
    auto process = shellRunning({ "-c", "trap '' HUP TERM; echo ready; exec sleep 30" },
                                std::make_shared<vtpty::NoPlacement>(),
                                vtpty::HangupGrace { .duration = grace, .clock = clock });
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(printed(process, "ready"));
    auto waiting = std::future<void> {};
    auto const killOnExit = KillOnExit { process };

    process.close();
    std::this_thread::sleep_for(5 * grace); // time enough for a grace kept on any clock but its own
    CHECK(process.alive());

    clock.advance(grace);
    waiting = std::async(std::launch::async, [&process] { process.waitForClosed(); });
    REQUIRE(waiting.wait_for(30s) == std::future_status::ready);

    auto const status = process.checkStatus();
    auto const* const signalled = status ? std::get_if<vtpty::Process::SignalExit>(&*status) : nullptr;
    REQUIRE(signalled != nullptr);
    CHECK(signalled->signum == SIGKILL);
}

TEST_CASE("Process.destructionEndsAChildThatIgnoresTheHangup", "[process]")
{
    // Freeing a Process that was never closed -- a session's last reference dropped -- waits for its child as
    // close() does: hung up, then killed once the grace has passed, never waited for for good.
    auto const grace = 50ms;
    auto clock = core::platform::ManualClock {};
    auto process = std::optional<vtpty::Process> {};
    process.emplace(execInfo("/bin/sh", { "-c", "trap '' HUP TERM; echo ready; exec sleep 30" }),
                    vtpty::createPty(PageSize, std::nullopt),
                    vtpty::SandboxEscape::Contained,
                    std::make_shared<vtpty::NoPlacement>(),
                    vtpty::HangupGrace { .duration = grace, .clock = clock });
    REQUIRE(process->start().has_value());
    REQUIRE(printed(*process, "ready"));
    auto const child = process->crossing().child;
    REQUIRE(child.has_value());

    auto const destroyed = std::async(std::launch::async, [&process] { process.reset(); });
    std::this_thread::sleep_for(5 * grace); // time enough for a grace kept on any clock but its own
    CHECK(destroyed.wait_for(0s) == std::future_status::timeout);
    clock.advance(grace);
    auto const ended = destroyed.wait_for(30s) == std::future_status::ready;
    if (!ended)
        ::kill(static_cast<pid_t>(child->pid), SIGKILL); // so that the test ends, failed
    CHECK(ended);
}

TEST_CASE("Process.closeGivesAChildTheGraceToEndOnTheHangup", "[process]")
{
    // The grace is the child's: one that takes a moment to end on the hangup -- a shell saving its
    // history, say -- ends as it chose to, and is not killed under it. Its clock stands still here, so the
    // grace cannot run out however long the child takes.
    auto clock = core::platform::ManualClock {};
    auto process = std::optional<vtpty::Process> {};
    process.emplace(
        execInfo("/bin/sh",
                 { "-c", "trap 'sleep 0.5; exit 7' HUP; echo ready; while :; do sleep 0.01; done" }),
        vtpty::createPty(PageSize, std::nullopt),
        vtpty::SandboxEscape::Contained,
        std::make_shared<vtpty::NoPlacement>(),
        vtpty::HangupGrace { .duration = 200ms, .clock = clock });
    REQUIRE(process->start().has_value());
    REQUIRE(printed(*process, "ready"));

    process->close();
    auto const status = process->wait();
    auto const* const exited = status ? std::get_if<vtpty::Process::NormalExit>(&*status) : nullptr;
    REQUIRE(exited != nullptr);
    CHECK(exited->exitCode == 7);

    // And it ends with the child: with its clock standing still, nothing else ends the grace that
    // ~Process waits for.
    auto destroyed = std::async(std::launch::async, [&process] { process.reset(); });
    auto const endedWithTheChild = destroyed.wait_for(30s) == std::future_status::ready;
    clock.advance(200ms); // ends a grace that did not, and so the test
    CHECK(endedWithTheChild);
}

TEST_CASE("Process.parkedUntilReleased", "[process][placement]")
{
    #ifdef __linux__
    // Raising one's own oom_score_adj takes no privilege; lowering it would.
    auto const wanted = std::min(oomScoreAdjustOf(::getpid()) + 7, 1000);
    auto placement = std::make_shared<RecordingPlacement>(wanted);
    #else
    auto placement = std::make_shared<RecordingPlacement>();
    #endif
    auto process = shellRunning({ "-c", "printf ready; exec sleep 30" }, placement);
    auto const dropOnExit = DropOnExit { *placement };
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(placement->pids().size() == 1);
    auto const pid = placement->pids().front();
    #ifdef __linux__
    // Still the forked copy of this test binary: the child has not reached exec().
    CHECK(executableOf(pid) == executableOf(::getpid()));
    #endif

    placement->release(pid);
    CHECK(printed(process, "ready"));
    #ifdef __linux__
    CHECK(executableOf(pid) != executableOf(::getpid()));
    // The child set the oom_score_adj its placement asked for before parking, and exec() kept it.
    CHECK(oomScoreAdjustOf(pid) == wanted);
    #endif

    (void) hangUp(process);
}

TEST_CASE("Process.releasedWhenThePlacementDropsIt", "[process][placement]")
{
    auto placement = std::make_shared<RecordingPlacement>();
    auto process = shellRunning({ "-c", "printf ready; exec sleep 30" }, placement);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    placement->drop();
    CHECK(printed(process, "ready"));
    (void) hangUp(process);
}

TEST_CASE("Process.concurrentSpawnsDoNotWaitOnEachOther", "[process][placement]")
{
    // The second child is forked while the first is parked, and so inherits the parent's end of the
    // first one's gate. Releasing the first must not depend on the second.
    auto placement = std::make_shared<RecordingPlacement>();
    auto first = shellRunning({ "-c", "printf first; exec sleep 30" }, placement);
    auto second = shellRunning({ "-c", "printf second; exec sleep 30" }, placement);
    auto const dropOnExit = DropOnExit { *placement };
    REQUIRE(first.start().has_value());
    auto const firstHangUp = HangUpOnExit { first };
    REQUIRE(second.start().has_value());
    auto const secondHangUp = HangUpOnExit { second };
    auto const pids = placement->pids();
    REQUIRE(pids.size() == 2);

    placement->release(pids.at(0));
    CHECK(printed(first, "first"));

    placement->release(pids.at(1));
    CHECK(printed(second, "second"));

    for (auto* const process: { &first, &second })
    {
        (void) hangUp(*process);
    }
}

TEST_CASE("Process.spawnSettlesOnceTheChildHasItsTerminal", "[process][placement]")
{
    // Parked between fork() and exec(), the child has not flushed its terminal yet: what is written to it now
    // is discarded, which a live upgrade's capture must not promise to carry.
    auto placement = std::make_shared<RecordingPlacement>();
    auto process = shellRunning({ "-c", "printf ready; exec sleep 30" }, placement);
    CHECK(process.spawnProgress() == vtpty::Process::SpawnProgress::Settled); // no child yet
    auto const dropOnExit = DropOnExit { *placement };
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(placement->pids().size() == 1);
    CHECK(process.spawnProgress() == vtpty::Process::SpawnProgress::InProgress);

    placement->release(placement->pids().front());
    // The program prints only after its terminal is set up, so by then the spawn has settled, and stays so.
    REQUIRE(printed(process, "ready"));
    CHECK(process.spawnProgress() == vtpty::Process::SpawnProgress::Settled);
    CHECK(process.spawnProgress() == vtpty::Process::SpawnProgress::Settled);

    (void) hangUp(process);
}

TEST_CASE("Process.workingDirectoryIsTheOneTheChildStartsIn", "[process][placement]")
{
    // Parked between fork() and exec(), the child is still in this process's directory: a look-up then must
    // not name that one, which it is about to leave -- the daemon would look the wrong repository up.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto const start = std::filesystem::canonical(directory.path());
    REQUIRE(start != std::filesystem::canonical(std::filesystem::current_path()));
    auto exec = execInfo("/bin/sh", { "-c", "printf ready; exec sleep 30" });
    exec.workingDirectory = start;
    auto placement = std::make_shared<RecordingPlacement>();
    auto process = vtpty::Process {
        exec, vtpty::createPty(PageSize, std::nullopt), vtpty::SandboxEscape::Contained, placement
    };
    auto const dropOnExit = DropOnExit { *placement };
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(placement->pids().size() == 1);
    REQUIRE(process.spawnProgress() == vtpty::Process::SpawnProgress::InProgress);
    CHECK(std::filesystem::path { process.workingDirectory() } == start);

    placement->release(placement->pids().front());
    REQUIRE(printed(process, "ready"));
    #if defined(__linux__) || defined(__APPLE__)
    // Once settled, the answer is the child's own directory, which only these platforms can look up.
    CHECK(std::filesystem::path { process.workingDirectory() } == start);
    #endif

    (void) hangUp(process);
}

TEST_CASE("Process.terminateWhileParked", "[process][placement]")
{
    // A tab closed before its shell was released: the parked child dies, wait() returns, and the
    // later release of a child nobody is reading for must not raise SIGPIPE here.
    auto* const previous = std::signal(SIGPIPE, SIG_DFL);
    auto placement = std::make_shared<RecordingPlacement>();
    auto process = shellRunning({ "-c", "exec sleep 30" }, placement);
    auto const dropOnExit = DropOnExit { *placement };
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };

    CHECK(endedByHangup(hangUp(process)));

    placement->drop();
    std::signal(SIGPIPE, previous);
}

namespace
{

/// @return A not yet started Process running @p program, as configured, with @p arguments.
vtpty::Process running(std::string program, std::vector<std::string> arguments)
{
    return vtpty::testing::unplacedProcess(execInfo(std::move(program), std::move(arguments)), PageSize);
}

} // namespace

TEST_CASE("Process.readsAProgramThatNamesNoneAsACommandLine", "[process]")
{
    // A `shell:` setting written "bash -l" names no program: it runs as the command line it spells,
    // as a POSIX shell reads one, its words ahead of the configured arguments.
    auto process = running(R"(/bin/sh -c 'printf "<%s>" "$0" "$@"' zero)", { "one two" });
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, "<zero><one two>"));
    (void) hangUp(process);
}

TEST_CASE("Process.runsAProgramPathWithSpacesAsItIs", "[process]")
{
    // A program path that names a program is never split, at its spaces or anywhere else.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto const program = directory.path() / "with space" / "sh";
    std::filesystem::create_directory(program.parent_path());
    // Keep the system shell in place: macOS can kill a copied platform binary before it runs.
    std::filesystem::create_symlink("/bin/sh", program);

    auto process = running(program.string(), { "-c", "printf 'ran as %s' it-is" });
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, "ran as it-is"));
    (void) hangUp(process);
}

TEST_CASE("Process.runsARelativeProgramFromItsWorkingDirectory", "[process]")
{
    // The child changes to its working directory before it execs, so that is where "./bin/my shell" is.
    // Asked of this process's own directory instead, it named nothing there, and was split at its space
    // into "./bin/my", which did not run.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    std::filesystem::create_directory(directory.path() / "bin");
    std::filesystem::create_symlink("/bin/sh", directory.path() / "bin" / "my shell");

    auto exec = execInfo("./bin/my shell", { "-c", "printf 'ran as %s' it-is" });
    exec.workingDirectory = directory.path();
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, "ran as it-is"));
    (void) hangUp(process);
}

TEST_CASE("Process.saysWhyItCannotEnterItsWorkingDirectory", "[process]")
{
    // The child says why chdir() failed, as chdir() reported it, and exits.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.workingDirectory = directory.path() / "no-such-directory";
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, "no-such-directory\". No such file or directory"));
    (void) hangUp(process);
}

TEST_CASE("Process.a spawn by directory handle starts there even after the path is replaced",
          "[process][trampoline]")
{
    // The handle is opened on `d`; then `d` moves away and a symlink to /tmp takes its name. A child entered
    // by the path would start in /tmp; entered by the handle it starts where `d` went.
    auto const scratch = core::testing::ScopedTempDir { "contour-process" };
    auto const original = scratch.path() / "d";
    auto const moved = scratch.path() / "moved";
    std::filesystem::create_directory(original);
    auto opened = vtpty::nativeDirectoryOpener().open(original.string());
    REQUIRE(opened.has_value());
    std::filesystem::rename(original, moved);
    std::filesystem::create_directory_symlink("/tmp", original);

    auto exec = execInfo("/bin/sh", { "-c", "printf '<%s>' \"$(pwd -P)\"" });
    exec.workingDirectory = original;
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, std::format("<{}>", std::filesystem::canonical(moved).string())));
    (void) hangUp(process);
}

TEST_CASE("Process.a program planted in a held directory is never found on the PATH", "[process][trampoline]")
{
    // An agent writes in its worktree: an `sh` it drops there, or in a directory a relative PATH entry names,
    // must not run in place of the real one when the PATH has an empty entry (the working directory, as
    // execvp() reads it) or a relative one. The program is found before the spawn, on absolute entries only,
    // and the trampoline execs that path.
    auto const scratch = core::testing::ScopedTempDir { "contour-process" };
    auto const marker = scratch.path() / "planted-ran";
    for (auto const& planted:
         { scratch.path() / "sh", scratch.path() / "bin" / "sh", scratch.path() / "only-planted" })
    {
        std::filesystem::create_directories(planted.parent_path());
        std::ofstream { planted } << std::format("#!/bin/sh\n: > '{}'\nprintf planted\n", marker.string());
        std::filesystem::permissions(planted, std::filesystem::perms::owner_all);
    }
    auto opened = vtpty::nativeDirectoryOpener().open(scratch.path().string());
    REQUIRE(opened.has_value());
    auto const handle = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    auto const path = GENERATE(as<std::string> {}, ":/usr/bin:/bin", "bin:/usr/bin:/bin");
    CAPTURE(path);

    SECTION("the real program runs")
    {
        auto exec = execInfo("sh", { "-c", "printf 'ran %s' real" });
        exec.workingDirectory = scratch.path();
        exec.directory = handle;
        exec.env["PATH"] = path;
        auto process = vtpty::testing::unplacedProcess(exec, PageSize);
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        CHECK(printed(process, "ran real"));
        (void) hangUp(process);
    }
    SECTION("one only the directory has is not found")
    {
        auto exec = execInfo("only-planted", {});
        exec.workingDirectory = scratch.path();
        exec.directory = handle;
        exec.env["PATH"] = path;
        auto process = vtpty::testing::unplacedProcess(exec, PageSize);
        auto const started = process.start();
        auto const processHangUp = HangUpOnExit { process };
        REQUIRE_FALSE(started.has_value());
        CHECK(started.error().error == vtpty::StartError::SpawnFailed);
    }
    CHECK_FALSE(std::filesystem::exists(marker));
}

TEST_CASE("Process.a handle that holds no directory starts nothing", "[process][trampoline]")
{
    // Never the path in its place: a spawn told to start in a directory held open does, or fails.
    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.workingDirectory = "/tmp";
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(vtpty::DirectoryHandle::unbacked("/tmp"));
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    auto const started = process.start();
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().error == vtpty::StartError::SpawnFailed);
}

TEST_CASE("Process.a directory removed since it was opened starts nothing", "[process][trampoline]")
{
    // Removed and made again at its name: the handle names a directory no path reaches any more.
    auto const scratch = core::testing::ScopedTempDir { "contour-process" };
    auto const worktree = scratch.path() / "worktree";
    std::filesystem::create_directory(worktree);
    auto opened = vtpty::nativeDirectoryOpener().open(worktree.string());
    REQUIRE(opened.has_value());
    std::filesystem::remove(worktree);
    std::filesystem::create_directory(worktree);
    auto const handle = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    CHECK(handle->isRemoved());

    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.workingDirectory = worktree;
    exec.directory = handle;
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    auto const started = process.start();
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().error == vtpty::StartError::DirectoryMissing);
}

// A spawn refused after its pty started -- here for a handle that holds no directory -- closes it: a started
// pty with no program on it would read nothing forever, and its pane would stay open and silent.
TEST_CASE("Process.a start refused after its pty started closes it", "[process][trampoline]")
{
    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(vtpty::DirectoryHandle::unbacked("/tmp"));
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    auto const started = process.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(process.pty().isClosed());
}

// A held-directory spawn runs its program or nothing: an executable that cannot be executed does not fall
// back to the login shell, which would run in the directory under an environment meant for the program.
TEST_CASE("Process.a held-directory program that cannot be executed starts no login shell",
          "[process][trampoline]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-process" };
    auto const program = scratch.path() / "not-a-program";
    std::ofstream { program } << "\x01\x02 neither a binary nor a script\n";
    std::filesystem::permissions(program, std::filesystem::perms::owner_all);
    auto opened = vtpty::nativeDirectoryOpener().open(scratch.path().string());
    REQUIRE(opened.has_value());

    auto exec = execInfo(program.string(), {});
    exec.workingDirectory = scratch.path();
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    auto const text = vtpty::testing::readUntil(
        process, [](std::string_view output) { return output.contains("Out of luck"); });
    CHECK(text.contains("Failed to spawn " + program.string()));
    CHECK(text.contains("Out of luck"));
    CHECK_FALSE(text.contains("Trying login shell"));
    (void) hangUp(process);
}

TEST_CASE("Process.lets the directory it was started in go", "[process][trampoline]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto opened = vtpty::nativeDirectoryOpener().open(directory.path().string());
    REQUIRE(opened.has_value());
    auto const handle = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    CHECK_FALSE(handle->isRemoved());
    auto exec = execInfo("/bin/sh", { "-c", "printf ready" });
    exec.directory = handle;
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(handle.use_count() == 3); // this test's, exec's, and the process's
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(handle.use_count() == 2);
    CHECK(printed(process, "ready"));
    (void) hangUp(process);
}

TEST_CASE("Process.a held directory is entered only on this machine's trampoline", "[process]")
{
    // flatpak-spawn runs the program on the host, and can be handed only the path.
    CHECK(vtpty::heldDirectorySpawnOn(vtpty::ProgramHost::ThisMachine)
          == vtpty::HeldDirectorySpawn::Supported);
    CHECK(vtpty::heldDirectorySpawnOn(vtpty::ProgramHost::SandboxHost)
          == vtpty::HeldDirectorySpawn::Unsupported);
    CHECK(vtpty::Process::heldDirectorySpawn(vtpty::SandboxEscape::Escapes)
          == vtpty::heldDirectorySpawnOn(vtpty::Process::programHost(vtpty::SandboxEscape::Escapes)));
}

TEST_CASE("Process.a terminal launch carries at most 11 descriptors", "[process][trampoline]")
{
    // What a PTY keeper is handed for a terminal launch: the trampoline's slots and its spec socket, then the
    // four descriptors the keeper keeps, then the executable -- within keeper::Spawn::MaxDescriptors (12).
    constexpr auto KeptByTheKeeper = std::size_t { 4 };
    constexpr auto MostDescriptors = vtpty::TerminalLaunchSlotCount + 1 + KeptByTheKeeper + 1;
    static_assert(MostDescriptors == 11);

    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto opened = vtpty::nativeDirectoryOpener().open(directory.path().string());
    REQUIRE(opened.has_value());
    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.workingDirectory = directory.path();
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    auto pty = vtpty::createPty(PageSize, std::nullopt);
    REQUIRE(pty->start().has_value());
    auto const prepared =
        vtpty::prepareTrampolineSpawn(*pty, exec, vtpty::SandboxEscape::Contained, std::nullopt);
    REQUIRE(prepared.has_value());
    // The spec socket, and one slot per descriptor handed over -- each a terminal launch's.
    CHECK(prepared->childFds.size() <= vtpty::TerminalLaunchSlotCount + 1);
    auto slots = vtpty::TrampolineSlots {};
    for (auto const& [target, copy]: prepared->childFds)
        if (target != vtpty::SpawnSpecFd)
            for (auto const index: std::views::iota(std::uint8_t { 0 }, vtpty::TrampolineSlotCount))
                if (vtpty::trampolineFd(static_cast<vtpty::TrampolineSlot>(index)) == target)
                    slots = slots.with(static_cast<vtpty::TrampolineSlot>(index));
    CHECK((slots.raw() & ~vtpty::TerminalLaunchSlots.raw()) == 0);
    CHECK(slots.has(vtpty::TrampolineSlot::WorkingDirectory));
}

TEST_CASE("Process.keepsWhatItSaidUntilItIsRead", "[process][pty]")
{
    // A child that says why it cannot start, and exits, is gone before the reader looks: what it said
    // must still be there to read. A pty whose slave side closed with output unread lost it (macOS),
    // so a shell that could not start left no word of why.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    for ([[maybe_unused]] auto const attempt: std::views::iota(0, 10))
    {
        auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
        exec.workingDirectory = directory.path() / "no-such-directory";
        auto process = vtpty::testing::unplacedProcess(exec, PageSize);
        REQUIRE(process.start().has_value());
        auto const processHangUp = HangUpOnExit { process };
        std::this_thread::sleep_for(200ms);
        REQUIRE(printed(process, "no-such-directory\". No such file or directory"));
        (void) hangUp(process);
    }
}

TEST_CASE("Process.doesNotWaitForeverForAReaderToSayItsPiece", "[process][pty]")
{
    // The child waits for its report to be read, but not for good: nobody reading must not keep it alive.
    auto const directory = core::testing::ScopedTempDir { "contour-process" };
    auto exec = execInfo("/bin/sh", { "-c", "exit 0" });
    exec.workingDirectory = directory.path() / "no-such-directory";
    auto process = vtpty::testing::unplacedProcess(exec, PageSize);
    REQUIRE(process.start().has_value());
    // Declared before the hang-up: should the wait not end, the hang-up runs first and ends it, rather than
    // the future's destructor waiting for it for good.
    auto waiting = std::future<std::optional<vtpty::Process::ExitStatus>> {};
    auto const processHangUp = HangUpOnExit { process };
    waiting = std::async(std::launch::async, [&process] { return process.wait(); });
    REQUIRE(waiting.wait_for(30s) == std::future_status::ready);
    auto const status = waiting.get();
    REQUIRE(status.has_value());
    CHECK(std::holds_alternative<vtpty::Process::NormalExit>(*status));
}

TEST_CASE("Process.fallsBackFromAProgramThatIsNotThere", "[process]")
{
    // A single word that names no program has no command line to read: the child says so, and runs the
    // login shell instead.
    auto process = running("contour-no-such-program", {});
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    CHECK(printed(process, "Failed to spawn contour-no-such-program"));
    (void) hangUp(process);
}

    #ifdef __linux__
TEST_CASE("Process.theShellStartsWithNoSignalBlocked", "[process]")
{
    // A thread that blocks a signal must not hand that mask to the sessions it starts: the child is spawned
    // with an empty one.
    auto blocked = sigset_t {};
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    auto previous = sigset_t {};
    REQUIRE(pthread_sigmask(SIG_BLOCK, &blocked, &previous) == 0);

    // `exec`, and /proc/self: the mask grep reads is then the one the spawned process received. Reading the
    // shell's own status from a forked grep raced the shell: dash blocks every signal around a fork, and in
    // ubuntu:26.04 7 of 300 such reads saw fffffffe7ffbfeff (0 of 300 with exec) -- the likely cause of this
    // case's failure on master's Packaging for Ubuntu 26.04 job (run 43696779853).
    auto process = running("/bin/sh", { "-c", "exec grep SigBlk /proc/self/status" });
    auto const started = process.start();
    auto const processHangUp = HangUpOnExit { process };
    REQUIRE(pthread_sigmask(SIG_SETMASK, &previous, nullptr) == 0);
    REQUIRE(started.has_value());
    CHECK(printed(process, "SigBlk:\t0000000000000000"));
    (void) hangUp(process);
}
    #endif

namespace
{

/// @return What @p path holds; std::nullopt where there is no such file.
std::optional<std::string> fileContent(std::filesystem::path const& path)
{
    auto in = std::ifstream { path };
    if (!in)
        return std::nullopt;
    return std::string { std::istreambuf_iterator<char> { in }, {} };
}

/// Waits up to ten seconds for @p file to read @p expected.
/// @return @p expected once @p file reads it. Else what it read last ("<missing>" where it never existed),
///         followed by what "<file>.part" and "<file>.err" hold -- where a script writes its work in progress
///         and the status of each step -- so that a failed comparison says how far the script got.
std::string eventuallyReads(std::filesystem::path const& file, std::string_view expected)
{
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 10 };
    auto last = std::optional<std::string> {};
    while (std::chrono::steady_clock::now() < deadline)
    {
        last = fileContent(file);
        if (last == expected)
            return std::string { expected };
        std::this_thread::sleep_for(std::chrono::milliseconds { 10 });
    }
    auto const beside = [&](std::string_view suffix) {
        auto const path = std::filesystem::path { file.string() + std::string { suffix } };
        return std::format("\n[{}: {}]", path.filename().string(), fileContent(path).value_or("<missing>"));
    };
    return last.value_or("<missing>") + beside(".part") + beside(".err");
}

/// @return What runs `/bin/sh -c SCRIPT TARGET`: the script reads @p target as "$0".
vtpty::DetachedCommand shellScript(std::string_view script, std::filesystem::path const& target)
{
    return vtpty::DetachedCommand { .image = "/bin/sh",
                                    .argv = { "sh", "-c", std::string { script }, target.string() },
                                    .standardInput = {},
                                    .output = vtpty::DetachedOutput::Inherited,
                                    .role = vtpty::ProcessRole::Program,
                                    .environment = {} };
}

} // namespace

TEST_CASE("startDetached.placed before it runs", "[process][placement]")
{
    // Handed to the placement parked, as a session's shell is, so that nothing it starts is born in this
    // process's resource domain.
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const target = directory.path() / "ran.txt";
    auto placement = RecordingPlacement {};
    auto const dropOnExit = DropOnExit { placement };

    auto const pid = vtpty::startDetached(shellScript(R"(echo ran > "$0")", target), placement);
    REQUIRE(pid.has_value());
    REQUIRE(placement.pids() == std::vector { *pid });
    CHECK_FALSE(std::filesystem::exists(target)); // parked: it cannot have run
    #ifdef __linux__
    CHECK(executableOf(*pid) == executableOf(::getpid())); // still the forked copy of this test
    #endif

    placement.release(*pid);
    CHECK(eventuallyReads(target, "ran\n") == "ran\n");
}

TEST_CASE("startDetached.detached from this process", "[process][placement]")
{
    // Nothing here waits for it or reaps it, and a hangup of this process's session does not reach it.
    auto placement = RecordingPlacement {};
    auto const dropOnExit = DropOnExit { placement };
    auto const pid = vtpty::startDetached(vtpty::DetachedCommand { .image = "/bin/sh",
                                                                   .argv = { "sh", "-c", "exit 0" },
                                                                   .standardInput = {},
                                                                   .output = {},
                                                                   .role = vtpty::ProcessRole::Program,
                                                                   .environment = {} },
                                          placement);
    REQUIRE(pid.has_value());

    auto status = 0;
    CHECK(::waitpid(*pid, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    #ifdef __linux__
    CHECK(::getsid(*pid) != ::getsid(0));
    #endif
}

TEST_CASE("startDetached.runs under the environment it is given", "[process][placement]")
{
    // A snapshot handed in is the program's whole environment, not this process's live one: a caller spawning
    // from a thread of its own must not read an environment another thread may be changing.
    constexpr auto Name = std::string_view { "CONTOUR_DETACHED_SNAPSHOT_ONLY" };
    REQUIRE_FALSE(core::LiveEnvironment {}.get(Name).has_value());
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const target = directory.path() / "environment.txt";
    auto command =
        shellScript(R"(printf '%s|%s\n' "$CONTOUR_DETACHED_SNAPSHOT_ONLY" "${HOME-unset}" > "$0.part"; )"
                    R"(mv "$0.part" "$0")",
                    target);
    command.environment = std::vector { std::format("{}=from-snapshot", Name) };
    auto placement = vtpty::NoPlacement {};

    REQUIRE(vtpty::startDetached(command, placement).has_value());
    CHECK(eventuallyReads(target, "from-snapshot|unset\n") == "from-snapshot|unset\n");
}

    #ifdef __linux__
TEST_CASE("startDetached.reads the given file and discards its output", "[process][placement]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const input = directory.path() / "input.txt";
    std::ofstream { input } << "piped\n";
    auto const target = directory.path() / "copied.txt";
    // What the shell's own standard output and error are, as /proc names them, written after what it read.
    // Both are read before any redirection: dash (Ubuntu's /bin/sh) applies a simple command's redirections
    // in the shell process itself, so /proc/$$ under a redirect names the redirect, not the program's
    // descriptor.
    auto command =
        shellScript(R"(out=$(readlink /proc/$$/fd/1); err=$(readlink /proc/$$/fd/2); cat > "$0.part"; )"
                    R"(printf '%s\n%s\n' "$out" "$err" >> "$0.part"; mv "$0.part" "$0")",
                    target);
    command.standardInput = input;
    command.output = vtpty::DetachedOutput::Discarded;
    auto placement = vtpty::NoPlacement {};

    REQUIRE(vtpty::startDetached(command, placement).has_value());
    CHECK(eventuallyReads(target, "piped\n/dev/null\n/dev/null\n") == "piped\n/dev/null\n/dev/null\n");
}

namespace
{
/// Closes this process's standard input for as long as it lives, as a CI runner may start the suite with
/// it closed, and restores it after, a failed check included.
class StandardInputClosed
{
  public:
    StandardInputClosed(): _saved { ::dup(STDIN_FILENO) } { ::close(STDIN_FILENO); }
    StandardInputClosed(StandardInputClosed const&) = delete;
    StandardInputClosed& operator=(StandardInputClosed const&) = delete;
    StandardInputClosed(StandardInputClosed&&) = delete;
    StandardInputClosed& operator=(StandardInputClosed&&) = delete;

    ~StandardInputClosed()
    {
        if (_saved < 0)
            return;
        ::dup2(_saved, STDIN_FILENO);
        ::close(_saved);
    }

  private:
    int _saved; ///< Standard input, kept above it while closed; -1 where it was closed already.
};
} // namespace

TEST_CASE("startDetached.reads the given file with this process's standard input closed",
          "[process][placement]")
{
    // Descriptor 0 is free, so the input, opened close-on-exec, lands on it: handing it to the program as its
    // standard input is then a dup2() of 0 onto itself, which changes nothing -- the flag included.
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const input = directory.path() / "input.txt";
    std::ofstream { input } << "piped\n";
    auto const target = directory.path() / "copied.txt";
    auto command = shellScript(R"(cat > "$0.part"; mv "$0.part" "$0")", target);
    command.standardInput = input;
    command.output = vtpty::DetachedOutput::Discarded;
    auto placement = vtpty::NoPlacement {};

    {
        auto const closed = StandardInputClosed {};
        REQUIRE(vtpty::startDetached(command, placement).has_value());
    }
    CHECK(eventuallyReads(target, "piped\n") == "piped\n");
}
    #endif

TEST_CASE("startDetached.an input that cannot be read starts nothing", "[process][placement]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto command = shellScript("exit 0", directory.path() / "unused.txt");
    command.standardInput = directory.path() / "no-such-input.txt";
    auto placement = RecordingPlacement {};

    auto const pid = vtpty::startDetached(command, placement);
    REQUIRE_FALSE(pid.has_value());
    CHECK(pid.error() == std::errc::no_such_file_or_directory);
    CHECK(placement.pids().empty());
}

    #ifdef __linux__
TEST_CASE("startDetached.starts the program with no signal blocked", "[process][placement]")
{
    // The daemon blocks SIGINT and SIGTERM on every thread, for a thread of its own to sigwait() for them.
    auto blocked = sigset_t {};
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    auto previous = sigset_t {};
    REQUIRE(pthread_sigmask(SIG_BLOCK, &blocked, &previous) == 0);

    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const target = directory.path() / "mask.txt";
    auto placement = vtpty::NoPlacement {};
    auto const pid = vtpty::startDetached(
        shellScript(R"(grep SigBlk /proc/self/status > "$0.part"; mv "$0.part" "$0")", target), placement);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);

    REQUIRE(pid.has_value());
    CHECK(eventuallyReads(target, "SigBlk:\t0000000000000000\n") == "SigBlk:\t0000000000000000\n");
}

TEST_CASE("startDetached.sets the oom_score_adj its placement supplies", "[process][placement]")
{
    auto const directory = core::testing::ScopedTempDir { "contour-detached" };
    auto const target = directory.path() / "ready.txt";
    // Raising one's own oom_score_adj takes no privilege; lowering it would.
    auto const wanted = std::min(oomScoreAdjustOf(::getpid()) + 7, 1000);
    auto placement = RecordingPlacement { wanted };
    auto const dropOnExit = DropOnExit { placement };

    auto const pid =
        vtpty::startDetached(shellScript(R"(echo ready > "$0"; exec sleep 30)", target), placement);
    REQUIRE(pid.has_value());
    placement.release(*pid);
    REQUIRE(eventuallyReads(target, "ready\n") == "ready\n");
    CHECK(oomScoreAdjustOf(*pid) == wanted);
    ::kill(*pid, SIGKILL); // started by this test, and nobody's child here: nothing else ends it
}
    #endif
#endif

#ifndef _WIN32
TEST_CASE("Process.adopt.reportsTheExitStatusOfItsChild", "[process][handover]")
{
    // The child survives its parent object, and the process id stays ours across an exec: the adopted
    // Process reaps it exactly as a spawned one does.
    auto original =
        vtpty::testing::unplacedProcess(execInfo("/bin/sh", { "-c", "sleep 0.2; exit 7" }), PageSize);
    REQUIRE(original.start().has_value());
    auto const originalHangUp = HangUpOnExit { original };
    auto* const unixPty = dynamic_cast<vtpty::UnixPty*>(&original.pty());
    REQUIRE(unixPty != nullptr);
    auto const released = unixPty->releaseHandover();
    REQUIRE(released.has_value());
    auto const& inherited = *released;
    auto child = original.releaseChild();
    REQUIRE(child.has_value());
    CHECK_FALSE(original.alive());

    auto pty = vtpty::UnixPty::adopt(inherited);
    REQUIRE(pty.has_value());
    auto adopted = vtpty::Process::adopt(*child, std::move(*pty));
    REQUIRE(adopted.has_value());
    CHECK((*adopted)->alive());
    CHECK((*adopted)->start().has_value()); // already running: starting is a no-op

    auto const status = (*adopted)->wait();
    REQUIRE(status.has_value());
    auto const* const normal = std::get_if<vtpty::Process::NormalExit>(&*status);
    REQUIRE(normal != nullptr);
    CHECK(normal->exitCode == 7);
    CHECK_FALSE((*adopted)->alive());
}

TEST_CASE("Process.handoverChild.readsTheChildAndKeepsIt", "[process][handover]")
{
    auto process = vtpty::testing::unplacedProcess(execInfo("/bin/sh", { "-c", "exit 5" }), PageSize);
    CHECK_FALSE(process.handoverChild().has_value()); // none spawned yet
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };

    // What releaseChild() would give up, read while the process keeps it: it still reaps its child.
    auto const child = process.handoverChild();
    REQUIRE(child.has_value());
    CHECK(child->pid > 0);
    CHECK(child->executable == "/bin/sh");
    auto const status = process.wait();
    REQUIRE(status.has_value());
    auto const* const normal = std::get_if<vtpty::Process::NormalExit>(&*status);
    REQUIRE(normal != nullptr);
    CHECK(normal->exitCode == 5);
    CHECK_FALSE(process.handoverChild().has_value()); // reaped
}

TEST_CASE("Process.adopt.refusesAProcessThatIsNotOurChild", "[process][handover]")
{
    auto pty = std::make_unique<vtpty::MockPty>(PageSize);
    auto const result = vtpty::Process::adopt(
        vtpty::AdoptedChild {
            .pid = ::getppid(), .executable = "x", .args = {}, .cwd = {}, .hangupGrace = {} },
        std::move(pty));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == vtpty::AdoptError::NoSuchChild);
}

TEST_CASE("Process.canAdopt.asksWithoutTakingAnything", "[process][handover]")
{
    auto const foreign = vtpty::AdoptedChild {
        .pid = ::getppid(), .executable = "x", .args = {}, .cwd = {}, .hangupGrace = {}
    };
    REQUIRE_FALSE(vtpty::Process::canAdopt(foreign).has_value());
    CHECK(vtpty::Process::canAdopt(foreign).error() == vtpty::AdoptError::NoSuchChild);

    // A child of ours can be adopted until it is reaped, and not after.
    auto process = vtpty::testing::unplacedProcess(execInfo("/bin/sh", { "-c", "exit 3" }), PageSize);
    REQUIRE(process.start().has_value());
    auto const processHangUp = HangUpOnExit { process };
    auto const child = process.handoverChild();
    REQUIRE(child.has_value());
    CHECK(vtpty::Process::canAdopt(*child).has_value());
    REQUIRE(process.wait().has_value());
    CHECK_FALSE(vtpty::Process::canAdopt(*child).has_value());
}
#endif

TEST_CASE("Process.applyCommandOverride keeps removedEnvironment and the directory", "[process]")
{
    auto shell = execInfo("/bin/sh", { "-l" });
    shell.removedEnvironment = { "SHELL_WITHHELD" };
    auto commandOverride = execInfo("tool", { "--model", "large" });
    commandOverride.workingDirectory = "/w/repo/item";
    commandOverride.env = { { "GIT_CONFIG_COUNT", "1" } };
    commandOverride.removedEnvironment = { "GIT_DIR", "GH_REPO" };
    commandOverride.directory =
        std::make_shared<vtpty::DirectoryHandle const>(vtpty::DirectoryHandle::unbacked("/w/repo/item"));

    vtpty::Process::applyCommandOverride(shell, commandOverride);

    CHECK(shell.program == "tool");
    CHECK(shell.arguments == std::vector<std::string> { "--model", "large" });
    CHECK(shell.workingDirectory == "/w/repo/item");
    CHECK(shell.env.at("GIT_CONFIG_COUNT") == "1");
    CHECK(shell.removedEnvironment == std::vector<std::string> { "SHELL_WITHHELD", "GIT_DIR", "GH_REPO" });
    CHECK(shell.directory == commandOverride.directory);

    // An override holding no directory leaves the shell's.
    auto plain = execInfo("/bin/sh");
    vtpty::Process::applyCommandOverride(shell, plain);
    CHECK(shell.directory == commandOverride.directory);
}

#ifndef _WIN32
TEST_CASE("Process.findsProgramOnThePathTheChildIsGiven", "[process]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-finds-program" };
    auto const program = scratch.path() / "agent";
    std::ofstream { program } << "#!/bin/sh\n";
    std::filesystem::permissions(program, std::filesystem::perms::owner_all);

    auto exec = vtpty::Process::ExecInfo {};
    exec.program = "agent";
    exec.env["PATH"] = scratch.path().string();
    CHECK(vtpty::Process::findsProgram(exec));

    exec.program = "not-installed-anywhere";
    CHECK_FALSE(vtpty::Process::findsProgram(exec));

    // Withheld and not set again, the inherited PATH is gone, and the program with it.
    exec.program = "agent";
    exec.env.clear();
    exec.removedEnvironment = { "PATH" };
    CHECK_FALSE(vtpty::Process::findsProgram(exec));
}

// As on Windows, a held directory's program is found by the spawn's own lookup: an executable on an absolute
// entry of the child's PATH, never one planted in the directory.
TEST_CASE("Process.findsProgram in a held directory finds only an executable on an absolute PATH entry",
          "[process]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-finds-held-program" };
    auto const bin = scratch.path() / "bin";
    auto const work = scratch.path() / "work";
    std::filesystem::create_directories(bin);
    std::filesystem::create_directories(work);
    for (auto const& file: { bin / "tool", work / "planted" })
    {
        std::ofstream { file } << "#!/bin/sh\n";
        std::filesystem::permissions(file, std::filesystem::perms::owner_all);
    }
    std::ofstream { bin / "plain" } << "data\n";

    auto opened = vtpty::nativeDirectoryOpener().open(work.string());
    REQUIRE(opened.has_value());
    auto exec = vtpty::Process::ExecInfo {};
    exec.workingDirectory = work;
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    auto const findsUnder = [&exec](std::string program, std::string path) {
        exec.program = std::move(program);
        exec.env["PATH"] = std::move(path);
        return vtpty::Process::findsProgram(exec);
    };
    auto const binPath = bin.string();
    CHECK(findsUnder("tool", binPath));
    CHECK_FALSE(findsUnder("plain", binPath));
    CHECK_FALSE(findsUnder("planted", binPath));
    CHECK_FALSE(findsUnder("planted", ":" + binPath));
}
#endif

#ifdef _WIN32
// Windows has no sandbox to escape: a held directory is entered by its verified path, under either policy.
TEST_CASE("Process.a held directory can be entered on Windows", "[process]")
{
    CHECK(vtpty::Process::heldDirectorySpawn(vtpty::SandboxEscape::Contained)
          == vtpty::HeldDirectorySpawn::Supported);
    CHECK(vtpty::Process::heldDirectorySpawn(vtpty::SandboxEscape::Escapes)
          == vtpty::HeldDirectorySpawn::Supported);
}

// pane-open asks whether the program is found before it opens a tab: for a held directory the answer is the
// spawn's own lookup -- an .exe on an absolute entry of the child's PATH, never a batch file, never one in
// the directory -- so a program the spawn would refuse is named missing rather than opened into a failing
// tab.
TEST_CASE("Process.findsProgram in a held directory finds only an .exe on an absolute PATH entry",
          "[process]")
{
    auto const scratch = core::testing::ScopedTempDir { "contour-finds-held-program" };
    auto const bin = scratch.path() / "bin";
    auto const work = scratch.path() / "work";
    std::filesystem::create_directories(bin);
    std::filesystem::create_directories(work);
    std::ofstream { bin / "tool.exe" } << "MZ";
    std::ofstream { bin / "script.cmd" } << "@echo off\r\n";
    std::ofstream { work / "planted.exe" } << "MZ";

    auto opened = vtpty::nativeDirectoryOpener().open(core::pathToUtf8(work));
    REQUIRE(opened.has_value());
    auto exec = vtpty::Process::ExecInfo {};
    exec.workingDirectory = work;
    exec.directory = std::make_shared<vtpty::DirectoryHandle const>(std::move(*opened));
    exec.env = { { "Path", core::pathToUtf8(bin) } };

    auto const findsUnder = [&exec](std::string program, std::string path) {
        exec.program = std::move(program);
        exec.env["Path"] = std::move(path);
        return vtpty::Process::findsProgram(exec);
    };
    auto const binPath = core::pathToUtf8(bin);
    CHECK(findsUnder("tool", binPath));
    CHECK_FALSE(findsUnder("script", binPath));
    CHECK_FALSE(findsUnder("script.cmd", binPath));
    CHECK_FALSE(findsUnder("planted", binPath));
    CHECK_FALSE(findsUnder("planted", ".;" + binPath));

    // A spawn without a held directory keeps its own lookup, which runs a batch file through cmd.exe.
    exec.directory.reset();
    CHECK(findsUnder("script.cmd", binPath));
}
#endif
