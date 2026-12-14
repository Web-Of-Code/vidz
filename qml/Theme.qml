pragma Singleton
import QtQuick

// Deep navy surfaces let footage stand out. The logo's gradient is kept for accents.
QtObject {
    readonly property color background: "#0A0E1F"
    readonly property color panel: "#11162B"
    readonly property color raised: "#1A2140"
    readonly property color hover: "#232B50"
    readonly property color border: "#262E50"
    readonly property color canvas: "#05070F"

    readonly property color text: "#E8ECF8"
    readonly property color textDim: "#99A2C4"
    readonly property color textDisabled: "#59617F"

    readonly property color cyan: "#1FD8FF"
    readonly property color blue: "#2B7BFF"
    readonly property color magenta: "#F02BE6"
    readonly property color danger: "#FF6B81"

    readonly property string font: "Segoe UI Variable Text"
    readonly property string iconFont: "Segoe Fluent Icons"
    readonly property string monoFont: "Cascadia Mono"

    readonly property int radius: 8
    readonly property int gap: 6
    readonly property int fontSmall: 11
    readonly property int fontBody: 13
    readonly property int fontTitle: 15

    readonly property string iconPlay: ""
    readonly property string iconPause: ""
    readonly property string iconPrevious: ""
    readonly property string iconNext: ""
    readonly property string iconHelp: ""
    readonly property string iconLanguage: ""
    readonly property string iconCut: ""
    readonly property string iconUndo: ""
    readonly property string iconRedo: ""
    readonly property string iconSave: ""
    readonly property string iconOpen: ""
    readonly property string iconNew: ""
    readonly property string iconAdd: ""
    readonly property string iconDelete: ""
    readonly property string iconVideo: ""
    readonly property string iconAudio: ""
    readonly property string iconWarning: ""
    readonly property string iconExport: ""
    readonly property string iconZoomOut: ""
    readonly property string iconZoomIn: ""
}
