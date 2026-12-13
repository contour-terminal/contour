// vim:syntax=qml
// The kit's push button: its label on a control-rounded fill of the row's control colour, as the Settings
// window's text fields and steppers are drawn -- bracketed by the chip glyphs in cells on the Terminal row,
// which has no fill of its own. Hovered or pressed, it lays the wash away from its label over the fill, the
// way the shell-integration card's buttons do; focused, it wears the row's focus ring.
//
// Disabled, it is dimmed to the row's disabled opacity and takes no pointer or keyboard: it looks disabled
// and is announced so (an AbstractButton's enabled state is its accessible one).
import QtQuick
import QtQuick.Controls

AbstractButton {
    id: root

    /// Whether the label is a run of bracketed cells (the Terminal row) rather than on a rounded shape.
    readonly property bool bracketed: chromeStyle.chipOpenGlyph !== ""
    /// What the button lays over its fill while hovered or pressed: the wash away from its label.
    readonly property color hoverWash: chromeStyle.paletteRevision < 0 ? "transparent"
                                                                      : chromeStyle.contrastWash(chromeStyle.colors.controlText)

    font: chromeStyle.type.body
    focusPolicy: Qt.StrongFocus
    hoverEnabled: true
    leftPadding: root.bracketed ? 0 : chromeStyle.space.s5
    rightPadding: root.bracketed ? 0 : chromeStyle.space.s5
    implicitWidth: implicitContentWidth + leftPadding + rightPadding
    implicitHeight: Math.max(chromeStyle.settings.control, implicitContentHeight)
    opacity: root.enabled ? 1 : chromeStyle.settings.disabledOpacity

    Accessible.role: Accessible.Button
    Accessible.name: root.text
    Accessible.onPressAction: root.clicked()

    Keys.onReturnPressed: root.clicked()
    Keys.onEnterPressed: root.clicked()

    background: Rectangle {
        objectName: "kitButtonBackground"
        radius: chromeStyle.radii.control
        color: root.bracketed ? "transparent" : chromeStyle.colors.controlFill

        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            color: (root.hovered || root.down) && !root.bracketed ? root.hoverWash : "transparent"
        }

        FocusRing {
            shown: root.visualFocus
            reach: 0
            hostRadius: parent.radius
            ground: parent.color
        }
    }

    contentItem: Text {
        objectName: "kitButtonLabel"
        text: root.bracketed ? chromeStyle.chipOpenGlyph + root.text + chromeStyle.chipCloseGlyph : root.text
        font: root.font
        color: chromeStyle.colors.controlText
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
        Accessible.ignored: true
    }
}
