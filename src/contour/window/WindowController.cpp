// SPDX-License-Identifier: Apache-2.0
#include <contour/ContourGuiApp.hpp>
#include <contour/command/ContextMenu.hpp>
#include <contour/command/MenuBarTable.hpp>
#include <contour/command/Shortcut.hpp>
#include <contour/command/SidebarMenus.hpp>
#include <contour/command/TabMenus.hpp>
#include <contour/command/TitleBarContextMenu.hpp>
#include <contour/config/Actions.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/GuiStateStore.hpp>
#include <contour/config/HostUrl.hpp>
#include <contour/display/Logging.hpp>
#include <contour/display/TerminalDisplay.hpp>
#include <contour/geometry/SidebarGeometry.hpp>
#include <contour/geometry/WindowGeometry.hpp>
#include <contour/input/KeyMapping.hpp>
#include <contour/input/MouseMapping.hpp>
#include <contour/platform/ColorConversion.hpp>
#include <contour/platform/GuiTheme.hpp>
#include <contour/platform/QtInvoke.hpp>
#include <contour/platform/WindowResizeGrid.hpp>
#include <contour/session/FontControl.hpp>
#include <contour/session/PaneProxy.hpp>
#include <contour/session/SidebarJump.hpp>
#include <contour/session/TerminalSession.hpp>
#include <contour/session/TerminalSessionManager.hpp>
#include <contour/window/AttentionJump.hpp>
#include <contour/window/CloseDialogTable.hpp>
#include <contour/window/ContextMenuModel.hpp>
#include <contour/window/DaemonDriftModel.hpp>
#include <contour/window/DropZonePolicy.hpp>
#include <contour/window/HeaderBarLayout.hpp>
#include <contour/window/HostChipState.hpp>
#include <contour/window/LocationChip.hpp>
#include <contour/window/LocationChipQt.hpp>
#include <contour/window/PaneState.hpp>
#include <contour/window/PromptHost.hpp>
#include <contour/window/QtChromeKeys.hpp>
#include <contour/window/QtString.hpp>
#include <contour/window/RemoteChrome.hpp>
#include <contour/window/SecureInputPolicy.hpp>
#include <contour/window/SidebarDropPolicy.hpp>
#include <contour/window/SidebarMenuState.hpp>
#include <contour/window/SidebarSections.hpp>
#include <contour/window/SidebarTabColor.hpp>
#include <contour/window/SwitcherController.hpp>
#include <contour/window/TabAttention.hpp>
#include <contour/window/TabColorScheme.hpp>
#include <contour/window/TabGlassShapes.hpp>
#include <contour/window/TabLabel.hpp>
#include <contour/window/TitleBandLayout.hpp>
#include <contour/window/TitleBandSurface.hpp>
#include <contour/window/ToastPlacement.hpp>
#include <contour/window/WindowActivation.hpp>
#include <contour/window/WindowController.hpp>

#include <vtbackend/core/WorkingDirectory.hpp>
#include <vtbackend/shell/CommandLineSanitizer.hpp>

#include <core/Overloaded.hpp>
#include <core/Utf8Path.hpp>

#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QUuid>
#include <QtGui/QCursor>
#include <QtGui/QDropEvent>
#include <QtGui/QGuiApplication>
#include <QtGui/QKeyEvent>
#include <QtGui/QScreen>
#include <QtQml/QQmlEngine>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <expected>
#include <limits>
#include <mutex>
#include <ranges>
#include <string_view>
#include <tuple>
#include <utility>

#include <vtworkspace/Pane.hpp>
#include <vtworkspace/PaneLayout.hpp>
#include <vtworkspace/SessionModel.hpp>
#include <vtworkspace/Tab.hpp>

namespace contour::window
{

QString const& processToken()
{
    // QUuid draws from the platform's random source; it is unique per process, not per PID namespace.
    static auto const token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return token;
}

/// What the sidebar asks of this window, answered with the window's own operations.
class WindowController::SidebarHost final: public ISidebarHost
{
  public:
    explicit SidebarHost(WindowController& window):
        _window { window },
        _jumps { window._manager.windowSwitching(),
                 [&window](JumpEvent event, SidebarTarget const& target, std::string const& reason) {
                     window._sidebar->noteJump(event, target, reason);
                 },
                 [&window] {
                     // The rows the jump marks, and the chip that says where it goes.
                     window._sidebar->noteChanged();
                     window.refreshChip();
                 },
                 [&window](std::optional<SidebarTarget> from, SidebarTarget const& to, HistoryCause cause) {
                     window._history.landed(std::move(from), to, cause);
                 },
                 [&window](SidebarTarget const& place) { window._history.restore(place); } }
    {
    }

    [[nodiscard]] IWorkspaceDirectorySource* directorySource() const override
    {
        return _window._directorySource;
    }

    [[nodiscard]] HostIdentity hostIdentity() const override
    {
        return _window._manager.hostIdentity(_window._displayed);
    }

    [[nodiscard]] std::optional<TabRef> displayedTab(WorkspaceDirectory const& directory) const override
    {
        // The tab that holds the active pane, by what the directory lists: a daemon's tab ids are its own,
        // so the local tab's id says nothing there, while a pane's key is the same in both.
        auto const* const active = _window.activeSession();
        if (active == nullptr)
            return std::nullopt;
        auto const listed = tabHoldingPane(directory, _window._manager.paneKeyOf(active->modelSessionId()));
        if (!listed)
            return std::nullopt;
        return TabRef { .workspace = listed->workspace->id, .tab = listed->tab->id };
    }

    [[nodiscard]] HostMoves hostMoves() const override { return _window._manager.hostMovesOf(_window); }

    // A row of the window's own daemon: the newer navigation ends a jump to another daemon still under way.
    // Each is a place the window goes to, which JumpBack can return from.
    void showPane(PaneKey pane) override
    {
        supersedeJump();
        _window.navigateToPane(pane, _window.landingTo(_window.ownPlaceOfPane(pane), HistoryCause::Jump));
    }

    void showWorkspace(uint64_t workspace) override
    {
        supersedeJump();
        std::ignore = _window.navigateToWorkspace(
            workspace,
            [&window = _window,
             landing = _window.landingTo(_window.ownPlaceOf(workspace, std::nullopt), HistoryCause::Jump)] {
                window.recordLanding(landing);
            });
    }

    /// Ends the jump in this window to another daemon under way, without a word (SidebarJumps::supersede()):
    /// a navigation within the window's own daemon replaced it.
    void supersedeJump() { _jumps.supersede(_window._displayed); }

    /// Lets the jump in this window under way go without a word (SidebarJumps::release()): a switch of the
    /// window that its sidebar did not ask for replaces it.
    void releaseJump() { _jumps.release(); }

    void markSeen(PaneKey pane) override { _window.noteDirectoryPaneSeenByKey(pane); }

    void renameWorkspace(uint64_t workspace, std::string const& name) override
    {
        _window.renameWorkspace(workspace, name);
    }

    void renameTab(TabRef tab, std::string const& name) override { _window.renameTab(tab, name); }

    void moveWorkspace(uint64_t workspace, std::size_t to) override
    {
        auto const* const source = _window._directorySource;
        if (source == nullptr)
            return;
        auto const listed = source->directory().workspaces;
        auto const at = std::ranges::find(listed, workspace, &DirectoryWorkspace::id);
        if (at == listed.end())
            return;
        auto const from = static_cast<std::size_t>(std::distance(listed.begin(), at));
        _window.moveWorkspace(workspace, static_cast<int>(window::placeAfterMove(from, to)));
    }

    void moveNode(SidebarNode const& node, NodeDestination const& destination) override
    {
        auto const* const move = std::get_if<MoveTab>(&destination);
        if (move == nullptr)
        {
            _window.moveSidebarNode(node, destination);
            return;
        }
        auto const* const source = _window._directorySource;
        if (source == nullptr)
            return;
        auto const listed = source->directory();
        auto const* const target = findWorkspace(listed, move->toWorkspace);
        // A drop on a workspace the listing lost meanwhile: said, as every move not made is.
        if (target == nullptr)
        {
            _window.notices().post(
                Notice { .kind = NoticeKind::DropRefused, .text = std::string { MoveStaleText } });
            return;
        }
        // Within its own workspace a tab leaves its place first, as a workspace does among the workspaces; a
        // pane that becomes a tab leaves no place among them.
        auto const* const tab = std::get_if<TabRef>(&node);
        auto const* const own =
            tab != nullptr && tab->workspace == move->toWorkspace ? findTab(*target, tab->tab) : nullptr;
        auto const from =
            own != nullptr
                ? std::optional { static_cast<std::size_t>(std::distance(target->tabs.data(), own)) }
                : std::nullopt;
        _window.moveSidebarNode(
            node,
            MoveTab { .toWorkspace = move->toWorkspace,
                      .toPosition = tabPlaceAfterMove(from, move->toPosition, target->tabs.size()) });
    }

    void openContextMenu(SidebarRow const& row, QPointF windowPosition) override
    {
        _window.openSidebarContextMenu(row, windowPosition);
    }

    [[nodiscard]] std::optional<TabIcon> tabIcon(DirectoryTab const& tab) const override
    {
        auto const* const session = _window.sessionForDirectoryTab(tab);
        return session != nullptr ? std::optional { _window.tabIconFor(*session) } : std::nullopt;
    }

    [[nodiscard]] std::vector<std::string> hoverLines(SidebarRowKey const& row) const override
    {
        auto const* const session = _window.sessionForSidebarRow(row);
        return session != nullptr ? session->tabHoverLines() : std::vector<std::string> {};
    }

    [[nodiscard]] std::optional<OwnDaemon> ownDaemon() const override
    {
        auto const& manager = _window._manager;
        auto const window = _window._displayed;
        auto daemon = manager.daemonRefOf(window);
        if (!daemon)
            return std::nullopt;
        return OwnDaemon { .daemon = std::move(*daemon),
                           .instance = manager.daemonInstanceOf(window).value_or(DaemonInstance {}),
                           .name = manager.daemonNameOf(window),
                           .locality = manager.daemonLocalityOf(window),
                           .state = chipLinkState(hostChipStateOf(manager.hostConnection(window))) };
    }

    [[nodiscard]] vtworkspace::WorkspaceId windowId() const override { return _window._displayed; }

    void jumpTo(SidebarTarget target, JumpMode mode) override
    {
        jumpThen(target, mode, HistoryCause::Jump, {});
    }

    /// Jumps to @p target as jumpTo() does, for @p cause, then runs @p then once it landed
    /// (SidebarJumps::jumpTo()).
    void jumpThen(SidebarTarget const& target, JumpMode mode, HistoryCause cause, SidebarJumps::JumpThen then)
    {
        auto const listed = controlIdOf(target);
        if (!listed)
            errorLog()("Not jumping from the sidebar: its row names a run of {} that has ended.",
                       target.daemon.value);
        _jumps.jumpTo(_window._displayed, target, mode, listed, currentPlace(), cause, std::move(then));
    }

    /// Makes a new workspace on @p daemon's daemon and jumps there (SidebarJumps::createAndJump()).
    void createAndJump(SidebarTarget const& daemon)
    {
        _jumps.createAndJump(_window._displayed, daemon, currentPlace());
    }

    [[nodiscard]] PendingJumps pendingJumps() const override { return _jumps.pending(); }

    void cancelJump(JumpMode mode) override { _jumps.cancel(_window._displayed, mode); }

    /// @return The name of the daemon the jump in this window under way connects to, as the sidebar lists
    ///         it; empty while none is under way. An Open in New Window is not this window's to show.
    [[nodiscard]] std::string pendingDaemonName() const
    {
        auto const pending = _jumps.pending().here;
        if (!pending)
            return {};
        return daemonDisplayName(pending->daemon, _window.sectionOf(pending->daemon));
    }

    void reconnect() override
    {
        if (auto const* const session = _window.activeSession())
            _window._manager.reconnectHost(*session);
    }

    void raisePrompt() override { _window._promptHost->raise(); }

    /// @return Where the window is now, by its daemon's names -- the empty daemon for a window with none;
    ///         none while it shows no workspace.
    [[nodiscard]] std::optional<SidebarTarget> currentPlace() const
    {
        auto const own = ownDaemon();
        auto const* const source = _window._directorySource;
        if (source == nullptr)
            return std::nullopt;
        auto const directory = source->directory();
        if (!directory.selected)
            return std::nullopt;
        auto const tab = displayedTab(directory);
        return SidebarTarget { .daemon = own ? own->daemon : DaemonRef {},
                               .instance = own ? own->instance : DaemonInstance {},
                               .workspace = *directory.selected,
                               .tab = tab ? std::optional { tab->tab } : std::nullopt,
                               .pane = std::nullopt };
    }

  private:
    /// @return The control id of the workspace @p target names, from the directory of its daemon's section
    ///         (jumpControlIdOf()); StaleRun for a row of a run that has ended.
    [[nodiscard]] std::expected<std::array<uint8_t, 16>, JumpRefusal> controlIdOf(
        SidebarTarget const& target) const
    {
        if (auto const own = ownDaemon(); own && own->daemon == target.daemon)
        {
            auto const* const source = _window._directorySource;
            return jumpControlIdOf(
                own->instance, source != nullptr ? source->directory() : WorkspaceDirectory {}, target);
        }
        auto const section = _window.sectionOf(target.daemon);
        return section ? jumpControlIdOf(section->instance, section->directory, target)
                       : jumpControlIdOf(target.instance, WorkspaceDirectory {}, target);
    }

    WindowController& _window;
    SidebarJumps _jumps; ///< The jump under way into another daemon's rows.
};

WindowController::WindowController(session::TerminalSessionManager& manager,
                                   WindowId windowId,
                                   vtworkspace::WorkspaceId workspace,
                                   config::MenuPresentation menuPresentation,
                                   std::optional<WindowPosition> initialPosition,
                                   core::platform::IClock const& clock,
                                   core::platform::IWallClock const& wallClock,
                                   NoticeAnnouncerFactory const& noticeAnnouncer,
                                   WindowRole role):
    _manager { manager },
    _windowId { windowId },
    _displayed { workspace },
    _owned { workspace },
    // Ssh's prompts for the attaches this window starts are shown here, as soon as the window exists.
    _promptHost { std::make_unique<PromptHost>(manager.app().askpassRouter(), windowId.value) },
    _role { role },
    _initialPosition { initialPosition },
    // The palette's sources. They hold references into the app's Config, which outlives every window
    // and survives a config reload in place (the loaded values are assigned into it, the object is not
    // replaced), so these references stay valid for this controller's whole life.
    _tabCommands { *this },
    _profileCommands { manager.app().config() },
    _layoutCommands { manager.app().config() },
    _hostCommands { manager.app().config() },
    _daemonCommands { *this },
    _boundCommands { manager.app().config().inputMappings.value() },
    _gatedBoundCommands { _boundCommands, *this },
    _gatedActionCommands { _actionCommands, *this },
    _commandPalette { std::make_unique<CommandPaletteModel>(
        manager.commandHistory(),
        std::vector<command::CommandSource const*> { &_tabCommands,
                                                     &_profileCommands,
                                                     &_layoutCommands,
                                                     &_hostCommands,
                                                     &_daemonCommands,
                                                     &_gatedBoundCommands,
                                                     &_gatedActionCommands },
        command::shortcutStyleFor(manager.app().config().keyboardPlatformKind),
        this) },
    _menuPresentation { menuPresentation },
    _nativeMenus { manager.app().nativeMenuPresenter() },
    _clock { clock },
    _wallClock { wallClock },
    _heldModifier { manager.app().headerRevealDelay() },
    _noticeAnnouncer { std::make_unique<platform::GatedAnnouncer>(
        noticeAnnouncer([this]() -> QObject* { return _osWindow; }),
        [&config = manager.app().config()]() { return config.accessibilityAnnouncements.value(); }) },
    _notices { _clock, *_noticeAnnouncer, [this](NoticeAction action, std::string const& subject) {
                  switch (action)
                  {
                      case NoticeAction::None: break;
                      case NoticeAction::OpenConfigFile: _manager.openConfigFile(); break;
                      // Hide's Undo: what Show from the Hidden row does.
                      case NoticeAction::UndoHide:
                          _manager.app().daemonSections().setListed(DaemonRef { subject },
                                                                    SidebarListingChoice::Listed);
                          break;
                  }
              } }
{
    restoreSidebar();
    connect(this, &WindowController::sidebarWidthChanged, this, &WindowController::refreshSidebarChrome);
    _headerRevealTimer.setSingleShot(true);
    // A coarse timer may fire early, which would only re-arm it; the reveal is due when it is due.
    _headerRevealTimer.setTimerType(Qt::PreciseTimer);
    connect(&_headerRevealTimer, &QTimer::timeout, this, &WindowController::refreshHeaderReveal);

    // The band's centre follows the tab-bar gate, its edge and the host's connection (titleBand()); under
    // Minimal an empty centre is the bare band, which is shorter and detaches the compact toolbar.
    connect(this, &WindowController::activeSessionChanged, this, &WindowController::followActiveStickyHeader);
    connect(this, &WindowController::tabBarShouldShowChanged, this, &WindowController::refreshTitleBand);
    connect(this, &WindowController::tabBarPositionChanged, this, &WindowController::refreshTitleBand);
    connect(this, &WindowController::hostChipStateChanged, this, &WindowController::refreshTitleBand);
    // Everything the location chip shows follows one of these (the band's own changes reach it through
    // refreshTitleBand).
    for (auto const signal: { &WindowController::hostLabelChanged,
                              &WindowController::hostChipStateChanged,
                              &WindowController::sidebarVisibilityChanged,
                              &WindowController::sidebarWidthChanged,
                              &WindowController::switcherChanged,
                              &WindowController::tabBarShouldShowChanged,
                              &WindowController::tabBarPositionChanged,
                              &WindowController::tabPlacementChanged,
                              &WindowController::titleBarVisibleChanged })
        connect(this, signal, this, &WindowController::refreshChip);
    connect(this, &WindowController::countChanged, this, &WindowController::clampChromeFocus);
    // The drag is the manager's, as QDrag::exec is process-wide; this window only says whose pane it carries.
    connect(&_manager,
            &session::TerminalSessionManager::nodeDragChanged,
            this,
            &WindowController::carriedPaneChanged);

    // The OS-frame adapter, given a way to ask what the EFFECTIVE color scheme is. `theme: system`
    // resolves to nothing configured, so it falls back to what Qt reports the platform is doing --
    // which is the answer Win32 needs for the border DWM draws around the rounded corners, and the
    // reason this is injected rather than read from a global at the point of use.
    _nativeFrame =
        platform::makeNativeWindowFrame([this]() -> Qt::ColorScheme { return effectiveColorScheme(); });

    initSidebar();
}

void WindowController::initSidebar()
{
    _sidebarHost = std::make_unique<SidebarHost>(*this);
    _sidebar = std::make_unique<SidebarModel>(
        *_sidebarHost, _manager.app().daemonSections(), _attention, _wallClock, *_noticeAnnouncer);
    connect(this, &WindowController::workspaceDirectoryChanged, _sidebar.get(), &SidebarModel::noteChanged);
    connect(this, &WindowController::workspaceDirectoryChanged, this, &WindowController::followMovedPane);
    connect(this, &WindowController::workspaceDirectoryChanged, this, &WindowController::refreshDaemonMarks);
    connect(_sidebar.get(),
            &SidebarModel::summaryChanged,
            this,
            &WindowController::otherWorkspacesUrgencyChanged);
    // Built with the sidebar it reads the workspace from, once everything else it reads exists.
    _chip = std::make_unique<LocationChipModel>(chipInputs());
    connect(_sidebar.get(), &SidebarModel::summaryChanged, this, &WindowController::refreshChip);
    refreshSidebarPresence();
}

void WindowController::noteSidebarChanged()
{
    if (_sidebar)
        _sidebar->noteChanged();
}

void WindowController::refreshSidebarPresence()
{
    if (!_sidebar)
        return;
    _sidebar->setPresence(sidebarPresenceOf(_sidebarVisibility,
                                            isExposed() ? WindowExposure::Exposed : WindowExposure::Hidden,
                                            _switcher ? SwitcherOverWindow::Yes : SwitcherOverWindow::No));
    _sidebar->setActivity(_osWindow != nullptr && _osWindow->isActive() ? WindowActivity::Active
                                                                        : WindowActivity::Inactive);
}

NoticeAnnouncerFactory qtNoticeAnnouncer()
{
    return [](std::function<QObject*()> anchor) -> std::unique_ptr<platform::Announcer> {
        return std::make_unique<platform::QtAnnouncer>(std::move(anchor));
    };
}

QObject* WindowController::promptHost() const noexcept
{
    return _promptHost.get();
}

WindowController::~WindowController()
{
    abandonNodeDrag();
    detachCaption();
}

void WindowController::openCommandPalette()
{
    refreshSwitching();
    // Re-reads the bindings on every open, not once at construction: a ReloadConfig can have rebound a
    // key since, and a shortcut column that advertises the OLD chord is worse than none at all. Also
    // re-queries the sources (so the tab rows track the tabs that exist now) and returns to the top level
    // with an empty filter.
    _commandPalette->refresh(command::shortcutIndex(
        _manager.app().config(), command::shortcutStyleFor(_manager.app().config().keyboardPlatformKind)));

    emit commandPaletteRequested();
}

void WindowController::openContextMenu()
{
    auto* session = activeSession();
    if (session == nullptr)
        return;

    // The manager has already made the right-clicked pane active, so this IS the pane the user clicked.
    auto state = session->contextMenuState();

    // The one fact the session cannot know: whether its tab holds more than one pane. That belongs to the
    // window, so it is filled in here rather than reached for from the session.
    auto const* tab = activeModelTab();
    state.hasSplits = tab != nullptr && tab->hasMultiplePanes();
    // Nor whether the sidebar's toggle is on screen: with none, this menu is the pointer's way back.
    state.sidebarRecovery = window::sidebarRecoveryOf(_sidebarVisibility, _sidebarToggleHost);

    // The pane the rows were built for. Held, so that picking one acts on it and not on whichever pane is
    // active by the time the click lands.
    _contextMenuSession = session;

    presentSurface(MenuSurface::Pane, resolveMenu(command::buildContextMenu(state)));
}

void WindowController::openBlockMenu(session::TerminalSession& session,
                                     vtbackend::CommandBlockId block,
                                     std::optional<QPointF> anchor)
{
    auto const state = session.blockMenuState(block);
    if (!state)
        return;

    // The pane the rows were built for, held for the reason openContextMenu() holds it. A row names its
    // block by id: one evicted since resolves to nothing, and does nothing.
    _contextMenuSession = &session;
    presentSurface(MenuSurface::Pane, resolveMenu(command::buildBlockMenu(*state)), anchor);
}

void WindowController::triggerContextMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::Pane, actionId);
}

namespace
{
    /// @return The @p T that @p held carries, as a request handed it to QML; none for anything else, such as
    ///         a value QML made up or never had.
    template <typename T>
    [[nodiscard]] std::optional<T> heldAs(QVariant const& held)
    {
        if (held.metaType() != QMetaType::fromType<T>())
            return std::nullopt;
        return held.value<T>();
    }

    /// A tab's colour as its menu sees it: what "Tab Color" ticks, and whether "Reset" has anything to drop.
    struct TabColoring
    {
        std::optional<vtbackend::RGBColor> color;                             ///< Its effective colour.
        command::UserColorPresence user = command::UserColorPresence::Absent; ///< Whether the user chose it.
    };

    /// @param tab A tab of this process's model.
    /// @return Its colour, and whether the user gave it.
    [[nodiscard]] TabColoring coloringOf(vtworkspace::Tab const& tab)
    {
        return TabColoring { .color = tab.color(),
                             .user = tab.color(vtworkspace::TabColorSource::User).has_value()
                                         ? command::UserColorPresence::Present
                                         : command::UserColorPresence::Absent };
    }

    /// @param color The colour a daemon's directory lists for a tab.
    /// @return It as the tab's menu sees it: the user's. A daemon colours a tab only as a user asked
    ///         (TabColorSource::User, vthost's TabEdits); its sessions' DECAC requests take the Null events'
    ///         default and colour nothing, so every colour it lists is one "Reset" drops.
    [[nodiscard]] TabColoring coloringListed(std::optional<vtbackend::RGBColor> color)
    {
        return TabColoring { .color = color,
                             .user = color ? command::UserColorPresence::Present
                                           : command::UserColorPresence::Absent };
    }

    /// The tab menu's view of a tab, the tab strip's and a sidebar tab row's alike.
    /// @param index    The tab's position in its workspace.
    /// @param count    The tabs of its workspace.
    /// @param palette  The colours "Tab Color" offers.
    /// @param coloring The tab's colour, which "Tab Color" ticks and "Reset" drops.
    /// @return The state the menu is built from.
    [[nodiscard]] command::TabContextMenuState tabMenuStateOf(int index,
                                                              int count,
                                                              std::span<vtbackend::RGBColor const> palette,
                                                              TabColoring const& coloring)
    {
        return command::TabContextMenuState {
            .tabIndex = index,
            .tabCount = count,
            .palette = { palette.begin(), palette.end() },
            .color = coloring.color,
            .userColor = coloring.user,
        };
    }
} // namespace

void WindowController::openTabContextMenu(int index, QPointF /*windowPosition*/)
{
    auto const* tab = tabAtRow(index);
    if (tab == nullptr)
        return;

    auto const state = tabMenuStateOf(index, count(), _manager.model().colorPalette(), coloringOf(*tab));

    // Pinned by id: the strip can reorder or close tabs while the menu stands open.
    _tabContextMenuTab = tab->id();

    presentSurface(MenuSurface::Tab, resolveMenu(command::buildTabContextMenu(state)));
}

void WindowController::triggerTabContextMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::Tab, actionId);
}

void WindowController::openNewTabMenu(QPointF /*windowPosition*/)
{
    auto state = command::NewTabMenuState {
        .profileNames =
            std::ranges::to<std::vector>(_manager.app().config().profiles.value() | std::views::keys),
    };
    std::ranges::sort(state.profileNames);

    presentSurface(MenuSurface::NewTab, resolveMenu(command::buildNewTabMenu(state)));
}

void WindowController::triggerNewTabMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::NewTab, actionId);
}

void WindowController::activateHeaderBarItem(int item, QPointF windowPosition)
{
    if (item < 0 || std::cmp_greater_equal(item, HeaderBarItemCount))
        return;

    switch (static_cast<HeaderBarItem>(item))
    {
        case HeaderBarItem::NewTab: createNewTab(); break;
        case HeaderBarItem::Search:
            // Run on the session directly rather than through runCommand(): a button is not a command
            // reached for by name, so it stays out of the palette's history, as menu rows do.
            if (auto* session = activeSession())
                session->executeAction(actions::Action { actions::SearchReverse {} });
            break;
        case HeaderBarItem::MainMenu: openMainMenu(windowPosition); break;
    }
}

void WindowController::openMainMenu(QPointF /*windowPosition*/)
{
    refreshSwitching();
    presentSurface(MenuSurface::MainMenu, resolveMenu(command::buildMenuBar(menuBarState())));
}

void WindowController::triggerMainMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::MainMenu, actionId);
}

command::MenuTree WindowController::resolveMenu(std::span<command::ContextMenuEntry const> entries) const
{
    // Re-read on every open: a ReloadConfig can have rebound a key since the last one.
    return resolveMenuTree(entries, _manager.app().config());
}

