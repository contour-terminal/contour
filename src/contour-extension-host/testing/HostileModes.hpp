// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The ways the hostile extension host misbehaves, one row each: what the crash and hostility tests start in
/// place of the real one, to prove Contour survives a host that does not play by the rules. Never installed.
///
/// A row whose misbehaviour is an incident runs the real host behind a relay: every channel Contour handed
/// over, both ways, is split into frames (proto::frameSizeOf()) and forwarded as it came, until the first
/// frame the row's trigger names -- once per process, so once per incarnation. There the row's action
/// happens in place of, or after, forwarding it. A descriptor Contour grants with an Instantiate is forwarded
/// with it. A row that scribbles on the memory Contour grants runs the relay too, with or without an
/// incident. Adding a misbehaviour is adding a row; only a new kind of action needs code (HostileHost.cpp).

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include <vtextension/wasm/remote/proto/Pdu.hpp>

namespace contour::extension_host::testing
{

namespace proto = vtextension::wasm::remote::proto;

/// The wake signal the real host listens on.
enum class WakeSource : uint8_t
{
    Contour, ///< The one Contour handed over: an interrupt reaches the host.
    Silent,  ///< One of its own that nobody signals: the host never reads the interrupt page.
};

/// How the real host reaches its instances' memory.
enum class HostMemory : uint8_t
{
    AsBuilt, ///< As the real host does: shared wherever the system can map it.
    Copied,  ///< Copied over the protocol, as a host that cannot map memory does; its Hello says so.
};

/// What becomes of the memory Contour grants each instance.
enum class GrantedMemory : uint8_t
{
    Untouched, ///< Only the real host touches it, as its guest says.
    Scribbled, ///< The relay maps it too, and a thread of its own flips its bytes until the host ends.
};

/// What the host does once it ended because Contour's channels did.
enum class AfterContourEnds : uint8_t
{
    Exit,             ///< Exits, as the real host does.
    SleepUntilKilled, ///< Neither exits nor heeds SIGTERM: it sleeps until it is killed.
};

/// What the hostile host does at the frame its trigger names. The actions on memory reads act where memory is
/// copied: their rows run a host that copies it (HostMemory::Copied).
enum class HostileAction : uint8_t
{
    Abort,                   ///< std::abort(): the host crashes.
    Segfault,                ///< Dies as a segmentation fault does, whatever handler a sanitizer installed.
    ForwardThenExit,         ///< Forwards the frame, then exits at once with code 3.
    Exit,                    ///< Exits at once with code 3, the frame not forwarded.
    ForwardWrongVersion,     ///< Forwards a Hello that names a protocol version Contour does not speak.
    StopReadingChannel,      ///< Reads nothing more of that channel, the frame included; stays alive.
    StopReadingEveryChannel, ///< Reads nothing more of any of Contour's channels; stays alive.
    AnswerGarbage,           ///< Swallows the frame and answers GarbageAnswer on its channel.
    AnswerOverCapMemory,     ///< Swallows a MemoryRead and answers a MemoryData header past the size cap.
    AnswerShortMemory,       ///< Swallows a MemoryRead and answers a well-formed MemoryData one byte short.
    AnswerHalfMemory,        ///< Swallows a MemoryRead and answers a MemoryData header and half its body.
    HoldBack,                ///< Holds the frame, and every one after it that way, back forever.
    GrowPastTheObject,       ///< Forwards a Grow asking for a page more than the instance's object holds.
    GrowToNothing,           ///< Forwards a Grow asking for 0 bytes: a shrink.
    GrowUnaligned,           ///< Forwards a Grow asking for one byte more than it did: not whole pages.
    GrowAnotherInstance,     ///< Forwards a Grow naming the next instance's id, not the one growing.
    ForwardWithDescriptor, ///< Forwards the frame to Contour with a descriptor of /dev/null attached (POSIX).
    ExitAsMemoryUnusable,  ///< Swallows the frame, and exits as the real host does once granted memory
                           ///< cannot be opened (HostProcessExit::MemoryUnusable).
};

/// What HostileAction::AnswerGarbage answers: 64 bytes, produced once from `std::mt19937 { 0x5eed }` (the
/// low byte of each of its first 64 outputs) and fixed here, so that every run answers the same garbage.
/// They read as a frame whose kind is no PduKind: a violation at once, not a frame still arriving.
inline constexpr auto GarbageAnswer = std::to_array<uint8_t>({
    0xf7, 0x4a, 0xff, 0xd8, 0x1e, 0xe5, 0xd6, 0x65, 0x8a, 0x76, 0x53, 0xef, 0xd4, 0xd2, 0x1a, 0x8b,
    0xe8, 0x7a, 0xdb, 0xb4, 0x87, 0xd0, 0xf5, 0x51, 0xf4, 0xe0, 0xac, 0x8f, 0xba, 0x5c, 0x8c, 0xbb,
    0x84, 0xc8, 0xb0, 0xab, 0xaa, 0x52, 0x1d, 0x60, 0xbf, 0x83, 0x6c, 0xec, 0xc9, 0x18, 0xf1, 0x89,
    0x06, 0x50, 0x79, 0x8b, 0x70, 0xae, 0xeb, 0x47, 0x27, 0xd1, 0x48, 0x7b, 0x73, 0xf9, 0xcb, 0xe5,
});

/// What a frame must carry, beyond its kind, for an incident to happen at it.
enum class FrameContent : uint8_t
{
    Any,          ///< Whatever it carries.
    KeptArtifact, ///< A Load carrying code Contour kept from an earlier compile.
};

/// The frame an incident happens at: the first one of `kind` travelling `direction` on a channel of kind
/// `channel` that carries `content`, once a frame of kind `after` passed on any channel either way.
struct HostileTrigger
{
    proto::Direction direction; ///< The way the frame travels.
    proto::ChannelKind channel; ///< The kind of channel it travels on.
    proto::PduKind kind;        ///< Its kind.
    std::optional<proto::PduKind>
        after {}; ///< Only once a frame of this kind passed; nothing: from the start.
    FrameContent content = FrameContent::Any; ///< What it must carry.
};

/// One thing the host does wrong, once.
struct HostileIncident
{
    HostileTrigger trigger; ///< Where it happens.
    HostileAction action;   ///< What happens there.
};

/// One way the hostile host misbehaves, and its name on the command line.
struct HostileModeRow
{
    std::string_view name;                              ///< What `--hostile=<name>` names it.
    WakeSource wake = WakeSource::Contour;              ///< The wake signal the host listens on.
    AfterContourEnds afterEnd = AfterContourEnds::Exit; ///< What it does once Contour's channels ended.
    std::optional<HostileIncident> incident {}; ///< What it does wrong in the protocol; nothing to relay.
    HostMemory memory = HostMemory::AsBuilt;    ///< How the real host reaches memory.
    GrantedMemory granted = GrantedMemory::Untouched; ///< What becomes of the memory Contour grants.
};

namespace detail
{
    /// @return The trigger of a frame of @p kind, sent by Contour on a lane.
    [[nodiscard]] constexpr HostileTrigger contourOnLane(proto::PduKind kind) noexcept
    {
        return HostileTrigger { .direction = proto::Direction::ToHelper,
                                .channel = proto::ChannelKind::Lane,
                                .kind = kind };
    }

