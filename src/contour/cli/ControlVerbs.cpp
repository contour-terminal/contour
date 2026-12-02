// SPDX-License-Identifier: Apache-2.0
#include <contour/cli/ControlVerbs.hpp>
#include <contour/cli/HostTransport.hpp>

#include <core/Utf8Path.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <format>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <sstream>
#include <utility>
#include <variant>
#include <vector>

#include <vtcontrol/Events.hpp>
#include <vtcontrol/Json.hpp>
#include <vtcontrol/Wit.hpp>
#include <vthost/client/ControlClient.hpp>

using namespace std::string_literals;
using namespace std::string_view_literals;

namespace CLI = core::cli;

namespace contour::cli
{

namespace
{
    using vthost::client::ControlClientError;
    using vthost::client::ControlFailure;

    /// The reply of a daemon of another release may carry keys this one does not know; reading it for
    /// people must not fail on them, unlike reading a request.
    inline constexpr auto ReplyOptions =
        glz::opts { .null_terminated = false, // See vtcontrol::ViewReadOptions.
                    .error_on_unknown_keys = false,
                    .skip_null_members = true,
                    .error_on_missing_keys = false };

    /// @param text A reply's JSON.
    /// @return The reply as @p T, or nothing when it does not read as one.
    template <typename T>
    [[nodiscard]] std::optional<T> decodeReply(std::string_view text)
    {
        auto value = T {};
        if (glz::read<ReplyOptions>(value, text))
            return std::nullopt;
        return value;
    }

    /// Reads a verb's flags under the dotted prefix the command parser gives them.
    class VerbFlags
    {
      public:
        VerbFlags(CLI::FlagStore const& store, std::string_view path):
            _store { store }, _prefix { std::format("contour.{}.", path) }
        {
        }

        [[nodiscard]] bool isSet(std::string_view name) const { return _store.boolean(key(name)); }
        [[nodiscard]] std::string const& text(std::string_view name) const { return _store.str(key(name)); }
        [[nodiscard]] unsigned number(std::string_view name) const { return _store.uint(key(name)); }
        [[nodiscard]] double seconds(std::string_view name) const { return _store.real(key(name)); }
        [[nodiscard]] std::vector<std::string_view> const& words() const { return _store.verbatim; }

      private:
        [[nodiscard]] std::string key(std::string_view name) const { return _prefix + std::string { name }; }

        CLI::FlagStore const& _store;
        std::string _prefix;
    };

    using Params = std::expected<std::string, std::string>;

    /// @param words Trailing command-line words.
    /// @return Them as owned strings.
    [[nodiscard]] std::vector<std::string> toStrings(std::span<std::string_view const> words)
    {
        return std::ranges::to<std::vector>(
            words | std::views::transform([](auto word) { return std::string { word }; }));
    }

    /// @param words Trailing command-line words.
    /// @return Them joined by single spaces.
    [[nodiscard]] std::string joinWords(std::span<std::string_view const> words)
    {
        auto joined = std::string {};
        for (auto const word: words)
        {
            if (!joined.empty())
                joined += ' ';
            joined += word;
        }
        return joined;
    }

    /// @param id An object id such as `pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ad`.
    /// @return Its last 8 hex digits; ids that are not UUIDs are returned as they are.
    [[nodiscard]] std::string shortId(std::string_view id)
    {
        auto const colon = id.find(':');
        auto const body = colon == std::string_view::npos ? id : id.substr(colon + 1);
        auto digits = std::string {};
        std::ranges::copy_if(body, std::back_inserter(digits), [](char c) { return c != '-'; });
        return digits.size() > 8 ? digits.substr(digits.size() - 8) : digits;
    }

    // {{{ Options
    [[nodiscard]] CLI::Option jsonOption()
    {
        return CLI::Option { "json", CLI::Value { false }, "Prints the reply as JSON, as received." };
    }

    /// The options every verb that reaches a daemon takes.
    [[nodiscard]] CLI::OptionList withConnectionOptions(CLI::OptionList options)
    {
        options.emplace_back(jsonOption());
        options.emplace_back(CLI::Option {
            "daemon",
            CLI::Value { ""s },
            "The daemon to talk to: a socket path, HOST:PORT, an ssh:// URL, or a name: a local "
            "daemon's, else a host of hosts:. `name:NAME` picks a local daemon, `host:NAME` a saved host; a "
            "number after them that names no such daemon or host is a port. Defaults to $CONTOUR_DAEMON, "
            "then the default socket.",
            "PATH|HOST:PORT|URL|NAME" });
        options.emplace_back(CLI::Option { "token-file",
                                           CLI::Value { ""s },
                                           "Reads the token a HOST:PORT daemon expects from FILE.",
                                           "FILE" });
        options.emplace_back(CLI::Option { "tls-ca",
                                           CLI::Value { ""s },
                                           "The CA certificate (PEM) a HOST:PORT daemon is verified against.",
                                           "FILE" });
        options.emplace_back(
            CLI::Option { "daemon-fingerprint",
                          CLI::Value { ""s },
                          "The fingerprint a HOST:PORT daemon without a CA must present on first contact, as "
                          "`contour daemon status` prints it there; it is then pinned.",
                          "SHA256:..." });
        return options;
    }

    [[nodiscard]] CLI::Option paneOption()
    {
        return CLI::Option { "pane",
                             CLI::Value { ""s },
                             "The pane: an id, a name, or a position. Defaults to $CONTOUR_PANE.",
                             "P" };
    }

    [[nodiscard]] CLI::Option noFocusOption()
    {
        return CLI::Option { "no-focus", CLI::Value { false }, "Leaves the focus where it is." };
    }
    // }}}

    // {{{ Human output
    /// Prints @p replyJson as is when it is not a @p T.
    template <typename T, typename Printer>
    void printDecoded(std::string_view replyJson, std::ostream& out, Printer const& printer)
    {
        if (auto const reply = decodeReply<T>(replyJson))
            printer(*reply);
        else
            out << replyJson << '\n';
    }

    void printWorkspace(vtcontrol::ListReply const& reply, std::ostream& out)
    {
        for (auto const& workspace: reply.workspaces)
        {
            out << std::format("workspace {}  {}{}\n",
                               workspace.position,
                               shortId(workspace.id),
                               workspace.name.empty() ? ""s : "  " + workspace.name);
            for (auto const& tab: workspace.tabs)
            {
                out << std::format("  {} tab {}  {}  {}\n",
                                   tab.isActive ? '*' : ' ',
                                   tab.position,
                                   shortId(tab.id),
                                   tab.name.empty() ? tab.title : tab.name);
                for (auto const& pane: tab.panes)
                {
                    out << std::format("    {} pane  {}  {}  {}x{}",
                                       pane.isActive ? '*' : ' ',
                                       shortId(pane.id),
                                       pane.name.empty() ? pane.title : pane.name,
                                       pane.size.columns,
                                       pane.size.lines);
                    if (!pane.cwd.empty())
                        out << "  " << pane.cwd;
                    out << '\n';
                }
            }
        }
    }

    void humanList(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ListReply>(
            replyJson, out, [&](auto const& reply) { printWorkspace(reply, out); });
    }

    /// Prints the id of the pane a reply of type @p T names.
    template <typename T>
    void humanPane(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<T>(replyJson, out, [&](auto const& reply) { out << reply.pane << '\n'; });
    }

    void humanNothing(std::string_view /*replyJson*/, std::ostream& /*out*/)
    {
    }

    void humanCapture(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::CaptureReply>(replyJson, out, [&](auto const& reply) { out << reply.text; });
    }

    void humanJson(std::string_view replyJson, std::ostream& out)
    {
        out << replyJson << '\n';
    }

    /// Prints the control WIT package as the checked-in `wit/control/world.wit` holds it, byte for byte, so
    /// that redirecting it into that file regenerates it.
    void humanWit(std::string_view /*replyJson*/, std::ostream& out)
    {
        out << vtcontrol::renderControlWit();
    }

    void humanApiList(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ApiListReply>(replyJson, out, [&](auto const& reply) {
            auto const nameWidth = [](auto const& entries) {
                auto width = std::size_t { 0 };
                for (auto const& entry: entries)
                    width = std::max(width, entry.name.size());
                return width;
            };
            auto const width = std::max(nameWidth(reply.methods), nameWidth(reply.events));
            auto const section = [&](std::string_view title, auto const& entries) {
                out << title << ":\n";
                for (auto const& entry: entries)
                    out << std::format("  {:<{}}  {}\n", entry.name, width, entry.summary);
            };
            section("methods", reply.methods);
            out << '\n';
            section("events", reply.events);
        });
    }

