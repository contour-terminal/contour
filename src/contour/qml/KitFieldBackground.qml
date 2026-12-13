// vim:syntax=qml
// The kit's text-field background: the row's control radius and fill, not the Qt style's square, hard-edged
// box. Focused, the row's ring inside the field's edge; in error, an edge in the error tint instead of the ring.
import QtQuick

Rectangle {
    id: root

    /// Whether the field has the keyboard, which rings it.
    property bool focused: false
    /// Whether what the field holds is refused or finds nothing: an edge in errorColor replaces the ring.
    property bool error: false
    /// The error edge's colour.
    property color errorColor: chromeStyle.errorColor

    radius: chromeStyle.radii.control
    color: chromeStyle.colors.controlFill
    border.width: root.error ? chromeStyle.borderWidth : 0
    border.color: root.errorColor

    // Inside the field's edge: outside it, the ring would crowd what stands beside the field.
    FocusRing {
        shown: root.focused && !root.error
        reach: 0
        hostRadius: root.radius
        ground: root.color
    }
}
