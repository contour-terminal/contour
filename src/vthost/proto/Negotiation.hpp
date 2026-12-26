// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Version-range and capability negotiation of the native protocol. Pure and dependency-free: the
/// hello codec and the handshakes are built on it.

#include <array>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vthost::proto
{

/// An inclusive range of protocol versions a peer speaks.
struct VersionRange
{
    uint32_t min = 0; ///< Lowest version spoken.
    uint32_t max = 0; ///< Highest version spoken.

    bool operator==(VersionRange const&) const = default;
};

/// The `u32` every negotiating hello leads with. A hello leading with any other value is decoded as a
/// pre-negotiation codec's: as far as that value, into the range of it alone (@see isPreNegotiation for
/// which such ranges predate negotiation; a larger one is simply a range this build does not speak).
constexpr uint32_t NegotiatingHelloMarker = 4;

/// The version range this build speaks.
constexpr VersionRange SupportedVersions { .min = 5, .max = 5 };

/// An optional feature a peer may offer on top of the negotiated version.
enum class Capability : uint8_t
{
    ExtensionPermissions = 1,
    DaemonControl = 2, ///< The peer serves DaemonStatusRequest and StopDaemon.
    /// The peer spawns the first session at the ClientHello's client area. Informational only: the field
    /// travels in the ClientHello, before the ServerHello says what the daemon offers, so neither end can
    /// gate on it. A daemon applies a present client area regardless; a client sends it regardless. Do not
    /// make either end require it -- that breaks every peer from before it.
    InitialClientArea = 3,
    AttachIntent = 4,  ///< The peer honours the ClientHello's attach intent (which workspace to select).
    ProfileByName = 5, ///< The peer resolves the profile name a hello or spawning verb carries.
    TabEdits = 6,      ///< The peer serves EditTab.
    Heartbeat = 7,     ///< The peer echoes Heartbeat.
    /// The peer keeps its workspace across a restart: it snapshots its workspaces, tabs and panes, restores
    /// them at its next start, and honours StopReason::UserKeepingWorkspaces. A daemon offers it while its
    /// persistence is on.
    WorkspaceRestore = 8,
    ControlApi = 9,     ///< The peer serves ControlRequest, ControlReply and ControlEvent.
    ProgramStatus = 10, ///< The peer pushes, or mirrors, a session's OSC 7501 records (PDU ProgramStatus).
    /// The peer shows a PermissionRequest's control permissions in its prompt. A daemon sends a question
    /// that asks for any only to a client sharing it: one that would prompt without them would have its user
    /// grant what they were never shown.
    ControlPermissions = 11,
    /// The peer pushes, or mirrors, what a session's terminal does with typed text (PDU SessionInputEcho), so
    /// a client locks a pane at a password prompt and turns its OS's secure keyboard entry on.
    InputEcho = 12,
    /// The peer serves MergeTabIntoSplit: it grafts a whole tab, sessions and all, beside a pane of another
    /// tab. A daemon without it cannot move a tab's sessions into a split, so a client does not offer
    /// drop-to-split.
    TabMerge = 13,
    /// The peer acknowledges EditTab: a daemon stamps each LayoutState it pushes with the serial of the last
    /// EditTab of the connection it had served when it composed the push (LayoutState::servedEdit), and a
    /// client keeps the edits a push predates in force over it (vthost::client::PendingTabEdits). Without it
    /// a push composed before the daemon read the client's EditTab undoes the edit until the echo arrives.
    TabEditAcks = 14,
    /// The peer applies the ClientHello's light/dark preference. Informational only, as InitialClientArea is:
    /// the field travels before the ServerHello, so a client sends it regardless and a daemon predating it
    /// ignores it.
    ColorPreference = 15,
    /// The peer serves MoveNode: it moves a pane or a whole tab to an edge of a pane, onto a pane, into a
    /// workspace's tab well or into a new workspace. A daemon without it cannot, so a client does not offer
    /// the drop and tells its user instead.
    MoveNode = 16,
    /// The peer marks the end of each layout push: a daemon follows the LayoutStates it pushes for one change
    /// -- however many model events it fired, across every workspace the connection follows -- with one
    /// LayoutBatchEnd, and a client decides what the push dropped only then. Without it a client cannot tell
    /// the last workspace's layout of a push from one still in flight, and decides at the end of each read.
    LayoutBatch = 17,
    /// The peer serves UpgradeDaemon and announces DaemonUpgrading: a daemon replaces itself in place, and a
    /// client that negotiated this waits for the same daemon to come back instead of starting a new one.
    LiveUpgrade = 18,
    /// The peer re-asserts its pane sizes on demand: a client answers PanesReprojected by re-sending every
    /// pane's size. The daemon no longer offers it -- it restores the survivors' pane sizes itself when a
    /// client departs, where several survivors' re-asserts would fight its pick -- and a client keeps
    /// offering it for interop with daemons built while they sent it on every departure.
    PanesReprojected = 19,
    /// The peer applies the cell size in pixels a client states (ClientHello, ResizeRequest and ResizePane
    /// `cellPixelSize`), so a daemon-hosted pane lays images out on the client's real cell. Informational
    /// like ColorPreference: a client sends the field regardless and a daemon predating it ignores it.
    CellPixelSize = 20,
    /// The peer lands a SessionClipboard where its `selection` names, in OSC 52's letters (`c` the clipboard,
    /// `p` the primary selection, `cp` both). A client predating it puts every one on the clipboard, so a
    /// daemon sends a client without it only a write that names the clipboard, as `c`: a write to the primary
    /// selection alone would otherwise overwrite what its user copied.
    ClipboardTargets = 21,
    /// The peer mirrors DECDLD soft fonts: the daemon sends a SoftFontState whenever a session's fonts change
    /// and the soft-glyph cells beside each Delta's rows (`softGlyphCells`). Without it a client shows the
    /// cells' real characters, which the rows carry either way.
    SoftFonts = 22,
    // 23 was WorkspaceFollow: retired, never reused.
    /// The peer serves a daemon-initiated switch of the window showing a workspace (SwitchRequest,
    /// SwitchReply).
    WorkspaceSwitch = 24,
    // 25 was WorkspaceShown: retired, never reused.
    /// The peer carries each program-status record's origin, `since` instant and generation (the trailing
    /// timing block of ProgramStatus). Without it a record travels as before and reads as the program's own,
    /// with no instant and no generation.
    ProgramStatusTiming = 26,
    /// The peer marks each Input with what it carries (`Input::kind`): the client says which bytes are the
    /// user's keys and paste, and the daemon lets only those answer an integration that waits on the user.
    /// Without it every Input reads as Other, which answers nothing.
    InputKinds = 27,
    /// The peer serves a connection that selects one workspace of the daemon (SelectWorkspace) and is sent
    /// every other workspace's panes as status only (PaneSummary), reports its focus (ReportFocus) and is
    /// told its raise role (NotifyRole).
    DaemonFollow = 28,
    /// The peer states each workspace's label, control id and git state (WorkspaceMeta): in full after the
    /// hello and for a workspace created since, and as a delta on each change.
    WorkspaceMeta = 29,
    /// The peer reads a Goodbye: the client says its connection ends on purpose, and the daemon frees the
    /// workspace its window showed at once instead of holding it for the reconnect grace. Without it a
    /// client's end is a drop, which is what an older daemon takes it for.
    ClientGoodbye = 30,
    /// The peer reads an OpenFirstTab: a client that attached to a workspace holding no tab asks the daemon
    /// for the first one, which the daemon opens there. Without it the client waits for a tab, which is what
    /// an older daemon makes of every attach to such a workspace.
    LaunchFirstTab = 31,
    /// compat(0.9.0): the peer speaks the control API's `name` spelling (`name` keys, `object.rename`,
    /// `object.renamed`). Without it the other end speaks the old one to it (`label` keys, `object.setLabel`,
    /// `workspace.labelChanged`), through vtcontrol's legacy spelling table.
    Names = 32,
    /// The peer carries a workspace's colour: a client sets it (SetWorkspaceColor), and the daemon states it
    /// in WorkspaceMeta's colour field, in full and as a delta on each change. Without it a client does not
    /// send the PDU, and the daemon states no colour to it, so an older client's metadata is what it was.
    WorkspaceColor = 33,
    /// The peer reads the daemon-scoped extensions' consent PDUs (ExtensionPermissionRequest, -Reply,
    /// -Settled): a client that can ask its user in a window offers it. A client without it is never asked,
    /// and a reply from it is ignored -- only a window may grant a daemon extension.
    DaemonExtensionConsent = 34,
    /// The peer reads the daemon extensions' palette PDUs (ExtensionPresence, InvokeExtensionAction,
    /// RevealPane) and the served tabs trailing LayoutState: a client with a command palette offers it. A
    /// client without it is never sent the extensions' rows or which tabs they serve, and an invocation from
    /// it is dropped. It requires TabEditAcks (CapabilityRequirementTable): the served tabs are written after
    /// LayoutState::servedEdit, so a peer offering it without TabEditAcks does not share it.
    ExtensionPresence = 35,
    /// The peer reads OpenUrl: a client that can open a web link on its own machine, as following a hyperlink
    /// there does, offers it. A daemon sends a daemon extension's url-open only to such a client, and the
    /// extension is told `not-supported-yet` for any other.
    UrlOpen = 36,
    /// The peer pushes, or mirrors, whether a session's shell is idle or which program runs in front of it
    /// (PDU SessionForeground), so that a window can ask before it closes a pane whose program would be lost.
    /// Without it a client cannot tell, and asks.
    ForegroundActivity = 37,
};

/// One row of the table naming a Capability.
struct CapabilityRow
{
    Capability capability;
    std::string_view name;
};

/// Every known Capability, with its name.
constexpr std::array CapabilityTable {
    CapabilityRow { .capability = Capability::ExtensionPermissions, .name = "extension-permissions" },
    CapabilityRow { .capability = Capability::DaemonControl, .name = "daemon-control" },
    CapabilityRow { .capability = Capability::InitialClientArea, .name = "initial-client-area" },
    CapabilityRow { .capability = Capability::AttachIntent, .name = "attach-intent" },
    CapabilityRow { .capability = Capability::ProfileByName, .name = "profile-by-name" },
    CapabilityRow { .capability = Capability::TabEdits, .name = "tab-edits" },
    CapabilityRow { .capability = Capability::Heartbeat, .name = "heartbeat" },
    CapabilityRow { .capability = Capability::WorkspaceRestore, .name = "workspace-restore" },
    CapabilityRow { .capability = Capability::ControlApi, .name = "control-api" },
    CapabilityRow { .capability = Capability::ProgramStatus, .name = "program-status" },
    CapabilityRow { .capability = Capability::ControlPermissions, .name = "control-permissions" },
    CapabilityRow { .capability = Capability::InputEcho, .name = "input-echo" },
    CapabilityRow { .capability = Capability::TabMerge, .name = "tab-merge" },
    CapabilityRow { .capability = Capability::TabEditAcks, .name = "tab-edit-acks" },
    CapabilityRow { .capability = Capability::ColorPreference, .name = "color-preference" },
    CapabilityRow { .capability = Capability::MoveNode, .name = "move-node" },
    CapabilityRow { .capability = Capability::LayoutBatch, .name = "layout-batch" },
    CapabilityRow { .capability = Capability::LiveUpgrade, .name = "live-upgrade" },
    CapabilityRow { .capability = Capability::PanesReprojected, .name = "panes-reprojected" },
    CapabilityRow { .capability = Capability::CellPixelSize, .name = "cell-pixel-size" },
    CapabilityRow { .capability = Capability::ClipboardTargets, .name = "clipboard-targets" },
    CapabilityRow { .capability = Capability::SoftFonts, .name = "soft-fonts" },
    CapabilityRow { .capability = Capability::WorkspaceSwitch, .name = "workspace-switch" },
    CapabilityRow { .capability = Capability::ProgramStatusTiming, .name = "program-status-timing" },
    CapabilityRow { .capability = Capability::InputKinds, .name = "input-kinds" },
    CapabilityRow { .capability = Capability::DaemonFollow, .name = "daemon-follow" },
    CapabilityRow { .capability = Capability::WorkspaceMeta, .name = "workspace-meta" },
    CapabilityRow { .capability = Capability::ClientGoodbye, .name = "client-goodbye" },
    CapabilityRow { .capability = Capability::LaunchFirstTab, .name = "launch-first-tab" },
    CapabilityRow { .capability = Capability::Names, .name = "names" },
    CapabilityRow { .capability = Capability::WorkspaceColor, .name = "workspace-color" },
    CapabilityRow { .capability = Capability::DaemonExtensionConsent, .name = "daemon-extension-consent" },
    CapabilityRow { .capability = Capability::ExtensionPresence, .name = "extension-presence" },
    CapabilityRow { .capability = Capability::UrlOpen, .name = "url-open" },
    CapabilityRow { .capability = Capability::ForegroundActivity, .name = "foreground-activity" },
};

/// One row of the table naming what a Capability cannot be shared without.
struct CapabilityRequirement
{
    Capability capability;  ///< The dependent capability.
    Capability requirement; ///< What must be shared as well for @ref capability to be.
};

/// Every capability that is shared only together with another. intersect() drops a dependent capability whose
/// requirement is not shared, so that both ends of a connection agree on what the other reads.
constexpr std::array CapabilityRequirementTable {
    // The served tabs trail LayoutState::servedEdit, which only a TabEditAcks connection is sent.
    CapabilityRequirement { .capability = Capability::ExtensionPresence,
                            .requirement = Capability::TabEditAcks },
};

/// A set of capability idents. Raw idents, so a newer peer's unknown ones survive decoding and tracing.
struct CapabilitySet
{
    std::vector<uint64_t> idents; ///< The idents, as received or built.

    /// Tells whether @p capability is in the set.
    /// @param capability The capability to look for.
    /// @return true if its ident is present.
    [[nodiscard]] bool contains(Capability capability) const noexcept;

    /// Builds a set from known capabilities.
    /// @param capabilities The capabilities to include.
    /// @return The set.
    [[nodiscard]] static CapabilitySet of(std::initializer_list<Capability> capabilities);

    bool operator==(CapabilitySet const&) const = default;
};

/// Drops from @p set every capability whose requirement is not in it, until none is left to drop: a
/// requirement dropped in turn drops what requires it, however long the chain (A requires B requires C).
/// @param set The set to trim.
/// @param requirements The requirement rows to apply; CapabilityRequirementTable for the protocol's own.
/// @return @p set without any capability whose requirement it does not hold.
[[nodiscard]] CapabilitySet withRequirementsMet(CapabilitySet set,
                                                std::span<CapabilityRequirement const> requirements);

/// Intersects two sets.
/// @param a First set.
/// @param b Second set.
/// @return The common idents, sorted and de-duplicated, without any capability whose requirement
///         (CapabilityRequirementTable) is not among them (withRequirementsMet()).
[[nodiscard]] CapabilitySet intersect(CapabilitySet const& a, CapabilitySet const& b);

/// The outcome of a successful handshake.
struct Negotiated
{
    uint32_t version = 0;           ///< The agreed protocol version.
    CapabilitySet peerCapabilities; ///< What the peer offered.
    CapabilitySet shared;           ///< What both offered.
};

/// A refused handshake: both ranges, so either end can name them. A pre-negotiation peer of codec `v`
/// is `theirs = { v, v }`.
struct HandshakeRefusal
{
    VersionRange ours;   ///< The range of the end reporting.
    VersionRange theirs; ///< The range of the peer.

    bool operator==(HandshakeRefusal const&) const = default;
};

/// Tells whether a range belongs to a peer that predates version negotiation.
/// @param range The peer's range.
/// @return true if `range.max < NegotiatingHelloMarker`.
[[nodiscard]] bool isPreNegotiation(VersionRange range) noexcept;

/// Picks the highest version both ranges contain.
/// @param ours Our range.
/// @param theirs The peer's range.
/// @return The version, or the refusal naming both ranges (disjoint, malformed, or pre-negotiation).
[[nodiscard]] std::expected<uint32_t, HandshakeRefusal> negotiate(VersionRange ours, VersionRange theirs);

/// Which end is being described.
enum class PeerRole : uint8_t
{
    Daemon, ///< The peer is the daemon; the text is for the client's user.
    Client, ///< The peer is the client; the text is for the daemon's log.
};

/// Phrases a refusal for a human. When the ranges overlap, the refusal was not about the version.
/// @param refusal The refusal.
/// @param peer The role of the peer that refused or was refused.
/// @return The text.
[[nodiscard]] std::string describe(HandshakeRefusal const& refusal, PeerRole peer);

} // namespace vthost::proto
