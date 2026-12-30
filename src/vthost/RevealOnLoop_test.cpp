// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vthost/RevealOnLoop.hpp>
#include <vthost/ServedSessions.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/proto/Pdu.hpp>

using vtworkspace::SessionId;
using vtworkspace::WorkspaceId;

namespace
{
/// A ServedTabHost that journals what a reveal does, and holds the switch it was asked for until answered.
class RecordingTabHost final: public vthost::ServedTabHost
{
  public:
    [[nodiscard]] std::optional<SessionId> createServedTab(WorkspaceId /*workspace*/,
                                                           vthost::SessionSpawnRequest /*request*/) override
    {
        return std::nullopt;
    }

    void activate(SessionId session) override { calls.push_back(std::format("activate {}", session.value)); }

    void closeServed(SessionId /*session*/, vthost::SessionEnd /*cause*/) override {}

    void askToSwitch(vthost::ConnectionId const& connection,
                     WorkspaceId leaving,
                     vthost::proto::SwitchTargetWire target,
                     vthost::SwitchCompletion done) override
    {
        calls.push_back(
            std::format("switch {} from {} to {}", connection.index, leaving.value, target.workspace));
        pendingSwitch = std::move(done);
    }

    void revealTo(vthost::ConnectionId const& connection, SessionId session) override
    {
        calls.push_back(std::format("reveal {} to {}", session.value, connection.index));
    }

    void openUrlIn(vthost::ConnectionId const& /*connection*/, std::string const& /*url*/) override {}

    [[nodiscard]] std::vector<vthost::ConnectionId> showing(WorkspaceId workspace) const override
    {
        auto const found = shows.find(workspace.value);
        return found != shows.end() ? found->second : std::vector<vthost::ConnectionId> {};
    }

    [[nodiscard]] std::optional<WorkspaceId> workspaceOf(SessionId session) const override
    {
        auto const found = workspaces.find(session.value);
        return found != workspaces.end() ? std::optional { WorkspaceId { found->second } } : std::nullopt;
    }

    [[nodiscard]] std::string workspaceRef(WorkspaceId workspace) const override
    {
        return std::format("ws-{}", workspace.value);
    }

    std::vector<std::string> calls;                              ///< What was done, in order.
    vthost::SwitchCompletion pendingSwitch;                      ///< The switch asked for, unanswered.
    std::map<uint64_t, uint64_t> workspaces;                     ///< Each session's workspace.
    std::map<uint64_t, std::vector<vthost::ConnectionId>> shows; ///< Who shows each workspace.
};

/// The window that asks for the reveal.
[[nodiscard]] vthost::ConnectionId asked()
{
    return vthost::ConnectionId { .endpoint = "native", .index = 1 };
}

/// Another window of the same daemon.
[[nodiscard]] vthost::ConnectionId other()
{
    return vthost::ConnectionId { .endpoint = "native", .index = 2 };
}
} // namespace

TEST_CASE("a tab in the asking window's workspace is revealed there at once", "[vthost][reveal]")
{
    auto host = RecordingTabHost {};
    host.workspaces = { { 7, 1 } };
    vthost::revealSession(host, SessionId { 7 }, asked(), WorkspaceId { 1 });
    CHECK(host.calls == std::vector<std::string> { "activate 7", "reveal 7 to 1" });
}

TEST_CASE("a session the model no longer holds is not revealed", "[vthost][reveal]")
{
    auto host = RecordingTabHost {};
    vthost::revealSession(host, SessionId { 7 }, asked(), WorkspaceId { 1 });
    CHECK(host.calls.empty());
}

TEST_CASE("a tab in another workspace is revealed as the window's answer to the switch says",
          "[vthost][reveal]")
{
    struct Row
    {
        vthost::proto::SwitchOutcome outcome;
        std::vector<std::string> after; ///< What is done once the window answered.
    };
    auto const rows = std::vector<Row> {
        { vthost::proto::SwitchOutcome::Switched, { "activate 7", "reveal 7 to 1" } },
        { vthost::proto::SwitchOutcome::FocusedExisting, { "activate 7", "reveal 7 to 2" } },
        { vthost::proto::SwitchOutcome::PickerShown, {} },
        { vthost::proto::SwitchOutcome::Refused, {} },
        { vthost::proto::SwitchOutcome::Failed, {} },
    };
    for (auto const& row: rows)
    {
        CAPTURE(row.outcome);
        auto host = RecordingTabHost {};
        host.workspaces = { { 7, 2 } };
        host.shows = { { 2, { other() } } };
        vthost::revealSession(host, SessionId { 7 }, asked(), WorkspaceId { 1 });
        REQUIRE(host.calls == std::vector<std::string> { "switch 1 from 1 to ws-2" });
        REQUIRE(host.pendingSwitch);

        host.calls.clear();
        host.pendingSwitch(vthost::proto::SwitchReply { .request = 1, .outcome = row.outcome, .detail = {} });
        CHECK(host.calls == row.after);
    }
}

TEST_CASE("a tab moved or closed while the window switched is not revealed", "[vthost][reveal]")
{
    auto host = RecordingTabHost {};
    host.workspaces = { { 7, 2 } };
    vthost::revealSession(host, SessionId { 7 }, asked(), WorkspaceId { 1 });
    REQUIRE(host.pendingSwitch);
    host.calls.clear();

    SECTION("moved to a third workspace")
    {
        host.workspaces = { { 7, 3 } };
    }
    SECTION("closed")
    {
        host.workspaces.clear();
    }
    host.pendingSwitch(vthost::proto::SwitchReply {
        .request = 1, .outcome = vthost::proto::SwitchOutcome::Switched, .detail = {} });
    CHECK(host.calls.empty());
}

TEST_CASE("a focused-existing answer with no window showing the workspace reveals nowhere",
          "[vthost][reveal]")
{
    auto host = RecordingTabHost {};
    host.workspaces = { { 7, 2 } };
    vthost::revealSession(host, SessionId { 7 }, asked(), WorkspaceId { 1 });
    host.calls.clear();
    host.pendingSwitch(vthost::proto::SwitchReply {
        .request = 1, .outcome = vthost::proto::SwitchOutcome::FocusedExisting, .detail = {} });
    CHECK(host.calls == std::vector<std::string> { "activate 7" });
}
