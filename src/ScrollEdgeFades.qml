import QtQuick

Item {
    id: root
    property Flickable target: null
    property color fadeColor: theme.background
    property int fadeHeight: 22
    property bool showProgressBar: false
    property real rightInset: 10
    property string topFadeObjectName: ""
    property string bottomFadeObjectName: ""
    property string progressBarObjectName: ""

    readonly property real minY: target ? target.originY : 0
    readonly property real maxScroll: target ? Math.max(0, target.contentHeight - target.height) : 0
    readonly property bool scrollable: maxScroll > 2
    readonly property real scrollOffset: target ? Math.max(0, Math.min(maxScroll, target.contentY - minY)) : 0
    readonly property real progress: scrollable ? Math.max(0, Math.min(1, scrollOffset / maxScroll)) : 0
    readonly property int percent: Math.round(progress * 100)
    readonly property bool atTop: !scrollable || scrollOffset <= 2
    readonly property bool atBottom: !scrollable || scrollOffset >= maxScroll - 2
    readonly property bool nearTop: scrollable && !atTop && progress <= 0.15
    readonly property bool nearBottom: scrollable && !atBottom && progress >= 0.85
    readonly property real visibleRatio: (target && target.contentHeight > 0)
                                         ? Math.max(0.08, Math.min(1.0, target.height / target.contentHeight))
                                         : 1.0

    function scrollToTop() {
        if (!target)
            return
        target.cancelFlick()
        if (typeof target.positionViewAtBeginning === "function")
            target.positionViewAtBeginning()
        target.contentY = target.originY
        Qt.callLater(function() {
            if (target)
                target.contentY = target.originY
        })
    }

    function scrollToBottom() {
        if (!target)
            return
        target.cancelFlick()
        if (typeof target.positionViewAtEnd === "function")
            target.positionViewAtEnd()
        target.contentY = target.originY + Math.max(0, target.contentHeight - target.height)
        Qt.callLater(function() {
            if (target)
                target.contentY = target.originY + Math.max(0, target.contentHeight - target.height)
        })
    }

    function scrollToProgress(p) {
        if (!target)
            return
        let clamped = Math.max(0, Math.min(1, p))
        let maxS = Math.max(0, target.contentHeight - target.height)
        target.cancelFlick()
        target.contentY = target.originY + clamped * maxS
    }

    z: 10
    clip: true

    // Top overflow fade (visible when there is content scrolled above the viewport)
    Rectangle {
        id: topFade
        objectName: root.topFadeObjectName
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.rightMargin: root.scrollable ? root.rightInset : 0
        height: root.fadeHeight
        opacity: !root.atTop ? 1.0 : 0.0
        visible: opacity > 0.01

        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.alpha(root.fadeColor, 0.90) }
            GradientStop { position: 0.45; color: Qt.alpha(root.fadeColor, 0.42) }
            GradientStop { position: 1.0; color: "transparent" }
        }

        Rectangle {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: 1
            color: Qt.alpha(theme.foreground, theme.light ? 0.14 : 0.18)
        }

        Behavior on opacity { NumberAnimation { duration: 140 } }
    }

    // Bottom overflow fade (visible when there is more content below the viewport)
    Rectangle {
        id: bottomFade
        objectName: root.bottomFadeObjectName
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.rightMargin: root.scrollable ? root.rightInset : 0
        height: root.fadeHeight
        opacity: !root.atBottom ? 1.0 : 0.0
        visible: opacity > 0.01

        gradient: Gradient {
            GradientStop { position: 0.0; color: "transparent" }
            GradientStop { position: 0.55; color: Qt.alpha(root.fadeColor, 0.42) }
            GradientStop { position: 1.0; color: Qt.alpha(root.fadeColor, 0.90) }
        }

        Rectangle {
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            height: 1
            color: Qt.alpha(theme.foreground, theme.light ? 0.14 : 0.18)
        }

        Behavior on opacity { NumberAnimation { duration: 140 } }
    }

    // Optional 2px reading-progress hairline along the top edge
    Rectangle {
        id: progressTrack
        objectName: root.progressBarObjectName
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 2
        visible: root.showProgressBar && root.scrollable
        color: Qt.alpha(theme.borderStrong, 0.45)

        Rectangle {
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            width: Math.max(root.progress > 0 ? 4 : 0, Math.round(parent.width * root.progress))
            color: theme.accent
        }
    }
}
