// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What every Windows spawn of a program into a held directory shares beyond the directory's own check
/// (Win32HeldDirectory.hpp): the test that a candidate program is a file to run, the kill-on-close job the
/// child's tree runs in and how a child created suspended is set running in it -- and how a pseudoconsole
/// child's job is closed once its console was. PipedProcessRunner and Process::start both spawn that way;
/// CommandCapture's shell runs in such a job too.

#ifdef _WIN32

    #include <vtpty/UniqueHandle.hpp>
    #include <vtpty/Win32Handle.hpp>
    #include <vtpty/Win32HeldDirectory.hpp>

    #include <core/Utf8Path.hpp>
    #include <core/platform/NativeFileSystem.hpp>

    #include <chrono>
    #include <cstdint>
    #include <expected>
    #include <optional>
    #include <string>
    #include <system_error>
    #include <utility>

    #include <Windows.h>

namespace vtpty
{

/// The limits of a job while its tree is held: closing the job ends the tree, and a process in it that raises
/// an exception nothing handles ends at once rather than waiting on Windows Error Reporting.
inline constexpr auto KillOnCloseJobLimits =
    DWORD { JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION };

/// @param candidate An absolute path, UTF-8.
/// @return Whether @p candidate names a file to run: the ExecutableTest a held-directory program lookup
///         (findWindowsHeldDirectoryProgram) is given.
[[nodiscard]] inline bool isExecutableProgram(std::string const& candidate)
{
    auto const path = core::pathFromUtf8(candidate);
    return path && core::platform::NativeFileSystem::instance().isExecutableFile(*path);
}

/// Sets @p job's limits to @p flags alone.
/// @return Nothing; or why they could not be set.
[[nodiscard]] inline std::expected<void, std::error_code> setJobLimits(HANDLE job, DWORD flags) noexcept
{
    auto limits = JOBOBJECT_EXTENDED_LIMIT_INFORMATION {};
    limits.BasicLimitInformation.LimitFlags = flags;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) == FALSE)
        return std::unexpected(lastError());
    return {};
}

/// @return A new job, not inheritable, with KillOnCloseJobLimits; or why it could not be made.
[[nodiscard]] inline std::expected<UniqueHandle, std::error_code> createKillOnCloseJob()
{
    auto job = UniqueHandle { CreateJobObjectW(nullptr, nullptr) };
    if (!job.valid())
        return std::unexpected(lastError());
    return setJobLimits(job.get(), KillOnCloseJobLimits).transform([&job] { return std::move(job); });
}

/// The exit code a terminated process, or every process of a terminated job, is given.
inline constexpr auto TerminatedExitCode = UINT { 1 };

/// How long a terminated process is waited for to be gone, at most, in milliseconds. Bounded, so that a
/// process the system is slow to end cannot keep its caller -- the daemon's shutdown, a capture -- from
/// returning.
inline constexpr auto KillGracePeriod = DWORD { 1000 };

/// The step at which a child created suspended was ended before it ran (startSuspendedInJob()).
enum class HeldSpawnStep : std::uint8_t
{
    ConfirmDirectory, ///< Its current directory no longer named the held directory.
    AssignJob,        ///< It could not be put in its job.
    Resume,           ///< Its initial thread could not be resumed.
};

/// Why a child created suspended was ended before it ran.
struct HeldSpawnError
{
    HeldSpawnStep step;                                    ///< Where it failed.
    std::optional<HeldDirectoryEntryError> directoryError; ///< Why, for ConfirmDirectory.
    DWORD systemError = ERROR_SUCCESS;                     ///< GetLastError(), for AssignJob and Resume.
};

/// A child running in its job.
struct HeldSpawn
{
    UniqueHandle process;                    ///< The leader.
    UniqueHandle thread;                     ///< Its initial thread, resumed.
    UniqueHandle job;                        ///< Its kill-on-close job, the leader in it.
    std::optional<HeldDirectoryEntry> entry; ///< Its current directory's guard, to hold while it runs.
};

/// Sets running a child created suspended (CREATE_SUSPENDED): confirms its held directory once more
/// (confirmHeldDirectoryEntry()), puts it in @p job and resumes it -- so that it is in its job before it runs
/// a single instruction. Where a step fails, the child is terminated before it ran.
/// @param created What CreateProcessW() gave; both its handles are owned from here on.
/// @param job The kill-on-close job it is to run in (createKillOnCloseJob()).
/// @param entry Its current directory's guard; std::nullopt for a child started in no held directory.
/// @return The child, running in its job; or the step that failed, the child ended.
[[nodiscard]] inline std::expected<HeldSpawn, HeldSpawnError> startSuspendedInJob(
    PROCESS_INFORMATION const& created, UniqueHandle job, std::optional<HeldDirectoryEntry> entry)
{
    auto spawn = HeldSpawn { .process = UniqueHandle { created.hProcess },
                             .thread = UniqueHandle { created.hThread },
                             .job = std::move(job),
                             .entry = std::move(entry) };
    auto const kill = [&spawn](HeldSpawnError error) {
        TerminateProcess(spawn.process.get(), TerminatedExitCode);
        return std::unexpected(error);
    };
    // Looked at again with the child suspended, redundantly while the guard holds the name: cheap.
    if (spawn.entry)
    {
        if (auto const confirmed = confirmHeldDirectoryEntry(*spawn.entry); !confirmed)
            return kill(HeldSpawnError { .step = HeldSpawnStep::ConfirmDirectory,
                                         .directoryError = confirmed.error() });
    }
    if (AssignProcessToJobObject(spawn.job.get(), spawn.process.get()) == FALSE)
        return kill(HeldSpawnError { .step = HeldSpawnStep::AssignJob,
                                     .directoryError = std::nullopt,
                                     .systemError = GetLastError() });
    if (ResumeThread(spawn.thread.get()) == static_cast<DWORD>(-1))
        return kill(HeldSpawnError {
            .step = HeldSpawnStep::Resume, .directoryError = std::nullopt, .systemError = GetLastError() });
    return spawn;
}

/// How long a held-directory child's tree outlives its closed console before its job is closed: the time
/// Windows gives a console process to handle CTRL_CLOSE_EVENT.
inline constexpr auto ConsoleCloseGrace = std::chrono::seconds { 5 };

/// Closes @p job once @p process has exited or @p grace has passed, whichever is first, on the thread pool
/// (CreateThreadpoolWait; the callback closes the job and then its own wait object). Owns both handles; where
/// the wait cannot be made, the job is closed at once.
///
/// It outlives whoever called it, on purpose: a Process is freed without waiting for its child (~Process),
/// and the child's console having been closed, its leader is owed the grace to handle that before what it
/// started is ended. Nothing is lost should this process exit first: its exit closes the job's handle all the
/// same, which ends the tree at once.
/// @param job The job to close: a kill-on-close one, so that closing its last handle ends its tree.
/// @param process Its leader, open for SYNCHRONIZE.
/// @param grace How long the leader is given to exit by itself: ConsoleCloseGrace, but for a test.
void closeJobAfter(UniqueHandle job, UniqueHandle process, std::chrono::milliseconds grace);

} // namespace vtpty

#endif
