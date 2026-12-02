// SPDX-License-Identifier: Apache-2.0
//
// The control CLI verbs: their flags, requests, human output and exit statuses, over a channel that answers
// from a script instead of a daemon.

#include <contour/cli/ContourApp.hpp>
#include <contour/cli/ControlVerbs.hpp>
#include <contour/config/HostUrl.hpp>

#include <core/Environment.hpp>
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>
#include <core/async/StopToken.hpp>
#include <core/platform/Clock.hpp>
#include <core/platform/testing/InMemoryFileSystem.hpp>
#include <core/testing/Environment.hpp>
#include <core/testing/ScopedTempDir.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <testing/ExactBuffer.hpp>
#include <vtcontrol/Catalog.hpp>
#include <vtcontrol/Json.hpp>
#include <vtcontrol/Wit.hpp>
#include <vthost/KnownDaemons.hpp>
#include <vthost/SocketPath.hpp>
#include <vthost/StdioChild.hpp>
#include <vthost/testing/CountingRandom.hpp>

using namespace std::string_literals;
using namespace std::string_view_literals;
using contour::cli::ControlIo;
using contour::cli::ExitStatus;
using vthost::client::ControlClientError;
using vthost::client::ControlFailure;

namespace
{

/// A channel that records the call it was given and answers a scripted result.
class ScriptedChannel final: public contour::cli::ControlChannel
{
  public:
    explicit ScriptedChannel(std::expected<std::string, ControlClientError> answer):
        _answer { std::move(answer) }
    {
    }

    [[nodiscard]] std::expected<std::string, ControlClientError> call(
        std::string_view method,
        std::string_view params,
        std::string_view context,
        std::optional<std::chrono::milliseconds> /*timeout*/) override
    {
        calls.emplace_back(Call { std::string { method }, std::string { params }, std::string { context } });
        return _answer;
    }

    struct Call
    {
        std::string method;
        std::string params;
        std::string context;
    };

    [[nodiscard]] std::expected<void, ControlClientError> stream(
        std::string_view params,
        std::string_view context,
        std::function<vthost::client::StreamStep(std::string_view)> onEvent,
        core::async::StopToken const& /*stop*/) override
    {
        calls.emplace_back(Call { "events.subscribe", std::string { params }, std::string { context } });
        for (auto const& event: events)
        {
            ++delivered;
            if (onEvent(event) == vthost::client::StreamStep::Stop)
                break;
        }
        if (streamFailure)
            return std::unexpected(*streamFailure);
        return {};
    }

    std::vector<Call> calls;
    std::vector<std::string> events;                 ///< What a stream delivers, in order.
    std::optional<ControlClientError> streamFailure; ///< How a stream ends once its events are out.
    std::size_t delivered = 0;                       ///< How many events were handed to the verb.

  private:
    std::expected<std::string, ControlClientError> _answer;
};

/// @return A failed call the daemon answered with @p code.
ControlClientError remoteError(vtcontrol::ControlErrorCode code, std::string const& message)
{
    return ControlClientError { .failure = ControlFailure::Remote,
                                .message = message,
                                .remote = vtcontrol::ControlError {
                                    .code = code, .message = message, .candidates = {} } };
}

/// Everything a verb run touches, with its output captured.
struct Run
{
    core::testing::FakeEnvironment env { { { "CONTOUR_PANE",
                                             "pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ad" } } };
    core::platform::testing::InMemoryFileSystem fs {};
    vthost::testing::CountingRandom random {};
    vthost::KnownDaemons known { fs, "/pins/known_daemons", random };
    std::istringstream in {};
    std::ostringstream out {};
    std::ostringstream err {};
    core::platform::ManualWallClock clock { std::chrono::system_clock::time_point {}
                                            + std::chrono::hours { 12 } };
    core::async::StopSource stop {};

    [[nodiscard]] ControlIo io()
    {
        return ControlIo { .env = env,
                           .fs = fs,
                           .in = in,
                           .out = out,
                           .err = err,
                           .clock = clock,
                           .target = contour::cli::OutputTarget::Pipe,
                           .stop = stop.get_token(),
                           .knownDaemons = &known };
    }
};

/// Parses @p args (after `contour`) against the application's own syntax, keeping a refusal.
auto tryParse(std::vector<std::string_view> const& args)
{
    static auto const app = contour::cli::ContourApp { core::defaultEnvironment() };
    auto line = core::cli::StringViewList { "contour" };
    line.insert(line.end(), args.begin(), args.end());
    return core::cli::parse(app.parameterDefinition(), line);
}

/// Parses @p args (after `contour`), which must be accepted.
core::cli::FlagStore parseFlags(std::vector<std::string_view> const& args)
{
    auto parsed = tryParse(args);
    REQUIRE(parsed.has_value());
    return *std::move(parsed);
}

contour::cli::ControlVerb const& verbNamed(std::string_view path)
{
    auto const verbs = contour::cli::controlVerbs();
    auto const found = std::ranges::find(verbs, path, &contour::cli::ControlVerb::path);
    REQUIRE(found != verbs.end());
    return *found;
}

} // namespace

TEST_CASE("split builds its request from flags", "[contour][cli][control]")
{
    auto const flags =
        parseFlags({ "split", "--below", "--ratio", "30", "--no-focus", "--", "htop", "-d", "5" });
    auto const params = verbNamed("split").buildParams(flags);
    REQUIRE(params.has_value());
    CHECK(*params
          == vtcontrol::encodeJson(vtcontrol::SplitRequest { .direction = vtcontrol::SplitDirection::Below,
                                                             .ratioPercent = 30,
                                                             .command = { "htop", "-d", "5" },
                                                             .focus = vtcontrol::FocusPolicy::Keep }));
}

TEST_CASE("ControlVerbs: ls and new take --workspace W and --new-workspace", "[contour][cli][control]")
{
    auto const list = verbNamed("ls").buildParams(parseFlags({ "ls", "--workspace", "w1" }));
    REQUIRE(list.has_value());
    CHECK(*list == vtcontrol::encodeJson(vtcontrol::ListRequest { .workspace = "w1" }));

    struct Row
    {
        std::vector<std::string_view> args;
        std::string_view workspace;
        vtcontrol::WorkspacePlacement placement;
    };
    auto const rows = std::array {
        Row { { "new", "--new-workspace" }, "", vtcontrol::WorkspacePlacement::New },
        Row { { "new", "--workspace", "w2" }, "w2", vtcontrol::WorkspacePlacement::Existing },
    };
    for (auto const& row: rows)
    {
        auto const params = verbNamed("new").buildParams(parseFlags(row.args));
        REQUIRE(params.has_value());
        auto const request = vtcontrol::decodeJson<vtcontrol::CreateTabRequest>(*params);
        REQUIRE(request.has_value());
        CHECK(request->workspace == row.workspace);
        CHECK(request->placement == row.placement);
    }
}

TEST_CASE("ControlVerbs: the old --window flag is an unknown option", "[contour][cli][control]")
{
    // The parser refuses it, and ContourApp::run turns a refusal into EXIT_FAILURE (see App::run).
    for (auto const option: std::array<std::string_view, 2> { "--window", "--new-window" })
    {
        auto const parsed = tryParse({ "ls", option });
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().message.contains(option));
    }
}

