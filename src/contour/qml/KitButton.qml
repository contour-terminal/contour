// vim:syntax=qml
// The kit's push button, the one button family every dialog, banner, card and the Settings window draws.
//
// Secondary (the default): its label on a control-rounded fill of the row's control colour, as the Settings
// window's text fields and steppers are drawn -- bracketed by the chip glyphs in cells on the Terminal row,
// which has no fill of its own. Primary: the same shape filled in its status role (the accent, or the danger
// of a destructive default) under the one on-accent ink (chromeStyle.statusFill / onStatusColor, after
// config::onAccentPairOf) -- white, as macOS, Windows and GNOME label their accent. A secondary button of a
// status role of its own (a destructive Close that is not the default) writes its label in that role's hue,
// shaded to read on what it is drawn on, as macOS writes a destructive button it does not make the default.
//
// Hovered or pressed, it lays the wash away from its label over the fill, the way the shell-integration
// card's buttons do; focused, it wears the row's focus ring. Disabled, it is dimmed to the row's disabled
// opacity and takes no pointer or keyboard: it looks disabled and is announced so (an AbstractButton's
// enabled state is its accessible one).
import QtQuick
import QtQuick.Controls

AbstractButton {
    id: root

    /// How much the button stands out.
    enum Prominence {
        Secondary, ///< The control fill, the control ink.
        Primary    ///< Filled in its status role: the default button.
    }
    /// A KitButton.Prominence.
    property int prominence: KitButton.Secondary
    /// The StatusColorRole a primary button is filled with, and a secondary one writes its label in where it
    /// is not the ordinary (running) role.
    property int statusRole: chromeStyle.statusRunning
    /// The opaque colour the button is drawn on, which a secondary label of a status role reads against.
    property color surface: chromeStyle.colors.paletteSurface

    /// Whether the label is a run of bracketed cells (the Terminal row) rather than on a rounded shape.
    readonly property bool bracketed: chromeStyle.chipOpenGlyph !== ""
    readonly property bool primary: root.prominence === KitButton.Primary
    /// What the button is filled with. Reads paletteRevision so it re-evaluates on a light/dark flip.
    readonly property color fill: chromeStyle.paletteRevision < 0 ? "transparent"
                                  : root.primary ? chromeStyle.statusFill(root.statusRole)
                                  : root.bracketed ? "transparent"
                                  : chromeStyle.colors.controlFill
    /// What the label is drawn on: the fill, over the surface.
    readonly property color ground: Qt.tint(root.surface, root.fill)
    /// The label's colour: the on-accent ink on a primary fill; a status role's hue on a secondary one; the
    /// control ink, or on the Terminal row (no fill of its own) the ink of the surface it stands on.
    readonly property color ink: chromeStyle.paletteRevision < 0 ? "transparent"
                                 : root.primary ? chromeStyle.onStatusColor(root.statusRole)
                                 : root.statusRole !== chromeStyle.statusRunning
                                   ? chromeStyle.statusTextOn(root.statusRole, root.ground)
                                 : root.bracketed ? chromeStyle.colors.paletteText
                                 : chromeStyle.colors.controlText
    /// What the button lays over its fill while hovered or pressed: the wash away from its label.
    readonly property color hoverWash: chromeStyle.paletteRevision < 0 ? "transparent"
                                                                      : chromeStyle.contrastWash(root.ink)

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

    Keys.onReturnPressed: (event) => root._pressByKey(event)
    Keys.onEnterPressed: (event) => root._pressByKey(event)

    /// Whether Return presses the button. A dialog's buttons pass it on, so Return takes the dialog's default
    /// whichever button has the focus, as a native dialog does (a QML-facing bool, the documented carve-out).
    property bool takesReturn: true

    function _pressByKey(event) {
        if (!root.takesReturn) {
            event.accepted = false;
            return;
        }
        root.clicked();
    }

    background: Rectangle {
        objectName: "kitButtonBackground"
        radius: chromeStyle.radii.control
        color: root.fill

        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            color: (root.hovered || root.down) && (!root.bracketed || root.primary) ? root.hoverWash
                                                                                   : "transparent"
        }

        FocusRing {
            shown: root.visualFocus
            reach: 0
            hostRadius: parent.radius
            ground: root.ground
        }
    }

    contentItem: Text {
        objectName: "kitButtonLabel"
        text: root.bracketed ? chromeStyle.chipOpenGlyph + root.text + chromeStyle.chipCloseGlyph : root.text
        font: root.font
        color: root.ink
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
        Accessible.ignored: true
    }
}