    void briefApiList(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ApiListReply>(replyJson, out, [&](auto const& reply) {
            for (auto const& entry: reply.methods)
                out << entry.name << '\n';
            for (auto const& entry: reply.events)
                out << entry.name << '\n';
        });
    }

    /// @param block A command block.
    /// @return Its exit code for a table cell: "-" while it has none.
    [[nodiscard]] std::string exitCell(vtcontrol::BlockInfo const& block)
    {
        return block.exitCode ? std::to_string(*block.exitCode) : "-"s;
    }

    /// @param durationMs How long a command ran, if known.
    /// @return "-", "850ms" or "1.2s".
    [[nodiscard]] std::string durationCell(std::optional<uint32_t> durationMs)
    {
        if (!durationMs)
            return "-"s;
        return *durationMs < 1000 ? std::format("{}ms", *durationMs)
                                  : std::format("{:.1f}s", *durationMs / 1000.0);
    }

    void humanBlockList(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::BlockListReply>(replyJson, out, [&](auto const& reply) {
            for (auto const& block: reply.blocks)
                out << std::format("{}  {:>4}  {:>7}  {}\n",
                                   block.id,
                                   exitCell(block),
                                   durationCell(block.durationMs),
                                   block.command.value_or("-"));
        });
    }

    /// `extension list`: one `NAME  STATE` line per extension, a pending one's question beneath it.
    void humanExtensionList(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ExtensionListReply>(replyJson, out, [&](auto const& reply) {
            for (auto const& extension: reply.extensions)
            {
                out << std::format("{}  {}\n", extension.name, extension.state);
                if (!extension.question)
                    continue;
                out << std::format("  {}\n", extension.question->title);
                for (auto const& line: extension.question->lines)
                    out << std::format("  {}\n", line.text);
            }
        });
    }

    /// `extension grant`: where the user answers, and that someone must open a window when none is attached.
    void humanExtensionGrant(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ExtensionGrantReply>(replyJson, out, [&](auto const& reply) {
            out << "confirm in a Contour window\n";
            if (reply.windows == 0)
                out << "no window is attached; open Contour to answer\n";
        });
    }

    void humanExtensionRevoke(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ExtensionRevokeReply>(replyJson, out, [&](auto const& /*reply*/) {
            out << "revoked; it asks again when it next starts\n";
        });
    }

    /// `extension status`: the summary the extension last published, then its detail.
    void humanExtensionStatus(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::ExtensionStatusReply>(replyJson, out, [&](auto const& reply) {
            if (!reply.summary.empty())
                out << reply.summary << '\n';
            if (reply.detail.empty())
                return;
            out << reply.detail;
            if (!reply.detail.ends_with('\n'))
                out << '\n';
        });
    }

    /// What `extension status` says of an extension in one state, and the status it exits with.
    struct ExtensionStateNote
    {
        vtcontrol::ExtensionState state;
        /// A format of the extension's name and, where `detail` names one, that field of the reply; empty for
        /// no note.
        std::string_view note;
        ExitStatus status;
        std::string vtcontrol::ExtensionStatusReply::* detail = nullptr; ///< What the note says why with.
    };

    inline constexpr auto ExtensionStateNotes = std::array {
        ExtensionStateNote {
            .state = vtcontrol::ExtensionState::Running, .note = "", .status = ExitStatus::Ok },
        ExtensionStateNote { .state = vtcontrol::ExtensionState::Stopped,
                             .note = "{} is not running",
                             .status = ExitStatus::Failed },
        ExtensionStateNote { .state = vtcontrol::ExtensionState::Pending,
                             .note = "{} waits for its grant in a Contour window",
                             .status = ExitStatus::Failed },
        ExtensionStateNote { .state = vtcontrol::ExtensionState::Denied,
                             .note = "{} was denied its grant",
                             .status = ExitStatus::Failed },
        ExtensionStateNote { .state = vtcontrol::ExtensionState::Disabled,
                             .note = "{} faulted too often, and is disabled; its last fault: {}",
                             .status = ExitStatus::Failed,
                             .detail = &vtcontrol::ExtensionStatusReply::lastFault },
        ExtensionStateNote { .state = vtcontrol::ExtensionState::Failed,
                             .note = "{} failed: {}",
                             .status = ExitStatus::Failed,
                             .detail = &vtcontrol::ExtensionStatusReply::problem },
    };

    /// The most bytes of a reason a status note shows: one line of a terminal, give or take.
    constexpr auto MaxNoteDetailBytes = std::size_t { 200 };

    /// @return @p text as one line of a note: up to its first line break, at most MaxNoteDetailBytes bytes,
    ///         never cut inside a UTF-8 sequence, "…" where it was cut; "unknown" when empty. The daemon
    ///         neutralized it already; this only keeps the note one line however the reply was made.
    [[nodiscard]] std::string oneLineDetail(std::string_view text)
    {
        if (text.empty())
            return "unknown";
        auto const lineEnd = text.find_first_of("\r\n");
        auto line = text.substr(0, lineEnd);
        auto const cut = lineEnd != std::string_view::npos || line.size() > MaxNoteDetailBytes;
        if (line.size() > MaxNoteDetailBytes)
        {
            auto end = MaxNoteDetailBytes;
            // Back to the start of the sequence the bound fell into.
            while (end > 0 && (static_cast<unsigned char>(line[end]) & 0b1100'0000U) == 0b1000'0000U)
                --end;
            line = line.substr(0, end);
        }
        return cut ? std::string(line) + "\u2026" : std::string(line);
    }

    /// `extension status` succeeds only for an extension that runs; for any other it says why on @p err.
    int extensionStatusExitStatus(std::string_view replyJson, std::ostream& err)
    {
        auto const reply = decodeReply<vtcontrol::ExtensionStatusReply>(replyJson);
        if (!reply)
        {
            err << "Error: the daemon's reply could not be read: " << replyJson << '\n';
            return exitCode(ExitStatus::Failed);
        }
        auto const state = vtcontrol::extensionStateOf(reply->state);
        auto const row = state ? std::ranges::find(ExtensionStateNotes, *state, &ExtensionStateNote::state)
                               : ExtensionStateNotes.end();
        if (row == ExtensionStateNotes.end())
        {
            err << std::format("{} is {}\n", reply->name, reply->state);
            return exitCode(ExitStatus::Failed);
        }
        if (!row->note.empty())
        {
            auto const detail =
                row->detail != nullptr ? oneLineDetail((*reply).*(row->detail)) : std::string {};
            err << std::vformat(row->note, std::make_format_args(reply->name, detail)) << '\n';
        }
        return exitCode(row->status);
    }

    void humanBlockRead(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::BlockReadReply>(
            replyJson, out, [&](auto const& reply) { out << reply.prompt << reply.output; });
    }

    /// Notes on @p err what a finished block's status means, and maps the status to the process' exit code.
    /// @tparam T A reply type that may carry the finished block.
    template <typename T>
    int blockExitStatus(std::string_view replyJson, std::ostream& err)
    {
        auto const reply = decodeReply<T>(replyJson);
        // A reply that does not decode says nothing about the block: reporting success would be a false
        // green in the one verb whose exit status is the product.
        if (!reply)
        {
            err << "Error: the daemon's reply could not be read: " << replyJson << '\n';
            return exitCode(ExitStatus::Failed);
        }
        if (!reply->block)
            return exitCode(ExitStatus::Ok);
        if (auto const note = exitStatusNote(*reply->block))
            err << *note << '\n';
        return exitStatusForBlock(*reply->block);
    }

    /// @param payload An event's payload.
    /// @return What to print after the event's type and pane.
    [[nodiscard]] std::string eventDetails(vtcontrol::EventPayload const& payload)
    {
        return std::visit(
            [](auto const& event) -> std::string {
                using Event = std::remove_cvref_t<decltype(event)>;
                if constexpr (std::same_as<Event, vtcontrol::BlockFinishedEvent>)
                    return std::format(
                        "exit {} {}", exitCell(event.block), event.block.command.value_or(""s));
                else if constexpr (std::same_as<Event, vtcontrol::TitleChangedEvent>)
                    return event.title;
                else if constexpr (std::same_as<Event, vtcontrol::CwdChangedEvent>)
                    return event.cwd;
                else if constexpr (std::same_as<Event, vtcontrol::ObjectRenamedEvent>)
                    return event.name;
                else if constexpr (std::same_as<Event, vtcontrol::ProgramStatusChangedEvent>)
                    return std::format(
                        "{} record(s), {}", event.records.size(), vtcontrol::nameOf(event.reason));
                else if constexpr (std::same_as<Event, vtcontrol::ClientAttachedEvent>
                                   || std::same_as<Event, vtcontrol::ClientDetachedEvent>)
                    return event.client;
                else if constexpr (std::same_as<Event, vtcontrol::EventsDroppedEvent>)
                    return std::format("{} dropped", event.count);
                else
                    return {};
            },
            payload);
    }

    /// Prints one event as `type pane details`; an event this release cannot read, say one a newer daemon
    /// sends, is printed raw.
    void humanEvent(std::string_view eventJson, std::ostream& out)
    {
        auto const event = vtcontrol::decodeEvent(eventJson);
        if (!event)
        {
            out << eventJson << '\n';
            return;
        }
        auto const pane = event->origin.pane.empty() ? "-"s : "\u2026" + shortId(event->origin.pane);
        auto const details = eventDetails(event->payload);
        out << vtcontrol::eventName(event->payload) << ' ' << pane << (details.empty() ? "" : " ") << details
            << '\n';
    }

    // }}}

    // {{{ Request builders
    [[nodiscard]] Params buildNothing(CLI::FlagStore const& /*flags*/)
    {
        return "{}"s;
    }

    [[nodiscard]] Params buildList(CLI::FlagStore const& flags)
    {
        return vtcontrol::encodeJson(
            vtcontrol::ListRequest { .workspace = VerbFlags { flags, "ls" }.text("workspace") });
    }

    [[nodiscard]] Params buildNew(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "new" };
        if (!f.text("workspace").empty() && f.isSet("new-workspace"))
            return std::unexpected("--workspace and --new-workspace exclude each other"s);
        return vtcontrol::encodeJson(vtcontrol::CreateTabRequest {
            .workspace = f.text("workspace"),
            .placement = f.isSet("new-workspace") ? vtcontrol::WorkspacePlacement::New
                                                  : vtcontrol::WorkspacePlacement::Existing,
            .cwd = f.text("cwd"),
            .command = toStrings(f.words()),
            .name = f.text("name"),
            .focus = f.isSet("no-focus") ? vtcontrol::FocusPolicy::Keep : vtcontrol::FocusPolicy::Take });
    }