void WindowController::presentSurface(MenuSurface surface,
                                      command::MenuTree tree,
                                      std::optional<QPointF> anchor)
{
    // Only the pane menu remembers its anchor here; the sidebar's keeps its own (_sidebarMenuAnchor), and the
    // others open at the pointer.
    if (surface == MenuSurface::Pane)
        _contextMenuAnchor = anchor;

    if (_menuPresentation == config::MenuPresentation::InScene)
    {
        showInScene(surface, std::move(tree));
        return;
    }

    // Posted, not run here: this is called from inside a press handler, and AppKit's tracking loop would
    // swallow the release and run Qt events that may destroy the item under that handler's frame. Posted
    // to `this`, the call is dropped if this window goes first; the OS window is held weakly for the same
    // reason.
    platform::postToObject(this,
                           [this,
                            surface,
                            tree = std::move(tree),
                            anchor,
                            target = currentMenuTarget(),
                            window = QPointer<QWindow> { _osWindow }] {
                               // The presenter blocks until the menu closes, and Qt keeps delivering events
                               // meanwhile -- the same surface may even be reopened. So the pick resolves
                               // against the menu that was SHOWN and the target it was opened for, both held
                               // by value here, and this window is held weakly.
                               auto const self = QPointer<WindowController> { this };
                               if (!self)
                                   return;
                               auto onAction = [self, surface, target](actions::Action const& action) {
                                   if (self)
                                       platform::postToObject(self.data(), [self, surface, target, action] {
                                           self->runSurfaceAction(surface, target, action);
                                       });
                               };
                               auto const route =
                                   presentMenu(self->_menuPresentation,
                                               self->_nativeMenus,
                                               tree,
                                               { .window = window.data(), .position = anchor },
                                               pickFromShown(tree.actions, std::move(onAction)));
                               // presentMenu() ran a nested event loop: this window may be gone by now.
                               if (route == MenuRoute::InScene && self)
                                   self->showInScene(surface, tree);
                           });
}

WindowController::MenuTarget WindowController::currentMenuTarget() const
{
    return MenuTarget { .session = _contextMenuSession,
                        .tab = _tabContextMenuTab,
                        .sidebarRow = _sidebarMenuRow };
}

void WindowController::showInScene(MenuSurface surface, command::MenuTree tree)
{
    // Published for the scene alone: a native pick resolves against the tree it showed, never the model.
    _menus[static_cast<std::size_t>(surface)].publish(std::move(tree));

    // Model first, then the request to show, so the QML has rebuilt the rows by the time it pops them.
    switch (surface)
    {
        case MenuSurface::Pane: emit contextMenuModelChanged(); break;
        case MenuSurface::TitleBar: emit titleBarContextMenuModelChanged(); break;
        case MenuSurface::Tab: emit tabContextMenuModelChanged(); break;
        case MenuSurface::NewTab: emit newTabMenuModelChanged(); break;
        case MenuSurface::MainMenu: emit mainMenuModelChanged(); break;
        case MenuSurface::Sidebar: emit sidebarContextMenuModelChanged(); break;
    }

    switch (surface)
    {
        case MenuSurface::Pane: emit contextMenuRequested(); break;
        case MenuSurface::TitleBar: emit titleBarContextMenuRequested(); break;
        case MenuSurface::Tab:
            if (_tabContextMenuTab)
                if (auto const row = rowOfTab(*_tabContextMenuTab); row >= 0)
                    emit tabContextMenuRequested(row);
            break;
        case MenuSurface::NewTab: emit newTabMenuRequested(); break;
        case MenuSurface::MainMenu: emit mainMenuRequested(); break;
        case MenuSurface::Sidebar:
            if (_sidebarMenuRow)
                if (auto const row = _sidebar->rowIndexOf(*_sidebarMenuRow); row >= 0)
                    emit sidebarContextMenuRequested(row, _sidebarMenuAnchor);
            break;
    }
}

void WindowController::triggerSurfaceAction(MenuSurface surface, int actionId)
{
    // Copied out of the model before running, for the same reason runCommand() does: an action can
    // rebuild this window (ClosePane, ChangeProfile) and free the vector it was standing in.
    if (auto const action = menu(surface).actionAt(actionId))
        runSurfaceAction(surface, currentMenuTarget(), *action);
}

void WindowController::runSurfaceAction(MenuSurface surface,
                                        MenuTarget const& target,
                                        actions::Action const& action)
{
    // Deliberately NOT recorded in the command history: that list is "commands the user reached for by
    // name", and it exists to float them to the top of the palette. A right-click on "Copy" is not that.
    switch (surface)
    {
        case MenuSurface::Pane:
            // The session the menu was OPENED over, not whichever one is active now. Null when that pane
            // has since died, in which case the row has nothing left to act on.
            if (auto* session = target.session.data())
                session->executeAction(action);
            break;
        case MenuSurface::Tab:
            // The TabId overload does nothing when the pinned tab has gone.
            if (target.tab)
                runTabAction(*target.tab, action);
            break;
        case MenuSurface::Sidebar:
            if (target.sidebarRow)
                runSidebarAction(*target.sidebarRow, action);
            break;
        case MenuSurface::TitleBar:
        case MenuSurface::NewTab:
        case MenuSurface::MainMenu:
            // Window-scoped rows (a new tab, this window's tab bar, the menu bar's menus): no particular
            // pane was opened over.
            if (auto* session = activeSession())
                session->executeAction(action);
            break;
    }
}

QString WindowController::hostLabel() const
{
    auto const label = _manager.chromeLabelOf(_displayed);
    return QString::fromUtf8(label.data(), static_cast<qsizetype>(label.size()));
}

QObject* WindowController::daemonDrift() const
{
    return _manager.daemonDriftOf(_displayed);
}

QString WindowController::shortcutText(QString const& commandName) const
{
    auto const chords = command::chordIndex(_manager.app().config());
    auto const chord = chords.find(commandName.toStdString());
    if (chord == chords.end())
        return {};
    return QString::fromStdString(command::shortcutText(chord->second, command::platformShortcutStyle()));
}

int WindowController::hostChipState() const noexcept
{
    return static_cast<int>(std::to_underlying(hostChipStateOf(_manager.hostConnection(_displayed))));
}

LocationChipModel* WindowController::chip() const noexcept
{
    return _chip.get();
}

LocationChipInputs WindowController::chipInputs() const
{
    auto const band = titleBand();
    auto const& summary = _sidebar->summary();
    return LocationChipInputs {
        .daemon = _manager.daemonNameOf(_displayed),
        .hosting = _manager.hostingOf(_displayed),
        .locality = _manager.daemonLocalityOf(_displayed),
        .state = hostChipStateOf(_manager.hostConnection(_displayed)),
        .workspace = summary.currentWorkspace,
        .otherWorkspaces = summary.otherWorkspaces,
        .disclosure = isWorkspaceDropdownOpen() ? Disclosure::Expanded : Disclosure::Collapsed,
        .band = band.band,
        .centre = band.centre,
        .sidebar = sidebarWidth() > 0 ? SidebarShown::Yes : SidebarShown::No,
        .pendingDaemon = _sidebarHost != nullptr ? _sidebarHost->pendingDaemonName() : std::string {},
    };
}

void WindowController::refreshChip()
{
    if (_chip != nullptr)
        _chip->setInputs(chipInputs());
}

QString WindowController::applicationVersion() const
{
    return _manager.app().applicationVersion();
}

QString WindowController::windowTitle(QString const& sessionTitle) const
{
    return QString::fromStdString(
        remoteWindowTitle(_manager.chromeLabelOf(_displayed), sessionTitle.toStdString()));
}

void WindowController::openTitleBarContextMenu()
{
    auto state = command::TitleBarContextMenuState {
        .tabCount = count(),
        // The WINDOW's live modes, not the configuration's: these rows set a runtime override, so a
        // window changed since startup must show what it is actually doing.
        .tabBarVisibility = _tabBarVisibility,
        .tabBarPosition = _tabBarPosition,
        .sidebar = _sidebarVisibility,
        .activeProfile = {},
        .profileNames = {},
        // `hosts` is ordered by name already.
        .hostNames = std::ranges::to<std::vector>(_manager.app().config().hosts.value() | std::views::keys),
    };

    if (auto* session = activeSession())
        state.activeProfile = session->profileName();

    for (auto const& [name, _]: _manager.app().config().profiles.value())
        state.profileNames.push_back(name);
    std::ranges::sort(state.profileNames);

    presentSurface(MenuSurface::TitleBar, resolveMenu(command::buildTitleBarContextMenu(state)));
}

command::MenuBarState WindowController::menuBarState() const
{
    auto state = command::menuBarStateOf(_manager.app().config());
    state.window = command::WindowPresence::Present;
    state.tabCount = count();
    state.activeTab = activeTabIndex();
    auto const* tab = activeModelTab();
    state.paneCount = tab != nullptr ? tab->paneCount() : 0;
    state.tabTitles = tabTitles();
    // The WINDOW's live modes, as the title-bar menu shows them.
    state.tabBarVisibility = _tabBarVisibility;
    state.tabBarPosition = _tabBarPosition;
    state.sidebar = _sidebarVisibility;
    state.sidebarScope = _sidebar->scope();

    if (auto* session = activeSession())
    {
        auto const pane = session->contextMenuState();
        state.selection =
            pane.hasSelection ? command::SelectionPresence::Present : command::SelectionPresence::Absent;
        state.speech =
            pane.canSpeak ? command::SpeechAvailability::Available : command::SpeechAvailability::Unavailable;
        state.inputProtection =
            pane.inputProtected ? command::InputProtection::On : command::InputProtection::Off;
        state.mouseForwarding = pane.mouseForwarding;
        state.activeProfile = session->profileName();
    }

    state.switching = switchingAvailability();
    state.nextAttention =
        nextAttentionTarget() ? command::JumpAvailability::Available : command::JumpAvailability::Unavailable;
    state.jumpBack =
        canJumpBack() ? command::JumpAvailability::Available : command::JumpAvailability::Unavailable;
    auto daemons = command::DaemonCommandSource { *this }.commands();
    std::erase_if(daemons, [](command::Command const& each) {
        return !std::holds_alternative<actions::SwitchToDaemon>(each.action);
    });
    state.switchToDaemon = std::move(daemons);
    return state;
}

void WindowController::refreshSwitching() const
{
    if (_manager.daemonTargetOf(_displayed))
        _manager.switchDirectory().refresh();
}

void WindowController::showSwitcher() const
{
    if (auto* session = activeSession())
        session->executeAction(actions::ShowSwitcher {});
}

void WindowController::showWorkspaceDropdown(QRectF const& chip) const
{
    auto const* session = activeSession();
    if (session == nullptr)
        return;
    // In the scene's coordinates: the dropdown hangs from the chip inside this window.
    _manager.showWorkspaceDropdown(*session, chip);
}

void WindowController::presentSwitcher(SwitcherController* switcher, std::optional<QRectF> anchor)
{
    _switcher = switcher;
    _switcherAnchor = anchor;
    emit switcherChanged();
    refreshSidebarPresence(); // the chip's dropdown shows the sidebar's running times
    emit switcherRequested(anchor ? QVariant { *anchor } : QVariant {});
}

void WindowController::withdrawSwitcher()
{
    if (!_switcher)
        return;
    letGoOfSwitcher();
    emit switcherWithdrawn();
}

void WindowController::closeSwitcher()
{
    auto* const dismissed = _switcher.data();
    if (dismissed == nullptr)
        return;
    letGoOfSwitcher();
    dismissed->cancel();
}

void WindowController::letGoOfSwitcher()
{
    _switcher = nullptr;
    _switcherAnchor.reset();
    emit switcherChanged();
    refreshSidebarPresence();
}

SwitcherController* WindowController::presentedSwitcher() const noexcept
{
    return _switcher.data();
}

QObject* WindowController::switcherForQml() const noexcept
{
    return _switcher.data();
}

bool WindowController::isWorkspaceDropdownOpen() const noexcept
{
    return _switcher && _switcherAnchor.has_value();
}

command::WorkspaceMenuState WindowController::workspaceMenuStateOf(uint64_t workspace) const
{
    auto state = window::workspaceMenuStateOf(directoryNow(),
                                              workspace,
                                              menuMovesOf(_manager.hostMovesOf(*this)),
                                              _manager.workspaceColorSupportOf(*this)
                                                      == session::WorkspaceColorSupport::Supported
                                                  ? command::MenuColoring::Available
                                                  : command::MenuColoring::Unavailable,
                                              _manager.model().colorPalette());
    // A workspace of the window's own daemon, which the window's switch names.
    state.open = openOfferOf(_manager.daemonRefOf(_displayed).value_or(DaemonRef {}));
    return state;
}

void WindowController::runWorkspaceMenuAction(uint64_t workspace, actions::Action const& action)
{
    // Of the window's own daemon and its run, as its own sidebar section names it.
    runSidebarAction(
        SidebarRowKey { .kind = SidebarRowKind::Workspace,
                        .daemon = _manager.daemonRefOf(_displayed).value_or(DaemonRef {}),
                        .instance = _manager.daemonInstanceOf(_displayed).value_or(DaemonInstance {}),
                        .workspace = workspace,
                        .tab = 0,
                        .pane = {} },
        action);
}

void WindowController::runMenuBarAction(actions::Action const& action) const
{
    if (auto* session = activeSession())
        session->executeAction(action);
}

void WindowController::triggerTitleBarContextMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::TitleBar, actionId);
}

void WindowController::runCommand(QString const& id)
{
    auto* session = activeSession();
    if (session == nullptr)
        return;

    // Resolve against what the model currently offers. A command can vanish between the refresh that
    // drew the list and the click that picks it (a tab closes from under the palette), so a stale id
    // must be a no-op rather than a lookup into a dangling row.
    auto const* target = _commandPalette->commandById(id.toStdString());
    if (target == nullptr)
        return;

    // Copy the action out before running it. Several actions (CloseTab, ClosePane, ChangeProfile) reach
    // back through the manager and can rebuild this window — which refreshes the palette and frees the
    // very row `target` points into. Executing through the copy keeps this safe whatever the action does.
    auto const action = target->action;

    // Record BEFORE running, for the same reason: the action may close this pane, this tab, or the whole
    // application (Quit), and a command that quits must still be remembered as the last one used.
    _manager.recordCommand(target->id);
    session->executeAction(action);
}

command::DaemonSwitching WindowController::switchingAvailability() const
{
    return _manager.daemonTargetOf(_displayed) ? command::DaemonSwitching::Available
                                               : command::DaemonSwitching::Unavailable;
}

command::DaemonRowsState WindowController::daemonRows() const
{
    auto state = command::DaemonRowsState {};
    auto const target = _manager.daemonTargetOf(_displayed);
    if (!target)
        return state;
    state.switching = command::DaemonSwitching::Available;

    using Kind = vthost::proto::SwitchDaemonKind;
    if (target->kind == Kind::Name)
        state.current = actions::DaemonRef { actions::DaemonRefKind::Name, target->daemon };
    else if (target->kind == Kind::Host)
        state.current = actions::DaemonRef { actions::DaemonRefKind::Host, target->daemon };

    // From the caches: opening a surface that lists these starts the refresh (refreshSwitching()), and a
    // focus change must not cost daemon I/O.
    auto& directory = _manager.switchDirectory();
    for (auto const& daemon: directory.localDaemons())
        state.localDaemons.push_back({ .label = daemon.label, .workspaces = daemon.workspaces });
    for (auto const& [name, entry]: _manager.app().config().hosts.value())
        state.hosts.push_back({ .name = name, .hint = config::toString(entry.url) });
    for (auto const& workspace: directory.workspacesOf(_displayed))
        state.workspaces.push_back({ .position = workspace.position,
                                     .name = workspace.name,
                                     .role = workspace.role == session::WorkspaceRole::Current
                                                 ? command::WorkspaceRowRole::Current
                                                 : command::WorkspaceRowRole::Other });
    return state;
}

std::vector<std::string> WindowController::tabTitles() const
{
    auto titles = std::vector<std::string> {};
    auto const tabCount = count();
    titles.reserve(static_cast<std::size_t>(tabCount));

    // Read the titles back through the model's own TitleRole rather than re-deriving them: the strip's
    // label precedence (runtime rename > pane title > ...) lives in resolvedTabLabel(), and a second
    // implementation here would eventually disagree with what the user sees on the tab.
    for (auto const row: std::views::iota(0, tabCount))
        titles.push_back(titleAtRow(row));

    return titles;
}

std::string WindowController::tabTitleOf(vtworkspace::TabId tab) const
{
    auto const row = rowOfTab(tab);
    return row >= 0 ? titleAtRow(row) : std::string {};
}

std::string WindowController::titleAtRow(int row) const
{
    return data(index(row, 0), static_cast<int>(Roles::TitleRole)).toString().toStdString();
}

void WindowController::adoptWorkspace(vtworkspace::WorkspaceId workspace)
{
    if (std::ranges::find(_owned, workspace) == _owned.end())
        _owned.push_back(workspace);
}

void WindowController::dropWorkspaceIfEmpty(vtworkspace::WorkspaceId workspace)
{
    auto const at = std::ranges::find(_owned, workspace);
    if (_closing || at == _owned.end() || _owned.size() < 2)
        return;
    if (auto const* const emptied = _manager.model().workspace(workspace);
        emptied != nullptr && !emptied->empty())
        return;
    if (_displayed == workspace)
    {
        auto const index = static_cast<std::size_t>(std::distance(_owned.begin(), at));
        // The next one, or the one before when it was the last.
        displayWorkspace(_owned[index + 1 < _owned.size() ? index + 1 : index - 1]);
    }
    std::erase(_owned, workspace);
    _manager.model().removeWorkspace(workspace);
    // What the manager keeps per workspace goes with it: a binding of the workspace a daemon window switched
    // away from, a close it waited for.
    _manager.forgetWorkspace(workspace);
}

void WindowController::displayWorkspace(vtworkspace::WorkspaceId workspace)
{
    if (workspace == _displayed || std::ranges::find(_owned, workspace) == _owned.end())
        return;
    abandonNodeDrag();
    beginResetModel();
    auto const previous = std::exchange(_displayed, workspace);
    _badges.clear();
    // What the strip kept of the other workspace's tabs means nothing for these.
    _focusedTab.reset();
    _focusedTabRemoval = FocusedTabRemoval::None;
    _tabSpans.clear();
    endResetModel();
    _manager.windowDisplayChanged(*this, previous);
    rebuildActiveTabPaneProxies();
    emit countChanged();
    emit tabBarShouldShowChanged();
    emit activeTabIndexChanged();
    refreshActiveTabHighlight();
    refreshAllTabTitles();
    // The workspace a jump waited for is shown now, with its panes: one it lacks is gone, and what is shown
    // instead is not what the jump asked for.
    completePendingJump();
    cancelPendingJump();
}

vtworkspace::Workspace* WindowController::window() const noexcept
{
    // Resolve the backing vtworkspace::Workspace strictly by this controller's own WorkspaceId, so each
    // controller adapts exactly its window (correct for N windows). For the first controller this is the same
    // object the manager's ctor minted as _modelWindow.
    return _manager.model().workspace(_displayed);
}

vtworkspace::Tab* WindowController::activeModelTab() const noexcept
{
    auto* win = window();
    return win != nullptr ? win->activeTab() : nullptr;
}

vtworkspace::Tab* WindowController::tabAtRow(int index) const noexcept
{
    auto* win = window();
    return win != nullptr ? win->tabAt(index) : nullptr;
}

std::optional<vtworkspace::TabId> WindowController::tabIdAtRow(int row) const noexcept
{
    if (auto const* tab = tabAtRow(row); tab != nullptr)
        return tab->id();
    return std::nullopt;
}

int WindowController::focusedTabIndex() const noexcept
{
    return _focusedTab ? rowOfTab(*_focusedTab) : -1;
}

int WindowController::rowOfTab(vtworkspace::TabId tab) const noexcept
{
    auto* win = window();
    return win != nullptr ? win->indexOf(tab) : -1;
}

// {{{ QAbstractListModel
QHash<int, QByteArray> WindowController::roleNames() const
{
    return {
        { static_cast<int>(Roles::DisplayRole), "display" },
        { static_cast<int>(Roles::TitleRole), "title" },
        { static_cast<int>(Roles::ColorRole), "accentColor" },
        { static_cast<int>(Roles::IsActiveRole), "isActive" },
        { static_cast<int>(Roles::PaneCountRole), "paneCount" },
        { static_cast<int>(Roles::SessionIdRole), "sessionId" },
        { static_cast<int>(Roles::NameRole), "name" },
        { static_cast<int>(Roles::ZoomedRole), "zoomed" },
        { static_cast<int>(Roles::ProgressStateRole), "progressState" },
        { static_cast<int>(Roles::ProgressPercentageRole), "progressPercentage" },
        { static_cast<int>(Roles::BadgeRole), "badge" },
        { static_cast<int>(Roles::BadgeTextRole), "badgeText" },
        { static_cast<int>(Roles::BadgeProgressRole), "badgeProgress" },
        { static_cast<int>(Roles::SecureRole), "tabSecure" },
        { static_cast<int>(Roles::IconRole), "tabIcon" },
    };
}

QVariant WindowController::data(QModelIndex const& index, int role) const
{
    auto const row = index.row();
    if (row < 0 || row >= rowCount())
        return {};

    auto* tab = tabAtRow(row);
    auto* session = tab != nullptr ? _manager.sessionForId(tab->activePane()->session()) : nullptr;

    switch (static_cast<Roles>(role))
    {
        case Roles::DisplayRole:
        case Roles::SessionIdRole: return session != nullptr ? QVariant(session->id()) : QVariant {};
        case Roles::TitleRole: return resolvedTabLabel(tab, session, row);
        case Roles::NameRole: return tab != nullptr ? QString::fromStdString(tab->name()) : QString {};
        case Roles::ColorRole: {
            // color() resolves across the tab's color sources, so ask once.
            auto const color = tab != nullptr ? tab->color() : std::nullopt;
            return color.has_value() ? platform::toQColor(*color) : QColor(Qt::transparent);
        }
        case Roles::IsActiveRole: return row == activeTabIndex();
        case Roles::PaneCountRole: return tab != nullptr ? tab->paneCount() : 1;
        case Roles::ZoomedRole: return tab != nullptr && tab->isZoomed();
        case Roles::ProgressStateRole:
        case Roles::ProgressPercentageRole: {
            if (session == nullptr)
                return 0;
            auto const progress = _manager.tabProgress(session->modelSessionId());
            return static_cast<Roles>(role) == Roles::ProgressStateRole
                       ? static_cast<int>(std::to_underlying(progress.state))
                       : static_cast<int>(progress.percentage);
        }
        // The three badge roles share one program-status computation per tab, which takes every pane's
        // terminal lock; the attention they weigh it against is the manager's, and takes none.
        case Roles::BadgeRole:
            return tab != nullptr ? static_cast<int>(std::to_underlying(tabBadge(*tab).kind)) : 0;
        case Roles::BadgeTextRole: {
            if (tab == nullptr)
                return QString {};
            auto const& program = cachedProgramStatusBadge(*tab);
            return isProgramStatusBadge(tabBadge(*tab).kind, program.kind)
                       ? QString::fromStdString(program.text)
                       : QString {};
        }
        case Roles::BadgeProgressRole:
            return tab != nullptr ? tabBadge(*tab).progressPercent.value_or(-1) : -1;
        case Roles::SecureRole: return tab != nullptr ? static_cast<int>(tabSecureIndicator(*tab)) : 0;
        case Roles::IconRole:
            return session != nullptr ? tabIconVariant(tabIconFor(*session)) : QVariantMap {};
        default: return {};
    }
}

TabIcon WindowController::tabIconFor(session::TerminalSession const& session) const
{
    // The program in front of the shell: the one cachedProcessName() asked for with the title, unless that
    // is the shell itself.
    auto const running =
        runningProgramOf(session.profile().shell.value().program, cachedProcessName(session));
    return tabIconOf(
        session.profile().tabIcon.value(), running, core::pathFromTrustedUtf8(_manager.homeDirectory()));
}

WindowController::HeldPane WindowController::heldPane(PaneKey key) const
{
    auto* const win = window();
    if (win == nullptr)
        return {};
    for (auto const row: std::views::iota(0, win->tabCount()))
    {
        auto* const tab = win->tabAt(row);
        if (tab == nullptr || tab->rootPane() == nullptr)
            continue;
        if (auto const* const leaf = tab->rootPane()->walkTree([&](vtworkspace::Pane& pane) {
                return pane.isLeaf() && _manager.paneKeyOf(pane.session()) == key;
            }))
            return { .tab = tab, .session = _manager.sessionForId(leaf->session()) };
    }
    return {};
}

session::TerminalSession* WindowController::sessionForSidebarRow(SidebarRowKey const& row) const
{
    if (row.kind == SidebarRowKind::Pane)
        return heldPane(row.pane).session;
    if (row.kind != SidebarRowKind::Tab || _directorySource == nullptr)
        return nullptr;
    auto const directory = _directorySource->directory();
    auto const listed = findTab(directory, row.workspace, row.tab);
    return listed ? sessionForDirectoryTab(*listed->tab) : nullptr;
}

session::TerminalSession* WindowController::sessionForDirectoryTab(DirectoryTab const& tab) const
{
    // A daemon's tab ids are its own: the tab is found by its panes, whose keys this window shares, and
    // speaks for itself through its active one, as it does in the strip.
    for (auto const& pane: tab.panes)
        if (auto const held = heldPane(pane.key); held.tab != nullptr && held.tab->activePane() != nullptr)
            return _manager.sessionForId(held.tab->activePane()->session());
    return nullptr;
}

int WindowController::rowCount(QModelIndex const& parent) const
{
    Q_UNUSED(parent);
    auto* win = window();
    return win != nullptr ? win->tabCount() : 0;
}
// }}}

int WindowController::count() const noexcept
{
    auto* win = window();
    return win != nullptr ? win->tabCount() : 0;
}

int WindowController::activeTabIndex() const noexcept
{
    auto* win = window();
    return win != nullptr ? win->activeTabIndex() : -1;
}

ProgramStatusBadge WindowController::programStatusBadge(vtworkspace::Tab const& tab) const
{
    // What is in front is noted seen as it shows (TerminalSessionManager), so the tab's own seen
    // generations decide what is left to show; the row does not.
    return badgeForTab(
        tab,
        [this](vtworkspace::SessionId id) {
            auto const* session = _manager.sessionForId(id);
            if (session == nullptr)
                return std::vector<vtbackend::ProgramStatusRecord> {};
            // The lock the parser thread holds while it changes the records; one hold per pane.
            auto const& terminal = session->terminal();
            auto const _ = std::lock_guard { terminal };
            return resolvedRecords(terminal.programStatus());
        },
        [this](vtworkspace::SessionId id) { return marksOfSession(id).seenStatusGeneration; });
}

ProgramStatusBadge WindowController::cachedProgramStatusBadge(vtworkspace::Tab const& tab) const
{
    return _badges.get(tab.id(), [&] { return programStatusBadge(tab); });
}

TabBadge WindowController::tabBadge(vtworkspace::Tab const& tab) const
{
    auto const program = cachedProgramStatusBadge(tab);
    auto const pooled =
        pooledAttention(tab, [this](vtworkspace::SessionId id) { return marksOfSession(id); });
    // The model holds a percentage as uint8_t; the badge decision speaks int (§3.4), widened here.
    return resolveTabBadge({
        .programStatus = program.kind,
        .progressPercent = program.progress.transform([](uint8_t percent) { return int { percent }; }),
        .finishedBlock = pooled.finished,
        .activity = pooled.activity,
        .bell = pooled.bell,
    });
}

SecureIndicator WindowController::tabSecureIndicator(vtworkspace::Tab const& tab) const
{
    // Every pane, not only the active one: a background pane waiting for a password locks its tab. The
    // strongest wins, so the tab says "on" only if one of its panes is the one the OS secures.
    auto strongest = SecureIndicator::None;
    if (auto* root = tab.rootPane())
        root->walkTree([&](vtworkspace::Pane& pane) {
            if (!pane.isLeaf())
                return;
            if (auto const* session = _manager.sessionForId(pane.session()))
                strongest = std::max(strongest, static_cast<SecureIndicator>(session->secureIndicator()));
        });
    return strongest;
}

