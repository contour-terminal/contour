// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/command/MenuBarTable.hpp>
#include <contour/command/Shortcut.hpp>
#include <contour/config/ConfigFwd.hpp>
#include <contour/config/TabBarMode.hpp>
#include <contour/platform/ColorConversion.hpp>
#include <contour/platform/WindowShadowGeometry.hpp>
#include <contour/test/ChromeSnapshotPlan.hpp>
#include <contour/test/MainWindowControllerMock.hpp>
#include <contour/test/QmlChromeStyle.hpp>
#include <contour/test/QmlMessageCapture.hpp>
#include <contour/test/QmlMocks.hpp>
#include <contour/window/ChromeFocus.hpp>
#include <contour/window/DaemonDriftModel.hpp>
#include <contour/window/DaemonExtensionConsentModel.hpp>
#include <contour/window/HeaderBarLayout.hpp>
#include <contour/window/HostChipState.hpp>
#include <contour/window/QtChromeKeys.hpp>
#include <contour/window/SaveLayoutCheck.hpp>
#include <contour/window/TabBadge.hpp>
#include <contour/window/WindowController.hpp>

#include <core/platform/Clock.hpp>

#include <QtCore/QAbstractListModel>
#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QUrl>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vthost/PermissionWire.hpp>
#include <vthost/client/ReleaseDrift.hpp>

namespace contour::test
{

/// The colour row 0 wears under snapshot::TabDecor::EveryBadge.
inline constexpr auto DecorTabColor = vtbackend::RGBColor { 0xE74856u };

/// One badged row under snapshot::TabDecor::EveryBadge.
struct DecorBadge
{
    window::TabBadgeKind kind = window::TabBadgeKind::None; ///< The badge the row shows.
    int progress = -1;                                      ///< Its progress percent; -1 for none.
};

/// The badges of rows 1, 2, ... under snapshot::TabDecor::EveryBadge: one per kind, Working at 40 %.
inline constexpr auto DecorBadges = std::array {
    DecorBadge { .kind = window::TabBadgeKind::Output, .progress = -1 },
    DecorBadge { .kind = window::TabBadgeKind::Working, .progress = 40 },
    DecorBadge { .kind = window::TabBadgeKind::Blocked, .progress = -1 },
    DecorBadge { .kind = window::TabBadgeKind::Done, .progress = -1 },
    DecorBadge { .kind = window::TabBadgeKind::Error, .progress = -1 },
    DecorBadge { .kind = window::TabBadgeKind::Bell, .progress = -1 },
};
static_assert(DecorBadges.size() + 1 == window::TabBadgeKindCount, "one decor row per badge kind");

/// How many tabs a scene under snapshot::TabDecor::EveryBadge lists: the coloured row 0 and one per kind.
inline constexpr auto DecorTabCount = static_cast<int>(window::TabBadgeKindCount);

/// How long row 0's title is under snapshot::TabDecor::LongTitle: longer than any tab is wide.
inline constexpr auto DecorLongTitleLength = 200;

/// Whether a mock window asks for the chrome's own window controls (WindowController's
/// needsClientFrameAffordances): a frameless window off macOS does.
enum class ClientFrameAffordances : uint8_t
{
    None = 0, ///< No window controls of ours: every Main.qml load case before the joined tabs.
    Drawn,    ///< The band draws its own window controls.
};

/// The shape a MockMainController is built in: what its window holds, fixed for its lifetime.
///
/// The defaults are the mock every Main.qml load case has always seen: two local tabs, a strip that is
/// always shown, and no pane tree or palette model.
struct MainWindowScene
{
    int tabCount = 2;                  ///< How many tabs the strip lists.
    QObject* rootPane = nullptr;       ///< The active tab's pane tree; borrowed, may be null.
    QObject* commandPalette = nullptr; ///< The command palette's model; borrowed, may be null.
    QString hostLabel {};              ///< The attached host; empty for a local window.
    QString hostingNotice {};          ///< The hosting notice the window starts with; empty for none.
    /// When the tab strip is shown, resolved against @c tabCount into the initial tabBarShouldShow.
    config::TabBarVisibility tabBarVisibility = config::TabBarVisibility::Always;
    snapshot::TabDecor decor = snapshot::TabDecor::Plain; ///< What the tabs carry beyond their titles.
    int activeTab = 0;                                    ///< The active tab's index.
    /// How the attached host's connection stands; read only while @c hostLabel names one.
    window::HostChipState hostChipState = window::HostChipState::Connected;
    config::TabBarPosition tabBarPosition = config::TabBarPosition::Top; ///< The configured tab-bar edge.
    snapshot::SnapshotDrift drift = snapshot::SnapshotDrift::None;       ///< Whether the daemon drifted.
    snapshot::SnapshotFrame frame = snapshot::SnapshotFrame::ClientBand; ///< Who draws the title area.
    /// What the OS reserves at the band's leading edge for its own window controls while the chrome draws
    /// the band (macOS's traffic lights); 0 under the native frame, which draws them in a bar of its own.
    qreal nativeControlsInset = 0;
    snapshot::SecureDecor secure = snapshot::SecureDecor::None; ///< Which tabs wait for a password.
    snapshot::ServedDecor served = snapshot::ServedDecor::None; ///< Which tab a daemon extension draws.
    /// Whether the band draws its own window controls.
    ClientFrameAffordances affordances = ClientFrameAffordances::None;
    /// How the window's chords are spelled (shortcutText()): the row's host spelling.
    command::ShortcutStyle shortcutStyle = command::ShortcutStyle::Text;
    /// The daemon the window's chip names; empty falls back to @c hostLabel, and then to an in-process
    /// window.
    QString daemonName {};
    /// Whether that daemon runs on this machine; a window attached to a host is remote whatever this says.
    window::DaemonLocality daemonLocality = window::DaemonLocality::Local;
};

/// @return The mark the served tab of a snapshot::ServedDecor::FirstTab scene carries.
[[nodiscard]] inline window::ServedMark servedSampleMark()
{
    return window::ServedMark { .extension = std::string { snapshot::ServedSampleExtension },
                                .title = std::string { snapshot::ServedSampleTitle },
                                .moduleDigest = std::string { snapshot::ServedSampleDigest } };
}

/// The client and daemon releases a drifted scene reports, as DaemonDriftModel_test assesses them.
inline constexpr auto DriftClientVersion = std::string_view { "0.8.2" };
inline constexpr auto DriftDaemonVersion = std::string_view { "0.8.1" };

/// Manager + WindowController in one mock: `terminalSessions` context property AND the object
/// Main.qml assigns to `win` (createWindowController returns this). The QAbstractListModel rows
/// feed the TitleBar's TabStrip like the production WindowController's model does.
class MockMainController: public MainWindowControllerMock
{
    Q_OBJECT
    Q_PROPERTY(int activeTabIndex READ activeTabIndex NOTIFY activeTabIndexChanged)
    // Mirrors WindowController's: the window's own daemon's drift, which its badge shows; none unless the
    // scene drifted.
    Q_PROPERTY(QObject* daemonDrift READ daemonDriftObject CONSTANT)
    // Mirrors WindowController's: the window's own daemon's extensions' questions, which its consent dialog
    // shows. A test drives it on a manual clock.
    Q_PROPERTY(QObject* daemonExtensionConsent READ daemonExtensionConsentObject CONSTANT)
    // Writable here so a test can let multimedia become ready after the window loaded, as it does in
    // production once the background probe finishes.
    Q_PROPERTY(bool multimediaReady READ multimediaReady NOTIFY multimediaReadyChanged)
    Q_PROPERTY(
        bool titleBarVisible READ titleBarVisible WRITE setTitleBarVisible NOTIFY titleBarVisibleChanged)
    // Mirrors WindowController's frame adapter: what the OS reserves for its own window controls, which
    // follows the frame (zero once show_title_bar hands the title area to the system).
    Q_PROPERTY(qreal nativeControlsInset READ nativeControlsInset NOTIFY nativeControlsInsetChanged)
    // Mirrors WindowController's: whether the band draws the window's controls (the scene's affordances).
    // A bool for QML, the QML-facing carve-out.
    Q_PROPERTY(bool needsClientFrameAffordances READ needsClientFrameAffordances CONSTANT)
    // Mirrors WindowController's corner decision (platform::windowCornerRadius) over the row radius and
    // the presentation a test sets, and the frame titleBarVisible names.
    Q_PROPERTY(int windowCornerRadius READ windowCornerRadius NOTIFY windowCornerRadiusChanged)
    // Mirrors WindowController's macOS frame hints, which Main.qml's `flags` read; false (no hint) unless a
    // test sets them, as it does to load the real Main.qml under Qt::ExpandedClientAreaHint.
    Q_PROPERTY(bool needsExpandedClientArea READ needsExpandedClientArea WRITE setNeedsExpandedClientArea
                   NOTIFY frameHintsChanged)
    // Mirrors WindowController::tabsAreGlass: whether the strip paints only the labels and publishes where
    // the glass goes (setTabGlassShapes, recorded in tabGlassShapes()). A bool, the QML-facing carve-out.
    Q_PROPERTY(bool tabsAreGlass READ tabsAreGlass NOTIFY frameHintsChanged)
    Q_PROPERTY(bool clearsTitleBarBackground READ clearsTitleBarBackground WRITE setClearsTitleBarBackground
                   NOTIFY frameHintsChanged)
    // Mirrors WindowController's role flags, which Main.qml's `flags` OR in; none unless a test sets them, as
    // the quick terminal's snapshot does.
    Q_PROPERTY(int roleFlags READ roleFlags WRITE setRoleFlags NOTIFY frameHintsChanged)
    // Tab-strip placement + resolved visibility, mirroring the production WindowController properties
    // Main.qml binds. Writable here so a test can flip them and re-load Main.qml to assert the layout.
    Q_PROPERTY(int tabBarPosition READ tabBarPosition WRITE setTabBarPosition NOTIFY tabBarPositionChanged)
    Q_PROPERTY(
        bool tabBarShouldShow READ tabBarShouldShow WRITE setTabBarShouldShow NOTIFY tabBarShouldShowChanged)
    Q_PROPERTY(int chromeHeight READ chromeHeight WRITE setChromeHeight NOTIFY chromeHeightChanged)
    Q_PROPERTY(QObject* activeTabRootPane READ activeTabRootPane CONSTANT)
    Q_PROPERTY(QObject* activeSession READ activeSession CONSTANT)
    // Mirrors WindowController's active sticky header (TerminalSession::stickyHeader's keys); writable here
    // so a test can say what the title band shows.
    Q_PROPERTY(QVariantMap activeStickyHeader READ activeStickyHeader WRITE setActiveStickyHeader NOTIFY
                   activeStickyHeaderChanged)
    // Mirrors WindowController's command-palette surface. Main.qml instantiates CommandPalette.qml
    // against this controller and Connections-targets its commandPaletteRequested signal, so the mock
    // must carry both — a missing signal is a QML warning, and the run-wide gate turns that into a
    // failure of the whole suite. A null model is what an unopened palette shows anyway.
    Q_PROPERTY(QObject* commandPalette READ commandPalette CONSTANT)
    // Ditto for the context-menu surface: Main.qml instantiates ActionContextMenu.qml against this
    // controller, binds its `entries` to contextMenuModel and Connections-targets contextMenuRequested.
    // An empty model is what a menu that has never been opened holds anyway.
    Q_PROPERTY(QVariantList contextMenuModel READ contextMenuModel NOTIFY contextMenuModelChanged)
    // Ditto for the title bar's own menu surface, which Main.qml instantiates alongside it.
    Q_PROPERTY(QVariantList titleBarContextMenuModel READ titleBarContextMenuModel NOTIFY
                   titleBarContextMenuModelChanged)
    // Mirrors WindowController's keyboard focus in the chrome, which Main.qml, the tab strip and the toolbar
    // read. Moved through focusTabWell() and leaveChrome(), as the production controller moves it.
    Q_PROPERTY(int chromeFocusArea READ chromeFocusArea NOTIFY chromeFocusChanged)
    Q_PROPERTY(int focusedTabIndex READ focusedTabIndex NOTIFY chromeFocusChanged)
    Q_PROPERTY(int focusedToolbarIndex READ focusedToolbarIndex NOTIFY chromeFocusChanged)
    Q_PROPERTY(bool sidebarHasFocus READ sidebarHasFocus NOTIFY chromeFocusChanged)
    // Mirrors WindowController's main menu: the header bar's menu button pops it (TitleBar.qml).
    Q_PROPERTY(QVariantList mainMenuModel READ mainMenuModel NOTIFY mainMenuModelChanged)
    // Mirrors WindowController's hosting notice; writable here so a test can raise it before the load.
    Q_PROPERTY(QString hostingNotice READ hostingNotice WRITE setHostingNotice NOTIFY hostingNoticeChanged)

