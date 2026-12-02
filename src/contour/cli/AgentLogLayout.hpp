// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// What an agent's session logs are called inside and where they lie: the column of `AgentTargets` that
/// `contour agent transcript` and `contour agent stats` key their reading off. Claude Code is the one row
/// with it today; the log of another agent is that column on its row, plus the reading of its entries.

#include <string_view>

namespace contour::cli
{

/// The names an agent's log gives its entries, subtypes and message blocks, as the verbs that read it match
/// them. Shared by every verb that reads that agent's log, so the vocabulary is spelled once.
struct LogEntryTypes
{
    std::string_view user;            ///< An entry the user typed, or a tool's result.
    std::string_view assistant;       ///< An entry the model wrote.
    std::string_view system;          ///< An entry the agent itself wrote, told apart by its subtype.
    std::string_view attachment;      ///< Context the agent attached to a turn; no turn.
    std::string_view prLink;          ///< A pull request the session opened.
    std::string_view costState;       ///< What the session cost, recorded at its exit.
    std::string_view turnDuration;    ///< A `system` subtype: how long a turn worked.
    std::string_view compactBoundary; ///< A `system` subtype: the conversation was compacted.
    std::string_view text;            ///< A message block of text.
    std::string_view thinking;        ///< A message block of the model's reasoning.
    std::string_view toolUse;         ///< A message block calling a tool.
    std::string_view toolResult;      ///< A message block answering a tool call.
};

/// Claude Code's entry-type names, as measured from its logs.
inline constexpr LogEntryTypes ClaudeCodeEntryTypes {
    .user = "user",
    .assistant = "assistant",
    .system = "system",
    .attachment = "attachment",
    .prLink = "pr-link",
    .costState = "cost-state",
    .turnDuration = "turn_duration",
    .compactBoundary = "compact_boundary",
    .text = "text",
    .thinking = "thinking",
    .toolUse = "tool_use",
    .toolResult = "tool_result",
};

/// How one agent lays its session logs out, beneath its configuration directory (`AgentTarget`):
/// `<config directory>/<projects>/<directory>/<session>.jsonl`.
struct AgentLogLayout
{
    std::string_view projectsDirectory; ///< Where, beneath it, the logs are kept, one directory per project.
    LogEntryTypes entryTypes;           ///< What its log's entries are called.
};

/// The name of the agent whose logs are read when none is asked for.
inline constexpr std::string_view DefaultLogAgent = "claude-code";

} // namespace contour::cli
