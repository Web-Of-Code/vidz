import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// A themed question with up to three answers. The primary answer comes last.
Popup {
    id: dialog

    property string title: ""
    property string message: ""
    property string primaryText: "OK"
    property string secondaryText: ""
    property string cancelText: ""
    signal primaryChosen()
    signal secondaryChosen()

    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    closePolicy: Popup.NoAutoClose
    padding: 20
    width: 440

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
            Layout.fillWidth: true
            text: dialog.title
            wrapMode: Text.Wrap
            font.family: Theme.font
            font.pixelSize: Theme.fontTitle
            font.weight: Font.DemiBold
            color: Theme.text
        }
        Text {
            Layout.fillWidth: true
            text: dialog.message
            wrapMode: Text.Wrap
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: Theme.textDim
        }
        RowLayout {
            Layout.alignment: Qt.AlignRight
            Layout.topMargin: 6
            spacing: 6

            IconButton {
                visible: dialog.cancelText.length > 0
                label: dialog.cancelText
                onClicked: dialog.close()
            }
            IconButton {
                visible: dialog.secondaryText.length > 0
                label: dialog.secondaryText
                onClicked: {
                    dialog.close();
                    dialog.secondaryChosen();
                }
            }
            IconButton {
                label: dialog.primaryText
                primary: true
                onClicked: {
                    dialog.close();
                    dialog.primaryChosen();
                }
            }
        }
    }
}
