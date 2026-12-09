import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

Popup {
    id: root
    objectName: "composeOverlay"
    property bool rightToLeft: false

    anchors.centerIn: Overlay.overlay
    width: Math.min(parent ? parent.width - 64 : 760, 760)
    height: Math.min(parent ? parent.height - 64 : 620, 620)
    visible: backend.composeOpen
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    padding: 0
    onClosed: if (backend.composeOpen) backend.closeCompose()

    Overlay.modal: Rectangle {
        color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
    }

    background: Rectangle {
        color: theme.background
        border.color: theme.borderStrong
        border.width: 1
        radius: theme.radius
    }

    function wrapSelection(prefix, suffix) {
        let s = bodyEditor.selectionStart
        let e = bodyEditor.selectionEnd
        if (e > s) {
            let sel = bodyEditor.text.slice(s, e)
            bodyEditor.remove(s, e)
            bodyEditor.insert(s, prefix + sel + suffix)
        } else {
            let pos = bodyEditor.cursorPosition
            bodyEditor.insert(pos, prefix + suffix)
            bodyEditor.cursorPosition = pos + prefix.length
        }
        backend.setComposeBodyHtml(bodyEditor.text)
        bodyEditor.forceActiveFocus()
    }

    function quoteSelection() {
        let txt = bodyEditor.text
        let s = bodyEditor.selectionStart
        let e = bodyEditor.selectionEnd
        let lineStart = txt.lastIndexOf("\n", Math.max(0, s - 1))
        lineStart = lineStart < 0 ? 0 : lineStart + 1
        let lineEnd = txt.indexOf("\n", e)
        if (lineEnd < 0)
            lineEnd = txt.length
        let slice = txt.slice(lineStart, lineEnd)
        let quoted = slice.split("\n").map(function(line) { return "> " + line }).join("\n")
        bodyEditor.remove(lineStart, lineEnd)
        bodyEditor.insert(lineStart, quoted)
        backend.setComposeBodyHtml(bodyEditor.text)
        bodyEditor.forceActiveFocus()
    }

    onVisibleChanged: if (visible) {
        bodyEditor.text = backend.composeBodyHtml
        bodyEditor.cursorPosition = 0
        if (toField.text.length === 0)
            toField.forceActiveFocus()
        else
            bodyEditor.forceActiveFocus()
    }
    onOpened: {
        bodyEditor.cursorPosition = 0
        if (toField.text.length === 0)
            toField.forceActiveFocus()
        else
            bodyEditor.forceActiveFocus()
    }

    Connections {
        target: backend
        function onComposeChanged() {
            if (backend.composeOpen && bodyEditor.text !== backend.composeBodyHtml && !bodyEditor.activeFocus)
                bodyEditor.text = backend.composeBodyHtml
        }
    }

    Shortcut {
        sequence: "Ctrl+Return"
        enabled: root.visible
        onActivated: backend.sendCompose()
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        LayoutMirroring.enabled: root.rightToLeft
        LayoutMirroring.childrenInherit: true

        // Header bar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 42
            color: theme.surfaceMuted

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 12
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    text: backend.composeSubject.length > 0 ? backend.composeSubject : qsTr("New Message")
                    font.bold: true
                    elide: Text.ElideRight
                }
                Label {
                    text: backend.composeDraftSavedText
                    font.pixelSize: Math.max(11, theme.textSize - 2)
                    color: theme.textFaint
                }
                AccentButton {
                    text: qsTr("Save and Close")
                    flat: true
                    onClicked: backend.closeCompose()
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

        // Address fields
        ColumnLayout {
            Layout.fillWidth: true
            Layout.margins: 14
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Label { Layout.preferredWidth: 68; text: qsTr("From"); color: theme.textMuted }
                ComboBox {
                    id: fromBox
                    Layout.fillWidth: true
                    implicitHeight: 32
                    topInset: 0
                    bottomInset: 0
                    leftPadding: 10
                    rightPadding: 28
                    font.pixelSize: theme.textSize
                    model: backend.identitiesModel
                    textRole: "formatted"
                    currentIndex: backend.composeIdentityIndex
                    Material.roundedScale: theme.radius
                    background: Rectangle {
                        color: theme.background
                        border.color: fromBox.activeFocus || fromBox.popup.visible ? theme.accent : theme.borderColor
                        border.width: 1
                        radius: Math.min(4, theme.radius)
                    }
                    onActivated: function(idx) { backend.setComposeIdentityIndex(idx) }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Label { Layout.preferredWidth: 68; text: qsTr("To"); color: theme.textMuted }
                FlatTextField {
                    id: toField
                    objectName: "composeToField"
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: backend.composeTo
                    placeholderText: qsTr("recipient@example.com")
                    onTextEdited: {
                        backend.setComposeTo(text)
                        var parts = text.split(",")
                        var q = parts[parts.length - 1].trim()
                        if (q.length >= 1) {
                            backend.searchCorrespondents(q)
                            corrPopup.open()
                        } else {
                            corrPopup.close()
                        }
                    }

                    Popup {
                        id: corrPopup
                        y: parent.height + 2
                        width: parent.width
                        height: Math.min(180, corrList.contentHeight + 8)
                        visible: false
                        padding: 4
                        background: Rectangle {
                            color: theme.surfaceRaised
                            border.color: theme.borderStrong
                            radius: theme.radius
                        }
                        ListView {
                            id: corrList
                            anchors.fill: parent
                            clip: true
                            model: backend.correspondentModel
                            delegate: Rectangle {
                                required property string display
                                width: ListView.view.width
                                height: 28
                                color: corrHover.containsMouse ? theme.selectionBg : "transparent"
                                Label {
                                    anchors.fill: parent
                                    anchors.leftMargin: 8
                                    verticalAlignment: Text.AlignVCenter
                                    text: display
                                    elide: Text.ElideRight
                                }
                                MouseArea {
                                    id: corrHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onClicked: {
                                        var idx = toField.text.lastIndexOf(",")
                                        var prefix = idx >= 0 ? toField.text.slice(0, idx + 1) + " " : ""
                                        var nextVal = prefix + display + ", "
                                        toField.text = nextVal
                                        backend.setComposeTo(nextVal)
                                        corrPopup.close()
                                    }
                                }
                            }
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Label { Layout.preferredWidth: 68; text: qsTr("Cc / Bcc"); color: theme.textMuted }
                FlatTextField {
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: backend.composeCc
                    placeholderText: qsTr("Cc")
                    onTextEdited: backend.setComposeCc(text)
                }
                FlatTextField {
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: backend.composeBcc
                    placeholderText: qsTr("Bcc")
                    onTextEdited: backend.setComposeBcc(text)
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Label { Layout.preferredWidth: 68; text: qsTr("Subject"); color: theme.textMuted }
                FlatTextField {
                    id: subjectField
                    objectName: "composeSubjectField"
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: backend.composeSubject
                    placeholderText: qsTr("Subject")
                    onTextEdited: backend.setComposeSubject(text)
                }
            }

            // Simple formatting strip
            RowLayout {
                Layout.fillWidth: true
                spacing: 4
                AccentButton {
                    text: "B"
                    font.bold: true
                    flat: true
                    onClicked: root.wrapSelection("**", "**")
                }
                AccentButton {
                    text: "I"
                    font.italic: true
                    flat: true
                    onClicked: root.wrapSelection("*", "*")
                }
                AccentButton {
                    text: "Quote"
                    flat: true
                    onClicked: root.quoteSelection()
                }
                Item { Layout.fillWidth: true }
                AccentButton {
                    text: qsTr("Attach File")
                    flat: true
                    onClicked: backend.addComposeAttachment()
                }
            }
        }

        // Body editor
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 14
            Layout.rightMargin: 14
            color: theme.surfaceMuted
            border.color: bodyEditor.activeFocus ? theme.accent : theme.borderColor
            border.width: 1
            radius: Math.min(4, theme.radius)
            clip: true

            ScrollView {
                anchors.fill: parent
                anchors.margins: 1
                contentWidth: availableWidth
                ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

                T.TextArea {
                    id: bodyEditor
                    objectName: "composeBodyEditor"
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.Wrap
                    selectByMouse: true
                    padding: 12
                    color: theme.foreground
                    selectionColor: theme.accent
                    selectedTextColor: theme.accentForeground
                    font.pixelSize: theme.textSize
                    onTextChanged: {
                        if (activeFocus)
                            backend.setComposeBodyHtml(text)
                    }
                }
            }
        }

        // Attachment chips
        Flow {
            Layout.fillWidth: true
            Layout.leftMargin: 14
            Layout.rightMargin: 14
            Layout.topMargin: 6
            visible: composeAttachmentsRepeater.count > 0
            spacing: 6

            Repeater {
                id: composeAttachmentsRepeater
                model: backend.composeAttachmentsModel
                delegate: Rectangle {
                    required property int index
                    required property string filename
                    required property string sizeText
                    implicitWidth: chipRow.implicitWidth + 14
                    implicitHeight: 24
                    color: theme.surfaceRaised
                    border.color: theme.borderColor
                    radius: Math.min(3, theme.radius)

                    Row {
                        id: chipRow
                        anchors.centerIn: parent
                        spacing: 6
                        Label { text: filename; font.pixelSize: Math.max(11, theme.textSize - 2) }
                        Label { text: sizeText; font.family: theme.fontMono; font.pixelSize: Math.max(10, theme.textSize - 3); color: theme.textFaint }
                        Label {
                            text: "✕"
                            color: theme.danger
                            MouseArea {
                                anchors.fill: parent
                                onClicked: backend.removeComposeAttachment(index)
                            }
                        }
                    }
                }
            }
        }

        // Error + Footer
        Label {
            Layout.fillWidth: true
            Layout.leftMargin: 14
            Layout.rightMargin: 14
            Layout.topMargin: 6
            visible: backend.composeError.length > 0
            text: backend.composeError
            color: theme.danger
            wrapMode: Text.Wrap
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 14
            spacing: 8

            AccentButton {
                text: qsTr("Discard")
                flat: true
                onClicked: backend.discardCompose()
            }

            Item { Layout.fillWidth: true }

            AccentButton {
                text: backend.composeSending ? qsTr("Sending...") : qsTr("Send (Ctrl+Enter)")
                enabled: !backend.composeSending
                highlighted: true
                onClicked: backend.sendCompose()
            }
        }
    }
}
