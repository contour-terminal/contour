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

/// What a shell was started to do, as its command line has it.
enum class ShellUse : uint8_t
{
    Prompt = 0, ///< To read commands from its terminal: it waits at a prompt between them.
    Command,    ///< To carry out one command, or a script (`bash -c 'make'`, `bash ./build.sh`), and end.
};

/// Reads from a shell's command line whether it was started for a prompt. A shell carrying out a command has
/// no job control: what it runs stays in its own process group, so the terminal's foreground alone does not
/// tell it from a waiting one.
/// @param arguments The shell's arguments, its own name (`argv[0]`) the first.
/// @return Command where it was given a command or a script to run; Prompt otherwise, also for none.
[[nodiscard]] ShellUse shellUseOf(std::span<std::string const> arguments);

/// Decides whether a terminal's foreground is an idle shell. A shell script counts as running even where the
/// system names it by its interpreter: either it is not the process the terminal was started with, or @p use
/// tells it. A terminal started with a program that is no shell (`contour vim`) is never idle.
/// @param leader Which process leads the foreground.
/// @param name The leader's name; nullopt when it cannot be read.
/// @param loginShell The user's login shell, a path or a name, which may be one this build does not list;
///        empty for unknown.
/// @param use What the process the terminal was started with is there for, if it is a shell; Prompt where its
///        arguments cannot be told.
/// @return What is in front.
[[nodiscard]] ForegroundActivity foregroundActivityOf(ForegroundLeader leader,
                                                      std::optional<std::string> name,
                                                      std::string_view loginShell,
                                                      ShellUse use = ShellUse::Prompt);

/// Whether a program is attached to the console it is started from, as its image declares it.
enum class ConsoleUse : uint8_t
{
    Attached = 0, ///< A console program, or one whose image cannot be read: a shell waits for it.
    Graphical,    ///< A graphical program: the prompt of the shell that started it is back at once.
};

/// Reads a Windows program's subsystem from its image (PE).
/// @param image The start of the image file: its headers, or as much of them as could be read.
/// @return Graphical for a program of the Windows GUI subsystem; Attached for any other, and for bytes that
///         are no image.
[[nodiscard]] ConsoleUse consoleUseOf(std::string_view image) noexcept;

/// One process of a process-table snapshot, as far as picking the foreground one cares.
struct ProcessEntry
{
    uint32_t pid = 0;          ///< Its process id.
    uint32_t parentPid = 0;    ///< The id its parent had when it was created; that id may since be reused.
    uint64_t creationTime = 0; ///< When it was created, in any monotonic unit; 0 when it could not be told.
    std::string name;          ///< Its image name (`pwsh.exe`), UTF-8.
    /// Whether a shell waits for it; Attached unless who took the snapshot looked.
    ConsoleUse console = ConsoleUse::Attached;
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
/// followed either, nor is a graphical program (ConsoleUse::Graphical), which no shell's prompt waits for.
/// @param processes The snapshot, in any order.
/// @param rootPid The console's first process: the shell the terminal started.
/// @return The foreground process's name; nullopt when @p rootPid is not in @p processes (it has ended).
[[nodiscard]] std::optional<std::string> foregroundProcessOf(std::span<ProcessEntry const> processes,
                                                             uint32_t rootPid);

/// What is in front of the console whose first process is @p rootPid, by foregroundProcessOf()'s rule. A
/// shell in front has no child, so it waits: it is idle however deep it runs, as Git's `bash.exe`, which only
/// starts another `bash.exe`, needs -- unless the first one was started for a command (@p use). A batch file
/// `cmd` itself carries out at its prompt cannot be told from that prompt.
/// @param processes The snapshot, in any order.
/// @param rootPid The console's first process: the shell the terminal started.
/// @param use What that shell was started for. @see shellUseOf
/// @return What is in front; Unknown when @p rootPid is not in @p processes.
[[nodiscard]] ForegroundActivity foregroundActivityIn(std::span<ProcessEntry const> processes,
                                                      uint32_t rootPid,
                                                      ShellUse use = ShellUse::Prompt);

} // namespace vtpty