    /// @param text The value of `--ratio`; empty for none.
    /// @return The percentage, 1 to 99, or why it is not one.
    [[nodiscard]] std::expected<std::optional<uint8_t>, std::string> parseRatio(std::string_view text)
    {
        if (text.empty())
            return std::optional<uint8_t> {};
        auto value = 0U;
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc {} || end != text.data() + text.size() || value < 1 || value > 99)
            return std::unexpected(std::format("--ratio takes a percentage from 1 to 99, not '{}'", text));
        return std::optional { static_cast<uint8_t>(value) };
    }

    [[nodiscard]] Params buildSplit(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "split" };
        if (f.isSet("right") && f.isSet("below"))
            return std::unexpected("--right and --below exclude each other"s);
        auto const ratio = parseRatio(f.text("ratio"));
        if (!ratio)
            return std::unexpected(ratio.error());
        return vtcontrol::encodeJson(vtcontrol::SplitRequest {
            .pane = f.text("pane"),
            .direction =
                f.isSet("below") ? vtcontrol::SplitDirection::Below : vtcontrol::SplitDirection::Right,
            .ratioPercent = *ratio,
            .cwd = f.text("cwd"),
            .command = toStrings(f.words()),
            .name = f.text("name"),
            .focus = f.isSet("no-focus") ? vtcontrol::FocusPolicy::Keep : vtcontrol::FocusPolicy::Take });
    }

    [[nodiscard]] Params buildSend(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "send" };
        auto text = joinWords(f.words());
        if (f.isSet("enter"))
            text += '\r';
        return vtcontrol::encodeJson(vtcontrol::SendRequest {
            .pane = f.text("pane"),
            .text = std::move(text),
            .wait = f.isSet("wait") ? vtcontrol::SendWait::CommandFinished : vtcontrol::SendWait::None });
    }

    [[nodiscard]] Params buildCapture(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "pane.capture" };
        if (f.isSet("all") && f.number("scrollback") != 0)
            return std::unexpected("--scrollback and --all exclude each other"s);
        // Past int32_t's range the cast would wrap, and 4294967295 would read as --all.
        if (std::cmp_greater(f.number("scrollback"), std::numeric_limits<int32_t>::max()))
            return std::unexpected(std::format("--scrollback takes at most {} lines; --all takes all of them",
                                               std::numeric_limits<int32_t>::max()));
        auto const scrollback = f.isSet("all") ? -1 : static_cast<int32_t>(f.number("scrollback"));
        return vtcontrol::encodeJson(
            vtcontrol::CaptureRequest { .pane = f.text("pane"), .scrollback = scrollback });
    }

    [[nodiscard]] Params buildClose(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "close" };
        if (!f.text("pane").empty() && !f.text("tab").empty())
            return std::unexpected("--pane and --tab exclude each other"s);
        if (!f.text("tab").empty())
            return vtcontrol::encodeJson(vtcontrol::CloseTabRequest { .tab = f.text("tab") });
        return vtcontrol::encodeJson(vtcontrol::ClosePaneRequest { .pane = f.text("pane") });
    }

    [[nodiscard]] bool closesTab(CLI::FlagStore const& flags)
    {
        return !VerbFlags { flags, "close" }.text("tab").empty();
    }

    [[nodiscard]] Params buildRename(CLI::FlagStore const& flags)
    {
        auto const& words = VerbFlags { flags, "rename" }.words();
        if (words.size() != 2)
            return std::unexpected("rename takes an OBJECT and a NAME (an empty one clears it)"s);
        return vtcontrol::encodeJson(vtcontrol::ObjectRenameRequest { .object = std::string { words[0] },
                                                                      .name = std::string { words[1] } });
    }

    [[nodiscard]] Params buildWorkspaceNew(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "workspace.new" };
        return vtcontrol::encodeJson(
            vtcontrol::CreateWorkspaceRequest { .cwd = f.text("cwd"), .name = f.text("name") });
    }

    /// @param verb The verb whose `--to` is read, for the message.
    /// @param position What `--to` was given; 0 when it was not.
    /// @return The position, or why it is none: positions count from 1.
    [[nodiscard]] std::expected<uint32_t, std::string> positionOf(std::string_view verb, unsigned position)
    {
        if (position == 0)
            return std::unexpected(std::format("{} needs --to, a position counted from 1", verb));
        return position;
    }

    /// @param verb The verb whose `--to` is read, for the message.
    /// @param text What `--to` was given, as written; empty when it was not.
    /// @return The position; none for no `--to`; or why it is none: positions count from 1, so `--to 0`
    ///         is refused, as the API refuses it, rather than read as "not given".
    [[nodiscard]] std::expected<std::optional<uint32_t>, std::string> optionalPositionOf(
        std::string_view verb, std::string_view text)
    {
        if (text.empty())
            return std::nullopt;
        auto position = uint32_t {};
        auto const* const first = std::to_address(text.begin());
        auto const* const end = std::to_address(text.end());
        if (auto const [last, error] = std::from_chars(first, end, position);
            error != std::errc {} || last != end || position == 0)
            return std::unexpected(std::format("{} --to {}: a position counts from 1", verb, text));
        return position;
    }

    [[nodiscard]] Params buildWorkspaceClose(CLI::FlagStore const& flags)
    {
        auto const& words = VerbFlags { flags, "workspace.close" }.words();
        if (words.size() != 1)
            return std::unexpected("workspace close takes one WORKSPACE"s);
        return vtcontrol::encodeJson(
            vtcontrol::CloseWorkspaceRequest { .workspace = std::string { words[0] } });
    }

    [[nodiscard]] Params buildWorkspaceMove(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "workspace.move" };
        if (f.words().size() != 1)
            return std::unexpected("workspace move takes one WORKSPACE"s);
        auto const position = positionOf("workspace move", f.number("to"));
        if (!position)
            return std::unexpected(position.error());
        return vtcontrol::encodeJson(vtcontrol::MoveWorkspaceRequest {
            .workspace = std::string { f.words()[0] }, .toPosition = *position });
    }

    [[nodiscard]] Params buildTabMove(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "tab.move" };
        if (f.words().size() != 1)
            return std::unexpected("tab move takes one TAB"s);
        auto const position = positionOf("tab move", f.number("to"));
        if (!position)
            return std::unexpected(position.error());
        return vtcontrol::encodeJson(vtcontrol::MoveTabRequest { .tab = std::string { f.words()[0] },
                                                                 .toWorkspace = f.text("workspace"),
                                                                 .toPosition = *position });
    }

    /// The flag that names each place `pane move` can take a pane to.
    struct PaneDestinationFlag
    {
        std::string_view flag;         ///< The option, without its dashes.
        vtcontrol::PaneDestination to; ///< Where it takes the pane.
    };

    constexpr auto PaneDestinationFlags = std::array {
        PaneDestinationFlag { .flag = "tab", .to = vtcontrol::PaneDestination::Tab },
        PaneDestinationFlag { .flag = "workspace", .to = vtcontrol::PaneDestination::Workspace },
        PaneDestinationFlag { .flag = "new-workspace", .to = vtcontrol::PaneDestination::NewWorkspace },
    };

    [[nodiscard]] Params buildPaneMove(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "pane.move" };
        if (f.words().size() != 1)
            return std::unexpected("pane move takes one PANE"s);
        auto const named = [&](PaneDestinationFlag const& row) {
            return row.to == vtcontrol::PaneDestination::NewWorkspace ? f.isSet(row.flag)
                                                                      : !f.text(row.flag).empty();
        };
        auto const chosen = std::ranges::find_if(PaneDestinationFlags, named);
        if (chosen == PaneDestinationFlags.end()
            || std::ranges::any_of(std::ranges::subrange(std::next(chosen), PaneDestinationFlags.end()),
                                   named))
            return std::unexpected("pane move takes one of --tab, --workspace and --new-workspace"s);
        if (chosen->to != vtcontrol::PaneDestination::Workspace && !f.text("to").empty())
            return std::unexpected("pane move takes --to only with --workspace"s);
        auto const position = optionalPositionOf("pane move", f.text("to"));
        if (!position)
            return std::unexpected(position.error());
        return vtcontrol::encodeJson(vtcontrol::MovePaneRequest { .pane = std::string { f.words()[0] },
                                                                  .to = chosen->to,
                                                                  .toTab = f.text("tab"),
                                                                  .toWorkspace = f.text("workspace"),
                                                                  .toPosition = *position });
    }

    /// Prints the id of the workspace a reply of type @p T names.
    template <typename T>
    void humanWorkspace(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<T>(replyJson, out, [&](auto const& reply) { out << reply.workspace << '\n'; });
    }

    /// @param host What `--to-host` was given.
    /// @return Why it cannot be a switch's destination: only a saved host's name and an `ssh://` URL can;
    ///         a window cannot ask its user for the token or CA another URL needs. Nothing when it can.
    [[nodiscard]] std::optional<std::string> unusableSwitchHost(std::string_view host)
    {
        auto const scheme = host.find("://");
        if (scheme == std::string_view::npos || host.starts_with("ssh://"))
            return std::nullopt;
        return std::format("--to-host {}: only a saved host's name or an ssh:// URL can be switched to; save "
                           "it first (the hosts: section of the configuration), then name it",
                           host);
    }

    [[nodiscard]] Params buildSwitch(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "switch" };
        auto const& toName = f.text("to-name");
        auto const& toHost = f.text("to-host");
        auto const& toWorkspace = f.text("to-workspace");
        if (!toName.empty() && !toHost.empty())
            return std::unexpected("--to-name and --to-host exclude each other"s);
        if (toName.empty() && toHost.empty() && toWorkspace.empty())
            return std::unexpected("switch needs a destination: --to-name, --to-host or --to-workspace"s);
        if (auto const unusable = unusableSwitchHost(toHost))
            return std::unexpected(*unusable);
        auto const& workspace = f.text("workspace");
        return vtcontrol::encodeJson(vtcontrol::SwitchWorkspaceRequest {
            .workspace = workspace.empty() ? std::nullopt : std::optional { workspace },
            .toName = toName,
            .toHost = toHost,
            .toWorkspace = toWorkspace });
    }

    /// Prints what a switch came to: `switched`, `focused` or `picker`, then the window's note if it has
    /// one. A refusal or failure is reported by switchExitStatus() instead.
    void humanSwitch(std::string_view replyJson, std::ostream& out)
    {
        printDecoded<vtcontrol::SwitchWorkspaceReply>(replyJson, out, [&](auto const& reply) {
            if (reply.outcome == "refused" || reply.outcome == "failed")
                return;
            out << reply.outcome << (reply.detail.empty() ? ""s : "  " + reply.detail) << '\n';
        });
    }

    /// Maps the window's answer to the exit status: `refused` is 5 (the window or its user declined),
    /// `failed` is 1, anything else 0. Says why on @p err.
    int switchExitStatus(std::string_view replyJson, std::ostream& err)
    {
        auto const reply = decodeReply<vtcontrol::SwitchWorkspaceReply>(replyJson);
        if (!reply)
        {
            err << "Error: the daemon's reply could not be read: " << replyJson << '\n';
            return exitCode(ExitStatus::Failed);
        }
        auto status = ExitStatus::Ok;
        if (reply->outcome == "refused")
            status = ExitStatus::Refused;
        else if (reply->outcome == "failed")
            status = ExitStatus::Failed;
        if (status != ExitStatus::Ok)
            err << "Error: " << (reply->detail.empty() ? "the switch was "s + reply->outcome : reply->detail)
                << '\n';
        return exitCode(status);
    }

    [[nodiscard]] Params buildApiDescribe(CLI::FlagStore const& flags)
    {
        auto const& words = VerbFlags { flags, "api.describe" }.words();
        if (words.size() != 1)
            return std::unexpected("api describe takes exactly one NAME"s);
        return vtcontrol::encodeJson(vtcontrol::ApiDescribeRequest { .name = std::string { words[0] } });
    }

    /// @return The request of an `extension` verb that names one extension, `{"name":NAME}`.
    template <typename Request>
    [[nodiscard]] Params buildExtensionNamed(CLI::FlagStore const& flags, std::string_view path)
    {
        auto const& words = VerbFlags { flags, path }.words();
        if (words.size() != 1)
            return std::unexpected(
                std::format("extension {} takes exactly one NAME", path.substr(path.find('.') + 1)));
        return vtcontrol::encodeJson(Request { .name = std::string { words[0] } });
    }

    [[nodiscard]] Params buildExtensionGrant(CLI::FlagStore const& flags)
    {
        return buildExtensionNamed<vtcontrol::ExtensionGrantRequest>(flags, "extension.grant");
    }

    [[nodiscard]] Params buildExtensionRevoke(CLI::FlagStore const& flags)
    {
        return buildExtensionNamed<vtcontrol::ExtensionRevokeRequest>(flags, "extension.revoke");
    }

    [[nodiscard]] Params buildExtensionStatus(CLI::FlagStore const& flags)
    {
        return buildExtensionNamed<vtcontrol::ExtensionStatusRequest>(flags, "extension.status");
    }

    [[nodiscard]] Params buildApiCall(CLI::FlagStore const& flags)
    {
        auto const& words = VerbFlags { flags, "api.call" }.words();
        if (words.empty() || words.size() > 2)
            return std::unexpected("api call takes a NAME and optionally a JSON document"s);
        // The name is the method (MethodSource::FirstWord); the params are what follows it.
        return std::string { words.size() == 2 ? words[1] : "{}"sv };
    }

    [[nodiscard]] Params buildBlockList(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "block.list" };
        return vtcontrol::encodeJson(
            vtcontrol::BlockListRequest { .pane = f.text("pane"), .limit = f.number("limit") });
    }

    /// @param words A verb's trailing words.
    /// @return The one block it names, empty for none, or why it names several.
    [[nodiscard]] std::expected<std::string, std::string> blockWord(std::span<std::string_view const> words)
    {
        if (words.size() > 1)
            return std::unexpected("at most one BLOCK may be named"s);
        return words.empty() ? std::string {} : std::string { words.front() };
    }

    [[nodiscard]] Params buildBlockRead(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "block.read" };
        if (f.isSet("prompt") && f.isSet("output"))
            return std::unexpected("--prompt and --output exclude each other"s);
        auto const block = blockWord(f.words());
        if (!block)
            return std::unexpected(block.error());
        auto part = vtcontrol::BlockPart::All;
        if (f.isSet("prompt"))
            part = vtcontrol::BlockPart::Prompt;
        else if (f.isSet("output"))
            part = vtcontrol::BlockPart::Output;
        return vtcontrol::encodeJson(
            vtcontrol::BlockReadRequest { .block = *block, .pane = f.text("pane"), .part = part });
    }

    [[nodiscard]] Params buildWait(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "wait" };
        // Bounded here, before anything converts it: a float past what an integer holds (1e300, inf, nan)
        // makes the conversion to milliseconds undefined.
        if (auto const seconds = f.seconds("timeout");
            !std::isfinite(seconds) || seconds < 0.0 || seconds > double { MaxTimeoutSeconds })
            return std::unexpected(
                std::format("--timeout takes a number of seconds up to {}, 0 for none", MaxTimeoutSeconds));
        auto const block = blockWord(f.words());
        if (!block)
            return std::unexpected(block.error());
        return vtcontrol::encodeJson(vtcontrol::WaitRequest { .block = *block, .pane = f.text("pane") });
    }

    [[nodiscard]] Params buildEvents(CLI::FlagStore const& flags)
    {
        auto const f = VerbFlags { flags, "events" };
        auto kinds = std::vector<std::string> {};
        for (auto const kind: std::views::split(std::string_view { f.text("kind") }, ',')
                                  | std::views::transform([](auto part) { return std::string_view { part }; })
                                  | std::views::filter([](auto part) { return !part.empty(); }))
            kinds.emplace_back(kind);
        return vtcontrol::encodeJson(
            vtcontrol::SubscribeRequest { .kinds = std::move(kinds), .pane = f.text("pane") });
    }

    // }}}

    /// The row table. A function-local static: Verbatim owns strings, which a constant cannot.
    [[nodiscard]] std::vector<ControlVerb> const& verbTable()
    {
        static auto const table = std::vector<ControlVerb> {
            ControlVerb {
                .path = "ls",
                .method = "workspace.list",
                .usage = "ls [--workspace W]",
                .summary = "Lists the workspaces, tabs and panes; * marks the active ones.",
                .options =
                    [] {
                        return withConnectionOptions({ CLI::Option {
                            "workspace", CLI::Value { ""s }, "Lists this workspace only.", "W" } });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildList,
                .printHuman = humanList,
            },
            ControlVerb {
                .path = "new",
                .method = "tab.create",
                .usage = "new [--workspace W | --new-workspace] [--cwd DIR] [--name NAME] [--no-focus] [-- "
                         "CMD...]",
                .summary = "Opens a tab and prints its pane id.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option {
                                "workspace", CLI::Value { ""s }, "Opens the tab in this workspace.", "W" },
                            CLI::Option {
                                "new-workspace", CLI::Value { false }, "Opens the tab in a new workspace." },
                            CLI::Option { "cwd", CLI::Value { ""s }, "The working directory.", "DIR" },
                            CLI::Option { "name", CLI::Value { ""s }, "Names the new tab NAME.", "NAME" },
                            noFocusOption(),
                        });
                    },
                .verbatim = CLI::Verbatim { "CMD", "The program and arguments to run instead of the shell." },
                .buildParams = buildNew,
                .printHuman = humanPane<vtcontrol::CreateTabReply>,
            },
            ControlVerb {
                .path = "split",
                .method = "pane.split",
                .usage = "split [--pane P] [--right | --below] [--ratio PCT] [--cwd DIR] [--name NAME] "
                         "[--no-focus] [-- CMD...]",
                .summary = "Splits a pane and prints the new pane's id.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "right", CLI::Value { false }, "Puts the new pane to the right." },
                            CLI::Option { "below", CLI::Value { false }, "Puts the new pane below." },
                            CLI::Option { "ratio",
                                          CLI::Value { ""s },
                                          "The share of the old pane the new one gets, 1 to 99.",
                                          "PCT" },
                            CLI::Option { "cwd", CLI::Value { ""s }, "The working directory.", "DIR" },
                            CLI::Option { "name", CLI::Value { ""s }, "Names the new pane NAME.", "NAME" },
                            noFocusOption(),
                        });
                    },
                .verbatim = CLI::Verbatim { "CMD", "The program and arguments to run instead of the shell." },
                .buildParams = buildSplit,
                .printHuman = humanPane<vtcontrol::SplitReply>,
            },
            ControlVerb {
                .path = "send",
                .method = "pane.send",
                .usage = "send [--pane P] [--enter] [--wait] TEXT...|-",
                .summary = "Types text into a pane; --wait exits with the command's own status.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "enter", CLI::Value { false }, "Appends a carriage return." },
                            CLI::Option {
                                "wait",
                                CLI::Value { false },
                                "Waits for the command the text starts, and exits with its status." },
                        });
                    },
                .verbatim = CLI::Verbatim { "TEXT",
                                            "The words to type, joined by spaces; - reads standard input. "
                                            "Put -- before text that starts with an option's name or a "
                                            "dash: a dash word no option has is refused." },
                .buildParams = buildSend,
                .printHuman = humanNothing,
                .input = InputExpansion::Stdin,
                .replyExitStatus = blockExitStatus<vtcontrol::SendReply>,
            },
            ControlVerb {
                .path = "pane.capture",
                .method = "pane.capture",
                .usage = "pane capture [--pane P] [--scrollback N | --all]",
                .summary = "Prints a pane's text.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "scrollback",
                                          CLI::Value { 0U },
                                          "Includes N history lines above the page.",
                                          "N" },
                            CLI::Option { "all", CLI::Value { false }, "Includes all of the history." },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildCapture,
                .printHuman = humanCapture,
            },
            ControlVerb {
                .path = "close",
                .method = "pane.close",
                .usage = "close [--pane P | --tab T]",
                .summary = "Closes a pane, or a tab with all its panes.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "tab", CLI::Value { ""s }, "Closes this tab instead.", "T" },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildClose,
                .printHuman = humanNothing,
                .alternateMethod = "tab.close",
                .usesAlternateMethod = closesTab,
            },
            ControlVerb {
                .path = "rename",
                .method = "object.rename",
                .usage = "rename OBJECT NAME",
                .summary = "Names a workspace, tab or pane, which addresses it too; an empty name clears it.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim =
                    CLI::Verbatim {
                        "OBJECT NAME",
                        "The object, e.g. pane:logs or workspace:2, and its new name.",
                    },
                .buildParams = buildRename,
                .printHuman = humanNothing,
            },
            ControlVerb {
                .path = "workspace.new",
                .method = "workspace.create",
                .usage = "workspace new [--cwd DIR] [--name NAME]",
                .summary = "Opens a workspace with one tab and prints its id.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option { "cwd", CLI::Value { ""s }, "Where the first pane starts.", "DIR" },
                            CLI::Option { "name",
                                          CLI::Value { ""s },
                                          "Names the workspace NAME; without it, it is named after its "
                                          "folder.",
                                          "NAME" },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildWorkspaceNew,
                .printHuman = humanWorkspace<vtcontrol::CreateWorkspaceReply>,
            },
            ControlVerb {
                .path = "workspace.close",
                .method = "workspace.close",
                .usage = "workspace close WORKSPACE",
                .summary = "Closes a workspace with all its tabs and panes, ending their shells.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "WORKSPACE", "The workspace to close." },
                .buildParams = buildWorkspaceClose,
                .printHuman = humanNothing,
            },
            ControlVerb {
                .path = "workspace.move",
                .method = "workspace.move",
                .usage = "workspace move --to N WORKSPACE",
                .summary = "Moves a workspace to position N of the workspace order, counted from 1.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option { "to", CLI::Value { 0U }, "The position to move to, from 1.", "N" },
                        });
                    },
                .verbatim = CLI::Verbatim { "WORKSPACE", "The workspace to move." },
                .buildParams = buildWorkspaceMove,
                .printHuman = humanNothing,
            },
            ControlVerb {
                .path = "tab.move",
                .method = "tab.move",
                .usage = "tab move [--workspace W] --to N TAB",
                .summary = "Moves a tab to position N of a workspace, which may be another one.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option { "workspace",
                                          CLI::Value { ""s },
                                          "The workspace to move it into; without it, the caller's.",
                                          "W" },
                            CLI::Option { "to", CLI::Value { 0U }, "The position to move to, from 1.", "N" },
                        });
                    },
                .verbatim = CLI::Verbatim { "TAB", "The tab to move." },
                .buildParams = buildTabMove,
                .printHuman = humanNothing,
            },
            ControlVerb {
                .path = "pane.move",
                .method = "pane.move",
                .usage = "pane move (--tab T | --workspace W [--to N] | --new-workspace) PANE",
                .summary =
                    "Moves a pane into another tab as a split, into a workspace as a tab, or into a new "
                    "workspace.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option { "tab", CLI::Value { ""s }, "The tab it joins, as a split.", "T" },
                            CLI::Option {
                                "workspace", CLI::Value { ""s }, "The workspace it becomes a tab of.", "W" },
                            CLI::Option { "to",
                                          CLI::Value { ""s },
                                          "With --workspace: its position, from 1; the end without.",
                                          "N" },
                            CLI::Option {
                                "new-workspace", CLI::Value { false }, "Moves it into a new workspace." },
                        });
                    },
                .verbatim = CLI::Verbatim { "PANE", "The pane to move." },
                .buildParams = buildPaneMove,
                .printHuman = humanWorkspace<vtcontrol::MovePaneReply>,
            },
            ControlVerb {
                .path = "switch",
                .method = "workspace.switch",
                .usage = "switch [--workspace W] (--to-name N | --to-host H | --to-workspace W2) "
                         "[--to-workspace W2]",
                .summary = "Asks one window to switch to another workspace or daemon.",
                .options =
                    [] {
                        return withConnectionOptions({
                            CLI::Option { "workspace",
                                          CLI::Value { ""s },
                                          "The workspace whose window switches: the window selecting it that "
                                          "was focused last. Without it, the window selecting the workspace "
                                          "of $CONTOUR_PANE, and without a pane the window that raises for "
                                          "the daemon.",
                                          "W" },
                            CLI::Option { "to-name",
                                          CLI::Value { ""s },
                                          "Switches to the local daemon of this name.",
                                          "N" },
                            CLI::Option { "to-host",
                                          CLI::Value { ""s },
                                          "Switches to a saved host's daemon, or an ssh:// URL's.",
                                          "H" },
                            CLI::Option { "to-workspace",
                                          CLI::Value { ""s },
                                          "Switches to this workspace of the destination daemon (an id, a "
                                          "name, a position); without it the window decides or asks.",
                                          "W2" },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildSwitch,
                .printHuman = humanSwitch,
                .replyExitStatus = switchExitStatus,
            },
            ControlVerb {
                .path = "extension.list",
                .method = "extension.list",
                .usage = "extension list",
                .summary = "Lists the daemon's extensions, and the question each pending one asks.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = std::nullopt,
                .buildParams = buildNothing,
                .printHuman = humanExtensionList,
            },
            ControlVerb {
                .path = "extension.grant",
                .method = "extension.grant",
                .usage = "extension grant NAME",
                .summary = "Asks the attached Contour windows again for NAME's pending grant; only a window "
                           "grants it.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "NAME", "The daemon extension." },
                .buildParams = buildExtensionGrant,
                .printHuman = humanExtensionGrant,
            },
            ControlVerb {
                .path = "extension.revoke",
                .method = "extension.revoke",
                .usage = "extension revoke NAME",
                .summary = "Forgets NAME's grant and stops it; it asks again.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "NAME", "The daemon extension." },
                .buildParams = buildExtensionRevoke,
                .printHuman = humanExtensionRevoke,
            },
            ControlVerb {
                .path = "extension.status",
                .method = "extension.status",
                .usage = "extension status NAME",
                .summary =
                    "Prints what NAME last published of itself; fails, saying why, when it does not run.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "NAME", "The daemon extension." },
                .buildParams = buildExtensionStatus,
                .printHuman = humanExtensionStatus,
                .replyExitStatus = extensionStatusExitStatus,
            },
            ControlVerb {
                .path = "api.list",
                .method = "api.list",
                .usage = "api list [-q]",
                .summary = "Lists the methods and events of the control API.",
                .options =
                    [] {
                        return withConnectionOptions({ CLI::Option { CLI::OptionName { 'q', "quiet" },
                                                                     CLI::Value { false },
                                                                     "Prints the names only." } });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildNothing,
                .printHuman = humanApiList,
                .briefFlag = "quiet",
                .printBrief = briefApiList,
            },
            ControlVerb {
                .path = "api.describe",
                .method = "api.describe",
                .usage = "api describe NAME",
                .summary = "Describes one method or event: its schemas and examples.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "NAME", "The method or event." },
                .buildParams = buildApiDescribe,
                .printHuman = humanJson,
                .human = HumanForm::Json,
            },
            ControlVerb {
                .path = "api.call",
                .method = "",
                .usage = "api call NAME [JSON|@FILE|-]",
                .summary = "Calls any method with the given request JSON, sent as is and without context.",
                .options = [] { return withConnectionOptions({}); },
                .verbatim = CLI::Verbatim { "NAME [JSON|@FILE|-]",
                                            "The method, and its request as JSON, @FILE or - for standard "
                                            "input; {} by default." },
                .buildParams = buildApiCall,
                .printHuman = humanJson,
                .methodSource = MethodSource::FirstWord,
                .context = ContextPolicy::Omit,
                .human = HumanForm::Json,
                .input = InputExpansion::StdinOrFile,
            },
            ControlVerb {
                .path = "api.wit",
                .method = "",
                .usage = "api wit",
                .summary = "Prints the control API as the WIT package a WebAssembly extension imports.",
                .options = [] { return CLI::OptionList {}; },
                .verbatim = std::nullopt,
                .buildParams = buildNothing,
                .printHuman = humanWit,
            },
            ControlVerb {
                .path = "block.list",
                .method = "block.list",
                .usage = "block list [--pane P] [--limit N]",
                .summary = "Lists a pane's recent command blocks, newest first.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "limit", CLI::Value { 20U }, "At most N blocks.", "N" },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildBlockList,
                .printHuman = humanBlockList,
            },
            ControlVerb {
                .path = "block.read",
                .method = "block.read",
                .usage = "block read [BLOCK] [--pane P] [--prompt | --output]",
                .summary = "Prints a command block's text; without BLOCK, the pane's last finished one.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "prompt", CLI::Value { false }, "Prints the prompt only." },
                            CLI::Option { "output", CLI::Value { false }, "Prints the output only." },
                        });
                    },
                .verbatim =
                    CLI::Verbatim { "BLOCK", "The block's id; the pane's last finished block by default." },
                .buildParams = buildBlockRead,
                .printHuman = humanBlockRead,
            },
            ControlVerb {
                .path = "wait",
                .method = "block.wait",
                .usage = "wait [BLOCK] [--pane P] [--timeout SECONDS]",
                .summary = "Waits for a command block to finish and exits with the command's own status.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option { "timeout",
                                          CLI::Value { 0.0 },
                                          "Gives up after SECONDS (exit status 1, \"timed out\"); 0 waits "
                                          "for as long as it takes.",
                                          "SECONDS" },
                        });
                    },
                .verbatim =
                    CLI::Verbatim { "BLOCK", "The block's id; the pane's next block to finish by default." },
                .buildParams = buildWait,
                .printHuman = humanNothing,
                .replyExitStatus = blockExitStatus<vtcontrol::WaitReply>,
                .timeoutFlag = "timeout",
            },
            ControlVerb {
                .path = "events",
                .method = "events.subscribe",
                .usage = "events [--follow] [--kind K[,K...]] [--pane P]",
                .summary = "Prints the first matching event, or with --follow every one until Ctrl+C.",
                .options =
                    [] {
                        return withConnectionOptions({
                            paneOption(),
                            CLI::Option {
                                "follow", CLI::Value { false }, "Keeps printing events until Ctrl+C." },
                            CLI::Option {
                                "kind",
                                CLI::Value { ""s },
                                "Only these events, a comma-separated list such as block.finished,pane.bell.",
                                "K" },
                        });
                    },
                .verbatim = std::nullopt,
                .buildParams = buildEvents,
                .printHuman = humanEvent,
                .mode = VerbMode::Stream,
                .followFlag = "follow",
            },
        };
        return table;
    }
} // namespace

