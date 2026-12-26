// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// One example of every catalog PDU, so a test can sweep the whole DecodedPdu variant instead of naming
/// alternatives one at a time (and silently missing the next one added). The examples carry content a trace
/// must not leak, which is what PduTrace_test sweeps them for.

#include <cstddef>
#include <utility>
#include <vector>

#include <vthost/proto/Pdu.hpp>

namespace vthost::testing
{

/// A SessionState carrying content the trace must not leak. Built field-by-field rather than
/// with designated initializers: the interesting fields straddle several the test does not care
/// about, and the pedantic build requires designators to be contiguous.
[[nodiscard]] inline proto::SessionState sampleSessionState()
{
    auto value = proto::SessionState {};
    value.session = 4;
    value.columns = 80;
    value.lines = 24;
    value.title = "secret-project";
    value.cwd = "file:///home/user/secret";
    auto block = proto::WireCommandBlock {};
    block.commandLine = "secret-command";
    block.workingDirectory = "/home/user/secret-dir";
    value.commandBlocks = { block };
    return value;
}

/// A one-line Delta with a distinctive cursor, built for the same reason as above.
[[nodiscard]] inline proto::Delta sampleDelta()
{
    auto value = proto::Delta {};
    value.session = 7;
    value.generation = 3;
    value.seqno = 98;
    value.lines = std::vector<proto::WireLine>(1);
    auto block = proto::WireCommandBlock {};
    block.commandLine = "secret-command";
    value.commandBlocks = { block };
    value.retiredCommandBlocks = { 3 };
    return value;
}

/// One example of every catalog alternative, so the tests below can sweep the whole variant
/// instead of naming alternatives one at a time (and silently missing the 18th).
/// A LayoutState in its other shape: the catalog's, with the served tabs trailing it
/// (Capability::ExtensionPresence).
[[nodiscard]] inline proto::LayoutState servedLayoutState()
{
    return proto::LayoutState {
        .workspace = 1,
        .activeTab = 0,
        .tabs = std::vector<proto::WireTab>(2),
        .servedEdit = 3,
        .served = { proto::WireServedTab { .tabId = 0,
                                           .mark = proto::WireServedMark { .extension = "example",
                                                                           .title = "Agents",
                                                                           .moduleDigest = "3f9a" } } },
    };
}

[[nodiscard]] inline std::vector<std::pair<proto::PduType, proto::DecodedPdu>> everyAlternative()
{
    return {
        { proto::PduType::Invalid, proto::DecodedPdu { proto::Invalid { .ident = 250 } } },
        { proto::PduType::ClientHello,
          proto::DecodedPdu { proto::ClientHello {
              .versions = { 4, 12 },
              .capabilities = { .idents = { 1, 4711 } },
              .token = "s3cr3t",
              // The settings block is the user's configuration; PduTrace_test proves
              // the trace summarizes rather than transcribes it.
              .sessionSettings = proto::WireSessionSettings { .historyLineCount = 5000,
                                                              .wordDelimiters = "secret-delimiters" },
              .clientArea = proto::WireClientArea { .columns = 132, .lines = 43 },
              // Every field stated, the run the ids are of last of them.
              .attachIntent = { .kind = proto::AttachIntentKind::Resume,
                                .workspace = 7,
                                .daemonInstance = 5 },
              .profileName = "work",
              .cellPixelSize = proto::WireCellPixelSize { .width = 9, .height = 18 },
              // A path of the user's; PduTrace_test proves the trace states only its presence.
              .workingDirectory = "/home/user/secret",
              // The last field, stated: PduTrace_test proves the trace states only its presence.
              .keyProof = proto::KeyProof { .publicKey = { std::byte { 0x0A }, std::byte { 0x0B } },
                                            .signature = "secret-signature" } } } },
        { proto::PduType::ServerHello,
          proto::DecodedPdu { proto::ServerHello { .agreedVersion = 4,
                                                   .capabilities = { .idents = { 1 } },
                                                   .machineId = "secret-machine-id",
                                                   .hostname = "secret-host",
                                                   .selectedWorkspace = 3 } } },
        { proto::PduType::Input,
          proto::DecodedPdu { proto::Input {
              .session = 4, .data = { std::byte { 'h' }, std::byte { 'i' }, std::byte { '!' } } } } },
        { proto::PduType::ResizeRequest,
          proto::DecodedPdu { proto::ResizeRequest {
              .columns = 120,
              .lines = 40,
              .cellPixelSize = proto::WireCellPixelSize { .width = 9, .height = 18 } } } },
        { proto::PduType::ResizePane,
          proto::DecodedPdu { proto::ResizePane {
              .session = 4,
              .columns = 60,
              .lines = 20,
              .cellPixelSize = proto::WireCellPixelSize { .width = 9, .height = 18 } } } },
        { proto::PduType::FetchImage,
          proto::DecodedPdu { proto::FetchImage { .session = 4, .imageId = 9 } } },
        { proto::PduType::ImageData,
          proto::DecodedPdu { proto::ImageData {
              .imageId = 9, .format = 1, .width = 32, .height = 16, .data = std::vector<std::byte>(64) } } },
        { proto::PduType::ImageGone, proto::DecodedPdu { proto::ImageGone { .imageId = 9 } } },
        { proto::PduType::SessionState, proto::DecodedPdu { sampleSessionState() } },
        { proto::PduType::Delta, proto::DecodedPdu { sampleDelta() } },
        { proto::PduType::SessionBell, proto::DecodedPdu { proto::SessionBell { .session = 4 } } },
        { proto::PduType::SessionNotify,
          proto::DecodedPdu {
              proto::SessionNotify { .session = 4, .title = "secret-title", .body = "secret-body" } } },
        { proto::PduType::SessionClipboard,
          proto::DecodedPdu {
              proto::SessionClipboard { .session = 4, .selection = "c", .data = "/home/user/secret" } } },
        { proto::PduType::LayoutState,
          proto::DecodedPdu { proto::LayoutState {
              .workspace = 1, .activeTab = 0, .tabs = std::vector<proto::WireTab>(2), .servedEdit = 3 } } },
        { proto::PduType::CreateTab,
          proto::DecodedPdu { proto::CreateTab { .session = 4, .profileName = "work" } } },
        { proto::PduType::SplitPane,
          proto::DecodedPdu { proto::SplitPane { .session = 4, .orientation = 1, .ratio = 5000 } } },
        { proto::PduType::ClosePane, proto::DecodedPdu { proto::ClosePane { .session = 4 } } },
        { proto::PduType::ResizeSplit,
          proto::DecodedPdu { proto::ResizeSplit { .firstSession = 4, .secondSession = 7, .ratio = 6000 } } },
        { proto::PduType::SessionSettingsChanged,
          proto::DecodedPdu { proto::SessionSettingsChanged {
              .sessionSettings = proto::WireSessionSettings { .wordDelimiters = "secret-delimiters" } } } },
        { proto::PduType::PerformOperation,
          proto::DecodedPdu { proto::PerformOperation { .session = 4,
                                                        .operation = proto::EngineOperation::WriteScreen,
                                                        .text = "secret-screen-text" } } },
        { proto::PduType::PermissionRequest,
          proto::DecodedPdu {
              proto::PermissionRequest { .session = 4,
                                         .hostId = "secret-key@/home/user/secret.wasm",
                                         .name = "secret-name",
                                         .version = 1,
                                         .digest = "5f3c",
                                         .commands = { proto::WireDeclaredCommand {
                                             .name = "secret-command", .argv = { "secret-argv" } } } } } },
        { proto::PduType::PermissionReply,
          proto::DecodedPdu { proto::PermissionReply {
              .hostId = "secret-key@/home/user/secret.wasm", .digest = "5f3c", .grantState = 1 } } },
        { proto::PduType::Unsupported,
          proto::DecodedPdu { proto::Unsupported { .refusedSerial = 9, .ident = 200 } } },
        { proto::PduType::DaemonStatusRequest, proto::DecodedPdu { proto::DaemonStatusRequest {} } },
        { proto::PduType::DaemonStatusReply,
          proto::DecodedPdu { proto::DaemonStatusReply {
              .releaseVersion = "0.8.1",
              .processId = 4242,
              .uptimeSeconds = 7385,
              .socketPath = "/run/user/1000/contour/default",
              .sessions = 3,
              .clients = 1,
              .upgrade = proto::DaemonUpgradeRecord { .generation = 2,
                                                      .attempts = 3,
                                                      .lastFailure = 10,
                                                      .lastFailureDetail = "did not settle" },
              .relocation = uint8_t { 1 },
              .workspaces = 2,
              .tlsFingerprint = "SHA256:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU",
              .keeperProcessId = 4200 } } },
        { proto::PduType::StopDaemon, proto::DecodedPdu { proto::StopDaemon { .reason = 1 } } },
        { proto::PduType::EditTab,
          proto::DecodedPdu {
              proto::EditTab { .session = 4, .kind = proto::TabEditKind::SetName, .name = "build" } } },
        { proto::PduType::Heartbeat, proto::DecodedPdu { proto::Heartbeat { .nonce = 7 } } },
        { proto::PduType::ControlRequest,
          proto::DecodedPdu { proto::ControlRequest {
              .requestId = 7, .method = "pane.split", .params = R"({"pane":"x"})", .context = "pane:p" } } },
        { proto::PduType::ControlReply,
          proto::DecodedPdu { proto::ControlReply {
              .requestId = 7, .outcome = proto::ControlOutcome::Error, .body = "{}" } } },
        { proto::PduType::ControlEvent,
          proto::DecodedPdu {
              proto::ControlEvent { .subscription = 3, .event = R"({"type":"pane.bell"})" } } },
        { proto::PduType::ProgramStatus,
          proto::DecodedPdu { proto::ProgramStatus {
              .session = 4,
              .records = { proto::WireProgramStatusRecord { .id = "build/test",
                                                            .state = 3,
                                                            .kind = 2,
                                                            .progress = 40,
                                                            .app = "cargo",
                                                            .title = "Tests",
                                                            .message = "Continue?",
                                                            .origin = 1,
                                                            .sinceNs = 1'700'000'000'000'000'000,
                                                            .generation = 9 } },
              .timing = proto::StatusTimingBlock::Included } } },
        { proto::PduType::SessionInputEcho,
          proto::DecodedPdu { proto::SessionInputEcho { .session = 4, .echo = 3 } } },
        { proto::PduType::MergeTabIntoSplit,
          proto::DecodedPdu {
              proto::MergeTabIntoSplit { .tabSessions = { 4, 5 }, .targetSession = 9, .side = 2 } } },
        { proto::PduType::TabMergeRefused, proto::DecodedPdu { proto::TabMergeRefused { .reason = 3 } } },
        { proto::PduType::MoveNode,
          proto::DecodedPdu { proto::MoveNode { .sourceKind = 1,
                                                .sourceSessions = { 4, 5 },
                                                .targetKind = 0,
                                                .targetSession = 9,
                                                .side = 2,
                                                .index = 0 } } },
        { proto::PduType::MoveNodeRefused,
          proto::DecodedPdu { proto::MoveNodeRefused { .reason = 4, .modelReason = 4 } } },
        { proto::PduType::LayoutBatchEnd,
          proto::DecodedPdu { proto::LayoutBatchEnd { .causeSerial = 6, .selected = 3 } } },
        { proto::PduType::SetSplitOrientation,
          proto::DecodedPdu { proto::SetSplitOrientation { .anchorSession = 9, .state = 1 } } },
        { proto::PduType::UpgradeDaemon,
          proto::DecodedPdu { proto::UpgradeDaemon { .imageId = "0.9.0-0123abcd" } } },
        { proto::PduType::UpgradeDaemonReply,
          proto::DecodedPdu {
              proto::UpgradeDaemonReply { .result = 6, .detail = "a session is starting" } } },
        { proto::PduType::DaemonUpgrading,
          proto::DecodedPdu { proto::DaemonUpgrading { .toRelease = "0.9.0" } } },
        { proto::PduType::PanesReprojected, proto::DecodedPdu { proto::PanesReprojected {} } },
        { proto::PduType::SoftFontState,
          proto::DecodedPdu { proto::SoftFontState { .session = 3, .generation = 2 } } },
        { proto::PduType::SwitchRequest,
          proto::DecodedPdu { proto::SwitchRequest {
              .request = 7,
              .workspace = 2,
              .target = { .kind = proto::SwitchDaemonKind::Host, .daemon = "box", .workspace = "work" },
              .answerWithinMs = 30000 } } },
        { proto::PduType::SwitchReply,
          proto::DecodedPdu { proto::SwitchReply {
              .request = 7, .outcome = proto::SwitchOutcome::Failed, .detail = "no such host" } } },
        { proto::PduType::SelectWorkspace,
          proto::DecodedPdu { proto::SelectWorkspace { .workspace = 2, .directoryFromSession = 7 } } },
        { proto::PduType::ReportFocus,
          proto::DecodedPdu { proto::ReportFocus { .focus = proto::WindowFocus::Focused } } },
        { proto::PduType::NotifyRole,
          proto::DecodedPdu { proto::NotifyRole { .role = proto::RaiseRole::Raise } } },
        { proto::PduType::PaneSummary,
          proto::DecodedPdu { proto::PaneSummary {
              .session = 4,
              .title = "build",
              .cwd = proto::WireDirectory { .path = "/home/user/secret", .locality = 1 },
              .activity = proto::OutputActivity::Output,
              .finished =
                  proto::FinishedCommand { .exitCode = 1, .durationMs = 250, .commandLine = "make secret" },
              .bell = proto::PaneBell::Rang,
              .notifications = { proto::PaneNotification { .title = "secret title",
                                                           .body = "secret body",
                                                           .occasion =
                                                               proto::NotifyOccasion::Unfocused } } } } },
        { proto::PduType::AuthChallenge,
          proto::DecodedPdu {
              proto::AuthChallenge { .nonce = {}, .methods = std::to_underlying(proto::AuthMethod::Key) } } },
        { proto::PduType::WorkspaceMeta,
          proto::DecodedPdu { proto::WorkspaceMeta {
              .workspace = 3,
              .controlId = { 0x5e, 0xc7, 0xe7, 0x00, 0, 0, 0x40, 0, 0x80, 0, 0, 0, 0, 0, 0, 0x01 },
              .name = "secret-label",
              .git = proto::WireGitInfo { .branch = "secret-branch",
                                          .kind = proto::GitHeadKindWire::Branch,
                                          .ahead = 1,
                                          .behind = 2 },
              .position = 4 } } },
        { proto::PduType::MoveWorkspace,
          proto::DecodedPdu { proto::MoveWorkspace { .workspace = 3, .toPosition = 1 } } },
        { proto::PduType::CloseWorkspace, proto::DecodedPdu { proto::CloseWorkspace { .workspace = 3 } } },
        { proto::PduType::Goodbye, proto::DecodedPdu { proto::Goodbye {} } },
        { proto::PduType::OpenFirstTab, proto::DecodedPdu { proto::OpenFirstTab { .workspace = 4 } } },
        { proto::PduType::ExtensionPermissionRequest,
          proto::DecodedPdu { proto::ExtensionPermissionRequest {
              .name = "example",
              .grantDigest = "9a1b",
              .title = "secret-title",
              .lines = { proto::WireConsentLine { .text = "secret-command", .weight = 1 } } } } },
        { proto::PduType::ExtensionPermissionReply,
          proto::DecodedPdu { proto::ExtensionPermissionReply {
              .name = "example", .grantDigest = "9a1b", .grantState = 1 } } },
        { proto::PduType::ConsentProof,
          proto::DecodedPdu { proto::ConsentProof { .mac = { std::byte { 0x5e }, std::byte { 0xc4 } } } } },
        { proto::PduType::ExtensionPermissionSettled,
          proto::DecodedPdu {
              proto::ExtensionPermissionSettled { .name = "example", .grantDigest = "9a1b" } } },
        { proto::PduType::ExtensionPresence,
          proto::DecodedPdu { proto::ExtensionPresence {
              .extensions = { proto::WireExtensionPresence {
                  .extension = "example",
                  .title = "secret-title",
                  .state = proto::WirePresenceState::Running,
                  .rows = { proto::WireActionRow { .id = "open", .title = "secret-row" } } } } } } },
        { proto::PduType::InvokeExtensionAction,
          proto::DecodedPdu { proto::InvokeExtensionAction { .extension = "example", .action = "open" } } },
        { proto::PduType::RevealPane, proto::DecodedPdu { proto::RevealPane { .session = 4 } } },
        { proto::PduType::OpenUrl,
          proto::DecodedPdu { proto::OpenUrl { .url = "https://example.org/?token=secret-title" } } },
        { proto::PduType::SessionForeground,
          proto::DecodedPdu {
              proto::SessionForeground { .session = 4, .state = 2, .program = "secret-program" } } },
        { proto::PduType::SetWorkspaceName,
          proto::DecodedPdu { proto::SetWorkspaceName { .workspace = 3, .name = "secret-label" } } },
        { proto::PduType::SetWorkspaceColor,
          proto::DecodedPdu { proto::SetWorkspaceColor {
              .workspace = 3, .color = proto::WireWorkspaceColor { .rgb = 0xC2548F } } } },
    };
}

} // namespace vthost::testing
