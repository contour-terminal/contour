// SPDX-License-Identifier: Apache-2.0
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <vthost/ForegroundWire.hpp>
#include <vthost/InputEchoWire.hpp>
#include <vthost/PermissionWire.hpp>
#include <vthost/proto/Pdu.hpp>
#include <vthost/testing/PduExamples.hpp>
#include <vthost/testing/PreNegotiationCodec.hpp>
#include <vthost/testing/RecordedNameEncodings.hpp>
#include <vthost/testing/ShippedCodec.hpp>

using namespace vthost::proto;

namespace
{

/// Encodes @p pdu and decodes it back, checking framing invariants on the way.
DecodedPdu roundTrip(DecodedPdu const& pdu, uint64_t serial = 5)
{
    auto stream = Writer {};
    encodePdu(stream, serial, pdu);
    auto const decoded = decodePdu(stream.view());
    REQUIRE(decoded.has_value());
    CHECK(decoded->serial == serial);
    CHECK(decoded->consumed == stream.size());
    return decoded->pdu;
}

/// @return The bytes of @p text.
std::vector<std::byte> bytes(std::string_view text)
{
    auto const view = text | std::views::transform([](char c) { return static_cast<std::byte>(c); });
    return { view.begin(), view.end() };
}

/// @return The body of the one frame @p pdu encodes to.
std::vector<std::byte> bodyOf(DecodedPdu const& pdu)
{
    auto stream = Writer {};
    encodePdu(stream, 1, pdu);
    auto const frame = readFrame(stream.view());
    REQUIRE(frame.has_value());
    return { frame->body.begin(), frame->body.end() };
}

/// A complete frame around a hand-made body.
/// @param type The PDU type the frame carries.
/// @param body The body bytes, as a test made them.
/// @param serial The frame's serial.
/// @return The frame's bytes.
std::vector<std::byte> frameOf(PduType type, std::span<std::byte const> body, uint64_t serial = 5)
{
    auto stream = Writer {};
    writeFrame(stream, serial, std::to_underlying(type), body);
    return stream.take();
}

/// Decodes @p frame and takes the PDU of type @p T out of it, failing the test if it is anything else.
/// @param frame One complete frame.
/// @return The decoded PDU.
template <typename T>
T decodeAs(std::span<std::byte const> frame)
{
    auto const decoded = decodePdu(frame);
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<T>(decoded->pdu));
    return std::get<T>(decoded->pdu);
}

/// Encodes @p pdu with its fields rewritten, as a peer of another revision would send them. A negotiating
/// hello keeps its fields in a length-prefixed blob: the blob is rewritten and its length prefix with it.
/// Any other PDU's fields are its whole body.
/// @param pdu The PDU, as this version encodes it.
/// @param edit Given the fields, the fields that peer sends instead.
/// @return The frame's bytes.
template <typename EditFn>
std::vector<std::byte> encodeWithFieldsEdited(DecodedPdu const& pdu, EditFn edit)
{
    auto stream = Writer {};
    encodePdu(stream, 1, pdu);
    auto const frame = readFrame(stream.view());
    REQUIRE(frame.has_value());
    auto const type = static_cast<PduType>(frame->ident);

    auto const* server = std::get_if<ServerHello>(&pdu);
    auto const inBlob = std::holds_alternative<ClientHello>(pdu)
                        || (server != nullptr && server->layout == HelloLayout::Negotiating);
    if (!inBlob)
        return frameOf(type, edit(frame->body));
    auto in = Reader { frame->body };
    auto const marker = in.u32();
    auto const fields = in.blob();
    REQUIRE(marker.has_value());
    REQUIRE(fields.has_value());
    auto const rest = in.bytes(in.remaining());
    REQUIRE(rest.has_value());

    auto out = Writer {};
    out.u32(*marker);
    out.blob(edit(*fields));
    out.bytes(*rest);
    return frameOf(type, out.view());
}

/// @param pdu A PDU, which must state no cell size when it is a ClientHello: the hello's fields then end in
///        the color preference, which is what this assumes.
/// @return How many bytes its fields end in that a peer from before the ClientHello's color preference
///         lacks: the preference's byte for a ClientHello, else none. The frame helpers below cut it first,
///         so "a peer from before field X" stays a peer that predates every later field too.
std::size_t colorPreferenceBytes(DecodedPdu const& pdu)
{
    if (auto const* hello = std::get_if<ClientHello>(&pdu))
    {
        REQUIRE_FALSE(hello->cellPixelSize.has_value());
        return 1;
    }
    return 0;
}

/// Encodes @p pdu with the tail of its fields cut off, as a peer from before they were appended would.
/// @param pdu The PDU, as this version encodes it.
/// @param bytesToCut Given the fields, how many bytes from their end the older peer did not send.
/// @return The frame's bytes.
template <typename CutFn>
std::vector<std::byte> encodeWithFieldsCut(DecodedPdu const& pdu, CutFn bytesToCut)
{
    return encodeWithFieldsEdited(pdu, [&](std::span<std::byte const> fields) {
        auto const cut = bytesToCut(fields);
        REQUIRE(cut <= fields.size());
        auto const kept = fields.first(fields.size() - cut);
        return std::vector<std::byte>(kept.begin(), kept.end());
    });
}

/// Encodes @p pdu with one byte appended to its fields, as a peer that appended a field would.
/// @param pdu The PDU, as this version encodes it.
/// @return The frame's bytes.
std::vector<std::byte> encodeWithFieldAppended(DecodedPdu const& pdu)
{
    return encodeWithFieldsEdited(pdu, [](std::span<std::byte const> fields) {
        auto grown = std::vector<std::byte>(fields.begin(), fields.end());
        grown.push_back(std::byte { 0x2A });
        return grown;
    });
}

/// The frame as a peer from before the last appended field would send it.
/// @param pdu The PDU, as this version encodes it.
/// @param bytesToDrop How many bytes from the end of its fields (a hello's blob, else the body) to drop.
/// @return The frame's bytes.
std::vector<std::byte> encodeWithoutTrailingField(DecodedPdu const& pdu, std::size_t bytesToDrop)
{
    return encodeWithFieldsCut(
        pdu, [&](std::span<std::byte const>) { return bytesToDrop + colorPreferenceBytes(pdu); });
}

/// The frame as a peer from before the last appended `string` field would send it: that string's varint
/// length and its bytes dropped. Exact, not guessed: the caller names the string, and the test fails
/// loudly unless the PDU's fields end in precisely that string.
/// @param pdu The PDU, as this version encodes it.
/// @param last The value of the PDU's last field, a string.
/// @return The frame's bytes.
std::vector<std::byte> encodeWithoutTrailingString(DecodedPdu const& pdu, std::string_view last)
{
    return encodeWithFieldsCut(pdu, [last, pdu](std::span<std::byte const> fields) {
        auto encoded = Writer {};
        encoded.string(last);
        auto const view = encoded.view();
        auto const after = colorPreferenceBytes(pdu);
        REQUIRE(fields.size() >= view.size() + after);
        REQUIRE(std::ranges::equal(fields.last(view.size() + after).first(view.size()), view));
        return view.size() + after;
    });
}

/// A Delta body up to (but excluding) its lines-count varint: the ten fixed
/// header fields every Delta opens with. Tests append a (possibly lying) count
/// to probe the truncation guards without hand-rolling the whole prefix twice.
Writer deltaHeaderBody()
{
    auto body = Writer {};
    body.varint(9);   // session
    body.varint(2);   // generation
    body.varint(1);   // seqno
    body.u8(1);       // snapshot
    body.u8(0);       // snapshotPart
    body.svarint(0);  // stableViewportBase
    body.svarint(0);  // stableFloor
    body.varint(0);   // evictedRowCount
    body.svarint(5);  // cursorLine
    body.svarint(10); // cursorColumn
    return body;
}

/// A command-block record with every optional field present and every scalar off its default, so a
/// round trip proves each one is written AND read back.
WireCommandBlock sampleBlock()
{
    auto block = WireCommandBlock {};
    block.id = 0xFFFFFFF0;
    block.state = 2;             // Finished
    block.end = 1;               // Implicit
    block.commandLineSource = 1; // Reported
    block.locality = 2;          // Foreign
    block.present = CommandBlockPresentMask;
    block.commandLine = "make -j8 test";
    block.workingDirectory = "/home/user/src/contour";
    block.endLocality = 1; // Local
    block.endWorkingDirectory = "/home/user/src/contour/build";
    block.foreignDirectory = 1; // Reported
    block.outcomeExit = 3;      // Crash
    block.outcomeSignal = 11;
    block.outcomeStatus = 139;
    block.promptStartedAt = 1'700'000'000'123'456'000;
    block.exitCode = -1; // signed on the wire: the receiver judges the range, not the codec
    block.commandStartedAt = 1'700'000'002'000'000'000;
    block.duration = 3'000'000'000;
    return block;
}

/// @return How many bytes a Delta carrying @p blocks, and nothing else, encodes to.
std::size_t encodedDeltaSize(std::vector<WireCommandBlock> blocks)
{
    auto delta = Delta {};
    delta.commandBlocks = std::move(blocks);
    auto sink = Writer {};
    encodePdu(sink, 1, DecodedPdu { delta });
    return sink.size();
}

} // namespace

