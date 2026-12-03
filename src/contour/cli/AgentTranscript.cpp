// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/AgentTranscript.hpp>
#include <contour/cli/AgentTranscriptJson.hpp>
#include <contour/cli/ExitStatus.hpp>

#include <vtbackend/core/Utf8Prefix.hpp>

#include <core/Utils.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <glaze/glaze.hpp>
#include <vthost/control/StatusText.hpp>

using namespace std::string_view_literals;

namespace contour::cli
{

namespace
{
    using detail::LineExtent;
    using detail::LineFields;
    using detail::LineParse;
    using detail::LineRead;
    using detail::LineShape;
    using detail::LogLine;
    using detail::TypeField;
    using detail::WireEntry;
    using detail::WirePage;

    using Kind = TranscriptEntryKind;
    using Treatment = EntryTreatment;

    /// A line's own treatment, whatever its message holds: metadata and attachments.
    [[nodiscard]] constexpr EntryRow ignoredType(std::string_view type) noexcept
    {
        return EntryRow { .type = type, .block = ""sv, .treatment = Treatment::Ignored, .kind = Kind::Note };
    }

    /// A `system` subtype, known and not shown.
    [[nodiscard]] constexpr EntryRow ignoredSystem(LogEntryTypes const& types,
                                                   std::string_view subtype) noexcept
    {
        return EntryRow {
            .type = types.system, .block = subtype, .treatment = Treatment::Ignored, .kind = Kind::Note
        };
    }

    /// A message block that is an entry of the transcript.
    [[nodiscard]] constexpr EntryRow shown(std::string_view type, std::string_view block, Kind kind) noexcept
    {
        return EntryRow { .type = type, .block = block, .treatment = Treatment::Shown, .kind = kind };
    }

    /// The log lines Claude Code writes, as measured from logs of versions 2.1.322 to 2.1.328. A newer one
    /// adding a metadata type raises the not-understood count until it gets its row here.
    [[nodiscard]] std::vector<EntryRow> entryRowsOf(LogEntryTypes const& types)
    {
        return {
            // Metadata: never a turn, whatever it holds (api-request-blob carries a message, and is no turn).
            ignoredType("last-prompt"),
            ignoredType("mode"),
            ignoredType("permission-mode"),
            ignoredType("session-owner"),
            ignoredType("bridge-session"),
            ignoredType("custom-title"),
            ignoredType("agent-name"),
            ignoredType("ai-title"),
            ignoredType("queue-operation"),
            ignoredType("file-history-snapshot"),
            ignoredType("file-history-delta"),
            ignoredType("api-request"),
            ignoredType("api-request-shape"),
            ignoredType("api-request-blob"),
            ignoredType("atis-latch"),
            ignoredType("tools-used"),
            ignoredType(types.prLink),
            ignoredType(types.costState),
            ignoredType("frame-link"),
            ignoredType("artifact-comment-monitor"),
            ignoredType("artifact-autoreact-ledger"),
            ignoredType("history-suppression"),
            ignoredType(types.attachment),
            // `system` lines, by subtype: only a compaction is shown.
            ignoredSystem(types, types.turnDuration),
            ignoredSystem(types, "stop_hook_summary"),
            ignoredSystem(types, "local_command"),
            ignoredSystem(types, "away_summary"),
            ignoredSystem(types, "informational"),
            ignoredSystem(types, "scheduled_task_fire"),
            ignoredSystem(types, "bridge_status"),
            shown(types.system, types.compactBoundary, Kind::Note),
            // Turns, by message block. A `user` prompt typed as a plain string reads as a `text` block.
            shown(types.user, types.text, Kind::User),
            shown(types.user, types.toolResult, Kind::ToolResult),
            shown(types.assistant, types.text, Kind::Assistant),
            shown(types.assistant, types.toolUse, Kind::ToolCall),
            EntryRow { .type = types.assistant,
                       .block = types.thinking,
                       .treatment = Treatment::Ignored,
                       .kind = Kind::Note },
        };
    }

    /// The entry flags that keep a turn out of the transcript: injected context, a subagent's turn, and the
    /// summary a compaction writes in the user's name.
    enum class TurnFlag : uint8_t
    {
        Meta = 0,
        Sidechain,
        CompactSummary,
    };