TEST_CASE("ControlVerbs: new refuses an unknown option instead of running it", "[contour][cli][control]")
{
    // The parser refuses what is spelled like an option before the command starts, so the removed
    // --window / --new-window flags can no longer be run as a command by accident.
    for (auto const& args: std::array<std::vector<std::string_view>, 3> {
             std::vector<std::string_view> { "new", "--window", "1" },
             std::vector<std::string_view> { "new", "--window=W" },
             std::vector<std::string_view> { "new", "-window", "W" } })
    {
        auto const parsed = tryParse(args);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().kind == core::cli::ParseErrorKind::UnknownOption);
        CHECK(parsed.error().message.contains(args[1]));
    }
}

TEST_CASE("ControlVerbs: new still runs a command that looks like an option after --",
          "[contour][cli][control]")
{
    auto const commandOf = [](std::vector<std::string_view> const& args) {
        auto const params = verbNamed("new").buildParams(parseFlags(args));
        REQUIRE(params.has_value());
        auto const request = vtcontrol::decodeJson<vtcontrol::CreateTabRequest>(*params);
        REQUIRE(request.has_value());
        return request->command;
    };
    CHECK(commandOf({ "new", "--", "--window", "1" }) == std::vector<std::string> { "--window", "1" });
    CHECK(commandOf({ "new", "ls", "-la" }) == std::vector<std::string> { "ls", "-la" });
}

TEST_CASE("contradictory or malformed flags are bad usage", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    auto const status = [&](std::vector<std::string_view> const& args) {
        auto const flags = parseFlags(args);
        return contour::cli::runControlVerb(verbNamed(args.front()), flags, channel, run.io());
    };

    CHECK(status({ "split", "--right", "--below" }) == 2);
    CHECK(status({ "split", "--ratio", "0" }) == 2);
    CHECK(status({ "split", "--ratio", "x" }) == 2);
    CHECK(status({ "split", "--ratio", "100" }) == 2);
    CHECK(status({ "new", "--workspace", "w", "--new-workspace" }) == 2);
    CHECK(status({ "close", "--pane", "p", "--tab", "t" }) == 2);
    CHECK(status({ "rename", "only-one" }) == 2);
    CHECK(channel.calls.empty());
    CHECK(run.err.str().contains("--ratio"));
}

TEST_CASE("rename gives an object its name", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    auto const status = [&](std::vector<std::string_view> const& args) {
        return contour::cli::runControlVerb(verbNamed("rename"), parseFlags(args), channel, run.io());
    };

    SECTION("an object and a name")
    {
        CHECK(status({ "rename", "pane:logs", "tail" }) == 0);
        REQUIRE(channel.calls.size() == 1);
        CHECK(channel.calls.front().method == "object.rename");
        CHECK(channel.calls.front().params
              == vtcontrol::encodeJson(
                  vtcontrol::ObjectRenameRequest { .object = "pane:logs", .name = "tail" }));
    }
    SECTION("an object without a name is bad usage")
    {
        CHECK(status({ "rename", "x" }) == 2);
        CHECK(channel.calls.empty());
        CHECK(run.err.str() == "Error: rename takes an OBJECT and a NAME (an empty one clears it)\n");
    }
}

TEST_CASE("numeric flags past what their request holds are bad usage", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    auto const status = [&](std::string_view path, std::vector<std::string_view> const& args) {
        return contour::cli::runControlVerb(verbNamed(path), parseFlags(args), channel, run.io());
    };

    // A float past what milliseconds hold would make the conversion undefined.
    for (auto const* timeout: { "1e300", "inf", "nan", "-1", "10000001" })
    {
        INFO(timeout);
        CHECK(status("wait", { "wait", "--timeout", timeout }) == 2);
    }
    // Past int32_t the line count would wrap; 4294967295 would read as --all.
    CHECK(status("pane.capture", { "pane", "capture", "--scrollback", "2147483648" }) == 2);
    CHECK(status("pane.capture", { "pane", "capture", "--scrollback", "4294967295" }) == 2);
    CHECK(channel.calls.empty());
    CHECK(run.err.str().contains("--timeout takes a number of seconds up to 10000000, 0 for none"));
    CHECK(run.err.str().contains("--scrollback takes at most 2147483647 lines"));

    CHECK(status("wait", { "wait", "--timeout", "10000000" }) == 0);
    CHECK(status("pane.capture", { "pane", "capture", "--scrollback", "2147483647" }) == 0);
    REQUIRE(channel.calls.size() == 2);
    CHECK(channel.calls.back().params.contains("2147483647"));
}

TEST_CASE("a wait whose reply does not decode fails rather than succeeds", "[contour][cli][control]")
{
    auto run = Run {};
    auto garbled = ScriptedChannel { R"({"block":"not a block"})"s };
    CHECK(contour::cli::runControlVerb(verbNamed("wait"), parseFlags({ "wait" }), garbled, run.io()) == 1);
    CHECK(run.err.str() == "Error: the daemon's reply could not be read: {\"block\":\"not a block\"}\n");
}

TEST_CASE("every ControlErrorCode and ControlFailure has an exit status", "[contour][cli][control]")
{
    using vtcontrol::ControlErrorCode;
    struct CodeRow
    {
        ControlErrorCode code;
        ExitStatus status;
    };
    constexpr auto CodeRows = std::array {
        CodeRow { .code = ControlErrorCode::BadRequest, .status = ExitStatus::BadUsage },
        CodeRow { .code = ControlErrorCode::MethodNotFound, .status = ExitStatus::Failed },
        CodeRow { .code = ControlErrorCode::NotFound, .status = ExitStatus::TargetNotFound },
        CodeRow { .code = ControlErrorCode::Ambiguous, .status = ExitStatus::TargetNotFound },
        CodeRow { .code = ControlErrorCode::Unsupported, .status = ExitStatus::Failed },
        CodeRow { .code = ControlErrorCode::Forbidden, .status = ExitStatus::Failed },
        CodeRow { .code = ControlErrorCode::Failed, .status = ExitStatus::Failed },
        CodeRow { .code = ControlErrorCode::LimitReached, .status = ExitStatus::Failed },
        CodeRow { .code = ControlErrorCode::NotPending, .status = ExitStatus::Failed },
    };
    // Every code the API names has a row: a code added without one fails here, not at a script's exit.
    CHECK(CodeRows.size() == vtcontrol::EnumTable<ControlErrorCode>::Rows.size());
    for (auto const& row: CodeRows)
    {
        INFO(vtcontrol::nameOf(row.code));
        CHECK(contour::cli::exitStatusFor(row.code) == row.status);
    }

    struct FailureRow
    {
        ControlFailure failure;
        ExitStatus status;
    };
    constexpr auto FailureRows = std::array {
        FailureRow { .failure = ControlFailure::Unreachable, .status = ExitStatus::Unreachable },
        FailureRow { .failure = ControlFailure::Refused, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Unsupported, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Untrusted, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Declined, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Disconnected, .status = ExitStatus::Unreachable },
        FailureRow { .failure = ControlFailure::TimedOut, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Remote, .status = ExitStatus::Failed },
        FailureRow { .failure = ControlFailure::Misconfigured, .status = ExitStatus::BadUsage },
    };
    // In value order, so the last row is the last enumerator and none is skipped.
    for (auto const [index, row]: core::views::enumerate(FailureRows))
    {
        CHECK(std::cmp_equal(std::to_underlying(row.failure), index));
        CHECK(contour::cli::exitStatusFor(row.failure) == row.status);
    }

    CHECK(contour::cli::exitStatusFor(remoteError(ControlErrorCode::NotFound, "gone"))
          == ExitStatus::TargetNotFound);
    CHECK(contour::cli::exitStatusFor(remoteError(ControlErrorCode::LimitReached, "too many subscriptions"))
          == ExitStatus::Failed);
    CHECK(contour::cli::exitStatusFor(ControlClientError {
              .failure = ControlFailure::TimedOut, .message = {}, .remote = std::nullopt })
          == ExitStatus::Failed);
}