TEST_CASE("every catalog PDU round-trips", "[vthost][proto]")
{
    auto const cell = WireCell {
        .codepoint = U'a',
        .clusterExtras = { 0x1F3FB }, // a skin-tone modifier: the cluster pool path
        .width = 2,
        .scale = 2,
        .textScaleExtras = 0x1234,
        .hyperlink = 7,
        .foreground = 0x11223344,
        .background = 0x55667788,
        .underlineColor = 0x99AABBCC,
        .flags = 0xFFFFF, // all 20 CellFlags bits
    };
    // Every field the mask can name, so the round trip proves each is written AND read back -- a
    // record populated only in part would let a missing decoder read pass unnoticed.
    auto const context = WireContext {
        .id = 3,
        .parent = 1,
        .identifier = "bed86fab93af4328bbed0a1224af6d40",
        .type = 6, // Container
        .present = ContextPresentMask,
        .user = "lennart",
        .hostname = "zeta",
        .machineId = "3deb5353d3ba43d08201c136a47ead7b",
        .bootId = "d4a3d0fdf2e24fdea6d971ce73f4fbf2",
        .comm = "systemd-nspawn",
        .workingDirectory = "/app",
        .commandLine = "ls -l",
        .vm = "myvm",
        .container = "foobar",
        .targetUser = "root",
        .targetHost = "example.com",
        .sessionId = "42",
        .pid = 1062862,
        .pidFdId = 1063162,
        .exitKind = 2, // Failure
        .signal = 11,  // SIGSEGV
        .status = 139,
    };
    auto const line = WireLine {
        .stableId = -3, // signed: SD/unscroll push ids below the origin
        .flags = 0x01FF,
        .contextId = 3,
        .blockId = 0xFFFFFFFF, // the whole 32 bits: host ids are never narrowed
        .bornAt = 0x00FFFFFF,  // vtbackend::Line::MaxBornAt, the saturated stamp
        .columns = 80,
        .cells = { cell },
        .fillForeground = 1,
        .fillBackground = 2,
    };

    auto const pdus = std::vector<DecodedPdu> {
        // Both ClientHello shapes: the settings block is optional, so the presence byte needs a
        // round trip in each direction, not just the interesting one.
        ClientHello { .token = "s3cr3t-token" },
        ClientHello {
            .versions = { 4, 7 },
            .capabilities = CapabilitySet::of({ Capability::ExtensionPermissions }),
            .token = "s3cr3t-token",
            .sessionSettings =
                WireSessionSettings { .historyLineCount = -1, // unlimited
                                      .terminalId = 41,       // VT420
                                      .graphemeClustering = 0,
                                      .allowReflowOnResize = 0,
                                      .maxImageRegisterCount = 1024,
                                      .sixelScrolling = 0,
                                      .wordDelimiters = " /\\()\"'-.,:;<>~!@#$%^&*|+=[]{}~?",
                                      .frozenModes = { WireFrozenMode { .mode = 2027, .frozenAs = 1 },
                                                       WireFrozenMode { .mode = 12, .frozenAs = 0 } } } },
        ServerHello { .agreedVersion = 4,
                      .capabilities = CapabilitySet::of({ Capability::ExtensionPermissions }),
                      .machineId = "3deb5353d3ba43d08201c136a47ead7b",
                      .hostname = "zeta" },
        ServerHello {}, // a negotiating refusal: agreed version 0, and no machine
        // A refusal to a pre-negotiation client: the version alone, read back as a range of it.
        ServerHello { .layout = HelloLayout::VersionAlone,
                      .versions = { NegotiatingHelloMarker, NegotiatingHelloMarker } },
        Input { .session = 9, .data = { std::byte { 0x1B }, std::byte { '[' }, std::byte { 'A' } } },
        ResizeRequest { .columns = 120, .lines = 40 },
        ResizePane { .session = 9, .columns = 50, .lines = 30 },
        FetchImage { .session = 9, .imageId = 77 },
        ImageData { .imageId = 77,
                    .format = 1,
                    .width = 2,
                    .height = 1,
                    .data = std::vector<std::byte>(8, std::byte { 0xAB }) },
        ImageGone { .imageId = 78 },
        SessionState { .session = 9,
                       .columns = 120,
                       .lines = 40,
                       .screenType = 1,
                       .cursorLine = 39,
                       .cursorColumn = 0,
                       .cursorShape = 2,
                       .cursorVisible = 1,
                       .title = "vim",
                       .defaultForeground = 0xDDDDDDFF,
                       .defaultBackground = 0x000000FF,
                       .palette = { 0x000000FF, 0xFF0000FF },
                       .cwd = "file:///home/user/src",
                       .statusDisplayType = 1,
                       .activeStatusDisplay = 0,
                       .kittyKeyboardFlags = 5,
                       .modifyOtherKeys = 2,
                       .progressState = 1,
                       .progressPercentage = 42,
                       .contexts = { context },
                       .contextChain = { 1, 3 },
                       .sessionEpoch = 1'700'000'000'123'456'000,
                       .hostTime = 1'700'000'040'000'000'000,
                       .commandBlockIdEpoch = 3,
                       .commandBlocksFloor = 0xFFFFFFFF,
                       .commandBlocks = { sampleBlock() },
                       .interruptedCommand = "make test",
                       .programTabTitle = "build" },
        Delta {
            .session = 9,
            .generation = 2,
            .seqno = 1234,
            .snapshot = 1,
            .stableFloor = -5,
            .evictedRowCount = 0x1'0000'0001,
            .cursorLine = 5,
            .cursorColumn = 10,
            .lines = { line },
            .hyperlinks = { HyperlinkEntry { .id = 7, .uri = "https://example.com" } },
            .imageCells = { ImageCellEntry {
                .stableId = -3, .column = 4, .placement = 0x1'0001, .offsetLine = 0, .offsetColumn = 1 } },
            .imagePlacements = { ImagePlacementEntry { .placement = 0x1'0001,
                                                       .imageId = 77,
                                                       .layer = 2,
                                                       .alignment = 3,
                                                       .resize = 1,
                                                       .origin = 1,
                                                       .spanLines = 3,
                                                       .spanColumns = 400,
                                                       .sourceX = 5,
                                                       .sourceY = 6,
                                                       .sourceWidth = 0x8000'0000,
                                                       .sourceHeight = 70,
                                                       .gapColor = 0x1234'56FF } },
            .setModes = { 1, 25, 1006, 2004 },
            .setAnsiModes = { 20 }, // LNM — its own number space, so its own field
            .titleChanged = 1,
            .title = "~/src/contour — vim",
            .cursorShapeChanged = 1,
            .cursorShape = 4,
            .cwdChanged = 1,
            .cwd = "file:///home/user",
            .colorsChanged = 1,
            .defaultForeground = 0xD0D0D0,
            .defaultBackground = 0x1A1716,
            .statusChanged = 1,
            .statusDisplayType = 2,
            .activeStatusDisplay = 1,
            .statusLinesChanged = 1,
            .statusLinesDisplay = 1,
            .statusLines = { line },
            .kittyKeyboardChanged = 1,
            .kittyKeyboardFlags = 11,
            .modifyOtherKeysChanged = 1,
            .modifyOtherKeys = 2,
            .progressChanged = 1,
            .progressState = 2,
            .progressPercentage = 80,
            .contextChanged = 1,
            .activeContext = 3,
            .contexts = { context },
            .commandBlockIdEpoch = 4,
            .stableIdGeneration = 0x1'0000'0002,
            .commandBlocks = { sampleBlock() },
            .retiredCommandBlocks = { 3, 0xFFFFFFFF },
            .programTabTitleChanged = 1,
            .programTabTitle = "build" },
        SessionBell { .session = 4 },
        SessionNotify { .session = 4, .title = "Build finished", .body = "3 warnings, 0 errors" },
        SessionClipboard { .session = 4, .selection = "c", .data = "copied text" },
        LayoutState {
            .workspace = 1,
            .activeTab = 0,
            .tabs = { WireTab { .tabId = 5,
                                .activePane = 12,
                                .zoomedPane = 0,
                                .title = "editor",
                                .name = "build",
                                .hasColor = 1,
                                .color = 0x336699,
                                .root =
                                    WirePane {
                                        .paneId = 10,
                                        .split = 2, // vertical split
                                        .session = 0,
                                        .ratio = 6000,
                                        .children = { WirePane { .paneId = 11, .session = 100 },
                                                      WirePane { .paneId = 12, .session = 101 } },
                                    } } },
        },
        CreateTab {},                  // no preference: the daemon's own first workspace
        CreateTab { .session = 4711 }, // named workspace, via a session it hosts
        SplitPane { .session = 5, .orientation = 2, .ratio = 6000 },
        ClosePane { .session = 100 },
        ResizeSplit { .firstSession = 5, .secondSession = 9, .ratio = 7250 },
        PerformOperation { .session = 5, .operation = EngineOperation::ClearToPrompt, .text = {} },
        PerformOperation {
            .session = 6, .operation = EngineOperation::WriteScreen, .text = "\033[2J\033[3J" },
        PerformOperation { .session = 8, .operation = EngineOperation::UseDarkColors },
        PerformOperation { .session = 8, .operation = EngineOperation::UseLightColors },
        // A row's id is signed: rows the host pushed above its origin have negative ones.
        PerformOperation { .session = 7,
                           .operation = EngineOperation::SetUserMark,
                           .row = RowAddress { .stableId = -12, .generation = 0x1'0000'0003 } },
        PermissionRequest {
            .session = 4,
            .hostId = "git@/usr/share/contour/extensions/git.wasm",
            .name = "git",
            .version = 1,
            .digest = "5f3c",
            .commands = { WireDeclaredCommand { .name = "status", .argv = { "git", "status" } } } },
        PermissionReply {
            .hostId = "git@/usr/share/contour/extensions/git.wasm", .digest = "5f3c", .grantState = 1 },
        Unsupported { .refusedSerial = 9, .ident = 200 },
        DaemonStatusRequest {},
        DaemonStatusReply { .releaseVersion = "0.8.1",
                            .processId = 4242,
                            .uptimeSeconds = 7385,
                            .socketPath = "/run/user/1000/contour/default",
                            .executablePath = "/s/bin/0.8.1-1a2b3c4d/bin/contour",
                            .logFile = "/run/user/1000/contour/default.log",
                            .sessions = 3,
                            .clients = 1,
                            .lifecycle = 2 },
        StopDaemon { .reason = 1 },
        SessionSettingsChanged {}, // back to the daemon's own
        SessionSettingsChanged {
            .sessionSettings =
                WireSessionSettings { .historyLineCount = -1,
                                      .terminalId = 1,
                                      .wordDelimiters = " ./",
                                      .frozenModes = { WireFrozenMode { .mode = 2026, .frozenAs = 0 } } } },
    };

    for (auto const& pdu: pdus)
        CHECK(roundTrip(pdu) == pdu);
}

TEST_CASE("a layout split pane must carry exactly two children", "[vthost][proto]")
{
    // A split pane (split != None) with the wrong child count, or an out-of-range
    // split state, must be rejected at decode: otherwise the layout converters index
    // children[0]/[1] out of bounds on the reconstructed tree.
    auto layoutWith = [](uint8_t split, std::vector<WirePane> children) {
        return DecodedPdu { LayoutState {
            .workspace = 1,
            .activeTab = 0,
            .tabs = { WireTab {
                .tabId = 1,
                .root = WirePane {
                    .paneId = 1, .split = split, .session = 0, .children = std::move(children) } } } } };
    };
    auto encodeThenDecode = [](DecodedPdu const& pdu) {
        auto stream = Writer {};
        encodePdu(stream, 5, pdu);
        return decodePdu(stream.view());
    };
    auto const leafA = WirePane { .paneId = 2, .session = 100 };
    auto const leafB = WirePane { .paneId = 3, .session = 101 };

    SECTION("a split with no children is malformed")
    {
        CHECK(encodeThenDecode(layoutWith(2, {})).error() == DecodeError::MalformedPdu);
    }
    SECTION("a split with a single child is malformed")
    {
        CHECK(encodeThenDecode(layoutWith(2, { leafA })).error() == DecodeError::MalformedPdu);
    }
    SECTION("an out-of-range split state is malformed")
    {
        CHECK(encodeThenDecode(layoutWith(7, { leafA, leafB })).error() == DecodeError::MalformedPdu);
    }
    SECTION("a leaf carrying children is malformed")
    {
        CHECK(encodeThenDecode(layoutWith(0, { leafA, leafB })).error() == DecodeError::MalformedPdu);
    }
    SECTION("a well-formed binary split still decodes")
    {
        CHECK(encodeThenDecode(layoutWith(2, { leafA, leafB })).has_value());
    }
}

TEST_CASE("a SplitPane verb with an out-of-range orientation is malformed", "[vthost][proto]")
{
    // The verb's orientation is a vtworkspace::SplitState value: exactly 1 (Horizontal)
    // or 2 (Vertical), rejected at decode exactly like WirePane.split. An invalid
    // SplitState reaching the layout tree renders as a phantom leaf (orientation
    // 0 with children) or re-serializes as garbage every client rejects.
    auto encodeThenDecode = [](uint8_t orientation) {
        auto stream = Writer {};
        encodePdu(
            stream, 5, DecodedPdu { SplitPane { .session = 5, .orientation = orientation, .ratio = 5000 } });
        return decodePdu(stream.view());
    };

    SECTION("a None orientation is malformed")
    {
        CHECK(encodeThenDecode(0).error() == DecodeError::MalformedPdu);
    }
    SECTION("an out-of-range orientation is malformed")
    {
        CHECK(encodeThenDecode(3).error() == DecodeError::MalformedPdu);
        CHECK(encodeThenDecode(255).error() == DecodeError::MalformedPdu);
    }
    SECTION("Horizontal and Vertical still decode")
    {
        CHECK(encodeThenDecode(1).has_value());
        CHECK(encodeThenDecode(2).has_value());
    }
}

TEST_CASE("an engine operation this build does not know is carried, not refused", "[vthost][proto]")
{
    // What an operation means is the host's to judge, as an unknown PDU is: refusing the frame here would end
    // the connection over one request a newer client made.
    auto stream = Writer {};
    encodePdu(stream,
              5,
              DecodedPdu { PerformOperation {
                  .session = 3, .operation = static_cast<EngineOperation>(200), .text = {} } });
    auto const decoded = decodePdu(stream.view());
    REQUIRE(decoded.has_value());
    auto const* request = std::get_if<PerformOperation>(&decoded->pdu);
    REQUIRE(request != nullptr);
    CHECK(std::to_underlying(request->operation) == 200);
    CHECK(request->session == 3);
}

TEST_CASE("a notification's occasion survives the wire", "[vthost][proto]")
{
    for (auto const occasion: { NotifyOccasion::Unstated,
                                NotifyOccasion::Always,
                                NotifyOccasion::Unfocused,
                                NotifyOccasion::Invisible })
    {
        INFO("occasion " << int { std::to_underlying(occasion) });
        auto const pdu =
            DecodedPdu { SessionNotify { .session = 4, .title = "t", .body = "b", .occasion = occasion } };
        CHECK(roundTrip(pdu) == pdu);
    }
}

TEST_CASE("a notification occasion this build does not know is carried, not refused", "[vthost][proto]")
{
    // What it means is the client's to judge: refusing the frame here would end the connection over one
    // notification a newer daemon sent.
    auto stream = Writer {};
    encodePdu(stream,
              0,
              DecodedPdu { SessionNotify {
                  .session = 3, .title = "t", .body = "b", .occasion = static_cast<NotifyOccasion>(200) } });
    auto const decoded = decodePdu(stream.view());
    REQUIRE(decoded.has_value());
    auto const* notify = std::get_if<SessionNotify>(&decoded->pdu);
    REQUIRE(notify != nullptr);
    CHECK(std::to_underlying(notify->occasion) == 200);
    CHECK(notify->body == "b");
}

TEST_CASE("Proto.permissionPdu.roundtrip", "[vthost][proto][extensions]")
{
    SECTION("a request carries who asks, the digest the answer binds to, and every argv template whole")
    {
        // Elements the prompt must still tell apart: an empty one, one holding a space, a placeholder.
        auto const request = DecodedPdu { PermissionRequest {
            .session = 7,
            .hostId = "git@/usr/share/contour/extensions/git.wasm",
            .name = "git",
            .version = 1,
            .digest = "9b74c9897bac770ffc029102a200c5de",
            .commands = {
                WireDeclaredCommand { .name = "status",
                                      .argv = { "git", "-C", "{dir}", "status", "--porcelain=v2" } },
                WireDeclaredCommand { .name = "odd", .argv = { "", "a b" } },
                WireDeclaredCommand { .name = "none", .argv = {} } } } };
        CHECK(roundTrip(request) == request);
    }

    SECTION("a request carries the control permissions it asks for")
    {
        auto const request = DecodedPdu { PermissionRequest { .session = 7,
                                                              .hostId = "agent@/x.wasm",
                                                              .name = "agent",
                                                              .version = 1,
                                                              .digest = "d1",
                                                              .commands = {},
                                                              .control = { "read", "input" } } };
        CHECK(roundTrip(request) == request);
    }

    SECTION("an older sender's request, which ends before the control permissions, asks for none")
    {
        auto const request =
            PermissionRequest { .session = 7,
                                .hostId = "git@/x.wasm",
                                .name = "git",
                                .version = 1,
                                .digest = "d1",
                                .commands = { WireDeclaredCommand { .name = "status", .argv = { "git" } } },
                                .control = {} };
        // The empty list is one byte, its count.
        CHECK(decodeAs<PermissionRequest>(encodeWithoutTrailingField(request, 1)) == request);
    }

    SECTION("a reply carries each answer")
    {
        for (auto const state:
             { vthost::GrantState::Pending, vthost::GrantState::Granted, vthost::GrantState::Denied })
        {
            auto const reply = DecodedPdu { PermissionReply {
                .hostId = "git@/x.wasm", .digest = "d1", .grantState = std::to_underlying(state) } };
            auto const decoded = roundTrip(reply);
            CHECK(decoded == reply);
            CHECK(vthost::grantStateOf(std::get<PermissionReply>(decoded).grantState) == state);
        }
    }

    SECTION("an answer byte no GrantState has decodes to none: total, as the status-display bytes are")
    {
        // Carried rather than refused, so that a newer client's answer does not end the connection; the
        // host then records nothing for it.
        for (auto const wire: { uint8_t { 3 }, uint8_t { 0x80 }, uint8_t { 0xFF } })
        {
            auto const decoded = roundTrip(
                DecodedPdu { PermissionReply { .hostId = "h", .digest = "d", .grantState = wire } });
            auto const* const reply = std::get_if<PermissionReply>(&decoded);
            REQUIRE(reply != nullptr);
            CHECK(reply->grantState == wire);
            CHECK_FALSE(vthost::grantStateOf(reply->grantState).has_value());
        }
    }
}

// A split ratio crosses the wire quantized to 1/10000, and a client decides whether to report a
// dragged divider by comparing its own ratio against the one the server last sent. That comparison is
// only sound if both ends quantize identically -- which is why there is ONE spelling of each
// direction, and why a value that survives a round trip must compare equal on the second one.
TEST_CASE("a split ratio survives the wire quantization", "[vthost][proto]")
{
    SECTION("every ratio a pane can hold round-trips back to itself")
    {
        // The whole band vtworkspace::Pane::setRatio clamps into, not a hand-picked sample: this is
        // the property the client's convergence rests on, so a gap in it is a divider two clients
        // would trade back and forth forever.
        auto stable = true;
        for (auto const wire: std::views::iota(uint16_t { 500 }, uint16_t { 9501 }))
            stable = stable && toWireRatio(fromWireRatio(wire)) == wire;
        CHECK(stable);
    }
    SECTION("an arbitrary drag settles after ONE quantization")
    {
        // A drag lands between two wire steps; the comparison must agree on the second pass rather
        // than differ forever.
        for (auto const ratio: { 0.05, 0.5, 0.61237, 0.95 })
        {
            auto const wire = toWireRatio(ratio);
            CHECK(toWireRatio(fromWireRatio(wire)) == wire);
        }
    }
    SECTION("a degenerate value decodes to an even split rather than a collapsed pane")
    {
        CHECK(fromWireRatio(0) == 0.5);
        CHECK(fromWireRatio(10000) == 0.5);
        CHECK(fromWireRatio(60000) == 0.5);
    }
    SECTION("a nonsense ratio saturates instead of wrapping the narrowing conversion")
    {
        CHECK(toWireRatio(-1.0) == 0);
        CHECK(toWireRatio(0.0) == 0);
        CHECK(toWireRatio(7.5) == 10000);
        CHECK(toWireRatio(std::numeric_limits<double>::quiet_NaN()) == 0);
    }
}

TEST_CASE("a blank line needs no cells on the wire", "[vthost][proto]")
{
    auto blank = WireLine {};
    blank.stableId = 12;
    blank.columns = 80;
    auto delta = Delta {};
    delta.lines = { blank };
    auto const pdu = DecodedPdu { delta };
    CHECK(roundTrip(pdu) == pdu);
}

TEST_CASE("an unknown ident decodes to Invalid and keeps the stream in sync", "[vthost][proto]")
{
    // A future PDU with a body this decoder has never heard of.
    auto body = Writer {};
    body.string("from the future");
    auto stream = Writer {};
    writeFrame(stream, 3, 999, body.view());
    encodePdu(stream, 4, DecodedPdu { FetchImage { .imageId = 1 } }); // a known one behind it

    auto const first = decodePdu(stream.view());
    REQUIRE(first.has_value());
    CHECK(first->pdu == DecodedPdu { Invalid { .ident = 999 } });

    // The unknown frame's size was still consumed exactly, so the next decode works.
    auto const second = decodePdu(stream.view().subspan(first->consumed));
    REQUIRE(second.has_value());
    CHECK(second->pdu == DecodedPdu { FetchImage { .imageId = 1 } });
}

TEST_CASE("an Unsupported names the refused frame and its tag", "[vthost][proto][negotiation]")
{
    auto const unsupported = Unsupported { .refusedSerial = 9, .ident = 200 };
    auto body = Writer {};
    body.varint(9);
    body.varint(200);
    CHECK(bodyOf(DecodedPdu { unsupported })
          == std::vector<std::byte>(body.view().begin(), body.view().end()));
    CHECK(decodeAs<Unsupported>(frameOf(PduType::Unsupported, body.view())) == unsupported);
    CHECK(std::to_underlying(PduType::Unsupported) == 24);
}

TEST_CASE("a Control-role ClientHello round-trips and an absent role reads as Attach", "[vthost][proto]")
{
    auto const hello = ClientHello { .role = ConnectionRole::Control };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    // A hello encoded before the field existed: everything up to the role, nothing after -- neither
    // the role, the absent client area's presence byte, the intent (kind, count) nor the empty profile.
    auto const legacy = encodeWithoutTrailingField(
        DecodedPdu { ClientHello { .role = ConnectionRole::Control } }, /*bytesToDrop=*/5);
    CHECK(decodeAs<ClientHello>(legacy).role == ConnectionRole::Attach);
}

TEST_CASE("a ClientHello's color preference round-trips, and an older sender's hello states none",
          "[vthost][proto][colors]")
{
    for (auto const preference: { WireColorPreference::Dark, WireColorPreference::Light })
    {
        auto const hello = ClientHello { .profileName = "work", .colorPreference = preference };
        CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    }
    // A hello from before the field: everything up to the profile name, and not the byte after it.
    auto const legacy = encodeWithFieldsCut(
        DecodedPdu { ClientHello { .profileName = "work", .colorPreference = WireColorPreference::Dark } },
        [](auto) { return std::size_t { 1 }; });
    auto const decoded = decodeAs<ClientHello>(legacy);
    CHECK(decoded.profileName == "work");
    CHECK(decoded.colorPreference == WireColorPreference::Unstated);
    // A value a later version numbers reads as stating none, rather than ending the connection.
    auto const later =
        encodeWithFieldsEdited(DecodedPdu { ClientHello { .colorPreference = WireColorPreference::Dark } },
                               [](std::span<std::byte const> fields) {
                                   auto changed = std::vector<std::byte>(fields.begin(), fields.end());
                                   changed.back() = std::byte { 9 };
                                   return changed;
                               });
    CHECK(decodeAs<ClientHello>(later).colorPreference == WireColorPreference::Unstated);
}

TEST_CASE("a cell pixel size round-trips on ClientHello, ResizeRequest and ResizePane, absent or stated",
          "[vthost][proto][cellsize]")
{
    auto const size = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 9, .height = 18 } };
    for (auto const& pdu:
         { DecodedPdu { ClientHello { .profileName = "work", .cellPixelSize = size } },
           DecodedPdu { ClientHello { .profileName = "work" } },
           DecodedPdu { ResizeRequest { .columns = 120, .lines = 40, .cellPixelSize = size } },
           DecodedPdu { ResizeRequest { .columns = 120, .lines = 40 } },
           DecodedPdu { ResizePane { .session = 4, .columns = 60, .lines = 20, .cellPixelSize = size } },
           DecodedPdu { ResizePane { .session = 4, .columns = 60, .lines = 20 } } })
        CHECK(roundTrip(pdu) == pdu);
}

TEST_CASE("a ResizeRequest and ResizePane of the old layout decode with no cell pixel size",
          "[vthost][proto][cellsize]")
{
    auto const size = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 9, .height = 18 } };
    // The size is two one-byte varints at the body's end; the old layout has neither.
    auto const request = encodeWithFieldsCut(
        DecodedPdu { ResizeRequest { .columns = 120, .lines = 40, .cellPixelSize = size } },
        [](auto) { return std::size_t { 2 }; });
    CHECK(decodeAs<ResizeRequest>(request)
          == ResizeRequest { .columns = 120, .lines = 40, .cellPixelSize = std::nullopt });
    auto const pane = encodeWithFieldsCut(
        DecodedPdu { ResizePane { .session = 4, .columns = 60, .lines = 20, .cellPixelSize = size } },
        [](auto) { return std::size_t { 2 }; });
    CHECK(decodeAs<ResizePane>(pane)
          == ResizePane { .session = 4, .columns = 60, .lines = 20, .cellPixelSize = std::nullopt });
}

TEST_CASE("a ClientHello that ends at the color preference decodes with no cell pixel size",
          "[vthost][proto][cellsize]")
{
    // Every negotiating client released before the cell size ends its hello here.
    auto const hello = encodeWithFieldsCut(
        DecodedPdu { ClientHello { .profileName = "work",
                                   .colorPreference = WireColorPreference::Dark,
                                   .cellPixelSize = WireCellPixelSize { .width = 9, .height = 18 } } },
        [](auto) { return std::size_t { 2 }; });
    auto const decoded = decodeAs<ClientHello>(hello);
    CHECK(decoded.cellPixelSize == std::nullopt);
    CHECK(decoded.colorPreference == WireColorPreference::Dark);
    CHECK(decoded.profileName == "work");
}

TEST_CASE("a stated 0x0 cell pixel size decodes as none", "[vthost][proto][cellsize]")
{
    auto const zero = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 0, .height = 0 } };
    auto const whole = [](DecodedPdu const& pdu) {
        return encodeWithFieldsCut(pdu, [](auto) { return std::size_t { 0 }; });
    };
    CHECK(decodeAs<ClientHello>(whole(DecodedPdu { ClientHello { .cellPixelSize = zero } })).cellPixelSize
          == std::nullopt);
    CHECK(decodeAs<ResizeRequest>(
              whole(DecodedPdu { ResizeRequest { .columns = 80, .lines = 24, .cellPixelSize = zero } }))
              .cellPixelSize
          == std::nullopt);
    CHECK(decodeAs<ResizePane>(whole(DecodedPdu { ResizePane {
                                   .session = 4, .columns = 60, .lines = 20, .cellPixelSize = zero } }))
              .cellPixelSize
          == std::nullopt);
}

TEST_CASE("a truncated cell pixel size is a decode error", "[vthost][proto][cellsize]")
{
    auto const size = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 9, .height = 18 } };
    // Only the width varint survives.
    auto const request = encodeWithFieldsCut(
        DecodedPdu { ResizeRequest { .columns = 120, .lines = 40, .cellPixelSize = size } },
        [](auto) { return std::size_t { 1 }; });
    auto const pane = encodeWithFieldsCut(
        DecodedPdu { ResizePane { .session = 4, .columns = 60, .lines = 20, .cellPixelSize = size } },
        [](auto) { return std::size_t { 1 }; });
    auto const hello = encodeWithFieldsCut(DecodedPdu { ClientHello { .cellPixelSize = size } },
                                           [](auto) { return std::size_t { 1 }; });
    for (auto const& frame: { request, pane, hello })
    {
        auto const decoded = decodePdu(frame);
        CHECK_FALSE(decoded.has_value());
    }
}

TEST_CASE("a ClientHello's working directory round-trips, with or without a cell pixel size",
          "[vthost][proto][cwd]")
{
    auto const size = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 9, .height = 18 } };
    for (auto const& hello:
         { ClientHello { .profileName = "work", .workingDirectory = "/home/user/docs" },
           ClientHello {
               .profileName = "work", .cellPixelSize = size, .workingDirectory = "/home/user/docs" } })
        CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
}

TEST_CASE("a ClientHello that states no working directory encodes as it did before the field",
          "[vthost][proto][cwd]")
{
    // The directory travels only when stated: a hello without one ends at the color preference (no cell) or
    // the cell size, the bytes every daemon predating the field has always read.
    auto const withoutDirectory = encodeWithFieldsCut(
        DecodedPdu { ClientHello { .profileName = "work", .colorPreference = WireColorPreference::Dark } },
        [](auto) { return std::size_t { 0 }; });
    auto const withDirectory = encodeWithFieldsCut(
        DecodedPdu { ClientHello {
            .profileName = "work", .colorPreference = WireColorPreference::Dark, .workingDirectory = "/d" } },
        [](auto) { return std::size_t { 0 }; });
    // The stated directory adds the 0x0 cell (two varints) and the string (length varint and its two bytes).
    CHECK(withDirectory.size() == withoutDirectory.size() + 2 + 1 + 2);
    CHECK(decodeAs<ClientHello>(withoutDirectory).workingDirectory.empty());
}

TEST_CASE("a ClientHello that ends at the cell pixel size decodes with no working directory",
          "[vthost][proto][cwd]")
{
    // Every negotiating client released before the working directory ends its hello at the cell size.
    auto const size = std::optional<WireCellPixelSize> { WireCellPixelSize { .width = 9, .height = 18 } };
    // The string "/d": its length varint and its two bytes.
    auto const hello = encodeWithFieldsCut(
        DecodedPdu { ClientHello { .profileName = "work", .cellPixelSize = size, .workingDirectory = "/d" } },
        [](auto) { return std::size_t { 3 }; });
    auto const decoded = decodeAs<ClientHello>(hello);
    CHECK(decoded.workingDirectory.empty());
    CHECK(decoded.cellPixelSize == size);
    CHECK(decoded.profileName == "work");
}

TEST_CASE("a ClientHello's client area round-trips and an absent one decodes as none", "[vthost][proto]")
{
    auto const hello = ClientHello { .clientArea = WireClientArea { .columns = 132, .lines = 43 } };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    // A phase-2 hello: everything up to the role, and no presence byte after it (nor the intent and
    // profile that follow it now).
    auto const legacy = encodeWithoutTrailingField(
        DecodedPdu { ClientHello { .role = ConnectionRole::Control } }, /*bytesToDrop=*/4);
    auto const decoded = decodeAs<ClientHello>(legacy);
    CHECK(decoded.role == ConnectionRole::Control);
    CHECK(decoded.clientArea == std::nullopt);
    // The area is a presence byte, then two varints.
    auto const withArea = bodyOf(DecodedPdu { hello });
    auto const withoutArea = bodyOf(DecodedPdu { ClientHello {} });
    CHECK(withArea.size() == withoutArea.size() + 3); // varint 132 is two bytes, varint 43 one
}

TEST_CASE("a ClientHello whose client area is cut short is malformed", "[vthost][proto]")
{
    auto const cut = encodeWithoutTrailingField(
        DecodedPdu { ClientHello { .clientArea = WireClientArea { .columns = 80, .lines = 25 } } },
        /*bytesToDrop=*/4); // the intent and the profile, and the area's lines
    CHECK_FALSE(decodePdu(cut).has_value());
}

TEST_CASE("an unknown ConnectionRole byte reads as Control, never as Attach", "[vthost][proto]")
{
    auto const future = encodeWithFieldsEdited(DecodedPdu { ClientHello { .role = ConnectionRole::Control } },
                                               [](std::span<std::byte const> fields) {
                                                   auto edited =
                                                       std::vector<std::byte>(fields.begin(), fields.end());
                                                   // The role, just before the area's presence byte, the
                                                   // intent's kind and count, and the empty profile.
                                                   edited.rbegin()[4] = std::byte { 7 };
                                                   return edited;
                                               });
    CHECK(decodeAs<ClientHello>(future).role == ConnectionRole::Control);
}

TEST_CASE("ServerHello carries the daemon's release version, defaulting to empty", "[vthost][proto]")
{
    auto const hello = ServerHello { .releaseVersion = "0.8.1" };
    CHECK(std::get<ServerHello>(roundTrip(DecodedPdu { hello })).releaseVersion == "0.8.1");
    // The release string (length byte and five characters), and the followed-workspace count, the instance,
    // the two restored counts and the consent nonce's presence byte behind it.
    auto const legacy = encodeWithoutTrailingField(DecodedPdu { hello }, /*bytesToDrop=*/11);
    CHECK(decodeAs<ServerHello>(legacy).releaseVersion.empty());
}

