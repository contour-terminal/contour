// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The shapes `contour agent stats` reads from a session log, and how SessionStats is written as format 1;
/// only AgentStats.cpp includes this header. Glaze reflects only types with linkage, so these cannot sit in
/// that file's anonymous namespace. The log's keys are Claude Code's, mapped by name below. Format 1 is the
/// domain types themselves: their member names are its keys, SessionStats' table is its key order.

#include <contour/cli/AgentStats.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <glaze/glaze.hpp>

namespace contour::cli::detail
{

/// `message.usage.output_tokens_details`.
struct StatsOutputDetails
{
    std::optional<uint64_t> thinkingTokens;
};

/// `message.usage`: one API response's tokens.
struct StatsUsage
{
    std::optional<uint64_t> inputTokens;
    std::optional<uint64_t> outputTokens;
    std::optional<uint64_t> cacheCreationInputTokens;
    std::optional<uint64_t> cacheReadInputTokens;
    std::optional<StatsOutputDetails> outputTokensDetails;
};

/// One block of a message's content; its text, input and result are skipped unread.
struct StatsBlock
{
    std::string type;
    std::optional<std::string> name;
    std::optional<bool> isError;
};

/// A line's `message`.
struct StatsMessage
{
    std::optional<std::string> id;
    std::optional<StatsUsage> usage;
    std::optional<std::variant<std::string, std::vector<StatsBlock>>> content;
};

/// What a line is read into; every other key is skipped.
struct StatsLine
{
    std::string type;
    std::optional<std::string> subtype;
    std::optional<std::string> timestamp;
    std::optional<std::string> version;
    /// The directory the entry was written in; read as any value, so that one that is no string (a
    /// malformed line) is no reason to lose the line's usage. See cwdOf().
    std::optional<glz::generic> cwd;
    std::optional<std::string> promptId;
    std::optional<bool> isMeta;
    std::optional<bool> isSidechain;
    std::optional<bool> isApiErrorMessage;
    std::optional<StatsMessage> message;
    std::optional<uint64_t> durationMs; ///< `turn_duration`: the turn's working time.
    std::optional<uint64_t> prNumber;   ///< `pr-link`.
    std::optional<std::string> prUrl;   ///< `pr-link`.
    std::optional<double> totalCostUsd; ///< `cost-state`, as are the rest.
    std::optional<uint64_t> totalApiMs;
    std::optional<uint64_t> totalApiMsWithoutRetries;
    std::optional<uint64_t> totalToolMs;
    std::optional<uint64_t> totalMs;
    std::optional<uint64_t> totalLinesAdded;
    std::optional<uint64_t> totalLinesRemoved;
};

/// @return @p value's string; nothing if it holds none, or is no string.
[[nodiscard]] inline std::optional<std::string> stringOf(std::optional<glz::generic> const& value)
{
    if (value && value->is_string())
        return value->get_string();
    return std::nullopt;
}

} // namespace contour::cli::detail

// Glaze finds each table by this spelling, as the standard library finds `value_type`.
template <>
struct glz::meta<contour::cli::detail::StatsOutputDetails>
{
    using T = contour::cli::detail::StatsOutputDetails;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("thinking_tokens", &T::thinkingTokens);
};

template <>
struct glz::meta<contour::cli::detail::StatsUsage>
{
    using T = contour::cli::detail::StatsUsage;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("input_tokens",
                                              &T::inputTokens,
                                              "output_tokens",
                                              &T::outputTokens,
                                              "cache_creation_input_tokens",
                                              &T::cacheCreationInputTokens,
                                              "cache_read_input_tokens",
                                              &T::cacheReadInputTokens,
                                              "output_tokens_details",
                                              &T::outputTokensDetails);
};

template <>
struct glz::meta<contour::cli::detail::StatsBlock>
{
    using T = contour::cli::detail::StatsBlock;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("type", &T::type, "name", &T::name, "is_error", &T::isError);
};

template <>
struct glz::meta<contour::cli::detail::StatsLine>
{
    using T = contour::cli::detail::StatsLine;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("type",
                                              &T::type,
                                              "subtype",
                                              &T::subtype,
                                              "timestamp",
                                              &T::timestamp,
                                              "version",
                                              &T::version,
                                              "cwd",
                                              &T::cwd,
                                              "promptId",
                                              &T::promptId,
                                              "isMeta",
                                              &T::isMeta,
                                              "isSidechain",
                                              &T::isSidechain,
                                              "isApiErrorMessage",
                                              &T::isApiErrorMessage,
                                              "message",
                                              &T::message,
                                              "durationMs",
                                              &T::durationMs,
                                              "prNumber",
                                              &T::prNumber,
                                              "prUrl",
                                              &T::prUrl,
                                              "totalCostUSD",
                                              &T::totalCostUsd,
                                              "totalAPIDuration",
                                              &T::totalApiMs,
                                              "totalAPIDurationWithoutRetries",
                                              &T::totalApiMsWithoutRetries,
                                              "totalToolDuration",
                                              &T::totalToolMs,
                                              "totalDuration",
                                              &T::totalMs,
                                              "totalLinesAdded",
                                              &T::totalLinesAdded,
                                              "totalLinesRemoved",
                                              &T::totalLinesRemoved);
};

/// Format 1's keys, in their contract order; the nested domain types take their member names.
template <>
struct glz::meta<contour::cli::SessionStats>
{
    using T = contour::cli::SessionStats;
    // NOLINTNEXTLINE(readability-identifier-naming)
    static constexpr auto value = glz::object("writtenBy",
                                              &T::writtenBy,
                                              "first",
                                              &T::firstTime,
                                              "last",
                                              &T::lastTime,
                                              "tokens",
                                              &T::tokens,
                                              "apiCalls",
                                              &T::apiCalls,
                                              "apiErrors",
                                              &T::apiErrors,
                                              "prompts",
                                              &T::prompts,
                                              "activeMs",
                                              &T::activeMs,
                                              "toolCalls",
                                              &T::toolCalls,
                                              "toolFailures",
                                              &T::toolFailures,
                                              "tools",
                                              &T::tools,
                                              "compactions",
                                              &T::compactions,
                                              "subagents",
                                              &T::subagents,
                                              "pullRequests",
                                              &T::pullRequests,
                                              "cost",
                                              &T::cost,
                                              "notUnderstood",
                                              &T::notUnderstood);
};
