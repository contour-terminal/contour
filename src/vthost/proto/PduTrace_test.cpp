// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <vthost/proto/Pdu.hpp>
#include <vthost/proto/PduTrace.hpp>
#include <vthost/testing/PduExamples.hpp>

using namespace vthost::proto;
using namespace std::string_view_literals;

using vthost::testing::everyAlternative;

TEST_CASE("typeOf maps every alternative onto its catalog tag", "[vthost][proto]")
{
    // The sweep is only meaningful if it really covers the variant; TraceTable's static_assert
    // guards the table, this guards the fixture.
    auto const examples = everyAlternative();
    REQUIRE(examples.size() == std::variant_size_v<DecodedPdu>);

    for (auto const& [expected, pdu]: examples)
        CHECK(typeOf(pdu) == expected);
}

TEST_CASE("every PDU type has a distinct trace name", "[vthost][proto]")
{
    auto names = std::vector<std::string_view> {};
    for (auto const& [tag, pdu]: everyAlternative())
    {
        auto const name = toString(tag);
        CHECK(name != "Unknown"sv);
        names.push_back(name);
    }

    std::ranges::sort(names);
    CHECK(std::ranges::adjacent_find(names) == names.end());
}

TEST_CASE("an off-catalog PDU type renders as Unknown", "[vthost][proto]")
{
    CHECK(toString(static_cast<PduType>(200)) == "Unknown"sv);
}

TEST_CASE("nameOfIdent names a catalog tag, and numbers any other ident", "[vthost][proto]")
{
    for (auto const& [tag, pdu]: everyAlternative())
        if (tag != PduType::Invalid)
            CHECK(nameOfIdent(std::to_underlying(tag)) == toString(tag));
    CHECK(nameOfIdent(0) == "0");
    CHECK(nameOfIdent(200) == "200");
    CHECK(nameOfIdent(uint64_t { 1 } << 40) == "1099511627776");
}

TEST_CASE("summarize renders each PDU's identifying fields", "[vthost][proto]")
{
    auto const summaryOf = [](PduType wanted) {
        for (auto const& [tag, pdu]: everyAlternative())
            if (tag == wanted)
                return summarize(pdu);
        return std::string { "<missing>" };
    };

    SECTION("Delta reports its cursor and its batch sizes")
    {
        auto const text = summaryOf(PduType::Delta);
        CHECK(text.contains("session=7"));
        CHECK(text.contains("gen=3"));
        CHECK(text.contains("seq=98"));
        CHECK(text.contains("lines=1"));
        CHECK(text.contains("blocks=1"));
        CHECK(text.contains("retired=1"));
    }

    SECTION("Input reports a byte count")
    {
        auto const text = summaryOf(PduType::Input);
        CHECK(text.contains("session=4"));
        CHECK(text.contains("bytes=3"));
    }

    SECTION("LayoutState reports its workspace and tab count")
    {
        auto const text = summaryOf(PduType::LayoutState);
        CHECK(text.contains("workspace=1"));
        CHECK(text.contains("tabs=2"));
    }

    SECTION("ImageData reports the pixel geometry and payload size")
    {
        auto const text = summaryOf(PduType::ImageData);
        CHECK(text.contains("image=9"));
        CHECK(text.contains("32x16px"));
        CHECK(text.contains("bytes=64"));
    }

    SECTION("each session event names its session and sizes its payload")
    {
        // The kind is the PDU's own name now, so there is no kind field left to render -- and the
        // payloads stay sizes, since a notification body and a clipboard write are user content.
        CHECK(summaryOf(PduType::SessionBell).contains("session=4"));
        CHECK(summaryOf(PduType::SessionNotify).contains("title=12ch"));
        CHECK(summaryOf(PduType::SessionNotify).contains("body=11ch"));
        CHECK(summaryOf(PduType::SessionClipboard).contains("selection=c"));
        CHECK(summaryOf(PduType::SessionClipboard).contains("data=17ch"));
    }

    SECTION("SessionState sizes the tab name, never transcribing it")
    {
        auto state = SessionState {};
        state.programTabTitle = "secret";
        auto const text = summarize(DecodedPdu { state });
        CHECK(text.contains("tabname=6ch"));
        CHECK_FALSE(text.contains("secret"));
    }

    SECTION("Invalid carries the peer's raw ident")
    {
        CHECK(summaryOf(PduType::Invalid).contains("ident=250"));
    }

    SECTION("payloadless PDUs summarize to nothing")
    {
        CHECK(summaryOf(PduType::PanesReprojected).empty());
    }

    SECTION("PerformOperation names its session and operation and sizes its text")
    {
        CHECK(summaryOf(PduType::PerformOperation) == "session=4 operation=3 text=18B row=0@0");
    }

    SECTION("CreateTab names the workspace it targets")
    {
        // Not payloadless any more: it carries the session whose workspace the tab belongs in, and a
        // trace that omitted it could not tell two workspaces' tab requests apart.
        CHECK(summaryOf(PduType::CreateTab) == "session=4 profile=\"work\"");
    }
}