namespace
{
    /// The channel that dials a transport for every call.
    class TransportChannel final: public ControlChannel
    {
      public:
        explicit TransportChannel(std::shared_ptr<vthost::ITransportFactory> transport):
            _transport { std::move(transport) }
        {
        }

        [[nodiscard]] std::expected<std::string, ControlClientError> call(
            std::string_view method,
            std::string_view params,
            std::string_view context,
            std::optional<std::chrono::milliseconds> timeout) override
        {
            return named(vthost::client::runControlCall(*_transport, method, params, context, timeout));
        }

        [[nodiscard]] std::expected<void, ControlClientError> stream(
            std::string_view params,
            std::string_view context,
            std::function<vthost::client::StreamStep(std::string_view)> onEvent,
            core::async::StopToken const& stop) override
        {
            return named(
                vthost::client::runEventStream(*_transport, params, context, std::move(onEvent), stop));
        }

      private:
        /// Says which daemon an unreachable one was: a bare "connect failed" leaves a script guessing.
        template <typename T>
        [[nodiscard]] std::expected<T, ControlClientError> named(
            std::expected<T, ControlClientError> result) const
        {
            if (!result && result.error().failure == ControlFailure::Unreachable)
                result.error().message = std::format(
                    "cannot reach the daemon at {}: {}", _transport->describe(), result.error().message);
            return result;
        }

