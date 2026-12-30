// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/SandboxInfo.hpp>

#include <core/platform/FileSystem.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

// Where a program name leads: the PATH walk an exec does, and whether a file is one to run. Strings are
// UTF-8 here on every platform, as the configuration and the environment reader spell them.

namespace vtpty
{

/// Whether a string names a program to run. @see namesProgram
using ProgramPredicate = std::function<bool(std::string_view)>;

/// The character separating entries in the PATH environment variable on this platform.
inline constexpr char PathListSeparator =
#ifdef _WIN32
    ';';
#else
    ':';
#endif

/// Resolves @p program to a path `execv` can actually run.
///
/// `execv` does NOT search PATH — and a client started as plain `contour` has exactly `contour` as
/// its argv[0], which is what the spawn inherits. Exec'ing it verbatim then fails with ENOENT, the
/// child exits, and the parent sits out its whole readiness timeout before reporting that the
/// daemon did not start: auto-spawn was broken for every invocation not spelled out as a path.
///
/// A name that carries a directory is already a path and passes through untouched (execvp's own
/// rule, so `./contour` and `/usr/bin/contour` keep meaning what they say). Anything else is looked
/// up in @p searchPath left-to-right, and the first entry that names an executable file in
/// @p fileSystem wins -- the filesystem's own answer, which on Windows counts an App Execution Alias
/// (a Store-installed pwsh.exe or winget) that is no regular file.
///
/// Resolution happens in the PARENT, before the spawn: the spawn trampoline execs the path it is
/// handed and searches for nothing, and a detached program's trampoline forks it, after which only
/// async-signal-safe calls are allowed -- a PATH walk allocates.
/// @param program The binary as named by the caller (typically argv[0]).
/// @param searchPath The PATH value to search, @ref PathListSeparator separated.
/// @param fileSystem Where the candidates are looked for.
/// @return The resolved path, or @p program unchanged when nothing matched.
[[nodiscard]] std::string resolveExecutablePath(std::string_view program,
                                                std::string_view searchPath,
                                                core::platform::FileSystem const& fileSystem);

/// Finds the library file @p name on the absolute entries of @p searchPath. A loader handed a bare name also
/// searches the working directory, and an empty or a relative entry names that directory or one beneath it:
/// a library planted in a folder the user merely works in would be loaded. Here it never is.
/// @param name The library's file name.
/// @param searchPath The PATH value to search, @ref PathListSeparator separated.
/// @param fileSystem Where the candidates are looked for.
/// @return The library's absolute path, or std::nullopt where no entry has it.
[[nodiscard]] std::optional<std::string> findLibraryOnPath(std::string_view name,
                                                           std::string_view searchPath,
                                                           core::platform::FileSystem const& fileSystem);

/// The PATH an exec of a bare name searches, as the C library's execvp() picks it: the environment's, or
/// where the environment has none, that library's own default -- confstr(_CS_PATH) on glibc, whose
/// execvpe() searches CS_PATH ("/bin:/usr/bin" upstream, "/usr/bin" on Fedora); <paths.h>'s _PATH_DEFPATH
/// on FreeBSD, Darwin and musl, whose execvp() searches it. For a spawn that runs execv() on a path it looked
/// up before the spawn: read in the parent, which looks the path up.
/// @param environmentPath The environment's PATH; std::nullopt where it is unset.
/// @return The PATH to search; empty where the environment has none and the platform has no default.
[[nodiscard]] std::string execSearchPath(std::optional<std::string> environmentPath);

/// Tells whether a candidate path names an executable file, as the spawn that runs it reaches files: a
/// relative one relative to the directory the program runs in.
using ExecutableTest = std::function<bool(std::string const&)>;

#ifndef _WIN32
/// Finds the program a spawn into @p directory runs -- a directory held open, which a program the user did
/// not write may write in, such as an agent's worktree -- so that nothing planted there runs in its stead. A
/// name carrying a directory is what it says, a relative one relative to @p directory, by what the directory
/// holds. A bare name is looked up on the absolute entries of the PATH (execSearchPath() of @p path) only: an
/// empty entry (the working directory, as execvp() reads it) and a relative one would each name a file inside
/// the held directory, and are skipped, as Go's os/exec skips them. The spawn then execs the path found and
/// searches nothing itself.
/// @param directory The directory the program runs in, held open; an unbacked one
///        (DirectoryHandle::unbacked()) for this process's working directory.
/// @param path The PATH the program runs under; std::nullopt where its environment has none.
/// @param program The program as declared.
/// @return The path to exec -- absolute for a bare name; std::nullopt where none is found.
[[nodiscard]] std::optional<std::string> findProgramInHeldDirectory(DirectoryHandle const& directory,
                                                                    std::optional<std::string_view> path,
                                                                    std::string_view program);
#endif

/// Where a spawn looks for the program it runs.
struct ProgramSearch
{
    /// The PATH a bare name is searched on, @ref PathListSeparator separated.
    std::string_view path;
    /// The directory a relative path names a file in: on POSIX the one the program runs in, which the
    /// child changes to before it execs; empty for this process's own, which CreateProcess reads one from.
    std::filesystem::path workingDirectory;
    /// The files of the machine the program runs on.
    core::platform::FileSystem const& fileSystem;
};

/// Finds the file @p program names for the spawn to run: a file at that path, or a name found on
/// @p search's PATH -- on Windows with ".exe" appended where it has no extension, as CreateProcess
/// appends it.
/// @param program The program as configured, UTF-8.
/// @param search  Where to look for it.
/// @return The file's path, UTF-8; std::nullopt where there is none.
[[nodiscard]] std::optional<std::string> findProgram(std::string_view program, ProgramSearch const& search);

/// @return Whether @p program names a program the spawn would run, as findProgram() finds one in @p search.
[[nodiscard]] bool namesProgram(std::string_view program, ProgramSearch const& search);

/// @return Whether a string names a program in @p search, as namesProgram() tells.
[[nodiscard]] ProgramPredicate programsIn(ProgramSearch const& search);

/// The machine a spawned program runs on, which is the one to look it up on.
enum class ProgramHost : std::uint8_t
{
    ThisMachine, ///< The program runs here.
    SandboxHost, ///< flatpak-spawn runs it on the host, outside the sandbox Contour runs in.
};

/// Where a spawn runs its program: on the sandbox's host when this process is a Flatpak and the
/// profile escapes it, here otherwise. Process::start() spawns by this rule.
/// @param sandbox The sandbox this process runs in.
/// @param escape  The profile's `escape_sandbox`.
/// @return The machine the program runs on.
[[nodiscard]] constexpr ProgramHost programHostFor(SandboxState sandbox, SandboxEscape escape) noexcept
{
    return sandbox == SandboxState::Flatpak && escape == SandboxEscape::Escapes ? ProgramHost::SandboxHost
                                                                                : ProgramHost::ThisMachine;
}

/// @return Whether a string names a program the spawn runs on @p host: as namesProgram() finds it in
///         @p search for this machine; never for the sandbox's host, whose files and PATH the sandbox
///         cannot see, and would answer about the wrong machine -- so that a program holding whitespace
///         is read as the command line it spells, as a shell reads one, and a host path with a space in
///         it is written quoted.
[[nodiscard]] ProgramPredicate programsFor(ProgramHost host, ProgramSearch const& search);

} // namespace vtpty