TEST_CASE("the PDU trace never reveals payload contents", "[vthost][proto]")
{
    // A trace of a busy session must not become a transcript. This is the regression test for
    // that rule; it is cheap, and it is the one property a careless new TraceTable row breaks.
    for (auto const& [tag, pdu]: everyAlternative())
    {
        auto const text = summarize(pdu);
        INFO("PDU: " << toString(tag));
        CHECK_FALSE(text.contains("s3cr3t"));            // the ClientHello preshared token
        CHECK_FALSE(text.contains("secret-delimiters")); // the ClientHello session settings
        CHECK_FALSE(text.contains("hi!"));               // Input keystrokes
        CHECK_FALSE(text.contains("secret-project"));    // the window title
        CHECK_FALSE(text.contains("/home/user/secret")); // the OSC 7 working directory
        // NOT the bare word "body": SessionNotify's own summary names a field that way, so a
        // sentinel has to be one no field NAME can match.
        CHECK_FALSE(text.contains("secret-title"));       // a desktop notification's title
        CHECK_FALSE(text.contains("secret-body"));        // a desktop notification's body
        CHECK_FALSE(text.contains("secret-command"));     // a command line a shell reported
        CHECK_FALSE(text.contains("secret-dir"));         // the directory it ran in
        CHECK_FALSE(text.contains("secret-screen-text")); // what a client asked the host to write
        // The daemon's machine id and host name: they say which machine a session runs on.
        CHECK_FALSE(text.contains("secret-machine-id"));
        CHECK_FALSE(text.contains("secret-host"));
        // A workspace's name and the branch its repository is on: the user's words.
        CHECK_FALSE(text.contains("secret-label"));
        CHECK_FALSE(text.contains("secret-branch"));
    }

    // The token's PRESENCE is still reported — that is what makes an auth failure diagnosable, and
    // the same holds for the settings block: "did this client state a preference?" is the question a
    // session that emulated unexpectedly needs answered.
    CHECK(summarize(DecodedPdu { ClientHello { .token = "s3cr3t" } }).contains("token=yes"));
    CHECK(summarize(DecodedPdu { ClientHello {} }).contains("token=no"));
    CHECK(summarize(DecodedPdu { ClientHello { .sessionSettings = WireSessionSettings {} } })
              .contains("settings=yes"));
    CHECK(summarize(DecodedPdu { ClientHello {} }).contains("settings=no"));
}

