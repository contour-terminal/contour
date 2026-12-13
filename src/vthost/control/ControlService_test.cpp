// SPDX-License-Identifier: Apache-2.0
#include <vtbackend/screen/Terminal.hpp>

#include <vtpty/DirectoryHandle.hpp>
#include <vtpty/MockPty.hpp>

#include <core/async/testing/ManualExecutor.hpp>
#include <core/net/EventLoop.hpp>
#include <core/net/testing/ScriptedBackend.hpp>
#include <core/platform/Clock.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <vtcontrol/Json.hpp>
#include <vtcontrol/ObjectRef.hpp>
#include <vtcontrol/testing/FakeControlApi.hpp>
#include <vtcontrol/testing/SequentialUuidSource.hpp>
#include <vthost/ExtensionHosting.hpp>
#include <vthost/OwnedPanes.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/TappingPty.hpp>
#include <vthost/WorkspaceGit.hpp>
#include <vthost/control/ControlService.hpp>
#include <vthost/testing/ControlHarness.hpp>
#include <vthost/testing/FakeDaemonWorldHosting.hpp>
#include <vthost/testing/FakeExtensionHosting.hpp>
#include <vthost/testing/ServedTesting.hpp>
#include <vthost/testing/TestHelpers.hpp>
#include <vtworkspace/Pane.hpp>
#include <vtworkspace/SessionModel.hpp>
#include <vtworkspace/Tab.hpp>

using vtcontrol::ControlError;
using vtcontrol::ControlErrorCode;
using vtcontrol::testing::FakeCallContext;
using vthost::control::ControlService;

namespace
{

using vthost::testing::ControlHarness;

/// Calls one method and returns what it answered with, which it must answer at once.
/// @tparam Reply The method's reply type.
template <typename Reply, typename Request>
[[nodiscard]] std::expected<Reply, ControlError> callSync(ControlService& service,
                                                          vtcontrol::CallContext& context,
                                                          Request const& request)
{
    auto result = std::optional<std::expected<Reply, ControlError>> {};
    service.handle(
        context, request, [&](std::expected<Reply, ControlError> reply) { result = std::move(reply); });
    REQUIRE(result.has_value());
    return std::move(*result);
}

/// One full OSC 133 cycle: a prompt, `command` typed, its output, and its exit status.
[[nodiscard]] std::string commandCycle(std::string_view command, std::string_view output, int exitCode)
{
    return std::format("\033]133;A\007$ \033]133;B\007{}\r\n\033]133;C\007{}\r\n\033]133;D;{}\007",
                       command,
                       output,
                       exitCode);
}

} // namespace

// The daemon's workspace count is what a client's switcher lists: the workspaces that hold a tab. Both read
// the listing's tabs, so a workspace the daemon counts is one `workspace.list` shows with a tab.
TEST_CASE("the populated workspace count is the number of listed workspaces that hold a tab",
          "[vthost][control]")
{
    auto h = ControlHarness {};
    h.openTab();
    REQUIRE(h.host.model().createWorkspace() != nullptr); // empty, as a fresh daemon's is

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 2);
    auto const holdingATab = static_cast<std::size_t>(std::ranges::count_if(
        list->workspaces, [](auto const& workspace) { return !workspace.tabs.empty(); }));
    CHECK(holdingATab == 1);
    CHECK(h.host.populatedWorkspaceCount() == holdingATab);
}

TEST_CASE("workspace.list mirrors the model with registry ids", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const first = h.openTab();
    auto* tab = h.host.model().workspace(h.host.workspaceId())->activeTab();
    std::ignore = h.host.splitActivePane(tab->id(), vtworkspace::SplitState::Vertical, 0.5);
    auto const second = tab->activePane()->session();

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 1);
    CHECK(list->workspaces[0].id
          == vtcontrol::toString(
              vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Workspace,
                                     .uuid = *h.host.objects().uuidOf(h.host.workspaceId()) }));
    CHECK(list->workspaces[0].position == 1);
    REQUIRE(list->workspaces[0].tabs.size() == 1);
    auto const& tabInfo = list->workspaces[0].tabs[0];
    CHECK(tabInfo.isActive);
    CHECK(tabInfo.position == 1);
    REQUIRE(tabInfo.panes.size() == 2);
    CHECK(tabInfo.panes[0].id == h.paneId(first));
    CHECK_FALSE(tabInfo.panes[0].isActive);
    CHECK(tabInfo.panes[1].id == h.paneId(second));
    CHECK(tabInfo.panes[1].isActive);
}

TEST_CASE("daemon.info reports the configured version", "[vthost][control]")
{
    auto h = ControlHarness {};
    h.wall.advance(std::chrono::seconds { 42 });
    auto const info =
        callSync<vtcontrol::DaemonInfoReply>(h.service, h.context, vtcontrol::DaemonInfoRequest {});
    REQUIRE(info.has_value());
    CHECK(info->version == "9.8.7");
    CHECK(info->protocolVersion > 0);
    CHECK_FALSE(info->platform.empty());
    CHECK(info->uptimeSeconds == 42);
}

TEST_CASE("daemon.upgrade is refused to a remote caller, and without an upgrade to start",
          "[vthost][control][upgrade]")
{
    auto h = ControlHarness {};
    SECTION("a remote caller is refused localOnly")
    {
        h.context.from = vtcontrol::CallerLocality::Remote;
        auto const upgraded =
            callSync<vtcontrol::DaemonUpgradeReply>(h.service, h.context, vtcontrol::DaemonUpgradeRequest {});
        REQUIRE_FALSE(upgraded.has_value());
        CHECK(upgraded.error().message.starts_with("localOnly: "));
    }
    SECTION("a service that starts no upgrade refuses notSupported")
    {
        auto const upgraded =
            callSync<vtcontrol::DaemonUpgradeReply>(h.service, h.context, vtcontrol::DaemonUpgradeRequest {});
        REQUIRE_FALSE(upgraded.has_value());
        CHECK(upgraded.error().message.starts_with("notSupported: "));
    }
}

TEST_CASE("daemon.info reports the connection's grants", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const names = [&](vtcontrol::ControlGrants grants) {
        h.context.granted = grants;
        auto const info =
            callSync<vtcontrol::DaemonInfoReply>(h.service, h.context, vtcontrol::DaemonInfoRequest {});
        REQUIRE(info.has_value());
        return info->grants;
    };
    using vtcontrol::Permission;
    CHECK(names(vtcontrol::ControlGrants::of({ Permission::Read, Permission::Screen }))
          == std::vector<std::string> { "read", "screen" });
    CHECK(names(vtcontrol::ControlGrants::all())
          == std::vector<std::string> { "read", "screen", "input", "write" });
}

TEST_CASE("pane.capture reads the page and scrollback", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();

    SECTION("the page")
    {
        h.terminal(session).writeToScreen("hello\r\nworld");
        auto const capture =
            callSync<vtcontrol::CaptureReply>(h.service, h.context, vtcontrol::CaptureRequest {});
        REQUIRE(capture.has_value());
        CHECK(capture->text == "hello\nworld");
        CHECK(capture->pane == h.paneId(session));
        CHECK(capture->truncated == vtcontrol::Truncation::None);
        CHECK(capture->cursor.line == 1);
        CHECK(capture->cursor.column == 5);
        CHECK(capture->size.lines == unbox<uint32_t>(h.terminal(session).pageSize().lines));
    }

    SECTION("the lines that scrolled off")
    {
        auto const pageLines = unbox<int>(h.terminal(session).pageSize().lines);
        auto text = std::string {};
        for (auto const line: std::views::iota(1, pageLines + 6))
            text += std::format("line{}\r\n", line);
        h.terminal(session).writeToScreen(text);

        auto const page =
            callSync<vtcontrol::CaptureReply>(h.service, h.context, vtcontrol::CaptureRequest {});
        REQUIRE(page.has_value());
        CHECK_FALSE(page->text.starts_with("line1\n"));

        auto const two = callSync<vtcontrol::CaptureReply>(
            h.service, h.context, vtcontrol::CaptureRequest { .pane = {}, .scrollback = 2 });
        REQUIRE(two.has_value());
        CHECK(two->text.starts_with("line5\n"));

        auto const all = callSync<vtcontrol::CaptureReply>(
            h.service, h.context, vtcontrol::CaptureRequest { .pane = {}, .scrollback = -1 });
        REQUIRE(all.has_value());
        CHECK(all->text.starts_with("line1\nline2\n"));
        CHECK(all->text.ends_with(std::format("line{}", pageLines + 5)));
    }
}

TEST_CASE("pane.capture refuses a scrollback below -1", "[vthost][control]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const capture = callSync<vtcontrol::CaptureReply>(
        h.service, h.context, vtcontrol::CaptureRequest { .pane = {}, .scrollback = -2 });
    REQUIRE_FALSE(capture.has_value());
    CHECK(capture.error().code == ControlErrorCode::BadRequest);
}

TEST_CASE("a stale caller pane is NotFound, never another pane", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const kept = h.openTab();
    auto* tab = h.host.model().workspace(h.host.workspaceId())->activeTab();
    std::ignore = h.host.splitActivePane(tab->id(), vtworkspace::SplitState::Vertical, 0.5);
    auto const gone = tab->activePane()->session();
    auto const goneId = h.paneId(gone);
    h.context.callerPane = goneId;
    h.host.handleSessionExit(gone);
    REQUIRE(h.host.terminal(kept) != nullptr);

    auto const capture =
        callSync<vtcontrol::CaptureReply>(h.service, h.context, vtcontrol::CaptureRequest {});
    REQUIRE_FALSE(capture.has_value());
    CHECK(capture.error().code == ControlErrorCode::NotFound);
    CHECK(capture.error().message.contains(goneId));

    // An id copied from another daemon is just as unknown.
    auto const foreign = callSync<vtcontrol::CaptureReply>(
        h.service,
        h.context,
        vtcontrol::CaptureRequest { .pane = "pane:018f3c4e-9a1b-7c2d-8e3f-0123456789ab", .scrollback = 0 });
    REQUIRE_FALSE(foreign.has_value());
    CHECK(foreign.error().code == ControlErrorCode::NotFound);
}

TEST_CASE("captured text is always valid JSON", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen(std::string_view { "a\xff\x1b[31mb\0c", 10 });

    auto const capture =
        callSync<vtcontrol::CaptureReply>(h.service, h.context, vtcontrol::CaptureRequest {});
    REQUIRE(capture.has_value());
    auto const json = vtcontrol::encodeJson(*capture);
    auto parsed = glz::generic {};
    CHECK_FALSE(glz::read_json(parsed, json));
    auto const decoded = vtcontrol::decodeJson<vtcontrol::CaptureReply>(json);
    REQUIRE(decoded.has_value());
    CHECK(decoded->text.contains("\xEF\xBF\xBD"));
    CHECK(decoded->text.starts_with("a"));
}

TEST_CASE("a capture larger than maxReplyBytes keeps its tail", "[vthost][control]")
{
    auto h = ControlHarness { 1024 };
    auto const session = h.openTab();
    auto text = std::string {};
    while (text.size() < 5000)
    {
        // GCC's link-time inlining reports a -Wstringop-overflow for the natural form of this (a string
        // temporary joined with `+`) that cannot happen, so it is built in pieces.
        text.append(70, 'x');
        text += "\r\n";
    }
    text += "LAST";
    h.terminal(session).writeToScreen(text);

    auto const capture = callSync<vtcontrol::CaptureReply>(
        h.service, h.context, vtcontrol::CaptureRequest { .pane = {}, .scrollback = -1 });
    REQUIRE(capture.has_value());
    CHECK(capture->text.size() <= 1024);
    CHECK(capture->truncated == vtcontrol::Truncation::Head);
    CHECK(capture->text.ends_with("LAST"));
}

TEST_CASE("block.list and block.read report a finished command", "[vthost][control]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen(commandCycle("make", "out", 3));

    auto const list =
        callSync<vtcontrol::BlockListReply>(h.service, h.context, vtcontrol::BlockListRequest {});
    REQUIRE(list.has_value());
    CHECK(list->pane == h.paneId(session));
    REQUIRE(list->blocks.size() == 1);
    auto const& block = list->blocks.front();
    CHECK(block.state == vtcontrol::BlockState::Finished);
    CHECK(block.exitCode == 3);
    CHECK(block.command == "make");
    CHECK(block.startedAt.has_value());
    auto const ref = vtcontrol::parseBlockRef(block.id);
    REQUIRE(ref.has_value());
    CHECK(ref->pane == *h.host.objects().uuidOf(session));

    auto const read = callSync<vtcontrol::BlockReadReply>(
        h.service,
        h.context,
        vtcontrol::BlockReadRequest { .block = block.id, .pane = {}, .part = vtcontrol::BlockPart::Output });
    REQUIRE(read.has_value());
    CHECK(read->output == "out");
    CHECK(read->prompt.empty());
    CHECK(read->block.id == block.id);

    // An empty block means the pane's last finished one.
    auto const last =
        callSync<vtcontrol::BlockReadReply>(h.service, h.context, vtcontrol::BlockReadRequest {});
    REQUIRE(last.has_value());
    CHECK(last->block.id == block.id);
    CHECK(last->output == "out");
    CHECK(last->prompt.starts_with("$ "));

    // A block of another epoch, or of no pane, is NotFound.
    auto const stale = callSync<vtcontrol::BlockReadReply>(
        h.service,
        h.context,
        vtcontrol::BlockReadRequest {
            .block = vtcontrol::toString(
                vtcontrol::BlockRef { .pane = ref->pane, .serial = ref->serial + (uint64_t { 7 } << 32) }),
            .pane = {},
            .part = vtcontrol::BlockPart::All });
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code == ControlErrorCode::NotFound);
}