  public:
    enum class Roles : std::uint16_t
    {
        DisplayRole = Qt::DisplayRole,
        TitleRole = Qt::UserRole + 1,
        ColorRole = Qt::UserRole + 2,
        IsActiveRole = Qt::UserRole + 3,
        PaneCountRole = Qt::UserRole + 4,
        SessionIdRole = Qt::UserRole + 5,
        NameRole = Qt::UserRole + 6,
        ZoomedRole = Qt::UserRole + 7,
        ProgressStateRole = Qt::UserRole + 8,
        ProgressPercentageRole = Qt::UserRole + 9,
        BadgeRole = Qt::UserRole + 10,
        BadgeTextRole = Qt::UserRole + 11,
        BadgeProgressRole = Qt::UserRole + 12,
        SecureRole = Qt::UserRole + 13,
        ServedByRole = Qt::UserRole + 14,
        ServedStripRole = Qt::UserRole + 15,
    };

    /// @param scene What the window holds; see MainWindowScene. Its pointers must outlive the mock.
    explicit MockMainController(MainWindowScene scene = {}):
        _scene { std::move(scene) },
        _tabs { std::ranges::to<std::vector<int>>(std::views::iota(0, _scene.tabCount)) },
        _nextTabId { _scene.tabCount },
        _activeTabId { _scene.activeTab >= 0 && _scene.activeTab < _scene.tabCount ? _scene.activeTab : -1 },
        _tabBarPosition { static_cast<int>(_scene.tabBarPosition) },
        _tabBarShouldShow { config::isTabBarShown(_scene.tabBarVisibility, _scene.tabCount) },
        _titleBarVisible { _scene.frame == snapshot::SnapshotFrame::NativeFrame },
        _hostingNotice { _scene.hostingNotice }
    {
        attachedHost = _scene.hostLabel;
        daemonName = _scene.daemonName;
        // A scene that names a host or a daemon is a daemon's window; one that names neither is in-process.
        daemonHosting = hostingNamed(_scene.hostLabel, _scene.daemonName);
        daemonLocality = _scene.daemonLocality;
        shortcutStyle = _scene.shortcutStyle;
        setHostChipState(static_cast<int>(_scene.hostChipState));
        // The band's inputs this mock owns, which the chip's place follows.
        for (auto const signal: { &MockMainController::tabBarShouldShowChanged,
                                  &MockMainController::tabBarPositionChanged,
                                  &MockMainController::titleBarVisibleChanged })
            connect(this, signal, this, &MockMainController::refreshChip);
        refreshChip();
        if (_scene.drift == snapshot::SnapshotDrift::Shown)
            _drift.show(vthost::client::assessDrift(
                DriftClientVersion, DriftDaemonVersion, vthost::client::LayoutAfterRestart::Lost));
    }

