import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import LatchCam

ApplicationWindow {
    id: win
    width: 1180
    height: 720
    minimumWidth: 900
    minimumHeight: 520
    visible: true
    title: backend.projectName.length > 0 ? backend.projectName + " — Latch Cam" : "Latch Cam"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property color faint: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
    readonly property color line: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.12)
    readonly property color red: theme.colors.red || "#ff453a"
    // Single-key shortcuts must not fire while a name or a search is being typed.
    readonly property bool typing: activeFocusItem !== null && activeFocusItem.hasOwnProperty("cursorPosition")
    property bool takesShown: true
    property int selectedTake: -1

    function selectByOffset(offset) {
        const list = backend.takes
        if (list.length === 0)
            return
        let index = 0
        for (let i = 0; i < list.length; ++i)
            if (list[i].number === win.selectedTake)
                index = Math.max(0, Math.min(list.length - 1, i + offset))
        win.selectedTake = list[index].number
        takeList.positionViewAtIndex(index, ListView.Contain)
    }

    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing && !backend.recording; onActivated: Qt.quit() }
    Shortcut { sequence: "Space"; enabled: !win.typing; onActivated: backend.toggleRecording() }
    Shortcut { sequence: "M"; enabled: !win.typing && backend.recording; onActivated: backend.addMarker() }
    Shortcut { sequence: "Ctrl+B"; enabled: backend.recording; onActivated: backend.stopAsBad() }
    Shortcut { sequence: "Ctrl+P"; onActivated: projects.open() }
    Shortcut { sequence: "T"; enabled: !win.typing; onActivated: win.takesShown = !win.takesShown }
    Shortcut { sequence: "G"; enabled: !win.typing && win.selectedTake > 0; onActivated: backend.rateTake(win.selectedTake, "good") }
    Shortcut { sequence: "B"; enabled: !win.typing && win.selectedTake > 0; onActivated: backend.rateTake(win.selectedTake, "bad") }
    Shortcut { sequence: "Return"; enabled: !win.typing && win.selectedTake > 0 && !projects.opened; onActivated: backend.playTake(win.selectedTake) }
    Shortcut { sequence: "Up"; enabled: !win.typing && !projects.opened; onActivated: win.selectByOffset(-1) }
    Shortcut { sequence: "Down"; enabled: !win.typing && !projects.opened; onActivated: win.selectByOffset(1) }
    Shortcut { sequence: "/"; enabled: !win.typing && win.takesShown; onActivated: search.forceActiveFocus() }
    Shortcut { sequence: "Escape"; enabled: win.typing && !projects.opened; onActivated: takeList.forceActiveFocus() }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // ---- header: the project, and what is shown ----
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 10
            spacing: 8

            Button {
                id: projectButton
                objectName: "projectButton"
                flat: true
                focusPolicy: Qt.NoFocus
                Material.roundedScale: theme.radius
                text: (backend.projectName.length > 0 ? backend.projectName : qsTr("No project")) + "  ▾"
                font.pixelSize: 15
                font.bold: true
                onClicked: projects.open()
            }
            Item { Layout.fillWidth: true }
            BusyIndicator {
                Layout.preferredWidth: 24
                Layout.preferredHeight: 24
                running: backend.busy
                visible: running
            }
            ToolButton {
                text: qsTr("Takes")
                checkable: true
                checked: win.takesShown
                focusPolicy: Qt.NoFocus
                onClicked: win.takesShown = !win.takesShown
            }
            ToolButton {
                text: "?"
                focusPolicy: Qt.NoFocus
                onClicked: help.open()
            }
        }
        Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: win.line }

        // ---- body: sources, previews, takes ----
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            ScrollView {
                id: sourcesPane
                Layout.preferredWidth: 290
                Layout.fillHeight: true
                contentWidth: availableWidth
                clip: true

                ColumnLayout {
                    width: sourcesPane.availableWidth
                    spacing: 2

                    Label { text: qsTr("SCREENS"); font.pixelSize: 11; font.bold: true; color: win.faint; Layout.leftMargin: 14; Layout.topMargin: 14 }
                    Repeater {
                        model: backend.screens
                        SourceRow {
                            required property var modelData
                            Layout.leftMargin: 6
                            Layout.rightMargin: 6
                            title: modelData.name
                            detail: modelData.detail.length > 0 ? modelData.detail + " · " + modelData.fps + " fps" : modelData.fps + " fps"
                            warning: modelData.warning
                            on: true
                            removable: !backend.recording
                            onToggled: backend.setScreenFps(modelData.key, modelData.fps === 30 ? 60 : 30)
                            onRemoved: backend.removeSource(modelData.key)
                        }
                    }
                    Button {
                        objectName: "addScreen"
                        Layout.leftMargin: 14
                        Layout.topMargin: 2
                        flat: true
                        focusPolicy: Qt.NoFocus
                        enabled: !backend.recording && !backend.busy
                        Material.roundedScale: theme.radius
                        text: qsTr("+ Screen or window")
                        onClicked: backend.addScreen()
                    }

                    Label { text: qsTr("CAMERAS"); font.pixelSize: 11; font.bold: true; color: win.faint; Layout.leftMargin: 14; Layout.topMargin: 14 }
                    Label {
                        visible: backend.cameras.length === 0
                        text: qsTr("No camera connected")
                        color: win.faint
                        font.pixelSize: 12
                        Layout.leftMargin: 14
                    }
                    Repeater {
                        model: backend.cameras
                        SourceRow {
                            required property var modelData
                            Layout.leftMargin: 6
                            Layout.rightMargin: 6
                            title: modelData.name
                            detail: modelData.detail
                            file: modelData.file
                            warning: modelData.warning
                            on: modelData.on
                            onToggled: backend.toggleCamera(modelData.id)
                        }
                    }

                    Label { text: qsTr("MICROPHONES"); font.pixelSize: 11; font.bold: true; color: win.faint; Layout.leftMargin: 14; Layout.topMargin: 14 }
                    Label {
                        visible: backend.mics.length === 0
                        text: qsTr("No microphone found")
                        color: win.faint
                        font.pixelSize: 12
                        Layout.leftMargin: 14
                    }
                    Repeater {
                        model: backend.mics
                        SourceRow {
                            required property var modelData
                            Layout.leftMargin: 6
                            Layout.rightMargin: 6
                            title: modelData.name
                            detail: modelData.detail
                            file: modelData.file
                            warning: modelData.warning
                            on: modelData.on
                            level: modelData.on && backend.levels[modelData.file] !== undefined ? backend.levels[modelData.file] : -1
                            unheard: modelData.on && backend.levels["__deaf"] !== undefined && backend.levels["__deaf"].indexOf(modelData.file) >= 0
                            onToggled: backend.toggleMic(modelData.id)
                        }
                    }

                    Label { text: qsTr("SYSTEM AUDIO"); font.pixelSize: 11; font.bold: true; color: win.faint; Layout.leftMargin: 14; Layout.topMargin: 14 }
                    SourceRow {
                        Layout.leftMargin: 6
                        Layout.rightMargin: 6
                        Layout.bottomMargin: 14
                        title: qsTr("What this computer plays")
                        file: "SYSTEM"
                        on: backend.systemAudio
                        level: backend.systemAudio && backend.levels["SYSTEM"] !== undefined ? backend.levels["SYSTEM"] : -1
                        onToggled: backend.toggleSystemAudio()
                    }
                }
            }
            Rectangle { Layout.fillHeight: true; Layout.preferredWidth: 1; color: win.line }

            // Previews: what each movie will show, live.
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                Label {
                    anchors.centerIn: parent
                    width: Math.min(parent.width - 60, 420)
                    visible: backend.previews.length === 0
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    color: win.faint
                    text: backend.busy ? qsTr("Opening sources…")
                        : backend.canRecord ? qsTr("Recording sound only. Add a screen or a camera to record a picture too.")
                        : qsTr("Choose what to record on the left. Each source goes to its own file, and they all start at the same instant.")
                }

                GridLayout {
                    id: grid
                    anchors.fill: parent
                    anchors.margins: 14
                    visible: backend.previews.length > 0
                    columns: backend.previews.length <= 1 ? 1 : backend.previews.length <= 4 ? 2 : 3
                    rowSpacing: 12
                    columnSpacing: 12

                    Repeater {
                        model: backend.previews
                        Rectangle {
                            required property var modelData
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            radius: theme.radius
                            color: Qt.rgba(0, 0, 0, theme.light ? 0.08 : 0.35)
                            border.width: backend.recording ? 2 : 0
                            border.color: win.red
                            clip: true

                            PreviewItem {
                                id: picture
                                anchors.fill: parent
                                anchors.margins: 2
                                anchors.bottomMargin: 26
                                sourceKey: parent.modelData.key
                            }
                            Label {
                                anchors.centerIn: picture
                                visible: !picture.hasPicture
                                text: qsTr("Waiting for a picture…")
                                color: win.faint
                            }
                            Label {
                                anchors.left: parent.left
                                anchors.bottom: parent.bottom
                                anchors.margins: 6
                                text: parent.modelData.name + ".mov"
                                font.pixelSize: 11
                                font.bold: true
                            }
                            Label {
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.margins: 6
                                text: parent.modelData.audio
                                font.pixelSize: 11
                                color: win.faint
                            }
                        }
                    }
                }
            }

            Rectangle { Layout.fillHeight: true; Layout.preferredWidth: 1; color: win.line; visible: win.takesShown }

            // Takes: newest first.
            ColumnLayout {
                visible: win.takesShown
                Layout.preferredWidth: 320
                Layout.maximumWidth: 320
                Layout.fillHeight: true
                spacing: 6

                TextField {
                    id: search
                    objectName: "search"
                    Layout.fillWidth: true
                    Layout.margins: 10
                    Layout.bottomMargin: 0
                    placeholderText: qsTr("Search what you said")
                    Material.roundedScale: theme.radius
                    onTextEdited: backend.searchText = text
                }
                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 10
                    Layout.rightMargin: 10
                    spacing: 2
                    Repeater {
                        model: [{ label: qsTr("All"), value: "" }, { label: qsTr("Good"), value: "good" }, { label: qsTr("Bad"), value: "bad" }, { label: qsTr("Unrated"), value: "unrated" }]
                        ToolButton {
                            required property var modelData
                            Layout.fillWidth: true
                            text: modelData.label
                            font.pixelSize: 12
                            checkable: true
                            checked: backend.takeFilter === modelData.value
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.takeFilter = modelData.value
                        }
                    }
                }
                ListView {
                    id: takeList
                    objectName: "takeList"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    model: backend.takes
                    boundsBehavior: Flickable.StopAtBounds

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - 40
                        visible: takeList.count === 0
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        color: win.faint
                        text: backend.searchText.length > 0 ? qsTr("No take says that.")
                            : backend.takeFilter.length > 0 ? qsTr("No takes like that.")
                            : qsTr("No takes yet. Press Space to record one.")
                    }

                    delegate: Item {
                        id: takeRow
                        required property var modelData
                        readonly property bool selected: win.selectedTake === modelData.number
                        width: takeList.width
                        height: 54

                        Rectangle {
                            anchors.fill: parent
                            anchors.leftMargin: 6
                            anchors.rightMargin: 6
                            radius: Math.min(4, theme.radius)
                            color: takeRow.selected ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.22)
                                : takeHover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.06) : "transparent"
                        }
                        HoverHandler { id: takeHover }
                        TapHandler {
                            onTapped: win.selectedTake = takeRow.modelData.number
                            onDoubleTapped: backend.playTake(takeRow.modelData.number)
                        }
                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 14
                            anchors.rightMargin: 10
                            spacing: 8

                            Label {
                                Layout.preferredWidth: 16
                                horizontalAlignment: Text.AlignHCenter
                                text: takeRow.modelData.rating === "good" ? "✓" : takeRow.modelData.rating === "bad" ? "✗" : "·"
                                color: takeRow.modelData.rating === "good" ? (theme.colors.green || "#30d158")
                                    : takeRow.modelData.rating === "bad" ? win.red : win.faint
                                font.pixelSize: 15
                                font.bold: true
                            }
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1
                                Label {
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                    font.pixelSize: 13
                                    text: qsTr("Take %1").arg(takeRow.modelData.number)
                                        + (takeRow.modelData.title.length > 0 ? "  " + takeRow.modelData.title : "")
                                }
                                Label {
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                    font.pixelSize: 11
                                    color: takeRow.modelData.problems > 0 || takeRow.modelData.status !== "complete" ? (theme.colors.yellow || "#ffd60a") : win.faint
                                    text: takeRow.modelData.when + " · " + takeRow.modelData.duration
                                        + (takeRow.modelData.status === "recording" ? " · " + qsTr("recording")
                                            : takeRow.modelData.status !== "complete" ? " · " + takeRow.modelData.status : "")
                                        + (takeRow.modelData.problems > 0 ? " · ⚠ " + (takeRow.modelData.problems === 1 ? qsTr("1 problem") : qsTr("%1 problems").arg(takeRow.modelData.problems)) : "")
                                        + (takeRow.modelData.note.length > 0 ? " · " + takeRow.modelData.note : "")
                                }
                            }
                            ToolButton {
                                visible: takeRow.selected
                                Layout.preferredWidth: 30
                                Layout.preferredHeight: 30
                                text: "▶"
                                font.pixelSize: 11
                                focusPolicy: Qt.NoFocus
                                onClicked: backend.playTake(takeRow.modelData.number)
                                ToolTip.visible: hovered
                                ToolTip.text: qsTr("Play (Return)")
                            }
                            ToolButton {
                                visible: takeRow.selected
                                Layout.preferredWidth: 30
                                Layout.preferredHeight: 30
                                text: "⋯"
                                focusPolicy: Qt.NoFocus
                                onClicked: takeMenu.popup()
                                Menu {
                                    id: takeMenu
                                    MenuItem { text: qsTr("Good (G)"); onTriggered: backend.rateTake(takeRow.modelData.number, "good") }
                                    MenuItem { text: qsTr("Bad (B)"); onTriggered: backend.rateTake(takeRow.modelData.number, "bad") }
                                    MenuItem { text: qsTr("Show in files"); onTriggered: backend.showTake(takeRow.modelData.number) }
                                    MenuItem { text: qsTr("Move to Trash…"); onTriggered: backend.trashTake(takeRow.modelData.number) }
                                }
                            }
                        }
                    }
                }
            }
        }

        // ---- what just happened, or what is wrong ----
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: messageText.implicitHeight + 16
            visible: backend.message.length > 0
            color: backend.messageIsError ? Qt.rgba(win.red.r, win.red.g, win.red.b, 0.18) : Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.14)
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 6
                Label {
                    id: messageText
                    objectName: "message"
                    Layout.fillWidth: true
                    text: backend.message
                    wrapMode: Text.Wrap
                    font.pixelSize: 12
                }
                ToolButton {
                    Layout.preferredHeight: 28
                    Layout.preferredWidth: 28
                    text: "✕"
                    font.pixelSize: 11
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.dismissMessage()
                }
            }
        }
        Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: win.line }

        // ---- footer: record ----
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 12
            spacing: 14

            Rectangle {
                id: recordButton
                objectName: "recordButton"
                Layout.preferredWidth: 46
                Layout.preferredHeight: 46
                radius: 23
                color: "transparent"
                border.width: 3
                border.color: theme.foreground
                opacity: backend.busy ? 0.4 : 1
                Rectangle {
                    anchors.centerIn: parent
                    width: backend.recording ? 18 : 32
                    height: width
                    radius: backend.recording ? 3 : 16
                    color: win.red
                    Behavior on width { NumberAnimation { duration: 120 } }
                    Behavior on radius { NumberAnimation { duration: 120 } }
                }
                TapHandler { onTapped: backend.toggleRecording() }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
            }
            Label {
                objectName: "elapsed"
                text: backend.recording ? backend.elapsedText : qsTr("Space to record")
                font.pixelSize: backend.recording ? 24 : 14
                font.family: backend.recording ? "monospace" : win.font.family
                color: backend.recording ? win.red : win.faint
            }
            Button {
                visible: backend.recording
                flat: true
                focusPolicy: Qt.NoFocus
                Material.roundedScale: theme.radius
                text: qsTr("Marker (M)")
                onClicked: backend.addMarker()
            }
            Button {
                visible: backend.recording
                flat: true
                focusPolicy: Qt.NoFocus
                Material.roundedScale: theme.radius
                text: qsTr("Stop as bad (Ctrl+B)")
                onClicked: backend.stopAsBad()
            }
            Item { Layout.fillWidth: true }
            Label {
                text: backend.footerText
                color: win.faint
                font.pixelSize: 12
            }
        }
    }

    // ---- open or make a project ----
    Popup {
        id: projects
        objectName: "projects"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 16
        width: 440
        onOpened: { projectField.text = ""; projectField.forceActiveFocus() }
        background: Rectangle { color: theme.background; radius: theme.radius; border.color: win.line }

        readonly property var matches: backend.projectNames.filter(n => n.toLowerCase().indexOf(projectField.text.trim().toLowerCase()) >= 0)
        readonly property bool exact: backend.projectNames.some(n => n.toLowerCase() === projectField.text.trim().toLowerCase())

        function choose() {
            const typed = projectField.text.trim()
            if (typed.length > 0 && !projects.exact && projects.matches.length === 0)
                backend.newProject(typed)
            else if (projects.matches.length > 0)
                backend.switchProject(projects.exact ? typed : projects.matches[0])
            else
                return
            projects.close()
        }

        contentItem: ColumnLayout {
            implicitWidth: 380
            spacing: 8
            TextField {
                id: projectField
                objectName: "projectField"
                Layout.fillWidth: true
                placeholderText: qsTr("Open a project, or name a new one")
                Material.roundedScale: theme.radius
                onAccepted: projects.choose()
            }
            Repeater {
                model: projects.matches.slice(0, 8)
                ItemDelegate {
                    required property string modelData
                    required property int index
                    Layout.fillWidth: true
                    highlighted: index === 0 && projectField.text.trim().length > 0
                    text: modelData + (modelData === backend.projectName ? "  ·  " + qsTr("open") : "")
                    onClicked: { backend.switchProject(modelData); projects.close() }
                }
            }
            ItemDelegate {
                Layout.fillWidth: true
                visible: projectField.text.trim().length > 0 && !projects.exact
                highlighted: projects.matches.length === 0
                text: qsTr("New project “%1”").arg(projectField.text.trim())
                onClicked: { backend.newProject(projectField.text.trim()); projects.close() }
            }
        }
    }

    // ---- every shortcut ----
    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 20
        background: Rectangle { color: theme.background; radius: theme.radius; border.color: win.line }
        contentItem: GridLayout {
            columns: 2
            columnSpacing: 24
            rowSpacing: 6
            Repeater {
                model: [
                    ["Space", qsTr("Start or stop a take")],
                    ["M", qsTr("Add a marker to the take")],
                    ["Ctrl+B", qsTr("Stop, and mark the take bad")],
                    ["Ctrl+P", qsTr("Open or make a project")],
                    ["T", qsTr("Show or hide Takes")],
                    ["↑ ↓", qsTr("Previous or next take")],
                    ["G  B", qsTr("Rate the take good or bad; again to clear")],
                    ["Return", qsTr("Play the take")],
                    ["/", qsTr("Search what you said")],
                    ["Q", qsTr("Quit")],
                    ["latch-cam --toggle", qsTr("Start or stop from anywhere: bind it to a key")]
                ]
                Label {
                    required property var modelData
                    required property int index
                    Layout.row: index
                    Layout.column: 0
                    text: modelData[0]
                    font.family: "monospace"
                    font.pixelSize: 13
                }
            }
            Repeater {
                model: [
                    qsTr("Start or stop a take"), qsTr("Add a marker to the take"), qsTr("Stop, and mark the take bad"),
                    qsTr("Open or make a project"), qsTr("Show or hide Takes"), qsTr("Previous or next take"),
                    qsTr("Rate the take good or bad; again to clear"), qsTr("Play the take"), qsTr("Search what you said"), qsTr("Quit"),
                    qsTr("Start or stop from anywhere: bind it to a key")
                ]
                Label {
                    required property string modelData
                    required property int index
                    Layout.row: index
                    Layout.column: 1
                    text: modelData
                    font.pixelSize: 13
                    color: win.faint
                }
            }
        }
    }
}
