// SPDX-License-Identifier: Apache-2.0
#include <vtpty/OwnedFd.hpp>
#include <vtpty/PosixSpawn.hpp>
#include <vtpty/ProcessPlacement.hpp>
#include <vtpty/ProcessRunner.hpp>
#include <vtpty/ProcessRunnerReads.hpp>
#include <vtpty/ProgramLookup.hpp>
#include <vtpty/Pty.hpp>
#include <vtpty/StreamKeeper.hpp>
#include <vtpty/UnixUtils.hpp>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <unistd.h>

#if __has_include(<sys/event.h>) // macOS and the BSDs: kqueue
    #include <sys/event.h>
#endif

namespace vtpty
{

namespace
{
    using core::platform::SteadyTimePoint;

    /// How often a leader is looked for while nothing wakes the runner when it exits: with neither
    /// pidfd_open() (Linux) nor a kqueue to watch it by (macOS and the BSDs).
    constexpr auto ReapSlice = std::chrono::milliseconds { 20 };

    /// How long the destructor waits, in slices, for the killed leaders to be reaped and the killed members
    /// of their groups to be reaped by whoever inherited them. Bounded: a leader or grandchild stuck in an
    /// uninterruptible sleep (a hung NFS mount) is left behind, the leader as a zombie, rather than keeping
    /// the destructor (and with it the daemon's shutdown) from returning.
    constexpr auto GroupGoneSlices = 100;
    constexpr auto GroupGoneSlice = std::chrono::milliseconds { 10 };

    /// Where a process is in being ended by the runner.
    enum class Ending : uint8_t
    {
        NotAsked,    ///< Nobody has asked it to end.
        Terminating, ///< SIGTERM went to its group; SIGKILL follows at killAt, whatever the leader does.
        Killed,      ///< SIGKILL went to its group.
        Abandoned,   ///< Given up on, its leader reaped by someone else: pump() closes its pipes next round.
    };

    /// Where a process's leader is. It is reaped only when the process completes, so that until then its id
    /// -- the id of its group -- stays taken, and a signal to the group reaches no unrelated process.
    enum class Leader : uint8_t
    {
        Running, ///< It has not exited.
        Exited,  ///< It has exited and is not reaped: a zombie that holds its id.
        Reaped,  ///< It has been reaped; its id is free.
    };

    /// One of a process's two output pipes, and what was read from it.
    struct Stream
    {
        OwnedFd pipe;      ///< The read end; closed once it reported EOF (or was given up on).
        StreamKeeper kept; ///< What is kept of what was read.
    };

    /// What tells the runner that a leader exited.
    enum class ExitWatch : uint8_t
    {
        None = 0, ///< Nothing: the leader is looked at every ReapSlice.
        Pidfd,    ///< Its exitDescriptor, readable once it exits (Linux).
        Queue,    ///< The runner's kqueue, which reports its exit (macOS and the BSDs).
    };

    /// A started process.
    struct Child
    {
        pid_t pid = 0;                            ///< The leader, and the id of its process group.
        OwnedFd exitDescriptor;                   ///< Readable once the leader exits (Pidfd); -1 otherwise.
        ExitWatch exitWatch = ExitWatch::None;    ///< How its exit is noticed.
        std::array<Stream, 2> streams;            ///< Standard output, then standard error.
        SteadyTimePoint deadline;                 ///< When it is timed out.
        Ending ending = Ending::NotAsked;         ///< How far it has been asked to end.
        SteadyTimePoint killAt;                   ///< When it is killed, while Terminating.
        std::optional<ProcessCompletion> endedBy; ///< TimedOut or Cancelled, once the runner ended it.
        Leader leader = Leader::Running;          ///< Where its leader is.
        SteadyTimePoint leaderExitedAt;           ///< When the leader's exit was seen, once it was.
        std::optional<int> waitStatus;            ///< The leader's wait status, once reaped; lost if not.
        CompletionHandler done;

        /// @return Whether a pipe of it is still open.
        [[nodiscard]] bool hasOpenStream() const noexcept
        {
            return std::ranges::any_of(streams, [](Stream const& stream) { return stream.pipe.isOpen(); });
        }

        /// @return Whether its leader may be reaped now: it has exited, holds no pipe, and is not waiting
        ///         for the SIGKILL of a termination.
        [[nodiscard]] bool isReapable() const noexcept
        {
            return leader == Leader::Exited && ending != Ending::Terminating && !hasOpenStream();
        }

