import QtQuick
import QtQuick.Controls
import QtQuick.Templates as T

T.TextField {
    id: control

    property bool clearable: false
    property string clearToolTip: qsTr("Clear")
    readonly property bool showClearButton: clearable && length > 0 && !readOnly && enabled

    signal cleared()

    implicitWidth: Math.max(implicitBackgroundWidth + leftInset + rightInset,
                            contentWidth + leftPadding + rightPadding)
    implicitHeight: Math.max(32, contentHeight + topPadding + bottomPadding)

    leftPadding: (showClearButton && LayoutMirroring.enabled) ? 28 : 10
    rightPadding: (showClearButton && !LayoutMirroring.enabled) ? 28 : 10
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

    Rectangle {
        id: clearBtn
        objectName: control.objectName.length > 0 ? control.objectName + "ClearButton" : "clearButton"
        visible: control.showClearButton
        anchors.verticalCenter: parent.verticalCenter
        anchors.right: parent.right
        anchors.rightMargin: 5
        width: 20
        height: 20
        radius: Math.min(3, theme.radius)
        color: clearMouse.pressed ? theme.borderStrong
             : (clearMouse.containsMouse ? theme.surfaceRaised : "transparent")

        Text {
            anchors.centerIn: parent
            text: "✕"
            font.pixelSize: Math.max(10, theme.textSize - 3)
            color: clearMouse.containsMouse ? theme.foreground : theme.textMuted
        }

        MouseArea {
            id: clearMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: {
                control.clear()
                control.cleared()
            }
        }

        ToolTip.visible: clearMouse.containsMouse
        ToolTip.text: control.clearToolTip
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
