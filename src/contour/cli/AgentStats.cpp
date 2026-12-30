// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentSessionLogJson.hpp>
#include <contour/cli/AgentStats.hpp>
#include <contour/cli/AgentStatsJson.hpp>
#include <contour/cli/ExitStatus.hpp>

#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <expected>
#include <format>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include <glaze/glaze.hpp>
#include <vthost/control/StatusText.hpp>

using namespace std::string_view_literals;

namespace contour::cli
{

namespace
{
    using detail::LineExtent;
    using detail::LineRead;
    using detail::LineReadOptions;
    using detail::LogLine;
    using detail::StatsBlock;
    using detail::StatsLine;
    using detail::StatsUsage;

    /// Format 1 writes a session still running as `"cost":null`, never by leaving the key out.
    constexpr auto WireOptions = glz::opts { .skip_null_members = false };

    /// Where a subagent's log lies, beside the session's: `<project>/<session>/subagents/agent-*.jsonl`.
    constexpr auto SubagentDirectory = "subagents"sv;
    constexpr auto SubagentPrefix = "agent-"sv;
    constexpr auto LogExtension = ".jsonl"sv;

    void addUsage(TokenCounts& tokens, StatsUsage const& usage) noexcept
    {
        tokens.input += usage.inputTokens.value_or(0);
        tokens.output += usage.outputTokens.value_or(0);
        tokens.cacheWrite += usage.cacheCreationInputTokens.value_or(0);
        tokens.cacheRead += usage.cacheReadInputTokens.value_or(0);
        if (usage.outputTokensDetails)
            tokens.thinking += usage.outputTokensDetails->thinkingTokens.value_or(0);
    }

    /// @return The blocks of @p line's message; empty when its content is text, or it has none.
    [[nodiscard]] std::span<StatsBlock const> blocksOf(StatsLine const& line) noexcept
    {
        if (!line.message || !line.message->content)
            return {};
        auto const* blocks = std::get_if<std::vector<StatsBlock>>(&*line.message->content);
        return blocks != nullptr ? std::span<StatsBlock const> { *blocks } : std::span<StatsBlock const> {};
    }

    /// @return Whether @p line is a prompt the user typed: not a tool's result, nor text Claude Code
    /// inserted.
    [[nodiscard]] bool isPrompt(LogEntryTypes const& types, StatsLine const& line) noexcept
    {
        if (!line.promptId || line.isMeta.value_or(false) || line.isSidechain.value_or(false))
            return false;
        return std::ranges::none_of(
            blocksOf(line), [&types](StatsBlock const& block) { return block.type == types.toolResult; });
    }

    /// @return @p line parsed; nothing for a blank line; std::unexpected for one cut or not understood.
    [[nodiscard]] std::expected<std::optional<StatsLine>, std::monostate> parsed(LogLine const& line)
    {
        if (core::trim(line.text).empty())
            return std::nullopt;
        auto fields = StatsLine {};
        if (line.extent == LineExtent::Cut || glz::read<LineReadOptions>(fields, line.text))
            return std::unexpected(std::monostate {});
        return std::optional { std::move(fields) };
    }

    /// @return Like parsed(), counting a line that is not understood in @p notUnderstood.
    [[nodiscard]] std::expected<std::optional<StatsLine>, std::monostate> parsedOrCount(
        LogLine const& line, std::size_t& notUnderstood)
    {
        auto fields = parsed(line);
        if (!fields)
            ++notUnderstood;
        return fields;
    }

    /// @return @p usd rounded to a millionth of a dollar, so that format 1 prints the same bytes for the same
    ///         log whatever sum of floating-point costs Claude Code wrote.
    [[nodiscard]] double roundedUsd(double usd) noexcept
    {
        return std::round(usd * 1'000'000) / 1'000'000;
    }

    // {{{ printing

    /// @return Format 1: the `format` and `session` keys, then @p stats, as one line; OutputFailed when it
    ///         cannot be written.
    [[nodiscard]] std::expected<std::string, TranscriptError> jsonDocument(SessionStats const& stats,
                                                                           std::string_view session)
    {
        auto json = std::string {};
        if (glz::write<WireOptions>(
                glz::merge { glz::obj { "format", StatsFormat, "session", session }, stats }, json))
            return std::unexpected(TranscriptError::OutputFailed);
        json += '\n';
        return json;
    }

