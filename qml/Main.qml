import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Dialogs

ApplicationWindow {
    id: window

    required property MediaBinModel mediaBin
    required property MediaBinModel overlayLibrary
    required property Player player
    required property TimelineModel timeline
    required property ExportController exporter
    required property LanguageManager languages
    property int selectedIndex: -1
    // The Media panel's second tab shows the overlay library, with its own selection.
    property bool libraryMode: false
    property int libraryIndex: -1
    property bool timelineMode: false
    // The left column shows the media (0) or the transcript (1).
    property int leftTab: 0
    readonly property var leftTabs: [{ id: "media", label: qsTr("Media") }, { id: "transcript", label: qsTr("Transcript") }]
    property bool closeConfirmed: false
    // What to do once the unsaved-changes question has been answered.
    property var afterUnsavedCheck: null
    // Reading revision re-evaluates this whenever a clip finishes importing.
    readonly property var selectedClip: {
        mediaBin.revision;
        overlayLibrary.revision;
        if (libraryMode) return libraryIndex >= 0 ? overlayLibrary.get(libraryIndex) : ({});
        return selectedIndex >= 0 ? mediaBin.get(selectedIndex) : ({});
    }

    width: 1440
    height: 860
    minimumWidth: 960
    minimumHeight: 600
    // Shown from C++, once Qt has been given the right GPU.
    visible: false
    title: timeline.projectName + (timeline.dirty ? " • " : " - ") + "Vidz"
    color: Theme.background

    property string loadedPath: ""

    function loadSelectedSource() {
        const clip = selectedClip;
        const path = clip.path && !clip.loading && !clip.error && clip.resolution ? clip.path : "";
        if (path === loadedPath && player.loaded && !player.showingTimeline) return;
        loadedPath = path;
        if (path) player.open(path);
        else player.close();
    }
    function showSource() {
        timelineMode = false;
        loadedPath = "";
        loadSelectedSource();
    }
    function showTimeline() {
        timelineMode = true;
        loadedPath = "";
        player.showTimeline(timeline);
    }
    function playheadFrame() {
        return Math.round(player.position * timeline.fps);
    }
    function openExport() {
        if (timeline.lengthFrames === 0) return;
        player.pause();
        exportDialog.open();
    }
    function saveProject() {
        if (timeline.hasPath) timeline.save();
        else saveDialog.open();
    }
    // Runs the action now, or after asking what to do with unsaved work.
    function whenChangesHandled(action) {
        if (!timeline.dirty) {
            action();
            return;
        }
        afterUnsavedCheck = action;
        unsavedDialog.open();
    }

    onSelectedClipChanged: { if (!timelineMode) loadSelectedSource(); }
    onClosing: close => {
        if (timeline.dirty && !closeConfirmed) {
            close.accepted = false;
            whenChangesHandled(() => {
                closeConfirmed = true;
                window.close();
            });
        }
    }

    Connections {
        target: window.mediaBin
        function onCountChanged() {
            if (window.selectedIndex >= window.mediaBin.count) window.selectedIndex = window.mediaBin.count - 1;
            if (window.selectedIndex < 0 && window.mediaBin.count > 0) window.selectedIndex = 0;
        }
    }
    Connections {
        target: window.player
        function onPositionChanged() {
            if (window.timelineMode) window.timeline.setPlayheadHint(window.playheadFrame());
        }
    }

    FileDialog {
        id: importDialog
        title: qsTr("Import media")
        fileMode: FileDialog.OpenFiles
        nameFilters: [qsTr("Media files (%1)").arg("*.mp4 *.mov *.mkv *.avi *.webm *.m4v *.mts *.mxf *.mp3 *.wav *.m4a *.flac *.aac *.ogg *.jpg *.jpeg *.png *.webp *.bmp *.tif *.tiff"), qsTr("All files (*)")]
        onAccepted: window.mediaBin.addUrls(selectedFiles)
    }
    FileDialog {
        id: openDialog
        title: qsTr("Open project")
        fileMode: FileDialog.OpenFile
        nameFilters: [qsTr("Vidz projects (*.vidz)"), qsTr("All files (*)")]
        onAccepted: {
            if (window.timeline.open(selectedFile)) window.showTimeline();
        }
    }
    FileDialog {
        id: saveDialog
        title: qsTr("Save project")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "vidz"
        nameFilters: [qsTr("Vidz projects (*.vidz)")]
        onAccepted: {
            const saved = window.timeline.saveAs(selectedFile);
            if (saved && window.afterUnsavedCheck) {
                const action = window.afterUnsavedCheck;
                window.afterUnsavedCheck = null;
                action();
            }
        }
    }

    FileDialog {
        id: relinkDialog
        title: qsTr("Find the missing file")
        fileMode: FileDialog.OpenFile
        onAccepted: window.timeline.relinkSelected(selectedFile)
    }
    ShortcutsDialog { id: shortcutsDialog; objectName: "shortcutsDialog" }
    ExportDialog {
        id: exportDialog
        objectName: "exportDialog"
        exporter: window.exporter
        timeline: window.timeline
    }
    ChoiceDialog {
        id: unsavedDialog
        title: qsTr("Save changes to %1?").arg(window.timeline.projectName)
        message: qsTr("Your changes will be lost if you don't save them.")
        primaryText: qsTr("Save")
        secondaryText: qsTr("Don't save")
        cancelText: qsTr("Cancel")
        onPrimaryChosen: {
            if (window.timeline.hasPath) {
                if (window.timeline.save() && window.afterUnsavedCheck) {
                    const action = window.afterUnsavedCheck;
                    window.afterUnsavedCheck = null;
                    action();
                }
            } else {
                saveDialog.open();
            }
        }
        onSecondaryChosen: {
            const action = window.afterUnsavedCheck;
            window.afterUnsavedCheck = null;
            if (action) action();
        }
    }
    ChoiceDialog {
        id: recoveryDialog
        objectName: "recoveryDialog"
        title: qsTr("Recover your last edit?")
        message: qsTr("Vidz didn't close properly last time, but your work was saved automatically.")
        primaryText: qsTr("Recover")
        secondaryText: qsTr("Discard")
        visible: window.timeline.recoveryAvailable
        onPrimaryChosen: {
            window.timeline.restoreRecovery();
            window.showTimeline();
        }
        onSecondaryChosen: window.timeline.discardRecovery()
    }
    ChoiceDialog {
        id: errorDialog
        title: qsTr("Something went wrong")
        message: window.timeline.lastError
        primaryText: "OK"
    }
    Connections {
        target: window.timeline
        function onLastErrorChanged() { errorDialog.open(); }
        function onSequenceChanged() {
            // Editing shows the edit, including when the first clip arrives by keyboard.
            if (!window.timelineMode && window.timeline.lengthFrames > 0 && window.player.showingTimeline) window.timelineMode = true;
        }
    }

    Shortcut { sequence: "Ctrl+I"; onActivated: importDialog.open() }
    Shortcut { sequence: "Ctrl+E"; onActivated: window.openExport() }
    Shortcut { sequence: "F1"; onActivated: shortcutsDialog.open() }
    Shortcut { sequence: "Ctrl+N"; onActivated: window.whenChangesHandled(() => window.timeline.newProject()) }
    Shortcut { sequence: "Ctrl+O"; onActivated: window.whenChangesHandled(() => openDialog.open()) }
    Shortcut { sequence: "Ctrl+S"; onActivated: window.saveProject() }
    Shortcut { sequence: "Ctrl+Shift+S"; onActivated: saveDialog.open() }
    Shortcut { sequence: "Ctrl+Z"; onActivated: window.timeline.undo() }
    Shortcut { sequences: ["Ctrl+Y", "Ctrl+Shift+Z"]; onActivated: window.timeline.redo() }

    Shortcut { sequence: "S"; enabled: window.timelineMode; onActivated: window.timeline.splitAt(window.playheadFrame()) }
    Shortcut {
        sequence: "T"
        onActivated: {
            window.showTimeline();
            window.timeline.addText(window.playheadFrame());
        }
    }
    Shortcut { sequence: "R"; onActivated: window.timeline.ripple = !window.timeline.ripple }
    Shortcut { sequence: "N"; onActivated: window.timeline.snapping = !window.timeline.snapping }
    // Words selected in the transcript are cut first; otherwise the selected clips are removed.
    Shortcut {
        sequences: ["Delete", "Backspace"]
        onActivated: {
            if (transcriptPanel.visible && transcriptPanel.hasSelection) transcriptPanel.deleteSelection();
            else window.timeline.removeSelected(window.timeline.ripple);
        }
    }
    Shortcut {
        sequences: ["Shift+Delete", "Shift+Backspace"]
        onActivated: {
            if (transcriptPanel.visible && transcriptPanel.hasSelection) transcriptPanel.deleteSelection();
            else window.timeline.removeSelected(true);
        }
    }
    Shortcut {
        sequence: "A"
        enabled: window.selectedIndex >= 0
        onActivated: {
            window.showTimeline();
            window.timeline.addFromMediaBin(window.selectedIndex, 0, -1);
        }
    }

    Shortcut { sequence: "Space"; onActivated: window.player.togglePlay() }
    Shortcut { sequence: "K"; onActivated: window.player.pause() }
    Shortcut { sequence: "L"; onActivated: window.player.shuttleForward() }
    Shortcut { sequence: "J"; onActivated: window.player.shuttleReverse() }
    Shortcut { sequence: "Left"; autoRepeat: true; onActivated: window.player.stepFrames(-1) }
    Shortcut { sequence: "Right"; autoRepeat: true; onActivated: window.player.stepFrames(1) }
    Shortcut { sequence: "Home"; onActivated: window.player.seek(0) }
    Shortcut { sequence: "End"; onActivated: window.player.seek(window.player.duration - 1 / Math.max(1, window.player.frameRate)) }

    // Top bar
    Item {
        id: topBar
        anchors.left: parent.left
        anchors.right: parent.right
        height: 48

        Row {
            anchors.left: parent.left
            anchors.leftMargin: 14
            anchors.verticalCenter: parent.verticalCenter
            spacing: 10

            Image {
                anchors.verticalCenter: parent.verticalCenter
                source: "qrc:/qt/qml/Vidz/assets/vidz_icon.png"
                sourceSize: Qt.size(56, 56)
                width: 28
                height: 28
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "Vidz"
                font.family: Theme.font
                font.pixelSize: 17
                font.weight: Font.DemiBold
                color: Theme.text
            }
            Item { width: 8; height: 1 }
            IconButton {
                anchors.verticalCenter: parent.verticalCenter
                glyph: Theme.iconNew
                tip: qsTr("New project (Ctrl+N)")
                implicitWidth: 32
                onClicked: window.whenChangesHandled(() => window.timeline.newProject())
            }
            IconButton {
                anchors.verticalCenter: parent.verticalCenter
                glyph: Theme.iconOpen
                tip: qsTr("Open project (Ctrl+O)")
                implicitWidth: 32
                onClicked: window.whenChangesHandled(() => openDialog.open())
            }
            IconButton {
                anchors.verticalCenter: parent.verticalCenter
                glyph: Theme.iconSave
                tip: qsTr("Save project (Ctrl+S)")
                implicitWidth: 32
                onClicked: window.saveProject()
            }
            IconButton {
                anchors.verticalCenter: parent.verticalCenter
                glyph: Theme.iconUndo
                tip: qsTr("Undo (Ctrl+Z)")
                implicitWidth: 32
                enabled: window.timeline.canUndo
                onClicked: window.timeline.undo()
            }
            IconButton {
                anchors.verticalCenter: parent.verticalCenter
                glyph: Theme.iconRedo
                tip: qsTr("Redo (Ctrl+Y)")
                implicitWidth: 32
                enabled: window.timeline.canRedo
                onClicked: window.timeline.redo()
            }
        }
        Text {
            anchors.centerIn: parent
            text: window.timeline.projectName + (window.timeline.dirty ? " •" : "")
            font.family: Theme.font
            font.pixelSize: Theme.fontBody
            color: Theme.textDim
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6

            IconButton {
                objectName: "languageButton"
                glyph: Theme.iconLanguage
                label: window.languages.language.toUpperCase()
                tip: qsTr("Language")
                onClicked: languageMenu.popup(0, height)

                Menu {
                    id: languageMenu
                    objectName: "languageMenu"
                    Repeater {
                        model: [{ code: "en", name: "English" }, { code: "fr", name: "Français" }, { code: "es", name: "Español" }]
                        MenuItem {
                            required property var modelData
                            objectName: "language_" + modelData.code
                            text: modelData.name
                            checkable: true
                            checked: window.languages.language === modelData.code
                            onTriggered: window.languages.setLanguage(modelData.code)
                        }
                    }
                }
            }
            IconButton {
                objectName: "shortcutsButton"
                glyph: Theme.iconHelp
                tip: qsTr("Keyboard shortcuts (F1)")
                implicitWidth: 32
                onClicked: shortcutsDialog.open()
            }
            IconButton {
                glyph: Theme.iconAdd
                label: qsTr("Import")
                tip: qsTr("Import media (Ctrl+I)")
                onClicked: importDialog.open()
            }
            IconButton {
                objectName: "exportButton"
                glyph: Theme.iconExport
                label: qsTr("Export")
                tip: qsTr("Export the edit to a video file (Ctrl+E)")
                primary: enabled
                enabled: window.timeline.lengthFrames > 0
                onClicked: window.openExport()
            }
        }
    }

    SplitView {
        anchors.fill: parent
        anchors.topMargin: topBar.height
        anchors.leftMargin: Theme.gap
        anchors.rightMargin: Theme.gap
        anchors.bottomMargin: Theme.gap
        orientation: Qt.Vertical
        handle: splitHandle

        SplitView {
            SplitView.fillHeight: true
            SplitView.minimumHeight: 260
            orientation: Qt.Horizontal
            handle: splitHandle

            Item {
                SplitView.preferredWidth: 340
                SplitView.minimumWidth: 200

                MediaBinPanel {
                    anchors.fill: parent
                    visible: window.leftTab === 0
                    tabs: window.leftTabs
                    onTabRequested: index => window.leftTab = index
                    mediaBin: window.mediaBin
                    overlayLibrary: window.overlayLibrary
                    libraryMode: window.libraryMode
                    selectedIndex: window.libraryMode ? window.libraryIndex : window.selectedIndex
                    onImportRequested: importDialog.open()
                    onLibraryModeRequested: showLibrary => {
                        window.libraryMode = showLibrary;
                        if (!window.timelineMode) window.showSource();
                    }
                    onItemSelected: index => {
                        if (window.libraryMode) window.libraryIndex = index;
                        else window.selectedIndex = index;
                        window.showSource();
                    }
                    onItemDragged: (index, sceneX, sceneY) => {
                        ghost.index = index;
                        ghost.x = sceneX - ghost.width / 2;
                        ghost.y = sceneY - ghost.height / 2;
                        ghost.visible = true;
                    }
                    onItemDropped: (index, sceneX, sceneY) => {
                        ghost.visible = false;
                        timelinePanel.dropMedia(index, sceneX, sceneY, window.libraryMode);
                    }
                }
                TranscriptPanel {
                    id: transcriptPanel
                    objectName: "transcriptPanel"
                    anchors.fill: parent
                    visible: window.leftTab === 1
                    tabs: window.leftTabs
                    timeline: window.timeline
                    player: window.player
                    timelineMode: window.timelineMode
                    onTabRequested: index => window.leftTab = index
                    onSeekRequested: frame => {
                        if (!window.timelineMode) window.showTimeline();
                        window.player.seek(frame / window.timeline.fps);
                    }
                }
            }
            PreviewPanel {
                SplitView.fillWidth: true
                SplitView.minimumWidth: 360
                clip: window.selectedClip
                player: window.player
                timelineMode: window.timelineMode
                canvasAspect: window.timeline.canvasWidth / Math.max(1, window.timeline.canvasHeight)
                timeline: window.timeline
                onAspectRequested: (widthPart, heightPart) => {
                    window.showTimeline();
                    window.timeline.setAspectRatio(widthPart, heightPart);
                }
                onSourceRequested: window.showSource()
                onTimelineRequested: window.showTimeline()
            }
            InspectorPanel {
                SplitView.preferredWidth: 280
                SplitView.minimumWidth: 200
                clip: window.selectedClip
                timeline: window.timeline
                timelineMode: window.timelineMode
                onRelinkRequested: relinkDialog.open()
                onSeekRequested: frame => window.player.seek(frame / window.timeline.fps)
            }
        }
        TimelinePanel {
            id: timelinePanel
            SplitView.preferredHeight: 295
            SplitView.minimumHeight: 180
            timeline: window.timeline
            player: window.player
            mediaBin: window.mediaBin
            active: window.timelineMode
            onActivated: window.showTimeline()
        }
    }

    Component {
        id: splitHandle
        Item {
            implicitWidth: Theme.gap
            implicitHeight: Theme.gap
        }
    }

    // Follows the pointer while a clip is dragged from the Media panel.
    Rectangle {
        id: ghost
        property int index: -1
        visible: false
        z: 10
        width: 150
        height: 40
        radius: 6
        color: "#CC1E3A78"
        border.width: 1
        border.color: Theme.cyan

        Text {
            anchors.fill: parent
            anchors.margins: 8
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideMiddle
            text: ghost.index < 0 ? "" : ((window.libraryMode ? window.overlayLibrary : window.mediaBin).get(ghost.index).name || "")
            font.family: Theme.font
            font.pixelSize: Theme.fontSmall
            color: Theme.text
        }
    }

    DropArea {
        id: dropArea
        anchors.fill: parent
        onDropped: drop => {
            if (!drop.hasUrls) return;
            // A dropped project opens, and anything else is media to import.
            const media = [];
            for (const url of drop.urls) {
                if (String(url).toLowerCase().endsWith(".vidz")) {
                    window.whenChangesHandled(() => {
                        if (window.timeline.open(url)) window.showTimeline();
                    });
                } else {
                    media.push(url);
                }
            }
            window.mediaBin.addUrls(media);
            drop.accept(Qt.CopyAction);
        }

        Rectangle {
            anchors.fill: parent
            anchors.margins: 6
            visible: dropArea.containsDrag
            color: "#3300A2FF"
            radius: Theme.radius
            border.width: 2
            border.color: Theme.cyan

            Text {
                anchors.centerIn: parent
                text: qsTr("Drop to import")
                font.family: Theme.font
                font.pixelSize: 22
                font.weight: Font.DemiBold
                color: Theme.text
            }
        }
    }
}