TEST_CASE("the hellos trace their ranges and capabilities", "[vthost][proto][negotiation]")
{
    CHECK(summarize(DecodedPdu {
              ClientHello { .versions = { 4, 6 }, .capabilities = { .idents = { 1, 4711 } }, .token = "t" } })
          == "versions=4-6 caps=1,4711 token=yes settings=no role=attach area=none "
             "intent=default workspace=0 profile=\"\"");
    CHECK(summarize(DecodedPdu { ClientHello {} })
          == "versions=5-5 caps=none token=no settings=no role=attach area=none intent=default "
             "workspace=0 profile=\"\"");
    CHECK(summarize(DecodedPdu { ClientHello { .attachIntent = { .kind = AttachIntentKind::NewWorkspace },
                                               .profileName = "main" } })
              .ends_with("intent=new-workspace workspace=0 profile=\"main\""));
    CHECK(summarize(DecodedPdu { ClientHello {
                        .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 7 } } })
              .contains("intent=select workspace=7"));
    CHECK(summarize(DecodedPdu { ClientHello {
                        .attachIntent = { .kind = AttachIntentKind::Resume, .workspace = 7 } } })
              .contains("intent=resume workspace=7"));
    CHECK(summarize(DecodedPdu { ClientHello { .role = ConnectionRole::Control } }).contains("role=control"));
    CHECK(summarize(DecodedPdu { ServerHello {
              .agreedVersion = 4, .capabilities = { .idents = { 1 } }, .machineId = "m", .hostname = "h" } })
          == "layout=negotiating agreed=4 versions=5-5 caps=1 release=unknown selected=0 "
             "instance=0000000000000000 restored=0/0");
    CHECK(summarize(DecodedPdu { ServerHello { .agreedVersion = 4, .selectedWorkspace = 3 } })
              .contains("selected=3"));
    CHECK(summarize(DecodedPdu { ServerHello { .agreedVersion = 4, .daemonInstance = 0xC0FFEE } })
              .contains("instance=0000000000c0ffee"));
    CHECK(summarize(
              DecodedPdu { ServerHello { .agreedVersion = 4, .restoredWorkspaces = 2, .restoredTabs = 7 } })
              .ends_with("restored=2/7"));
    CHECK(summarize(DecodedPdu { ServerHello { .agreedVersion = 4, .releaseVersion = "0.8.1" } })
              .contains("release=0.8.1"));
    CHECK(summarize(DecodedPdu { ServerHello { .layout = HelloLayout::VersionAlone, .codecVersion = 3 } })
          == "layout=version-alone version=3");
    CHECK(summarize(DecodedPdu { Unsupported { .refusedSerial = 9, .ident = 200 } })
          == "refused=9 ident=200");
}

TEST_CASE("the trace names OpenFirstTab, and shows a launch hello's capability and intent legibly",
          "[vthost][proto][launch-first-tab]")
{
    CHECK(toString(PduType::OpenFirstTab) == "OpenFirstTab");
    CHECK(summarize(DecodedPdu { OpenFirstTab { .workspace = 4 } }) == "workspace=4");
    CHECK(summarize(DecodedPdu { ClientHello {
                        .capabilities = { .idents = { std::to_underlying(Capability::LaunchFirstTab) } },
                        .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 4 } } })
              .contains("caps=31 "));
}

TEST_CASE("the upgrade PDUs are named and summarized", "[vthost][proto][upgrade]")
{
    CHECK(toString(PduType::UpgradeDaemon) == "UpgradeDaemon");
    CHECK(toString(PduType::UpgradeDaemonReply) == "UpgradeDaemonReply");
    CHECK(toString(PduType::DaemonUpgrading) == "DaemonUpgrading");
    CHECK(summarize(DecodedPdu { UpgradeDaemon { .imageId = "0.9.0-a" } }) == "image=\"0.9.0-a\"");
    CHECK(summarize(DecodedPdu { UpgradeDaemonReply { .result = 2, .detail = "no" } })
          == "result=2 detail=\"no\"");
    CHECK(summarize(DecodedPdu { DaemonUpgrading { .toRelease = "0.9.0" } }) == "to=\"0.9.0\"");
}

