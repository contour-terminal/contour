// vim:syntax=qml
// The one confirmation for closing something. By default the window decides whether to ask and words the question
// (WindowController.closeQuestionRequested), and the destructive button calls confirmRequestedClose. With
// `confirm_close: sidebar` it is about a workspace, a tab or a pane: the sidebar's menu always asks
// (sidebarCloseConfirmationRequested), and a workspace whose panes run programs asks when it is closed any other
// way (closeWorkspaceConfirmationRequested). What it then says comes from the window's table, one row
// per kind (WindowController.closeConfirmation), so this item has no per-kind branch: Cancel is the default and
// Escape cancels; the destructive button calls WindowController.confirmClose with the node's ids.
import QtQuick
import Contour.Terminal

KitDialog {
    id: root
    objectName: "closeConfirmation"

    /// The window's controller.
    property var controller: null
    /// The node's kind, a SidebarRows.CloseKind.
    property int kind: 0
    /// The ids naming the node; 64-bit, so not ints. A workspace has no tab and no pane.
    property var workspace: 0
    property var tab: 0
    property var pane: 0
    /// The node's name; empty when it has none.
    property string nodeLabel
    /// The running program's name; empty when none is known.
    property string program

    /// The wording the window gave its question; null while the dialog is about a sidebar node.
    property var askedWording: null

    /// What the dialog says: { heading, message, acceptText }.
    readonly property var wording: root.askedWording ? root.askedWording : root.controller
        ? root.controller.closeConfirmation(root.kind, root.workspace, root.tab, root.nodeLabel, root.program)
        : ({})

    /// Asks about the node the arguments name.
    function ask(nodeKind, workspaceId, tabId, paneId, label, programName) {
        root.askedWording = null
        root.kind = nodeKind
        root.workspace = workspaceId
        root.tab = tabId
        root.pane = paneId
        root.nodeLabel = label
        root.program = programName
        root.open()
    }

    /// Asks the window's own question, worded as @p question says.
    function askRequested(question) {
        root.askedWording = question
        root.open()
    }

    heading: root.wording.heading ?? ""
    message: root.wording.message ?? ""
    acceptText: root.wording.acceptText ?? qsTr("Close")
    rejectText: qsTr("Cancel")
    acceptRole: chromeStyle.statusDanger
    defaultButton: KitDialog.Reject
    onAccepted: {
        if (!root.controller)
            return
        if (root.askedWording)
            root.controller.confirmRequestedClose()
        else
            root.controller.confirmClose(root.kind, root.workspace, root.tab, root.pane)
    }
}