    /// The text a Note shows, by the block that made it.
    struct NoteText
    {
        std::string_view block;
        std::string_view text;
    };
    /// @return The text each note block shows, by @p types' names.
    [[nodiscard]] std::array<NoteText, 1> noteTextsOf(LogEntryTypes const& types)
    {
        return { NoteText { .block = types.compactBoundary, .text = "conversation compacted"sv } };
    }

    /// What an agent's log says each of its lines is: its entry-type names and the rows built from them.
    struct Vocabulary
    {
        explicit Vocabulary(LogEntryTypes const& names):
            types { names }, rows { entryRowsOf(names) }, notes { noteTextsOf(names) }
        {
        }

        LogEntryTypes types;
        std::vector<EntryRow> rows;
        std::array<NoteText, 1> notes;

        [[nodiscard]] EntryRow const* rowFor(std::string_view type, std::string_view block) const noexcept
        {
            auto const row = std::ranges::find_if(rows, [&](EntryRow const& candidate) {
                return candidate.type == type && candidate.block == block;
            });
            return row != rows.end() ? &*row : nullptr;
        }

        [[nodiscard]] bool isKnownType(std::string_view type) const noexcept
        {
            return std::ranges::contains(rows, type, &EntryRow::type);
        }

        [[nodiscard]] std::string_view noteText(std::string_view block) const noexcept
        {
            auto const row = std::ranges::find(notes, block, &NoteText::block);
            return row != notes.end() ? row->text : block;
        }
    };

    /// The kinds as format 1 spells them.
    inline constexpr auto KindNames = std::array {
        std::pair { Kind::User, "user"sv },
        std::pair { Kind::Assistant, "assistant"sv },
        std::pair { Kind::ToolCall, "tool-call"sv },
        std::pair { Kind::ToolResult, "tool-result"sv },
        std::pair { Kind::ToolError, "tool-error"sv },
        std::pair { Kind::Note, "note"sv },
    };

    [[nodiscard]] std::string_view nameOf(Kind kind) noexcept
    {
        auto const row = std::ranges::find(KindNames, kind, &std::pair<Kind, std::string_view>::first);
        return row != KindNames.end() ? row->second : "note"sv;
    }

    // {{{ the shapes read from a line

    [[nodiscard]] bool has(LineFields const& fields, TurnFlag flag) noexcept
    {
        switch (flag)
        {
            case TurnFlag::Meta: return fields.isMeta.value_or(false);
            case TurnFlag::Sidechain: return fields.isSidechain.value_or(false);
            case TurnFlag::CompactSummary: return fields.isCompactSummary.value_or(false);
        }
        return false;
    }

    [[nodiscard]] bool has(LineShape const& shape, TurnFlag flag) noexcept
    {
        switch (flag)
        {
            case TurnFlag::Meta: return shape.isMeta.value_or(false);
            case TurnFlag::Sidechain: return shape.isSidechain.value_or(false);
            case TurnFlag::CompactSummary: return shape.isCompactSummary.value_or(false);
        }
        return false;
    }

    inline constexpr auto HiddenTurnFlags =
        std::array { TurnFlag::Meta, TurnFlag::Sidechain, TurnFlag::CompactSummary };

    /// Unknown keys skipped, nothing past the line read.
    inline constexpr auto LineReadOptions =
        glz::opts { .null_terminated = false, .error_on_unknown_keys = false };

    /// As LineReadOptions, and stopping once `type` is read, so that a cut line still names its type.
    inline constexpr auto TypeReadOptions =
        glz::opts { .null_terminated = false, .error_on_unknown_keys = false, .partial_read = true };
    // }}}

    // {{{ the text of an entry
    using Object = glz::generic::object_t;
    using Array = glz::generic::array_t;

    [[nodiscard]] glz::generic const* memberOf(glz::generic const& node, std::string_view key) noexcept
    {
        auto const* object = node.get_if<Object>();
        if (object == nullptr)
            return nullptr;
        auto const member = object->find(key);
        return member != object->end() ? &member->second : nullptr;
    }

    [[nodiscard]] std::string_view textOf(glz::generic const* node) noexcept
    {
        auto const* text = node != nullptr ? node->get_if<std::string>() : nullptr;
        return text != nullptr ? std::string_view { *text } : std::string_view {};
    }