        /// @return Whether it has ended: its leader reaped and its pipes closed.
        [[nodiscard]] bool hasEnded() const noexcept { return leader == Leader::Reaped && !hasOpenStream(); }

        /// Sends @p signal to its whole process group.
        void signalGroup(int signal) const noexcept { ::kill(-pid, signal); }

        /// @return How it ended, for its handler.
        [[nodiscard]] ProcessExit exit() &&
        {
            auto result = ProcessExit {};
            if (waitStatus && WIFEXITED(*waitStatus))
                result.exitCode = WEXITSTATUS(*waitStatus);
            else if (waitStatus && WIFSIGNALED(*waitStatus))
                result.signal = WTERMSIG(*waitStatus);
            if (endedBy)
                result.completion = *endedBy;
            else if (!waitStatus)
                result.completion = ProcessCompletion::StatusLost;
            else
                result.completion = result.signal ? ProcessCompletion::Signalled : ProcessCompletion::Exited;
            result.standardOutput = std::move(streams[0].kept).finish();
            result.standardError = std::move(streams[1].kept).finish();
            return result;
        }
    };

    /// A pipe whose both ends close on exec, its read end non-blocking.
    struct Pipe
    {
        OwnedFd read;
        OwnedFd write;
    };

    [[nodiscard]] std::expected<Pipe, std::error_code> makePipe()
    {
        // Atomic where pipe2() exists: another thread's spawn between pipe() and fcntl() would leak the ends
        // into its child. macOS has none; its children start with POSIX_SPAWN_CLOEXEC_DEFAULT, which covers
        // the gap.
        auto made = UnixPipe::open(O_CLOEXEC);
        if (!made)
            return std::unexpected(made.error());
        auto result = Pipe { .read = OwnedFd { std::exchange(made->pfd[0], -1) },
                             .write = OwnedFd { std::exchange(made->pfd[1], -1) } };
        if (auto const nonBlocking = util::setNonBlocking(result.read.get()); !nonBlocking)
            return std::unexpected(nonBlocking.error());
        return result;
    }

    /// @return A kqueue to watch children's exits through (watchExit()); none where there is no kqueue.
    [[nodiscard]] OwnedFd makeExitQueue() noexcept
    {
#if __has_include(<sys/event.h>)
        auto queue = OwnedFd { ::kqueue() };
        if (queue.isOpen() && !util::setCloseOnExec(queue.get()))
            queue.reset();
        return queue;
#else
        return OwnedFd {};
#endif
    }

    /// Has @p queue report the exit of @p pid, once (drainExits()).
    /// @return Nothing once @p pid is watched by @p queue; why it is not otherwise.
    [[nodiscard]] std::expected<void, std::error_code> watchExit([[maybe_unused]] int queue,
                                                                 [[maybe_unused]] pid_t pid) noexcept
    {
#if __has_include(<sys/event.h>)
        if (queue < 0)
            return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
        struct kevent change {};
        EV_SET(&change, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
        if (::kevent(queue, &change, 1, nullptr, 0, nullptr) != 0)
            return std::unexpected(std::error_code(errno, std::system_category()));
        return {};
#else
        return std::unexpected(std::make_error_code(std::errc::function_not_supported));
#endif
    }

    /// Takes the exits @p queue reported so far.
    /// @return The processes that exited.
    [[nodiscard]] std::vector<pid_t> drainExits([[maybe_unused]] int queue)
    {
        auto exited = std::vector<pid_t> {};
#if __has_include(<sys/event.h>)
        auto events = std::array<struct kevent, 16> {};
        auto const none = timespec { .tv_sec = 0, .tv_nsec = 0 };
        while (queue >= 0)
        {
            auto const count =
                ::kevent(queue, nullptr, 0, events.data(), static_cast<int>(events.size()), &none);
            if (count <= 0)
                break;
            for (auto const& event: std::span { events }.first(static_cast<std::size_t>(count)))
                if (event.filter == EVFILT_PROC)
                    exited.push_back(static_cast<pid_t>(event.ident));
            if (static_cast<std::size_t>(count) < events.size())
                break;
        }
#endif
        return exited;
    }

    /// Whether a leader has exited, by a look that does not reap it.
    enum class LeaderLook : uint8_t
    {
        Running,
        Exited, ///< It has exited, and is a zombie of ours.
        Gone,   ///< It is no child of ours any more: reaped by someone else.
    };

    [[nodiscard]] LeaderLook lookAtLeader(pid_t pid) noexcept
    {
        auto info = siginfo_t {};
        while (true)
        {
            if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0)
                return info.si_pid == pid ? LeaderLook::Exited : LeaderLook::Running;
            if (errno != EINTR)
                return errno == ECHILD ? LeaderLook::Gone : LeaderLook::Running;
        }
    }