TEST_CASE("exitStatusForBlock", "[contour][cli][control]")
{
    using vtcontrol::BlockInfo;
    using vtcontrol::BlockState;
    auto const finished = [](std::optional<int32_t> code, BlockState state = BlockState::Finished) {
        return BlockInfo { .state = state, .exitCode = code };
    };
    CHECK(contour::cli::exitStatusForBlock(finished(0)) == 0);
    CHECK(contour::cli::exitStatusForBlock(finished(3)) == 3);
    CHECK(contour::cli::exitStatusForBlock(finished(300)) == 255);
    CHECK(contour::cli::exitStatusForBlock(finished(-1)) == 1);
    CHECK(contour::cli::exitStatusForBlock(finished(std::nullopt)) == 1);
    CHECK(contour::cli::exitStatusForBlock(finished(0, BlockState::Superseded)) == 1);
    CHECK_FALSE(contour::cli::exitStatusNote(finished(3)).has_value());
    CHECK(contour::cli::exitStatusNote(finished(std::nullopt)).has_value());
}

TEST_CASE("ls prints a readable tree", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel {
        R"({"workspaces":[{"id":"workspace:018f3c4e-9a1b-7c2d-8e3f-0123456789ab","name":"",)"
        R"("position":1,"tabs":[{"id":"tab:018f3c4e-9a1b-7c2d-8e3f-0123456789ac",)"
        R"("name":"build","title":"zsh","position":1,"isActive":true,"panes":[)"
        R"({"id":"pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ad","name":"","title":"zsh",)"
        R"("cwd":"/home/me","isActive":true,"size":{"columns":80,"lines":24},)"
        R"("programStatus":[],"futureKey":1}]}]}]})"s
    };
    auto const flags = parseFlags({ "ls" });

    CHECK(contour::cli::runControlVerb(verbNamed("ls"), flags, channel, run.io()) == 0);

    CHECK(run.out.str()
          == "workspace 1  456789ab\n"
             "  * tab 1  456789ac  build\n"
             "    * pane  456789ad  zsh  80x24  /home/me\n");
    REQUIRE(channel.calls.size() == 1);
    CHECK(channel.calls.front().method == "workspace.list");
    CHECK(channel.calls.front().context == "pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ad");
}

TEST_CASE("--json prints the reply as received", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { R"({"tab":"tab:1","pane":"pane:2"})"s };
    auto const flags = parseFlags({ "split", "--json" });

    CHECK(contour::cli::runControlVerb(verbNamed("split"), flags, channel, run.io()) == 0);
    CHECK(run.out.str() == "{\"tab\":\"tab:1\",\"pane\":\"pane:2\"}\n");

    auto human = Run {};
    CHECK(contour::cli::runControlVerb(verbNamed("split"), parseFlags({ "split" }), channel, human.io())
          == 0);
    CHECK(human.out.str() == "pane:2\n");
}

TEST_CASE("close picks pane.close or tab.close", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    CHECK(contour::cli::runControlVerb(
              verbNamed("close"), parseFlags({ "close", "--tab", "2" }), channel, run.io())
          == 0);
    CHECK(contour::cli::runControlVerb(verbNamed("close"), parseFlags({ "close" }), channel, run.io()) == 0);
    REQUIRE(channel.calls.size() == 2);
    CHECK(channel.calls[0].method == "tab.close");
    CHECK(channel.calls[0].params == R"({"tab":"2"})");
    CHECK(channel.calls[1].method == "pane.close");
}

TEST_CASE("send joins its words, reads stdin and exits with the block's status", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel {
        R"({"block":{"id":"block:x/1","pane":"pane:x","state":"finished","exitCode":3}})"s
    };

    CHECK(
        contour::cli::runControlVerb(
            verbNamed("send"), parseFlags({ "send", "--enter", "--wait", "make", "test" }), channel, run.io())
        == 3);
    REQUIRE(channel.calls.size() == 1);
    CHECK(channel.calls.front().params
          == vtcontrol::encodeJson(vtcontrol::SendRequest { .text = "make test\r",
                                                            .wait = vtcontrol::SendWait::CommandFinished }));

    run.in.str("from stdin");
    auto plain = ScriptedChannel { "{}"s };
    CHECK(contour::cli::runControlVerb(verbNamed("send"), parseFlags({ "send", "-" }), plain, run.io()) == 0);
    REQUIRE(plain.calls.size() == 1);
    CHECK(plain.calls.back().params
          == vtcontrol::encodeJson(vtcontrol::SendRequest { .text = "from stdin" }));
}

TEST_CASE("api call sends params verbatim and no context", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { R"({"ok":true})"s };
    auto const flags = parseFlags({ "api", "call", "pane.send", R"({"pane":"x","text":"y"})" });

    CHECK(contour::cli::runControlVerb(verbNamed("api.call"), flags, channel, run.io()) == 0);

    REQUIRE(channel.calls.size() == 1);
    CHECK(channel.calls.front().method == "pane.send");
    CHECK(channel.calls.front().params == R"({"pane":"x","text":"y"})");
    CHECK(channel.calls.front().context.empty());
    CHECK(run.out.str() == "{\"ok\":true}\n");
}

TEST_CASE("api call reads its params from a file or stdin", "[contour][cli][control]")
{
    auto run = Run {};
    run.fs = core::platform::testing::InMemoryFileSystem { { .path = "/p.json", .content = R"({"a":1})" } };
    auto channel = ScriptedChannel { "{}"s };

    CHECK(contour::cli::runControlVerb(
              verbNamed("api.call"), parseFlags({ "api", "call", "m.x", "@/p.json" }), channel, run.io())
          == 0);
    run.in.str(R"({"b":2})");
    CHECK(contour::cli::runControlVerb(
              verbNamed("api.call"), parseFlags({ "api", "call", "m.x", "-" }), channel, run.io())
          == 0);
    CHECK(
        contour::cli::runControlVerb(
            verbNamed("api.call"), parseFlags({ "api", "call", "m.x", "@/missing.json" }), channel, run.io())
        == 2);

    REQUIRE(channel.calls.size() == 2);
    CHECK(channel.calls[0].params == R"({"a":1})");
    CHECK(channel.calls[1].params == R"({"b":2})");
}

TEST_CASE("a stale target exits 3 and names it", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { std::unexpected(
        remoteError(vtcontrol::ControlErrorCode::NotFound, "pane 'pane:dead' not found")) };

    auto const status = contour::cli::runControlVerb(
        verbNamed("send"), parseFlags({ "send", "--pane", "pane:dead", "hi" }), channel, run.io());

    CHECK(status == 3);
    CHECK(run.err.str() == "Error: pane 'pane:dead' not found\n");
    CHECK(run.out.str().empty());
}