TEST_CASE("object.rename makes a pane addressable by name", "[vthost][control]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const logs = h.openTab();
    h.terminal(logs).writeToScreen("tail -f");

    auto const set = callSync<vtcontrol::EmptyReply>(
        h.service, h.context, vtcontrol::ObjectRenameRequest { .object = h.paneId(logs), .name = "logs" });
    REQUIRE(set.has_value());

    auto const capture = callSync<vtcontrol::CaptureReply>(
        h.service, h.context, vtcontrol::CaptureRequest { .pane = "LOGS", .scrollback = 0 });
    REQUIRE(capture.has_value());
    CHECK(capture->pane == h.paneId(logs));
    CHECK(capture->text == "tail -f");

    // The name is the spec of `<kind>:<spec>` too, and an empty name clears it.
    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "pane:logs", .name = "" })
                .has_value());
    auto const cleared = callSync<vtcontrol::CaptureReply>(
        h.service, h.context, vtcontrol::CaptureRequest { .pane = "logs", .scrollback = 0 });
    CHECK_FALSE(cleared.has_value());

    auto const bad = callSync<vtcontrol::EmptyReply>(
        h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "frame:1", .name = "x" });
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == ControlErrorCode::BadRequest);

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "tab:2", .name = "build" })
                .has_value());
    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    CHECK(list->workspaces[0].tabs[1].name == "build");
}

TEST_CASE("workspace.list states a named tab's program title, not its name", "[vthost][control][name]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]2;vim\007");
    h.drain();

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "tab:1", .name = "build" })
                .has_value());
    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    CHECK(list->workspaces[0].tabs[0].name == "build");
    CHECK(list->workspaces[0].tabs[0].title == "vim");
}

TEST_CASE("a control call from a pane moved into a new workspace resolves its tab", "[vthost][control][move]")
{
    auto h = ControlHarness {};
    auto const first = h.openTab();
    auto const dragged = h.openTab();
    auto const& workspace = h.host.createEmptyWorkspace();
    REQUIRE(h.host.model()
                .moveNode(vtworkspace::PaneSource { dragged },
                          vtworkspace::TabWellTarget { .workspace = workspace.id(), .index = 0 })
                .has_value());
    h.context.callerPane = h.paneId(dragged);

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "tab:", .name = "moved" })
                .has_value());
    REQUIRE(
        callSync<vtcontrol::EmptyReply>(
            h.service, h.context, vtcontrol::ObjectRenameRequest { .object = "workspace:", .name = "away" })
            .has_value());
    CHECK(h.host.terminal(first) != nullptr);
}

TEST_CASE("tab.create returns ids that workspace.list then shows", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const first = h.openTab();

    auto const created = callSync<vtcontrol::CreateTabReply>(
        h.service,
        h.context,
        vtcontrol::CreateTabRequest { .name = "build", .focus = vtcontrol::FocusPolicy::Keep });
    REQUIRE(created.has_value());

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 1);
    CHECK(list->workspaces[0].id == created->workspace);
    REQUIRE(list->workspaces[0].tabs.size() == 2);
    auto const& tab = list->workspaces[0].tabs[1];
    CHECK(tab.id == created->tab);
    CHECK(tab.name == "build");
    REQUIRE(tab.panes.size() == 1);
    CHECK(tab.panes[0].id == created->pane);
    // Keep left the first tab the active one.
    CHECK(list->workspaces[0].tabs[0].isActive);
    CHECK(list->workspaces[0].tabs[0].panes[0].id == h.paneId(first));

    // Take, the default, activates it.
    auto const taken =
        callSync<vtcontrol::CreateTabReply>(h.service, h.context, vtcontrol::CreateTabRequest {});
    REQUIRE(taken.has_value());
    CHECK(h.host.model().workspace(h.host.workspaceId())->activeTabIndex() == 2);
}

TEST_CASE("tab.create with placement new opens a second workspace", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();

    auto const created = callSync<vtcontrol::CreateTabReply>(
        h.service,
        h.context,
        vtcontrol::CreateTabRequest { .placement = vtcontrol::WorkspacePlacement::New,
                                      .command = { "htop" } });
    REQUIRE(created.has_value());
    REQUIRE(h.host.model().workspaceCount() == 2);
    auto const* workspace = h.host.model().workspaceAt(1);
    CHECK(created->workspace
          == vtcontrol::toString(vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Workspace,
                                                        .uuid = *h.host.objects().uuidOf(workspace->id()) }));
    CHECK(h.seen.back().program == "htop");

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 2);
    CHECK(list->workspaces[1].position == 2);
    CHECK(list->workspaces[1].tabs.at(0).panes.at(0).id == created->pane);

    // A tab in that workspace, named by its position.
    auto const second = callSync<vtcontrol::CreateTabReply>(
        h.service, h.context, vtcontrol::CreateTabRequest { .workspace = "2" });
    REQUIRE(second.has_value());
    CHECK(second->workspace == created->workspace);
    CHECK(h.host.model().workspaceAt(1)->tabCount() == 2);
}

TEST_CASE("pane.split below 30 gives the new pane 30 percent and focus", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const anchor = h.openTab();

    auto const split = callSync<vtcontrol::SplitReply>(
        h.service,
        h.context,
        vtcontrol::SplitRequest { .pane = h.paneId(anchor),
                                  .direction = vtcontrol::SplitDirection::Below,
                                  .ratioPercent = 30,
                                  .name = "tail" });
    REQUIRE(split.has_value());
    auto const* tab = h.host.model().workspace(h.host.workspaceId())->activeTab();
    REQUIRE(tab->paneCount() == 2);
    auto const* root = tab->rootPane();
    CHECK(root->splitState() == vtworkspace::SplitState::Horizontal);
    CHECK(root->ratio() == 0.7);
    CHECK(h.paneId(tab->activePane()->session()) == split->pane);
    CHECK(h.paneId(root->second()->session()) == split->pane);

    auto const byName = callSync<vtcontrol::CaptureReply>(
        h.service, h.context, vtcontrol::CaptureRequest { .pane = "tail", .scrollback = 0 });
    REQUIRE(byName.has_value());
    CHECK(byName->pane == split->pane);
}

TEST_CASE("pane.split with focus keep leaves the anchor active", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const anchor = h.openTab();
    auto const split = callSync<vtcontrol::SplitReply>(
        h.service,
        h.context,
        vtcontrol::SplitRequest { .pane = h.paneId(anchor), .focus = vtcontrol::FocusPolicy::Keep });
    REQUIRE(split.has_value());
    auto const* tab = h.host.model().workspace(h.host.workspaceId())->activeTab();
    CHECK(tab->paneCount() == 2);
    CHECK(tab->activePane()->session() == anchor);
    CHECK(tab->rootPane()->splitState() == vtworkspace::SplitState::Vertical);
    CHECK(tab->rootPane()->ratio() == 0.5);
}

TEST_CASE("pane.split refuses a ratio outside 5..95", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const anchor = h.openTab();
    for (auto const percent: { uint8_t { 99 }, uint8_t { 4 } })
    {
        auto const split = callSync<vtcontrol::SplitReply>(
            h.service,
            h.context,
            vtcontrol::SplitRequest { .pane = h.paneId(anchor), .ratioPercent = percent });
        REQUIRE_FALSE(split.has_value());
        CHECK(split.error().code == ControlErrorCode::BadRequest);
    }
    CHECK(h.host.sessionCount() == 1);
}

TEST_CASE("pane.split passes command and cwd to the factory", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    h.files.addDirectory("/tmp");
    auto const split = callSync<vtcontrol::SplitReply>(
        h.service, h.context, vtcontrol::SplitRequest { .cwd = "/tmp", .command = { "htop", "-d", "10" } });
    REQUIRE(split.has_value());
    REQUIRE(h.seen.size() == 2);
    CHECK(h.seen.back().program == "htop");
    CHECK(h.seen.back().arguments == std::vector<std::string> { "-d", "10" });
    CHECK(h.seen.back().workingDirectory == "/tmp");
    // The pane's ids still reach its shell.
    CHECK(h.seen.back().env.at("CONTOUR_PANE") == split->pane);
}

TEST_CASE("pane.split without cwd starts in the anchor's directory", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");
    auto const split = callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest {});
    REQUIRE(split.has_value());
    REQUIRE(h.seen.size() == 2);
    CHECK(h.seen.back().workingDirectory == "/srv/app");
}

TEST_CASE("pane.split keeps the command and inherits the directory when only cwd is absent",
          "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");
    auto const split = callSync<vtcontrol::SplitReply>(
        h.service, h.context, vtcontrol::SplitRequest { .command = { "htop" } });
    REQUIRE(split.has_value());
    CHECK(h.seen.back().program == "htop");
    CHECK(h.seen.back().workingDirectory == "/srv/app");
}

TEST_CASE("pane.split with cwd keeps the requested directory", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    h.files.addDirectory("/tmp");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");
    auto const split =
        callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest { .cwd = "/tmp" });
    REQUIRE(split.has_value());
    CHECK(h.seen.back().workingDirectory == "/tmp");
}

TEST_CASE("tab.create from a pane starts in that pane's directory; from outside, in the default",
          "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");

    auto const outside =
        callSync<vtcontrol::CreateTabReply>(h.service, h.context, vtcontrol::CreateTabRequest {});
    REQUIRE(outside.has_value());
    CHECK(h.seen.back().workingDirectory.empty());

    h.context.callerPane = h.paneId(session);
    auto const inside =
        callSync<vtcontrol::CreateTabReply>(h.service, h.context, vtcontrol::CreateTabRequest {});
    REQUIRE(inside.has_value());
    CHECK(h.seen.back().workingDirectory == "/srv/app");

    h.files.addDirectory("/tmp");
    auto const explicitCwd = callSync<vtcontrol::CreateTabReply>(
        h.service, h.context, vtcontrol::CreateTabRequest { .cwd = "/tmp" });
    REQUIRE(explicitCwd.has_value());
    CHECK(h.seen.back().workingDirectory == "/tmp");
}

TEST_CASE("pane.split with a cwd that does not exist still splits, in the profile's directory",
          "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const split =
        callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest { .cwd = "/gone" });
    REQUIRE(split.has_value());
    REQUIRE(h.seen.size() == 2);
    CHECK(h.seen.back().workingDirectory.empty());
}

TEST_CASE("pane.split below a pane whose directory is gone keeps the profile's, and still splits",
          "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");
    REQUIRE(h.files.remove("/srv/app").value_or(false));
    auto const split = callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest {});
    REQUIRE(split.has_value());
    REQUIRE(h.seen.size() == 2);
    CHECK(h.seen.back().workingDirectory.empty());
}

TEST_CASE("tab.create into a new workspace does not inherit the caller's directory",
          "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.files.addDirectory("/srv/app");
    vthost::testing::reportDirectory(h.terminal(session), "/srv/app");
    h.context.callerPane = h.paneId(session);

    auto const created = callSync<vtcontrol::CreateTabReply>(
        h.service,
        h.context,
        vtcontrol::CreateTabRequest { .placement = vtcontrol::WorkspacePlacement::New });
    REQUIRE(created.has_value());
    CHECK(h.seen.back().workingDirectory.empty());
}

TEST_CASE("pane.send writes to the pane's PTY", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    auto const sent = callSync<vtcontrol::SendReply>(
        h.service, h.context, vtcontrol::SendRequest { .pane = h.paneId(session), .text = "ls\r" });
    REQUIRE(sent.has_value());
    CHECK_FALSE(sent->block.has_value());
    auto& tapped = dynamic_cast<vthost::TappingPty&>(h.terminal(session).device());
    auto& pty = dynamic_cast<vtpty::MockPty&>(tapped.inner());
    CHECK(pty.stdinBuffer() == "ls\r");

    // An empty text is a successful no-op.
    REQUIRE(callSync<vtcontrol::SendReply>(
                h.service, h.context, vtcontrol::SendRequest { .pane = h.paneId(session) })
                .has_value());
    CHECK(pty.stdinBuffer() == "ls\r");
}

namespace
{
/// Remembers why each session a host ended ended.
struct EndCauses final: vthost::SessionStreamEvents
{
    std::vector<vthost::SessionEnd> causes {};

    void sessionEnded(vtworkspace::SessionId /*session*/, vthost::SessionEnd cause) override
    {
        causes.push_back(cause);
    }
};
} // namespace

TEST_CASE("pane.close and tab.close remove what they name", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto ends = EndCauses {};
    h.host.subscribeStream(&ends);
    auto const kept = h.openTab();
    auto const split = callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest {});
    REQUIRE(split.has_value());
    REQUIRE(h.host.sessionCount() == 2);

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ClosePaneRequest { .pane = split->pane })
                .has_value());
    CHECK(h.host.sessionCount() == 1);
    CHECK(h.host.terminal(kept) != nullptr);
    // What is closed is gone, not replaced.
    auto const again = callSync<vtcontrol::EmptyReply>(
        h.service, h.context, vtcontrol::ClosePaneRequest { .pane = split->pane });
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code == ControlErrorCode::NotFound);

    auto const second =
        callSync<vtcontrol::CreateTabReply>(h.service, h.context, vtcontrol::CreateTabRequest {});
    REQUIRE(second.has_value());
    REQUIRE(callSync<vtcontrol::SplitReply>(
                h.service, h.context, vtcontrol::SplitRequest { .pane = second->pane })
                .has_value());
    REQUIRE(h.host.sessionCount() == 3);
    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::CloseTabRequest { .tab = second->tab })
                .has_value());
    CHECK(h.host.sessionCount() == 1);
    CHECK(h.host.model().workspace(h.host.workspaceId())->tabCount() == 1);
    // A close the API asked for is a requested one, which a reboot restore does not bring back.
    CHECK(ends.causes == std::vector<vthost::SessionEnd>(3, vthost::SessionEnd::Requested));
    h.host.unsubscribeStream(&ends);
}