    /// Sanitises @p untrusted line by line, keeping its line breaks, to at most MaxTranscriptEntryBytes.
    [[nodiscard]] std::string sanitizedText(std::string_view untrusted)
    {
        auto result = std::string {};
        auto first = true;
        for (auto const line: std::views::split(untrusted, '\n'))
        {
            if (!first)
                result += '\n';
            first = false;
            result += vthost::control::sanitizeStatusText(std::string_view { line }, MaxTranscriptEntryBytes);
            if (result.size() >= MaxTranscriptEntryBytes)
                break;
        }
        result.resize(vtbackend::utf8PrefixLength(result, MaxTranscriptEntryBytes));
        return result;
    }

    /// @return A tool result's text: its string content, or its text blocks one per line.
    [[nodiscard]] std::string toolResultText(LogEntryTypes const& types, glz::generic const& block)
    {
        auto const* content = memberOf(block, "content");
        if (content == nullptr)
            return {};
        if (auto const* text = content->get_if<std::string>())
            return *text;
        auto result = std::string {};
        if (auto const* parts = content->get_if<Array>())
        {
            for (auto const& part: *parts)
            {
                if (textOf(memberOf(part, "type")) != types.text)
                    continue;
                if (!result.empty())
                    result += '\n';
                result += textOf(memberOf(part, "text"));
            }
        }
        return result;
    }

    /// @return A tool call's text: its name and its input as compact JSON.
    [[nodiscard]] std::string toolCallText(glz::generic const& block)
    {
        auto result = std::string { textOf(memberOf(block, "name")) };
        if (auto const* input = memberOf(block, "input"))
        {
            auto json = std::string {};
            if (!glz::write_json(*input, json))
                result += ' ' + json;
        }
        return result;
    }

    // }}}

    /// One page being read: counts every shown entry, keeps only the requested page's.
    class PageReader
    {
      public:
        explicit PageReader(Vocabulary const& vocabulary, uint32_t page):
            _vocabulary { vocabulary },
            _first { page > 0 ? (std::size_t { page } - 1) * TranscriptEntriesPerPage : 0 },
            _page { page }
        {
        }

        /// Takes in one line, parsing it once; only a shown entry on the requested page is read again, for
        /// its text.
        /// @return What the line named as its directory.
        LineRead read(LogLine const& line)
        {
            if (core::trim(line.text).empty())
                return LineRead {};
            auto shape = LineShape {};
            if (line.extent == LineExtent::Cut || glz::read<LineReadOptions>(shape, line.text))
            {
                readUnshaped(line);
                return LineRead { .parse = LineParse::Failed, .cwd = std::nullopt };
            }
            readShape(shape, line);
            return LineRead { .parse = LineParse::Parsed, .cwd = std::move(shape.cwd) };
        }

        [[nodiscard]] TranscriptPage finish(uint32_t page) &&
        {
            auto const shownCount = _shown;
            auto const pages = std::max<std::size_t>(
                1, (shownCount + TranscriptEntriesPerPage - 1) / TranscriptEntriesPerPage);
            return TranscriptPage {
                .entries = std::move(_entries),
                .page = page,
                .pages =
                    static_cast<uint32_t>(std::min<std::size_t>(pages, std::numeric_limits<uint32_t>::max())),
                .notUnderstood = _notUnderstood,
                .writtenBy = vthost::control::sanitizeStatusText(_writtenBy, MaxTranscriptFieldBytes),
            };
        }

      private:
        /// A line the shape could not hold, or a cut one: read as its type alone first, so that a cut line
        /// still names its type, then as the fields of a shown entry.
        void readUnshaped(LogLine const& line)
        {
            auto typed = TypeField {};
            if (glz::read<TypeReadOptions>(typed, line.text))
            {
                ++_notUnderstood;
                return;
            }
            if (auto const* row = _vocabulary.rowFor(typed.type, ""sv))
            {
                countUnlessIgnored(row->treatment);
                return;
            }
            if (!_vocabulary.isKnownType(typed.type) || line.extent == LineExtent::Cut)
            {
                ++_notUnderstood;
                return;
            }
            auto fields = LineFields {};
            if (glz::read<LineReadOptions>(fields, line.text))
            {
                ++_notUnderstood;
                return;
            }
            if (std::ranges::any_of(HiddenTurnFlags, [&](TurnFlag flag) { return has(fields, flag); }))
                return;
            if (fields.message && fields.message->content)
                readBlocks(fields, *fields.message->content);
            else
                readSubtype(fields);
        }