        std::shared_ptr<vthost::ITransportFactory> _transport;
    };

    /// Writes a failed call the way every verb does: `Error: <message>`, then an ambiguous target's
    /// candidates one per line.
    void reportFailure(ControlClientError const& error, std::ostream& err)
    {
        err << "Error: " << (error.failure == ControlFailure::TimedOut ? "timed out"s : error.message)
            << '\n';
        if (error.remote)
            for (auto const& candidate: error.remote->candidates)
                err << "  " << candidate << '\n';
    }

    /// @return Exit status of a malformed command line, after saying why.
    [[nodiscard]] int reportBadUsage(std::string_view message, std::ostream& err)
    {
        err << "Error: " << message << '\n';
        return exitCode(ExitStatus::BadUsage);
    }

    [[nodiscard]] bool isLocal(ControlVerb const& verb) noexcept
    {
        return verb.method.empty() && verb.methodSource == MethodSource::Fixed;
    }

    /// @param verb A verb.
    /// @param flags Its flags.
    /// @param io Where standard input and files are read.
    /// @param owned Keeps the text the returned words may point into alive.
    /// @return The flags with the last word read as the verb's InputExpansion says, or why it cannot be.
    [[nodiscard]] std::expected<CLI::FlagStore, std::string> expandInput(ControlVerb const& verb,
                                                                         CLI::FlagStore const& flags,
                                                                         ControlIo const& io,
                                                                         std::string& owned)
    {
        auto expanded = flags;
        auto& words = expanded.verbatim;
        auto const index = verb.input == InputExpansion::Stdin ? std::size_t { 0 } : std::size_t { 1 };
        auto const eligible = verb.input == InputExpansion::Stdin ? words.size() == 1 : words.size() == 2;
        if (verb.input == InputExpansion::None || !eligible)
            return expanded;
        if (words[index] == "-")
        {
            owned.assign(std::istreambuf_iterator<char> { io.in }, {});
            words[index] = owned;
        }
        else if (verb.input == InputExpansion::StdinOrFile && words[index].starts_with('@'))
        {
            auto const name = words[index].substr(1);
            auto const path = core::pathFromUtf8(name);
            if (!path)
                return std::unexpected(std::format("'{}' is not a usable file name", name));
            auto text = io.fs.readFile(*path);
            if (!text)
                return std::unexpected(std::format("cannot read '{}': {}", name, text.error()));
            owned = std::move(*text);
            words[index] = owned;
        }
        return expanded;
    }