    /// Reads what @p stream's pipe has now, keeping up to its cap, and closes it at EOF or on an error.
    void readStream(Stream& stream)
    {
        auto buffer = std::array<char, ReadChunkSize> {};
        for ([[maybe_unused]] auto const chunk: std::views::iota(0, ReadChunksPerRound))
        {
            auto const count = ::read(stream.pipe.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0 && util::wouldBlock(errno))
                return;
            if (count <= 0)
            {
                stream.pipe.reset();
                return;
            }
            stream.kept.take(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        }
    }

    /// @return @p spec's environment as exec() takes it, "NAME=VALUE" each.
    [[nodiscard]] std::vector<std::string> environmentEntries(ProcessSpec const& spec)
    {
        auto entries = std::vector<std::string> {};
        entries.reserve(spec.environment.size());
        for (auto const& [name, value]: spec.environment)
            entries.push_back(std::format("{}={}", name, value));
        return entries;
    }

    /// @return Pointers to @p strings' characters, ended by a null pointer, as exec() takes them.
    [[nodiscard]] std::vector<char*> pointersTo(std::vector<std::string>& strings)
    {
        auto pointers = std::vector<char*> {};
        pointers.reserve(strings.size() + 1);
        for (auto& entry: strings)
            pointers.push_back(entry.data());
        pointers.push_back(nullptr);
        return pointers;
    }

    /// Finds the file @p spec's program is, on the absolute entries of the spec's own PATH
    /// (findProgramInHeldDirectory()): the directory a command runs in may hold what a program wrote there. A
    /// relative path the manifest names is left relative: the child resolves it after it entered its
    /// directory by handle, so that a directory swapped in under the same name meanwhile cannot change the
    /// program, and it is looked up here relative to that same handle.
    /// @return What to hand posix_spawn(); std::nullopt where there is nothing to run.
    [[nodiscard]] std::optional<std::string> programOf(ProcessSpec const& spec)
    {
        auto const path =
            std::ranges::find(spec.environment, std::string_view { "PATH" }, [](auto const& entry) {
                return std::string_view { entry.first };
            });
        // Unbacked: this process's working directory, where the spec names none.
        auto const ownDirectory = DirectoryHandle::unbacked({});
        return findProgramInHeldDirectory(
            spec.workingDirectory ? *spec.workingDirectory : ownDirectory,
            path == spec.environment.end() ? std::nullopt : std::optional<std::string_view> { path->second },
            spec.argv.front());
    }

    /// @return What a posix_spawn() result @p error means for the start.
    [[nodiscard]] ProcessStartError startError(int error) noexcept
    {
        switch (error)
        {
            case ENOENT:
            case EACCES:
            case ENOEXEC: return ProcessStartError::ProgramNotFound;
            default: return ProcessStartError::SpawnFailed;
        }
    }

    /// The child's side of the spawn: its working directory, its three standard streams, and nothing else.
    [[nodiscard]] std::expected<SpawnFileActions, ProcessStartError> fileActionsFor(
        std::optional<DirectoryHandle> const& directory, Pipe const& output, Pipe const& error)
    {
        auto actions = SpawnFileActions::create();
        if (!actions)
            return std::unexpected(ProcessStartError::SpawnFailed);
        auto results = std::vector<int> {};
        if (directory)
        {
#ifdef HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDFCHDIR_NP
            results.push_back(
                ::posix_spawn_file_actions_addfchdir_np(actions->get(), directory->descriptor()));
#else
            return std::unexpected(ProcessStartError::Unsupported);
#endif
        }
        // dup2 clears close-on-exec on the target; every other descriptor of ours closes on exec.
        results.push_back(
            ::posix_spawn_file_actions_addopen(actions->get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0));
        results.push_back(
            ::posix_spawn_file_actions_adddup2(actions->get(), output.write.get(), STDOUT_FILENO));
        results.push_back(
            ::posix_spawn_file_actions_adddup2(actions->get(), error.write.get(), STDERR_FILENO));
#ifdef HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP
        // Last: the directory and the pipes above are descriptors of 3 and up. Closes what another thread
        // opened without close-on-exec, too.
        results.push_back(::posix_spawn_file_actions_addclosefrom_np(actions->get(), 3));
#endif
        if (std::ranges::any_of(results, [](int result) { return result != 0; }))
            return std::unexpected(ProcessStartError::SpawnFailed);
        return std::move(*actions);
    }

    /// The flags that make the child the leader of a session of its own, with no controlling terminal: an
    /// open of /dev/tty fails (ENXIO) where in a background group of ours it would stop the child on its
    /// first read. Where there is no such flag, a process group of its own. Either way its group's id is its
    /// own, so that ending it reaches what it started.
    constexpr auto OwnGroupFlags =
#ifdef POSIX_SPAWN_SETSID
        POSIX_SPAWN_SETSID
#else
        POSIX_SPAWN_SETPGROUP
#endif
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        // macOS: nothing but the file actions' descriptors reaches the child.
        | POSIX_SPAWN_CLOEXEC_DEFAULT
#endif
        ;

    /// The child's attributes: a session (or process group) of its own, with no signal blocked or ignored.
    [[nodiscard]] std::expected<SpawnAttributes, ProcessStartError> attributesForChild()
    {
        auto attributes = SpawnAttributes::create();
        if (!attributes || !resetSignals(*attributes))
            return std::unexpected(ProcessStartError::SpawnFailed);
        auto flags = short {};
        if (::posix_spawnattr_getflags(attributes->get(), &flags) != 0
            || ::posix_spawnattr_setflags(attributes->get(), static_cast<short>(flags | OwnGroupFlags)) != 0
            || ::posix_spawnattr_setpgroup(attributes->get(), 0) != 0)
            return std::unexpected(ProcessStartError::SpawnFailed);
        return std::move(*attributes);
    }

    /// Reaps @p child's leader if it has exited, without waiting for it: its leader is Reaped afterwards
    /// unless it is still running.
    void reapLeader(Child& child) noexcept
    {
        auto status = 0;
        auto reaped = pid_t {};
        while ((reaped = ::waitpid(child.pid, &status, WNOHANG)) < 0 && errno == EINTR)
        {
        }
        if (reaped == 0)
            return; // Still running.
        child.waitStatus = reaped == child.pid ? std::optional { status } : std::nullopt;
        child.leader = Leader::Reaped;
    }

    /// Waits up to one GroupGoneSlice for a leader of @p children to exit: on the pidfds of those still
    /// unreaped that have one, so a leader that dies promptly ends the wait at once.
    /// @return Whether the wait was cut short by an exit rather than spending the slice.
    [[nodiscard]] bool awaitLeaderExit(std::vector<Child*> const& children) noexcept
    {
        auto descriptors = std::vector<pollfd> {};
        for (auto const* child: children)
            if (child->leader != Leader::Reaped && child->exitDescriptor.isOpen())
                descriptors.push_back(
                    pollfd { .fd = child->exitDescriptor.get(), .events = POLLIN, .revents = 0 });
        return ::poll(descriptors.data(), descriptors.size(), static_cast<int>(GroupGoneSlice.count())) > 0;
    }

    /// Waits, a bounded time, until the leaders of @p children are reaped and no process of their groups is
    /// left, reaped by whoever inherited it. What outlives the bound is left behind.
    /// @param children The killed processes; their leaders are reaped as they exit.
    void awaitGroupsGone(std::vector<Child*> children) noexcept
    {
        // Only a slice spent waiting counts against the bound: a wait cut short by a leader's exit costs none
        // of it, one such per child, as a reaped leader is no longer waited on.
        auto slicesLeft = GroupGoneSlices;
        auto exitsLeft = children.size();
        while (true)
        {
            std::erase_if(children, [](Child* child) {
                if (child->leader != Leader::Reaped)
                    reapLeader(*child);
                // Unreaped, the leader holds the group's id; reaped, the group is gone with its last member.
                return child->leader == Leader::Reaped && ::kill(-child->pid, 0) != 0 && errno == ESRCH;
            });
            if (children.empty() || slicesLeft == 0)
                return;
            if (awaitLeaderExit(children) && exitsLeft > 0)
                --exitsLeft;
            else
                --slicesLeft;
        }
    }
} // namespace

struct PipedProcessRunner::State
{
    State(core::platform::IClock& clock,
          ProcessRunnerTuning tuning,
          Pipe wakePipe,
          OwnedFd exitQueue) noexcept:
        clock { clock },
        tuning { tuning },
        wakeRead { std::move(wakePipe.read) },
        wakeWrite { std::move(wakePipe.write) },
        exitQueue { std::move(exitQueue) }
    {
    }