TEST_CASE("an ambiguous target lists its candidates", "[contour][cli][control]")
{
    auto run = Run {};
    auto error = remoteError(vtcontrol::ControlErrorCode::Ambiguous, "'logs' matches 2 panes");
    error.remote->candidates = { "pane:a", "pane:b" };
    auto channel = ScriptedChannel { std::unexpected(std::move(error)) };

    CHECK(
        contour::cli::runControlVerb(
            verbNamed("pane.capture"), parseFlags({ "pane", "capture", "--pane", "logs" }), channel, run.io())
        == 3);
    CHECK(run.err.str() == "Error: 'logs' matches 2 panes\n  pane:a\n  pane:b\n");
}

TEST_CASE("an unreachable daemon exits 4 naming the socket", "[contour][cli][control]")
{
    auto const temp = core::testing::ScopedTempDir { "contour-control-verbs" };
    auto const socket = (temp.path() / "nothing-listens-here").string();
    auto run = Run {};

    auto const status =
        contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", socket }), run.io());

    CHECK(status == 4);
    INFO(run.err.str());
    CHECK(run.err.str().contains(socket));
}

TEST_CASE("a TCP daemon that nobody listens at is unreachable, pinned or not", "[contour][cli][control]")
{
    auto run = Run {};

    // The trust is settled by the connection, so an unpinned daemon is dialled like any other.
    auto const status = contour::cli::runControlVerb(
        verbNamed("ls"), parseFlags({ "ls", "--daemon", "127.0.0.1:9" }), run.io());

    CHECK(status == 4);
}

TEST_CASE("openControlChannel dials an unpinned HOST:PORT, which the connection then vets",
          "[contour][cli][control]")
{
    auto run = Run {};

    auto const channel =
        contour::cli::openControlChannel(parseFlags({ "ls", "--daemon", "127.0.0.1:1234" }), "ls", run.io());

    // The transport is built lazily, and nothing listens on that port.
    REQUIRE(channel.has_value());
    auto const reply = (*channel)->call("pane.list", "{}", "", std::nullopt);
    REQUIRE_FALSE(reply.has_value());
    CHECK(reply.error().failure == ControlFailure::Unreachable);
}

TEST_CASE("openControlChannel takes --daemon-fingerprint as the daemon's verification",
          "[contour][cli][control]")
{
    auto run = Run {};

    auto const channel =
        contour::cli::openControlChannel(parseFlags({ "ls",
                                                      "--daemon",
                                                      "127.0.0.1:1",
                                                      "--daemon-fingerprint",
                                                      "SHA256:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU" }),
                                         "ls",
                                         run.io());

    // Verified by what it is told, the transport is dialled -- and nothing listens on port 1.
    REQUIRE(channel.has_value());
    auto const reply = (*channel)->call("pane.list", "{}", "", std::nullopt);
    REQUIRE_FALSE(reply.has_value());
    CHECK(reply.error().failure != ControlFailure::Untrusted);
}

TEST_CASE("openControlChannel reports an unreadable --tls-ca", "[contour][cli][control]")
{
    auto run = Run {};

    auto const channel = contour::cli::openControlChannel(
        parseFlags({ "ls", "--daemon", "127.0.0.1:9", "--tls-ca", "/no/such.pem" }), "ls", run.io());

    REQUIRE_FALSE(channel.has_value());
    CHECK(channel.error() == ExitStatus::BadUsage);
    CHECK(run.err.str().contains("--tls-ca"));
}

TEST_CASE("an unreadable --tls-ca is bad usage", "[contour][cli][control]")
{
    auto run = Run {};
    CHECK(contour::cli::runControlVerb(
              verbNamed("ls"),
              parseFlags({ "ls", "--daemon", "127.0.0.1:9", "--tls-ca", "/no/such.pem" }),
              run.io())
          == 2);
    CHECK(run.err.str().contains("--tls-ca"));
}

TEST_CASE("a saved host named by --daemon is reached through its own transport",
          "[contour][cli][control][hosts]")
{
    using contour::config::HostEntry;
    using contour::config::HostScheme;
    using contour::config::HostUrl;

    /// Records what it was asked to start, and starts nothing.
    class RecordingSpawner final: public vthost::IStdioSpawner
    {
      public:
        std::vector<std::vector<std::string>> spawned;

        [[nodiscard]] std::expected<vthost::SpawnedStdioChild, vthost::StdioSpawnError> spawn(
            core::net::EventLoop& /*loop*/,
            std::span<std::string const> argv,
            vthost::SpawnEnvironment const& /*environment*/) override
        {
            spawned.emplace_back(argv.begin(), argv.end());
            return std::unexpected { vthost::StdioSpawnError { .kind = vthost::SpawnFailure::SystemError,
                                                               .message = "not in this test" } };
        }
    };

    // The saved hosts the configuration would hold.
    auto const lookup = [](std::string_view name) -> std::expected<HostEntry, std::string> {
        if (name == "studio")
            return HostEntry {
                .url = HostUrl { .scheme = HostScheme::Tls, .user = {}, .host = "studio", .port = 7297 },
                .tokenFile = "/home/me/studio.token",
                .tlsCa = {},
                .remoteCommand = {},
                .profile = {}
            };
        if (name == "homepc")
            return HostEntry {
                .url = HostUrl { .scheme = HostScheme::Ssh, .user = "me", .host = "homepc", .port = 0 },
                .tokenFile = {},
                .tlsCa = {},
                .remoteCommand = {},
                .profile = {}
            };
        return std::unexpected { std::format("no host named '{}' (saved hosts: homepc, studio)", name) };
    };
    auto run = Run {};
    run.fs.addFile("/home/me/studio.token", "secret\n");
    auto const spawner = std::make_shared<RecordingSpawner>();
    auto io = run.io();
    auto random = vthost::testing::CountingRandom {};
    auto known = vthost::KnownDaemons { run.fs, "/pins/known_daemons", random };
    io.resolveSavedHost =
        contour::cli::makeSavedHostResolver(lookup,
                                            run.fs,
                                            spawner,
                                            contour::cli::SshPrompting {},
                                            contour::cli::TlsTrust { .knownDaemons = &known });

    SECTION("a tls host is the host's transport, dialled whether or not it has a tls_ca")
    {
        // Nothing answers at studio: the connection is what vets the daemon, so it is reached for.
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", "studio" }), io)
              == 4);
        CHECK(run.err.str().contains("studio"));
        CHECK_FALSE(run.err.str().contains("tls_ca"));
    }

    SECTION("an ssh host starts ssh to it")
    {
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", "homepc" }), io)
              == 4);
        REQUIRE(spawner->spawned.size() == 1);
        CHECK(std::ranges::contains(spawner->spawned.front(), "me@homepc"s));
    }

    SECTION("a name no host has says so, rather than naming a socket")
    {
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", "nope" }), io)
              == 4);
        CHECK(run.err.str() == "Error: --daemon nope: no host named 'nope' (saved hosts: homepc, studio)\n");
        CHECK(spawner->spawned.empty());
    }

    SECTION("a socket path is still a socket path")
    {
        auto const temp = core::testing::ScopedTempDir { "contour-control-verbs" };
        auto const socket = (temp.path() / "nothing-listens-here").string();
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", socket }), io)
              == 4);
        CHECK(run.err.str().contains(socket));
        CHECK(spawner->spawned.empty());
    }
}

