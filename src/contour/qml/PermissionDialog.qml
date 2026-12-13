// vim:syntax=qml
// The permission wall's one dialog: what a session asks its user (TerminalSession.pendingPermission), as a
// KitDialog -- titled by the action, its detail as lines, one checkbox for how long the answer stands, and
// the two answers, Deny and Allow, labelled by the question.
//
// It answers through `answered`, exactly once per question shown: a button, or Escape, which is Deny for
// this once whatever the box says. Every way it closes hands the focus back to `focusTarget`.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Contour.Terminal

KitDialog {
    id: root
    objectName: "permissionDialog"

    /// The question, as TerminalSession.pendingPermission() publishes it; `({})` while none is asked.
    required property var prompt
    /// Where the focus goes once the dialog closes: the terminal it asked over.
    property var focusTarget: null

    /// The user answered: a Permission.PermissionDecision and a Permission.PermissionMemory.
    signal answered(int decision, int memory)

    // Set as each question opens, so a doubled close (a button, then a stray Escape) answers only once.
    property bool _answered: false
    /// True while `answered` is being emitted. The dialog closes only after that returns, so a question put
    /// up from inside the answer must be presented once it has: see SessionChrome's follow().
    property bool answering: false

    readonly property var _lines: root.prompt.lines !== undefined ? root.prompt.lines : []
    // The most the lines may take: half of what the dialog hangs in.
    readonly property real _linesRoom: root.parent ? root.parent.height / 2 : linesColumn.implicitHeight
    // A row laid out on the character grid (the Terminal row): its scroll area draws no Qt scroll bar, and a
    // verbatim line wraps there rather than being cut, since a cell grid has no ellipsis to spare.
    readonly property bool _onGrid: chromeStyle.widthQuantum > 1

    function _answer(decision, memory) {
        if (root._answered)
            return;
        root._answered = true;
        root.answering = true;
        root.answered(decision, memory);
        root.answering = false;
    }

    function _memoryFor(checked) {
        return checked ? root.prompt.rememberScope : Permission.Once;
    }

    heading: root.prompt.title !== undefined ? root.prompt.title : ""
    message: ""
    description: root._lines.map(line => line.text).join("\n")
    acceptText: root.prompt.allowText !== undefined ? root.prompt.allowText : ""
    rejectText: root.prompt.denyText !== undefined ? root.prompt.denyText : ""
    // Off while the session holds Allow for a moment after a re-presentation, and for a consent that can only
    // be remembered while the box is unticked.
    acceptEnabled: root.prompt.allowHeld !== true
                   && !(root.prompt.allowOnce === Permission.Withheld && !permissionRemember.checked)
    defaultButton: root.prompt.defaultDecision === Permission.Allow ? KitDialog.Accept : KitDialog.Reject
    // Escape is no answer to keep: it is answered below, as Deny for this once (never the box's scope).
    closePolicy: Popup.NoAutoClose
    // The checkbox's line is the widest control the body holds.
    bodyControlsWidth: permissionRemember.implicitWidth

    /// Shows @p question: opens the dialog, or, while it is open, shows what the question asks now. A question
    /// other than the one shown starts afresh -- unanswered, the box as the question sets it.
    function present(question) {
        let fresh = !root.visible || question.id !== root.prompt.id;
        root.prompt = question;
        if (fresh) {
            root._answered = false;
            permissionRemember.checked = question.initialMemory !== undefined
                                         && question.initialMemory !== Permission.Once;
        }
        // Opened again even while it closes: a question re-presented is closed and opened in one step.
        if (fresh || !root.visible)
            root.open();
    }
    onAccepted: root._answer(Permission.Allow, root._memoryFor(permissionRemember.checked))
    onRejected: root._answer(Permission.Deny, root._memoryFor(permissionRemember.checked))
    onEscaped: {
        root._answer(Permission.Deny, Permission.Once);
        root.close();
    }
    onClosed: if (root.focusTarget !== null && root.focusTarget !== undefined) root.focusTarget.forceActiveFocus()

    bodyData: [
        // The detail scrolls once it is taller than half the window -- an extension may declare many
        // commands -- so the checkbox and the two buttons always stay in view.
        ScrollView {
            id: permissionLines
            objectName: "permissionLines"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(linesColumn.implicitHeight, root._linesRoom)
            clip: true
            contentWidth: availableWidth
            contentHeight: linesColumn.implicitHeight
            // Never sideways: the lines wrap at its width. Upright, the bar shows on overflow only, and on the
            // grid not at all until the row has a thumb column of its own -- the wheel and keys still scroll.
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical.policy: root._onGrid ? ScrollBar.AlwaysOff : ScrollBar.AsNeeded

            ColumnLayout {
                id: linesColumn
                width: permissionLines.availableWidth
                spacing: chromeStyle.space.s3

                Repeater {
                    model: root._lines

                    Label {
                        required property var modelData
                        objectName: "permissionLine"
                        Layout.fillWidth: true
                        text: modelData.text
                        // Program-supplied, made safe by the session: text, never markup.
                        textFormat: Text.PlainText
                        font: modelData.weight === Permission.Strong ? chromeStyle.type.footnoteStrong
                                                                     : chromeStyle.type.footnote
                        color: chromeStyle.colors.paletteText
                        readonly property bool _cut: modelData.style === Permission.Verbatim && !root._onGrid
                        wrapMode: _cut ? Text.NoWrap
                                       : modelData.style === Permission.Verbatim ? Text.WrapAnywhere : Text.Wrap
                        elide: _cut ? Text.ElideRight : Text.ElideNone
                    }
                }
            }
        },
        CheckBox {
            id: permissionRemember
            objectName: "permissionRemember"
            text: root.prompt.rememberText !== undefined ? root.prompt.rememberText : ""
            // A question whose answer may not stand (a switch to an ad-hoc host) offers no box at all.
            visible: text !== ""
            font: chromeStyle.type.footnote
            // The box starts at the body text's edge, as the lines above it do.
            padding: 0
            leftPadding: 0
            spacing: chromeStyle.space.s3
            Accessible.role: Accessible.CheckBox
            Accessible.name: text

            // The kit's box, not the style's: a control-rounded square filled in the accent under the on-accent
            // ink's check mark (two strokes, no glyph) where the row draws shapes; the row's switch glyphs
            // ("[x]", "[ ]") where it draws cells.
            readonly property bool _cells: chromeStyle.layout.drawsCells
            readonly property real _box: Math.round(permissionRemember.font.pixelSize > 0
                                                    ? permissionRemember.font.pixelSize
                                                    : permissionRemember.font.pointSize * 4 / 3)
            indicator: Item {
                x: 0
                y: (permissionRemember.height - height) / 2
                implicitWidth: permissionRemember._cells ? cellMark.implicitWidth : permissionRemember._box
                implicitHeight: permissionRemember._cells ? cellMark.implicitHeight : permissionRemember._box

                Text {
                    id: cellMark
                    visible: permissionRemember._cells
                    text: permissionRemember.checked ? chromeStyle.switchOnGlyph : chromeStyle.switchOffGlyph
                    font: permissionRemember.font
                    color: chromeStyle.colors.paletteText
                    Accessible.ignored: true
                }

                Rectangle {
                    objectName: "permissionRememberBox"
                    visible: !permissionRemember._cells
                    anchors.fill: parent
                    // A small square's corner (the tab icon square's), not a control's: a control radius rounds a box
                    // this size into a radio button.
                    radius: chromeStyle.radii.tabIcon
                    color: chromeStyle.paletteRevision < 0 ? "transparent"
                           : permissionRemember.checked ? chromeStyle.statusFill(chromeStyle.statusRunning)
                           : chromeStyle.colors.controlFill
                    border.width: permissionRemember.checked ? 0 : chromeStyle.borderWidth
                    // The separator is a hairline, translucent on macOS: too faint to be a box's only edge. The off
                    // switch track is drawn to be seen.
                    border.color: chromeStyle.colors.switchOffFill

                    // The check mark: a drawn shape (config::checkMarkIcon), in the on-accent ink.
                    SymbolicIcon {
                        objectName: "permissionRememberCheck"
                        anchors.centerIn: parent
                        visible: permissionRemember.checked
                        icon: ({ name: chromeStyle.layout.checkMarkIcon.name,
                                 source: chromeStyle.layout.checkMarkIcon.source,
                                 color: chromeStyle.paletteRevision < 0 ? "transparent"
                                        : chromeStyle.onStatusColor(chromeStyle.statusRunning),
                                 width: permissionRemember._box, height: permissionRemember._box })
                    }
                }
            }
            contentItem: Text {
                text: permissionRemember.text
                font: permissionRemember.font
                color: chromeStyle.colors.paletteText
                leftPadding: permissionRemember.indicator.width + permissionRemember.spacing
                verticalAlignment: Text.AlignVCenter
                wrapMode: Text.Wrap
                Accessible.ignored: true
            }
        }
    ]
}