namespace
{
/// A call that may answer later.
template <typename Reply>
struct Pending
{
    std::optional<std::expected<Reply, ControlError>> result;
};

template <typename Reply, typename Request>
[[nodiscard]] std::shared_ptr<Pending<Reply>> callLater(ControlService& service,
                                                        vtcontrol::CallContext& context,
                                                        Request const& request)
{
    auto pending = std::make_shared<Pending<Reply>>();
    service.handle(context, request, [pending](std::expected<Reply, ControlError> reply) {
        REQUIRE_FALSE(pending->result.has_value());
        pending->result = std::move(reply);
    });
    return pending;
}

/// @return The payloads of type @p T the sink was handed.
template <typename T>
[[nodiscard]] std::vector<T> delivered(vtcontrol::testing::RecordingEventSink const& sink)
{
    auto found = std::vector<T> {};
    for (auto const& delivery: sink.deliveries)
        if (auto const* payload = std::get_if<T>(&delivery.event.payload))
            found.push_back(*payload);
    return found;
}

[[nodiscard]] uint32_t subscribe(ControlHarness& h, vtcontrol::SubscribeRequest const& request = {})
{
    auto const reply = callSync<vtcontrol::SubscribeReply>(h.service, h.context, request);
    REQUIRE(reply.has_value());
    return reply->subscription;
}
} // namespace

TEST_CASE("a subscriber receives block.finished with the exit code", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    auto const subscription = subscribe(h);

    h.terminal(session).writeToScreen(commandCycle("make", "out", 2));
    h.drain();

    auto const finished = delivered<vtcontrol::BlockFinishedEvent>(h.context.sink);
    REQUIRE(finished.size() == 1);
    CHECK(finished[0].block.exitCode == 2);
    CHECK(finished[0].block.command == "make");
    CHECK(finished[0].block.state == vtcontrol::BlockState::Finished);
    auto const& delivery = *std::ranges::find_if(h.context.sink.deliveries, [](auto const& d) {
        return std::holds_alternative<vtcontrol::BlockFinishedEvent>(d.event.payload);
    });
    CHECK(delivery.subscription == subscription);
    CHECK(delivery.event.origin.pane == h.paneId(session));
    CHECK(delivery.event.origin.tab.starts_with("tab:"));
    CHECK(delivery.event.origin.workspace.starts_with("workspace:"));
}

TEST_CASE("events filter by kind and by pane", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    auto const first = h.openTab();
    auto const second = h.openTab();

    SECTION("by kind")
    {
        std::ignore = subscribe(h, vtcontrol::SubscribeRequest { .kinds = { "pane.bell" }, .pane = {} });
        h.terminal(first).writeToScreen(commandCycle("make", "out", 0));
        h.terminal(first).writeToScreen("\a");
        h.drain();
        REQUIRE(h.context.sink.deliveries.size() == 1);
        CHECK(std::holds_alternative<vtcontrol::BellEvent>(h.context.sink.deliveries[0].event.payload));
    }

    SECTION("by pane")
    {
        std::ignore = subscribe(h, vtcontrol::SubscribeRequest { .kinds = {}, .pane = h.paneId(second) });
        h.terminal(first).writeToScreen("\a");
        h.terminal(second).writeToScreen("\033]2;two\007");
        h.drain();
        REQUIRE(h.context.sink.deliveries.size() == 1);
        CHECK(delivered<vtcontrol::TitleChangedEvent>(h.context.sink).at(0).title == "two");
    }

    SECTION("an unknown kind is refused")
    {
        auto const reply = callSync<vtcontrol::SubscribeReply>(
            h.service, h.context, vtcontrol::SubscribeRequest { .kinds = { "pane.teleported" }, .pane = {} });
        REQUIRE_FALSE(reply.has_value());
        CHECK(reply.error().code == ControlErrorCode::BadRequest);
    }
}

TEST_CASE("a subscription takes only the events its grants allow", "[vthost][control][events][grants]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.context.granted = vtcontrol::ControlGrants::of({ vtcontrol::Permission::Read });

    SECTION("a subscribe naming only screen-level kinds is refused")
    {
        auto const reply = callSync<vtcontrol::SubscribeReply>(
            h.service, h.context, vtcontrol::SubscribeRequest { .kinds = { "block.finished" }, .pane = {} });
        REQUIRE_FALSE(reply.has_value());
        CHECK(reply.error().code == ControlErrorCode::Forbidden);
        CHECK(reply.error().message.contains("'screen'"));
    }

    SECTION("every kind, or a mix, delivers the granted ones")
    {
        auto const request =
            GENERATE(vtcontrol::SubscribeRequest {},
                     vtcontrol::SubscribeRequest { .kinds = { "block.finished", "pane.bell" }, .pane = {} });
        std::ignore = subscribe(h, request);
        h.terminal(session).writeToScreen(commandCycle("make secret", "out", 0));
        h.terminal(session).writeToScreen("\a");
        h.drain();
        CHECK(delivered<vtcontrol::BlockFinishedEvent>(h.context.sink).empty());
        CHECK(delivered<vtcontrol::BellEvent>(h.context.sink).size() == 1);
    }

    SECTION("with screen, block.finished is delivered")
    {
        h.context.granted = h.context.granted.with(vtcontrol::Permission::Screen);
        std::ignore = subscribe(h);
        h.terminal(session).writeToScreen(commandCycle("make", "out", 0));
        h.drain();
        CHECK(delivered<vtcontrol::BlockFinishedEvent>(h.context.sink).size() == 1);
    }
}

TEST_CASE("the layout and the working directory are events", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    std::ignore = subscribe(h);
    auto const session = h.openTab();
    CHECK(delivered<vtcontrol::TabCreatedEvent>(h.context.sink).size() == 1);
    REQUIRE(delivered<vtcontrol::PaneCreatedEvent>(h.context.sink).size() == 1);
    CHECK(h.context.sink.deliveries.back().event.origin.pane == h.paneId(session));

    auto const split = callSync<vtcontrol::SplitReply>(h.service, h.context, vtcontrol::SplitRequest {});
    REQUIRE(split.has_value());
    REQUIRE(delivered<vtcontrol::PaneCreatedEvent>(h.context.sink).size() == 2);
    CHECK(h.context.sink.deliveries.back().event.origin.pane == split->pane);

    vthost::testing::reportDirectory(h.terminal(session), "/srv");
    h.drain();
    REQUIRE(delivered<vtcontrol::CwdChangedEvent>(h.context.sink).size() == 1);
    CHECK(delivered<vtcontrol::CwdChangedEvent>(h.context.sink)[0].cwd == "/srv");

    auto const tabId = h.context.sink.deliveries.front().event.origin.tab;
    REQUIRE_FALSE(tabId.empty());
    REQUIRE(callSync<vtcontrol::EmptyReply>(h.service, h.context, vtcontrol::CloseTabRequest {}).has_value());
    CHECK(delivered<vtcontrol::PaneClosedEvent>(h.context.sink).size() == 2);
    CHECK(delivered<vtcontrol::TabClosedEvent>(h.context.sink).size() == 1);
    // A closed pane still names the tab and workspace it was in.
    for (auto const& delivery: h.context.sink.deliveries)
        if (std::holds_alternative<vtcontrol::PaneClosedEvent>(delivery.event.payload))
        {
            CHECK(delivery.event.origin.tab == tabId);
            CHECK(delivery.event.origin.workspace.starts_with("workspace:"));
        }
}

TEST_CASE("object.rename on a workspace publishes object.renamed", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    std::ignore = subscribe(h);
    auto const workspace = vtcontrol::toString(vtcontrol::ObjectRef {
        .kind = vtcontrol::ObjectKind::Workspace, .uuid = *h.host.objects().uuidOf(h.host.workspaceId()) });

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = workspace, .name = "ops" })
                .has_value());
    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::ObjectRenameRequest { .object = workspace, .name = "" })
                .has_value());
    h.drain();

    auto const changes = delivered<vtcontrol::ObjectRenamedEvent>(h.context.sink);
    REQUIRE(changes.size() == 2);
    CHECK(changes[0].object == workspace);
    CHECK(changes[0].name == "ops");
    CHECK(changes[1].name.empty());
    for (auto const& delivery: h.context.sink.deliveries)
        if (std::holds_alternative<vtcontrol::ObjectRenamedEvent>(delivery.event.payload))
            CHECK(delivery.event.origin.workspace == workspace);
}

namespace
{
/// @return The id the control API gives the daemon's workspace @p workspace.
[[nodiscard]] std::string workspaceIdOf(ControlHarness& h, vtworkspace::WorkspaceId workspace)
{
    return vtcontrol::toString(vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Workspace,
                                                      .uuid = *h.host.objects().uuidOf(workspace) });
}

/// @return The id the control API gives the daemon's tab @p tab.
[[nodiscard]] std::string tabIdOf(ControlHarness& h, vtworkspace::TabId tab)
{
    return vtcontrol::toString(
        vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Tab, .uuid = *h.host.objects().uuidOf(tab) });
}

/// @return The workspaces of @p h's model, in order, by id.
[[nodiscard]] std::vector<uint64_t> workspaceOrderOf(ControlHarness& h)
{
    return std::ranges::to<std::vector>(
        std::views::iota(0, h.host.model().workspaceCount())
        | std::views::transform([&](int i) { return h.host.model().workspaceAt(i)->id().value; }));
}
} // namespace

TEST_CASE("workspace.create opens a workspace with a tab, named as asked", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();

    auto const created = callSync<vtcontrol::CreateWorkspaceReply>(
        h.service, h.context, vtcontrol::CreateWorkspaceRequest { .name = "ops" });
    REQUIRE(created.has_value());
    REQUIRE(h.host.model().workspaceCount() == 2);
    auto const* workspace = h.host.model().workspaceAt(1);
    CHECK(created->workspace == workspaceIdOf(h, workspace->id()));
    REQUIRE(workspace->tabCount() == 1);
    CHECK(created->tab
          == vtcontrol::toString(
              vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Tab,
                                     .uuid = *h.host.objects().uuidOf(workspace->activeTab()->id()) }));
    CHECK(h.host.objects().nameOf(vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Workspace,
                                                         .uuid = *h.host.objects().uuidOf(workspace->id()) })
          == "ops");
}

TEST_CASE("object.renamed is published for a workspace, a tab and a pane rename",
          "[vthost][control][write][events]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);
    auto const workspace = workspaceIdOf(h, h.host.workspaceId());
    auto const tab = tabIdOf(h, h.host.model().workspace(h.host.workspaceId())->activeTab()->id());
    auto const pane = h.paneId(session);

    for (auto const& [object, name]:
         { std::pair { workspace, "release" }, std::pair { tab, "build" }, std::pair { pane, "logs" } })
        REQUIRE(callSync<vtcontrol::EmptyReply>(
                    h.service, h.context, vtcontrol::ObjectRenameRequest { .object = object, .name = name })
                    .has_value());
    h.drain();

    auto const changes = delivered<vtcontrol::ObjectRenamedEvent>(h.context.sink);
    REQUIRE(changes.size() == 3);
    CHECK(changes[0].object == workspace);
    CHECK(changes[0].name == "release");
    CHECK(changes[1].object == tab);
    CHECK(changes[1].name == "build");
    CHECK(changes[2].object == pane);
    CHECK(changes[2].name == "logs");
    // Each is its own event's origin, beside what holds it.
    auto origins = std::vector<vtcontrol::EventOrigin> {};
    for (auto const& delivery: h.context.sink.deliveries)
        if (std::holds_alternative<vtcontrol::ObjectRenamedEvent>(delivery.event.payload))
            origins.push_back(delivery.event.origin);
    REQUIRE(origins.size() == 3);
    CHECK(origins[0].workspace == workspace);
    CHECK(origins[0].tab.empty());
    CHECK(origins[1].workspace == workspace);
    CHECK(origins[1].tab == tab);
    CHECK(origins[1].pane.empty());
    CHECK(origins[2].tab == tab);
    CHECK(origins[2].pane == pane);
    // Addressed by its name from then on.
    CHECK(callSync<vtcontrol::EmptyReply>(
              h.service,
              h.context,
              vtcontrol::ObjectRenameRequest { .object = "workspace:release", .name = "" })
              .has_value());

    SECTION("a workspace nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::EmptyReply>(
            h.service,
            h.context,
            vtcontrol::ObjectRenameRequest { .object = "workspace:nowhere", .name = "x" });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("workspace.move reorders the workspaces", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const first = h.host.workspaceId().value;
    auto const second = h.host.createWorkspace()->id().value;
    auto const third = h.host.createWorkspace()->id().value;
    REQUIRE(workspaceOrderOf(h) == std::vector { first, second, third });

    SECTION("to the front, by id")
    {
        REQUIRE(callSync<vtcontrol::EmptyReply>(
                    h.service,
                    h.context,
                    vtcontrol::MoveWorkspaceRequest {
                        .workspace = workspaceIdOf(h, vtworkspace::WorkspaceId { third }), .toPosition = 1 })
                    .has_value());
        CHECK(workspaceOrderOf(h) == std::vector { third, first, second });
        // Which workspace.list then reports.
        auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
        REQUIRE(list.has_value());
        CHECK(list->workspaces.at(0).id == workspaceIdOf(h, vtworkspace::WorkspaceId { third }));
        CHECK(list->workspaces.at(0).position == 1);
    }
    SECTION("beyond the end clamps, by position")
    {
        REQUIRE(
            callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::MoveWorkspaceRequest { .workspace = "1", .toPosition = 99 })
                .has_value());
        CHECK(workspaceOrderOf(h) == std::vector { second, third, first });
    }
    SECTION("position 0 is a bad request")
    {
        auto const bad = callSync<vtcontrol::EmptyReply>(
            h.service, h.context, vtcontrol::MoveWorkspaceRequest { .workspace = "1", .toPosition = 0 });
        REQUIRE_FALSE(bad.has_value());
        CHECK(bad.error().code == ControlErrorCode::BadRequest);
    }
    SECTION("a workspace nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::EmptyReply>(
            h.service,
            h.context,
            vtcontrol::MoveWorkspaceRequest { .workspace = "nowhere", .toPosition = 1 });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("workspace.close ends what the workspace holds and removes it", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const first = h.host.workspaceId().value;
    auto const created =
        callSync<vtcontrol::CreateWorkspaceReply>(h.service, h.context, vtcontrol::CreateWorkspaceRequest {});
    REQUIRE(created.has_value());
    // A second tab in it, as another client may have added a moment ago.
    REQUIRE(callSync<vtcontrol::CreateTabReply>(
                h.service, h.context, vtcontrol::CreateTabRequest { .workspace = created->workspace })
                .has_value());
    auto const second = h.host.model().workspaceAt(1)->id();
    REQUIRE(h.host.model().workspace(second)->tabCount() == 2);

    SECTION("by id")
    {
        REQUIRE(
            callSync<vtcontrol::EmptyReply>(
                h.service, h.context, vtcontrol::CloseWorkspaceRequest { .workspace = created->workspace })
                .has_value());
        CHECK(workspaceOrderOf(h) == std::vector { first });
        CHECK(h.host.sessionIds().size() == 1);
    }
    SECTION("a workspace nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::EmptyReply>(
            h.service, h.context, vtcontrol::CloseWorkspaceRequest { .workspace = "nowhere" });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
        CHECK(workspaceOrderOf(h).size() == 2);
    }
    SECTION("a move naming no position is a bad request")
    {
        auto const workspace = callSync<vtcontrol::EmptyReply>(
            h.service, h.context, vtcontrol::MoveWorkspaceRequest { .workspace = created->workspace });
        REQUIRE_FALSE(workspace.has_value());
        CHECK(workspace.error().code == ControlErrorCode::BadRequest);
        auto const tab = callSync<vtcontrol::EmptyReply>(
            h.service,
            h.context,
            vtcontrol::MoveTabRequest { .tab = created->tab, .toWorkspace = created->workspace });
        REQUIRE_FALSE(tab.has_value());
        CHECK(tab.error().code == ControlErrorCode::BadRequest);
    }
}