TEST_CASE("the daemon-control PDUs are named, and a status reply never shows a path", "[vthost][proto]")
{
    CHECK(toString(PduType::StopDaemon) == "StopDaemon");
    CHECK(toString(PduType::DaemonStatusRequest) == "DaemonStatusRequest");
    CHECK(summarize(DecodedPdu { StopDaemon { .reason = 1 } }) == "reason=1");
    auto const text = summarize(DecodedPdu { DaemonStatusReply { .releaseVersion = "0.8.1",
                                                                 .processId = 4242,
                                                                 .socketPath = "/run/user/1000/contour/x",
                                                                 .executablePath = "/home/u/bin/contour",
                                                                 .logFile = "/home/u/x.log",
                                                                 .sessions = 3,
                                                                 .clients = 1 } });
    CHECK(text.contains("sessions=3 clients=1"));
    CHECK_FALSE(text.contains("/run/user"));
    CHECK_FALSE(text.contains("/home/u"));
}

TEST_CASE("traceLine pins the one-line trace format", "[vthost][proto]")
{
    CHECK(traceLine(Direction::Recv, 12, DecodedPdu { ResizeRequest { .columns = 120, .lines = 40 } }, 11)
          == "recv #12 ResizeRequest cols=120 lines=40 (11 bytes)");

    // A stated cell size is shown, an absent one adds nothing.
    auto const cell = WireCellPixelSize { .width = 9, .height = 18 };
    CHECK(traceLine(Direction::Recv,
                    12,
                    DecodedPdu { ResizeRequest { .columns = 120, .lines = 40, .cellPixelSize = cell } },
                    13)
          == "recv #12 ResizeRequest cols=120 lines=40 cell=9x18 (13 bytes)");
    CHECK(traceLine(
              Direction::Recv,
              3,
              DecodedPdu { ResizePane { .session = 4, .columns = 60, .lines = 20, .cellPixelSize = cell } },
              14)
          == "recv #3 ResizePane session=4 cols=60 lines=20 cell=9x18 (14 bytes)");
    CHECK(summarize(DecodedPdu { ClientHello { .cellPixelSize = cell } }).contains(" cell=9x18"));
    CHECK_FALSE(summarize(DecodedPdu { ClientHello {} }).contains("cell="));
    CHECK(summarize(DecodedPdu { ClientHello { .workingDirectory = "/home/user/secret" } })
              .ends_with(" cwd=yes"));
    CHECK_FALSE(summarize(DecodedPdu { ClientHello {} }).contains("cwd="));

    // A payloadless PDU must not leave a dangling separator before the byte count.
    CHECK(traceLine(Direction::Send, 0, DecodedPdu { PanesReprojected {} }, 4)
          == "send #0 PanesReprojected (4 bytes)");
}

TEST_CASE("the catalog's tags are contiguous from zero, but for the retired ones", "[vthost][proto]")
{
    // While the protocol is unreleased a retired PDU leaves no gap -- a gap only earns its keep
    // against a deployed peer that still remembers the old meaning, and there is none. Retiring
    // SessionEvent therefore freed tag 10 for SessionBell rather than stranding it.
    //
    // Asserted rather than merely documented, because a hole is invisible: nothing else in the codec
    // notices one, and the next reader would sensibly assume tags are already stable. When the
    // protocol ships, THIS is the test to delete -- and its deletion is the moment tags become
    // stable, which is a more honest marker than a comment.
    auto tags = std::vector<std::size_t> {};
    for (auto const& [tag, pdu]: everyAlternative())
        tags.push_back(static_cast<std::size_t>(std::to_underlying(tag)));
    std::ranges::sort(tags);

    // The tags NewWorkspace, FollowWorkspace, ReleaseWorkspace and WorkspaceShown held: reserved, never
    // reused.
    constexpr auto Retired = std::array<std::size_t, 4> { 17, 46, 47, 50 };
    auto expectedTags = std::vector<std::size_t> {};
    for (auto const tag: std::views::iota(std::size_t { 0 }, tags.size() + Retired.size()))
        if (!std::ranges::contains(Retired, tag))
            expectedTags.push_back(tag);
    CHECK(tags == expectedTags);
}

