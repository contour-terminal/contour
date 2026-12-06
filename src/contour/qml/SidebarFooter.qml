// vim:syntax=qml
// Counts above a named attention action. Eligibility uses the same rule as the jump, even when filtered.
// With no target the action explains why it is unavailable; a narrow footer drops the chord, not its label.
import QtQuick
import Contour.Terminal

Item {
    id: root
    objectName: "sidebarFooter"

    /// The sidebar's model.
    required property var sidebar
    /// The window's controller, which names the jump's configured chord.
    required property var controller
    readonly property alias actionButton: jumpAction

    readonly property string fullCounts: root.sidebar ? root.sidebar.footerText : ""
    readonly property string compactCounts: root.sidebar ? root.sidebar.footerCompactText : ""
    readonly property bool canJump: !!root.sidebar && root.sidebar.attentionAvailable
    readonly property string actionText: root.canJump ? qsTr("Next needing attention") : qsTr("No panes need attention")
    readonly property string actionDescription: root.canJump
        ? qsTr("Visits requests for input, failures, and unseen completions.\nOrdinary output and running tasks are skipped.")
        : qsTr("No requests for input, failures, or unseen completions.\nRunning tasks and ordinary output do not need attention.")
    // The full wording whenever it fits alone (SidebarModel.footerCounts); the compact one before an ellipsis.
    readonly property string counts: root.fullFits ? root.fullCounts : root.compactCounts
    readonly property bool fullFits: root.sidebar === null || root.sidebar === undefined
        || root.sidebar.footerCounts(root.width - root.countsStart - root.inset, fullMetrics.advanceWidth)
           === SidebarRows.FooterCounts.Full
    readonly property string jumpChord: {
        root.shortcutRevision
        return root.controller && root.controller.shortcutText
            ? root.controller.shortcutText("JumpToNextAttention") : ""
    }
    // shortcutText is invokable: the reload signal invalidates this binding explicitly.
    property int shortcutRevision: 0
    Connections {
        target: root.controller
        ignoreUnknownSignals: true
        function onShortcutsChanged() { ++root.shortcutRevision }
    }
    // The footer's ends: a cell on the Terminal row, whose small spacing steps are no cells at all.
    readonly property real inset: chromeStyle.sidebar.dividerGlyph !== ""
                                  ? Math.max(chromeStyle.space.s3, chromeStyle.cellWidth) : chromeStyle.space.s3

    // Where the counts start, the gap the chord keeps from them, and the room both share.
    readonly property real countsStart: chromeStyle.space.s4
    readonly property real chordGap: chromeStyle.sidebar.dividerGlyph !== ""
                                     ? Math.max(chromeStyle.space.s2, chromeStyle.cellWidth) : chromeStyle.space.s2
    TextMetrics { id: fullMetrics; font: chromeStyle.type.footnote; text: root.fullCounts }

    implicitHeight: countsText.height + jumpAction.height

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: chromeStyle.sidebar.look === chromeStyle.sidebar.cellTree ? 0 : chromeStyle.borderWidth
        color: chromeStyle.paletteRevision < 0 ? "transparent" : chromeStyle.colors.sidebarDivider
    }

    Text {
        id: countsText
        objectName: "sidebarFooterCounts"
        anchors.left: parent.left
        anchors.leftMargin: root.countsStart
        anchors.right: parent.right
        anchors.rightMargin: root.inset
        anchors.top: parent.top
        height: visible ? chromeStyle.sidebar.footerHeight : 0
        verticalAlignment: Text.AlignVCenter
        visible: text !== ""
        textFormat: Text.PlainText
        text: root.counts
        font: chromeStyle.type.footnote
        color: chromeStyle.paletteRevision < 0 ? "transparent" : chromeStyle.colors.sidebarSecondaryInk
        elide: Text.ElideRight
        Accessible.role: Accessible.StaticText
        Accessible.name: text
    }

    Item {
        id: jumpAction
        objectName: "sidebarFooterJump"
        anchors.left: parent.left
        anchors.leftMargin: root.countsStart
        anchors.right: parent.right
        anchors.rightMargin: root.inset
        anchors.bottom: parent.bottom
        height: chromeStyle.sidebar.footerHeight
        enabled: root.canJump
        activeFocusOnTab: enabled
        Accessible.role: Accessible.Button
        Accessible.name: root.actionText
        Accessible.description: root.actionDescription
        Accessible.onPressAction: activate()
        function activate() {
            if (root.canJump && root.controller) root.controller.jumpToNextAttention()
        }
        Keys.onReturnPressed: activate()
        Keys.onEnterPressed: activate()
        Keys.onSpacePressed: activate()

        HoverHandler { id: hover }
        TapHandler {
            id: press
            acceptedButtons: Qt.LeftButton
            onTapped: jumpAction.activate()
        }
        Rectangle {
            anchors.fill: parent
            radius: chromeStyle.radii.control
            color: press.pressed ? chromeStyle.colors.controlPressedFill
                : hover.hovered || jumpAction.activeFocus ? chromeStyle.colors.tabHoverFill : "transparent"
        }
        FocusRing { shown: jumpAction.activeFocus; hostRadius: chromeStyle.radii.control }
        Text {
            id: actionLabel
            objectName: "sidebarFooterJumpLabel"
            anchors.left: parent.left
            anchors.right: chord.visible ? chord.left : parent.right
            anchors.rightMargin: chord.visible ? root.chordGap : 0
            anchors.verticalCenter: parent.verticalCenter
            text: root.actionText
            textFormat: Text.PlainText
            font: chromeStyle.type.footnote
            color: root.canJump ? chromeStyle.colors.tabText : chromeStyle.colors.sidebarSecondaryInk
            elide: Text.ElideRight
            Accessible.ignored: true
        }
        Text {
            id: chord
            objectName: "sidebarFooterChord"
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            visible: root.canJump && text !== "" && actionLabel.implicitWidth + root.chordGap + implicitWidth <= parent.width
            textFormat: Text.PlainText
            text: root.jumpChord
            font: chromeStyle.type.footnote
            color: chromeStyle.colors.sidebarSecondaryInk
            Accessible.ignored: true
        }
    }
    // Outside the disabled action so its explanation is still available on hover.
    KitToolTipHost {
        anchors.fill: jumpAction
        text: root.actionText + "\n" + root.actionDescription
        shortcut: root.jumpChord
        toolTipName: "sidebarFooterJumpToolTip"
    }
}