    /// Ends what is due by @p now: times out, kills after the grace, gives up on an orphan's pipes; then
    /// reaps the leaders that may be.
    void applyDeadlines(SteadyTimePoint now)
    {
        for (auto& child: children | std::views::values)
        {
            if (child.leader == Leader::Reaped)
            {
                // Reaped by someone else while a pipe is held: its group's id may be another's by now, so
                // nothing is signalled; the pipes are given up on after the orphan's grace, or at once once
                // it was abandoned.
                if (child.hasOpenStream()
                    && (child.ending == Ending::Abandoned
                        || now >= child.leaderExitedAt + tuning.orphanedOutputGrace))
                    closeStreams(child);
                continue;
            }
            if (child.ending == Ending::NotAsked && now >= child.deadline)
                terminate(child, ProcessCompletion::TimedOut, now);
            else if (child.ending == Ending::Terminating
                     && (now >= child.killAt || child.leader == Leader::Exited))
            {
                // At the end of the grace, or as soon as the leader ended on SIGTERM -- still unreaped, so
                // the group's id is still its own: what is left of the group ends now.
                child.signalGroup(SIGKILL);
                child.ending = Ending::Killed;
            }
            else if (child.ending != Ending::Terminating && child.leader == Leader::Exited
                     && child.hasOpenStream() && now >= child.leaderExitedAt + tuning.orphanedOutputGrace)
            {
                // The leader is gone, asked to end or not; what is left of its group, or what escaped it,
                // holds a pipe. Ends it, keeps what it wrote.
                child.signalGroup(SIGKILL);
                closeStreams(child);
            }
            if (child.isReapable())
                reapLeader(child);
        }
    }