TEST_CASE("the trace names the new PDUs without revealing a name", "[vthost][proto]")
{
    CHECK(summarize(DecodedPdu { EditTab { .session = 9, .kind = TabEditKind::SetColor, .color = 0x336699 } })
          == "session=9 set-color #336699");
    CHECK(summarize(DecodedPdu { EditTab { .session = 9, .kind = TabEditKind::SetName, .name = "secret" } })
          == "session=9 set-name name=6B");
    CHECK(summarize(DecodedPdu { EditTab { .session = 9, .kind = static_cast<TabEditKind>(0xEE) } })
          == "session=9 kind=238");
    CHECK(summarize(DecodedPdu { Heartbeat { .nonce = 42 } }) == "nonce=42");
    CHECK(
        summarize(DecodedPdu { MergeTabIntoSplit { .tabSessions = { 4, 5 }, .targetSession = 9, .side = 2 } })
        == "tab-sessions=2 target=9 side=2");
    CHECK(summarize(DecodedPdu { MoveNode { .sourceKind = 1,
                                            .sourceSessions = { 4, 5 },
                                            .targetKind = 0,
                                            .targetSession = 9,
                                            .side = 2,
                                            .index = 0 } })
          == "source=1x2 target=0:9 side=2 index=0");
    CHECK(summarize(DecodedPdu { MoveNodeRefused { .reason = 4, .modelReason = 2 } }) == "reason=4 model=2");
    CHECK(summarize(DecodedPdu { SetSplitOrientation { .anchorSession = 9, .state = 1 } })
          == "anchor=9 state=1");
    CHECK(toString(PduType::SetSplitOrientation) == "SetSplitOrientation");
    CHECK(toString(PduType::LayoutBatchEnd) == "LayoutBatchEnd");
    CHECK(summarize(DecodedPdu { LayoutBatchEnd { .causeSerial = 6, .selected = 3 } })
          == "cause=6 selected=3");
    CHECK(toString(PduType::PanesReprojected) == "PanesReprojected");
    CHECK(summarize(DecodedPdu { PanesReprojected {} }).empty());
    CHECK(summarize(DecodedPdu {
              SwitchRequest { .request = 7,
                              .workspace = 2,
                              .target = { .kind = SwitchDaemonKind::Host, .daemon = "box", .workspace = "w" },
                              .answerWithinMs = 30000 } })
          == "request=7 workspace=2 to=host:\"box\" toWorkspace=\"w\" within=30000ms");
    CHECK(summarize(
              DecodedPdu { SwitchReply { .request = 7, .outcome = SwitchOutcome::Failed, .detail = "x" } })
          == "request=7 outcome=failed detail=\"x\"");
    CHECK(toString(PduType::SwitchReply) == "SwitchReply");
    CHECK(summarize(DecodedPdu { SelectWorkspace { .workspace = 2 } }) == "workspace=2");
    CHECK(toString(PduType::SelectWorkspace) == "SelectWorkspace");
    CHECK(summarize(DecodedPdu { ReportFocus { .focus = WindowFocus::Focused } }) == "focus=focused");
    CHECK(summarize(DecodedPdu { ReportFocus { .focus = WindowFocus::Unfocused } }) == "focus=unfocused");
    CHECK(toString(PduType::ReportFocus) == "ReportFocus");
    CHECK(summarize(DecodedPdu { NotifyRole { .role = RaiseRole::Raise } }) == "role=raise");
    CHECK(toString(PduType::NotifyRole) == "NotifyRole");
    CHECK(summarize(DecodedPdu { PaneSummary { .session = 4 } }) == "session=4 activity=none");
    CHECK(summarize(DecodedPdu { PaneSummary {
              .session = 4,
              .title = "t",
              .cwd = WireDirectory { .path = "/x", .locality = 2 },
              .activity = OutputActivity::Output,
              .finished = FinishedCommand { .exitCode = 1, .durationMs = 20, .commandLine = "ls" } } })
          == "session=4 activity=output title=yes cwd=locality:2 finished=exit:1,ms:20");
    // What a pane raised is counted, never quoted.
    CHECK(summarize(DecodedPdu {
              PaneSummary { .session = 4,
                            .bell = PaneBell::Rang,
                            .notifications = { PaneNotification { .title = "secret", .body = "secret" } } } })
          == "session=4 activity=none bell=rang notifications=1");
    CHECK(toString(PduType::PaneSummary) == "PaneSummary");
    CHECK(summarize(DecodedPdu { AuthChallenge { .nonce = {}, .methods = 0b10 } }) == "methods=0b10");
    CHECK(toString(PduType::AuthChallenge) == "AuthChallenge");
    // A key proof is reported by its presence; neither the key nor the signature is transcribed.
    auto const proven = summarize(DecodedPdu {
        ClientHello { .keyProof = KeyProof { .publicKey = { std::byte { 9 } }, .signature = "SECRET" } } });
    CHECK(proven.contains("key-proof=yes"));
    CHECK_FALSE(proven.contains("SECRET"));
    CHECK(toString(PduType::WorkspaceMeta) == "WorkspaceMeta");
    CHECK(summarize(DecodedPdu { WorkspaceMeta { .workspace = 2 } }) == "workspace=2");
    // The name and the branch are told by presence only: both are the user's words.
    CHECK(summarize(DecodedPdu { WorkspaceMeta { .workspace = 2,
                                                 .name = "secret",
                                                 .git = WireGitInfo { .branch = "secret",
                                                                      .kind = GitHeadKindWire::Branch,
                                                                      .ahead = 1,
                                                                      .behind = 0 } } })
          == "workspace=2 name=yes git=branch,ahead:1,behind:0");
    CHECK(summarize(DecodedPdu { WorkspaceMeta { .workspace = 2, .git = WireGitInfo {} } })
          == "workspace=2 git=none");
    CHECK(summarize(DecodedPdu { CreateTab { .session = 3, .profileName = "ssh" } })
          == "session=3 profile=\"ssh\"");
}