    /// @return Whether the scene's daemon drifted, so Main.qml is given the drift model.
    [[nodiscard]] bool hasDrift() const noexcept { return _scene.drift == snapshot::SnapshotDrift::Shown; }

    /// @return The drift model Main.qml's badge shows when the scene drifted.
    [[nodiscard]] window::DaemonDriftModel& daemonDrift() noexcept { return _drift; }

    /// @return The consent model Main.qml's DaemonExtensionConsentDialog shows.
    [[nodiscard]] window::DaemonExtensionConsentModel& daemonExtensionConsent() noexcept { return _consent; }

    /// @return The consent model, as WindowController::daemonExtensionConsent.
    [[nodiscard]] QObject* daemonExtensionConsentObject() noexcept { return &_consent; }

    /// The answers the consent dialog sent, in order.
    struct ConsentAnswer
    {
        std::string name;
        std::string grantDigest;
        vthost::GrantState answer;
    };
    std::vector<ConsentAnswer> consentAnswers;
    /// What the consent model's hold is timed on.
    core::platform::ManualClock consentClock { core::platform::SteadyTimePoint {} };
    /// The hold timers the consent model started, for a test to fire once it moved consentClock.
    std::vector<std::function<void()>> consentTimers;

    /// @return The drift model when the scene drifted, as WindowController::daemonDrift; null otherwise.
    [[nodiscard]] QObject* daemonDriftObject() noexcept { return hasDrift() ? &_drift : nullptr; }

    [[nodiscard]] int activeTabIndex() const noexcept { return rowOf(_activeTabId); }

  protected:
    /// @return The band decision's inputs from this mock's own frame, tab-bar gate and edge, over the base's.
    [[nodiscard]] window::TitleBandInputs titleBandInputs() const override
    {
        auto inputs = MainWindowControllerMock::titleBandInputs();
        inputs.frame = _titleBarVisible ? window::WindowFrame::NativeFrame : window::WindowFrame::ClientBand;
        inputs.strip = _tabBarShouldShow ? window::TabStripGate::Shown : window::TabStripGate::Hidden;
        inputs.position = static_cast<config::TabBarPosition>(_tabBarPosition);
        return inputs;
    }

