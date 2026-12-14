import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// A guide to every keyboard shortcut, opened with F1.
Popup {
    id: dialog

    readonly property var groups: [
        { title: qsTr("Playback"), keys: [
            ["Space", qsTr("Play or pause")], ["L", qsTr("Forward (press again for 2× and 4×)")], ["J", qsTr("Reverse (press again for 2× and 4×)")],
            ["K", qsTr("Pause")], ["Left / Right", qsTr("Step one frame")], ["Home / End", qsTr("Jump to the start or end")]] },
        { title: qsTr("Editing"), keys: [
            ["S", qsTr("Split at the playhead")], ["A", qsTr("Add the selected media to the timeline")], ["T", qsTr("Add text")],
            ["Delete / Backspace", qsTr("Delete the selection")], ["Shift+Delete", qsTr("Delete and close the gap")],
            ["R", qsTr("Ripple on or off")], ["N", qsTr("Snapping on or off")], ["Ctrl+Z / Ctrl+Y", qsTr("Undo / redo")]] },
        { title: qsTr("Selecting and resizing"), keys: [
            [qsTr("Drag on empty timeline"), qsTr("Box-select clips")], [qsTr("Ctrl+click"), qsTr("Add or remove a clip")],
            [qsTr("Corner handles"), qsTr("Resize on the preview, locking edge to edge")], [qsTr("Mouse wheel on preview"), qsTr("Zoom the selected clip")],
            [qsTr("Ctrl+wheel on timeline"), qsTr("Zoom the timeline")]] },
        { title: qsTr("Project"), keys: [
            ["Ctrl+N / Ctrl+O", qsTr("New / open")], ["Ctrl+S / Ctrl+Shift+S", qsTr("Save / save as")],
            ["Ctrl+I", qsTr("Import media")], ["Ctrl+E", qsTr("Export")], ["F1", qsTr("This guide")]] }
    ]

    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    padding: 20
    width: 860

    Overlay.modal: Rectangle { color: "#99000000" }

    background: Rectangle {
        color: Theme.panel
        radius: Theme.radius
        border.width: 1
        border.color: Theme.border
    }

    contentItem: ColumnLayout {
        spacing: 12

        Text {
            text: qsTr("Keyboard shortcuts")
            font.family: Theme.font
            font.pixelSize: Theme.fontTitle
            font.weight: Font.DemiBold
            color: Theme.text
        }
        GridLayout {
            Layout.fillWidth: true
            columns: 2
            columnSpacing: 28
            rowSpacing: 16

            Repeater {
                model: dialog.groups

                ColumnLayout {
                    id: group
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignTop
                    spacing: 5

                    Text {
                        text: group.modelData.title
                        font.family: Theme.font
                        font.pixelSize: Theme.fontBody
                        font.weight: Font.DemiBold
                        color: Theme.cyan
                    }
                    Repeater {
                        model: group.modelData.keys

                        RowLayout {
                            required property var modelData
                            spacing: 10
                            Text {
                                Layout.preferredWidth: 150
                                text: parent.modelData[0]
                                wrapMode: Text.Wrap
                                font.family: Theme.font
                                font.pixelSize: Theme.fontSmall + 1
                                font.weight: Font.DemiBold
                                color: Theme.text
                            }
                            Text {
                                Layout.preferredWidth: 220
                                text: parent.modelData[1]
                                wrapMode: Text.Wrap
                                font.family: Theme.font
                                font.pixelSize: Theme.fontSmall + 1
                                color: Theme.textDim
                            }
                        }
                    }
                }
            }
        }
        IconButton {
            Layout.alignment: Qt.AlignRight
            label: qsTr("Close")
            primary: true
            onClicked: dialog.close()
        }
    }
}