TEST_CASE("the trace shows a workspace's colour, set and cleared", "[vthost][proto][workspace-color]")
{
    CHECK(summarize(DecodedPdu {
              WorkspaceMeta { .workspace = 2, .color = WireWorkspaceColor { .rgb = 0xC2548F } } })
          == "workspace=2 color=#c2548f");
    CHECK(summarize(DecodedPdu { WorkspaceMeta { .workspace = 2, .color = WireWorkspaceColor {} } })
          == "workspace=2 color=none");
    CHECK(toString(PduType::SetWorkspaceColor) == "SetWorkspaceColor");
    CHECK(summarize(DecodedPdu {
              SetWorkspaceColor { .workspace = 3, .color = WireWorkspaceColor { .rgb = 0x00FF08 } } })
          == "workspace=3 color=#00ff08");
    CHECK(summarize(DecodedPdu { SetWorkspaceColor { .workspace = 3 } }) == "workspace=3 color=none");
}

TEST_CASE("a ControlRequest's trace names the method but not the params", "[vthost][proto][control]")
{
    auto const line =
        traceLine(Direction::Recv,
                  4,
                  DecodedPdu { ControlRequest {
                      .requestId = 7, .method = "pane.send", .params = R"({"text":"secret"})" } },
                  40);
    CHECK(line.contains("pane.send"));
    CHECK(line.contains("id=7"));
    CHECK_FALSE(line.contains("secret"));
}

TEST_CASE("a control reply and event are traced by size only", "[vthost][proto][control]")
{
    CHECK(summarize(DecodedPdu { ControlReply { .requestId = 7, .body = "pane text" } })
          == "id=7 ok body=9B");
    CHECK(summarize(
              DecodedPdu { ControlReply { .requestId = 7, .outcome = ControlOutcome::Error, .body = "x" } })
          == "id=7 error body=1B");
    CHECK(summarize(DecodedPdu { ControlEvent { .subscription = 3, .event = "secret pane text" } })
          == "subscription=3 event=16B");
}

TEST_CASE("the ProgramStatus trace counts records and never shows their text",
          "[vthost][proto][programstatus]")
{
    auto const summary = summarize(DecodedPdu { ProgramStatus {
        .session = 2,
        .records = { WireProgramStatusRecord { .id = "x", .title = "secret", .message = "secret" } } } });
    CHECK(summary == "session=2 records=1");
}

