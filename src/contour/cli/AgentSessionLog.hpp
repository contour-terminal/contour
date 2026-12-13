// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// An agent's session log, as `contour agent transcript` and `contour agent stats` read it (Claude Code's is
/// the one supported today; AgentTargets says where an agent keeps its logs): found by its session UUID
/// under the agent's projects directory, opened without following a link or blocking on a
/// FIFO, bound to the run by the directories its entries were written in, and read one bounded line at a
/// time. What a verb does with each line is its own; finding, binding and reading the log are shared here.

#include <contour/cli/AgentSkill.hpp>

#include <core/Environment.hpp>
#include <core/platform/FileSystem.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace contour::cli
{

/// The most bytes of one log line held in memory; the rest of a longer line is discarded unread.
inline constexpr std::size_t MaxLogLineBytes = std::size_t { 1024 } * 1024;

/// The most bytes of a path or a directory a refusal names.
inline constexpr std::size_t MaxLogMessageFieldBytes = 2048;

/// Why a session log could not be read, or what was asked of it could not be answered: the refusals of both
/// verbs that read one.
enum class TranscriptError : uint8_t
{
    NoConfigDirectory =
        0,             ///< Neither the agent's configuration-directory variable nor its home variable is set.
    BadSession,        ///< The session is not a canonical (lower-case) UUID.
    BadDirectory,      ///< The run's directory is not an absolute path.
    NoLog,             ///< No log of that session was written in the run's directory.
    AmbiguousLog,      ///< Two logs of that session were.
    NotRegular,        ///< The log is a link, a FIFO, a directory or a device.
    Unreadable,        ///< The log could not be opened or read.
    PageOutOfRange,    ///< Page 0, or a page past the last.
    UnsupportedFormat, ///< An output format this contour does not print.
    UnsupportedAgent,  ///< An agent whose session logs this contour does not read.
    OutputFailed,      ///< What was read could not be written in the format asked for.
};

/// Opens a session log without following a link and without blocking; a regular file only. Also tells a
/// projects directory that is a link (a symbolic link, or on Windows a junction) from a real one.
class ISessionLogOpener
{
  public:
    ISessionLogOpener() = default;
    virtual ~ISessionLogOpener() = default;
    ISessionLogOpener(ISessionLogOpener const&) = delete;
    ISessionLogOpener& operator=(ISessionLogOpener const&) = delete;
    ISessionLogOpener(ISessionLogOpener&&) = delete;
    ISessionLogOpener& operator=(ISessionLogOpener&&) = delete;

    /// @param log The log's path.
    /// @return A stream of its bytes; NotRegular for a link or anything but a regular file, Unreadable when
    ///         it cannot be opened.
    [[nodiscard]] virtual std::expected<std::unique_ptr<std::istream>, TranscriptError> open(
        std::filesystem::path const& log) = 0;

    /// @param directory A directory in an agent's projects directory.
    /// @return Whether it is a link to elsewhere -- a symbolic link, or a junction or other reparse point on
    ///         Windows -- whose logs are not looked at.
    [[nodiscard]] virtual bool isLinkedDirectory(std::filesystem::path const& directory) = 0;
};

/// @return The opener of the real file system (`O_NOFOLLOW|O_NONBLOCK` + `fstat`; on Windows a reparse point
///         is opened as itself and must be a disk file).
[[nodiscard]] std::unique_ptr<ISessionLogOpener> makeNativeSessionLogOpener();

/// What both verbs that read a session log are asked: which log, and how to print what they find in it.
struct SessionLogRequest
{
    std::string agent = std::string { DefaultLogAgent }; ///< The agent whose log it is.
    std::string session;                                 ///< The session UUID.
    std::string cwd;     ///< The run's directory; every entry's must lie beneath it.
    uint32_t format = 1; ///< The output format asked for; each verb prints format 1 today.
    ReportOutput output = ReportOutput::Text; ///< How to print it.
};

/// @param session A session id as given.
/// @return Whether it is a canonical UUID: 8-4-4-4-12 lower-case hexadecimal digits.
[[nodiscard]] bool isCanonicalSessionId(std::string_view session);

namespace detail
{
    /// Whether a line was held whole or cut at MaxLogLineBytes.
    enum class LineExtent : uint8_t
    {
        Whole = 0,
        Cut,
    };

    /// One line of a log, as held.
    struct LogLine
    {
        std::string_view text;                 ///< What was kept of it, without its newline.
        LineExtent extent = LineExtent::Whole; ///< Whether that is all of it.
    };

    /// Reads a log one newline-terminated line at a time, holding at most MaxLogLineBytes of a line; the rest
    /// of a longer one is read through and discarded. A last line without its newline is never returned: it
    /// is still being written.
    class LineReader
    {
      public:
        /// @param in The log; it must outlive the reader.
        explicit LineReader(std::istream& in);

        /// @return The next whole line; nothing at the end, or before a last line still being written.
        [[nodiscard]] std::optional<LogLine> next();

        /// @return Whether reading stopped on an error rather than at the end.
        [[nodiscard]] bool failed() const { return _in.bad(); }

      private:
        [[nodiscard]] bool fill();

        std::istream& _in;
        std::vector<char> _chunk;
        std::size_t _begin = 0;
        std::size_t _end = 0;
        std::string _line;
    };

    /// Whether a log belongs to the run.
    enum class Binding : uint8_t
    {
        NoDirectory = 0, ///< No entry carries a `cwd`: nothing ties the log to the run.
        Beneath,         ///< Every `cwd` lies at or beneath the run's directory, and one entry carries one.
        Outside,         ///< An entry was written outside it; the read stopped there.
    };

    /// Whether a verb could read a line.
    enum class LineParse : uint8_t
    {
        Parsed = 0, ///< The line was read; `LineRead::cwd` is what it named.
        Failed,     ///< The line was cut, or is not what the verb reads: its `cwd` is looked for on its own.
    };

    /// What a verb made of one line, which it parsed once: the directory the entry was written in comes out
    /// of that same parse, so that binding the log to the run reads no line twice.
    struct LineRead
    {
        LineParse parse = LineParse::Parsed;
        std::optional<std::string> cwd; ///< The entry's `cwd`, when it is read and names one.
    };

    /// What a verb does with each line of a log it reads.
    using LineSink = std::function<LineRead(LogLine const&)>;

    /// Reads @p log in one pass, handing each line to @p sink and checking every entry's `cwd` (as the sink
    /// read it) against @p root as it goes, up to the first entry written outside @p root, which the sink has
    /// been given too: what it made of a log that is not beneath @p root is not to be used.
    /// @return How the log is bound to the run; Unreadable when reading failed.
    [[nodiscard]] std::expected<Binding, TranscriptError> scanBound(std::istream& log,
                                                                    std::filesystem::path const& root,
                                                                    LineSink const& sink);

    /// What one candidate log's scan made of it: how it is bound to the run, and what the verb read from it.
    template <typename Result>
    struct ScannedLog
    {
        Binding binding = Binding::NoDirectory; ///< How the log is bound to the run.
        Result result;                          ///< What the verb read from it.
    };

    /// Reads one candidate log, with state of its own: scanBound() with a fresh sink, whose result it returns
    /// beside the binding, so that the log found and what was read from it can never part.
    template <typename Result>
    using CandidateScan = std::function<std::expected<ScannedLog<Result>, TranscriptError>(
        std::istream&, std::filesystem::path const&)>;

    /// Builds the CandidateScan of a verb that reads each candidate with a reader of its own.
    /// @param makeReader Makes a fresh reader, whose `read(LogLine const&)` is the scan's LineSink.
    /// @param finish Turns the reader, once the scan read the log, into the Result.
    /// @return The scan: scanBound() fed to a fresh reader, its binding beside what @p finish made of it.
    template <typename Result, typename MakeReader, typename Finish>
    [[nodiscard]] CandidateScan<Result> scanWith(MakeReader makeReader, Finish finish)
    {
        return [makeReader = std::move(makeReader), finish = std::move(finish)](
                   std::istream& log,
                   std::filesystem::path const& root) -> std::expected<ScannedLog<Result>, TranscriptError> {
            auto reader = makeReader();
            return scanBound(log, root, [&reader](LogLine const& line) { return reader.read(line); })
                .transform([&](Binding binding) {
                    return ScannedLog<Result> { .binding = binding, .result = finish(std::move(reader)) };
                });
        };
    }

    /// What is looked for: a session's log, written in a run's directory.
    struct SessionLogQuery
    {
        AgentTarget const& agent; ///< The agent; its `logs` are set.
        std::string_view session; ///< The session UUID.
        std::string_view cwd;     ///< The run's directory; every entry's must lie beneath it.
    };

    /// The session's one log.
    template <typename Result>
    struct LocatedLog
    {
        std::filesystem::path log; ///< Its path.
        Result result;             ///< What the CandidateScan read from it.
    };

    /// Why no log was found, with the paths a message names.
    struct LookupFailure
    {
        TranscriptError error = TranscriptError::NoLog;
        std::filesystem::path directory; ///< The projects directory searched.
        std::vector<std::filesystem::path> logs;
    };

    /// The logs that may be the session's: every `<config>/<projects>/*/<session>.jsonl` not reached through
    /// a link.
    struct LogCandidates
    {
        std::filesystem::path projects;          ///< The projects directory searched.
        std::filesystem::path root;              ///< The run's directory, as a path.
        std::vector<std::filesystem::path> logs; ///< The candidates, in the listing's order.
    };

    /// Checks the query and lists the candidates of its log.
    /// @return The candidates; else why the query cannot be answered.
    [[nodiscard]] std::expected<LogCandidates, LookupFailure> findLogCandidates(
        SessionLogQuery query,
        core::Environment const& env,
        core::platform::FileSystem const& fs,
        ISessionLogOpener& opener);

    /// @param projects The projects directory searched.
    /// @param bound Every candidate bound to the run: none, or more than one.
    /// @param unreadable The first candidate that could not be read, if any.
    /// @return Why no one log was found: the unreadable candidate when none is bound, else NoLog or
    ///         AmbiguousLog.
    [[nodiscard]] LookupFailure lookupFailureOf(std::filesystem::path projects,
                                                std::vector<std::filesystem::path> bound,
                                                std::optional<LookupFailure> unreadable);

    /// Finds the session's log, `<config>/<projects>/*/<session>.jsonl` whose entries carry a `cwd` and were
    /// all written at or beneath the query's directory: opens each candidate once and has @p scan read it.
    /// A candidate that cannot be opened or read is passed over: it is not known to be bound, and it is
    /// reported only if no other candidate is.
    /// @return The one bound log, with what @p scan read from it; else why none, or more than one, was found.
    template <typename Result>
    [[nodiscard]] std::expected<LocatedLog<Result>, LookupFailure> locateSessionLog(
        SessionLogQuery query,
        core::Environment const& env,
        core::platform::FileSystem const& fs,
        ISessionLogOpener& opener,
        CandidateScan<Result> const& scan)
    {
        return findLogCandidates(query, env, fs, opener)
            .and_then(
                [&](LogCandidates const& candidates) -> std::expected<LocatedLog<Result>, LookupFailure> {
                    // The first bound log is kept whole; of any other only its path, which a failure names.
                    auto first = std::optional<LocatedLog<Result>> {};
                    auto boundPaths = std::vector<std::filesystem::path> {};
                    auto unreadable = std::optional<LookupFailure> {};
                    for (auto const& candidate: candidates.logs)
                    {
                        auto scanned =
                            opener.open(candidate).and_then([&](std::unique_ptr<std::istream> const& stream) {
                                return scan(*stream, candidates.root);
                            });
                        if (!scanned)
                        {
                            if (!unreadable)
                                unreadable = LookupFailure { .error = scanned.error(),
                                                             .directory = candidates.projects,
                                                             .logs = { candidate } };
                            continue;
                        }
                        if (scanned->binding != Binding::Beneath)
                            continue;
                        boundPaths.push_back(candidate);
                        if (!first)
                            first.emplace(LocatedLog<Result> { .log = candidate,
                                                               .result = std::move(scanned->result) });
                    }
                    if (boundPaths.size() == 1)
                        return std::move(*first);
                    return std::unexpected(
                        lookupFailureOf(candidates.projects, std::move(boundPaths), std::move(unreadable)));
                });
    }

    /// @return The one line a lookup failure prints.
    [[nodiscard]] std::string lookupMessage(LookupFailure const& failure, SessionLogQuery query);

    /// @param agent The agent a request named.
    /// @return The one line a refusal of an agent whose logs are not read prints, naming those that are.
    [[nodiscard]] std::string unsupportedAgentMessage(std::string_view agent);

    /// @return @p path as a message names it: with the platform's own separator throughout, sanitised.
    [[nodiscard]] std::string printable(std::filesystem::path path);

    /// Prints @p message, a refusal, on @p err.
    /// @return The exit code @p error refuses with.
    [[nodiscard]] int refuse(std::ostream& err, TranscriptError error, std::string_view message);
} // namespace detail

} // namespace contour::cli
