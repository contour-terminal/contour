// Workspace actions stay together wherever the sidebar toggle is hosted.
import QtQuick

Item {
    id: root
    objectName: "workspaceControls"

    required property var controller
    required property var sidebarToggle
    property bool filterShown: false
    signal filterToggleRequested()
    property real extent: chromeStyle.size.toolbarButton
    property var colors: chromeStyle.colors
    property color glyphColor: root.colors.tabText
    property bool toolbarHasFocus: false
    property bool ownsDragSurface: true
    readonly property bool expanded: root.sidebarToggle.shown ?? false
    readonly property Item newTabButton: actions.item ? actions.item.newTabButton : null
    readonly property var toolbarItems: [toggleButton].concat(actions.item ? actions.item.toolbarItems : [])

    property real spacing: chromeStyle.sidebar.dividerGlyph !== ""
        ? Math.max(chromeStyle.space.s3, chromeStyle.cellWidth) : chromeStyle.space.s3
    implicitWidth: buttons.implicitWidth
    implicitHeight: buttons.implicitHeight

    TitleBarGestures {
        objectName: "workspaceControlsGestures"
        anchors.fill: parent
        enabled: root.ownsDragSurface
        windowController: root.controller
    }

    Row {
        id: buttons
        spacing: root.spacing

        SidebarControlButton {
            id: toggleButton
            objectName: "sidebarToggle"
            control: "toggle"
            colors: root.colors
            extent: root.extent
            implicitWidth: chromeStyle.snapToCells(extent)
            glyphColor: root.glyphColor
            accessibleName: root.sidebarToggle.label ?? ""
            checkable: true
            checked: root.expanded
            focusRingShown: activeFocus && root.toolbarHasFocus
            onClicked: if (root.controller) root.controller.toggleSidebar()
        }

        Loader {
            id: actions
            active: root.expanded
            visible: active
            width: active && item ? item.implicitWidth : 0
            sourceComponent: Row {
                spacing: root.spacing
                readonly property Item newTabButton: tabButton
                readonly property var toolbarItems: [tabButton, workspaceButton, filterButton].filter(item => item.visible)

                SidebarControlButton {
                    id: tabButton
                    objectName: "sidebarNewTabButton"
                    control: "newTab"
                    visible: chromeStyle.tabStyle.showsNewTabButton
                    colors: root.colors
                    extent: root.extent
                    implicitWidth: chromeStyle.snapToCells(extent)
                    glyphColor: root.glyphColor
                    accessibleName: qsTr("New tab")
                    accessibleDescription: qsTr("Right-click or press and hold for a new tab with a profile")
                    focusRingShown: activeFocus && root.toolbarHasFocus
                    onClicked: if (root.controller) root.controller.createNewTab()
                    onSecondaryClicked: if (root.controller) root.controller.openNewTabMenu(mapToItem(null, 0, height))
                }

                SidebarControlButton {
                    id: workspaceButton
                    objectName: "sidebarNewWorkspaceButton"
                    control: "newWorkspace"
                    colors: root.colors
                    extent: root.extent
                    implicitWidth: chromeStyle.snapToCells(extent)
                    glyphColor: root.glyphColor
                    accessibleName: qsTr("New workspace")
                    dropSidebar: root.controller ? root.controller.sidebar : null
                    focusRingShown: activeFocus && root.toolbarHasFocus
                    onClicked: if (root.controller) root.controller.newWorkspace()
                }

                SidebarControlButton {
                    id: filterButton
                    objectName: "sidebarFilterButton"
                    control: "filter"
                    colors: root.colors
                    extent: root.extent
                    implicitWidth: chromeStyle.snapToCells(extent)
                    glyphColor: root.glyphColor
                    accessibleName: root.filterShown ? qsTr("Hide workspace filter") : qsTr("Filter workspaces")
                    toolTipText: root.filterShown
                        ? qsTr("Filter workspaces\nClick to clear and hide; shortcut focuses the filter.")
                        : qsTr("Filter workspaces")
                    checkable: true
                    checked: root.filterShown
                    focusRingShown: activeFocus && root.toolbarHasFocus
                    onClicked: root.filterToggleRequested()
                }
            }
        }
    }
}