        /// A line read into its shape: counted as it is when none of its entries is on the requested page,
        /// else read again for their text.
        void readShape(LineShape const& shape, LogLine const& line)
        {
            if (auto const* row = _vocabulary.rowFor(shape.type, ""sv))
            {
                countUnlessIgnored(row->treatment);
                return;
            }
            if (!_vocabulary.isKnownType(shape.type))
            {
                ++_notUnderstood;
                return;
            }
            if (std::ranges::any_of(HiddenTurnFlags, [&](TurnFlag flag) { return has(shape, flag); }))
                return;
            auto const blockTypes = blockTypesOf(shape);
            auto const shownCount =
                static_cast<std::size_t>(std::ranges::count_if(blockTypes, [&](auto block) {
                    auto const* row = _vocabulary.rowFor(shape.type, block);
                    return row != nullptr && row->treatment == Treatment::Shown;
                }));
            if (_page != 0 && shownCount > 0 && _shown < _first + TranscriptEntriesPerPage
                && _shown + shownCount > _first)
            {
                readUnshaped(line);
                return;
            }
            for (auto const block: blockTypes)
                static_cast<void>(countBlock(shape.type, shape.version, block));
        }

        /// @return The type of each block of @p shape's message, in order; as a message of plain text is one
        ///         `text` block, and a line without content has its subtype for a block.
        [[nodiscard]] std::vector<std::string_view> blockTypesOf(LineShape const& shape) const
        {
            if (!shape.message || !shape.message->content)
                return { shape.subtype ? std::string_view { *shape.subtype } : std::string_view {} };
            auto const& content = *shape.message->content;
            if (std::holds_alternative<std::string>(content))
                return { "text"sv };
            auto types = std::vector<std::string_view> {};
            for (auto const& block: std::get<std::vector<detail::BlockShape>>(content))
                types.emplace_back(block.type);
            return types;
        }

        void countUnlessIgnored(Treatment treatment)
        {
            if (treatment != Treatment::Ignored)
                ++_notUnderstood;
        }

        void readBlocks(LineFields const& fields, glz::generic const& content)
        {
            if (auto const* text = content.get_if<std::string>())
            {
                readBlock(fields, "text"sv, [&] { return std::string { *text }; }, Kind::User);
                return;
            }
            auto const* blocks = content.get_if<Array>();
            if (blocks == nullptr)
            {
                ++_notUnderstood;
                return;
            }
            for (auto const& block: *blocks)
            {
                auto const blockType = textOf(memberOf(block, "type"));
                auto const* isError = memberOf(block, "is_error");
                auto const failed =
                    isError != nullptr && isError->get_if<bool>() != nullptr && *isError->get_if<bool>();
                readBlock(
                    fields,
                    blockType,
                    [&] {
                        if (blockType == _vocabulary.types.toolUse)
                            return toolCallText(block);
                        if (blockType == _vocabulary.types.toolResult)
                            return toolResultText(_vocabulary.types, block);
                        return std::string { textOf(memberOf(block, "text")) };
                    },
                    failed ? Kind::ToolError : Kind::ToolResult);
            }
        }

        void readSubtype(LineFields const& fields)
        {
            auto const subtype = fields.subtype ? std::string_view { *fields.subtype } : std::string_view {};
            readBlock(
                fields,
                subtype,
                [&] { return std::string { _vocabulary.noteText(subtype) }; },
                Kind::ToolResult);
        }

        /// Counts one block: shown, ignored or not understood.
        /// @return Its row and its place among the shown entries when it is shown; else none.
        [[nodiscard]] std::optional<std::pair<EntryRow const*, std::size_t>> countBlock(
            std::string_view type, std::optional<std::string> const& version, std::string_view block)
        {
            auto const* row = _vocabulary.rowFor(type, block);
            if (row == nullptr || row->treatment != Treatment::Shown)
            {
                countUnlessIgnored(row != nullptr ? row->treatment : Treatment::NotUnderstood);
                return std::nullopt;
            }
            if (version)
                _writtenBy = *version;
            return std::pair { row, _shown++ };
        }

