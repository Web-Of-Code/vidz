import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

Rectangle {
    id: panel

    required property Player player
    required property bool timelineMode
    required property real canvasAspect
    required property TimelineModel timeline
    signal aspectRequested(int widthPart, int heightPart)
    signal sourceRequested()
    signal timelineRequested()
    property var clip: ({})
    readonly property bool hasPoster: !timelineMode && (clip.thumbnail || "").length > 0

    color: Theme.panel
    radius: Theme.radius

    PanelHeader {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        title: panel.timelineMode ? qsTr("Timeline preview") : (panel.clip.name || qsTr("Preview"))

        Repeater {
            model: [{ label: "16:9", w: 16, h: 9, tip: qsTr("Widescreen, for YouTube") },
                    { label: "9:16", w: 9, h: 16, tip: qsTr("Vertical, for Shorts, Reels and TikTok") },
                    { label: "1:1", w: 1, h: 1, tip: qsTr("Square") }]
            IconButton {
                required property var modelData
                objectName: "aspect_" + modelData.w + "x" + modelData.h
                label: modelData.label
                tip: modelData.tip
                implicitHeight: 28
                highlighted: panel.timelineMode && Math.abs(panel.canvasAspect - modelData.w / modelData.h) < 0.01
                onClicked: panel.aspectRequested(modelData.w, modelData.h)
            }
        }
        Item { width: 10; height: 1 }
        IconButton {
            label: qsTr("Source")
            tip: qsTr("Preview the clip selected in Media")
            implicitHeight: 28
            highlighted: !panel.timelineMode
            onClicked: panel.sourceRequested()
        }
        IconButton {
            label: qsTr("Timeline")
            tip: qsTr("Preview the edit")
            implicitHeight: 28
            highlighted: panel.timelineMode
            onClicked: panel.timelineRequested()
        }
    }

    Item {
        id: stage
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: header.bottom
        anchors.bottom: scrubBar.top
        anchors.margins: 12
        clip: true

        Rectangle {
            id: canvas
            readonly property real aspect: panel.timelineMode ? panel.canvasAspect : (panel.clip.aspect || 16 / 9)
            anchors.centerIn: parent
            width: Math.min(parent.width, parent.height * aspect)
            height: width / aspect
            color: Theme.canvas

            // The poster stays underneath so that a clip never opens on a blank frame.
            Image {
                anchors.fill: parent
                visible: panel.hasPoster
                source: panel.hasPoster ? "image://thumbs/" + panel.clip.thumbnail : ""
                fillMode: Image.PreserveAspectFit
                asynchronous: true
            }
            VideoPreview {
                objectName: "videoPreview"
                anchors.fill: parent
                player: panel.player
            }
            Text {
                anchors.centerIn: parent
                visible: !panel.hasPoster && !panel.player.loaded
                text: panel.timelineMode ? qsTr("Your edit will play here") : qsTr("Select a clip to preview it")
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                color: Theme.textDisabled
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                visible: panel.player.error.length > 0
                height: errorText.implicitHeight + 16
                color: "#CC05070F"

                Text {
                    id: errorText
                    anchors.fill: parent
                    anchors.margins: 8
                    text: panel.player.error
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignHCenter
                    font.family: Theme.font
                    font.pixelSize: Theme.fontBody
                    color: Theme.danger
                }
            }
        }
    }

    // Move and resize the selected clip directly on the picture.
    Item {
        id: editor
        objectName: "previewEditor"
        parent: stage
        anchors.fill: parent
        visible: panel.timelineMode && panel.player.loaded

        readonly property var look: panel.timeline.selectedProperties
        readonly property real frame: Math.round(panel.player.position * panel.timeline.fps)
        readonly property bool onScreen: look.kind !== undefined && look.kind !== "audio" &&
                                         frame >= look.startFrame && frame < look.startFrame + look.durationFrames
        readonly property real boxWidth: (look.boxWidth || 1) * (look.scale || 1) * canvas.width
        readonly property real boxHeight: (look.boxHeight || 1) * (look.scale || 1) * canvas.height
        readonly property real centreX: canvas.x + canvas.width / 2 + (look.x || 0) * canvas.width
        readonly property real centreY: canvas.y + canvas.height / 2 + (look.y || 0) * canvas.height
        readonly property real angle: (look.rotation || 0) * Math.PI / 180

        readonly property real fill: look.fillScale || 0
        readonly property real size: look.scale || 1
        readonly property bool edgeToEdge: fill > 0 && Math.abs(size - fill) < 0.001
        // How far the clip can move each way and still leave no gap at the frame's edges.
        readonly property real slackX: Math.max(0, ((look.boxWidth || 1) * size - 1) / 2)
        readonly property real slackY: Math.max(0, ((look.boxHeight || 1) * size - 1) / 2)
        readonly property bool covered: fill > 0 && size >= fill - 0.001 &&
                                        Math.abs(look.x || 0) <= slackX + 0.001 && Math.abs(look.y || 0) <= slackY + 0.001
        // True during any resize or move, which is when the grid shows.
        property bool adjusting: false
        // Scroll steps left before zooming carries on past edge-to-edge.
        property int lockedSteps: 0
        readonly property int stepsToLeaveLock: 3

        function setScale(value) {
            const scale = Math.max(0.05, Math.min(8, value));
            panel.timeline.setSelectedProperty("scale", scale);
            // Arriving at edge-to-edge also takes up any gap left by an earlier move.
            if (fill > 0 && Math.abs(scale - fill) < 0.001) {
                const roomX = Math.max(0, ((look.boxWidth || 1) * scale - 1) / 2);
                const roomY = Math.max(0, ((look.boxHeight || 1) * scale - 1) / 2);
                panel.timeline.setSelectedProperty("x", Math.max(-roomX, Math.min(roomX, look.x || 0)));
                panel.timeline.setSelectedProperty("y", Math.max(-roomY, Math.min(roomY, look.y || 0)));
            }
        }

        // Scrolling stops at edge-to-edge, and takes a few more deliberate steps to pass it.
        function scrollScale(zoomingIn) {
            const step = zoomingIn ? 1.08 : 1 / 1.08;
            let next = size * step;
            if (fill > 0) {
                const crossing = zoomingIn ? (size < fill - 0.001 && next >= fill) : (size > fill + 0.001 && next <= fill);
                if (crossing) {
                    next = fill;
                    lockedSteps = stepsToLeaveLock;
                } else if (edgeToEdge && lockedSteps > 0) {
                    --lockedSteps;
                    return;
                }
            }
            setScale(next);
        }

        Timer {
            id: endScrollAdjust
            interval: 500
            onTriggered: editor.adjusting = false
        }

        WheelHandler {
            enabled: editor.onScreen
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: event => {
                editor.adjusting = true;
                endScrollAdjust.restart();
                panel.timeline.beginEffectEdit();
                editor.scrollScale(event.angleDelta.y > 0);
                panel.timeline.endEffectEdit();
            }
        }

        // A guide for framing: thirds, with the frame's edge lighting up when it's covered.
        Item {
            objectName: "previewGrid"
            visible: editor.adjusting
            x: canvas.x
            y: canvas.y
            width: canvas.width
            height: canvas.height
            z: 2

            Repeater {
                model: 2
                Rectangle {
                    required property int index
                    x: parent.width * (index + 1) / 3
                    width: 1
                    height: parent.height
                    color: "#99FFFFFF"
                }
            }
            Repeater {
                model: 2
                Rectangle {
                    required property int index
                    y: parent.height * (index + 1) / 3
                    width: parent.width
                    height: 1
                    color: "#99FFFFFF"
                }
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.width: 3
                border.color: editor.covered ? "#3DDC84" : "#99FFFFFF"
            }
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                y: 10
                visible: editor.edgeToEdge
                width: lockLabel.implicitWidth + 16
                height: lockLabel.implicitHeight + 8
                radius: 4
                color: "#E0143D2A"

                Text {
                    id: lockLabel
                    anchors.centerIn: parent
                    text: qsTr("Edge to edge")
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    font.weight: Font.DemiBold
                    color: "#3DDC84"
                }
            }
        }

        // Pressing the picture selects what's under the pointer, and dragging moves it.
        MouseArea {
            objectName: "previewCanvasArea"
            x: canvas.x
            y: canvas.y
            width: canvas.width
            height: canvas.height
            preventStealing: true
            cursorShape: editor.onScreen ? Qt.SizeAllCursor : Qt.ArrowCursor
            property point pressPoint
            property real startX: 0
            property real startY: 0
            property bool editing: false
            readonly property real snapPixels: 8

            onPressed: mouse => {
                panel.forceActiveFocus();
                const id = panel.timeline.clipAtPoint(editor.frame, mouse.x / width, mouse.y / height);
                if (id !== panel.timeline.selectedClip) panel.timeline.selectedClip = id;
                editing = id !== 0;
                if (!editing) return;
                pressPoint = Qt.point(mouse.x, mouse.y);
                startX = editor.look.x;
                startY = editor.look.y;
                editor.adjusting = true;
                panel.timeline.beginEffectEdit();
            }
            onPositionChanged: mouse => {
                if (!editing) return;
                let x = startX + (mouse.x - pressPoint.x) / width;
                let y = startY + (mouse.y - pressPoint.y) / height;
                // Pull gently to the centre, with guide lines to show when it's there.
                const snapX = Math.abs(x) * width < snapPixels;
                const snapY = Math.abs(y) * height < snapPixels;
                if (snapX) x = 0;
                if (snapY) y = 0;
                // A clip covering the frame also stops with its edge against the frame's
                // edge, and takes a deliberate pull past it to open up a gap.
                const hold = 40;
                if (editor.fill > 0 && editor.size >= editor.fill - 0.001) {
                    const beyondX = Math.abs(x) - editor.slackX;
                    const beyondY = Math.abs(y) - editor.slackY;
                    if (beyondX > 0 && beyondX * width < hold) x = Math.sign(x) * editor.slackX;
                    if (beyondY > 0 && beyondY * height < hold) y = Math.sign(y) * editor.slackY;
                }
                verticalGuide.visible = snapX;
                horizontalGuide.visible = snapY;
                panel.timeline.setSelectedProperty("x", x);
                panel.timeline.setSelectedProperty("y", y);
            }
            onReleased: {
                verticalGuide.visible = false;
                horizontalGuide.visible = false;
                editor.adjusting = false;
                if (editing) panel.timeline.endEffectEdit();
                editing = false;
            }
        }

        Rectangle {
            id: verticalGuide
            visible: false
            x: canvas.x + canvas.width / 2
            y: canvas.y
            width: 1
            height: canvas.height
            color: Theme.magenta
        }
        Rectangle {
            id: horizontalGuide
            visible: false
            x: canvas.x
            y: canvas.y + canvas.height / 2
            width: canvas.width
            height: 1
            color: Theme.magenta
        }

        Rectangle {
            visible: editor.onScreen
            x: editor.centreX - width / 2
            y: editor.centreY - height / 2
            width: editor.boxWidth
            height: editor.boxHeight
            rotation: editor.look.rotation || 0
            color: "transparent"
            border.width: 2
            border.color: Theme.cyan
        }

        // Corner handles. They stay in view even when the clip is zoomed past the panel,
        // so that a clip can always be grabbed and resized.
        Repeater {
            model: [{ across: -1, down: -1 }, { across: 1, down: -1 }, { across: -1, down: 1 }, { across: 1, down: 1 }]

            Rectangle {
                id: cornerHandle
                required property var modelData
                required property int index
                readonly property real offsetX: modelData.across * editor.boxWidth / 2
                readonly property real offsetY: modelData.down * editor.boxHeight / 2
                readonly property real cornerX: editor.centreX + offsetX * Math.cos(editor.angle) - offsetY * Math.sin(editor.angle)
                readonly property real cornerY: editor.centreY + offsetX * Math.sin(editor.angle) + offsetY * Math.cos(editor.angle)

                visible: editor.onScreen
                x: Math.max(0, Math.min(editor.width - width, cornerX - width / 2))
                y: Math.max(0, Math.min(editor.height - height, cornerY - height / 2))
                width: 14
                height: 14
                radius: 3
                color: Theme.text
                border.width: 2
                border.color: Theme.cyan

                MouseArea {
                    objectName: "scaleHandle_" + cornerHandle.index
                    anchors.fill: parent
                    anchors.margins: -5
                    preventStealing: true
                    cursorShape: (cornerHandle.modelData.across * cornerHandle.modelData.down > 0) ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
                    property real startScale: 1
                    property real startDistance: 1
                    property real fixedX: 0
                    property real fixedY: 0

                    function distance(mouse) {
                        const point = mapToItem(editor, mouse.x, mouse.y);
                        return Math.max(1, Math.hypot(point.x - fixedX, point.y - fixedY));
                    }
                    onPressed: mouse => {
                        panel.forceActiveFocus();
                        fixedX = editor.centreX;
                        fixedY = editor.centreY;
                        startScale = editor.look.scale;
                        startDistance = distance(mouse);
                        editor.adjusting = true;
                        panel.timeline.beginEffectEdit();
                    }
                    onPositionChanged: mouse => {
                        if (!pressed) return;
                        const requested = startScale * distance(mouse) / startDistance;
                        // Starting from inside the lock, or beyond it, is measured from there.
                        editor.setScale(panel.timeline.magneticScale(requested));
                    }
                    onReleased: {
                        editor.adjusting = false;
                        panel.timeline.endEffectEdit();
                    }
                    onCanceled: {
                        editor.adjusting = false;
                        panel.timeline.endEffectEdit();
                    }
                }
            }
        }
    }

    Slider {
        id: scrubBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: transport.top
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        height: 20
        enabled: panel.player.loaded
        from: 0
        to: Math.max(0.001, panel.player.duration)
        value: panel.player.position
        focusPolicy: Qt.NoFocus
        onMoved: panel.player.seek(value)

        background: Rectangle {
            x: scrubBar.leftPadding
            y: scrubBar.topPadding + scrubBar.availableHeight / 2 - height / 2
            width: scrubBar.availableWidth
            height: 4
            radius: 2
            color: Theme.raised

            Rectangle {
                width: scrubBar.visualPosition * parent.width
                height: parent.height
                radius: 2
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0; color: Theme.cyan }
                    GradientStop { position: 1; color: Theme.magenta }
                }
            }
        }
        handle: Rectangle {
            x: scrubBar.leftPadding + scrubBar.visualPosition * (scrubBar.availableWidth - width)
            y: scrubBar.topPadding + scrubBar.availableHeight / 2 - height / 2
            width: 12
            height: 12
            radius: 6
            visible: scrubBar.enabled
            color: scrubBar.pressed ? Theme.cyan : Theme.text
        }
    }

    RowLayout {
        id: transport
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 8
        height: 36

        Text {
            Layout.preferredWidth: 110
            Layout.leftMargin: 6
            text: panel.player.timecode
            font.family: Theme.monoFont
            font.pixelSize: Theme.fontBody
            color: panel.player.loaded ? Theme.text : Theme.textDim
        }
        // Peak level per channel, from -60 dBFS at the left to 0 dBFS at the right.
        Column {
            id: meter
            objectName: "levelMeter"
            Layout.preferredWidth: 72
            Layout.alignment: Qt.AlignVCenter
            spacing: 3
            visible: panel.player.loaded
            Repeater {
                model: [panel.player.levelLeft, panel.player.levelRight]
                Rectangle {
                    required property real modelData
                    width: meter.width
                    height: 4
                    radius: 2
                    color: Theme.raised
                    Rectangle {
                        width: parent.width * Math.max(0, Math.min(1, (modelData + 60) / 60))
                        height: parent.height
                        radius: 2
                        color: modelData > -1 ? Theme.danger : modelData > -9 ? Theme.magenta : Theme.cyan
                    }
                }
            }
            ToolTip.visible: meterHover.hovered
            ToolTip.text: qsTr("Playback level. Red means the peaks are near or over 0 dB and may distort.")
            HoverHandler { id: meterHover }
        }
        Item { Layout.fillWidth: true }
        IconButton {
            glyph: Theme.iconPrevious
            tip: qsTr("Previous frame (Left arrow)")
            enabled: panel.player.loaded
            implicitWidth: 32
            onClicked: panel.player.stepFrames(-1)
        }
        IconButton {
            glyph: panel.player.playing ? Theme.iconPause : Theme.iconPlay
            tip: panel.player.playing ? qsTr("Pause (Space)") : qsTr("Play (Space)")
            enabled: panel.player.loaded
            implicitWidth: 40
            iconSize: 18
            onClicked: panel.player.togglePlay()
        }
        IconButton {
            glyph: Theme.iconNext
            tip: qsTr("Next frame (Right arrow)")
            enabled: panel.player.loaded
            implicitWidth: 32
            onClicked: panel.player.stepFrames(1)
        }
        Item { Layout.fillWidth: true }
        Text {
            Layout.preferredWidth: 110
            Layout.rightMargin: 6
            horizontalAlignment: Text.AlignRight
            text: {
                const rate = panel.player.rate;
                if (rate === 0 || rate === 1) return "";
                return (rate < 0 ? "◀ " : "▶ ") + Math.abs(rate) + "×";
            }
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            font.weight: Font.DemiBold
            color: Theme.cyan
        }
    }
}