TEST_CASE("a local verb never resolves an endpoint", "[contour][cli][control]")
{
    auto const dummy = contour::cli::ControlVerb {
        .path = "dummy",
        .method = "",
        .usage = "dummy",
        .summary = "A verb that never reaches a daemon.",
        .options = [] { return core::cli::OptionList {}; },
        .verbatim = std::nullopt,
        .buildParams = [](core::cli::FlagStore const& flags) -> std::expected<std::string, std::string> {
            if (!flags.verbatim.empty())
                return std::unexpected("dummy takes no words"s);
            return std::string { "{}" };
        },
        .printHuman = [](std::string_view reply, std::ostream& out) { out << "local:" << reply << '\n'; },
    };
    auto run = Run {};
    auto flags = core::cli::FlagStore {};

    CHECK(contour::cli::runControlVerb(dummy, flags, run.io()) == 0);
    CHECK(run.out.str() == "local:\n");
    CHECK(run.err.str().empty());

    flags.verbatim = { "word" };
    CHECK(contour::cli::runControlVerb(dummy, flags, run.io()) == 2);
    CHECK(run.err.str() == "Error: dummy takes no words\n");
}

TEST_CASE("api wit prints the checked-in WIT package without a daemon", "[contour][cli][control]")
{
    // A local verb: no daemon runs here, and none is looked for.
    auto run = Run {};

    CHECK(contour::cli::runControlVerb(verbNamed("api.wit"), parseFlags({ "api", "wit" }), run.io()) == 0);
    CHECK(run.err.str().empty());
    // Byte for byte what vtcontrol's golden test holds wit/control/world.wit to, so that
    // `contour api wit > wit/control/world.wit` regenerates the file the README says it does.
    CHECK(run.out.str() == vtcontrol::renderControlWit());
    auto file = std::ifstream(CONTOUR_CONTROL_WIT, std::ios::binary);
    REQUIRE(file.good());
    CHECK(run.out.str() == std::string { std::istreambuf_iterator<char>(file), {} });

    // --json is not an option of a local verb.
    auto const app = contour::cli::ContourApp { core::defaultEnvironment() };
    CHECK_FALSE(core::cli::parse(app.parameterDefinition(),
                                 core::cli::StringViewList { "contour", "api", "wit", "--json" })
                    .has_value());
}

TEST_CASE("every ControlVerb with a method names a catalog row", "[contour][cli][control]")
{
    auto const inCatalog = [](std::string_view name) {
        return std::apply([&](auto const&... method) { return ((method.name == name) || ...); },
                          vtcontrol::Methods);
    };
    for (auto const& verb: contour::cli::controlVerbs())
    {
        INFO(verb.path);
        if (verb.methodSource == contour::cli::MethodSource::Fixed && !verb.method.empty())
            CHECK(inCatalog(verb.method));
        if (!verb.alternateMethod.empty())
            CHECK(inCatalog(verb.alternateMethod));
        CHECK(verb.options != nullptr);
        CHECK(!verb.usage.empty());
    }
}

TEST_CASE("the workspace and tab verbs build their requests", "[contour][cli][control]")
{
    struct Row
    {
        std::string_view path;
        std::vector<std::string_view> args;
        std::optional<std::string> params; ///< The request JSON; none when the line is refused.
    };
    auto const rows = std::vector<Row> {
        { "workspace.new",
          { "workspace", "new", "--cwd", "/tmp", "--name", "ops" },
          vtcontrol::encodeJson(vtcontrol::CreateWorkspaceRequest { .cwd = "/tmp", .name = "ops" }) },
        { "workspace.new",
          { "workspace", "new" },
          vtcontrol::encodeJson(vtcontrol::CreateWorkspaceRequest {}) },
        { "rename",
          { "rename", "workspace:build", "release" },
          vtcontrol::encodeJson(
              vtcontrol::ObjectRenameRequest { .object = "workspace:build", .name = "release" }) },
        { "rename",
          { "rename", "tab:2", "" },
          vtcontrol::encodeJson(vtcontrol::ObjectRenameRequest { .object = "tab:2", .name = "" }) },
        { "rename", { "rename", "workspace:build" }, std::nullopt },
        { "workspace.move",
          { "workspace", "move", "--to", "2", "build" },
          vtcontrol::encodeJson(vtcontrol::MoveWorkspaceRequest { .workspace = "build", .toPosition = 2 }) },
        { "workspace.move", { "workspace", "move", "build" }, std::nullopt },
        { "workspace.close",
          { "workspace", "close", "build" },
          vtcontrol::encodeJson(vtcontrol::CloseWorkspaceRequest { .workspace = "build" }) },
        { "workspace.close", { "workspace", "close" }, std::nullopt },
        { "workspace.move", { "workspace", "move", "--to", "1" }, std::nullopt },
        { "tab.move",
          { "tab", "move", "--workspace", "w2", "--to", "1", "logs" },
          vtcontrol::encodeJson(
              vtcontrol::MoveTabRequest { .tab = "logs", .toWorkspace = "w2", .toPosition = 1 }) },
        { "tab.move", { "tab", "move", "logs", "--workspace", "w2" }, std::nullopt },
        { "tab.move", { "tab", "move", "--to", "1" }, std::nullopt },
        { "pane.move",
          { "pane", "move", "--tab", "build", "logs" },
          vtcontrol::encodeJson(vtcontrol::MovePaneRequest {
              .pane = "logs", .to = vtcontrol::PaneDestination::Tab, .toTab = "build" }) },
        { "pane.move",
          { "pane", "move", "--workspace", "w2", "--to", "3", "logs" },
          vtcontrol::encodeJson(vtcontrol::MovePaneRequest { .pane = "logs",
                                                             .to = vtcontrol::PaneDestination::Workspace,
                                                             .toWorkspace = "w2",
                                                             .toPosition = 3 }) },
        { "pane.move",
          { "pane", "move", "--new-workspace", "logs" },
          vtcontrol::encodeJson(vtcontrol::MovePaneRequest {
              .pane = "logs", .to = vtcontrol::PaneDestination::NewWorkspace }) },
        { "pane.move", { "pane", "move", "logs" }, std::nullopt },
        { "pane.move", { "pane", "move", "--tab", "a", "--new-workspace", "logs" }, std::nullopt },
        { "pane.move", { "pane", "move", "--tab", "a", "--to", "2", "logs" }, std::nullopt },
        // Positions count from 1, as the API's do: 0 is no position, not the end.
        { "pane.move", { "pane", "move", "--workspace", "w2", "--to", "0", "logs" }, std::nullopt },
        { "pane.move", { "pane", "move", "--workspace", "w2", "--to", "two", "logs" }, std::nullopt },
        { "pane.move", { "pane", "move", "--workspace", "w2", "--to", "3x", "logs" }, std::nullopt },
        { "pane.move", { "pane", "move", "--tab", "a" }, std::nullopt },
    };
    for (auto const& row: rows)
    {
        INFO(row.path << " " << row.args.size());
        auto const built = verbNamed(row.path).buildParams(parseFlags(row.args));
        CHECK(built.has_value() == row.params.has_value());
        if (built && row.params)
            CHECK(*built == *row.params);
    }
}

