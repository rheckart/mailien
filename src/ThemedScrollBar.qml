import QtQuick
import QtQuick.Templates as T

T.ScrollBar {
    id: control
    policy: T.ScrollBar.AsNeeded
    interactive: true
    hoverEnabled: true
    padding: 2
    z: 30

    readonly property bool isVertical: orientation === Qt.Vertical
    readonly property bool isEngaged: hovered || pressed
    readonly property bool overflows: size > 0 && size < 0.999
    readonly property real visualThickness: isEngaged ? 6 : 4

    implicitWidth: isVertical ? 10 : Math.max(implicitBackgroundWidth + leftInset + rightInset,
                                              implicitContentWidth + leftPadding + rightPadding)
    implicitHeight: isVertical ? Math.max(implicitBackgroundHeight + topInset + bottomInset,
                                          implicitContentHeight + topPadding + bottomPadding) : 10

    minimumSize: {
        let span = isVertical ? height : width
        if (span <= 0)
            return 0.08
        return Math.min(0.45, Math.max(0.08, 28.0 / span))
    }

    background: Item {
        visible: control.overflows

        Rectangle {
            anchors.centerIn: parent
            width: control.isVertical ? control.visualThickness : Math.max(0, parent.width - 4)
            height: control.isVertical ? Math.max(0, parent.height - 4) : control.visualThickness
            radius: control.visualThickness / 2
            color: Qt.alpha(theme.foreground, theme.light ? 0.09 : 0.11)

            Behavior on width { enabled: control.isVertical; NumberAnimation { duration: 100 } }
            Behavior on height { enabled: !control.isVertical; NumberAnimation { duration: 100 } }
        }

        // Top & bottom rail caps make exact top/bottom alignment clear at a glance
        Rectangle {
            visible: control.isVertical
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.top
            width: 6
            height: 1
            color: Qt.alpha(theme.foreground, theme.light ? 0.24 : 0.28)
        }
        Rectangle {
            visible: control.isVertical
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            width: 6
            height: 1
            color: Qt.alpha(theme.foreground, theme.light ? 0.24 : 0.28)
        }
    }

    contentItem: Item {
        visible: control.overflows
        implicitWidth: control.isVertical ? 6 : 28
        implicitHeight: control.isVertical ? 28 : 6

        Rectangle {
            anchors.centerIn: parent
            width: control.isVertical ? control.visualThickness : parent.width
            height: control.isVertical ? parent.height : control.visualThickness
            radius: control.visualThickness / 2
            color: control.pressed
                   ? theme.accent
                   : (control.hovered
                      ? Qt.alpha(theme.accent, 0.85)
                      : (control.active
                         ? Qt.alpha(theme.foreground, theme.light ? 0.58 : 0.64)
                         : Qt.alpha(theme.foreground, theme.light ? 0.38 : 0.44)))

            Behavior on color { ColorAnimation { duration: 120 } }
            Behavior on width { enabled: control.isVertical; NumberAnimation { duration: 100 } }
            Behavior on height { enabled: !control.isVertical; NumberAnimation { duration: 100 } }
        }
    }
}
