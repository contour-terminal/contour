// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentSessionLog.hpp>
#include <contour/cli/AgentSessionLogJson.hpp>
#include <contour/cli/ExitStatus.hpp>

#include <vtpty/PathContainment.hpp>

#include <core/Utf8Path.hpp>

#include <format>
#include <utility>

#include <glaze/glaze.hpp>
#include <vtcontrol/Uuid.hpp>
#include <vthost/control/StatusText.hpp>

using namespace std::string_view_literals;

namespace contour::cli
{

namespace
{
    using detail::Binding;
    using detail::LogLine;

    /// How many bytes a read takes from the log at a time.
    constexpr std::size_t ChunkBytes = std::size_t { 64 } * 1024;

    /// @return The `cwd` of @p line, read on its own: for a line the verb's own reading could not take. It is
    ///         read up to the `cwd` key alone, so that a line cut at MaxLogLineBytes, as an agent writes a
    ///         large tool result, is still checked against the run's directory when it names one before the
    ///         cut. A line that names none before it, or does not parse up to it, names none.
    [[nodiscard]] std::optional<std::string> cwdOf(LogLine const& line)
    {
        auto fields = detail::CwdField {};
        if (glz::read<detail::PartialLineReadOptions>(fields, line.text))
            return std::nullopt;
        return std::move(fields.cwd);
    }

    /// Judges the `cwd`s of a log against the run's directory, remembering the last: an agent writes the same
    /// one on line after line.
    class BindingJudge
    {
      public:
        explicit BindingJudge(std::filesystem::path const& root): _root { root } {}

        [[nodiscard]] Binding of(std::string const& cwd)
        {
            if (!_last || _last->first != cwd)
            {
                auto const path = core::pathFromUtf8(cwd);
                _last = std::pair { cwd,
                                    path && vtpty::isAtOrBeneath(*path, _root, vtpty::NativePathCase)
                                        ? Binding::Beneath
                                        : Binding::Outside };
            }
            return _last->second;
        }

      private:
        std::filesystem::path const& _root;
        std::optional<std::pair<std::string, Binding>> _last;
    };

    [[nodiscard]] std::optional<std::filesystem::path> pathOf(std::optional<std::string> const& text)
    {
        if (!text || text->empty())
            return std::nullopt;
        auto path = core::pathFromUtf8(*text);
        return path ? std::optional { *path } : std::nullopt;
    }

    /// @return The agent's configuration directory: its variable's, else its name in the agent's home: where
    ///         the agent itself looks.
    [[nodiscard]] std::optional<std::filesystem::path> configDirectory(AgentTarget const& agent,
                                                                       core::Environment const& env)
    {
        if (auto const config = pathOf(env.get(agent.configDirEnv)))
            return config;
        if (auto const home = agentHome(env))
            return *home / agent.defaultDir;
        return std::nullopt;
    }

    /// How a refusal exits.
    [[nodiscard]] ExitStatus statusOf(TranscriptError error) noexcept
    {
        switch (error)
        {
            case TranscriptError::BadSession:
            case TranscriptError::BadDirectory:
            case TranscriptError::UnsupportedFormat:
            case TranscriptError::UnsupportedAgent: return ExitStatus::BadUsage;
            case TranscriptError::NoLog:
            case TranscriptError::PageOutOfRange: return ExitStatus::TargetNotFound;
            case TranscriptError::NoConfigDirectory:
            case TranscriptError::AmbiguousLog:
            case TranscriptError::NotRegular:
            case TranscriptError::Unreadable:
            case TranscriptError::OutputFailed: return ExitStatus::Failed;
        }
        return ExitStatus::Failed;
    }
} // namespace

bool isCanonicalSessionId(std::string_view session)
{
    return vtcontrol::isCanonicalUuid(session);
}

namespace detail
{
    LineReader::LineReader(std::istream& in): _in { in }, _chunk(ChunkBytes)
    {
    }

    std::optional<LogLine> LineReader::next()
    {
        _line.clear();
        auto extent = LineExtent::Whole;
        while (fill())
        {
            auto const available = std::string_view { _chunk.data() + _begin, _end - _begin };
            auto const newline = available.find('\n');
            auto const taken = available.substr(0, newline);
            if (extent == LineExtent::Whole)
            {
                auto const room = MaxLogLineBytes - _line.size();
                _line.append(taken.substr(0, room));
                if (taken.size() > room)
                    extent = LineExtent::Cut;
            }
            _begin += taken.size();
            if (newline != std::string_view::npos)
            {
                ++_begin;
                return LogLine { .text = _line, .extent = extent };
            }
        }
        return std::nullopt;
    }

    bool LineReader::fill()
    {
        if (_begin < _end)
            return true;
        if (!_in.good())
            return false;
        _in.read(_chunk.data(), static_cast<std::streamsize>(_chunk.size()));
        _begin = 0;
        _end = static_cast<std::size_t>(_in.gcount());
        return _end > 0;
    }