TEST_CASE("wait and block read build their requests", "[contour][cli][control]")
{
    CHECK(*verbNamed("wait").buildParams(parseFlags({ "wait", "--pane", "build", "block:x/1" }))
          == vtcontrol::encodeJson(vtcontrol::WaitRequest { .block = "block:x/1", .pane = "build" }));
    CHECK(*verbNamed("block.read").buildParams(parseFlags({ "block", "read", "--output", "--pane", "p" }))
          == vtcontrol::encodeJson(
              vtcontrol::BlockReadRequest { .pane = "p", .part = vtcontrol::BlockPart::Output }));
    CHECK(*verbNamed("block.read").buildParams(parseFlags({ "block", "read", "--prompt", "b" }))
          == vtcontrol::encodeJson(
              vtcontrol::BlockReadRequest { .block = "b", .part = vtcontrol::BlockPart::Prompt }));
    CHECK(*verbNamed("block.list").buildParams(parseFlags({ "block", "list", "--limit", "5" }))
          == vtcontrol::encodeJson(vtcontrol::BlockListRequest { .limit = 5 }));
    CHECK_FALSE(verbNamed("block.read").buildParams(parseFlags({ "block", "read", "--prompt", "--output" })));
    CHECK_FALSE(verbNamed("wait").buildParams(parseFlags({ "wait", "a", "b" })));
    CHECK(
        *verbNamed("events").buildParams(parseFlags({ "events", "--kind", "block.finished,pane.bell" }))
        == vtcontrol::encodeJson(vtcontrol::SubscribeRequest { .kinds = { "block.finished", "pane.bell" } }));
}

TEST_CASE("wait exits with the block's status", "[contour][cli][control]")
{
    auto run = Run {};
    auto finished = ScriptedChannel {
        R"({"block":{"id":"block:x/1","pane":"pane:x","state":"finished","exitCode":7}})"s
    };
    CHECK(contour::cli::runControlVerb(verbNamed("wait"), parseFlags({ "wait" }), finished, run.io()) == 7);

    auto none = ScriptedChannel { "{}"s };
    CHECK(contour::cli::runControlVerb(verbNamed("wait"), parseFlags({ "wait" }), none, run.io()) == 0);

    auto superseded =
        ScriptedChannel { R"({"block":{"id":"block:x/1","pane":"pane:x","state":"superseded"}})"s };
    CHECK(contour::cli::runControlVerb(verbNamed("wait"), parseFlags({ "wait" }), superseded, run.io()) == 1);
    CHECK(run.err.str().contains("superseded"));
}

TEST_CASE("a timed out wait says so", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { std::unexpected(ControlClientError {
        .failure = ControlFailure::TimedOut, .message = "deadline", .remote = std::nullopt }) };

    CHECK(contour::cli::runControlVerb(
              verbNamed("wait"), parseFlags({ "wait", "--timeout", "2" }), channel, run.io())
          == 1);
    CHECK(run.err.str() == "Error: timed out\n");
}

TEST_CASE("block list prints one line per block", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel {
        R"({"pane":"pane:x","blocks":[)"
        R"({"id":"block:x/2","pane":"pane:x","state":"finished","command":"make","exitCode":2,"durationMs":1200},)"
        R"({"id":"block:x/1","pane":"pane:x","state":"running"}]})"s
    };

    CHECK(contour::cli::runControlVerb(
              verbNamed("block.list"), parseFlags({ "block", "list" }), channel, run.io())
          == 0);
    CHECK(run.out.str()
          == "block:x/2     2     1.2s  make\n"
             "block:x/1     -        -  -\n");
}

TEST_CASE("block read prints prompt then output", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel {
        R"({"block":{"id":"block:x/1","pane":"pane:x","state":"finished"},"prompt":"$ make\n","output":"ok\n"})"s
    };
    CHECK(contour::cli::runControlVerb(
              verbNamed("block.read"), parseFlags({ "block", "read" }), channel, run.io())
          == 0);
    CHECK(run.out.str() == "$ make\nok\n");
}

TEST_CASE("events without --follow stops after the first event", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    channel.events = {
        R"({"type":"pane.bell","workspace":"","tab":"","pane":"pane:1234abcd","payload":{}})",
        R"({"type":"pane.bell","workspace":"","tab":"","pane":"pane:1234abcd","payload":{}})"
    };

    CHECK(contour::cli::runControlVerb(verbNamed("events"), parseFlags({ "events" }), channel, run.io())
          == 0);
    CHECK(channel.delivered == 1);

    auto following = ScriptedChannel { "{}"s };
    following.events = channel.events;
    CHECK(contour::cli::runControlVerb(
              verbNamed("events"), parseFlags({ "events", "--follow" }), following, run.io())
          == 0);
    CHECK(following.delivered == 2);
}

TEST_CASE("human event lines", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    channel.events = {
        R"({"type":"block.finished","workspace":"","tab":"","pane":"pane:018f3c4e-9a1b-7c2d-8e3f-01231234abcd",)"
        R"("payload":{"block":{"id":"block:x/1","pane":"pane:x","state":"finished","command":"make","exitCode":3}}})",
        R"({"type":"pane.titleChanged","workspace":"","tab":"","pane":"","payload":{"title":"vim"}})",
        R"({"type":"future.thing","workspace":"","tab":"","pane":"","payload":{}})",
    };

    CHECK(contour::cli::runControlVerb(
              verbNamed("events"), parseFlags({ "events", "--follow" }), channel, run.io())
          == 0);
    CHECK(run.out.str()
          == "12:00:00 block.finished \u20261234abcd exit 3 make\n"
             "12:00:00 pane.titleChanged - vim\n"
             "12:00:00 "
             "{\"type\":\"future.thing\",\"workspace\":\"\",\"tab\":\"\",\"pane\":\"\",\"payload\":{}}\n");
}

TEST_CASE("events --json prints each event as received; Ctrl+C is 130", "[contour][cli][control]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    channel.events = { R"({"type":"pane.bell","workspace":"","tab":"","pane":"","payload":{}})" };

    CHECK(contour::cli::runControlVerb(
              verbNamed("events"), parseFlags({ "events", "--follow", "--json" }), channel, run.io())
          == 0);
    CHECK(run.out.str() == channel.events.front() + "\n");

    run.stop.request_stop();
    CHECK(contour::cli::runControlVerb(
              verbNamed("events"), parseFlags({ "events", "--follow" }), channel, run.io())
          == 130);
}

TEST_CASE("switch builds workspace.switch from its destination flags", "[contour][cli][control][switch]")
{
    auto const build = [](std::vector<std::string_view> const& args) {
        return verbNamed("switch").buildParams(parseFlags(args));
    };
    CHECK(build({ "switch", "--to-name", "admin" })
          == vtcontrol::encodeJson(vtcontrol::SwitchWorkspaceRequest { .toName = "admin" }));
    CHECK(build({ "switch", "--workspace", "w1", "--to-host", "box", "--to-workspace", "build" })
          == vtcontrol::encodeJson(vtcontrol::SwitchWorkspaceRequest {
              .workspace = std::string { "w1" }, .toHost = "box", .toWorkspace = "build" }));
    CHECK(build({ "switch", "--to-workspace", "2" })
          == vtcontrol::encodeJson(vtcontrol::SwitchWorkspaceRequest { .toWorkspace = "2" }));
    // An ad-hoc ssh:// host is accepted, and travels as given.
    CHECK(build({ "switch", "--to-host", "ssh://me@h" })
          == vtcontrol::encodeJson(vtcontrol::SwitchWorkspaceRequest { .toHost = "ssh://me@h" }));
}

