import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Rectangle {
    id: root
    color: theme.background
    property alias listView: threadList
    signal requestOpenLabelPicker()

    component ThemedMenuItem: MenuItem {
        id: menuItem
        property bool itemVisible: true
        visible: itemVisible
        implicitWidth: 220
        implicitHeight: itemVisible ? 32 : 0
        height: itemVisible ? 32 : 0
        leftPadding: 12
        rightPadding: 12
        topPadding: 0
        bottomPadding: 0

        contentItem: Label {
            text: menuItem.text
            font.pixelSize: theme.textSize
            color: menuItem.enabled ? theme.foreground : theme.textFaint
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }

        background: Rectangle {
            color: (menuItem.hovered || menuItem.highlighted) && menuItem.enabled ? theme.selectionBg : "transparent"
            radius: Math.min(3, theme.radius)
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Scope title + All / Unread / Starred segmented filter
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            color: theme.background

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 12
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    text: backend.currentScopeTitle
                    font.pixelSize: theme.textSize + 2
                    font.bold: true
                    elide: Text.ElideRight
                }

                Row {
                    spacing: 0
                    Repeater {
                        model: [
                            { id: "all", text: qsTr("All") },
                            { id: "unread", text: qsTr("Unread") },
                            { id: "starred", text: qsTr("Starred") }
                        ]
                        delegate: Rectangle {
                            id: seg
                            required property var modelData
                            readonly property bool active: backend.currentFilter === modelData.id
                            implicitWidth: segLbl.implicitWidth + 14
                            height: 24
                            color: active ? theme.accent : theme.surfaceRaised
                            border.color: theme.borderColor
                            border.width: 1

                            Label {
                                id: segLbl
                                anchors.centerIn: parent
                                text: seg.modelData.text
                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                color: seg.active ? theme.accentForeground : theme.textMuted
                            }
                            MouseArea {
                                anchors.fill: parent
                                onClicked: {
                                    root.forceActiveFocus()
                                    backend.setFilter(seg.modelData.id)
                                }
                            }
                        }
                    }
                }
            }

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: theme.borderColor
            }
        }

        // Compact Multi-Selection Bar
        Rectangle {
            id: selectionBar
            objectName: "selectionBar"
            Layout.fillWidth: true
            Layout.preferredHeight: 34
            visible: backend.hasMultiSelection
            color: theme.surfaceRaised

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 12
                spacing: 6

                Label {
                    text: qsTr("%Ln selected", "", backend.selectedThreadCount)
                    font.pixelSize: Math.max(11, theme.textSize - 1)
                    font.bold: true
                    color: theme.accent
                }

                Item { Layout.fillWidth: true }

                AccentButton {
                    objectName: "selectAllBtn"
                    flat: true
                    text: qsTr("Select All")
                    implicitHeight: 24
                    onClicked: backend.selectAllVisibleThreads()
                }

                AccentButton {
                    objectName: "clearSelectionBtn"
                    flat: true
                    text: qsTr("Clear")
                    implicitHeight: 24
                    onClicked: backend.clearMultiSelection()
                }
            }

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: theme.borderColor
            }
        }

        // Thread ListView
        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            ListView {
                id: threadList
                objectName: "threadList"
                anchors.fill: parent
                clip: true
                model: backend.threadListModel
                currentIndex: -1
                boundsBehavior: Flickable.StopAtBounds
                maximumFlickVelocity: 5000
                flickDeceleration: 1800

                FastWheelHandler {
                    flickable: threadList
                    wheelStep: 180
                    touchpadScale: 1.6
                }

                ScrollBar.vertical: ThemedScrollBar {
                    id: threadScrollBar
                    objectName: "threadScrollBar"
                }

                footer: Item {
                    width: threadList.width
                    height: threadList.count > 0 ? 28 : 0

                    Label {
                        objectName: "threadListEndLabel"
                        anchors.centerIn: parent
                        visible: threadScrollFades.scrollable && threadList.count > 0
                        text: qsTr("— End of list —")
                        font.family: theme.fontMono
                        font.pixelSize: Math.max(10, theme.textSize - 3)
                        color: theme.textFaint
                    }
                }

                delegate: Rectangle {
                    id: row
                    required property int index
                    required property string threadId
                    required property string accountEmail
                    required property string senderText
                    required property string subject
                    required property string snippet
                    required property string timeText
                    required property int messageCount
                    required property int unreadCount
                    required property bool isStarred
                    required property bool hasAttachments
                    required property bool hasDraft
                    required property var labels
                    required property bool isSelected
                    required property string scamRisk

                    readonly property bool focusedRow: backend.selectedThreadId === threadId
                    readonly property bool selected: isSelected || (!backend.hasMultiSelection && focusedRow)
                    readonly property bool unread: unreadCount > 0

                    width: ListView.view.width
                    height: col.implicitHeight + 16
                    color: selected
                           ? theme.selectionBg
                           : (rowMouse.containsMouse ? theme.surfaceRaised : "transparent")

                    Rectangle {
                        anchors.left: parent.left
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        width: 3
                        visible: row.selected && backend.hasMultiSelection
                        color: theme.accent
                    }

                    ColumnLayout {
                        id: col
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.leftMargin: 14
                        anchors.rightMargin: threadScrollBar.overflows ? 18 : 14
                        anchors.topMargin: 8
                        spacing: 3

                        // Line 1: selection indicator (multi), unread dot, sender, star/att/count, mono timestamp
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6

                            Rectangle {
                                visible: backend.hasMultiSelection
                                Layout.preferredWidth: 14
                                Layout.preferredHeight: 14
                                radius: Math.min(3, theme.radius)
                                color: row.selected ? theme.accent : "transparent"
                                border.color: row.selected ? theme.accent : theme.borderStrong
                                border.width: 1

                                Label {
                                    anchors.centerIn: parent
                                    visible: row.selected
                                    text: "✓"
                                    font.pixelSize: 10
                                    font.bold: true
                                    color: theme.accentForeground
                                }
                            }

                            Rectangle {
                                visible: row.unread
                                Layout.preferredWidth: 7
                                Layout.preferredHeight: 7
                                radius: 4
                                color: theme.accent
                            }

                            Rectangle {
                                visible: row.hasDraft
                                implicitWidth: rowDraftLbl.implicitWidth + 8
                                implicitHeight: 16
                                radius: Math.min(3, theme.radius)
                                color: theme.surfaceRaised
                                border.color: theme.warning
                                border.width: 1

                                Label {
                                    id: rowDraftLbl
                                    anchors.centerIn: parent
                                    text: qsTr("Draft")
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    font.bold: true
                                    color: theme.warning
                                }
                            }

                            Rectangle {
                                visible: row.scamRisk === "likely_scam" || row.scamRisk === "suspicious"
                                implicitWidth: rowScamLbl.implicitWidth + 8
                                implicitHeight: 16
                                radius: Math.min(3, theme.radius)
                                color: theme.surfaceRaised
                                border.color: row.scamRisk === "likely_scam" ? theme.danger : theme.warning
                                border.width: 1

                                Label {
                                    id: rowScamLbl
                                    anchors.centerIn: parent
                                    text: row.scamRisk === "likely_scam" ? qsTr("Scam") : qsTr("Caution")
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    font.bold: true
                                    color: row.scamRisk === "likely_scam" ? theme.danger : theme.warning
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                text: row.senderText
                                font.pixelSize: theme.textSize
                                font.bold: row.unread || row.selected
                                color: row.unread || row.selected ? theme.foreground : theme.textMuted
                                elide: Text.ElideRight
                            }

                            Label {
                                visible: row.hasAttachments
                                text: "⊕"
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                                color: theme.textFaint
                            }

                            Label {
                                visible: row.isStarred
                                text: "★"
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                                color: theme.warning
                            }

                            Rectangle {
                                visible: row.messageCount > 1
                                implicitWidth: cntLbl.implicitWidth + 8
                                implicitHeight: 16
                                radius: Math.min(3, theme.radius)
                                color: theme.surfaceMuted
                                border.color: theme.borderColor

                                Label {
                                    id: cntLbl
                                    anchors.centerIn: parent
                                    text: row.messageCount.toString()
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                }
                            }

                            Label {
                                text: row.timeText
                                font.family: theme.fontMono
                                font.pixelSize: Math.max(10, theme.textSize - 2)
                                color: row.unread ? theme.accent : theme.textFaint
                            }
                        }

                        // Line 2: subject
                        Label {
                            Layout.fillWidth: true
                            text: row.subject
                            font.pixelSize: theme.textSize
                            font.bold: row.unread
                            color: theme.foreground
                            elide: Text.ElideRight
                        }

                        // Line 3: snippet
                        Label {
                            Layout.fillWidth: true
                            text: row.snippet
                            font.pixelSize: Math.max(11, theme.textSize - 1)
                            color: theme.textMuted
                            elide: Text.ElideRight
                        }

                        // Line 4: custom label chips (explicit required index so row >= 2 shows labels)
                        Flow {
                            Layout.fillWidth: true
                            visible: row.labels.length > 0
                            spacing: 6

                            Repeater {
                                model: row.labels
                                delegate: Rectangle {
                                    id: lbChip
                                    required property int index
                                    required property var modelData
                                    visible: index < 4
                                    implicitWidth: lbRow.implicitWidth + 10
                                    implicitHeight: 18
                                    radius: Math.min(3, theme.radius)
                                    color: theme.surfaceMuted
                                    border.color: lbChip.modelData.color && lbChip.modelData.color.length > 0
                                                  ? lbChip.modelData.color
                                                  : theme.borderStrong
                                    border.width: 1

                                    Row {
                                        id: lbRow
                                        anchors.centerIn: parent
                                        spacing: 4

                                        Rectangle {
                                            anchors.verticalCenter: parent.verticalCenter
                                            width: 6
                                            height: 6
                                            radius: 3
                                            color: lbChip.modelData.color && lbChip.modelData.color.length > 0
                                                   ? lbChip.modelData.color
                                                   : theme.accent
                                        }
                                        Label {
                                            anchors.verticalCenter: parent.verticalCenter
                                            text: lbChip.modelData.name
                                            font.pixelSize: Math.max(10, theme.textSize - 3)
                                            color: theme.foreground
                                        }
                                    }
                                }
                            }

                            Rectangle {
                                visible: row.labels.length > 4
                                implicitWidth: moreLbl.implicitWidth + 10
                                implicitHeight: 18
                                radius: Math.min(3, theme.radius)
                                color: theme.surfaceMuted
                                border.color: theme.borderColor

                                Label {
                                    id: moreLbl
                                    anchors.centerIn: parent
                                    text: "+" + (row.labels.length - 4)
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                }
                            }
                        }
                    }

                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        height: 1
                        color: theme.borderColor
                        opacity: 0.45
                    }

                    MouseArea {
                        id: rowMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        onClicked: function(mouse) {
                            threadList.currentIndex = row.index
                            threadList.forceActiveFocus()
                            if (mouse.button === Qt.RightButton) {
                                if (!row.isSelected)
                                    backend.focusThreadWithoutRead(row.threadId)
                                threadContextMenu.popup(rowMouse, mouse.x, mouse.y)
                                return
                            }
                            if (mouse.button === Qt.LeftButton) {
                                if (mouse.modifiers & Qt.ShiftModifier) {
                                    backend.selectThreadRangeTo(row.threadId, (mouse.modifiers & Qt.ControlModifier) !== 0)
                                } else if (mouse.modifiers & Qt.ControlModifier) {
                                    backend.toggleThreadSelection(row.threadId)
                                } else {
                                    backend.selectThread(row.threadId)
                                }
                            }
                        }
                        onDoubleClicked: function(mouse) {
                            if (mouse.button !== Qt.LeftButton)
                                return
                            if ((mouse.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) !== 0)
                                return
                            threadList.currentIndex = row.index
                            threadList.forceActiveFocus()
                            if (row.hasDraft)
                                backend.openDraftForThread(row.threadId)
                        }
                    }
                }
            }

            ScrollEdgeFades {
                id: threadScrollFades
                objectName: "threadScrollFades"
                anchors.fill: threadList
                target: threadList
                fadeColor: theme.background
                topFadeObjectName: "threadListTopFade"
                bottomFadeObjectName: "threadListBottomFade"
            }

            // Empty state
            ColumnLayout {
                anchors.centerIn: parent
                width: Math.min(parent.width - 40, 300)
                spacing: 12
                visible: threadList.count === 0

                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    text: !backend.hasAccounts
                          ? qsTr("No mailboxes connected yet")
                          : (backend.searchQuery.length > 0
                             ? qsTr("No messages match your search")
                             : qsTr("No conversations here"))
                    color: theme.textMuted
                    font.pixelSize: theme.textSize + 1
                }

                AccentButton {
                    visible: !backend.hasAccounts
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Add Fastmail or Gmail")
                    highlighted: true
                    onClicked: {
                        backend.setSettingsTab(0)
                        backend.setSettingsOpen(true)
                    }
                }

                AccentButton {
                    objectName: "emptyStateClearSearchButton"
                    visible: backend.hasAccounts && backend.searchQuery.length > 0
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Clear search")
                    onClicked: {
                        root.forceActiveFocus()
                        backend.setSearchQuery("")
                    }
                }
            }
        }

        ScrollPositionBar {
            id: threadScrollPositionBar
            objectName: "threadScrollPositionBar"
            target: threadList
            metrics: threadScrollFades
            showItemRange: true
            positionLabelObjectName: "threadScrollPosLabel"
            rangeLabelObjectName: "threadScrollRangeLabel"
            topButtonObjectName: "threadScrollTopBtn"
            bottomButtonObjectName: "threadScrollBottomBtn"
        }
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
        id: threadContextMenu
        objectName: "threadContextMenu"
        padding: 4

        background: Rectangle {
            implicitWidth: 228
            color: theme.surfaceRaised
            border.color: theme.borderStrong
            border.width: 1
            radius: theme.radius
        }

        ThemedMenuItem {
            itemVisible: !backend.selectedThreadsAllInTrash
            text: qsTr("Archive")
            onTriggered: backend.archiveSelected()
        }
        ThemedMenuItem {
            itemVisible: backend.selectedThreadsAnyInTrash
            text: qsTr("Restore")
            onTriggered: backend.untrashSelected()
        }
        ThemedMenuItem {
            text: backend.selectedThreadsAllInTrash ? qsTr("Delete Forever") : qsTr("Trash")
            onTriggered: backend.trashSelected()
        }
        ThemedMenuItem {
            itemVisible: backend.selectedThreadsAnyUnread
            text: qsTr("Mark as read")
            onTriggered: backend.markSelectedRead()
        }
        ThemedMenuItem {
            itemVisible: backend.selectedThreadsAnyRead
            text: qsTr("Mark as unread")
            onTriggered: backend.markSelectedUnread()
        }
        ThemedMenuItem {
            itemVisible: backend.selectedThreadsAnyUnstarred
            text: qsTr("Star")
            onTriggered: backend.starSelected(true)
        }
        ThemedMenuItem {
            itemVisible: backend.selectedThreadsAnyStarred
            text: qsTr("Unstar")
            onTriggered: backend.starSelected(false)
        }
        ThemedMenuItem {
            enabled: backend.selectedThreadsSameAccount
            text: qsTr("Labels")
            onTriggered: root.requestOpenLabelPicker()
        }
        ThemedMenuItem {
            text: qsTr("Spam")
            onTriggered: backend.markSpamSelected()
        }
    }
}
