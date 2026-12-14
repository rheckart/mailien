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
    width: Math.min(parent ? parent.width - 64 : 820, 820)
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
        if (sigIdBox.currentIndex >= 0)
            sigEditor.text = sigIdBox.currentValue || ""
    }

    property int gmailAuthMode: 0 // 0 = OAuth, 1 = App Password IMAP
    property bool mcpRevealToken: false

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

                Row {
                    spacing: 4
                    Repeater {
                        model: [qsTr("Accounts"), qsTr("Signatures"), qsTr("Appearance"), qsTr("Desktop"), qsTr("MCP"), qsTr("Scam Shield")]
                        delegate: AccentButton {
                            required property int index
                            required property string modelData
                            text: modelData
                            highlighted: backend.settingsTab === index
                            flat: backend.settingsTab !== index
                            onClicked: backend.setSettingsTab(index)
                        }
                    }
                }

                Item { Layout.fillWidth: true }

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
                                    spacing: 6
                                    Label { text: qsTr("Provider:") }
                                    Repeater {
                                        model: [
                                            { id: "gemini", label: "Gemini" },
                                            { id: "openai", label: "OpenAI" },
                                            { id: "openrouter", label: "OpenRouter" },
                                            { id: "anthropic", label: "Anthropic" },
                                            { id: "custom", label: "Custom / Ollama" }
                                        ]
                                        delegate: AccentButton {
                                            required property var modelData
                                            text: modelData.label
                                            highlighted: backend.scamShieldAiProvider === modelData.id
                                            flat: backend.scamShieldAiProvider !== modelData.id
                                            onClicked: backend.setScamShieldAiProvider(modelData.id)
                                        }
                                    }
                                }

                                RowLayout {
                                    Layout.fillWidth: true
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
                                    Layout.fillWidth: true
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
        }
    }
}
