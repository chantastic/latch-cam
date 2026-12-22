import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// One thing that can be recorded: a circle to choose it, its name, and what it will be called on disk.
Item {
    id: row
    property string title
    property string detail
    property string file
    property string warning
    property bool on: false
    property bool removable: false
    // 0…1 for a mic's meter; below zero hides the meter.
    property real level: -1
    property bool unheard: false
    signal toggled()
    signal removed()

    implicitHeight: column.implicitHeight + 12
    Layout.fillWidth: true

    Rectangle {
        anchors.fill: parent
        radius: Math.min(4, theme.radius)
        color: hover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.06) : "transparent"
    }
    HoverHandler { id: hover }
    TapHandler { onTapped: row.toggled() }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 8
        anchors.rightMargin: 4
        spacing: 10

        Rectangle {
            Layout.preferredWidth: 16
            Layout.preferredHeight: 16
            Layout.alignment: Qt.AlignVCenter
            radius: 8
            color: row.on ? theme.accent : "transparent"
            border.width: 2
            border.color: row.on ? theme.accent : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.45)
        }

        ColumnLayout {
            id: column
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: 2

            Label {
                Layout.fillWidth: true
                text: row.title
                elide: Text.ElideRight
                font.pixelSize: 13
            }
            Label {
                Layout.fillWidth: true
                visible: text.length > 0
                text: row.warning.length > 0 ? row.warning
                    : row.unheard ? qsTr("Not heard yet: say something")
                    : row.on && row.file.length > 0 ? (row.detail.length > 0 ? row.file + " · " + row.detail : row.file)
                    : row.detail
                color: row.warning.length > 0 ? (theme.colors.red || "#ff453a")
                    : row.unheard ? (theme.colors.yellow || "#ffd60a")
                    : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
                elide: Text.ElideRight
                font.pixelSize: 11
            }
            // The meter: how loud the mic is right now.
            Rectangle {
                visible: row.level >= 0
                Layout.fillWidth: true
                Layout.preferredHeight: 3
                radius: 1.5
                color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.12)
                Rectangle {
                    width: parent.width * Math.max(0, Math.min(1, row.level))
                    height: parent.height
                    radius: 1.5
                    color: row.level > 0.95 ? (theme.colors.red || "#ff453a") : (theme.colors.green || "#30d158")
                    Behavior on width { NumberAnimation { duration: 120 } }
                }
            }
        }

        ToolButton {
            visible: row.removable
            Layout.preferredWidth: 28
            Layout.preferredHeight: 28
            text: "✕"
            font.pixelSize: 11
            focusPolicy: Qt.NoFocus
            onClicked: row.removed()
            ToolTip.visible: hovered
            ToolTip.text: qsTr("Stop recording this")
        }
    }
}