    /// @return Such as `152`, `42.0k` or `12.9M`.
    [[nodiscard]] std::string compactCount(uint64_t count)
    {
        if (count < 1'000)
            return std::format("{}", count);
        if (count < 1'000'000)
            return std::format("{:.1f}k", static_cast<double>(count) / 1'000);
        return std::format("{:.1f}M", static_cast<double>(count) / 1'000'000);
    }

    /// @return Such as `45s`, `14m 47s` or `2h 3m`.
    [[nodiscard]] std::string durationText(uint64_t ms)
    {
        auto const seconds = ms / 1'000;
        if (seconds < 60)
            return std::format("{}s", seconds);
        if (seconds < 3'600)
            return std::format("{}m {}s", seconds / 60, seconds % 60);
        return std::format("{}h {}m", seconds / 3'600, (seconds % 3'600) / 60);
    }

    [[nodiscard]] std::string tokensText(TokenCounts const& tokens)
    {
        auto const input = tokens.input + tokens.cacheWrite + tokens.cacheRead;
        auto const hit =
            input == 0
                ? std::string {}
                : std::format(" · {:.1f}% cache hit",
                              100.0 * static_cast<double>(tokens.cacheRead) / static_cast<double>(input));
        return std::format("{} out ({} thinking) · {} in · {} cache read · {} cache write{}",
                           compactCount(tokens.output),
                           compactCount(tokens.thinking),
                           compactCount(tokens.input),
                           compactCount(tokens.cacheRead),
                           compactCount(tokens.cacheWrite),
                           hit);
    }

    /// @param agent What the agent that wrote the log is called to people.
    [[nodiscard]] std::string textStats(SessionStats const& stats,
                                        std::string_view session,
                                        std::string_view agent)
    {
        auto text = std::format("session   {}{}\n",
                                session,
                                stats.writtenBy.empty() ? std::string {}
                                                        : std::format(" ({} {})", agent, stats.writtenBy));
        if (!stats.firstTime.empty())
            text += std::format("time      {} – {} UTC · {} active\n",
                                stats.firstTime,
                                stats.lastTime,
                                durationText(stats.activeMs));
        text += std::format("tokens    {}\n", tokensText(stats.tokens));
        text += stats.cost ? std::format("cost      ${:.2f} as {} reports it · API {} · tools {}\n",
                                         stats.cost->usd,
                                         agent,
                                         durationText(stats.cost->apiMs),
                                         durationText(stats.cost->toolMs))
                           : std::format("cost      not recorded yet: {} records it on exit\n", agent);
        text += std::format("calls     {} API calls · {} API errors · {} prompts\n",
                            stats.apiCalls,
                            stats.apiErrors,
                            stats.prompts);
        auto tools = std::string {};
        for (auto const& tool: stats.tools)
            tools += std::format("{}{} {}", tools.empty() ? "" : " · ", tool.name, tool.calls);
        text += std::format("tools     {} calls{}{} · {} failed\n",
                            stats.toolCalls,
                            tools.empty() ? "" : ": ",
                            tools,
                            stats.toolFailures);
        text += std::format("subagents {} · {} API calls · {}\n",
                            stats.subagents.count,
                            stats.subagents.apiCalls,
                            tokensText(stats.subagents.tokens));
        text += std::format("compacted {} times\n", stats.compactions);
        for (auto const& pullRequest: stats.pullRequests)
            text += std::format("opened    #{} {}\n", pullRequest.number, pullRequest.url);
        return text;
    }
    // }}}

    /// Reads every subagent log beside @p log that was written in the run's directory, into @p reader.
    void readSubagents(SessionStatsReader& reader,
                       std::filesystem::path const& log,
                       std::string_view cwd,
                       core::platform::FileSystem const& fs,
                       ISessionLogOpener& opener)
    {
        auto const directory = log.parent_path() / log.stem() / SubagentDirectory;
        if (opener.isLinkedDirectory(directory))
            return;
        auto entries =
            fs.listDirectory(directory).value_or(std::vector<core::platform::FileSystem::DirectoryEntry> {});
        // The listing's order is the file system's: sorted, so that the same logs add up the same way.
        std::ranges::sort(entries, {}, &core::platform::FileSystem::DirectoryEntry::path);
        auto const root = core::pathFromUtf8(cwd).value_or(std::filesystem::path {});
        for (auto const& entry: entries)
        {
            auto const name = core::pathToUtf8(entry.path.filename());
            if (entry.isDirectory || entry.isSymlink || !name.starts_with(SubagentPrefix)
                || !name.ends_with(LogExtension))
                continue;
            auto stream = opener.open(entry.path);
            if (!stream)
                continue;
            // A subagent's lines are held apart, and taken in only once its log is known to be the run's.
            reader.beginSubagent();
            auto const binding = detail::scanBound(
                **stream, root, [&](LogLine const& line) { return reader.readSubagent(line); });
            if (binding && *binding == detail::Binding::Beneath)
                reader.commitSubagent();
        }
    }
} // namespace

SessionStatsReader::SessionStatsReader(LogEntryTypes const& types): _types { types }
{
}

detail::LineRead SessionStatsReader::read(LogLine const& line)
{
    auto fields = parsedOrCount(line, _stats.notUnderstood);
    if (!fields)
        return LineRead { .parse = detail::LineParse::Failed, .cwd = std::nullopt };
    if (!*fields)
        return LineRead {};
    take(**fields);
    return LineRead { .parse = detail::LineParse::Parsed, .cwd = detail::stringOf((**fields).cwd) };
}

void SessionStatsReader::take(StatsLine const& entry)
{
    if (entry.timestamp)
    {
        if (_stats.firstTime.empty())
            _stats.firstTime = vthost::control::sanitizeStatusText(*entry.timestamp, MaxStatsFieldBytes);
        _stats.lastTime = vthost::control::sanitizeStatusText(*entry.timestamp, MaxStatsFieldBytes);
    }
    if (entry.version)
        _stats.writtenBy = vthost::control::sanitizeStatusText(*entry.version, MaxStatsFieldBytes);

    if (entry.type == _types.assistant)
    {
        if (entry.isApiErrorMessage.value_or(false))
        {
            ++_stats.apiErrors;
            return;
        }
        // A sidechain written into the session's own log, as Claude Code once did, is a subagent's.
        auto const isSidechain = entry.isSidechain.value_or(false);
        auto& tokens = isSidechain ? _stats.subagents.tokens : _stats.tokens;
        auto& calls = isSidechain ? _stats.subagents.apiCalls : _stats.apiCalls;
        if (entry.message && entry.message->id && entry.message->usage
            && _messages.insert(*entry.message->id).second)
        {
            addUsage(tokens, *entry.message->usage);
            ++calls;
        }
        for (auto const& block: blocksOf(entry))
            if (block.type == _types.toolUse)
            {
                ++_stats.toolCalls;
                auto const name =
                    vthost::control::sanitizeStatusText(block.name.value_or(""), MaxStatsFieldBytes);
                ++_toolCalls[name];
            }
    }
    else if (entry.type == _types.user)
    {
        if (isPrompt(_types, entry))
            ++_stats.prompts;
        _stats.toolFailures +=
            static_cast<uint64_t>(std::ranges::count_if(blocksOf(entry), [this](StatsBlock const& block) {
                return block.type == _types.toolResult && block.isError.value_or(false);
            }));
    }
    else if (entry.type == _types.system && entry.subtype == _types.turnDuration)
        _stats.activeMs += entry.durationMs.value_or(0);
    else if (entry.type == _types.system && entry.subtype == _types.compactBoundary)
        ++_stats.compactions;
    else if (entry.type == _types.prLink && entry.prNumber && entry.prUrl)
    {
        auto link =
            PullRequestLink { .number = *entry.prNumber,
                              .url = vthost::control::sanitizeStatusText(*entry.prUrl, MaxStatsUrlBytes) };
        if (_stats.pullRequests.size() < MaxStatsPullRequests
            && !std::ranges::contains(_stats.pullRequests, link))
            _stats.pullRequests.push_back(std::move(link));
    }
    else if (entry.type == _types.costState && entry.totalCostUsd)
        // A resumed session records again on each exit: the last record covers it all.
        _stats.cost = SessionCost { .usd = roundedUsd(*entry.totalCostUsd),
                                    .apiMs = entry.totalApiMs.value_or(0),
                                    .apiMsWithoutRetries = entry.totalApiMsWithoutRetries.value_or(0),
                                    .toolMs = entry.totalToolMs.value_or(0),
                                    .totalMs = entry.totalMs.value_or(0),
                                    .linesAdded = entry.totalLinesAdded.value_or(0),
                                    .linesRemoved = entry.totalLinesRemoved.value_or(0) };
}

void SessionStatsReader::beginSubagent()
{
    _subagent = SubagentTally {};
}

detail::LineRead SessionStatsReader::readSubagent(LogLine const& line)
{
    auto fields = parsedOrCount(line, _subagent.notUnderstood);
    if (!fields)
        return LineRead { .parse = detail::LineParse::Failed, .cwd = std::nullopt };
    if (!*fields)
        return LineRead {};
    auto& entry = **fields;
    if (entry.type == _types.assistant && !entry.isApiErrorMessage.value_or(false) && entry.message
        && entry.message->id && entry.message->usage && _subagent.messages.insert(*entry.message->id).second)
    {
        addUsage(_subagent.tokens, *entry.message->usage);
        ++_subagent.apiCalls;
    }
    return LineRead { .parse = detail::LineParse::Parsed, .cwd = detail::stringOf(entry.cwd) };
}

void SessionStatsReader::commitSubagent()
{
    ++_stats.subagents.count;
    _stats.subagents.apiCalls += _subagent.apiCalls;
    _stats.subagents.tokens.input += _subagent.tokens.input;
    _stats.subagents.tokens.output += _subagent.tokens.output;
    _stats.subagents.tokens.thinking += _subagent.tokens.thinking;
    _stats.subagents.tokens.cacheWrite += _subagent.tokens.cacheWrite;
    _stats.subagents.tokens.cacheRead += _subagent.tokens.cacheRead;
    _stats.notUnderstood += _subagent.notUnderstood;
}

SessionStats SessionStatsReader::finish() &&
{
    auto tools = std::vector<ToolCount> {};
    tools.reserve(_toolCalls.size());
    for (auto& [name, calls]: _toolCalls)
        tools.push_back(ToolCount { .name = name, .calls = calls });
    std::ranges::sort(tools, [](ToolCount const& a, ToolCount const& b) {
        return a.calls != b.calls ? a.calls > b.calls : a.name < b.name;
    });
    if (tools.size() > MaxStatsTools)
        tools.resize(MaxStatsTools);
    _stats.tools = std::move(tools);
    return std::move(_stats);
}

int runAgentStats(StatsRequest const& request,
                  core::Environment const& env,
                  core::platform::FileSystem const& fs,
                  ISessionLogOpener& opener,
                  std::ostream& out,
                  std::ostream& err)
{
    if (request.format != StatsFormat)
        return detail::refuse(
            err,
            TranscriptError::UnsupportedFormat,
            std::format("unsupported stats format {}; this contour prints {}", request.format, StatsFormat));
    auto const* const agent = findLogTarget(request.agent);
    if (agent == nullptr)
        return detail::refuse(
            err, TranscriptError::UnsupportedAgent, detail::unsupportedAgentMessage(request.agent));
    auto const scan =
        detail::scanWith<SessionStatsReader>([&] { return SessionStatsReader { agent->logs->entryTypes }; },
                                             [](SessionStatsReader&& reader) { return std::move(reader); });
    auto const query =
        detail::SessionLogQuery { .agent = *agent, .session = request.session, .cwd = request.cwd };
    auto located = detail::locateSessionLog(query, env, fs, opener, scan);
    if (!located)
        return detail::refuse(err, located.error().error, detail::lookupMessage(located.error(), query));
    auto& reader = located->result;
    readSubagents(reader, located->log, request.cwd, fs, opener);
    auto const stats = std::move(reader).finish();
    auto const printed = [&]() -> std::expected<std::string, TranscriptError> {
        switch (request.output)
        {
            case ReportOutput::Text: return textStats(stats, request.session, agent->label);
            case ReportOutput::Json: return jsonDocument(stats, request.session);
        }
        return std::unexpected(TranscriptError::UnsupportedFormat);
    }();
    if (!printed)
        return detail::refuse(err, printed.error(), "the session's stats could not be written");
    out << *printed;
    return exitCode(ExitStatus::Ok);
}

} // namespace contour::cli
