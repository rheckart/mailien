import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Rectangle {
    id: root
    color: theme.background

    signal requestOpenLabelPicker()

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        visible: backend.selectedThreadId.length > 0

        // Thread Header + Action Bar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: headerCol.implicitHeight + 20
            color: theme.background

            ColumnLayout {
                id: headerCol
                anchors.fill: parent
                anchors.leftMargin: 20
                anchors.rightMargin: 20
                anchors.topMargin: 12
                anchors.bottomMargin: 8
                spacing: 8

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 10

                    Label {
                        Layout.fillWidth: true
                        text: backend.selectedThreadSubject.length > 0 ? backend.selectedThreadSubject : qsTr("(no subject)")
                        font.pixelSize: theme.textSize + 5
                        font.bold: true
                        wrapMode: Text.Wrap
                    }

                    AccentButton {
                        text: backend.selectedThreadIsStarred ? "★" : "☆"
                        flat: true
                        onClicked: backend.toggleStarSelected()
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Star (s)")
                    }
                }

                // Labels strip (wraps cleanly on narrow panes)
                Flow {
                    Layout.fillWidth: true
                    spacing: 6

                    Repeater {
                        model: backend.selectedThreadLabels
                        delegate: Rectangle {
                            required property var modelData
                            implicitWidth: lbRow.implicitWidth + 12
                            implicitHeight: 22
                            radius: Math.min(4, theme.radius)
                            color: theme.surfaceMuted
                            border.color: modelData.color && modelData.color.length > 0
                                          ? modelData.color
                                          : theme.borderStrong

                            Row {
                                id: lbRow
                                anchors.centerIn: parent
                                spacing: 5
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 7
                                    height: 7
                                    radius: 4
                                    color: modelData.color && modelData.color.length > 0
                                           ? modelData.color
                                           : theme.accent
                                }
                                Label {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: modelData.fullPath || modelData.name
                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                    color: theme.foreground
                                }
                            }
                        }
                    }

                    AccentButton {
                        text: qsTr("+ Label")
                        flat: true
                        implicitHeight: 24
                        onClicked: root.requestOpenLabelPicker()
                    }
                }

                // Action Toolbar (wraps cleanly in any language / width)
                Flow {
                    Layout.fillWidth: true
                    spacing: 6

                    AccentButton {
                        text: qsTr("Reply")
                        highlighted: true
                        onClicked: backend.openReply(false)
                    }
                    AccentButton {
                        text: qsTr("Reply All")
                        onClicked: backend.openReply(true)
                    }
                    AccentButton {
                        text: qsTr("Forward")
                        onClicked: backend.openForward()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadInTrash
                        text: qsTr("Archive")
                        onClicked: backend.archiveSelected()
                    }
                    AccentButton {
                        visible: backend.selectedThreadInTrash
                        text: qsTr("Restore")
                        onClicked: backend.untrashSelected()
                    }
                    AccentButton {
                        text: backend.selectedThreadInTrash ? qsTr("Delete Forever") : qsTr("Trash")
                        onClicked: backend.trashSelected()
                    }
                    AccentButton {
                        text: backend.selectedThreadIsUnread ? qsTr("Read") : qsTr("Unread")
                        flat: true
                        onClicked: backend.toggleReadSelected()
                    }
                    AccentButton {
                        text: qsTr("Spam")
                        flat: true
                        onClicked: backend.markSpamSelected()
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

        // Conversation Messages
        ListView {
            id: msgList
            objectName: "threadMessagesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: backend.threadMessagesModel
            spacing: 10
            topMargin: 14
            bottomMargin: 24

            delegate: Item {
                id: msgDelegate
                required property int index
                required property string messageId
                required property string fromName
                required property string fromEmail
                required property string toText
                required property string ccText
                required property string dateText
                required property string snippet
                required property string bodyHtml
                required property string rawBodyHtml
                required property bool hasRemoteImages
                required property bool expanded
                required property var attachments

                width: ListView.view.width
                height: card.implicitHeight

                Rectangle {
                    id: card
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 20
                    anchors.rightMargin: 20
                    implicitHeight: cardCol.implicitHeight + 24
                    radius: Math.min(4, theme.radius)
                    color: msgDelegate.expanded ? theme.background : theme.surfaceMuted
                    border.color: theme.borderColor
                    border.width: 1

                    ColumnLayout {
                        id: cardCol
                        anchors.fill: parent
                        anchors.margins: 12
                        spacing: 10

                        // Sender header (click toggles expand/collapse)
                        Item {
                            Layout.fillWidth: true
                            implicitHeight: senderRow.implicitHeight

                            RowLayout {
                                id: senderRow
                                anchors.left: parent.left
                                anchors.right: parent.right
                                spacing: 10

                                Rectangle {
                                    Layout.preferredWidth: 28
                                    Layout.preferredHeight: 28
                                    radius: 14
                                    color: theme.surfaceRaised
                                    border.color: theme.borderStrong

                                    Label {
                                        anchors.centerIn: parent
                                        text: msgDelegate.fromName.length > 0 ? msgDelegate.fromName.charAt(0).toUpperCase() : "?"
                                        font.bold: true
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        color: theme.accent
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 1

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 6
                                        Label {
                                            text: msgDelegate.fromName
                                            font.bold: true
                                            font.pixelSize: theme.textSize
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: msgDelegate.fromEmail.length > 0 ? ("<" + msgDelegate.fromEmail + ">") : ""
                                            font.family: theme.fontMono
                                            font.pixelSize: Math.max(11, theme.textSize - 2)
                                            color: theme.textFaint
                                            elide: Text.ElideRight
                                        }
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        visible: msgDelegate.expanded
                                        text: msgDelegate.ccText.length > 0
                                              ? qsTr("To: %1  •  Cc: %2").arg(msgDelegate.toText, msgDelegate.ccText)
                                              : qsTr("To: %1").arg(msgDelegate.toText)
                                        font.pixelSize: Math.max(11, theme.textSize - 2)
                                        color: theme.textMuted
                                        elide: Text.ElideRight
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        visible: !msgDelegate.expanded
                                        text: msgDelegate.snippet
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        color: theme.textMuted
                                        elide: Text.ElideRight
                                    }
                                }

                                Label {
                                    text: msgDelegate.dateText
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                    color: theme.textFaint
                                }
                            }

                            MouseArea {
                                anchors.fill: parent
                                onClicked: backend.toggleThreadMessageExpanded(msgDelegate.index)
                            }
                        }

                        // Remote images notice bar
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 34
                            visible: msgDelegate.expanded && msgDelegate.hasRemoteImages && !backend.remoteImagesShown
                            color: theme.surfaceRaised
                            border.color: theme.borderStrong
                            radius: Math.min(4, theme.radius)

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 10
                                spacing: 8

                                Label {
                                    Layout.fillWidth: true
                                    text: qsTr("Remote images are blocked to protect your privacy.")
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                    color: theme.textMuted
                                    elide: Text.ElideRight
                                }
                                AccentButton {
                                    text: qsTr("Load Images")
                                    implicitHeight: 24
                                    onClicked: backend.allowRemoteImagesForThread()
                                }
                            }
                        }

                        // Body: WebEngineView in desktop mode, TextEdit offscreen or on loader error
                        Loader {
                            id: webBodyLoader
                            Layout.fillWidth: true
                            Layout.preferredHeight: item ? (item as Item).implicitHeight : 200
                            visible: msgDelegate.expanded && backend.webEngineAvailable && status !== Loader.Error
                            active: msgDelegate.expanded && backend.webEngineAvailable
                            source: "qrc:/HtmlWebView.qml"
                        }

                        Binding {
                            target: webBodyLoader.item
                            property: "htmlContent"
                            value: msgDelegate.bodyHtml
                            when: webBodyLoader.status === Loader.Ready
                        }

                        TextEdit {
                            Layout.fillWidth: true
                            visible: msgDelegate.expanded && (!backend.webEngineAvailable || webBodyLoader.status === Loader.Error)
                            readOnly: true
                            selectByMouse: true
                            textFormat: TextEdit.RichText
                            wrapMode: TextEdit.Wrap
                            text: visible ? msgDelegate.rawBodyHtml : ""
                            color: theme.foreground
                            font.pixelSize: theme.textSize + 1
                            onLinkActivated: function(link) { backend.openExternalLink(link) }
                        }

                        // Attachments strip
                        Flow {
                            Layout.fillWidth: true
                            visible: msgDelegate.expanded && msgDelegate.attachments.length > 0
                            spacing: 8

                            Repeater {
                                model: msgDelegate.attachments
                                delegate: Rectangle {
                                    required property var modelData
                                    implicitWidth: attRow.implicitWidth + 16
                                    implicitHeight: 30
                                    radius: Math.min(4, theme.radius)
                                    color: theme.surfaceMuted
                                    border.color: theme.borderColor

                                    RowLayout {
                                        id: attRow
                                        anchors.centerIn: parent
                                        spacing: 8

                                        Label {
                                            text: modelData.filename
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            text: modelData.sizeText
                                            font.family: theme.fontMono
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: theme.textFaint
                                        }
                                        AccentButton {
                                            text: qsTr("Open")
                                            flat: true
                                            implicitHeight: 24
                                            onClicked: backend.openAttachment(modelData.id, modelData.filename)
                                        }
                                        AccentButton {
                                            text: qsTr("Save")
                                            flat: true
                                            implicitHeight: 24
                                            onClicked: backend.saveAttachment(modelData.id, modelData.filename)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Empty reading pane state
    Label {
        anchors.centerIn: parent
        visible: backend.selectedThreadId.length === 0
        text: qsTr("Select a conversation to read")
        color: theme.textFaint
        font.pixelSize: theme.textSize + 1
    }
}
