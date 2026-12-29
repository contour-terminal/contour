// vim:syntax=qml
// The horizontal tab strip, plus on the Flat shape the new-tab split button ("+" and a "▾" profile dropdown).
//
// Under the Pill shape (chromeStyle.layout.tabShape) the tabs sit in a rounded well, every pill as wide
// as chromeStyle.tabWellLayout() says for the width the title bar leaves it: equal widths up to the
// maximum, and below the minimum labelled pills at the minimum in a well that scrolls, keeping the active
// tab in view (icon-only only where not even one labelled pill fits). The Flat shape is today's strip, each
// tab as wide as its title, which scrolls the same way once its tabs outgrow the width it is left. A strip
// that scrolls shows whole tabs only (chromeStyle.tabStripWindow): a tab its edge would cut is hidden, and
// that edge shades to say more tabs lie beyond it. Under Pill the new-tab button is the title
// band's (TitleBar's ToolbarButton), so the strip draws neither "+" nor "▾" there. The Joined shape is the
// Flat strip as the title bar: its tabs stand on the band's floor, and its "+" and "▾" are rounded buttons
// just above it.
//
// A pane or tab dragged over the strip (`application/x-contour-node`) is taken by what it is over: a tab takes
// it for itself (TabItem's DropArea: spring-load to open it, release to land beside its active pane), and the
// gaps between tabs -- and the empty bar after the last -- take it as a tab of its own, showing a dashed
// tab-shaped slot where it would land. Which is which is the controller's decision over the tab spans this
// strip reports to it (tabBarHit).
//
// The model is this window's WindowController (passed in as `controller`), whose rows are the tabs and
// whose roles (title, accentColor, isActive, paneCount) drive each TabItem delegate. Alongside the tabs
// the strip hosts the tabs' one context menu — not a row of the tab model. The new-tab menu is the title
// bar's, which pops it at `newTabMenuAnchor`.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Contour.Terminal