    std::expected<Binding, TranscriptError> scanBound(std::istream& log,
                                                      std::filesystem::path const& root,
                                                      LineSink const& sink)
    {
        auto reader = LineReader { log };
        auto binding = Binding::NoDirectory;
        auto judge = BindingJudge { root };
        while (auto const line = reader.next())
        {
            auto read = sink(*line);
            if (auto const cwd = read.parse == LineParse::Parsed ? std::move(read.cwd) : cwdOf(*line))
                binding = judge.of(*cwd);
            if (binding == Binding::Outside)
                break;
        }
        if (reader.failed())
            return std::unexpected(TranscriptError::Unreadable);
        return binding;
    }

    std::expected<LogCandidates, LookupFailure> findLogCandidates(SessionLogQuery query,
                                                                  core::Environment const& env,
                                                                  core::platform::FileSystem const& fs,
                                                                  ISessionLogOpener& opener)
    {
        if (!isCanonicalSessionId(query.session))
            return std::unexpected(
                LookupFailure { .error = TranscriptError::BadSession, .directory = {}, .logs = {} });
        auto root = core::pathFromUtf8(query.cwd).value_or(std::filesystem::path {});
        if (!root.is_absolute())
            return std::unexpected(
                LookupFailure { .error = TranscriptError::BadDirectory, .directory = {}, .logs = {} });
        auto const config = configDirectory(query.agent, env);
        if (!config)
            return std::unexpected(
                LookupFailure { .error = TranscriptError::NoConfigDirectory, .directory = {}, .logs = {} });
        auto candidates = LogCandidates { .projects = *config / query.agent.logs->projectsDirectory,
                                          .root = std::move(root),
                                          .logs = {} };
        auto const fileName = std::filesystem::path { std::string { query.session } + ".jsonl" };
        for (auto const& entry: fs.listDirectory(candidates.projects)
                                    .value_or(std::vector<core::platform::FileSystem::DirectoryEntry> {}))
        {
            if (!entry.isDirectory || entry.isSymlink || opener.isLinkedDirectory(entry.path))
                continue;
            auto candidate = entry.path / fileName;
            if (fs.exists(candidate) || fs.isSymlink(candidate))
                candidates.logs.push_back(std::move(candidate));
        }
        return candidates;
    }

    LookupFailure lookupFailureOf(std::filesystem::path projects,
                                  std::vector<std::filesystem::path> bound,
                                  std::optional<LookupFailure> unreadable)
    {
        if (bound.empty() && unreadable)
            return std::move(*unreadable);
        return LookupFailure { .error =
                                   bound.empty() ? TranscriptError::NoLog : TranscriptError::AmbiguousLog,
                               .directory = std::move(projects),
                               .logs = std::move(bound) };
    }

    std::string unsupportedAgentMessage(std::string_view agent)
    {
        auto supported = std::string {};
        for (auto const& target: AgentTargets)
            if (target.logs)
                supported += std::format("{}{}", supported.empty() ? "" : ", ", target.name);
        return std::format("unsupported agent {}; this contour reads the session logs of: {}",
                           vthost::control::sanitizeStatusText(agent, MaxLogMessageFieldBytes),
                           supported);
    }

    std::string printable(std::filesystem::path path)
    {
        return vthost::control::sanitizeStatusText(core::pathToUtf8(path.make_preferred()),
                                                   MaxLogMessageFieldBytes);
    }

    std::string lookupMessage(LookupFailure const& failure, SessionLogQuery query)
    {
        auto const firstLog = failure.logs.empty() ? std::string {} : printable(failure.logs.front());
        switch (failure.error)
        {
            case TranscriptError::BadSession:
                return std::format("not a session id: {}",
                                   vthost::control::sanitizeStatusText(query.session));
            case TranscriptError::BadDirectory:
                return std::format("--cwd must be an absolute directory, not '{}'",
                                   vthost::control::sanitizeStatusText(query.cwd, MaxLogMessageFieldBytes));
            case TranscriptError::NoConfigDirectory:
                return std::format("no {} configuration directory: none of {} and {} is set",
                                   query.agent.label,
                                   query.agent.configDirEnv,
                                   AgentHomeVariable);
            case TranscriptError::NoLog:
                return std::format("no session log for {} in {} under {}",
                                   query.session,
                                   vthost::control::sanitizeStatusText(query.cwd, MaxLogMessageFieldBytes),
                                   printable(failure.directory));
            case TranscriptError::AmbiguousLog:
                return std::format("two session logs for {} in {}: {}, {}",
                                   query.session,
                                   vthost::control::sanitizeStatusText(query.cwd, MaxLogMessageFieldBytes),
                                   firstLog,
                                   failure.logs.size() > 1 ? printable(failure.logs[1]) : std::string {});
            case TranscriptError::NotRegular: return std::format("{} is not a regular file", firstLog);
            case TranscriptError::Unreadable: return std::format("{}: cannot be read", firstLog);
            case TranscriptError::PageOutOfRange:
            case TranscriptError::UnsupportedFormat:
            case TranscriptError::UnsupportedAgent:
            case TranscriptError::OutputFailed: break;
        }
        return {};
    }

    int refuse(std::ostream& err, TranscriptError error, std::string_view message)
    {
        err << message << '\n';
        return exitCode(statusOf(error));
    }
} // namespace detail

} // namespace contour::cli
