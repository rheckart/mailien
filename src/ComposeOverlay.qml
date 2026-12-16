import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

Popup {
    id: root
    objectName: "composeOverlay"
    property bool rightToLeft: false
    property bool linkBarOpen: false
    property int linkSavedCursor: 0
    property int linkSavedSelStart: 0
    property int linkSavedSelEnd: 0

    anchors.centerIn: Overlay.overlay
    width: Math.min(parent ? parent.width - 64 : 800, 800)
    height: Math.min(parent ? parent.height - 64 : 640, 640)
    visible: backend.composeOpen
    modal: true
    focus: true
    closePolicy: linkBarOpen ? Popup.NoAutoClose : Popup.CloseOnEscape
    padding: 0
    onClosed: {
        linkBarOpen = false
        if (backend.composeOpen)
            backend.closeCompose()
    }

    Overlay.modal: Rectangle {
        color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
    }

    background: Rectangle {
        color: theme.background
        border.color: theme.borderStrong
        border.width: 1
        radius: theme.radius
    }

    function openLinkBar() {
        linkSavedCursor = bodyEditor.cursorPosition
        linkSavedSelStart = bodyEditor.selectionStart
        linkSavedSelEnd = bodyEditor.selectionEnd
        backend.composeEditor.updateCursor(linkSavedCursor, linkSavedSelStart, linkSavedSelEnd)
        let existingHref = backend.composeEditor.currentLinkHref
        let existingText = backend.composeEditor.currentLinkText
        let selText = backend.composeEditor.selectedText
        linkTextField.text = existingHref.length > 0 ? existingText : selText.trim()
        linkUrlField.text = existingHref
        linkBarOpen = true
        linkUrlField.forceActiveFocus()
        if (linkUrlField.text.length > 0)
            linkUrlField.selectAll()
    }

    function closeLinkBar() {
        linkBarOpen = false
        bodyEditor.forceActiveFocus()
        backend.composeEditor.updateCursor(bodyEditor.cursorPosition, bodyEditor.selectionStart, bodyEditor.selectionEnd)
    }

    function submitLinkBar() {
        if (linkUrlField.text.trim().length === 0)
            return
        backend.composeEditor.updateCursor(linkSavedCursor, linkSavedSelStart, linkSavedSelEnd)
        backend.composeEditor.applyLink(linkUrlField.text, linkTextField.text)
        linkBarOpen = false
        bodyEditor.forceActiveFocus()
    }

    function runFormatAction(fn) {
        backend.composeEditor.updateCursor(bodyEditor.cursorPosition, bodyEditor.selectionStart, bodyEditor.selectionEnd)
        fn()
        bodyEditor.forceActiveFocus()
    }

    function syncFieldsFromBackend(force) {
        if (force || (!toField.activeFocus && toField.text !== backend.composeTo))
            toField.text = backend.composeTo
        if (force || (!ccField.activeFocus && ccField.text !== backend.composeCc))
            ccField.text = backend.composeCc
        if (force || (!bccField.activeFocus && bccField.text !== backend.composeBcc))
            bccField.text = backend.composeBcc
        if (force || (!subjectField.activeFocus && subjectField.text !== backend.composeSubject))
            subjectField.text = backend.composeSubject
        if (fromBox.currentIndex !== backend.composeIdentityIndex)
            fromBox.currentIndex = backend.composeIdentityIndex
    }

    onVisibleChanged: if (visible) {
        linkBarOpen = false
        syncFieldsFromBackend(true)
        bodyEditor.cursorPosition = 0
        bodyFlickable.contentY = 0
        backend.composeEditor.updateCursor(0, 0, 0)
        if (toField.text.length === 0)
            toField.forceActiveFocus()
        else
            bodyEditor.forceActiveFocus()
    }
    onOpened: {
        linkBarOpen = false
        syncFieldsFromBackend(true)
        bodyEditor.cursorPosition = 0
        bodyFlickable.contentY = 0
        backend.composeEditor.updateCursor(0, 0, 0)
        if (toField.text.length === 0)
            toField.forceActiveFocus()
        else
            bodyEditor.forceActiveFocus()
    }

    Connections {
        target: backend
        function onComposeChanged() {
            if (backend.composeOpen)
                root.syncFieldsFromBackend(false)
        }
    }

    Connections {
        target: backend.composeEditor
        function onCursorMovedByEditor(newPos) {
            bodyEditor.cursorPosition = newPos
        }
    }

    Shortcut {
        sequence: "Ctrl+Return"
        enabled: root.visible && !root.linkBarOpen
        onActivated: backend.sendCompose()
    }
    Shortcut {
        sequence: "Ctrl+B"
        enabled: root.visible && bodyEditor.activeFocus
        onActivated: root.runFormatAction(function() { backend.composeEditor.toggleBold() })
    }
    Shortcut {
        sequence: "Ctrl+I"
        enabled: root.visible && bodyEditor.activeFocus
        onActivated: root.runFormatAction(function() { backend.composeEditor.toggleItalic() })
    }
    Shortcut {
        sequence: "Ctrl+U"
        enabled: root.visible && bodyEditor.activeFocus
        onActivated: root.runFormatAction(function() { backend.composeEditor.toggleUnderline() })
    }
    Shortcut {
        sequence: "Ctrl+K"
        enabled: root.visible && (bodyEditor.activeFocus || root.linkBarOpen)
        onActivated: root.openLinkBar()
    }
    Shortcut {
        sequence: "Escape"
        enabled: root.visible && root.linkBarOpen
        onActivated: root.closeLinkBar()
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
                    text: backend.composeSubject.length > 0
                          ? backend.composeSubject
                          : (backend.composeEditingDraft ? qsTr("Edit Draft") : qsTr("New Message"))
                    font.bold: true
                    elide: Text.ElideRight
                }
                Label {
                    text: backend.composeDraftSavedText
                    font.pixelSize: Math.max(11, theme.textSize - 2)
                    color: theme.textFaint
                }
                AccentButton {
                    objectName: "composeSaveCloseBtn"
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
                            boundsBehavior: Flickable.StopAtBounds

                            FastWheelHandler {
                                flickable: corrList
                                wheelStep: 120
                                touchpadScale: 1.4
                            }

                            ScrollBar.vertical: ThemedScrollBar {}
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
                    id: ccField
                    objectName: "composeCcField"
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: backend.composeCc
                    placeholderText: qsTr("Cc")
                    onTextEdited: backend.setComposeCc(text)
                }
                FlatTextField {
                    id: bccField
                    objectName: "composeBccField"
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

            // Rich formatting toolbar
            RowLayout {
                Layout.fillWidth: true
                spacing: 3

                AccentButton {
                    objectName: "fmtBoldBtn"
                    text: "B"
                    font.bold: true
                    flat: !backend.composeEditor.bold
                    highlighted: backend.composeEditor.bold
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleBold() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Bold (Ctrl+B)")
                }
                AccentButton {
                    objectName: "fmtItalicBtn"
                    text: "I"
                    font.italic: true
                    flat: !backend.composeEditor.italic
                    highlighted: backend.composeEditor.italic
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleItalic() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Italic (Ctrl+I)")
                }
                AccentButton {
                    objectName: "fmtUnderlineBtn"
                    text: "U"
                    font.underline: true
                    flat: !backend.composeEditor.underline
                    highlighted: backend.composeEditor.underline
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleUnderline() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Underline (Ctrl+U)")
                }
                AccentButton {
                    objectName: "fmtStrikeBtn"
                    text: "S"
                    font.strikeout: true
                    flat: !backend.composeEditor.strikethrough
                    highlighted: backend.composeEditor.strikethrough
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleStrikethrough() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Strikethrough")
                }

                Rectangle { Layout.preferredWidth: 1; Layout.preferredHeight: 16; color: theme.borderColor }

                AccentButton {
                    objectName: "fmtBulletBtn"
                    text: "•"
                    flat: !backend.composeEditor.bulletList
                    highlighted: backend.composeEditor.bulletList
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleBulletList() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Bulleted list")
                }
                AccentButton {
                    objectName: "fmtNumberBtn"
                    text: "1."
                    flat: !backend.composeEditor.numberedList
                    highlighted: backend.composeEditor.numberedList
                    implicitHeight: 26
                    leftPadding: 7; rightPadding: 7
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleNumberedList() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Numbered list")
                }
                AccentButton {
                    objectName: "fmtQuoteBtn"
                    text: qsTr("Quote")
                    flat: !backend.composeEditor.blockquote
                    highlighted: backend.composeEditor.blockquote
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleBlockquote() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Quote")
                }
                AccentButton {
                    objectName: "fmtCodeBtn"
                    text: "</>"
                    font.family: theme.fontMono
                    flat: !backend.composeEditor.inlineCode
                    highlighted: backend.composeEditor.inlineCode
                    implicitHeight: 26
                    leftPadding: 7; rightPadding: 7
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.toggleInlineCode() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Inline code")
                }

                Rectangle { Layout.preferredWidth: 1; Layout.preferredHeight: 16; color: theme.borderColor }

                AccentButton {
                    objectName: "fmtLinkBtn"
                    text: qsTr("Link")
                    flat: backend.composeEditor.currentLinkHref.length === 0 && !root.linkBarOpen
                    highlighted: backend.composeEditor.currentLinkHref.length > 0 || root.linkBarOpen
                    implicitHeight: 26
                    leftPadding: 8; rightPadding: 8
                    focusPolicy: Qt.NoFocus
                    onClicked: root.openLinkBar()
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Insert or edit link (Ctrl+K)")
                }
                AccentButton {
                    objectName: "fmtClearBtn"
                    text: "Tx"
                    flat: true
                    implicitHeight: 26
                    leftPadding: 7; rightPadding: 7
                    focusPolicy: Qt.NoFocus
                    onClicked: root.runFormatAction(function() { backend.composeEditor.clearFormatting() })
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Clear formatting")
                }

                Item { Layout.fillWidth: true }

                AccentButton {
                    text: qsTr("Attach File")
                    flat: true
                    implicitHeight: 26
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.addComposeAttachment()
                }
            }

            // Inline link editor bar (Ctrl+K or Link button)
            Rectangle {
                id: linkBar
                objectName: "composeLinkBar"
                Layout.fillWidth: true
                implicitHeight: linkBarRow.implicitHeight + 12
                visible: root.linkBarOpen
                color: theme.surfaceRaised
                border.color: theme.accent
                border.width: 1
                radius: Math.min(4, theme.radius)

                RowLayout {
                    id: linkBarRow
                    anchors.fill: parent
                    anchors.margins: 6
                    spacing: 6

                    FlatTextField {
                        id: linkTextField
                        objectName: "linkTextField"
                        Layout.preferredWidth: 180
                        implicitHeight: 28
                        placeholderText: qsTr("Link text")
                        onAccepted: root.submitLinkBar()
                    }
                    FlatTextField {
                        id: linkUrlField
                        objectName: "linkUrlField"
                        Layout.fillWidth: true
                        implicitHeight: 28
                        placeholderText: qsTr("https://example.com")
                        onAccepted: root.submitLinkBar()
                    }
                    AccentButton {
                        objectName: "linkApplyBtn"
                        text: qsTr("Apply")
                        highlighted: true
                        implicitHeight: 28
                        enabled: linkUrlField.text.trim().length > 0
                        onClicked: root.submitLinkBar()
                    }
                    AccentButton {
                        objectName: "linkRemoveBtn"
                        visible: backend.composeEditor.currentLinkHref.length > 0
                        text: qsTr("Remove")
                        flat: true
                        implicitHeight: 28
                        onClicked: {
                            backend.composeEditor.updateCursor(root.linkSavedCursor, root.linkSavedSelStart, root.linkSavedSelEnd)
                            backend.composeEditor.removeLink()
                            root.closeLinkBar()
                        }
                    }
                    AccentButton {
                        text: qsTr("Cancel")
                        flat: true
                        implicitHeight: 28
                        onClicked: root.closeLinkBar()
                    }
                }
            }
        }

        // Body editor (WYSIWYG rich text)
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

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 1
                spacing: 0

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    Flickable {
                        id: bodyFlickable
                        objectName: "composeBodyFlickable"
                        anchors.fill: parent
                        clip: true
                        contentWidth: width
                        contentHeight: Math.max(height, bodyEditor.contentHeight + bodyEditor.topPadding + bodyEditor.bottomPadding)
                        boundsBehavior: Flickable.StopAtBounds
                        flickableDirection: Flickable.VerticalFlick
                        maximumFlickVelocity: 5000
                        flickDeceleration: 1800

                        FastWheelHandler {
                            flickable: bodyFlickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        function ensureCursorVisible(rect) {
                            let maxY = Math.max(0, contentHeight - height)
                            if (contentY > rect.y - 12)
                                contentY = Math.max(0, rect.y - 12)
                            else if (contentY + height < rect.y + rect.height + 12)
                                contentY = Math.min(maxY, rect.y + rect.height + 12 - height)
                        }

                        onContentHeightChanged: {
                            let maxY = Math.max(0, contentHeight - height)
                            if (contentY > maxY)
                                contentY = maxY
                        }

                        ScrollBar.vertical: ThemedScrollBar {
                            id: bodyScrollBar
                            objectName: "composeBodyScrollBar"
                        }

                        T.TextArea {
                            id: bodyEditor
                            objectName: "composeBodyEditor"
                            width: bodyFlickable.width
                            height: Math.max(bodyFlickable.height, contentHeight + topPadding + bottomPadding)
                            textFormat: TextEdit.RichText
                            wrapMode: TextEdit.Wrap
                            selectByMouse: true
                            persistentSelection: true
                            padding: 12
                            rightPadding: 18
                            color: theme.foreground
                            selectionColor: theme.accent
                            selectedTextColor: theme.accentForeground
                            font.pixelSize: theme.textSize
                            Component.onCompleted: backend.composeEditor.attach(bodyEditor.textDocument)
                            onCursorPositionChanged: if (!root.linkBarOpen) backend.composeEditor.updateCursor(cursorPosition, selectionStart, selectionEnd)
                            onSelectionStartChanged: if (!root.linkBarOpen) backend.composeEditor.updateCursor(cursorPosition, selectionStart, selectionEnd)
                            onSelectionEndChanged: if (!root.linkBarOpen) backend.composeEditor.updateCursor(cursorPosition, selectionStart, selectionEnd)
                            onCursorRectangleChanged: bodyFlickable.ensureCursorVisible(cursorRectangle)
                            onLinkActivated: function(link) { backend.openExternalLink(link) }
                        }
                    }

                    ScrollEdgeFades {
                        anchors.fill: bodyFlickable
                        target: bodyFlickable
                        fadeColor: theme.surfaceMuted
                    }
                }

                // Active link inspector strip when cursor is inside a hyperlink
                Rectangle {
                    id: activeLinkStrip
                    objectName: "activeLinkStrip"
                    Layout.fillWidth: true
                    Layout.preferredHeight: 30
                    visible: !root.linkBarOpen && backend.composeEditor.currentLinkHref.length > 0
                    color: theme.surfaceRaised

                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        height: 1
                        color: theme.borderColor
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 8
                        spacing: 6

                        Label {
                            text: qsTr("Link:")
                            font.pixelSize: Math.max(11, theme.textSize - 2)
                            color: theme.textMuted
                        }
                        Label {
                            Layout.fillWidth: true
                            text: backend.composeEditor.currentLinkHref
                            font.family: theme.fontMono
                            font.pixelSize: Math.max(11, theme.textSize - 2)
                            color: theme.accent
                            elide: Text.ElideRight
                        }
                        AccentButton {
                            text: qsTr("Open")
                            flat: true
                            implicitHeight: 22
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.openExternalLink(backend.composeEditor.currentLinkHref)
                        }
                        AccentButton {
                            text: qsTr("Edit")
                            flat: true
                            implicitHeight: 22
                            focusPolicy: Qt.NoFocus
                            onClicked: root.openLinkBar()
                        }
                        AccentButton {
                            text: qsTr("Remove")
                            flat: true
                            implicitHeight: 22
                            focusPolicy: Qt.NoFocus
                            onClicked: root.runFormatAction(function() { backend.composeEditor.removeLink() })
                        }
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
                objectName: "composeDiscardBtn"
                text: qsTr("Discard")
                flat: true
                onClicked: backend.discardCompose()
            }

            Item { Layout.fillWidth: true }

            AccentButton {
                objectName: "composeSendBtn"
                text: backend.composeSending ? qsTr("Sending...") : qsTr("Send (Ctrl+Enter)")
                enabled: !backend.composeSending
                highlighted: true
                onClicked: backend.sendCompose()
            }
        }
    }
}