TEST_CASE("the daemon-control PDUs round-trip", "[vthost][proto]")
{
    auto const request = DecodedPdu { DaemonStatusRequest {} };
    CHECK(roundTrip(request) == request);
    auto const reply = DecodedPdu { DaemonStatusReply { .releaseVersion = "0.8.1",
                                                        .processId = 4242,
                                                        .uptimeSeconds = 7385,
                                                        .socketPath = "/run/user/1000/contour/default",
                                                        .executablePath = "/s/bin/0.8.1-1a2b3c4d/bin/contour",
                                                        .logFile = "/run/user/1000/contour/default.log",
                                                        .sessions = 3,
                                                        .clients = 1,
                                                        .lifecycle = 2 } };
    CHECK(roundTrip(reply) == reply);
    auto const stop = DecodedPdu { StopDaemon { .reason = 1 } };
    CHECK(roundTrip(stop) == stop);
}

TEST_CASE("DaemonStatusReply carries the upgrade record, and a body from before it reads as none",
          "[vthost][proto][upgrade]")
{
    auto const recorded = DaemonStatusReply { .releaseVersion = "0.8.1",
                                              .processId = 4242,
                                              .sessions = 1,
                                              .lifecycle = 0,
                                              .upgrade = DaemonUpgradeRecord { .generation = 3,
                                                                               .attempts = 4,
                                                                               .lastFailure = 10,
                                                                               .lastFailureDetail = "x" } };
    CHECK(roundTrip(DecodedPdu { recorded }) == DecodedPdu { recorded });
    // A fresh daemon with no failure states it all the same: told apart from one that says nothing.
    auto fresh = recorded;
    fresh.upgrade = DaemonUpgradeRecord {};
    CHECK(std::get<DaemonStatusReply>(roundTrip(DecodedPdu { fresh })).upgrade == DaemonUpgradeRecord {});

    // A daemon from before the record ends the body where it starts: two varint bytes, one byte, and a string
    // of one byte behind its one-byte length.
    auto legacy = recorded;
    legacy.upgrade = std::nullopt;
    CHECK(decodeAs<DaemonStatusReply>(encodeWithoutTrailingField(DecodedPdu { recorded }, /*bytesToDrop=*/5))
          == legacy);
    CHECK(roundTrip(DecodedPdu { legacy }) == DecodedPdu { legacy });
}

TEST_CASE("the daemon-control tags are pinned", "[vthost][proto]")
{
    STATIC_CHECK(std::to_underlying(PduType::DaemonStatusRequest) == 25);
    STATIC_CHECK(std::to_underlying(PduType::DaemonStatusReply) == 26);
    STATIC_CHECK(std::to_underlying(PduType::StopDaemon) == 27);
}

TEST_CASE("the upgrade PDUs round-trip and keep their tags", "[vthost][proto][upgrade]")
{
    STATIC_CHECK(std::to_underlying(PduType::UpgradeDaemon) == 41);
    STATIC_CHECK(std::to_underlying(PduType::UpgradeDaemonReply) == 42);
    STATIC_CHECK(std::to_underlying(PduType::DaemonUpgrading) == 43);
    auto const request = DecodedPdu { UpgradeDaemon { .imageId = "0.9.0-0123abcd" } };
    CHECK(roundTrip(request) == request);
    auto const bare = DecodedPdu { UpgradeDaemon {} };
    CHECK(roundTrip(bare) == bare);
    auto const reply = DecodedPdu { UpgradeDaemonReply { .result = 6, .detail = "a session is starting" } };
    CHECK(roundTrip(reply) == reply);
    auto const started = DecodedPdu { UpgradeDaemonReply {} };
    CHECK(roundTrip(started) == started);
    auto const announce = DecodedPdu { DaemonUpgrading { .toRelease = "0.9.0" } };
    CHECK(roundTrip(announce) == announce);
}

TEST_CASE("a known PDU with bytes appended by a newer peer decodes as the PDU",
          "[vthost][proto][negotiation]")
{
    auto examples = vthost::testing::everyAlternative();
    // A LayoutState's appended field follows its served tabs, which a newer peer writes first (empty as a 0
    // count): the shape with them is the one a field is appended to.
    examples.emplace_back(PduType::LayoutState, DecodedPdu { vthost::testing::servedLayoutState() });
    for (auto const& [tag, pdu]: examples)
    {
        INFO("PDU " << std::to_underlying(tag));
        if (auto const* layout = std::get_if<LayoutState>(&pdu); layout != nullptr && layout->served.empty())
            continue;
        auto const frame = encodeWithFieldAppended(pdu);
        auto const decoded = decodePdu(frame);
        REQUIRE(decoded);
        CHECK(decoded->pdu == pdu);
        CHECK(decoded->consumed == frame.size());
    }
}

TEST_CASE("a LayoutState from a newer peer appends after an empty served list", "[vthost][proto][served]")
{
    // The catalog's shape, without served tabs: the newer peer writes the list as a 0 count, then its field.
    auto const examples = vthost::testing::everyAlternative();
    auto const example =
        std::ranges::find(examples, PduType::LayoutState, [](auto const& entry) { return entry.first; });
    REQUIRE(example != examples.end());
    auto const layout = std::get<LayoutState>(example->second);
    REQUIRE(layout.served.empty());
    auto const frame = encodeWithFieldsEdited(DecodedPdu { layout }, [](std::span<std::byte const> fields) {
        auto grown = std::vector<std::byte>(fields.begin(), fields.end());
        grown.push_back(std::byte { 0x00 }); // the served list: empty
        grown.push_back(std::byte { 0x2A }); // the newer field
        return grown;
    });
    CHECK(decodeAs<LayoutState>(frame) == layout);
    CHECK(roundTrip(DecodedPdu { vthost::testing::servedLayoutState() })
          == DecodedPdu { vthost::testing::servedLayoutState() });
}

TEST_CASE("the frame helpers build what they say", "[vthost][proto][negotiation]")
{
    auto const input = Input { .session = 7, .data = bytes("ls\r") };
    auto const body = bodyOf(input);

    SECTION("frameOf and decodeAs")
    {
        auto const frame = frameOf(PduType::Input, body, 9);
        CHECK(decodeAs<Input>(frame) == input);
        CHECK(decodePdu(frame)->serial == 9);
        CHECK(decodePdu(frameOf(PduType::Input, body))->serial == 5);
    }
    SECTION("encodeWithoutTrailingField cuts a plain body at its end")
    {
        auto const frame = encodeWithoutTrailingField(input, 2);
        auto const shortened = readFrame(frame);
        REQUIRE(shortened);
        CHECK(shortened->body.size() == body.size() - 2);
        CHECK(std::ranges::equal(shortened->body, std::span { body }.first(body.size() - 2)));
    }
    SECTION("encodeWithoutTrailingField cuts a hello's blob and rewrites its length")
    {
        auto const hello = ServerHello { .agreedVersion = 4,
                                         .versions = { 4, 4 },
                                         .machineId = "m",
                                         .hostname = "zeta",
                                         .releaseVersion = "r" };
        // "r", "zeta" and their lengths, the followed-workspace count, the instance, the two restored
        // counts and the consent nonce's presence byte
        auto const frame = encodeWithoutTrailingField(hello, 12);
        CHECK(readFrame(frame)->body.size() == bodyOf(hello).size() - 12);
        auto expected = hello;
        expected.hostname.clear();
        expected.releaseVersion.clear();
        CHECK(decodeAs<ServerHello>(frame) == expected);
    }
    SECTION("encodeWithoutTrailingField on a ClientHello keeps its closing byte")
    {
        auto const hello =
            ClientHello { .versions = { 4, 6 },
                          .capabilities = { .idents = { 1, 77 } },
                          .token = "tok",
                          .sessionSettings = WireSessionSettings { .historyLineCount = 5000 } };
        auto const settingsSize =
            bodyOf(
                ClientHello { .versions = { 4, 6 }, .capabilities = { .idents = { 1, 77 } }, .token = "tok" })
                .size();
        auto const dropped =
            bodyOf(hello).size() - settingsSize + 6; // the settings, less the absent byte, the role, the
                                                     // absent client area, the intent and the empty profile
        auto expected = hello;
        expected.sessionSettings.reset();
        CHECK(decodeAs<ClientHello>(encodeWithoutTrailingField(hello, dropped)) == expected);

        auto const noToken = encodeWithoutTrailingField(hello, dropped + 4); // and the token "tok"
        expected.token.clear();
        CHECK(decodeAs<ClientHello>(noToken) == expected);
    }
    SECTION("encodeWithoutTrailingString drops exactly the named last string")
    {
        auto const hello = ClientHello { .token = "tok", .profileName = "work" };
        auto const frame = encodeWithoutTrailingString(hello, "work");
        // The profile string (length byte and four letters) and the color preference after it.
        CHECK(readFrame(frame)->body.size() == bodyOf(hello).size() - 6);
        auto expected = hello;
        expected.profileName.clear();
        CHECK(decodeAs<ClientHello>(frame) == expected);
    }
    SECTION("encodeWithFieldAppended grows a plain body at its end, and a hello's blob")
    {
        auto const frame = encodeWithFieldAppended(input);
        auto const grown = readFrame(frame);
        REQUIRE(grown);
        CHECK(grown->body.size() == body.size() + 1);
        CHECK(grown->body.back() == std::byte { 0x2A });

        auto const hello = ServerHello { .agreedVersion = 4, .versions = { 4, 4 }, .hostname = "zeta" };
        auto const helloBody = bodyOf(hello);
        auto const helloFrame = encodeWithFieldAppended(hello);
        auto const grownHello = readFrame(helloFrame);
        REQUIRE(grownHello);
        CHECK(grownHello->body.size() == helloBody.size() + 1);
        auto in = Reader { grownHello->body };
        CHECK(in.u32() == NegotiatingHelloMarker);
        auto const fields = in.blob();
        REQUIRE(fields);
        CHECK(fields->back() == std::byte { 0x2A });
    }
    SECTION("the surviving fields of a shortened plain body still decode")
    {
        auto const frame = encodeWithoutTrailingField(input, 0);
        CHECK(decodeAs<Input>(frame) == input);
    }
}

// ---------------------------------------------------------------------------------------------
// The handshake across protocol versions. Codecs 1 (contour 0.7.0), 2 (contour 0.8.0) and 3 predate
// negotiation, and a daemon of any of them keeps running across an upgrade: each must read a negotiating
// hello far enough to refuse it, and a client of each must read the refusal it is sent.
// ---------------------------------------------------------------------------------------------

namespace
{
/// @return The frame @p pdu, a negotiating hello, encodes to, with a field a newer peer appended at the
///         end of its field blob.
std::vector<std::byte> withAppendedField(PduType tag, DecodedPdu const& pdu)
{
    auto const body = bodyOf(pdu);
    auto in = Reader { body };
    auto const marker = in.u32();
    auto const fields = in.blob();
    REQUIRE(marker.has_value());
    REQUIRE(fields.has_value());
    auto const rest = in.bytes(in.remaining());
    REQUIRE(rest.has_value());

    auto grown = Writer {};
    grown.bytes(*fields);
    grown.string("a field this version has never heard of");
    grown.varint(4711);
    auto out = Writer {};
    out.u32(*marker);
    out.blob(grown.view());
    out.bytes(*rest);
    return frameOf(tag, out.view());
}
} // namespace

TEST_CASE("a negotiating ClientHello round-trips with ranges and capabilities",
          "[vthost][proto][negotiation]")
{
    auto const hello =
        ClientHello { .versions = { 4, 6 }, .capabilities = { .idents = { 1, 4711 } }, .token = "t" };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
}

TEST_CASE("a negotiating ServerHello round-trips with ranges and capabilities",
          "[vthost][proto][negotiation]")
{
    auto const hello = ServerHello { .agreedVersion = 4,
                                     .versions = { 4, 6 },
                                     .capabilities = { .idents = { 1, 4711 } },
                                     .machineId = "3deb5353d3ba43d08201c136a47ead7b",
                                     .hostname = "zeta" };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
}

TEST_CASE("every pre-negotiation daemon reads our ClientHello far enough to refuse it",
          "[vthost][proto][negotiation]")
{
    // Each reads a hello whole before it checks the version, 0.7.0 refusing a byte too many: only a hello
    // it reads gets its version back, and with it the client's "daemon speaks codec vN".
    auto const body = bodyOf(ClientHello {});
    CHECK(vthost::testing::shippedClientHelloVersion(body) == NegotiatingHelloMarker); // 0.7.0
    CHECK(vthost::testing::codec2ClientHelloVersion(body) == NegotiatingHelloMarker);
    CHECK(vthost::testing::codec3ClientHelloVersion(body) == NegotiatingHelloMarker);

    // Session settings and capabilities change nothing about that.
    auto const full = bodyOf(ClientHello {
        .capabilities = CapabilitySet::of({ Capability::ExtensionPermissions }),
        .token = "s3cr3t",
        .sessionSettings = WireSessionSettings { .historyLineCount = 5000, .sixelScrolling = 0 } });
    CHECK(vthost::testing::shippedClientHelloVersion(full) == NegotiatingHelloMarker);
    CHECK(vthost::testing::codec2ClientHelloVersion(full) == NegotiatingHelloMarker);
    CHECK(vthost::testing::codec3ClientHelloVersion(full) == NegotiatingHelloMarker);
}

TEST_CASE("a pre-negotiation client reads a VersionAlone ServerHello", "[vthost][proto][negotiation]")
{
    auto const body = bodyOf(ServerHello { .layout = HelloLayout::VersionAlone });
    CHECK(vthost::testing::shippedServerHelloVersion(body) == NegotiatingHelloMarker);
    CHECK(vthost::testing::codec2ServerHelloVersion(body) == NegotiatingHelloMarker);
    CHECK(vthost::testing::codec3ServerHelloVersion(body) == NegotiatingHelloMarker);
}

TEST_CASE("a VersionAlone ServerHello is its version and nothing else", "[vthost][proto][negotiation]")
{
    // Whatever else the struct holds stays off the wire: a refusal names no machine.
    auto const body =
        bodyOf(ServerHello { .layout = HelloLayout::VersionAlone,
                             .agreedVersion = 4,
                             .capabilities = CapabilitySet::of({ Capability::ExtensionPermissions }),
                             .machineId = "3deb5353d3ba43d08201c136a47ead7b",
                             .hostname = "zeta" });
    CHECK(body.size() == sizeof(uint32_t));
}

TEST_CASE("an old daemon's answer decodes as VersionAlone with its version", "[vthost][proto][negotiation]")
{
    auto const answerOf = [](std::vector<std::byte> const& frame) {
        auto const decoded = decodePdu(frame);
        REQUIRE(decoded);
        return std::get<ServerHello>(decoded->pdu);
    };
    SECTION("codec 3")
    {
        auto const hello = answerOf(vthost::testing::codec3ServerHello(1));
        CHECK(hello.layout == HelloLayout::VersionAlone);
        CHECK(hello.codecVersion == 3u);
        CHECK(hello.versions == VersionRange { 3, 3 });
        CHECK(hello.agreedVersion == 0u);
    }
    SECTION("codec 2")
    {
        auto const hello = answerOf(vthost::testing::codec2ServerHello(1));
        CHECK(hello.layout == HelloLayout::VersionAlone);
        CHECK(hello.codecVersion == 2u);
    }
    SECTION("contour 0.7.0")
    {
        auto const hello = answerOf(vthost::testing::shippedServerHello(1));
        CHECK(hello.layout == HelloLayout::VersionAlone);
        CHECK(hello.codecVersion == vthost::testing::ShippedProtocolVersion);
    }
    SECTION("a codec 3 daemon that names its machine")
    {
        // What follows another codec's version is that codec's own, consumed unread.
        auto body = Writer {};
        body.u32(3);
        body.string("3deb5353d3ba43d08201c136a47ead7b");
        body.string("zeta");
        auto const hello = answerOf(frameOf(PduType::ServerHello, body.view()));
        CHECK(hello.layout == HelloLayout::VersionAlone);
        CHECK(hello.codecVersion == 3u);
        CHECK(hello.machineId.empty());
    }
    SECTION("our marker with nothing after it")
    {
        auto body = Writer {};
        body.u32(NegotiatingHelloMarker);
        auto const hello = answerOf(frameOf(PduType::ServerHello, body.view()));
        CHECK(hello.layout == HelloLayout::VersionAlone);
        CHECK(hello.codecVersion == NegotiatingHelloMarker);
        CHECK(hello.agreedVersion == 0u);
    }
}

TEST_CASE("an old client's hello decodes with a single-version range", "[vthost][proto][negotiation]")
{
    auto const versionsOf = [](std::vector<std::byte> const& frame) {
        auto const decoded = decodePdu(frame);
        REQUIRE(decoded);
        auto const& hello = std::get<ClientHello>(decoded->pdu);
        // Nothing past the version is read: a token or settings of another codec are not ours to judge.
        CHECK(hello.token.empty());
        CHECK_FALSE(hello.sessionSettings.has_value());
        CHECK(hello.capabilities.idents.empty());
        return hello.versions;
    };
    CHECK(versionsOf(vthost::testing::codec3ClientHello(1)) == VersionRange { 3, 3 });
    CHECK(versionsOf(vthost::testing::codec2ClientHello(1)) == VersionRange { 2, 2 });
    CHECK(versionsOf(vthost::testing::shippedClientHello(1)) == VersionRange { 1, 1 });
}

TEST_CASE("a ClientHello leading with any value but the marker decodes as that version alone",
          "[vthost][proto][negotiation]")
{
    // Not only the smaller values of codecs 1 to 3: the marker is the one value that announces the
    // negotiating layout, and anything else is read no further than its version.
    auto body = Writer {};
    body.u32(NegotiatingHelloMarker + 1);
    body.string("a layout this version has never heard of");
    auto const decoded = decodePdu(frameOf(PduType::ClientHello, body.view()));
    REQUIRE(decoded.has_value());
    auto const& hello = std::get<ClientHello>(decoded->pdu);
    CHECK(hello.codecVersion == 5u);
    CHECK(hello.versions == VersionRange { 5, 5 });
    CHECK(hello.token.empty());
}

TEST_CASE("a hello with fields appended by a newer peer still decodes", "[vthost][proto][negotiation]")
{
    SECTION("ClientHello")
    {
        auto const hello = ClientHello {
            .versions = { 4, 9 },
            .capabilities = { .idents = { 1, 77 } },
            .token = "s3cr3t",
            .sessionSettings = WireSessionSettings { .historyLineCount = 5000 },
            // The fields this version knows, all stated: a byte after them is a newer peer's.
            .attachIntent = { .kind = AttachIntentKind::Resume, .workspace = 2, .daemonInstance = 3 },
            .cellPixelSize = WireCellPixelSize { .width = 9, .height = 18 },
            .workingDirectory = "/home/user",
            .keyProof = KeyProof { .publicKey = { std::byte { 1 } }, .signature = "sig" }
        };
        auto const decoded = decodePdu(withAppendedField(PduType::ClientHello, hello));
        REQUIRE(decoded.has_value());
        CHECK(decoded->pdu == DecodedPdu { hello });
    }
    SECTION("ServerHello")
    {
        auto const hello = ServerHello { .agreedVersion = 4,
                                         .versions = { 4, 9 },
                                         .capabilities = { .idents = { 1, 77 } },
                                         .machineId = "3deb5353d3ba43d08201c136a47ead7b",
                                         .hostname = "zeta" };
        auto const decoded = decodePdu(withAppendedField(PduType::ServerHello, hello));
        REQUIRE(decoded.has_value());
        CHECK(decoded->pdu == DecodedPdu { hello });
    }
}

TEST_CASE("a negotiating hello is still held to its frame", "[vthost][proto][negotiation]")
{
    // What the frame says around the blob is checked; only bytes AFTER the fields it knows are skipped.
    auto fields = Writer {};
    fields.varint(4); // min
    fields.varint(4); // max
    fields.varint(0); // no capabilities
    fields.string("s3cr3t");
    fields.u8(0); // no session settings
    auto body = Writer {};
    auto tag = PduType::ClientHello;

    SECTION("a ClientHello whose closing byte is not zero")
    {
        body.u32(NegotiatingHelloMarker);
        body.blob(fields.view());
        body.u8(1);
    }
    SECTION("a ClientHello claiming more capabilities than its blob holds")
    {
        auto lying = Writer {};
        lying.varint(4);
        lying.varint(4);
        lying.varint(1000);
        body.u32(NegotiatingHelloMarker);
        body.blob(lying.view());
        body.u8(0);
    }
    SECTION("a ClientHello whose version does not fit 32 bits")
    {
        auto wide = Writer {};
        wide.varint(4);
        wide.varint(uint64_t { 1 } << 40);
        wide.varint(0);
        wide.string("");
        wide.u8(0);
        body.u32(NegotiatingHelloMarker);
        body.blob(wide.view());
        body.u8(0);
    }
    auto const decoded = decodePdu(frameOf(tag, body.view()));
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() != DecodeError::NeedMoreData);
}

TEST_CASE("bytes after a hello's known fields are a newer peer's", "[vthost][proto][negotiation]")
{
    SECTION("a ClientHello with bytes after its closing byte")
    {
        auto body = bodyOf(ClientHello { .token = "tok" });
        body.push_back(std::byte { 0x2A });
        CHECK(decodeAs<ClientHello>(frameOf(PduType::ClientHello, body)).token == "tok");
    }
    SECTION("a ServerHello with bytes after its blob")
    {
        auto const hello = ServerHello { .agreedVersion = 4, .versions = { 4, 4 }, .machineId = "m" };
        auto body = bodyOf(hello);
        body.push_back(std::byte { 0x2A });
        CHECK(decodeAs<ServerHello>(frameOf(PduType::ServerHello, body)) == hello);
    }
}

