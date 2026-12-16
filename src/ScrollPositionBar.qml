import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    property Flickable target: null
    property var metrics: null
    property string contextLabel: ""
    property bool showItemRange: false
    property string positionLabelObjectName: ""
    property string rangeLabelObjectName: ""
    property string topButtonObjectName: ""
    property string bottomButtonObjectName: ""

    readonly property real minY: metrics ? metrics.minY : (target ? target.originY : 0)
    readonly property real maxScroll: metrics ? metrics.maxScroll : (target ? Math.max(0, target.contentHeight - target.height) : 0)
    readonly property bool scrollable: metrics ? metrics.scrollable : (maxScroll > 2)
    readonly property real scrollOffset: metrics ? metrics.scrollOffset : (target ? Math.max(0, Math.min(maxScroll, target.contentY - minY)) : 0)
    readonly property real progress: metrics ? metrics.progress : (scrollable ? Math.max(0, Math.min(1, scrollOffset / maxScroll)) : 0)
    readonly property int percent: metrics ? metrics.percent : Math.round(progress * 100)
    readonly property bool atTop: metrics ? metrics.atTop : (!scrollable || scrollOffset <= 2)
    readonly property bool atBottom: metrics ? metrics.atBottom : (!scrollable || scrollOffset >= maxScroll - 2)
    readonly property bool nearTop: metrics ? metrics.nearTop : (scrollable && !atTop && progress <= 0.15)
    readonly property bool nearBottom: metrics ? metrics.nearBottom : (scrollable && !atBottom && progress >= 0.85)
    readonly property real visibleRatio: metrics ? metrics.visibleRatio
                                                 : ((target && target.contentHeight > 0)
                                                    ? Math.max(0.08, Math.min(1.0, target.height / target.contentHeight))
                                                    : 1.0)

    readonly property string itemRangeText: {
        if (!root.showItemRange || !root.target || typeof root.target.indexAt !== "function")
            return ""
        let cnt = root.target.count
        if (cnt <= 0)
            return ""
        let cy = root.target.contentY
        let vh = root.target.height
        let ch = root.target.contentHeight
        if (vh <= 0 || ch <= 0)
            return "1 / " + cnt
        let probeX = Math.min(24, Math.max(4, root.target.width * 0.25))
        let firstIdx = -1
        for (let dy = 6; dy <= 34 && firstIdx < 0; dy += 7)
            firstIdx = root.target.indexAt(probeX, cy + dy)
        let lastIdx = -1
        for (let dy = 6; dy <= 34 && lastIdx < 0; dy += 7)
            lastIdx = root.target.indexAt(probeX, cy + vh - dy)
        if (firstIdx < 0)
            firstIdx = root.atTop ? 0 : Math.min(cnt - 1, Math.floor(root.progress * Math.max(0, cnt - 1)))
        if (lastIdx < 0)
            lastIdx = root.atBottom ? cnt - 1 : Math.max(firstIdx, Math.min(cnt - 1, firstIdx + 1))
        if (lastIdx < firstIdx)
            lastIdx = firstIdx
        return (firstIdx + 1) + "–" + (lastIdx + 1) + " / " + cnt
    }

    readonly property string leadingText: itemRangeText.length > 0 ? itemRangeText : contextLabel

    readonly property string zoneText: {
        if (atTop)
            return qsTr("Top")
        if (atBottom)
            return qsTr("Bottom")
        if (nearTop)
            return width >= 300 ? (qsTr("Near top") + " · " + percent + "%") : (percent + "%")
        if (nearBottom)
            return width >= 300 ? (qsTr("Near bottom") + " · " + percent + "%") : (percent + "%")
        return percent + "%"
    }

    function jumpTop() {
        if (metrics && typeof metrics.scrollToTop === "function") {
            metrics.scrollToTop()
            return
        }
        if (!target)
            return
        target.cancelFlick()
        if (typeof target.positionViewAtBeginning === "function")
            target.positionViewAtBeginning()
        target.contentY = target.originY
    }

    function jumpBottom() {
        if (metrics && typeof metrics.scrollToBottom === "function") {
            metrics.scrollToBottom()
            return
        }
        if (!target)
            return
        target.cancelFlick()
        if (typeof target.positionViewAtEnd === "function")
            target.positionViewAtEnd()
        target.contentY = target.originY + Math.max(0, target.contentHeight - target.height)
    }

    function scrubTo(p) {
        if (metrics && typeof metrics.scrollToProgress === "function") {
            metrics.scrollToProgress(p)
            return
        }
        if (!target)
            return
        let clamped = Math.max(0, Math.min(1, p))
        let maxS = Math.max(0, target.contentHeight - target.height)
        target.cancelFlick()
        target.contentY = target.originY + clamped * maxS
    }

    visible: scrollable
    Layout.fillWidth: true
    Layout.preferredHeight: visible ? 24 : 0
    implicitHeight: visible ? 24 : 0
    color: theme.surfaceMuted

    Rectangle {
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 1
        color: theme.borderColor
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 8
        spacing: 8

        Label {
            id: rangeLbl
            objectName: root.rangeLabelObjectName
            visible: root.leadingText.length > 0
            text: root.leadingText
            font.family: theme.fontMono
            font.pixelSize: Math.max(10, theme.textSize - 3)
            color: theme.textMuted
        }

        // Interactive horizontal viewport mini-track (click or drag to jump)
        Item {
            id: miniTrackHit
            Layout.fillWidth: true
            Layout.minimumWidth: 32
            Layout.preferredHeight: 16

            Rectangle {
                id: miniRail
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                height: 4
                radius: 2
                color: Qt.alpha(theme.foreground, theme.light ? 0.12 : 0.14)

                // Left (top) & right (bottom) end-cap ticks
                Rectangle {
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: 8
                    color: root.atTop ? theme.accent : Qt.alpha(theme.foreground, 0.25)
                }
                Rectangle {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: 8
                    color: root.atBottom ? theme.accent : Qt.alpha(theme.foreground, 0.25)
                }

                Rectangle {
                    id: miniThumb
                    readonly property real thumbW: Math.min(parent.width, Math.max(14, Math.round(parent.width * root.visibleRatio)))
                    x: Math.round((parent.width - thumbW) * root.progress)
                    anchors.verticalCenter: parent.verticalCenter
                    width: thumbW
                    height: miniScrubMouse.containsMouse || miniScrubMouse.pressed ? 6 : 4
                    radius: height / 2
                    color: (miniScrubMouse.pressed || miniScrubMouse.containsMouse || root.atTop || root.atBottom)
                           ? theme.accent
                           : Qt.alpha(theme.foreground, theme.light ? 0.48 : 0.54)

                    Behavior on color { ColorAnimation { duration: 120 } }
                }
            }

            MouseArea {
                id: miniScrubMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                function applyX(mx) {
                    let usable = Math.max(1, miniRail.width - miniThumb.thumbW)
                    let p = (mx - miniThumb.thumbW / 2.0) / usable
                    root.scrubTo(p)
                }
                onPressed: function(mouse) { applyX(mouse.x) }
                onPositionChanged: function(mouse) { if (pressed) applyX(mouse.x) }
            }
        }

        Label {
            id: posLbl
            objectName: root.positionLabelObjectName
            text: root.zoneText
            font.family: theme.fontMono
            font.pixelSize: Math.max(10, theme.textSize - 3)
            font.bold: root.atTop || root.atBottom
            color: (root.atTop || root.atBottom) ? theme.accent : theme.textMuted
        }

        Row {
            spacing: 2

            Rectangle {
                id: topBtn
                objectName: root.topButtonObjectName
                width: 20
                height: 18
                radius: Math.min(3, theme.radius)
                color: topMouse.containsMouse && !root.atTop ? theme.surfaceRaised : "transparent"
                border.color: topMouse.containsMouse && !root.atTop ? theme.borderColor : "transparent"

                Label {
                    anchors.centerIn: parent
                    text: "↑"
                    font.family: theme.fontMono
                    font.pixelSize: 11
                    font.bold: !root.atTop
                    color: !root.atTop
                           ? (topMouse.containsMouse ? theme.accent : theme.foreground)
                           : Qt.alpha(theme.textFaint, 0.45)
                }

                MouseArea {
                    id: topMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !root.atTop
                    cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onClicked: root.jumpTop()
                }

                ToolTip.visible: topMouse.containsMouse && !root.atTop
                ToolTip.text: qsTr("Jump to top")
            }

            Rectangle {
                id: bottomBtn
                objectName: root.bottomButtonObjectName
                width: 20
                height: 18
                radius: Math.min(3, theme.radius)
                color: bottomMouse.containsMouse && !root.atBottom ? theme.surfaceRaised : "transparent"
                border.color: bottomMouse.containsMouse && !root.atBottom ? theme.borderColor : "transparent"

                Label {
                    anchors.centerIn: parent
                    text: "↓"
                    font.family: theme.fontMono
                    font.pixelSize: 11
                    font.bold: !root.atBottom
                    color: !root.atBottom
                           ? (bottomMouse.containsMouse ? theme.accent : theme.foreground)
                           : Qt.alpha(theme.textFaint, 0.45)
                }

                MouseArea {
                    id: bottomMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !root.atBottom
                    cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onClicked: root.jumpBottom()
                }

                ToolTip.visible: bottomMouse.containsMouse && !root.atBottom
                ToolTip.text: qsTr("Jump to bottom")
            }
        }
    }
}
