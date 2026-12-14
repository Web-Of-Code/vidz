import QtQuick
import QtQuick.Controls.Basic

// The words heard on the timeline, to edit the video by its text: deleting words cuts
// their time from every track.
Rectangle {
    id: panel

    required property TimelineModel timeline
    required property Player player
    property bool timelineMode: false
    property var tabs: []
    signal tabRequested(int index)
    signal seekRequested(int frame)

    // Read once per change, since the list is built anew each time it is read.
    readonly property var words: timeline.transcriptWords
    readonly property bool running: timeline.captionState === "running"
    // The selected words, as a range of places in words; -1 when none.
    property int anchorIndex: -1
    property int selectionStart: -1
    property int selectionEnd: -1
    readonly property bool hasSelection: selectionStart >= 0
    readonly property int litIndex: {
        words;
        return timelineMode ? timeline.transcriptWordAt(Math.round(player.position * timeline.fps)) : -1;
    }

    function select(from, to) {
        selectionStart = Math.min(from, to);
        selectionEnd = Math.max(from, to);
    }
    function clearSelection() {
        anchorIndex = -1;
        selectionStart = -1;
        selectionEnd = -1;
    }
    function deleteSelection() {
        if (!hasSelection) return;
        const places = [];
        for (let i = selectionStart; i <= selectionEnd; ++i) places.push(i);
        clearSelection();
        timeline.removeTranscriptWords(places);
    }

    color: Theme.panel
    radius: Theme.radius
    clip: true

    onWordsChanged: clearSelection()
    // During playback the word being heard stays in view.
    onLitIndexChanged: {
        if (litIndex < 0 || !player.playing) return;
        const item = wordRepeater.itemAt(litIndex);
        if (!item) return;
        if (item.y < view.contentY || item.y + item.height > view.contentY + view.height) {
            view.contentY = Math.max(0, Math.min(item.y - view.height / 3, view.contentHeight - view.height));
        }
    }

    Connections {
        target: panel.timeline
        // Choosing clips on the timeline takes Delete back for them.
        function onSelectionChanged() { panel.clearSelection(); }
    }

    PanelHeader {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        title: qsTr("Transcript")
        tabs: panel.tabs
        currentTab: 1
        onTabClicked: index => panel.tabRequested(index)
    }

    Column {
        id: tools
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 10
        spacing: 8

        Row {
            spacing: 6
            visible: panel.timeline.transcriptMissing > 0 || panel.running

            IconButton {
                objectName: "transcribeAll"
                visible: !panel.running
                label: qsTr("Transcribe")
                tip: qsTr("Finds the words in every clip with sound using WhisperX. This takes a minute or so per file, and the words are kept for next time.")
                implicitHeight: 28
                onClicked: panel.timeline.transcribeAll()
            }
            IconButton {
                visible: panel.running
                label: qsTr("Cancel")
                implicitHeight: 28
                onClicked: panel.timeline.cancelCaptions()
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: !panel.running
                text: qsTr("Files without a transcript: %1").arg(panel.timeline.transcriptMissing)
                font.family: Theme.font
                font.pixelSize: Theme.fontSmall
                color: Theme.textDim
            }
        }
        ProgressBar {
            objectName: "transcriptProgress"
            visible: panel.running
            width: parent.width
            value: panel.timeline.captionProgress
        }
        Text {
            visible: panel.running || panel.timeline.captionState === "failed"
            width: parent.width
            wrapMode: Text.Wrap
            text: panel.timeline.captionState === "failed" ? panel.timeline.captionError
                : qsTr("%1 (%2%)").arg(panel.timeline.captionStatus).arg(Math.round(panel.timeline.captionProgress * 100))
                  + (panel.timeline.transcriptQueued > 1 ? "  ·  " + qsTr("Files waiting: %1").arg(panel.timeline.transcriptQueued - 1) : "")
            font.family: Theme.font
            font.pixelSize: Theme.fontSmall
            color: panel.timeline.captionState === "failed" ? Theme.danger : Theme.textDim
        }
        Flow {
            width: parent.width
            spacing: 6
            visible: panel.words.length > 0

            IconButton {
                objectName: "removeFillers"
                label: qsTr("Remove filler words (%1)").arg(panel.timeline.transcriptFillers)
                tip: qsTr("Cuts every um, uh, erm, er, ah, hmm, mhm and euh from the video.")
                enabled: panel.timeline.transcriptFillers > 0
                implicitHeight: 28
                onClicked: panel.timeline.removeFillerWords()
            }
            IconButton {
                objectName: "shortenPauses"
                label: qsTr("Shorten pauses (%1)").arg(panel.timeline.transcriptPauses)
                tip: qsTr("Shortens every pause between words longer than 0.75 seconds to 0.25 seconds, including at the start and end of clips.")
                enabled: panel.timeline.transcriptPauses > 0
                implicitHeight: 28
                onClicked: panel.timeline.shortenPauses()
            }
        }
    }

    Flickable {
        id: view
        objectName: "transcriptView"
        anchors.top: tools.bottom
        anchors.bottom: hint.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 10
        clip: true
        contentWidth: width
        contentHeight: flow.height
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        Flow {
            id: flow
            width: view.width - 12
            spacing: 2

            Repeater {
                id: wordRepeater
                model: panel.words

                Rectangle {
                    id: word
                    required property var modelData
                    required property int index
                    readonly property bool selected: panel.hasSelection && index >= panel.selectionStart && index <= panel.selectionEnd
                    readonly property bool lit: index === panel.litIndex

                    objectName: "transcriptWord_" + index
                    width: wordText.implicitWidth + 6
                    height: wordText.implicitHeight + 4
                    radius: 3
                    color: selected ? "#552B7BFF" : lit ? Theme.raised : "transparent"
                    border.width: lit ? 1 : 0
                    border.color: Theme.cyan

                    Text {
                        id: wordText
                        anchors.centerIn: parent
                        text: word.modelData.text
                        font.family: Theme.font
                        font.pixelSize: Theme.fontBody
                        font.italic: word.modelData.filler
                        color: word.lit ? Theme.cyan : word.modelData.filler ? Theme.textDim : Theme.text
                    }
                }
            }
        }

        // Click to go to a word, shift-click or drag to select several.
        MouseArea {
            width: flow.width
            height: Math.max(flow.height, view.height)
            preventStealing: true
            cursorShape: Qt.IBeamCursor

            function placeAt(x, y) {
                const item = flow.childAt(x, y);
                return item && item.objectName.startsWith("transcriptWord_") ? item.index : -1;
            }
            onPressed: mouse => {
                const place = placeAt(mouse.x, mouse.y);
                if (place < 0) {
                    panel.clearSelection();
                    return;
                }
                if ((mouse.modifiers & Qt.ShiftModifier) && panel.anchorIndex >= 0) {
                    panel.select(panel.anchorIndex, place);
                } else {
                    panel.anchorIndex = place;
                    panel.select(place, place);
                    panel.seekRequested(panel.words[place].start);
                }
            }
            onPositionChanged: mouse => {
                if (!pressed || panel.anchorIndex < 0) return;
                const place = placeAt(mouse.x, mouse.y);
                if (place >= 0) panel.select(panel.anchorIndex, place);
                // Dragging past the edge scrolls.
                const y = mouse.y - view.contentY;
                if (y < 0) view.contentY = Math.max(0, view.contentY - 12);
                else if (y > view.height) view.contentY = Math.min(view.contentHeight - view.height, view.contentY + 12);
            }
        }
    }

    Text {
        anchors.centerIn: view
        width: view.width - 20
        visible: panel.words.length === 0 && !panel.running
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: panel.timeline.transcriptMissing > 0 ? qsTr("Transcribe the clips to see their words here.")
            : panel.timeline.lengthFrames > 0 ? qsTr("No words are heard in the clips on the timeline.")
            : qsTr("Put clips with speech on the timeline, then transcribe them to edit the video by its words.")
        font.family: Theme.font
        font.pixelSize: Theme.fontBody
        color: Theme.textDim
    }

    Text {
        id: hint
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 10
        wrapMode: Text.Wrap
        text: qsTr("Click a word to go there. Shift-click or drag to select words, then press Delete to cut them from every track.")
        font.family: Theme.font
        font.pixelSize: Theme.fontSmall
        color: Theme.textDisabled
    }
}
