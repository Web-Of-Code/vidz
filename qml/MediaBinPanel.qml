import QtQuick
import QtQuick.Controls.Basic

Rectangle {
    id: panel

    required property MediaBinModel mediaBin
    required property MediaBinModel overlayLibrary
    // True while the Overlays tab, the folder library, is showing instead of the project's media.
    property bool libraryMode: false
    readonly property MediaBinModel shownModel: libraryMode ? overlayLibrary : mediaBin
    property int selectedIndex: -1
    // The left column's tabs, shown in the header with this panel's tab lit.
    property var tabs: []
    signal tabRequested(int index)
    signal libraryModeRequested(bool showLibrary)
    signal importRequested()
    signal itemSelected(int index)
    signal itemDragged(int index, real sceneX, real sceneY)
    signal itemDropped(int index, real sceneX, real sceneY)

    color: Theme.panel
    radius: Theme.radius
    clip: true

    PanelHeader {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        title: qsTr("Media")
        tabs: panel.tabs
        currentTab: 0
        onTabClicked: index => panel.tabRequested(index)

        IconButton {
            objectName: "libraryOpenFolder"
            visible: panel.libraryMode
            label: qsTr("Folder")
            tip: qsTr("Open the overlay folder. Put overlays in it, then press Refresh.")
            implicitHeight: 28
            onClicked: panel.overlayLibrary.openFolder()
        }
        IconButton {
            objectName: "libraryRefresh"
            visible: panel.libraryMode
            label: qsTr("Refresh")
            tip: qsTr("Read the overlay folder again")
            implicitHeight: 28
            onClicked: panel.overlayLibrary.scanFolder(panel.overlayLibrary.folder())
        }
        IconButton {
            visible: !panel.libraryMode
            glyph: Theme.iconDelete
            tip: qsTr("Remove from project (Delete)")
            enabled: panel.selectedIndex >= 0
            implicitWidth: 28
            implicitHeight: 28
            onClicked: panel.mediaBin.remove(panel.selectedIndex)
        }
        IconButton {
            visible: !panel.libraryMode
            glyph: Theme.iconAdd
            tip: qsTr("Import media (Ctrl+I)")
            implicitWidth: 28
            implicitHeight: 28
            onClicked: panel.importRequested()
        }
    }

    Row {
        id: tabs
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.leftMargin: 8
        anchors.topMargin: 6
        spacing: 4

        IconButton {
            objectName: "tabProject"
            label: qsTr("Project")
            implicitHeight: 26
            highlighted: !panel.libraryMode
            onClicked: panel.libraryModeRequested(false)
        }
        IconButton {
            objectName: "tabOverlays"
            label: qsTr("Overlays")
            tip: qsTr("Overlays from the overlay folder, such as videos with transparency")
            implicitHeight: 26
            highlighted: panel.libraryMode
            onClicked: panel.libraryModeRequested(true)
        }
    }

    GridView {
        id: grid
        anchors.fill: parent
        anchors.topMargin: header.height + tabs.height + 14
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        clip: true
        model: panel.shownModel
        boundsBehavior: Flickable.StopAtBounds
        cellWidth: width / Math.max(1, Math.floor(width / 150))
        cellHeight: cellWidth * 9 / 16 + 48
        ScrollBar.vertical: ScrollBar {}

        delegate: Item {
            id: tile

            required property int index
            required property string name
            required property string thumbnail
            required property string summary
            required property string status
            readonly property bool selected: index === panel.selectedIndex

            width: grid.cellWidth
            height: grid.cellHeight

            Rectangle {
                id: frame
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 4
                height: width * 9 / 16
                radius: 6
                color: Theme.canvas
                border.width: tile.selected ? 2 : 1
                border.color: tile.selected ? Theme.cyan : mouse.containsMouse ? Theme.textDisabled : Theme.border

                Image {
                    anchors.fill: parent
                    anchors.margins: 2
                    visible: tile.thumbnail.length > 0
                    source: tile.thumbnail.length > 0 ? "image://thumbs/" + tile.thumbnail : ""
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    clip: true
                }
                Text {
                    anchors.centerIn: parent
                    visible: tile.thumbnail.length === 0
                    text: tile.status === "error" ? Theme.iconWarning
                        : tile.status === "loading" ? Theme.iconVideo : Theme.iconAudio
                    font.family: Theme.iconFont
                    font.pixelSize: 22
                    color: tile.status === "error" ? Theme.danger : Theme.textDisabled
                }
            }
            Column {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: frame.bottom
                anchors.topMargin: 4
                anchors.leftMargin: 6
                anchors.rightMargin: 6

                Text {
                    width: parent.width
                    text: tile.name
                    elide: Text.ElideMiddle
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    color: Theme.text
                }
                Text {
                    width: parent.width
                    text: tile.summary
                    elide: Text.ElideRight
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall
                    color: tile.status === "error" ? Theme.danger : Theme.textDim
                }
            }
            MouseArea {
                id: mouse
                objectName: "binTile_" + tile.index
                anchors.fill: parent
                hoverEnabled: true
                preventStealing: true
                property point pressPoint
                property bool dragging: false
                onPressed: event => {
                    pressPoint = Qt.point(event.x, event.y);
                    dragging = false;
                }
                onPositionChanged: event => {
                    if (!pressed) return;
                    if (!dragging && Math.hypot(event.x - pressPoint.x, event.y - pressPoint.y) < 6) return;
                    dragging = true;
                    const scene = mapToItem(null, event.x, event.y);
                    panel.itemDragged(tile.index, scene.x, scene.y);
                }
                onReleased: event => {
                    if (dragging) {
                        const scene = mapToItem(null, event.x, event.y);
                        panel.itemDropped(tile.index, scene.x, scene.y);
                    }
                    dragging = false;
                }
                onClicked: panel.itemSelected(tile.index)
            }
        }
    }

    Column {
        anchors.centerIn: parent
        anchors.verticalCenterOffset: header.height / 2
        width: parent.width - 40
        spacing: 12
        visible: panel.shownModel.count === 0

        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: Theme.iconVideo
            font.family: Theme.iconFont
            font.pixelSize: 34
            color: Theme.textDisabled
        }
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            text: panel.libraryMode ? qsTr("No overlays yet") : qsTr("Drop video files here")
            font.family: Theme.font
            font.pixelSize: Theme.fontTitle
            color: Theme.text
        }
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            text: panel.libraryMode ? qsTr("Put WebM or ProRes 4444 overlays in the overlay folder, then press Refresh") : qsTr("or import them with Ctrl+I")
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: Theme.textDim
        }
    }
}