std::string const& WindowController::cachedProcessName(session::TerminalSession const& session) const
{
    auto const [entry, inserted] = _processNames.try_emplace(session.modelSessionId().value);
    if (inserted)
        entry->second = session.foregroundProcessName();
    return entry->second;
}

std::string WindowController::otherMachineName() const
{
    if (_manager.daemonLocalityOf(_displayed) == window::DaemonLocality::Local)
        return {};
    // A saved host by its name; a daemon no switch can name (`--connect-tcp`) by what the chrome calls it.
    auto const target = _manager.daemonTargetOf(_displayed);
    if (target && !target->daemon.empty())
        return target->daemon;
    return std::string { _manager.chromeLabelOf(_displayed) };
}

std::string WindowController::blankTabName(session::TerminalSession const& session) const
{
    // Each step costs more than the one before (the process table, then a lookup of the shell on the PATH),
    // so each is asked only when the last named nothing.
    if (auto const& process = cachedProcessName(session); !process.empty())
        return process;
    if (auto machine = otherMachineName(); !machine.empty())
        return machine;
    return session.shellProgramName();
}

QString WindowController::resolvedTabLabel(vtworkspace::Tab* tab,
                                           session::TerminalSession* session,
                                           int row) const
{
    if (tab == nullptr)
        return session != nullptr ? QString::fromStdString(session->name().value_or("")) : QString {};

    auto const windowTitle = session != nullptr ? session->resolvedWindowTitle() : std::string {};
    // {TabName} resolves as the indicator status line does (an OSC 30 tab name first), so the two agree;
    // where that names nothing — no name, or an empty OSC 30 that cleared it — the tab shows its window
    // title.
    auto const tabName = session != nullptr ? session->name().value_or(windowTitle) : windowTitle;

    // Same precedence as vtworkspace::Tab::title(), templated rather than resolved (the strip expands
    // {index}/{title} placeholders in the profile's tab label, so it needs the raw template). The "is this
    // tab named after one of its panes?" decision is Tab's — read it, do not restate it, or the strip and the
    // status line end up disagreeing about what a zoomed tab is called. A name is not a template: it shows as
    // it is, as a workspace's does.
    if (!tab->name().empty())
        return QString::fromStdString(tab->name());
    auto templ = std::string_view {};
    if (tab->usesMultiplePanesLabel())
        templ = vtworkspace::Tab::MultiplePanesLabel;
    else if (session != nullptr)
        templ = session->profile().tabLabel.value();
    else
        return QString::fromStdString(windowTitle);

    auto expanded = expandTabLabel(
        templ, TabLabelContext { .position = row + 1, .windowTitle = windowTitle, .tabName = tabName });
    // A blank tab names nothing: a label that came out empty falls back to the process's name, else the
    // shell's (a daemon-hosted pane's program never reaches this client; a saved host's name stands in for
    // it). Asked only then, since the name costs a query of the process table.
    if (expanded.empty() && session != nullptr)
        expanded = blankTabName(*session);
    return QString::fromStdString(expanded);
}

// {{{ Tab-strip invokables — structural/session-lifetime ops delegate to the manager, tagged with
// THIS window's id, so the same operation issued from any OS window targets that window's tabs.
// Pure per-tab attributes (title, color) resolve the tab locally and write the model directly.
void WindowController::createNewTab(QString const& profileName)
{
    auto profile = profileName.isEmpty() ? std::optional<std::string> { std::nullopt }
                                         : std::optional<std::string> { profileName.toStdString() };
    _manager.createNewTab(_displayed, profile);
}

void WindowController::activateTab(int index)
{
    _manager.activateTab(_displayed, index);
}

QString WindowController::tabWorkingDirectory(int index) const
{
    auto* tab = tabAtRow(index);
    if (tab == nullptr)
        return {};

    auto* session = _manager.sessionForId(tab->activePane()->session());
    if (session == nullptr)
        return {};

    // The same answer the pane header shows: abbreviated for a directory on this machine, made safe to show.
    return QString::fromStdString(session->shownWorkingDirectory(_manager.homeDirectory()));
}

QStringList WindowController::tabHoverLines(int index) const
{
    auto* const tab = tabAtRow(index);
    if (tab == nullptr || tab->activePane() == nullptr)
        return {};
    auto const* const session = _manager.sessionForId(tab->activePane()->session());
    return session != nullptr ? toQStringList(session->tabHoverLines()) : QStringList {};
}

void WindowController::dispatchTabStripWheel(
    int pixelDeltaX, int pixelDeltaY, int angleDeltaX, int angleDeltaY, int phase, bool inverted)
{
    auto* session = activeSession();
    if (session == nullptr)
        return;

    auto const pixelDelta = crispy::Point { .x = pixelDeltaX, .y = pixelDeltaY };
    auto const angleDelta = crispy::Point { .x = angleDeltaX, .y = angleDeltaY };
    // Translated, not cast: QML can only hand the phase across as an int, and the two enumerations
    // agreeing numerically today is a coincidence rather than a contract.
    auto const scrollPhase = input::mapScrollPhase(static_cast<Qt::ScrollPhase>(phase));

    if (!_tabStripWheelGesture.acceptsHorizontal(pixelDelta, angleDelta, scrollPhase, inverted))
        return;

    // A pixel-precise swipe never reaches a notch. The accumulator below counts ANGLE units, of which a
    // trackpad produces none, so measuring a swipe against it would silently do nothing at all — one
    // swipe is simply one step, which consumeNavigationStep() below already guarantees.
    if (pixelDelta.x == 0)
    {
        // One NOTCH is one tab. Deliberately NOT the 40-unit step consumeScroll() uses: that one
        // quantizes continuous scrolling and a notch is three of them, so borrowing it would walk three
        // tabs per detent.
        auto constexpr AngleUnitsPerNotch = 120;
        _tabStripWheelAccumulator += angleDeltaX;
        auto const notches = _tabStripWheelAccumulator / AngleUnitsPerNotch;
        if (notches == 0)
            return;
        _tabStripWheelAccumulator -= notches * AngleUnitsPerNotch;
    }

    // One switch per event even when several notches arrive coalesced: a gesture is a unit of intent, and
    // it moves one tab, as a browser does with the same swipe.
    if (!_tabStripWheelGesture.consumeNavigationStep())
        return;

    // Same rule as the terminal view's navigation gate, from the same function: a swipe follows the
    // fingers, a wheel tilt is taken literally. Nothing here feeds mouse reporting, so it is resolved at
    // the call rather than after a decline.
    auto const towardsRight = (pixelDelta.x != 0 ? pixelDelta.x : angleDeltaX) > 0;
    session->applyFallbackMouseBinding(
        input::horizontalNavigationButton(towardsRight, _tabStripWheelGesture.usesNaturalDirection()));
}

void WindowController::moveTab(int fromIndex, int toIndex)
{
    _manager.moveTab(_displayed, fromIndex, toIndex);
}

QString WindowController::paneDragPayload(session::TerminalSession const* pane) const
{
    auto const drag = pane != nullptr ? _manager.paneDragOf(*pane) : std::nullopt;
    return drag ? writeNodeDrag(*drag) : QString {};
}

QString WindowController::tabDragPayload(int tabIndex) const
{
    auto const drag = _manager.tabDragOf(_displayed, tabIndex);
    return drag ? writeNodeDrag(*drag) : QString {};
}

int WindowController::dropPayloadOf(QString const& nodePayload) const
{
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    return static_cast<int>(drag != nullptr ? drag->drag.payload : DropPayload::None);
}

QString WindowController::dragTitle(QString const& nodePayload) const
{
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    if (drag == nullptr)
        return {};
    // Null for a drag of a host this process does not show.
    auto const* const session = _manager.sessionForHostId(drag->drag.host, drag->drag.sessions.front());
    return session != nullptr ? session->title() : QString {};
}

int WindowController::dropZoneAt(session::TerminalSession const* pane,
                                 int payload,
                                 qreal x,
                                 qreal y,
                                 qreal width,
                                 qreal height,
                                 QString const& nodePayload) const
{
    auto const none = static_cast<int>(DropZone::None);
    if (pane == nullptr || payload < 0 || std::cmp_greater_equal(payload, DropPayloadCount))
        return none;

    auto inputs = DropZoneInputs { .payload = static_cast<DropPayload>(payload),
                                   .pane = DropExtent { .width = width, .height = height },
                                   .at = DropPoint { .x = x, .y = y },
                                   .origin = DropOrigin::OtherTab };

    switch (inputs.payload)
    {
        case DropPayload::None:
        case DropPayload::Workspace: break; // No pane takes a workspace.
        case DropPayload::Files:
        case DropPayload::Text:
            // Typed into a pane that has ended, text would be swallowed -- or kept for the restart.
            if (pane->paneState() == PaneState::Ended)
                return none;
            break;
        case DropPayload::Tab:
        case DropPayload::Pane: {
            // Resolved once per drag; only the geometry is this hover's.
            auto const* const drag = _manager.resolveNodeDrag(nodePayload);
            if (drag == nullptr)
                return none;
            // What the drag says it is, not what the card guessed: a tab of one pane drags as that pane.
            inputs.payload = drag->drag.payload;
            inputs.refusal = _manager.moveRefusalIn(*drag, _displayed, drag->edgePlaceIn(_displayed));
            if (inputs.refusal != MoveRefusal::None)
                break;
            // A drag of this process naming what is gone since (its shell exited) is taken, and moves
            // nothing.
            if (!drag->tab && drag->drag.host.kind == HostKind::Process)
                return static_cast<int>(DropZone::NoOp);
            auto const hovered = _manager.hostSessionIdOf(*pane);
            if (hovered && std::ranges::contains(drag->drag.sessions, *hovered))
                inputs.origin =
                    drag->drag.payload == DropPayload::Pane ? DropOrigin::OwnPane : DropOrigin::OwnTab;
            // A swap is a place of its own: a daemon that serves the edges may not trade two.
            if (auto const zone = resolveDropZone(inputs);
                zone == DropZone::Swap
                && _manager.moveRefusalIn(*drag, _displayed, MovePlace::Swap) != MoveRefusal::None)
                return static_cast<int>(DropZone::Refused);
            break;
        }
    }
    return static_cast<int>(resolveDropZone(inputs));
}

QString WindowController::dropGhostLabel(int zone, int payload, session::TerminalSession const* target) const
{
    if (zone < 0 || std::cmp_greater_equal(zone, DropZoneCount) || payload < 0
        || std::cmp_greater_equal(payload, DropPayloadCount))
        return {};
    auto const label =
        toQString(dropGhostLabelOf(static_cast<DropZone>(zone), static_cast<DropPayload>(payload)));
    // A swap names the pane it trades places with.
    return label.contains(QStringLiteral("%1")) ? label.arg(target != nullptr ? target->title() : QString {})
                                                : label;
}

QString WindowController::refusalText(QString const& nodePayload) const
{
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    if (drag == nullptr)
        return {};
    // What a pane card that shows DropZone::Refused is refused for: its edges, else its middle.
    auto refusal = _manager.moveRefusalIn(*drag, _displayed, drag->edgePlaceIn(_displayed));
    if (refusal == MoveRefusal::None)
        refusal = _manager.moveRefusalIn(*drag, _displayed, MovePlace::Swap);
    return toQString(refusalTextOf(refusal));
}

void WindowController::dropNodeOnPane(session::TerminalSession const* pane,
                                      int zone,
                                      QString const& nodePayload)
{
    if (pane == nullptr || zone < 0 || std::cmp_greater_equal(zone, DropZoneCount))
        return;
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    if (drag == nullptr)
        return;
    auto const dropZone = static_cast<DropZone>(zone);
    auto target = std::optional<vtworkspace::MoveTarget> {};
    if (auto const side = dropZoneRowOf(dropZone).side)
        target = vtworkspace::EdgeTarget { .pane = pane->modelSessionId(), .side = *side };
    else if (dropZone == DropZone::Swap && drag->drag.payload == DropPayload::Pane)
        target = vtworkspace::SwapTarget { .pane = pane->modelSessionId() };
    if (!target)
        return;
    // A move the model or the daemon refuses changes nothing, which is all there is to do about it.
    placeNode(*drag, *target);
}

void WindowController::dropNodeOnTab(int tabIndex, QString const& nodePayload)
{
    auto const* const window = _manager.model().workspace(_displayed);
    auto const* const tab = window != nullptr ? window->tabAt(tabIndex) : nullptr;
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    // Beside the tab's active pane, but a place of its own: one an older daemon serves no route to.
    if (tab == nullptr || drag == nullptr
        || _manager.moveRefusalIn(*drag, _displayed, MovePlace::OnTab) != MoveRefusal::None)
        return;
    placeNode(*drag, vtworkspace::TabTarget { .workspace = _displayed, .tab = tab->id() });
}

void WindowController::dropNodeInGap(int index, QString const& nodePayload)
{
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    if (index < 0 || drag == nullptr)
        return;
    // A gap is between two tabs as they are now; a tab of this window taken out of the strip first lands
    // one row left of a gap to its right.
    if (drag->tab && drag->workspace == _displayed && drag->movesWholeTab())
        if (auto const row = _manager.model().workspace(_displayed)->indexOf(*drag->tab); index > row)
            --index;
    placeNode(*drag, vtworkspace::TabWellTarget { .workspace = _displayed, .index = index });
}

void WindowController::setTabSpans(QList<QRectF> const& tabs)
{
    // The call form: clang with libstdc++ 14 cannot pipe a view into ranges::to.
    _tabSpans =
        std::ranges::to<std::vector<TabSpan>>(tabs | std::views::transform([](QRectF const& tab) {
                                                  return TabSpan { .left = tab.left(), .right = tab.right() };
                                              }));
}

TabBarHitValue WindowController::tabBarHit(qreal x, QString const& nodePayload) const
{
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    auto const* const window = _manager.model().workspace(_displayed);
    auto draggedRow = std::optional<int> {};
    if (drag != nullptr && window != nullptr && drag->tab && drag->workspace == _displayed
        && drag->movesWholeTab())
        if (auto const row = window->indexOf(*drag->tab); row >= 0)
            draggedRow = row;
    return TabBarHitValue { excludingOwnPlace(resolveTabBarHit(_tabSpans, x), draggedRow) };
}

bool WindowController::springOpens(int tabIndex, QString const& nodePayload) const
{
    auto const* const window = _manager.model().workspace(_displayed);
    auto const* const tab = window != nullptr ? window->tabAt(tabIndex) : nullptr;
    auto const* const drag = _manager.resolveNodeDrag(nodePayload);
    if (tab == nullptr || drag == nullptr)
        return false;
    auto subject = DwellSubject::OtherTab;
    if (drag->tab == tab->id())
        subject = drag->movesWholeTab() ? DwellSubject::DraggedTab : DwellSubject::SourceTab;
    // Opened so the drag can be dropped beside one of that tab's panes.
    return shouldSpringOpen(subject, _manager.moveRefusalIn(*drag, _displayed, drag->edgePlaceIn(_displayed)))
           == DwellOpens::Yes;
}

void WindowController::placeNode(session::ResolvedDrag drag, vtworkspace::MoveTarget target)
{
    // A move the model or the daemon refuses changes nothing, which is all there is to do about it. The
    // manager outlives every window, so the closure may run after this one is gone.
    _manager.afterNodeDrag([manager = &_manager, drag = std::move(drag), target] {
        std::ignore = manager->moveNode(drag, target, nullptr, {});
    });
}

QString WindowController::beginNodeDrag(std::optional<NodeDrag> drag, session::TerminalSession* carried)
{
    return drag ? _manager.beginNodeDrag(*this, std::move(*drag), carried) : QString {};
}

QString WindowController::beginPaneDrag(session::TerminalSession* pane)
{
    return beginNodeDrag(pane != nullptr ? _manager.paneDragOf(*pane) : std::nullopt, pane);
}

QString WindowController::beginTabDrag(int tabIndex)
{
    return beginNodeDrag(_manager.tabDragOf(_displayed, tabIndex), nullptr);
}

QObject* WindowController::carriedPane() const
{
    return _manager.carriedPane(this);
}

void WindowController::abandonNodeDrag()
{
    std::ignore = _manager.endNodeDrag(this);
}

void WindowController::finishNodeDrag(int dropAction)
{
    // The drops of this drag are made now that its delegate is back from the OS loop; the drag is
    // forgotten as `ended` goes, whatever the end.
    auto const ended = _manager.endNodeDrag(this);
    // A window that recognised the drop took it, refusals and no-ops included.
    if (!ended || dropAction != Qt::IgnoreAction)
        return;
    // Qt ends an Escape-cancelled drag as it ends a drop no window took, so whether the user cancelled is
    // told apart by where the pointer is: Escape over a Contour window was offered to that window, which
    // takes every drag.
    auto const& probe = ended->probe();
    if (probe.pointerOverContourAtEnd() == PointerOverContour::Yes)
        return;
    // Only what this process shows tears off into a window of its own: a workspace, or a tab of a workspace
    // the window lists but does not show, has no tab here to move there.
    if (!ended->drag().tab)
        return;
    auto const spot = probe.dropSpot();
    std::ignore = _manager.moveNode(ended->drag(),
                                    vtworkspace::NewWorkspaceTarget {},
                                    spot.screen != nullptr ? spot.screen : screen(),
                                    spot.at);
}

void WindowController::announceMove(QString const& announcement)
{
    _noticeAnnouncer->announce(announcement);
}

QRectF WindowController::dropGhostRect(int zone, qreal width, qreal height, qreal inset) const
{
    if (zone < 0 || std::cmp_greater_equal(zone, DropZoneCount))
        return {};
    auto const ghost =
        dropGhostOf(static_cast<DropZone>(zone), DropExtent { .width = width, .height = height }, inset);
    return ghost ? QRectF { ghost->x, ghost->y, ghost->width, ghost->height } : QRectF {};
}

void WindowController::runTabAction(int row, actions::Action const& action)
{
    std::visit(core::Overloaded {
                   [&](actions::RenameTab const&) { emit tabTitleEditRequested(row); },
                   [&](actions::SetTabColor const& color) {
                       if (color.color.has_value())
                           setTabColor(row, platform::toQColor(*color.color));
                       else
                           emit tabColorPickRequested(row);
                   },
                   [&](actions::ResetTabColor const&) { resetTabColor(row); },
                   [&](actions::MoveTabToNewWindow const&) {
                       _manager.tearOffTabToNewWindow(_displayed, row, screen());
                   },
                   [&](actions::CloseTab const&) { closeTabAtIndex(row); },
                   [&](actions::CloseOtherTabs const&) { closeOtherTabs(row); },
                   [&](actions::CloseTabsToRight const&) { closeTabsToRight(row); },
                   [&](auto const& other) {
                       if (auto* session = activeSession())
                           session->executeAction(actions::Action { other });
                   },
               },
               action);
}

void WindowController::runTabAction(vtworkspace::TabId tab, actions::Action const& action)
{
    if (auto const row = rowOfTab(tab); row >= 0)
        runTabAction(row, action);
}

void WindowController::showAbout()
{
    emit aboutRequested();
}

void WindowController::setTabName(int index, QString const& name)
{
    if (auto* tab = tabAtRow(index); tab != nullptr)
        _manager.nameTab(tab->id(), name.toStdString());
}

void WindowController::beginActiveTabTitleEdit()
{
    auto const index = activeTabIndex();
    if (index < 0)
        return;
    emit tabTitleEditRequested(index);
}

void WindowController::beginActiveTabColorPick()
{
    auto const index = activeTabIndex();
    if (index < 0)
        return;
    if (_tabPlacement == config::TabPlacement::Top && tabBarShouldShow())
    {
        emit tabColorPickRequested(index);
        return;
    }
    // No tab strip is drawn to hang the tab's own picker from: the sidebar's, over the active tab's row, in a
    // sidebar shown for it (as beginCurrentWorkspaceColorPick() hangs the workspace's).
    if (_directorySource == nullptr)
        return;
    if (auto const displayed = _sidebarHost->displayedTab(_directorySource->directory()))
        requestColorPick(_sidebar->ownRowKey(SidebarRowKind::Tab, displayed->workspace, displayed->tab));
}

void WindowController::requestColorPick(SidebarRowKey const& row)
{
    focusSidebar();
    // The rows may not have caught up yet with a tab that has just opened or been switched to.
    _sidebar->refreshNow();
    // The picker carries the row whole and hands it back with the pick: nothing of it is kept here, so a
    // later pick from elsewhere colours what it names, not a row a menu once opened the picker for.
    auto const index = _sidebar->rowIndexOf(row);
    auto const key = QVariant::fromValue(row);
    if (row.kind == SidebarRowKind::Tab)
        emit sidebarTabColorPickRequested(index, key);
    else
        emit workspaceColorPickRequested(index, key);
}

void WindowController::beginSaveLayoutPrompt()
{
    // Window-scoped, not tab-scoped: the layout is the whole window's tab set, so unlike the tab-title /
    // tab-color prompts there is no row to name — the dialog just opens over this window. The names
    // already saved are read once here -- the layouts file included -- rather than on every key typed.
    _savedLayoutNames = _manager.savedLayoutNames();
    emit saveLayoutRequested();
}

namespace
{
    /// Saves @p window under @p name through @p manager, and has @p notices say how it went.
    void saveWindowLayoutAndTell(session::TerminalSessionManager& manager,
                                 vtworkspace::WorkspaceId window,
                                 QString const& name,
                                 LayoutReplace replace,
                                 NoticeModel& notices)
    {
        // A blank prompt must never write a nameless layout (see the header). Trim first, so trailing
        // whitespace neither passes the guard nor lands in the saved key.
        auto const trimmed = name.trimmed().toStdString();
        if (trimmed.empty())
            return;
        if (auto const saved = manager.saveWindowLayout(window, trimmed, replace); saved)
            notices.post(Notice { .kind = NoticeKind::LayoutSaved, .text = layoutSavedNoticeText(trimmed) });
        else
            notices.post(Notice { .kind = NoticeKind::LayoutSaveFailed,
                                  .text = layoutSaveFailedNoticeText(trimmed, saved.error()) });
    }
} // namespace

void WindowController::saveLayoutAs(QString const& name)
{
    saveWindowLayoutAndTell(_manager, _displayed, name, LayoutReplace::Keep, _notices);
}

void WindowController::replaceLayout(QString const& name)
{
    saveWindowLayoutAndTell(_manager, _displayed, name, LayoutReplace::Replace, _notices);
}

QVariantMap WindowController::layoutCheckMap(SaveLayoutCheck const& check, QString const& trimmed)
{
    return QVariantMap {
        { QStringLiteral("nameState"), QString::fromUtf8(layoutNameStateName(check.name)) },
        { QStringLiteral("button"), QString::fromUtf8(saveLayoutButtonName(check.button)) },
        { QStringLiteral("trimmed"), trimmed },
    };
}

QVariantMap WindowController::checkLayoutName(QString const& name, bool replace) const
{
    auto const trimmed = name.trimmed();
    auto existing = _savedLayoutNames;
    for (auto const& layoutName: _manager.app().config().layouts.value() | std::views::keys)
        if (std::ranges::find(existing, layoutName) == existing.end())
            existing.push_back(layoutName);
    auto const check = window::checkLayoutName(
        trimmed.toStdString(), existing, replace ? LayoutReplace::Replace : LayoutReplace::Keep);
    return layoutCheckMap(check, trimmed);
}

QString WindowController::layoutSummary() const
{
    auto const* const window = _manager.model().workspace(_displayed);
    auto tabs = 0;
    auto panes = 0;
    if (window != nullptr)
        for (auto const index: std::views::iota(0, window->tabCount()))
            if (auto const* const tab = window->tabAt(index))
            {
                ++tabs;
                panes += tab->paneCount();
            }
    return QString::fromStdString(layoutSummaryText(tabs, panes));
}

// Both of these route through the row-based setters the color flyout already uses, so the keyboard and
// the mouse write the identical TabColorSource::User slot. With no active tab the row is -1, which
// tabAtRow() bounds-checks into a null tab — the no-op the header promises, without a second guard.
void WindowController::setActiveTabColor(vtbackend::RGBColor color)
{
    setTabColor(activeTabIndex(), platform::toQColor(color));
}

void WindowController::resetActiveTabColor()
{
    resetTabColor(activeTabIndex());
}

void WindowController::setTabColor(int index, QColor const& color)
{
    if (auto* tab = tabAtRow(index); tab != nullptr)
        _manager.model().setTabColor(
            tab->id(), vtworkspace::TabColorSource::User, platform::toRGBColor(color));
}

void WindowController::resetTabColor(int index)
{
    // Clears only the user's own choice. If the application assigned a color via DECAC, the tab falls
    // back to it; otherwise to the host default. "Default" therefore means "whatever I did not choose".
    if (auto* tab = tabAtRow(index); tab != nullptr)
        _manager.model().resetTabColor(tab->id(), vtworkspace::TabColorSource::User);
}

void WindowController::setRowColor(QVariant const& row, QColor const& color)
{
    if (color.isValid())
        colorRow(row, platform::toRGBColor(color));
}

void WindowController::resetRowColor(QVariant const& row)
{
    colorRow(row, std::nullopt);
}

void WindowController::colorRow(QVariant const& row, std::optional<vtbackend::RGBColor> color)
{
    auto const key = heldAs<SidebarRowKey>(row);
    if (!key)
        return;
    switch (key->kind)
    {
        case SidebarRowKind::Workspace: colorSidebarWorkspace(*key, color); break;
        case SidebarRowKind::Tab: colorSidebarTab(*key, color); break;
        case SidebarRowKind::Pane:
        case SidebarRowKind::Daemon:
        case SidebarRowKind::Hidden: break;
    }
}

// {{{ Keyboard focus in the chrome
namespace
{
    /// The Qt key codes of the printable ASCII characters equal their codepoints (upper case for letters).
    inline constexpr auto PrintableAsciiBegin = 0x20;
    inline constexpr auto PrintableAsciiEnd = 0x80;

    /// The focus action each action of the key bindings is.
    struct ChromeFocusRow
    {
        actions::Action action;
        window::ChromeFocusAction focus;
    };

    /// @return The rows the focus chords are matched against, in order.
    [[nodiscard]] std::array<ChromeFocusRow, 3> const& chromeFocusRows()
    {
        static auto const rows = std::array {
            ChromeFocusRow { .action = actions::FocusNextArea {}, .focus = window::ChromeFocusAction::Next },
            ChromeFocusRow { .action = actions::FocusPreviousArea {},
                             .focus = window::ChromeFocusAction::Previous },
            ChromeFocusRow { .action = actions::FocusToolbar {},
                             .focus = window::ChromeFocusAction::Toolbar },
        };
        return rows;
    }

    /// The first of @p bound that is a focus action.
    [[nodiscard]] std::optional<window::ChromeFocusAction> focusActionOf(actions::ActionList const& bound)
    {
        for (auto const& action: bound)
            for (auto const& row: chromeFocusRows())
                if (action.index() == row.action.index())
                    return row.focus;
        return std::nullopt;
    }
} // namespace

void WindowController::enterChromeArea(window::ChromeArea area)
{
    if (area == window::ChromeArea::Terminal)
    {
        leaveChrome();
        return;
    }
    _chromeArea = area;
    _focusedTab = area == window::ChromeArea::Tabs ? tabIdAtRow(std::max(activeTabIndex(), 0)) : std::nullopt;
    _focusedToolbarIndex = area == window::ChromeArea::Toolbar ? 0 : -1;
    emit chromeFocusChanged();
}

window::FocusMove WindowController::moveChromeFocus(window::ChromeFocusAction action)
{
    auto const target = window::chromeFocusTarget(action, _chromeArea, currentChromePresence());
    if (target == _chromeArea)
        return window::FocusMove::Stayed;
    enterChromeArea(target);
    return window::FocusMove::Moved;
}

