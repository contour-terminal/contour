// vim:syntax=qml
// A full-width band that says one thing and offers up to two ways to answer it: a glyph, a word-wrapped
// message, up to two optional action buttons and a dismiss button.
//
// Placed by its user; it only fills the width it is given. It takes its fill, text and glyph colours
// (the buttons' labels included), its insets and its font from the `chromeStyle` tokens, so under the
// Terminal row the band is the content's height (the vertical inset is zero there) in the scheme's own
// palette[0].
//
// It reports intent through signals and neither performs the action nor remembers the dismissal.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Control {
    id: root
    objectName: "banner"

    /// The message. An empty text hides the banner and collapses its height to zero.
    property string text
    /// The leading glyph, drawn where no icon is given.
    property string glyph: "!"
    /// The leading icon, `{ name, source, glyph }` as chromeStyle.layout publishes one: its icon where the row
    /// draws icons, else its own glyph, else @ref glyph.
    property var icon: ({ name: "", source: "", glyph: "" })
    /// The action button's label. Empty: no action button.
    property string actionText
    /// The dismiss button's label.
    property string dismissText: qsTr("Dismiss")
    /// Whether the banner offers a dismiss button; a state of the page rather than an event has none.
    property bool dismissible: true
    /// The action button's objectName, for a host whose action has a name of its own.
    property string actionName: "bannerAction"

    /// A second action button's label, and its objectName. Empty: no such button.
    property string secondActionText
    property string secondActionName: "bannerSecondAction"

    signal actionTriggered()
    signal secondActionTriggered()
    signal dismissed()
    /// Either button was pressed. A click gives the button the keyboard, and the banner then usually hides
    /// with it, so a host that owns the keyboard's home (the terminal) takes it back here.
    signal answered()

    visible: text.length > 0

    topPadding: chromeStyle.space.s3
    bottomPadding: chromeStyle.space.s3
    leftPadding: chromeStyle.space.s6
    rightPadding: chromeStyle.space.s6

    // Bound explicitly: the active style's Control may supply no implicit sizes (ContourTui has none).
    implicitWidth: implicitContentWidth + leftPadding + rightPadding
    implicitHeight: implicitContentHeight + topPadding + bottomPadding
    height: visible ? implicitHeight : 0

    Accessible.role: Accessible.AlertMessage
    Accessible.name: root.text

    background: Rectangle {
        color: chromeStyle.colors.bannerFill

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: chromeStyle.borderWidth
            color: Qt.alpha(chromeStyle.colors.bannerText, chromeStyle.contrast.separatorAlpha)
        }
    }

    contentItem: RowLayout {
        spacing: chromeStyle.space.s5

        FontMetrics {
            id: footnoteMetrics
            font: chromeStyle.type.footnote
        }

        IconOrGlyph {
            iconObjectName: "bannerIcon"
            glyphObjectName: "bannerGlyph"
            iconName: root.icon.name
            iconSource: root.icon.source
            // As tall as the message's capitals, so the icon sits in its line as the glyph would.
            iconSize: Math.round(footnoteMetrics.ascent)
            glyph: root.icon.glyph ? root.icon.glyph : root.glyph
            font: chromeStyle.type.footnote
            color: chromeStyle.colors.bannerGlyph
        }

        Label {
            objectName: "bannerText"
            Layout.fillWidth: true
            text: root.text
            // A banner can quote a configuration error, which quotes the file: text, never markup.
            textFormat: Text.PlainText
            font: chromeStyle.type.footnote
            color: chromeStyle.colors.bannerText
            wrapMode: Text.Wrap
        }

        // The kit's buttons, as every dialog's: the same height and shape, on the banner's fill.
        KitButton {
            objectName: root.actionName
            visible: root.actionText.length > 0
            text: root.actionText
            font: chromeStyle.type.footnote
            surface: chromeStyle.colors.bannerFill
            onClicked: {
                root.actionTriggered();
                root.answered();
            }
        }

        KitButton {
            objectName: root.secondActionName
            visible: root.secondActionText.length > 0
            text: root.secondActionText
            font: chromeStyle.type.footnote
            surface: chromeStyle.colors.bannerFill
            onClicked: {
                root.secondActionTriggered();
                root.answered();
            }
        }

        KitButton {
            objectName: "bannerDismiss"
            visible: root.dismissible
            text: root.dismissText
            font: chromeStyle.type.footnote
            surface: chromeStyle.colors.bannerFill
            onClicked: {
                root.dismissed();
                root.answered();
            }
        }
    }
}