TEST_CASE("a complete frame whose body runs short is malformed, not incomplete", "[vthost][proto]")
{
    // readFrame confirms the whole frame is buffered; a body shorter than the
    // structure it declares must therefore be fatal, NOT NeedMoreData — else
    // the pump co_awaits socket data that can never complete an already-whole
    // frame and the connection wedges forever.
    SECTION("a lying element count")
    {
        auto body = deltaHeaderBody();
        body.varint(3); // declares three lines ...
        // ... but no line bytes follow.
        auto stream = Writer {};
        writeFrame(stream, 1, std::to_underlying(PduType::Delta), body.view());

        auto const decoded = decodePdu(stream.view());
        REQUIRE(!decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("a truncated fixed field")
    {
        // FetchImage's body is a session varint then a u32 imageId; give the
        // u32 only two bytes so the scalar read hits end-of-body mid-value.
        auto body = Writer {};
        body.varint(0);
        body.u16(0x1234);
        auto stream = Writer {};
        writeFrame(stream, 1, std::to_underlying(PduType::FetchImage), body.view());

        auto const decoded = decodePdu(stream.view());
        REQUIRE(!decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }
}

TEST_CASE("an absurd element count fails cleanly without a huge allocation", "[vthost][proto]")
{
    // A malicious peer declares four billion lines in a byte-sized body. The
    // decoder must not reserve() four billion elements (bad_alloc thrown out
    // of the std::expected path kills the coroutine silently); the bounded
    // reserve caps at the remaining bytes and the loop trips MalformedPdu.
    auto body = deltaHeaderBody();
    body.varint(0xFFFFFFFFU);
    auto stream = Writer {};
    writeFrame(stream, 1, std::to_underlying(PduType::Delta), body.view());

    auto const decoded = decodePdu(stream.view());
    REQUIRE(!decoded.has_value());
    CHECK(decoded.error() == DecodeError::MalformedPdu);
}

TEST_CASE("an announced grid beyond MaxGridExtent is malformed", "[vthost][proto]")
{
    // The SERVER's announced dimensions were the one size on this wire nobody bounded, while the
    // client's PROPOSED ones were checked at 10000. That asymmetry mattered: the client sizes a
    // repaint buffer as lines * columns * 25 and hands the pair to a real terminal to allocate a
    // grid, so a daemon naming four billion columns steered its own client into an allocation it
    // cannot make. `assign` narrows with a plain static_cast, so the value need not even be
    // representable to arrive.
    auto const sessionStateWith = [](uint64_t columns, uint64_t lines) {
        auto body = Writer {};
        body.varint(9);       // session
        body.varint(columns); // columns
        body.varint(lines);   // lines
        body.u8(0);           // screenType
        body.svarint(0);      // cursorLine
        body.svarint(0);      // cursorColumn
        body.u8(0);           // cursorShape
        body.u8(1);           // cursorVisible
        body.string("");      // title
        body.u32(0);          // defaultForeground
        body.u32(0);          // defaultBackground
        body.varint(0);       // palette size
        body.string("");      // cwd
        body.u8(0);           // statusDisplayType
        body.u8(0);           // activeStatusDisplay
        body.u8(0);           // kittyKeyboardFlags
        body.u8(0);           // modifyOtherKeys
        // Hand-built, so this list must stay in step with encodeBody(Writer&, SessionState const&) —
        // a missing field makes the decode fail here rather than anywhere informative.
        body.u16(0);     // mouseProtocol
        body.u8(0);      // mouseTransport
        body.u8(0);      // mouseWheelMode
        body.u8(0);      // progressState
        body.u8(0);      // progressPercentage
        body.varint(0);  // contexts
        body.varint(0);  // contextChain
        body.svarint(0); // sessionEpoch
        body.svarint(0); // hostTime
        body.varint(0);  // commandBlockIdEpoch
        body.varint(0);  // commandBlocksFloor
        body.varint(0);  // commandBlocks
        auto stream = Writer {};
        writeFrame(stream, 1, std::to_underlying(PduType::SessionState), body.view());
        return stream;
    };

    SECTION("the largest sane grid still decodes")
    {
        auto const stream = sessionStateWith(MaxGridExtent, MaxGridExtent);
        auto const decoded = decodePdu(stream.view());
        REQUIRE(decoded.has_value());
        auto const* const state = std::get_if<SessionState>(&decoded->pdu);
        REQUIRE(state != nullptr);
        CHECK(state->columns == MaxGridExtent);
    }

    SECTION("a body that ends before the interrupted command decodes with it empty")
    {
        // sessionStateWith() stops after commandBlocks, as an older sender's body does.
        auto const stream = sessionStateWith(80, 24);
        auto const decoded = decodePdu(stream.view());
        REQUIRE(decoded.has_value());
        auto const* const state = std::get_if<SessionState>(&decoded->pdu);
        REQUIRE(state != nullptr);
        CHECK(state->interruptedCommand.empty());
    }

    SECTION("one column past it is refused")
    {
        auto const stream = sessionStateWith(MaxGridExtent + 1, 24);
        auto const decoded = decodePdu(stream.view());
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("a value too large for the field at all is refused, not truncated")
    {
        // 2^32 + 80 would land as 80 through the static_cast.
        auto const stream = sessionStateWith((uint64_t { 1 } << 32U) + 80, 24);
        auto const decoded = decodePdu(stream.view());
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }
}

TEST_CASE("serial zero marks an unsolicited push", "[vthost][proto]")
{
    auto stream = Writer {};
    encodePdu(stream, 0, DecodedPdu { ImageGone { .imageId = 5 } });
    auto const decoded = decodePdu(stream.view());
    REQUIRE(decoded.has_value());
    CHECK(decoded->serial == 0);
}

TEST_CASE("asSessionEvent projects the catalog onto the transient events", "[vthost][proto]")
{
    // The question a consumer asks once instead of testing each event tag itself.
    auto const bell = asSessionEvent(DecodedPdu { SessionBell { .session = 3 } });
    REQUIRE(bell.has_value());
    CHECK(std::holds_alternative<SessionBell>(*bell));
    CHECK(sessionOf(*bell) == 3);

    auto const notify =
        asSessionEvent(DecodedPdu { SessionNotify { .session = 4, .title = "t", .body = "b" } });
    REQUIRE(notify.has_value());
    CHECK(std::holds_alternative<SessionNotify>(*notify));
    CHECK(sessionOf(*notify) == 4);

    auto const clipboard =
        asSessionEvent(DecodedPdu { SessionClipboard { .session = 5, .selection = "c", .data = "x" } });
    REQUIRE(clipboard.has_value());
    CHECK(std::holds_alternative<SessionClipboard>(*clipboard));
    CHECK(sessionOf(*clipboard) == 5);

    // State rather than an event, but pushed per session the same way: a mirror applies it as it arrives.
    auto const echo = asSessionEvent(DecodedPdu { SessionInputEcho { .session = 6, .echo = 3 } });
    REQUIRE(echo.has_value());
    CHECK(std::holds_alternative<SessionInputEcho>(*echo));
    CHECK(sessionOf(*echo) == 6);

    auto const foreground =
        asSessionEvent(DecodedPdu { SessionForeground { .session = 7, .state = 2, .program = "vim" } });
    REQUIRE(foreground.has_value());
    CHECK(std::holds_alternative<SessionForeground>(*foreground));
    CHECK(sessionOf(*foreground) == 7);
}

TEST_CASE("asSessionEvent rejects everything that is not a session event", "[vthost][proto]")
{
    // Including Invalid, whose sole field happens to be a uint64_t like SessionBell's: the
    // projection is by TYPE, so a shape coincidence cannot make one pass for the other.
    CHECK_FALSE(asSessionEvent(DecodedPdu { Invalid { .ident = 3 } }).has_value());
    CHECK_FALSE(asSessionEvent(DecodedPdu { ClientHello {} }).has_value());
    CHECK_FALSE(asSessionEvent(DecodedPdu { Delta {} }).has_value());
    CHECK_FALSE(asSessionEvent(DecodedPdu { CreateTab {} }).has_value());
    CHECK_FALSE(asSessionEvent(DecodedPdu { ClosePane { .session = 3 } }).has_value());
}

TEST_CASE("the bounded reserve caps MEMORY, not the element count", "[vthost][proto]")
{
    // Bounding the element count by the byte count only limits the allocation for ONE-byte
    // elements. A single frame at MaxFrameSize claiming 2^26 lines used to reserve
    // 2^26 * sizeof(WireLine) — some three gigabytes — from any peer that can reach the socket,
    // which either throws bad_alloc out of the std::expected path or gets the daemon OOM-killed,
    // taking every hosted shell with it.
    auto constexpr Frame = static_cast<std::size_t>(MaxFrameSize);
    auto constexpr Claimed = std::size_t { 1 } << 26;

    CHECK(boundedReserveCount<WireLine>(Claimed, Frame) * sizeof(WireLine) <= Frame);
    CHECK(boundedReserveCount<WireCell>(Claimed, Frame) * sizeof(WireCell) <= Frame);
    CHECK(boundedReserveCount<uint32_t>(Claimed, Frame) * sizeof(uint32_t) <= Frame);
    CHECK(boundedReserveCount<HyperlinkEntry>(Claimed, Frame) * sizeof(HyperlinkEntry) <= Frame);
    CHECK(boundedReserveCount<ImageCellEntry>(Claimed, Frame) * sizeof(ImageCellEntry) <= Frame);

    // An honest count below the bound is reserved in full — the cap must not throttle real traffic.
    CHECK(boundedReserveCount<WireLine>(3, Frame) == 3);
    // ...and a body that cannot back a single element reserves nothing rather than underflowing.
    CHECK(boundedReserveCount<WireLine>(Claimed, 0) == 0);
    CHECK(boundedReserveCount<WireLine>(Claimed, sizeof(WireLine) - 1) == 0);
}

namespace
{

/// A Delta body carrying exactly one line of one cell, whose codepoint is written as the raw varint
/// @p codepoint — which a `char32_t` field cannot otherwise be made to hold.
/// @param codepoint The value to put on the wire.
/// @return The framed PDU bytes.
[[nodiscard]] Writer deltaWithCodepoint(uint64_t codepoint)
{
    auto body = deltaHeaderBody();
    body.varint(1);  // one line
    body.svarint(7); // stableId
    body.u16(0);     // flags
    body.svarint(0); // promptEndOffset
    body.svarint(0); // commandEndOffset
    body.varint(1);  // columns
    body.varint(1);  // one cell
    body.varint(codepoint);
    body.varint(0); // no cluster extras
    body.u8(1);     // width
    body.u8(1);     // scale
    body.u16(0);    // textScaleExtras
    body.u16(0);    // hyperlink
    body.u32(0);    // foreground
    body.u32(0);    // background
    body.u32(0);    // underlineColor
    body.u32(0);    // flags

    auto stream = Writer {};
    writeFrame(stream, 1, std::to_underlying(PduType::Delta), body.view());
    return stream;
}

} // namespace

TEST_CASE("a codepoint that is not a Unicode scalar value is malformed", "[vthost][proto]")
{
    // `assign`'s range check only fires for StandardInteger types, and char32_t is excluded from
    // that concept — so the codepoint fell into the unchecked branch and was static_cast from a
    // uint64. A peer naming 0x1'0000'0041 had it truncate to 'A' (the client renders the wrong
    // glyph, silently), and anything in (0x10FFFF, 0xFFFFFFFF] survived INTACT into the mirror's
    // SoA, then into libunicode's width()/grapheme segmenter and the font shaper as a value that is
    // not a scalar at all.
    SECTION("a value that would truncate into a plausible one")
    {
        auto const decoded = decodePdu(deltaWithCodepoint(0x1'0000'0041ULL).view());
        REQUIRE(!decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("a value that fits char32_t but names no scalar")
    {
        auto const decoded = decodePdu(deltaWithCodepoint(MaxCodepoint + 1).view());
        REQUIRE(!decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("the last scalar value itself still round-trips")
    {
        auto cell = WireCell {};
        cell.codepoint = static_cast<char32_t>(MaxCodepoint);
        auto line = WireLine {};
        line.columns = 1;
        line.cells = { cell };
        auto delta = Delta {};
        delta.lines = { line };
        auto const pdu = DecodedPdu { delta };
        CHECK(roundTrip(pdu) == pdu);
    }
}

TEST_CASE("a Delta's row ids are bounded at the protocol boundary", "[vthost][proto]")
{
    // The mirror does arithmetic on the viewport base, the floor and every row id it is sent
    // (ScreenMirror::apply compares floor + base sums; RemoteScreen trims below base - keep). An
    // id near INT64_MAX made those sums signed overflow. A Grid's ids move by one per scrolled
    // row, so an honest peer never comes anywhere near MaxStableRowId, and its floor never lies
    // above its base.
    auto const decodes = [](Delta const& delta) {
        auto stream = Writer {};
        encodePdu(stream, 1, DecodedPdu { delta });
        return decodePdu(stream.view()).has_value();
    };
    auto const rowAt = [](int64_t stableId) {
        auto line = WireLine {};
        line.stableId = stableId;
        line.columns = 1;
        return line;
    };

    SECTION("ids at the bound, negative ones included, still decode")
    {
        auto delta = Delta {};
        delta.stableFloor = -MaxStableRowId;
        delta.stableViewportBase = MaxStableRowId;
        delta.lines = { rowAt(-MaxStableRowId), rowAt(MaxStableRowId) };
        delta.imageCells = { ImageCellEntry { .stableId = MaxStableRowId } };
        CHECK(decodes(delta));
    }

    SECTION("a viewport base past the bound is malformed")
    {
        auto delta = Delta {};
        delta.stableFloor = 7;
        delta.stableViewportBase = std::numeric_limits<int64_t>::max();
        CHECK_FALSE(decodes(delta));
    }

    SECTION("a floor past the bound is malformed")
    {
        auto delta = Delta {};
        delta.stableFloor = std::numeric_limits<int64_t>::min();
        CHECK_FALSE(decodes(delta));
    }

    SECTION("a floor above the base is malformed")
    {
        auto delta = Delta {};
        delta.stableFloor = 11;
        delta.stableViewportBase = 10;
        CHECK_FALSE(decodes(delta));
    }

    SECTION("a row id past the bound is malformed")
    {
        auto delta = Delta {};
        delta.lines = { rowAt(std::numeric_limits<int64_t>::min()) };
        CHECK_FALSE(decodes(delta));

        auto status = Delta {};
        status.statusLines = { rowAt(MaxStableRowId + 1) };
        CHECK_FALSE(decodes(status));
    }

    SECTION("an image or soft glyph cell's row id past the bound is malformed")
    {
        auto image = Delta {};
        image.imageCells = { ImageCellEntry { .stableId = std::numeric_limits<int64_t>::max() } };
        CHECK_FALSE(decodes(image));

        auto glyph = Delta {};
        glyph.softGlyphCells = { SoftGlyphCellEntry {
            .stableId = -MaxStableRowId - 1, .column = 0, .font = 0, .position = FirstSoftCellPosition } };
        CHECK_FALSE(decodes(glyph));
    }
}

TEST_CASE("a cluster continuation codepoint is bounded like the base one", "[vthost][proto]")
{
    // The extras reach the grapheme segmenter and the shaper through exactly the same path, so a
    // range check on the base codepoint alone would leave the door open.
    auto cell = WireCell {};
    cell.codepoint = U'e';
    cell.clusterExtras = { static_cast<char32_t>(0x110000) };
    auto line = WireLine {};
    line.columns = 1;
    line.cells = { cell };
    auto delta = Delta {};
    delta.lines = { line };

    auto stream = Writer {};
    encodePdu(stream, 1, DecodedPdu { delta });
    auto const decoded = decodePdu(stream.view());
    REQUIRE(!decoded.has_value());
    CHECK(decoded.error() == DecodeError::MalformedPdu);
}

TEST_CASE("Delta::hasChanges answers for every gated field", "[vthost][proto]")
{
    // The send site used to spell this out as a 13-term condition, so every `…Changed` gate added
    // to the struct had to be remembered over there too — and forgetting one meant the field was
    // populated, the delta was dropped whenever nothing else moved, and the client never learned of
    // the change, with no error anywhere.
    CHECK_FALSE(Delta {}.hasChanges());

    auto const gates = std::vector<uint8_t Delta::*> {
        &Delta::snapshot,           &Delta::titleChanged,         &Delta::cursorShapeChanged,
        &Delta::cwdChanged,         &Delta::colorsChanged,        &Delta::statusChanged,
        &Delta::statusLinesChanged, &Delta::kittyKeyboardChanged, &Delta::modifyOtherKeysChanged,
        &Delta::mouseChanged,       &Delta::progressChanged,      &Delta::programTabTitleChanged,
    };
    for (auto const gate: gates)
    {
        auto delta = Delta {};
        delta.*gate = 1;
        CHECK(delta.hasChanges());
    }

    // Changed rows are the non-byte gate, and the one that carries the payload.
    auto withLines = Delta {};
    withLines.lines = { WireLine {} };
    CHECK(withLines.hasChanges());

    // The two peer-relative facts are deliberately NOT the delta's business: it cannot know what
    // this peer was last told, so the sender adds them.
    auto moved = Delta {};
    moved.cursorLine = 4;
    moved.setModes = { 1049 };
    CHECK_FALSE(moved.hasChanges());
}

TEST_CASE("a row's size estimate tracks what the encoder actually writes", "[vthost][proto]")
{
    // The estimate exists so a splitter need not encode a row twice. That only holds while it
    // stays in the encoder's neighbourhood — a field added to encodeCell and forgotten here turns
    // a byte budget into a wish. Pinned as a FACTOR, not a number: the estimate is deliberately
    // approximate (it rounds, and it does not model varint widths), so an exact assertion would
    // fail on every harmless encoding change while missing the drift that matters.
    auto const rowOf = [](std::size_t cells) {
        auto line = WireLine {};
        line.stableId = 7;
        line.columns = static_cast<uint32_t>(cells);
        for (auto const column: std::views::iota(std::size_t { 0 }, cells))
        {
            auto cell = WireCell {};
            cell.codepoint = U'x';
            cell.hyperlink = static_cast<uint16_t>(column);
            line.cells.push_back(cell);
        }
        return line;
    };

    for (auto const cells: { std::size_t { 0 }, std::size_t { 1 }, std::size_t { 80 }, std::size_t { 400 } })
    {
        auto sink = Writer {};
        auto const line = rowOf(cells);
        auto delta = Delta {};
        delta.lines.push_back(line);
        encodePdu(sink, 1, DecodedPdu { delta });
        auto const actual = sink.view().size();
        auto const estimate = estimatedEncodedSize(line);
        // Never wildly under (a budget that under-counts overshoots the frame it was sizing) and
        // never wildly over (one that over-counts splits more than it needs to).
        CHECK(estimate * 4 >= actual);
        CHECK(actual * 4 >= estimate);
    }
}

TEST_CASE("partitionSnapshotRows covers every row exactly once, in order", "[vthost][proto]")
{
    auto lines = std::vector<WireLine> {};
    for (auto const row: std::views::iota(0, 20))
    {
        auto line = WireLine {};
        line.stableId = row;
        line.cells.resize(10);
        lines.push_back(line);
    }
    auto const perRow = estimatedEncodedSize(lines.front());

    SECTION("a budget holding three rows yields pieces of three")
    {
        auto const spans = partitionSnapshotRows(lines, perRow * 3);
        REQUIRE(spans.size() == 7); // 6 full pieces plus the remaining 2 rows
        CHECK(spans.front().count == 3);
        CHECK(spans.back().count == 2);

        // The spans tile the input: consecutive, gapless, no row named twice.
        auto next = std::size_t { 0 };
        for (auto const& span: spans)
        {
            CHECK(span.begin == next);
            next += span.count;
        }
        CHECK(next == lines.size());
    }

    SECTION("each piece is marked with its place in the run")
    {
        auto const spans = partitionSnapshotRows(lines, perRow * 3);
        REQUIRE(spans.size() > 2);
        CHECK(spans.front().part == SnapshotPart::First);
        CHECK(spans.back().part == SnapshotPart::Last);
        for (auto const& middle: spans | std::views::drop(1) | std::views::take(spans.size() - 2))
            CHECK(middle.part == SnapshotPart::Middle);
    }

    SECTION("a run of one is Whole, never a First whose Last never comes")
    {
        // The marker a receiver acts on: First tells it to clear and wait, and a lone piece that
        // said First would leave it waiting for a terminator that is never sent.
        CHECK(partitionSnapshotRows(lines, perRow * lines.size()).front().part == SnapshotPart::Whole);
        CHECK(partitionSnapshotRows({}, 1024).front().part == SnapshotPart::Whole);
    }

    SECTION("a row larger than the budget still travels, alone")
    {
        // A row is the smallest thing the wire can address, so the budget has to yield to it.
        // Refusing instead would make a wide enough grid unsendable at any budget.
        auto const spans = partitionSnapshotRows(lines, 1);
        REQUIRE(spans.size() == lines.size());
        CHECK(std::ranges::all_of(spans, [](auto const& span) { return span.count == 1; }));
    }

    SECTION("one budget-sized piece is not split")
    {
        auto const spans = partitionSnapshotRows(lines, perRow * lines.size());
        REQUIRE(spans.size() == 1);
        CHECK(spans.front().count == lines.size());
    }

    SECTION("no rows still yields one piece")
    {
        // A payload with no rows is still a payload: its sender has state to deliver, and a
        // caller that emits one PDU per span must emit exactly one.
        auto const spans = partitionSnapshotRows({}, 1024);
        REQUIRE(spans.size() == 1);
        CHECK(spans.front().count == 0);
    }
}

TEST_CASE("a row's command-block id and birth stamp survive the wire", "[vthost][proto][blocks]")
{
    // Unstamped, the smallest stamp, and the extremes: neither field may be narrowed or dropped, and
    // zero must stay zero (it means "no block" / "never stamped", not a value).
    auto const cases = std::vector<std::pair<uint32_t, uint32_t>> {
        { 0, 0 },
        { 1, 1 },
        { std::numeric_limits<uint32_t>::max(), 0x00FFFFFF },
    };
    for (auto const& [blockId, bornAt]: cases)
    {
        auto line = WireLine {};
        line.stableId = 4;
        line.columns = 80;
        line.blockId = blockId;
        line.bornAt = bornAt;
        auto delta = Delta {};
        delta.lines = { line };

        auto const decoded = roundTrip(DecodedPdu { delta });
        auto const* const back = std::get_if<Delta>(&decoded);
        REQUIRE(back != nullptr);
        REQUIRE(back->lines.size() == 1);
        CHECK(back->lines.front().blockId == blockId);
        CHECK(back->lines.front().bornAt == bornAt);
    }
}

TEST_CASE("a command-block record's optional fields travel only when present", "[vthost][proto][blocks]")
{
    SECTION("an absent field costs nothing on the wire")
    {
        // All four optionals zero either way; only the presence bits differ, and each present one
        // costs exactly its one-byte svarint(0). The evicted-head bit carries no field at all.
        auto absent = sampleBlock();
        absent.present = 0;
        absent.promptStartedAt = 0;
        absent.exitCode = 0;
        absent.commandStartedAt = 0;
        absent.duration = 0;
        auto present = absent;
        present.present = CommandBlockPresentMask;
        CHECK(encodedDeltaSize({ present }) == encodedDeltaSize({ absent }) + 4);
        // Built by assignment: Delta has members without default initializers, so a designated
        // initializer naming one field would trip -Wmissing-designated-field-initializers.
        auto delta = Delta {};
        delta.commandBlocks = { absent };
        CHECK(roundTrip(DecodedPdu { delta }) == DecodedPdu { delta });
    }
}

TEST_CASE("a record naming a presence bit this build does not assign is malformed", "[vthost][proto][blocks]")
{
    // The handshake admits only a peer of a version this build speaks, which assigns no such bit: one comes
    // from a broken or hostile peer, and whatever it wrote for that bit would put every later read out of
    // step. The encoder writes the mask as given, and fields only for the bits it knows.
    auto const decodeOf = [](DecodedPdu const& pdu) {
        auto stream = Writer {};
        encodePdu(stream, 1, pdu);
        return decodePdu(stream.view());
    };

    SECTION("a command-block record")
    {
        auto const bit = GENERATE(uint8_t { 1U << 5 }, uint8_t { 1U << 7 });
        auto unknown = sampleBlock();
        unknown.present = static_cast<uint8_t>(CommandBlockPresentMask | bit);
        auto delta = Delta {};
        delta.commandBlocks = { unknown, sampleBlock() };
        auto const decoded = decodeOf(DecodedPdu { delta });
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("a context record")
    {
        auto context = WireContext {};
        context.id = 1;
        context.present = static_cast<uint16_t>(ContextPresentMask | (1U << 15));
        auto delta = Delta {};
        delta.contexts = { context };
        auto const decoded = decodeOf(DecodedPdu { delta });
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == DecodeError::MalformedPdu);
    }

    SECTION("every bit this build assigns still decodes")
    {
        auto context = WireContext {};
        context.id = 1;
        context.present = ContextPresentMask;
        auto delta = Delta {};
        delta.contexts = { context };
        delta.commandBlocks = { sampleBlock() };
        CHECK(roundTrip(DecodedPdu { delta }) == DecodedPdu { delta });
    }
}

TEST_CASE("Delta::hasChanges answers for command-block records and retirements", "[vthost][proto][blocks]")
{
    auto withBlock = Delta {};
    withBlock.commandBlocks = { WireCommandBlock {} };
    CHECK(withBlock.hasChanges());

    auto withRetired = Delta {};
    withRetired.retiredCommandBlocks = { 7 };
    CHECK(withRetired.hasChanges());
}

TEST_CASE("a command-block record's size estimate never under-counts", "[vthost][proto][blocks]")
{
    // The estimate budgets a delta's records (NativeSession::CommandBlockDeltaBytes) and caps a
    // snapshot's; an under-count would let a "bounded" frame exceed what it was sized against.
    auto const empty = encodedDeltaSize({});
    // Every scalar at its widest encoding as well, so the bound is held at its edge rather than with
    // the slack the sample's small values leave.
    auto widest = sampleBlock();
    widest.id = std::numeric_limits<uint32_t>::max();
    widest.outcomeStatus = std::numeric_limits<uint64_t>::max();
    widest.promptStartedAt = std::numeric_limits<int64_t>::min();
    widest.exitCode = std::numeric_limits<int64_t>::min();
    widest.commandStartedAt = std::numeric_limits<int64_t>::min();
    widest.duration = std::numeric_limits<int64_t>::min();
    for (auto const& base: { sampleBlock(), widest })
        for (auto const length: { std::size_t { 0 }, std::size_t { 40 }, std::size_t { 4096 } })
        {
            auto block = base;
            block.commandLine = std::string(length, 'x');
            block.endWorkingDirectory = std::string(length, 'y');
            auto const actual = encodedDeltaSize({ block }) - empty;
            auto const estimate = estimatedEncodedSize(block);
            CHECK(estimate >= actual);
            CHECK(actual * 2 >= estimate); // and not so generous that a budget fills with air
        }
}

TEST_CASE("ClientHello carries an attach intent and a profile name", "[vthost][pdu]")
{
    auto const hello = ClientHello { .attachIntent = { .kind = AttachIntentKind::Resume, .workspace = 7 },
                                     .profileName = "work" };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
}

TEST_CASE("every attach intent kind round-trips with its workspace", "[vthost][pdu]")
{
    for (auto const kind: { AttachIntentKind::Default,
                            AttachIntentKind::NewWorkspace,
                            AttachIntentKind::Select,
                            AttachIntentKind::Resume })
    {
        auto const hello = ClientHello { .attachIntent = { .kind = kind, .workspace = 5 } };
        CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    }
    // Fresh values: 0 to 4 meant the retired intents, whose workspace field was a list.
    STATIC_CHECK(std::to_underlying(AttachIntentKind::Default) == 5);
    STATIC_CHECK(std::to_underlying(AttachIntentKind::NewWorkspace) == 6);
    STATIC_CHECK(std::to_underlying(AttachIntentKind::Select) == 7);
    STATIC_CHECK(std::to_underlying(AttachIntentKind::Resume) == 8);
}

TEST_CASE("a retired attach intent kind decodes as Default", "[vthost][pdu]")
{
    for (auto const retired: std::views::iota(0, 5))
    {
        auto const hello =
            ClientHello { .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 4 } };
        auto const old =
            encodeWithFieldsEdited(DecodedPdu { hello }, [retired](std::span<std::byte const> fields) {
                auto edited = std::vector<std::byte>(fields.begin(), fields.end());
                // The kind precedes the workspace, the empty profile's length byte and the color preference.
                edited.rbegin()[3] = static_cast<std::byte>(retired);
                return edited;
            });
        CHECK(decodeAs<ClientHello>(old).attachIntent.kind == AttachIntentKind::Default);
    }
}

TEST_CASE("ClientHello states which daemon run its attach intent's ids are of", "[vthost][pdu]")
{
    SECTION("with no working directory, and no cell size")
    {
        auto const hello = ClientHello {
            .attachIntent = { .kind = AttachIntentKind::Resume, .workspace = 2, .daemonInstance = 0xC0FFEE }
        };
        CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    }
    SECTION("beside a working directory")
    {
        auto const hello = ClientHello {
            .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 3, .daemonInstance = 7 },
            .workingDirectory = "/srv"
        };
        CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });
    }
    SECTION("a hello stating none is what it was before the field")
    {
        auto const hello =
            ClientHello { .attachIntent = { .kind = AttachIntentKind::Resume, .workspace = 2 } };
        auto stated = hello;
        stated.attachIntent.daemonInstance = 9;
        // The stated run: an empty directory and the varint 9, after a cell size of none (0x0, two varints).
        CHECK(bodyOf(DecodedPdu { stated }).size() == bodyOf(DecodedPdu { hello }).size() + 4);
    }
}

TEST_CASE("a ClientHello truncated before the appended fields decodes to Default and no profile",
          "[vthost][pdu]")
{
    auto const hello = ClientHello { .token = "tok",
                                     .sessionSettings = WireSessionSettings { .historyLineCount = 5000 },
                                     .role = ConnectionRole::Control,
                                     .clientArea = WireClientArea { .columns = 132, .lines = 43 },
                                     .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 3 },
                                     .profileName = "work" };
    auto expected = hello;
    expected.attachIntent = {};
    expected.profileName.clear();

    SECTION("after the client area")
    {
        // The intent (kind, one id) and the profile (length byte, four characters).
        CHECK(decodeAs<ClientHello>(encodeWithoutTrailingField(hello, 2 + 5)) == expected);
    }
    SECTION("after the role")
    {
        // The area (presence, two varints) goes as well.
        expected.clientArea.reset();
        CHECK(decodeAs<ClientHello>(encodeWithoutTrailingField(hello, 2 + 5 + 4)) == expected);
    }
    SECTION("after the session settings")
    {
        expected.clientArea.reset();
        expected.role = ConnectionRole::Attach;
        auto const withoutSettings = ClientHello { .token = "tok" };
        auto const settingsOnly =
            bodyOf(DecodedPdu { hello }).size() - bodyOf(DecodedPdu { withoutSettings }).size();
        CHECK(settingsOnly > 0);
        // Everything after the settings block: the role as well.
        auto const tail = std::size_t { 1 + 4 + 2 + 5 };
        CHECK(decodeAs<ClientHello>(encodeWithoutTrailingField(hello, tail)) == expected);
    }
    SECTION("the profile alone")
    {
        expected.attachIntent = hello.attachIntent;
        CHECK(decodeAs<ClientHello>(encodeWithoutTrailingField(hello, 5)) == expected);
    }
}

TEST_CASE("an attach intent kind no enumerator names decodes as Default", "[vthost][pdu]")
{
    auto const hello = ClientHello { .attachIntent = { .kind = AttachIntentKind::Select, .workspace = 4 } };
    auto const future = encodeWithFieldsEdited(DecodedPdu { hello }, [](std::span<std::byte const> fields) {
        auto edited = std::vector<std::byte>(fields.begin(), fields.end());
        // The kind precedes the workspace, the empty profile's length byte and the color preference.
        edited.rbegin()[3] = std::byte { 0xEE };
        return edited;
    });
    auto const decoded = decodeAs<ClientHello>(future);
    CHECK(decoded.attachIntent.kind == AttachIntentKind::Default);
    CHECK(decoded.attachIntent.workspace == 4);
}

TEST_CASE("ServerHello carries the selected workspace; a refusal carries none", "[vthost][pdu]")
{
    auto const hello = ServerHello { .agreedVersion = 4, .selectedWorkspace = 3 };
    CHECK(std::get<ServerHello>(roundTrip(DecodedPdu { hello })).selectedWorkspace == 3);
    CHECK(
        std::get<ServerHello>(roundTrip(DecodedPdu { ServerHello { .agreedVersion = 0 } })).selectedWorkspace
        == 0);
    // A daemon from before the field: the workspace, the instance, the restored counts and the consent
    // nonce's presence byte after it are missing.
    auto const legacy = encodeWithoutTrailingField(DecodedPdu { hello }, 5);
    CHECK(decodeAs<ServerHello>(legacy).selectedWorkspace == 0);
}

TEST_CASE("ServerHello carries the daemon's instance; an older daemon's reads as unknown", "[vthost][pdu]")
{
    auto const hello =
        ServerHello { .agreedVersion = 4, .selectedWorkspace = 1, .daemonInstance = 0xC0FFEE'0000'0001 };
    CHECK(std::get<ServerHello>(roundTrip(DecodedPdu { hello })).daemonInstance == 0xC0FFEE'0000'0001);
    // A daemon from before the field: the selected workspace ends the blob.
    auto const legacy = encodeWithoutTrailingField(DecodedPdu { ServerHello { .agreedVersion = 4 } }, 4);
    auto const decoded = decodeAs<ServerHello>(legacy);
    CHECK(decoded.daemonInstance == 0);
    CHECK(decoded.agreedVersion == 4);
}

TEST_CASE("ServerHello carries what a restore brought back; an older daemon's reads as nothing",
          "[vthost][pdu]")
{
    auto const hello =
        ServerHello { .agreedVersion = 4, .daemonInstance = 7, .restoredWorkspaces = 2, .restoredTabs = 7 };
    auto const decoded = std::get<ServerHello>(roundTrip(DecodedPdu { hello }));
    CHECK(decoded.restoredWorkspaces == 2);
    CHECK(decoded.restoredTabs == 7);
    CHECK(decoded.daemonInstance == 7);
    // A daemon from before the fields: the two varints, and the presence byte after them, are missing.
    auto const legacy = decodeAs<ServerHello>(encodeWithoutTrailingField(DecodedPdu { hello }, 3));
    CHECK(legacy.restoredWorkspaces == 0);
    CHECK(legacy.restoredTabs == 0);
    CHECK(legacy.daemonInstance == 7);
}

TEST_CASE("EditTab and Heartbeat round-trip", "[vthost][pdu]")
{
    auto const edit = EditTab { .session = 9, .kind = TabEditKind::SetColor, .color = 0x336699 };
    CHECK(roundTrip(DecodedPdu { edit }) == DecodedPdu { edit });
    auto const named = EditTab { .session = 2, .kind = TabEditKind::SetName, .name = "build" };
    CHECK(roundTrip(DecodedPdu { named }) == DecodedPdu { named });
    CHECK(roundTrip(DecodedPdu { Heartbeat { .nonce = 42 } }) == DecodedPdu { Heartbeat { .nonce = 42 } });
}

TEST_CASE("an EditTab kind no enumerator names still decodes", "[vthost][pdu]")
{
    auto const decoded =
        std::get<EditTab>(roundTrip(DecodedPdu { EditTab { .kind = static_cast<TabEditKind>(0xEE) } }));
    CHECK(std::to_underlying(decoded.kind) == 0xEE);
}

TEST_CASE("the tab-edit and heartbeat tags are pinned", "[vthost][pdu]")
{
    STATIC_CHECK(std::to_underlying(PduType::EditTab) == 28);
    STATIC_CHECK(std::to_underlying(PduType::Heartbeat) == 29);
}

TEST_CASE("MergeTabIntoSplit round-trips and carries a side no enumerator names", "[vthost][pdu][merge]")
{
    auto const merge = MergeTabIntoSplit { .tabSessions = { 4, 6 }, .targetSession = 9, .side = 3 };
    CHECK(roundTrip(DecodedPdu { merge }) == DecodedPdu { merge });
    auto const unknown = MergeTabIntoSplit { .tabSessions = { 1 }, .targetSession = 2, .side = 0xEE };
    CHECK(std::get<MergeTabIntoSplit>(roundTrip(DecodedPdu { unknown })).side == 0xEE);
    STATIC_CHECK(std::to_underlying(PduType::MergeTabIntoSplit) == 35);
}

TEST_CASE("TabMergeRefused round-trips, and carries a reason this build does not know",
          "[vthost][pdu][merge]")
{
    for (auto const reason: { uint8_t { 0 }, uint8_t { 3 }, uint8_t { 0xEE } })
        CHECK(std::get<TabMergeRefused>(roundTrip(DecodedPdu { TabMergeRefused { .reason = reason } })).reason
              == reason);
    STATIC_CHECK(std::to_underlying(PduType::TabMergeRefused) == 36);
}

TEST_CASE("MoveNode round-trips for every target kind and carries bytes no enumerator names",
          "[vthost][pdu][move]")
{
    auto const edge =
        MoveNode { .sourceKind = 0, .sourceSessions = { 4 }, .targetKind = 0, .targetSession = 9, .side = 3 };
    auto const swap =
        MoveNode { .sourceKind = 0, .sourceSessions = { 4 }, .targetKind = 1, .targetSession = 9 };
    auto const well = MoveNode {
        .sourceKind = 1, .sourceSessions = { 4, 5, 6 }, .targetKind = 2, .targetSession = 9, .index = 300
    };
    auto const newWorkspace = MoveNode { .sourceKind = 1, .sourceSessions = { 4, 5 }, .targetKind = 3 };
    auto const tab =
        MoveNode { .sourceKind = 0, .sourceSessions = { 4 }, .targetKind = 4, .targetSession = 9 };
    for (auto const& move: { edge, swap, well, newWorkspace, tab })
        CHECK(roundTrip(DecodedPdu { move }) == DecodedPdu { move });
    auto const unknown = MoveNode { .sourceKind = 0xEE,
                                    .sourceSessions = {},
                                    .targetKind = 0xEF,
                                    .targetSession = 1,
                                    .side = 0xF0,
                                    .index = 2 };
    CHECK(roundTrip(DecodedPdu { unknown }) == DecodedPdu { unknown });
    STATIC_CHECK(std::to_underlying(PduType::MoveNode) == 37);
}

TEST_CASE("MoveNodeRefused round-trips, and carries a reason this build does not know", "[vthost][pdu][move]")
{
    for (auto const reason: { uint8_t { 0 }, uint8_t { 4 }, uint8_t { 0xEE } })
        for (auto const modelReason: { uint8_t { 0 }, uint8_t { 2 }, uint8_t { 0xEF } })
        {
            auto const refused = MoveNodeRefused { .reason = reason, .modelReason = modelReason };
            CHECK(std::get<MoveNodeRefused>(roundTrip(DecodedPdu { refused })) == refused);
        }
    STATIC_CHECK(std::to_underlying(PduType::MoveNodeRefused) == 38);
}

TEST_CASE("LayoutBatchEnd round-trips, and a newer peer's appended bytes do not break it",
          "[vthost][pdu][move]")
{
    for (auto const cause: { uint64_t { 0 }, uint64_t { 2 }, uint64_t { 0xFFFF'FFFF'FFFF } })
        CHECK(std::get<LayoutBatchEnd>(roundTrip(DecodedPdu { LayoutBatchEnd { .causeSerial = cause } }))
                  .causeSerial
              == cause);
    auto body = Writer {};
    body.varint(5);
    body.varint(7); // the selected workspace
    body.varint(9); // a field a later version appended
    CHECK(decodeAs<LayoutBatchEnd>(frameOf(PduType::LayoutBatchEnd, body.view()))
          == LayoutBatchEnd { .causeSerial = 5, .selected = 7 });
    STATIC_CHECK(std::to_underlying(PduType::LayoutBatchEnd) == 39);
}

TEST_CASE("SetSplitOrientation round-trips, and carries a state no axis names", "[vthost][pdu][move]")
{
    for (auto const state: { uint8_t { 1 }, uint8_t { 2 }, uint8_t { 0 }, uint8_t { 0xEE } })
    {
        auto const set = SetSplitOrientation { .anchorSession = 300, .state = state };
        CHECK(roundTrip(DecodedPdu { set }) == DecodedPdu { set });
    }
    STATIC_CHECK(std::to_underlying(PduType::SetSplitOrientation) == 40);
}

TEST_CASE("PanesReprojected round-trips, and a newer peer's appended bytes do not break it", "[vthost][pdu]")
{
    CHECK(roundTrip(DecodedPdu { PanesReprojected {} }) == DecodedPdu { PanesReprojected {} });
    auto body = Writer {};
    body.varint(7); // a field some later version appends
    CHECK(decodeAs<PanesReprojected>(frameOf(PduType::PanesReprojected, body.view())) == PanesReprojected {});
    STATIC_CHECK(std::to_underlying(PduType::PanesReprojected) == 44);
}

TEST_CASE("the workspace select, focus, role and switch PDUs round-trip", "[vthost][pdu][workspace-follow]")
{
    for (auto const kind: { SwitchDaemonKind::Same, SwitchDaemonKind::Name, SwitchDaemonKind::Host })
    {
        auto const request =
            SwitchRequest { .request = 4,
                            .workspace = 3,
                            .target = { .kind = kind, .daemon = "box", .workspace = "workspace:abc" },
                            .answerWithinMs = 30000 };
        CHECK(roundTrip(DecodedPdu { request }) == DecodedPdu { request });
    }
    for (auto const outcome: { SwitchOutcome::Switched,
                               SwitchOutcome::FocusedExisting,
                               SwitchOutcome::PickerShown,
                               SwitchOutcome::Refused,
                               SwitchOutcome::Failed })
    {
        auto const reply = SwitchReply { .request = 4, .outcome = outcome, .detail = "why" };
        CHECK(roundTrip(DecodedPdu { reply }) == DecodedPdu { reply });
    }
    STATIC_CHECK(std::to_underlying(PduType::SwitchRequest) == 48);
    STATIC_CHECK(std::to_underlying(PduType::SwitchReply) == 49);
    for (auto const workspace: { uint64_t { 0 }, uint64_t { 9 } })
    {
        auto const select = SelectWorkspace { .workspace = workspace };
        CHECK(roundTrip(DecodedPdu { select }) == DecodedPdu { select });
    }
    // The appended field: present, it round-trips; absent, the body is what a sender from before it wrote.
    for (auto const from: { uint64_t { 0 }, uint64_t { 7 } })
    {
        auto const select = SelectWorkspace { .workspace = 0, .directoryFromSession = from };
        CHECK(roundTrip(DecodedPdu { select }) == DecodedPdu { select });
    }
    {
        auto without = Writer {};
        auto with = Writer {};
        encodePdu(without, 1, DecodedPdu { SelectWorkspace { .workspace = 3 } });
        encodePdu(with, 1, DecodedPdu { SelectWorkspace { .workspace = 3, .directoryFromSession = 1 } });
        CHECK(without.size() < with.size());
    }
    for (auto const focus: { WindowFocus::Unfocused, WindowFocus::Focused })
    {
        auto const report = ReportFocus { .focus = focus };
        CHECK(roundTrip(DecodedPdu { report }) == DecodedPdu { report });
    }
    for (auto const role: { RaiseRole::Quiet, RaiseRole::Raise })
    {
        auto const notify = NotifyRole { .role = role };
        CHECK(roundTrip(DecodedPdu { notify }) == DecodedPdu { notify });
    }
    auto const batchEnd = LayoutBatchEnd { .causeSerial = 3, .selected = 8 };
    CHECK(roundTrip(DecodedPdu { batchEnd }) == DecodedPdu { batchEnd });
    STATIC_CHECK(std::to_underlying(PduType::SelectWorkspace) == 51);
    STATIC_CHECK(std::to_underlying(PduType::ReportFocus) == 52);
    STATIC_CHECK(std::to_underlying(PduType::NotifyRole) == 53);
    STATIC_CHECK(std::to_underlying(PduType::PaneSummary) == 54);
}

TEST_CASE("Goodbye is a bodiless PDU of tag 60 that round-trips and ignores appended bytes",
          "[vthost][pdu][goodbye]")
{
    STATIC_CHECK(std::to_underlying(PduType::Goodbye) == 60);
    CHECK(roundTrip(DecodedPdu { Goodbye {} }) == DecodedPdu { Goodbye {} });
    // A newer sender may append fields: they are ignored.
    auto appended = Writer {};
    appended.u8(7);
    CHECK(decodeAs<Goodbye>(frameOf(PduType::Goodbye, appended.view())) == Goodbye {});
}

TEST_CASE("OpenFirstTab is a PDU of tag 61 that names a workspace, round-trips and ignores appended bytes",
          "[vthost][pdu][launch-first-tab]")
{
    STATIC_CHECK(std::to_underlying(PduType::OpenFirstTab) == 61);
    CHECK(roundTrip(DecodedPdu { OpenFirstTab { .workspace = 7 } })
          == DecodedPdu { OpenFirstTab { .workspace = 7 } });
    auto appended = Writer {};
    appended.varint(7);
    appended.u8(7);
    CHECK(decodeAs<OpenFirstTab>(frameOf(PduType::OpenFirstTab, appended.view()))
          == OpenFirstTab { .workspace = 7 });
    // A body without the workspace is malformed.
    CHECK_FALSE(decodePdu(frameOf(PduType::OpenFirstTab, Writer {}.view())).has_value());
}

TEST_CASE("a launch's Select hello is the Select every daemon reads, whatever it offers",
          "[vthost][pdu][attach][launch-first-tab]")
{
    // The capability is the only thing that tells a daemon the client can ask for a first tab: the intent
    // byte stays Select (7), so an older daemon keeps the workspace it names, as before.
    auto const encoded = [](ClientHello const& hello) {
        auto stream = Writer {};
        encodePdu(stream, 1, DecodedPdu { hello });
        return std::vector<std::byte>(stream.view().begin(), stream.view().end());
    };
    auto hello = ClientHello {};
    hello.attachIntent = { .kind = AttachIntentKind::Select, .workspace = 4 };
    hello.capabilities = CapabilitySet::of({ Capability::AttachIntent });
    auto offering = hello;
    offering.capabilities.idents.push_back(std::to_underlying(Capability::LaunchFirstTab));

    auto const plain = decodeAs<ClientHello>(encoded(hello));
    auto const offered = decodeAs<ClientHello>(encoded(offering));
    CHECK(plain.attachIntent == offered.attachIntent);
    CHECK(offered.attachIntent.kind == AttachIntentKind::Select);
    CHECK(offered.capabilities.contains(Capability::LaunchFirstTab));
    CHECK_FALSE(plain.capabilities.contains(Capability::LaunchFirstTab));
    CHECK(std::to_underlying(AttachIntentKind::Select) == 7);
    // The two encodings differ in the capability list alone: one more ident.
    CHECK(encoded(offering).size() == encoded(hello).size() + 1);
}

TEST_CASE("PaneSummary decodes an unknown activity, refuses a truncated body, ignores appended bytes",
          "[vthost][pdu][workspace-follow]")
{
    auto body = Writer {};
    body.varint(4);
    body.u8(200); // an activity no enumerator names
    body.u8(201); // a bell no enumerator names
    body.u8(0b001);
    body.string("t");
    SECTION("an unknown activity reads as None, an unknown bell as Silent")
    {
        auto const decoded = decodeAs<PaneSummary>(frameOf(PduType::PaneSummary, body.view()));
        CHECK(decoded.activity == OutputActivity::None);
        CHECK(decoded.bell == PaneBell::Silent);
        CHECK(decoded.title == std::optional<std::string> { "t" });
    }
    SECTION("bytes a later version appended are ignored")
    {
        body.varint(9);
        auto const decoded = decodeAs<PaneSummary>(frameOf(PduType::PaneSummary, body.view()));
        CHECK(decoded.session == 4);
        CHECK(decoded.title == std::optional<std::string> { "t" });
    }
    SECTION("a directory without its locality, as a daemon before it sent one, is of unknown locality")
    {
        auto old = Writer {};
        old.varint(4);
        old.u8(0);
        old.u8(0);
        old.u8(0b0010); // a directory, and no locality bit
        old.string("/srv");
        auto const decoded = decodeAs<PaneSummary>(frameOf(PduType::PaneSummary, old.view()));
        REQUIRE(decoded.cwd.has_value());
        CHECK(decoded.cwd->path == "/srv");
        CHECK(decoded.cwd->locality == 0); // Unknown
    }
    SECTION("a locality announced but cut short is malformed")
    {
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.u8(0);
        truncated.u8(0);
        truncated.u8(0b1'0010); // a directory and its locality, which is not there
        truncated.string("/srv");
        CHECK_FALSE(decodePdu(frameOf(PduType::PaneSummary, truncated.view())).has_value());
    }
    SECTION("a body cut short is malformed")
    {
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.u8(1);
        truncated.u8(0);
        truncated.u8(0b001); // announces a title that is not there
        auto const decoded = decodePdu(frameOf(PduType::PaneSummary, truncated.view()));
        CHECK_FALSE(decoded.has_value());
    }
    SECTION("a notification cut short is malformed")
    {
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.u8(0);
        truncated.u8(0);
        truncated.u8(0b1000); // announces notifications
        truncated.varint(2);  // two, of which only one follows
        truncated.string("title");
        truncated.string("body");
        truncated.u8(0);
        CHECK_FALSE(decodePdu(frameOf(PduType::PaneSummary, truncated.view())).has_value());
    }
}

TEST_CASE("PaneSummary round-trips every combination of its optional fields",
          "[vthost][pdu][workspace-follow]")
{
    auto const finishedVariants = std::vector<std::optional<FinishedCommand>> {
        std::nullopt,
        FinishedCommand { .exitCode = std::nullopt, .durationMs = std::nullopt, .commandLine = "" },
        FinishedCommand { .exitCode = -1, .durationMs = std::nullopt, .commandLine = "make" },
        FinishedCommand { .exitCode = std::nullopt, .durationMs = 1500, .commandLine = "sleep 1" },
        FinishedCommand { .exitCode = 2, .durationMs = 0, .commandLine = "false" },
    };
    auto const titles = std::vector<std::optional<std::string>> { std::nullopt, "build" };
    auto const cwds = std::vector<std::optional<WireDirectory>> {
        std::nullopt,
        WireDirectory { .path = "/srv", .locality = 1 }, // Local
        WireDirectory { .path = "/srv", .locality = 2 }, // Foreign
        WireDirectory { .path = "", .locality = 0xEE },  // a newer peer's
    };
    // What a pane raised: nothing, a bell, notifications (an unknown occasion is carried as it is), or both.
    auto const raisedVariants = std::vector<std::pair<PaneBell, std::vector<PaneNotification>>> {
        { PaneBell::Silent, {} },
        { PaneBell::Rang, {} },
        { PaneBell::Silent,
          { PaneNotification { .title = "", .body = "needs input", .occasion = NotifyOccasion::Unstated } } },
        { PaneBell::Rang,
          { PaneNotification { .title = "agent", .body = "done", .occasion = NotifyOccasion::Always },
            PaneNotification { .title = "t", .body = "b", .occasion = static_cast<NotifyOccasion>(0xEE) } } },
    };
    for (auto const activity: { OutputActivity::None, OutputActivity::Output })
        for (auto const& title: titles)
            for (auto const& cwd: cwds)
                for (auto const& finished: finishedVariants)
                    for (auto const& [bell, notifications]: raisedVariants)
                    {
                        auto const summary = PaneSummary { .session = 12,
                                                           .title = title,
                                                           .cwd = cwd,
                                                           .activity = activity,
                                                           .finished = finished,
                                                           .bell = bell,
                                                           .notifications = notifications };
                        CHECK(roundTrip(DecodedPdu { summary }) == DecodedPdu { summary });
                    }
}

TEST_CASE("WorkspaceMeta tag is 56", "[vthost][pdu][workspace-meta]")
{
    STATIC_CHECK(std::to_underlying(PduType::WorkspaceMeta) == 56);
}

namespace
{
/// @return A control id whose bytes count up from @p first.
[[nodiscard]] std::array<uint8_t, 16> controlIdFrom(uint8_t first)
{
    auto id = std::array<uint8_t, 16> {};
    for (auto const index: std::views::iota(std::size_t { 0 }, id.size()))
        id.at(index) = static_cast<uint8_t>(first + index);
    return id;
}
} // namespace

TEST_CASE("WorkspaceMeta round-trips with all fields", "[vthost][pdu][workspace-meta]")
{
    auto const meta = WorkspaceMeta {
        .workspace = 3,
        .controlId = controlIdFrom(0xA0),
        .name = "ops",
        .git = WireGitInfo { .branch = "main", .kind = GitHeadKindWire::Branch, .ahead = 2, .behind = 7 },
    };
    CHECK(roundTrip(DecodedPdu { meta }) == DecodedPdu { meta });
}

TEST_CASE("WorkspaceMeta round-trips with each optional absent", "[vthost][pdu][workspace-meta]")
{
    auto const names = std::vector<std::optional<std::string>> { std::nullopt, "", "ops" };
    auto const gits = std::vector<std::optional<WireGitInfo>> {
        std::nullopt,
        WireGitInfo {
            .branch = "", .kind = GitHeadKindWire::None, .ahead = std::nullopt, .behind = std::nullopt },
        WireGitInfo {
            .branch = "abc1234", .kind = GitHeadKindWire::Detached, .ahead = std::nullopt, .behind = 0 },
        WireGitInfo { .branch = "v1", .kind = GitHeadKindWire::OtherRef, .ahead = 5, .behind = std::nullopt },
        WireGitInfo {
            .branch = "main", .kind = GitHeadKindWire::Branch, .ahead = 0xFFFFFFFF, .behind = 0xFFFFFFFF },
    };
    for (auto const& name: names)
        for (auto const& git: gits)
        {
            auto const meta =
                WorkspaceMeta { .workspace = 9, .controlId = controlIdFrom(1), .name = name, .git = git };
            CHECK(roundTrip(DecodedPdu { meta }) == DecodedPdu { meta });
        }
}

TEST_CASE(
    "WorkspaceMeta refuses a truncated body, reads an unknown kind as another ref, ignores appended bytes",
    "[vthost][pdu][workspace-meta]")
{
    auto const id = controlIdFrom(0x10);
    auto git = Writer {};
    git.u8(200); // a kind no enumerator names
    git.string("feature");
    git.u8(0b01);
    git.varint(3);
    auto body = Writer {};
    body.varint(4);
    body.bytes(std::as_bytes(std::span { id }));
    body.u8(0b11);
    body.string("ops");
    body.blob(git.view());
    SECTION("an unknown kind reads as another ref, its name kept")
    {
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, body.view()));
        CHECK(decoded.workspace == 4);
        CHECK(decoded.controlId == id);
        CHECK(decoded.name == std::optional<std::string> { "ops" });
        REQUIRE(decoded.git.has_value());
        CHECK(decoded.git->kind == GitHeadKindWire::OtherRef);
        CHECK(decoded.git->branch == "feature");
        CHECK(decoded.git->ahead == std::optional<uint32_t> { 3 });
        CHECK_FALSE(decoded.git->behind.has_value());
    }
    SECTION("bytes a later version appended are ignored")
    {
        body.varint(77);
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, body.view()));
        CHECK(decoded.workspace == 4);
        CHECK(decoded.git->ahead == std::optional<uint32_t> { 3 });
    }
    SECTION("a field a later version appended to the git record stays inside it")
    {
        git.varint(42);
        auto grown = Writer {};
        grown.varint(4);
        grown.bytes(std::as_bytes(std::span { id }));
        grown.u8(0b10);
        grown.blob(git.view());
        grown.varint(5); // a field appended to the PDU after the record
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, grown.view()));
        REQUIRE(decoded.git.has_value());
        CHECK(decoded.git->branch == "feature");
        CHECK(decoded.git->ahead == std::optional<uint32_t> { 3 });
    }
    SECTION("a control id cut short is malformed")
    {
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.bytes(std::as_bytes(std::span { id }.first(9)));
        CHECK_FALSE(decodePdu(frameOf(PduType::WorkspaceMeta, truncated.view())).has_value());
    }
    SECTION("a git state announced and missing is malformed")
    {
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.bytes(std::as_bytes(std::span { id }));
        truncated.u8(0b10); // announces a git state that is not there
        CHECK_FALSE(decodePdu(frameOf(PduType::WorkspaceMeta, truncated.view())).has_value());
    }
    SECTION("a git record cut short inside its blob is malformed")
    {
        auto cut = Writer {};
        cut.u8(std::to_underlying(GitHeadKindWire::Branch));
        cut.string("main");
        cut.u8(0b01); // announces an ahead count that is not there
        auto truncated = Writer {};
        truncated.varint(4);
        truncated.bytes(std::as_bytes(std::span { id }));
        truncated.u8(0b10);
        truncated.blob(cut.view());
        CHECK_FALSE(decodePdu(frameOf(PduType::WorkspaceMeta, truncated.view())).has_value());
    }
    SECTION("a count beyond 32 bits is malformed")
    {
        auto record = Writer {};
        record.u8(std::to_underlying(GitHeadKindWire::Branch));
        record.string("main");
        record.u8(0b10);
        record.varint(uint64_t { 1 } << 32);
        auto wide = Writer {};
        wide.varint(4);
        wide.bytes(std::as_bytes(std::span { id }));
        wide.u8(0b10);
        wide.blob(record.view());
        CHECK_FALSE(decodePdu(frameOf(PduType::WorkspaceMeta, wide.view())).has_value());
    }
}