bool WindowController::dropChromeFocus()
{
    if (_chromeArea == window::ChromeArea::Terminal)
        return false;
    _chromeArea = window::ChromeArea::Terminal;
    _focusedTab.reset();
    _focusedToolbarIndex = -1;
    emit chromeFocusChanged();
    return true;
}

void WindowController::leaveChrome()
{
    if (dropChromeFocus() && _activeDisplay != nullptr)
        _activeDisplay->forceActiveFocus();
}

void WindowController::focusActiveDisplay()
{
    leaveChrome(); // ends the chrome's hold, and focuses the display if it held one
    if (_activeDisplay != nullptr && !_activeDisplay->hasActiveFocus())
        _activeDisplay->forceActiveFocus();
}

window::ChromeAreaPresence WindowController::currentChromePresence() const noexcept
{
    auto presence = _chromePresence;
    presence.sidebar = _sidebarVisibility == config::SidebarVisibility::Shown ? window::AreaPresence::Present
                                                                              : window::AreaPresence::Absent;
    return presence;
}

void WindowController::setSidebarToggleHost(QString const& host)
{
    _sidebarToggleHost = window::sidebarToggleHostNamed(host.toStdString());
}

void WindowController::setChromePresence(bool tabsShown, int toolbarItems)
{
    _toolbarItemCount = std::max(toolbarItems, 0);
    _chromePresence = window::ChromeAreaPresence {
        .tabs = tabsShown ? window::AreaPresence::Present : window::AreaPresence::Absent,
        .toolbar = _toolbarItemCount > 0 ? window::AreaPresence::Present : window::AreaPresence::Absent,
    };
    if (!window::isPresent(_chromeArea, currentChromePresence()))
        leaveChrome();
    else
        clampChromeFocus();
}

void WindowController::clampChromeFocus()
{
    auto const tabs = _chromeArea == window::ChromeArea::Tabs;
    auto const toolbar = _chromeArea == window::ChromeArea::Toolbar;
    if (!tabs && !toolbar)
        return;
    auto const items = tabs ? count() : _toolbarItemCount;
    if (items <= 0)
    {
        leaveChrome();
        return;
    }
    if (tabs)
    {
        // The focused tab is still there, or the keyboard goes to the active one.
        if (_focusedTab && rowOfTab(*_focusedTab) >= 0)
            return;
        _focusedTab = tabIdAtRow(std::max(activeTabIndex(), 0));
        emit chromeFocusChanged();
        return;
    }
    auto const clamped = std::clamp(_focusedToolbarIndex, 0, items - 1);
    if (clamped == _focusedToolbarIndex)
        return;
    _focusedToolbarIndex = clamped;
    emit chromeFocusChanged();
}

actions::ActionList const* WindowController::boundActionsFor(int qtKey,
                                                             Qt::KeyboardModifiers modifiers,
                                                             QString const& text) const
{
    auto const* session = activeSession();
    if (session == nullptr)
        return nullptr;

    // No mode flags: the chrome has focus, so no terminal mode (search, vi, alternate screen) applies.
    constexpr auto NoModes = uint8_t { 0 };
    auto const& config = session->config();
    auto const& mappings = config.inputMappings.value();
    // The chord as the terminal decides it, so that AltGr is no chord here where it is none there --
    // except on Windows, where this event has no virtual key and the text rule alone decides.
    auto chord = input::chordOfKeyPress(
        session->keyboardPlatform(), qtKey, static_cast<uint32_t>(modifiers.toInt()), text.toStdU32String());

    // As the terminal routes a press (input::routeKey()): the user's bindings first, then the built-in
    // fallback rows -- which hold chords a configuration need not spell, such as ⌘1…⌘9 on macOS.
    // A key a binding can name, as the terminal keys it: a named key, Shift+Tab's Backtab, or a character.
    auto const named =
        qtKey == Qt::Key_Backtab ? std::optional { vtbackend::Key::Tab } : input::namedKeyOf(qtKey);
    if (named)
    {
        if (qtKey == Qt::Key_Backtab)
            chord.enable(vtbackend::Modifier::Shift);
        if (auto const* bound = config::apply(mappings.keyMappings, *named, chord, NoModes))
            return bound;
        return config::applyBuiltinFallback(config, *named, chord, NoModes);
    }
    if (qtKey < PrintableAsciiBegin || qtKey >= PrintableAsciiEnd)
        return nullptr;
    // As TerminalSession matches a character: letters folded, and under Shift the unshifted key as well.
    auto const folded = config::foldedBindingCodepoint(static_cast<char32_t>(qtKey));
    auto const lookUp = [&](auto const& find) {
        auto const* found = find(folded);
        if (found == nullptr && chord.test(vtbackend::Modifier::Shift))
            if (auto const base = input::unshiftedCodepoint(folded); base != folded)
                found = find(base);
        return found;
    };
    if (auto const* bound =
            lookUp([&](char32_t ch) { return config::apply(mappings.charMappings, ch, chord, NoModes); }))
        return bound;
    return lookUp([&](char32_t ch) { return config::applyBuiltinFallback(config, ch, chord, NoModes); });
}

bool WindowController::chromeKey(int qtKey, int qtModifiers, QString const& text)
{
    auto const modifiers = Qt::KeyboardModifiers { qtModifiers };
    auto const* bound = boundActionsFor(qtKey, modifiers, text);
    if (bound != nullptr)
        if (auto const action = focusActionOf(*bound))
        {
            moveChromeFocus(*action);
            return true;
        }
    if (_chromeArea == window::ChromeArea::Terminal)
        return false;
    auto key = window::chromeKeyOf(qtKey);
    auto const modifier = window::chromeModifierOf(modifiers);
    // Typing in the sidebar filters its tree; a character key is a key of that area alone.
    auto const typed = text.size() == 1 && text.front().isPrint();
    auto const plain =
        modifier == window::ChromeKeyModifier::None || modifier == window::ChromeKeyModifier::Shift;
    if (_chromeArea == window::ChromeArea::Sidebar && key == window::ChromeKey::Other && typed && plain)
        key = window::ChromeKey::Printable;
    if (window::chromeConsumes(_chromeArea, key, modifier))
        return runChromeCommand(window::chromeCommandFor(_chromeArea, key, modifier), text)
               == window::ChromeKeyOutcome::Handled;
    // Every other chord is the application's, as in the terminal: bound actions run, plain typing does not
    // reach the shell.
    if (bound == nullptr)
        return false;
    // A copy: an action may close the tab, and with it the session whose configuration holds the list.
    auto const actions = *bound;
    return activeSession()->executeBoundActions(actions) > 0;
}

window::ChromeKeyOutcome WindowController::runChromeCommand(window::ChromeCommand command,
                                                            QString const& text)
{
    using window::ChromeCommand;
    using window::ChromeKeyOutcome;
    // Escape in the tree ends a jump under way first, then clears a typed filter, as it does in the filter
    // field; the next one leaves (spec §5). In the terminal it stays the shell's: no row reaches here.
    if (_chromeArea == window::ChromeArea::Sidebar && command == ChromeCommand::Leave)
        command = window::sidebarEscapeCommand(
            _sidebar->isJumpPending() ? window::JumpUnderWay::Yes : window::JumpUnderWay::No,
            _sidebar->isFiltered() ? window::FilterTyped::Yes : window::FilterTyped::No);
    if (_chromeArea == window::ChromeArea::Sidebar && command != ChromeCommand::None
        && command != ChromeCommand::Leave && command != ChromeCommand::CancelPending)
    {
        // The tree is QML's: it moves its own row focus, expands, renames and filters.
        // Enter included: the tree names its row back (activateSidebarRow()), which only it knows.
        emit sidebarCommandRequested(static_cast<int>(command), text);
        return ChromeKeyOutcome::Handled;
    }
    auto const inTabs = _chromeArea == window::ChromeArea::Tabs;
    switch (command)
    {
        case ChromeCommand::None: return ChromeKeyOutcome::Unhandled;
        case ChromeCommand::FocusPrevious:
        case ChromeCommand::FocusNext:
        case ChromeCommand::FocusFirst:
        case ChromeCommand::FocusLast: {
            auto const focused = inTabs ? focusedTabIndex() : _focusedToolbarIndex;
            auto const moved =
                window::focusedIndexAfter(command, focused, inTabs ? count() : _toolbarItemCount);
            if (moved == focused)
                return ChromeKeyOutcome::Handled;
            if (inTabs)
                _focusedTab = tabIdAtRow(moved);
            else
                _focusedToolbarIndex = moved;
            emit chromeFocusChanged();
            return ChromeKeyOutcome::Handled;
        }
        case ChromeCommand::Activate:
            if (!inTabs)
                return ChromeKeyOutcome::Unhandled; // a toolbar item is pressed by the item itself
            // Leave first: the window gives the terminal the keyboard when the active tab changes, and only
            // while the chrome no longer holds it (a reorder or a background close keeps it).
            {
                auto const tab = focusedTabIndex();
                leaveChrome();
                activateTab(tab);
            }
            return ChromeKeyOutcome::Handled;
        case ChromeCommand::Close: closeTabAskingIfBusy(focusedTabIndex()); return ChromeKeyOutcome::Handled;
        case ChromeCommand::MoveLeft:
        case ChromeCommand::MoveRight: {
            auto const row = focusedTabIndex();
            auto const target = row + (command == ChromeCommand::MoveLeft ? -1 : 1);
            // The focus is on the tab, so it goes with it.
            if (row >= 0 && target >= 0 && target < count())
                moveTab(row, target);
            return ChromeKeyOutcome::Handled;
        }
        case ChromeCommand::Leave: leaveChrome(); return ChromeKeyOutcome::Handled;
        case ChromeCommand::CancelPending: _sidebar->cancelJump(); return ChromeKeyOutcome::Handled;
        case ChromeCommand::Collapse:
        case ChromeCommand::Expand:
        case ChromeCommand::Rename:
        case ChromeCommand::Filter:
        case ChromeCommand::ClearFilter:
        case ChromeCommand::OpenMenu:
        case ChromeCommand::OpenInNewWindow:
            return ChromeKeyOutcome::Unhandled; // the sidebar's, handled above
    }
    return ChromeKeyOutcome::Unhandled;
}

void WindowController::activateSidebarRow(int row)
{
    // What the row names is shown in the window, and what is shown is what the user types into next. A row
    // the tree does not have (an empty or filtered-out one) shows nothing, and the keyboard stays.
    if (_sidebar->activateRow(row) == window::sidebarrows::RowActivation::Shown)
        leaveChrome();
}

void WindowController::cancelSidebarJump()
{
    _sidebar->cancelJump();
}

int WindowController::activateSidebarFirstMatch(int mode)
{
    // As a row's activation, from the filter field, which may hold the keyboard without the chrome's hold
    // (a click opened it): a row of the window's own shown here hands the terminal the keyboard either way.
    auto const activation = _sidebar->activateFirstMatch(mode);
    if (activation == window::sidebarrows::RowActivation::Shown)
        focusActiveDisplay();
    return static_cast<int>(activation);
}

void WindowController::closeTabAskingIfBusy(int row)
{
    auto* tab = tabAtRow(row);
    if (tab == nullptr)
        return;

    auto activities = std::vector<window::PaneActivity> {};
    auto program = std::string {};
    tab->rootPane()->walkTree([&](vtworkspace::Pane& pane) {
        if (!pane.isLeaf())
            return;
        auto const* session = _manager.sessionForId(pane.session());
        auto const activity = session != nullptr ? session->paneActivity() : window::PaneActivity::Unknown;
        activities.push_back(activity);
        if (activity == window::PaneActivity::Running && program.empty())
            program = session->foregroundProcessName();
    });

    if (window::closeConfirmationFor(activities) == window::CloseConfirmation::None)
    {
        closeTabAtIndex(row);
        return;
    }
    auto* active = _manager.sessionForId(tab->activePane()->session());
    emit closeTabConfirmationRequested(
        tab->id().value, resolvedTabLabel(tab, active, row), QString::fromStdString(program));
}

void WindowController::confirmCloseTab(quint64 tab)
{
    if (auto const row = rowOfTab(vtworkspace::TabId { tab }); row >= 0)
        closeTabAtIndex(row);
}
// }}}

void WindowController::confirmCloseWorkspace(quint64 workspace)
{
    _manager.confirmCloseWorkspace(*this, workspace);
}

void WindowController::closeTabAtIndex(int index)
{
    _manager.closeTabAtIndex(_displayed, index);
}

void WindowController::closeOtherTabs(int index)
{
    _manager.closeOtherTabs(_displayed, index);
}

void WindowController::closeTabsToRight(int index)
{
    _manager.closeTabsToRight(_displayed, index);
}

QVariantList WindowController::tabColorPalette() const
{
    return _manager.tabColorPalette();
}

namespace
{
    /// Maps the two focus axes (tab-active, window-active) plus hover to a single tab visual state.
    [[nodiscard]] window::TabVisualState tabVisualStateFor(bool active,
                                                           bool hovered,
                                                           bool windowActive) noexcept
    {
        // The sidebar's coloured rows decide it the same way; the tab strip's tab is a row of one.
        return sidebarTabVisualState(active ? RowSelection::Selected : RowSelection::None,
                                     hovered ? RowPointer::Hovering : RowPointer::Away,
                                     windowActive ? WindowActivity::Active : WindowActivity::Inactive);
    }
} // namespace

QColor WindowController::tabBackgroundColor(QColor const& tabColor,
                                            QColor const& rowBackground,
                                            bool const active,
                                            bool const hovered,
                                            bool const windowActive) const
{
    auto const state = tabVisualStateFor(active, hovered, windowActive);
    return platform::toQColor(contour::window::tabBackgroundColor(
        platform::toRGBColor(tabColor), platform::toRGBColor(rowBackground), state));
}

QColor WindowController::tabTextColor(QColor const& tabBackground) const
{
    return platform::toQColor(window::contrastingTextColor(platform::toRGBColor(tabBackground)));
}

void WindowController::closeWindow()
{
    // Re-entry guard: the _osWindow->close() at the end fires QML's `onClosing`, which calls back into
    // closeWindow(). Run the teardown exactly once regardless of which door started the close (the user
    // clicking the window's close button -> onClosing -> here, OR a programmatic close of a window whose
    // last tab was dragged away -> here -> close() -> onClosing -> here again).
    if (_closing)
        return;
    _closing = true;

    abandonNodeDrag();
    rememberWindowPosition();
    // A placed window (the quick terminal) is opened where its opener puts it, so what it last was is no
    // one's business.
    if (windowRoleRow(_role).memory == PositionMemory::Remembered
        && _manager.app().config().rememberWindowPosition.value() && _lastWindowPosition
        && !_manager.app().config().configFile.empty())
        if (auto const saved = _manager.app().windowPositionStore().save(
                _manager.app().config().configFile.parent_path() / WindowPositionFileName,
                *_lastWindowPosition);
            !saved)
            errorLog()("Failed to save window position: {}", saved.error());

    // Tear down THIS OS window on real per-window identity (no _displayStates / QQuickWindow grouping).
    // Ordering matters: gather this window's sessions BEFORE removing the model window, remove the model
    // window (which fires tabClosed -> onTabClosed row removal), explicitly prune our own PaneProxy tree
    // (removeWindow does NOT fire activeTabChanged for the final index-0 tab, so the rebuild that would
    // prune the tree never runs — clear it here or _activeTabRootProxy keeps a cached Pane* into the
    // just-freed model tree), then terminate the gathered sessions (their sessionClosed -> removeSession
    // degrades to local registry cleanup because their tabs are already gone), and finally close the OS
    // window and ask the manager to drop this controller.
    // Every workspace the window owns ends with it, the hidden ones among them.
    std::vector<session::TerminalSession*> doomed;
    for (auto const workspace: _owned)
        std::ranges::copy(_manager.sessionsOfWindow(workspace), std::back_inserter(doomed));

    for (auto const workspace: _owned)
        _manager.model().removeWorkspace(workspace);

    // Prune our PaneProxy tree explicitly (see above): clear each cached Pane* first so any getter that
    // runs before deleteLater() takes effect sees no stale pointer, then drop the root.
    for (auto const& [id, proxy]: _paneProxies)
    {
        proxy->setPane(nullptr, vtworkspace::TabId {});
        proxy->deleteLater();
    }
    _paneProxies.clear();
    if (_activeTabRootProxy != nullptr)
    {
        _activeTabRootProxy = nullptr;
        emit activeTabRootPaneChanged();
    }

    // session::SessionEnd::Detach: closing a WINDOW is not ending its sessions. That only differs for a
    // session this process does not own — in attach mode the daemon keeps them running and the next
    // `contour client` shows them again, which is the whole point of daemon mode. Ending one is the
    // ClosePane/CloseTab action, not this.
    _manager.terminate(doomed, session::SessionEnd::Detach);

    // Close the OS window itself. When the user clicked the close button, the QQuickWindow is already
    // closing and this is a harmless no-op; when we got here programmatically (an emptied window after a
    // tab was dragged out), this is what actually removes the lingering window — otherwise its title bar
    // / tab strip stays on screen as a ghost. The re-entrant onClosing -> closeWindow() is absorbed by
    // the _closing guard above.
    // Before the close, not after: withdrawing the shadow needs a live connection and a live window
    // id, and close() takes both away. The destructor would otherwise be talking to a dead handle.
    _windowShadow.reset();

    if (_osWindow != nullptr)
        _osWindow->close();

    // Drop this controller from the manager registry (and, if it was the last window, the manager clears
    // its shared session registries). Must be last — it deleteLater()s this object.
    _manager.removeWindowController(_windowId);
}

bool WindowController::canCloseWindow() const noexcept
{
    // Per-window: the window may close only when THIS window has no remaining pane sessions. onTerminated
    // runs AFTER removeSession has erased the closing pane's session and collapsed its split, so an empty
    // session set for this window means that was its last pane; while any pane remains the split just
    // collapsed and the window stays open. Counting only THIS window's sessions (not all sessions) is what
    // lets the last pane of window A close A while window B still has sessions.
    return std::ranges::none_of(_owned, [this](vtworkspace::WorkspaceId workspace) {
        return !_manager.sessionsOfWindow(workspace).empty();
    });
}
// }}}

// {{{ Window-service reads
std::vector<TabBadgeKind> WindowController::tabBadgeKinds() const
{
    // Every owned workspace: a tab waiting in a hidden one still waits for this window's user.
    auto kinds = std::vector<TabBadgeKind> {};
    for (auto const workspace: _owned)
        if (auto const* win = _manager.model().workspace(workspace))
            for (auto const row: std::views::iota(0, win->tabCount()))
                if (auto const* tab = win->tabAt(row))
                    kinds.push_back(tabBadge(*tab).kind);
    return kinds;
}

session::TerminalSession* WindowController::activeSession() const noexcept
{
    if (auto* tab = activeModelTab())
        if (auto* active = tab->activePane())
            if (auto* session = _manager.sessionForId(active->session()))
                return session;
    return nullptr;
}

bool WindowController::titleBarVisible() const noexcept
{
    return _titleBarVisible;
}

void WindowController::seedTitleBarVisible(bool visible)
{
    // First-write-wins: the seed arrives from TerminalDisplay::setSession/handleWindowChanged on EVERY
    // session rebind (tab switch, split collapse), but only the first one carries the window's initial
    // profile value — later ones must not reset a runtime ToggleTitleBar.
    if (_titleBarSeeded)
        return;
    _titleBarSeeded = true;
    setTitleBarVisible(visible);
}

platform::WindowDecoration WindowController::decoration() const noexcept
{
    return _titleBarVisible ? platform::WindowDecoration::Server : platform::WindowDecoration::Client;
}

platform::FramePolicy WindowController::framePolicy() const noexcept
{
    return framePolicyFor(_manager.app().framePlatform(), decoration());
}

bool WindowController::needsFramelessHint() const noexcept
{
    return framePolicy().framelessHint == platform::FramelessHint::Apply;
}

int WindowController::roleFlags() const noexcept
{
    switch (windowRoleRow(_role).level)
    {
        case WindowLevel::Normal: return 0;
        // Candidate B of ruling S1: a tool window the Cocoa panel turns non-activating; frameless, as the
        // quick terminal draws its own rounded bottom corners.
        case WindowLevel::Panel: return static_cast<int>(Qt::Tool | Qt::FramelessWindowHint);
    }
    return 0;
}

bool WindowController::needsExpandedClientArea() const noexcept
{
    return framePolicy().expansion == platform::ClientAreaExpansion::QtHint;
}

bool WindowController::needsClientFrameAffordances() const noexcept
{
    return framePolicy().affordances == platform::FrameAffordances::Client;
}

qreal WindowController::nativeControlsInset() const noexcept
{
    // Only where the OS paints its controls over our chrome; elsewhere it has its own bar and costs
    // us nothing. The number itself is the adapter's, not ours -- see the declaration. In full screen too:
    // AppKit moves the traffic lights into the strip it reveals below the menu bar, and the standard buttons
    // still answer for their place there. Main.qml decides where they sit over the band: nowhere in full
    // screen, where the band rests below that strip (TitleBandGeometry::revealTop).
    if (_osWindow == nullptr || !_nativeFrame
        || framePolicy().controlPlacement != platform::ControlPlacement::OverChrome)
        return 0.0;
    return _nativeFrame->nativeControlsInset(*_osWindow);
}

void WindowController::setTitleBarVisible(bool visible)
{
    // Apply the native window-frame decoration unconditionally (not only on change) so a seed
    // re-asserts the frame on a freshly adopted window even when the value already matched. What
    // "apply" means is now per-OS and comes from the frame policy rather than from negating
    // `visible`: Linux goes genuinely frameless, but Windows KEEPS its frame (and zeroes it in
    // WM_NCCALCSIZE) and macOS keeps a decorated NSWindow, because on both the frameless hint is
    // exactly what costs the window its system shadow. This is the C++ counterpart of Main.qml's
    // `flags` binding, which reads the same policy through needsFramelessHint.
    if (_osWindow != nullptr)
    {
        auto const target = visible ? platform::WindowDecoration::Server : platform::WindowDecoration::Client;
        auto const policy = framePolicyFor(_manager.app().framePlatform(), target);
        // A panel stays frameless whatever the frame policy says: the role's flags are not the policy's to
        // undo.
        auto const framelessByRole = (roleFlags() & Qt::FramelessWindowHint) != 0;
        _osWindow->setFlag(Qt::FramelessWindowHint,
                           framelessByRole || policy.framelessHint == platform::FramelessHint::Apply);
        _nativeFrame->apply(*_osWindow, target);
    }

    if (_titleBarVisible == visible)
        return;
    // A decoration change makes the band's request a new one to this window. Leaving the full-size
    // content view, the default request takes back what the material set -- the toolbar, the appearance
    // -- so the native title bar is an ordinary one; nothing is applied under it after that.
    if (_appliedTitleBand && visible && _osWindow != nullptr)
    {
        // Best-effort: the native frame draws its own title bar whatever the material makes of this.
        if (auto const reset =
                _manager.app().titleBandMaterial().apply(*_osWindow, platform::TitleBandRequest {});
            !reset)
            display::displayLog()("Resetting the title band's material: {}.",
                                  platform::titleBandMaterialErrorName(reset.error()));
    }
    _appliedTitleBand.reset();
    _titleBarVisible = visible;
    emit titleBarVisibleChanged();
    refreshTitleBand();
    // The OS draws its own caption buttons on the server frame; on the kept client frame ours are handed
    // over.
    refreshCaptionAttachment();

    // Which decoration is showing decides whether we publish a shadow at all: with the native frame
    // the window manager draws its own, and a second would stack on it. If setFlag() above recreated
    // the platform window, the surface events have already dropped the stale attachment and this
    // rebuilds it against the new one.
    refreshWindowShadow();
}

void WindowController::toggleTitleBar()
{
    // One axis on every OS, macOS included: setTitleBarVisible() drives the NATIVE frame (the
    // FramelessWindowHint), and the custom QML TitleBar drops its own window controls in step so the
    // two sets never both appear. Window-scoped: a toggle from any pane flips the whole window and
    // survives pane-focus changes and tab switches.
    setTitleBarVisible(!_titleBarVisible);
}

int WindowController::tabBarPosition() const noexcept
{
    return static_cast<int>(_tabBarPosition);
}

int WindowController::tabBarVisibility() const noexcept
{
    return static_cast<int>(_tabBarVisibility);
}

bool WindowController::tabBarShouldShow() const noexcept
{
    return config::isTabBarShown(_tabBarVisibility, count());
}

void WindowController::setTabBarVisibility(config::TabBarVisibility visibility)
{
    _tabBarVisibilitySeeded = true;
    if (_tabBarVisibility == visibility)
        return;
    _tabBarVisibility = visibility;
    emit tabBarVisibilityChanged();
    // The mode is one of the two inputs to the resolved gate, so QML must re-evaluate it.
    emit tabBarShouldShowChanged();
}

void WindowController::setTabBarPosition(config::TabBarPosition position)
{
    _tabBarPositionSeeded = true;
    if (_tabBarPosition == position)
        return;
    _tabBarPosition = position;
    emit tabBarPositionChanged();
}

void WindowController::applyTabBarFromConfig(config::TabBarPosition position,
                                             config::TabBarVisibility visibility)
{
    // Deliberately bypasses the seed latches rather than reusing them: a reload is the one moment the
    // configured value must win over whatever this window is currently showing. Mark both as seeded so
    // a later session rebind still does not clobber what was just applied.
    _tabBarPositionSeeded = true;
    if (_tabBarPosition != position)
    {
        _tabBarPosition = position;
        emit tabBarPositionChanged();
    }

    _tabBarVisibilitySeeded = true;
    if (_tabBarVisibility != visibility)
    {
        _tabBarVisibility = visibility;
        emit tabBarVisibilityChanged();
        emit tabBarShouldShowChanged();
    }

    // window_shadow is read straight off the active profile rather than passed in, so a reload only
    // has to say "look again". Same reason the tab bar values above win over the current state.
    refreshWindowShadow();
}

void WindowController::applyTabPlacementFromConfig(config::TabPlacement placement)
{
    if (_tabPlacement == placement)
        return;
    _tabPlacement = placement;
    emit tabPlacementChanged();
    // The band's centre follows where the tabs live.
    refreshTitleBand();
}

void WindowController::seedTabBarPosition(config::TabBarPosition position)
{
    // First-write-wins, mirroring seedTitleBarVisible: the seed arrives on every session rebind, but
    // only the first (the window's initial configured value) takes effect.
    if (_tabBarPositionSeeded)
        return;
    _tabBarPositionSeeded = true;
    if (_tabBarPosition == position)
        return;
    _tabBarPosition = position;
    emit tabBarPositionChanged();
}

void WindowController::seedTabBarVisibility(config::TabBarVisibility visibility)
{
    // First-write-wins (see seedTabBarPosition).
    if (_tabBarVisibilitySeeded)
        return;
    _tabBarVisibilitySeeded = true;
    if (_tabBarVisibility == visibility)
        return;
    _tabBarVisibility = visibility;
    emit tabBarVisibilityChanged();
    // The visibility mode is one of the two inputs to the resolved gate; notify QML so a Never/Multiple
    // seed re-evaluates the tab strip's `visible` binding immediately (Always is the default, so a
    // window seeded to Always sees no change).
    emit tabBarShouldShowChanged();
}

bool WindowController::isMultimediaReady() const noexcept
{
    return _manager.isMultimediaReady();
}
// }}}

void WindowController::focusDisplay(display::TerminalDisplay* display)
{
    // No per-display state bridging: the window services (titleBarVisible & friends) are controller-owned
    // window state now, so they neither change nor need re-notifying when the focused pane changes.
    _activeDisplay = display;

    // Adopt this display's OS window the first time one focuses in, so the manager can later route a
    // focus/close for that window to this controller (ownsOSWindow). (bindWindow() normally already did
    // this at spawn; this covers displays re-homed across windows.)
    if (display != nullptr && display->window() != nullptr)
        adoptOsWindow(display->window());
}

