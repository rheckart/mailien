import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

Popup {
    id: root
    objectName: "settingsDialog"
    property bool rightToLeft: false

    anchors.centerIn: Overlay.overlay
    width: Math.min(parent ? parent.width - 48 : 880, 880)
    height: Math.min(parent ? parent.height - 64 : 640, 640)
    visible: backend.settingsOpen
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    padding: 0
    onClosed: backend.setSettingsOpen(false)

    Overlay.modal: Rectangle {
        color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
    }

    background: Rectangle {
        color: theme.background
        border.color: theme.borderStrong
        border.width: 1
        radius: theme.radius
    }

    onOpened: {
        cloudConfirmReset = false
        cloudServerCard.syncInitialState()
        if (sigIdBox.currentIndex >= 0)
            sigEditor.text = sigIdBox.currentValue || ""
    }

    property int gmailAuthMode: 0 // 0 = OAuth, 1 = App Password IMAP
    property bool mcpRevealToken: false
    property bool cloudConfirmReset: false

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        LayoutMirroring.enabled: root.rightToLeft
        LayoutMirroring.childrenInherit: true

        // Title + Tab Strip
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 44
            color: theme.surfaceMuted

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 12
                spacing: 8

                Label {
                    text: qsTr("Settings")
                    font.bold: true
                    font.pixelSize: theme.textSize + 2
                }

                Flickable {
                    Layout.fillWidth: true
                    Layout.preferredHeight: tabRow.implicitHeight
                    contentWidth: tabRow.implicitWidth
                    contentHeight: tabRow.implicitHeight
                    clip: true
                    interactive: contentWidth > width
                    boundsBehavior: Flickable.StopAtBounds

                    Row {
                        id: tabRow
                        spacing: 4
                        Repeater {
                            model: [qsTr("Accounts"), qsTr("Signatures"), qsTr("Appearance"), qsTr("Desktop"), qsTr("MCP"), qsTr("Scam Shield"), qsTr("Mailien Pro")]
                            delegate: AccentButton {
                                required property int index
                                required property string modelData
                                objectName: "settingsTabBtn_" + index
                                text: modelData
                                highlighted: backend.settingsTab === index
                                flat: backend.settingsTab !== index
                                onClicked: backend.setSettingsTab(index)
                            }
                        }
                    }
                }

                AccentButton {
                    text: qsTr("Close")
                    flat: true
                    onClicked: backend.setSettingsOpen(false)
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

        StackLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: backend.settingsTab

            // Tab 0: Accounts
            Item {
                ScrollView {
                    id: accountsSettingsScroll
                    anchors.fill: parent
                    anchors.margins: 20
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: ThemedScrollBar {}

                    ColumnLayout {
                        width: parent.width
                        spacing: 16

                        FastWheelHandler {
                            flickable: accountsSettingsScroll.contentItem as Flickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        Label {
                            text: qsTr("Connected Accounts")
                            font.bold: true
                            font.pixelSize: theme.textSize + 1
                        }

                        Label {
                            visible: accountsRepeater.count === 0
                            text: qsTr("No accounts connected yet. Add Fastmail or Gmail below.")
                            color: theme.textMuted
                        }

                        Repeater {
                            id: accountsRepeater
                            model: backend.accountsModel
                            delegate: Rectangle {
                                id: accCard
                                required property string accountId
                                required property string provider
                                required property string providerLabel
                                required property string email
                                required property bool hasAppPassword
                                required property string status
                                required property string lastError
                                required property string lastSyncText
                                property bool editingAppPassword: false

                                Layout.fillWidth: true
                                implicitHeight: accCol.implicitHeight + 20
                                color: theme.surfaceMuted
                                border.color: theme.borderColor
                                radius: Math.min(4, theme.radius)

                                ColumnLayout {
                                    id: accCol
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    spacing: 8

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 10

                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            spacing: 2

                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 8
                                                Label { text: accCard.email; font.bold: true }

                                                Rectangle {
                                                    visible: accCard.provider === "fastmail_jmap" && !accCard.hasAppPassword
                                                    implicitWidth: missingPwLbl.implicitWidth + 10
                                                    implicitHeight: 18
                                                    radius: Math.min(3, theme.radius)
                                                    color: theme.background
                                                    border.color: theme.warning
                                                    border.width: 1

                                                    Label {
                                                        id: missingPwLbl
                                                        anchors.centerIn: parent
                                                        text: qsTr("App Password missing")
                                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                                        color: theme.warning
                                                    }
                                                }
                                            }

                                            Label {
                                                text: qsTr("%1  •  Status: %2  •  Last sync: %3").arg(accCard.providerLabel, accCard.status, accCard.lastSyncText)
                                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                                color: accCard.status === "ok" ? theme.textMuted : theme.warning
                                            }
                                            Label {
                                                visible: accCard.lastError.length > 0
                                                Layout.fillWidth: true
                                                text: accCard.lastError
                                                wrapMode: Text.Wrap
                                                color: theme.danger
                                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                            }
                                        }

                                        AccentButton {
                                            visible: accCard.provider === "fastmail_jmap"
                                            text: qsTr("App Password")
                                            flat: !accCard.editingAppPassword
                                            highlighted: accCard.editingAppPassword
                                            onClicked: {
                                                accCard.editingAppPassword = !accCard.editingAppPassword
                                                if (accCard.editingAppPassword)
                                                    calPwField.forceActiveFocus()
                                            }
                                        }
                                        AccentButton {
                                            visible: accCard.provider === "gmail_oauth"
                                            text: qsTr("Reconnect")
                                            flat: true
                                            onClicked: backend.reconnectGmailAccount(accCard.accountId)
                                        }
                                        AccentButton {
                                            text: qsTr("Test")
                                            flat: true
                                            onClicked: backend.testAccount(accCard.accountId)
                                        }
                                        AccentButton {
                                            text: qsTr("Remove")
                                            flat: true
                                            onClicked: backend.removeAccount(accCard.accountId)
                                        }
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: accCard.provider === "fastmail_jmap" && accCard.editingAppPassword
                                        spacing: 8

                                        FlatTextField {
                                            id: calPwField
                                            Layout.fillWidth: true
                                            implicitHeight: 30
                                            echoMode: TextInput.Password
                                            placeholderText: accCard.hasAppPassword
                                                             ? qsTr("Enter new Fastmail CalDAV/CardDAV App Password")
                                                             : qsTr("Enter Fastmail CalDAV/CardDAV App Password")
                                            onAccepted: {
                                                if (text.trim().length > 0) {
                                                    backend.updateFastmailAppPassword(accCard.accountId, text)
                                                    text = ""
                                                    accCard.editingAppPassword = false
                                                }
                                            }
                                        }

                                        AccentButton {
                                            text: qsTr("Save")
                                            highlighted: true
                                            implicitHeight: 30
                                            enabled: calPwField.text.trim().length > 0
                                            onClicked: {
                                                backend.updateFastmailAppPassword(accCard.accountId, calPwField.text)
                                                calPwField.text = ""
                                                accCard.editingAppPassword = false
                                            }
                                        }

                                        AccentButton {
                                            text: qsTr("Cancel")
                                            flat: true
                                            implicitHeight: 30
                                            onClicked: {
                                                calPwField.text = ""
                                                accCard.editingAppPassword = false
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        Label {
                            visible: backend.accountTestResult.length > 0
                            Layout.fillWidth: true
                            text: backend.accountTestResult
                            wrapMode: Text.Wrap
                            color: backend.accountTestOk ? theme.success : theme.danger
                        }

                        // Add Fastmail Card
                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: fmCol.implicitHeight + 24
                            color: theme.surfaceMuted
                            border.color: theme.borderStrong
                            radius: Math.min(4, theme.radius)

                            ColumnLayout {
                                id: fmCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 8

                                Label { text: qsTr("Add Fastmail (JMAP + optional CalDAV App Password)"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                    text: qsTr("Uses a Fastmail API Token (Settings → Privacy & Security → Manage API tokens) for full labels and instant JMAP push. Add an optional App Password for Phase 2 Calendar/Contacts.")
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8
                                    FlatTextField {
                                        id: fmName
                                        Layout.fillWidth: true
                                        placeholderText: qsTr("Your Name")
                                    }
                                    FlatTextField {
                                        id: fmEmail
                                        Layout.fillWidth: true
                                        placeholderText: qsTr("you@fastmail.com")
                                    }
                                }
                                FlatTextField {
                                    id: fmToken
                                    Layout.fillWidth: true
                                    echoMode: TextInput.Password
                                    placeholderText: qsTr("Fastmail JMAP API Token (fmu1-...)")
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8
                                    FlatTextField {
                                        id: fmAppPw
                                        Layout.fillWidth: true
                                        echoMode: TextInput.Password
                                        placeholderText: qsTr("Optional CalDAV/CardDAV App Password (for Phase 2)")
                                    }
                                    FlatTextField {
                                        id: fmUrl
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 270
                                        text: "https://api.fastmail.com/jmap/session"
                                        placeholderText: qsTr("JMAP Session URL")
                                    }
                                }
                                RowLayout {
                                    Item { Layout.fillWidth: true }
                                    AccentButton {
                                        text: backend.accountTestBusy ? qsTr("Connecting...") : qsTr("Connect Fastmail")
                                        enabled: !backend.accountTestBusy
                                        highlighted: true
                                        onClicked: backend.addFastmailAccount(fmName.text, fmEmail.text, fmToken.text, fmAppPw.text, fmUrl.text)
                                    }
                                }
                            }
                        }

                        // Add Gmail Card
                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: gmCol.implicitHeight + 24
                            color: theme.surfaceMuted
                            border.color: theme.borderStrong
                            radius: Math.min(4, theme.radius)

                            ColumnLayout {
                                id: gmCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 8

                                RowLayout {
                                    Layout.fillWidth: true
                                    Label { Layout.fillWidth: true; text: qsTr("Add Gmail"); font.bold: true }
                                    AccentButton {
                                        text: qsTr("Google Cloud OAuth")
                                        highlighted: root.gmailAuthMode === 0
                                        flat: root.gmailAuthMode !== 0
                                        onClicked: root.gmailAuthMode = 0
                                    }
                                    AccentButton {
                                        text: qsTr("App Password (IMAP)")
                                        highlighted: root.gmailAuthMode === 1
                                        flat: root.gmailAuthMode !== 1
                                        onClicked: root.gmailAuthMode = 1
                                    }
                                }

                                // OAuth mode
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    visible: root.gmailAuthMode === 0
                                    spacing: 8

                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Use your own Google Cloud Desktop OAuth client JSON so Google never blocks sign-in. Enable Gmail API (and Calendar/People APIs if checked).")
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8
                                        AccentButton {
                                            text: qsTr("Import client_secret.json")
                                            onClicked: backend.importGoogleOAuthJson()
                                        }
                                        FlatTextField {
                                            id: oauthClientIdField
                                            Layout.fillWidth: true
                                            text: backend.importedOAuthClientId
                                            placeholderText: qsTr("OAuth Client ID")
                                        }
                                        FlatTextField {
                                            id: oauthClientSecretField
                                            Layout.fillWidth: true
                                            text: backend.importedOAuthClientSecret
                                            echoMode: TextInput.Password
                                            placeholderText: qsTr("Client Secret")
                                        }
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        CheckBox {
                                            id: oauthCalCheck
                                            checked: true
                                            text: qsTr("Also request Google Calendar & Contacts scopes (for Phase 2)")
                                        }
                                        Item { Layout.fillWidth: true }
                                        AccentButton {
                                            visible: !backend.oauthBusy
                                            text: qsTr("Sign in with Google")
                                            highlighted: true
                                            onClicked: backend.startGoogleOAuthSignIn(oauthClientIdField.text, oauthClientSecretField.text, oauthCalCheck.checked)
                                        }
                                        AccentButton {
                                            visible: backend.oauthBusy
                                            text: qsTr("Cancel")
                                            onClicked: backend.cancelGoogleOAuthSignIn()
                                        }
                                    }

                                    Label {
                                        visible: backend.oauthStatusText.length > 0
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        text: backend.oauthStatusText
                                        color: theme.textMuted
                                    }
                                }

                                // Gmail App Password IMAP mode
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    visible: root.gmailAuthMode === 1
                                    spacing: 8

                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Zero Google Cloud setup. Uses IMAP with Gmail X-GM-LABELS/X-GM-THRID extensions + SMTP. Create a 16-character App Password in your Google Account security settings.")
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8
                                        FlatTextField {
                                            id: gmImapName
                                            Layout.fillWidth: true
                                            placeholderText: qsTr("Your Name")
                                        }
                                        FlatTextField {
                                            id: gmImapEmail
                                            Layout.fillWidth: true
                                            placeholderText: qsTr("you@gmail.com")
                                        }
                                        FlatTextField {
                                            id: gmImapPw
                                            Layout.fillWidth: true
                                            echoMode: TextInput.Password
                                            placeholderText: qsTr("16-char Gmail App Password")
                                        }
                                    }

                                    RowLayout {
                                        Item { Layout.fillWidth: true }
                                        AccentButton {
                                            text: backend.accountTestBusy ? qsTr("Connecting...") : qsTr("Connect Gmail IMAP")
                                            enabled: !backend.accountTestBusy
                                            highlighted: true
                                            onClicked: backend.addGmailImapAccount(gmImapName.text, gmImapEmail.text, gmImapPw.text)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Tab 1: Signatures
            Item {
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 20
                    spacing: 12

                    Label {
                        text: qsTr("Per-Identity Email Signatures")
                        font.bold: true
                        font.pixelSize: theme.textSize + 1
                    }

                    ComboBox {
                        id: sigIdBox
                        Layout.fillWidth: true
                        implicitHeight: 32
                        topInset: 0
                        bottomInset: 0
                        leftPadding: 10
                        rightPadding: 28
                        font.pixelSize: theme.textSize
                        model: backend.identitiesModel
                        textRole: "formatted"
                        valueRole: "signatureHtml"
                        Material.roundedScale: theme.radius
                        background: Rectangle {
                            color: theme.background
                            border.color: sigIdBox.activeFocus || sigIdBox.popup.visible ? theme.accent : theme.borderColor
                            border.width: 1
                            radius: Math.min(4, theme.radius)
                        }
                        onActivated: sigEditor.text = currentValue || ""
                        onCountChanged: if (count > 0 && currentIndex >= 0 && sigEditor.text.length === 0) sigEditor.text = currentValue || ""
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        color: theme.surfaceMuted
                        border.color: sigEditor.activeFocus ? theme.accent : theme.borderColor
                        border.width: 1
                        radius: Math.min(4, theme.radius)
                        clip: true

                        ScrollView {
                            id: sigEditorScroll
                            anchors.fill: parent
                            anchors.margins: 1
                            contentWidth: availableWidth
                            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                            ScrollBar.vertical: ThemedScrollBar {}

                            T.TextArea {
                                id: sigEditor
                                wrapMode: TextEdit.Wrap
                                selectByMouse: true
                                padding: 10
                                color: theme.foreground
                                selectionColor: theme.accent
                                selectedTextColor: theme.accentForeground
                                font.pixelSize: theme.textSize

                                Text {
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    text: qsTr("<p>Best regards,<br>Your Name</p>")
                                    font: sigEditor.font
                                    color: theme.textFaint
                                    visible: sigEditor.length === 0 && !sigEditor.preeditText
                                    wrapMode: Text.Wrap
                                }
                            }
                        }

                        FastWheelHandler {
                            flickable: sigEditorScroll.contentItem as Flickable
                            wheelStep: 120
                            touchpadScale: 1.4
                            chainAtBounds: true
                        }
                    }

                    RowLayout {
                        Item { Layout.fillWidth: true }
                        AccentButton {
                            text: qsTr("Save Signature")
                            highlighted: true
                            enabled: sigIdBox.currentIndex >= 0
                            onClicked: {
                                var idIdx = backend.identitiesModel.index(sigIdBox.currentIndex, 0)
                                var identityId = backend.identitiesModel.data(idIdx, Qt.UserRole + 1)
                                backend.saveIdentitySignature(identityId, sigEditor.text)
                            }
                        }
                    }
                }
            }

            // Tab 2: Appearance
            Item {
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 20
                    spacing: 16

                    Label { text: qsTr("Theme"); font.bold: true; font.pixelSize: theme.textSize + 1 }
                    RowLayout {
                        spacing: 8
                        Repeater {
                            model: [
                                { id: "omarchy", label: qsTr("Omarchy (Live)") },
                                { id: "dark", label: qsTr("Omamail Ink (Dark)") },
                                { id: "light", label: qsTr("Omamail Paper (Light)") }
                            ]
                            delegate: AccentButton {
                                required property var modelData
                                text: modelData.label
                                highlighted: theme.themeMode === modelData.id
                                onClicked: backend.setThemeMode(modelData.id)
                            }
                        }
                    }

                    Label { text: qsTr("Remote Images"); font.bold: true; font.pixelSize: theme.textSize + 1 }
                    RowLayout {
                        spacing: 8
                        AccentButton {
                            text: qsTr("Block by default (Recommended)")
                            highlighted: backend.remoteImagesDefault === "block"
                            onClicked: backend.setRemoteImagesDefault("block")
                        }
                        AccentButton {
                            text: qsTr("Always load")
                            highlighted: backend.remoteImagesDefault === "allow"
                            onClicked: backend.setRemoteImagesDefault("allow")
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        visible: backend.trustedImageSenders.length > 0
                        spacing: 6

                        Label {
                            text: qsTr("Always load images from")
                            font.pixelSize: Math.max(11, theme.textSize - 1)
                            color: theme.textMuted
                        }

                        Flow {
                            Layout.fillWidth: true
                            spacing: 6

                            Repeater {
                                model: backend.trustedImageSenders
                                delegate: Rectangle {
                                    required property string modelData
                                    implicitWidth: senderChipRow.implicitWidth + 12
                                    implicitHeight: 26
                                    radius: Math.min(4, theme.radius)
                                    color: theme.surfaceRaised
                                    border.color: theme.borderStrong

                                    RowLayout {
                                        id: senderChipRow
                                        anchors.centerIn: parent
                                        spacing: 6

                                        Label {
                                            text: modelData
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            color: theme.foreground
                                        }
                                        AccentButton {
                                            text: "×"
                                            flat: true
                                            implicitWidth: 20
                                            implicitHeight: 20
                                            onClicked: backend.removeTrustedImageSender(modelData)
                                            ToolTip.visible: hovered
                                            ToolTip.text: qsTr("Remove allowed sender")
                                        }
                                    }
                                }
                            }
                        }
                    }

                    Item { Layout.fillHeight: true }
                }
            }

            // Tab 3: Desktop Integration
            Item {
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 20
                    spacing: 16

                    RowLayout {
                        Layout.fillWidth: true
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label { text: qsTr("Desktop notifications"); font.bold: true }
                            Label {
                                text: qsTr("Send an OS notification when new Inbox mail arrives.")
                                color: theme.textMuted
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                            }
                        }
                        Switch {
                            checked: backend.notificationsEnabled
                            onToggled: backend.setNotificationsEnabled(checked)
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label { text: qsTr("Default mail client on Omarchy"); font.bold: true }
                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                text: qsTr("Registers mailto: handler and adds a managed block in ~/.config/hypr/bindings.lua for SUPER+SHIFT+E.")
                                color: theme.textMuted
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                            }
                        }
                        Switch {
                            checked: backend.defaultMailClient
                            onToggled: backend.setDefaultMailClient(checked)
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label { text: qsTr("Keep running in Omarchy system tray on close"); font.bold: true }
                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                text: qsTr("Hide window to the StatusNotifier tray icon when closed instead of quitting.")
                                color: theme.textMuted
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                            }
                        }
                        Switch {
                            checked: Boolean(backend.keepInTray)
                            onToggled: backend.setKeepInTray(checked)
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label { text: qsTr("Calendar event reminder notifications"); font.bold: true }
                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                text: qsTr("Send an urgent OS notification before upcoming calendar events.")
                                color: theme.textMuted
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                            }
                        }
                        Switch {
                            checked: Boolean(backend.eventRemindersEnabled)
                            onToggled: backend.setEventRemindersEnabled(checked)
                        }
                    }

                    Item { Layout.fillHeight: true }
                }
            }

            // Tab 4: MCP Server
            Item {
                ScrollView {
                    id: mcpSettingsScroll
                    anchors.fill: parent
                    anchors.margins: 20
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: ThemedScrollBar {}

                    ColumnLayout {
                        width: parent.width
                        spacing: 16

                        FastWheelHandler {
                            flickable: mcpSettingsScroll.contentItem as Flickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Enable built-in MCP server"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("Allow Antigravity and other MCP-compatible LLM clients to read, search, organize, draft, reply, and manage mail, calendar, and contacts (%1 tools).").arg(backend.mcpToolCount)
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.mcpEnabled)
                                onToggled: backend.setMcpEnabled(checked)
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            enabled: backend.mcpEnabled
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Allow sending emails"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("When disabled, LLMs can still create and edit drafts but cannot send emails directly.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.mcpAllowSend)
                                onToggled: backend.setMcpAllowSend(checked)
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            enabled: backend.mcpEnabled
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Allow permanent deletion"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("When disabled, LLMs can move threads to Trash but cannot permanently purge messages.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.mcpAllowPermanentDelete)
                                onToggled: backend.setMcpAllowPermanentDelete(checked)
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: stdioCol.implicitHeight + 24
                            color: theme.surfaceRaised
                            border.color: theme.borderColor
                            radius: theme.radius

                            ColumnLayout {
                                id: stdioCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 8

                                RowLayout {
                                    Layout.fillWidth: true
                                    Label {
                                        text: qsTr("Stdio Client Config (Recommended)")
                                        font.bold: true
                                    }
                                    Item { Layout.fillWidth: true }
                                    AccentButton {
                                        text: qsTr("Copy JSON")
                                        onClicked: backend.copyToClipboard(backend.mcpStdioConfigJson, qsTr("MCP stdio config copied"))
                                    }
                                }

                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("Runs via 'mailien --mcp'. Automatically bridges to the running Mailien window, or runs headless when Mailien is closed.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }

                                TextArea {
                                    Layout.fillWidth: true
                                    readOnly: true
                                    selectByMouse: true
                                    text: backend.mcpStdioConfigJson
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                    color: theme.foreground
                                    background: Rectangle {
                                        color: theme.background
                                        border.color: theme.borderColor
                                        radius: Math.min(4, theme.radius)
                                    }
                                }
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: httpCol.implicitHeight + 24
                            color: theme.surfaceRaised
                            border.color: theme.borderColor
                            radius: theme.radius
                            enabled: backend.mcpEnabled

                            ColumnLayout {
                                id: httpCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 10

                                RowLayout {
                                    Layout.fillWidth: true
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        Label { text: qsTr("Localhost HTTP transport (Streamable HTTP)"); font.bold: true }
                                        Label {
                                            Layout.fillWidth: true
                                            wrapMode: Text.Wrap
                                            text: backend.mcpHttpRunning
                                                  ? qsTr("Listening on %1 with Bearer token authentication.").arg(backend.mcpHttpUrl)
                                                  : qsTr("Optional localhost-only JSON-RPC HTTP endpoint (127.0.0.1) protected by a Bearer token.")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                    }
                                    Switch {
                                        checked: Boolean(backend.mcpHttpEnabled)
                                        onToggled: backend.setMcpHttpEnabled(checked)
                                    }
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8
                                    Label { text: qsTr("Port:") }
                                    FlatTextField {
                                        id: mcpPortField
                                        Layout.preferredWidth: 100
                                        text: String(backend.mcpHttpPort)
                                        validator: IntValidator { bottom: 1024; top: 65535 }
                                        onEditingFinished: {
                                            const p = parseInt(text, 10)
                                            if (!isNaN(p))
                                                backend.setMcpHttpPort(p)
                                        }
                                    }
                                    Item { Layout.fillWidth: true }
                                    AccentButton {
                                        text: root.mcpRevealToken ? qsTr("Hide Token") : qsTr("Show Token")
                                        flat: true
                                        onClicked: root.mcpRevealToken = !root.mcpRevealToken
                                    }
                                    AccentButton {
                                        text: qsTr("Regenerate Token")
                                        flat: true
                                        onClicked: backend.regenerateMcpHttpToken()
                                    }
                                    AccentButton {
                                        text: qsTr("Copy HTTP JSON")
                                        onClicked: backend.copyToClipboard(backend.mcpHttpConfigJson, qsTr("MCP HTTP config copied"))
                                    }
                                }

                                Label {
                                    Layout.fillWidth: true
                                    visible: root.mcpRevealToken
                                    text: qsTr("Bearer token: %1").arg(backend.mcpHttpToken)
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                    color: theme.textMuted
                                    wrapMode: Text.WrapAnywhere
                                }
                            }
                        }

                        Item { Layout.fillHeight: true }
                    }
                }
            }

            // Tab 5: Scam Shield
            Item {
                ScrollView {
                    id: scamSettingsScroll
                    anchors.fill: parent
                    anchors.margins: 20
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: ThemedScrollBar {}

                    ColumnLayout {
                        width: parent.width
                        spacing: 16

                        FastWheelHandler {
                            flickable: scamSettingsScroll.contentItem as Flickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Enable Mailien Scam Shield"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("Automatically inspects incoming mail for contact impersonation, lookalike addresses, failed SPF/DKIM/DMARC auth, gift-card/wire fraud, and deceptive links.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.scamShieldEnabled)
                                onToggled: backend.setScamShieldEnabled(checked)
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            enabled: backend.scamShieldEnabled
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Auto-apply label on server (Mobile visibility)"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("Automatically tags high-risk emails on Fastmail/Gmail so scam warnings also appear on your phone.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.scamShieldAutoLabel)
                                onToggled: backend.setScamShieldAutoLabel(checked)
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            enabled: backend.scamShieldEnabled && backend.scamShieldAutoLabel
                            spacing: 8
                            Label { text: qsTr("Server label name:") }
                            FlatTextField {
                                Layout.preferredWidth: 220
                                text: backend.scamShieldLabelName
                                placeholderText: qsTr("Scam Check")
                                onEditingFinished: backend.setScamShieldLabelName(text)
                            }
                            Item { Layout.fillWidth: true }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            enabled: backend.scamShieldEnabled
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                Label { text: qsTr("Desktop notifications for likely scams"); font.bold: true }
                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    text: qsTr("Send an OS alert when a high-confidence impersonation or scam email arrives.")
                                    color: theme.textMuted
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                }
                            }
                            Switch {
                                checked: Boolean(backend.scamShieldNotifications)
                                onToggled: backend.setScamShieldNotifications(checked)
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: scamAiCol.implicitHeight + 24
                            color: theme.surfaceRaised
                            border.color: theme.borderColor
                            radius: theme.radius
                            enabled: backend.scamShieldEnabled

                            ColumnLayout {
                                id: scamAiCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 10

                                RowLayout {
                                    Layout.fillWidth: true
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        Label { text: qsTr("AI Verification (Optional escalation)"); font.bold: true }
                                        Label {
                                            Layout.fillWidth: true
                                            wrapMode: Text.Wrap
                                            text: qsTr("Escalate suspicious emails (or manual Scam Check clicks) to Google Gemini, OpenAI, OpenRouter, Anthropic, or a local Ollama / OpenAI-compatible endpoint.")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                    }
                                    Switch {
                                        checked: Boolean(backend.scamShieldAiEnabled)
                                        onToggled: backend.setScamShieldAiEnabled(checked)
                                    }
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8
                                    Label {
                                        Layout.alignment: Qt.AlignTop
                                        topPadding: 5
                                        text: qsTr("Provider:")
                                    }
                                    Flow {
                                        Layout.fillWidth: true
                                        spacing: 6
                                        Repeater {
                                            model: [
                                                { id: "gemini", label: "Gemini" },
                                                { id: "openai", label: "OpenAI" },
                                                { id: "openrouter", label: "OpenRouter" },
                                                { id: "anthropic", label: "Anthropic" },
                                                { id: "custom", label: "Custom / Ollama" },
                                                { id: "mailien_cloud", label: qsTr("Mailien Cloud (Pro)") }
                                            ]
                                            delegate: AccentButton {
                                                required property var modelData
                                                objectName: "scamProviderBtn_" + modelData.id
                                                text: modelData.label
                                                highlighted: backend.scamShieldAiProvider === modelData.id
                                                flat: backend.scamShieldAiProvider !== modelData.id
                                                onClicked: backend.setScamShieldAiProvider(modelData.id)
                                            }
                                        }
                                    }
                                }

                                RowLayout {
                                    objectName: "scamModelRow"
                                    Layout.fillWidth: true
                                    enabled: backend.scamShieldAiProvider !== "mailien_cloud"
                                    spacing: 8
                                    Label { text: qsTr("Model:") }
                                    FlatTextField {
                                        Layout.fillWidth: true
                                        text: backend.scamShieldAiModel
                                        placeholderText: backend.scamDefaultModelForProvider(backend.scamShieldAiProvider)
                                        onEditingFinished: backend.setScamShieldAiModel(text)
                                    }
                                }

                                RowLayout {
                                    objectName: "scamBaseUrlRow"
                                    Layout.fillWidth: true
                                    visible: backend.scamShieldAiProvider === "custom"
                                    spacing: 8
                                    Label { text: qsTr("Base URL:") }
                                    FlatTextField {
                                        Layout.fillWidth: true
                                        text: backend.scamShieldAiBaseUrl
                                        placeholderText: backend.scamDefaultBaseUrlForProvider(backend.scamShieldAiProvider)
                                        onEditingFinished: backend.setScamShieldAiBaseUrl(text)
                                    }
                                }

                                RowLayout {
                                    objectName: "scamApiKeyRow"
                                    Layout.fillWidth: true
                                    visible: backend.scamShieldAiProvider !== "mailien_cloud"
                                    spacing: 8
                                    Label { text: qsTr("API Key:") }
                                    FlatTextField {
                                        id: scamApiKeyField
                                        Layout.fillWidth: true
                                        echoMode: TextInput.Password
                                        placeholderText: backend.scamShieldHasApiKey
                                                         ? qsTr("Saved securely in OS keyring (enter new key to replace)")
                                                         : qsTr("Paste API key (optional for local Ollama)")
                                    }
                                    AccentButton {
                                        objectName: "scamSaveKeyBtn"
                                        text: qsTr("Save Key")
                                        onClicked: {
                                            backend.saveScamShieldApiKey(scamApiKeyField.text)
                                            scamApiKeyField.text = ""
                                        }
                                    }
                                    AccentButton {
                                        text: backend.scamAiTestBusy ? qsTr("Testing...") : qsTr("Test AI")
                                        enabled: !backend.scamAiTestBusy
                                        onClicked: backend.testScamShieldAi()
                                    }
                                }

                                RowLayout {
                                    objectName: "scamCloudStatusRow"
                                    Layout.fillWidth: true
                                    visible: backend.scamShieldAiProvider === "mailien_cloud"
                                    spacing: 8

                                    Label {
                                        objectName: "scamCloudStatusLabel"
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        color: (!backend.cloudSignedIn || !backend.cloudIsProEntitled)
                                               ? theme.warning
                                               : ((backend.cloudIsSelfHosted && backend.cloudAiUsageLimit <= 0) ? theme.textMuted : theme.success)
                                        text: !backend.cloudSignedIn
                                              ? qsTr("Sign in to Mailien Pro to use managed zero-setup AI verification (no API key needed).")
                                              : (!backend.cloudIsProEntitled
                                                 ? qsTr("Mailien Pro subscription required for managed Cloud AI (local heuristics & BYOK stay free).")
                                                 : (backend.cloudIsSelfHosted && backend.cloudAiUsageLimit <= 0
                                                    ? qsTr("Managed AI is not configured on the connected self-hosted server (local heuristics and BYOK AI remain active).")
                                                    : (backend.cloudIsSelfHosted
                                                       ? qsTr("Self-hosted server active (%1 / %2 AI checks used this month).").arg(backend.cloudAiUsageUsed).arg(backend.cloudAiUsageLimit)
                                                       : qsTr("Mailien Pro active (%1 / %2 AI checks used this month).").arg(backend.cloudAiUsageUsed).arg(backend.cloudAiUsageLimit > 0 ? backend.cloudAiUsageLimit : 1500))))
                                    }

                                    AccentButton {
                                        objectName: "openMailienProFromScamBtn"
                                        visible: !backend.cloudSignedIn || !backend.cloudIsProEntitled
                                        text: qsTr("Open Mailien Pro Settings")
                                        highlighted: true
                                        onClicked: backend.setSettingsTab(6)
                                    }

                                    AccentButton {
                                        objectName: "scamCloudTestAiBtn"
                                        text: backend.scamAiTestBusy ? qsTr("Testing...") : qsTr("Test AI")
                                        enabled: !backend.scamAiTestBusy
                                        onClicked: backend.testScamShieldAi()
                                    }
                                }

                                Label {
                                    Layout.fillWidth: true
                                    visible: backend.scamAiTestResult.length > 0
                                    text: backend.scamAiTestResult
                                    wrapMode: Text.Wrap
                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                    color: backend.scamAiTestOk ? theme.accent : theme.danger
                                }
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            visible: backend.scamShieldTrustedSenders.length > 0
                            spacing: 6

                            Label {
                                text: qsTr("Trusted senders (Scam Shield allowlist)")
                                font.pixelSize: Math.max(11, theme.textSize - 1)
                                color: theme.textMuted
                            }

                            Flow {
                                Layout.fillWidth: true
                                spacing: 6

                                Repeater {
                                    model: backend.scamShieldTrustedSenders
                                    delegate: Rectangle {
                                        required property string modelData
                                        implicitWidth: scamTrustedRow.implicitWidth + 12
                                        implicitHeight: 26
                                        radius: Math.min(4, theme.radius)
                                        color: theme.surfaceRaised
                                        border.color: theme.borderStrong

                                        RowLayout {
                                            id: scamTrustedRow
                                            anchors.centerIn: parent
                                            spacing: 6

                                            Label {
                                                text: modelData
                                                font.pixelSize: Math.max(11, theme.textSize - 1)
                                                color: theme.foreground
                                            }
                                            AccentButton {
                                                text: "×"
                                                flat: true
                                                implicitWidth: 20
                                                implicitHeight: 20
                                                onClicked: backend.removeTrustedScamSender(modelData)
                                                ToolTip.visible: hovered
                                                ToolTip.text: qsTr("Remove trusted sender")
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        Item { Layout.fillHeight: true }
                    }
                }
            }

            // Tab 6: Mailien Pro
            Item {
                objectName: "mailienProTab"

                ScrollView {
                    id: mailienProScroll
                    anchors.fill: parent
                    anchors.margins: 20
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: ThemedScrollBar {}

                    ColumnLayout {
                        width: parent.width
                        spacing: 16

                        FastWheelHandler {
                            flickable: mailienProScroll.contentItem as Flickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        // Self-Hosted / Custom Cloud Server card (visible in both signed-out and signed-in views)
                        Rectangle {
                            id: cloudServerCard
                            objectName: "cloudServerCard"
                            Layout.fillWidth: true
                            implicitHeight: cloudServerCol.implicitHeight + 24
                            color: theme.surfaceRaised
                            border.color: theme.borderColor
                            radius: theme.radius

                            property bool serverConfigExpanded: false
                            property bool prevCustomServer: backend.cloudIsCustomServer
                            property string prevServerError: backend.cloudServerError
                            property string lastSyncedApiUrl: backend.cloudApiUrl

                            function syncInitialState() {
                                serverConfigExpanded = backend.cloudIsCustomServer || backend.cloudApiUrlEnvOverridden || backend.cloudServerError.length > 0
                                prevCustomServer = backend.cloudIsCustomServer
                                prevServerError = backend.cloudServerError
                                cloudApiUrlField.text = backend.cloudApiUrl
                                lastSyncedApiUrl = backend.cloudApiUrl
                            }

                            Component.onCompleted: syncInitialState()

                            Connections {
                                target: backend
                                function onCloudAccountChanged() {
                                    if (backend.cloudApiUrl !== cloudServerCard.lastSyncedApiUrl) {
                                        cloudApiUrlField.text = backend.cloudApiUrl
                                        cloudServerCard.lastSyncedApiUrl = backend.cloudApiUrl
                                    }
                                    if ((!cloudServerCard.prevCustomServer && backend.cloudIsCustomServer)
                                        || (cloudServerCard.prevServerError.length === 0 && backend.cloudServerError.length > 0)
                                        || backend.cloudApiUrlEnvOverridden) {
                                        cloudServerCard.serverConfigExpanded = true
                                    }
                                    cloudServerCard.prevCustomServer = backend.cloudIsCustomServer
                                    cloudServerCard.prevServerError = backend.cloudServerError
                                }
                            }

                            ColumnLayout {
                                id: cloudServerCol
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 10

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8

                                    Label {
                                        text: qsTr("Self-Hosted Server")
                                        font.bold: true
                                    }

                                    Label {
                                        objectName: "cloudActiveServerUrlLabel"
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                        color: backend.cloudIsCustomServer ? theme.accent : theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: backend.cloudApiUrl
                                    }

                                    AccentButton {
                                        objectName: "cloudServerToggleBtn"
                                        flat: true
                                        text: cloudServerCard.serverConfigExpanded ? qsTr("Hide") : qsTr("Configure")
                                        onClicked: cloudServerCard.serverConfigExpanded = !cloudServerCard.serverConfigExpanded
                                    }
                                }

                                ColumnLayout {
                                    id: cloudServerConfigBox
                                    objectName: "cloudServerConfigBox"
                                    Layout.fillWidth: true
                                    visible: cloudServerCard.serverConfigExpanded
                                    spacing: 8

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8

                                        FlatTextField {
                                            id: cloudApiUrlField
                                            objectName: "cloudApiUrlField"
                                            Layout.fillWidth: true
                                            text: backend.cloudApiUrl
                                            placeholderText: "https://mailien-api.caballus.tech"
                                            enabled: !backend.cloudApiUrlEnvOverridden
                                            onAccepted: {
                                                if (!backend.cloudApiUrlEnvOverridden && backend.setCloudApiUrl(text)) {
                                                    text = backend.cloudApiUrl
                                                    cloudServerCard.lastSyncedApiUrl = backend.cloudApiUrl
                                                }
                                            }
                                        }

                                        AccentButton {
                                            objectName: "cloudSaveApiUrlBtn"
                                            text: qsTr("Save Server URL")
                                            highlighted: true
                                            enabled: !backend.cloudApiUrlEnvOverridden
                                            onClicked: {
                                                if (backend.setCloudApiUrl(cloudApiUrlField.text)) {
                                                    cloudApiUrlField.text = backend.cloudApiUrl
                                                    cloudServerCard.lastSyncedApiUrl = backend.cloudApiUrl
                                                }
                                            }
                                        }

                                        AccentButton {
                                            objectName: "cloudResetApiUrlBtn"
                                            text: qsTr("Reset to Default")
                                            enabled: !backend.cloudApiUrlEnvOverridden && backend.cloudIsCustomServer
                                            onClicked: {
                                                backend.resetCloudApiUrl()
                                                cloudApiUrlField.text = backend.cloudApiUrl
                                                cloudServerCard.lastSyncedApiUrl = backend.cloudApiUrl
                                            }
                                        }
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Changing the server signs out of the previous server without touching local Fastmail/Gmail accounts, BYOK keys, or local MCP.")
                                    }

                                    Label {
                                        objectName: "cloudApiUrlEnvNotice"
                                        Layout.fillWidth: true
                                        visible: backend.cloudApiUrlEnvOverridden
                                        wrapMode: Text.Wrap
                                        color: theme.warning
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Server URL is overridden by the MAILIEN_CLOUD_API_URL environment variable.")
                                    }

                                    Label {
                                        objectName: "cloudServerStatusLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudServerStatus.length > 0
                                        text: backend.cloudServerStatus
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }

                                    Label {
                                        objectName: "cloudServerErrorLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudServerError.length > 0
                                        text: backend.cloudServerError
                                        wrapMode: Text.Wrap
                                        color: theme.danger
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }
                                }
                            }
                        }

                        // Signed-out state
                        ColumnLayout {
                            objectName: "cloudSignedOutPanel"
                            Layout.fillWidth: true
                            visible: !backend.cloudSignedIn
                            spacing: 14

                            Rectangle {
                                Layout.fillWidth: true
                                implicitHeight: ossNoteCol.implicitHeight + 20
                                color: theme.surfaceMuted
                                border.color: theme.borderColor
                                radius: theme.radius

                                ColumnLayout {
                                    id: ossNoteCol
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    spacing: 4

                                    Label {
                                        text: qsTr("100% Free MIT Open-Source Guarantee")
                                        font.bold: true
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Local Fastmail & Gmail sync, Scam Shield heuristics, BYOK AI keys, and local MCP are always 100% free under the MIT license. Signing out or canceling Mailien Pro never disables local features.")
                                    }
                                }
                            }

                            Rectangle {
                                Layout.fillWidth: true
                                implicitHeight: cloudAuthCol.implicitHeight + 24
                                color: theme.surfaceRaised
                                border.color: theme.borderStrong
                                radius: theme.radius

                                ColumnLayout {
                                    id: cloudAuthCol
                                    anchors.fill: parent
                                    anchors.margins: 12
                                    spacing: 10

                                    Label {
                                        text: qsTr("Sign in to Mailien Pro")
                                        font.bold: true
                                        font.pixelSize: theme.textSize + 1
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Enter your email to receive a 6-digit login code (no password needed). Unlocks zero-setup Managed AI Scam Shield and zero-knowledge encrypted cross-device state sync.")
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8

                                        FlatTextField {
                                            id: cloudEmailField
                                            objectName: "cloudEmailField"
                                            Layout.fillWidth: true
                                            placeholderText: qsTr("you@example.com")
                                            enabled: !backend.cloudAuthBusy
                                            onAccepted: {
                                                if (text.trim().length > 0 && !backend.cloudAuthBusy)
                                                    backend.startCloudAuth(text)
                                            }
                                        }

                                        AccentButton {
                                            objectName: "cloudSendCodeBtn"
                                            text: (backend.cloudAuthBusy && backend.cloudChallengeId.length === 0)
                                                  ? qsTr("Sending...")
                                                  : qsTr("Send Login Code")
                                            highlighted: true
                                            enabled: !backend.cloudAuthBusy && cloudEmailField.text.trim().length > 0
                                            onClicked: backend.startCloudAuth(cloudEmailField.text)
                                        }
                                    }

                                    ColumnLayout {
                                        objectName: "cloudVerifyBox"
                                        Layout.fillWidth: true
                                        visible: backend.cloudChallengeId.length > 0
                                        spacing: 8

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 8

                                            FlatTextField {
                                                id: cloudCodeField
                                                objectName: "cloudCodeField"
                                                Layout.fillWidth: true
                                                placeholderText: qsTr("6-digit login code or verification token")
                                                enabled: !backend.cloudAuthBusy
                                                onAccepted: {
                                                    if (text.trim().length > 0 && !backend.cloudAuthBusy)
                                                        backend.verifyCloudAuth(text, cloudDeviceNameField.text)
                                                }
                                            }

                                            FlatTextField {
                                                id: cloudDeviceNameField
                                                objectName: "cloudDeviceNameField"
                                                Layout.preferredWidth: 190
                                                placeholderText: qsTr("Device name (optional)")
                                                enabled: !backend.cloudAuthBusy
                                            }

                                            AccentButton {
                                                objectName: "cloudVerifyBtn"
                                                text: qsTr("Verify & Sign In")
                                                highlighted: true
                                                enabled: !backend.cloudAuthBusy && cloudCodeField.text.trim().length > 0
                                                onClicked: backend.verifyCloudAuth(cloudCodeField.text, cloudDeviceNameField.text)
                                            }

                                            AccentButton {
                                                objectName: "cloudCancelAuthBtn"
                                                text: qsTr("Cancel")
                                                flat: true
                                                enabled: !backend.cloudAuthBusy
                                                onClicked: backend.cancelCloudAuth()
                                            }
                                        }
                                    }

                                    Label {
                                        objectName: "cloudAuthStatusLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudAuthStatus.length > 0
                                        text: backend.cloudAuthStatus
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }

                                    Label {
                                        objectName: "cloudAuthErrorLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudAuthError.length > 0
                                        text: backend.cloudAuthError
                                        wrapMode: Text.Wrap
                                        color: theme.danger
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }
                                }
                            }
                        }

                        // Signed-in state
                        ColumnLayout {
                            objectName: "cloudSignedInPanel"
                            Layout.fillWidth: true
                            visible: backend.cloudSignedIn
                            spacing: 14

                            // Account & Plan card
                            Rectangle {
                                objectName: "cloudAccountCard"
                                Layout.fillWidth: true
                                implicitHeight: cloudAccountCol.implicitHeight + 24
                                color: theme.surfaceRaised
                                border.color: theme.borderColor
                                radius: theme.radius

                                ColumnLayout {
                                    id: cloudAccountCol
                                    anchors.fill: parent
                                    anchors.margins: 12
                                    spacing: 10

                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8

                                        Label {
                                            objectName: "cloudSignedInEmailLabel"
                                            text: backend.cloudEmail.length > 0 ? backend.cloudEmail : qsTr("Signed-in Account")
                                            font.bold: true
                                        }

                                        Rectangle {
                                            implicitWidth: planBadgeLbl.implicitWidth + 12
                                            implicitHeight: 20
                                            radius: Math.min(4, theme.radius)
                                            color: theme.surfaceMuted
                                            border.color: theme.borderStrong
                                            border.width: 1

                                            Label {
                                                id: planBadgeLbl
                                                objectName: "cloudPlanBadgeLabel"
                                                anchors.centerIn: parent
                                                font.pixelSize: Math.max(10, theme.textSize - 2)
                                                text: backend.cloudPlan === "self_hosted"
                                                      ? qsTr("Self-Hosted")
                                                      : (backend.cloudPlan === "pro_annual"
                                                         ? qsTr("Pro Annual")
                                                         : (backend.cloudPlan === "pro_monthly" ? qsTr("Pro Monthly") : qsTr("Free")))
                                            }
                                        }

                                        Rectangle {
                                            objectName: "cloudStatusBadge"
                                            implicitWidth: statusBadgeLbl.implicitWidth + 12
                                            implicitHeight: 20
                                            radius: Math.min(4, theme.radius)
                                            color: theme.background
                                            border.width: 1
                                            border.color: (backend.cloudSubscriptionStatus === "active" || backend.cloudSubscriptionStatus === "trialing")
                                                          ? theme.success
                                                          : (backend.cloudSubscriptionStatus === "past_due" ? theme.warning : theme.borderStrong)

                                            Label {
                                                id: statusBadgeLbl
                                                objectName: "cloudStatusBadgeLabel"
                                                anchors.centerIn: parent
                                                font.pixelSize: Math.max(10, theme.textSize - 2)
                                                color: (backend.cloudSubscriptionStatus === "active" || backend.cloudSubscriptionStatus === "trialing")
                                                       ? theme.success
                                                       : (backend.cloudSubscriptionStatus === "past_due" ? theme.warning : theme.textMuted)
                                                text: (backend.cloudIsSelfHosted && backend.cloudSubscriptionStatus === "active")
                                                      ? qsTr("Active")
                                                      : ((backend.cloudSubscriptionStatus === "active" || backend.cloudSubscriptionStatus === "trialing")
                                                         ? qsTr("Pro Active")
                                                         : (backend.cloudSubscriptionStatus === "past_due"
                                                            ? qsTr("Past Due")
                                                            : (backend.cloudSubscriptionStatus === "canceled" ? qsTr("Canceled") : qsTr("Inactive"))))
                                            }
                                        }

                                        Item { Layout.fillWidth: true }

                                        AccentButton {
                                            objectName: "cloudRefreshBtn"
                                            text: backend.cloudAccountBusy ? qsTr("Refreshing...") : qsTr("Refresh")
                                            flat: true
                                            enabled: !backend.cloudAccountBusy
                                            onClicked: backend.refreshCloudAccount()
                                        }
                                        AccentButton {
                                            objectName: "cloudSignOutBtn"
                                            text: qsTr("Sign Out")
                                            flat: true
                                            onClicked: backend.signOutCloud(false)
                                        }
                                        AccentButton {
                                            objectName: "cloudSignOutAllBtn"
                                            text: qsTr("Sign Out All Devices")
                                            flat: true
                                            onClicked: backend.signOutCloud(true)
                                        }
                                    }

                                    // Amber warning banner for past_due
                                    Rectangle {
                                        objectName: "cloudPastDueBanner"
                                        Layout.fillWidth: true
                                        visible: !backend.cloudIsSelfHosted && backend.cloudSubscriptionStatus === "past_due"
                                        implicitHeight: pastDueLbl.implicitHeight + 14
                                        color: theme.background
                                        border.color: theme.warning
                                        border.width: 1
                                        radius: Math.min(4, theme.radius)

                                        Label {
                                            id: pastDueLbl
                                            anchors.fill: parent
                                            anchors.margins: 7
                                            wrapMode: Text.Wrap
                                            color: theme.warning
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: qsTr("Payment failed — update card in Billing Portal")
                                        }
                                    }

                                    // Inactive / Canceled notice
                                    Label {
                                        objectName: "cloudInactiveNotice"
                                        Layout.fillWidth: true
                                        visible: !backend.cloudIsSelfHosted && !backend.cloudIsProEntitled && backend.cloudSubscriptionStatus !== "past_due"
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: backend.cloudSubscriptionStatus === "canceled"
                                              ? qsTr("Your Mailien Pro subscription is canceled. Encrypted sync stays read-only for 30 days. Local sync, Scam Shield heuristics, BYOK AI, and local MCP continue working normally.")
                                              : qsTr("Upgrade to Mailien Pro for zero-setup Managed AI Scam Shield (1,500 checks/mo) and end-to-end encrypted state sync across devices.")
                                    }

                                    Label {
                                        Layout.fillWidth: true
                                        visible: !backend.cloudIsSelfHosted && backend.cloudIsProEntitled && backend.cloudCancelAtPeriodEnd && backend.cloudCurrentPeriodEnd > 0
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Subscription will end after the current billing period (%1).").arg(new Date(Number(backend.cloudCurrentPeriodEnd) * 1000).toLocaleDateString())
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        visible: !backend.cloudIsSelfHosted
                                        spacing: 8

                                        AccentButton {
                                            objectName: "cloudSubMonthlyBtn"
                                            visible: !backend.cloudIsSelfHosted && !backend.cloudIsProEntitled && backend.cloudSubscriptionStatus !== "past_due"
                                            text: qsTr("Subscribe Monthly ($6/mo)")
                                            highlighted: true
                                            enabled: !backend.cloudBillingBusy
                                            onClicked: backend.startCloudCheckout("pro_monthly")
                                        }

                                        AccentButton {
                                            objectName: "cloudSubAnnualBtn"
                                            visible: !backend.cloudIsSelfHosted && !backend.cloudIsProEntitled && backend.cloudSubscriptionStatus !== "past_due"
                                            text: qsTr("Subscribe Annual ($58/yr)")
                                            enabled: !backend.cloudBillingBusy
                                            onClicked: backend.startCloudCheckout("pro_annual")
                                        }

                                        AccentButton {
                                            objectName: "cloudManageBillingBtn"
                                            visible: !backend.cloudIsSelfHosted && (backend.cloudIsProEntitled || backend.cloudSubscriptionStatus === "past_due" || backend.cloudSubscriptionStatus === "canceled")
                                            text: qsTr("Manage Billing")
                                            highlighted: backend.cloudSubscriptionStatus === "past_due"
                                            enabled: !backend.cloudBillingBusy
                                            onClicked: backend.openCloudBillingPortal()
                                        }

                                        Label {
                                            visible: !backend.cloudIsSelfHosted && backend.cloudCheckoutPolling
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: qsTr("Waiting for checkout confirmation...")
                                        }
                                    }

                                    Label {
                                        objectName: "cloudAccountStatusLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudAccountStatus.length > 0
                                        text: backend.cloudAccountStatus
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }

                                    RowLayout {
                                        objectName: "cloudBillingUrlFallbackRow"
                                        Layout.fillWidth: true
                                        visible: backend.cloudBillingUrl.length > 0
                                        spacing: 8

                                        AccentButton {
                                            objectName: "cloudOpenBillingUrlBtn"
                                            text: qsTr("Open Link")
                                            onClicked: backend.openExternalLink(backend.cloudBillingUrl)
                                        }

                                        AccentButton {
                                            objectName: "cloudCopyBillingUrlBtn"
                                            text: qsTr("Copy Link")
                                            flat: true
                                            onClicked: backend.copyToClipboard(backend.cloudBillingUrl, qsTr("Billing link copied"))
                                        }
                                    }

                                    Label {
                                        objectName: "cloudAccountErrorLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudAccountError.length > 0
                                        text: backend.cloudAccountError
                                        wrapMode: Text.Wrap
                                        color: theme.danger
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }
                                }
                            }

                            // AI Quota card
                            Rectangle {
                                objectName: "cloudQuotaCard"
                                Layout.fillWidth: true
                                visible: backend.cloudIsProEntitled
                                implicitHeight: cloudQuotaCol.implicitHeight + 24
                                color: theme.surfaceRaised
                                border.color: theme.borderColor
                                radius: theme.radius

                                ColumnLayout {
                                    id: cloudQuotaCol
                                    anchors.fill: parent
                                    anchors.margins: 12
                                    spacing: 8

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Label {
                                            text: qsTr("Managed AI Scam Shield Quota")
                                            font.bold: true
                                        }
                                        Item { Layout.fillWidth: true }
                                        Label {
                                            objectName: "cloudQuotaLabel"
                                            visible: !(backend.cloudIsSelfHosted && backend.cloudAiUsageLimit <= 0)
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: qsTr("%1 / %2 checks used (%3)")
                                                .arg(backend.cloudAiUsageUsed)
                                                .arg(backend.cloudAiUsageLimit > 0 ? backend.cloudAiUsageLimit : 1500)
                                                .arg(backend.cloudAiUsagePeriod.length > 0 ? backend.cloudAiUsagePeriod : qsTr("current month"))
                                        }
                                    }

                                    Label {
                                        objectName: "cloudSelfHostedNoAiLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudIsSelfHosted && backend.cloudAiUsageLimit <= 0
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Managed AI is not configured on this self-hosted server (local heuristics and BYOK AI remain active).")
                                    }

                                    Rectangle {
                                        objectName: "cloudQuotaBar"
                                        Layout.fillWidth: true
                                        visible: !(backend.cloudIsSelfHosted && backend.cloudAiUsageLimit <= 0)
                                        implicitHeight: 8
                                        radius: 4
                                        color: theme.background
                                        border.color: theme.borderColor
                                        border.width: 1

                                        Rectangle {
                                            height: parent.height
                                            radius: 4
                                            readonly property int effLimit: backend.cloudAiUsageLimit > 0 ? backend.cloudAiUsageLimit : 1500
                                            width: Math.round(parent.width * Math.min(1, backend.cloudAiUsageUsed / Math.max(1, effLimit)))
                                            color: backend.cloudAiUsageUsed >= effLimit * 0.9 ? theme.warning : theme.accent
                                        }
                                    }
                                }
                            }

                            // Encrypted State Sync card
                            Rectangle {
                                objectName: "cloudSyncCard"
                                Layout.fillWidth: true
                                implicitHeight: cloudSyncCol.implicitHeight + 24
                                color: theme.surfaceRaised
                                border.color: theme.borderColor
                                radius: theme.radius

                                ColumnLayout {
                                    id: cloudSyncCol
                                    anchors.fill: parent
                                    anchors.margins: 12
                                    spacing: 10

                                    Label {
                                        text: qsTr("Encrypted State Sync")
                                        font.bold: true
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.Wrap
                                        color: theme.textMuted
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Zero-knowledge end-to-end encryption (Argon2id + XChaCha20-Poly1305). Your Sync Recovery Key never leaves your devices. Syncs trusted senders, image allowlists, scam verdicts, and safe non-secret preferences — never API keys, tokens, or emails.")
                                    }

                                    Label {
                                        objectName: "cloudSyncProRequiredLabel"
                                        Layout.fillWidth: true
                                        visible: !backend.cloudIsProEntitled && !backend.cloudSyncUnlocked
                                        wrapMode: Text.Wrap
                                        color: theme.warning
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        text: qsTr("Active Mailien Pro subscription required to initialize or reset encrypted sync.")
                                    }

                                    Rectangle {
                                        Layout.fillWidth: true
                                        visible: backend.cloudSyncPaused && backend.cloudSyncPauseReason.length > 0
                                        implicitHeight: syncPauseLbl.implicitHeight + 12
                                        color: theme.background
                                        border.color: theme.warning
                                        border.width: 1
                                        radius: Math.min(4, theme.radius)

                                        Label {
                                            id: syncPauseLbl
                                            anchors.fill: parent
                                            anchors.margins: 6
                                            wrapMode: Text.Wrap
                                            color: theme.warning
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: backend.cloudSyncPauseReason
                                        }
                                    }

                                    // Dismissible Recovery Key display box
                                    Rectangle {
                                        objectName: "cloudRecoveryKeyBox"
                                        Layout.fillWidth: true
                                        visible: backend.cloudRecoveryKeyDisplay.length > 0
                                        implicitHeight: recoveryKeyCol.implicitHeight + 20
                                        color: theme.background
                                        border.color: theme.accent
                                        border.width: 1
                                        radius: Math.min(4, theme.radius)

                                        ColumnLayout {
                                            id: recoveryKeyCol
                                            anchors.fill: parent
                                            anchors.margins: 10
                                            spacing: 8

                                            Label {
                                                Layout.fillWidth: true
                                                wrapMode: Text.Wrap
                                                font.bold: true
                                                color: theme.warning
                                                text: qsTr("Save your Sync Recovery Key — it cannot be recovered from the server if lost:")
                                            }

                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 8

                                                FlatTextField {
                                                    objectName: "cloudRecoveryKeyText"
                                                    Layout.fillWidth: true
                                                    readOnly: true
                                                    text: backend.cloudRecoveryKeyDisplay
                                                    font.family: theme.fontMono
                                                }

                                                AccentButton {
                                                    objectName: "cloudCopyRecoveryKeyBtn"
                                                    text: qsTr("Copy Recovery Key")
                                                    highlighted: true
                                                    onClicked: backend.copyToClipboard(backend.cloudRecoveryKeyDisplay, qsTr("Sync recovery key copied"))
                                                }

                                                AccentButton {
                                                    objectName: "cloudDismissRecoveryKeyBtn"
                                                    text: qsTr("Dismiss")
                                                    flat: true
                                                    onClicked: backend.clearCloudRecoveryKeyDisplay()
                                                }
                                            }
                                        }
                                    }

                                    // Locked sync state
                                    ColumnLayout {
                                        objectName: "cloudSyncLockedBox"
                                        Layout.fillWidth: true
                                        visible: !backend.cloudSyncUnlocked
                                        spacing: 8

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 8

                                            FlatTextField {
                                                id: cloudVaultPassphraseField
                                                objectName: "cloudVaultPassphraseField"
                                                Layout.fillWidth: true
                                                echoMode: TextInput.Password
                                                placeholderText: qsTr("Optional custom passphrase (leave blank for generated key)")
                                                enabled: !backend.cloudSyncBusy && backend.cloudIsProEntitled
                                            }

                                            AccentButton {
                                                objectName: "cloudInitVaultBtn"
                                                text: qsTr("Initialize Encrypted Vault")
                                                highlighted: true
                                                enabled: !backend.cloudSyncBusy && backend.cloudIsProEntitled
                                                onClicked: {
                                                    backend.setupCloudSyncVault(cloudVaultPassphraseField.text)
                                                    cloudVaultPassphraseField.text = ""
                                                }
                                            }
                                        }

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 8

                                            FlatTextField {
                                                id: cloudUnlockKeyField
                                                objectName: "cloudUnlockKeyField"
                                                Layout.fillWidth: true
                                                placeholderText: qsTr("Enter Sync Recovery Key")
                                                enabled: !backend.cloudSyncBusy
                                                onAccepted: {
                                                    if (text.trim().length > 0)
                                                        backend.unlockCloudSyncVault(text)
                                                }
                                            }

                                            AccentButton {
                                                objectName: "cloudUnlockVaultBtn"
                                                text: qsTr("Unlock Vault")
                                                enabled: !backend.cloudSyncBusy && cloudUnlockKeyField.text.trim().length > 0
                                                onClicked: backend.unlockCloudSyncVault(cloudUnlockKeyField.text)
                                            }
                                        }
                                    }

                                    // Unlocked sync state
                                    ColumnLayout {
                                        objectName: "cloudSyncUnlockedBox"
                                        Layout.fillWidth: true
                                        visible: backend.cloudSyncUnlocked
                                        spacing: 8

                                        Label {
                                            objectName: "cloudSyncStatusLabel"
                                            Layout.fillWidth: true
                                            wrapMode: Text.Wrap
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: qsTr("Vault unlocked  •  Seq: %1  •  Key version: v%2  •  Last sync: %3")
                                                .arg(backend.cloudSyncLastSeq)
                                                .arg(backend.cloudSyncKeyVersion)
                                                .arg(backend.cloudSyncLastSyncAtMs > 0
                                                     ? new Date(Number(backend.cloudSyncLastSyncAtMs)).toLocaleString()
                                                     : qsTr("Never"))
                                        }

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 8

                                            AccentButton {
                                                objectName: "cloudSyncNowBtn"
                                                text: backend.cloudSyncBusy ? qsTr("Syncing...") : qsTr("Sync Now")
                                                highlighted: true
                                                enabled: !backend.cloudSyncBusy
                                                onClicked: backend.syncCloudNow()
                                            }

                                            AccentButton {
                                                objectName: "cloudRotateKeyBtn"
                                                text: qsTr("Rotate Recovery Key")
                                                enabled: !backend.cloudSyncBusy && backend.cloudIsProEntitled
                                                onClicked: backend.rotateCloudSyncKey()
                                            }
                                        }
                                    }

                                    // Reset Cloud Sync Vault (with confirmation)
                                    RowLayout {
                                        Layout.fillWidth: true
                                        spacing: 8

                                        AccentButton {
                                            objectName: "cloudResetVaultBtn"
                                            text: root.cloudConfirmReset
                                                  ? qsTr("Confirm Reset Cloud Sync Vault")
                                                  : qsTr("Reset Cloud Sync Vault")
                                            flat: !root.cloudConfirmReset
                                            highlighted: root.cloudConfirmReset
                                            enabled: !backend.cloudSyncBusy && backend.cloudIsProEntitled
                                            onClicked: {
                                                if (!root.cloudConfirmReset) {
                                                    root.cloudConfirmReset = true
                                                } else {
                                                    root.cloudConfirmReset = false
                                                    backend.resetCloudSyncVault(true)
                                                }
                                            }
                                        }

                                        AccentButton {
                                            visible: root.cloudConfirmReset
                                            text: qsTr("Cancel")
                                            flat: true
                                            onClicked: root.cloudConfirmReset = false
                                        }

                                        Label {
                                            visible: root.cloudConfirmReset
                                            Layout.fillWidth: true
                                            wrapMode: Text.Wrap
                                            color: theme.warning
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            text: qsTr("Deletes cloud vault ciphertext and re-uploads from this device.")
                                        }
                                    }

                                    Label {
                                        objectName: "cloudSyncErrorLabel"
                                        Layout.fillWidth: true
                                        visible: backend.cloudSyncError.length > 0
                                        text: backend.cloudSyncError
                                        wrapMode: Text.Wrap
                                        color: theme.danger
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                    }
                                }
                            }
                        }

                        Item { Layout.fillHeight: true }
                    }
                }
            }
        }
    }
}