  public:
    /// @return The focused window::ChromeArea as its underlying value.
    [[nodiscard]] int chromeFocusArea() const noexcept { return static_cast<int>(_chromeArea); }
    /// @return The focused tab's row while the tab well has focus, else -1.
    [[nodiscard]] int focusedTabIndex() const noexcept { return rowOf(_focusedTabId); }
    /// @return The identity of the focused tab while the tab well has focus, else -1. Rows move under it;
    /// this does not.
    [[nodiscard]] int focusedTabId() const noexcept { return _focusedTabId; }
    /// @return The identity of the tab on row @p row, or -1 when there is none.
    [[nodiscard]] int tabIdAt(int row) const noexcept
    {
        return row >= 0 && std::cmp_less(row, _tabs.size()) ? _tabs[static_cast<std::size_t>(row)] : -1;
    }
    /// @return The focused toolbar item's index while the toolbar has focus, else -1.
    [[nodiscard]] int focusedToolbarIndex() const noexcept { return _focusedToolbar; }
    /// Puts keyboard focus in the tab well, on tab @p tab, as the controller does for Ctrl+F6.
    /// @param tab The row of the focused tab.
    void focusTabWell(int tab)
    {
        _chromeArea = window::ChromeArea::Tabs;
        _focusedTabId = tabIdAt(tab);
        _focusedToolbar = -1;
        emit chromeFocusChanged();
    }
    /// Puts keyboard focus in the toolbar, on item @p item, as the controller does for the toolbar chord.
    /// @param item The index of the focused toolbar item.
    void focusToolbarItem(int item)
    {
        _chromeArea = window::ChromeArea::Toolbar;
        _focusedTabId = -1;
        _focusedToolbar = item;
        emit chromeFocusChanged();
    }
    /// @return Whether the keyboard is in the sidebar's tree.
    [[nodiscard]] bool sidebarHasFocus() const noexcept { return _chromeArea == window::ChromeArea::Sidebar; }
    /// Mirrors WindowController::focusSidebar(): puts keyboard focus in the sidebar's tree.
    Q_INVOKABLE void focusSidebar()
    {
        _chromeArea = window::ChromeArea::Sidebar;
        _focusedTabId = -1;
        _focusedToolbar = -1;
        emit chromeFocusChanged();
    }
    /// Mirrors WindowController::renameCurrentWorkspace(): shows the sidebar when it is hidden, puts the
    /// keyboard in it and asks for the editor.
    void renameCurrentWorkspace()
    {
        if (sidebarVisibility() == static_cast<int>(config::SidebarVisibility::Hidden))
            toggleSidebar();
        focusSidebar();
        emit workspaceRenameRequested();
    }
    /// Mirrors WindowController::leaveChrome(): what a pointer press or the terminal taking focus calls.
    Q_INVOKABLE void leaveChrome()
    {
        calls << QStringLiteral("leaveChrome");
        _chromeArea = window::ChromeArea::Terminal;
        _focusedTabId = -1;
        _focusedToolbar = -1;
        emit chromeFocusChanged();
    }
    /// Mirrors WindowController::activateSidebarRow(): the row is activated, and the keyboard goes to the
    /// terminal when it showed something.
    Q_INVOKABLE void activateSidebarRow(int row)
    {
        if (sidebarModel().activateRow(row) == window::sidebarrows::RowActivation::Shown)
            leaveChrome();
    }
    /// Records what the window reports it shows: how Main.qml tells the controller what there is to visit.
    /// Where Main.qml placed the sidebar's toggle; the mock has no pane menu to offer it in.
    Q_INVOKABLE void setSidebarToggleHost(QString const& host) { reportedSidebarToggleHost = host; }
    Q_INVOKABLE void setChromePresence(bool tabsShown, int toolbarItems)
    {
        reportedTabsShown = tabsShown;
        reportedToolbarItems = toolbarItems;
    }
    /// Records a key the chrome offered, and answers as the controller does for one it handles.
    /// @return Whether the key counts as handled: true unless a test set @c chromeKeysHandled to false.
    Q_INVOKABLE [[nodiscard]] bool chromeKey(int qtKey, int qtModifiers, QString const& text = {})
    {
        chromeKeys.emplace_back(qtKey, qtModifiers);
        if (mirrorsChromeKeys && _chromeArea == window::ChromeArea::Sidebar)
            return sidebarKey(qtKey, qtModifiers, text);
        if (mirrorsChromeKeys && _chromeArea == window::ChromeArea::Tabs)
        {
            // The two keys the controller answers by changing the model, whose announcements Main.qml must
            // not mistake for the user leaving the chrome.
            auto const alt = (qtModifiers & Qt::AltModifier) != 0;
            if (alt && (qtKey == Qt::Key_Left || qtKey == Qt::Key_Right))
            {
                // The focus is on the tab, so it goes with it: nothing is written here, as in the controller.
                auto const row = focusedTabIndex();
                auto const target = row + (qtKey == Qt::Key_Left ? -1 : 1);
                if (target >= 0 && std::cmp_less(target, _tabs.size()))
                    moveTab(row, target);
                return true;
            }
            if (qtKey == Qt::Key_Escape)
            {
                leaveChrome();
                return true;
            }
        }
        return chromeKeysHandled;
    }
    /// Records the confirmed close of the tab at @p row.
    Q_INVOKABLE void confirmCloseTab(quint64 tab) { calls << QStringLiteral("confirmCloseTab:%1").arg(tab); }
    /// Mirrors WindowController::activateTab(): makes tab @p index the active one.
    void setActiveTab(int index)
    {
        auto const id = tabIdAt(index);
        if (id < 0 || _activeTabId == id)
            return;
        _activeTabId = id;
        emitActiveRoleChanged();
        announceActivation();
    }
    /// What a tab arriving in this window does to the rows, as the model announces an insert.
    enum class TabActivation : std::uint8_t
    {
        Keep,    ///< The active tab stays; the strip only gains a row.
        Activate ///< The new tab becomes the active one, as a tab moved in from another window does.
    };
    /// Mirrors WindowController::onTabAboutToBeAdded()/onTabAdded(): a new tab takes row @p row.
    /// @param row        Where the tab goes.
    /// @param activation Whether the model activates it.
    /// @return The identity of the new tab.
    int insertTab(int row, TabActivation activation)
    {
        auto const at = std::clamp(row, 0, static_cast<int>(_tabs.size()));
        auto const id = _nextTabId++;
        beginInsertRows(QModelIndex(), at, at);
        _tabs.insert(_tabs.begin() + at, id);
        endInsertRows();
        if (_chromeArea == window::ChromeArea::Tabs)
            emit chromeFocusChanged(); // the focused tab may have moved down a row
        if (activation == TabActivation::Activate)
        {
            _activeTabId = id;
            emitActiveRoleChanged();
            announceActivation();
        }
        else
            emitActiveRoleChanged();
        return id;
    }
    [[nodiscard]] QString const& hostingNotice() const noexcept { return _hostingNotice; }
    void setHostingNotice(QString notice)
    {
        if (_hostingNotice != notice)
        {
            _hostingNotice = std::move(notice);
            emit hostingNoticeChanged();
        }
    }
    /// Mirrors WindowController::dismissHostingNotice(): what the bar's Dismiss button calls.
    Q_INVOKABLE void dismissHostingNotice() { setHostingNotice({}); }
    [[nodiscard]] bool multimediaReady() const noexcept { return _multimediaReady; }
    void setMultimediaReady(bool ready)
    {
        if (_multimediaReady != ready)
        {
            _multimediaReady = ready;
            emit multimediaReadyChanged();
        }
    }
    /// @return Whether the system frame draws the title area (show_title_bar); false, frameless CSD, by
    /// default.
    [[nodiscard]] bool titleBarVisible() const noexcept { return _titleBarVisible; }
    /// What ToggleTitleBar does: hands the title area to the system frame, or takes it back.
    void setTitleBarVisible(bool visible)
    {
        if (_titleBarVisible != visible)
        {
            _titleBarVisible = visible;
            emit titleBarVisibleChanged();
            emit nativeControlsInsetChanged();
            emit windowCornerRadiusChanged();
        }
    }
    /// @return The window's top-corner radius, decided as WindowController decides it.
    [[nodiscard]] int windowCornerRadius() const noexcept
    {
        return platform::windowCornerRadius(_windowRadius,
                                            _presentation,
                                            _titleBarVisible ? platform::WindowDecoration::Server
                                                             : platform::WindowDecoration::Client);
    }
    /// Sets the chrome row's @c radii.window, which WindowController reads from the published provider.
    /// @param radius The row's window radius.
    void setWindowRadius(int radius)
    {
        _windowRadius = radius;
        emit windowCornerRadiusChanged();
    }
    /// Presents the window as the OS would report it (maximised, full screen, ...).
    /// @param presentation The window's presentation.
    void setPresentation(platform::WindowPresentation presentation)
    {
        _presentation = presentation;
        emit windowCornerRadiusChanged();
    }
    /// @return The scene's inset while the chrome draws the band, and 0 under the native frame.
    [[nodiscard]] qreal nativeControlsInset() const noexcept
    {
        return _titleBarVisible ? 0 : _scene.nativeControlsInset;
    }
    /// @return Whether the band draws the window's controls.
    [[nodiscard]] bool needsClientFrameAffordances() const noexcept
    {
        return _scene.affordances == ClientFrameAffordances::Drawn;
    }
    /// Moves the OS's window controls, as WindowController's frame adapter reports once the band's
    /// title-bar growth changed (Minimal's bare band detaches the compact toolbar: 84 -> 78 pt).
    /// @param inset What the OS reserves while the chrome draws the band.
    void setNativeControlsInset(qreal inset)
    {
        if (_scene.nativeControlsInset == inset)
            return;
        _scene.nativeControlsInset = inset;
        emit nativeControlsInsetChanged();
    }

    [[nodiscard]] int roleFlags() const noexcept { return _roleFlags; }
    void setRoleFlags(int flags)
    {
        if (_roleFlags != flags)
        {
            _roleFlags = flags;
            emit frameHintsChanged();
        }
    }

    [[nodiscard]] bool needsExpandedClientArea() const noexcept { return _needsExpandedClientArea; }
    void setNeedsExpandedClientArea(bool needed)
    {
        if (_needsExpandedClientArea != needed)
        {
            _needsExpandedClientArea = needed;
            emit frameHintsChanged();
        }
    }
    /// @return Whether the operating system draws the tabs as glass; a test turns it on.
    [[nodiscard]] bool tabsAreGlass() const noexcept { return _tabsAreGlass; }
    /// Has the operating system draw the tabs as glass, or the strip paint them again.
    void setTabsAreGlass(bool glass)
    {
        if (_tabsAreGlass != glass)
        {
            _tabsAreGlass = glass;
            emit frameHintsChanged();
        }
    }
    /// Records where the strip lays out the glass tabs, as WindowController::setTabGlassShapes reads them.
    Q_INVOKABLE void setTabGlassShapes(QVariantList const& shapes) { _tabGlassShapes = shapes; }
    /// @return The glass tabs the strip published last.
    [[nodiscard]] QVariantList const& tabGlassShapes() const noexcept { return _tabGlassShapes; }
    [[nodiscard]] bool clearsTitleBarBackground() const noexcept { return _clearsTitleBarBackground; }
    void setClearsTitleBarBackground(bool clears)
    {
        if (_clearsTitleBarBackground != clears)
        {
            _clearsTitleBarBackground = clears;
            emit frameHintsChanged();
        }
    }