TEST_CASE("workspace.close of the only workspace is refused", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const only = h.host.workspaceId();
    auto const refused = callSync<vtcontrol::EmptyReply>(
        h.service, h.context, vtcontrol::CloseWorkspaceRequest { .workspace = workspaceIdOf(h, only) });
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == ControlErrorCode::Unsupported);
    // Nothing changed: the workspace and its tab are there still.
    CHECK(h.host.model().workspaceCount() == 1);
    CHECK(h.host.workspaceId() == only);
    CHECK(h.host.model().workspace(only)->tabCount() == 1);
}

TEST_CASE("workspace.close of a workspace that holds no tab removes it", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const first = h.host.workspaceId().value;
    auto const empty = h.host.createEmptyWorkspace().id();
    REQUIRE(
        callSync<vtcontrol::EmptyReply>(
            h.service, h.context, vtcontrol::CloseWorkspaceRequest { .workspace = workspaceIdOf(h, empty) })
            .has_value());
    CHECK(workspaceOrderOf(h) == std::vector { first });
}

TEST_CASE("workspace.list no longer lists a workspace whose last tab ended", "[vthost][control]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const first = h.host.workspaceId();
    auto const created =
        callSync<vtcontrol::CreateWorkspaceReply>(h.service, h.context, vtcontrol::CreateWorkspaceRequest {});
    REQUIRE(created.has_value());
    auto const second = h.host.model().workspaceAt(1)->id();
    auto const kept = workspaceIdOf(h, second);

    // The first workspace's one pane ends.
    h.host.closeSession(h.host.model().workspace(first)->tabAt(0)->rootPane()->session());

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 1);
    CHECK(list->workspaces[0].id == kept);
    CHECK(list->workspaces[0].position == 1);
    CHECK(h.host.workspaceId() == second);
}

TEST_CASE("tab.move moves a tab into a workspace, or within its own", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const secondTab =
        callSync<vtcontrol::CreateTabReply>(h.service, h.context, vtcontrol::CreateTabRequest {});
    REQUIRE(secondTab.has_value());
    auto const other =
        callSync<vtcontrol::CreateWorkspaceReply>(h.service, h.context, vtcontrol::CreateWorkspaceRequest {});
    REQUIRE(other.has_value());
    auto const first = h.host.model().workspaceAt(0);
    auto const target = h.host.model().workspaceAt(1);
    REQUIRE(first->tabCount() == 2);

    SECTION("into another workspace, at the front")
    {
        REQUIRE(callSync<vtcontrol::EmptyReply>(h.service,
                                                h.context,
                                                vtcontrol::MoveTabRequest { .tab = secondTab->tab,
                                                                            .toWorkspace = other->workspace,
                                                                            .toPosition = 1 })
                    .has_value());
        CHECK(first->tabCount() == 1);
        REQUIRE(target->tabCount() == 2);
        CHECK(h.host.model().workspaceOfTab(target->tabAt(0)->id()) == target->id());
        auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
        REQUIRE(list.has_value());
        CHECK(list->workspaces.at(1).tabs.at(0).id == secondTab->tab);
    }
    SECTION("within its own workspace it reorders")
    {
        REQUIRE(callSync<vtcontrol::EmptyReply>(
                    h.service,
                    h.context,
                    vtcontrol::MoveTabRequest { .tab = secondTab->tab,
                                                .toWorkspace = workspaceIdOf(h, first->id()),
                                                .toPosition = 1 })
                    .has_value());
        auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
        REQUIRE(list.has_value());
        CHECK(list->workspaces.at(0).tabs.at(0).id == secondTab->tab);
    }
    SECTION("a tab nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::EmptyReply>(
            h.service,
            h.context,
            vtcontrol::MoveTabRequest { .tab = "nowhere", .toWorkspace = other->workspace, .toPosition = 1 });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
    }
    SECTION("a workspace nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::EmptyReply>(
            h.service,
            h.context,
            vtcontrol::MoveTabRequest { .tab = secondTab->tab, .toWorkspace = "nowhere", .toPosition = 1 });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("pane.move moves a pane into a tab, a workspace or a new workspace", "[vthost][control][write]")
{
    auto h = ControlHarness {};
    auto const anchor = h.openTab();
    auto const split = callSync<vtcontrol::SplitReply>(
        h.service, h.context, vtcontrol::SplitRequest { .pane = h.paneId(anchor) });
    REQUIRE(split.has_value());
    auto const other =
        callSync<vtcontrol::CreateWorkspaceReply>(h.service, h.context, vtcontrol::CreateWorkspaceRequest {});
    REQUIRE(other.has_value());
    auto& model = h.host.model();
    auto const* const first = model.workspaceAt(0);
    auto const* const target = model.workspaceAt(1);
    REQUIRE(first->activeTab()->paneCount() == 2);

    SECTION("into another workspace's tab, as a split")
    {
        auto const moved = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest {
                .pane = split->pane, .to = vtcontrol::PaneDestination::Tab, .toTab = other->tab });
        REQUIRE(moved.has_value());
        CHECK(moved->tab == other->tab);
        CHECK(moved->workspace == other->workspace);
        CHECK(first->activeTab()->paneCount() == 1);
        CHECK(target->activeTab()->paneCount() == 2);
    }
    SECTION("into a workspace, as a tab of its own at the end")
    {
        auto const moved = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = split->pane,
                                         .to = vtcontrol::PaneDestination::Workspace,
                                         .toWorkspace = other->workspace });
        REQUIRE(moved.has_value());
        CHECK(moved->workspace == other->workspace);
        REQUIRE(target->tabCount() == 2);
        CHECK(target->tabAt(1)->paneCount() == 1);
        CHECK(first->activeTab()->paneCount() == 1);
    }
    SECTION("into a workspace at a place counted from 1; place 0 is a bad request, as tab.move has it")
    {
        auto const refused = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = split->pane,
                                         .to = vtcontrol::PaneDestination::Workspace,
                                         .toWorkspace = other->workspace,
                                         .toPosition = 0 });
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == ControlErrorCode::BadRequest);
        CHECK(first->activeTab()->paneCount() == 2);

        auto const moved = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = split->pane,
                                         .to = vtcontrol::PaneDestination::Workspace,
                                         .toWorkspace = other->workspace,
                                         .toPosition = 1 });
        REQUIRE(moved.has_value());
        REQUIRE(target->tabCount() == 2);
        CHECK(target->tabAt(0)->paneCount() == 1);
        CHECK(moved->tab == tabIdOf(h, target->tabAt(0)->id()));
    }
    SECTION("into a new workspace")
    {
        auto const workspaces = model.workspaceCount();
        auto const moved = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = split->pane,
                                         .to = vtcontrol::PaneDestination::NewWorkspace });
        REQUIRE(moved.has_value());
        CHECK(model.workspaceCount() == workspaces + 1);
        CHECK(moved->workspace != other->workspace);
    }
    SECTION("the last pane of a workspace's last tab empties it, and it goes")
    {
        auto const workspaces = model.workspaceCount();
        auto const moved = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = other->pane,
                                         .to = vtcontrol::PaneDestination::Tab,
                                         .toTab = tabIdOf(h, first->activeTab()->id()) });
        REQUIRE(moved.has_value());
        CHECK(model.workspaceCount() == workspaces - 1);
        CHECK(first->activeTab()->paneCount() == 3);
    }
    SECTION("into its own tab is refused, and changes nothing")
    {
        auto const refused = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = split->pane,
                                         .to = vtcontrol::PaneDestination::Tab,
                                         .toTab = tabIdOf(h, first->activeTab()->id()) });
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == ControlErrorCode::Failed);
        CHECK(first->activeTab()->paneCount() == 2);
    }
    SECTION("a pane nobody has is not found")
    {
        auto const missing = callSync<vtcontrol::MovePaneReply>(
            h.service,
            h.context,
            vtcontrol::MovePaneRequest { .pane = "nowhere", .to = vtcontrol::PaneDestination::NewWorkspace });
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("control subscribers see pane.programStatusChanged and ls shows it",
          "[vthost][control][programstatus]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);

    h.terminal(session).writeToScreen("\033]7501;state=working:app=deploy:progress=10\033\\"
                                      "\033]7501;state=blocked:id=eu:kind=permission:msg=QXBwbHk/\033\\");
    h.drain();
    auto const events = delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink);
    REQUIRE(events.size() == 2);
    CHECK(h.context.sink.deliveries.back().event.origin.pane == h.paneId(session));
    // Each event carries the whole set as it reads when the loop gets to it.
    CHECK(events.back().reason == vtcontrol::ProgramStatusReason::Report);
    REQUIRE(events.back().records.size() == 2);
    auto const& blocked = events.back().records.back();
    CHECK(blocked.id == "eu");
    CHECK(blocked.state == vtcontrol::ProgramState::Blocked);
    CHECK(blocked.kind == vtcontrol::BlockedKind::Permission);
    CHECK(blocked.app == "deploy"); // inherited from the root
    CHECK(blocked.message == "Apply?");

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    auto const& pane = list->workspaces.at(0).tabs.at(0).panes.at(0);
    REQUIRE(pane.programStatus.size() == 2);
    CHECK(pane.programStatus.front().state == vtcontrol::ProgramState::Working);
    CHECK(pane.programStatus.front().progress == uint8_t { 10 });

    // A prompt drops both, and says why.
    h.terminal(session).writeToScreen("\033]133;A\007");
    h.drain();
    REQUIRE(delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).size() == 3);
    CHECK(delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).back().reason
          == vtcontrol::ProgramStatusReason::Prompt);
    CHECK(delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).back().records.empty());
}

TEST_CASE("ControlService.reportStatus.writesIntegrationRecord", "[vthost][control][programstatus]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);

    auto const reported = callSync<vtcontrol::EmptyReply>(
        h.service,
        h.context,
        vtcontrol::ReportStatusRequest { .pane = h.paneId(session),
                                         .integration = "claude-code",
                                         .state = "blocked",
                                         .kind = "permission",
                                         .title = "Claude",
                                         .message = "Run\x1b]52;c;ZXZpbA==\x07 it?" });
    REQUIRE(reported.has_value());
    h.drain();
    auto const events = delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink);
    REQUIRE(events.size() == 1);
    REQUIRE(events.back().records.size() == 1);
    auto const& record = events.back().records.front();
    CHECK(record.id == "claude-code");
    CHECK(record.origin == "integration");
    CHECK(record.state == vtcontrol::ProgramState::Blocked);
    CHECK(record.kind == vtcontrol::BlockedKind::Permission);
    CHECK(record.message == "Run]52;c;ZXZpbA== it?");
    CHECK(record.generation != 0);
    CHECK_FALSE(record.since.empty());
}

TEST_CASE("ControlService.reportStatus.rejectsBadIntegrationId", "[vthost][control][programstatus]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    auto const report = [&](vtcontrol::ReportStatusRequest request) {
        request.pane = h.paneId(session);
        return callSync<vtcontrol::EmptyReply>(h.service, h.context, request);
    };
    auto const bad = report({ .integration = "Claude Code", .state = "working" });
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == ControlErrorCode::BadRequest);
    CHECK_FALSE(report({ .integration = "", .state = "working" }).has_value());
    CHECK_FALSE(report({ .integration = std::string(33, 'a'), .state = "working" }).has_value());
    CHECK_FALSE(report({ .integration = "agent", .state = "napping" }).has_value());
    CHECK_FALSE(report({ .integration = "agent", .state = "working", .kind = "question" }).has_value());
    CHECK_FALSE(report({ .integration = "agent", .state = "blocked", .kind = "nope" }).has_value());
    CHECK(h.terminal(session).programStatus().records().empty());
    CHECK(report({ .integration = "agent", .state = "blocked", .kind = "question" }).has_value());
}