    /// Keeps what @p child's pipes hold now, and closes them.
    static void closeStreams(Child& child)
    {
        for (auto& stream: child.streams)
            if (stream.pipe.isOpen())
            {
                readStream(stream);
                stream.pipe.reset();
            }
    }

    /// Ends @p child for @p reason without a signal: its leader was reaped by someone else, so its group's
    /// id may be another's by now, and only its pipes are left to give up on. They are closed by the next
    /// round of pump() (applyDeadlines()), which alone closes a descriptor: pump() polls them unlocked.
    static void abandon(Child& child, ProcessCompletion reason) noexcept
    {
        child.endedBy = reason;
        child.ending = Ending::Abandoned;
    }

    /// Asks @p child to end: SIGTERM to its group now, SIGKILL after the grace.
    void terminate(Child& child, ProcessCompletion reason, SteadyTimePoint now) const noexcept
    {
        child.endedBy = reason;
        child.ending = Ending::Terminating;
        child.killAt = now + tuning.terminateGrace;
        child.signalGroup(SIGTERM);
    }

    /// @return When the next deadline of a process falls due by the clock, @p now for one that is due
    ///         already; std::nullopt if none will.
    [[nodiscard]] std::optional<SteadyTimePoint> nextDeadline(SteadyTimePoint now) const
    {
        auto next = std::optional<SteadyTimePoint> {};
        auto const consider = [&next](SteadyTimePoint when) {
            next = next ? std::min(*next, when) : when;
        };
        for (auto const& child: children | std::views::values)
        {
            if (child.hasEnded() || child.isReapable())
                consider(now);
            else if (child.leader == Leader::Reaped)
                consider(child.ending == Ending::Abandoned
                             ? now
                             : child.leaderExitedAt + tuning.orphanedOutputGrace);
            else if (child.ending == Ending::Terminating)
                consider(child.leader == Leader::Exited ? now : child.killAt);
            else
            {
                if (child.ending == Ending::NotAsked)
                    consider(child.deadline);
                if (child.leader == Leader::Exited)
                    consider(child.leaderExitedAt + tuning.orphanedOutputGrace);
            }
        }
        return next;
    }

