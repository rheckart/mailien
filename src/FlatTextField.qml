import QtQuick
import QtQuick.Templates as T

T.TextField {
    id: control

    implicitWidth: Math.max(implicitBackgroundWidth + leftInset + rightInset,
                            contentWidth + leftPadding + rightPadding)
    implicitHeight: Math.max(32, contentHeight + topPadding + bottomPadding)

    leftPadding: 10
    rightPadding: 10
    topPadding: 5
    bottomPadding: 5
    verticalAlignment: TextInput.AlignVCenter
    selectByMouse: true
    clip: true

    color: theme.foreground
    selectionColor: theme.accent
    selectedTextColor: theme.accentForeground
    placeholderTextColor: theme.textFaint
    font.pixelSize: theme.textSize

    Text {
        anchors.fill: parent
        anchors.leftMargin: control.leftPadding
        anchors.rightMargin: control.rightPadding
        anchors.topMargin: control.topPadding
        anchors.bottomMargin: control.bottomPadding
        text: control.placeholderText
        font: control.font
        color: control.placeholderTextColor
        horizontalAlignment: control.effectiveHorizontalAlignment
        verticalAlignment: control.verticalAlignment
        visible: !control.length && !control.preeditText
        elide: Text.ElideRight
        renderType: control.renderType
    }

    background: Rectangle {
        implicitWidth: 200
        implicitHeight: 32
        color: theme.background
        border.color: control.activeFocus ? theme.accent : theme.borderColor
        border.width: 1
        radius: Math.min(4, theme.radius)
    }
}
