import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    color: theme.surfaceMuted

    ListView {
        id: sidebarList
        objectName: "sidebarList"
        anchors.fill: parent
        anchors.topMargin: 6
        anchors.bottomMargin: 6
        clip: true
        model: backend.sidebarModel
        spacing: 1
        boundsBehavior: Flickable.StopAtBounds
        maximumFlickVelocity: 5000
        flickDeceleration: 1800

        FastWheelHandler {
            flickable: sidebarList
            wheelStep: 150
            touchpadScale: 1.5
        }

        ScrollBar.vertical: ThemedScrollBar {
            id: sidebarScrollBar
            objectName: "sidebarScrollBar"
        }

        delegate: Item {
            id: rowRoot
            required property bool isSectionHeader
            required property bool isAccountHeader
            required property string scope
            required property string accountId
            required property string label
            required property string subLabel
            required property string mailRole
            required property string labelColor
            required property string accountStatus
            required property int depth
            required property int unreadCount
            required property bool isCustomLabel
            required property bool expanded

            width: ListView.view.width
            height: isSectionHeader ? 26 : (isAccountHeader ? 34 : 30)

            readonly property bool selected: !isSectionHeader && !isAccountHeader && backend.currentScope === scope

            Rectangle {
                anchors.fill: parent
                anchors.leftMargin: 6
                anchors.rightMargin: sidebarScrollBar.overflows ? 12 : 6
                radius: Math.min(4, theme.radius)
                color: rowRoot.selected
                       ? theme.selectionBg
                       : (rowMouse.containsMouse && !rowRoot.isSectionHeader ? theme.surfaceRaised : "transparent")

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: rowRoot.isSectionHeader || rowRoot.isAccountHeader
                                        ? 10
                                        : (10 + rowRoot.depth * 14)
                    anchors.rightMargin: 10
                    spacing: 8

                    // Account expand glyph or label color dot
                    Label {
                        visible: rowRoot.isAccountHeader
                        text: rowRoot.expanded ? "▾" : "▸"
                        color: theme.textFaint
                        font.pixelSize: Math.max(10, theme.textSize - 2)
                    }

                    Rectangle {
                        visible: !rowRoot.isSectionHeader && !rowRoot.isAccountHeader && rowRoot.isCustomLabel
                        Layout.preferredWidth: 8
                        Layout.preferredHeight: 8
                        radius: 4
                        color: rowRoot.labelColor.length > 0 ? rowRoot.labelColor : theme.accent
                    }

                    Label {
                        visible: !rowRoot.isSectionHeader && !rowRoot.isAccountHeader && !rowRoot.isCustomLabel
                        text: {
                            if (rowRoot.mailRole === "inbox") return "▸"
                            if (rowRoot.mailRole === "starred") return "★"
                            if (rowRoot.mailRole === "sent") return "↗"
                            if (rowRoot.mailRole === "drafts") return "✎"
                            if (rowRoot.mailRole === "archive") return "▣"
                            if (rowRoot.mailRole === "trash") return "✕"
                            if (rowRoot.mailRole === "junk") return "!"
                            return "•"
                        }
                        color: rowRoot.selected ? theme.foreground : theme.textMuted
                        font.pixelSize: Math.max(11, theme.textSize - 1)
                    }

                    Label {
                        Layout.fillWidth: true
                        text: rowRoot.label
                        elide: Text.ElideRight
                        font.pixelSize: rowRoot.isSectionHeader ? Math.max(11, theme.textSize - 2) : theme.textSize
                        font.bold: rowRoot.selected || rowRoot.isAccountHeader
                        color: rowRoot.isSectionHeader
                               ? theme.textFaint
                               : (rowRoot.isAccountHeader
                                  ? theme.textMuted
                                  : (rowRoot.selected ? theme.foreground : theme.foreground))
                    }

                    // Provider pill on account header
                    Rectangle {
                        visible: rowRoot.isAccountHeader && rowRoot.subLabel.length > 0
                        implicitWidth: provLbl.implicitWidth + 10
                        implicitHeight: 18
                        radius: Math.min(3, theme.radius)
                        color: theme.surfaceRaised
                        border.color: theme.borderColor

                        Label {
                            id: provLbl
                            anchors.centerIn: parent
                            text: rowRoot.subLabel
                            font.family: theme.fontMono
                            font.pixelSize: Math.max(10, theme.textSize - 3)
                            color: theme.textMuted
                        }
                    }

                    // Account status dot
                    Rectangle {
                        visible: rowRoot.isAccountHeader
                        Layout.preferredWidth: 7
                        Layout.preferredHeight: 7
                        radius: 4
                        color: rowRoot.accountStatus === "ok"
                               ? theme.success
                               : (rowRoot.accountStatus === "syncing"
                                  ? theme.accent
                                  : (rowRoot.accountStatus === "needs_reauth" ? theme.warning : theme.danger))
                    }

                    // Unread count aligned cleanly to trailing edge
                    Label {
                        visible: !rowRoot.isSectionHeader && !rowRoot.isAccountHeader && rowRoot.unreadCount > 0
                        text: rowRoot.unreadCount.toString()
                        font.family: theme.fontMono
                        font.pixelSize: Math.max(11, theme.textSize - 2)
                        font.bold: rowRoot.selected
                        color: rowRoot.selected ? theme.foreground : theme.textMuted
                    }
                }

                MouseArea {
                    id: rowMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !rowRoot.isSectionHeader
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onClicked: function(mouse) {
                        sidebarList.forceActiveFocus()
                        if (mouse.button === Qt.RightButton) {
                            if (!rowRoot.isSectionHeader && !rowRoot.isAccountHeader && rowRoot.scope.length > 0) {
                                sidebarContextMenu.targetScope = rowRoot.scope
                                sidebarContextMenu.popup(rowMouse, mouse.x, mouse.y)
                            }
                            return
                        }
                        if (rowRoot.isAccountHeader)
                            backend.toggleAccountExpanded(rowRoot.accountId)
                        else if (rowRoot.scope.length > 0)
                            backend.selectScope(rowRoot.scope)
                    }
                }
            }
        }
    }

    ScrollEdgeFades {
        anchors.fill: sidebarList
        target: sidebarList
        fadeColor: theme.surfaceMuted
    }

    // Trailing 1px hairline
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: 1
        color: theme.borderColor
    }

    Menu {
        id: sidebarContextMenu
        objectName: "sidebarContextMenu"
        property string targetScope: ""
        padding: 4

        background: Rectangle {
            implicitWidth: 204
            color: theme.surfaceRaised
            border.color: theme.borderStrong
            border.width: 1
            radius: theme.radius
        }

        MenuItem {
            id: markAllReadMenuItem
            objectName: "markAllReadMenuItem"
            implicitWidth: 196
            implicitHeight: 32
            height: 32
            leftPadding: 12
            rightPadding: 12
            topPadding: 0
            bottomPadding: 0
            text: qsTr("Mark all as read")
            onTriggered: backend.markScopeAllRead(sidebarContextMenu.targetScope)

            contentItem: Label {
                text: markAllReadMenuItem.text
                font.pixelSize: theme.textSize
                color: theme.foreground
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }

            background: Rectangle {
                color: markAllReadMenuItem.hovered || markAllReadMenuItem.highlighted ? theme.selectionBg : "transparent"
                radius: Math.min(3, theme.radius)
            }
        }
    }
}