    /// @return Whether a leader's exit would go unnoticed until the next look, nothing watching for it.
    [[nodiscard]] bool needsReapSlice() const
    {
        return std::ranges::any_of(children | std::views::values, [](Child const& child) {
            return child.leader == Leader::Running && child.exitWatch == ExitWatch::None;
        });
    }

    /// Notes every leader that has exited, without reaping it: the ones nothing watches, and the ones
    /// whose watch reported an exit.
    /// @param now The time of the look.
    /// @param exited The processes whose watch reported an exit.
    void lookAtLeaders(SteadyTimePoint now, std::span<pid_t const> exited)
    {
        for (auto& child: children | std::views::values)
        {
            if (child.leader != Leader::Running)
                continue;
            if (child.exitWatch != ExitWatch::None && !std::ranges::contains(exited, child.pid))
                continue;
            switch (lookAtLeader(child.pid))
            {
                case LeaderLook::Running:
                    // A kqueue reports the exit as it begins, before the leader can be waited for: its one
                    // report is spent, so it is looked at by the slice from now on.
                    if (child.exitWatch == ExitWatch::Queue)
                        child.exitWatch = ExitWatch::None;
                    continue;
                case LeaderLook::Exited:
                    child.leader = Leader::Exited;
                    child.leaderExitedAt = now;
                    break;
                case LeaderLook::Gone:
                    // Reaped by someone else: its exit status is lost, and its id may be reused already.
                    child.leader = Leader::Reaped;
                    child.waitStatus = std::nullopt;
                    child.leaderExitedAt = now;
                    break;
            }
            // Readable from now on; polling it any more would only spin.
            child.exitDescriptor.reset();
        }
    }

    /// Takes every process that has ended out of the table.
    [[nodiscard]] std::vector<std::pair<ProcessToken, Child>> takeEnded()
    {
        auto ended = std::vector<std::pair<ProcessToken, Child>> {};
        for (auto entry = children.begin(); entry != children.end();)
        {
            if (entry->second.hasEnded())
            {
                ended.emplace_back(entry->first, std::move(entry->second));
                entry = children.erase(entry);
            }
            else
                ++entry;
        }
        return ended;
    }

    /// Makes a waiting pump() return.
    void wake() const noexcept
    {
        auto const byte = char { 1 };
        std::ignore = ::write(wakeWrite.get(), &byte, 1);
    }

    /// Empties the wake pipe.
    void drainWake() const noexcept
    {
        auto buffer = std::array<char, 64> {};
        while (::read(wakeRead.get(), buffer.data(), buffer.size()) > 0)
        {
        }
    }