    /// @return The trigger of a frame of @p kind, sent by the host on a lane.
    [[nodiscard]] constexpr HostileTrigger hostOnLane(proto::PduKind kind) noexcept
    {
        return HostileTrigger { .direction = proto::Direction::ToParent,
                                .channel = proto::ChannelKind::Lane,
                                .kind = kind };
    }

    /// @return The trigger of a frame of @p kind, sent by the host on the control channel.
    [[nodiscard]] constexpr HostileTrigger hostOnControl(proto::PduKind kind) noexcept
    {
        return HostileTrigger { .direction = proto::Direction::ToParent,
                                .channel = proto::ChannelKind::Control,
                                .kind = kind };
    }
} // namespace detail

/// Every way the hostile host misbehaves.
inline constexpr auto HostileModes = std::array {
    HostileModeRow { .name = "ignore-interrupt", .wake = WakeSource::Silent },
    HostileModeRow { .name = "ignore-eof", .afterEnd = AfterContourEnds::SleepUntilKilled },
    HostileModeRow {
        .name = "stop-reading-after-instantiate",
        .incident = HostileIncident { .trigger = HostileTrigger { .direction = proto::Direction::ToHelper,
                                                                  .channel = proto::ChannelKind::Control,
                                                                  .kind = proto::PduKind::Load,
                                                                  .after = proto::PduKind::Instantiated },
                                      .action = HostileAction::StopReadingChannel } },
    HostileModeRow { .name = "abort",
                     .incident = HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::Call),
                                                   .action = HostileAction::Abort } },
    HostileModeRow { .name = "segfault",
                     .incident = HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::Call),
                                                   .action = HostileAction::Segfault } },
    HostileModeRow {
        .name = "exit-in-callhost",
        .incident = HostileIncident { .trigger = HostileTrigger { .direction = proto::Direction::ToParent,
                                                                  .channel = proto::ChannelKind::Lane,
                                                                  .kind = proto::PduKind::CallHost },
                                      .action = HostileAction::ForwardThenExit } },
    HostileModeRow { .name = "stop-reading",
                     .incident = HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::Call),
                                                   .action = HostileAction::StopReadingEveryChannel } },
    HostileModeRow { .name = "garbage",
                     .incident = HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::Call),
                                                   .action = HostileAction::AnswerGarbage } },
    HostileModeRow { .name = "over-cap",
                     .incident =
                         HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::MemoryRead),
                                           .action = HostileAction::AnswerOverCapMemory },
                     .memory = HostMemory::Copied },
    HostileModeRow { .name = "bogus-size",
                     .incident =
                         HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::MemoryRead),
                                           .action = HostileAction::AnswerShortMemory },
                     .memory = HostMemory::Copied },
    HostileModeRow { .name = "stall-after-header",
                     .incident =
                         HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::MemoryRead),
                                           .action = HostileAction::AnswerHalfMemory },
                     .memory = HostMemory::Copied },
    HostileModeRow { .name = "exit-before-hello",
                     .incident = HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::Hello),
                                                   .action = HostileAction::Exit } },
    HostileModeRow { .name = "wrong-version",
                     .incident = HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::Hello),
                                                   .action = HostileAction::ForwardWrongVersion } },
    HostileModeRow { .name = "hang-at-create-runtime",
                     .incident =
                         HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::RuntimeCreated),
                                           .action = HostileAction::HoldBack } },
    HostileModeRow {
        .name = "stop-reading-at-release",
        .incident = HostileIncident { .trigger = HostileTrigger { .direction = proto::Direction::ToHelper,
                                                                  .channel = proto::ChannelKind::Control,
                                                                  .kind = proto::PduKind::Release,
                                                                  .after = proto::PduKind::Instantiated },
                                      .action = HostileAction::StopReadingChannel } },
    HostileModeRow { .name = "hang-at-handshake",
                     .incident = HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::Hello),
                                                   .action = HostileAction::HoldBack } },
    HostileModeRow { .name = "hang-at-load",
                     .incident = HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::Loaded),
                                                   .action = HostileAction::HoldBack } },
    HostileModeRow {
        .name = "die-on-artifact",
        .incident = HostileIncident { .trigger = HostileTrigger { .direction = proto::Direction::ToHelper,
                                                                  .channel = proto::ChannelKind::Control,
                                                                  .kind = proto::PduKind::Load,
                                                                  .content = FrameContent::KeptArtifact },
                                      .action = HostileAction::Abort } },
    HostileModeRow { .name = "hang-at-instantiate",
                     .incident =
                         HostileIncident { .trigger = detail::hostOnControl(proto::PduKind::Instantiated),
                                           .action = HostileAction::HoldBack } },
    HostileModeRow { .name = "grow-past-cap",
                     .incident = HostileIncident { .trigger = detail::hostOnLane(proto::PduKind::Grow),
                                                   .action = HostileAction::GrowPastTheObject } },
    HostileModeRow { .name = "grow-shrinks",
                     .incident = HostileIncident { .trigger = detail::hostOnLane(proto::PduKind::Grow),
                                                   .action = HostileAction::GrowToNothing } },
    HostileModeRow { .name = "grow-unaligned",
                     .incident = HostileIncident { .trigger = detail::hostOnLane(proto::PduKind::Grow),
                                                   .action = HostileAction::GrowUnaligned } },
    HostileModeRow { .name = "grow-wrong-instance",
                     .incident = HostileIncident { .trigger = detail::hostOnLane(proto::PduKind::Grow),
                                                   .action = HostileAction::GrowAnotherInstance } },
    HostileModeRow { .name = "descriptor-up",
                     .incident = HostileIncident { .trigger = detail::hostOnLane(proto::PduKind::CallResult),
                                                   .action = HostileAction::ForwardWithDescriptor } },
    HostileModeRow { .name = "memory-unusable",
                     .incident = HostileIncident { .trigger = detail::contourOnLane(proto::PduKind::Grown),
                                                   .action = HostileAction::ExitAsMemoryUnusable } },
    HostileModeRow { .name = "scribble-memory", .granted = GrantedMemory::Scribbled },
    HostileModeRow { .name = "copy-memory", .memory = HostMemory::Copied },
};

/// The only argument the hostile host takes beyond the real one's. Without it, it serves as the real host
/// does: how a test makes the host started after the first one behave.
inline constexpr auto HostileOption = std::string_view { "--hostile=" };

/// @param name A mode's name.
/// @return The mode of that name; nothing if there is none.
[[nodiscard]] constexpr HostileModeRow const* hostileModeNamed(std::string_view name) noexcept
{
    auto const row = std::ranges::find(HostileModes, name, &HostileModeRow::name);
    return row != HostileModes.end() ? &*row : nullptr;
}

} // namespace contour::extension_host::testing
