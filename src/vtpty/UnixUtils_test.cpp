// SPDX-License-Identifier: Apache-2.0
#include <vtpty/OwnedFd.hpp>
#include <vtpty/ProcessPlacement.hpp>
#include <vtpty/UnixUtils.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <sys/wait.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using vtpty::util::DescriptorSweep;

namespace
{

/// The descriptor a child keeps, below the cut, and those it opens above it.
constexpr auto KeptFd = 50;
constexpr auto Cut = 55;
constexpr auto ClosedFds = std::array { 60, 70 };

/// One above the highest descriptor the bounded sweep tries, when @p sweep is tried first: above every
/// descriptor the child opens for the bounded sweep itself and off Linux; just above the cut for the ways
/// Linux has before it, so that one falling back to the bounded sweep unannounced leaves what is above the
/// cut open, and fails its row.
/// @param sweep The way tried first.
/// @return The limit the child passes.
[[nodiscard]] constexpr int limitFor([[maybe_unused]] DescriptorSweep sweep) noexcept
{
    constexpr auto AboveEveryOpened = 128;
#ifdef __linux__
    if (sweep != DescriptorSweep::Bounded)
        return Cut + 1;
#endif
    return AboveEveryOpened;
}

/// Forks a child that opens descriptors on both sides of the cut and closes those above it with @p sweep
/// tried first, as a child does between fork() and exec().
/// @return How the child exited: 0 when exactly the descriptors above the cut were closed.
int closeInChild(DescriptorSweep sweep)
{
    auto const pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0)
    {
        // Nothing here allocates or throws: this is a child of a process that may have other threads.
        auto const devNull = ::open("/dev/null", O_RDONLY);
        if (devNull < 0)
            ::_exit(2);
        ::dup2(devNull, KeptFd);
        for (auto const fd: ClosedFds)
            ::dup2(devNull, fd);
        vtpty::util::closeDescriptorsAbove(Cut, limitFor(sweep), sweep);
        auto const isOpen = [](int fd) {
            return ::fcntl(fd, F_GETFD) != -1;
        };
        ::_exit(isOpen(KeptFd) && std::ranges::none_of(ClosedFds, isOpen) ? 0 : 1);
    }
    auto status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace

TEST_CASE("UnixUtils.closeDescriptorsAbove closes what is above the cut, whichever way is tried first",
          "[process]")
{
    // Where a way is missing -- close_range() before Linux 5.9, /proc/self/fd off Linux -- the next one is
    // tried, so each row forces the ways below it and passes off Linux too. On Linux the limit for the ways
    // before the bounded sweep is just above the cut (limitFor), so a Linux without /proc mounted fails the
    // Listing row: by design, as falling back there unannounced is what the row is to catch.
    auto const sweep = GENERATE(DescriptorSweep::Kernel, DescriptorSweep::Listing, DescriptorSweep::Bounded);
    INFO("first: " << static_cast<int>(sweep));
    CHECK(closeInChild(sweep) == 0);
}

TEST_CASE("UnixUtils.writeAll writes a stream in full", "[process]")
{
    auto fds = std::array<int, 2> { -1, -1 };
    REQUIRE(::pipe(fds.data()) == 0);
    auto const readEnd = vtpty::OwnedFd { fds[0] };
    auto const writeEnd = vtpty::OwnedFd { fds[1] };
    REQUIRE(vtpty::util::writeAll(writeEnd.get(), vtpty::util::DescriptorKind::Stream, "spec").has_value());
    auto received = std::string(4, '\0');
    REQUIRE(::read(readEnd.get(), received.data(), received.size()) == 4);
    CHECK(received == "spec");
}

TEST_CASE("UnixUtils.writeAll to a socket whose peer is gone fails without SIGPIPE", "[process]")
{
    // Under the default disposition a SIGPIPE would end this test process; the send() must not raise one.
    auto* const previous = ::signal(SIGPIPE, SIG_DFL);
    auto gate = vtpty::makeGate();
    REQUIRE(gate.has_value());
    gate->childEnd.reset();
    auto const written =
        vtpty::util::writeAll(gate->parentEnd.get(), vtpty::util::DescriptorKind::Socket, "x");
    ::signal(SIGPIPE, previous);
    REQUIRE_FALSE(written.has_value());
    CHECK(written.error() == std::errc::broken_pipe);
}

TEST_CASE("inputEchoOf.decidesFromEchoAndCanonical", "[vtpty][inputecho]")
{
    // Hidden is line editing without echo -- a password prompt. A program that clears both draws its own
    // echo (an editor, a shell's line editor), and must never read as a password prompt.
    using vtpty::InputEcho;
    using vtpty::util::inputEchoOf;
    CHECK(inputEchoOf(ECHO | ICANON) == InputEcho::Echoed);
    CHECK(inputEchoOf(ECHO) == InputEcho::Echoed);
    CHECK(inputEchoOf(ICANON) == InputEcho::Hidden);
    CHECK(inputEchoOf(0) == InputEcho::Raw);
    CHECK(inputEchoOf(ICANON | ISIG) == InputEcho::Hidden);
}

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
TEST_CASE("processArgumentsOf.reads_a_running_process", "[vtpty][unix]")
{
    // The test's own: at least its name, and nothing of its environment.
    auto const own = vtpty::util::processArgumentsOf(::getpid());
    REQUIRE_FALSE(own.empty());
    CHECK(own.front().contains("vtpty_test"));
    CHECK(
        std::ranges::none_of(own, [](std::string const& argument) { return argument.starts_with("PATH="); }));

    CHECK(vtpty::util::processArgumentsOf(0).empty());
    CHECK(vtpty::util::processArgumentsOf(-1).empty());
}
#endif
