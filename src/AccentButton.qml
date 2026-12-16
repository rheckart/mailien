import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

Button {
    id: btn
    opacity: btn.enabled ? 1.0 : 0.45
    Material.roundedScale: theme.radius
    focusPolicy: Qt.NoFocus
    topInset: 0
    bottomInset: 0
    leftInset: 0
    rightInset: 0
    leftPadding: 10
    rightPadding: 10
    topPadding: 4
    bottomPadding: 4
    implicitHeight: Math.max(26, labelItem.implicitHeight + 10)
    implicitWidth: Math.max(32, labelItem.implicitWidth + leftPadding + rightPadding)

    background: Rectangle {
        radius: Math.min(4, theme.radius)
        color: btn.highlighted
               ? theme.accent
               : (btn.flat
                  ? ((btn.enabled && btn.hovered) ? theme.surfaceRaised : "transparent")
                  : ((btn.enabled && btn.hovered) ? theme.surfaceRaised : theme.surfaceMuted))
        border.color: (btn.highlighted || btn.flat) ? "transparent" : theme.borderStrong
        border.width: (btn.highlighted || btn.flat) ? 0 : 1
    }

    contentItem: Label {
        id: labelItem
        text: btn.text
        font: btn.font
        color: btn.highlighted
               ? theme.accentForeground
               : (btn.flat ? (btn.hovered ? theme.foreground : theme.textMuted) : theme.foreground)
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}