    [[nodiscard]] int tabBarPosition() const noexcept { return _tabBarPosition; }
    void setTabBarPosition(int position)
    {
        if (_tabBarPosition != position)
        {
            _tabBarPosition = position;
            emit tabBarPositionChanged();
        }
    }
    [[nodiscard]] bool tabBarShouldShow() const noexcept { return _tabBarShouldShow; }
    void setTabBarShouldShow(bool show)
    {
        if (_tabBarShouldShow != show)
        {
            _tabBarShouldShow = show;
            emit tabBarShouldShowChanged();
        }
    }
    [[nodiscard]] int chromeHeight() const noexcept { return _chromeHeight; }
    void setChromeHeight(int height)
    {
        if (_chromeHeight != height)
        {
            _chromeHeight = height;
            emit chromeHeightChanged();
        }
    }
    [[nodiscard]] QObject* activeTabRootPane() const noexcept { return _scene.rootPane; }
    [[nodiscard]] QObject* activeSession() const noexcept { return nullptr; }
    [[nodiscard]] QVariantMap const& activeStickyHeader() const noexcept { return _activeStickyHeader; }
    void setActiveStickyHeader(QVariantMap header)
    {
        if (_activeStickyHeader != header)
        {
            _activeStickyHeader = std::move(header);
            emit activeStickyHeaderChanged();
        }
    }
    /// Counts the clicks on the title band's jump link, which the production controller answers through
    /// the active session.
    Q_INVOKABLE void jumpToActiveStickyHeader() { ++stickyJumps; }
    int stickyJumps = 0; ///< How often the band's jump link was clicked.
    [[nodiscard]] QObject* commandPalette() const noexcept { return _scene.commandPalette; }
    /// Records what the palette ran. ShowAbout is dispatched for real (WindowController::runCommand ->
    /// the manager -> showAbout()), so a test can watch a picked command open a dialog of its own.
    Q_INVOKABLE void runCommand(QString const& id)
    {
        ranCommands << id;
        if (id == QStringLiteral("ShowAbout"))
            showAbout();
    }
    /// Counts the requests for the switcher, which the production controller answers by running ShowSwitcher.
    Q_INVOKABLE void showSwitcher() { ++switcherRequests; }
    int switcherRequests = 0; ///< How often the host chip asked for the switcher.
    QStringList ranCommands;  ///< The ids runCommand() was called with, oldest first.
    /// Mirrors WindowController::openCommandPalette(): what the manager calls for the
    /// OpenCommandPalette action, and what makes Main.qml's popup appear.
    Q_INVOKABLE void openCommandPalette() { emit commandPaletteRequested(); }

    [[nodiscard]] QVariantList const& contextMenuModel() const { return _contextMenuModel; }
    /// Publishes the rows the terminal's menu shows when opened, as WindowController republishes them.
    void setContextMenuModel(QVariantList model)
    {
        _contextMenuModel = std::move(model);
        emit contextMenuModelChanged();
    }
    [[nodiscard]] QVariantList titleBarContextMenuModel() const { return {}; }
    Q_INVOKABLE void openTitleBarContextMenu() { emit titleBarContextMenuRequested(); }
    Q_INVOKABLE void triggerTitleBarContextMenuAction(int /*actionId*/) {}
    /// The main menu WindowController publishes for a window in its starting state: the menu bar's menus,
    /// resolved against the default bindings the same way (window::resolveMenuTree).
    [[nodiscard]] QVariantList mainMenuModel() const
    {
        auto menu = window::PublishedContextMenu {};
        menu.publish(
            window::resolveMenuTree(command::buildMenuBar(command::MenuBarState {}), config::Config {}));
        return menu.model;
    }
    Q_INVOKABLE void triggerMainMenuAction(int /*actionId*/) {}
    /// Records which header-bar item was activated (window::HeaderBarItem's value); the main menu's opens
    /// the menu, as WindowController's does.
    Q_INVOKABLE void activateHeaderBarItem(int item, QPointF /*windowPosition*/)
    {
        activatedHeaderBarItems.push_back(item);
        if (item == static_cast<int>(window::HeaderBarItem::MainMenu))
            emit mainMenuRequested();
    }
    std::vector<int> activatedHeaderBarItems; ///< The items activateHeaderBarItem() was called with.
    Q_INVOKABLE void triggerContextMenuAction(int) {}
    /// Mirrors WindowController::openContextMenu(): what the manager calls for the OpenContextMenu
    /// action, and what makes Main.qml pop the terminal's right-click menu.
    Q_INVOKABLE void openContextMenu() { emit contextMenuRequested(); }
    /// Mirrors WindowController::contextMenuAnchor(): where the menu was asked to open, a null point for the
    /// pointer.
    [[nodiscard]] Q_INVOKABLE QPointF contextMenuAnchor() const noexcept { return _contextMenuAnchor; }
    /// Sets the point contextMenuAnchor() answers with, as openBlockMenu() does for the production one.
    void setContextMenuAnchor(QPointF anchor) noexcept { _contextMenuAnchor = anchor; }

    // The startup sequence Main.qml's Component.onCompleted drives, recorded for the order check.
    Q_INVOKABLE QObject* createWindowController()
    {
        calls << QStringLiteral("createWindowController");
        return this;
    }
    Q_INVOKABLE void bindWindow(QObject* osWindow)
    {
        calls << QStringLiteral("bindWindow");
        boundWindow = osWindow;
    }
    Q_INVOKABLE void createNewTab() { calls << QStringLiteral("createNewTab"); }
    Q_INVOKABLE void showInitial() { calls << QStringLiteral("showInitial"); }
    // No tear-off is staged in the plain startup test, so the window creates its own first tab.
    Q_INVOKABLE bool consumePendingTransplant(QObject*)
    {
        calls << QStringLiteral("consumePendingTransplant");
        return false;
    }
    // Not attached in these tests, so no daemon workspace is adopted (the window falls through).
    Q_INVOKABLE bool consumeAttachWindow(QObject*)
    {
        calls << QStringLiteral("consumeAttachWindow");
        return false;
    }
    // No startup layout is configured in these tests, so the window creates its own first tab.
    Q_INVOKABLE bool consumeDefaultLayout(QObject*)
    {
        calls << QStringLiteral("consumeDefaultLayout");
        return false;
    }