TEST_CASE("WorkspaceMeta round-trips with the colour set, cleared and absent",
          "[vthost][pdu][workspace-color]")
{
    auto const colors = std::vector<std::optional<WireWorkspaceColor>> {
        WireWorkspaceColor { .rgb = 0xC2548F },
        WireWorkspaceColor { .rgb = 0x000000 },
        WireWorkspaceColor { .rgb = std::nullopt },
        std::nullopt,
    };
    for (auto const& color: colors)
    {
        auto const full =
            WorkspaceMeta { .workspace = 3,
                            .controlId = controlIdFrom(0xA0),
                            .name = "ops",
                            .git = WireGitInfo { .branch = "main", .kind = GitHeadKindWire::Branch },
                            .position = 2,
                            .color = color };
        CHECK(roundTrip(DecodedPdu { full }) == DecodedPdu { full });
        // A delta that carries the colour alone.
        auto const delta = WorkspaceMeta { .workspace = 3, .controlId = controlIdFrom(0xA0), .color = color };
        CHECK(roundTrip(DecodedPdu { delta }) == DecodedPdu { delta });
    }
}

TEST_CASE("WorkspaceMeta carries the colour after the position, as a has-colour byte and 0xRRGGBB",
          "[vthost][pdu][workspace-color]")
{
    auto const id = controlIdFrom(0x10);
    auto const metaBytes = [&](uint8_t mask, auto&& appendFields) {
        auto body = Writer {};
        body.varint(4);
        body.bytes(std::as_bytes(std::span { id }));
        body.u8(mask);
        appendFields(body);
        return body;
    };
    SECTION("a colour, after the position")
    {
        auto const body = metaBytes(0b1100, [](Writer& out) {
            out.varint(1); // position
            out.u8(1);     // has colour
            out.u32(0xC2548F);
        });
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, body.view()));
        CHECK(decoded.position == std::optional<uint32_t> { 1 });
        CHECK(decoded.color == std::optional { WireWorkspaceColor { .rgb = 0xC2548F } });
        CHECK(std::ranges::equal(bodyOf(DecodedPdu { decoded }), body.view()));
    }
    SECTION("a cleared colour")
    {
        auto const body = metaBytes(0b1000, [](Writer& out) {
            out.u8(0);
            out.u32(0);
        });
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, body.view()));
        CHECK(decoded.color == std::optional { WireWorkspaceColor { .rgb = std::nullopt } });
    }
    SECTION("an older daemon's meta, without the bit, leaves the colour unchanged")
    {
        auto const body = metaBytes(0b101, [](Writer& out) {
            out.string("ops");
            out.varint(1);
        });
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, body.view()));
        CHECK(decoded.name == std::optional<std::string> { "ops" });
        CHECK(decoded.position == std::optional<uint32_t> { 1 });
        CHECK_FALSE(decoded.color.has_value());
        // The recorded bytes of a released daemon's meta read the same way.
        auto const recorded =
            decodeAs<WorkspaceMeta>(std::as_bytes(std::span { vthost::testing::RecordedWorkspaceMetaName }));
        CHECK(recorded.name == std::optional<std::string> { "ops" });
        CHECK_FALSE(recorded.color.has_value());
    }
    SECTION("a colour announced and missing is malformed")
    {
        auto const body = metaBytes(0b1000, [](Writer& out) { out.u8(1); });
        CHECK_FALSE(decodePdu(frameOf(PduType::WorkspaceMeta, body.view())).has_value());
    }
    SECTION("the colour is the last field, so an older client reads the fields it knows and stops before it")
    {
        auto const name = [](Writer& out) {
            out.string("ops");
        };
        auto const coloured = metaBytes(0b1001, [&](Writer& out) {
            name(out);
            out.u8(1);
            out.u32(0xC2548F);
        });
        auto const decoded = decodeAs<WorkspaceMeta>(frameOf(PduType::WorkspaceMeta, coloured.view()));
        CHECK(decoded.name == std::optional<std::string> { "ops" });
        CHECK_FALSE(decoded.position.has_value());
        CHECK(decoded.color == std::optional { WireWorkspaceColor { .rgb = 0xC2548F } });

        // Byte for byte, the meta an older daemon sends with the same name, the colour's five bytes after it,
        // and only the mask's colour bit set besides: what an older client reads ends where its own fields
        // do, and the bit it never tests is the only other difference.
        auto const plain = metaBytes(0b0001, name);
        auto const colouredBytes = coloured.view();
        auto const plainBytes = plain.view();
        REQUIRE(colouredBytes.size() == plainBytes.size() + 5);
        auto const differing = std::ranges::count_if(
            std::views::zip(colouredBytes.first(plainBytes.size()), plainBytes), [](auto const& pair) {
                auto const& [left, right] = pair;
                return left != right;
            });
        CHECK(differing == 1);
    }
}