void WindowController::adoptOsWindow(QQuickWindow* window)
{
    _osWindow = window;
    connect(window, &QObject::destroyed, this, &WindowController::dropWindowHelpers, Qt::UniqueConnection);
}

void WindowController::dropWindowHelpers()
{
    // Any window adopted, not only the current one: a helper may have been built from a window this
    // controller adopted before, and is of no use to another. By now the shadow is normally gone already,
    // dropped as the platform window was (QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed).
    _windowShadow.reset();
    _resizeGrid.reset();
    _appliedTitleBand.reset();
}

// {{{ Window-geometry authority
void WindowController::bindWindow(QQuickWindow* osWindow)
{
    if (osWindow == nullptr)
        return;

    adoptOsWindow(osWindow);
    _manager.bindTaskbarWindow(_windowId, *osWindow);

    _resizeGrid = platform::makeWindowResizeGrid(
        *osWindow,
        [this] { return rowResizeGrid(); },
        [this](platform::WindowMoveResizePhase phase) {
            _nativeMoveResizePhase = phase;
            display::displayLog()("Native move/resize {}.",
                                  phase == platform::WindowMoveResizePhase::Active ? "started" : "ended");
            if (phase == platform::WindowMoveResizePhase::Idle && _pendingScalePage)
                platform::postToObject(this, [this] { settlePendingWindowScaleChange(); });
        });

    // Still unexposed, so the scene graph has not chosen a graphics device yet.
    _manager.app().applyGraphicsDevice(*osWindow);

    // Assign the pre-show target screen — the DPR predictor for the headless cell metrics. Order:
    // the spawning window's screen (staged by ContourGuiApp::newWindow), else the remembered monitor,
    // else the screen under the cursor (not globally meaningful on Wayland), else Qt's default.
    auto* target = _manager.app().takePendingSpawnScreen();
    auto const monitors = QGuiApplication::screens();
    if (target == nullptr && _initialPosition && _initialPosition->monitor >= 0
        && _initialPosition->monitor < monitors.size())
        target = monitors[_initialPosition->monitor];
    if (target == nullptr && QGuiApplication::platformName() != QStringLiteral("wayland"))
        target = QGuiApplication::screenAt(QCursor::pos());
    if (target != nullptr)
        osWindow->setScreen(target);

    connect(
        osWindow, &QWindow::xChanged, this, &WindowController::rememberWindowPosition, Qt::UniqueConnection);
    connect(
        osWindow, &QWindow::yChanged, this, &WindowController::rememberWindowPosition, Qt::UniqueConnection);

    // Scale-settlement hooks: QEvent::DevicePixelRatioChange is the only reliable per-window DPR
    // signal (it is how a late Wayland fractional scale or a KDE integer->fractional correction
    // arrives); screenChanged covers mixed-DPR monitor moves.
    osWindow->installEventFilter(this);
    connect(osWindow,
            &QWindow::screenChanged,
            this,
            &WindowController::onWindowScaleMaybeChanged,
            Qt::UniqueConnection);

    // The band is measured again wherever the native title bar may have moved: another screen, and -- on
    // macOS, where Qt::ExpandedClientAreaHint reports the title bar as the safe area -- a new safe area
    // (the toolbar attached, full screen). QWindow::safeAreaMarginsChanged is Qt 6.9's, which macOS builds
    // require; elsewhere an older Qt is still supported and the band measures nothing native anyway.
    connect(
        osWindow, &QWindow::screenChanged, this, &WindowController::refreshTitleBand, Qt::UniqueConnection);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    connect(osWindow,
            &QWindow::safeAreaMarginsChanged,
            this,
            &WindowController::refreshTitleBand,
            Qt::UniqueConnection);
#endif

    // OS window activation (alt-tab, clicking another application) moves terminal focus, so a shell
    // running under DECSET 1004 is told the window went away. Item-level Qt focus events usually cover
    // this, but not for a window whose panes hold no focused display -- and the manager, not Qt, is the
    // focus authority. A member slot, not a lambda: Qt::UniqueConnection only applies to member
    // functions, and bindWindow may run more than once for the same window.
    connect(osWindow,
            &QWindow::activeChanged,
            this,
            &WindowController::onOSWindowActiveChanged,
            Qt::UniqueConnection);

    // A maximize the window manager drives — its own keybinding, a double click on the native frame —
    // reaches none of the presentation entry points, so the shadow is re-decided from here too.
    connect(osWindow,
            &QWindow::visibilityChanged,
            this,
            &WindowController::onWindowVisibilityChanged,
            Qt::UniqueConnection);

    // A restore puts the focused pane back in front of the user without moving focus.
    connect(osWindow,
            &QWindow::windowStateChanged,
            this,
            &WindowController::onWindowStateChanged,
            Qt::UniqueConnection);

    // Publishes the band's request now, so Main.qml's `flags` carry its hints before the first frame; with no
    // platform window yet, nothing is applied until the first expose.
    refreshTitleBand();
    refreshCaptionAttachment();
}

void WindowController::setCaptionButtonRect(
    QObject* owner, int kind, qreal x, qreal y, qreal width, qreal height)
{
    if (kind < 0 || std::cmp_greater_equal(kind, _captionLayout.buttons.size()))
        return;
    _captionLayout.buttons[static_cast<size_t>(kind)] =
        platform::LogicalRect { .x = x, .y = y, .width = width, .height = height };
    _captionOwners[static_cast<size_t>(kind)] = owner;
}

void WindowController::clearCaptionButtonRect(QObject* owner, int kind)
{
    if (kind < 0 || std::cmp_greater_equal(kind, _captionLayout.buttons.size()))
        return;
    if (_captionOwners[static_cast<size_t>(kind)] != owner)
        return;
    _captionLayout.buttons[static_cast<size_t>(kind)].reset();
    _captionOwners[static_cast<size_t>(kind)] = nullptr;
}

platform::CaptionBinding WindowController::captionBinding()
{
    return platform::CaptionBinding {
        // Logical throughout: the rectangles are the scene's, and the adapter converts the message's
        // physical point with the window's current ratio, so a scale change moves nothing here. The
        // resize border is ResizeBorder.qml's, a constant of the window geometry.
        .layout =
            [this] {
                auto layout = _captionLayout;
                layout.windowWidth = _osWindow != nullptr ? _osWindow->width() : 0;
                layout.resizeBorder = geometry::ResizeBorderThickness;
                return layout;
            },
        .visual = [this](platform::CaptionButtonVisual visual) { setNativeMaximizeVisual(visual); },
        // The same show-mode protocol the QML button goes through.
        .toggleMaximize = [this] { toggleMaximized(); },
    };
}

void WindowController::refreshCaptionAttachment()
{
    QWindow* const wanted =
        _osWindow != nullptr && framePolicy().shadow == platform::FrameShadowStrategy::NativeFrameKept
            ? _osWindow.data()
            : nullptr;
    if (_captionWindow.data() == wanted)
        return;
    detachCaption();
    if (wanted == nullptr)
        return;
    _captionWindow = wanted;
    _manager.app().captionButtons().attach(*wanted, captionBinding());
}

void WindowController::detachCaption()
{
    auto* const window = _captionWindow.data();
    if (window == nullptr)
        return;
    _captionWindow.clear();
    _manager.app().captionButtons().detach(*window);
    // Nothing drives the button any more, so it rests.
    setNativeMaximizeVisual(platform::CaptionButtonVisual::Rest);
}

void WindowController::setNativeMaximizeVisual(platform::CaptionButtonVisual visual)
{
    if (visual == _nativeMaximizeVisual)
        return;
    _nativeMaximizeVisual = visual;
    emit nativeMaximizeVisualChanged();
}

int WindowController::windowCornerRadius() const
{
    auto const presentation = _osWindow != nullptr ? platform::presentationFor(_osWindow->visibility())
                                                   : platform::WindowPresentation::Windowed;
    return platform::windowCornerRadius(_manager.app().windowRadius(), presentation, decoration());
}

void WindowController::refreshWindowCornerRadius()
{
    auto const radius = windowCornerRadius();
    if (_publishedCornerRadius == radius)
        return;
    _publishedCornerRadius = radius;
    emit windowCornerRadiusChanged();
}

void WindowController::refreshWindowShadow()
{
    // The corners share the shadow's inputs; decided first, since they need no platform window.
    refreshWindowCornerRadius();

    if (_osWindow == nullptr)
        return;

    if (!_windowShadow)
        _windowShadow =
            std::make_unique<platform::WindowShadowController>(platform::makeWindowShadow(*_osWindow));

    auto const* session = activeSession();
    // Before the first session attaches there is no profile to read; the ConfigEntry default is the
    // same value the profile would carry, so a window shown that early still gets its shadow.
    // The profile's own default, not a restated enumerator: a literal here would be a second place
    // to edit the day config::TerminalProfile's default changes, and it would drift silently.
    auto const size = session != nullptr ? session->profile().windowShadow.value()
                                         : config::TerminalProfile {}.windowShadow.value();

    _windowShadow->refresh(platform::presentationFor(_osWindow->visibility()), decoration(), size);
}

void WindowController::onWindowVisibilityChanged()
{
    // The window's presentation is READ from it (@see platform::presentationFor) rather than
    // mirrored into a member here, so this handler only has to say "look again".
    refreshWindowShadow();
    _manager.app().refreshWindowAttention();
    refreshSidebarPresence();
}

void WindowController::onWindowStateChanged()
{
    _manager.windowStateChanged(_displayed);
    _manager.app().refreshWindowAttention();
    // Full screen rests the band elsewhere, and moves the traffic lights into AppKit's revealed strip.
    refreshTitleBand();
    emit nativeControlsInsetChanged();
}

Qt::ColorScheme WindowController::effectiveColorScheme() const
{
    return _manager.app().effectiveColorScheme();
}

bool WindowController::dressesTitleBand() const noexcept
{
    // A material a compositor draws (KWin's blur) needs no title bar of the OS's; the others need a frame
    // that keeps one.
    return _manager.app().titleBandMaterial().host() == platform::BandMaterialHost::Compositor
           || platform::hostsTitleBandMaterial(framePolicy().shadow);
}

QString WindowController::toastHost(QString const& band,
                                    QString const& edge,
                                    int bandHeight,
                                    int toastHeight) const
{
    auto const* const session = activeSession();
    return QString::fromUtf8(placeToastNamed(
        band.toStdString(),
        edge.toStdString(),
        bandHeight,
        toastHeight,
        session != nullptr ? session->cursorLine() : 0,
        session != nullptr && session->paneFooter() != PaneFooterKind::None ? PaneFooter::Shown
                                                                            : PaneFooter::Hidden));
}

TitleBand WindowController::titleBand() const
{
    auto const& app = _manager.app();
    return app.titleBandOf(TitleBandInputs {
        .frame = _titleBarVisible ? WindowFrame::NativeFrame : WindowFrame::ClientBand,
        .mode = windowMode(),
        .strip = tabBarShouldShow() ? TabStripGate::Shown : TabStripGate::Hidden,
        .position = _tabBarPosition,
        .notice = hostNoticeOf(hostChipPresence(_manager.chromeLabelOf(_displayed)),
                               hostChipStateOf(_manager.hostConnection(_displayed))),
        .placement = _tabPlacement,
        .sidebar = _sidebarVisibility,
    });
}

TitleBandSurface WindowController::titleBandSurface() const
{
    auto const centre = titleBand().centre;
    auto const tokens = _manager.app().titleBandTokens(centre);
    // Nothing draws a material behind the band on a frame that hosts none, nor after it failed (R-g).
    auto const hosted = dressesTitleBand() && _bandMaterialHealth == platform::BandMaterialHealth::Working;
    return resolveTitleBandSurface(TitleBandSurfaceInputs {
        .style = tokens.style,
        .material = hosted ? tokens.material : config::opaqueMaterialOf(tokens.material),
        .frame = _titleBarVisible ? WindowFrame::NativeFrame : WindowFrame::ClientBand,
        .mode = windowMode(),
        .centre = centre,
        .density = tokens.density,
    });
}

platform::TitleBandRequest WindowController::titleBandRequest() const
{
    auto const surface = titleBandSurface();
    return platform::TitleBandRequest { .backdrop = surface.backdrop,
                                        .kind = surface.kind,
                                        .growth = surface.growth,
                                        .scheme = effectiveColorScheme(),
                                        .height = titleBandGeometry().height,
                                        .tabs = surface.tabs,
                                        // Only for tabs the material draws: shapes of painted tabs would
                                        // re-apply the band on every tab move for nothing.
                                        .tabShapes = surface.tabs == config::TabSurface::Glass
                                                         ? _tabGlassShapes
                                                         : std::vector<platform::TabGlassShape> {} };
}

WindowMode WindowController::windowMode() const noexcept
{
    return _osWindow != nullptr && _osWindow->windowStates().testFlag(Qt::WindowFullScreen)
               ? WindowMode::FullScreen
               : WindowMode::Windowed;
}

TitleBandGeometry WindowController::titleBandGeometry() const
{
    // Only the full-size content view has a native title bar under the band to make room for.
    auto const native = _osWindow != nullptr && dressesTitleBand()
                            ? _manager.app().titleBandMaterial().metrics(*_osWindow)
                            : platform::NativeTitleBarMetrics {};
    return resolveTitleBandGeometry(TitleBandGeometryInputs {
        .tokens = _manager.app().titleBandTokens(titleBand().centre),
        .mode = windowMode(),
        .devicePixelRatio = _osWindow != nullptr ? _osWindow->devicePixelRatio() : 1.0,
        .nativeHeight = native.height,
        .fullScreenTop = native.fullScreenTop,
    });
}

void WindowController::refreshTitleBand()
{
    // A chrome-row change (refreshChromeDependents) reaches the window here: the row's radius may differ, and
    // the band's centre, which decides where the location chip shows.
    refreshWindowCornerRadius();
    refreshChip();

    if (_osWindow == nullptr)
        return;

    auto const request = titleBandRequest();
    // Applied only to a platform window that exists: the material leaves one without a handle alone, and
    // recording such a request as applied would skip the first real apply at expose.
    if (dressesTitleBand() && _osWindow->handle() != nullptr && request != _appliedTitleBand)
    {
        auto const growthChanged = !_appliedTitleBand || _appliedTitleBand->growth != request.growth;
        // Recorded before the apply: attaching the toolbar changes Qt's safe area, and Qt may report that
        // (safeAreaMarginsChanged -> here) before apply() returns; the nested refresh must find it applied.
        _appliedTitleBand = request;
        if (auto const applied = _manager.app().titleBandMaterial().apply(*_osWindow, request); !applied)
        {
            display::displayLog()("The title band's material failed ({}); this window paints a solid band.",
                                  platform::titleBandMaterialErrorName(applied.error()));
            // Once: the window asks again for the opaque band, which it keeps for its lifetime (R-g).
            if (_bandMaterialHealth == platform::BandMaterialHealth::Working)
            {
                _bandMaterialHealth = platform::BandMaterialHealth::Failed;
                _appliedTitleBand.reset();
                refreshTitleBand();
                return;
            }
        }
        // The toolbar moves the traffic lights (78 -> 84 pt, spike-decisions.md §D2), and Minimal's bare band
        // detaching it moves them back: the band's leading slot reads the inset again.
        if (growthChanged)
            emit nativeControlsInsetChanged();
    }

    // Measured after the apply: the title bar reaches its grown height only once the toolbar exists.
    auto const geometry = titleBandGeometry();
    auto const fill = titleBandFill();
    if (geometry == _titleBandGeometry && request == _publishedTitleBand && fill == _publishedTitleBandFill)
        return;
    _titleBandGeometry = geometry;
    _publishedTitleBand = request;
    _publishedTitleBandFill = fill;
    emit titleBandChanged();
}

bool WindowController::tabsAreGlass() const
{
    return titleBandSurface().tabs == config::TabSurface::Glass;
}

void WindowController::setTabGlassShapes(QVariantList const& shapes)
{
    auto next = tabGlassShapesOf(shapes);
    if (next == _tabGlassShapes)
        return;
    _tabGlassShapes = std::move(next);
    refreshTitleBand();
}

bool WindowController::clearsTitleBarBackground() const noexcept
{
    return needsExpandedClientArea() && _publishedTitleBand
           && _publishedTitleBand->backdrop != config::BandBackdrop::NativeMaterial;
}

void WindowController::onOSWindowActiveChanged()
{
    // Read the window that RAISED the signal, not _osWindow: focusDisplay() re-points _osWindow for a
    // display re-homed across windows, so the member and the event's subject can diverge.
    auto const* osWindow = qobject_cast<QWindow*>(sender());
    if (osWindow == nullptr)
        return;

    refreshSidebarPresence();
    if (osWindow->isActive())
        _manager.setFocusedWindow(_displayed);
    else
    {
        _manager.clearFocusedWindow(_displayed);
        // The release of a modifier held while the window lost focus goes to another window.
        _heldModifier.modifierReleased();
        refreshHeaderReveal();
    }
}

void WindowController::followHeldModifier(QEvent const& event)
{
    switch (event.type())
    {
        case QEvent::KeyPress: {
            auto const& key = static_cast<QKeyEvent const&>(event);
            if (key.isAutoRepeat())
                return;
            // The modifier's own press carries its modifier, so "alone" is "nothing else held".
            if (key.key() == Qt::Key_Alt && (key.modifiers() & ~Qt::AltModifier) == Qt::NoModifier)
                _heldModifier.modifierPressed(_clock.now());
            else
                _heldModifier.otherInput();
            break;
        }
        case QEvent::KeyRelease: {
            auto const& key = static_cast<QKeyEvent const&>(event);
            if (key.isAutoRepeat() || key.key() != Qt::Key_Alt)
                return;
            _heldModifier.modifierReleased();
            break;
        }
        // A click on a revealed header's button must reach it, so a press hides nothing already shown.
        case QEvent::MouseButtonPress: _heldModifier.pointerPressed(_clock.now()); break;
        // Alt+wheel is a gesture of its own (a scroll, a zoom), not a hold.
        case QEvent::Wheel: _heldModifier.otherInput(); break;
        default: return;
    }
    refreshHeaderReveal();
}

void WindowController::refreshHeaderReveal()
{
    auto const now = _clock.now();
    auto const reveal = _heldModifier.at(now);
    if (auto const due = _heldModifier.dueAt(); due && reveal == HeaderReveal::None)
        _headerRevealTimer.start(std::chrono::ceil<std::chrono::milliseconds>(*due - now));
    else
        _headerRevealTimer.stop();

    if (reveal == _headerReveal)
        return;
    _headerReveal = reveal;
    emit headerRevealChanged();
    // A header the reveal shows names its program at once.
    refreshHeaderFollowers();
}

void WindowController::rememberWindowPosition()
{
    if (!_manager.app().config().rememberWindowPosition.value() || _osWindow == nullptr
        || !_osWindow->isVisible() || _osWindow->windowState() != Qt::WindowNoState
        || QGuiApplication::platformName() == QStringLiteral("wayland"))
        return;
    if (auto* screen = _osWindow->screen())
    {
        auto const monitor = QGuiApplication::screens().indexOf(screen);
        if (monitor >= 0)
            _lastWindowPosition =
                WindowPosition { .position = _osWindow->position() - screen->availableGeometry().topLeft(),
                                 .monitor = static_cast<int>(monitor) };
    }
}

void WindowController::restoreWindowPosition()
{
    // A position this window was opened at -- where a dragged pane was dropped -- is placed whatever is
    // remembered; a remembered one is only loaded while positions are remembered.
    if ((!_manager.app().config().rememberWindowPosition.value() && !_initialPosition) || _osWindow == nullptr
        || QGuiApplication::platformName() == QStringLiteral("wayland"))
        return;

    // The configured client size and target screen are settled before this call. Realize the
    // still-hidden window now, so its actual native frame participates in the clamp, without
    // mapping a normal window before a maximized/fullscreen startup.
    if (_initialPosition)
        if (auto const* screen = _osWindow->screen())
            // setScreen() alone does not move a window within a virtual desktop. Establish the
            // saved monitor's desktop position before native creation chooses a monitor/DPI.
            _osWindow->setPosition(reachableWindowPosition(
                _initialPosition->position, _osWindow->size(), screen->availableGeometry()));
    _osWindow->create();
    _nativeFrame->apply(*_osWindow, decoration());
    if (auto* screen = _osWindow->screen())
    {
        auto const available = screen->availableGeometry();
        auto const requested =
            _initialPosition ? _initialPosition->position : _osWindow->position() - available.topLeft();
        auto const position =
            reachableWindowPosition(requested, _osWindow->size(), available, _osWindow->frameMargins());
        _osWindow->setPosition(position);
        _lastWindowPosition =
            WindowPosition { .position = position - available.topLeft(),
                             .monitor = static_cast<int>(QGuiApplication::screens().indexOf(screen)) };

        // Seed persistence even when the first map is maximized/fullscreen. Keep the normal
        // placement until its first expose, since an X11 window manager may add its frame only
        // after mapping; re-clamp then with the settled margins.
        _initialPosition = _lastWindowPosition;
        if (_osWindow->isVisible() && _osWindow->windowState() == Qt::WindowNoState)
            _initialPosition.reset();
    }
}

void WindowController::showInitial()
{
    if (_osWindow == nullptr)
        return;

    auto* session = activeSession();
    auto* display = session != nullptr ? session->display() : nullptr;

    if (display == nullptr || !display->hasSession())
    {
        // Never leave the user windowless: map at whatever size the window has.
        display::displayLog()("showInitial: no display metrics available; showing at default size.");
        restoreWindowPosition();
        _osWindow->show();
        rememberWindowPosition();
        return;
    }

    // Size the still-unmapped window from the REAL cell metrics (headless FreeType math, done during
    // session attach) at the target screen's resolved scale, so the first map is the final geometry.
    auto const scale = display->devicePixelRatio();
    auto const marginsDevice =
        geometry::scaled(session::toGeometryMargins(session->profile().margins.value()), scale);
    auto const totalPage = session->terminal().totalPageSize();
    auto size = geometry::windowSizeForPage(
        totalPage,
        display->cellSize(),
        marginsDevice,
        scale,
        chrome(),
        session::configuredGutterWidth(
            session->config(), display->cellSize(), scale, session->gutterChrome()));

    if (auto const grid = rowResizeGrid())
        size.height = geometry::snapLogicalHeightToRows(size.height, scale, *grid);

    display::displayLog()("Initial window size {}x{} (page {}, cell {}, scale {}, chrome {}).",
                          size.width,
                          size.height,
                          totalPage,
                          display->cellSize(),
                          scale,
                          _chromeHeight);
    _osWindow->resize(size.width, size.height);
    restoreWindowPosition();
    _lastAppliedScale = scale;

    // First map lands directly in the profile's window state (no post-map normal->maximized jump).
    if (session->profile().fullscreen.value())
        setWindowFullScreen(*display);
    else if (session->profile().maximized.value())
        setWindowMaximized(*display);
    else
        setWindowNormal(*display);
    rememberWindowPosition();
}

bool WindowController::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == _osWindow)
    {
        switch (event->type())
        {
            case QEvent::DevicePixelRatioChange:
                // Measured first: the scale handler may return early (no session, an unchanged scale).
                refreshTitleBand();
                onWindowScaleMaybeChanged();
                break;

            case QEvent::PlatformSurface:
                // The shadow attachment holds the platform window's identity — an X11 window id, or a
                // wl_surface — and toggling Qt::FramelessWindowHint destroys and recreates it. Drop the
                // attachment while that identity is still valid to withdraw through; leaving it would
                // publish the next shadow against a dead handle. Expose below rebuilds it.
                if (static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType()
                    == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
                {
                    _windowShadow.reset();
                    // The next platform window wears nothing yet: its first expose dresses it again.
                    _appliedTitleBand.reset();
                    // Nor answers for its caption buttons: the adapter looks a window up by its handle.
                    detachCaption();
                }
                break;

            case QEvent::Expose:
                // The one point where the platform window is guaranteed to exist. Both of these are
                // cheap to repeat, and both NEED this: the frame adapter refuses to realize a window
                // that has no handle yet (it must not disturb the pre-show sizing), and the shadow
                // attachment has to be rebuilt whenever the platform window was recreated.
                _nativeFrame->apply(*_osWindow, decoration());
                if (_osWindow->windowState() == Qt::WindowNoState)
                {
                    if (_initialPosition)
                    {
                        // Re-clamp the current normal geometry: a move before the first expose
                        // must not be undone by replaying the saved startup coordinates.
                        _initialPosition.reset();
                        restoreWindowPosition();
                    }
                    platform::applyRowResizeHints(*_osWindow, rowResizeGrid());
                }
                refreshWindowShadow();
                refreshCaptionAttachment();
                // After the frame, so the material's settings win; before the inset's emit, which the
                // toolbar it may attach moves.
                refreshTitleBand();
                // The OS's own window controls exist only once the window is realized, so the inset
                // measured from them is only answerable now -- long after titleBarVisibleChanged,
                // which the other frame gates ride on, has been and gone.
                emit nativeControlsInsetChanged();
                // The state change of a restore comes before the platform exposes the surface, so the
                // running times were decided while it was still hidden; decide them again now.
                _manager.windowExposed(_displayed);
                refreshSidebarPresence();
                break;

            case QEvent::ApplicationPaletteChange:
                // Every chrome recolor lands here -- applyGuiTheme() forces the palette on a reload and
                // on an OSC 11 that crosses the light/dark threshold, and the OS's own theme switch
                // regenerates it -- so the frame re-reads the scheme it tints the OS border for. Cheap:
                // the adapter only touches what the new scheme actually changed.
                _nativeFrame->apply(*_osWindow, decoration());
                // The band's appearance follows the scheme the palette now carries.
                refreshTitleBand();
                break;

            case QEvent::KeyPress:
            case QEvent::KeyRelease:
            case QEvent::MouseButtonPress:
            case QEvent::Wheel: followHeldModifier(*event); break;

            // Seen by the window before any of its drop areas, whichever of them takes the drag: where a
            // drag no window took ended may have to be read from these (DragEndProbe).
            case QEvent::DragEnter:
                // A drag of another process is resolved afresh as it enters (@see resolveNodeDrag).
                _manager.forgetHoveredDrag();
                [[fallthrough]];
            case QEvent::DragMove:
            case QEvent::Drop:
                _manager.app().dragEndProbe().noteDragOver(*_osWindow,
                                                           static_cast<QDropEvent*>(event)->position());
                break;
            case QEvent::DragLeave: _manager.app().dragEndProbe().noteDragLeft(*_osWindow); break;

            default: break;
        }
    }
    return QAbstractListModel::eventFilter(watched, event);
}