    Q_INVOKABLE void closeWindow() { calls << QStringLiteral("closeWindow"); }
    /// Mirrors WindowController::askBeforeClosingWindow(): asks when the test says something runs.
    Q_INVOKABLE [[nodiscard]] bool askBeforeClosingWindow() const noexcept { return asksBeforeClosing; }
    /// Mirrors WindowController::confirmRequestedClose(): records the answer.
    Q_INVOKABLE void confirmRequestedClose() { calls << QStringLiteral("confirmRequestedClose"); }
    bool asksBeforeClosing = false; ///< What askBeforeClosingWindow() answers.
    Q_INVOKABLE [[nodiscard]] bool canCloseWindow() const noexcept { return true; }
    Q_INVOKABLE void toggleTitleBar() {}
    /// Mirrors WindowController::tabColorPalette(): the colours the flyout offers, the mock's menu palette.
    Q_INVOKABLE [[nodiscard]] QVariantList tabColorPalette() const
    {
        auto colors = QVariantList {};
        for (auto const color: MockTabPalette)
            colors.append(platform::toQColor(color));
        return colors;
    }
    /// Mirrors WindowController::tabBackgroundColor(): the WT-style fill of a coloured native Flat tab.
    Q_INVOKABLE [[nodiscard]] QColor tabBackgroundColor(QColor const& tabColor,
                                                        QColor const& rowBackground,
                                                        bool active,
                                                        bool hovered,
                                                        bool windowActive) const
    {
        return mockTabBackgroundColor(tabColor, rowBackground, active, hovered, windowActive);
    }
    /// Mirrors WindowController::tabTextColor(): the label that reads on a coloured fill.
    Q_INVOKABLE [[nodiscard]] QColor tabTextColor(QColor const& tabBackground) const
    {
        return mockTabTextColor(tabBackground);
    }
    Q_INVOKABLE void activateTab(int) {}
    /// Mirrors WindowController::moveTab(): the active tab goes with the tab, and the model always announces
    /// the active row, as WindowController::onTabMoved() does.
    Q_INVOKABLE void moveTab(int from, int to)
    {
        auto const count = static_cast<int>(_tabs.size());
        if (from < 0 || from >= count || to < 0 || to >= count || from == to)
            return;
        // The rows move, then the focus is announced, then the active row: the controller's order, which
        // the strip's delegates see (onTabAboutToBeMoved(), onTabMoved()).
        beginMoveRows(QModelIndex(), from, from, QModelIndex(), to > from ? to + 1 : to);
        auto const id = _tabs[static_cast<std::size_t>(from)];
        _tabs.erase(_tabs.begin() + from);
        _tabs.insert(_tabs.begin() + to, id);
        endMoveRows();
        if (_chromeArea == window::ChromeArea::Tabs)
            emit chromeFocusChanged();
        emitActiveRoleChanged();
        emit activeTabIndexChanged();
    }
    Q_INVOKABLE void setTabName(int, QString const&) {}
    Q_INVOKABLE void beginActiveTabTitleEdit() { emit tabTitleEditRequested(0); }
    Q_INVOKABLE void beginActiveTabColorPick() { emit tabColorPickRequested(0); }
    Q_INVOKABLE void beginSaveLayoutPrompt() { emit saveLayoutRequested(); }
    Q_INVOKABLE void saveLayoutAs(QString const& name) { savedLayouts << name; }
    /// Mirrors WindowController::replaceLayout(), recording the name.
    Q_INVOKABLE void replaceLayout(QString const& name) { replacedLayouts << name; }
    /// Mirrors WindowController::checkLayoutName() against @c existingLayouts.
    [[nodiscard]] Q_INVOKABLE QVariantMap checkLayoutName(QString const& name, bool replace) const
    {
        auto const trimmed = name.trimmed();
        return window::WindowController::layoutCheckMap(
            window::checkLayoutName(trimmed.toStdString(),
                                    existingLayouts,
                                    replace ? window::LayoutReplace::Replace : window::LayoutReplace::Keep),
            trimmed);
    }
    /// Mirrors WindowController::layoutSummary() over @c layoutTabs and @c layoutPanes.
    [[nodiscard]] Q_INVOKABLE QString layoutSummary() const
    {
        return QString::fromStdString(window::layoutSummaryText(layoutTabs, layoutPanes));
    }
    int layoutTabs = 1;                       ///< The tabs layoutSummary() counts.
    int layoutPanes = 1;                      ///< Their panes.
    std::vector<std::string> existingLayouts; ///< The layouts checkLayoutName() reads as taken.
    QStringList savedLayouts;                 ///< Every saveLayoutAs(), in order.
    QStringList replacedLayouts;              ///< Every replaceLayout(), in order.
    Q_INVOKABLE void setTabColor(int, QColor const&) {}
    Q_INVOKABLE void resetTabColor(int) {}
    /// A workspace colour the sidebar's picker asked for (setWorkspaceColor()), or a reset (no colour).
    struct WorkspaceColorCall
    {
        quint64 workspace = 0;       ///< The workspace's id.
        std::optional<QColor> color; ///< The colour; none for resetWorkspaceColor().
    };
    std::vector<WorkspaceColorCall>
        workspaceColorCalls; ///< Every setWorkspaceColor() and resetWorkspaceColor().
    /// Mirrors WindowController::setWorkspaceColor(): records the call.
    Q_INVOKABLE void setWorkspaceColor(quint64 workspace, QColor const& color)
    {
        workspaceColorCalls.push_back({ .workspace = workspace, .color = color });
    }
    /// Mirrors WindowController::resetWorkspaceColor(): records the call.
    Q_INVOKABLE void resetWorkspaceColor(quint64 workspace)
    {
        workspaceColorCalls.push_back({ .workspace = workspace, .color = std::nullopt });
    }
    /// A tab colour the sidebar's picker asked for by id (setTabColorOf()), or a reset (no colour).
    struct TabColorCall
    {
        quint64 tab = 0;             ///< The tab's id.
        std::optional<QColor> color; ///< The colour; none for resetTabColorOf().
    };
    std::vector<TabColorCall> tabColorCalls; ///< Every setTabColorOf() and resetTabColorOf().
    /// Mirrors WindowController::setTabColorOf(): records the call.
    Q_INVOKABLE void setTabColorOf(quint64 tab, QColor const& color)
    {
        tabColorCalls.push_back({ .tab = tab, .color = color });
    }
    /// Mirrors WindowController::resetTabColorOf(): records the call.
    Q_INVOKABLE void resetTabColorOf(quint64 tab)
    {
        tabColorCalls.push_back({ .tab = tab, .color = std::nullopt });
    }
    /// Mirrors WindowController::tabWorkingDirectory(): what TabItem's hover tooltip asks for the
    /// hovered tab, which a shown window's tab strip can be. No session runs anywhere, so none.
    Q_INVOKABLE [[nodiscard]] QString tabWorkingDirectory(int /*index*/) const { return {}; }
    /// Mirrors WindowController::closeTabAtIndex() as far as the window sees it: the model announces the
    /// active row after every close, whichever tab went (WindowController::onTabClosed()).
    Q_INVOKABLE void closeTabAtIndex(int index)
    {
        calls << QStringLiteral("closeTabAtIndex:%1").arg(index);
        auto const id = tabIdAt(index);
        if (id < 0)
            return;
        // The focus ends only when its own tab goes, after the row is gone (onTabAboutToBeRemoved(),
        // onTabClosed()).
        auto const endsFocus = _chromeArea == window::ChromeArea::Tabs && _focusedTabId == id;
        beginRemoveRows(QModelIndex(), index, index);
        _tabs.erase(_tabs.begin() + index);
        if (_activeTabId == id)
            _activeTabId =
                _tabs.empty() ? -1 : _tabs[std::min(static_cast<std::size_t>(index), _tabs.size() - 1)];
        endRemoveRows();
        if (endsFocus)
        {
            _chromeArea = window::ChromeArea::Terminal;
            _focusedTabId = -1;
            emit chromeFocusChanged();
        }
        else if (_chromeArea == window::ChromeArea::Tabs)
            emit chromeFocusChanged(); // the focused tab may have moved up a row
        emitActiveRoleChanged();
        emit activeTabIndexChanged();
    }
    Q_INVOKABLE void closeOtherTabs(int) {}
    Q_INVOKABLE void closeTabsToRight(int) {}