TEST_CASE("SetWorkspaceColor is a PDU of tag 62 that round-trips a colour and its clearing",
          "[vthost][pdu][workspace-color]")
{
    STATIC_CHECK(std::to_underlying(PduType::SetWorkspaceColor) == 62);
    auto const set = SetWorkspaceColor { .workspace = 7, .color = WireWorkspaceColor { .rgb = 0xC2548F } };
    auto const cleared =
        SetWorkspaceColor { .workspace = 7, .color = WireWorkspaceColor { .rgb = std::nullopt } };
    CHECK(roundTrip(DecodedPdu { set }) == DecodedPdu { set });
    CHECK(roundTrip(DecodedPdu { cleared }) == DecodedPdu { cleared });

    // The body: the workspace, a has-colour byte, and 0xRRGGBB (0 when cleared).
    auto body = Writer {};
    body.varint(7);
    body.u8(1);
    body.u32(0xC2548F);
    CHECK(decodeAs<SetWorkspaceColor>(frameOf(PduType::SetWorkspaceColor, body.view())) == set);
    SECTION("appended bytes are ignored")
    {
        body.u8(9);
        CHECK(decodeAs<SetWorkspaceColor>(frameOf(PduType::SetWorkspaceColor, body.view())) == set);
    }
    SECTION("a body cut short is malformed")
    {
        auto cut = Writer {};
        cut.varint(7);
        cut.u8(1);
        CHECK_FALSE(decodePdu(frameOf(PduType::SetWorkspaceColor, cut.view())).has_value());
    }
}

