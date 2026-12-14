import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Dialogs
import QtQuick.Layouts

Popup {
    id: dialog

    required property ExportController exporter
    required property TimelineModel timeline
    property int codec: 0
    property int quality: 0
    property int outputHeight: 0  // 0 keeps the project's size.

    readonly property int canvasHeight: Math.min(timeline.canvasWidth, timeline.canvasHeight)
    readonly property bool working: exporter.state === "running"
    readonly property bool finished: exporter.state === "done" || exporter.state === "failed" || exporter.state === "cancelled"

    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    closePolicy: Popup.NoAutoClose
    padding: 20
    width: 520

    Overlay.modal: Rectangle { color: "#99000000" }

    onOpened: { if (finished) exporter.reset(); }

    background: Rectangle {
        color: Theme.panel
        radius: Theme.radius
        border.width: 1
        border.color: Theme.border
    }

    FileDialog {
        id: fileDialog
        title: qsTr("Export video")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "mp4"
        currentFile: "file:///" + dialog.timeline.projectName + ".mp4"
        nameFilters: [qsTr("MP4 video (*.mp4)"), qsTr("Matroska video (*.mkv)")]
        onAccepted: dialog.exporter.start(selectedFile, dialog.codec, dialog.outputHeight, dialog.quality)
    }

    component ChoiceRow: RowLayout {
        id: row
        property string title: ""
        property var options: []
        property var selected
        signal chosen(var value)
        spacing: 6
        Layout.fillWidth: true

        Text {
            Layout.preferredWidth: 70
            text: row.title
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: Theme.textDim
        }
        Repeater {
            model: row.options
            IconButton {
                required property var modelData
                label: modelData.label
                tip: modelData.tip || ""
                highlighted: modelData.value === row.selected
                onClicked: row.chosen(modelData.value)
            }
        }
        Item { Layout.fillWidth: true }
    }

    contentItem: ColumnLayout {
        spacing: 14

        Text {
            Layout.fillWidth: true
            text: dialog.working ? qsTr("Exporting…")
                : dialog.exporter.state === "done" ? qsTr("Export finished")
                : dialog.exporter.state === "failed" ? qsTr("Export failed")
                : dialog.exporter.state === "cancelled" ? qsTr("Export cancelled")
                : qsTr("Export video")
            font.family: Theme.font
            font.pixelSize: Theme.fontTitle
            font.weight: Font.DemiBold
            color: Theme.text
        }

        ChoiceRow {
            visible: !dialog.working && !dialog.finished
            title: qsTr("Format")
            selected: dialog.codec
            options: [
                { label: "H.264", value: 0, tip: qsTr("Plays everywhere") },
                { label: qsTr("HEVC"), value: 1, tip: qsTr("Smaller files, widely supported") },
                { label: "AV1", value: 2, tip: qsTr("Smallest files, newest format") }
            ]
            onChosen: value => dialog.codec = value
        }
        ChoiceRow {
            visible: !dialog.working && !dialog.finished
            title: qsTr("Size")
            selected: dialog.outputHeight
            options: [
                { label: qsTr("Project (%1p)").arg(dialog.canvasHeight), value: 0 },
                { label: "2160p", value: 2160 },
                { label: "1440p", value: 1440 },
                { label: "1080p", value: 1080 },
                { label: "720p", value: 720 }
            ]
            onChosen: value => dialog.outputHeight = value
        }
        ChoiceRow {
            visible: !dialog.working && !dialog.finished
            title: qsTr("Quality")
            selected: dialog.quality
            options: [
                { label: qsTr("High"), value: 0, tip: qsTr("Best for keeping or uploading") },
                { label: qsTr("Standard"), value: 1 },
                { label: qsTr("Small file"), value: 2 }
            ]
            onChosen: value => dialog.quality = value
        }
        ChoiceRow {
            objectName: "exportLoudnessRow"
            visible: !dialog.working && !dialog.finished
            title: qsTr("Audio")
            selected: dialog.exporter.normalizeLoudness
            options: [
                { label: qsTr("YouTube level"), value: true, tip: qsTr("Brings the sound to -14 LUFS, with peaks no higher than -1 dB") },
                { label: qsTr("As mixed"), value: false, tip: qsTr("Keeps the levels exactly as they are on the timeline") }
            ]
            onChosen: value => dialog.exporter.normalizeLoudness = value
        }

        Text {
            Layout.fillWidth: true
            visible: !dialog.working && !dialog.finished && (dialog.timeline.masksPending || dialog.timeline.copiesPending)
            text: dialog.timeline.copiesPending ? qsTr("A clip is still being prepared, and won't be in the export until it's ready.")
                : qsTr("A background removal is still processing. Clips that aren't finished will export with their backgrounds.")
            wrapMode: Text.Wrap
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: Theme.danger
        }

        // Progress
        ColumnLayout {
            Layout.fillWidth: true
            visible: dialog.working
            spacing: 8

            Rectangle {
                Layout.fillWidth: true
                height: 6
                radius: 3
                color: Theme.raised

                Rectangle {
                    width: parent.width * dialog.exporter.progress
                    height: parent.height
                    radius: 3
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0; color: Theme.blue }
                        GradientStop { position: 1; color: Theme.magenta }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Text {
                    text: Math.round(dialog.exporter.progress * 100) + "%"
                    font.family: Theme.font
                    font.pixelSize: Theme.fontBody
                    color: Theme.text
                }
                Item { Layout.fillWidth: true }
                Text {
                    text: dialog.exporter.detail
                    font.family: Theme.font
                    font.pixelSize: Theme.fontBody
                    color: Theme.textDim
                }
            }
        }

        // Outcome
        Text {
            Layout.fillWidth: true
            visible: dialog.finished
            text: dialog.exporter.state === "failed" ? dialog.exporter.error
                : dialog.exporter.state === "cancelled" ? qsTr("No file was saved.")
                : dialog.exporter.detail
            wrapMode: Text.Wrap
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: dialog.exporter.state === "failed" ? Theme.danger : Theme.textDim
        }

        RowLayout {
            Layout.alignment: Qt.AlignRight
            Layout.topMargin: 4
            spacing: 6

            IconButton {
                visible: !dialog.working
                label: qsTr("Close")
                onClicked: {
                    dialog.close();
                    dialog.exporter.reset();
                }
            }
            IconButton {
                visible: dialog.exporter.state === "done"
                label: qsTr("Show in folder")
                onClicked: dialog.exporter.revealOutput()
            }
            IconButton {
                visible: dialog.working
                label: qsTr("Cancel")
                onClicked: dialog.exporter.cancel()
            }
            IconButton {
                objectName: "exportStart"
                visible: !dialog.working && !dialog.finished
                label: qsTr("Export…")
                primary: true
                onClicked: fileDialog.open()
            }
        }
    }
}