    /// @param flags A verb's flags.
    /// @param path The verb's path.
    /// @return The call's time limit, if the verb has one set.
    [[nodiscard]] std::optional<std::chrono::milliseconds> timeoutOf(ControlVerb const& verb,
                                                                     CLI::FlagStore const& flags)
    {
        if (verb.timeoutFlag.empty())
            return std::nullopt;
        auto const seconds = VerbFlags { flags, verb.path }.seconds(verb.timeoutFlag);
        if (seconds <= 0.0)
            return std::nullopt;
        return std::chrono::milliseconds { static_cast<std::chrono::milliseconds::rep>(seconds * 1000.0) };
    }

    /// Prints a reply for people.
    void printReply(ControlVerb const& verb,
                    CLI::FlagStore const& flags,
                    std::string_view reply,
                    ControlIo const& io)
    {
        auto const brief = !verb.briefFlag.empty() && verb.printBrief != nullptr
                           && VerbFlags { flags, verb.path }.isSet(verb.briefFlag);
        if (brief)
            verb.printBrief(reply, io.out);
        else if (verb.human == HumanForm::Json && io.target == OutputTarget::Terminal)
            verb.printHuman(glz::prettify_json(reply), io.out);
        else
            verb.printHuman(reply, io.out);
    }

    /// Subscribes and prints every event until the stream ends: after the first when the verb is not told to
    /// follow, at Ctrl+C otherwise.
    [[nodiscard]] int streamAndPrint(ControlVerb const& verb,
                                     CLI::FlagStore const& flags,
                                     std::string_view params,
                                     std::string_view context,
                                     ControlChannel& channel,
                                     ControlIo const& io)
    {
        auto const f = VerbFlags { flags, verb.path };
        auto const json = f.isSet("json");
        auto const follows = verb.followFlag.empty() || f.isSet(verb.followFlag);
        auto const onEvent = [&](std::string_view eventJson) {
            if (json)
                io.out << eventJson << '\n';
            else
            {
                auto const now = std::chrono::floor<std::chrono::seconds>(io.clock.now());
                io.out << std::format("{:%H:%M:%S} ", now);
                verb.printHuman(eventJson, io.out);
            }
            io.out.flush();
            return follows ? vthost::client::StreamStep::Continue : vthost::client::StreamStep::Stop;
        };
        auto const ended = channel.stream(params, context, onEvent, io.stop);
        if (!ended)
        {
            reportFailure(ended.error(), io.err);
            return exitCode(exitStatusFor(ended.error()));
        }
        return exitCode(io.stop.stop_requested() ? ExitStatus::Interrupted : ExitStatus::Ok);
    }

