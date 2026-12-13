// vim:syntax=qml
// The kit's modal dialog: a heading, a message and an accept/reject pair on a PopupSurface.
//
// Built on QtQuick.Controls' in-scene Dialog, never QtQuick.Dialogs (see ConfirmDialog.qml). Where it
// appears is a token: a sheet hanging below the window's band when `layout.dialog` is `layout.sheet`,
// centred otherwise. Its width, insets, fonts and colours all come from the `chromeStyle` tokens, so this
// file never learns which style is active. It is never narrower than its widest row of controls -- the
// buttons, and whatever the body names in `bodyControlsWidth` -- and in whole cells where the chrome is.
//
// Keyboard: the modal popup keeps focus inside itself, Esc rejects it, and Enter takes the default button
// (the accept button, unless `defaultButton` names the reject one) -- never a disabled accept. The default
// button is the one drawn filled.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root
    objectName: "kitDialog"

    /// The bold heading line.
    property string heading
    /// The explanatory text under the heading.
    property string message
    /// The label on the accept button.
    property string acceptText: qsTr("OK")
    /// The label on the reject button.
    property string rejectText: qsTr("Cancel")
    /// The accept button's StatusColorRole; `chromeStyle.statusDanger` makes it destructive.
    property int acceptRole: chromeStyle.statusRunning
    /// Whether the accept button can be pressed; while false, Enter does nothing either.
    property bool acceptEnabled: true
    /// What a screen reader reads as the dialog's description: the message, unless the body says more.
    property string description: message
    /// What sits between the message and the buttons: a dialog's own controls (a field, a checkbox, lines).
    property alias bodyData: bodySlot.data
    /// The widest row of the body's controls (a checkbox's line), which the dialog grows to hold; 0 for none.
    property real bodyControlsWidth: 0

    /// Which button takes the initial focus and Enter, and is drawn filled.
    enum DefaultButton {
        Accept,
        Reject
    }
    /// A KitDialog.DefaultButton.
    property int defaultButton: KitDialog.Accept

    // The default that holds: the one asked for, unless it is the reject button and that is not shown (a dialog
    // with nothing to decline) -- then the one button there is.
    readonly property int _defaultRole: root.defaultButton === KitDialog.Reject && root.rejectText.length > 0
                                        ? KitDialog.Reject : KitDialog.Accept

    // The buttons, one row per role (_orderedRows puts them in the order they stand). A row says what
    // its button reads and does; how it is drawn follows from whether it is the default (_prominenceOf).
    readonly property var _buttonRows: [
        { role: KitDialog.Reject, name: "kitDialogReject", text: root.rejectText, statusRole: chromeStyle.statusRunning,
          enabled: true, shown: root.rejectText.length > 0, press: () => root.reject() },
        { role: KitDialog.Accept, name: "kitDialogAccept", text: root.acceptText, statusRole: root.acceptRole,
          enabled: root.acceptEnabled, shown: true, press: () => root.accept() }
    ]

    // The rows in the order their buttons stand, and take Tab: the default at the row's place for it
    // (chromeStyle.layout.dialogButtonOrder) -- the trailing end on macOS, GNOME and the Terminal row, the
    // leading end on Windows -- whichever role it is, so every dialog of a row puts its default in one place.
    readonly property var _orderedRows: chromeStyle.layout.dialogButtonOrder(root._defaultRole)
                                        .map(role => root._buttonRows.find(row => row.role === role))

    // The button a row draws: the default is the primary one, filled in its status colour (the accept role's,
    // a destructive accept's danger; the accent for a default reject button); the other is secondary, its
    // label in its own role's hue where that is not the ordinary one (a destructive Close it does not default
    // to), as macOS writes it.
    function _prominenceOf(row) {
        return row.role === root._defaultRole ? KitButton.Primary : KitButton.Secondary;
    }
    function _statusRoleOf(row) {
        return row.role === root._defaultRole && row.role === KitDialog.Reject ? chromeStyle.statusRunning
                                                                                : row.statusRole;
    }

    /// Whether the heading row shows a close control, which emits `escaped` as Escape does: for a dialog that
    /// may be put away without an answer.
    property bool closable: false

    /// Escape was pressed while the dialog keeps it (its closePolicy has no CloseOnEscape): a dialog for
    /// which Escape means something else than its reject button answers it here.
    signal escaped()

    /// Takes the default button, as Enter does.
    function pressDefault() {
        if (root._defaultRole === KitDialog.Reject)
            root.reject();
        else if (root.acceptEnabled)
            root.accept();
    }

    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    padding: chromeStyle.space.s8

    // The token's width, grown to hold the widest row of controls, in whole width quanta (cells on the
    // Terminal row, pixels elsewhere) -- and never wider than what it hangs in, less a margin either side.
    readonly property real _controlsWidth: Math.max(buttonRow.implicitWidth, root.bodyControlsWidth)
    readonly property real _wantedWidth: Math.max(chromeStyle.size.dialogWidth,
                                                  root._controlsWidth + root.leftPadding + root.rightPadding)
    readonly property real _room: parent ? parent.width - 2 * chromeStyle.space.s8 : root._wantedWidth
    width: Math.min(chromeStyle.widthQuantum * Math.ceil(root._wantedWidth / chromeStyle.widthQuantum),
                    chromeStyle.widthQuantum * Math.floor(root._room / chromeStyle.widthQuantum))

    // The sheet hangs below the window's band and banners: from where the window says its content starts
    // (Main.qml's `sheetTop`), in the parent's coordinates, never above the parent's own top -- a dialog
    // parented to a pane hangs from the pane. Every other row centres.
    readonly property bool _isSheet: chromeStyle.layout.dialog === chromeStyle.layout.sheet
    readonly property var _window: parent ? parent.Window.window : null
    readonly property real _sheetTop: root._window && root._window.sheetTop !== undefined
                                      ? Math.max(0, parent.mapFromItem(null, 0, root._window.sheetTop).y)
                                      : 0
    x: parent ? (parent.width - width) / 2 : 0
    y: !parent ? 0 : _isSheet ? root._sheetTop : (parent.height - height) / 2

    // The text colours are the palette surface's inks (chromeStyle.colors.paletteText), never the popup's
    // inherited palette: a binding to `root.palette.windowText` is taken before the popup reaches its window
    // and keeps the style's default (black) once the window's palette arrives.

    // The row's popover: the palette's surface, radius and elevation, so a dialog, the command palette and
    // the hover card are one family, drawn from the chrome's one palette (the scheme's bar on the Terminal
    // row) rather than the OS window colour.
    background: PopupSurface {
        color: chromeStyle.paletteRevision < 0 ? "transparent" : chromeStyle.colors.paletteSurface
        radius: chromeStyle.radii.popover
        border.color: chromeStyle.colors.paletteSeparator
        elevation: chromeStyle.elevation.e3
    }

    // A row's button: the kit's, whatever its prominence, named after its role.
    component KitDialogButton: KitButton {
        id: dialogButton
        /// One of the dialog's _buttonRows.
        required property var row
        objectName: dialogButton.row.name
        text: dialogButton.row.text
        visible: dialogButton.row.shown
        enabled: dialogButton.row.enabled
        font: chromeStyle.type.footnote
        surface: root.background ? root.background.color : chromeStyle.colors.paletteSurface
        prominence: root._prominenceOf(dialogButton.row)
        statusRole: root._statusRoleOf(dialogButton.row)
        // The default takes the initial focus, and Enter -- wherever the focus is (pressDefault below); Space
        // presses the focused one.
        focus: dialogButton.prominence === KitButton.Primary
        takesReturn: false
        onClicked: dialogButton.row.press()
    }

    // A Popup is not an Item and cannot carry the Accessible or Keys attached properties, so the content does.
    contentItem: ColumnLayout {
        spacing: chromeStyle.space.s4

        Accessible.role: Accessible.Dialog
        Accessible.name: root.heading
        Accessible.description: root.description

        // Enter takes the default button -- the press of a key that was struck, not the repeats of one still
        // held down since before the dialog appeared (the Return that chose a row of the switcher, which
        // opened this dialog a moment later, must not answer it).
        Keys.onReturnPressed: (event) => { if (!event.isAutoRepeat) root.pressDefault() }
        Keys.onEnterPressed: (event) => { if (!event.isAutoRepeat) root.pressDefault() }
        // Reached only where the popup keeps Escape for itself (no CloseOnEscape).
        Keys.onEscapePressed: root.escaped()

        RowLayout {
            Layout.fillWidth: true
            spacing: chromeStyle.space.s3

            Label {
                objectName: "kitDialogHeading"
                Layout.fillWidth: true
                text: root.heading
                font: chromeStyle.type.bodyStrong
                color: chromeStyle.colors.paletteText
                wrapMode: Text.Wrap
                // A heading can name what a program chose (a title, an extension's name): text, never markup.
                textFormat: Text.PlainText
            }

            // The close control a dialog that can be put away unanswered shows (closable): it does what
            // Escape does.
            ToolButton {
                objectName: "kitDialogClose"
                visible: root.closable
                Layout.alignment: Qt.AlignTop
                text: chromeStyle.closeGlyph
                palette.buttonText: chromeStyle.colors.paletteText
                onClicked: root.escaped()
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Close")
            }
        }

        // Taking no room without a message: the body then starts where the message would.
        Label {
            objectName: "kitDialogMessage"
            Layout.fillWidth: true
            visible: root.message.length > 0
            text: root.message
            font: chromeStyle.type.footnote
            color: chromeStyle.colors.paletteText
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }

        ColumnLayout {
            id: bodySlot
            objectName: "kitDialogBody"
            Layout.fillWidth: true
            spacing: chromeStyle.space.s3
            visible: children.length > 0
        }

        // The default button -- the one Enter takes and the focus starts on -- is the filled one, as a native
        // dialog draws it (macOS, GNOME); the other is the kit's secondary button, the same height and shape.
        // The buttons stand, and take Tab, in _orderedRows' order.
        RowLayout {
            id: buttonRow
            Layout.fillWidth: true
            Layout.topMargin: chromeStyle.space.s4
            spacing: chromeStyle.space.s4

            Item { Layout.fillWidth: true }

            // One button per row, in the rows' order, declared rather than repeated: what a Repeater makes is no
            // child of the dialog's object tree, and callers find a button by its name there.
            KitDialogButton { row: root._orderedRows[0] }
            KitDialogButton { row: root._orderedRows[1] }
        }
    }
}
