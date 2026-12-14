import QtQuick
import QtQuick.Controls.Basic

Rectangle {
    id: panel

    required property TimelineModel timeline
    required property Player player
    required property MediaBinModel mediaBin
    required property bool active
    signal activated()

    // Touching the timeline takes keyboard focus from any text field, so that
    // shortcuts like S work again instead of typing a letter.
    onActivated: forceActiveFocus()

    readonly property int headerWidth: 76
    readonly property int rulerHeight: 26
    readonly property int trackHeight: 40
    readonly property int trackCount: timeline.videoTracks + timeline.audioTracks
    readonly property int edgeWidth: 8
    readonly property int scrollBarHeight: 14
    // However short a clip is, it stays big enough to see and grab.
    readonly property int minimumClipWidth: 14
    readonly property int minZoom: 1
    readonly property int maxZoom: 600
    property real pixelsPerSecond: 20
    readonly property real pixelsPerFrame: pixelsPerSecond / timeline.fps

    // The tick spacing that keeps labels readable at this zoom.
    readonly property real tickSeconds: {
        const steps = [0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 1800, 3600];
        for (const step of steps) {
            if (step * pixelsPerSecond >= 90) return step;
        }
        return 7200;
    }

    function frameAtX(x) { return Math.round(x / pixelsPerFrame); }
    function seekToX(x) {
        panel.activated();
        // With snapping on, the playhead catches on clip edges and beats.
        player.seek(timeline.snapPlayhead(Math.max(0, frameAtX(x)), pixelsPerFrame) / timeline.fps);
    }
    function zoomBy(factor) {
        pixelsPerSecond = Math.max(minZoom, Math.min(maxZoom, pixelsPerSecond * factor));
    }
    // Rows run V3, V2, V1, A1, A2 from the top. Tracks count upward from V1, then A1.
    function trackForRow(row) {
        return row < timeline.videoTracks ? timeline.videoTracks - 1 - row : row;
    }
    function rowForTrack(track) {
        return track < timeline.videoTracks ? timeline.videoTracks - 1 - track : track;
    }
    // The track under a vertical position, in the track area's own coordinates.
    function trackAtY(y) {
        return trackForRow(Math.max(0, Math.min(trackCount - 1, Math.floor(y / trackHeight))));
    }
    // Places media dropped at a position in window coordinates. Returns true if it landed.
    function dropMedia(binIndex, sceneX, sceneY, fromLibrary) {
        const point = content.mapFromItem(null, sceneX, sceneY);
        if (point.x < content.contentX || point.x > content.contentX + flick.width) return false;
        if (point.y < 0 || point.y > trackHeight * trackCount) return false;
        panel.activated();
        const track = trackAtY(point.y);
        const frame = Math.max(0, frameAtX(point.x));
        return fromLibrary === true ? timeline.addFromLibrary(binIndex, track, frame) : timeline.addFromMediaBin(binIndex, track, frame);
    }

    color: Theme.panel
    radius: Theme.radius
    clip: true

    PanelHeader {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        title: qsTr("Timeline")

        IconButton {
            label: qsTr("Split")
            glyph: Theme.iconCut
            tip: qsTr("Split at the playhead (S)")
            implicitHeight: 28
            enabled: panel.active && panel.timeline.lengthFrames > 0
            onClicked: panel.timeline.splitAt(Math.round(panel.player.position * panel.timeline.fps))
        }
        IconButton {
            label: qsTr("Text")
            tip: qsTr("Add a text clip at the playhead (T)")
            implicitHeight: 28
            onClicked: {
                panel.activated();
                panel.timeline.addText(Math.round(panel.player.position * panel.timeline.fps));
            }
        }
        IconButton {
            label: qsTr("Ripple")
            tip: qsTr("Close gaps when trimming (R)")
            implicitHeight: 28
            highlighted: panel.timeline.ripple
            onClicked: panel.timeline.ripple = !panel.timeline.ripple
        }
        IconButton {
            label: qsTr("Snap")
            tip: qsTr("Snap to clip edges and the playhead (N)")
            implicitHeight: 28
            highlighted: panel.timeline.snapping
            onClicked: panel.timeline.snapping = !panel.timeline.snapping
        }
        IconButton {
            glyph: Theme.iconZoomOut
            tip: qsTr("Zoom out (Ctrl+wheel)")
            implicitWidth: 28
            implicitHeight: 28
            onClicked: panel.zoomBy(1 / 1.5)
        }
        IconButton {
            glyph: Theme.iconZoomIn
            tip: qsTr("Zoom in (Ctrl+wheel)")
            implicitWidth: 28
            implicitHeight: 28
            onClicked: panel.zoomBy(1.5)
        }
    }

    // Track labels stay in place while the timeline scrolls beside them.
    Column {
        y: header.height + panel.rulerHeight
        z: 2
        width: panel.headerWidth

        Repeater {
            model: panel.trackCount

            Rectangle {
                id: trackLabel
                required property int index
                readonly property bool isVideo: index < panel.timeline.videoTracks
                width: panel.headerWidth
                height: panel.trackHeight
                color: Theme.raised

                Row {
                    anchors.centerIn: parent
                    spacing: 6
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: trackLabel.isVideo ? Theme.iconVideo : Theme.iconAudio
                        font.family: Theme.iconFont
                        font.pixelSize: 13
                        color: Theme.textDim
                    }
                    Text {
                        text: trackLabel.isVideo ? "V" + (panel.timeline.videoTracks - trackLabel.index)
                                                 : "A" + (trackLabel.index - panel.timeline.videoTracks + 1)
                        font.family: Theme.font
                        font.pixelSize: Theme.fontBody
                        font.weight: Font.DemiBold
                        color: Theme.text
                    }
                }
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: 1
                    color: Theme.border
                }
            }
        }
    }

    Flickable {
        id: flick
        x: panel.headerWidth
        y: header.height
        width: panel.width - panel.headerWidth
        height: panel.height - header.height - panel.scrollBarHeight
        clip: true
        interactive: false
        contentWidth: Math.max(width, panel.timeline.lengthFrames * panel.pixelsPerFrame + width * 0.6)
        contentHeight: height
        ScrollBar.horizontal: horizontalBar

        // Plain wheel scrolls along the timeline, and Ctrl+wheel zooms at the pointer.
        WheelHandler {
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            orientation: Qt.Vertical
            onWheel: event => {
                if (event.modifiers & Qt.ControlModifier) {
                    const frame = (event.x + flick.contentX) / panel.pixelsPerFrame;
                    panel.zoomBy(event.angleDelta.y > 0 ? 1.2 : 1 / 1.2);
                    flick.contentX = Math.max(0, frame * panel.pixelsPerFrame - event.x);
                } else {
                    const limit = Math.max(0, flick.contentWidth - flick.width);
                    flick.contentX = Math.max(0, Math.min(limit, flick.contentX - event.angleDelta.y));
                }
            }
        }

        Item {
            id: rulerArea
            width: flick.contentWidth
            height: panel.rulerHeight

            Repeater {
                model: Math.ceil(flick.width / (panel.tickSeconds * panel.pixelsPerSecond)) + 2

                Item {
                    id: tick
                    required property int index
                    readonly property int firstTick: Math.floor(flick.contentX / (panel.tickSeconds * panel.pixelsPerSecond))
                    readonly property real seconds: (firstTick + index) * panel.tickSeconds
                    x: seconds * panel.pixelsPerSecond
                    width: 1
                    height: flick.height

                    Rectangle { width: 1; height: panel.rulerHeight; color: Theme.textDisabled }
                    Rectangle { y: panel.rulerHeight; width: 1; height: parent.height; color: Theme.border; opacity: 0.45 }
                    Text {
                        x: 5
                        y: 5
                        text: {
                            const whole = Math.floor(tick.seconds);
                            const pad = value => String(value).padStart(2, "0");
                            return pad(Math.floor(whole / 3600)) + ":" + pad(Math.floor(whole / 60) % 60) + ":" + pad(whole % 60);
                        }
                        font.family: Theme.monoFont
                        font.pixelSize: Theme.fontSmall - 1
                        color: Theme.textDim
                    }
                }
            }
            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: Theme.border
            }
            MouseArea {
                objectName: "timelineRuler"
                anchors.fill: parent
                preventStealing: true
                onPressed: mouse => panel.seekToX(mouse.x)
                onPositionChanged: mouse => { if (pressed) panel.seekToX(mouse.x); }
            }
        }

        Item {
            id: content
            objectName: "timelineContent"
            readonly property real contentX: flick.contentX
            y: panel.rulerHeight
            width: flick.contentWidth
            height: panel.trackHeight * panel.trackCount

            Repeater {
                model: panel.trackCount
                Rectangle {
                    required property int index
                    y: index * panel.trackHeight + panel.trackHeight - 1
                    width: content.width
                    height: 1
                    color: Theme.border
                }
            }
            // Hold and drag on an empty part of the timeline to box-select clips.
            MouseArea {
                id: selectionArea
                objectName: "timelineSelectionArea"
                anchors.fill: parent
                preventStealing: true
                property point origin
                property point current
                property bool boxing: false

                function update(mouse) {
                    current = Qt.point(Math.max(0, Math.min(width, mouse.x)), Math.max(0, Math.min(height, mouse.y)));
                    if (!boxing && Math.hypot(current.x - origin.x, current.y - origin.y) > 4) boxing = true;
                    if (!boxing) return;
                    const firstRow = Math.floor(Math.min(origin.y, current.y) / panel.trackHeight);
                    const lastRow = Math.floor(Math.max(origin.y, current.y) / panel.trackHeight);
                    const tracks = [];
                    for (let row = firstRow; row <= Math.min(lastRow, panel.trackCount - 1); ++row) tracks.push(panel.trackForRow(row));
                    panel.timeline.selectInArea(panel.frameAtX(Math.min(origin.x, current.x)), panel.frameAtX(Math.max(origin.x, current.x)),
                                                tracks, mouse.modifiers & Qt.ControlModifier);
                }

                onPressed: mouse => {
                    panel.activated();
                    origin = Qt.point(mouse.x, mouse.y);
                    current = origin;
                    boxing = false;
                }
                onPositionChanged: mouse => { if (pressed) update(mouse); }
                onReleased: mouse => {
                    // A plain click on nothing clears the selection.
                    if (!boxing && !(mouse.modifiers & Qt.ControlModifier)) panel.timeline.selectedClip = 0;
                    boxing = false;
                }
            }

            Repeater {
                model: panel.timeline

                Rectangle {
                    id: clipItem
                    required property var clipId
                    required property int track
                    required property var start
                    required property var duration
                    required property string name
                    required property string path
                    required property bool offline
                    required property string kind
                    required property var beats
                    readonly property bool selected: {
                        panel.timeline.selectionRevision;
                        return panel.timeline.isSelected(clipId);
                    }
                    readonly property string thumbnail: {
                        panel.mediaBin.revision;
                        return panel.mediaBin.thumbnailFor(path);
                    }

                    objectName: "clip_" + clipId
                    x: start * panel.pixelsPerFrame
                    y: panel.rowForTrack(track) * panel.trackHeight + 2
                    width: Math.max(panel.minimumClipWidth, duration * panel.pixelsPerFrame)
                    height: panel.trackHeight - 5
                    radius: 4
                    clip: true
                    color: offline ? "#4A1D2B" : kind === "text" ? "#5A2470" : kind === "audio" ? "#14564A"
                         : kind === "image" ? "#6B4A12" : "#1E3A78"
                    border.width: selected ? 2 : 1
                    border.color: selected ? Theme.cyan : offline ? Theme.danger
                                : kind === "text" ? "#9A4FBF" : kind === "audio" ? "#2E9C86"
                                : kind === "image" ? "#B98A2E" : "#3C5FB0"

                    Image {
                        anchors.left: parent.left
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        anchors.margins: 2
                        width: Math.min(height * 16 / 9, parent.width - 4)
                        visible: clipItem.thumbnail.length > 0 && width > 16
                        source: clipItem.thumbnail.length > 0 ? "image://thumbs/" + clipItem.thumbnail : ""
                        sourceSize.height: 96
                        fillMode: Image.PreserveAspectCrop
                        clip: true
                        asynchronous: true
                    }
                    Text {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: Math.min((clipItem.height - 4) * 16 / 9, clipItem.width) + 8
                        anchors.rightMargin: 6
                        visible: clipItem.width > 60
                        text: clipItem.offline ? qsTr("Missing: %1").arg(clipItem.name) : clipItem.name
                        elide: Text.ElideMiddle
                        font.family: Theme.font
                        font.pixelSize: Theme.fontSmall
                        color: clipItem.offline ? Theme.danger : Theme.text
                    }

                    // Thin ticks along the top where the clip's sound has beats. They are
                    // hidden when zoomed out so far that they would run together.
                    Repeater {
                        model: clipItem.beats.length > 1 && (clipItem.beats[1] - clipItem.beats[0]) * panel.pixelsPerFrame < 4 ? [] : clipItem.beats
                        Rectangle {
                            required property var modelData
                            objectName: "beatMark_" + clipItem.clipId + "_" + modelData
                            x: modelData * panel.pixelsPerFrame
                            y: 2
                            width: 1
                            height: 8
                            color: "#FFD95A"
                        }
                    }

                    // Small diamonds where the selected clip has keyframes.
                    Repeater {
                        model: clipItem.clipId === panel.timeline.selectedClip ? (panel.timeline.selectedProperties.keyframeFrames || []) : []
                        Rectangle {
                            required property var modelData
                            objectName: "keyframeMark_" + clipItem.clipId + "_" + modelData
                            x: modelData * panel.pixelsPerFrame - width / 2
                            y: clipItem.height - height - 3
                            width: 7
                            height: 7
                            rotation: 45
                            color: Theme.cyan
                            border.width: 1
                            border.color: "#0B1020"
                        }
                    }

                    // Moves the clip, or changes track when dragged up or down.
                    MouseArea {
                        objectName: "clipBody_" + clipItem.clipId
                        anchors.fill: parent
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        preventStealing: true
                        property real grabOffset: 0
                        property real pressX: 0
                        property bool dragged: false
                        property bool inGesture: false
                        onPressed: mouse => {
                            panel.activated();
                            dragged = false;
                            inGesture = false;
                            if (mouse.modifiers & Qt.ControlModifier) {
                                if (mouse.button === Qt.LeftButton) panel.timeline.toggleSelected(clipItem.clipId);
                                return;
                            }
                            // Pressing a clip already in the selection keeps the whole group.
                            if (panel.timeline.isSelected(clipItem.clipId)) panel.timeline.focusSelected(clipItem.clipId);
                            else panel.timeline.selectedClip = clipItem.clipId;
                            if (mouse.button === Qt.RightButton) {
                                const point = mapToItem(panel, mouse.x, mouse.y);
                                clipMenu.popup(panel, point.x, point.y);
                                return;
                            }
                            pressX = mouse.x;
                            grabOffset = mapToItem(content, mouse.x, mouse.y).x - clipItem.x;
                            panel.timeline.beginGesture();
                            inGesture = true;
                        }
                        onPositionChanged: mouse => {
                            if (!inGesture) return;
                            if (Math.abs(mouse.x - pressX) > 2) dragged = true;
                            const point = mapToItem(content, mouse.x, mouse.y);
                            panel.timeline.moveClip(clipItem.clipId, panel.trackAtY(point.y),
                                                    panel.frameAtX(point.x - grabOffset), panel.pixelsPerFrame);
                        }
                        onReleased: mouse => {
                            if (!inGesture) return;
                            inGesture = false;
                            panel.timeline.endGesture();
                            // A plain click within a group narrows the selection to that clip.
                            if (!dragged && mouse.button === Qt.LeftButton) panel.timeline.selectedClip = clipItem.clipId;
                        }
                        onCanceled: {
                            inGesture = false;
                            panel.timeline.endGesture();
                        }
                    }
                    MouseArea {
                        objectName: "clipLeft_" + clipItem.clipId
                        anchors.left: parent.left
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        width: Math.min(panel.edgeWidth, parent.width / 3)
                        cursorShape: Qt.SizeHorCursor
                        preventStealing: true
                        // The edge moves by as much as the pointer does, wherever it was grabbed.
                        property real grabOffset: 0
                        onPressed: mouse => {
                            panel.activated();
                            panel.timeline.selectedClip = clipItem.clipId;
                            grabOffset = mapToItem(content, mouse.x, mouse.y).x - clipItem.x;
                            panel.timeline.beginGesture();
                        }
                        onPositionChanged: mouse => {
                            if (!pressed) return;
                            const point = mapToItem(content, mouse.x, mouse.y);
                            panel.timeline.trimClipStart(clipItem.clipId, panel.frameAtX(point.x - grabOffset), panel.pixelsPerFrame);
                        }
                        onReleased: panel.timeline.endGesture()
                        onCanceled: panel.timeline.endGesture()
                    }
                    MouseArea {
                        objectName: "clipRight_" + clipItem.clipId
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        width: Math.min(panel.edgeWidth, parent.width / 3)
                        cursorShape: Qt.SizeHorCursor
                        preventStealing: true
                        property real grabOffset: 0
                        onPressed: mouse => {
                            panel.activated();
                            panel.timeline.selectedClip = clipItem.clipId;
                            grabOffset = mapToItem(content, mouse.x, mouse.y).x - (clipItem.x + clipItem.width);
                            panel.timeline.beginGesture();
                        }
                        onPositionChanged: mouse => {
                            if (!pressed) return;
                            const point = mapToItem(content, mouse.x, mouse.y);
                            panel.timeline.trimClipEnd(clipItem.clipId, panel.frameAtX(point.x - grabOffset), panel.pixelsPerFrame);
                        }
                        onReleased: panel.timeline.endGesture()
                        onCanceled: panel.timeline.endGesture()
                    }
                }
            }

            // The box being drawn.
            Rectangle {
                visible: selectionArea.boxing
                z: 5
                x: Math.min(selectionArea.origin.x, selectionArea.current.x)
                y: Math.min(selectionArea.origin.y, selectionArea.current.y)
                width: Math.abs(selectionArea.current.x - selectionArea.origin.x)
                height: Math.abs(selectionArea.current.y - selectionArea.origin.y)
                color: "#331FD8FF"
                border.width: 1
                border.color: Theme.cyan
            }

            // Shows where a dragged edge has snapped to.
            Rectangle {
                visible: panel.timeline.snapLine >= 0
                x: panel.timeline.snapLine * panel.pixelsPerFrame
                y: -panel.rulerHeight
                width: 1
                height: flick.height
                color: Theme.cyan
            }
        }

        Rectangle {
            visible: panel.active
            x: panel.player.position * panel.timeline.fps * panel.pixelsPerFrame - 1
            width: 2
            height: flick.height
            gradient: Gradient {
                GradientStop { position: 0; color: Theme.cyan }
                GradientStop { position: 1; color: Theme.magenta }
            }
        }
    }

    // Always on show along the bottom, so it's clear how much timeline there is.
    ScrollBar {
        id: horizontalBar
        objectName: "timelineScrollBar"
        parent: panel
        x: panel.headerWidth
        anchors.bottom: panel.bottom
        z: 3
        width: panel.width - panel.headerWidth
        height: panel.scrollBarHeight
        padding: 2
        orientation: Qt.Horizontal
        policy: ScrollBar.AlwaysOn
        minimumSize: 0.03

        background: Rectangle { color: Theme.raised }
        contentItem: Rectangle {
            radius: 4
            color: horizontalBar.pressed ? Theme.cyan : horizontalBar.hovered ? Theme.textDim : Theme.textDisabled
        }
    }

    Menu {
        id: clipMenu
        padding: 4

        background: Rectangle {
            implicitWidth: 220
            color: Theme.raised
            radius: Theme.radius
            border.width: 1
            border.color: Theme.border
        }
        delegate: MenuItem {
            id: menuItem
            implicitHeight: 32
            contentItem: Text {
                leftPadding: 8
                verticalAlignment: Text.AlignVCenter
                text: menuItem.text
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                color: Theme.text
            }
            background: Rectangle {
                radius: 4
                color: menuItem.highlighted ? Theme.hover : "transparent"
            }
        }

        MenuItem {
            objectName: "clipMenuDelete"
            text: panel.timeline.selectedCount > 1 ? qsTr("Delete %1 clips").arg(panel.timeline.selectedCount) : qsTr("Delete")
            onTriggered: panel.timeline.removeSelected(false)
        }
        MenuItem {
            objectName: "clipMenuRippleDelete"
            text: qsTr("Delete and close gap")
            onTriggered: panel.timeline.removeSelected(true)
        }
    }

    Text {
        x: panel.headerWidth
        y: header.height + panel.rulerHeight
        width: flick.width
        height: panel.trackHeight * panel.trackCount
        visible: panel.timeline.lengthFrames === 0
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        text: qsTr("Drag clips here from the Media panel")
        font.family: Theme.font
        font.pixelSize: Theme.fontBody
        color: Theme.textDim
    }
}