    /// Calls the verb's method with its prepared params, and prints what comes back.
    [[nodiscard]] int callAndPrint(ControlVerb const& verb,
                                   CLI::FlagStore const& flags,
                                   std::string_view params,
                                   ControlChannel& channel,
                                   ControlIo const& io)
    {
        auto const context =
            verb.context == ContextPolicy::Send ? io.env.get("CONTOUR_PANE").value_or(""s) : ""s;
        if (verb.mode == VerbMode::Stream)
            return streamAndPrint(verb, flags, params, context, channel, io);
        auto const reply = channel.call(methodFor(verb, flags), params, context, timeoutOf(verb, flags));
        if (!reply)
        {
            reportFailure(reply.error(), io.err);
            return exitCode(exitStatusFor(reply.error()));
        }
        if (VerbFlags { flags, verb.path }.isSet("json"))
            io.out << *reply << '\n';
        else
            printReply(verb, flags, *reply, io);
        return verb.replyExitStatus != nullptr ? verb.replyExitStatus(*reply, io.err)
                                               : exitCode(ExitStatus::Ok);
    }

    /// Reads a file named on the command line.
    /// @return Its text, nothing when @p name is empty, or why it cannot be read.
    [[nodiscard]] std::expected<std::string, std::string> readOptionFile(core::platform::FileSystem& fs,
                                                                         std::string_view option,
                                                                         std::string const& name)
    {
        if (name.empty())
            return std::string {};
        auto const path = core::pathFromUtf8(name);
        if (!path)
            return std::unexpected(std::format("--{}: '{}' is not a usable file name", option, name));
        return fs.readFile(*path).transform_error([&](auto const& reason) {
            return std::format("--{}: cannot read '{}': {}", option, name, reason);
        });
    }

