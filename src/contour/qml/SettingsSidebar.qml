// vim:syntax=qml
// The Settings sidebar: a search field, the sections with the profiles and the saved hosts beneath theirs, and
// "Edit contour.yml…", and the "+ − …" buttons that manage the profiles -- or the hosts, while the Hosts
// section or a host is shown.
//
// Typing into the search field replaces the rows with what `controller.searchSettings` finds; Return or a
// click on a result opens its page, Escape clears the search. The window opens with the focus in the search
// field. Up and Down move from the page shown to the next page's row and open it -- in the list, and from an
// empty search field, which keeps the focus; Home and End in the list go to the first and the last.
// "Edit contour.yml…" opens an editor, not a page, so the arrows pass it by; Return or a click opens it.
// "+ − …" show only on the profiles' and the hosts' pages.
//
// It decides nothing: every opening goes out through `openRequested`, `editConfigurationRequested`,
// `addProfileRequested`, `removeProfileRequested`, `profileActionRequested` and their host counterparts.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    objectName: "settingsSidebar"

    /// The SettingsController.
    property var controller: null
    /// The page shown: "section:<id>", "profile:<name>" or one of its sub-pages, or "host:<name>".
    property string currentPage: ""
    /// Whether the page header is one bar across the sidebar and the page, each owning a half of it: the
    /// search field then sits level with the title.
    property bool searchInHeader: false
    /// Whether the user can add and remove profiles.
    property bool editable: true
    /// The window controls a frameless window draws at the header row's leading end, before the search field
    /// (SettingsWindow.qml); null draws none.
    property Component leadingControls: null
    /// What a frameless window's title-bar gestures ask of it (SettingsPage.windowController); null where the
    /// window has a frame. The sidebar's half of a split header row then moves and maximises the window too.
    property var windowController: null

    /// A row was asked to open page @p page.
    signal openRequested(string page)
    /// A search result was asked to open.
    signal resultRequested(var result)
    /// "Edit contour.yml…" was activated.
    signal editConfigurationRequested()
    /// "+" was pressed.
    signal addProfileRequested()
    /// "−" was pressed.
    signal removeProfileRequested()
    /// An entry of the profile menu was chosen: "duplicate", "rename" or "default".
    signal profileActionRequested(string action)
    /// "+" was pressed while the hosts are shown.
    signal addHostRequested()
    /// "−" was pressed while a host is shown.
    signal removeHostRequested()
    /// An entry of the host menu was chosen: "rename", "duplicate" or "attach".
    signal hostActionRequested(string action)

    readonly property bool searching: searchField.text.trim().length > 0
    readonly property var results: root.searching && root.controller ? root.controller.searchSettings(searchField.text) : []
    // The row the keyboard stands on in the list: the page shown, while the list has the focus; -1 otherwise.
    property int _cursor: -1

    /// Gives the search field the focus.
    function focusSearch() {
        searchField.forceActiveFocus();
        searchField.selectAll();
    }

    /// @return Whether the row @p row is the page shown.
    function isSelected(row) {
        if (row.kind === "section")
            return root.currentPage === "section:" + row.id;
        if (row.kind === "profile")
            return root.currentPage === "profile:" + row.name || root.currentPage.indexOf("profile:" + row.name + ":") === 0;
        if (row.kind === "host")
            return root.currentPage === "host:" + row.name;
        return false;
    }

    /// Opens the row at @p index.
    function activate(index) {
        const row = root._rows[index];
        if (row.kind === "section")
            root.openRequested("section:" + row.id);
        else if (row.kind === "profile")
            root.openRequested("profile:" + row.name);
        else if (row.kind === "host")
            root.openRequested("host:" + row.name);
        else
            root.editConfigurationRequested();
    }

    /// @return The index of the row whose page is shown; -1 for none.
    function selectedIndex() {
        return root._rows.findIndex(row => root.isSelected(row));
    }

    /// Whether the arrows stop on row @p index: every page's row, not "Edit contour.yml…", which opens an
    /// editor rather than a page.
    function _isPageRow(index) {
        return index >= 0 && index < root._rows.length && root._rows[index].kind !== "edit";
    }

    /// Opens the page of the row nearest @p index, going in direction @p step (1 or -1) past rows that open
    /// none.
    function moveTo(index, step) {
        let next = index;
        while (next >= 0 && next < root._rows.length && !root._isPageRow(next))
            next += step;
        if (!root._isPageRow(next))
            return;
        root._cursor = next;
        root.activate(next);
    }

    /// Opens the page @p delta rows away from the one shown; with none shown, the first (or the last).
    function move(delta) {
        const from = root.selectedIndex();
        root.moveTo(from < 0 ? (delta > 0 ? 0 : root._rows.length - 1) : from + delta, delta);
    }

    // The sidebar's rows: the sections, each followed by what it lists, then "Edit contour.yml…".
    readonly property var _rows: root.controller ? root.controller.sidebar : []

    /// The profile row selected, or an empty string.
    readonly property string selectedProfile: {
        const found = root._rows.find(row => row.kind === "profile" && root.isSelected(row));
        return found ? found.name : "";
    }

    /// The host row selected, or an empty string.
    readonly property string selectedHost: {
        const found = root._rows.find(row => row.kind === "host" && root.isSelected(row));
        return found ? found.name : "";
    }

    /// Whether "+ − …" manage the hosts: while the Hosts section or a host is shown.
    readonly property bool hostsShown: root.currentPage === "section:hosts" || root.currentPage.indexOf("host:") === 0
    /// Whether "+ − …" manage the profiles: while the Profiles section or a profile, or one of its pages, is
    /// shown.
    readonly property bool profilesShown: root.currentPage === "section:profiles" || root.currentPage.indexOf("profile:") === 0
    /// Whether "+ − …" are shown: only where they act.
    readonly property bool footerShown: root.profilesShown || root.hostsShown
    // What "−" and "…" act on.
    readonly property string _selected: root.hostsShown ? root.selectedHost : root.selectedProfile

    color: chromeStyle.colors.settingsSidebarFill
    implicitWidth: chromeStyle.settings.sidebarWidth

    Shortcut {
        sequences: [StandardKey.Find]
        context: Qt.WindowShortcut
        onActivated: root.focusSearch()
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: chromeStyle.space.s4
        spacing: chromeStyle.space.s4

        // Level with the page's header where the header runs across the sidebar's half too.
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: root.searchInHeader ? chromeStyle.settings.headerBar
                                                        : chromeStyle.settings.searchField

            // The sidebar's half of a split header row is title bar too, out to the sidebar's own edges.
            TitleBarGestures {
                objectName: "settingsSidebarHeaderGestures"
                anchors.fill: parent
                anchors.leftMargin: -chromeStyle.space.s4
                anchors.rightMargin: -chromeStyle.space.s4
                anchors.topMargin: -chromeStyle.space.s4
                windowController: root.searchInHeader ? root.windowController : null
            }

            Loader {
                id: leadingControlsLoader
                objectName: "leadingWindowControls"
                anchors.verticalCenter: parent.verticalCenter
                active: root.leadingControls !== null
                sourceComponent: root.leadingControls
            }

            Rectangle {
                // Past the leading window controls, where there are any.
                readonly property real leadingInset: leadingControlsLoader.active
                                                     ? leadingControlsLoader.width + chromeStyle.space.s4 : 0
                anchors.verticalCenter: parent.verticalCenter
                x: leadingInset
                width: parent.width - leadingInset
                height: chromeStyle.settings.searchField
                radius: chromeStyle.radii.control
                color: chromeStyle.colors.controlFill

                TextField {
                    id: searchField
                    objectName: "settingsSearchField"
                    anchors.fill: parent
                    background: null
                    font: chromeStyle.type.body
                    color: chromeStyle.colors.controlText
                    selectByMouse: true
                    Accessible.name: qsTr("Search settings")

                    // The hint, drawn rather than the field's placeholder, which would put the caret on its
                    // first letter when the window opens with the focus here. The field's own ink: the style's
                    // default is the palette's text at half strength, which is unreadable on the Terminal row's
                    // pane-coloured field, and no softer tone reads on every scheme.
                    Label {
                        objectName: "settingsSearchHint"
                        x: searchField.leftPadding + searchField.cursorRectangle.width
                        anchors.verticalCenter: parent.verticalCenter
                        visible: searchField.text.length === 0 && searchField.preeditText.length === 0
                        text: qsTr("Search")
                        font: searchField.font
                        color: chromeStyle.colors.controlText
                        textFormat: Text.PlainText
                        Accessible.ignored: true
                    }

                    Keys.onEscapePressed: searchField.clear()
                    // Searching, the arrows walk the results; otherwise the sections, as in the list itself, the
                    // focus staying here so the next letter typed still searches.
                    Keys.onDownPressed: root.searching ? resultList.incrementCurrentIndex() : root.move(1)
                    Keys.onUpPressed: root.searching ? resultList.decrementCurrentIndex() : root.move(-1)
                    Keys.onReturnPressed: resultList.openCurrent()
                }
            }
        }

        // What the search found.
        ListView {
            id: resultList
            objectName: "settingsSearchResults"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.searching
            clip: true
            model: root.results
            currentIndex: 0
            boundsBehavior: Flickable.StopAtBounds

            function openCurrent() {
                if (currentIndex >= 0 && currentIndex < root.results.length)
                    root.resultRequested(root.results[currentIndex]);
            }

            Accessible.role: Accessible.List
            Accessible.name: qsTr("Search results")

            delegate: Rectangle {
                id: hit
                required property int index
                required property var modelData
                objectName: "searchResult"
                width: ListView.view.width
                height: chromeStyle.settings.sidebarRow
                radius: chromeStyle.radii.control
                color: ListView.isCurrentItem ? chromeStyle.colors.settingsSelectionFill : "transparent"

                Accessible.role: Accessible.ListItem
                Accessible.name: hit.modelData.label

                Label {
                    anchors.fill: parent
                    anchors.leftMargin: chromeStyle.space.s5
                    anchors.rightMargin: chromeStyle.space.s5
                    verticalAlignment: Text.AlignVCenter
                    text: hit.modelData.label
                    font: chromeStyle.type.body
                    color: hit.ListView.isCurrentItem ? chromeStyle.colors.settingsSelectionText
                                                      : chromeStyle.colors.settingsLabel
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    Accessible.ignored: true
                }

                TapHandler {
                    onTapped: {
                        resultList.currentIndex = hit.index;
                        resultList.openCurrent();
                    }
                }
            }
        }

        Label {
            objectName: "settingsNoResults"
            Layout.fillWidth: true
            visible: root.searching && root.results.length === 0
            text: qsTr("No setting matches “%1”.").arg(searchField.text.trim())
            font: chromeStyle.type.footnote
            color: chromeStyle.colors.settingsHelp
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }

        // The sections, the profiles and "Edit contour.yml…". A column of rows rather than a ListView: the
        // rows are few, and every one of them exists, shown or not, for the keyboard and for a screen reader.
        Flickable {
            id: sidebarList
            objectName: "settingsSidebarList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: !root.searching
            clip: true
            activeFocusOnTab: true
            contentWidth: width
            contentHeight: rowsColumn.implicitHeight
            boundsBehavior: Flickable.StopAtBounds

            Accessible.role: Accessible.List
            Accessible.name: qsTr("Settings sections")

            // The keyboard stands on the page shown when the list takes the focus.
            onActiveFocusChanged: root._cursor = activeFocus ? root.selectedIndex() : -1

            Keys.onDownPressed: root.move(1)
            Keys.onUpPressed: root.move(-1)
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Home) {
                    root.moveTo(0, 1);
                    event.accepted = true;
                } else if (event.key === Qt.Key_End) {
                    root.moveTo(root._rows.length - 1, -1);
                    event.accepted = true;
                }
            }
            Keys.onReturnPressed: if (root._cursor >= 0) root.activate(root._cursor)
            Keys.onSpacePressed: if (root._cursor >= 0) root.activate(root._cursor)

            Column {
                id: rowsColumn
                width: sidebarList.width

                Repeater {
                    model: root._rows

                    delegate: Rectangle {
                        id: row
                        required property int index
                        required property var modelData
                        readonly property bool isSelected: root.isSelected(row.modelData)
                        readonly property bool isEntity: row.modelData.kind === "profile" || row.modelData.kind === "host"
                        readonly property string title: row.isEntity ? row.modelData.name : row.modelData.title
                        objectName: row.modelData.kind === "section" ? "sidebarRow:" + row.modelData.id
                                    : row.modelData.kind === "profile" ? "profileRow:" + row.modelData.name
                                    : row.modelData.kind === "host" ? "hostRow:" + row.modelData.name
                                    : "editConfigRow"
                        width: rowsColumn.width
                        height: chromeStyle.settings.sidebarRow
                        radius: chromeStyle.radii.control
                        color: row.isSelected ? chromeStyle.colors.settingsSelectionFill : "transparent"

                        Accessible.role: Accessible.ListItem
                        Accessible.name: row.title
                        Accessible.selectable: true
                        Accessible.selected: row.isSelected
                        Accessible.onPressAction: root.activate(row.index)

                        // A profile or a host stands beneath its section: its text level with the section's
                        // title, past the icon column.
                        readonly property int depth: row.modelData.depth !== undefined ? row.modelData.depth : 0
                        readonly property bool hasIcon: row.modelData.icon !== undefined

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: chromeStyle.space.s4 + row.depth * (root._iconSlot + chromeStyle.space.s4)
                            anchors.rightMargin: chromeStyle.space.s4
                            spacing: chromeStyle.space.s4

                            // The icon: the row's face for it (chromeStyle.layout.settingsIcon) -- SF Symbols'
                            // and Fluent's shapes, the theme's on the Linux header bar, a glyph in a cell on the
                            // Terminal row -- on a tile where the style draws one.
                            Rectangle {
                                id: iconTile
                                objectName: "sidebarIconTile"
                                readonly property var face: row.hasIcon ? chromeStyle.layout.settingsIcon(row.modelData.icon)
                                                                        : ({ name: "", source: "", glyph: "" })
                                readonly property color ink: row.isSelected ? chromeStyle.colors.settingsSelectionText
                                                                            : chromeStyle.colors.settingsIconGlyph
                                visible: row.hasIcon
                                Layout.preferredWidth: root._iconSlot
                                Layout.preferredHeight: Layout.preferredWidth
                                radius: chromeStyle.radii.control
                                color: chromeStyle.settings.iconTile > 0 ? chromeStyle.colors.settingsIconTile : "transparent"

                                SymbolicIcon {
                                    objectName: "sidebarIcon"
                                    visible: iconTile.face.source !== ""
                                    anchors.centerIn: parent
                                    icon: ({ name: iconTile.face.name, source: iconTile.face.source,
                                             color: iconTile.ink, width: chromeStyle.settings.iconGlyph,
                                             height: chromeStyle.settings.iconGlyph })
                                    Accessible.ignored: true
                                }

                                Label {
                                    objectName: "sidebarIconGlyph"
                                    visible: iconTile.face.source === ""
                                    anchors.centerIn: parent
                                    text: iconTile.face.glyph
                                    font: chromeStyle.type.body
                                    color: iconTile.ink
                                    Accessible.ignored: true
                                }
                            }

                            // A profile's tab colour, where it has one.
                            Rectangle {
                                objectName: "profileTabColor"
                                visible: row.modelData.kind === "profile" && row.modelData.tabColor.length > 0
                                Layout.preferredWidth: chromeStyle.space.s5
                                Layout.preferredHeight: Layout.preferredWidth
                                radius: width * root._pill
                                color: visible ? row.modelData.tabColor : "transparent"
                            }

                            Label {
                                Layout.fillWidth: true
                                text: row.title
                                font: chromeStyle.type.body
                                color: row.isSelected ? chromeStyle.colors.settingsSelectionText
                                                      : chromeStyle.colors.settingsLabel
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                Accessible.ignored: true
                            }

                            // A host's transport, a small tag.
                            Label {
                                objectName: "hostTransportTag"
                                visible: row.modelData.kind === "host" && row.modelData.transport.length > 0
                                text: row.modelData.kind === "host" ? row.modelData.transport : ""
                                font: chromeStyle.type.footnote
                                color: row.isSelected ? chromeStyle.colors.settingsSelectionText
                                                      : chromeStyle.colors.settingsHelp
                                leftPadding: chromeStyle.space.s3
                                rightPadding: chromeStyle.space.s3
                                textFormat: Text.PlainText
                                Accessible.ignored: true
                                background: Rectangle {
                                    radius: chromeStyle.radii.control
                                    color: "transparent"
                                    border.width: chromeStyle.borderWidth
                                    border.color: row.isSelected ? chromeStyle.colors.settingsSelectionText
                                                                 : chromeStyle.colors.settingsHelp
                                }
                            }

                            Label {
                                visible: row.modelData.kind === "profile" && row.modelData.isDefault === true
                                text: qsTr("default")
                                font: chromeStyle.type.footnote
                                color: row.isSelected ? chromeStyle.colors.settingsSelectionText
                                                      : chromeStyle.colors.settingsHelp
                                Accessible.ignored: true
                            }
                        }

                        // The keyboard's place.
                        Rectangle {
                            objectName: "sidebarCursor"
                            anchors.fill: parent
                            radius: parent.radius
                            color: "transparent"
                            border.width: chromeStyle.borderWidth
                            border.color: chromeStyle.colors.settingsLabel
                            visible: sidebarList.activeFocus && root._cursor === row.index
                        }

                        TapHandler {
                            onTapped: {
                                root._cursor = row.index;
                                root.activate(row.index);
                            }
                        }
                    }
                }
            }
        }

        // "+ − …": add a profile, remove the selected one, and the rest of what a profile offers -- or the same for
        // a host while the hosts are shown. A list's footer, as macOS draws one under a source list: small
        // borderless buttons, "+" and "−" side by side, the ellipsis apart; their faces are the row's icons.
        // Shown only where they act -- the profiles' and the hosts' pages -- and "−" and "…" only enabled
        // while one of them is selected.
        RowLayout {
            objectName: "settingsSidebarFooter"
            Layout.fillWidth: true
            visible: root.footerShown
            spacing: 0

            SettingsFooterButton {
                objectName: "addProfileButton"
                face: chromeStyle.layout.settingsAddIcon
                enabled: root.editable
                accessibleName: root.hostsShown ? qsTr("Add a host") : qsTr("Add a profile")
                onClicked: root.hostsShown ? root.addHostRequested() : root.addProfileRequested()
            }
            // The hairline between "+" and "−", as a segmented pair has.
            Rectangle {
                Layout.preferredWidth: chromeStyle.borderWidth
                Layout.preferredHeight: chromeStyle.settings.iconGlyph
                color: chromeStyle.colors.settingsSeparator
                visible: chromeStyle.settings.iconGlyph > chromeStyle.borderWidth
            }
            SettingsFooterButton {
                objectName: "removeProfileButton"
                face: chromeStyle.layout.settingsRemoveIcon
                enabled: root.editable && root._selected.length > 0
                accessibleName: root.hostsShown ? qsTr("Remove the selected host") : qsTr("Remove the selected profile")
                onClicked: root.hostsShown ? root.removeHostRequested() : root.removeProfileRequested()
            }
            Item {
                Layout.preferredWidth: chromeStyle.space.s4
            }
            SettingsFooterButton {
                id: moreButton
                objectName: "profileMenuButton"
                face: chromeStyle.layout.settingsMoreIcon
                enabled: root.editable && root._selected.length > 0
                accessibleName: root.hostsShown ? qsTr("More about the selected host") : qsTr("More about the selected profile")
                onClicked: (root.hostsShown ? hostMenu : profileMenu).popup(moreButton, 0, moreButton.height)
            }
            Item {
                Layout.fillWidth: true
            }
        }
    }

    // A footer button: the kit's borderless toolbar button, drawn with the row's face for its icon, and dimmed
    // while it cannot act.
    component SettingsFooterButton: ToolbarButton {
        /// The row's face for the button's icon: { name, source, glyph } (chromeStyle.layout.settingsIcon).
        required property var face
        iconName: face.name
        iconSource: face.source
        glyph: face.glyph
        glyphFont: chromeStyle.type.body
        glyphColor: chromeStyle.colors.settingsLabel
        iconSize: chromeStyle.settings.iconGlyph
        opacity: enabled ? 1 : chromeStyle.settings.disabledOpacity
        activeFocusOnTab: enabled
        focusRingShown: activeFocus
    }

    ContourMenu {
        id: profileMenu
        objectName: "profileMenu"
        MenuItem {
            objectName: "profileMenuDuplicate"
            text: qsTr("Duplicate")
            onTriggered: root.profileActionRequested("duplicate")
        }
        MenuItem {
            objectName: "profileMenuRename"
            text: qsTr("Rename…")
            onTriggered: root.profileActionRequested("rename")
        }
        MenuItem {
            objectName: "profileMenuDefault"
            text: qsTr("Set as Default")
            onTriggered: root.profileActionRequested("default")
        }
    }

    ContourMenu {
        id: hostMenu
        objectName: "hostMenu"
        MenuItem {
            objectName: "hostMenuRename"
            text: qsTr("Rename…")
            onTriggered: root.hostActionRequested("rename")
        }
        MenuItem {
            objectName: "hostMenuDuplicate"
            text: qsTr("Duplicate")
            onTriggered: root.hostActionRequested("duplicate")
        }
        MenuItem {
            objectName: "hostMenuAttach"
            text: qsTr("Attach")
            onTriggered: root.hostActionRequested("attach")
        }
    }

    // The icon column's width: the tile where the style draws one, else the icon.
    readonly property real _iconSlot: Math.max(chromeStyle.settings.iconTile, chromeStyle.settings.iconGlyph)

    // A tab colour's dot is a circle: its radius is this share of its width.
    readonly property real _pill: 0.5
}
