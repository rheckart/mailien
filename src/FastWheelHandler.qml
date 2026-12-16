import QtQuick

WheelHandler {
    id: handler
    target: null
    property Flickable flickable: parent as Flickable
    property real wheelStep: 180
    property real touchpadScale: 1.6
    property bool chainAtBounds: false

    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
    orientation: Qt.Vertical

    onWheel: function(event) {
        let flick = handler.flickable
        if (!flick || event.modifiers !== Qt.NoModifier) {
            event.accepted = false
            return
        }
        let dx = event.pixelDelta.x !== 0 ? event.pixelDelta.x : event.angleDelta.x
        let rawDy = event.pixelDelta.y !== 0 ? event.pixelDelta.y : event.angleDelta.y
        if (Math.abs(dx) > Math.abs(rawDy)) {
            event.accepted = false
            return
        }
        let maxScroll = Math.max(0, flick.contentHeight - flick.height)
        if (maxScroll <= 0.5) {
            event.accepted = false
            return
        }
        let deltaY = 0
        if (event.pixelDelta.y !== 0)
            deltaY = -event.pixelDelta.y * handler.touchpadScale
        else if (event.angleDelta.y !== 0)
            deltaY = -(event.angleDelta.y / 120.0) * handler.wheelStep
        else {
            event.accepted = false
            return
        }
        let minY = flick.originY
        let maxY = minY + maxScroll
        let nextY = Math.max(minY, Math.min(maxY, flick.contentY + deltaY))
        if (Math.abs(nextY - flick.contentY) < 0.01) {
            event.accepted = !handler.chainAtBounds
            return
        }
        flick.cancelFlick()
        flick.contentY = nextY
        event.accepted = true
    }
}