    /// @param text A token file's contents.
    /// @return The token: carriage returns and trailing whitespace dropped, inner spaces kept.
    [[nodiscard]] std::string cleanToken(std::string text)
    {
        std::erase(text, '\r');
        while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t'))
            text.pop_back();
        return text;
    }
    /// A verb's flags with their input read, and the request they build.
    struct PreparedRequest
    {
        /// Owns the text the words of @ref flags were read from (standard input, a file); on the heap, so
        /// moving the request does not move the characters those words point at.
        std::shared_ptr<std::string> text = std::make_shared<std::string>();
        CLI::FlagStore flags; ///< The flags, the last word expanded.
        std::string params;   ///< The request JSON.
    };

    /// @return The prepared request, or the exit status after saying why the command line is malformed.
    [[nodiscard]] std::expected<PreparedRequest, int> prepareRequest(ControlVerb const& verb,
                                                                     CLI::FlagStore const& flags,
                                                                     ControlIo const& io)
    {
        auto prepared = PreparedRequest {};
        auto expanded = expandInput(verb, flags, io, *prepared.text);
        if (!expanded)
            return std::unexpected(reportBadUsage(expanded.error(), io.err));
        auto params = verb.buildParams(*expanded);
        if (!params)
            return std::unexpected(reportBadUsage(params.error(), io.err));
        prepared.flags = *std::move(expanded);
        prepared.params = *std::move(params);
        return prepared;
    }

    /// Runs a verb that never reaches a daemon.
    [[nodiscard]] int runLocal(ControlVerb const& verb, ControlIo const& io)
    {
        verb.printHuman("", io.out);
        return exitCode(ExitStatus::Ok);
    }
} // namespace

std::unique_ptr<ControlChannel> makeTransportChannel(std::shared_ptr<vthost::ITransportFactory> transport)
{
    return std::make_unique<TransportChannel>(std::move(transport));
}

vthost::client::SavedHostResolver makeSavedHostResolver(HostLookup lookup,
                                                        core::platform::FileSystem const& fileSystem,
                                                        std::shared_ptr<vthost::IStdioSpawner> spawner,
                                                        SshPrompting prompting,
                                                        TlsTrust tls)
{
    return [lookup = std::move(lookup),
            &fileSystem,
            spawner = std::move(spawner),
            prompting = std::move(prompting),
            tls = std::move(tls)](std::string_view spec, std::string_view daemonFingerprint)
               -> std::expected<std::shared_ptr<vthost::ITransportFactory>, std::string> {
        return lookup(spec)
            .and_then([&](config::HostEntry const& host) {
                auto hostTls = tls;
                hostTls.daemonFingerprint = std::string { daemonFingerprint };
                return makeHostTransport(
                    std::string { spec }, host, fileSystem, spawner, prompting, std::move(hostTls));
            })
            .transform([](HostTransport transport) { return std::move(transport.factory); })
            .transform_error(
                [&](std::string const& why) { return std::format("--daemon {}: {}", spec, why); });
    };
}

ExitStatus exitStatusFor(vtcontrol::ControlErrorCode code) noexcept
{
    using vtcontrol::ControlErrorCode;
    switch (code)
    {
        case ControlErrorCode::BadRequest: return ExitStatus::BadUsage;
        case ControlErrorCode::NotFound:
        case ControlErrorCode::Ambiguous: return ExitStatus::TargetNotFound;
        case ControlErrorCode::MethodNotFound:
        case ControlErrorCode::Unsupported:
        case ControlErrorCode::Forbidden:
        case ControlErrorCode::Failed:
        case ControlErrorCode::LimitReached:
        case ControlErrorCode::NotPending: break;
    }
    return ExitStatus::Failed;
}

ExitStatus exitStatusFor(ControlFailure failure) noexcept
{
    switch (failure)
    {
        case ControlFailure::Unreachable:
        case ControlFailure::Disconnected: return ExitStatus::Unreachable;
        case ControlFailure::Misconfigured: return ExitStatus::BadUsage;
        case ControlFailure::Refused:
        case ControlFailure::Unsupported:
        case ControlFailure::Untrusted:
        case ControlFailure::Declined:
        case ControlFailure::TimedOut:
        case ControlFailure::Remote: break;
    }
    return ExitStatus::Failed;
}

ExitStatus exitStatusFor(ControlClientError const& error) noexcept
{
    if (error.failure == ControlFailure::Remote && error.remote)
        return exitStatusFor(error.remote->code);
    return exitStatusFor(error.failure);
}

int exitStatusForBlock(vtcontrol::BlockInfo const& block) noexcept
{
    if (block.state == vtcontrol::BlockState::Superseded || !block.exitCode || *block.exitCode < 0)
        return exitCode(ExitStatus::Failed);
    return std::min(*block.exitCode, int32_t { 255 });
}

std::optional<std::string> exitStatusNote(vtcontrol::BlockInfo const& block)
{
    if (block.state == vtcontrol::BlockState::Superseded)
        return "note: the command's block was superseded; exiting 1"s;
    if (!block.exitCode)
        return "note: the command reported no exit code; exiting 1"s;
    if (*block.exitCode < 0)
        return std::format("note: the command's exit code is {}; exiting 1", *block.exitCode);
    return std::nullopt;
}

std::span<ControlVerb const> controlVerbs()
{
    return verbTable();
}

std::span<ControlVerbGroup const> controlVerbGroups()
{
    static constexpr auto Groups = std::array {
        ControlVerbGroup { "pane", "Reads panes." },
        ControlVerbGroup { "workspace", "Opens, closes and reorders workspaces." },
        ControlVerbGroup { "tab", "Moves tabs." },
        ControlVerbGroup { "api", "Explores and calls the control API." },
        ControlVerbGroup { "extension",
                           "Lists, asks for and revokes the grants of the daemon's extensions." },
    };
    return Groups;
}

std::string_view methodFor(ControlVerb const& verb, CLI::FlagStore const& flags)
{
    if (verb.methodSource == MethodSource::FirstWord)
    {
        auto const& words = flags.verbatim;
        return words.empty() ? std::string_view {} : words.front();
    }
    if (verb.usesAlternateMethod != nullptr && verb.usesAlternateMethod(flags))
        return verb.alternateMethod;
    return verb.method;
}

int runControlVerb(ControlVerb const& verb,
                   CLI::FlagStore const& flags,
                   ControlChannel& channel,
                   ControlIo const& io)
{
    auto prepared = prepareRequest(verb, flags, io);
    if (!prepared)
        return prepared.error();
    if (isLocal(verb))
        return runLocal(verb, io);
    return callAndPrint(verb, prepared->flags, prepared->params, channel, io);
}

std::expected<std::unique_ptr<ControlChannel>, ExitStatus> openControlChannel(CLI::FlagStore const& flags,
                                                                              std::string_view flagPath,
                                                                              ControlIo const& io)
{
    auto const f = VerbFlags { flags, flagPath };
    auto const token = readOptionFile(io.fs, "token-file", f.text("token-file"));
    auto const authority = readOptionFile(io.fs, "tls-ca", f.text("tls-ca"));
    if (!token || !authority)
    {
        (void) reportBadUsage(!token ? token.error() : authority.error(), io.err);
        return std::unexpected(ExitStatus::BadUsage);
    }
    auto const transport = vthost::client::resolveControlEndpoint(
        vthost::client::ControlEndpointOptions { .daemon = f.text("daemon"),
                                                 .token = cleanToken(*token),
                                                 .tlsCaPem = *authority,
                                                 .daemonFingerprint = f.text("daemon-fingerprint"),
                                                 .knownDaemons = io.knownDaemons,
                                                 .pinPrompt = io.pinPrompt,
                                                 .keySourceProvider = io.keySourceProvider,
                                                 .resolveSavedHost = io.resolveSavedHost,
                                                 .localDaemons = io.localDaemons,
                                                 .savedHosts = io.savedHosts },
        io.env);
    if (!transport)
    {
        reportFailure(transport.error(), io.err);
        return std::unexpected(exitStatusFor(transport.error()));
    }
    return makeTransportChannel(*transport);
}

int runControlVerb(ControlVerb const& verb, CLI::FlagStore const& flags, ControlIo const& io)
{
    auto prepared = prepareRequest(verb, flags, io);
    if (!prepared)
        return prepared.error();
    if (isLocal(verb))
        return runLocal(verb, io);

    auto channel = openControlChannel(flags, verb.path, io);
    if (!channel)
        return exitCode(channel.error());
    return callAndPrint(verb, prepared->flags, prepared->params, **channel, io);
}

} // namespace contour::cli
