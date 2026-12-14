import QtQuick
import QtQuick.Controls.Basic

Rectangle {
    id: panel

    property var clip: ({})
    required property TimelineModel timeline
    required property bool timelineMode
    signal relinkRequested()
    // Asks the player to move the playhead to this timeline frame.
    signal seekRequested(real frame)
    readonly property var look: timeline.selectedProperties
    readonly property bool showLook: timelineMode && look.kind !== undefined
    readonly property var rows: [
        [qsTr("Duration"), clip.duration], [qsTr("Resolution"), clip.resolution], [qsTr("Frame rate"), clip.frameRate],
        [qsTr("Video"), clip.videoCodec], [qsTr("Audio"), clip.audioCodec], [qsTr("Bit rate"), clip.bitRate], [qsTr("File size"), clip.size]
    ].filter(row => row[1] !== undefined)

    color: Theme.panel
    radius: Theme.radius

    PanelHeader {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        title: qsTr("Properties")
    }

    // A labelled slider. Each drag is one step in the undo history.
    component EffectSlider: Column {
        id: row
        property string title: ""
        property string name: ""
        property real from: 0
        property real to: 1
        property real resetTo: 0
        property var format: value => value.toFixed(2)
        // Maps between the stored value and the slider's position, as for speed's doubling steps.
        property var toSlider: value => value
        property var fromSlider: position => position
        // Position, scale, rotation and opacity can change over time with keyframes.
        property bool animatable: false
        readonly property bool animated: animatable && panel.look.animated !== undefined && panel.look.animated[name] === true
        readonly property bool keyed: animated && panel.look.keyed[name] === true
        readonly property real current: panel.look[name] !== undefined ? panel.look[name] : resetTo
        width: lookColumn.width
        spacing: 0

        Item {
            width: parent.width
            height: 16
            // Adds or removes a keyframe at the playhead. Filled when the playhead is on one.
            AbstractButton {
                id: diamond
                objectName: "keyframe_" + row.name
                visible: row.animatable
                width: visible ? 16 : 0
                height: 16
                hoverEnabled: true
                focusPolicy: Qt.NoFocus
                Accessible.name: ToolTip.text
                ToolTip.visible: hovered
                ToolTip.delay: 500
                ToolTip.text: row.keyed ? qsTr("Remove the keyframe at the playhead")
                            : row.animated ? qsTr("Add a keyframe at the playhead")
                            : qsTr("Animate: add a keyframe at the playhead. Later changes set keyframes where the playhead is.")
                onClicked: panel.timeline.toggleKeyframe(row.name)
                contentItem: Text {
                    text: row.keyed ? "\u25C6" : "\u25C7"
                    horizontalAlignment: Text.AlignLeft
                    verticalAlignment: Text.AlignVCenter
                    font.pixelSize: Theme.fontSmall + 3
                    color: row.animated ? Theme.cyan : diamond.hovered ? Theme.text : Theme.textDim
                }
                background: Item {}
            }
            Text {
                anchors.left: diamond.right
                text: row.title
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.textDim
            }
            Text {
                anchors.right: parent.right
                text: row.format(row.current)
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.text
            }
        }
        Slider {
            id: control
            objectName: "effect_" + row.name
            width: parent.width
            height: 20
            padding: 0
            from: row.from
            to: row.to
            value: row.toSlider(row.current)
            focusPolicy: Qt.NoFocus
            onPressedChanged: {
                if (pressed) panel.timeline.beginEffectEdit();
                else panel.timeline.endEffectEdit();
            }
            onMoved: panel.timeline.setSelectedProperty(row.name, row.fromSlider(value))

            background: Rectangle {
                y: control.availableHeight / 2 - height / 2
                width: control.availableWidth
                height: 3
                radius: 2
                color: Theme.raised
                Rectangle {
                    width: control.visualPosition * parent.width
                    height: parent.height
                    radius: 2
                    color: Theme.cyan
                }
            }
            handle: Rectangle {
                x: control.visualPosition * (control.availableWidth - width)
                y: control.availableHeight / 2 - height / 2
                width: 12
                height: 12
                radius: 6
                color: control.pressed ? Theme.cyan : Theme.text
            }
        }
    }

    component SectionTitle: Text {
        width: lookColumn.width
        topPadding: 8
        font.family: Theme.font
        font.pixelSize: Theme.fontBody
        font.weight: Font.DemiBold
        color: Theme.text
    }

    // Controls for the clip selected on the timeline.
    Flickable {
        anchors.fill: parent
        anchors.topMargin: header.height + 8
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        visible: panel.showLook
        contentHeight: lookColumn.implicitHeight + 16
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        ScrollBar.vertical: ScrollBar {}

        Column {
            id: lookColumn
            width: parent.width
            spacing: 5

            readonly property bool visual: panel.look.kind === "video" || panel.look.kind === "text" || panel.look.kind === "image"
            readonly property var percent: value => Math.round(value * 100) + "%"
            readonly property var seconds: value => value.toFixed(2) + " s"
            readonly property real fadeLimit: Math.min(5, panel.look.clipSeconds || 5)

            Text {
                visible: panel.timeline.selectedCount > 1
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("%1 clips selected. These controls change the one you clicked last.").arg(panel.timeline.selectedCount)
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.cyan
            }
            SectionTitle {
                visible: panel.look.kind === "text"
                topPadding: 0
                text: qsTr("Text")
            }
            TextField {
                objectName: "textContent"
                visible: panel.look.kind === "text"
                width: parent.width
                text: panel.look.text || ""
                color: Theme.text
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                background: Rectangle {
                    color: Theme.raised
                    radius: 4
                    border.width: parent.activeFocus ? 1 : 0
                    border.color: Theme.cyan
                }
                onTextEdited: panel.timeline.setSelectedProperty("text", text)
            }
            EffectSlider {
                visible: panel.look.kind === "text"
                title: qsTr("Text size")
                name: "textSize"
                from: 0.02
                to: 0.4
                resetTo: 0.08
                format: lookColumn.percent
            }
            Row {
                visible: panel.look.kind === "text"
                spacing: 6
                Repeater {
                    model: ["#FFFFFF", "#000000", "#FFD400", "#1FD8FF", "#F02BE6", "#FF4D4D", "#3DDC84"]
                    Rectangle {
                        required property string modelData
                        width: 22
                        height: 22
                        radius: 4
                        color: modelData
                        border.width: panel.look.textColor === modelData ? 2 : 1
                        border.color: panel.look.textColor === modelData ? Theme.cyan : Theme.border
                        MouseArea {
                            anchors.fill: parent
                            onClicked: panel.timeline.setSelectedProperty("textColor", parent.modelData)
                        }
                    }
                }
            }
            // Captions made from speech can light up each word as it is spoken.
            IconButton {
                objectName: "textHighlight"
                visible: panel.look.kind === "text" && panel.look.textHasWords === true
                label: panel.look.textHighlight === true ? qsTr("Highlight spoken word: on") : qsTr("Highlight spoken word: off")
                tip: qsTr("Shows each word in the highlight colour while it is spoken.")
                implicitHeight: 28
                onClicked: panel.timeline.setSelectedProperty("textHighlight", panel.look.textHighlight !== true)
            }
            Row {
                visible: panel.look.kind === "text" && panel.look.textHasWords === true && panel.look.textHighlight === true
                spacing: 6
                Repeater {
                    model: ["#FFD400", "#1FD8FF", "#F02BE6", "#3DDC84", "#FF4D4D", "#FFFFFF"]
                    Rectangle {
                        required property string modelData
                        objectName: "highlightColor_" + modelData
                        width: 22
                        height: 22
                        radius: 11
                        color: modelData
                        border.width: panel.look.textHighlightColor === modelData ? 2 : 1
                        border.color: panel.look.textHighlightColor === modelData ? Theme.cyan : Theme.border
                        MouseArea {
                            anchors.fill: parent
                            onClicked: panel.timeline.setSelectedProperty("textHighlightColor", parent.modelData)
                        }
                    }
                }
            }
            Text {
                visible: panel.look.kind === "text" && panel.look.textHasWords === true && panel.look.textHighlight === true && panel.look.textWordsMatch !== true
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("The text no longer has one word for each spoken word, so nothing is highlighted. Keep the same number of words to fix a spelling.")
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.textDim
            }

            IconButton {
                objectName: "relinkClip"
                visible: panel.look.offline === true
                label: qsTr("Find missing file…")
                tip: qsTr("This clip's file has moved. Point Vidz at its new location.")
                onClicked: panel.relinkRequested()
            }

            SectionTitle {
                visible: panel.look.hasAudio === true || panel.look.kind === "audio"
                topPadding: 0
                text: qsTr("Captions")
            }
            IconButton {
                objectName: "generateCaptions"
                visible: panel.look.hasAudio === true || panel.look.kind === "audio"
                enabled: panel.timeline.captionState !== "running"
                label: qsTr("Generate captions")
                tip: qsTr("Adds each short line of speech in this clip as a text clip. The first time, WhisperX listens to the whole file, which takes a minute or so; its words are kept for the transcript and next time.")
                onClicked: panel.timeline.generateCaptions()
            }
            ProgressBar {
                objectName: "captionProgress"
                visible: panel.timeline.captionState === "running"
                width: parent.width
                value: panel.timeline.captionProgress
            }
            Text {
                visible: panel.timeline.captionState !== "idle"
                width: parent.width
                wrapMode: Text.Wrap
                text: panel.timeline.captionState === "failed" ? panel.timeline.captionError
                    : qsTr("%1 (%2%)").arg(panel.timeline.captionStatus).arg(Math.round(panel.timeline.captionProgress * 100))
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall
                color: panel.timeline.captionState === "failed" ? Theme.danger : Theme.textDim
            }
            IconButton {
                visible: panel.timeline.captionState === "running"
                label: qsTr("Cancel")
                onClicked: panel.timeline.cancelCaptions()
            }

            // Beats: find them in the clip's sound, then cut other clips on them.
            SectionTitle { visible: panel.look.canFindBeats === true; topPadding: 0; text: qsTr("Beats") }
            Flow {
                visible: panel.look.canFindBeats === true
                width: lookColumn.width
                spacing: 4
                IconButton {
                    objectName: "findBeats"
                    enabled: panel.look.beatState === "none"
                    label: panel.look.hasBeats === true ? qsTr("Find beats again") : qsTr("Find beats")
                    tip: qsTr("Listens to this clip's sound for its beat. Marks appear on the clip, and moves, trims and the playhead snap to them.")
                    implicitHeight: 28
                    onClicked: panel.timeline.findBeats()
                }
                IconButton {
                    objectName: "clearBeats"
                    visible: panel.look.hasBeats === true
                    label: qsTr("Remove beats")
                    implicitHeight: 28
                    onClicked: panel.timeline.clearBeats()
                }
            }
            Text {
                visible: panel.look.canFindBeats === true && (panel.look.beatState !== "none" || panel.look.hasBeats === true)
                width: parent.width
                wrapMode: Text.Wrap
                text: panel.look.beatState === "waiting" ? qsTr("Waiting for another clip to finish…")
                    : panel.look.beatState === "processing" ? qsTr("Finding beats %1%").arg(Math.round((panel.look.beatProgress || 0) * 100))
                    : qsTr("%1 BPM · %2 beats").arg(Math.round(panel.look.tempo || 0)).arg(panel.look.beatCount || 0)
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.textDim
            }
            Text {
                visible: panel.look.hasBeats === true
                width: parent.width
                wrapMode: Text.Wrap
                text: (panel.look.beatCutTargets || 0) > 0 ? qsTr("Cut the other selected clips on the beat:")
                                                           : qsTr("Cut the video over this clip on the beat:")
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.textDim
            }
            Flow {
                visible: panel.look.hasBeats === true
                width: lookColumn.width
                spacing: 4
                Repeater {
                    model: [1, 2, 4]
                    IconButton {
                        required property int modelData
                        objectName: "cutToBeats" + modelData
                        label: modelData === 1 ? qsTr("Every beat") : qsTr("Every %1 beats").arg(modelData)
                        tip: qsTr("Cuts at every chosen beat from the first beat of this clip. Select clips along with this one to cut only those.")
                        implicitHeight: 28
                        onClicked: panel.timeline.cutToBeats(modelData)
                    }
                }
            }

            SectionTitle { visible: panel.look.kind === "video"; topPadding: 0; text: qsTr("Smooth editing") }
            IconButton {
                objectName: "makeEditingCopy"
                visible: panel.look.kind === "video" && panel.look.copyState !== "ready"
                enabled: panel.look.copyState === "none" || panel.look.copyState === "failed"
                label: qsTr("Make editing copy")
                tip: qsTr("Faster seeking and scrubbing. Exports still use your original file.")
                onClicked: panel.timeline.makeEditingCopy()
            }
            Text {
                visible: panel.look.kind === "video" && panel.look.copyState !== "none"
                width: parent.width
                wrapMode: Text.Wrap
                text: panel.look.copyState === "ready" ? qsTr("Using an editing copy.")
                    : panel.look.copyState === "failed" ? (panel.look.copyError || qsTr("The copy couldn't be made"))
                    : panel.look.copyState === "waiting" ? qsTr("Waiting for another clip to finish…")
                    : qsTr("Preparing %1%").arg(Math.round((panel.look.copyProgress || 0) * 100))
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: panel.look.copyState === "failed" ? Theme.danger : Theme.textDim
            }

            // Background removal
            SectionTitle { visible: panel.look.kind === "video"; text: qsTr("Background") }
            IconButton {
                objectName: "removeBackground"
                visible: panel.look.kind === "video"
                label: qsTr("Remove background")
                tip: qsTr("Cut out people automatically, with no green screen")
                highlighted: panel.look.removeBackground === true
                onClicked: panel.timeline.setSelectedProperty("removeBackground", panel.look.removeBackground !== true)
            }
            Column {
                visible: panel.look.kind === "video" && panel.look.removeBackground === true
                width: parent.width
                spacing: 5

                Text {
                    width: parent.width
                    wrapMode: Text.Wrap
                    text: {
                        const state = panel.look.maskState;
                        if (state === "waiting") return qsTr("Waiting for another clip to finish…");
                        if (state === "processing") {
                            const percent = Math.round((panel.look.maskProgress || 0) * 100);
                            const left = Math.ceil(panel.look.maskSecondsLeft || 0);
                            return left > 0 ? qsTr("Processing %1% · about %2 s left").arg(percent).arg(left) : qsTr("Processing %1%").arg(percent);
                        }
                        if (state === "failed") return panel.look.maskError || qsTr("Processing failed");
                        return qsTr("Ready. Works best on people.");
                    }
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    color: panel.look.maskState === "failed" ? Theme.danger : Theme.textDim
                }
                Rectangle {
                    visible: panel.look.maskState === "processing"
                    width: parent.width
                    height: 4
                    radius: 2
                    color: Theme.raised
                    Rectangle {
                        width: parent.width * (panel.look.maskProgress || 0)
                        height: parent.height
                        radius: 2
                        color: Theme.cyan
                    }
                }
                EffectSlider { title: qsTr("Tighten edges"); name: "edgeTighten"; format: lookColumn.percent }
                Text {
                    text: qsTr("Fill behind subject")
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    color: Theme.textDim
                }
                Row {
                    spacing: 6
                    Repeater {
                        // Empty means none, so that lower tracks show through.
                        model: ["", "#000000", "#FFFFFF", "#00B140", "#1FD8FF", "#F02BE6"]
                        Rectangle {
                            required property string modelData
                            width: 22
                            height: 22
                            radius: 4
                            color: modelData === "" ? "transparent" : modelData
                            border.width: (panel.look.backgroundColor || "") === modelData ? 2 : 1
                            border.color: (panel.look.backgroundColor || "") === modelData ? Theme.cyan : Theme.border
                            Text {
                                anchors.centerIn: parent
                                visible: parent.modelData === ""
                                text: "∅"
                                font.pixelSize: Theme.fontBody
                                color: Theme.textDim
                            }
                            MouseArea {
                                anchors.fill: parent
                                onClicked: panel.timeline.setSelectedProperty("backgroundColor", parent.modelData)
                            }
                        }
                    }
                }
            }

            SectionTitle { visible: lookColumn.visual; text: qsTr("Position and size") }
            IconButton {
                objectName: "fillFrame"
                visible: panel.look.kind === "video" || panel.look.kind === "image"
                label: qsTr("Fill frame")
                tip: qsTr("Zoom in until the clip covers the whole picture, cropping what doesn't fit")
                onClicked: panel.timeline.fillSelected()
            }
            EffectSlider { visible: lookColumn.visual; animatable: true; title: qsTr("Horizontal"); name: "x"; from: -1; to: 1; format: lookColumn.percent }
            EffectSlider { visible: lookColumn.visual; animatable: true; title: qsTr("Vertical"); name: "y"; from: -1; to: 1; format: lookColumn.percent }
            EffectSlider { visible: lookColumn.visual; animatable: true; title: qsTr("Scale"); name: "scale"; from: 0.05; to: 8; resetTo: 1; format: lookColumn.percent }
            EffectSlider { visible: lookColumn.visual; animatable: true; title: qsTr("Rotation"); name: "rotation"; from: -180; to: 180; format: value => Math.round(value) + "°" }
            EffectSlider { visible: lookColumn.visual; animatable: true; title: qsTr("Opacity"); name: "opacity"; resetTo: 1; format: lookColumn.percent }
            SectionTitle { visible: panel.look.canChangeSpeed === true; text: qsTr("Speed") }
            EffectSlider {
                visible: panel.look.canChangeSpeed === true
                animatable: true
                title: qsTr("Speed")
                name: "speed"
                from: -2
                to: 2
                resetTo: 1
                toSlider: value => Math.log(value) / Math.LN2
                fromSlider: position => Math.pow(2, position)
                format: value => qsTr("%1×").arg(value.toFixed(2))
            }
            Flow {
                visible: panel.look.canChangeSpeed === true
                width: lookColumn.width
                spacing: 4
                IconButton {
                    objectName: "slowMotion"
                    label: qsTr("Slow motion ½×")
                    tip: qsTr("Play at half speed. The clip gets twice as long and its sound keeps its pitch.")
                    implicitHeight: 28
                    highlighted: Math.abs((panel.look.speed || 1) - 0.5) < 0.001
                    onClicked: panel.timeline.setSelectedProperty("speed", 0.5)
                }
                IconButton {
                    objectName: "normalSpeed"
                    label: qsTr("Normal 1×")
                    tip: qsTr("Play at the clip's own speed")
                    implicitHeight: 28
                    highlighted: Math.abs((panel.look.speed || 1) - 1) < 0.001
                    onClicked: panel.timeline.setSelectedProperty("speed", 1)
                }
            }
            // Moves between keyframes, and sets how the motion from a keyframe eases.
            Flow {
                readonly property bool hasKeyframes: (panel.look.keyframeFrames || []).length > 0
                visible: (lookColumn.visual || panel.look.canChangeSpeed === true) && hasKeyframes
                width: lookColumn.width
                spacing: 4
                IconButton {
                    objectName: "previousKeyframe"
                    glyph: Theme.iconPrevious
                    tip: qsTr("Go to the previous keyframe")
                    implicitHeight: 28
                    enabled: panel.look.hasPreviousKeyframe === true
                    onClicked: {
                        const frame = panel.timeline.adjacentKeyframe(false);
                        if (frame >= 0) panel.seekRequested(frame);
                    }
                }
                IconButton {
                    objectName: "nextKeyframe"
                    glyph: Theme.iconNext
                    tip: qsTr("Go to the next keyframe")
                    implicitHeight: 28
                    enabled: panel.look.hasNextKeyframe === true
                    onClicked: {
                        const frame = panel.timeline.adjacentKeyframe(true);
                        if (frame >= 0) panel.seekRequested(frame);
                    }
                }
                Repeater {
                    model: [{ id: "linear", label: qsTr("Linear") }, { id: "ease", label: qsTr("Ease in/out") }]
                    IconButton {
                        required property var modelData
                        objectName: "easing_" + modelData.id
                        label: modelData.label
                        tip: modelData.id === "linear" ? qsTr("Move at a steady speed from the keyframe at or before the playhead")
                                                       : qsTr("Start and stop gently from the keyframe at or before the playhead")
                        implicitHeight: 28
                        enabled: (panel.look.easing || "") !== ""
                        highlighted: panel.look.easing === modelData.id
                        onClicked: panel.timeline.setKeyframeEasing(modelData.id)
                    }
                }
            }
            Text {
                visible: lookColumn.visual
                text: qsTr("Blend with tracks below")
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: Theme.textDim
            }
            Flow {
                visible: lookColumn.visual
                width: lookColumn.width
                spacing: 4
                Repeater {
                    model: panel.timeline.blendCatalogue()
                    IconButton {
                        required property var modelData
                        objectName: "blend_" + modelData.id
                        label: modelData.label
                        tip: modelData.id === "normal" ? qsTr("Cover the tracks below") : qsTr("%1 the picture with the tracks below").arg(modelData.label)
                        implicitHeight: 28
                        highlighted: (panel.look.blend || "normal") === modelData.id
                        onClicked: panel.timeline.setSelectedProperty("blend", modelData.id)
                    }
                }
            }

            SectionTitle { visible: panel.look.kind === "video"; text: qsTr("Colour") }
            EffectSlider { visible: panel.look.kind === "video"; title: qsTr("Brightness"); name: "brightness"; from: -0.5; to: 0.5 }
            EffectSlider { visible: panel.look.kind === "video"; title: qsTr("Contrast"); name: "contrast"; from: 0.5; to: 1.5; resetTo: 1 }
            EffectSlider { visible: panel.look.kind === "video"; title: qsTr("Saturation"); name: "saturation"; to: 2; resetTo: 1 }
            EffectSlider { visible: panel.look.kind === "video"; title: qsTr("Warmth"); name: "temperature"; from: -1; to: 1 }

            SectionTitle { text: qsTr("Transitions") }
            EffectSlider { title: qsTr("Fade in"); name: "fadeIn"; to: lookColumn.fadeLimit; format: lookColumn.seconds }
            EffectSlider { title: qsTr("Fade out"); name: "fadeOut"; to: lookColumn.fadeLimit; format: lookColumn.seconds }
            EffectSlider {
                visible: lookColumn.visual && panel.look.canDissolve === true
                title: qsTr("Transition from previous clip")
                name: "dissolveIn"
                to: lookColumn.fadeLimit
                format: lookColumn.seconds
            }
            Flow {
                visible: lookColumn.visual && panel.look.canDissolve === true
                width: lookColumn.width
                spacing: 4
                Repeater {
                    model: panel.timeline.transitionCatalogue()
                    IconButton {
                        required property var modelData
                        objectName: "transition_" + modelData.id
                        label: modelData.label
                        tip: qsTr("%1 transition. It plays for the length set above.").arg(modelData.label)
                        implicitHeight: 28
                        highlighted: (panel.look.transition || "dissolve") === modelData.id
                        onClicked: panel.timeline.setSelectedProperty("transition", modelData.id)
                    }
                }
            }

            SectionTitle { visible: panel.look.hasAudio === true; text: qsTr("Sound") }
            EffectSlider { visible: panel.look.hasAudio === true; title: qsTr("Volume"); name: "volume"; to: 2; resetTo: 1; format: lookColumn.percent }

            // Enhance voice: a cleaned copy of the clip's sound, made in the background and
            // played in its place, lined up sample for sample. The original file is untouched.
            SectionTitle { visible: panel.look.canEnhance === true; text: qsTr("Enhance voice") }
            Text {
                visible: panel.look.canEnhance === true && panel.timeline.soundPresets.length === 0
                width: parent.width
                wrapMode: Text.Wrap
                text: panel.timeline.soundPresetError !== "" ? panel.timeline.soundPresetError : qsTr("Loading presets…")
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall + 1
                color: panel.timeline.soundPresetError !== "" ? Theme.danger : Theme.textDim
            }
            Flow {
                visible: panel.look.canEnhance === true && panel.timeline.soundPresets.length > 0
                width: lookColumn.width
                spacing: 4
                IconButton {
                    objectName: "enhance_off"
                    label: qsTr("Off")
                    tip: qsTr("Play the clip's own sound.")
                    implicitHeight: 28
                    highlighted: (panel.look.enhance || "") === ""
                    onClicked: panel.timeline.setSelectedProperty("enhance", "")
                }
                Repeater {
                    model: panel.timeline.soundPresets
                    IconButton {
                        required property var modelData
                        objectName: "enhance_" + modelData.name
                        label: modelData.name
                        tip: modelData.builtIn ? qsTr("Cleans the sound with the %1 preset. The first time takes a little while; the result is kept.").arg(modelData.name)
                                               : qsTr("Your saved preset %1.").arg(modelData.name)
                        implicitHeight: 28
                        highlighted: panel.look.enhance === modelData.name
                        onClicked: panel.timeline.setSelectedProperty("enhance", modelData.name)
                    }
                }
            }
            Column {
                visible: panel.look.canEnhance === true && (panel.look.enhance || "") !== ""
                width: parent.width
                spacing: 5

                Text {
                    objectName: "enhanceStatus"
                    width: parent.width
                    wrapMode: Text.Wrap
                    text: {
                        const state = panel.look.enhanceState;
                        if (state === "missing") return qsTr("This preset no longer exists. Choose another.");
                        if (state === "waiting") return qsTr("Waiting for another clip to finish…");
                        if (state === "processing") {
                            const percent = Math.round((panel.look.enhanceProgress || 0) * 100);
                            const left = Math.ceil(panel.look.enhanceSecondsLeft || 0);
                            return left > 0 ? qsTr("Cleaning %1% · about %2 s left").arg(percent).arg(left) : qsTr("Cleaning %1%").arg(percent);
                        }
                        if (state === "failed") return panel.look.enhanceError || qsTr("Cleaning failed. Click the preset to try again.");
                        return qsTr("Ready. Playing the cleaned sound.");
                    }
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    color: panel.look.enhanceState === "failed" || panel.look.enhanceState === "missing" ? Theme.danger : Theme.textDim
                }
                Rectangle {
                    visible: panel.look.enhanceState === "processing"
                    width: parent.width
                    height: 4
                    radius: 2
                    color: Theme.raised
                    Rectangle {
                        width: parent.width * (panel.look.enhanceProgress || 0)
                        height: parent.height
                        radius: 2
                        color: Theme.cyan
                    }
                }
                IconButton {
                    objectName: "hearOriginal"
                    label: panel.timeline.hearOriginal ? qsTr("Hearing the original") : qsTr("Hear original")
                    tip: qsTr("Compare: plays the original sound of every enhanced clip, at the same loudness. Exports always use the cleaned sound.")
                    implicitHeight: 28
                    highlighted: panel.timeline.hearOriginal
                    onClicked: panel.timeline.hearOriginal = !panel.timeline.hearOriginal
                }
                EffectSlider { title: qsTr("Strength"); name: "enhanceStrength"; resetTo: 1; format: lookColumn.percent }
                EffectSlider {
                    title: qsTr("Noise removal")
                    name: "enhanceNoise"
                    format: value => value <= 0.005 ? qsTr("Off") : value >= 0.995 ? qsTr("Full") : Math.round(value * 100) + "%"
                }
                EffectSlider { title: qsTr("Clarity"); name: "enhanceClarity"; from: -6; to: 6; format: value => (value > 0 ? "+" : "") + value.toFixed(1) + " dB" }
                EffectSlider { title: qsTr("Warmth", "sound: low frequencies"); name: "enhanceWarmth"; from: -6; to: 6; format: value => (value > 0 ? "+" : "") + value.toFixed(1) + " dB" }
                Text {
                    width: parent.width
                    wrapMode: Text.Wrap
                    text: qsTr("Noise removal, clarity and warmth make a new cleaned sound when you let go. Strength changes at once.")
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall
                    color: Theme.textDim
                }
                Row {
                    visible: panel.look.enhanceAdjusted === true && panel.look.enhanceState !== "missing"
                    width: parent.width
                    spacing: 4
                    TextField {
                        id: presetName
                        objectName: "soundPresetName"
                        width: parent.width - savePreset.width - 4
                        height: 28
                        placeholderText: qsTr("Preset name")
                        color: Theme.text
                        font.family: Theme.font
                        font.pixelSize: Theme.fontBody
                        background: Rectangle {
                            color: Theme.raised
                            radius: 4
                            border.width: parent.activeFocus ? 1 : 0
                            border.color: Theme.cyan
                        }
                        onAccepted: savePreset.clicked()
                    }
                    IconButton {
                        id: savePreset
                        objectName: "saveSoundPreset"
                        label: qsTr("Save preset")
                        tip: qsTr("Keeps these settings as a preset of your own, for any clip.")
                        implicitHeight: 28
                        enabled: presetName.text.trim() !== ""
                        onClicked: {
                            const error = panel.timeline.saveSoundPreset(presetName.text);
                            presetError.text = error;
                            if (error === "") presetName.text = "";
                        }
                    }
                }
                Text {
                    id: presetError
                    visible: text !== ""
                    width: parent.width
                    wrapMode: Text.Wrap
                    font.family: Theme.font
                    font.pixelSize: Theme.fontSmall + 1
                    color: Theme.danger
                }
            }

            SectionTitle { visible: lookColumn.visual; text: qsTr("Effects") }
            Flow {
                visible: lookColumn.visual
                width: lookColumn.width
                spacing: 4
                Repeater {
                    model: panel.timeline.effectCatalogue()
                    IconButton {
                        required property var modelData
                        objectName: "addEffect_" + modelData.id
                        label: "+ " + modelData.label
                        tip: qsTr("Add %1 to this clip").arg(modelData.label.toLowerCase())
                        implicitHeight: 28
                        onClicked: panel.timeline.addEffect(modelData.id)
                    }
                }
            }
            Repeater {
                model: lookColumn.visual ? (panel.look.fx || []) : []

                Column {
                    id: card
                    required property var modelData
                    required property int index
                    width: lookColumn.width
                    spacing: 0

                    Item {
                        width: parent.width
                        height: 28
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: card.modelData.label
                            font.family: Theme.font
                            font.pixelSize: Theme.fontBody
                            font.weight: Font.DemiBold
                            color: Theme.cyan
                        }
                        Row {
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            IconButton {
                                objectName: "effectUp_" + card.index
                                label: "Up"
                                tip: qsTr("Apply this effect earlier")
                                implicitHeight: 24
                                enabled: card.index > 0
                                onClicked: panel.timeline.moveEffect(card.index, -1)
                            }
                            IconButton {
                                objectName: "effectDown_" + card.index
                                label: qsTr("Down")
                                tip: qsTr("Apply this effect later")
                                implicitHeight: 24
                                enabled: card.index < (panel.look.fx || []).length - 1
                                onClicked: panel.timeline.moveEffect(card.index, 1)
                            }
                            IconButton {
                                objectName: "effectRemove_" + card.index
                                label: qsTr("Remove")
                                tip: qsTr("Take this effect off the clip")
                                implicitHeight: 24
                                onClicked: panel.timeline.removeEffect(card.index)
                            }
                        }
                    }
                    Repeater {
                        model: card.modelData.params

                        Column {
                            id: param
                            required property var modelData
                            width: card.width
                            Item {
                                width: parent.width
                                height: 16
                                Text {
                                    text: param.modelData.label
                                    font.family: Theme.font
                                    font.pixelSize: Theme.fontSmall + 1
                                    color: Theme.textDim
                                }
                                Text {
                                    anchors.right: parent.right
                                    text: (param.modelData.value * (param.modelData.max <= 0.2 ? 100 : 1)).toFixed(param.modelData.max <= 4 && param.modelData.max > 0.2 ? 2 : 1)
                                    font.family: Theme.font
                                    font.pixelSize: Theme.fontSmall + 1
                                    color: Theme.text
                                }
                            }
                            Slider {
                                id: fxControl
                                objectName: "fx_" + card.index + "_" + param.modelData.name
                                width: parent.width
                                height: 20
                                padding: 0
                                from: param.modelData.min
                                to: param.modelData.max
                                value: param.modelData.value
                                focusPolicy: Qt.NoFocus
                                onPressedChanged: {
                                    if (pressed) panel.timeline.beginEffectEdit();
                                    else panel.timeline.endEffectEdit();
                                }
                                onMoved: panel.timeline.setEffectParam(card.index, param.modelData.name, value)

                                background: Rectangle {
                                    y: fxControl.availableHeight / 2 - height / 2
                                    width: fxControl.availableWidth
                                    height: 3
                                    radius: 2
                                    color: Theme.raised
                                    Rectangle {
                                        width: fxControl.visualPosition * parent.width
                                        height: parent.height
                                        radius: 2
                                        color: Theme.cyan
                                    }
                                }
                                handle: Rectangle {
                                    x: fxControl.visualPosition * (fxControl.availableWidth - width)
                                    y: fxControl.availableHeight / 2 - height / 2
                                    width: 12
                                    height: 12
                                    radius: 6
                                    color: fxControl.pressed ? Theme.cyan : Theme.text
                                }
                            }
                        }
                    }
                }
            }

            Item { width: 1; height: 4 }
            IconButton {
                label: qsTr("Reset effects")
                tip: qsTr("Put this clip's effects back to their defaults")
                onClicked: panel.timeline.resetSelectedLook()
            }
        }
    }

    Flickable {
        anchors.fill: parent
        anchors.topMargin: header.height + 12
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        visible: !panel.showLook
        contentHeight: details.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        Column {
            id: details
            width: parent.width
            spacing: 10
            visible: panel.clip.name !== undefined

            Text {
                width: parent.width
                text: panel.clip.name || ""
                wrapMode: Text.Wrap
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                font.weight: Font.DemiBold
                color: Theme.text
            }
            Text {
                visible: (panel.clip.error || "").length > 0
                width: parent.width
                text: panel.clip.error || ""
                wrapMode: Text.Wrap
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                color: Theme.danger
            }
            Repeater {
                model: panel.rows

                Item {
                    required property var modelData
                    width: details.width
                    height: 18

                    Text {
                        anchors.left: parent.left
                        text: parent.modelData[0]
                        font.family: Theme.font
                        font.pixelSize: Theme.fontSmall + 1
                        color: Theme.textDim
                    }
                    Text {
                        anchors.right: parent.right
                        text: parent.modelData[1]
                        font.family: Theme.font
                        font.pixelSize: Theme.fontSmall + 1
                        color: Theme.text
                    }
                }
            }
            Text {
                width: parent.width
                topPadding: 6
                text: panel.clip.path || ""
                wrapMode: Text.WrapAnywhere
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall
                color: Theme.textDisabled
            }
        }
    }

    Text {
        anchors.centerIn: parent
        visible: !panel.showLook && panel.clip.name === undefined
        text: qsTr("Nothing selected")
        font.family: Theme.font
        font.pixelSize: Theme.fontBody
        color: Theme.textDisabled
    }
}
