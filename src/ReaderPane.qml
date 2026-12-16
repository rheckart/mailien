import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Rectangle {
    id: root
    color: theme.background

    signal requestOpenLabelPicker()

    property string lastThreadId: ""

    function scrollByPage(direction) {
        let step = Math.max(120, Math.round(msgList.height * 0.85))
        msgList.scrollByY(direction * step)
    }

    function scrollToTop() {
        readerScrollFades.scrollToTop()
    }

    function scrollToBottom() {
        readerScrollFades.scrollToBottom()
    }

    Connections {
        target: backend
        function onSelectedThreadChanged() {
            if (backend.selectedThreadId !== root.lastThreadId) {
                root.lastThreadId = backend.selectedThreadId
                msgList.cancelFlick()
                msgList.contentY = 0
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        visible: !backend.hasMultiSelection && backend.selectedThreadId.length > 0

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
                        objectName: "editDraftBtn"
                        visible: backend.selectedThreadHasDraft
                        text: qsTr("Edit Draft")
                        highlighted: true
                        onClicked: backend.openSelectedDraft()
                    }
                    AccentButton {
                        objectName: "discardDraftBtn"
                        visible: backend.selectedThreadIsDraftOnly
                        text: qsTr("Discard Draft")
                        onClicked: backend.discardSelectedDraft()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: qsTr("Reply")
                        highlighted: !backend.selectedThreadHasDraft
                        onClicked: backend.openReply(false)
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: qsTr("Reply All")
                        onClicked: backend.openReply(true)
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: qsTr("Forward")
                        onClicked: backend.openForward()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly && !backend.selectedThreadInTrash
                        text: qsTr("Archive")
                        onClicked: backend.archiveSelected()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly && backend.selectedThreadInTrash
                        text: qsTr("Restore")
                        onClicked: backend.untrashSelected()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: backend.selectedThreadInTrash ? qsTr("Delete Forever") : qsTr("Trash")
                        onClicked: backend.trashSelected()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: backend.selectedThreadIsUnread ? qsTr("Read") : qsTr("Unread")
                        flat: true
                        onClicked: backend.toggleReadSelected()
                    }
                    AccentButton {
                        visible: !backend.selectedThreadIsDraftOnly
                        text: qsTr("Spam")
                        flat: true
                        onClicked: backend.markSpamSelected()
                    }
                    AccentButton {
                        objectName: "manualScamCheckBtn"
                        visible: !backend.selectedThreadIsDraftOnly && backend.scamShieldEnabled
                        text: backend.scamCheckBusy ? qsTr("Checking...") : qsTr("Scam Check")
                        flat: true
                        enabled: !backend.scamCheckBusy
                        onClicked: backend.checkSelectedThreadScam(true)
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Analyze this email with Mailien Scam Shield")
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

        // Sticky Scam Shield warning banner
        Rectangle {
            id: scamShieldBar
            objectName: "scamShieldBar"
            readonly property bool isLikelyScam: backend.selectedThreadScamRisk === "likely_scam"
            readonly property bool isSuspicious: backend.selectedThreadScamRisk === "suspicious"
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? scamBannerCol.implicitHeight + 18 : 0
            visible: backend.scamShieldEnabled && (isLikelyScam || isSuspicious)
            color: isLikelyScam
                   ? Qt.rgba(theme.danger.r, theme.danger.g, theme.danger.b, theme.light ? 0.12 : 0.18)
                   : Qt.rgba(theme.warning.r, theme.warning.g, theme.warning.b, theme.light ? 0.14 : 0.18)

            ColumnLayout {
                id: scamBannerCol
                anchors.fill: parent
                anchors.leftMargin: 20
                anchors.rightMargin: 20
                anchors.topMargin: 9
                anchors.bottomMargin: 9
                spacing: 6

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8

                    Label {
                        text: scamShieldBar.isLikelyScam
                              ? qsTr("Scam Shield: Likely Scam")
                              : qsTr("Scam Shield: Suspicious Email — Double Check")
                        font.bold: true
                        font.pixelSize: theme.textSize
                        color: scamShieldBar.isLikelyScam ? theme.danger : theme.warning
                    }

                    Item { Layout.fillWidth: true }

                    AccentButton {
                        objectName: "scamCheckAiBtn"
                        text: backend.scamCheckBusy ? qsTr("Checking...") : qsTr("Check with AI")
                        implicitHeight: 24
                        enabled: !backend.scamCheckBusy
                        onClicked: backend.checkSelectedThreadScam(true)
                    }
                    AccentButton {
                        objectName: "scamTrustSenderBtn"
                        text: qsTr("Looks Safe (Trust)")
                        implicitHeight: 24
                        onClicked: backend.trustSelectedThreadSender()
                    }
                    AccentButton {
                        objectName: "scamMoveSpamBtn"
                        text: qsTr("Move to Spam")
                        highlighted: scamShieldBar.isLikelyScam
                        implicitHeight: 24
                        onClicked: backend.markSelectedThreadAsScam()
                    }
                }

                Label {
                    Layout.fillWidth: true
                    visible: backend.selectedThreadScamSummary.length > 0
                    text: backend.selectedThreadScamSummary
                    wrapMode: Text.Wrap
                    font.pixelSize: Math.max(11, theme.textSize - 1)
                    color: theme.foreground
                }

                Repeater {
                    model: backend.selectedThreadScamReasons
                    delegate: Label {
                        required property string modelData
                        Layout.fillWidth: true
                        text: "• " + modelData
                        wrapMode: Text.Wrap
                        font.pixelSize: Math.max(11, theme.textSize - 1)
                        color: theme.textMuted
                    }
                }
            }

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: scamShieldBar.isLikelyScam ? theme.danger : theme.warning
                opacity: 0.45
            }
        }

        // Sticky one-time code quick-action bar
        Rectangle {
            id: otpCodeBar
            objectName: "otpCodeBar"
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? Math.max(40, otpNoticeRow.implicitHeight + 12) : 0
            visible: !backend.selectedThreadIsDraftOnly && backend.selectedThreadOtpCode.length > 0
            color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, theme.light ? 0.10 : 0.14)

            RowLayout {
                id: otpNoticeRow
                anchors.fill: parent
                anchors.leftMargin: 20
                anchors.rightMargin: 20
                anchors.topMargin: 6
                anchors.bottomMargin: 6
                spacing: 10

                Label {
                    text: qsTr("One-time code")
                    font.pixelSize: Math.max(11, theme.textSize - 1)
                    color: theme.textMuted
                }

                Rectangle {
                    implicitWidth: otpValueLbl.implicitWidth + 14
                    implicitHeight: 24
                    radius: Math.min(4, theme.radius)
                    color: theme.surfaceRaised
                    border.color: theme.accent
                    border.width: 1

                    Label {
                        id: otpValueLbl
                        objectName: "otpCodeValueLabel"
                        anchors.centerIn: parent
                        text: backend.selectedThreadOtpCode
                        font.family: theme.fontMono
                        font.pixelSize: theme.textSize + 1
                        font.bold: true
                        color: theme.foreground
                    }
                }

                Item { Layout.fillWidth: true }

                AccentButton {
                    objectName: "copyOtpBtn"
                    text: qsTr("Copy code")
                    highlighted: true
                    implicitHeight: 26
                    onClicked: backend.copySelectedOtpCode()
                }

                AccentButton {
                    objectName: "copyAndDeleteOtpBtn"
                    text: backend.selectedThreadInTrash ? qsTr("Copy & delete forever") : qsTr("Copy & delete email")
                    implicitHeight: 26
                    onClicked: backend.copyAndDeleteSelectedOtp()
                }
            }

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: theme.accent
                opacity: 0.45
            }
        }

        // Sticky remote images notice bar (stays visible while scrolling long emails)
        Rectangle {
            id: remoteImagesBar
            objectName: "remoteImagesBar"
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? Math.max(38, remoteNoticeRow.implicitHeight + 12) : 0
            visible: backend.selectedThreadHasRemoteImages && !backend.remoteImagesShown
            color: theme.surfaceRaised

            RowLayout {
                id: remoteNoticeRow
                anchors.fill: parent
                anchors.leftMargin: 20
                anchors.rightMargin: 20
                anchors.topMargin: 6
                anchors.bottomMargin: 6
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    text: qsTr("Remote images are blocked to protect your privacy.")
                    font.pixelSize: Math.max(11, theme.textSize - 1)
                    color: theme.textMuted
                    elide: Text.ElideRight
                }
                AccentButton {
                    objectName: "trustSenderImagesBtn"
                    visible: backend.selectedThreadPrimarySender.length > 0
                    text: qsTr("Always allow sender")
                    implicitHeight: 24
                    onClicked: backend.allowRemoteImagesForSender()
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Always load remote images from %1").arg(backend.selectedThreadPrimarySender)
                }
                AccentButton {
                    objectName: "loadImagesBtn"
                    text: qsTr("Load Images")
                    highlighted: true
                    implicitHeight: 24
                    onClicked: backend.allowRemoteImagesForThread()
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
        Flickable {
            id: msgList
            objectName: "threadMessagesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            contentWidth: width
            contentHeight: msgColumn.height
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.VerticalFlick
            maximumFlickVelocity: 5000
            flickDeceleration: 1800
            readonly property int count: msgRepeater.count

            FastWheelHandler {
                flickable: msgList
                wheelStep: 180
                touchpadScale: 1.6
            }

            function clampContentY() {
                let maxY = Math.max(0, contentHeight - height)
                if (contentY > maxY)
                    contentY = maxY
                else if (contentY < 0)
                    contentY = 0
            }

            function scrollByY(deltaY) {
                let maxY = Math.max(0, contentHeight - height)
                let nextY = Math.max(0, Math.min(maxY, contentY + deltaY))
                if (nextY !== contentY) {
                    cancelFlick()
                    contentY = nextY
                    return true
                }
                return false
            }

            onContentHeightChanged: clampContentY()
            onHeightChanged: clampContentY()

            ScrollBar.vertical: ThemedScrollBar {
                id: readerScrollBar
                objectName: "readerScrollBar"
            }

            Column {
                id: msgColumn
                width: msgList.width
                topPadding: 14
                bottomPadding: 24
                spacing: 10

                Repeater {
                    id: msgRepeater
                    model: backend.threadMessagesModel

                    delegate: Item {
                        id: msgDelegate
                        required property int index
                        required property string messageId
                        required property string fromName
                        required property string fromEmail
                        required property string toText
                        required property string ccText
                        required property string bccText
                        required property string dateText
                        required property string snippet
                        required property string bodyHtml
                        required property string rawBodyHtml
                        required property bool isDraft
                        required property bool hasRemoteImages
                        required property bool expanded
                        required property var attachments
                        required property bool hasInvite
                        required property string inviteTitle
                        required property string inviteTimeText
                        required property string inviteOrganizer
                        required property string inviteRsvpStatus // "", "NEEDS-ACTION", "ACCEPTED", "TENTATIVE", "DECLINED"

                        width: msgColumn.width
                        height: card.implicitHeight

                Rectangle {
                    id: card
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 20
                    anchors.rightMargin: readerScrollBar.overflows ? 24 : 20
                    implicitHeight: cardCol.implicitHeight + 24
                    radius: Math.min(4, theme.radius)
                    color: msgDelegate.expanded ? theme.background : theme.surfaceMuted
                    border.color: msgDelegate.isDraft ? theme.accent : theme.borderColor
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
                                        Rectangle {
                                            visible: msgDelegate.isDraft
                                            implicitWidth: draftTagLbl.implicitWidth + 10
                                            implicitHeight: 18
                                            radius: Math.min(3, theme.radius)
                                            color: theme.surfaceRaised
                                            border.color: theme.warning
                                            border.width: 1
                                            Label {
                                                id: draftTagLbl
                                                anchors.centerIn: parent
                                                text: qsTr("Draft")
                                                font.pixelSize: Math.max(10, theme.textSize - 3)
                                                font.bold: true
                                                color: theme.warning
                                            }
                                        }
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
                                            color: theme.textMuted
                                            elide: Text.ElideRight
                                        }
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        visible: msgDelegate.expanded
                                        text: {
                                            let toVal = msgDelegate.toText.length > 0 ? msgDelegate.toText : qsTr("(no recipients)")
                                            let s = msgDelegate.ccText.length > 0
                                                    ? qsTr("To: %1  •  Cc: %2").arg(toVal, msgDelegate.ccText)
                                                    : qsTr("To: %1").arg(toVal)
                                            if (msgDelegate.bccText.length > 0)
                                                s += "  •  " + qsTr("Bcc: %1").arg(msgDelegate.bccText)
                                            return s
                                        }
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
                                    color: theme.textMuted
                                }
                            }

                            MouseArea {
                                anchors.fill: parent
                                onClicked: backend.toggleThreadMessageExpanded(msgDelegate.index)
                            }
                        }

                        // Draft notice bar with Edit / Discard actions
                        Rectangle {
                            id: draftBanner
                            objectName: "draftBanner"
                            Layout.fillWidth: true
                            Layout.preferredHeight: 36
                            visible: msgDelegate.expanded && msgDelegate.isDraft
                            color: theme.surfaceRaised
                            border.color: theme.warning
                            border.width: 1
                            radius: Math.min(4, theme.radius)

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 10
                                spacing: 8

                                Label {
                                    Layout.fillWidth: true
                                    text: qsTr("Draft — not sent yet")
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                    font.bold: true
                                    color: theme.warning
                                    elide: Text.ElideRight
                                }
                                AccentButton {
                                    objectName: "msgEditDraftBtn"
                                    text: qsTr("Edit Draft")
                                    highlighted: true
                                    implicitHeight: 24
                                    onClicked: backend.openDraftMessage(msgDelegate.messageId)
                                }
                                AccentButton {
                                    objectName: "msgDiscardDraftBtn"
                                    text: qsTr("Discard Draft")
                                    flat: true
                                    implicitHeight: 24
                                    onClicked: backend.discardDraftMessage(msgDelegate.messageId)
                                }
                            }
                        }

                        // Calendar Invitation (.ics) banner card
                        Rectangle {
                            id: inviteBanner
                            objectName: "inviteBanner"
                            Layout.fillWidth: true
                            implicitHeight: inviteCol.implicitHeight + 20
                            visible: msgDelegate.expanded && msgDelegate.hasInvite
                            color: theme.surfaceRaised
                            border.color: theme.borderStrong
                            border.width: 1
                            radius: Math.min(4, theme.radius)

                            ColumnLayout {
                                id: inviteCol
                                anchors.fill: parent
                                anchors.margins: 10
                                spacing: 8

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8

                                    Label {
                                        text: qsTr("Calendar Invitation")
                                        font.pixelSize: Math.max(10, theme.textSize - 2)
                                        font.bold: true
                                        color: theme.accent
                                    }

                                    Item { Layout.fillWidth: true }

                                    Rectangle {
                                        id: inviteStatusPill
                                        readonly property color pillColor: msgDelegate.inviteRsvpStatus === "ACCEPTED"
                                                                           ? theme.success
                                                                           : (msgDelegate.inviteRsvpStatus === "TENTATIVE" ? theme.warning : theme.danger)
                                        visible: msgDelegate.inviteRsvpStatus === "ACCEPTED"
                                                 || msgDelegate.inviteRsvpStatus === "TENTATIVE"
                                                 || msgDelegate.inviteRsvpStatus === "DECLINED"
                                        implicitWidth: inviteStatusLbl.implicitWidth + 12
                                        implicitHeight: 20
                                        radius: Math.min(3, theme.radius)
                                        color: theme.background
                                        border.color: pillColor
                                        border.width: 1

                                        Label {
                                            id: inviteStatusLbl
                                            anchors.centerIn: parent
                                            text: msgDelegate.inviteRsvpStatus === "ACCEPTED"
                                                  ? qsTr("Accepted")
                                                  : (msgDelegate.inviteRsvpStatus === "TENTATIVE" ? qsTr("Tentative") : qsTr("Declined"))
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            font.bold: true
                                            color: inviteStatusPill.pillColor
                                        }
                                    }
                                }

                                Label {
                                    Layout.fillWidth: true
                                    text: msgDelegate.inviteTitle.length > 0 ? msgDelegate.inviteTitle : qsTr("Untitled Event")
                                    font.bold: true
                                    font.pixelSize: theme.textSize + 1
                                    wrapMode: Text.Wrap
                                }

                                Label {
                                    Layout.fillWidth: true
                                    visible: msgDelegate.inviteTimeText.length > 0 || msgDelegate.inviteOrganizer.length > 0
                                    text: (msgDelegate.inviteTimeText.length > 0 && msgDelegate.inviteOrganizer.length > 0)
                                          ? qsTr("%1  •  Organizer: %2").arg(msgDelegate.inviteTimeText, msgDelegate.inviteOrganizer)
                                          : (msgDelegate.inviteTimeText.length > 0
                                             ? msgDelegate.inviteTimeText
                                             : qsTr("Organizer: %1").arg(msgDelegate.inviteOrganizer))
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                    color: theme.textMuted
                                    wrapMode: Text.Wrap
                                }

                                Flow {
                                    Layout.fillWidth: true
                                    spacing: 6

                                    AccentButton {
                                        objectName: "inviteAcceptBtn"
                                        text: qsTr("Accept")
                                        highlighted: msgDelegate.inviteRsvpStatus === "ACCEPTED"
                                        implicitHeight: 26
                                        onClicked: backend.rsvpMessageInvite(msgDelegate.messageId, "ACCEPTED")
                                    }

                                    AccentButton {
                                        objectName: "inviteMaybeBtn"
                                        text: qsTr("Maybe")
                                        highlighted: msgDelegate.inviteRsvpStatus === "TENTATIVE"
                                        implicitHeight: 26
                                        onClicked: backend.rsvpMessageInvite(msgDelegate.messageId, "TENTATIVE")
                                    }

                                    AccentButton {
                                        objectName: "inviteDeclineBtn"
                                        text: qsTr("Decline")
                                        highlighted: msgDelegate.inviteRsvpStatus === "DECLINED"
                                        implicitHeight: 26
                                        onClicked: backend.rsvpMessageInvite(msgDelegate.messageId, "DECLINED")
                                    }

                                    AccentButton {
                                        objectName: "inviteOpenCalBtn"
                                        text: qsTr("Add / Open Calendar")
                                        implicitHeight: 26
                                        onClicked: backend.openInviteInCalendar(msgDelegate.messageId)
                                    }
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
                            property: "remoteImagesAllowed"
                            value: backend.remoteImagesShown
                            when: webBodyLoader.status === Loader.Ready
                        }

                        Binding {
                            target: webBodyLoader.item
                            property: "htmlContent"
                            value: msgDelegate.bodyHtml
                            when: webBodyLoader.status === Loader.Ready
                        }

                        Binding {
                            target: webBodyLoader.item
                            property: "scrollTarget"
                            value: msgList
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
                                    color: theme.surfaceRaised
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
                                            color: theme.textMuted
                                        }
                                        AccentButton {
                                            text: qsTr("Open")
                                            implicitHeight: 24
                                            onClicked: backend.openAttachment(modelData.id, modelData.filename)
                                        }
                                        AccentButton {
                                            text: qsTr("Save")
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
        }

        ScrollPositionBar {
            id: readerScrollPositionBar
            objectName: "readerScrollPositionBar"
            target: msgList
            metrics: readerScrollFades
            contextLabel: msgList.count > 1 ? qsTr("%Ln messages", "", msgList.count) : ""
            positionLabelObjectName: "readerScrollPosLabel"
            topButtonObjectName: "readerScrollTopBtn"
            bottomButtonObjectName: "readerScrollBottomBtn"
        }
    }

    ScrollEdgeFades {
        id: readerScrollFades
        objectName: "readerScrollFades"
        x: msgList.x
        y: msgList.y
        width: msgList.width
        height: msgList.height
        visible: !backend.hasMultiSelection && backend.selectedThreadId.length > 0
        target: msgList
        fadeColor: theme.background
        showProgressBar: true
        topFadeObjectName: "readerTopFade"
        bottomFadeObjectName: "readerBottomFade"
        progressBarObjectName: "readerProgressBar"
    }

    // Bulk Operations Panel (multi-selection)
    Item {
        id: bulkActionsPanel
        objectName: "bulkActionsPanel"
        anchors.fill: parent
        visible: backend.hasMultiSelection

        Rectangle {
            anchors.centerIn: parent
            width: Math.min(parent.width - 48, 540)
            implicitHeight: bulkCol.implicitHeight + 40
            radius: Math.min(4, theme.radius)
            color: theme.surfaceMuted
            border.color: theme.borderColor
            border.width: 1

            ColumnLayout {
                id: bulkCol
                anchors.fill: parent
                anchors.margins: 20
                spacing: 12

                Label {
                    Layout.fillWidth: true
                    text: qsTr("%Ln conversations selected", "", backend.selectedThreadCount)
                    font.pixelSize: theme.textSize + 5
                    font.bold: true
                    color: theme.foreground
                    wrapMode: Text.Wrap
                }

                Label {
                    Layout.fillWidth: true
                    text: qsTr("Use Ctrl+Click or Shift+Click to adjust selection, or press Esc to clear.")
                    font.pixelSize: theme.textSize
                    color: theme.textMuted
                    wrapMode: Text.Wrap
                }

                Flow {
                    Layout.fillWidth: true
                    spacing: 8

                    AccentButton {
                        objectName: "bulkArchiveBtn"
                        visible: !backend.selectedThreadsAllInTrash
                        text: qsTr("Archive")
                        onClicked: backend.archiveSelected()
                    }
                    AccentButton {
                        objectName: "bulkRestoreBtn"
                        visible: backend.selectedThreadsAnyInTrash
                        text: qsTr("Restore")
                        onClicked: backend.untrashSelected()
                    }
                    AccentButton {
                        objectName: "bulkTrashBtn"
                        text: backend.selectedThreadsAllInTrash ? qsTr("Delete Forever") : qsTr("Trash")
                        onClicked: backend.trashSelected()
                    }
                    AccentButton {
                        objectName: "bulkMarkReadBtn"
                        visible: backend.selectedThreadsAnyUnread
                        text: qsTr("Mark Read")
                        onClicked: backend.markSelectedRead()
                    }
                    AccentButton {
                        objectName: "bulkMarkUnreadBtn"
                        visible: backend.selectedThreadsAnyRead
                        text: qsTr("Mark Unread")
                        onClicked: backend.markSelectedUnread()
                    }
                    AccentButton {
                        objectName: "bulkStarBtn"
                        visible: backend.selectedThreadsAnyUnstarred
                        text: qsTr("Star")
                        onClicked: backend.starSelected(true)
                    }
                    AccentButton {
                        objectName: "bulkUnstarBtn"
                        visible: backend.selectedThreadsAnyStarred
                        text: qsTr("Unstar")
                        onClicked: backend.starSelected(false)
                    }
                    Item {
                        implicitWidth: bulkLabelsBtn.implicitWidth
                        implicitHeight: bulkLabelsBtn.implicitHeight

                        AccentButton {
                            id: bulkLabelsBtn
                            objectName: "bulkLabelsBtn"
                            enabled: backend.selectedThreadsSameAccount
                            opacity: enabled ? 1.0 : 0.5
                            text: qsTr("Labels")
                            onClicked: root.requestOpenLabelPicker()
                        }

                        HoverHandler {
                            id: bulkLabelsHover
                        }

                        ToolTip.visible: bulkLabelsHover.hovered && !bulkLabelsBtn.enabled
                        ToolTip.text: qsTr("Select conversations from one account to edit labels")
                    }
                    AccentButton {
                        objectName: "bulkSpamBtn"
                        text: qsTr("Spam")
                        onClicked: backend.markSpamSelected()
                    }
                    AccentButton {
                        objectName: "bulkClearSelectionBtn"
                        flat: true
                        text: qsTr("Clear Selection")
                        onClicked: backend.clearMultiSelection()
                    }
                }
            }
        }
    }

    // Empty reading pane state
    Label {
        anchors.centerIn: parent
        visible: !backend.hasMultiSelection && backend.selectedThreadId.length === 0
        text: qsTr("Select a conversation to read")
        color: theme.textMuted
        font.pixelSize: theme.textSize + 1
    }
}