TEST_CASE("the trace counts a daemon extension's question, never transcribes it",
          "[vthost][pdu][trace][consent]")
{
    CHECK(toString(PduType::ExtensionPermissionRequest) == "ExtensionPermissionRequest");
    CHECK(toString(PduType::ExtensionPermissionReply) == "ExtensionPermissionReply");
    CHECK(toString(PduType::ExtensionPermissionSettled) == "ExtensionPermissionSettled");
    CHECK(summarize(DecodedPdu { ExtensionPermissionRequest {
              .name = "example",
              .grantDigest = "9a1b",
              .title = "secret-title",
              .lines = { WireConsentLine { .text = "secret-command", .weight = 1 } } } })
          == R"(name="example" digest="9a1b" lines=1)");
    CHECK(summarize(DecodedPdu {
              ExtensionPermissionReply { .name = "example", .grantDigest = "9a1b", .grantState = 2 } })
          == R"(name="example" digest="9a1b" grant=2)");
    CHECK(summarize(DecodedPdu { ExtensionPermissionSettled { .name = "example", .grantDigest = "9a1b" } })
          == R"(name="example" digest="9a1b")");
}

TEST_CASE("the trace escapes a peer's extension name and digest, never writing them raw",
          "[vthost][pdu][trace][consent]")
{
    // Both strings come off the wire: a control byte in either must not reach the log or a terminal as-is.
    auto const name = std::string { "evil\x1b]0;pwned\x07\nline2" };
    auto const digest = std::string { "9a\x1b[2J\"" };
    auto const expected = std::string { R"(name="evil\e]0;pwned\x07\nline2" digest="9a\e[2J\"")" };

    auto const request =
        summarize(DecodedPdu { ExtensionPermissionRequest { .name = name, .grantDigest = digest } });
    CHECK(request == expected + " lines=0");
    CHECK_FALSE(request.contains('\x1b'));
    CHECK_FALSE(request.contains('\n'));

    auto const reply = summarize(
        DecodedPdu { ExtensionPermissionReply { .name = name, .grantDigest = digest, .grantState = 1 } });
    CHECK(reply == expected + " grant=1");

    auto const settled =
        summarize(DecodedPdu { ExtensionPermissionSettled { .name = name, .grantDigest = digest } });
    CHECK(settled == expected);
    CHECK_FALSE(settled.contains('\x07'));
}

TEST_CASE("the trace counts an extension's palette rows, never transcribes them",
          "[vthost][pdu][trace][presence][proto]")
{
    CHECK(toString(PduType::ExtensionPresence) == "ExtensionPresence");
    CHECK(toString(PduType::InvokeExtensionAction) == "InvokeExtensionAction");
    CHECK(toString(PduType::RevealPane) == "RevealPane");
    CHECK(summarize(DecodedPdu { ExtensionPresence {
              .extensions = { WireExtensionPresence {
                                  .extension = "example",
                                  .title = "secret-title",
                                  .state = WirePresenceState::Running,
                                  .rows = { WireActionRow { .id = "open", .title = "secret-row" },
                                            WireActionRow { .id = "refresh", .title = "secret-row" } } },
                              WireExtensionPresence { .extension = "notes",
                                                      .title = "secret-title",
                                                      .state = WirePresenceState::AwaitingGrant,
                                                      .rows = {} } } } })
          == "extensions=2 rows=2");
    CHECK(summarize(DecodedPdu { InvokeExtensionAction { .extension = "example", .action = "open" } })
          == R"(extension="example" action="open")");
    CHECK(summarize(DecodedPdu { RevealPane { .session = 9 } }) == "session=9");
    CHECK(toString(PduType::OpenUrl) == "OpenUrl");
    CHECK(summarize(DecodedPdu { OpenUrl { .url = "https://a.b/?t=secret" } }) == "bytes=21");
    CHECK(summarize(DecodedPdu { SessionForeground { .session = 9, .state = 2, .program = "secret" } })
          == "session=9 state=2 program-bytes=6");
}