TEST_CASE("a SwitchRequest from a daemon that states no deadline reads as stating none",
          "[vthost][pdu][workspace-follow]")
{
    auto request = Writer {};
    request.u32(1);
    request.varint(2);
    request.u8(std::to_underlying(SwitchDaemonKind::Name));
    request.string("work");
    request.string("");
    auto const decoded = decodeAs<SwitchRequest>(frameOf(PduType::SwitchRequest, request.view()));
    CHECK(decoded.target.daemon == "work");
    CHECK(decoded.answerWithinMs == 0);
}

TEST_CASE("a focus, role or switch outcome a newer peer sends decodes to the safe reading",
          "[vthost][pdu][workspace-follow]")
{
    auto focus = Writer {};
    focus.u8(200);
    CHECK(decodeAs<ReportFocus>(frameOf(PduType::ReportFocus, focus.view())).focus == WindowFocus::Unfocused);
    auto role = Writer {};
    role.u8(200);
    CHECK(decodeAs<NotifyRole>(frameOf(PduType::NotifyRole, role.view())).role == RaiseRole::Quiet);

    auto reply = Writer {};
    reply.u32(1);
    reply.u8(200);
    reply.string("");
    CHECK(decodeAs<SwitchReply>(frameOf(PduType::SwitchReply, reply.view())).outcome
          == SwitchOutcome::Failed);

    auto request = Writer {};
    request.u32(1);
    request.varint(2);
    request.u8(200);
    request.string("");
    request.string("");
    CHECK_FALSE(decodePdu(frameOf(PduType::SwitchRequest, request.view())).has_value());
}

TEST_CASE("a truncated MoveNode body is a DecodeError", "[vthost][pdu][move]")
{
    // The body stops after the source list: the target kind and everything after it are missing.
    auto body = Writer {};
    body.u8(1);
    body.varint(1);
    body.varint(4);
    auto stream = Writer {};
    writeFrame(stream, 1, std::to_underlying(PduType::MoveNode), body.view());
    auto const decoded = decodePdu(stream.view());
    REQUIRE(!decoded.has_value());
    CHECK(decoded.error() == DecodeError::MalformedPdu);
}

TEST_CASE("spawning verbs carry a profile; one without it decodes to empty", "[vthost][pdu]")
{
    CHECK(std::get<CreateTab>(roundTrip(DecodedPdu { CreateTab { .session = 3, .profileName = "ssh" } }))
              .profileName
          == "ssh");
    CHECK(std::get<SplitPane>(roundTrip(DecodedPdu { SplitPane {
                                  .session = 3, .orientation = 2, .ratio = 5000, .profileName = "x" } }))
              .profileName
          == "x");

    // Bodies as a peer from before the field sends them.
    auto createTab = Writer {};
    createTab.varint(3);
    CHECK(decodeAs<CreateTab>(frameOf(PduType::CreateTab, createTab.view())).profileName.empty());
    auto splitPane = Writer {};
    splitPane.varint(3);
    splitPane.u8(2);
    splitPane.u16(5000);
    CHECK(decodeAs<SplitPane>(frameOf(PduType::SplitPane, splitPane.view())).profileName.empty());
}

TEST_CASE("control PDUs round-trip", "[vthost][proto][control]")
{
    auto const request = ControlRequest {
        .requestId = 7, .method = "pane.split", .params = R"({"pane":"x"})", .context = "pane:p"
    };
    CHECK(roundTrip(DecodedPdu { request }) == DecodedPdu { request });
    auto const reply = ControlReply { .requestId = 7, .outcome = ControlOutcome::Error, .body = "{}" };
    CHECK(roundTrip(DecodedPdu { reply }) == DecodedPdu { reply });
    auto const event = ControlEvent { .subscription = 3, .event = R"({"type":"pane.bell"})" };
    CHECK(roundTrip(DecodedPdu { event }) == DecodedPdu { event });

    // A request that carries nothing optional still round-trips.
    CHECK(roundTrip(DecodedPdu { ControlRequest { .method = "daemon.info" } })
          == DecodedPdu { ControlRequest { .method = "daemon.info" } });

    // Cut short, a PDU is a decode error, not a crash.
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(DecodedPdu { reply }, 1)).has_value());
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(DecodedPdu { request }, 1)).has_value());
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(DecodedPdu { event }, 1)).has_value());
}

TEST_CASE("ProgramStatus PDU round-trips", "[vthost][proto][programstatus]")
{
    auto const pdu = ProgramStatus { .session = 4,
                                     .records = { WireProgramStatusRecord { .id = "",
                                                                            .state = 1,
                                                                            .kind = 0,
                                                                            .progress = 40,
                                                                            .app = "cargo",
                                                                            .title = "Build",
                                                                            .message = "" },
                                                  WireProgramStatusRecord { .id = "build/test",
                                                                            .state = 3,
                                                                            .kind = 2,
                                                                            .progress = 255,
                                                                            .app = "",
                                                                            .title = "",
                                                                            .message = "Continue?" } } };
    CHECK(roundTrip(DecodedPdu { pdu }) == DecodedPdu { pdu });
    // The empty set is how a viewer hears every record is gone.
    CHECK(roundTrip(DecodedPdu { ProgramStatus { .session = 4 } })
          == DecodedPdu { ProgramStatus { .session = 4 } });
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(DecodedPdu { pdu }, 1)).has_value());
}

TEST_CASE("Pdu.ProgramStatus.timingRoundTripsWithCapability", "[vthost][proto][programstatus]")
{
    auto const pdu =
        ProgramStatus { .session = 4,
                        .records = { WireProgramStatusRecord { .id = "claude-code",
                                                               .state = 3,
                                                               .kind = 1,
                                                               .origin = 1,
                                                               .sinceNs = 1'700'000'000'000'000'000,
                                                               .generation = 9 },
                                     WireProgramStatusRecord { .id = "build", .generation = 2 } },
                        .timing = StatusTimingBlock::Included };
    auto const back = roundTrip(DecodedPdu { pdu });
    CHECK(back == DecodedPdu { pdu });
    auto const& status = std::get<ProgramStatus>(back);
    CHECK(status.records.at(0).origin == 1);
    CHECK(status.records.at(0).sinceNs == 1'700'000'000'000'000'000);
    CHECK(status.records.at(0).generation == 9);
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(DecodedPdu { pdu }, 1)).has_value());
}

TEST_CASE("Pdu.ProgramStatus.timingOmittedWithoutCapability", "[vthost][proto][programstatus]")
{
    // The sender holds the block back from a peer that does not share the capability; whatever the records
    // carry in memory, none of it travels.
    auto const pdu =
        ProgramStatus { .session = 4,
                        .records = { WireProgramStatusRecord {
                            .id = "claude-code", .state = 3, .origin = 1, .sinceNs = 5, .generation = 9 } },
                        .timing = StatusTimingBlock::Omitted };
    auto const back = roundTrip(DecodedPdu { pdu });
    auto const& status = std::get<ProgramStatus>(back);
    CHECK(status.timing == StatusTimingBlock::Omitted);
    REQUIRE(status.records.size() == 1);
    CHECK(status.records.front().origin == 0);
    CHECK(status.records.front().sinceNs == 0);
    CHECK(status.records.front().generation == 0);
    CHECK(status.records.front().id == "claude-code");
}

TEST_CASE("the ProgramStatus tag and capability are pinned", "[vthost][proto][programstatus]")
{
    STATIC_CHECK(std::to_underlying(PduType::ProgramStatus) == 33);
    STATIC_CHECK(std::to_underlying(Capability::ProgramStatus) == 10);
    STATIC_CHECK(std::to_underlying(Capability::ProgramStatusTiming) == 26);
    CHECK(std::ranges::any_of(CapabilityTable, [](CapabilityRow const& row) {
        return row.capability == Capability::ProgramStatus && row.name == "program-status";
    }));
    // The rows stay in value order.
    CHECK(
        std::ranges::is_sorted(CapabilityTable, {}, [](CapabilityRow const& row) { return row.capability; }));
}

TEST_CASE("an unknown ControlOutcome reads as Error, never as Ok", "[vthost][proto][control]")
{
    auto const future = encodeWithFieldsEdited(
        DecodedPdu { ControlReply { .requestId = 1, .outcome = ControlOutcome::Ok, .body = "{}" } },
        [](std::span<std::byte const> fields) {
            auto edited = std::vector<std::byte>(fields.begin(), fields.end());
            edited[1] = std::byte { 9 }; // the outcome, right after the one-byte request id
            return edited;
        });
    CHECK(decodeAs<ControlReply>(future).outcome == ControlOutcome::Error);
}

TEST_CASE("the control tags and capability are pinned", "[vthost][proto][control]")
{
    STATIC_CHECK(std::to_underlying(PduType::ControlRequest) == 30);
    STATIC_CHECK(std::to_underlying(PduType::ControlReply) == 31);
    STATIC_CHECK(std::to_underlying(PduType::ControlEvent) == 32);
    STATIC_CHECK(std::to_underlying(Capability::ControlApi) == 9);
    CHECK(std::ranges::any_of(CapabilityTable, [](CapabilityRow const& row) {
        return row.capability == Capability::ControlApi && row.name == "control-api";
    }));
}

TEST_CASE("the connection role byte: absent is Attach, 1 is Control, unknown is Control",
          "[vthost][proto][control]")
{
    // The unknown-role rule is phase 2's; it is pinned here under the ControlApi capability, whose
    // connections are the ones an unknown role must never be mistaken for a viewer on.
    auto const hello = ClientHello { .capabilities = CapabilitySet::of({ Capability::ControlApi }),
                                     .role = ConnectionRole::Control };
    CHECK(decodeAs<ClientHello>(encodeWithFieldsEdited(DecodedPdu { hello },
                                                       [](std::span<std::byte const> fields) {
                                                           return std::vector<std::byte>(fields.begin(),
                                                                                         fields.end());
                                                       }))
              .role
          == ConnectionRole::Control);
    auto const unknown = encodeWithFieldsEdited(DecodedPdu { hello }, [](std::span<std::byte const> fields) {
        auto edited = std::vector<std::byte>(fields.begin(), fields.end());
        edited.rbegin()[4] = std::byte { 9 };
        return edited;
    });
    CHECK(decodeAs<ClientHello>(unknown).role == ConnectionRole::Control);
    CHECK(decodeAs<ClientHello>(
              encodeWithoutTrailingField(DecodedPdu { ClientHello { .role = ConnectionRole::Control } }, 5))
              .role
          == ConnectionRole::Attach);
}

TEST_CASE("inputEchoFromWire reads every known state back and anything else as Unknown",
          "[vthost][proto][inputecho]")
{
    // Total: a newer peer's state must neither lock a pane nor turn secure input on here.
    for (auto const echo: { vtpty::InputEcho::Unknown,
                            vtpty::InputEcho::Echoed,
                            vtpty::InputEcho::Raw,
                            vtpty::InputEcho::Hidden })
        CHECK(vthost::inputEchoFromWire(vthost::inputEchoToWire(echo)) == echo);
    CHECK(vthost::inputEchoFromWire(4) == vtpty::InputEcho::Unknown);
    CHECK(vthost::inputEchoFromWire(255) == vtpty::InputEcho::Unknown);
}

TEST_CASE("LayoutState carries the served edit, and a body from before it reads as none",
          "[vthost][proto][tab-edit-acks]")
{
    auto const tab = WireTab { .tabId = 3, .activePane = 1, .root = WirePane { .paneId = 1, .session = 9 } };
    auto const stamped = LayoutState { .workspace = 2, .activeTab = 0, .tabs = { tab }, .servedEdit = 7 };
    CHECK(roundTrip(DecodedPdu { stamped }) == DecodedPdu { stamped });
    // Stamped with no edit served yet: 0, still told apart from a daemon that says nothing.
    auto const none = LayoutState { .workspace = 2, .activeTab = 0, .tabs = { tab }, .servedEdit = 0 };
    CHECK(std::get<LayoutState>(roundTrip(DecodedPdu { none })).servedEdit == std::optional<uint64_t> { 0 });

    // A daemon from before the field ends the body where the field starts (7 is one varint byte).
    auto unstamped = stamped;
    unstamped.servedEdit = std::nullopt;
    CHECK(decodeAs<LayoutState>(encodeWithoutTrailingField(DecodedPdu { stamped }, 1)) == unstamped);
    CHECK(roundTrip(DecodedPdu { unstamped }) == DecodedPdu { unstamped });
}

TEST_CASE("LayoutState carries the served tabs after the served edit", "[vthost][proto][served]")
{
    auto const tab = WireTab { .tabId = 3, .activePane = 1, .root = WirePane { .paneId = 1, .session = 9 } };
    auto const mark =
        WireServedMark { .extension = "example", .title = "Agents", .moduleDigest = "3f9a0c1d2e4b5a69" };
    auto const served = LayoutState { .workspace = 2,
                                      .activeTab = 0,
                                      .tabs = { tab },
                                      .servedEdit = 7,
                                      .served = { { .tabId = 3, .mark = mark } } };
    CHECK(roundTrip(DecodedPdu { served }) == DecodedPdu { served });

    // The list, as its sender appends it: its count, then the tab and its mark's three strings.
    auto const listBytes = std::size_t { 1 + 1 } + (1 + mark.extension.size()) + (1 + mark.title.size())
                           + (1 + mark.moduleDigest.size());

    SECTION("an older sender's body ends before the list, which reads as empty")
    {
        auto withoutList = served;
        withoutList.served.clear();
        CHECK(decodeAs<LayoutState>(encodeWithoutTrailingField(DecodedPdu { served }, listBytes))
              == withoutList);
        CHECK(roundTrip(DecodedPdu { withoutList }) == DecodedPdu { withoutList });
    }

    SECTION("without the served edit, 0 is written before the list, and read back")
    {
        auto unstamped = served;
        unstamped.servedEdit = std::nullopt;
        auto expected = served;
        expected.servedEdit = 0;
        CHECK(roundTrip(DecodedPdu { unstamped }) == DecodedPdu { expected });
        // 0 is one varint byte: dropping it with the list leaves the body of a sender from before both.
        auto bare = served;
        bare.servedEdit = std::nullopt;
        bare.served.clear();
        CHECK(decodeAs<LayoutState>(encodeWithoutTrailingField(DecodedPdu { unstamped }, listBytes + 1))
              == bare);
    }

    SECTION("an empty list writes nothing: the body is the one without it")
    {
        auto empty = served;
        empty.served.clear();
        CHECK(bodyOf(DecodedPdu { empty }).size() + listBytes == bodyOf(DecodedPdu { served }).size());
    }

    SECTION("a list naming more tabs than the layout holds is malformed")
    {
        auto overfull = served;
        overfull.served.push_back(overfull.served.front());
        auto stream = Writer {};
        encodePdu(stream, 1, DecodedPdu { overfull });
        CHECK(decodePdu(stream.view()).error() == DecodeError::MalformedPdu);
    }
}

TEST_CASE("the TabEditAcks capability is pinned", "[vthost][proto][tab-edit-acks]")
{
    STATIC_CHECK(std::to_underlying(Capability::TabEditAcks) == 14);
    CHECK(std::ranges::any_of(CapabilityTable, [](CapabilityRow const& row) {
        return row.capability == Capability::TabEditAcks && row.name == "tab-edit-acks";
    }));
}

TEST_CASE("an older sender's Delta and SessionState decode without the OSC 30 tab name", "[vthost][proto]")
{
    // Appended to Delta and SessionState (issue #2170): a peer from before the field sends neither its gate
    // nor its string, and must still decode -- as "unchanged" and "no name". (The catalog round-trip covers a
    // set name.)
    auto delta = Delta {};
    delta.session = 3;
    delta.titleChanged = 1;
    delta.title = "vim";
    auto state = SessionState {};
    state.session = 3;
    state.columns = 80;
    state.lines = 24;
    state.title = "vim";

    SECTION("a Delta that ends before the tab name")
    {
        // The gate byte, the empty string's length, the soft-glyph cells' count and the image placements'
        // count are what the older sender did not send.
        CHECK(decodeAs<Delta>(encodeWithoutTrailingField(DecodedPdu { delta }, /*bytesToDrop=*/4)) == delta);
    }

    SECTION("a Delta that ends before the image placement table")
    {
        // A persisted pane history recorded before the table: its count is the one byte it lacks.
        CHECK(decodeAs<Delta>(encodeWithoutTrailingField(DecodedPdu { delta }, /*bytesToDrop=*/1)) == delta);
    }

    SECTION("a SessionState that ends before the tab name")
    {
        CHECK(decodeAs<SessionState>(encodeWithoutTrailingField(DecodedPdu { state }, /*bytesToDrop=*/1))
              == state);
    }
}

TEST_CASE("DaemonStatusReply carries the workspace count, and a body from before it reads as none",
          "[vthost][proto]")
{
    auto const counted = DaemonStatusReply { .releaseVersion = "0.9.0",
                                             .sessions = 5,
                                             .upgrade = DaemonUpgradeRecord { .generation = 1 },
                                             .relocation = uint8_t { 0 },
                                             .workspaces = 2 };
    CHECK(roundTrip(DecodedPdu { counted }) == DecodedPdu { counted });

    // A daemon from before the field ends its body after the relocation byte, one varint short.
    auto legacy = counted;
    legacy.workspaces = std::nullopt;
    CHECK(decodeAs<DaemonStatusReply>(encodeWithoutTrailingField(DecodedPdu { counted }, /*bytesToDrop=*/1))
          == legacy);
}

TEST_CASE("DaemonStatusReply places the keeper behind a fingerprint, empty without a TCP listener",
          "[vthost][proto]")
{
    auto const kept = DaemonStatusReply { .releaseVersion = "0.9.0",
                                          .upgrade = DaemonUpgradeRecord { .generation = 1 },
                                          .relocation = uint8_t { 0 },
                                          .workspaces = 2,
                                          .keeperProcessId = 4200 };
    SECTION("without a listener, the keeper still round-trips and the fingerprint reads as none")
    {
        CHECK(roundTrip(DecodedPdu { kept }) == DecodedPdu { kept });
    }
    SECTION("with a listener, both round-trip")
    {
        auto withListener = kept;
        withListener.tlsFingerprint = "SHA256:abc";
        CHECK(roundTrip(DecodedPdu { withListener }) == DecodedPdu { withListener });
    }
    SECTION("a daemon from before the keeper ends its body after the fingerprint, one varint short")
    {
        auto withListener = kept;
        withListener.tlsFingerprint = "SHA256:abc";
        auto legacy = withListener;
        legacy.keeperProcessId = std::nullopt;
        CHECK(decodeAs<DaemonStatusReply>(
                  encodeWithoutTrailingField(DecodedPdu { withListener }, /*bytesToDrop=*/2))
              == legacy);
    }
}

TEST_CASE("DaemonStatusReply carries the relocation request, and a body from before it reads as none",
          "[vthost][proto][upgrade]")
{
    auto const refused = DaemonStatusReply { .releaseVersion = "0.9.0",
                                             .processId = 4242,
                                             .sessions = 1,
                                             .lifecycle = 0,
                                             .upgrade = DaemonUpgradeRecord { .generation = 1 },
                                             .relocation = uint8_t { 1 } };
    CHECK(roundTrip(DecodedPdu { refused }) == DecodedPdu { refused });
    CHECK(std::get<DaemonStatusReply>(roundTrip(DecodedPdu { refused })).relocation == uint8_t { 1 });

    // A daemon from before the field ends its body after the upgrade record, one byte short.
    auto legacy = refused;
    legacy.relocation = std::nullopt;
    CHECK(decodeAs<DaemonStatusReply>(encodeWithoutTrailingField(DecodedPdu { refused }, /*bytesToDrop=*/1))
          == legacy);
    CHECK(roundTrip(DecodedPdu { legacy }) == DecodedPdu { legacy });
}

namespace
{
/// A 3x2 glyph at @p position: rows are byte-aligned, so two bytes carry it.
WireSoftGlyph glyphAt(uint8_t position)
{
    return WireSoftGlyph {
        .position = position, .width = 3, .height = 2, .bits = { std::byte { 0b101 }, std::byte { 0b010 } }
    };
}

/// A font with two glyphs, a designator and a load rank.
WireSoftFont sampleFont(uint8_t number)
{
    return WireSoftFont { .fontNumber = number,
                          .designator = " @",
                          .charsetSize = 0,
                          .usage = 1,
                          .fullWidth = 3,
                          .fullHeight = 2,
                          .textWidth = 3,
                          .loadRank = 2,
                          .glyphs = { glyphAt(0x21), glyphAt(0x7F) } };
}

/// @return The body of a SoftFontState holding one font whose single glyph is written as given.
std::vector<std::byte> softFontBody(uint8_t position, uint8_t width, uint8_t height, std::size_t bits)
{
    auto font = Writer {};
    font.u8(0);
    font.string(" @");
    font.u8(0);
    font.u8(0);
    font.u8(width);
    font.u8(height);
    font.u8(0);
    font.u8(0); // load rank
    font.varint(1);
    font.u8(position);
    font.u8(width);
    font.u8(height);
    font.blob(std::vector<std::byte>(bits));
    auto body = Writer {};
    body.varint(1);
    body.varint(2);
    body.varint(1);
    body.blob(font.view());
    return body.take();
}
} // namespace

