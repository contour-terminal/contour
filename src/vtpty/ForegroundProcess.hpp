// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Which process is in front of a terminal, and whether that is an idle shell: decisions over what the
/// operating system says, dependency-free so that they are tested on every platform. A console that has no
/// foreground process group to ask (Windows) is answered from a snapshot of the process table.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vtpty
{

/// Whether a terminal runs a program in front of its shell.
enum class ForegroundState : uint8_t
{
    Unknown = 0, ///< It cannot be told: no local process to ask, or one that relays another system's shell.
    Idle,        ///< The shell the terminal was started with waits at its prompt.
    Running,     ///< Another program is in front, or the terminal was started with one.
};

/// What is in front of a terminal.
struct ForegroundActivity
{
    ForegroundState state = ForegroundState::Unknown;
    /// The program's name while Running, as the operating system shortens it -- never its arguments, which
    /// may hold secrets. Empty otherwise, and for a program whose name cannot be read.
    std::string program {};

    [[nodiscard]] bool operator==(ForegroundActivity const&) const = default;
};

/// Which process leads a terminal's foreground.
enum class ForegroundLeader : uint8_t
{
    Unknown = 0, ///< It cannot be told.
    Spawned,     ///< The process the terminal was started with.
    Other,       ///< Another one, which that process started: a job of the shell.
};

/// Decides whether a terminal's foreground is an idle shell. A shell script counts as running even where the
/// system names it by its interpreter, since it is not the process the terminal was started with; a terminal
/// started with a program that is no shell (`contour vim`) is never idle.
/// @param leader Which process leads the foreground.
/// @param name The leader's name; nullopt when it cannot be read.
/// @param loginShell The user's login shell, a path or a name, which may be one this build does not list;
///        empty for unknown.
/// @return What is in front.
[[nodiscard]] ForegroundActivity foregroundActivityOf(ForegroundLeader leader,
                                                      std::optional<std::string> name,
                                                      std::string_view loginShell);

/// One process of a process-table snapshot, as far as picking the foreground one cares.
struct ProcessEntry
{
    uint32_t pid = 0;          ///< Its process id.
    uint32_t parentPid = 0;    ///< The id its parent had when it was created; that id may since be reused.
    uint64_t creationTime = 0; ///< When it was created, in any monotonic unit; 0 when it could not be told.
    std::string name;          ///< Its image name (`pwsh.exe`), UTF-8.
};

/// Picks the process in front of a console whose first process is @p rootPid: the job leader, as a POSIX
/// terminal's foreground process group names it. A console has no process group, but a shell waits for the
/// command it runs: from the root down, while the current process is an interactive shell (cmd, pwsh, bash,
/// ...; matched as isSameProgram() does), go to its newest child; the first process that is no shell is the
/// leader, and its own children are not looked at -- an `ssh` running a `ProxyCommand` is `ssh`, not the
/// proxy. A shell without a child is idle, and itself in front. A batch-file wrapper runs in `cmd`, which is
/// a shell, so `npm` (`npm.cmd`) is named by the `node` it runs, where POSIX names it `npm`.
///
/// A process whose recorded parent id is the current one's but which was not created after it is no child:
/// the parent id was reused after its real parent ended. One whose creation time could not be told is not
/// followed either.
/// @param processes The snapshot, in any order.
/// @param rootPid The console's first process: the shell the terminal started.
/// @return The foreground process's name; nullopt when @p rootPid is not in @p processes (it has ended).
[[nodiscard]] std::optional<std::string> foregroundProcessOf(std::span<ProcessEntry const> processes,
                                                             uint32_t rootPid);

/// What is in front of the console whose first process is @p rootPid, by foregroundProcessOf()'s rule. A
/// shell in front has no child, so it waits: it is idle however deep it runs, as Git's `bash.exe`, which only
/// starts another `bash.exe`, needs. A batch file `cmd` itself carries out cannot be told from its prompt.
/// @param processes The snapshot, in any order.
/// @param rootPid The console's first process: the shell the terminal started.
/// @return What is in front; Unknown when @p rootPid is not in @p processes.
[[nodiscard]] ForegroundActivity foregroundActivityIn(std::span<ProcessEntry const> processes,
                                                      uint32_t rootPid);

} // namespace vtpty