void WindowController::onWindowScaleMaybeChanged()
{
    auto* session = activeSession();
    auto* display = session != nullptr ? session->display() : nullptr;
    if (display == nullptr || !display->hasSession())
        return;

    auto const newScale = display->devicePixelRatio();
    if (newScale == _lastAppliedScale)
        return; // idempotence latch: absorbs signal storms and self-induced echoes
    _lastAppliedScale = newScale;

    auto const pageBefore = session->terminal().totalPageSize();
    display::displayLog()("Content scale settled to {} (page {}).", newScale, pageBefore);

    // A settled scale means the window is about to be resized to match. Where the OS derives the
    // window's shadow from its alpha and recomputes it lazily -- AppKit does -- that leaves the
    // previous outline behind, so it is re-asserted here rather than per resize frame: this handler
    // already carries the latch that makes it fire once per settlement.
    if (_osWindow != nullptr && _nativeFrame)
        _nativeFrame->invalidateShadow(*_osWindow);

    // New scale => new font DPI => new cell size; this reflows the grid in place (unconditionally
    // correct: the grid always fits the item) and guarantees cellSize() is fresh even when the scale
    // settles before the first frame (no render target yet) — the corrective resize below must not
    // compute from stale metrics.
    display->applyContentScaleChange();

    // Grid-preserving settlement: ONE corrective window resize restoring the page at the new cell
    // size — cells scale uniformly across all panes of the window, so fixed split ratios preserve
    // every pane's grid. Skipped while our own content-driven resize is in flight (a window
    // straddling mixed-DPR monitors could otherwise answer its own resize forever) and in
    // fullscreen/maximized (never resize those; the reflow stands).
    if (_inContentDrivenResize)
        return;
    if (_osWindow == nullptr || _osWindow->visibility() != QQuickWindow::Visibility::Windowed
        || _pendingScalePage)
        return;

    // Qt announces the screen synchronously inside WM_DPICHANGED, before applying the suggested
    // native rectangle. A resize here would be overwritten by that rectangle. Keep the first page
    // across coalesced scale notifications and correct only after native processing has returned.
    _pendingScalePage = PendingScalePage { .page = pageBefore, .sessionId = session->id() };
    platform::postToObject(this, [this] { settlePendingWindowScaleChange(); });
}

void WindowController::settlePendingWindowScaleChange()
{
    // Queued Qt calls can run inside Windows' nested move loop. Keep the original page until
    // WM_EXITSIZEMOVE: otherwise the next native proposal overwrites our corrective resize.
    if (_nativeMoveResizePhase == platform::WindowMoveResizePhase::Active)
        return;
    auto const pending = std::exchange(_pendingScalePage, std::nullopt);
    auto* session = activeSession();
    auto* display = session != nullptr ? session->display() : nullptr;
    if (!pending || session == nullptr || session->id() != pending->sessionId || display == nullptr
        || !display->hasSession() || _osWindow == nullptr
        || _osWindow->visibility() != QQuickWindow::Visibility::Windowed || _inContentDrivenResize)
        return;
    display->applyContentScaleChange();
    resizeWindowForPage(*display, pending->page);
}

QQuickWindow* WindowController::osWindowFor(session::DisplaySurface& requester) noexcept
{
    auto* requesterWindow = requester.window();
    if (_osWindow == nullptr && requesterWindow != nullptr)
        adoptOsWindow(requesterWindow);
    return requesterWindow != nullptr ? requesterWindow : _osWindow.data();
}

void WindowController::setChromeHeight(int height)
{
    if (_chromeHeight == height)
        return;
    _chromeHeight = height;
    emit chromeHeightChanged();
    if (_activeDisplay != nullptr)
        updateSizeHintsFor(*_activeDisplay, HintApplyMode::RespectWindowState);
}

void WindowController::setBandWidths(QVariantMap const& parts, int placement)
{
    auto const minimum = bandMinimumWidthOfParts(parts);
    auto const bandPlacement = bandPlacementFromInt(placement).value_or(BandPlacement::FullWidth);
    if (_bandMinimumWidth == minimum && _bandPlacement == bandPlacement)
        return;
    _bandMinimumWidth = minimum;
    _bandPlacement = bandPlacement;
    if (_activeDisplay != nullptr)
        updateSizeHintsFor(*_activeDisplay, HintApplyMode::RespectWindowState);
}

int WindowController::sidebarWidth() const
{
    auto const metrics = _manager.app().sidebarMetrics();
    return geometry::sidebarWidthPixels(_sidebarVisibility, _sidebarUnits, metrics.tokens, metrics.scale);
}

void WindowController::restoreSidebar()
{
    auto& app = _manager.app();
    auto const& config = app.config();
    auto const metrics = app.sidebarMetrics();
    _sidebarVisibility = config.sidebar.value().visibility;
    _tabPlacement = config.tabPlacement.value();
    _sidebarTabColorStyle = config.sidebar.value().tabColor;
    _sidebarWorkspaceColorStyle = config.sidebar.value().workspaceColor;
    _sidebarRowSpacing = config.sidebar.value().rowSpacing;
    _sidebarUnits = config.sidebar.value().width.value_or(metrics.tokens.width);

    // What the user last chose wins over the configured defaults.
    if (auto const state = app.guiState()->load(); state && state->sidebar)
    {
        auto const& prefs = *state->sidebar;
        _sidebarVisibility = prefs.visibility;
        if (auto const remembered = geometry::rememberedSidebarUnits(prefs, metrics.scale.unit))
            _sidebarUnits = *remembered;
    }
    _sidebarUnits = geometry::clampSidebarUnits(_sidebarUnits, metrics.tokens);
}

void WindowController::rememberSidebar()
{
    auto const metrics = _manager.app().sidebarMetrics();
    auto const visibility = _sidebarVisibility;
    auto const units = _sidebarUnits;
    if (auto const saved = _manager.app().guiState()->update([&](config::GuiState& state) {
            auto prefs = state.sidebar.value_or(config::SidebarPrefs {});
            prefs.visibility = visibility;
            geometry::rememberSidebarUnits(prefs, metrics.scale.unit, units);
            state.sidebar = prefs;
        });
        !saved)
        errorLog()("Could not remember the sidebar: {}.", config::describe(saved.error()));
}

void WindowController::setSidebarWidth(int width)
{
    auto const metrics = _manager.app().sidebarMetrics();
    auto const units = geometry::sidebarUnitsOf(width, metrics.tokens, metrics.scale);
    if (units == _sidebarUnits)
        return;
    _sidebarUnits = units;
    rememberSidebar();
    emit sidebarWidthChanged();
}

void WindowController::openSidebarFilter()
{
    // The field lives in the sidebar: shown first, so the sidebar is there to take the request.
    if (_sidebarVisibility != config::SidebarVisibility::Shown)
        toggleSidebar();
    emit sidebarFilterRequested();
}

void WindowController::toggleSidebarNeedsMe()
{
    // A hidden sidebar is shown, narrowed: asked from out of sight, the action asks for what needs the user,
    // not for the other half of a toggle nobody saw.
    if (_sidebarVisibility != config::SidebarVisibility::Shown)
    {
        toggleSidebar();
        _sidebar->setScope(config::SidebarScope::NeedsMe);
        return;
    }
    _sidebar->setScope(window::toggledScope(_sidebar->scope()));
}

void WindowController::toggleSidebar()
{
    _sidebarVisibility = _sidebarVisibility == config::SidebarVisibility::Shown
                             ? config::SidebarVisibility::Hidden
                             : config::SidebarVisibility::Shown;
    rememberSidebar();
    refreshSidebarPresence();
    if (!window::isPresent(_chromeArea, currentChromePresence()))
        leaveChrome(); // a hidden sidebar cannot hold the keyboard
    emit sidebarVisibilityChanged();
    // Hiding takes the width away and showing gives it back: Main.qml's `sidebarWidth` binding follows.
    emit sidebarWidthChanged();
}

void WindowController::focusSidebar()
{
    if (_sidebarVisibility != config::SidebarVisibility::Shown)
        toggleSidebar();
    enterChromeArea(window::ChromeArea::Sidebar);
}

QVariantMap WindowController::sidebarCommands()
{
    return sidebarCommandMap();
}

void WindowController::newWorkspace() const
{
    if (auto* session = activeSession())
        session->executeAction(actions::NewWorkspace {});
}

QString WindowController::beginSidebarDrag(int row)
{
    auto const& rows = _sidebar->rows();
    // Another daemon's rows name ids of that daemon's, which mean nothing to a drop here.
    if (!_sidebar->isOwnRow(row) || _directorySource == nullptr)
        return {};
    auto const& shown = rows[static_cast<std::size_t>(row)];
    switch (shown.key.kind)
    {
        case SidebarRowKind::Workspace:
            return beginNodeDrag(NodeDrag { .payload = DropPayload::Workspace,
                                            .host = _manager.hostIdentity(_displayed),
                                            .window = _displayed,
                                            .tabIndex = 0,
                                            .workspace = shown.key.workspace,
                                            .sessions = {} },
                                 nullptr);
        case SidebarRowKind::Tab: {
            // A tab of the workspace the window shows is one of its own rows, in the directory's order, and
            // drags as a strip tab does.
            auto const directory = _directorySource->directory();
            auto const displayed = _sidebarHost->displayedTab(directory);
            if (displayed && displayed->workspace == shown.key.workspace)
                return beginTabDrag(static_cast<int>(shown.position));
            // Another workspace's tab is named by what the directory lists of its panes: their keys are the
            // host's session ids, which is what a drag payload carries.
            auto const listed = findTab(directory, shown.key.workspace, shown.key.tab);
            if (!listed || listed->tab->panes.empty())
                return {};
            auto sessions = sessionsOf(std::span { listed->tab, 1 });
            return beginNodeDrag(
                NodeDrag { .payload = sessions.size() > 1 ? DropPayload::Tab : DropPayload::Pane,
                           .host = _manager.hostIdentity(_displayed),
                           .window = _displayed,
                           .tabIndex = static_cast<int>(shown.position),
                           .workspace = 0,
                           .sessions = std::move(sessions) },
                nullptr);
        }
        case SidebarRowKind::Pane:
            // A pane is named by its key, which is the host's session id a drag payload carries.
            return beginNodeDrag(NodeDrag { .payload = DropPayload::Pane,
                                            .host = _manager.hostIdentity(_displayed),
                                            .window = _displayed,
                                            .tabIndex = 0,
                                            .workspace = 0,
                                            .sessions = { shown.key.pane.value } },
                                 nullptr);
        case SidebarRowKind::Daemon:
        case SidebarRowKind::Hidden: break; // not dragged
    }
    return {};
}

void WindowController::jumpToNextAttention()
{
    auto const target = nextAttentionTarget();
    if (!target)
        return;
    auto const own = _sidebarHost->ownDaemon();
    if (target->daemon == (own ? own->daemon : DaemonRef {}))
    {
        _sidebarHost->supersedeJump();
        navigateToPane(*target->pane, landingTo(target, HistoryCause::Attention));
        return;
    }
    // The newer navigation wins: a pane of the window's own whose workspace is still being selected is given
    // up.
    _pendingJump.reset();
    _sidebarHost->jumpThen(*target, JumpMode::Here, HistoryCause::Attention, {});
}

std::optional<SidebarTarget> WindowController::nextAttentionTarget() const
{
    if (_directorySource == nullptr)
        return std::nullopt;
    auto const own = _sidebarHost->ownDaemon();
    // A second press while a jump is under way goes on from where that one goes, not from the pane still
    // shown: a jump to another daemon, or the window's own selecting the workspace of a pane.
    auto current = _sidebarHost->pendingJumps().here;
    if (!current)
    {
        auto const* const active = activeSession();
        auto from = _pendingJump ? std::optional { _pendingJump->pane } : std::nullopt;
        if (!from && active != nullptr)
            from = _manager.paneKeyOf(active->modelSessionId());
        if (from)
            current = ownPlaceOfPane(*from);
    }
    // A window with no daemon jumps among its own panes: its one section names the empty daemon.
    return nextAttention(placesOf(directoryNow()), own ? own->daemon : DaemonRef {}, _attention, current);
}

void WindowController::jumpBack()
{
    auto const entry = _history.back(_sidebarHost->currentPlace(), placeStillThere());
    if (!entry)
    {
        // Shown as well as said: a press that does nothing visible otherwise looks like a broken key.
        _notices.post(nowhereToGoBackNotice());
        return;
    }
    auto const own = _sidebarHost->ownDaemon();
    if (entry->daemon != (own ? own->daemon : DaemonRef {}))
    {
        // Another daemon's place is a jump there; one under way is replaced by it, as a newer jump is. One
        // that fails or is cancelled puts the place back (SidebarJumps' Unreached).
        _sidebarHost->jumpThen(*entry, JumpMode::Here, HistoryCause::Back, {});
        return;
    }
    // A place of the window's own: the newer navigation ends a jump to another daemon still under way.
    _sidebarHost->supersedeJump();
    // The tab as it is, once its workspace shows: with its own active pane, as land() shows one.
    auto const shown = navigateToWorkspace(
        entry->workspace, [this, landing = landingTo(entry, HistoryCause::Back), tab = entry->tab] {
            recordLanding(landing);
            land(session::LandingFocus { .tab = tab, .pane = std::nullopt });
        });
    if (shown == SelectResult::Refused)
        _history.restore(*entry);
}

bool WindowController::canJumpBack() const
{
    return _history.canGoBack(_sidebarHost->currentPlace(), placeStillThere());
}

std::function<bool(SidebarTarget const&)> WindowController::placeStillThere() const
{
    return [places = placesOf(directoryNow())](SidebarTarget const& place) {
        return placeStillExists(place, places);
    };
}

WorkspaceDirectory WindowController::directoryNow() const
{
    return _directorySource != nullptr ? _directorySource->directory() : WorkspaceDirectory {};
}

std::vector<DaemonSection> WindowController::sectionsOf(OwnDaemon const& own,
                                                        WorkspaceDirectory directory) const
{
    auto const selected = directory.selected;
    return windowSections(_manager.app().daemonSections().sections(), own, std::move(directory), selected);
}

std::vector<DaemonSection> WindowController::placesOf(WorkspaceDirectory directory) const
{
    if (auto const own = _sidebarHost->ownDaemon())
        return sectionsOf(*own, std::move(directory));
    // A window with no daemon goes back among its own workspaces only.
    auto section = DaemonSection {};
    section.directory = std::move(directory);
    return { std::move(section) };
}

std::optional<SidebarTarget> WindowController::ownPlaceOf(uint64_t workspace,
                                                          std::optional<uint64_t> tab) const
{
    auto here = _sidebarHost->currentPlace();
    if (!here)
        return std::nullopt;
    here->workspace = workspace;
    here->tab = tab;
    here->pane = std::nullopt;
    return here;
}

std::optional<SidebarTarget> WindowController::ownPlaceOfPane(PaneKey pane) const
{
    auto const directory = directoryNow();
    auto const listed = tabHoldingPane(directory, pane);
    if (!listed)
        return std::nullopt;
    auto place = ownPlaceOf(listed->workspace->id, listed->tab->id);
    if (place)
        place->pane = pane;
    return place;
}

std::optional<SidebarTarget> WindowController::ownPlaceOfRow(SidebarRowKey const& row) const
{
    switch (row.kind)
    {
        case SidebarRowKind::Workspace: return ownPlaceOf(row.workspace, std::nullopt);
        case SidebarRowKind::Tab: return ownPlaceOf(row.workspace, row.tab);
        case SidebarRowKind::Pane: {
            auto place = ownPlaceOf(row.workspace, row.tab);
            if (place)
                place->pane = row.pane;
            return place;
        }
        case SidebarRowKind::Daemon:
        case SidebarRowKind::Hidden: break; // no place of a workspace
    }
    return std::nullopt;
}

std::optional<WindowController::PendingLanding> WindowController::landingTo(std::optional<SidebarTarget> to,
                                                                            HistoryCause cause) const
{
    if (!to)
        return std::nullopt;
    return PendingLanding { .from = _sidebarHost->currentPlace(), .to = *std::move(to), .cause = cause };
}

void WindowController::recordLanding(std::optional<PendingLanding> const& landing)
{
    if (landing)
        _history.landed(landing->from, landing->to, landing->cause);
}

session::SwitchCompletion WindowController::recordingCompletion(HistoryCause cause,
                                                                session::SwitchCompletion done)
{
    // This switch replaces a jump the sidebar has under way, which therefore ends without a word.
    _sidebarHost->releaseJump();
    // Where the window is as it asks; where it is once told it switched -- a switch to another daemon is told
    // once the window is that daemon's (session::SwitchTold::OnceLanded).
    return [window = QPointer { this }, from = _sidebarHost->currentPlace(), cause, done = std::move(done)](
               std::expected<vthost::proto::SwitchOutcome, std::string> outcome) {
        if (window && outcome && *outcome == vthost::proto::SwitchOutcome::Switched)
            if (auto const to = window->_sidebarHost->currentPlace())
                window->_history.landed(from, *to, cause);
        if (done)
            done(std::move(outcome));
    };
}

void WindowController::setDirectorySource(IWorkspaceDirectorySource* source)
{
    // A window loses its source as it closes: its sidebar stops following the other daemons then, so no
    // notice queues a rebuild of a controller that is only deleted later.
    _sidebar->followSections(source != nullptr ? SectionsFeed::Followed : SectionsFeed::Dropped);
    if (source == _directorySource)
        return;
    // What waited names the old source's ids, which mean nothing in the new one.
    cancelPendingNavigation();
    _directorySource = source;
    refreshDaemonMarks();
}

void WindowController::cancelPendingNavigation() noexcept
{
    _pendingJump.reset();
    _pendingRowAction.reset();
    _pendingFollow.reset();
}

SelectResult WindowController::showWorkspace(uint64_t workspace)
{
    return navigateToWorkspace(workspace, {});
}

SelectResult WindowController::navigateToWorkspace(uint64_t workspace, std::function<void()> shown)
{
    // Navigating supersedes what waited for an earlier look.
    cancelPendingNavigation();
    return afterShowing(workspace, [shown = std::move(shown)] {
        if (shown)
            shown();
        return RowActionOutcome::Done;
    });
}

void WindowController::land(session::LandingFocus const& focus)
{
    if (focus.pane)
    {
        jumpToPane(*focus.pane);
        return;
    }
    if (!focus.tab || _directorySource == nullptr)
        return;
    // A tab id names a tab within its workspace: the one the window shows now.
    auto const directory = _directorySource->directory();
    if (!directory.selected)
        return;
    // The tab is activated as it is: shown with its own active pane, which is what the user sees there and
    // is marked seen -- not its first pane.
    if (auto const listed = findTab(directory, *directory.selected, *focus.tab);
        listed && !listed->tab->panes.empty())
    {
        auto const first = listed->tab->panes.front().key;
        jumpToPane(_manager.activePaneBeside(_displayed, first).value_or(first));
    }
}

void WindowController::jumpToPane(PaneKey target)
{
    navigateToPane(target, std::nullopt);
}

void WindowController::navigateToPane(PaneKey target, std::optional<PendingLanding> landing)
{
    // A jump whose workspace is being selected already: a pane of the same one waits for that selection.
    // Asking it again would end the first request, whose failure ends the jump that waits now.
    auto const selecting = selectingWorkspace();
    // Navigating supersedes what waited for an earlier look.
    cancelPendingNavigation();
    if (_directorySource == nullptr)
        return;
    auto const directory = _directorySource->directory();
    auto const listed = tabHoldingPane(directory, target);
    if (!listed)
        return;
    auto const holder = listed->workspace->id;
    // Seen, and recorded, only once it lands: a switch that never does leaves the pane asking, and the window
    // nowhere to go back from.
    _pendingJump = PendingJump { .pane = target, .workspace = holder, .landing = std::move(landing) };
    if (directory.selected == holder)
    {
        // The window stays where the newer navigation is: a switch an earlier one asked for is given up.
        if (selecting && *selecting != holder)
            std::ignore = selectForPending(holder);
        completePendingJump();
    }
    else if (selecting != holder && selectForPending(holder) == SelectResult::Refused)
        _pendingJump.reset();
}

std::optional<uint64_t> WindowController::selectingWorkspace() const noexcept
{
    if (_pendingJump)
        return _pendingJump->workspace;
    if (_pendingRowAction)
        return _pendingRowAction->workspace;
    return std::nullopt;
}

SelectResult WindowController::selectForPending(uint64_t workspace)
{
    _navigationSerial = NavigationSerial { _navigationSerial.value + 1 };
    return _directorySource->select(workspace);
}

void WindowController::followIntoNewWorkspace(PaneKey pane, WorkspaceDirectory const& asked)
{
    if (_directorySource == nullptr)
        return;
    _pendingFollow = PendingFollow {
        .pane = pane,
        .listed =
            std::ranges::to<std::vector>(asked.workspaces | std::views::transform(&DirectoryWorkspace::id)),
        .giveUp = _clock.now() + session::TerminalSessionManager::RemoteMoveTimeout,
    };
}

void WindowController::followMovedPane()
{
    if (!_pendingFollow || _directorySource == nullptr)
        return;
    if (_clock.now() >= _pendingFollow->giveUp)
    {
        _pendingFollow.reset();
        return;
    }
    auto const directory = _directorySource->directory();
    auto const listed = tabHoldingPane(directory, _pendingFollow->pane);
    if (!listed || std::ranges::contains(_pendingFollow->listed, listed->workspace->id))
        return;
    jumpToPane(std::exchange(_pendingFollow, std::nullopt)->pane);
}

void WindowController::completePendingJump()
{
    if (_pendingRowAction && _directorySource != nullptr
        && _directorySource->directory().selected == _pendingRowAction->workspace)
    {
        // Taken out while it runs, as running it may set a new one; put back when it is not done.
        auto waiting = std::exchange(_pendingRowAction, std::nullopt);
        if (waiting->run() == RowActionOutcome::Waiting)
            _pendingRowAction = std::move(waiting);
    }
    if (!_pendingJump)
        return;
    if (_manager.showPane(_displayed, _pendingJump->pane) == session::PaneShowing::NotHeld)
        return;
    // What the directory states of the pane counts as seen from here on: the jump is the user looking.
    noteDirectoryPaneSeenByKey(_pendingJump->pane);
    recordLanding(std::exchange(_pendingJump, std::nullopt)->landing);
}

void WindowController::noteDirectoryPaneSeenByKey(PaneKey key)
{
    if (_directorySource == nullptr)
        return;
    auto const directory = _directorySource->directory();
    auto const listed = tabHoldingPane(directory, key);
    if (!listed)
        return;
    auto const& pane = *std::ranges::find(listed->tab->panes, key, &DirectoryPane::key);
    switch (pane.flagSource)
    {
        case FlagSource::Window: std::ignore = noteDirectoryPaneSeen(_attention, pane); break;
        case FlagSource::Daemon:
            // Asked only when there is something to clear: the daemon tells every window what it cleared.
            if (isUnseen(pane))
                _directorySource->markSeen(key, paneSeenOf(pane));
            break;
    }
}

void WindowController::refreshDaemonMarks()
{
    auto marks = _directorySource != nullptr && _directorySource->flagSource() == FlagSource::Daemon
                     ? _directorySource->daemonMarks()
                     : std::unordered_map<uint64_t, SessionAttention> {};
    if (marks == _daemonMarks)
        return;
    _daemonMarks = std::move(marks);
    // A seen status generation decides the program badge too.
    _badges.clear();
    notifyAllTabRowsChanged({ Roles::BadgeRole, Roles::BadgeTextRole, Roles::BadgeProgressRole });
}

SessionAttention WindowController::marksOfSession(vtworkspace::SessionId session) const
{
    auto const key = _manager.paneKeyOf(session);
    auto const found = _daemonMarks.find(key.value);
    return found != _daemonMarks.end() ? found->second : _attention.of(key);
}

void WindowController::cancelPendingJump() noexcept
{
    _pendingJump.reset();
    _pendingRowAction.reset();
}

void WindowController::cancelPendingJumpOf(NavigationSerial navigation) noexcept
{
    if (navigation == _navigationSerial)
        cancelPendingJump();
}

void WindowController::markActivePaneSeen()
{
    _manager.markActivePaneSeen(_displayed);
    if (auto const* const active = activeSession())
        noteDirectoryPaneSeenByKey(_manager.paneKeyOf(active->modelSessionId()));
}

void WindowController::renameCurrentWorkspace()
{
    // The name is edited where it is shown: on the workspace's row, in a sidebar shown for it.
    focusSidebar();
    emit workspaceRenameRequested();
}

void WindowController::moveCurrentWorkspaceUp()
{
    moveShownWorkspaceBy(-1);
}

void WindowController::moveCurrentWorkspaceDown()
{
    moveShownWorkspaceBy(+1);
}

void WindowController::closeCurrentWorkspace()
{
    if (auto const shown = shownWorkspaceId())
        closeWorkspace(*shown);
}

std::optional<uint64_t> WindowController::colorableShownWorkspace()
{
    auto const shown = shownWorkspaceId();
    if (!shown)
        return std::nullopt;
    // As the menu greys Workspace Color out: no picker and no request a daemon would not take.
    if (_manager.workspaceColorSupportOf(*this) == session::WorkspaceColorSupport::Unsupported)
    {
        _notices.post(workspaceColorRefusedNotice());
        return std::nullopt;
    }
    return shown;
}

void WindowController::colorCurrentWorkspace(vtbackend::RGBColor color)
{
    if (auto const shown = colorableShownWorkspace())
        _manager.setWorkspaceColor(*this, *shown, color);
}

void WindowController::resetCurrentWorkspaceColor()
{
    if (auto const shown = colorableShownWorkspace())
        _manager.setWorkspaceColor(*this, *shown, std::nullopt);
}

void WindowController::beginCurrentWorkspaceColorPick()
{
    auto const shown = colorableShownWorkspace();
    if (!shown)
        return;
    // The picker hangs from the workspace's row, in a sidebar shown for it.
    requestColorPick(_sidebar->ownRowKey(SidebarRowKind::Workspace, *shown, 0));
}

std::optional<uint64_t> WindowController::shownWorkspaceId() const
{
    if (_directorySource == nullptr)
        return std::nullopt;
    auto const directory = _directorySource->directory();
    if (directory.selected)
        return directory.selected;
    if (auto const displayed = _sidebarHost->displayedTab(directory))
        return displayed->workspace;
    return std::nullopt;
}

void WindowController::moveShownWorkspaceBy(int by)
{
    if (auto const shown = shownWorkspaceId())
        moveWorkspaceBy(*shown, by);
}

void WindowController::moveWorkspaceBy(uint64_t workspace, int by)
{
    if (_directorySource == nullptr)
        return;
    auto const listed = _directorySource->directory().workspaces;
    auto const at = std::ranges::find(listed, workspace, &DirectoryWorkspace::id);
    if (at == listed.end())
        return;
    auto const to = static_cast<int>(std::distance(listed.begin(), at)) + by;
    if (to >= 0 && std::cmp_less(to, listed.size()))
        moveWorkspace(workspace, to);
}

void WindowController::renameTab(TabRef tab, std::string const& name)
{
    if (_directorySource == nullptr)
        return;
    auto const directory = _directorySource->directory();
    auto const listed = findTab(directory, tab.workspace, tab.tab);
    if (!listed)
        return;
    // A tab of the shown workspace is one of the window's rows, in the directory's order: the strip's rename.
    auto const displayed = _sidebarHost->displayedTab(directory);
    if (displayed && displayed->workspace == tab.workspace)
    {
        setTabName(static_cast<int>(std::distance(listed->workspace->tabs.data(), listed->tab)),
                   QString::fromStdString(name));
        return;
    }
    // Another workspace's tab is named where it lives: in the model, or in the daemon by a session it holds.
    _manager.renameTab(*this, tab.tab, name);
}

void WindowController::renameWorkspace(uint64_t workspace, std::string label)
{
    _manager.renameWorkspace(*this, workspace, std::move(label));
}

void WindowController::moveWorkspace(uint64_t workspace, int toPosition)
{
    // As moveSidebarNode(): a workspace row dropped among the rows waits for the drag to end.
    _manager.afterNodeDrag([manager = &_manager, window = _windowId, workspace, toPosition] {
        if (auto* const controller = manager->controllerOf(window))
            manager->moveWorkspace(*controller, workspace, toPosition);
    });
}

void WindowController::moveTabToWorkspace(uint64_t tab, uint64_t toWorkspace, int toPosition)
{
    _manager.moveTabToWorkspace(*this, tab, toWorkspace, toPosition);
}

void WindowController::closeWorkspace(uint64_t workspace)
{
    _manager.closeWorkspace(*this, workspace);
}

void WindowController::goToSidebarPane()
{
    if (_sidebarActionRow && _sidebarActionRow->kind == SidebarRowKind::Pane)
        jumpToPane(_sidebarActionRow->pane);
}

