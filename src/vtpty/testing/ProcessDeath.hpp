// SPDX-License-Identifier: Apache-2.0
//
// Test support: whether a process that is no child of the test's has died, for the suites that check that
// ending a command ends what it started.
#pragma once

#ifndef _WIN32

    #include <sys/types.h>

    #include <cerrno>
    #include <csignal>
    #include <format>
    #include <fstream>
    #include <ranges>
    #include <string>

    #include <poll.h>

namespace vtpty::testing
{

/// Waits a bounded time for @p pid to die: a signal already sent takes effect only once the system has
/// scheduled the process it was sent to, which a busy machine may do well after the sender went on.
/// @param pid A process that is no child of ours.
/// @return Whether it is dead: gone, or (on Linux) a zombie its new parent has not reaped yet.
[[nodiscard]] inline bool isDead(pid_t pid)
{
    auto const deadNow = [pid] {
        if (::kill(pid, 0) != 0 && errno == ESRCH)
            return true;
        auto stat = std::string {};
        std::getline(std::ifstream { std::format("/proc/{}/stat", pid) }, stat);
        auto const state = stat.rfind(") ");
        return state != std::string::npos && state + 2 < stat.size() && stat[state + 2] == 'Z';
    };
    for ([[maybe_unused]] auto const slice: std::views::iota(0, 500))
    {
        if (deadNow())
            return true;
        ::poll(nullptr, 0, 10);
    }
    return false;
}

} // namespace vtpty::testing

#endif