        /// Counts, skips or shows one block. The text is made only for an entry on the requested page.
        /// @param resultKind The kind a tool result shows as: ToolError when it is marked as an error.
        void readBlock(LineFields const& fields,
                       std::string_view block,
                       auto const& makeText,
                       Kind resultKind)
        {
            auto const counted = countBlock(fields.type, fields.version, block);
            if (!counted)
                return;
            auto const& [row, index] = *counted;
            if (_page == 0 || index < _first || index >= _first + TranscriptEntriesPerPage)
                return;
            _entries.push_back(TranscriptEntry {
                .kind = row->kind == Kind::ToolResult ? resultKind : row->kind,
                .time = vthost::control::sanitizeStatusText(fields.timestamp.value_or(std::string {}),
                                                            MaxTranscriptFieldBytes),
                .text = sanitizedText(makeText()),
            });
        }

        Vocabulary const& _vocabulary;
        std::size_t _first;
        uint32_t _page; ///< The 1-based page kept; 0 keeps none, and only counts.
        std::size_t _shown = 0;
        std::size_t _notUnderstood = 0;
        std::string _writtenBy;
        std::vector<TranscriptEntry> _entries;
    };

    [[nodiscard]] bool isInRange(TranscriptPage const& page) noexcept
    {
        return page.page >= 1 && page.page <= page.pages;
    }

    // {{{ printing

    /// @return The number the digits of @p text spell; std::nullopt when it holds anything else.
    [[nodiscard]] std::optional<int> numberOf(std::string_view text) noexcept
    {
        auto value = 0;
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc {} || end != text.data() + text.size()
            || !std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; }))
            return std::nullopt;
        return value;
    }

    /// @param time An entry's timestamp, as Claude Code writes it: ISO 8601 in UTC, `2026-11-19T10:00:00Z`
    ///        with or without a fraction of a second.
    /// @return The instant it names, to the second; std::nullopt for any other text.
    [[nodiscard]] std::optional<std::chrono::sys_seconds> utcInstantOf(std::string_view time) noexcept
    {
        constexpr auto Shape = "dddd-dd-ddTdd:dd:dd"sv;
        if (time.size() <= Shape.size() || !time.ends_with('Z'))
            return std::nullopt;
        for (auto const index: std::views::iota(std::size_t { 0 }, Shape.size()))
            if (Shape[index] != 'd' && time[index] != Shape[index])
                return std::nullopt;
        // What follows the seconds is `Z`, or a fraction and then `Z`.
        if (auto const rest = time.substr(Shape.size(), time.size() - Shape.size() - 1);
            !rest.empty() && (rest.front() != '.' || !numberOf(rest.substr(1))))
            return std::nullopt;
        auto const year = numberOf(time.substr(0, 4));
        auto const month = numberOf(time.substr(5, 2));
        auto const day = numberOf(time.substr(8, 2));
        auto const hour = numberOf(time.substr(11, 2));
        auto const minute = numberOf(time.substr(14, 2));
        auto const second = numberOf(time.substr(17, 2));
        if (!year || !month || !day || !hour || !minute || !second || *hour > 23 || *minute > 59
            || *second > 60)
            return std::nullopt;
        auto const date = std::chrono::year { *year } / std::chrono::month { static_cast<unsigned>(*month) }
                          / std::chrono::day { static_cast<unsigned>(*day) };
        if (!date.ok())
            return std::nullopt;
        return std::chrono::sys_days { date } + std::chrono::hours { *hour }
               + std::chrono::minutes { *minute } + std::chrono::seconds { *second };
    }

    [[nodiscard]] std::string jsonPage(TranscriptPage const& page,
                                       std::string_view session,
                                       vtbackend::LocalTimeConverter localTime)
    {
        auto wire = WirePage { .format = TranscriptFormat,
                               .session = session,
                               .writtenBy = page.writtenBy,
                               .page = page.page,
                               .pages = page.pages,
                               .notUnderstood = page.notUnderstood,
                               .entries = {} };
        wire.entries.reserve(page.entries.size());
        for (auto const& entry: page.entries)
            // The offset the reader's time zone had at that instant, from this host's rules: an entry
            // written before a daylight-saving change shows the time it was then.
            wire.entries.push_back(WireEntry {
                .kind = nameOf(entry.kind),
                .time = entry.time,
                .offset = utcInstantOf(entry.time).transform([&](std::chrono::sys_seconds instant) {
                    return static_cast<int32_t>(vtbackend::utcOffsetAt(localTime, instant).count());
                }),
                .text = entry.text });
        auto json = std::string {};
        if (glz::write_json(wire, json))
            return {};
        return json + '\n';
    }

    /// @return The clock time of an ISO 8601 timestamp (`HH:MM:SS`), or the timestamp as it is.
    [[nodiscard]] std::string_view clockTime(std::string_view time) noexcept
    {
        constexpr auto ClockOffset = std::size_t { 11 };
        constexpr auto ClockLength = std::size_t { 8 };
        if (time.size() >= ClockOffset + ClockLength && time[ClockOffset - 1] == 'T')
            return time.substr(ClockOffset, ClockLength);
        return time;
    }

    /// What every line of an entry's text starts with in text output.
    constexpr auto TextIndent = "  "sv;

    [[nodiscard]] std::string textPage(TranscriptPage const& page, std::string_view session)
    {
        auto text = std::format("session {} · page {} of {}", session, page.page, page.pages);
        if (!page.writtenBy.empty())
            text += std::format(" · Claude Code {}", page.writtenBy);
        text += '\n';
        for (auto const& entry: page.entries)
        {
            // Labelled: a person reading it elsewhere does not mistake it for their own time.
            text += std::format("── {} {}{}\n",
                                nameOf(entry.kind),
                                clockTime(entry.time),
                                utcInstantOf(entry.time) ? " UTC"sv : ""sv);
            // Every line of the text is indented, so that no text can pass for an entry's header or the
            // closing count.
            for (auto const line: std::views::split(std::string_view { entry.text }, '\n'))
                text += std::format("{}{}\n", line.empty() ? ""sv : TextIndent, std::string_view { line });
        }
        if (page.notUnderstood > 0)
            text += std::format(
                "{} {} not understood\n", page.notUnderstood, page.notUnderstood == 1 ? "entry" : "entries");
        return text;
    }
    // }}}

    /// @return The page as text or as format-1 JSON, ending in a newline.
    [[nodiscard]] std::string formatPage(TranscriptPage const& page,
                                         TranscriptRequest const& request,
                                         vtbackend::LocalTimeConverter localTime)
    {
        switch (request.output)
        {
            case ReportOutput::Text: return textPage(page, request.session);
            case ReportOutput::Json: return jsonPage(page, request.session, localTime);
        }
        return {};
    }

} // namespace