    // {{{ QAbstractListModel (feeds the TabStrip delegates)
    [[nodiscard]] int rowCount(QModelIndex const& = QModelIndex()) const override
    {
        return static_cast<int>(_tabs.size());
    }
    [[nodiscard]] QVariant data(QModelIndex const& index, int role) const override
    {
        if (index.row() < 0 || index.row() >= static_cast<int>(_tabs.size()))
            return {};
        auto const badge = decorBadge(index.row());
        switch (static_cast<Roles>(role))
        {
            case Roles::TitleRole: return title(index.row());
            case Roles::NameRole: return QString();
            case Roles::ColorRole: return color(index.row());
            case Roles::IsActiveRole: return index.row() == activeTabIndex();
            case Roles::PaneCountRole: return 1;
            case Roles::SessionIdRole: return tabIdAt(index.row());
            case Roles::ZoomedRole: return false;
            // 0 = ProgressState::Inactive: no operation in flight, so TabItem paints no bar.
            case Roles::ProgressStateRole:
            case Roles::ProgressPercentageRole: return 0;
            // TabBadgeKind::None unless the decor badges the row: nothing then competes for the slot.
            case Roles::BadgeRole: return static_cast<int>(badge.kind);
            case Roles::BadgeTextRole: return QString {};
            case Roles::BadgeProgressRole: return badge.progress;
            case Roles::SecureRole: return isLocked(index.row()) ? 1 : 0;
            // As WindowController says them: the description, and the strip window::servedChromeOf decides.
            case Roles::ServedByRole:
                return window::servedByText(window::servedChromeOf(
                    isServed(index.row()) ? std::optional { servedSampleMark() } : std::nullopt));
            case Roles::ServedStripRole:
                return window::servedStripText(window::servedChromeOf(
                    isServed(index.row()) ? std::optional { servedSampleMark() } : std::nullopt));
            default: return {};
        }
    }
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override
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
            { static_cast<int>(Roles::ServedByRole), "servedBy" },
            { static_cast<int>(Roles::ServedStripRole), "servedStrip" },
        };
    }
    // }}}

    QStringList calls;
    QObject* boundWindow = nullptr;
    /// What setChromePresence() was last told; nothing until Main.qml reports.
    bool reportedTabsShown = false;
    int reportedToolbarItems = -1;
    /// What setSidebarToggleHost() was last told; empty until Main.qml reports.
    QString reportedSidebarToggleHost;
    /// The keys chromeKey() was offered, as (Qt::Key, Qt::KeyboardModifiers), oldest first.
    std::vector<std::pair<int, int>> chromeKeys;
    /// What chromeKey() answers.
    bool chromeKeysHandled = true;
    /// Whether chromeKey() acts on Alt+Left, Alt+Right and Escape in the tab well as the controller does.
    bool mirrorsChromeKeys = false;

  signals:
    void activeTabIndexChanged();
    void titleBarVisibleChanged();
    void nativeControlsInsetChanged();
    void windowCornerRadiusChanged();
    void frameHintsChanged();
    void contextMenuModelChanged();
    void titleBarContextMenuModelChanged();
    void mainMenuModelChanged();
    void mainMenuRequested();
    void tabBarPositionChanged();
    void tabBarShouldShowChanged();
    void chromeHeightChanged();
    void multimediaReadyChanged();
    void hostingNoticeChanged();
    void activeStickyHeaderChanged();
    void chromeFocusChanged();
    /// Closing a busy tab asks first: the tab's id, its label and the running program (empty when unknown).
    void closeTabConfirmationRequested(quint64 tab, QString const& tabLabel, QString const& program);
    /// The tab the question was about is going away.
    void closeTabConfirmationWithdrawn(quint64 tab);
    /// A close that would end a running program asks: `{ heading, message, acceptText }`.
    void closeQuestionRequested(QVariantMap const& wording);
    /// What the question was about is going away.
    void closeQuestionWithdrawn();
    void tabTitleEditRequested(int /*index*/);
    // Matches TabItem's Connections handler; a missing signal here is a QML warning, not a silent no-op.
    void tabColorPickRequested(int /*index*/);
    /// Mirrors WindowController::workspaceColorPickRequested(): the sidebar opens its picker over the row.
    void workspaceColorPickRequested(quint64 workspace);
    /// Mirrors WindowController::sidebarTabColorPickRequested(): the sidebar opens its picker over tab row
    /// @p row, for tab @p tab.
    void sidebarTabColorPickRequested(int row, quint64 tab);

  private:
    /// Answers a key of the sidebar's tree as the controller does, through the same key table: Escape clears
    /// a typed filter or else leaves the chrome, a key the tree answers itself comes back as
    /// sidebarCommandRequested().
    bool sidebarKey(int qtKey, int qtModifiers, QString const& text)
    {
        auto const typed = text.size() == 1 && text.front().isPrint();
        auto key = window::chromeKeyOf(qtKey);
        if (key == window::ChromeKey::Other && typed)
            key = window::ChromeKey::Printable;
        auto const modifier = window::chromeModifierOf(Qt::KeyboardModifiers { qtModifiers });
        auto command = window::chromeCommandFor(window::ChromeArea::Sidebar, key, modifier);
        if (command == window::ChromeCommand::Leave && sidebarModel().isFiltered())
            command = window::ChromeCommand::ClearFilter;
        if (command == window::ChromeCommand::None)
            return false;
        if (command == window::ChromeCommand::Leave)
            leaveChrome();
        else
            emit sidebarCommandRequested(static_cast<int>(command), text);
        return true;
    }

    /// The title of row @p row: "Tab n", or a title too long for any tab on row 0 under LongTitle.
    [[nodiscard]] QString title(int row) const
    {
        if (_scene.decor == snapshot::TabDecor::LongTitle && row == 0)
            return { DecorLongTitleLength, QChar(u'w') };
        // A served tab is named by its extension's title, as the daemon names it.
        if (isServed(row))
            return QString::fromUtf8(snapshot::ServedSampleTitle);
        auto const id = static_cast<std::size_t>(tabIdAt(row));
        if (id < shownWorkspaceTabTitles.size())
            return shownWorkspaceTabTitles[id];
        return QStringLiteral("Tab %1").arg(tabIdAt(row) + 1);
    }

  public:
    /// The tabs' titles as the shown workspace's directory lists them, so the band (and the breadcrumb that
    /// reads it) names a tab as its sidebar row does; empty keeps "Tab n".
    std::vector<QString> shownWorkspaceTabTitles;

  private:
    /// The colour of row @p row: DecorTabColor on row 0 under EveryBadge, else none (transparent).
    [[nodiscard]] QColor color(int row) const
    {
        if (_scene.decor == snapshot::TabDecor::EveryBadge && row == 0)
            return platform::toQColor(DecorTabColor);
        return { Qt::transparent };
    }

    /// The badge of row @p row: rows 1, 2, ... carry DecorBadges under EveryBadge.
    /// @return Whether tab @p row waits for a password under the scene's SecureDecor: the active tab and the
    ///         last one.
    [[nodiscard]] bool isLocked(int row) const noexcept
    {
        switch (_scene.secure)
        {
            case snapshot::SecureDecor::None: break;
            case snapshot::SecureDecor::Locked: return row == _scene.activeTab || row == _scene.tabCount - 1;
        }
        return false;
    }

    /// @return Whether tab @p row is the scene's served tab: the first, under ServedDecor::FirstTab.
    [[nodiscard]] bool isServed(int row) const noexcept
    {
        switch (_scene.served)
        {
            case snapshot::ServedDecor::None: break;
            case snapshot::ServedDecor::FirstTab: return row == 0;
        }
        return false;
    }

    [[nodiscard]] DecorBadge decorBadge(int row) const
    {
        auto const slot = static_cast<std::size_t>(row) - 1;
        if (_scene.decor != snapshot::TabDecor::EveryBadge || row < 1 || slot >= DecorBadges.size())
            return {};
        return DecorBadges[slot];
    }

    /// @return The row of the tab @p id, or -1 when it is not in the strip.
    [[nodiscard]] int rowOf(int id) const noexcept
    {
        auto const found = std::ranges::find(_tabs, id);
        return id >= 0 && found != _tabs.end() ? static_cast<int>(found - _tabs.begin()) : -1;
    }

    /// Re-reads the IsActiveRole of every row, as the controller does when the active tab changes.
    void emitActiveRoleChanged()
    {
        if (!_tabs.empty())
            emit dataChanged(index(0),
                             index(static_cast<int>(_tabs.size()) - 1),
                             { static_cast<int>(Roles::IsActiveRole) });
    }

    /// The announcements of a real activation, in WindowController::onActiveTabChanged()'s order: a keyboard
    /// in the tab well goes to the activated tab, then the active row is announced.
    void announceActivation()
    {
        if (_chromeArea == window::ChromeArea::Tabs && _focusedTabId != _activeTabId)
        {
            _focusedTabId = _activeTabId;
            emit chromeFocusChanged();
        }
        emit activeTabIndexChanged();
    }

    MainWindowScene _scene;
    std::vector<int> _tabs; ///< The strip's rows, by tab identity; ids are minted once and never reused.
    int _nextTabId;
    int _activeTabId;
    int _chromeHeight = 0;
    window::ChromeArea _chromeArea = window::ChromeArea::Terminal;
    int _focusedTabId = -1; ///< The focused tab's identity, -1 outside the tab well.
    int _focusedToolbar = -1;
    int _tabBarPosition;    // seeded from the scene; 0 = Top, 1 = Bottom
    bool _tabBarShouldShow; // seeded from the scene's tab-bar visibility
    bool _titleBarVisible;  // seeded from the scene's frame
    int _windowRadius = 0;  // the row's radii.window, which a test sets
    platform::WindowPresentation _presentation = platform::WindowPresentation::Windowed;
    int _roleFlags = 0;                     // the window role's Qt flags, which a test sets
    bool _needsExpandedClientArea = false;  // Qt::ExpandedClientAreaHint, which a test sets
    bool _clearsTitleBarBackground = false; // Qt::NoTitleBarBackgroundHint, which a test sets
    bool _tabsAreGlass = false;             // WindowController::tabsAreGlass, which a test sets
    QVariantList _tabGlassShapes;           // What the strip published last.
    window::DaemonDriftModel _drift;
    window::DaemonExtensionConsentModel _consent {
        [this](std::string name, std::string grantDigest, vthost::GrantState answer) {
            consentAnswers.push_back(ConsentAnswer {
                .name = std::move(name), .grantDigest = std::move(grantDigest), .answer = answer });
        },
        consentClock,
        [this](QObject* /*context*/, std::chrono::milliseconds /*delay*/, std::function<void()> job) {
            consentTimers.push_back(std::move(job));
        }
    };
    bool _multimediaReady = false; // the background probe has not finished
    QString _hostingNotice;
    QVariantMap _activeStickyHeader;
    QVariantList _contextMenuModel;
    QPointF _contextMenuAnchor {};
};