Row {
    id: root

    // A tab strip, so an assistive client reads the tabs below as the pages of one group rather than
    // as loose buttons. The delegates carry the matching PageTab role.
    Accessible.role: Accessible.PageTabList
    Accessible.name: qsTr("Tabs")

    required property var controller
    // The ApplicationWindow, so a delegate can call restoreTerminalFocus() when a rename closes.
    required property var window
    /// A workspace group already provides tab creation and its profile menu.
    property bool suppressNewTab: false

    // The width the title bar leaves the tabs: its own width less the window controls, its chips, the drag
    // reserve and this strip's fixed parts (fixedWidth). Assigned by TitleBar.
    property real availableWidth: 0
    // The strip's parts that are not the tabs, which the title bar subtracts from the tabs' width.
    readonly property real fixedWidth: newTabLoader.width + newTabMenuLoader.width
    /// How many tabs the well lists.
    readonly property int tabCount: list.count
    // The "▾" the title bar pops the new-tab menu at, or null where the strip draws none.
    readonly property Item newTabMenuAnchor: newTabMenuLoader.item
    // How many tabs have their flyout or a rename open; kept by the delegates.
    property int engagedTabs: 0
    /// Whether the strip has a popup or an editor of its own open: the tab menu, or a tab's.
    readonly property bool engaged: tabContextMenu.visible || root.engagedTabs > 0

    // The QML-facing carve-out of the shape token: whether the tabs are pills in a well, or join the content.
    readonly property bool pill: chromeStyle.layout.isPill
    readonly property bool joined: chromeStyle.layout.isJoined
    // Whether the pills sit in a drawn well: not on a row whose well has no height.
    readonly property bool inWell: root.pill && chromeStyle.hasTabWell
    // Where a joined strip's "+" and "▾" stand: the kit's s1 above the band's floor.
    readonly property real joinedButtonY: root.height - chromeStyle.size.stripButton - chromeStyle.space.s1
    // The well's widths for the tabs there are: { tabWidth, wellWidth, label, scrolls }.
    readonly property var wellLayout: chromeStyle.tabWellLayout(root.availableWidth, list.count)
    // The one width of every tab where tab_style.tab_width is equal on a strip that is not a well, or 0
    // where each tab is as wide as its title (and on a strip on its own, whose width no bar assigns).
    readonly property real equalTabWidth: !root.pill && chromeStyle.tabStyle.equalWidths && root.availableWidth > 0
        ? chromeStyle.equalTabWidth(root.availableWidth, list.count, chromeStyle.tabStyle.spacing) : 0

    /// Whether the tabs would have room for the lock: not while the well shows icons alone (TabItem.lockShown).
    /// @param available What the tabs may take, as availableWidth.
    function hostsLockWithin(available) {
        return !root.pill || chromeStyle.tabWellLayout(available, list.count).label !== "iconOnly";
    }

    spacing: 0

    /// One edge's overflow cue: a shade from the edge of the shown tabs inward, in the label's wash.
    component OverflowCue: Rectangle {
        id: cue
        /// Whether it stands at the leading edge, shading rightward; else at the trailing one.
        property bool leading: true
        readonly property color shade: chromeStyle.wash(chromeStyle.bandColors.tabText)
        z: 1
        width: chromeStyle.space.s5
        // Shaped as a pill's end where the tabs are pills, so it follows the well's rounding.
        radius: root.pill ? chromeStyle.radii.tab : 0
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: cue.leading ? cue.shade : "transparent" }
            GradientStop { position: 1; color: cue.leading ? "transparent" : cue.shade }
        }
    }

    // The keys of the tab well, offered to the controller while a tab holds keyboard focus (TabItem takes it
    // from focusTab()): a key the controller handles is accepted here, so it never reaches the shell. The
    // focused tab's own editor, when one is open, takes its keys first and never lets them up.
    Keys.onPressed: (event) => {
        if (root.controller && root.controller.chromeKey)
            event.accepted = root.controller.chromeKey(event.key, event.modifiers, event.text)
    }

    /// Gives keyboard focus to the tab at @p index, bringing it into view: how the controller's chrome focus
    /// reaches a real active-focus item. Does nothing for a row that has no delegate.
    function focusTab(index) {
        list.positionViewAtIndex(index, ListView.Contain)
        const tab = list.itemAtIndex(index)
        if (tab)
            tab.forceActiveFocus()
    }

    // Brings the active tab into view, should the tabs have scrolled it out: the well's, or a Flat strip
    // that outgrew its width. Deferred, because it runs on changes the list has not laid out yet.
    //
    // positionViewAtIndex ends in Flickable's fixup, which settles a fractional contentX onto a whole pixel
    // in either direction -- and a tab's edges are fractional wherever a cell or a text width is, so the
    // tab could be left up to a pixel outside the strip. The scroll is rounded outward here instead: far
    // enough that the whole tab is in view, onto a whole pixel the fixup then leaves alone.
    function revealActiveTab() {
        if (!root.controller)
            return
        const index = root.controller.activeTabIndex
        list.positionViewAtIndex(index, ListView.Contain)
        const tab = list.itemAtIndex(index)
        if (!tab)
            return
        if (tab.x + tab.width > list.contentX + list.width)
            list.contentX = Math.ceil(tab.x + tab.width - list.width)
        if (tab.x < list.contentX)
            list.contentX = Math.floor(tab.x)
    }
    onWellLayoutChanged: {
        Qt.callLater(root.revealActiveTab)
        root.scheduleSpans()
    }
    onAvailableWidthChanged: {
        Qt.callLater(root.revealActiveTab)
        root.scheduleSpans()
    }

    /// How wide the insertion slot is.
    readonly property real slotWidth: 110
    /// The gap the insertion slot stands in while a node is dragged over one; -1 while there is none.
    readonly property int slotGap: dropArea.containsDrag ? dropArea.gapIndex : -1
    /// How far the tabs from the slot's gap on move right to make room for it: the slot and the spacing after
    /// it. Nothing for the slot after the last tab, which has the empty bar to stand in.
    readonly property real roomMade: slotGap >= 0 && slotGap < list.count ? slotWidth + list.spacing : 0
    onRoomMadeChanged: root.scheduleSpans()
    onSlotGapChanged: root.scheduleSpans()
    /// How much wider a strip that is only as wide as its tabs becomes for the slot, so that the "+" beside it
    /// moves on instead of standing under the slot: the room the tabs make between two of them, or the slot
    /// itself after the last. A strip that fills the bar has the empty bar to stand in.
    readonly property real slotRoom: root.slotGap < 0 ? 0
                                   : root.slotGap < list.count ? root.roomMade
                                   : root.slotWidth + chromeStyle.space.s2

    // Where the tabs stand, reported to the controller as a drag enters the strip and whenever the strip lays
    // out or scrolls while the drag is over it -- the only time anything hit-tests against them (tabBarHit) --
    // in the coordinates of the strip's drop area (with the room the slot takes, so what the pointer is over
    // is what the controller hit-tests it against). One span per tab, a tab with no delegate (scrolled far
    // out of view) a zero-width span at the edge of the one before it.
    function reportSpans() {
        if (!root.controller)
            return
        const spans = []
        let edge = listClip.x + list.x - list.contentX
        for (let i = 0; i < list.count; ++i) {
            // As they stand once the tabs have made room for the slot, not as they animate there.
            const shift = i >= root.slotGap ? root.roomMade : 0
            const tab = list.itemAtIndex(i)
            if (tab) {
                edge = listClip.x + list.x + tab.x - list.contentX + shift
                spans.push(Qt.rect(edge, 0, tab.width, tab.height))
                edge += tab.width
            } else {
                spans.push(Qt.rect(edge, 0, 0, 0))
            }
        }
        root.controller.setTabSpans(spans)
    }
    function scheduleSpans() {
        // Over the strip from its entry (which reports at once) to its exit or drop.
        if (dropArea.nodePayload !== "")
            Qt.callLater(root.reportSpans)
        Qt.callLater(root.updateStripWindow)
        root.scheduleGlassShapes()
    }

    // What part of the scrolled tabs shows (UiStyleProvider::tabStripWindow): whole tabs only, and on each
    // side whether tabs lie beyond -- { left, right, before, after } in the list's content coordinates.
    // Kept rather than bound: it reads the delegates' places, which no binding can depend on.
    property var stripWindow: ({ left: 0, right: 0, before: false, after: false })
    function updateStripWindow() {
        // Every tab fits: the whole view shows and nothing lies beyond, which needs no walk of the tabs.
        if (list.contentWidth <= list.width) {
            root.stripWindow = { left: list.contentX, right: list.contentX + list.width, before: false, after: false }
            return
        }
        const spans = []
        for (let i = 0; i < list.count; ++i) {
            const tab = list.itemAtIndex(i)
            spans.push(tab ? Qt.rect(tab.x, 0, tab.width, 0) : Qt.rect(0, 0, 0, 0))
        }
        root.stripWindow = chromeStyle.tabStripWindow(spans, list.contentX, list.contentX + list.width)
    }
    /// How much of the view each edge gives up so that no tab shows cut.
    readonly property real trimLeft: Math.max(0, root.stripWindow.left - list.contentX)
    readonly property real trimRight: Math.max(0, list.contentX + list.width - root.stripWindow.right)
    onTrimLeftChanged: root.scheduleGlassShapes()
    onTrimRightChanged: root.scheduleGlassShapes()

    // --- Tabs the operating system draws as glass (WindowController.tabsAreGlass, Liquid Glass on macOS 26) ---
    // The strip paints only their labels, and tells the controller where each tab's surface stands, in window
    // coordinates, whenever it moves: the system draws the glass there, behind this scene. A tab scrolled out of
    // the strip's clip is cut to what shows, and one wholly out of it is left out. `?? false` and the typeof
    // check keep a controller without glass tabs (a lightweight mock) out of it.
    readonly property bool glassTabs: !!root.controller && (root.controller.tabsAreGlass ?? false)
    onGlassTabsChanged: root.scheduleGlassShapes()
    onXChanged: root.scheduleGlassShapes()
    onWidthChanged: root.scheduleGlassShapes()

    function scheduleGlassShapes() {
        if (root.glassTabs)
            Qt.callLater(root.publishGlassShapes)
    }

    function publishGlassShapes() {
        if (!root.controller || typeof root.controller.setTabGlassShapes !== "function")
            return
        const shapes = []
        if (root.glassTabs) {
            const clipLeft = listClip.mapToItem(null, 0, 0).x
            const clipRight = clipLeft + listClip.width
            for (let i = 0; i < list.count; ++i) {
                const tab = list.itemAtIndex(i)
                if (!tab || !tab.visible)
                    continue
                const surface = tab.glassSurface
                const at = surface.mapToItem(null, 0, 0)
                const left = Math.max(at.x, clipLeft)
                const right = Math.min(at.x + surface.width, clipRight)
                if (right <= left || surface.height <= 0)
                    continue
                shapes.push({ x: left, y: at.y, width: right - left, height: surface.height,
                              radius: surface.radius, tint: tab.glassTint })
            }
        }
        root.controller.setTabGlassShapes(shapes)
    }

    Connections {
        target: list
        function onContentXChanged() { root.scheduleGlassShapes() }
        function onCountChanged() { root.scheduleGlassShapes() }
        function onWidthChanged() {
            Qt.callLater(root.updateStripWindow)
            root.scheduleGlassShapes()
        }
    }

    // Where the insertion slot for gap @p index stands, in the drop area's coordinates: centred on the
    // boundary between two tabs, and running on from the last tab at the end.
    // @param index The gap, as tabBarHit() names it: before the tab at that row, or after the last.
    function slotX(index) {
        const count = list.count
        if (count === 0)
            return listClip.x
        if (index >= count) {
            const last = list.itemAtIndex(count - 1)
            return last ? listClip.x + list.x + last.x + last.width - list.contentX + chromeStyle.space.s2
                        : listClip.x
        }
        // Where the tab there stands unmoved: the room the other tabs make is this one's.
        const tab = list.itemAtIndex(index)
        return tab ? listClip.x + list.x + tab.x - list.contentX : listClip.x
    }

    // The tab list plus a DropArea that accepts tabs dragged from this or any other window's strip.
    Item {
        objectName: root.joined ? "tabShapeJoined" : ""
        // A Flat strip is as wide as its tabs until they outgrow what the bar leaves them; then it clips
        // and scrolls, so the active tab and the "+" beside it stay in view.
        // A strip on its own, whose width no bar assigns, is as wide as its tabs.
        width: root.pill ? root.wellLayout.wellWidth
             : root.availableWidth > 0 ? Math.min(list.contentWidth + root.slotRoom, root.availableWidth)
             : list.contentWidth + root.slotRoom
        height: root.height

        // The well the pills sit in, centred in the bar. Only the Pill shape has one, and only on a row whose
        // well has a height: ContourLinux's header bar sets its pills on the bar itself.
        Rectangle {
            id: well
            objectName: "tabWell"   // findChild() handle for the GUI test
            visible: root.inWell
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width
            height: chromeStyle.size.tabWell
            radius: chromeStyle.radii.tabWell
            color: chromeStyle.bandColors.tabWellFill
        }

        // What the tabs are clipped to: the well, or the strip. A pill's focus ring reaches past the pill, into
        // the well's own margin and a little beyond it, so the clip overhangs the well by the ring, or it
        // would cut the ring's top and bottom. The list inside it is clipped by this, not by itself.
        //
        // A scrolled strip's clip also stops short of a tab its edge would cut (trimLeft, trimRight), the list
        // inside held where it was, so what shows is whole tabs only.
        Item {
            id: listClip
            objectName: "tabListClip"   // findChild() handle for the GUI test
            anchors.fill: root.inWell ? well : parent
            anchors.topMargin: root.pill ? -chromeStyle.size.focusRing : 0
            anchors.bottomMargin: root.pill ? -chromeStyle.size.focusRing : 0
            anchors.leftMargin: root.trimLeft
            anchors.rightMargin: root.trimRight
            clip: true

            ListView {
                id: list
                objectName: "tabList" // so offscreen tests can findChild() it
                // As tall as a tab wherever a tab is shorter than the strip: a horizontal ListView puts every
                // delegate it positions back at y 0, so a tab cannot centre itself in a taller list -- the list
                // is placed instead. Pills are centred in the clip (and so in the well); joined tabs stand on
                // the band's floor, at the strip's bottom; a Flat tab is the strip's height.
                // As wide as the clip before its trim, and where it was: trimming the clip hides a cut tab but
                // moves none.
                x: -root.trimLeft
                width: root.inWell ? well.width : listClip.parent.width
                height: root.pill || root.joined ? chromeStyle.size.tab : parent.height
                y: root.joined ? parent.height - height : (parent.height - height) / 2
                // The well's padding at either end and between the pills (chromeStyle.wellPadding, wellGap -- the
                // same the well's widths are laid out with); the Flat strip sets tabs flush.
                leftMargin: root.pill ? chromeStyle.wellPadding : 0
                rightMargin: root.pill ? chromeStyle.wellPadding : 0
                // Between tabs that are not pills, the gap tab_style.spacing names (0: they touch).
                spacing: root.pill ? chromeStyle.wellGap : chromeStyle.tabStyle.spacing
                // Shrink to content width (the Row's implicitWidth then reflects the tabs + button); the
                // parent layout caps the Row, and listClip keeps overflow tidy.
                orientation: ListView.Horizontal
                interactive: false
                model: root.controller
                // Null-guarded: when the window closes, the C++ WindowController is destroyed while this
                // QML tree is still alive, so `controller` resets to null and this binding re-evaluates
                // once more before teardown finishes (previously a TypeError in the shutdown log).
                currentIndex: root.controller ? root.controller.activeTabIndex : -1
                onCurrentIndexChanged: Qt.callLater(root.revealActiveTab)
                onCountChanged: {
                    Qt.callLater(root.revealActiveTab)
                    root.scheduleSpans()
                }
                onContentXChanged: root.scheduleSpans()

                delegate: TabItem {
                    id: tabDelegate
                    // Role values injected for this row. Declared as required properties (the modern
                    // delegate model); their names differ from this TabItem's own properties so there is
                    // no shadowing.
                    required property int index
                    required property string title
                    required property string name
                    required property color accentColor
                    required property bool isActive
                    required property int paneCount
                    required property bool zoomed
                    required property int progressState
                    required property int progressPercentage
                    required property int badge
                    required property string badgeText
                    required property int badgeProgress
                    // Read through the model object, not as a required role: a model without the tabSecure role
                    // (WindowController's SecureRole) shows no lock rather than failing the delegate.
                    required property var model

                    // A pill is the well's width, a Flat or joined tab as wide as its title; each is as tall as
                    // the list, which is placed where the tabs stand.
                    height: list.height
                    width: root.pill ? root.wellLayout.tabWidth
                         : root.equalTabWidth > 0 ? root.equalTabWidth : implicitWidth
                    labelMode: root.pill ? root.wellLayout.label : "full"
                    controller: root.controller
                    window: root.window
                    tabIndex: index
                    tabTitle: title
                    tabName: name
                    tabColor: accentColor
                    tabActive: isActive
                    tabPaneCount: paneCount
                    tabZoomed: zoomed
                    tabProgressState: progressState
                    tabProgressPercentage: progressPercentage
                    tabBadge: badge
                    tabBadgeText: badgeText
                    tabBadgeProgress: badgeProgress
                    locked: (model.tabSecure ?? 0) !== 0
                    secureState: model.tabSecure ?? 0
                    // Through the model object too: a model without the servedBy role marks no tab served.
                    servedBy: model.servedBy ?? ""
                    iconInfo: model.tabIcon ?? ({})
                    // The tabs from the slot's gap on make room for it, animated as a reorder is; and a tab
                    // whose row changed slides from where it stood (rowSlide).
                    transform: [
                        Translate {
                            x: index >= root.slotGap ? root.roomMade : 0
                            Behavior on x {
                                NumberAnimation { duration: chromeStyle.motion.standard }
                            }
                        },
                        Translate { x: tabDelegate.rowSlide }
                    ]

                    // A tab whose row a tab opened, closed or moved before it changed slides from where it stood
                    // to where the view puts it, as an offset of its own rather than the view's displaced
                    // transition: the view does not lay out again when its first tab is resized while a
                    // transition holds it (QQuickListViewPrivate::itemGeometryChanged), so a tab sliding into
                    // the place a closed first tab left, its title arriving as it went, was left wider than
                    // the strip -- cut off, or scrolled wholly out of it. The view always has the tab where it
                    // stands. Under Reduce Motion nothing slides.
                    /// How far from where the view puts it the tab is drawn, while it slides there.
                    property real rowSlide: 0
                    /// Where the tab was drawn when its row changed, until the view places it anew.
                    property real slideFromX: NaN
                    /// Whether the view has placed the tab once: a tab being made has no place to slide from.
                    property bool isPlaced: false
                    // The delegate may be gone by the time the call runs -- its tab closed, or the strip torn down.
                    Component.onCompleted: Qt.callLater(() => {
                        if (tabDelegate)
                            tabDelegate.isPlaced = true
                    })
                    onIndexChanged: {
                        if (isPlaced && chromeStyle.motion.animates && isNaN(slideFromX))
                            slideFromX = x + rowSlide
                    }
                    onXChanged: {
                        root.scheduleSpans()
                        if (isNaN(slideFromX))
                            return
                        rowSlide = slideFromX - x
                        slideFromX = NaN
                        rowSlideAnimation.restart()
                    }
                    onRowSlideChanged: root.scheduleGlassShapes()
                    NumberAnimation {
                        id: rowSlideAnimation
                        target: tabDelegate
                        property: "rowSlide"
                        to: 0
                        duration: chromeStyle.motion.standard
                        easing.type: Easing.OutCubic
                    }
                    onWidthChanged: root.scheduleSpans()
                    onHeightChanged: root.scheduleGlassShapes()
                    onGlassTintChanged: root.scheduleGlassShapes()
                    onEngagedChanged: root.engagedTabs += engaged ? 1 : -1
                    Component.onDestruction: if (engaged) root.engagedTabs -= 1

                    // A tab opened fades in (and, with motion, grows from a little smaller), as its own animation
                    // rather than the view's add transition. The view does not lay its first item out again when
                    // that item is resized while a transition holds it (QQuickListViewPrivate::itemGeometryChanged)
                    // -- and at startup the window's first tab is resized just then, its title arriving as it
                    // fades in -- which left the strip at the old width, the + standing over the tab's end. Only
                    // a tab the model adds fades: one the view creates as the strip scrolls does not.
                    //
                    // The fade drives values of its own, which the tab shows only while the fade runs: a fade
                    // stopped short, by whatever stops it, leaves the tab whole rather than at the opacity it
                    // had reached -- which once left a tab invisible for good, still holding its place.
                    property real appearOpacity: 1
                    property real appearScale: 1
                    opacity: appear.running ? appearOpacity : 1
                    scale: appear.running ? appearScale : 1
                    ListView.onAdd: appear.restart()
                    ParallelAnimation {
                        id: appear
                        objectName: "tabAppear"   // findChild() handle for the GUI test
                        NumberAnimation {
                            target: tabDelegate
                            property: "appearOpacity"
                            from: 0
                            to: 1
                            duration: chromeStyle.motion.standard
                        }
                        NumberAnimation {
                            target: tabDelegate
                            property: "appearScale"
                            from: chromeStyle.motion.animates ? 0.92 : 1
                            to: 1
                            duration: chromeStyle.motion.standard
                            easing.type: Easing.OutCubic
                        }
                    }
                }

                // No view transitions: the tabs making room for one opened, closing the gap one leaves, or
                // reordering slide themselves (rowSlide). A closed tab goes at once, so what the strip holds is
                // always what the model holds.

                // The active tab's indicator line, one for the strip, so that it slides from the tab it leaves to
                // the tab it marks; under Reduce Motion it moves at once. A tab draws its own line where this
                // one does not stand (TabItem.lineOnStrip).
                Rectangle {
                    id: slidingIndicator
                    objectName: "tabSlidingIndicator"   // findChild() handle for the GUI test
                    parent: list.contentItem
                    z: 2
                    readonly property Item tab: list.currentItem
                    readonly property real targetX: tab ? tab.x + tab.rowSlide + tab.indicatorInset : 0
                    readonly property real targetWidth: tab ? tab.indicatorWidth : 0
                    // The slide runs from the tab the line leaves, and only when the active tab changes: at
                    // startup, and as tabs resize or scroll, the line stays on its tab. A tab that closed has
                    // no place to slide from (a guarded Item property reads null once its object is gone).
                    property Item lastTab: null
                    property real fromX: 0
                    property real fromWidth: 0
                    property real travel: 1
                    onTabChanged: {
                        if (chromeStyle.motion.animates && lastTab !== null && tab !== null) {
                            fromX = lastTab.x + lastTab.rowSlide + lastTab.indicatorInset
                            fromWidth = lastTab.indicatorWidth
                            slide.restart()
                        }
                        lastTab = tab
                    }
                    NumberAnimation {
                        id: slide
                        target: slidingIndicator
                        property: "travel"
                        from: 0
                        to: 1
                        duration: chromeStyle.motion.standard
                        easing.type: Easing.OutCubic
                    }
                    visible: tab !== null && tab.lineOnStrip
                    // Exactly on the tab once the slide is over, where a blend would leave a rounding error.
                    x: travel >= slide.to ? targetX : fromX + (targetX - fromX) * travel
                    y: tab ? tab.y + tab.indicatorY : 0
                    width: travel >= slide.to ? targetWidth : fromWidth + (targetWidth - fromWidth) * travel
                    height: chromeStyle.size.progressBar
                    color: tab ? tab.indicatorTint : "transparent"
                }
            }
        }

        // The overflow cue: where tabs lie beyond the shown ones, that edge of the tabs shades away, as if the
        // tabs ran on under it. The wheel over the strip, and the keyboard, reach them.
        OverflowCue {
            objectName: "tabOverflowBefore"   // findChild() handle for the GUI test
            leading: true
            visible: root.stripWindow.before
            // Inside the well's padding, over the first pill's end rather than the well's rim.
            x: listClip.x + (root.inWell ? chromeStyle.wellPadding : 0)
            y: listClip.y + list.y
            height: list.height
        }
        OverflowCue {
            objectName: "tabOverflowAfter"   // findChild() handle for the GUI test
            leading: false
            visible: root.stripWindow.after
            x: listClip.x + listClip.width - width - (root.inWell ? chromeStyle.wellPadding : 0)
            y: listClip.y + list.y
            height: list.height
        }

        // Horizontal wheel over the tabs switches tabs. A MouseArea rather than a WheelHandler: both
        // axes are needed in one callback (the vertical one tells a sideways gesture from the sideways
        // drift of a vertical one), and acceptedButtons: Qt.NoButton leaves every click, hover and drag
        // in the TabItem delegates below completely untouched.
        //
        // Scoped to this Item, which is sized to the tabs' content width -- so the gesture works over the
        // tabs themselves and does not swallow the wheel over the "+" button beside them.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.NoButton
            z: 1
            onWheel: (wheel) => {
                // Null-guarded like the bindings above: the C++ controller is destroyed while this QML
                // tree is still alive during window teardown.
                if (root.controller)
                    root.controller.dispatchTabStripWheel(wheel.pixelDelta.x, wheel.pixelDelta.y,
                                                          wheel.angleDelta.x, wheel.angleDelta.y,
                                                          wheel.phase, wheel.inverted)
                wheel.accepted = true
            }
        }

        // The gaps between the tabs, before the first and after the last, and the empty bar beyond: a node
        // dropped there becomes a tab of its own at that slot (a tab of this window's is reordered to it).
        // The tabs' own DropAreas lie above this one, over the middle of each tab.
        DropArea {
            id: dropArea
            objectName: "tabGapDropArea"
            // Beneath the tabs' own DropAreas, which take the middle of each tab.
            z: -1
            x: 0
            y: 0
            width: Math.max(parent.width, root.availableWidth)
            height: parent.height
            // Accept only Contour node drags — a keyless DropArea would also light up for file/text OS
            // drags. Qt 6.11 has no Drag.keys on the source, so we key the DropArea on the mime format.
            keys: [NodeDrag.mime]
            /// The drag's JSON, and the gap it is over: -1 when it is over no gap.
            property string nodePayload: ""
            property int gapIndex: -1
            /// What the slot names: the dragged pane's or tab's title.
            property string title: ""

            function locate(drag) {
                // As this drag sees the strip: no slot beside a tab of its own it carries, which a drop there
                // would put back where it is.
                const hit = root.controller ? root.controller.tabBarHit(drag.x, nodePayload) : undefined
                gapIndex = hit !== undefined && hit.spot === TabBarSpot.Gap ? hit.index : -1
            }

            onEntered: (drag) => {
                nodePayload = drag.getDataAsString(NodeDrag.mime)
                title = root.controller ? root.controller.dragTitle(nodePayload) : ""
                root.reportSpans()
                locate(drag)
                drag.accepted = true
            }
            onPositionChanged: (drag) => {
                locate(drag)
                drag.accepted = true
            }
            onExited: {
                gapIndex = -1
                nodePayload = ""
            }
            onDropped: (drop) => {
                locate(drop)
                const payload = drop.getDataAsString(NodeDrag.mime)
                const gap = gapIndex
                gapIndex = -1
                nodePayload = ""
                if (root.controller && gap >= 0)
                    root.controller.dropNodeInGap(gap, payload)
                // Every drop recognised is accepted, or the drag would end as a drop outside every window and
                // open one.
                drop.accept(Qt.MoveAction)
            }
        }

        // The slot: a dashed, tab-shaped outline in the accent where the dropped node would become a tab,
        // named for it. Between two tabs they have moved apart for it (roomMade), so it overlaps no title.
        Item {
            id: insertionSlot
            objectName: "tabInsertionSlot"
            z: 2
            visible: dropArea.containsDrag && dropArea.gapIndex >= 0
            width: root.slotWidth
            height: list.height
            x: root.slotX(dropArea.gapIndex)
            y: listClip.y + list.y + list.height - height
            /// The slot's edge and tint: the chrome's accent, as every "lands here" cue is.
            readonly property color mark: chromeStyle.paletteRevision < 0 ? "transparent" : chromeStyle.accentColor

            Rectangle {
                anchors.fill: parent
                radius: chromeStyle.radii.tab
                color: Qt.alpha(insertionSlot.mark, 0.18)
            }
            DashedFrame {
                anchors.fill: parent
                cornerInset: chromeStyle.radii.tab
                color: insertionSlot.mark
            }
            Text {
                objectName: "tabInsertionSlotLabel"
                anchors.centerIn: parent
                width: parent.width - chromeStyle.space.s4 - chromeStyle.space.s4
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideRight
                text: dropArea.title !== "" ? dropArea.title : qsTr("New tab")
                font: chromeStyle.activeTabFont(chromeStyle.type.tab)
                color: chromeStyle.bandColors.tabText
            }
        }
    }

    // The new-tab button: on the Flat shape only, since the Pill band draws its own (TitleBar's
    // ToolbarButton). A Loader, so the shape without it has no second "newTabButton" for a test to find.
    Loader {
        id: newTabLoader
        active: !root.suppressNewTab && !root.pill && chromeStyle.tabStyle.showsNewTabButton
        y: root.joined ? root.joinedButtonY : 0
        height: root.joined ? chromeStyle.size.stripButton : root.height
        sourceComponent: ToolButton {
            id: newTabButton
            // On a bar of the user's colour (tab_style.bar_fill) the glyph takes the bar's ink: the palette's
            // button text, and the icon colour the Windows style draws its label in, were chosen for the
            // OS window colour. Bindings with `when`, so without a bar colour the style's own stay.
            Binding {
                target: newTabButton.palette
                property: "buttonText"
                value: chromeStyle.bandColors.tabTextActive
                when: chromeStyle.tabStyle.hasBarGround
            }
            Binding {
                target: newTabButton
                property: "icon.color"
                value: chromeStyle.bandColors.tabTextActive
                when: chromeStyle.tabStyle.hasBarGround
            }
            objectName: "newTabButton"
            height: newTabLoader.height
            text: chromeStyle.newTabGlyph
            Accessible.name: qsTr("New tab")
            // Wider than a tab's close glyph (see UiStyleTokens::stripButtonUnits): this and the dropdown
            // beside it are permanent, frequently used targets, so the style pads them out.
            width: chromeStyle.stripButtonWidth
            font: chromeStyle.newTabFont
            focusPolicy: Qt.NoFocus
            onClicked: root.controller.createNewTab()
            KitToolTipHost {
                text: qsTr("New tab")
                shortcutCommand: "CreateNewTab"
                toolTipName: "newTabToolTip"
            }
            // Flat, transparent chrome so the button blends into the strip background instead of showing
            // an opaque style button panel; a subtle highlight wash gives hover feedback.
            background: Rectangle {
                radius: root.joined ? chromeStyle.radii.control : 0
                color: newTabButton.hovered ? chromeStyle.wash(newTabButton.palette.highlight)
                                            : "transparent"
            }
        }
    }

    // The new-tab profile dropdown: the "▾" beside "+", where the row reaches the profiles by a caret
    // (layout.profileMenu). Asks the controller, which publishes one entry per configured profile (open a new
    // tab with it) and asks for the menu, which the title bar pops below this button — the Windows-Terminal
    // split-button idiom.
    Loader {
        id: newTabMenuLoader
        active: !root.pill && chromeStyle.layout.profileMenu === chromeStyle.layout.caret
                && !root.suppressNewTab && chromeStyle.tabStyle.showsNewTabButton
        y: root.joined ? root.joinedButtonY : 0
        height: root.joined ? chromeStyle.size.stripButton : root.height
        sourceComponent: ToolButton {
            id: newTabMenuButton
            // On a bar of the user's colour (tab_style.bar_fill) the glyph takes the bar's ink: the palette's
            // button text, and the icon colour the Windows style draws its label in, were chosen for the
            // OS window colour. Bindings with `when`, so without a bar colour the style's own stay.
            Binding {
                target: newTabMenuButton.palette
                property: "buttonText"
                value: chromeStyle.bandColors.tabTextActive
                when: chromeStyle.tabStyle.hasBarGround
            }
            Binding {
                target: newTabMenuButton
                property: "icon.color"
                value: chromeStyle.bandColors.tabTextActive
                when: chromeStyle.tabStyle.hasBarGround
            }
            objectName: "newTabMenuButton"
            height: newTabMenuLoader.height
            text: chromeStyle.menuGlyph
            Accessible.name: qsTr("New tab with profile")
            // The joined strip's profile button is narrower than its "+" (the win board's 28 beside 36).
            width: root.joined ? chromeStyle.size.profileButton : chromeStyle.stripButtonWidth
            font: chromeStyle.menuFont
            focusPolicy: Qt.NoFocus
            KitToolTipHost {
                text: qsTr("New tab with profile…")
                toolTipName: "newTabMenuToolTip"
            }
            onClicked: {
                if (root.controller)
                    root.controller.openNewTabMenu(newTabMenuButton.mapToItem(null, 0, newTabMenuButton.height))
            }
            background: Rectangle {
                radius: root.joined ? chromeStyle.radii.control : 0
                color: newTabMenuButton.hovered ? chromeStyle.wash(newTabMenuButton.palette.highlight)
                                                : "transparent"
            }
        }
    }

    // The context menu of every tab: ONE menu for the strip, not one per delegate, rebuilt once per
    // publish. The controller publishes the right-clicked tab's rows, then asks for the menu with that
    // tab's index; it opens below that tab's delegate rather than at the live pointer, so where it opens
    // does not depend on where the mouse happens to be.
    ActionContextMenu {
        id: tabContextMenu
        objectName: "tabContextMenu"
        entries: root.controller ? root.controller.tabContextMenuModel : []
        onPicked: (actionId) => { if (root.controller) root.controller.triggerTabContextMenuAction(actionId) }
    }

    Connections {
        target: root.controller
        function onTabContextMenuRequested(index) {
            // A delegate exists only once the list is laid out, and only while it is in view: lay it out
            // first, and bring a tab scrolled out of the strip back into view, so the menu still opens
            // under the tab it names.
            list.forceLayout()
            if (!list.itemAtIndex(index))
                list.positionViewAtIndex(index, ListView.Contain)
            const item = list.itemAtIndex(index)
            if (item)
                tabContextMenu.popup(item, 0, item.height)
            else
                tabContextMenu.popup(list, 0, list.height)
        }
    }
}