std::vector<EntryRow> transcriptEntryRows(LogEntryTypes const& types)
{
    return entryRowsOf(types);
}

int runAgentTranscript(TranscriptRequest const& request,
                       core::Environment const& env,
                       core::platform::FileSystem const& fs,
                       ISessionLogOpener& opener,
                       vtbackend::LocalTimeConverter localTime,
                       std::ostream& out,
                       std::ostream& err)
{
    if (request.format != TranscriptFormat)
        return detail::refuse(err,
                              TranscriptError::UnsupportedFormat,
                              std::format("unsupported transcript format {}; this contour prints {}",
                                          request.format,
                                          TranscriptFormat));
    auto const* const agent = findLogTarget(request.agent);
    if (agent == nullptr)
        return detail::refuse(
            err, TranscriptError::UnsupportedAgent, detail::unsupportedAgentMessage(request.agent));
    auto const vocabulary = Vocabulary { agent->logs->entryTypes };
    // One open and one pass: the read that binds the log to the run is the one that keeps its page.
    auto pages = std::vector<TranscriptPage> {};
    auto const scan = [&](std::istream& log, std::filesystem::path const& root) {
        auto reader = PageReader { vocabulary, request.page };
        auto binding = detail::scanBound(log, root, [&](LogLine const& line) { return reader.read(line); });
        pages.push_back(std::move(reader).finish(request.page));
        return binding;
    };
    auto const query =
        detail::SessionLogQuery { .agent = *agent, .session = request.session, .cwd = request.cwd };
    auto const located = detail::locateSessionLog(query, env, fs, opener, scan);
    if (!located)
        return detail::refuse(err, located.error().error, detail::lookupMessage(located.error(), query));
    auto const& page = pages[located->candidate];
    if (!isInRange(page))
        return detail::refuse(err,
                              TranscriptError::PageOutOfRange,
                              std::format("page {} of {} does not exist", request.page, page.pages));
    out << formatPage(page, request, localTime);
    return exitCode(ExitStatus::Ok);
}

} // namespace contour::cli