TEST_CASE("SoftFontState round-trips, and carries each font's load rank", "[vthost][pdu][softfont]")
{
    auto const state =
        SoftFontState { .session = 4, .generation = 9, .fonts = { sampleFont(0), sampleFont(2) } };
    CHECK(roundTrip(DecodedPdu { state }) == DecodedPdu { state });
    // The empty set is how a viewer hears every font is gone.
    CHECK(roundTrip(DecodedPdu { SoftFontState { .session = 4, .generation = 10 } })
          == DecodedPdu { SoftFontState { .session = 4, .generation = 10 } });
    CHECK(std::get<SoftFontState>(roundTrip(DecodedPdu { state })).fonts.back().loadRank == 2);
    STATIC_CHECK(std::to_underlying(PduType::SoftFontState) == 45);
    STATIC_CHECK(std::to_underlying(Capability::SoftFonts) == 22);
    CHECK(std::ranges::any_of(CapabilityTable, [](CapabilityRow const& row) {
        return row.capability == Capability::SoftFonts && row.name == "soft-fonts";
    }));
    // A SoftFontState is a per-session push, so a mirror receives it with the other session events.
    CHECK(asSessionEvent(DecodedPdu { state }).has_value());
}

TEST_CASE("a SoftFontState glyph that does not fit its bitmap is malformed", "[vthost][pdu][softfont]")
{
    auto const accepted = [](std::vector<std::byte> const& body) {
        return decodePdu(frameOf(PduType::SoftFontState, body)).has_value();
    };
    CHECK(accepted(softFontBody(0x21, 3, 2, 2)));
    CHECK_FALSE(accepted(softFontBody(0x21, 3, 2, 1))); // a byte short
    CHECK_FALSE(accepted(softFontBody(0x21, 3, 2, 3))); // a byte over
    CHECK_FALSE(accepted(softFontBody(0x21, 9, 2, 2))); // a nine-wide row takes two bytes
    CHECK_FALSE(accepted(softFontBody(0x1F, 3, 2, 2))); // below the set
    CHECK_FALSE(accepted(softFontBody(0x80, 3, 2, 2))); // above it
}

TEST_CASE("a Delta carries soft-glyph cells, and a body from before them reads as none",
          "[vthost][pdu][softfont]")
{
    auto delta = Delta {};
    delta.session = 3;
    delta.generation = 1;
    delta.softGlyphCells = { SoftGlyphCellEntry { .stableId = -4, .column = 7, .font = 2, .position = 0x7E },
                             SoftGlyphCellEntry {
                                 .stableId = 12, .column = 0, .font = 0, .position = 0x21 } };
    CHECK(roundTrip(DecodedPdu { delta }) == DecodedPdu { delta });

    // An older sender's body ends after the tab name: the cells' count varint is what it did not send.
    auto without = delta;
    without.softGlyphCells.clear();
    CHECK(decodeAs<Delta>(encodeWithoutTrailingField(DecodedPdu { without }, /*bytesToDrop=*/1)) == without);
}

TEST_CASE("an out-of-range soft-glyph cell entry is malformed", "[vthost][pdu][softfont]")
{
    auto const accepted = [](uint8_t font, uint8_t position) {
        auto delta = Delta {};
        delta.session = 3;
        delta.generation = 1;
        delta.softGlyphCells = { SoftGlyphCellEntry {
            .stableId = 1, .column = 2, .font = font, .position = position } };
        auto stream = Writer {};
        encodePdu(stream, 1, DecodedPdu { delta });
        return decodePdu(stream.view()).has_value();
    };
    CHECK(accepted(0, 0x21));
    CHECK(accepted(2, 0x7E));
    CHECK_FALSE(accepted(3, 0x21));
    CHECK_FALSE(accepted(0, 0x20)); // a cell never shows the space of the set
    CHECK_FALSE(accepted(0, 0x7F));
    CHECK_FALSE(accepted(0, 0));
}

TEST_CASE("Pdu.ProgramStatus.timingBlockForNoRecordsSurvives", "[vthost][proto][programstatus]")
{
    // The block leads with its own count, so an empty one still says the peer shares the capability.
    auto const pdu = ProgramStatus { .session = 4, .records = {}, .timing = StatusTimingBlock::Included };
    CHECK(roundTrip(DecodedPdu { pdu }) == DecodedPdu { pdu });
    CHECK(roundTrip(DecodedPdu { ProgramStatus { .session = 4 } })
          == DecodedPdu { ProgramStatus { .session = 4 } });
}

TEST_CASE("Pdu.Input.kindRoundTripsWithAndWithoutCapability", "[vthost][proto][input]")
{
    STATIC_CHECK(std::to_underlying(Capability::InputKinds) == 27);
    CHECK(std::ranges::any_of(CapabilityTable, [](CapabilityRow const& row) {
        return row.capability == Capability::InputKinds && row.name == "input-kinds";
    }));

    auto const other = Input { .session = 7, .data = bytes("\x1b[I"), .kind = InputKind::Other };
    auto const typed = Input { .session = 7, .data = bytes("ls\r"), .kind = InputKind::Keyboard };
    CHECK(roundTrip(DecodedPdu { other }) == DecodedPdu { other });
    CHECK(roundTrip(DecodedPdu { typed }) == DecodedPdu { typed });
    auto const clicked =
        Input { .session = 7, .data = bytes("\x1b[<0;1;1M"), .kind = InputKind::ButtonPress };
    CHECK(roundTrip(DecodedPdu { clicked }) == DecodedPdu { clicked });

    // Without the capability a client sends Other, whose bytes are what an older client sends: no kind byte.
    auto const legacy = bodyOf(DecodedPdu { other });
    CHECK(bodyOf(DecodedPdu { typed }).size()
          == bodyOf(DecodedPdu { Input { .session = 7, .data = bytes("ls\r") } }).size() + 1);
    CHECK(legacy == bodyOf(DecodedPdu { Input { .session = 7, .data = bytes("\x1b[I") } }));

    // A kind a newer peer knows and this end does not reads as Other.
    auto body = bodyOf(DecodedPdu { typed });
    body.back() = std::byte { 0x7F };
    auto const decoded = decodePdu(frameOf(PduType::Input, body));
    REQUIRE(decoded.has_value());
    CHECK(std::get<Input>(decoded->pdu).kind == InputKind::Other);
}

TEST_CASE("an AuthChallenge round-trips and holds its place in the catalog", "[vthost][pdu][auth]")
{
    auto challenge = AuthChallenge {
        .nonce = {}, .methods = std::to_underlying(AuthMethod::Token) | std::to_underlying(AuthMethod::Key)
    };
    for (auto const index: std::views::iota(std::size_t { 0 }, challenge.nonce.size()))
        challenge.nonce[index] = static_cast<std::byte>(index + 1);
    CHECK(roundTrip(DecodedPdu { challenge }) == DecodedPdu { challenge });
    STATIC_CHECK(std::to_underlying(PduType::AuthChallenge) == 55);
    STATIC_CHECK(std::to_underlying(AuthMethod::Token) == 0b01);
    STATIC_CHECK(std::to_underlying(AuthMethod::Key) == 0b10);
}

TEST_CASE("a ClientHello's key proof round-trips; a hello without one still decodes", "[vthost][pdu][auth]")
{
    auto hello = ClientHello {};
    hello.keyProof = KeyProof { .publicKey = { std::byte { 1 }, std::byte { 2 }, std::byte { 3 } },
                                .signature = "-----BEGIN SSH SIGNATURE-----" };
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });

    // With a working directory and an instance too: the proof is appended after both.
    hello.workingDirectory = "/tmp";
    hello.attachIntent.daemonInstance = 7;
    CHECK(roundTrip(DecodedPdu { hello }) == DecodedPdu { hello });

    // A hello that states none is byte for byte what it was, and decodes with no proof.
    auto const plain = ClientHello { .token = "tok" };
    auto const decoded = roundTrip(DecodedPdu { plain });
    CHECK(decoded == DecodedPdu { plain });
    CHECK_FALSE(std::get<ClientHello>(decoded).keyProof.has_value());
}

TEST_CASE("a truncated AuthChallenge or key proof does not decode", "[vthost][pdu][auth]")
{
    // A 31-byte nonce: the methods byte and the nonce's last byte are gone.
    auto const challenge = DecodedPdu { AuthChallenge { .nonce = {}, .methods = 0b10 } };
    CHECK_FALSE(decodePdu(encodeWithoutTrailingField(challenge, 2)).has_value());

    // A proof that ends after the public key: its signature string is missing.
    auto const hello = DecodedPdu { ClientHello {
        .keyProof = KeyProof { .publicKey = { std::byte { 1 } }, .signature = {} } } };
    // Only the empty signature's length byte is cut.
    CHECK_FALSE(decodePdu(encodeWithFieldsCut(hello, [](std::span<std::byte const>) {
                    return std::size_t { 1 };
                })).has_value());
}

TEST_CASE("a key proof larger than its caps is refused", "[vthost][pdu][auth]")
{
    auto const atCap =
        ClientHello { .keyProof = KeyProof { .publicKey = std::vector<std::byte>(MaxKeyProofKeyBytes),
                                             .signature = std::string(MaxKeyProofSignatureBytes, 's') } };
    CHECK(roundTrip(DecodedPdu { atCap }) == DecodedPdu { atCap });

    auto const bigKey =
        ClientHello { .keyProof = KeyProof { .publicKey = std::vector<std::byte>(MaxKeyProofKeyBytes + 1),
                                             .signature = "s" } };
    auto const keyFrame = [&] {
        auto sink = Writer {};
        encodePdu(sink, 1, DecodedPdu { bigKey });
        return std::vector<std::byte>(sink.view().begin(), sink.view().end());
    }();
    CHECK_FALSE(decodePdu(keyFrame).has_value());

    auto const bigSignature =
        ClientHello { .keyProof = KeyProof { .publicKey = { std::byte { 1 } },
                                             .signature = std::string(MaxKeyProofSignatureBytes + 1, 's') } };
    auto sink = Writer {};
    encodePdu(sink, 1, DecodedPdu { bigSignature });
    CHECK_FALSE(decodePdu(std::vector<std::byte>(sink.view().begin(), sink.view().end())).has_value());
}

namespace
{

/// A LayoutState of one tab whose name-bearing fields are both set: the name the user gave it and the
/// runtime title. Recorded as testing::RecordedWireTabNames.
[[nodiscard]] LayoutState namedLayout()
{
    auto const tab = WireTab { .tabId = 2,
                               .activePane = 3,
                               .zoomedPane = 0,
                               .title = "edited {Cwd}",
                               .name = "build",
                               .hasColor = 0,
                               .color = 0,
                               .root = WirePane { .paneId = 3, .session = 1 } };
    return LayoutState { .workspace = 1, .activeTab = 0, .tabs = { tab } };
}

/// Encodes @p pdu under serial 1 and checks its frame is @p recorded; with CONTOUR_UPDATE_FIXTURES=1 prints
/// the frame as @p name instead, and fails.
/// @param name The recording's name in RecordedNameEncodings.hpp.
/// @param pdu The PDU the recording stands for.
/// @param recorded The recording.
void checkPinnedFrame(std::string_view name, DecodedPdu const& pdu, std::span<std::uint8_t const> recorded)
{
    auto stream = Writer {};
    encodePdu(stream, 1, pdu);
    if (vthost::testing::isFixtureUpdateRequested(core::LiveEnvironment {}))
    {
        std::cout << vthost::testing::spelledFixture(name, stream.view());
        FAIL("printed " << name << " instead of comparing; paste it into RecordedNameEncodings.hpp");
    }
    CHECK(std::ranges::equal(stream.view(), std::as_bytes(recorded)));
}

} // namespace

TEST_CASE("the LayoutState of a named and titled tab is pinned", "[vthost][pdu][encoding-pin]")
{
    auto const layout = namedLayout();
    checkPinnedFrame("RecordedWireTabNames", layout, vthost::testing::RecordedWireTabNames);

    auto const decoded =
        decodeAs<LayoutState>(std::as_bytes(std::span { vthost::testing::RecordedWireTabNames }));
    CHECK(decoded == layout);
    REQUIRE(decoded.tabs.size() == 1);
    CHECK(decoded.tabs.at(0).name == "build");
    CHECK(decoded.tabs.at(0).title == "edited {Cwd}");
}

TEST_CASE("the EditTab an old window sent to set a tab's title is pinned, and names the tab",
          "[vthost][pdu][encoding-pin]")
{
    auto const edit = EditTab { .session = 7, .kind = TabEditKind::SetName, .name = "x" };
    checkPinnedFrame("RecordedEditTabSetTitle", edit, vthost::testing::RecordedEditTabSetTitle);

    auto const decoded =
        decodeAs<EditTab>(std::as_bytes(std::span { vthost::testing::RecordedEditTabSetTitle }));
    CHECK(decoded == edit);
    CHECK(decoded.session == 7);
    CHECK(decoded.kind == TabEditKind::SetName);
    CHECK(std::to_underlying(decoded.kind) == 3);
    CHECK(decoded.name == "x");
}

TEST_CASE("the EditTab an old window sent to clear a tab's title is pinned, and clears its name",
          "[vthost][pdu][encoding-pin]")
{
    auto const edit = EditTab { .session = 7, .kind = TabEditKind::ClearName };
    checkPinnedFrame("RecordedEditTabClearTitle", edit, vthost::testing::RecordedEditTabClearTitle);

    auto const decoded =
        decodeAs<EditTab>(std::as_bytes(std::span { vthost::testing::RecordedEditTabClearTitle }));
    CHECK(decoded == edit);
    CHECK(decoded.session == 7);
    CHECK(decoded.kind == TabEditKind::ClearName);
    CHECK(std::to_underlying(decoded.kind) == 4);
}

TEST_CASE("the WorkspaceMeta of a named workspace is pinned", "[vthost][pdu][encoding-pin]")
{
    auto const meta = WorkspaceMeta {
        .workspace = 3,
        .controlId = controlIdFrom(0xA0),
        .name = "ops",
        .git = WireGitInfo { .branch = "main", .kind = GitHeadKindWire::Branch, .ahead = 2, .behind = 7 },
        .position = 5,
    };
    checkPinnedFrame("RecordedWorkspaceMetaName", meta, vthost::testing::RecordedWorkspaceMetaName);

    auto const decoded =
        decodeAs<WorkspaceMeta>(std::as_bytes(std::span { vthost::testing::RecordedWorkspaceMetaName }));
    CHECK(decoded == meta);
    CHECK(decoded.name == "ops");
    CHECK(decoded.position == 5);
}

TEST_CASE("the daemon extension consent PDUs are tags 63 to 65 and round-trip", "[vthost][pdu][consent]")
{
    STATIC_CHECK(std::to_underlying(PduType::ExtensionPermissionRequest) == 63);
    STATIC_CHECK(std::to_underlying(PduType::ExtensionPermissionReply) == 64);
    STATIC_CHECK(std::to_underlying(PduType::ExtensionPermissionSettled) == 65);

    auto const request = DecodedPdu { ExtensionPermissionRequest {
        .name = "example",
        .grantDigest = "9a1b",
        .title = "“example” wants to run in the background",
        .lines = { WireConsentLine { .text = "Module: example@/x.wasm", .weight = 0 },
                   WireConsentLine { .text = "gh-auth (short, in repos): gh auth status", .weight = 1 } } } };
    CHECK(roundTrip(request) == request);
    auto const reply =
        DecodedPdu { ExtensionPermissionReply { .name = "example", .grantDigest = "9a1b", .grantState = 1 } };
    CHECK(roundTrip(reply) == reply);
    CHECK(vthost::grantStateOf(std::get<ExtensionPermissionReply>(roundTrip(reply)).grantState)
          == vthost::GrantState::Granted);
    auto const settled =
        DecodedPdu { ExtensionPermissionSettled { .name = "example", .grantDigest = "9a1b" } };
    CHECK(roundTrip(settled) == settled);

    // A body cut short is malformed.
    auto cut = Writer {};
    cut.string("example");
    CHECK_FALSE(decodePdu(frameOf(PduType::ExtensionPermissionSettled, cut.view())).has_value());
    CHECK_FALSE(decodePdu(frameOf(PduType::ExtensionPermissionReply, cut.view())).has_value());
}

TEST_CASE("the consent proof is tag 66; the hello carries the nonce it answers", "[vthost][pdu][consent]")
{
    STATIC_CHECK(std::to_underlying(PduType::ConsentProof) == 66);
    auto proof = ConsentProof {};
    proof.mac.fill(std::byte { 0xA5 });
    CHECK(roundTrip(DecodedPdu { proof }) == DecodedPdu { proof });

    auto hello = ServerHello { .layout = HelloLayout::Negotiating, .agreedVersion = 1 };
    CHECK(std::get<ServerHello>(roundTrip(DecodedPdu { hello })).consentNonce == std::nullopt);
    auto nonce = std::array<std::byte, 32> {};
    nonce.fill(std::byte { 0x3C });
    hello.consentNonce = nonce;
    CHECK(std::get<ServerHello>(roundTrip(DecodedPdu { hello })).consentNonce == nonce);
}

TEST_CASE("the extension presence PDUs are tags 67 to 69 and round-trip", "[vthost][pdu][presence][proto]")
{
    STATIC_CHECK(std::to_underlying(PduType::ExtensionPresence) == 67);
    STATIC_CHECK(std::to_underlying(PduType::InvokeExtensionAction) == 68);
    STATIC_CHECK(std::to_underlying(PduType::RevealPane) == 69);

    auto const presence = DecodedPdu { ExtensionPresence {
        .extensions = {
            WireExtensionPresence {
                .extension = "example",
                .title = "Agents",
                .state = WirePresenceState::Running,
                .rows = { WireActionRow { .id = "open", .title = "Open Agents" },
                          WireActionRow { .id = "refresh", .title = "Refresh Agents" },
                          WireActionRow { .id = "show-blocked", .title = "Show blocked runs" } } },
            WireExtensionPresence { .extension = "notes",
                                    .title = "notes",
                                    .state = WirePresenceState::AwaitingGrant,
                                    .rows = {} } } } };
    CHECK(roundTrip(presence) == presence);
    auto const invoke = DecodedPdu { InvokeExtensionAction { .extension = "example", .action = "open" } };
    CHECK(roundTrip(invoke) == invoke);
    auto const reveal = DecodedPdu { RevealPane { .session = 42 } };
    CHECK(roundTrip(reveal) == reveal);

    // A state byte no enumerator has reads as Unavailable: nothing an invocation could do.
    auto unknown = Writer {};
    unknown.varint(1);
    unknown.string("x");
    unknown.string("x");
    unknown.u8(0xEE);
    unknown.varint(0);
    auto const decoded = decodePdu(frameOf(PduType::ExtensionPresence, unknown.view()));
    REQUIRE(decoded.has_value());
    CHECK(std::get<ExtensionPresence>(decoded->pdu).extensions.at(0).state == WirePresenceState::Unavailable);

    // A body cut short is malformed.
    auto cut = Writer {};
    cut.string("example");
    CHECK_FALSE(decodePdu(frameOf(PduType::InvokeExtensionAction, cut.view())).has_value());
    CHECK_FALSE(decodePdu(frameOf(PduType::ExtensionPresence, cut.view())).has_value());
}

TEST_CASE("OpenUrl is tag 70 and round-trips", "[vthost][pdu][presence][proto]")
{
    STATIC_CHECK(std::to_underlying(PduType::OpenUrl) == 70);
    auto const open =
        DecodedPdu { OpenUrl { .url = "https://github.com/contour-terminal/contour/pull/2369" } };
    CHECK(roundTrip(open) == open);
    CHECK_FALSE(decodePdu(frameOf(PduType::OpenUrl, {})).has_value());
}

TEST_CASE("SessionForeground is tag 71 and round-trips", "[vthost][pdu][foreground][proto]")
{
    STATIC_CHECK(std::to_underlying(PduType::SessionForeground) == 71);
    auto const pdu =
        DecodedPdu { SessionForeground { .session = 300, .state = 2, .program = "cargo-nextest" } };
    CHECK(roundTrip(pdu) == pdu);
    CHECK_FALSE(decodePdu(frameOf(PduType::SessionForeground, {})).has_value());
}

TEST_CASE("foregroundFromWire reads every known state back and anything else as Unknown",
          "[vthost][proto][foreground]")
{
    using vtpty::ForegroundActivity;
    using vtpty::ForegroundState;
    for (auto const& activity: { ForegroundActivity {},
                                 ForegroundActivity { .state = ForegroundState::Idle, .program = {} },
                                 ForegroundActivity { .state = ForegroundState::Running, .program = "vim" } })
        CHECK(vthost::foregroundFromWire(vthost::foregroundToWire(3, activity)) == activity);
    CHECK(vthost::foregroundFromWire({ .session = 3, .state = 3, .program = "vim" })
          == ForegroundActivity {});
    CHECK(vthost::foregroundFromWire({ .session = 3, .state = 1, .program = "vim" }).program.empty());
}

namespace
{
/// What InvokeExtensionAction must stay: two names and nothing else.
struct TwoStrings
{
    std::string first;
    std::string second;
};
} // namespace

TEST_CASE("InvokeExtensionAction has no arguments", "[vthost][pdu][presence][proto]")
{
    STATIC_CHECK(std::is_aggregate_v<InvokeExtensionAction>);
    STATIC_CHECK(sizeof(InvokeExtensionAction) == sizeof(TwoStrings));

    auto body = Writer {};
    body.string("example");
    body.string("open");
    auto trailing = Writer {};
    trailing.string("example");
    trailing.string("open");
    trailing.u8(0x01);
    trailing.u8(0x02);
    trailing.u8(0x03);
    auto const plain = decodePdu(frameOf(PduType::InvokeExtensionAction, body.view()));
    auto const extended = decodePdu(frameOf(PduType::InvokeExtensionAction, trailing.view()));
    REQUIRE(plain.has_value());
    REQUIRE(extended.has_value());
    CHECK(extended->pdu == plain->pdu);
    CHECK(std::get<InvokeExtensionAction>(extended->pdu)
          == InvokeExtensionAction { .extension = "example", .action = "open" });
}