TEST_CASE("switch refuses what cannot be a destination", "[contour][cli][control][switch]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { "{}"s };
    auto const status = [&](std::vector<std::string_view> const& args) {
        run.err.str({});
        return contour::cli::runControlVerb(verbNamed("switch"), parseFlags(args), channel, run.io());
    };

    CHECK(status({ "switch", "--to-host", "tls://h:1" }) == 2);
    CHECK(run.err.str().contains("save it first"));
    CHECK(status({ "switch" }) == 2);
    CHECK(run.err.str().contains("needs a destination"));
    CHECK(status({ "switch", "--to-name", "a", "--to-host", "b" }) == 2);
    CHECK(channel.calls.empty());
}

TEST_CASE("switch sends the caller's pane and exits by the window's outcome",
          "[contour][cli][control][switch]")
{
    struct Row
    {
        std::string_view outcome;
        int status;
        bool hasError;
    };
    auto const rows = std::array {
        Row { "switched", 0, false }, Row { "focused", 0, false }, Row { "picker", 0, false },
        Row { "refused", 5, true },   Row { "failed", 1, true },
    };
    for (auto const& row: rows)
    {
        INFO(row.outcome);
        auto run = Run {};
        auto channel = ScriptedChannel { std::format(R"({{"outcome":"{}","detail":"why"}})", row.outcome) };
        CHECK(contour::cli::runControlVerb(
                  verbNamed("switch"), parseFlags({ "switch", "--to-name", "admin" }), channel, run.io())
              == row.status);
        REQUIRE(channel.calls.size() == 1);
        CHECK(channel.calls.front().method == "workspace.switch");
        CHECK(channel.calls.front().context == "pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ad");
        CHECK(run.err.str().contains("Error: why") == row.hasError);
        CHECK(run.out.str().contains(row.outcome) == !row.hasError);
    }
}

TEST_CASE("switch exits 3 when no window selects the workspace", "[contour][cli][control][switch]")
{
    auto run = Run {};
    auto channel =
        ScriptedChannel { std::unexpected(remoteError(vtcontrol::ControlErrorCode::NotFound, "nobody")) };
    CHECK(contour::cli::runControlVerb(
              verbNamed("switch"), parseFlags({ "switch", "--to-name", "admin" }), channel, run.io())
          == 3);
}

TEST_CASE("--daemon picks a local daemon by its name", "[contour][cli][control]")
{
    auto const socketOf = [](core::Environment const& env) {
        return core::pathToUtf8(vthost::muxSocketPath(vthost::daemonNameFromOption("work"), {}, env));
    };
    SECTION("name:NAME, with no daemon behind it, is unreachable, naming its socket")
    {
        auto run = Run {};
        CHECK(contour::cli::runControlVerb(
                  verbNamed("ls"), parseFlags({ "ls", "--daemon", "name:work" }), run.io())
              == 4);
        INFO(run.err.str());
        CHECK(run.err.str().contains(socketOf(run.env)));
    }
    SECTION("a bare word naming a local daemon is that daemon")
    {
        auto run = Run {};
        auto io = run.io();
        io.localDaemons = { .contains = [](std::string_view name) { return name == "work"; } };
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", "work" }), io)
              == 4);
        INFO(run.err.str());
        CHECK(run.err.str().contains(socketOf(run.env)));
    }
    SECTION("a bare word naming a local daemon and a saved host is bad usage, naming both spellings")
    {
        auto run = Run {};
        auto io = run.io();
        auto const everything = [](std::string_view) {
            return true;
        };
        io.localDaemons = { .contains = everything };
        io.savedHosts = { .contains = everything };
        CHECK(contour::cli::runControlVerb(verbNamed("ls"), parseFlags({ "ls", "--daemon", "work" }), io)
              == 2);
        INFO(run.err.str());
        CHECK(run.err.str().contains("--daemon name:work"));
        CHECK(run.err.str().contains("--daemon host:work"));
    }
}

TEST_CASE("--daemon picks the daemon and --name names what a creating verb makes", "[contour][cli][control]")
{
    struct Row
    {
        std::string_view path;
        std::vector<std::string_view> args;
        std::string params; ///< The request the verb sends.
    };
    auto const rows = std::array {
        Row { .path = "workspace.new",
              .args = { "workspace", "new", "--daemon", "name:work", "--name", "ops" },
              .params = vtcontrol::encodeJson(vtcontrol::CreateWorkspaceRequest { .name = "ops" }) },
        Row { .path = "new",
              .args = { "new", "--daemon", "name:work", "--name", "logs" },
              .params = vtcontrol::encodeJson(vtcontrol::CreateTabRequest { .name = "logs" }) },
        Row { .path = "split",
              .args = { "split", "--daemon", "name:work", "--name", "tail" },
              .params = vtcontrol::encodeJson(vtcontrol::SplitRequest { .name = "tail" }) },
    };
    for (auto const& row: rows)
    {
        INFO(row.path);
        auto const flags = parseFlags(row.args);
        auto const params = verbNamed(row.path).buildParams(flags);
        REQUIRE(params.has_value());
        CHECK(*params == row.params);

        // The connection goes to the daemon named `work`, which does not run: its socket is named.
        auto run = Run {};
        CHECK(contour::cli::runControlVerb(verbNamed(row.path), flags, run.io()) == 4);
        INFO(run.err.str());
        CHECK(run.err.str().contains(
            core::pathToUtf8(vthost::muxSocketPath(vthost::daemonNameFromOption("work"), {}, run.env))));
    }
}

TEST_CASE("a reply is decoded without a byte past its end", "[contour][cli][control]")
{
    struct Row
    {
        std::string_view reply;
        std::string_view printed;
    };
    for (auto const& row: { Row { .reply = R"({"tab":"tab:1","pane":"pane:2"})", .printed = "pane:2\n" },
                            Row { .reply = R"({"tab":"tab:1","pane":"pane:2")",
                                  .printed = "{\"tab\":\"tab:1\",\"pane\":\"pane:2\"\n" } })
    {
        CAPTURE(row.reply);
        auto out = std::ostringstream {};
        verbNamed("split").printHuman(contour::testing::ExactBuffer { row.reply }.view(), out);
        CHECK(out.str() == row.printed);
    }
}

TEST_CASE("the extension verbs are rows of the extension group", "[contour][cli][control][consent]")
{
    for (auto const path:
         { "extension.list"sv, "extension.grant"sv, "extension.revoke"sv, "extension.status"sv })
    {
        INFO(path);
        CHECK(verbNamed(path).method == path);
    }
    auto const groups = contour::cli::controlVerbGroups();
    CHECK(std::ranges::find(groups, "extension"sv, &contour::cli::ControlVerbGroup::name) != groups.end());
    CHECK(*verbNamed("extension.grant").buildParams(parseFlags({ "extension", "grant", "example" }))
          == R"({"name":"example"})");
    CHECK(*verbNamed("extension.revoke").buildParams(parseFlags({ "extension", "revoke", "example" }))
          == R"({"name":"example"})");
    CHECK_FALSE(verbNamed("extension.grant").buildParams(parseFlags({ "extension", "grant" })));
    CHECK(*verbNamed("extension.status").buildParams(parseFlags({ "extension", "status", "example" }))
          == R"({"name":"example"})");
}

