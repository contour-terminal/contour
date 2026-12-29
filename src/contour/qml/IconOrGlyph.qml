// vim:syntax=qml
// A small control's face: its icon where the row names one, else its glyph as text (the Terminal row's
// cells). Which of the two a row draws is decided in C++ (config::iconUnderFace, settingsIconDrawn): an icon
// is named exactly where the row draws icons. One switch for every button and tile that shows either.
import QtQuick

Item {
    id: root

    /// The freedesktop icon, resolved through the theme; empty for none.
    property string iconName
    /// The bundled icon, drawn where the theme lacks `iconName`; empty draws the glyph instead.
    property string iconSource
    /// The icon's edge.
    property real iconSize
    /// The glyph drawn where no icon is named.
    property string glyph
    /// The glyph's font.
    property font font
    /// The ink of the icon and the glyph alike.
    property color color
    /// The icon's objectName, the GUI tests' handle for it.
    property string iconObjectName
    /// The glyph's objectName, as iconObjectName.
    property string glyphObjectName

    readonly property bool _symbolic: root.iconSource !== ""

    implicitWidth: root._symbolic ? root.iconSize : glyphText.implicitWidth
    implicitHeight: root._symbolic ? root.iconSize : glyphText.implicitHeight

    SymbolicIcon {
        objectName: root.iconObjectName
        visible: root._symbolic
        anchors.centerIn: parent
        icon: ({ name: root.iconName, source: root.iconSource, color: root.color,
                 width: root.iconSize, height: root.iconSize })
        Accessible.ignored: true
    }

    Text {
        id: glyphText
        objectName: root.glyphObjectName
        visible: !root._symbolic
        anchors.centerIn: parent
        text: root.glyph
        font: root.font
        color: root.color
        Accessible.ignored: true
    }
}