TEST_CASE("ControlService.clearStatus.removesOnlyThatIntegration", "[vthost][control][programstatus]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]7501;state=working:app=make\033\\");
    for (auto const* integration: { "claude-code", "codex" })
        REQUIRE(callSync<vtcontrol::EmptyReply>(h.service,
                                                h.context,
                                                vtcontrol::ReportStatusRequest { .pane = h.paneId(session),
                                                                                 .integration = integration,
                                                                                 .state = "working" })
                    .has_value());
    REQUIRE(h.terminal(session).programStatus().records().size() == 3);
    // Each integration speaks for itself, not for the shell's root record and its app.
    auto const& set = h.terminal(session).programStatus();
    CHECK(set.appOf(*set.find("claude-code")) == "claude-code");
    CHECK(set.appOf(*set.find("codex")) == "codex");

    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service,
                h.context,
                vtcontrol::ClearStatusRequest { .pane = h.paneId(session), .integration = "claude-code" })
                .has_value());
    auto const& records = h.terminal(session).programStatus().records();
    REQUIRE(records.size() == 2);
    CHECK(h.terminal(session).programStatus().find("claude-code") == nullptr);
    CHECK(h.terminal(session).programStatus().find("codex") != nullptr);
    CHECK(h.terminal(session).programStatus().find("") != nullptr); // the OSC 7501 root record survives

    // An id only the program's record holds is not the integration's to clear.
    h.terminal(session).writeToScreen("\033]7501;state=working:id=owned\033\\");
    REQUIRE(callSync<vtcontrol::EmptyReply>(
                h.service,
                h.context,
                vtcontrol::ClearStatusRequest { .pane = h.paneId(session), .integration = "owned" })
                .has_value());
    CHECK(h.terminal(session).programStatus().find("owned") != nullptr);
}

TEST_CASE("program status needs screen, in its event as in ls", "[vthost][control][programstatus][grants]")
{
    // A record names the program and what it is doing, as a command line does: `read` lists the pane, not it.
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.context.granted = vtcontrol::ControlGrants::of({ vtcontrol::Permission::Read });
    auto const report = [&] {
        h.terminal(session).writeToScreen(
            "\033]7501;state=blocked:app=deploy:kind=permission:msg=QXBwbHk/\033\\");
        h.drain();
    };
    auto const listedRecords = [&] {
        auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
        REQUIRE(list.has_value());
        return list->workspaces.at(0).tabs.at(0).panes.at(0).programStatus;
    };

    SECTION("read alone: refused by name, left out of every kind and of ls")
    {
        auto const refused = callSync<vtcontrol::SubscribeReply>(
            h.service,
            h.context,
            vtcontrol::SubscribeRequest { .kinds = { "pane.programStatusChanged" }, .pane = {} });
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == ControlErrorCode::Forbidden);
        CHECK(refused.error().message.contains("'screen'"));

        std::ignore = subscribe(h);
        report();
        CHECK(delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).empty());
        CHECK(listedRecords().empty());
    }

    SECTION("with screen, both carry it")
    {
        h.context.granted = h.context.granted.with(vtcontrol::Permission::Screen);
        std::ignore = subscribe(h);
        report();
        CHECK(delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).size() == 1);
        REQUIRE(listedRecords().size() == 1);
        CHECK(listedRecords().front().message == "Apply?");
    }
}

TEST_CASE("program status reported on another thread reaches the subscriber on the loop",
          "[vthost][control][programstatus][threading]")
{
    // The parser thread changes the set and raises the signal under the terminal lock; the host posts it, and
    // the loop thread -- this one -- reads the set back under the lock and publishes it.
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);
    auto& terminal = h.terminal(session);
    auto parser = std::thread { [&terminal] {
        for (auto const index: std::views::iota(0, 50))
            terminal.writeToScreen(std::format("\033]7501;state=working:id=job{}\033\\", index));
    } };
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 10 };
    while (delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink).size() < 50
           && std::chrono::steady_clock::now() < deadline)
        std::ignore = h.loop.runOnce(std::chrono::milliseconds { 1 });
    parser.join();
    h.drain();

    auto const events = delivered<vtcontrol::ProgramStatusChangedEvent>(h.context.sink);
    REQUIRE(events.size() == 50);
    CHECK(events.back().records.size() == 50);
}

TEST_CASE("unsubscribing an unknown subscription is NotFound", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    auto const reply = callSync<vtcontrol::EmptyReply>(
        h.service, h.context, vtcontrol::UnsubscribeRequest { .subscription = 4711 });
    REQUIRE_FALSE(reply.has_value());
    CHECK(reply.error().code == ControlErrorCode::NotFound);

    auto const subscription = subscribe(h);
    CHECK(callSync<vtcontrol::EmptyReply>(
              h.service, h.context, vtcontrol::UnsubscribeRequest { .subscription = subscription })
              .has_value());
    std::ignore = h.openTab();
    CHECK(h.context.sink.deliveries.empty());
}

TEST_CASE("block.wait completes when the block ends, at once when it already has", "[vthost][control][wait]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007sleep 1\r\n\033]133;C\007");

    auto const list =
        callSync<vtcontrol::BlockListReply>(h.service, h.context, vtcontrol::BlockListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->blocks.size() == 1);
    auto const block = list->blocks[0].id;
    CHECK(list->blocks[0].state == vtcontrol::BlockState::Running);

    auto const waiting = callLater<vtcontrol::WaitReply>(
        h.service, h.context, vtcontrol::WaitRequest { .block = block, .pane = {} });
    // And one by pane, which waits for the running command.
    auto const byPane = callLater<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
    CHECK_FALSE(waiting->result.has_value());
    CHECK_FALSE(byPane->result.has_value());

    h.terminal(session).writeToScreen("\033]133;D;0\007");
    h.drain();
    REQUIRE(waiting->result.has_value());
    REQUIRE(waiting->result->has_value());
    REQUIRE((*waiting->result)->block.has_value());
    CHECK((*waiting->result)->block->id == block);
    CHECK((*waiting->result)->block->exitCode == 0);
    REQUIRE(byPane->result.has_value());
    CHECK((*byPane->result)->block->id == block);

    auto const again = callSync<vtcontrol::WaitReply>(
        h.service, h.context, vtcontrol::WaitRequest { .block = block, .pane = {} });
    REQUIRE(again.has_value());
    CHECK(again->block->id == block);
}

TEST_CASE("block.wait on an idle pane returns the last finished block at once", "[vthost][control][wait]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();

    auto const none = callSync<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
    REQUIRE(none.has_value());
    CHECK_FALSE(none->block.has_value());

    h.terminal(session).writeToScreen(commandCycle("true", "", 0));
    h.terminal(session).writeToScreen("\033]133;A\007$ ");
    auto const last = callSync<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
    REQUIRE(last.has_value());
    REQUIRE(last->block.has_value());
    CHECK(last->block->command == "true");
}

TEST_CASE("send with wait commandFinished answers with that command's block", "[vthost][control][wait]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();

    SECTION("at the prompt")
    {
        h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007");
        auto const sent = callLater<vtcontrol::SendReply>(
            h.service,
            h.context,
            vtcontrol::SendRequest {
                .pane = {}, .text = "make\r", .wait = vtcontrol::SendWait::CommandFinished });
        CHECK_FALSE(sent->result.has_value());
        h.terminal(session).writeToScreen("make\r\n\033]133;C\007out\r\n\033]133;D;2\007");
        h.drain();
        REQUIRE(sent->result.has_value());
        REQUIRE(sent->result->has_value());
        REQUIRE((*sent->result)->block.has_value());
        CHECK((*sent->result)->block->exitCode == 2);
    }

    SECTION("while a command runs, the next one")
    {
        h.terminal(session).writeToScreen(commandCycle("first", "1", 0));
        h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007sleep\r\n\033]133;C\007");
        auto const sent = callLater<vtcontrol::SendReply>(
            h.service,
            h.context,
            vtcontrol::SendRequest {
                .pane = {}, .text = "make\r", .wait = vtcontrol::SendWait::CommandFinished });
        h.terminal(session).writeToScreen("\033]133;D;0\007");
        h.drain();
        CHECK_FALSE(sent->result.has_value());
        h.terminal(session).writeToScreen(commandCycle("make", "out", 5));
        h.drain();
        REQUIRE(sent->result.has_value());
        CHECK((*sent->result)->block->exitCode == 5);
        CHECK((*sent->result)->block->command == "make");
    }
}

TEST_CASE("a nested prompt supersedes a waited-on block", "[vthost][control][wait]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007ssh box\r\n\033]133;C\007");
    auto const waiting = callLater<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
    CHECK_FALSE(waiting->result.has_value());

    // The remote shell's prompt, with no ;D for the ssh: the block ends implicitly.
    h.terminal(session).writeToScreen("\033]133;A\007remote$ ");
    h.drain();
    REQUIRE(waiting->result.has_value());
    REQUIRE(waiting->result->has_value());
    CHECK((*waiting->result)->block->state == vtcontrol::BlockState::Superseded);
}

TEST_CASE("a pane closing under a waiter answers NotFound", "[vthost][control][wait]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007");
    auto const sent = callLater<vtcontrol::SendReply>(
        h.service,
        h.context,
        vtcontrol::SendRequest {
            .pane = {}, .text = "exit\r", .wait = vtcontrol::SendWait::CommandFinished });
    h.host.handleSessionExit(session);
    REQUIRE(sent->result.has_value());
    REQUIRE_FALSE(sent->result->has_value());
    CHECK(sent->result->error().code == ControlErrorCode::NotFound);
    CHECK(sent->result->error().message.contains("closed"));
}

TEST_CASE("sinkClosed drops a sink's subscriptions and waiters", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);
    h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007make\r\n\033]133;C\007");
    auto const waiting = callLater<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
    h.context.sink.deliveries.clear();

    h.service.sinkClosed(h.context.sink);
    h.terminal(session).writeToScreen("\033]133;D;0\007\a");
    h.drain();
    CHECK(h.context.sink.deliveries.empty());
    CHECK_FALSE(waiting->result.has_value());
}

TEST_CASE("a connection's subscriptions and waits are capped, and freed as it closes",
          "[vthost][control][limits]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();

    SECTION("subscriptions")
    {
        for ([[maybe_unused]] auto const index:
             std::views::iota(std::size_t { 0 }, vthost::control::DefaultMaxSubscriptionsPerConnection))
            std::ignore = subscribe(h);
        auto const refused =
            callSync<vtcontrol::SubscribeReply>(h.service, h.context, vtcontrol::SubscribeRequest {});
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == ControlErrorCode::LimitReached);

        // Another connection has a share of its own.
        auto other = FakeCallContext {};
        CHECK(callSync<vtcontrol::SubscribeReply>(h.service, other, vtcontrol::SubscribeRequest {})
                  .has_value());
        h.service.sinkClosed(other.sink);

        h.service.sinkClosed(h.context.sink);
        CHECK(callSync<vtcontrol::SubscribeReply>(h.service, h.context, vtcontrol::SubscribeRequest {})
                  .has_value());
    }

    SECTION("waits")
    {
        // A command runs: every wait below is pending until it ends.
        h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007make\r\n\033]133;C\007");
        auto pending = 0;
        for ([[maybe_unused]] auto const index:
             std::views::iota(std::size_t { 0 }, vthost::control::DefaultMaxWaitsPerConnection))
            h.service.handle(h.context, vtcontrol::WaitRequest {}, [&](auto) { ++pending; });
        CHECK(pending == 0);

        auto const block = callSync<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});
        REQUIRE_FALSE(block.has_value());
        CHECK(block.error().code == ControlErrorCode::LimitReached);

        // A send that cannot wait types nothing.
        auto const refused = callSync<vtcontrol::SendReply>(
            h.service,
            h.context,
            vtcontrol::SendRequest {
                .pane = {}, .text = "typed\n", .wait = vtcontrol::SendWait::CommandFinished });
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == ControlErrorCode::LimitReached);
        auto& tapped = dynamic_cast<vthost::TappingPty&>(h.terminal(session).device());
        CHECK(dynamic_cast<vtpty::MockPty&>(tapped.inner()).stdinBuffer().empty());

        // Closing the connection frees its share.
        h.service.sinkClosed(h.context.sink);
        auto answered = std::optional<std::expected<vtcontrol::WaitReply, ControlError>> {};
        h.service.handle(
            h.context, vtcontrol::WaitRequest {}, [&](auto reply) { answered = std::move(reply); });
        CHECK_FALSE(answered.has_value());
        h.terminal(session).writeToScreen("\033]133;D;0\007");
        h.drain();
        REQUIRE(answered.has_value());
        CHECK(answered->has_value());
        CHECK(pending == 0);
    }
}

TEST_CASE("client attach and detach are events", "[vthost][control][events]")
{
    auto h = ControlHarness {};
    std::ignore = subscribe(
        h, vtcontrol::SubscribeRequest { .kinds = { "client.attached", "client.detached" }, .pane = {} });
    h.service.clientAttached("7");
    h.service.clientDetached("7");
    REQUIRE(h.context.sink.deliveries.size() == 2);
    CHECK(delivered<vtcontrol::ClientAttachedEvent>(h.context.sink).at(0).client == "7");
    CHECK(delivered<vtcontrol::ClientDetachedEvent>(h.context.sink).at(0).client == "7");
}

