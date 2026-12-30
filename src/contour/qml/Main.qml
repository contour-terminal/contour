// vim:syntax=qml
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import Qt.labs.platform
import Contour.Terminal

ThemedWindow
{
    id: appWindow
    // NOT visible at declaration: the window is sized BEFORE its first map (win.showInitial() below)
    // from the real cell metrics, so it never shows at Qt's default size and then jumps. showInitial()
    // also applies the profile's window state (normal/maximized/fullscreen) as the first map.
    visible: false

    // show_title_bar (exposed as terminalSessions.titleBarVisible, sourced from the active pane's display)
    // selects the WINDOW DECORATION on every OS:
    //   - true  -> native, server-side decoration: keep the native frame (no FramelessWindowHint) and
    //              let the OS draw the min/max/close controls. Our tab strip still renders, but without
    //              its own window controls (they would duplicate the native ones).
    //   - false -> frameless + full client-side decoration: our tab strip draws everything, including
    //              the window controls. This is the default.
    // The frame is also kept in sync from C++ (TerminalDisplay::applyNativeTitleBar) for the
    // ToggleTitleBar action and the initial profile value; binding it here keeps QML and C++ agreeing
    // on the same axis.
    // The per-OS-window controller (WindowController), minted from the manager in Component.onCompleted
    // below. All window-scoped bindings (tab strip, title bar, active session, implicit size) go through
    // `win` so each in-process OS window is independent. Null until onCompleted runs; the bindings below
    // guard with `win &&` / `win ?` so they evaluate safely during the brief startup window.
    property var win: null

    // Whether the window goes frameless is no longer the negation of show_title_bar: it is per-OS,
    // and comes from the frame policy the controller applies (platform/NativeWindowFrame.hpp).
    // Qt.FramelessWindowHint is exactly what costs a window its system drop shadow and its rounded
    // corners, so Windows and macOS withhold it and keep a real frame instead -- Windows zeroes that
    // frame in WM_NCCALCSIZE, macOS lets the content fill the title bar. Only the
    // Linux/BSD desktops go genuinely frameless, and there the shadow comes from the compositor
    // (platform/WindowShadow.hpp) rather than from the frame. On macOS, Qt.ExpandedClientAreaHint is what
    // lets the content fill that title bar: Qt owns the full-size content view and its safe area, the
    // frame adapter does not (needsExpandedClientArea is true there alone, so other platforms never
    // evaluate the hint). The band is the client's own paint (ruling S6: under AppKit's title-bar material
    // the title bar would take the band's clicks), so Qt.NoTitleBarBackgroundHint clears the title bar's
    // background behind it (clearsTitleBarBackground, true only under the hint above).
    // The window's role adds its own flags on top (WindowController::roleFlags): none for a normal window, a
    // frameless tool window for the quick terminal. Composed into the same OR, never replacing it.
    flags: Qt.Window | (win ? win.roleFlags : 0)
                     | ((win && win.needsFramelessHint) ? Qt.FramelessWindowHint : 0)
                     | ((win && win.needsExpandedClientArea) ? Qt.ExpandedClientAreaHint : 0)
                     | ((win && win.clearsTitleBarBackground) ? Qt.NoTitleBarBackgroundHint : 0)
    // Under that hint the title bar becomes the window's safe area, and an ApplicationWindow (Qt >= 6.9) pads
    // its content by the safe area -- which would push the band below the very title bar it fills. Zeroed
    // while the hint is set alone; a Binding rather than `topPadding: 0`, because before Qt 6.9 (still
    // supported off macOS) the property does not exist, and an inactive Binding never names it.
    Binding
    {
        target: appWindow
        property: "topPadding"
        value: 0
        when: !!(win && win.needsExpandedClientArea)
    }

    // Application window's background must be transparent in order to support transparent/semi-transparent
    // background in the terminal widgets.
    color: "transparent"

    // The custom tab strip is shown regardless of the decoration mode — only the window controls inside
    // it are dropped when the native frame provides them (see TitleBar.useCustomWindowControls). Tabs
    // remain reachable whether or not the native title bar is used.
    //
    // Tab-strip placement + visibility come from the profile via the window controller (win). Both are
    // aliased to window-level properties here so the `win`-null startup guard (and its default) lives in
    // ONE place; the TitleBar/content bindings below read these, never `win` directly.
    //   - tabBarPosition: 0 = Top (above the terminal content), 1 = Bottom (below it). Mirrors the
    //     config::TabBarPosition enumerator order; defaults to Top before `win` resolves.
    //   - tabBarShouldShow: the resolved Always / Never / Multiple gate (against the live tab count);
    //     defaults to shown before `win` resolves.
    property int tabBarPosition: win ? win.tabBarPosition : 0
    property bool tabBarShouldShow: win ? win.tabBarShouldShow : true
    // Where a sheet hangs from (KitDialog): the top of the content, below the band and the banners.
    readonly property real sheetTop: content.y

    // What is on screen now for the secure-input lock (window::SecureIndicatorRules), not what the gates
    // allow: a band that only appears while the pointer is on its edge (full screen) holds nothing.
    // Whether a title band rests on screen:
    readonly property bool bandOnScreen: appWindow.band.band === "shown" || appWindow.band.band === "pinned"
    // Whether tabs that can show the lock are on screen: in their own strip, or in the centre of a band that
    // is. Icon-only tabs (a narrow well) have no room for it, so they hold nothing.
    readonly property bool tabsOnScreen: (appWindow.band.tabBar === "shown" && tabsBar.tabsHostLock)
                                         || ((appWindow.band.centre === "tabs" || appWindow.band.centre === "chip+tabs")
                                             && appWindow.bandOnScreen && titleBar.tabsHostLock)

    // Whether the title band is on screen with the active tab's title in its middle: where a single pane's sticky
    // header lives (window::StickyHeaderHost), handed down by PaneNode like visiblePanes, as a
    // window::TitleBandPresence value.
    readonly property int titleBandPresence: appWindow.bandOnScreen && appWindow.band.centre === "title"
                                             ? chromeStyle.blocks.bandShown : chromeStyle.blocks.bandAbsent

    // Whether a pane without a header draws the lock in itself (window::SecureIndicatorRules): neither the
    // tabs nor a band are on screen to hold it. Each pane adds its own header's presence (PaneCard); handed
    // down by PaneNode like visiblePanes; a bool by the QML-facing carve-out, the rule's answer.
    readonly property bool secureLockInPane: chromeStyle.secureIndicatorSpots(
        chromeStyle.secureInputs.spotHidden,
        appWindow.tabsOnScreen ? chromeStyle.secureInputs.spotShown : chromeStyle.secureInputs.spotHidden,
        appWindow.bandOnScreen ? chromeStyle.secureInputs.spotShown : chromeStyle.secureInputs.spotHidden).pane === true

    // Whether a full-screen band rests below the menu bar AppKit reveals over the window's top, as a native
    // full-screen toolbar does: a revealed band always (the pointer at the edge has revealed the menu bar
    // too), a pinned one (an interrupted remote connection) only while the pointer rests on the edge --
    // otherwise the menu bar is hidden, and a band below its place would float over live rows.
    readonly property bool bandBelowMenuBar: appWindow.band.band === "reveal" || appWindow.pinnedBandBelowMenuBar
    readonly property bool pinnedBandBelowMenuBar: appWindow.band.band === "pinned" && revealEdgeHover.hovered

    // The band's WindowFrame and WindowMode, as the ints titleBand() and bandFill() take.
    readonly property int bandFrame: appWindow.win && appWindow.win.titleBarVisible ? 1 : 0
    readonly property int bandMode: appWindow.visibility === Window.FullScreen ? 1 : 0

    // Where the title band and the tabs go -- { band, bandEdge, centre, tabBar }, each by name -- from the
    // row's tab shape (UiStyleProvider::titleBand): who draws the frame (show_title_bar), whether the window
    // is in full screen, the tab-bar gate, the configured edge and the connection, whose interrupted
    // connection shows the band whatever the gate says. The ints are the enumerators' underlying values:
    // WindowFrame { ClientBand, NativeFrame }, WindowMode { Windowed, FullScreen }, TabStripGate { Hidden,
    // Shown }, TabBarPosition { Top, Bottom }, HostChipState, TabPlacement { Top, Sidebar } and
    // SidebarVisibility { Hidden, Shown }. Main.qml is the only caller.
    readonly property var band: chromeStyle.titleBand(appWindow.bandFrame,
                                                      appWindow.bandMode,
                                                      appWindow.tabBarShouldShow ? 1 : 0,
                                                      appWindow.tabBarPosition,
                                                      (appWindow.win && appWindow.win.hostLabel) || "",
                                                      (appWindow.win && appWindow.win.hostChipState) || 0,
                                                      (appWindow.win && appWindow.win.tabPlacement) || 0,
                                                      (appWindow.win && appWindow.win.sidebarVisibility) || 0)

    // The sidebar's toggle -- { host, label } -- from whether the sidebar is shown and where the band is
    // (UiStyleProvider::sidebarToggle): the band's leading end, or the sidebar's title row where the sidebar
    // takes that end, so it stays at one spot. Nothing for a window without a sidebar (a lightweight mock).
    readonly property var sidebarToggle: appWindow.win && appWindow.win.sidebar
        ? chromeStyle.sidebarToggle(appWindow.win.sidebarVisibility || 0, appWindow.band.band || "",
                                    appWindow.band.bandEdge || "")
        : ({})

    // Whether a full-screen band should be revealed: while the pointer is on the reveal edge -- which,
    // once revealed, grows to the band's resting rectangle, so a band still sliding in is not lost to a
    // pointer moving down onto it -- or on the band, while the band has a popup or an editor of its own
    // open, which live in the overlay where no hover reaches, and while keyboard focus is on one of its
    // controls.
    function bandRevealWanted() {
        return appWindow.band.band === "reveal"
               && (revealEdgeHover.hovered
                   || (titleBar.revealed && (titleBar.hovered || titleBar.engaged || titleBar.holdsFocus
                                             || titleBarContextMenu.visible)));
    }

    // Reveals the band at once, and conceals it only after a short grace, which forgives a pointer that
    // overshoots the band's edge. Imperative rather than a binding: whether the band's own hover counts
    // depends on whether it is revealed, and a binding reading its own result would be a loop.
    function updateBandReveal() {
        if (appWindow.bandRevealWanted()) {
            bandHideDelay.stop();
            titleBar.revealed = true;
        } else if (appWindow.band.band !== "reveal") {
            bandHideDelay.stop();
            titleBar.revealed = false;
        } else if (titleBar.revealed && !bandHideDelay.running) {
            bandHideDelay.start();
        }
    }
    onBandChanged: appWindow.updateBandReveal()

    Timer {
        id: bandHideDelay
        interval: chromeStyle.motion.standard
        onTriggered: if (!appWindow.bandRevealWanted()) titleBar.revealed = false
    }

    // Diagnostic lifecycle/notification traces below are routed through a category that is off by
    // default (Warning floor), so they stay silent during normal use (closing a window and firing a
    // notification are expected events) but can be re-enabled for debugging via
    // QT_LOGGING_RULES="contour.window.debug=true".
    LoggingCategory {
        id: windowLog
        name: "contour.window"
        defaultLogLevel: LoggingCategory.Warning
    }

    // The window title follows the ACTIVE PANE's session: focusing another pane changes
    // terminalSessions.activeSession (which emits activeSessionChanged on a pane-focus change as well as on
    // a tab switch), and this binding also re-evaluates when that session's own title changes. Empty string
    // covers the brief startup window before the first session resolves. A window attached to a remote host
    // (`contour client --host`) names it first, so it is never mistaken for a local one. windowTitle() reads
    // the window's host label in C++, out of the binding's sight: hostLabel is read here so the title follows
    // the window being bound to its link after it loaded (used, not merely mentioned, or the engine drops it).
    title: win && win.hostLabel !== undefined ? win.windowTitle(win.activeSession ? win.activeSession.title : "") : ""

    // Create the first session/tab on startup. This used to be done by vtui's one-shot
    // `session: terminalSessions.createSession()`; with the pane tree as the sole renderer, Main.qml mints
    // the initial session so activeTabRootPane becomes a non-null single-leaf proxy the PaneNode Loader
    // renders. createNewTab() creates the session in THIS window (the controller tags it with its
    // WorkspaceId).
    Component.onCompleted: {
        // Mint this OS window's controller BEFORE creating its first tab, so the tab's model events are
        // driven on this window's list-model.
        win = terminalSessions.createWindowController()
        // Bind the (still unmapped) window to the controller: adopts it as the geometry authority's
        // OS window, assigns the spawn target screen (the pre-show DPR predictor) and installs the
        // scale-settlement hooks.
        win.bindWindow(appWindow)
        // Declare the title-bar chrome to the controller. Window-geometry math (WM size hints,
        // programmatic window sizing, the initial size) uses this DECLARED value; measuring
        // window-minus-item instead is transiently wrong during relayout and structurally wrong in
        // splits.
        // The banner stack counts too: it takes rows from the terminal just as the strip does. A change
        // only refreshes the size hints -- it resizes no window, and no banner's height depends on the
        // window's -- so a banner coming or going cannot feed back into its own height.
        win.chromeHeight = Qt.binding(function() {
            return titleBar.effectiveHeight + tabsBar.effectiveHeight + bannerStack.height
        })
        // If this window was spawned to receive a torn-off tab (drag a tab onto the desktop),
        // adopt that tab as our sole tab instead of creating a fresh one — the dragged terminal
        // keeps running, no placeholder flash. Otherwise create the usual first tab. Either path
        // synchronously instantiates the pane tree -> TerminalDisplay -> renderer (headless cell
        // metrics), so showInitial() below can size the window from REAL metrics before the first map.
        if (!terminalSessions.consumePendingTransplant(win)
            && !terminalSessions.consumeAttachWindow(win)
            && !terminalSessions.consumeDefaultLayout(win))
            win.createNewTab()
        win.showInitial()
    }

    // Every pane or tab dropped on this window is taken, as a no-op where nothing above took it: the drag
    // then ends MoveAction, so IgnoreAction means a drop outside every Contour window, or a cancel
    // (WindowController.finishNodeDrag). Declared first, so every pane, tab and gap target sits above it and
    // is offered the drag before it.
    DropArea {
        id: windowDropCatchAll
        objectName: "windowDropCatchAll"
        anchors.fill: parent
        keys: [NodeDrag.mime]
        onDropped: (drop) => drop.accept(Qt.MoveAction)
    }

    // {{{ Custom title bar + terminal content
    TitleBar {
        id: titleBar
        objectName: "titleBar" // so offscreen layout tests can findChild() this item
        // Pinned to the top OR the bottom edge via a single `y` binding — never a pair of conditional
        // top/bottom anchors, which a Bottom->Top flip would leave BOTH set for an instant, stretching the
        // bar to the window's height and overriding the `height` binding below for good. See the scrollbar
        // in SessionChrome.qml for the full mechanism; it shipped that bug as a full-pane-wide bar.
        // left/right stay anchored: that pair is unconditional, so sizing the width is intended.
        // A full-screen band slides from above its resting place by its slideOffset.
        // Beside a sidebar that takes the window's full height (the source list), the band starts at its edge.
        anchors.left: sidebarSlot.besideBand ? sidebarSlot.right : parent.left
        anchors.right: parent.right
        y: titleBar.restingTop + titleBar.slideOffset
        // At the bottom edge, or at the top -- where a full-screen band rests below the menu bar AppKit
        // reveals over the window (bandBelowMenuBar), as the controller measured it; 0 off macOS.
        restingTop: appWindow.band.bandEdge === "bottom" ? parent.height - titleBar.height
                  : appWindow.bandBelowMenuBar ? ((appWindow.win && appWindow.win.titleBandRevealTop) || 0) : 0
        // A revealed band slides in and out; a pinned one slides between the top and its place below the
        // menu bar. Under Reduce Motion neither slides: the revealed band fades, the pinned one moves at once.
        Behavior on y {
            enabled: (titleBar.presence === "reveal" || titleBar.presence === "pinned")
                     && chromeStyle.motion.animates
            NumberAnimation {
                id: bandSlide // so offscreen tests can tell a slide from a jump without sampling y
                duration: chromeStyle.motion.standard
            }
        }
        // Shown per the band table: on macOS always (it carries the traffic lights), elsewhere per the
        // profile's tab_bar_visibility resolved against the live tab count (Always / Never / Multiple). When
        // hidden, height/effectiveHeight collapse to 0 so the content area (and the declared chrome height
        // feeding the geometry authority) reclaim it. A full-screen band overlays the top rows instead, so
        // it never takes room from the content (effectiveHeight 0) and is visible only while it reveals,
        // or still fading out.
        presence: appWindow.band.band
        // Nothing in the middle until `win` resolves: the band decided without it is a guess (no sidebar, no
        // placement, every tab count alike), and a strip built for that guess was thrown away mid-incubation as
        // the real band arrived ("Object or context destroyed during incubation").
        centre: appWindow.win ? appWindow.band.centre : "empty"
        // A concealed "reveal" band leaves the screen and the accessibility tree once it has slid away (or,
        // under Reduce Motion, faded out). A "pinned" one overlays the top rows like a revealed one, held there
        // while the remote connection is interrupted.
        visible: presence === "shown" || presence === "pinned"
                 || (presence === "reveal"
                     && (revealed || (chromeStyle.motion.animates ? y > -height : opacity > 0)))
        height: presence === "hidden" ? 0 : implicitHeight
        // The band's height as the window measured it, grown to the native title bar it covers (macOS);
        // `|| 0` (no measurement) keeps the token. The tabs bar below carries no traffic lights: it keeps
        // the token.
        measuredHeight: (appWindow.win && appWindow.win.titleBandHeight) || 0
        // The band's surface: this window's own (WindowController.titleBandFill), which is the row's for the
        // frame and mode it is drawn in and the centre titleBand() answered -- unless the window's frame hosts
        // no material or its material failed. A controller that publishes none (a lightweight mock) takes the
        // row's. Reads paletteRevision first, since the fill reads the palette.
        fill: chromeStyle.paletteRevision < 0 ? "transparent"
              : chromeStyle.bandFillColor(appWindow.win?.titleBandFill
                                          ?? chromeStyle.bandSurfaceFill(appWindow.bandFrame, appWindow.bandMode,
                                                                         appWindow.band.centre || ""))
        readonly property real effectiveHeight: presence === "shown" ? implicitHeight : 0
        onHoveredChanged: appWindow.updateBandReveal()
        onEngagedChanged: appWindow.updateBandReveal()
        onHoldsFocusChanged: appWindow.updateBandReveal()
        // Declared after the content area below, so a positive z keeps the bar above it. The terminal now
        // renders through a scene-graph node (TerminalRenderNode) and composites in z-order like any item,
        // so this is ordinary stacking — no longer a workaround for the terminal painting over siblings.
        z: 2
        controller: appWindow.win
        window: appWindow
        // Draw our own min/max/close controls only in frameless (CSD) mode. When the native frame is
        // shown (titleBarVisible), the OS draws those controls, so ours would duplicate them.
        // Not the negation of titleBarVisible: on macOS the window stays a decorated NSWindow whose
        // OWN traffic lights are drawn even with our tab strip, so ours must yield there too or both
        // sets appear. The policy decides; this only asks.
        useCustomWindowControls: !!(appWindow.win && appWindow.win.needsClientFrameAffordances)
        // `|| 0` for the same reason the gates above use `!!`: a controller that predates this
        // property answers undefined, and assigning that to a real is a QML error. In full screen AppKit
        // draws the traffic lights in the strip it reveals below the menu bar, a window of its own that
        // takes the clicks over it -- so the band rests below that strip while it is revealed
        // (titleBandRevealTop), and no light is over it there.
        // A sidebar beside the band holds the traffic lights over its own top instead.
        nativeControlsInset: appWindow.bandMode === 1 || sidebarSlot.besideBand ? 0
                             : ((appWindow.win && appWindow.win.nativeControlsInset) || 0)
        besideSidebar: sidebarSlot.besideBand
        sidebarToggle: appWindow.sidebarToggle
        sidebarFilterShown: !!sidebarSlot.item && sidebarSlot.item.filterShown
        onSidebarFilterToggleRequested: if (sidebarSlot.item) sidebarSlot.item.toggleFilter()
        workspaceNewTabAnchor: appWindow.sidebarToggle.host === "band" ? titleBar.workspaceNewTabButton
            : sidebarSlot.item ? sidebarSlot.item.newTabButton : null
        // The window's top corners, rounded only while the band is its top edge. The window itself is
        // transparent, so nothing is painted outside them. `|| 0` as above, for a controller without it.
        cornerRadius: appWindow.band.bandEdge === "bottom" ? 0
                      : ((appWindow.win && appWindow.win.windowCornerRadius) || 0)
    }

    // The bar that holds only the tabs, at the bottom, while the band stays at the top with the title (the
    // Pill shape with the tabs configured at the bottom). No controls, chips or toolbar: those are the band's.
    TitleBar {
        id: tabsBar
        objectName: "tabsBar" // so offscreen layout tests can findChild() this item
        role: "tabs"
        sidebarToggle: appWindow.sidebarToggle
        // Below the content, so the bar meets it along its top edge.
        footOnTop: true
        // The row's resting fill -- the OS window colour, as a bar holding only the tabs has always been, or
        // the Terminal row's scheme bar -- with tab_style.bar_fill laid over it as over the band's. Reads
        // paletteRevision first, since the fill reads the palette.
        fill: chromeStyle.paletteRevision < 0 ? "transparent"
              : chromeStyle.bandFillColor(chromeStyle.restingBandFill)
        anchors.left: parent.left
        anchors.right: parent.right
        y: parent.height - tabsBar.height
        presence: appWindow.band.tabBar
        // Its tabs exist only while it is shown, so a hidden one holds no second strip or tab menu; and, as the
        // band's, only once `win` resolves.
        centre: appWindow.win && presence === "shown" ? "tabs" : "empty"
        visible: presence === "shown"
        height: visible ? implicitHeight : 0
        readonly property real effectiveHeight: height
        z: 2
        controller: appWindow.win
        window: appWindow
        useCustomWindowControls: false
    }

    // The strip along the top edge that reveals a full-screen band while the pointer rests on it, and moves a
    // pinned one below the menu bar the pointer reveals there.
    Item {
        id: bandRevealEdge
        objectName: "bandRevealEdge" // so offscreen tests can findChild() it
        anchors.left: parent.left
        anchors.right: parent.right
        y: 0
        // Down to the band's resting rectangle while it is revealed, so the pointer keeps it however far it
        // has slid, and on its way down from the menu bar above it; passive, so every click still reaches
        // the band beneath.
        height: titleBar.revealed || appWindow.pinnedBandBelowMenuBar
                ? titleBar.restingTop + titleBar.implicitHeight : chromeStyle.space.revealEdge
        // A pinned band is shown already; its edge only moves it below the menu bar (bandBelowMenuBar).
        visible: appWindow.band.band === "reveal" || appWindow.band.band === "pinned"
        z: 3

        HoverHandler {
            id: revealEdgeHover
            onHoveredChanged: appWindow.updateBandReveal()
        }
    }

    // The banners, in a stack above the content: the content starts below them, so a banner pushes the
    // terminal down (and back up when it goes) instead of covering its first line. With the tab strip
    // at the top the stack sits below it; at the bottom it is the window's topmost row. A banner with no
    // text collapses to zero height, so an empty stack takes no room.
    Column {
        id: bannerStack
        objectName: "bannerStack" // so offscreen tests can findChild() it
        anchors.left: sidebarSlot.besideBand ? sidebarSlot.right : parent.left
        anchors.right: parent.right
        // Below the band's effective height: a full-screen band overlays the content and pushes nothing.
        y: appWindow.band.bandEdge === "top" ? titleBar.effectiveHeight : 0
        // The banners' own extent, taken at once: the Column's implicit height follows only when the
        // window next polishes, and the content below is anchored to this edge. Summed rather than
        // childrenRect, which keeps a collapsed banner's stale y -- dismiss the lower banner first and
        // the upper one second, and the stack would keep the upper one's height.
        height: hostingNoticeBar.height + newDefaultsBanner.height + noticeBanner.height
        z: 1

        // Shown while this window runs its shells itself because the daemon the launch wanted could not be
        // had (WindowController.hostingNotice): they end when the window closes, which a daemon-hosted
        // window's do not.
        Banner {
            id: hostingNoticeBar
            objectName: "hostingNoticeBar" // so offscreen tests can findChild() it
            width: parent.width
            // `|| ""` for the reason the gates above use `!!`: a lightweight mock `win` lacks the property.
            text: (appWindow.win && appWindow.win.hostingNotice) || ""
            onDismissed: appWindow.win.dismissHostingNotice()
            onAnswered: appWindow.restoreTerminalFocus()
        }

        // Offers the newest defaults to a configuration that predates them (window::NewDefaultsNotice).
        // Guarded with typeof: the test harnesses set no such context property.
        Banner {
            id: newDefaultsBanner
            objectName: "newDefaultsBanner" // so offscreen tests can findChild() it
            readonly property var notice: typeof newDefaults !== "undefined" ? newDefaults : null
            width: parent.width
            text: notice !== null && notice.offered ? qsTr("Contour has new defaults") : ""
            actionText: qsTr("Use New")
            dismissText: qsTr("Keep Mine")
            onActionTriggered: newDefaultsBanner.notice.useNew()
            onDismissed: newDefaultsBanner.notice.keepMine()
            onAnswered: appWindow.restoreTerminalFocus()
        }

        // This window's notice banner (window::NoticeModel): a configuration that failed to reload, until a
        // reload succeeds or the user dismisses it. Guarded as the hosting notice is: a mock `win` may lack it.
        Banner {
            id: noticeBanner
            objectName: "noticeBanner" // so offscreen tests can findChild() it
            readonly property var notices: appWindow.win && appWindow.win.notices ? appWindow.win.notices : null
            width: parent.width
            text: notices !== null ? notices.bannerText : ""
            glyph: notices !== null ? notices.bannerGlyph : ""
            actionText: notices !== null ? notices.bannerActionText : ""
            onActionTriggered: noticeBanner.notices.triggerBannerAction()
            onDismissed: noticeBanner.notices.dismissBanner()
            onAnswered: appWindow.restoreTerminalFocus()
        }
    }

    // The workspace sidebar, at the window's left edge while it is shown (WindowController.sidebarWidth is 0
    // while it is hidden, and the content then takes the whole width). Below the band and the banners, down to
    // the content's bottom. Every row keeps the title band above the sidebar, so the workspace controls
    // share its leading edge. `!== undefined` supports a lightweight mock without a sidebar.
    Loader {
        id: sidebarSlot
        objectName: "sidebarSlot" // so offscreen tests can findChild() it
        readonly property bool shown: !!appWindow.win && appWindow.win.sidebar !== undefined
                                      && appWindow.win.sidebar !== null && (appWindow.win.sidebarWidth || 0) > 0
        readonly property bool besideBand: sidebarSlot.shown && chromeStyle.sidebar.besideBand
                                           && appWindow.band.bandEdge !== "bottom"
        // Whether the header bar draws the sidebar's title row: the look's choice, while that bar is on screen.
        readonly property bool titleInHeaderBar: chromeStyle.sidebarTitleInHeaderBar(appWindow.bandOnScreen)
        active: sidebarSlot.shown
        anchors.left: parent.left
        anchors.top: sidebarSlot.besideBand ? parent.top : bannerStack.bottom
        anchors.bottom: content.bottom
        width: sidebarSlot.item ? sidebarSlot.item.shownWidth : 0
        z: 2
        sourceComponent: Sidebar {
            controller: appWindow.win
            window: appWindow
            bandHeight: titleBar.implicitHeight
            titleInHeaderBar: sidebarSlot.titleInHeaderBar
            chipPlace: appWindow.win && appWindow.win.chip ? appWindow.win.chip.place : "none"
            sidebarToggle: appWindow.sidebarToggle
            controlsInset: appWindow.bandMode === 1 ? 0 : ((appWindow.win && appWindow.win.nativeControlsInset) || 0)
        }
    }

    // Content area: the active tab's pane tree is the SOLE renderer for every case — a single unsplit
    // terminal is just a single-leaf tree (one TerminalPane), and a split is a multi-leaf tree. There is no
    // separate single-pane display: this removes the vtui<->pane-tree session hand-off that caused a series
    // of split lifecycle bugs. The Loader is active whenever the active tab has a root pane (always, once the
    // startup session exists).
    Item {
        id: content
        objectName: "content" // so offscreen layout tests can findChild() this item
        // Fills the window edge-to-edge on the axis the bars do NOT occupy: below the band and the banners
        // at the top, and down to the band, or to the tabs bar, at the bottom. A hidden bar's height is 0,
        // so content reclaims the full window either way.
        anchors.top: bannerStack.bottom
        anchors.bottom: appWindow.band.bandEdge === "bottom" ? titleBar.top : tabsBar.top
        anchors.left: sidebarSlot.right
        anchors.right: parent.right

        // The chrome's tooltips are KitToolTips, plain text by construction. This is for a stray attached one
        // (a test fails any attached `ToolTip.` in the chrome's QML): the engine shares one instance
        // among them, built by the style in use, and Fusion's (`ui_style: native`) reads its text as
        // AutoText, which renders a link's URI, a tab title or a command line as rich text whenever its
        // first line looks like markup -- an `<img src=...>` fetched on hover. Set here, on an Item, as the
        // attached property requires.
        Component.onCompleted: ToolTip.toolTip.contentItem.textFormat = Text.PlainText

        // The terminal content: the active tab's pane tree. Settings is a window of its own
        // (SettingsWindow.qml), so nothing else ever takes this area's place.
        Loader {
            id: paneContentLoader
            anchors.fill: parent
            active: appWindow.win !== null && appWindow.win.activeTabRootPane !== null
            sourceComponent: PaneNode {
                node: appWindow.win ? appWindow.win.activeTabRootPane : null
                visiblePanes: appWindow.win ? appWindow.win.visiblePaneCount : 1
                headerReveal: appWindow.win ? appWindow.win.headerReveal : 0
                lockInPane: appWindow.secureLockInPane
                titleBand: appWindow.titleBandPresence
            }
        }

    }

    // This window's toast (window::NoticeModel): centred in the content, below the band and any banner --
    // never over the band's title, tabs and controls -- at the content's top, or its bottom while the cursor
    // is in the rows the top one would cover, or at the top again over an ended pane's footer. Where it goes
    // is decided as it shows (WindowController.toastHost: "contentTop" or "contentBottom"); a hovered toast
    // stays. Not an alert to a screen reader: the window's NoticeModel says each notice once, and an
    // AlertMessage would have it said twice.
    Toast {
        id: noticeToast
        objectName: "noticeToast" // so offscreen tests can findChild() it
        readonly property var notices: appWindow.win && appWindow.win.notices ? appWindow.win.notices : null
        property string host: "contentTop"
        text: notices !== null ? notices.toastText : ""
        glyph: notices !== null ? notices.toastGlyph : ""
        shown: notices !== null && notices.toastShown
        x: (parent.width - width) / 2
        y: host === "contentTop" ? content.y + chromeStyle.space.s4
                                 : content.y + content.height - height - chromeStyle.space.s4
        Accessible.role: Accessible.StaticText
        z: 20

        function placeHost() {
            if (noticeToast.shown && appWindow.win && appWindow.win.toastHost)
                noticeToast.host = appWindow.win.toastHost();
        }

        onShownChanged: placeHost()
        onTextChanged: placeHost()

        HoverHandler {
            // Only while it shows: a faded toast is still there, and would hold the next one's time.
            enabled: noticeToast.shown
            onHoveredChanged: if (noticeToast.notices !== null) noticeToast.notices.setToastHovered(hovered)
        }
    }

    // Shown only while the daemon runs another release than this client (see DaemonDriftModel): in the
    // band's trailing area while the band is there -- shown, or revealing with it in full screen, never over
    // the cells -- and at the content's corner while it is not, so the drift is never unsaid. Positioned by
    // x/y, since its parent changes.
    DaemonDriftBadge {
        id: driftChip
        readonly property bool inBand: titleBar.presence !== "hidden"
        controller: appWindow.win
        // This window's own daemon's drift; `!== undefined` for a lightweight mock `win` without it.
        model: appWindow.win && appWindow.win.daemonDrift !== undefined ? appWindow.win.daemonDrift : null
        focusRingShown: activeFocus && appWindow.toolbarHasFocus
        parent: inBand ? titleBar.driftSlot : content
        x: inBand ? 0 : parent.width - width - chromeStyle.space.s4
        y: inBand ? (parent.height - height) / 2 : parent.height - height - chromeStyle.space.s4
        z: 10
    }

    // {{{ Keyboard focus in the chrome (WindowController's chrome focus: Ctrl+F6 and its arrow keys)
    // The controller decides where focus is; this is where it lands. The tab well and the toolbar's items take
    // real active focus (their rings and keys are theirs), and the controller is told what there is to visit.

    // The tab strip that holds the tabs: the band's while its middle shows them, else the tabs-only bar's.
    readonly property Item tabStrip: titleBar.tabStrip ?? tabsBar.tabStrip
    // Whether the tab well is on screen: a strip in a bar that is itself shown.
    readonly property bool tabWellShown: (titleBar.visible && titleBar.tabStrip !== null)
                                         || (tabsBar.visible && tabsBar.tabStrip !== null)
    // The toolbar's items that are on screen, in visual order: the band's, then the drift chip where it sits
    // at the content's corner for want of a band. Their order is the controller's focusedToolbarIndex.
    readonly property var toolbarItems: {
        const items = titleBar.toolbarItems.slice()
        const sidebarControls = sidebarSlot.item ? sidebarSlot.item.toolbarItems : []
        items.push(...sidebarControls)
        const sidebarChip = sidebarSlot.item ? sidebarSlot.item.daemonChip : null
        if (sidebarChip !== null && sidebarChip.visible)
            items.push(sidebarChip)
        const attentionButton = sidebarSlot.item ? sidebarSlot.item.attentionButton : null
        if (attentionButton !== null && attentionButton.visible)
            items.push(attentionButton)
        if (driftChip.visible && !driftChip.inBand)
            items.push(driftChip)
        return items
    }
    // Whether keyboard focus is in the toolbar, which an item that also holds active focus rings by.
    readonly property bool toolbarHasFocus: !!appWindow.win && (appWindow.win.focusedToolbarIndex ?? -1) >= 0
    // Whether keyboard focus is anywhere in the chrome.
    readonly property bool chromeHasFocus: !!appWindow.win
                                           && ((appWindow.win.focusedTabIndex ?? -1) >= 0
                                               || (appWindow.win.focusedToolbarIndex ?? -1) >= 0
                                               || !!appWindow.win.sidebarHasFocus)

    // Tells the controller what the chrome shows, so its cycle skips what is not there and gives focus back
    // to the terminal when the area it is in goes (the tab well closing under it).
    function reportChromePresence() {
        if (appWindow.win && appWindow.win.setChromePresence)
            appWindow.win.setChromePresence(appWindow.tabWellShown, appWindow.toolbarItems.length)
    }
    onTabWellShownChanged: appWindow.reportChromePresence()
    // Tells the controller where the sidebar's toggle stands: with none on screen, the pane's context menu
    // offers the hidden sidebar back.
    onSidebarToggleChanged: if (appWindow.win && appWindow.win.setSidebarToggleHost)
        appWindow.win.setSidebarToggleHost(appWindow.sidebarToggle.host ?? "none")
    onToolbarItemsChanged: appWindow.reportChromePresence()
    onWinChanged: {
        appWindow.reportChromePresence()
        if (appWindow.win && appWindow.win.setSidebarToggleHost)
            appWindow.win.setSidebarToggleHost(appWindow.sidebarToggle.host ?? "none")
    }

    // Moves the real active focus to where the controller says the chrome focus is.
    function applyChromeFocus() {
        if (!appWindow.win)
            return
        const tab = appWindow.win.focusedTabIndex ?? -1
        const item = appWindow.win.focusedToolbarIndex ?? -1
        if (appWindow.win.sidebarHasFocus && sidebarSlot.item)
            sidebarSlot.item.focusTree()
        else if (tab >= 0 && appWindow.tabStrip)
            appWindow.tabStrip.focusTab(tab)
        else if (item >= 0 && item < appWindow.toolbarItems.length)
            appWindow.toolbarItems[item].forceActiveFocus()
        else if (appWindow.isInside(appWindow.activeFocusItem, appWindow.contentItem)
                 && !appWindow.inTerminal(appWindow.activeFocusItem))
            appWindow.restoreTerminalFocus() // the chrome let go while an item of it held the keyboard
    }

    Connections {
        target: appWindow.win
        ignoreUnknownSignals: true // a lightweight mock controller may not carry the chrome focus
        function onChromeFocusChanged() { appWindow.applyChromeFocus() }
    }

    // Whether @p item is @p ancestor or lies beneath it.
    function isInside(item, ancestor) {
        while (item) {
            if (item === ancestor)
                return true
            item = item.parent
        }
        return false
    }

    // Whether @p item is inside the terminal content.
    function inTerminal(item) {
        return !!paneContentLoader.item && appWindow.isInside(item, paneContentLoader.item)
    }

    // The terminal taking active focus ends the chrome's: it is where keys go again, so no ring stays up.
    onActiveFocusItemChanged: {
        if (appWindow.chromeHasFocus && appWindow.inTerminal(appWindow.activeFocusItem))
            appWindow.win.leaveChrome()
    }

    // Any pointer press ends it too: the ring shows keyboard focus only, so a click never leaves one behind.
    // Passive: it sees every press in the window and takes none, so the press still does what it was for.
    PointHandler {
        objectName: "chromePressHandler" // so offscreen tests can findChild() it
        acceptedButtons: Qt.AllButtons
        onActiveChanged: {
            if (active && appWindow.chromeHasFocus)
                appWindow.win.leaveChrome()
        }
    }

    // Closing a tab that runs a program asks first (WindowController.closeTabConfirmationRequested): Cancel is
    // the default and keeps the tab, and the focus on it; Close is destructive.
    KitDialog {
        id: closeTabDialog
        objectName: "closeTabConfirmation"
        property var tab: 0 // the TabId value; a 64-bit id, so not an int
        property string tabLabel
        property string program
        heading: qsTr("Close “%1”?").arg(closeTabDialog.tabLabel)
        // A pane whose program cannot be known (a daemon-hosted one) names none: it may be running anything.
        message: closeTabDialog.program !== ""
                 ? qsTr("“%1” is still running in this tab.").arg(closeTabDialog.program)
                 : qsTr("A program may still be running in this tab.")
        acceptText: qsTr("Close")
        rejectText: qsTr("Cancel")
        acceptRole: chromeStyle.statusDanger
        defaultButton: KitDialog.Reject
        onAccepted: if (appWindow.win) appWindow.win.confirmCloseTab(closeTabDialog.tab)
    }

    Connections {
        target: appWindow.win
        ignoreUnknownSignals: true
        function onCloseTabConfirmationRequested(tab, tabLabel, program) {
            closeTabDialog.tab = tab
            closeTabDialog.tabLabel = tabLabel
            closeTabDialog.program = program
            closeTabDialog.open()
        }
        // The tab asked about is gone: the question has no subject, and Close must not reach another tab.
        function onCloseTabConfirmationWithdrawn(tab) {
            if (closeTabDialog.opened && closeTabDialog.tab === tab)
                closeTabDialog.reject()
        }
    }

    // Every close that would end a running program asks here, whichever way it was asked for; the window decides
    // (WindowController.closeQuestionRequested). With `confirm_close: sidebar`, closing from the sidebar's menu
    // always asks, and closing a workspace whose panes run programs. One dialog for all, worded by the window's
    // table.
    ConfirmClose {
        id: closeDialog
        controller: appWindow.win
    }

    Connections {
        target: appWindow.win
        ignoreUnknownSignals: true
        function onCloseWorkspaceConfirmationRequested(workspace, workspaceLabel, program) {
            closeDialog.ask(SidebarRows.CloseKind.Workspace, workspace, 0, 0, workspaceLabel, program)
        }
        function onSidebarCloseConfirmationRequested(kind, workspace, tab, pane, label, program) {
            closeDialog.ask(kind, workspace, tab, pane, label, program)
        }
        function onCloseQuestionRequested(wording) {
            closeDialog.askRequested(wording)
        }
        // What was asked about is gone: the question has no subject.
        function onCloseQuestionWithdrawn() {
            if (closeDialog.opened && closeDialog.askedWording)
                closeDialog.reject()
        }
    }
    // }}}

    // The command palette (Ctrl+Shift+P). Opened by the OpenCommandPalette action, which routes
    // through the session manager to THIS window's controller — so the popup appears over the window
    // the chord was pressed in, not over every open window. It is a Popup, so it lives in the window's
    // overlay layer and sits above the terminal content and the resize border without needing a z.
    CommandPalette {
        id: commandPalette
        objectName: "commandPalette" // so offscreen tests can findChild() it
        controller: appWindow.win
        window: appWindow
    }

    // The daemon and workspace switcher, in this window's scene: the application presents its one switcher
    // in the window it is opened over (WindowController.presentSwitcher), which shows it here.
    Switcher {
        id: switcher
        objectName: "switcher" // so offscreen tests can findChild() it
        controller: appWindow.win
        window: appWindow
    }

    // Save Layout. Opened by a nameless SaveLayout action (the command-palette row or a key bound to bare
    // SaveLayout), routed per-window exactly like the command palette above, so the dialog appears over the
    // window the action fired in.
    SaveLayoutDialog {
        id: saveLayoutDialog
        controller: appWindow.win
        window: appWindow
    }

    // The terminal pane's right-click menu. Per-window like the command palette: the OpenContextMenu
    // action routes through the session manager to THIS window's controller, which first makes the
    // right-clicked pane active, then republishes the model for the state under the cursor and asks us to
    // pop it. popup() with no arguments opens at the mouse cursor — which is the click position, since the
    // whole chain runs synchronously inside the mouse-press handler.
    ActionContextMenu {
        id: terminalContextMenu
        objectName: "terminalContextMenu"
        entries: appWindow.win ? appWindow.win.contextMenuModel : []
        onPicked: (actionId) => { if (appWindow.win) appWindow.win.triggerContextMenuAction(actionId); }
    }

    // A sidebar row's menu: a right-click on a row, or the menu key on the focused one, has the controller
    // publish the row's commands (WindowController.openSidebarContextMenu), which then asks for the menu at the
    // place the row named -- the pointer, or under the row.
    ActionContextMenu {
        id: sidebarContextMenu
        objectName: "sidebarContextMenu"
        entries: appWindow.win ? appWindow.win.sidebarContextMenuModel : []
        onPicked: (actionId) => { if (appWindow.win) appWindow.win.triggerSidebarContextMenuAction(actionId); }
    }

    // Opens the terminal's menu where the controller says (a block menu opened from the keyboard or the ⋯
    // button is anchored at its block), and at the pointer when it names no place (a right-click). A block
    // at the pane's top is anchored under a band that rests above the content, whose centred title the menu
    // would cover: it opens below the band, at the block's column.
    function popTerminalContextMenu() {
        const anchor = appWindow.win.contextMenuAnchor();
        if (anchor.x === 0 && anchor.y === 0) {
            terminalContextMenu.popup();
            return;
        }
        const bandBottom = titleBar.visible && appWindow.band.bandEdge !== "bottom" ? titleBar.y + titleBar.height : 0;
        terminalContextMenu.popup(anchor.x, Math.max(anchor.y, bandBottom));
    }

    // The title bar's own menu: a second instance of the same component, differing only in which model
    // it renders and which controller method a pick runs.
    ActionContextMenu {
        id: titleBarContextMenu
        entries: appWindow.win ? appWindow.win.titleBarContextMenuModel : []
        // A full-screen band stays while its own menu is open (see bandRevealWanted).
        onVisibleChanged: appWindow.updateBandReveal()
        onPicked: (actionId) => {
            if (appWindow.win) appWindow.win.triggerTitleBarContextMenuAction(actionId);
        }
    }

    // The About dialog: an in-scene KitDialog, not AppKit's panel, so it carries the chrome row's look.
    // Opened by the ShowAbout action; one button, since there is nothing to decline.
    KitDialog {
        id: aboutDialog
        objectName: "aboutDialog"
        heading: qsTr("Contour")
        message: qsTr("Version %1").arg(appWindow.win ? appWindow.win.applicationVersion : "")
        acceptText: qsTr("OK")
        rejectText: ""
    }

    // The ssh logins this window started ask here (WindowController.promptHost): a password, a passphrase, a
    // question about a host key, or a note that a key awaits a touch. One at a time, the next shown once this
    // one is answered; an answer names the prompt it answers, so a late or doubled answer reaches nothing.
    // `!== undefined` for a lightweight mock `win` without a host.
    AskpassDialog {
        id: askpassDialog
        prompt: ({})
        // The terminal gets the keyboard back once the prompt is gone, as PermissionDialog does.
        focusTarget: paneContentLoader.item
        readonly property var host: appWindow.win && appWindow.win.promptHost !== undefined
                                    ? appWindow.win.promptHost : null
        onAnswered: (promptId, outcome, answer) => {
            if (host !== null)
                host.answerPrompt(promptId, outcome, answer)
        }
        onHostChanged: askpassDialog.present(host !== null ? host.pendingPrompt : ({}))
    }

    Connections {
        target: askpassDialog.host
        ignoreUnknownSignals: true
        function onPendingPromptChanged() { askpassDialog.present(askpassDialog.host.pendingPrompt) }
    }

    // The window's daemon asks here whether one of its own extensions may run in the background
    // (WindowController.daemonExtensionConsent). Only a window can grant it; Return is Deny.
    // `!== undefined` for a lightweight mock `win` without one.
    DaemonExtensionConsentDialog {
        id: daemonExtensionConsentDialog
        model: appWindow.win && appWindow.win.daemonExtensionConsent !== undefined
               ? appWindow.win.daemonExtensionConsent : null
        focusTarget: paneContentLoader.item
    }

    Connections {
        target: appWindow.win
        function onCommandPaletteRequested() { commandPalette.open(); }
        function onAboutRequested() { aboutDialog.open(); }
        function onSaveLayoutRequested() { saveLayoutDialog.open(); }
        function onContextMenuRequested() { appWindow.popTerminalContextMenu(); }
        function onTitleBarContextMenuRequested() { titleBarContextMenu.popup(); }
        function onSidebarContextMenuRequested(row, windowPosition) {
            sidebarContextMenu.popup(windowPosition.x, windowPosition.y);
        }
        // Attention on behalf of a session that may have no pane on screen -- a command finishing in a
        // background tab. Such a session has no SessionChrome, so the window carries the request.
        function onNotificationRequested(title, body) { appWindow.showTrayMessage(title, body); }
        function onBellRequested(source, volume) { windowBell.play(source, volume); }
        function onAlertRequested() { appWindow.alert(0); }
    }

    // The bell the window plays for a session without a SessionChrome of its own, deferred exactly as
    // SessionChrome's is until multimedia is ready.
    DeferredBell {
        id: windowBell
        objectName: "windowBell" // so offscreen tests can findChild() it
    }

    // Frameless windows need their own edge/corner resize handles. With the native frame
    // (titleBarVisible), the WM already draws an edge resize border, so ours would duplicate it
    // and — being invisible z:1000 hit zones around every edge — would steal edge clicks (scrollbar
    // drags, text selection near a border) and start a system resize instead. Mirror the same
    // frameless gate WindowControls uses (TitleBar.useCustomWindowControls). visible:false also stops
    // hit-testing the MouseAreas, so the border is fully inert in native-frame mode.
    ResizeBorder {
        window: appWindow
        // Same policy as the window controls: where the OS keeps a real frame it resizes the window
        // itself, and our hit zones would only compete with it.
        visible: !!(appWindow.win && appWindow.win.needsClientFrameAffordances)
    }
    // }}}

    // Return keyboard focus to the terminal after any interaction with the tab strip / window
    // controls, so the user can keep typing without having to click back into the terminal. The pane tree
    // is the sole content; forwarding focus to the loaded PaneNode lands it on the active leaf (each
    // TerminalPane grabs focus when it becomes the active pane, see TerminalPane.onPaneActiveChanged).
    function restoreTerminalFocus() {
        if (paneContentLoader.item)
            paneContentLoader.item.forceActiveFocus();
    }

    // Restore focus to the terminal whenever the active tab changes (tab click / switch). The model announces
    // the active row after a reorder or a background close as well, and those must not take the keyboard
    // from a chrome that holds it: the controller ends the chrome focus before it activates a tab.
    Connections {
        target: appWindow.win
        function onActiveTabIndexChanged() {
            if (!appWindow.chromeHasFocus)
                appWindow.restoreTerminalFocus()
        }
    }

    onClosing: (close) => {
        // The window stays while the question is up; its answer closes it.
        if (appWindow.win && appWindow.win.askBeforeClosingWindow()) {
            close.accepted = false;
            return;
        }
        console.debug(windowLog, "Terminal closed. Removing session.");
        if (appWindow.win)
            appWindow.win.closeWindow();
    }

    // A notice a pane on screen relays from its session: a paste too large, a screenshot taken. Through the
    // window, which so knows what the tray's next click is on.
    function showNotification(title, content) {
        let message = "Application Message: %1".arg(title);
        if (appWindow.win)
            appWindow.win.requestNotification(message, content);
        else
            showTrayMessage(message, content);
    }

    // One tray message. What a session's notifier raises -- a command finishing, or an application's
    // OSC 777, OSC 9 or OSC 99 from any tab -- comes here directly, already titled.
    function showTrayMessage(title, content) {
        console.debug(windowLog, "main: notification [%1] %2".arg(title).arg(content));
        if (trayIcon.supportsMessages)
        {
            trayIcon.show();
            trayIcon.showMessage(title, "%1".arg(content), appWindow.trayMessageTimeout);
            trayIconTimer.restart();
        }
        else
            console.warn("main: Notification system not supported!");
    }

    // How long a tray message stays up, in milliseconds -- and so how long its icon stays in the tray.
    readonly property int trayMessageTimeout: 60 * 1000

    // The tray icon exists only to carry a message, so it leaves once the message is over: timed out,
    // clicked, or made moot by the user coming back to the window. Without this, every window that
    // ever announced a background build would keep an icon in the tray for good.
    Timer {
        id: trayIconTimer
        objectName: "trayIconTimer" // so offscreen tests can findChild() it
        interval: appWindow.trayMessageTimeout
        onTriggered: trayIcon.hide()
    }

    onActiveChanged: {
        if (active) {
            trayIconTimer.stop();
            trayIcon.hide();
        }
    }

    // NB: This requires Qt 5.12+
    // See https://doc.qt.io/qt-5/qml-qt-labs-platform-systemtrayicon.html#availability for details.
    SystemTrayIcon {
        id: trayIcon
        objectName: "trayIcon" // so offscreen tests can findChild() it
        visible: false
        icon.source: "qrc:/contour/logo-256.png"
        icon.name: "Contour Terminal"

        menu: Menu {
            MenuItem {
                text: qsTr("Quit")
                onTriggered: Qt.quit()
            }
        }

        // A click brings the window forward and does what the message asked of it, such as revealing the
        // session it is about. The click carries no identity of the message: the window takes it for one
        // on the last message shown.
        onMessageClicked: { hide(); if (appWindow.win) appWindow.win.trayMessageClicked(); }
    }
}
