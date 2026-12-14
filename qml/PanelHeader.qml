import QtQuick

// A panel's title row. Controls declared inside it sit on the right. With tabs, given as
// [{id, label}], the title is a row of tabs instead, and the current one is lit.
Item {
    id: header

    property string title: ""
    property var tabs: []
    property int currentTab: 0
    default property alias controls: controlRow.data
    signal tabClicked(int index)

    height: 38

    Text {
        visible: header.tabs.length === 0
        anchors.left: parent.left
        anchors.leftMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        text: header.title
        font.family: Theme.font
        font.pixelSize: Theme.fontBody
        font.weight: Font.DemiBold
        color: Theme.text
    }

    Row {
        visible: header.tabs.length > 0
        anchors.left: parent.left
        anchors.leftMargin: 6
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        spacing: 2

        Repeater {
            model: header.tabs

            Item {
                id: tab
                required property var modelData
                required property int index
                readonly property bool current: index === header.currentTab

                objectName: "panelTab_" + modelData.id
                width: tabText.implicitWidth + 16
                height: parent.height

                Text {
                    id: tabText
                    anchors.centerIn: parent
                    text: tab.modelData.label
                    font.family: Theme.font
                    font.pixelSize: Theme.fontBody
                    font.weight: Font.DemiBold
                    color: tab.current ? Theme.text : tabArea.containsMouse ? Theme.text : Theme.textDim
                }
                Rectangle {
                    visible: tab.current
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 6
                    anchors.rightMargin: 6
                    height: 2
                    radius: 1
                    color: Theme.cyan
                }
                MouseArea {
                    id: tabArea
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: header.tabClicked(tab.index)
                }
            }
        }
    }

    Row {
        id: controlRow
        anchors.right: parent.right
        anchors.rightMargin: 6
        anchors.verticalCenter: parent.verticalCenter
        spacing: 2
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Theme.border
    }
}