TEST_CASE("a block finished on another thread reaches the subscriber on the loop",
          "[vthost][control][events][threading]")
{
    // The parser thread raises the finish; the host posts it, and only the loop thread -- this one -- touches
    // the subscriptions and the waiters.
    auto h = ControlHarness {};
    auto const session = h.openTab();
    std::ignore = subscribe(h);
    h.terminal(session).writeToScreen("\033]133;A\007$ \033]133;B\007make\r\n\033]133;C\007");
    auto const waiting = callLater<vtcontrol::WaitReply>(h.service, h.context, vtcontrol::WaitRequest {});

    auto& terminal = h.terminal(session);
    auto parser = std::thread { [&terminal] { terminal.writeToScreen("out\r\n\033]133;D;4\007"); } };
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 10 };
    while (!waiting->result && std::chrono::steady_clock::now() < deadline)
        std::ignore = h.loop.runOnce(std::chrono::milliseconds { 1 });
    parser.join();
    h.drain();

    REQUIRE(waiting->result.has_value());
    CHECK((*waiting->result)->block->exitCode == 4);
    CHECK(delivered<vtcontrol::BlockFinishedEvent>(h.context.sink).size() == 1);
}

namespace
{

/// Whether a test window offered Capability::WorkspaceSwitch.
enum class SwitchSupport : uint8_t
{
    Absent = 0,
    Offered,
};

/// An attached window that shows the workspaces it is given, can (or cannot) be asked to switch, and
/// records what it was asked.
class FakeWindow final: public vthost::SessionStreamEvents
{
  public:
    FakeWindow(std::uint64_t index, SwitchSupport support):
        _id { .endpoint = "native", .index = index }, _support { support }
    {
    }

    [[nodiscard]] vthost::ConnectionId connectionId() const override { return _id; }
    [[nodiscard]] bool canSwitch() const noexcept override { return _support == SwitchSupport::Offered; }
    [[nodiscard]] uint64_t selectedWorkspace() const noexcept override { return shown.value; }
    [[nodiscard]] bool followsDaemon() const noexcept override { return true; }
    void requestSwitch(vthost::proto::SwitchRequest const& request) override { asked.push_back(request); }

    vtworkspace::WorkspaceId shown {};
    std::vector<vthost::proto::SwitchRequest> asked;

  private:
    vthost::ConnectionId _id;
    SwitchSupport _support;
};

/// What a `workspace.switch` call answered with, once it has.
using SwitchAnswer = std::optional<std::expected<vtcontrol::SwitchWorkspaceReply, ControlError>>;

void callSwitch(ControlHarness& h, vtcontrol::SwitchWorkspaceRequest const& request, SwitchAnswer& answer)
{
    h.service.handle(
        h.context, request, [&answer](std::expected<vtcontrol::SwitchWorkspaceReply, ControlError> reply) {
            answer = std::move(reply);
        });
}

} // namespace

namespace
{
/// Answers every git look-up with one state.
struct FixedGitProbe final: vthost::IGitStatusProbe
{
    [[nodiscard]] std::optional<vthost::GitInfo> probe(std::filesystem::path const& /*cwd*/) const override
    {
        return answer;
    }
    vthost::GitInfo answer {};
};

/// Runs the git look-ups the host queued, and what their answers post, until none is left. The host's git
/// poll is armed once a directory is known, so the loop has a timer parked: each turn is scripted to time out
/// rather than drained until idle.
void settleGit(ControlHarness& h, core::async::testing::ManualExecutor& executor)
{
    do
    {
        executor.drain();
        h.source.pushTimeout();
        std::ignore = h.loop.runOnce(std::chrono::milliseconds { 0 });
    } while (executor.pending() > 0);
}

/// @return The one workspace workspace.list lists.
[[nodiscard]] vtcontrol::WorkspaceInfo listedWorkspace(ControlHarness& h)
{
    auto list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 1);
    return list->workspaces[0];
}
} // namespace

TEST_CASE("workspace.list states a workspace's git and its panes' last finished command",
          "[vthost][control][programstatus][git]")
{
    auto probe = FixedGitProbe {};
    probe.answer = vthost::GitInfo {
        .kind = vtbackend::GitHeadKind::Branch, .branch = "main", .ahead = 2, .behind = {}
    };
    auto executor = core::async::testing::ManualExecutor {};
    auto h = ControlHarness { vthost::WorkspaceGitServices { .probe = probe, .executor = executor } };
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]7;file:///r/a\033\\");
    h.terminal(session).writeToScreen(commandCycle("make deploy", "", 1));
    settleGit(h, executor);
    REQUIRE(h.host.gitInfoOf(h.host.workspaceId()).has_value());
    auto const listed = [&] {
        return listedWorkspace(h);
    };

    SECTION("with screen: the git state and how the last command ended")
    {
        h.context.granted =
            vtcontrol::ControlGrants::of({ vtcontrol::Permission::Read, vtcontrol::Permission::Screen });
        auto const workspace = listed();
        REQUIRE(workspace.git.has_value());
        CHECK(workspace.git->branch == "main");
        CHECK(workspace.git->kind == vtcontrol::GitHeadKind::Branch);
        CHECK(workspace.git->ahead == 2);
        CHECK_FALSE(workspace.git->behind.has_value());
        auto const& last = workspace.tabs.at(0).panes.at(0).lastFinished;
        REQUIRE(last.has_value());
        CHECK(last->exitCode == 1);
        CHECK(last->command == "make deploy");
        CHECK(last->startedAt.has_value());
        CHECK(last->durationMs.has_value());
    }

    SECTION("read alone: the git state, but no command")
    {
        h.context.granted = vtcontrol::ControlGrants::of({ vtcontrol::Permission::Read });
        auto const workspace = listed();
        CHECK(workspace.git.has_value());
        CHECK_FALSE(workspace.tabs.at(0).panes.at(0).lastFinished.has_value());
    }
}

TEST_CASE("workspace.list states the git state of a workspace no window follows", "[vthost][control][git]")
{
    auto probe = FixedGitProbe {};
    probe.answer = vthost::GitInfo {
        .kind = vtbackend::GitHeadKind::Branch, .branch = "main", .ahead = {}, .behind = {}
    };
    auto executor = core::async::testing::ManualExecutor {};
    auto h = ControlHarness { vthost::WorkspaceGitServices { .probe = probe, .executor = executor } };
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]7;file:///r/a\033\\");
    settleGit(h, executor);
    REQUIRE(listedWorkspace(h).git.has_value());
    CHECK(listedWorkspace(h).git->branch == "main");

    // The shell moves into another repository: with no window attached, the listing still follows it.
    probe.answer.branch = "feat/auth";
    h.terminal(session).writeToScreen("\033]7;file:///r/b\033\\");
    settleGit(h, executor);
    auto const moved = listedWorkspace(h);
    REQUIRE(moved.git.has_value());
    CHECK(moved.git->branch == "feat/auth");
}

TEST_CASE("workspace.list states no git where nothing is looked up", "[vthost][control][git]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    h.terminal(session).writeToScreen("\033]133;A\007$ ");
    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    CHECK_FALSE(list->workspaces.at(0).git.has_value());
    CHECK_FALSE(list->workspaces.at(0).tabs.at(0).panes.at(0).lastFinished.has_value());
}