/// Loads Main.qml offscreen against @p controller and returns the created root object: registers the
/// ContourTerminal stub type, pins the mock to C++ ownership, exposes it as `terminalSessions`, waits
/// for the component to finish loading, and asserts a diagnostic-free load. Every Main.qml load case
/// (startup ordering + the tab-strip layout cases) goes through here so the load protocol lives in one
/// place. Fails the enclosing test (via REQUIRE) if the component does not load cleanly.
/// @param engine     The QML engine (kept alive by the caller for the root's lifetime).
/// @param controller The mock manager + window controller to expose as `terminalSessions`.
/// @param warnings   Captures QML diagnostics emitted during the load.
/// @param chrome     The chrome row, font and window controls to install before the load.
/// @return The created root ApplicationWindow object.
[[nodiscard]] inline std::unique_ptr<QObject> loadMainWindow(QQmlEngine& engine,
                                                             MockMainController& controller,
                                                             QmlMessageCapture& warnings,
                                                             ChromeSetup const& chrome)
{
    qmlRegisterType<StubContourTerminal>("Contour.Terminal", 1, 0, "ContourTerminal");
    // createWindowController() returns `this` through a Q_INVOKABLE, which defaults the returned object
    // to JavaScript ownership — the engine's GC would delete the stack-allocated mock. Pin it, exactly
    // as the production manager pins its controllers.
    QQmlEngine::setObjectOwnership(&controller, QQmlEngine::CppOwnership);
    engine.rootContext()->setContextProperty("terminalSessions", &controller);

    // The chip's place follows the band, which the chrome row decides: the mock takes the row as the real
    // window's application does (ContourGuiApp::titleBandOf).
    controller.bandRow = installChromeStyle(engine, chrome)->titleBandRow();
    controller.refreshChip();
    QQmlComponent component(&engine, QUrl(QStringLiteral("qrc:/qt/qml/Contour/Ui/Main.qml")));
    while (component.status() == QQmlComponent::Loading)
        QCoreApplication::processEvents();
    if (!component.isReady())
        for (auto const& error: component.errors())
            UNSCOPED_INFO("Main.qml error: " << error.toString().toStdString());
    REQUIRE(component.isReady());

    std::unique_ptr<QObject> root(component.create());
    REQUIRE(root != nullptr);
    QCoreApplication::processEvents();
    // What the bindings unloaded while `win` resolved (a Loader deletes its item later) is gone, so a
    // findChild() sees only what the window shows.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

    for (auto const& w: warnings.messages())
        INFO("QML warning: " << w.toStdString());
    CHECK(warnings.count(isQmlDiagnostic) == 0);
    return root;
}

/// Loads Main.qml offscreen under the default chrome tokens (see installChromeStyle).
/// @param engine     The QML engine (kept alive by the caller for the root's lifetime).
/// @param controller The mock manager + window controller to expose as `terminalSessions`.
/// @param warnings   Captures QML diagnostics emitted during the load.
/// @return The created root ApplicationWindow object.
[[nodiscard]] inline std::unique_ptr<QObject> loadMainWindow(QQmlEngine& engine,
                                                             MockMainController& controller,
                                                             QmlMessageCapture& warnings)
{
    return loadMainWindow(engine, controller, warnings, defaultChromeSetup());
}

} // namespace contour::test