SelectResult WindowController::afterShowing(uint64_t workspace, std::function<RowActionOutcome()> run)
{
    // The newer navigation wins: a jump or an action of the window's own still waiting for its workspace is
    // given up.
    auto const selecting = selectingWorkspace();
    _pendingJump.reset();
    _pendingRowAction.reset();
    if (_directorySource == nullptr)
        return SelectResult::Refused;
    auto const shown = _directorySource->directory().selected == workspace;
    if (shown)
    {
        // And the switch it asked for: the window stays where the action runs.
        if (selecting && *selecting != workspace)
            std::ignore = selectForPending(workspace);
        if (run() == RowActionOutcome::Done)
            return SelectResult::Requested;
    }
    // A daemon states its selection later, and a pane may land only with its layout: the action waits, and is
    // dropped if the daemon refuses or the workspace is shown without it (cancelPendingJump()).
    _pendingRowAction = PendingRowAction { .workspace = workspace, .run = std::move(run) };
    if (!shown && selectForPending(workspace) == SelectResult::Refused)
    {
        _pendingRowAction.reset();
        return SelectResult::Refused;
    }
    return SelectResult::Requested;
}

namespace
{
    template <typename Alternative>
    [[nodiscard]] bool holds(actions::Action const& action) noexcept
    {
        return std::holds_alternative<Alternative>(action);
    }

    /// The actions a sidebar tab row runs on its tab's active pane, which a split divides. Every other action
    /// of a tab row (the tab strip's commands) shows the tab's first pane.
    constexpr auto TabRowActivePaneActions = std::array<bool (*)(actions::Action const&) noexcept, 2> {
        holds<actions::SplitVertical>,
        holds<actions::SplitHorizontal>,
    };

    [[nodiscard]] bool runsOnActivePane(actions::Action const& action) noexcept
    {
        return std::ranges::any_of(TabRowActivePaneActions,
                                   [&](auto const matches) { return matches(action); });
    }
} // namespace

void WindowController::runSidebarAction(SidebarRowKey const& row, actions::Action const& action)
{
    using Run = void (*)(WindowController&, SidebarRowKey const&, actions::Action const&);
    constexpr Run MarkRowSeen =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebar->markSeen(window._sidebar->rowIndexOf(key));
        };
    constexpr Run RenameRow = [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
        window.focusSidebar();
        emit window.sidebarRowRenameRequested(window._sidebar->rowIndexOf(key));
    };
    constexpr Run ColorRow =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const& what) {
            // A swatch colours the workspace; a bare one (Custom…) asks for the picker over its row, which
            // commits to the row it was opened for.
            if (auto const color = std::get<actions::SetWorkspaceColor>(what).color)
                window.colorSidebarWorkspace(key, color);
            else
                window.requestColorPick(key);
        };
    constexpr Run ResetRowColor =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window.colorSidebarWorkspace(key, std::nullopt);
        };
    // A tab colours by id, as a workspace does, in this process's model or on its daemon, and the focus stays
    // where it is (TerminalSessionManager::colorTab()).
    constexpr Run ColorTabRow =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const& what) {
            // Custom…: the sidebar's picker over the row, as a sidebar placement draws no tab strip.
            if (auto const color = std::get<actions::SetTabColor>(what).color)
                window.colorSidebarTab(key, color);
            else
                window.requestColorPick(key);
        };
    constexpr Run ResetTabRowColor =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window.colorSidebarTab(key, std::nullopt);
        };
    constexpr Run MoveRowUp = [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
        window.moveWorkspaceBy(key.workspace, -1);
    };
    constexpr Run MoveRowDown =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window.moveWorkspaceBy(key.workspace, +1);
        };
    constexpr Run MoveRowTab =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const& what) {
            window.moveTabToWorkspaceAt(TabRef { .workspace = key.workspace, .tab = key.tab },
                                        std::get<actions::MoveTabToWorkspace>(what).index);
        };
    constexpr Run MoveRowToTab =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const& what) {
            // The tab the row offered when the menu opened: places shift when a tab closes meanwhile.
            auto const& place = std::get<actions::MoveToTab>(what);
            auto const node = window.sidebarNodeOf(key);
            if (auto const target = offeredTabAt(window._sidebarMenuTabs, place.workspace, place.tab);
                node && target)
                window._sidebarHost->moveNode(*node, JoinTab { .tab = *target });
        };
    constexpr Run MoveRowToNewTab =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            if (auto const node = window.sidebarNodeOf(key))
                window.moveNodeToNewTab(*node);
        };
    constexpr Run MoveRowToNewWorkspace =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            if (auto const node = window.sidebarNodeOf(key))
                window._sidebarHost->moveNode(*node, IntoNewWorkspace {});
        };
    // What the row names, in a window of its own: a jump as Shift+Return makes, the window staying as it is.
    constexpr Run OpenRowInNewWindow =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebarHost->jumpTo(window._sidebar->targetOf(key), JumpMode::NewWindow);
        };
    // A daemon row's menu runs what its buttons do, as a press of the button does.
    constexpr Run ConnectRowDaemon =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebar->connectDaemon(window._sidebar->rowIndexOf(key));
        };
    constexpr Run StartRowDaemon =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebar->startDaemon(window._sidebar->rowIndexOf(key));
        };
    constexpr Run CancelRowPending =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebar->cancelPending(window._sidebar->rowIndexOf(key));
        };
    constexpr Run RemoveRowDaemon =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            window._sidebar->removeDaemon(window._sidebar->rowIndexOf(key));
        };
    // Unlisted, and said with an Undo: the toast's action lists it again (the notices' UndoHide).
    constexpr Run HideRowDaemon =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const&) {
            auto const name = daemonDisplayName(key.daemon, window.sectionOf(key.daemon));
            window._manager.app().daemonSections().setListed(key.daemon, SidebarListingChoice::Unlisted);
            window._notices.post(daemonHiddenNotice(name, key.daemon.value));
        };
    // The daemon the Hidden row's menu offered at that place when it opened.
    constexpr Run ShowHiddenRowDaemon =
        [](WindowController& window, SidebarRowKey const&, actions::Action const& what) {
            auto const index = std::get<actions::ShowHiddenDaemon>(what).index;
            if (index >= 1 && index <= window._sidebarMenuHidden.size())
                window._manager.app().daemonSections().setListed(window._sidebarMenuHidden[index - 1],
                                                                 SidebarListingChoice::Listed);
        };
    // On the window's own daemon, as the tab strip's New Workspace; on another, made there and jumped to.
    constexpr Run NewRowWorkspace =
        [](WindowController& window, SidebarRowKey const& key, actions::Action const& what) {
            if (window.rowOriginOf(key) == command::RowOrigin::Own)
                window.runMenuBarAction(what);
            else
                window._sidebarHost->createAndJump(window._sidebar->targetOf(key));
        };
    /// A menu action that names its row by id, and how it is run on it.
    struct ByIdAction
    {
        bool (*matches)(actions::Action const&) noexcept;
        Run run;
    };
    // What reaches its row by id, wherever the row is: the window stays where it is. Any other action (Go to
    // Pane, Close Pane, New Tab Here, the tab strip's commands) works on what the window shows, so its row is
    // shown first.
    static constexpr auto ByIdActions = std::array {
        ByIdAction { .matches = holds<actions::MarkSeen>, .run = MarkRowSeen },
        ByIdAction { .matches = holds<actions::RenameWorkspace>, .run = RenameRow },
        ByIdAction { .matches = holds<actions::RenameTab>, .run = RenameRow },
        ByIdAction { .matches = holds<actions::SetWorkspaceColor>, .run = ColorRow },
        ByIdAction { .matches = holds<actions::ResetWorkspaceColor>, .run = ResetRowColor },
        ByIdAction { .matches = holds<actions::SetTabColor>, .run = ColorTabRow },
        ByIdAction { .matches = holds<actions::ResetTabColor>, .run = ResetTabRowColor },
        ByIdAction { .matches = holds<actions::MoveWorkspaceUp>, .run = MoveRowUp },
        ByIdAction { .matches = holds<actions::MoveWorkspaceDown>, .run = MoveRowDown },
        ByIdAction { .matches = holds<actions::MoveTabToWorkspace>, .run = MoveRowTab },
        ByIdAction { .matches = holds<actions::MoveToTab>, .run = MoveRowToTab },
        ByIdAction { .matches = holds<actions::MoveToNewTab>, .run = MoveRowToNewTab },
        ByIdAction { .matches = holds<actions::MoveToNewWorkspace>, .run = MoveRowToNewWorkspace },
        ByIdAction { .matches = holds<actions::OpenInNewWindow>, .run = OpenRowInNewWindow },
        ByIdAction { .matches = holds<actions::ConnectDaemon>, .run = ConnectRowDaemon },
        ByIdAction { .matches = holds<actions::StartDaemon>, .run = StartRowDaemon },
        ByIdAction { .matches = holds<actions::CancelSwitch>, .run = CancelRowPending },
        ByIdAction { .matches = holds<actions::RemoveDaemon>, .run = RemoveRowDaemon },
        ByIdAction { .matches = holds<actions::HideDaemon>, .run = HideRowDaemon },
        ByIdAction { .matches = holds<actions::ShowHiddenDaemon>, .run = ShowHiddenRowDaemon },
        ByIdAction { .matches = holds<actions::NewWorkspace>, .run = NewRowWorkspace },
    };
    /// A menu close, and what it closes: from the sidebar's menu a close always asks first.
    struct ConfirmedClose
    {
        bool (*matches)(actions::Action const&) noexcept;
        CloseKind kind;
    };
    static constexpr auto ConfirmedCloses = std::array {
        ConfirmedClose { .matches = holds<actions::CloseWorkspace>, .kind = CloseKind::Workspace },
        ConfirmedClose { .matches = holds<actions::CloseTab>, .kind = CloseKind::Tab },
        ConfirmedClose { .matches = holds<actions::ClosePane>, .kind = CloseKind::Pane },
    };
    // Another daemon's workspace, tab and pane rows: one table says what runs there, and how (spec §9).
    auto const nodeRow = row.kind != SidebarRowKind::Daemon && row.kind != SidebarRowKind::Hidden;
    auto const otherDaemon = nodeRow && rowOriginOf(row) == command::RowOrigin::OtherDaemon;
    if (otherDaemon)
        switch (command::otherDaemonRouteOf(action))
        {
            case command::OtherDaemonRoute::NotOffered: return;
            case command::OtherDaemonRoute::JumpFirst: jumpThenRun(row, action); return;
            case command::OtherDaemonRoute::InPlace: break; // asked to close, or by id, below
        }
    if (auto const asked = std::ranges::find_if(
            ConfirmedCloses, [&](ConfirmedClose const& entry) { return entry.matches(action); });
        asked != ConfirmedCloses.end())
    {
        askToClose(asked->kind, row);
        return;
    }
    if (auto const byId =
            std::ranges::find_if(ByIdActions, [&](ByIdAction const& entry) { return entry.matches(action); });
        byId != ByIdActions.end())
    {
        byId->run(*this, row, action);
        return;
    }
    // What the window shows is its own daemon's: another daemon's row is never run against it.
    if (otherDaemon)
        return;
    if (!nodeRow)
    {
        runSidebarActionShown(row, action);
        return;
    }
    // A row of the window's own daemon is a navigation of its own: it ends a jump to another daemon under
    // way, and once its action ran there, the row is a place JumpBack returns from.
    _sidebarHost->supersedeJump();
    std::ignore = afterShowing(row.workspace,
                               [this,
                                landing = landingTo(ownPlaceOfRow(row), HistoryCause::Jump),
                                run = shownRowAction(row, action)] {
                                   auto const outcome = run();
                                   if (outcome == RowActionOutcome::Done)
                                       recordLanding(landing);
                                   return outcome;
                               });
}

command::RowOrigin WindowController::rowOriginOf(SidebarRowKey const& row) const
{
    return window::rowOriginOf(row.daemon, _manager.daemonRefOf(_displayed));
}

bool WindowController::isOfOwnRunNow(SidebarRowKey const& row) const
{
    return row.instance == _manager.daemonInstanceOf(_displayed).value_or(DaemonInstance {});
}

void WindowController::jumpThenRun(SidebarRowKey const& row, actions::Action const& action)
{
    // Go to Pane is the jump itself: it lands on the row's pane.
    auto then = SidebarJumps::JumpThen {};
    if (!std::holds_alternative<actions::GoToPane>(action))
        then = [manager = &_manager, window = _windowId, row, action](vthost::proto::SwitchOutcome outcome) {
            // Here once the window shows the row -- a switch is told it landed once the window is the row's
            // daemon's (session::SwitchTold::OnceLanded) -- else in the window that showed it already and was
            // raised.
            auto* const runner = outcome == vthost::proto::SwitchOutcome::Switched
                                     ? manager->controllerOf(window)
                                     : manager->controllerShowing(row.daemon, row.workspace);
            // Run there only as that window's own row: never a second jump.
            if (runner != nullptr && runner->rowOriginOf(row) == command::RowOrigin::Own)
                runner->runSidebarAction(row, action);
        };
    _sidebarHost->jumpThen(sidebarTargetOf(row), JumpMode::Here, HistoryCause::Jump, std::move(then));
}

std::optional<DaemonSection> WindowController::sectionOf(DaemonRef const& daemon) const
{
    return listedSection(_manager.app().daemonSections(), daemon);
}

void WindowController::colorSidebarWorkspace(SidebarRowKey const& row,
                                             std::optional<vtbackend::RGBColor> color)
{
    // A picker stays open as long as the close dialog does: an own row of a run that ended while it was open
    // names nothing of the run serving now (as confirmClose()).
    if (rowOriginOf(row) == command::RowOrigin::OtherDaemon)
        _manager.app().daemonSections().setWorkspaceColor(row.daemon, row.instance, row.workspace, color);
    else if (isOfOwnRunNow(row))
        _manager.setWorkspaceColor(*this, row.workspace, color);
}

void WindowController::colorSidebarTab(SidebarRowKey const& row, std::optional<vtbackend::RGBColor> color)
{
    if (rowOriginOf(row) == command::RowOrigin::OtherDaemon)
        _manager.app().daemonSections().setTabColor(
            row.daemon, row.instance, TabRef { .workspace = row.workspace, .tab = row.tab }, color);
    else if (isOfOwnRunNow(row))
        _manager.colorTab(*this, row.tab, color);
}

void WindowController::askToClose(CloseKind kind, SidebarRowKey const& key)
{
    auto label = QString {};
    auto program = QString {};
    if (auto const index = _sidebar->rowIndexOf(key); index >= 0)
    {
        auto const& shown = _sidebar->rows()[static_cast<std::size_t>(index)];
        label = QString::fromStdString(shown.title);
        program = QString::fromStdString(shown.program);
    }
    // The row goes with the question whole: the ids alone do not say whose daemon they are of.
    emit sidebarCloseConfirmationRequested(
        QVariant::fromValue(CloseNode { .kind = kind, .row = key }), label, program);
}

QVariant WindowController::ownWorkspaceCloseNode(uint64_t workspace) const
{
    return QVariant::fromValue(CloseNode {
        .kind = CloseKind::Workspace, .row = _sidebar->ownRowKey(SidebarRowKind::Workspace, workspace, 0) });
}

QVariantMap WindowController::closeConfirmation(QVariant const& node,
                                                QString const& label,
                                                QString const& program) const
{
    auto const closing = heldAs<CloseNode>(node);
    if (!closing)
        return {};
    auto subject = CloseSubject {
        .label = label.toStdString(), .tabs = 0, .panes = 0, .program = program.toStdString(), .daemon = {}
    };
    // Another daemon's node counts from that daemon's section, and the dialog names the daemon.
    auto const& row = closing->row;
    auto directory = WorkspaceDirectory {};
    if (rowOriginOf(row) == command::RowOrigin::OtherDaemon)
    {
        auto section = sectionOf(row.daemon);
        subject.daemon = daemonDisplayName(row.daemon, section);
        if (section)
            directory = std::move(section->directory);
    }
    else if (_directorySource != nullptr)
        directory = _directorySource->directory();
    if (auto const* const listed = findWorkspace(directory, row.workspace))
    {
        if (closing->kind == CloseKind::Workspace)
        {
            subject.tabs = listed->tabs.size();
            subject.panes = sessionsOf(listed->tabs).size();
        }
        else if (auto const* const closed = findTab(*listed, row.tab))
            subject.panes = closed->panes.size();
    }
    auto const text = closeDialogText(closing->kind, subject);
    return { { QStringLiteral("heading"), QString::fromStdString(text.heading) },
             { QStringLiteral("message"), QString::fromStdString(text.message) },
             { QStringLiteral("acceptText"), QString::fromStdString(text.acceptText) } };
}

void WindowController::confirmClose(QVariant const& node)
{
    auto const closing = heldAs<CloseNode>(node);
    if (!closing)
        return;
    auto const& row = closing->row;
    // Another daemon's node closes there, through its section and by the run it was read from -- also one
    // that was the window's own when asked, if the window is on another daemon by now. Never a node of the
    // window's own that happens to share its ids.
    if (rowOriginOf(row) == command::RowOrigin::OtherDaemon)
    {
        auto& sections = _manager.app().daemonSections();
        switch (closing->kind)
        {
            case CloseKind::Workspace:
                sections.closeWorkspace(row.daemon, row.instance, row.workspace);
                break;
            case CloseKind::Tab:
                sections.closeTab(
                    row.daemon, row.instance, TabRef { .workspace = row.workspace, .tab = row.tab });
                break;
            case CloseKind::Pane: sections.closePane(row.daemon, row.instance, row.pane); break;
        }
        return;
    }
    // The window's own daemon restarted while the dialog was open: the ids name a run that has ended, and
    // the new run's node of the same ids is not what the user was asked about.
    if (!isOfOwnRunNow(row))
        return;
    // Closing a tab or a pane shows it first: a navigation of the window's own, which ends a jump to another
    // daemon under way, as every own row's action does.
    if (closing->kind != CloseKind::Workspace)
        _sidebarHost->supersedeJump();
    switch (closing->kind)
    {
        case CloseKind::Workspace: confirmCloseWorkspace(row.workspace); break;
        case CloseKind::Tab:
            runSidebarActionShown(SidebarRowKey { .kind = SidebarRowKind::Tab,
                                                  .daemon = row.daemon,
                                                  .instance = row.instance,
                                                  .workspace = row.workspace,
                                                  .tab = row.tab,
                                                  .pane = PaneKey {} },
                                  actions::Action { actions::CloseTab {} });
            break;
        case CloseKind::Pane: runSidebarActionShown(row, actions::Action { actions::ClosePane {} }); break;
    }
}

void WindowController::runSidebarActionShown(SidebarRowKey const& row, actions::Action const& action)
{
    std::ignore = afterShowing(row.workspace, shownRowAction(row, action));
}

std::function<WindowController::RowActionOutcome()> WindowController::shownRowAction(
    SidebarRowKey const& row, actions::Action const& action)
{
    return [this, row, action] {
        auto shown = std::optional<PaneKey> {};
        switch (row.kind)
        {
            case SidebarRowKind::Workspace: break;
            case SidebarRowKind::Tab: {
                auto const directory = directoryNow();
                if (auto const listed = findTab(directory, row.workspace, row.tab);
                    listed && !listed->tab->panes.empty())
                    shown = listed->tab->panes.front().key;
                if (!shown)
                    return RowActionOutcome::Waiting; // the tab is not listed (yet)
                if (runsOnActivePane(action))
                    shown = _manager.activePaneBeside(_displayed, *shown).value_or(*shown);
                break;
            }
            case SidebarRowKind::Pane: shown = row.pane; break;
            case SidebarRowKind::Daemon:
            case SidebarRowKind::Hidden: return RowActionOutcome::Done; // no action runs on them
        }
        // The row the menu was opened over, not whichever one is current: when it cannot be shown the action
        // waits, and is never run against the active session or tab instead.
        if (shown && _manager.showPane(_displayed, *shown) == session::PaneShowing::NotHeld)
            return RowActionOutcome::Waiting;
        _sidebarActionRow = row;
        if (row.kind == SidebarRowKind::Tab)
        {
            if (auto const* const tab = activeModelTab())
                runTabAction(tab->id(), action);
        }
        else if (auto* const session = activeSession())
            session->executeAction(action);
        _sidebarActionRow.reset();
        return RowActionOutcome::Done;
    };
}

void WindowController::openSidebarContextMenu(SidebarRow const& row, QPointF windowPosition)
{
    // Pinned by key: rows shift while the menu is open.
    _sidebarMenuRow = row.key;
    _sidebarMenuAnchor = windowPosition;
    // The Hidden row offers each hidden daemon back, pinned by its daemon: the row changes as they are shown.
    if (row.key.kind == SidebarRowKind::Hidden)
    {
        _sidebarMenuTabs.clear();
        _sidebarMenuHidden =
            std::ranges::to<std::vector>(row.hidden | std::views::transform(&HiddenDaemon::daemon));
        auto const names =
            std::ranges::to<std::vector>(row.hidden | std::views::transform(&HiddenDaemon::name));
        presentSurface(
            MenuSurface::Sidebar, resolveMenu(command::buildSidebarHiddenMenu(names)), _sidebarMenuAnchor);
        return;
    }
    auto const origin = rowOriginOf(row.key);
    // At the row, not the pointer: the menu key opens it with the pointer anywhere.
    if (row.key.kind == SidebarRowKind::Daemon)
    {
        _sidebarMenuTabs.clear();
        presentSurface(MenuSurface::Sidebar,
                       resolveMenu(command::buildSidebarDaemonMenu(sidebarDaemonMenuStateOf(row, origin))),
                       _sidebarMenuAnchor);
        return;
    }
    // The row's own daemon's directory: the window's for its own rows, the section's for another daemon's.
    auto const directory = [&] {
        if (origin == command::RowOrigin::Own)
            return directoryNow();
        auto section = sectionOf(row.key.daemon);
        return section ? std::move(section->directory) : WorkspaceDirectory {};
    }();
    auto const* const holder = findWorkspace(directory, row.key.workspace);
    // Its tabs by id, as its row by key: they shift while the menu is open.
    _sidebarMenuTabs = offeredTabsOf(directory);
    auto const moves = menuMovesOf(_manager.hostMovesOf(*this));
    auto const open = openOfferOf(row.key.daemon);
    // A row of a daemon not connected now is what was last known of it: nothing carries a verb there.
    auto const freshness = row.staleness == RowStaleness::LastKnown ? command::RowFreshness::LastKnown
                                                                    : command::RowFreshness::Live;

    auto entries = std::vector<command::ContextMenuEntry> {};
    switch (row.key.kind)
    {
        case SidebarRowKind::Workspace: {
            auto state =
                origin == command::RowOrigin::Own
                    ? workspaceMenuStateOf(row.key.workspace)
                    : otherDaemonWorkspaceMenuStateOf(directory, row.key, _manager.model().colorPalette());
            state.freshness = freshness;
            entries = command::buildWorkspaceMenu(state);
            break;
        }
        case SidebarRowKind::Tab: {
            // Every workspace but the tab's own can take it.
            auto others = directory;
            others.selected = row.key.workspace;
            // The row's own tab's colour, not the shown one's: "Reset" is offered on what the row's tab has.
            // This process's model says whether the user gave it; a daemon's tab has what its directory
            // lists.
            auto const* const owned =
                origin == command::RowOrigin::Own ? _manager.ownTabOf(*this, row.key.tab) : nullptr;
            auto const listed = findTab(directory, row.key.workspace, row.key.tab);
            auto const coloring = owned != nullptr
                                      ? coloringOf(*owned)
                                      : coloringListed(listed ? listed->tab->color : std::nullopt);
            entries = command::buildSidebarTabMenu(
                { .tab = tabMenuStateOf(static_cast<int>(row.position),
                                        holder != nullptr ? static_cast<int>(holder->tabs.size()) : 0,
                                        _manager.model().colorPalette(),
                                        coloring),
                  .others = moveTargetsOf(others),
                  .joinable =
                      joinTargetsOf(directory, TabRef { .workspace = row.key.workspace, .tab = row.key.tab }),
                  .workspaceTabs = holder != nullptr ? holder->tabs.size() : 0,
                  .moves = moves,
                  .open = open,
                  .origin = origin,
                  .freshness = freshness });
            break;
        }
        case SidebarRowKind::Pane: {
            auto const listed = findTab(directory, row.key.workspace, row.key.tab);
            entries = command::buildSidebarPaneMenu(
                { .joinable =
                      joinTargetsOf(directory, TabRef { .workspace = row.key.workspace, .tab = row.key.tab }),
                  .tabPanes = listed ? listed->tab->panes.size() : 0,
                  .workspaceTabs = listed ? listed->workspace->tabs.size() : 0,
                  .moves = moves,
                  .open = open,
                  .origin = origin,
                  .freshness = freshness });
            break;
        }
        case SidebarRowKind::Daemon:
        case SidebarRowKind::Hidden: return; // handled above
    }
    presentSurface(MenuSurface::Sidebar, resolveMenu(entries), _sidebarMenuAnchor);
}

void WindowController::triggerSidebarContextMenuAction(int actionId)
{
    triggerSurfaceAction(MenuSurface::Sidebar, actionId);
}

void WindowController::moveActiveTabToWorkspace(uint32_t position)
{
    if (_directorySource == nullptr)
        return;
    if (auto const displayed = _sidebarHost->displayedTab(_directorySource->directory()))
        moveTabToWorkspaceAt(*displayed, position);
}

std::optional<SidebarNode> WindowController::sidebarNodeOf(SidebarRowKey const& row) const
{
    switch (row.kind)
    {
        case SidebarRowKind::Pane: return row.pane;
        case SidebarRowKind::Tab: return TabRef { .workspace = row.workspace, .tab = row.tab };
        case SidebarRowKind::Workspace: {
            // A workspace moves as its tab while it holds only that one.
            if (_directorySource == nullptr)
                return std::nullopt;
            auto const directory = _directorySource->directory();
            auto const* const workspace = findWorkspace(directory, row.workspace);
            if (workspace == nullptr || workspace->tabs.size() != 1)
                return std::nullopt;
            return TabRef { .workspace = row.workspace, .tab = workspace->tabs.front().id };
        }
        case SidebarRowKind::Daemon:
        case SidebarRowKind::Hidden: break; // names no node
    }
    return std::nullopt;
}

std::optional<SidebarNode> WindowController::activePaneNode() const
{
    auto const* const active = activeSession();
    if (active == nullptr)
        return std::nullopt;
    return SidebarNode { _manager.paneKeyOf(active->modelSessionId()) };
}

void WindowController::moveSidebarNode(SidebarNode const& node, NodeDestination const& destination)
{
    // A drop is handled inside the OS drag's loop, and a move that rebuilt the rows or the tab strip there
    // would destroy the delegate the loop runs on: it waits for the drag to end. Named by value and by this
    // window's id, as the window may be gone by then.
    _manager.afterNodeDrag([manager = &_manager, window = _windowId, node, destination] {
        if (auto* const controller = manager->controllerOf(window))
            manager->moveSidebarNode(*controller, node, destination);
    });
}

void WindowController::moveNodeToTab(SidebarNode const& node, uint32_t workspace, uint32_t tab)
{
    if (_directorySource == nullptr)
        return;
    if (auto const target = tabAtPlaces(_directorySource->directory(), workspace, tab))
        _sidebarHost->moveNode(node, JoinTab { .tab = *target });
}

void WindowController::moveNodeToNewTab(SidebarNode const& node)
{
    auto const* const pane = std::get_if<PaneKey>(&node);
    if (_directorySource == nullptr || pane == nullptr)
        return;
    auto const directory = _directorySource->directory();
    // A pane that is its tab's only one already is a tab of its own.
    if (auto const listed = tabHoldingPane(directory, *pane); listed && listed->tab->panes.size() > 1)
        _sidebarHost->moveNode(node,
                               MoveTab { .toWorkspace = listed->workspace->id, .toPosition = AppendTab });
}