TEST_CASE("workspace.list reports a workspace's visibility, clients and native id",
          "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const workspace = h.host.workspaceId();
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    h.host.noteClientAttached(&window);

    auto list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 1);
    CHECK(list->workspaces[0].native == std::to_string(workspace.value));
    CHECK(list->workspaces[0].visibility == "hidden");
    CHECK(list->workspaces[0].clients == 0);

    window.shown = workspace;
    list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    CHECK(list->workspaces[0].visibility == "shown");
    CHECK(list->workspaces[0].clients == 1);

    window.shown = {};
    list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    CHECK(list->workspaces[0].visibility == "hidden");
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("workspace.list reports hidden for an unselected workspace", "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const selected = h.host.workspaceId();
    auto const* other = h.host.createWorkspace();
    REQUIRE(other != nullptr);
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    window.shown = selected;
    h.host.noteClientAttached(&window);

    auto const list = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});

    REQUIRE(list.has_value());
    REQUIRE(list->workspaces.size() == 2);
    for (auto const& info: list->workspaces)
        if (info.native == std::to_string(selected.value))
            CHECK(info.visibility == "shown");
        else
        {
            CHECK(info.visibility == "hidden");
            CHECK(info.clients == 0);
        }
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("workspace.switch asks one window and relays its answer", "[vthost][control][switch]")
{
    using vthost::proto::SwitchOutcome;
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    window.shown = h.host.workspaceId();
    h.host.noteClientAttached(&window);
    auto answer = SwitchAnswer {};

    callSwitch(h, { .toName = "admin", .toWorkspace = "build" }, answer);
    REQUIRE(window.asked.size() == 1);
    CHECK(window.asked.front().target.kind == vthost::proto::SwitchDaemonKind::Name);
    CHECK(window.asked.front().target.daemon == "admin");
    CHECK(window.asked.front().target.workspace == "build");
    CHECK(window.asked.front().workspace == h.host.workspaceId().value);
    CHECK_FALSE(answer.has_value());

    h.host.completeSwitch({ .endpoint = "native", .index = 1 },
                          { .request = window.asked.front().request, .outcome = SwitchOutcome::Switched });
    REQUIRE(answer.has_value());
    REQUIRE(answer->has_value());
    CHECK((*answer)->outcome == "switched");

    // Every outcome has its name; a host target is read as one.
    struct Row
    {
        SwitchOutcome outcome;
        std::string_view name;
    };
    for (auto const& [outcome, name]: {
             Row { SwitchOutcome::FocusedExisting, "focused" },
             Row { SwitchOutcome::PickerShown, "picker" },
             Row { SwitchOutcome::Refused, "refused" },
             Row { SwitchOutcome::Failed, "failed" },
         })
    {
        answer.reset();
        callSwitch(h, { .toHost = "ssh://me@box" }, answer);
        REQUIRE(window.asked.back().target.kind == vthost::proto::SwitchDaemonKind::Host);
        CHECK(window.asked.back().target.daemon == "ssh://me@box");
        h.host.completeSwitch(
            { .endpoint = "native", .index = 1 },
            { .request = window.asked.back().request, .outcome = outcome, .detail = "why" });
        REQUIRE(answer.has_value());
        REQUIRE(answer->has_value());
        CHECK((*answer)->outcome == name);
        CHECK((*answer)->detail == "why");
    }
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("workspace.switch fails for a window that did not offer the capability",
          "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto window = FakeWindow { 1, SwitchSupport::Absent };
    window.shown = h.host.workspaceId();
    h.host.noteClientAttached(&window);
    auto answer = SwitchAnswer {};

    callSwitch(h, { .toName = "admin" }, answer);

    REQUIRE(answer.has_value());
    REQUIRE(answer->has_value());
    CHECK((*answer)->outcome == "failed");
    CHECK((*answer)->detail == "the window cannot switch (client too old)");
    CHECK(window.asked.empty());
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("workspace.switch errors: no window, both targets, an unknown workspace",
          "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto answer = SwitchAnswer {};

    SECTION("no window is attached")
    {
        callSwitch(h, { .toName = "admin" }, answer);
        REQUIRE(answer.has_value());
        REQUIRE_FALSE(answer->has_value());
        CHECK((*answer).error().code == ControlErrorCode::NotFound);
        CHECK((*answer).error().message == "no window is attached");
    }
    SECTION("a label and a host together are a bad request")
    {
        callSwitch(h, { .toName = "admin", .toHost = "box" }, answer);
        REQUIRE(answer.has_value());
        REQUIRE_FALSE(answer->has_value());
        CHECK((*answer).error().code == ControlErrorCode::BadRequest);
    }
    SECTION("an unknown workspace is not found")
    {
        callSwitch(h, { .workspace = "nope", .toName = "admin" }, answer);
        REQUIRE(answer.has_value());
        REQUIRE_FALSE(answer->has_value());
        CHECK((*answer).error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("switch without a workspace asks the raise holder", "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const workspace = h.host.workspaceId();
    auto first = FakeWindow { 1, SwitchSupport::Offered };
    auto second = FakeWindow { 2, SwitchSupport::Offered };
    first.shown = workspace;
    second.shown = workspace;
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);
    h.host.noteFocus(first, vthost::proto::WindowFocus::Focused);
    auto answer = SwitchAnswer {};

    callSwitch(h, { .toName = "admin" }, answer);

    CHECK(first.asked.size() == 1);
    CHECK(second.asked.empty());
    CHECK(first.asked.front().workspace == workspace.value);
    h.host.noteClientDetached(&first, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&second, vthost::DetachKind::Dropped);
}

TEST_CASE("switch from a pane asks the window selecting the caller's workspace", "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    auto const callers = h.host.workspaceId();
    auto const* other = h.host.createWorkspace();
    REQUIRE(other != nullptr);
    auto selectsCallers = FakeWindow { 1, SwitchSupport::Offered };
    auto selectsOther = FakeWindow { 2, SwitchSupport::Offered };
    selectsCallers.shown = callers;
    selectsOther.shown = other->id();
    h.host.noteClientAttached(&selectsCallers);
    h.host.noteClientAttached(&selectsOther);
    // The window that selects another workspace was focused last, so only the caller's pane decides.
    h.host.noteFocus(selectsOther, vthost::proto::WindowFocus::Focused);
    h.context.callerPane = h.paneId(session);
    auto answer = SwitchAnswer {};

    callSwitch(h, { .toName = "admin" }, answer);

    CHECK(selectsCallers.asked.size() == 1);
    CHECK(selectsOther.asked.empty());
    h.host.noteClientDetached(&selectsCallers, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&selectsOther, vthost::DetachKind::Dropped);
}

TEST_CASE("switch naming a workspace nobody selects is NotFound", "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const* other = h.host.createWorkspace();
    REQUIRE(other != nullptr);
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    window.shown = h.host.workspaceId();
    h.host.noteClientAttached(&window);
    auto answer = SwitchAnswer {};

    callSwitch(h,
               { .workspace = vtcontrol::toString(vtcontrol::ObjectRef {
                     .kind = vtcontrol::ObjectKind::Workspace,
                     .uuid = h.host.objects().uuidOf(other->id()).value_or(vtcontrol::Uuid {}) }),
                 .toName = "admin" },
               answer);

    REQUIRE(answer.has_value());
    REQUIRE_FALSE(answer->has_value());
    CHECK((*answer).error().code == ControlErrorCode::NotFound);
    CHECK((*answer).error().message.starts_with("no window selects workspace"));
    CHECK(window.asked.empty());
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("switch naming a workspace two windows select asks the one focused last",
          "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto const workspace = h.host.workspaceId();
    auto first = FakeWindow { 1, SwitchSupport::Offered };
    auto second = FakeWindow { 2, SwitchSupport::Offered };
    first.shown = workspace;
    second.shown = workspace;
    h.host.noteClientAttached(&first);
    h.host.noteClientAttached(&second);
    h.host.noteFocus(second, vthost::proto::WindowFocus::Focused);
    h.host.noteFocus(first, vthost::proto::WindowFocus::Focused);
    auto answer = SwitchAnswer {};
    auto const named = vtcontrol::toString(
        vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Workspace,
                               .uuid = h.host.objects().uuidOf(workspace).value_or(vtcontrol::Uuid {}) });

    callSwitch(h, { .workspace = named, .toName = "admin" }, answer);

    CHECK(first.asked.size() == 1);
    CHECK(second.asked.empty());
    h.host.noteClientDetached(&first, vthost::DetachKind::Dropped);
    h.host.noteClientDetached(&second, vthost::DetachKind::Dropped);
}

TEST_CASE("switch from a pane whose workspace nobody selects asks the raise holder",
          "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    auto const session = h.openTab();
    auto const* other = h.host.createWorkspace();
    REQUIRE(other != nullptr);
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    window.shown = other->id(); // the caller's own workspace is selected by nobody
    h.host.noteClientAttached(&window);
    h.context.callerPane = h.paneId(session);
    auto answer = SwitchAnswer {};

    callSwitch(h, { .toName = "admin" }, answer);

    CHECK(window.asked.size() == 1);
    CHECK(window.asked.front().workspace == other->id().value);
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

TEST_CASE("workspace.switch drops the answer of a connection that closed", "[vthost][control][switch]")
{
    auto h = ControlHarness {};
    std::ignore = h.openTab();
    auto window = FakeWindow { 1, SwitchSupport::Offered };
    window.shown = h.host.workspaceId();
    h.host.noteClientAttached(&window);
    auto answer = SwitchAnswer {};
    callSwitch(h, { .toName = "admin" }, answer);
    REQUIRE(window.asked.size() == 1);

    h.service.sinkClosed(h.context.events());
    h.host.completeSwitch({ .endpoint = "native", .index = 1 }, { .request = window.asked.front().request });

    CHECK_FALSE(answer.has_value());
    h.host.noteClientDetached(&window, vthost::DetachKind::Dropped);
}

namespace
{
/// A host whose daemon world is a fake holding the example extension's question open, and a control service
/// whose `extension.*` verbs reach it the only way the daemon wires them: through the host's
/// IDaemonExtensionControl.
struct ExtensionControlHarness
{
    ExtensionControlHarness()
    {
        world->pending = { vthost::DaemonExtensionRequest {
            .name = "example",
            .grantDigest = "9a1b",
            .title = "“example” wants to run in the background",
            .lines = { { "Module: example@/x.wasm", uint8_t { 0 } },
                       { "gh-auth (short, in repos): gh auth status", uint8_t { 1 } } } } };
        world->others = { vthost::DaemonExtensionListing { .name = "stats",
                                                           .state = vtcontrol::ExtensionState::Running,
                                                           .grantDigest = "77",
                                                           .pending = {},
                                                           .problem = {} } };
    }

    /// @return Every entry the daemon world journalled that records an answer.
    [[nodiscard]] std::vector<std::string> answers() const
    {
        auto recorded = std::vector<std::string> {};
        std::ranges::copy_if(*journal, std::back_inserter(recorded), [](std::string const& entry) {
            return entry.starts_with("answer");
        });
        return recorded;
    }

    /// Opens an agent pane of the example extension's, and turns the loop until it exists.
    /// @return Its session.
    [[nodiscard]] vtworkspace::SessionId openAgentPane()
    {
        std::ignore = loop.runUntilIdle(); // The registry's reconciliation, which the host posted.
        auto const directory = std::filesystem::temp_directory_path().string();
        auto const pane = host.ownedPanes().open(vthost::OwnedPaneSpawn {
            .extension = "example",
            .argv = { "claude" },
            .directory =
                std::make_shared<vtpty::DirectoryHandle const>(vtpty::DirectoryHandle::unbacked(directory)),
            .cwd = directory,
            .title = "run-1",
            .tag = "run-1" });
        REQUIRE(pane.has_value());
        std::ignore = loop.runUntilIdle();
        for (auto const session: host.sessionIds())
            if (auto const uuid = host.objects().uuidOf(session); uuid && vtcontrol::toString(*uuid) == *pane)
                return session;
        FAIL("the agent pane was not created");
        return {};
    }

    /// @return @p session's pane as a shell's `$CONTOUR_PANE` names it.
    [[nodiscard]] std::string paneRef(vtworkspace::SessionId session) const
    {
        return vtcontrol::toString(vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Pane,
                                                          .uuid = *host.objects().uuidOf(session) });
    }

    core::net::testing::ScriptedBackend source;
    core::platform::ManualClock
        steady {}; ///< The host's loop clock, which the re-ask interval is measured on.
    core::net::EventLoop loop { source, steady };
    core::platform::ManualWallClock wall {};
    std::shared_ptr<std::vector<std::string>> journal = std::make_shared<std::vector<std::string>>();
    std::shared_ptr<vthost::testing::FakeDaemonWorldHosting> world =
        std::make_shared<vthost::testing::FakeDaemonWorldHosting>(
            journal, [](std::function<void()> const& /*job*/) {});
    vthost::SessionHost host {
        loop,
        [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const&) {
            return std::make_unique<vtpty::MockPty>(size);
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig {
            .pumping = vthost::SessionPumping::Manual,
            .daemonWorld = [world = world](vthost::DaemonWorldEvents const& /*events*/,
                                           vthost::OwnerPost const& /*post*/,
                                           vthost::DaemonWorldWiring const& /*wiring*/) { return world; } }
    };
    ControlService service { host,
                             vthost::control::ControlServiceConfig { .version = "9.8.7",
                                                                     .socketPath = "/run/test.sock",
                                                                     .clock = wall,
                                                                     .extensions =
                                                                         host.daemonExtensionControl() } };
    FakeCallContext context;
};
} // namespace

TEST_CASE("extension.list shows each extension, and the pending one's question", "[vthost][control][consent]")
{
    auto h = ExtensionControlHarness {};
    auto const listed =
        callSync<vtcontrol::ExtensionListReply>(h.service, h.context, vtcontrol::ExtensionListRequest {});
    REQUIRE(listed.has_value());
    REQUIRE(listed->extensions.size() == 2);
    auto const& pending = listed->extensions[0];
    CHECK(pending.name == "example");
    CHECK(pending.state == "pending");
    CHECK(pending.grantDigest == "9a1b");
    REQUIRE(pending.question.has_value());
    CHECK(pending.question->title == "“example” wants to run in the background");
    REQUIRE(pending.question->lines.size() == 2);
    CHECK(pending.question->lines[1].text == "gh-auth (short, in repos): gh auth status");
    CHECK(pending.question->lines[1].weight == 1);
    CHECK(listed->extensions[1].name == "stats");
    CHECK(listed->extensions[1].state == "running");
    CHECK_FALSE(listed->extensions[1].question.has_value());
}

TEST_CASE("extension.grant asks the windows again and grants nothing", "[vthost][control][consent]")
{
    auto h = ExtensionControlHarness {};
    SECTION("a pending extension is asked of every window; none is attached here")
    {
        auto const granted = callSync<vtcontrol::ExtensionGrantReply>(
            h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "example" });
        REQUIRE(granted.has_value());
        CHECK(granted->asked);
        CHECK(granted->windows == 0);
        CHECK(h.world->pending.size() == 1);
    }
    SECTION("nothing pending is notPending")
    {
        auto const granted = callSync<vtcontrol::ExtensionGrantReply>(
            h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "stats" });
        REQUIRE_FALSE(granted.has_value());
        CHECK(granted.error().code == ControlErrorCode::NotPending);
        CHECK(granted.error().message.contains("stats"));
    }
}

TEST_CASE("extension.grant on a name that does not compose is notFound, as revoke and status are",
          "[vthost][control][consent]")
{
    auto h = ExtensionControlHarness {};
    auto const granted = callSync<vtcontrol::ExtensionGrantReply>(
        h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "nope" });
    REQUIRE_FALSE(granted.has_value());
    CHECK(granted.error().code == ControlErrorCode::NotFound);
    CHECK(granted.error().message.contains("nope"));
}

namespace
{
/// A window that proved the consent key: it shows every daemon extension's question it is sent.
class ConsentWindow final: public vthost::SessionStreamEvents
{
  public:
    [[nodiscard]] vthost::ConnectionId connectionId() const override
    {
        return { .endpoint = "native", .index = 7 };
    }

    [[nodiscard]] vthost::ConsentDelivery daemonExtensionRequested(
        vthost::proto::ExtensionPermissionRequest const& request, vthost::ConsentOffer /*offer*/) override
    {
        shown.push_back(request.name);
        return vthost::ConsentDelivery::Sent;
    }

    std::vector<std::string> shown; ///< The questions it was sent, in order.
};
} // namespace

TEST_CASE("extension.grant while the windows still show the question is limitReached",
          "[vthost][control][consent]")
{
    using namespace std::chrono_literals;
    auto h = ExtensionControlHarness {};
    auto window = ConsentWindow {};
    h.host.subscribeStream(&window);
    auto const grant = [&](std::string name) {
        return callSync<vtcontrol::ExtensionGrantReply>(
            h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = std::move(name) });
    };
    auto const asked = grant("example");
    REQUIRE(asked.has_value());
    CHECK(asked->windows == 1);

    // Again before the host's re-ask interval passed: refused, saying when, and no dialog pops.
    h.steady.advance(vthost::DefaultConsentReaskInterval - 1s);
    auto const early = grant("example");
    REQUIRE_FALSE(early.has_value());
    CHECK(early.error().code == ControlErrorCode::LimitReached);
    CHECK(early.error().message.contains("example"));
    CHECK(early.error().message.contains("1s"));
    CHECK(window.shown.size() == 1U);

    // A wall clock set back changes nothing: the interval is on the steady clock.
    h.wall.setNow(h.wall.now() - 1h);
    h.steady.advance(1s);
    REQUIRE(grant("example").has_value());
    CHECK(window.shown.size() == 2U);
    h.host.unsubscribeStream(&window);
}

TEST_CASE("a pane a daemon extension opened cannot grant or revoke any daemon extension",
          "[vthost][control][consent]")
{
    auto h = ExtensionControlHarness {};
    auto const agent = h.openAgentPane();
    auto* const shell = h.host.createTab();
    REQUIRE(shell != nullptr);
    auto const grant = [&] {
        return callSync<vtcontrol::ExtensionGrantReply>(
            h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "example" });
    };
    auto const revoke = [&] {
        return callSync<vtcontrol::ExtensionRevokeReply>(
            h.service, h.context, vtcontrol::ExtensionRevokeRequest { .name = "stats" });
    };

    SECTION("refused from the agent's pane, as its `$CONTOUR_PANE` names it")
    {
        h.context.callerPane = h.paneRef(agent);
        auto const granted = grant();
        REQUIRE_FALSE(granted.has_value());
        CHECK(granted.error().code == ControlErrorCode::Forbidden);
        auto const revoked = revoke();
        REQUIRE_FALSE(revoked.has_value());
        CHECK(revoked.error().code == ControlErrorCode::Forbidden);
        CHECK(std::ranges::find(*h.journal, std::string { "revoke stats" }) == h.journal->end());
    }
    SECTION("allowed from a pane no extension opened")
    {
        h.context.callerPane = h.paneRef(shell->rootPane()->session());
        CHECK(grant().has_value());
        CHECK(revoke().has_value());
    }
    SECTION("allowed with no caller pane")
    {
        h.context.callerPane.clear();
        CHECK(grant().has_value());
        CHECK(revoke().has_value());
    }
}

TEST_CASE("extension.revoke forgets the grant of a named extension", "[vthost][control][consent]")
{
    auto h = ExtensionControlHarness {};
    auto const revoked = callSync<vtcontrol::ExtensionRevokeReply>(
        h.service, h.context, vtcontrol::ExtensionRevokeRequest { .name = "stats" });
    REQUIRE(revoked.has_value());
    CHECK(revoked->revoked);
    CHECK(std::ranges::find(*h.journal, std::string { "revoke stats" }) != h.journal->end());

    auto const unknown = callSync<vtcontrol::ExtensionRevokeReply>(
        h.service, h.context, vtcontrol::ExtensionRevokeRequest { .name = "nope" });
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == ControlErrorCode::NotFound);
}

TEST_CASE("no extension.* verb records an answer", "[vthost][control][consent]")
{
    // The control socket is reachable from every pane: an answer is recorded only with a ConsentTicket, which
    // only a window's connection is given.
    auto h = ExtensionControlHarness {};
    std::ignore =
        callSync<vtcontrol::ExtensionListReply>(h.service, h.context, vtcontrol::ExtensionListRequest {});
    std::ignore = callSync<vtcontrol::ExtensionGrantReply>(
        h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "example" });
    std::ignore = callSync<vtcontrol::ExtensionGrantReply>(
        h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "stats" });
    std::ignore = callSync<vtcontrol::ExtensionRevokeReply>(
        h.service, h.context, vtcontrol::ExtensionRevokeRequest { .name = "example" });
    CHECK(h.answers().empty());
    CHECK(h.world->pending.size() == 1);
}

