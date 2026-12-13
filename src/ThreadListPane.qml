import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Rectangle {
    id: root
    color: theme.background
    property alias listView: threadList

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
                    required property string scamRisk

                    readonly property bool selected: backend.selectedThreadId === threadId
                    readonly property bool unread: unreadCount > 0

                    width: ListView.view.width
                    height: col.implicitHeight + 16
                    color: selected
                           ? theme.selectionBg
                           : (rowMouse.containsMouse ? theme.surfaceRaised : "transparent")

                    ColumnLayout {
                        id: col
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.leftMargin: 14
                        anchors.rightMargin: 14
                        anchors.topMargin: 8
                        spacing: 3

                        // Line 1: unread dot, sender, star/att/count, mono timestamp
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 6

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
                        onClicked: {
                            threadList.currentIndex = row.index
                            threadList.forceActiveFocus()
                            backend.selectThread(row.threadId)
                        }
                        onDoubleClicked: {
                            threadList.currentIndex = row.index
                            threadList.forceActiveFocus()
                            if (row.hasDraft)
                                backend.openDraftForThread(row.threadId)
                        }
                    }
                }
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
    }

    // Trailing 1px hairline
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: 1
        color: theme.borderColor
    }
}
