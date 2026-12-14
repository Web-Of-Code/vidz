import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// A flat button with a Fluent icon and optional label. "primary" uses the logo gradient.
AbstractButton {
    id: control

    property string glyph: ""
    property string label: ""
    property string tip: ""
    property bool primary: false
    property bool highlighted: false
    property int iconSize: 15

    implicitHeight: 32
    implicitWidth: content.implicitWidth + 20
    hoverEnabled: true
    focusPolicy: Qt.TabFocus
    Accessible.name: label || tip

    ToolTip.visible: hovered && tip.length > 0
    ToolTip.text: tip
    ToolTip.delay: 500

    background: Rectangle {
        radius: Theme.radius
        color: control.primary ? "transparent"
             : control.down ? Theme.border
             : control.hovered && control.enabled ? Theme.hover
             : control.highlighted ? Theme.raised : "transparent"
        border.width: control.visualFocus ? 2 : control.highlighted ? 1 : 0
        border.color: Theme.cyan
        gradient: control.primary && control.enabled ? accent : null
        opacity: control.primary && control.hovered ? 0.88 : 1

        Gradient {
            id: accent
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: Theme.blue }
            GradientStop { position: 1; color: Theme.magenta }
        }
    }

    contentItem: Item {
        implicitWidth: content.implicitWidth
        implicitHeight: content.implicitHeight

        RowLayout {
            id: content
            anchors.centerIn: parent
            spacing: 7

            Text {
                visible: control.glyph.length > 0
                text: control.glyph
                font.family: Theme.iconFont
                font.pixelSize: control.iconSize
                color: control.enabled ? Theme.text : Theme.textDisabled
            }
            Text {
                visible: control.label.length > 0
                text: control.label
                font.family: Theme.font
                font.pixelSize: Theme.fontBody
                font.weight: control.primary ? Font.DemiBold : Font.Normal
                color: control.enabled ? Theme.text : Theme.textDisabled
            }
        }
    }
}