TEST_CASE("extension.status shows what an extension published of itself", "[vthost][control][summary]")
{
    auto h = ExtensionControlHarness {};
    auto const statusOf = [&](std::string name) {
        return callSync<vtcontrol::ExtensionStatusReply>(
            h.service, h.context, vtcontrol::ExtensionStatusRequest { .name = std::move(name) });
    };

    SECTION("a running one: its summary, and its detail whole at its largest as shown (128 KiB)")
    {
        // 16 KiB published, each byte a control character shown as `<U+XXXX>`: well within a reply.
        auto detail = std::string(std::size_t { 16 << 10 } * 8, 'x');
        detail[100] = '\n';
        h.world->statuses.emplace("stats",
                                  vthost::DaemonExtensionStatus { .state = vtcontrol::ExtensionState::Running,
                                                                  .summary = "agents 1/4",
                                                                  .detail = detail,
                                                                  .problem = {} });
        auto const status = statusOf("stats");
        REQUIRE(status.has_value());
        CHECK(status->name == "stats");
        CHECK(status->state == "running");
        CHECK(status->summary == "agents 1/4");
        CHECK(status->detail == detail);
        CHECK(status->problem.empty());
    }

    SECTION("one not running is stopped, its detail empty")
    {
        h.world->statuses.emplace("stats", vthost::DaemonExtensionStatus {});
        auto const status = statusOf("stats");
        REQUIRE(status.has_value());
        CHECK(status->state == "stopped");
        CHECK(status->summary.empty());
        CHECK(status->detail.empty());
    }

    SECTION("one that could not run is failed, and says why")
    {
        h.world->statuses.emplace(
            "stats",
            vthost::DaemonExtensionStatus { .state = vtcontrol::ExtensionState::Failed,
                                            .summary = {},
                                            .detail = {},
                                            .problem = "daemon.extensions.stats: its module does not load" });
        auto const status = statusOf("stats");
        REQUIRE(status.has_value());
        CHECK(status->state == "failed");
        CHECK(status->problem == "daemon.extensions.stats: its module does not load");
    }

    SECTION("one disabled after repeated faults names its last fault")
    {
        h.world->statuses.emplace(
            "stats",
            vthost::DaemonExtensionStatus { .state = vtcontrol::ExtensionState::Disabled,
                                            .summary = {},
                                            .detail = {},
                                            .problem = {},
                                            .lastFault = "extension trapped" });
        auto const status = statusOf("stats");
        REQUIRE(status.has_value());
        CHECK(status->state == "disabled");
        CHECK(status->lastFault == "extension trapped");
        CHECK(status->problem.empty());
    }

    SECTION("an unknown name is not found")
    {
        auto const status = statusOf("nope");
        REQUIRE_FALSE(status.has_value());
        CHECK(status.error().code == ControlErrorCode::NotFound);
    }
}

TEST_CASE("without daemon-world hosting every extension.* verb is unsupported", "[vthost][control][consent]")
{
    auto h = ControlHarness {};
    CHECK(h.host.daemonExtensionControl() == nullptr);
    CHECK(callSync<vtcontrol::ExtensionListReply>(h.service, h.context, vtcontrol::ExtensionListRequest {})
              .error()
              .code
          == ControlErrorCode::Unsupported);
    CHECK(callSync<vtcontrol::ExtensionGrantReply>(
              h.service, h.context, vtcontrol::ExtensionGrantRequest { .name = "example" })
              .error()
              .code
          == ControlErrorCode::Unsupported);
    CHECK(callSync<vtcontrol::ExtensionRevokeReply>(
              h.service, h.context, vtcontrol::ExtensionRevokeRequest { .name = "example" })
              .error()
              .code
          == ControlErrorCode::Unsupported);
    CHECK(callSync<vtcontrol::ExtensionStatusReply>(
              h.service, h.context, vtcontrol::ExtensionStatusRequest { .name = "example" })
              .error()
              .code
          == ControlErrorCode::Unsupported);
}

// {{{ Served panes

static_assert(vthost::control::paneUseOf<vtcontrol::SendRequest>() == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::CaptureRequest>() == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::BlockListRequest>() == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::BlockReadRequest>() == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::WaitRequest>() == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::ReportStatusRequest>()
              == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::ClearStatusRequest>()
              == vthost::control::PaneUse::Content);
static_assert(vthost::control::paneUseOf<vtcontrol::ClosePaneRequest>() == vthost::control::PaneUse::Address);
static_assert(vthost::control::paneUseOf<vtcontrol::MovePaneRequest>() == vthost::control::PaneUse::Address);

namespace
{

/// The error a call answered with, which it must answer at once with one.
template <typename Reply, typename Request>
[[nodiscard]] ControlError refusalOf(ControlHarness& h, Request const& request)
{
    auto const reply = callSync<Reply>(h.service, h.context, request);
    REQUIRE_FALSE(reply.has_value());
    return reply.error();
}

/// @return Whether @p error is the refusal of a served pane, naming the fake extension.
[[nodiscard]] bool refusesServed(ControlError const& error)
{
    return error.code == ControlErrorCode::Forbidden && error.message.contains("extension 'stub'");
}

} // namespace

TEST_CASE("the control API cannot read or drive a served pane", "[vthost][control][served]")
{
    auto h = ControlHarness {};
    auto const shell = h.openTab();
    auto const opened = vthost::testing::openServedTab(h.host);
    REQUIRE(opened.has_value());
    auto const served = h.paneId(*opened);

    CHECK(refusesServed(
        refusalOf<vtcontrol::SendReply>(h, vtcontrol::SendRequest { .pane = served, .text = "x" })));
    CHECK(refusesServed(refusalOf<vtcontrol::SendReply>(
        h,
        vtcontrol::SendRequest {
            .pane = served, .text = "x\r", .wait = vtcontrol::SendWait::CommandFinished })));
    CHECK(refusesServed(refusalOf<vtcontrol::CaptureReply>(h, vtcontrol::CaptureRequest { .pane = served })));
    CHECK(refusesServed(
        refusalOf<vtcontrol::BlockListReply>(h, vtcontrol::BlockListRequest { .pane = served })));
    CHECK(refusesServed(
        refusalOf<vtcontrol::BlockReadReply>(h, vtcontrol::BlockReadRequest { .pane = served })));
    CHECK(refusesServed(refusalOf<vtcontrol::WaitReply>(h, vtcontrol::WaitRequest { .pane = served })));

    // A shell pane beside it is read and driven as ever.
    CHECK(callSync<vtcontrol::CaptureReply>(
              h.service, h.context, vtcontrol::CaptureRequest { .pane = h.paneId(shell) })
              .has_value());
    CHECK(callSync<vtcontrol::SendReply>(
              h.service, h.context, vtcontrol::SendRequest { .pane = h.paneId(shell), .text = "ls\r" })
              .has_value());
}

TEST_CASE("every name of the served-content table is a method of the catalog", "[vthost][control][served]")
{
    // The table is the one source: a name that matches no method would protect nothing, silently.
    auto const content = std::apply(
        [](auto const&... method) {
            return (0 + ...
                    + (vthost::control::paneUseOf<typename std::remove_cvref_t<decltype(method)>::Request>()
                               == vthost::control::PaneUse::Content
                           ? 1
                           : 0));
        },
        vtcontrol::Methods);
    CHECK(std::cmp_equal(content, vthost::control::ServedPaneContentMethods.size()));
}

TEST_CASE("pane status cannot be reported on a served pane", "[vthost][control][served]")
{
    auto h = ControlHarness {};
    auto const opened = vthost::testing::openServedTab(h.host);
    REQUIRE(opened.has_value());
    auto const served = h.paneId(*opened);
    CHECK(refusesServed(refusalOf<vtcontrol::EmptyReply>(
        h, vtcontrol::ReportStatusRequest { .pane = served, .integration = "agent", .state = "working" })));
    CHECK(refusesServed(refusalOf<vtcontrol::EmptyReply>(
        h, vtcontrol::ClearStatusRequest { .pane = served, .integration = "agent" })));
}

TEST_CASE("the control API cannot restructure a served tab, but lists and closes it",
          "[vthost][control][served]")
{
    auto h = ControlHarness {};
    auto const shell = h.openTab();
    auto const opened = vthost::testing::openServedTab(h.host);
    REQUIRE(opened.has_value());
    auto const served = h.paneId(*opened);
    auto const servedTab = std::get<1>(h.host.model().findSessionLeaf(*opened));
    REQUIRE(servedTab != nullptr);
    auto const servedTabId = vtcontrol::toString(vtcontrol::ObjectRef {
        .kind = vtcontrol::ObjectKind::Tab, .uuid = *h.host.objects().uuidOf(servedTab->id()) });
    auto const sessions = h.host.sessionCount();

    auto const shellTab = std::get<1>(h.host.model().findSessionLeaf(shell));
    REQUIRE(shellTab != nullptr);
    auto const shellTabId = vtcontrol::toString(vtcontrol::ObjectRef {
        .kind = vtcontrol::ObjectKind::Tab, .uuid = *h.host.objects().uuidOf(shellTab->id()) });

    auto const split = refusalOf<vtcontrol::SplitReply>(h, vtcontrol::SplitRequest { .pane = served });
    CHECK(refusesServed(split));
    CHECK(split.message.contains("cannot be split"));
    // Each refusal names the pane that is served: the moved one, or the tab it would enter.
    auto const out = refusalOf<vtcontrol::MovePaneReply>(
        h,
        vtcontrol::MovePaneRequest {
            .pane = served, .to = vtcontrol::PaneDestination::Tab, .toTab = shellTabId });
    CHECK(refusesServed(out));
    CHECK(out.message.contains(std::format("pane '{}' is served", served)));
    auto const into = refusalOf<vtcontrol::MovePaneReply>(
        h,
        vtcontrol::MovePaneRequest {
            .pane = h.paneId(shell), .to = vtcontrol::PaneDestination::Tab, .toTab = servedTabId });
    CHECK(refusesServed(into));
    CHECK(into.message.contains("the target tab is served"));
    CHECK(h.host.sessionCount() == sessions);
    CHECK(servedTab->paneCount() == 1);
    CHECK(std::get<1>(h.host.model().findSessionLeaf(*opened)) == servedTab);

    // Listed like any pane.
    auto const listed = callSync<vtcontrol::ListReply>(h.service, h.context, vtcontrol::ListRequest {});
    REQUIRE(listed.has_value());
    auto const lists = [&](std::string const& pane) {
        return std::ranges::any_of(listed->workspaces, [&](auto const& workspace) {
            return std::ranges::any_of(workspace.tabs, [&](auto const& tab) {
                return std::ranges::any_of(tab.panes,
                                           [&](auto const& listedPane) { return listedPane.id == pane; });
            });
        });
    };
    CHECK(lists(served));

    // Its one pane moved to a new workspace takes the whole tab along: it stays whole.
    auto const moved = callSync<vtcontrol::MovePaneReply>(
        h.service,
        h.context,
        vtcontrol::MovePaneRequest { .pane = served, .to = vtcontrol::PaneDestination::NewWorkspace });
    REQUIRE(moved.has_value());
    CHECK(std::get<1>(h.host.model().findSessionLeaf(*opened)) == servedTab);
    CHECK(h.host.servedBy(*opened) != nullptr);

    // And closed like any pane.
    REQUIRE(
        callSync<vtcontrol::EmptyReply>(h.service, h.context, vtcontrol::ClosePaneRequest { .pane = served })
            .has_value());
    CHECK(h.host.servedBy(*opened) == nullptr);
    CHECK(h.host.sessionCount() == sessions - 1);
}

TEST_CASE("an extension's control call cannot drive a served pane either",
          "[vthost][control][served][extension][threading]")
{
    using namespace std::chrono_literals;
    auto source = core::net::testing::ScriptedBackend {};
    auto loop = core::net::EventLoop { source };
    auto wall = core::platform::ManualWallClock {};
    auto const extensions = std::make_shared<vthost::testing::FakeExtensionHosting>();
    auto host = vthost::SessionHost {
        loop,
        [](vtbackend::PageSize size, std::optional<vtpty::Process::ExecInfo> const& /*spawn*/) {
            return std::make_unique<vtpty::MockPty>(size);
        },
        vtbackend::Settings {},
        core::defaultEnvironment(),
        vthost::SessionHostConfig { .pumping = vthost::SessionPumping::Manual,
                                    .extensions = extensions,
                                    .uuids = std::make_shared<vtcontrol::testing::SequentialUuidSource>() }
    };
    auto const service = ControlService {
        host, vthost::control::ControlServiceConfig { .version = "1", .socketPath = "", .clock = wall }
    };
    REQUIRE(host.createTab() != nullptr);
    REQUIRE_FALSE(extensions->sessions.empty());
    // The status-line extensions of the shell pane, which the host hands a callControl hook.
    auto const& statusLine = *extensions->sessions.front();
    auto const opened = vthost::testing::openServedTab(host);
    REQUIRE(opened.has_value());
    auto const served = vtcontrol::toString(vtcontrol::ObjectRef { .kind = vtcontrol::ObjectKind::Pane,
                                                                   .uuid = *host.objects().uuidOf(*opened) });

    auto reply = std::optional<std::expected<std::string, ControlError>> {};
    auto done = std::atomic<bool> { false };
    auto worker = std::thread { [&] {
        reply = statusLine.callControl("pane.send",
                                       std::format(R"({{"pane":"{}","text":"x"}})", served),
                                       vtcontrol::ControlGrants::all(),
                                       10s);
        done.store(true, std::memory_order_release);
    } };
    while (!done.load(std::memory_order_acquire))
        std::ignore = loop.runOnce(1ms);
    worker.join();

    REQUIRE(reply.has_value());
    REQUIRE_FALSE(reply->has_value());
    CHECK(refusesServed(reply->error()));
}

// }}}