    core::platform::IClock& clock;
    ProcessRunnerTuning tuning;
    OwnedFd wakeRead;  ///< Polled by pump(); non-blocking.
    OwnedFd wakeWrite; ///< Written by wake(); non-blocking, so a full pipe drops the byte.
    OwnedFd exitQueue; ///< Readable once a watched leader exited (ExitWatch::Queue); -1 without kqueue.
    mutable std::mutex mutex;               ///< Guards what follows.
    std::map<ProcessToken, Child> children; ///< Every process started and not yet completed.
    uint64_t nextToken = 1;
};

std::expected<std::unique_ptr<PipedProcessRunner>, ProcessRunnerError> PipedProcessRunner::create(
    core::platform::IClock& clock, ProcessRunnerTuning tuning)
{
    auto wakePipe = makePipe();
    if (!wakePipe || !util::setNonBlocking(wakePipe->write.get()))
        return std::unexpected(ProcessRunnerError::WakeChannelUnavailable);
    return std::make_unique<PipedProcessRunner>(
        Key {}, std::make_unique<State>(clock, tuning, std::move(*wakePipe), makeExitQueue()));
}

PipedProcessRunner::PipedProcessRunner(Key /*key*/, std::unique_ptr<State> state) noexcept:
    _state { std::move(state) }
{
}

PipedProcessRunner::~PipedProcessRunner()
{
    auto const lock = std::scoped_lock { _state->mutex };
    auto killed = std::vector<Child*> {};
    for (auto& child: _state->children | std::views::values)
    {
        if (child.leader == Leader::Reaped)
            continue;
        // Unreaped, the leader holds the group's id: the signal reaches its group and no other.
        child.signalGroup(SIGKILL);
        killed.push_back(&child);
    }
    awaitGroupsGone(std::move(killed));
}

std::expected<ProcessToken, ProcessStartError> PipedProcessRunner::start(ProcessSpec spec,
                                                                         CompletionHandler done)
{
    if (spec.argv.empty())
        return std::unexpected(ProcessStartError::ProgramNotFound);
    if (spec.workingDirectory)
    {
        if (spec.workingDirectory->descriptor() < 0)
            return std::unexpected(ProcessStartError::SpawnFailed);
        if (spec.workingDirectory->isRemoved())
            return std::unexpected(ProcessStartError::DirectoryMissing);
    }
    auto program = programOf(spec);
    if (!program)
        return std::unexpected(ProcessStartError::ProgramNotFound);

    auto output = makePipe();
    auto error = makePipe();
    if (!output || !error)
        return std::unexpected(ProcessStartError::SpawnFailed);
    auto actions = fileActionsFor(spec.workingDirectory, *output, *error);
    if (!actions)
        return std::unexpected(actions.error());
    auto attributes = attributesForChild();
    if (!attributes)
        return std::unexpected(attributes.error());

    auto arguments = std::vector<std::string> { spec.argv };
    auto argumentPointers = pointersTo(arguments);
    auto environment = environmentEntries(spec);
    auto environmentPointers = pointersTo(environment);
    auto pid = pid_t {};
    if (auto const spawned = ::posix_spawn(&pid,
                                           program->c_str(),
                                           actions->get(),
                                           attributes->get(),
                                           argumentPointers.data(),
                                           environmentPointers.data());
        spawned != 0)
        return std::unexpected(startError(spawned));
    // Our copies of the write ends close here; otherwise the pipes never report EOF.
    output->write.reset();
    error->write.reset();

    auto const capOf = [&spec](StreamCapture capture) {
        return capture == StreamCapture::Capture ? spec.outputCap : std::size_t { 0 };
    };
    // Close-on-exec by definition. The pid cannot be reused before it is reaped, which only we do.
    auto exitDescriptor = openPidFd(pid);
    auto const exitWatch = exitDescriptor.isOpen() ? ExitWatch::Pidfd : ExitWatch::None;
    auto child = Child {
        .pid = pid,
        .exitDescriptor = std::move(exitDescriptor),
        .exitWatch = exitWatch,
        .streams = { Stream { .pipe = std::move(output->read),
                              .kept = StreamKeeper { capOf(spec.standardOutput), spec.droppedOutputLines } },
                     Stream { .pipe = std::move(error->read),
                              .kept = StreamKeeper { capOf(spec.standardError), {} } } },
        .deadline = _state->clock.now() + spec.timeout.duration(),
        .ending = Ending::NotAsked,
        .killAt = {},
        .endedBy = std::nullopt,
        .leader = Leader::Running,
        .leaderExitedAt = {},
        .waitStatus = std::nullopt,
        .done = std::move(done)
    };
    auto token = ProcessToken {};
    {
        auto const lock = std::scoped_lock { _state->mutex };
        // The kqueue where there is no pidfd, watched under the lock that also puts the child in the table:
        // pump() reads the queue under it, so no report of this leader's exit is read before the child is
        // there to be told of it. Not trusted for a leader that exited before it was watched.
        if (child.exitWatch == ExitWatch::None)
        {
            if (auto const watched = watchExit(_state->exitQueue.get(), pid); !watched)
                ptyLog()("Not watching the exit of process {}: {}", pid, watched.error().message());
            else if (lookAtLeader(pid) == LeaderLook::Running)
                child.exitWatch = ExitWatch::Queue;
        }
        token = ProcessToken { _state->nextToken++ };
        _state->children.emplace(token, std::move(child));
    }
    _state->wake();
    return token;
}

void PipedProcessRunner::cancel(ProcessToken token)
{
    {
        auto const lock = std::scoped_lock { _state->mutex };
        auto const found = _state->children.find(token);
        if (found == _state->children.end())
            return;
        auto& child = found->second;
        if (child.leader == Leader::Reaped)
            State::abandon(child, ProcessCompletion::Cancelled);
        else if (child.ending == Ending::NotAsked)
            _state->terminate(child, ProcessCompletion::Cancelled, _state->clock.now());
    }
    _state->wake();
}

void PipedProcessRunner::pump(std::chrono::milliseconds maxWait)
{
    /// What a pollfd is.
    enum class Source : uint8_t
    {
        Wake,      ///< The pipe wake() writes.
        Stream,    ///< A process's standard output or error.
        Pidfd,     ///< A process's exit descriptor.
        ExitQueue, ///< The kqueue that reports exits.
    };

    /// Which descriptor of which process a pollfd is.
    struct Watched
    {
        Source source;
        ProcessToken token;
        std::size_t stream = 0; ///< The stream's index, for a Stream.
    };

    auto descriptors = std::vector<pollfd> {};
    auto watched = std::vector<Watched> {};
    auto wait = maxWait;
    {
        auto const lock = std::scoped_lock { _state->mutex };
        auto const now = _state->clock.now();
        _state->applyDeadlines(now);
        if (auto const next = _state->nextDeadline(now))
            wait = std::min(wait,
                            std::max(std::chrono::milliseconds::zero(),
                                     std::chrono::ceil<std::chrono::milliseconds>(*next - now)));
        if (_state->needsReapSlice())
            wait = std::min(wait, ReapSlice);
        descriptors.push_back(pollfd { .fd = _state->wakeRead.get(), .events = POLLIN, .revents = 0 });
        watched.push_back(Watched { .source = Source::Wake, .token = {} });
        if (_state->exitQueue.isOpen())
        {
            descriptors.push_back(pollfd { .fd = _state->exitQueue.get(), .events = POLLIN, .revents = 0 });
            watched.push_back(Watched { .source = Source::ExitQueue, .token = {} });
        }
        for (auto const& [token, child]: _state->children)
        {
            for (auto const index: std::views::iota(std::size_t { 0 }, child.streams.size()))
                if (child.streams[index].pipe.isOpen())
                {
                    descriptors.push_back(
                        pollfd { .fd = child.streams[index].pipe.get(), .events = POLLIN, .revents = 0 });
                    watched.push_back(Watched { .source = Source::Stream, .token = token, .stream = index });
                }
            if (child.exitDescriptor.isOpen())
            {
                descriptors.push_back(
                    pollfd { .fd = child.exitDescriptor.get(), .events = POLLIN, .revents = 0 });
                watched.push_back(Watched { .source = Source::Pidfd, .token = token });
            }
        }
    }

    // Unlocked: start() and cancel() may run meanwhile. Only pump() closes a descriptor -- cancel() merely
    // marks a process abandoned (State::abandon()) -- so none of these is closed under the poll.
    if (::poll(descriptors.data(), descriptors.size(), static_cast<int>(wait.count())) < 0 && errno != EINTR)
        descriptors.clear();

    auto ended = std::vector<std::pair<ProcessToken, Child>> {};
    {
        auto const lock = std::scoped_lock { _state->mutex };
        _state->drainWake();
        auto exited = std::vector<pid_t> {};
        for (auto const index: std::views::iota(std::size_t { 0 }, descriptors.size()))
        {
            auto const& which = watched[index];
            if (descriptors[index].revents == 0)
                continue;
            auto const found = _state->children.find(which.token);
            switch (which.source)
            {
                case Source::Wake: break;
                case Source::Stream:
                    if (found != _state->children.end())
                        readStream(found->second.streams[which.stream]);
                    break;
                case Source::Pidfd:
                    if (found != _state->children.end())
                        exited.push_back(found->second.pid);
                    break;
                case Source::ExitQueue:
                    std::ranges::move(drainExits(_state->exitQueue.get()), std::back_inserter(exited));
                    break;
            }
        }
        auto const now = _state->clock.now();
        _state->lookAtLeaders(now, exited);
        _state->applyDeadlines(now);
        ended = _state->takeEnded();
    }

    // Unlocked, so that a handler may start or cancel a process.
    for (auto& [token, child]: ended)
    {
        auto done = std::move(child.done);
        done(token, std::move(child).exit());
    }
}

void PipedProcessRunner::wake() noexcept
{
    _state->wake();
}

std::size_t PipedProcessRunner::running() const noexcept
{
    auto const lock = std::scoped_lock { _state->mutex };
    return _state->children.size();
}

} // namespace vtpty