void WindowController::moveActivePaneToTab(uint32_t workspace, uint32_t tab)
{
    if (auto const node = activePaneNode())
        moveNodeToTab(*node, workspace, tab);
}

void WindowController::moveActivePaneToNewTab()
{
    if (auto const node = activePaneNode())
        moveNodeToNewTab(*node);
}

void WindowController::moveActivePaneToNewWorkspace()
{
    if (auto const node = activePaneNode())
        _sidebarHost->moveNode(*node, IntoNewWorkspace {});
}

void WindowController::moveTabToWorkspaceAt(TabRef tab, uint32_t position)
{
    if (_directorySource == nullptr || position == 0)
        return;
    auto const listed = _directorySource->directory().workspaces;
    if (position > listed.size())
        return;
    auto const& target = listed[position - 1];
    if (target.id == tab.workspace)
        return;
    moveTabToWorkspace(tab.tab, target.id, static_cast<int>(target.tabs.size()));
}

void WindowController::refreshSidebarChrome()
{
    refreshTitleBand();
    if (_activeDisplay != nullptr)
        updateSizeHintsFor(*_activeDisplay, HintApplyMode::RespectWindowState);
}

void WindowController::updateSizeHintsFor(session::DisplaySurface& requester, HintApplyMode mode)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr || !requester.hasSession())
        return;

    auto const scale = requester.devicePixelRatio();
    auto const cellSize = requester.cellSize();
    auto const margins = session::toGeometryMargins(requester.session().profile().margins.value());
    // Handed over in DEVICE pixels, the unit it is decided in: sizeHintsFor converts it once, where
    // unscaling it here and letting it be scaled back would truncate a pixel off at fractional DPR.
    auto const gutterDevicePx = session::configuredGutterWidth(
        requester.session().config(), cellSize, scale, requester.session().gutterChrome());
    auto hints = geometry::sizeHintsFor(cellSize, margins, scale, chrome(), gutterDevicePx);
    // The window is never narrower than the band's parts need, with the sidebar beside it where it is.
    hints.minimum.width =
        minimumWidthWith(hints.minimum.width, _bandMinimumWidth, chrome().width, _bandPlacement);

    // The character-cell resize grid (base + increment) is cleared while maximized/fullscreen. An
    // incidental refresh (RespectWindowState) must not re-arm it while the window is non-normal — that
    // would put a sub-cell gap around a maximized window on WMs honoring PResizeInc, and can drop the
    // maximized state entirely. The restore-into-normal paths pass Full: they run BEFORE showNormal()
    // settles visibility(), so they cannot rely on a live read and instead declare their intent. The
    // minimum hint never disturbs the maximized state, so it is always applied.
    auto const applyResizeGrid =
        mode == HintApplyMode::Full || osWindow->visibility() == QQuickWindow::Visibility::Windowed;

    // Apply only the hints this platform can safely honor. macOS omits base + increment: Qt's Cocoa
    // plugin writes the base size straight into `-[NSWindow setFrame:]`, so a small base HARD-RESIZES the
    // freshly-mapped window to title-bar-only — the invisible-window regression. See sizeHintPolicyFor().
    auto const policy = geometry::sizeHintPolicyFor(geometry::currentSizeHintPlatform());
    if (policy.applyMinimum)
        osWindow->setMinimumSize(QSize(hints.minimum.width, hints.minimum.height));
    if (policy.applyBase && applyResizeGrid)
        osWindow->setBaseSize(QSize(hints.base.width, hints.base.height));
    if (policy.applyIncrement && applyResizeGrid)
        osWindow->setSizeIncrement(QSize(hints.increment.width, hints.increment.height));
    if (applyResizeGrid)
        platform::applyRowResizeHints(*osWindow, rowResizeGrid());

    display::displayLog()(
        "Size hints: min={}x{}, base={}x{}, increment={}x{} (cellSize={}, scale={}, chrome={})",
        hints.minimum.width,
        hints.minimum.height,
        hints.base.width,
        hints.base.height,
        hints.increment.width,
        hints.increment.height,
        cellSize,
        scale,
        _chromeHeight);
}

std::optional<geometry::RowResizeGrid> WindowController::rowResizeGrid() const
{
    if (!_manager.app().config().snapToRows.value() || _osWindow == nullptr)
        return std::nullopt;
    // Startup sizing runs before the first focus-in. Resolve the active model session rather than
    // requiring the focused display pointer, which is not populated until the window is shown.
    auto const* session = activeSession();
    auto const* display = session != nullptr ? session->display() : nullptr;
    if (display == nullptr || !display->hasSession())
        return std::nullopt;
    auto const* tab = activeModelTab();
    if (tab == nullptr || tab->layoutRoot() == nullptr || !tab->layoutRoot()->isLeaf())
        return std::nullopt;

    return geometry::rowResizeGridFor(unbox<int>(display->cellSize().height),
                                      session::toGeometryMargins(session->profile().margins.value()),
                                      _osWindow->devicePixelRatio(),
                                      chrome(),
                                      _osWindow->minimumHeight());
}

namespace
{
    /// Shows @p osWindow in a non-normal state: WM size increments only make sense for interactive
    /// resizes of a normal window, so clear them first (setWindowNormal()'s hint refresh restores them).
    void showWithoutSizeIncrements(QQuickWindow& osWindow, void (QWindow::*show)())
    {
        osWindow.setSizeIncrement(QSize(0, 0));
        (osWindow.*show)();
    }
} // namespace

void WindowController::setWindowFullScreen(session::DisplaySurface& requester)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr)
        return;
    showWithoutSizeIncrements(*osWindow, &QWindow::showFullScreen);
}

void WindowController::setWindowMaximized(session::DisplaySurface& requester)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr)
        return;
    showWithoutSizeIncrements(*osWindow, &QWindow::showMaximized);
    _maximizedState = true;
}

void WindowController::setWindowNormal(session::DisplaySurface& requester)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr)
        return;
    // Full: we are restoring into normal, so re-establish the interactive-resize grid unconditionally.
    // visibility() is still Maximized/FullScreen here (showNormal() below settles it asynchronously), so
    // the intent — not a live state read — must drive the increment write.
    updateSizeHintsFor(requester, HintApplyMode::Full);
    osWindow->showNormal();
    _maximizedState = false;
}

void WindowController::toggleMaximized()
{
    if (_osWindow == nullptr)
        return;
    // Route through the show-mode protocol: maximizing must clear the WM size increments (a WM that
    // honors PResizeInc in non-normal states would otherwise leave a sub-cell gap around the maximized
    // window), and restoring must re-apply the interactive-resize hints (else resizing stops snapping
    // to the character grid until an unrelated font/DPI event refreshes them). Direct
    // QWindow::showMaximized()/showNormal() calls skip both, hence this invokable for QML. The
    // display-less fallbacks cover the pre-first-focus window, where no hints exist to maintain yet.
    if (_osWindow->visibility() == QQuickWindow::Visibility::Maximized)
    {
        if (_activeDisplay != nullptr)
            setWindowNormal(*_activeDisplay);
        else
            _osWindow->showNormal();
    }
    else
    {
        if (_activeDisplay != nullptr)
            setWindowMaximized(*_activeDisplay);
        else
        {
            showWithoutSizeIncrements(*_osWindow, &QWindow::showMaximized);
            _maximizedState = true;
        }
    }
}

void WindowController::minimizeWindow()
{
    if (_osWindow != nullptr)
        _osWindow->showMinimized();
}

bool WindowController::isMinimized() const noexcept
{
    return _osWindow != nullptr && _osWindow->windowStates().testFlag(Qt::WindowMinimized);
}

bool WindowController::isExposed() const noexcept
{
    return _osWindow != nullptr && _osWindow->isVisible() && !isMinimized();
}

QScreen* WindowController::screen() const noexcept
{
    return _osWindow != nullptr ? _osWindow->screen() : nullptr;
}

void WindowController::requestNotification(QString const& title,
                                           QString const& body,
                                           std::function<void()> onClicked)
{
    _trayMessageClicked = std::move(onClicked);
    emit notificationRequested(title, body);
}

void WindowController::trayMessageClicked()
{
    raiseAndActivate();
    // Taken rather than kept: a message is clicked once.
    if (auto const onClicked = std::exchange(_trayMessageClicked, {}))
        onClicked();
}

void WindowController::raiseAndActivate()
{
    if (_osWindow != nullptr)
        window::raiseAndActivate(*_osWindow);
}

bool WindowController::resizeWindowForPage(session::DisplaySurface& requester,
                                           vtbackend::PageSize totalPageSize)
{
    if (!requester.hasSession())
        return false;

    auto const scale = requester.devicePixelRatio();
    auto const marginsDevice =
        geometry::scaled(session::toGeometryMargins(requester.session().profile().margins.value()), scale);
    // The pane's requirement as a logical extent (ceil side of the rounding law; chrome added later).
    auto const leafLogical = geometry::windowSizeForPage(
        totalPageSize,
        requester.cellSize(),
        marginsDevice,
        scale,
        geometry::Chrome {},
        session::configuredGutterWidth(
            requester.session().config(), requester.cellSize(), scale, requester.session().gutterChrome()));
    return applyContentDrivenResize(requester, leafLogical);
}

bool WindowController::resizeWindowForContentPixels(session::DisplaySurface& requester,
                                                    vtbackend::ImageSize contentDevicePx)
{
    if (!requester.hasSession())
        return false;
    return applyContentDrivenResize(
        requester, geometry::logicalSizeForDevicePixels(contentDevicePx, requester.devicePixelRatio()));
}

bool WindowController::applyContentDrivenResize(session::DisplaySurface& requester,
                                                geometry::LogicalSize leafContentLogical)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr)
        return false;

    if (osWindow->visibility() == QQuickWindow::Visibility::FullScreen
        || osWindow->visibility() == QQuickWindow::Visibility::Maximized)
    {
        // The window cannot resize while pinned to the screen. The application's column change (DECCOLM)
        // is NOT lost by refusing here: DECCOLM resizes the grid authoritatively on its own (see
        // Terminal::setMode(Columns132)), so the terminal is already the requested width and renders
        // correctly inside the maximized window. Leaving maximized to fit the window is a UX refinement
        // tracked separately — it needs Wayland-correct unmaximize/resize ordering (a naive
        // resize()-after-showNormal() is a fatal xdg-shell protocol error).
        display::displayLog()("Refusing content-driven window resize while fullscreen/maximized.");
        return false;
    }

    // Solve the pane tree: the content area must be large enough that THIS leaf receives its
    // requirement at fixed split ratios (identity for an unsplit tab).
    auto* tab = activeModelTab();
    auto* leaf = tab != nullptr && tab->rootPane() != nullptr && requester.hasSession()
                     ? tab->rootPane()->findLeaf(requester.session().modelSessionId())
                     : nullptr;
    if (leaf == nullptr)
    {
        display::displayLog()(
            "Refusing content-driven window resize: requesting pane is not in the active tab.");
        return false;
    }

    // Only the layout root's subtree is on screen (it is the zoomed leaf while zoomed, the whole tree
    // otherwise). A pane outside it has no geometry, so it must not size the window: honoring it would
    // resize the window to fit a grid nobody can see. Stated over the layout root rather than over zoom
    // so it stays true for any future reason the host renders a subtree.
    auto* const layoutRoot = tab->layoutRoot();
    if (!layoutRoot->contains(leaf))
    {
        display::displayLog()("Refusing content-driven window resize: requesting pane is not on screen.");
        return false;
    }

    // The gap, header and inset come from the same chrome tokens PaneNode.qml draws with, so solver and
    // canvas cannot diverge -- counted on this window's device-pixel grid, as the QML snaps them. The
    // layout root bounds the ratio walk: while zoomed it IS the leaf, so the leaf owns the whole content
    // area edge to edge and no split ratio, card or inset applies.
    auto const content = vtworkspace::contentSizeForLeaf(
        *leaf,
        vtworkspace::LayoutSize { .width = leafContentLogical.width, .height = leafContentLogical.height },
        _manager.app().splitChrome(osWindow->devicePixelRatio()),
        *layoutRoot);

    display::displayLog()("Content-driven window resize: leaf {}x{} -> content {}x{} + {} chrome.",
                          leafContentLogical.width,
                          leafContentLogical.height,
                          content.width,
                          content.height,
                          _chromeHeight);

    // Straddle guard for the DPR-settlement handler: a resize can move the window's center across a
    // mixed-DPR monitor boundary, whose DevicePixelRatioChange must NOT answer with another resize.
    // The flag covers the synchronous effects; the queued reset re-arms after the event settles.
    _inContentDrivenResize = true;
    osWindow->resize(content.width + chrome().width, content.height + _chromeHeight);
    platform::postToObject(this, [this]() { _inContentDrivenResize = false; });
    return true;
}

void WindowController::toggleFullScreen(session::DisplaySurface& requester)
{
    auto* osWindow = osWindowFor(requester);
    if (osWindow == nullptr)
        return;

    if (osWindow->visibility() != QQuickWindow::Visibility::FullScreen)
    {
        // Remember whether to restore into maximized on the way out.
        _maximizedState = osWindow->visibility() == QQuickWindow::Visibility::Maximized;
        showWithoutSizeIncrements(*osWindow, &QWindow::showFullScreen);
    }
    else if (_maximizedState)
    {
        showWithoutSizeIncrements(*osWindow, &QWindow::showMaximized);
    }
    else
    {
        // Restoring into normal (see setWindowNormal): re-establish the resize grid unconditionally
        // before showNormal() settles visibility().
        updateSizeHintsFor(requester, HintApplyMode::Full);
        osWindow->showNormal();
    }
}
// }}}

void WindowController::onDisplayDetached(display::TerminalDisplay* display) noexcept
{
    if (_activeDisplay == display)
        _activeDisplay = nullptr;
}

// {{{ PaneProxy tree
session::PaneProxy* WindowController::getProxy(vtworkspace::PaneId id)
{
    auto it = _paneProxies.find(id.value);
    if (it != _paneProxies.end())
        return it->second;
    auto* proxy = new session::PaneProxy(_manager, id);
    // Parent the proxy to this controller: the rebuild/close paths deleteLater() pruned proxies
    // explicitly, but a controller torn down through removeWindowController() alone (without a
    // preceding closeWindow(), e.g. in tests) would otherwise strand its live proxies.
    proxy->setParent(this);
    QQmlEngine::setObjectOwnership(proxy, QQmlEngine::CppOwnership);
    _paneProxies[id.value] = proxy;
    return proxy;
}

void WindowController::rebuildActiveTabPaneProxies()
{
    vtworkspace::Tab const* tab = activeModelTab();

    // Walk from rootPane(), NOT layoutRoot(): the liveness set below decides which proxies survive, and
    // every pane of the tab stays live even while a zoom hides all but one. Walking the layout root
    // instead would prune the hidden panes' proxies and tear their terminals down on every zoom.
    std::unordered_map<uint64_t, vtworkspace::Pane*> live;
    if (tab != nullptr)
    {
        tab->rootPane()->walkTree([&](vtworkspace::Pane& p) { live[p.id().value] = &p; });

        for (auto const& [idValue, p]: live)
        {
            auto* proxy = getProxy(vtworkspace::PaneId { idValue });
            // The tab id keys the proxy's write-backs (setRatio/activate) to exactly this tab.
            proxy->setPane(p, tab->id());
            if (p->isLeaf())
                proxy->setChildren(nullptr, nullptr);
            else
                proxy->setChildren(getProxy(p->first()->id()), getProxy(p->second()->id()));
            proxy->notifyChanged();
            proxy->notifyActiveChanged();
        }
    }

    for (auto it = _paneProxies.begin(); it != _paneProxies.end();)
    {
        if (!live.contains(it->first))
        {
            it->second->setPane(nullptr, vtworkspace::TabId {});
            it->second->deleteLater();
            it = _paneProxies.erase(it);
        }
        else
            ++it;
    }

    refreshActiveTabLayoutRoot();
}

void WindowController::notifyPaneSessionReplaced(vtworkspace::TabId tab, vtworkspace::PaneId leaf)
{
    // The proxies are the active tab's alone: another tab's leaf is read afresh when that tab is shown.
    auto const* active = activeModelTab();
    if (active != nullptr && active->id() == tab)
    {
        if (auto const it = _paneProxies.find(leaf.value); it != _paneProxies.end())
            it->second->notifyChanged();
        if (active->activePane() != nullptr && active->activePane()->id() == leaf)
            emit activeSessionChanged();
        // The new session is followed as the one it replaced was.
        refreshHeaderFollowers();
    }
    // Every role read through the tab's active session: the new one starts with no progress and no
    // records, and the ended one's must not linger in the strip.
    notifyTabRowChanged(tab,
                        { Roles::SessionIdRole,
                          Roles::TitleRole,
                          Roles::ProgressStateRole,
                          Roles::ProgressPercentageRole,
                          Roles::BadgeRole,
                          Roles::BadgeTextRole,
                          Roles::BadgeProgressRole });
}

void WindowController::refreshActiveTabLayoutRoot()
{
    // Render the tab's LAYOUT root, which is the tree root normally and the zoomed leaf while zoomed.
    // This one substitution is the whole of pane zoom on the view side: PaneNode.qml already gives a
    // leaf the entire area it is handed, so re-rooting the tree at that leaf full-screens it and drops
    // its siblings out of the scene — no visibility flag, no geometry override, no zoom-aware QML.
    //
    // Split out from the rebuild above because zoom moves the ROOT without touching the TREE: the
    // proxies are all still valid, so a zoom toggle costs one pointer swap rather than a full walk.
    auto* tab = activeModelTab();
    auto* newRoot = tab != nullptr ? getProxy(tab->layoutRoot()->id()) : nullptr;
    if (newRoot != _activeTabRootProxy)
    {
        _activeTabRootProxy = newRoot;
        emit activeTabRootPaneChanged();
        emit activeSessionChanged();
    }

    // Recounted here rather than with the root: a split under an unchanged root adds a pane too.
    auto const visible = tab != nullptr ? tab->layoutRoot()->leafCount() : 0;
    if (visible != _visiblePaneCount)
    {
        _visiblePaneCount = visible;
        emit visiblePaneCountChanged();
    }

    // Every caller -- the active tab, a split or close, a zoom -- may have changed whose header shows.
    refreshHeaderFollowers();
}

void WindowController::refreshHeaderFollowers()
{
    auto const* win = window();
    if (win == nullptr)
        return;

    // Whether a header shows at all is the same for every visible leaf: what is left of the decision is the
    // pane's geometry, which is QML's. A width that shows the directory and room for any height ask for
    // nothing the rule could refuse a header for.
    auto const header = resolvePaneHeader({
        .density = _manager.app().config().chromeDensity.value(),
        .reveal = _headerReveal,
        .visiblePanes = _visiblePaneCount,
        .width = CwdMinPaneWidth,
        .height = std::numeric_limits<double>::max(),
    });
    auto const* active = activeModelTab();
    auto const* shown =
        active != nullptr && header.content != PaneHeaderContent::Hidden ? active->layoutRoot() : nullptr;

    for (auto const row: std::views::iota(0, win->tabCount()))
    {
        auto* const tab = win->tabAt(row);
        if (tab == nullptr || tab->rootPane() == nullptr)
            continue;
        tab->rootPane()->walkTree([&](vtworkspace::Pane& pane) {
            auto* const session = pane.isLeaf() ? _manager.sessionForId(pane.session()) : nullptr;
            if (session == nullptr)
                return;
            if (shown != nullptr && shown->contains(&pane))
                session->startFollowingForegroundProcess(session::ProcessNameFollower::Header);
            else
                session->stopFollowingForegroundProcess(session::ProcessNameFollower::Header);
        });
    }
}

void WindowController::notifyActivePaneChanged()
{
    for (auto const& [id, proxy]: _paneProxies)
        proxy->notifyActiveChanged();
}

void WindowController::notifyRatioChanged(vtworkspace::PaneId splitNode)
{
    if (auto const it = _paneProxies.find(splitNode.value); it != _paneProxies.end())
        it->second->notifyRatioChanged();
}
// }}}

// {{{ ModelEvents hooks (Qt row/signal emissions on THIS controller's list-model)
void WindowController::onTabAboutToBeAdded(int index)
{
    beginInsertRows(QModelIndex(), index, index);
}

void WindowController::onTabAdded(int)
{
    endInsertRows();
    if (_chromeArea == window::ChromeArea::Tabs)
        emit chromeFocusChanged(); // the focused tab may have moved down a row
    emit countChanged();
    // The resolved tab-strip gate depends on the live tab count (Multiple mode): re-notify QML so the
    // strip re-shows when the count crosses 1.
    emit tabBarShouldShowChanged();
    refreshAllTabTitles();
}

void WindowController::onTabAboutToBeRemoved(int index)
{
    if (auto const* tab = tabAtRow(index); tab != nullptr)
        emit closeTabConfirmationWithdrawn(tab->id().value);
    // The tab well's focus belongs to a tab, not to a row: the tab itself going ends it.
    if (_chromeArea == window::ChromeArea::Tabs && _focusedTab && tabIdAtRow(index) == _focusedTab)
        _focusedTabRemoval = FocusedTabRemoval::Pending;
    beginRemoveRows(QModelIndex(), index, index);
}

void WindowController::onTabClosed()
{
    endRemoveRows();
    _badges.clear(); // Its badge goes with it.
    if (std::exchange(_focusedTabRemoval, FocusedTabRemoval::None) == FocusedTabRemoval::Pending)
        static_cast<void>(dropChromeFocus()); // Main.qml gives the terminal the keyboard on the signal below.
    else if (_chromeArea == window::ChromeArea::Tabs)
        emit chromeFocusChanged(); // the focused tab may have moved up a row
    emit countChanged();
    // See onTabAdded: re-notify so the strip re-hides in Multiple mode when the count falls back to 1.
    emit tabBarShouldShowChanged();
    emit activeTabIndexChanged();
    refreshAllTabTitles();
}

void WindowController::onTabAboutToBeMoved(int fromIndex, int toIndex)
{
    auto const destination = toIndex > fromIndex ? toIndex + 1 : toIndex;
    _tabMoveInProgress = beginMoveRows(QModelIndex(), fromIndex, fromIndex, QModelIndex(), destination);
}

void WindowController::onTabMoved()
{
    if (_tabMoveInProgress)
    {
        endMoveRows();
        _tabMoveInProgress = false;
    }
    if (_chromeArea == window::ChromeArea::Tabs)
        emit chromeFocusChanged();
    emit activeTabIndexChanged();
    refreshAllTabTitles();
}

void WindowController::onActiveTabChanged()
{
    // A real activation (the native menu, the palette, the daemon) takes the keyboard in the tab well with
    // it. A reorder or a background close never reaches here: they announce the active row through
    // activeTabIndexChanged() alone. The tab being closed under the focus is on its way out, not a target.
    if (_chromeArea == window::ChromeArea::Tabs && _focusedTabRemoval == FocusedTabRemoval::None)
        if (auto const active = tabIdAtRow(activeTabIndex()); active && active != _focusedTab)
        {
            _focusedTab = active;
            emit chromeFocusChanged();
        }
    emit activeTabIndexChanged();
    refreshActiveTabHighlight();
    rebuildActiveTabPaneProxies();
}

void WindowController::notifyTabRowChanged(vtworkspace::TabId tab, QList<Roles> const& roles)
{
    // Whatever changed -- its records, its panes -- may change its badge.
    _badges.drop(tab);
    // And a relabel asks the process in front afresh.
    if (roles.contains(Roles::TitleRole))
        _processNames.clear();
    auto const row = rowOfTab(tab);
    if (row < 0)
        return;

    auto roleIds = QList<int> {};
    roleIds.reserve(roles.size() + 1);
    for (auto const role: roles)
        roleIds.append(static_cast<int>(role));
    // The icon names the process the title asked for afresh, in the strip and on the sidebar's row.
    if (roles.contains(Roles::TitleRole))
    {
        roleIds.append(static_cast<int>(Roles::IconRole));
        noteSidebarChanged();
    }
    emit dataChanged(index(row), index(row), roleIds);
}

void WindowController::refreshActiveTabHighlight()
{
    // The badges too: the tab now in front has its panes' records seen, and a seen done or failed program
    // shows no more.
    _badges.clear();
    if (auto const rows = rowCount(); rows > 0)
        emit dataChanged(index(0),
                         index(rows - 1),
                         { static_cast<int>(Roles::IsActiveRole),
                           static_cast<int>(Roles::BadgeRole),
                           static_cast<int>(Roles::BadgeTextRole),
                           static_cast<int>(Roles::BadgeProgressRole) });
}

void WindowController::notifyAllTabRowsChanged(QList<Roles> const& roles)
{
    auto const rows = rowCount();
    if (rows <= 0)
        return;
    auto roleIds = QList<int> {};
    roleIds.reserve(roles.size());
    for (auto const role: roles)
        roleIds.append(static_cast<int>(role));
    emit dataChanged(index(0), index(rows - 1), roleIds);
}

void WindowController::refreshAllTabTitles()
{
    _processNames.clear();
    noteSidebarChanged(); // the rows' icons follow the strip's
    if (auto const rows = rowCount(); rows > 0)
        emit dataChanged(index(0),
                         index(rows - 1),
                         { static_cast<int>(Roles::TitleRole), static_cast<int>(Roles::IconRole) });
}

void WindowController::showHostingNotice(QString notice)
{
    if (_hostingNotice == notice)
        return;
    _hostingNotice = std::move(notice);
    emit hostingNoticeChanged();
}

void WindowController::updateStatusLine()
{
    // Per-window status-line fan-out (no _displayStates). Build THIS window's tab list once (identical for
    // every pane in the window), then publish it into every visible leaf session of every tab, with the
    // active-tab marker computed PER TAB — so each pane's indicator status line highlights the tab it
    // belongs to, and a rename/recolor in a background window still refreshes that window's status line.
    auto* win = window();
    if (win == nullptr)
        return;

    auto const tabCount = win->tabCount();
    auto const& resolver = _manager.model().sessionTitleResolver();

    std::vector<vtbackend::TabsInfo::Tab> tabs;
    tabs.reserve(static_cast<size_t>(tabCount));
    for (auto const row: std::views::iota(0, tabCount))
    {
        auto* tab = win->tabAt(row);
        if (tab == nullptr)
            continue;
        auto const color = tab->color().value_or(vtbackend::RGBColor { 0, 0, 0 });
        tabs.push_back({ .name = tab->title(resolver), .color = color });
    }

    for (auto const row: std::views::iota(0, tabCount))
    {
        auto* tab = win->tabAt(row);
        if (tab == nullptr)
            continue;
        // The marker is 1-based and identical for every pane of this tab (they share the tab's row).
        auto const marker = static_cast<size_t>(row) + 1;
        for (auto* session: _manager.sessionsOfTab(tab))
            session->terminal().setGuiTabInfoForStatusLine(
                vtbackend::TabsInfo { .tabs = tabs, .activeTabPosition = marker });
    }
}
// }}}

QVariantMap WindowController::activeStickyHeader() const
{
    auto const* const session = activeSession();
    return session != nullptr ? session->stickyHeader() : QVariantMap {};
}

void WindowController::jumpToActiveStickyHeader() const
{
    if (auto* const session = activeSession())
        session->jumpToStickyHeader();
}

void WindowController::followActiveStickyHeader()
{
    disconnect(_activeStickyHeaderConnection);
    if (auto* const session = activeSession())
        _activeStickyHeaderConnection = connect(session,
                                                &session::TerminalSession::stickyHeaderChanged,
                                                this,
                                                &WindowController::activeStickyHeaderChanged);
    emit activeStickyHeaderChanged();
}

} // namespace contour::window
