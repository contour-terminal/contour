// vim:syntax=qml
// One setting in a Settings group: its label, its help line and what is wrong with its value on the left, the
// kit control that edits it on the right, and "Modified · Reset" beside it where settings.yml overrides the
// value.
//
// The row is data-driven: `field` is a row of the controller's lists (SettingsController::globalFields,
// profileFields and hostFields), and its `controlName` picks the control, so a new kind of setting is a new case in the
// table below and no change to a page. The control is named "settingsControl:<key>"; the row is
// "settingsRow:<key>".
//
// It sends a value only when it differs from the field's: choosing the entry already chosen, or leaving a
// field after Return, is no change. The row never holds a value of its own, so a change the page cannot save
// (the controller refuses it, or the write fails) shows the stored value again at once.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root

    /// The field this row edits: one row of the controller's lists.
    property var field: ({})
    /// Whether the user can change it.
    property bool editable: true
    /// The families the font picker lists.
    property var fontFamilies: []
    /// Whether a separator is drawn under the row, where the group is one card.
    property bool showSeparator: false

    /// The user asked for @p value.
    signal committed(string key, var value)
    /// The user asked for the override of @p key to be dropped.
    signal resetRequested(string key)
    /// The user asked to choose the file of path field @p key ("Choose…").
    signal chooseRequested(string key)

    // What the field names, over what a row of the controller's lists always carries: a test or a page built
    // by hand may name less.
    readonly property var _defaults: ({ key: "", label: "", help: "", problem: "", value: "", overridden: false,
                                        placeholder: "", canChoose: false,
                                        options: [], optionLabels: [], min: -Infinity, max: Infinity,
                                        step: 1, decimals: 0, unitText: "", displayFactor: 1,
                                        readout: "" })
    readonly property var _data: Object.assign({}, root._defaults, root.field)
    // The 32-bit range an integer field without bounds of its own holds, as the loader reads one.
    readonly property real _intLimit: 2147483647
    // The row keeps a gap above and below its text, and a padding at each side.
    readonly property real _textInset: 2 * chromeStyle.space.s3
    readonly property real _sidePadding: 2 * chromeStyle.settings.rowPadding
    // A text field is as wide as this many number fields, and grows to fit its text up to the second count.
    readonly property int _textFieldWidths: 2
    readonly property int _textFieldMaxWidths: 3
    readonly property bool _hasHelp: root._data.help !== undefined && root._data.help.length > 0
    readonly property bool _separateCards: chromeStyle.settingsTraits.rows === chromeStyle.settingsTraits.separateCards
    readonly property string _controlName: root._data.controlName !== undefined ? root._data.controlName : "textField"
    readonly property bool _stacked: root._controlName === "environment"

    /// @return @p base at @p pixels, or as it is where @p pixels is 0 (the chrome font's own size).
    function typed(base, pixels) {
        return pixels > 0 ? Qt.font({ family: base.family, weight: base.weight, pixelSize: pixels }) : base;
    }

    /// Sends @p value unless it is the field's.
    function commit(value) {
        if (value !== root._data.value)
            root.committed(root._data.key, value);
    }

    /// @return The number @p limit where it is a bound, else @p fallback.
    function bound(limit, fallback) {
        return Number.isFinite(limit) ? limit : fallback;
    }

    objectName: "settingsRow:" + root._data.key
    // A control taller than the row (a colour well with its readout beneath) makes the row taller, so it
    // never spills into the next one.
    implicitHeight: root._stacked
                    ? texts.implicitHeight + control.implicitHeight + chromeStyle.space.s4 + root._textInset
                    : Math.max(root._hasHelp ? chromeStyle.settings.rowWithHelp : chromeStyle.settings.row,
                               texts.implicitHeight + root._textInset, control.implicitHeight + root._textInset)
    implicitWidth: texts.implicitWidth + root._sidePadding

    // The card of a row, where each row is its own; a grouped list draws one behind all its rows.
    Rectangle {
        anchors.fill: parent
        visible: root._separateCards
        radius: chromeStyle.settings.groupRadius
        color: chromeStyle.colors.settingsGroupFill
    }

    Rectangle {
        objectName: "settingsRowSeparator"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: chromeStyle.settings.rowPadding
        height: chromeStyle.borderWidth
        visible: root.showSeparator && !root._separateCards
        color: chromeStyle.colors.settingsSeparator
    }

    GridLayout {
        anchors.fill: parent
        anchors.leftMargin: chromeStyle.settings.rowPadding
        anchors.rightMargin: chromeStyle.settings.rowPadding
        anchors.topMargin: root._stacked ? chromeStyle.space.s3 : 0
        anchors.bottomMargin: root._stacked ? chromeStyle.space.s3 : 0
        columns: root._stacked ? 1 : 3
        columnSpacing: chromeStyle.space.s6
        rowSpacing: chromeStyle.space.s4

        ColumnLayout {
            id: texts
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: chromeStyle.space.s1

            Label {
                objectName: "settingsRowLabel"
                Layout.fillWidth: true
                text: root._data.label !== undefined ? root._data.label : ""
                font: root.typed(chromeStyle.type.body, chromeStyle.settings.labelType)
                color: chromeStyle.colors.settingsLabel
                opacity: root.editable ? 1 : chromeStyle.settings.disabledOpacity
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                Accessible.ignored: true
            }

            Label {
                objectName: "settingsRowHelp"
                Layout.fillWidth: true
                visible: root._hasHelp
                text: root._hasHelp ? root._data.help : ""
                font: root.typed(chromeStyle.type.footnote, chromeStyle.settings.helpType)
                color: chromeStyle.colors.settingsHelp
                opacity: root.editable ? 1 : chromeStyle.settings.disabledOpacity
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                Accessible.ignored: true
            }

            // What is wrong with the value, under the help: a setting the reader would refuse.
            Label {
                objectName: "settingsRowProblem"
                Layout.fillWidth: true
                visible: text.length > 0
                text: root._data.problem !== undefined ? root._data.problem : ""
                font: root.typed(chromeStyle.type.footnote, chromeStyle.settings.helpType)
                // The danger ink: the status hue on the native rows, and on the Terminal row the scheme's where
                // it reads on the bar.
                color: chromeStyle.statusInk(chromeStyle.statusDanger)
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
        }

        Button {
            objectName: "modifiedResetButton:" + root._data.key
            Layout.alignment: Qt.AlignVCenter
            visible: root._data.overridden === true
            enabled: root.editable
            flat: true
            text: qsTr("Modified · Reset")
            font: chromeStyle.type.footnote
            palette.buttonText: chromeStyle.colors.settingsModified
            Accessible.name: qsTr("Reset %1").arg(root._data.label)
            onClicked: root.resetRequested(root._data.key)
        }

        Loader {
            id: control
            Layout.alignment: Qt.AlignVCenter | Qt.AlignRight
            Layout.fillWidth: root._stacked
            // The label column gives way before the control does: a control squeezed below its own width
            // cuts its text off.
            Layout.minimumWidth: root._stacked ? 0 : control.implicitWidth
            sourceComponent: {
                switch (root._controlName) {
                case "switch": return switchControl;
                case "segmented": return segmentedControl;
                case "popUp": return popUpControl;
                case "stepper": return stepperControl;
                case "slider": return sliderControl;
                case "fontPicker": return fontPickerControl;
                case "colorWell": return colorWellControl;
                case "shortcut": return shortcutControl;
                case "readout": return readoutControl;
                case "pathField": return pathFieldControl;
                case "environment": return environmentControl;
                default: return textControl;
                }
            }
            // A field may name its control (a page's tests and a screen reader's rotor look it up by name).
            onLoaded: item.objectName = root._data.controlObjectName !== undefined
                                        ? root._data.controlObjectName : "settingsControl:" + root._data.key
        }
    }

    Component {
        id: switchControl
        KitSwitch {
            checked: root._data.value === true
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onToggled: checked => root.commit(checked)
        }
    }

    Component {
        id: segmentedControl
        KitSegmented {
            options: root._data.options
            labels: root._data.optionLabels
            value: String(root._data.value)
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onPicked: value => root.commit(value)
        }
    }

    Component {
        id: popUpControl
        KitPopUp {
            options: root._data.options
            labels: root._data.optionLabels
            value: String(root._data.value)
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onPicked: value => root.commit(value)
        }
    }

    Component {
        id: stepperControl
        KitStepper {
            value: Number(root._data.value)
            from: root.bound(root._data.min, -root._intLimit)
            to: root.bound(root._data.max, root._intLimit)
            stepSize: root._data.step
            decimals: root._data.decimals
            unitText: root._data.unitText
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onCommitted: value => root.commit(value)
        }
    }

    Component {
        id: sliderControl
        KitSlider {
            value: Number(root._data.value)
            from: root._data.min
            to: root._data.max
            stepSize: root._data.step
            decimals: root._data.decimals
            displayFactor: root._data.displayFactor
            unitText: root._data.unitText
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onCommitted: value => root.commit(value)
        }
    }

    Component {
        id: fontPickerControl
        KitFontPicker {
            family: String(root._data.value)
            families: root.fontFamilies
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onPicked: family => root.commit(family)
        }
    }

    Component {
        id: colorWellControl
        KitColorWell {
            hex: String(root._data.value)
            readout: root._data.readout
            readoutFails: root._data.readoutFails === true
            commitsUnchanged: root._data.commitsUnchanged === true
            name: root._data.label
            description: root._data.help
            editable: root.editable
            // A colour the caller derives is pinned by committing the one it shows, which is no change of value.
            onCommitted: hex => root._data.commitsUnchanged === true ? root.committed(root._data.key, hex)
                                                                     : root.commit(hex)
        }
    }

    // The chord recorder. What it records is Qt's key code and modifier mask, which the controller turns into a
    // chord (and refuses, under the row, when it cannot be the hotkey); Delete asks for the override to go.
    Component {
        id: shortcutControl
        KitShortcutField {
            chord: root._data.value === undefined || root._data.value === null ? "" : String(root._data.value)
            name: root._data.label
            description: root._data.help
            editable: root.editable
            onRecorded: (key, modifiers) => root.committed(root._data.key, ({ key: key, modifiers: modifiers }))
            onCleared: root.resetRequested(root._data.key)
        }
    }

    // A free text field: Return or leaving it commits, Escape puts the stored text back.
    Component {
        id: textControl
        Rectangle {
            id: box
            implicitWidth: Math.min(Math.max(chromeStyle.settings.stepperField * root._textFieldWidths,
                                             entry.contentWidth + entry.leftPadding + entry.rightPadding),
                                    chromeStyle.settings.stepperField * root._textFieldMaxWidths)
            implicitHeight: chromeStyle.settings.control
            radius: chromeStyle.radii.control
            color: chromeStyle.colors.controlFill
            opacity: root.editable ? 1 : chromeStyle.settings.disabledOpacity
            enabled: root.editable

            Accessible.role: Accessible.EditableText
            Accessible.name: root._data.label
            Accessible.description: root._data.help

            TextField {
                id: entry
                anchors.fill: parent
                background: null
                font: chromeStyle.type.body
                color: chromeStyle.colors.controlText
                // What an empty value means, where the field says (the command run when none is given).
                placeholderText: root._data.placeholder
                placeholderTextColor: chromeStyle.colors.settingsHelp
                selectByMouse: true
                text: root._data.value === undefined || root._data.value === null ? "" : String(root._data.value)
                Accessible.ignored: true
                // At rest the field shows its text from the start, not scrolled to the end where setting the
                // text leaves the caret: a long value (the word delimiters) reads from its first character.
                Component.onCompleted: entry.cursorPosition = 0
                onTextChanged: if (!entry.activeFocus) entry.cursorPosition = 0
                onActiveFocusChanged: if (!entry.activeFocus) entry.cursorPosition = 0
                Keys.onEscapePressed: {
                    entry.text = Qt.binding(() => root._data.value === undefined ? "" : String(root._data.value));
                    entry.focus = false;
                }
                onEditingFinished: {
                    // Shown again before the text is sent: the page may rebuild this row in answer.
                    const typed = entry.text;
                    entry.text = Qt.binding(() => root._data.value === undefined ? "" : String(root._data.value));
                    root.commit(typed);
                }
            }
        }
    }

    Component {
        id: environmentControl
        ColumnLayout {
            id: editor
            enabled: root.editable
            spacing: chromeStyle.space.s2
            Accessible.role: Accessible.Grouping
            Accessible.name: root._data.label
            Accessible.description: root._data.help
            property string editingName: ""
            readonly property var variables: root._data.value
            readonly property bool nameCollision: conflictsWith(editingName, nameInput.text.trim())

            function comparableName(name) {
                return root._data.environmentNamesIgnoreCase === true
                    ? name.replace(/[a-z]/g, letter => letter.toUpperCase()) : name;
            }

            function conflictsWith(oldName, newName) {
                const key = editor.comparableName(newName);
                return newName.length > 0 && Object.keys(editor.variables).some(
                    name => name !== oldName && editor.comparableName(name) === key);
            }

            function update(oldName, newName, value) {
                if (editor.conflictsWith(oldName, newName))
                    return;
                const next = Object.create(null);
                for (const name of Object.keys(editor.variables))
                    if (name !== oldName)
                        next[name] = editor.variables[name];
                if (newName.length > 0)
                    next[newName] = value;
                editor.editingName = "";
                nameInput.clear();
                valueInput.clear();
                root.commit(next);
            }

            Repeater {
                model: Object.keys(editor.variables)
                delegate: RowLayout {
                    required property string modelData
                    Layout.fillWidth: true
                    Label {
                        Layout.preferredWidth: chromeStyle.settings.stepperField * root._textFieldWidths
                        Layout.minimumWidth: 0
                        text: modelData
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: chromeStyle.colors.controlText
                    }
                    Label {
                        objectName: "settingsEnvironmentReadout:" + modelData
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: editor.variables[modelData].replace(/\r\n|\r|\n/g, " ↵ ")
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: chromeStyle.colors.controlText
                    }
                    Button {
                        objectName: "settingsEnvironmentEdit:" + modelData
                        text: qsTr("Edit")
                        flat: true
                        Accessible.name: qsTr("Edit %1").arg(modelData)
                        onClicked: {
                            editor.editingName = modelData;
                            nameInput.text = modelData;
                            valueInput.text = editor.variables[modelData];
                            valueInput.forceActiveFocus();
                        }
                    }
                    Button {
                        text: qsTr("Remove")
                        flat: true
                        Accessible.name: qsTr("Remove %1").arg(modelData)
                        onClicked: editor.update(modelData, "", "")
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                visible: root.editable
                spacing: chromeStyle.space.s3

                TextField {
                    id: nameInput
                    objectName: "settingsEnvironmentName"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: chromeStyle.settings.stepperField
                    placeholderText: qsTr("Name, e.g. TERM")
                    Accessible.name: qsTr("Variable name")
                }
                ScrollView {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: chromeStyle.settings.stepperField
                    Layout.preferredHeight: nameInput.implicitHeight
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical.policy: ScrollBar.AlwaysOff
                    clip: true
                    TextArea {
                        id: valueInput
                        objectName: "settingsEnvironmentValue"
                        placeholderText: qsTr("Value")
                        Accessible.name: qsTr("Variable value")
                        selectByMouse: true
                        wrapMode: TextEdit.NoWrap
                    }
                }
            }
            Label {
                objectName: "settingsEnvironmentCollision"
                Layout.fillWidth: true
                visible: root.editable && editor.nameCollision
                text: qsTr("A variable with this name already exists.")
                font: chromeStyle.type.footnote
                color: chromeStyle.statusInk(chromeStyle.statusDanger)
                wrapMode: Text.Wrap
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                visible: root.editable
                KitButton {
                    text: qsTr("Cancel")
                    visible: editor.editingName.length > 0
                    onClicked: {
                        editor.editingName = "";
                        nameInput.clear();
                        valueInput.clear();
                    }
                }
                KitButton {
                    objectName: "settingsEnvironmentApply"
                    text: editor.editingName.length > 0 ? qsTr("Save variable") : qsTr("Add variable")
                    enabled: nameInput.text.trim().length > 0 && !nameInput.text.includes("=")
                             && !editor.nameCollision
                    onClicked: editor.update(editor.editingName, nameInput.text.trim(), valueInput.text)
                }
            }
        }
    }

    // A value the page derives and shows, read-only: a chip.
    Component {
        id: readoutControl
        Label {
            text: root._data.value === undefined || root._data.value === null ? "" : String(root._data.value)
            visible: text.length > 0
            font: chromeStyle.type.footnoteStrong
            color: chromeStyle.colors.controlText
            leftPadding: chromeStyle.space.s4
            rightPadding: chromeStyle.space.s4
            topPadding: chromeStyle.space.s1
            bottomPadding: chromeStyle.space.s1
            textFormat: Text.PlainText
            Accessible.role: Accessible.StaticText
            Accessible.name: root._data.label + ": " + text
            Accessible.description: root._data.help
            background: Rectangle {
                radius: chromeStyle.radii.control
                color: chromeStyle.colors.controlFill
            }
        }
    }

    // A file's path: typed into the text field, or chosen with "Choose…", which the page answers.
    Component {
        id: pathFieldControl
        RowLayout {
            spacing: chromeStyle.space.s3

            Loader {
                sourceComponent: textControl
            }
            KitButton {
                objectName: "chooseButton:" + root._data.key
                visible: root._data.canChoose === true
                enabled: root.editable
                text: qsTr("Choose…")
                font: chromeStyle.type.footnote
                Accessible.name: qsTr("Choose %1").arg(root._data.label)
                onClicked: root.chooseRequested(root._data.key)
            }
        }
    }
}
