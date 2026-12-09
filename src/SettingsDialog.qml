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
                        model: [qsTr("Accounts"), qsTr("Signatures"), qsTr("Appearance"), qsTr("Desktop")]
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
                    anchors.fill: parent
                    anchors.margins: 20
                    contentWidth: availableWidth

                    ColumnLayout {
                        width: parent.width
                        spacing: 16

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
                                required property string accountId
                                required property string provider
                                required property string providerLabel
                                required property string email
                                required property string status
                                required property string lastError
                                required property string lastSyncText

                                Layout.fillWidth: true
                                implicitHeight: accRow.implicitHeight + 16
                                color: theme.surfaceMuted
                                border.color: theme.borderColor
                                radius: Math.min(4, theme.radius)

                                RowLayout {
                                    id: accRow
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    spacing: 10

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        Label { text: email; font.bold: true }
                                        Label {
                                            text: qsTr("%1  •  Status: %2  •  Last sync: %3").arg(providerLabel, status, lastSyncText)
                                            font.pixelSize: Math.max(11, theme.textSize - 2)
                                            color: status === "ok" ? theme.textMuted : theme.warning
                                        }
                                        Label {
                                            visible: lastError.length > 0
                                            Layout.fillWidth: true
                                            text: lastError
                                            wrapMode: Text.Wrap
                                            color: theme.danger
                                            font.pixelSize: Math.max(11, theme.textSize - 2)
                                        }
                                    }

                                    AccentButton {
                                        visible: provider === "gmail_oauth"
                                        text: qsTr("Reconnect")
                                        flat: true
                                        onClicked: backend.reconnectGmailAccount(accountId)
                                    }
                                    AccentButton {
                                        text: qsTr("Test")
                                        flat: true
                                        onClicked: backend.testAccount(accountId)
                                    }
                                    AccentButton {
                                        text: qsTr("Remove")
                                        flat: true
                                        onClicked: backend.removeAccount(accountId)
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
                            anchors.fill: parent
                            anchors.margins: 1
                            contentWidth: availableWidth
                            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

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

                    Item { Layout.fillHeight: true }
                }
            }
        }
    }
}
