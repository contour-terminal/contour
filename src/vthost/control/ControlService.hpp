// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// `ControlService` — the daemon's control API, served over its `SessionHost`.

#include <core/platform/Clock.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <vtcontrol/Catalog.hpp>
#include <vtcontrol/ControlApi.hpp>
#include <vtcontrol/ControlError.hpp>
#include <vtcontrol/Target.hpp>
#include <vthost/DaemonControl.hpp>
#include <vthost/ObjectRegistry.hpp>
#include <vthost/SessionHost.hpp>
#include <vthost/control/BlockWaiters.hpp>
#include <vthost/control/EventHub.hpp>
#include <vtworkspace/ModelEvents.hpp>
#include <vtworkspace/Move.hpp>
#include <vtworkspace/Primitives.hpp>

namespace vthost::control
{

/// What a call does with the pane it names.
enum class PaneUse : uint8_t
{
    Address = 0, ///< Names it, to close, rename, list or move it.
    Content,     ///< Reads or drives what the pane shows: refused on a served pane.
};

/// The methods that read or drive what a pane shows, or what its chrome reports of it. A served pane's
/// content belongs to the extension that draws it, so these are refused on one (`Forbidden`); MCP's
/// `pane_type` is built on `pane.send`. Every handler derives its PaneUse from this table (paneUseOf()).
inline constexpr auto ServedPaneContentMethods = std::to_array<std::string_view>({
    "pane.send",
    "pane.capture",
    "block.list",
    "block.read",
    "block.wait",
    "pane.reportStatus",
    "pane.clearStatus",
});

/// @tparam Request A method's request type.
/// @return Content for a method of ServedPaneContentMethods, else Address.
template <typename Request>
[[nodiscard]] consteval PaneUse paneUseOf() noexcept
{
    return std::apply(
        [](auto const&... method) {
            auto use = PaneUse::Address;
            (((std::is_same_v<typename std::remove_cvref_t<decltype(method)>::Request, Request>
               && std::ranges::contains(ServedPaneContentMethods, method.name))
                  ? (void) (use = PaneUse::Content)
                  : (void) 0),
             ...);
            return use;
        },
        vtcontrol::Methods);
}

/// The most event subscriptions one connection may hold at once, by default.
inline constexpr std::size_t DefaultMaxSubscriptionsPerConnection = 64;

/// The most `block.wait`s and `pane.send` waits one connection may have pending at once, by default.
inline constexpr std::size_t DefaultMaxWaitsPerConnection = 256;

/// Starts a live upgrade of the daemon on behalf of a control call: what DaemonControl::requestUpgrade does,
/// run as a free-standing flow (serveUpgrade()).
/// @param target What to upgrade to.
/// @param onStarted Answers the caller just before the daemon announces the upgrade.
/// @param onFailed Told why the upgrade did not happen.
using UpgradeStarter =
    std::function<void(handover::UpgradeTarget target, UpgradeStarted onStarted, UpgradeFailed onFailed)>;

/// How a ControlService is set up. Fixed at construction.
struct ControlServiceConfig
{
    std::string version;              ///< The daemon's release version, as `daemon.info` reports it.
    std::filesystem::path socketPath; ///< The daemon's control socket.
    /// What uptimes are read from. Borrowed: it must outlive the service.
    core::platform::WallClockRef clock;
    /// The most bytes of pane text one reply carries; longer text keeps its tail.
    std::size_t maxReplyBytes = std::size_t { 1 } * 1024 * 1024;
    /// The most event subscriptions one connection may hold at once; one more is refused `LimitReached`.
    /// Bounds what a connection that subscribes in a loop costs the daemon, in memory and per event.
    std::size_t maxSubscriptionsPerConnection = DefaultMaxSubscriptionsPerConnection;
    /// The most waits one connection may have pending at once; one more is refused `LimitReached`. Bounds
    /// what a connection that pipelines waits without reading their replies costs the daemon.
    std::size_t maxWaitsPerConnection = DefaultMaxWaitsPerConnection;
    /// How `daemon.upgrade` starts an upgrade; empty for a service of no daemon, which refuses it
    /// `notSupported`.
    UpgradeStarter upgrade {};
    /// What the `extension.*` verbs reach: never anything that records an answer. Borrowed; null for a daemon
    /// without daemon-scoped extensions, which answers every `extension.*` verb unsupported.
    IDaemonExtensionControl* extensions = nullptr;
};

/// Implements the control API over a SessionHost: one method per catalog row.
///
/// An API pane is one hosted session, named by the UUID the host's ObjectRegistry keeps for it. A target that
/// names no live object is `NotFound`, never a fallback to another one.
///
/// It observes the host's sessions and model for the events it publishes and the waits it completes.
///
/// Threading: loop thread only, like the host. What a session's parser raises (a finished block, a title) is
/// raised on the parser thread, but the host posts it to the loop before any observer hears of it
/// (@see SessionHost's SessionSignal): neither the subscriptions nor the waiters are ever touched off the
/// loop, and a terminal is read only under its lock.
class ControlService final:
    public vtcontrol::ControlApi,
    public SessionStreamEvents,
    public vtworkspace::ModelEvents
{
  public:
    /// @param host The host whose workspaces, tabs and panes are served. Borrowed: it must outlive the
    /// service.
    /// @param config How the service is set up.
    ControlService(SessionHost& host, ControlServiceConfig config);

    ControlService(ControlService const&) = delete;
    ControlService(ControlService&&) = delete;
    ControlService& operator=(ControlService const&) = delete;
    ControlService& operator=(ControlService&&) = delete;
    ~ControlService() override;

    // clang-format off
    void handle(vtcontrol::CallContext& context, vtcontrol::DaemonInfoRequest const& request, vtcontrol::Completion<vtcontrol::DaemonInfoReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::DaemonUpgradeRequest const& request, vtcontrol::Completion<vtcontrol::DaemonUpgradeReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ListRequest const& request, vtcontrol::Completion<vtcontrol::ListReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::CreateTabRequest const& request, vtcontrol::Completion<vtcontrol::CreateTabReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::SplitRequest const& request, vtcontrol::Completion<vtcontrol::SplitReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::SendRequest const& request, vtcontrol::Completion<vtcontrol::SendReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::CaptureRequest const& request, vtcontrol::Completion<vtcontrol::CaptureReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ClosePaneRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::CloseTabRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::CreateWorkspaceRequest const& request, vtcontrol::Completion<vtcontrol::CreateWorkspaceReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::CloseWorkspaceRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::MoveWorkspaceRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::MoveTabRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::MovePaneRequest const& request, vtcontrol::Completion<vtcontrol::MovePaneReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::SwitchWorkspaceRequest const& request, vtcontrol::Completion<vtcontrol::SwitchWorkspaceReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ExtensionListRequest const& request, vtcontrol::Completion<vtcontrol::ExtensionListReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ExtensionGrantRequest const& request, vtcontrol::Completion<vtcontrol::ExtensionGrantReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ExtensionRevokeRequest const& request, vtcontrol::Completion<vtcontrol::ExtensionRevokeReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ExtensionStatusRequest const& request, vtcontrol::Completion<vtcontrol::ExtensionStatusReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ObjectRenameRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ReportStatusRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::ClearStatusRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::BlockListRequest const& request, vtcontrol::Completion<vtcontrol::BlockListReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::BlockReadRequest const& request, vtcontrol::Completion<vtcontrol::BlockReadReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::WaitRequest const& request, vtcontrol::Completion<vtcontrol::WaitReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::SubscribeRequest const& request, vtcontrol::Completion<vtcontrol::SubscribeReply> done) override;
    void handle(vtcontrol::CallContext& context, vtcontrol::UnsubscribeRequest const& request, vtcontrol::Completion<vtcontrol::EmptyReply> done) override;
    // clang-format on
    using vtcontrol::ControlApi::handle;

    void clientAttached(std::string_view client) override;
    void clientDetached(std::string_view client) override;
    void sinkClosed(vtcontrol::EventSink& sink) override;

    // SessionStreamEvents: what the sessions raise.
    /// @return False: the service shows no screen, so it keeps no indicator row repainted.
    [[nodiscard]] bool mirrorsScreens() const noexcept override { return false; }
    void sessionBell(vtworkspace::SessionId session) override;
    void sessionClosing(vtworkspace::SessionId session) override;
    void sessionClosed(vtworkspace::SessionId session) override;
    void sessionSignal(vtworkspace::SessionId session, SessionSignal const& signal) override;

    // vtworkspace::ModelEvents: what the layout does.
    void tabAdded(vtworkspace::WorkspaceId workspace, vtworkspace::TabId tab, int index) override;
    void tabClosed(vtworkspace::WorkspaceId workspace, vtworkspace::TabId tab, int index) override;
    void paneSplit(vtworkspace::TabId tab,
                   vtworkspace::PaneId splitNode,
                   vtworkspace::PaneId newLeaf) override;
    void tabMoved(vtworkspace::WorkspaceId /*workspace*/,
                  vtworkspace::TabId /*tab*/,
                  int /*from*/,
                  int /*to*/) override
    {
    }
    void activeTabChanged(vtworkspace::WorkspaceId /*workspace*/,
                          vtworkspace::TabId /*tab*/,
                          int /*index*/) override
    {
    }
    void paneClosed(vtworkspace::TabId /*tab*/,
                    vtworkspace::PaneId /*closed*/,
                    vtworkspace::PaneId /*survivor*/) override
    {
    }
    void activePaneChanged(vtworkspace::TabId /*tab*/, vtworkspace::PaneId /*leaf*/) override {}
    void paneRatioChanged(vtworkspace::TabId /*tab*/,
                          vtworkspace::PaneId /*splitNode*/,
                          double /*ratio*/) override
    {
    }
    void tabTitleChanged(vtworkspace::TabId /*tab*/) override {}
    void tabColorChanged(vtworkspace::TabId /*tab*/) override {}

  private:
    /// A pane a target resolved to: its session and its UUID.
    struct PaneTarget
    {
        vtworkspace::SessionId session;
        vtcontrol::Uuid uuid;
    };

    /// @param session A pane's session.
    /// @param uuid Its UUID.
    /// @param what How the call named it, for the error.
    /// @return The pane, or `NotFound` when its terminal is gone.
    [[nodiscard]] std::expected<PaneTarget, vtcontrol::ControlError> livePane(vtworkspace::SessionId session,
                                                                              vtcontrol::Uuid uuid,
                                                                              std::string_view what) const;

    /// @return Every live pane, as target candidates.
    [[nodiscard]] std::vector<vtcontrol::TargetCandidate> paneCandidates() const;

    /// @param positioned The workspace whose tabs are addressable by position.
    /// @return Every tab, as target candidates.
    [[nodiscard]] std::vector<vtcontrol::TargetCandidate> tabCandidates(
        vtworkspace::WorkspaceId positioned) const;

    /// @return Every workspace, as target candidates.
    [[nodiscard]] std::vector<vtcontrol::TargetCandidate> workspaceCandidates() const;

    /// The pane a call is about: @p spec, else the caller's pane, else the active pane of the active tab of
    /// the host's workspace.
    /// @param context The call.
    /// @param spec What the request named; empty for the default.
    /// @param use What the call does with the pane.
    /// @return The pane, `NotFound` naming what was asked for, or `Forbidden` for a served pane's content.
    [[nodiscard]] std::expected<PaneTarget, vtcontrol::ControlError> resolvePane(
        vtcontrol::CallContext const& context, std::string_view spec, PaneUse use) const;

    /// Why an `extension.grant` or `extension.revoke` may not go on: the daemon runs no daemon extensions
    /// (`Unsupported`), the caller is a pane a daemon extension opened (`Forbidden`), or no extension is
    /// called @p name (`NotFound`).
    ///
    /// The caller's pane is resolved as resolvePane() resolves it, from what the caller says it is
    /// (`$CONTOUR_PANE`): a self-reported identity. A process that unsets or rewrites it passes, so the check
    /// keeps an agent from reaching its own extension's consent by accident -- it is not a security boundary.
    /// What is one is that a grant completes only as a confirmation in a window (IDaemonExtensionControl).
    /// @param context The call.
    /// @param name What the request names.
    /// @return The error to answer with; nothing when the call may go on.
    [[nodiscard]] std::optional<vtcontrol::ControlError> refusedExtensionCall(
        vtcontrol::CallContext const& context, std::string_view name) const;

    /// @param pane A live pane.
    /// @param use What the call does with it.
    /// @return @p pane, or `Forbidden` naming the extension when @p use reads or drives a served pane.
    [[nodiscard]] std::expected<PaneTarget, vtcontrol::ControlError> reachable(PaneTarget const& pane,
                                                                               PaneUse use) const;

    /// The tab a call is about: @p spec, else the caller pane's tab.
    [[nodiscard]] std::expected<vtworkspace::TabId, vtcontrol::ControlError> resolveTab(
        vtcontrol::CallContext const& context, std::string_view spec) const;

    /// Where a `pane.move` takes its pane, as the model names it.
    /// @param context The call.
    /// @param request The request.
    /// @return The target, or `NotFound` naming the tab or workspace it asked for.
    [[nodiscard]] std::expected<vtworkspace::MoveTarget, vtcontrol::ControlError> paneDestination(
        vtcontrol::CallContext const& context, vtcontrol::MovePaneRequest const& request) const;

    /// The workspace a call is about: @p spec, else the caller pane's workspace, else the host's.
    [[nodiscard]] std::expected<vtworkspace::WorkspaceId, vtcontrol::ControlError> resolveWorkspace(
        vtcontrol::CallContext const& context, std::string_view spec) const;

    /// A block a target resolved to: its pane, and its serial; none for the pane's last finished one.
    struct BlockTarget
    {
        PaneTarget pane;
        std::optional<uint64_t> serial;
    };

    /// @param context The call.
    /// @param block A block id; empty for the last finished block of @p pane.
    /// @param pane The pane, when @p block is empty.
    /// @param use What the call does with the block's pane.
    /// @return The block's pane and serial, `NotFound` naming the block, or `Forbidden` (@see resolvePane).
    [[nodiscard]] std::expected<BlockTarget, vtcontrol::ControlError> resolveBlock(
        vtcontrol::CallContext const& context,
        std::string_view block,
        std::string_view pane,
        PaneUse use) const;

    /// @param context The call.
    /// @param object `<kind>:<spec>`, e.g. `pane:logs` or a full id.
    /// @return The object, `BadRequest` for an unknown kind, or `NotFound`.
    [[nodiscard]] std::expected<vtcontrol::ObjectRef, vtcontrol::ControlError> resolveObject(
        vtcontrol::CallContext const& context, std::string_view object) const;

    /// `tab.create`.
    [[nodiscard]] std::expected<vtcontrol::CreateTabReply, vtcontrol::ControlError> createTab(
        vtcontrol::CallContext const& context, vtcontrol::CreateTabRequest const& request);

    /// `pane.split`.
    [[nodiscard]] std::expected<vtcontrol::SplitReply, vtcontrol::ControlError> split(
        vtcontrol::CallContext const& context, vtcontrol::SplitRequest const& request);

    /// Ends @p session and closes its pane: the one place the API does, so that the request path that records
    /// why a session ended replaces one line.
    /// @param session The session.
    void closePane(vtworkspace::SessionId session);

    /// `workspace.list`.
    [[nodiscard]] std::expected<vtcontrol::ListReply, vtcontrol::ControlError> list(
        vtcontrol::CallContext const& context, vtcontrol::ListRequest const& request) const;

    /// `pane.capture` of a resolved pane.
    [[nodiscard]] vtcontrol::CaptureReply capture(PaneTarget const& pane, int32_t scrollback) const;

    /// `block.list` of a resolved pane.
    [[nodiscard]] vtcontrol::BlockListReply listBlocks(PaneTarget const& pane, uint32_t limit) const;

    /// `block.read` of a resolved block.
    [[nodiscard]] std::expected<vtcontrol::BlockReadReply, vtcontrol::ControlError> readBlock(
        BlockTarget const& block, vtcontrol::BlockPart part) const;

    /// @param grants What the asking connection holds, which says what its panes' records may carry.
    /// @return The API record of one workspace, as the model has it now.
    [[nodiscard]] vtcontrol::WorkspaceInfo workspaceInfoOf(vtworkspace::Workspace const& workspace,
                                                           uint32_t position,
                                                           vtcontrol::ControlGrants grants) const;

    /// @param session The pane's session.
    /// @param tab The tab it is a leaf of, which says whether it is the active one.
    /// @param grants What the asking connection holds: program status only for the permission its event
    /// needs.
    /// @return The API record of one pane, read under its terminal's lock.
    [[nodiscard]] vtcontrol::PaneInfo paneInfoOf(vtworkspace::SessionId session,
                                                 vtworkspace::Tab const& tab,
                                                 vtcontrol::ControlGrants grants) const;

    /// Publishes `object.renamed` for @p ref, a workspace, tab or pane.
    /// @param ref The object whose name changed.
    /// @param name Its name now; empty when it was cleared.
    void nameChanged(vtcontrol::ObjectRef const& ref, std::string_view name);

    /// @return The ids of @p session's pane, tab and workspace, as far as they still exist.
    [[nodiscard]] vtcontrol::EventOrigin originOf(vtworkspace::SessionId session) const;

    /// @return The ids of @p tab and its workspace.
    [[nodiscard]] vtcontrol::EventOrigin originOf(vtworkspace::WorkspaceId workspace,
                                                  vtworkspace::TabId tab) const;

    /// @param session The pane's session.
    /// @param block A block of it.
    /// @return The block's API record, read under the terminal's lock; nullopt when it is no longer kept.
    [[nodiscard]] std::optional<vtcontrol::BlockInfo> blockInfoFor(vtworkspace::SessionId session,
                                                                   vtbackend::CommandBlockId block) const;

    /// `block.wait`.
    void waitForBlock(vtcontrol::CallContext& context,
                      vtcontrol::WaitRequest const& request,
                      vtcontrol::Completion<vtcontrol::WaitReply> done);

    /// `pane.send` with `wait: commandFinished`: types the text, then waits for the block it runs in.
    void sendAndWait(vtcontrol::CallContext& context,
                     PaneTarget const& pane,
                     std::string_view text,
                     vtcontrol::Completion<vtcontrol::SendReply> done);

    /// The `workspace.switch` calls still waiting for their window, by ticket, and the connection that made
    /// each. Shared with the completions handed to the host, so a call whose connection closed (sinkClosed)
    /// or whose service is gone finds its ticket missing and is dropped unanswered.
    struct SwitchCalls
    {
        uint64_t lastTicket = 0;
        std::unordered_map<uint64_t, vtcontrol::EventSink const*> waiting;
    };

    SessionHost& _host;
    ControlServiceConfig _config;
    std::shared_ptr<SwitchCalls> _switchCalls = std::make_shared<SwitchCalls>();
    std::chrono::system_clock::time_point _startedAt; ///< When the service started: the daemon's uptime.
    EventHub _hub;                                    ///< Who takes which events.
    BlockWaiters _waiters;                            ///< Who waits for which block.
    /// A pane whose session is closing, and where it was before the model let go of it.
    struct ClosingPane
    {
        vtworkspace::SessionId session;
        vtcontrol::EventOrigin origin;
    };
    /// Set by sessionClosing(), taken by the sessionClosed() that follows it: `pane.closed` names its tab.
    std::optional<ClosingPane> _closing;
    /// Last, so that they end first: no event reaches a service being destroyed.
    ScopedStreamSubscription _streamSubscription;
    ScopedModelSubscription _modelSubscription;
    /// Publishes `object.renamed` for each name the registry changes.
    ObjectRegistry::Subscription _nameSubscription;
    /// Serves the host's extensions while the service lives. Last: it is what reaches the rest.
    ScopedExtensionControl _extensionControl;
};

} // namespace vthost::control