TEST_CASE("extension status exits and notes by state", "[contour][cli][control][summary]")
{
    // Only a running extension exits 0; every other state exits 1 with a note naming it.
    struct Row
    {
        std::string_view state;
        int exit;
        std::string_view note;
    };
    auto const rows = std::array {
        Row { .state = "running", .exit = 0, .note = "" },
        Row { .state = "stopped", .exit = 1, .note = "example is not running\n" },
        Row { .state = "pending", .exit = 1, .note = "example waits for its grant in a Contour window\n" },
        Row { .state = "denied", .exit = 1, .note = "example was denied its grant\n" },
        Row { .state = "disabled",
              .exit = 1,
              .note = "example faulted too often, and is disabled; its last fault: extension trapped\n" },
        Row { .state = "failed", .exit = 1, .note = "example failed: why\n" },
        Row { .state = "sideways", .exit = 1, .note = "example is sideways\n" }, // a state it does not know
    };
    for (auto const& row: rows)
    {
        INFO(row.state);
        auto run = Run {};
        auto channel = ScriptedChannel { std::format(
            R"({{"name":"example","state":"{}","summary":"","detail":"","problem":"why","lastFault":"extension trapped"}})",
            row.state) };
        CHECK(contour::cli::runControlVerb(verbNamed("extension.status"),
                                           parseFlags({ "extension", "status", "example" }),
                                           channel,
                                           run.io())
              == row.exit);
        CHECK(run.err.str() == row.note);
    }
}

TEST_CASE("extension status keeps a disabled extension's last fault to one bounded line",
          "[contour][cli][control][summary]")
{
    struct Row
    {
        std::string lastFault;
        std::string shown;
    };
    for (auto const& row: std::array {
             Row { .lastFault = "", .shown = "unknown" },
             Row { .lastFault = "first\\nsecond", .shown = "first\u2026" },
             // 199 bytes, then a two-byte sequence the bound falls into: cut before it, never inside.
             Row { .lastFault = std::string(199, 'a') + "\u00e9tail",
                   .shown = std::string(199, 'a') + "\u2026" },
         })
    {
        INFO(row.lastFault);
        auto run = Run {};
        auto channel = ScriptedChannel { std::format(
            R"({{"name":"example","state":"disabled","summary":"","detail":"","problem":"","lastFault":"{}"}})",
            row.lastFault) };
        CHECK(contour::cli::runControlVerb(verbNamed("extension.status"),
                                           parseFlags({ "extension", "status", "example" }),
                                           channel,
                                           run.io())
              == 1);
        CHECK(run.err.str()
              == std::format("example faulted too often, and is disabled; its last fault: {}\n", row.shown));
    }
}

TEST_CASE("extension status prints what the extension published, and says when it does not run",
          "[contour][cli][control][summary]")
{
    auto const statusOf = [](std::string reply) {
        auto run = Run {};
        auto channel = ScriptedChannel { std::move(reply) };
        auto const exit = contour::cli::runControlVerb(verbNamed("extension.status"),
                                                       parseFlags({ "extension", "status", "example" }),
                                                       channel,
                                                       run.io());
        REQUIRE(channel.calls.size() == 1);
        CHECK(channel.calls[0].method == "extension.status");
        return std::tuple { exit, run.out.str(), run.err.str() };
    };

    SECTION("a running one prints its summary, then its detail")
    {
        auto const [exit, out, err] =
            statusOf(R"({"name":"example","state":"running","summary":"agents 1/4",)"
                     R"("detail":"#2390 running\n#2391 blocked","problem":""})"s);
        CHECK(exit == 0);
        CHECK(out == "agents 1/4\n#2390 running\n#2391 blocked\n");
        CHECK(err.empty());
    }

    SECTION("a stopped one is not running, and fails")
    {
        auto const [exit, out, err] =
            statusOf(R"({"name":"example","state":"stopped","summary":"","detail":"","problem":""})"s);
        CHECK(exit == 1);
        CHECK(out.empty());
        CHECK(err == "example is not running\n");
    }

    SECTION("a failed one says why, and fails")
    {
        auto const [exit, out, err] = statusOf(
            R"({"name":"example","state":"failed","summary":"","detail":"",)"
            R"j("problem":"daemon.extensions.example: its module does not load (world mismatch)"})j"s);
        CHECK(exit == 1);
        CHECK(out.empty());
        CHECK(err
              == "example failed: daemon.extensions.example: its module does not load (world "
                 "mismatch)\n");
    }
}

TEST_CASE("extension list prints each extension, a pending one's question indented",
          "[contour][cli][control][consent]")
{
    auto run = Run {};
    auto channel = ScriptedChannel {
        R"({"extensions":[{"name":"example","state":"pending","grantDigest":"9a1b","question":)"
        R"({"title":"“example” wants to run in the background","lines":[)"
        R"({"text":"Module: example@/x.wasm","weight":0},{"text":"gh-auth (short, in repos): gh auth status","weight":1}]}},)"
        R"({"name":"stats","state":"running","grantDigest":"77"}]})"s
    };
    CHECK(contour::cli::runControlVerb(
              verbNamed("extension.list"), parseFlags({ "extension", "list" }), channel, run.io())
          == 0);
    CHECK(run.out.str()
          == "example  pending\n"
             "  “example” wants to run in the background\n"
             "  Module: example@/x.wasm\n"
             "  gh-auth (short, in repos): gh auth status\n"
             "stats  running\n");
}

TEST_CASE("extension list keeps every row when a newer daemon names a state this one does not",
          "[contour][cli][control][consent]")
{
    auto run = Run {};
    auto channel = ScriptedChannel { R"({"extensions":[{"name":"a","state":"sideways","grantDigest":"1"},)"
                                     R"({"name":"b","state":"running","grantDigest":"2"}]})"s };
    CHECK(contour::cli::runControlVerb(
              verbNamed("extension.list"), parseFlags({ "extension", "list" }), channel, run.io())
          == 0);
    CHECK(run.out.str() == "a  sideways\nb  running\n");
}

TEST_CASE("extension grant says where to confirm", "[contour][cli][control][consent]")
{
    SECTION("a window is attached")
    {
        auto run = Run {};
        auto channel = ScriptedChannel { R"({"asked":true,"windows":1})"s };
        CHECK(contour::cli::runControlVerb(verbNamed("extension.grant"),
                                           parseFlags({ "extension", "grant", "example" }),
                                           channel,
                                           run.io())
              == 0);
        CHECK(run.out.str() == "confirm in a Contour window\n");
        REQUIRE(channel.calls.size() == 1);
        CHECK(channel.calls[0].method == "extension.grant");
    }
    SECTION("no window is attached")
    {
        auto run = Run {};
        auto channel = ScriptedChannel { R"({"asked":true,"windows":0})"s };
        CHECK(contour::cli::runControlVerb(verbNamed("extension.grant"),
                                           parseFlags({ "extension", "grant", "example" }),
                                           channel,
                                           run.io())
              == 0);
        CHECK(run.out.str()
              == "confirm in a Contour window\nno window is attached; open Contour to answer\n");
    }
    SECTION("nothing pending fails with the daemon's error")
    {
        auto run = Run {};
        auto channel = ScriptedChannel { std::unexpected(remoteError(
            vtcontrol::ControlErrorCode::NotPending, "daemon extension `example` waits for no answer")) };
        CHECK(contour::cli::runControlVerb(verbNamed("extension.grant"),
                                           parseFlags({ "extension", "grant", "example" }),
                                           channel,
                                           run.io())
              != 0);
        CHECK(run.err.str().contains("daemon extension `example` waits for no answer"));
        CHECK(run.out.str().empty());
    }
}
