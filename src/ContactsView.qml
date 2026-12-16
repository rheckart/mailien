import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

Rectangle {
    id: root
    objectName: "contactsView"
    color: theme.background

    property bool rightToLeft: false

    LayoutMirroring.childrenInherit: true
    Binding {
        target: root
        property: "LayoutMirroring.enabled"
        value: true
        when: root.rightToLeft
    }

    readonly property var currentContact: backend.selectedContact || ({})
    readonly property bool isEditing: Boolean(backend.contactEditing)
    readonly property bool editingTracker: Boolean(backend.contactEditing)
    readonly property var contactTracker: backend.selectedContact

    property string editingContactId: ""
    property string formError: ""
    property string copiedFieldKey: ""

    onEditingTrackerChanged: {
        if (editingTracker)
            loadContactForm()
        else
            formError = ""
    }

    onContactTrackerChanged: {
        copiedFieldKey = ""
        if (isEditing)
            loadContactForm()
    }

    Timer {
        id: copiedTimer
        interval: 1500
        repeat: false
        onTriggered: root.copiedFieldKey = ""
    }

    TextEdit {
        id: clipboardHelper
        visible: false
    }

    function copyTextValue(fieldKey, value) {
        if (!value || String(value).length === 0)
            return
        clipboardHelper.text = String(value)
        clipboardHelper.selectAll()
        clipboardHelper.copy()
        copiedFieldKey = fieldKey
        copiedTimer.restart()
    }

    function formattedAddress(displayName, email) {
        let em = email ? String(email).trim() : ""
        if (em.length === 0)
            return ""
        let nm = displayName ? String(displayName).trim() : ""
        if (nm.length === 0)
            return em
        return nm + " <" + em + ">"
    }

    function contactInitials(initials, displayName, email) {
        if (initials && String(initials).trim().length > 0)
            return String(initials).trim().toUpperCase()
        let src = (displayName && String(displayName).trim().length > 0)
                  ? String(displayName).trim()
                  : (email ? String(email).trim() : "")
        if (src.length === 0)
            return "?"
        let parts = src.split(/\s+/)
        if (parts.length >= 2)
            return String(parts[0].charAt(0) + parts[parts.length - 1].charAt(0)).toUpperCase()
        return src.charAt(0).toUpperCase()
    }

    component BookMetaItem: Item {
        required property int index
        required property string bookId
        required property bool readOnly
    }

    function firstWritableBookIndex() {
        for (let i = 0; i < bookMetaRepeater.count; ++i) {
            let it = bookMetaRepeater.itemAt(i) as BookMetaItem
            if (it && !it.readOnly)
                return i
        }
        return 0
    }

    function loadContactForm() {
        let sc = backend.selectedContact || ({})
        editingContactId = sc.id ? String(sc.id) : ""
        formError = ""

        let bId = sc.addressBookId ? String(sc.addressBookId) : (backend.selectedAddressBookId ? String(backend.selectedAddressBookId) : "")
        if (bId.length > 0) {
            let idx = bookBox.indexOfValue(bId)
            bookBox.currentIndex = idx >= 0 ? idx : (bookBox.count > 0 ? firstWritableBookIndex() : -1)
        } else if (bookBox.count > 0) {
            bookBox.currentIndex = firstWritableBookIndex()
        }

        displayNameField.text = sc.displayName ? String(sc.displayName) : ""
        givenNameField.text = sc.givenName ? String(sc.givenName) : ""
        familyNameField.text = sc.familyName ? String(sc.familyName) : ""
        emailField.text = sc.email ? String(sc.email) : ""
        secondaryEmailField.text = sc.secondaryEmail ? String(sc.secondaryEmail) : ""
        phoneField.text = sc.phone ? String(sc.phone) : ""
        organizationField.text = sc.organization ? String(sc.organization) : ""
        titleField.text = sc.title ? String(sc.title) : ""
        birthdayField.text = sc.birthday ? String(sc.birthday) : ""
        notesEditor.text = sc.notes ? String(sc.notes) : ""

        displayNameField.forceActiveFocus()
    }

    function saveContactForm() {
        let disp = displayNameField.text.trim()
        let given = givenNameField.text.trim()
        let family = familyNameField.text.trim()
        let email = emailField.text.trim()

        if (disp.length === 0) {
            let combined = (given + " " + family).trim()
            disp = combined.length > 0 ? combined : email
        }

        if (disp.length === 0 && email.length === 0) {
            formError = qsTr("Enter a name or email address.")
            displayNameField.forceActiveFocus()
            return
        }

        formError = ""
        backend.saveContact({
            id: editingContactId,
            addressBookId: bookBox.currentValue !== undefined && bookBox.currentValue !== null
                           ? String(bookBox.currentValue)
                           : "",
            displayName: disp,
            givenName: given,
            familyName: family,
            email: email,
            secondaryEmail: secondaryEmailField.text.trim(),
            phone: phoneField.text.trim(),
            organization: organizationField.text.trim(),
            title: titleField.text.trim(),
            birthday: birthdayField.text.trim(),
            notes: notesEditor.text
        })
    }

    // Hidden metadata repeater for addressBooksModel (readOnly lookup)
    Item {
        visible: false
        Repeater {
            id: bookMetaRepeater
            model: backend.addressBooksModel
            delegate: BookMetaItem {}
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // Left Pane (225px, theme.surfaceMuted)
        Rectangle {
            Layout.preferredWidth: 225
            Layout.minimumWidth: 180
            Layout.fillHeight: true
            color: theme.surfaceMuted

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 12
                spacing: 10

                AccentButton {
                    objectName: "newContactButton"
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: qsTr("+ New Contact")
                    highlighted: true
                    onClicked: backend.startNewContact()
                }

                // All Contacts row
                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: 32
                    radius: Math.min(4, theme.radius)
                    color: (!backend.selectedAddressBookId || backend.selectedAddressBookId.length === 0)
                           ? theme.selectionBg
                           : (allMouse.containsMouse ? theme.surfaceRaised : "transparent")

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 10
                        spacing: 8

                        Label {
                            text: "◉"
                            font.pixelSize: Math.max(11, theme.textSize - 1)
                            color: (!backend.selectedAddressBookId || backend.selectedAddressBookId.length === 0)
                                   ? theme.accent
                                   : theme.textMuted
                        }

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("All Contacts")
                            font.bold: !backend.selectedAddressBookId || backend.selectedAddressBookId.length === 0
                            color: theme.foreground
                            elide: Text.ElideRight
                        }
                    }

                    MouseArea {
                        id: allMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: backend.selectAddressBook("")
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 1
                    color: theme.borderColor
                }

                Label {
                    text: qsTr("Address Books")
                    font.pixelSize: Math.max(11, theme.textSize - 2)
                    font.bold: true
                    color: theme.textMuted
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    ListView {
                        id: addressBooksList
                        objectName: "addressBooksList"
                        anchors.fill: parent
                        clip: true
                        spacing: 2
                        model: backend.addressBooksModel
                        boundsBehavior: Flickable.StopAtBounds
                        maximumFlickVelocity: 5000
                        flickDeceleration: 1800

                        FastWheelHandler {
                            flickable: addressBooksList
                            wheelStep: 150
                            touchpadScale: 1.5
                        }

                        ScrollBar.vertical: ThemedScrollBar {
                            id: addressBooksScrollBar
                        }

                    delegate: Rectangle {
                        id: bookRow
                        required property int index
                        required property string bookId
                        required property string accountId
                        required property string accountEmail
                        required property string name
                        required property int contactCount
                        required property bool readOnly

                        readonly property bool selected: backend.selectedAddressBookId === bookId

                        width: ListView.view.width
                        height: bookCol.implicitHeight + 12
                        radius: Math.min(4, theme.radius)
                        color: selected
                               ? theme.selectionBg
                               : (bookMouse.containsMouse ? theme.surfaceRaised : "transparent")

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            spacing: 8

                            ColumnLayout {
                                id: bookCol
                                Layout.fillWidth: true
                                spacing: 1

                                Label {
                                    Layout.fillWidth: true
                                    text: bookRow.name
                                    font.bold: bookRow.selected
                                    color: theme.foreground
                                    elide: Text.ElideRight
                                }

                                Label {
                                    visible: bookRow.accountEmail.length > 0
                                    Layout.fillWidth: true
                                    text: bookRow.accountEmail
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                    elide: Text.ElideRight
                                }
                            }

                            Rectangle {
                                visible: bookRow.readOnly
                                implicitWidth: bookRoLbl.implicitWidth + 8
                                implicitHeight: 16
                                radius: Math.min(3, theme.radius)
                                color: theme.background
                                border.color: theme.borderColor

                                Label {
                                    id: bookRoLbl
                                    anchors.centerIn: parent
                                    text: qsTr("RO")
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(9, theme.textSize - 4)
                                    color: theme.textMuted
                                }
                            }

                            Label {
                                visible: bookRow.contactCount > 0
                                text: String(bookRow.contactCount)
                                font.family: theme.fontMono
                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                font.bold: bookRow.selected
                                color: bookRow.selected ? theme.foreground : theme.textMuted
                            }
                        }

                        MouseArea {
                            id: bookMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: backend.selectAddressBook(bookRow.bookId)
                        }
                    }

                    Label {
                        anchors.centerIn: parent
                        visible: addressBooksList.count === 0
                        width: parent.width - 16
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: qsTr("No address books")
                        font.pixelSize: Math.max(11, theme.textSize - 1)
                        color: theme.textMuted
                    }
                    }

                    ScrollEdgeFades {
                        anchors.fill: addressBooksList
                        target: addressBooksList
                        fadeColor: theme.surfaceMuted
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

        // Middle Pane (340px, search + Sync + contacts list)
        Rectangle {
            Layout.preferredWidth: 340
            Layout.minimumWidth: 260
            Layout.fillHeight: true
            color: theme.background

            ColumnLayout {
                anchors.fill: parent
                spacing: 0

                // Top 40px Search + Sync bar
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 40
                    color: theme.background

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 12
                        anchors.rightMargin: 10
                        spacing: 8

                        FlatTextField {
                            id: contactsSearchField
                            objectName: "contactsSearchField"
                            Layout.fillWidth: true
                            implicitHeight: 28
                            clearable: true
                            clearToolTip: qsTr("Clear search")
                            placeholderText: qsTr("Search contacts...")
                            text: backend.contactsSearchQuery
                            onTextChanged: {
                                if (text !== backend.contactsSearchQuery)
                                    backend.setContactsSearchQuery(text)
                            }
                            onAccepted: root.forceActiveFocus()
                            onCleared: root.forceActiveFocus()
                            Keys.onEscapePressed: {
                                text = ""
                                backend.setContactsSearchQuery("")
                                root.forceActiveFocus()
                            }
                            Connections {
                                target: backend
                                function onContactsChanged() {
                                    if (contactsSearchField.text !== backend.contactsSearchQuery)
                                        contactsSearchField.text = backend.contactsSearchQuery
                                }
                            }
                        }

                        AccentButton {
                            text: backend.contactsSyncing ? qsTr("Syncing...") : qsTr("Sync")
                            flat: true
                            enabled: !backend.contactsSyncing
                            implicitHeight: 28
                            onClicked: backend.syncContactsNow()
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

                // Contacts ListView
                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    ListView {
                        id: contactsList
                        objectName: "contactsList"
                        anchors.fill: parent
                        clip: true
                        model: backend.contactsModel
                        boundsBehavior: Flickable.StopAtBounds
                        maximumFlickVelocity: 5000
                        flickDeceleration: 1800

                        FastWheelHandler {
                            flickable: contactsList
                            wheelStep: 180
                            touchpadScale: 1.6
                        }

                        ScrollBar.vertical: ThemedScrollBar {
                            id: contactsScrollBar
                            objectName: "contactsScrollBar"
                        }

                        footer: Item {
                            width: contactsList.width
                            height: contactsList.count > 0 ? 28 : 0

                            Label {
                                anchors.centerIn: parent
                                visible: contactsScrollFades.scrollable && contactsList.count > 0
                                text: qsTr("— End of list —")
                                font.family: theme.fontMono
                                font.pixelSize: Math.max(10, theme.textSize - 3)
                                color: theme.textFaint
                            }
                        }

                        delegate: Rectangle {
                            id: cRow
                            required property int index
                            required property string contactId
                            required property string addressBookId
                            required property string displayName
                            required property string primaryEmail
                            required property string primaryPhone
                            required property string organization
                            required property string title
                            required property string initials
                            required property string photoDataUri

                            readonly property bool selected: backend.selectedContactId === contactId
                            readonly property string subLine: {
                                let p1 = primaryEmail.length > 0 ? primaryEmail : primaryPhone
                                if (p1.length > 0 && organization.length > 0)
                                    return p1 + "  •  " + organization
                                return p1.length > 0 ? p1 : organization
                            }

                            width: ListView.view.width
                            height: cRowLayout.implicitHeight + 16
                            color: selected
                                   ? theme.selectionBg
                                   : (cMouse.containsMouse ? theme.surfaceRaised : "transparent")

                            RowLayout {
                                id: cRowLayout
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.leftMargin: 14
                                anchors.rightMargin: contactsScrollBar.overflows ? 18 : 14
                                anchors.topMargin: 8
                                spacing: 10

                                // Monogram / Photo Avatar
                                Rectangle {
                                    Layout.preferredWidth: 34
                                    Layout.preferredHeight: 34
                                    radius: 17
                                    color: theme.surfaceRaised
                                    border.color: cRow.selected ? theme.accent : theme.borderStrong
                                    border.width: 1
                                    clip: true

                                    Image {
                                        id: rowAvatarImg
                                        anchors.fill: parent
                                        anchors.margins: 1
                                        source: cRow.photoDataUri
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true
                                        visible: cRow.photoDataUri.length > 0 && status === Image.Ready
                                    }

                                    Label {
                                        anchors.centerIn: parent
                                        visible: !rowAvatarImg.visible
                                        text: root.contactInitials(cRow.initials, cRow.displayName, cRow.primaryEmail)
                                        font.bold: true
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        color: theme.accent
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2

                                    Label {
                                        Layout.fillWidth: true
                                        text: cRow.displayName.length > 0
                                              ? cRow.displayName
                                              : (cRow.primaryEmail.length > 0 ? cRow.primaryEmail : qsTr("(No name)"))
                                        font.bold: true
                                        font.pixelSize: theme.textSize
                                        color: theme.foreground
                                        elide: Text.ElideRight
                                    }

                                    Label {
                                        visible: cRow.subLine.length > 0
                                        Layout.fillWidth: true
                                        text: cRow.subLine
                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                        color: theme.textMuted
                                        elide: Text.ElideRight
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
                                id: cMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                onClicked: {
                                    contactsList.forceActiveFocus()
                                    backend.selectContact(cRow.contactId)
                                }
                            }
                        }
                    }

                    ScrollEdgeFades {
                        id: contactsScrollFades
                        anchors.fill: contactsList
                        target: contactsList
                        fadeColor: theme.background
                    }

                    // Empty state
                    ColumnLayout {
                        anchors.centerIn: parent
                        width: Math.min(parent.width - 40, 280)
                        spacing: 12
                        visible: contactsList.count === 0

                        Label {
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            wrapMode: Text.Wrap
                            text: backend.contactsSearchQuery.length > 0
                                  ? qsTr("No contacts match your search")
                                  : qsTr("No contacts yet")
                            color: theme.textMuted
                            font.pixelSize: theme.textSize + 1
                        }

                        AccentButton {
                            visible: backend.contactsSearchQuery.length > 0
                            Layout.alignment: Qt.AlignHCenter
                            text: qsTr("Clear search")
                            onClicked: backend.setContactsSearchQuery("")
                        }

                        AccentButton {
                            visible: backend.contactsSearchQuery.length === 0
                            Layout.alignment: Qt.AlignHCenter
                            text: qsTr("+ New Contact")
                            highlighted: true
                            onClicked: backend.startNewContact()
                        }
                    }
                }

                ScrollPositionBar {
                    objectName: "contactsScrollPositionBar"
                    target: contactsList
                    metrics: contactsScrollFades
                    showItemRange: true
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

        // Right Pane (Detail Card OR Inline Edit/Create Form OR Empty State)
        Rectangle {
            Layout.fillWidth: true
            Layout.minimumWidth: 320
            Layout.fillHeight: true
            color: theme.background

            // Empty selection state
            Label {
                anchors.centerIn: parent
                visible: !root.isEditing && (!backend.selectedContactId || backend.selectedContactId.length === 0)
                text: qsTr("Select a contact to view details")
                color: theme.textMuted
                font.pixelSize: theme.textSize + 1
            }

            // Read-only Contact Detail Card
            ScrollView {
                id: contactDetailScroll
                anchors.fill: parent
                visible: !root.isEditing && backend.selectedContactId && backend.selectedContactId.length > 0
                contentWidth: availableWidth
                ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                ScrollBar.vertical: ThemedScrollBar {}

                ColumnLayout {
                    id: detailCol
                    width: parent.width
                    spacing: 0

                    FastWheelHandler {
                        flickable: contactDetailScroll.contentItem as Flickable
                        wheelStep: 160
                        touchpadScale: 1.5
                    }

                    readonly property string scName: root.currentContact.displayName ? String(root.currentContact.displayName) : ""
                    readonly property string scEmail: root.currentContact.email ? String(root.currentContact.email) : ""
                    readonly property string scSecEmail: root.currentContact.secondaryEmail ? String(root.currentContact.secondaryEmail) : ""
                    readonly property string scPhone: root.currentContact.phone ? String(root.currentContact.phone) : ""
                    readonly property string scOrg: root.currentContact.organization ? String(root.currentContact.organization) : ""
                    readonly property string scTitle: root.currentContact.title ? String(root.currentContact.title) : ""
                    readonly property string scBirthday: root.currentContact.birthday ? String(root.currentContact.birthday) : ""
                    readonly property string scNotes: root.currentContact.notes ? String(root.currentContact.notes) : ""
                    readonly property string scPhoto: root.currentContact.photoDataUri ? String(root.currentContact.photoDataUri) : ""
                    readonly property bool scReadOnly: Boolean(root.currentContact.readOnly)
                    readonly property string subtitleLine: {
                        if (scTitle.length > 0 && scOrg.length > 0)
                            return scTitle + "  •  " + scOrg
                        return scTitle.length > 0 ? scTitle : scOrg
                    }

                    // Header + Action Buttons
                    Rectangle {
                        id: detailHdr
                        Layout.fillWidth: true
                        implicitHeight: hdrCol.implicitHeight + 32
                        color: theme.background

                        ColumnLayout {
                            id: hdrCol
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.margins: 20
                            spacing: 14

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 14

                                Rectangle {
                                    Layout.preferredWidth: 56
                                    Layout.preferredHeight: 56
                                    radius: 28
                                    color: theme.surfaceRaised
                                    border.color: theme.borderStrong
                                    border.width: 1
                                    clip: true

                                    Image {
                                        id: detailAvatarImg
                                        anchors.fill: parent
                                        anchors.margins: 1
                                        source: detailCol.scPhoto
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true
                                        visible: detailCol.scPhoto.length > 0 && status === Image.Ready
                                    }

                                    Label {
                                        anchors.centerIn: parent
                                        visible: !detailAvatarImg.visible
                                        text: root.contactInitials("", detailCol.scName, detailCol.scEmail)
                                        font.bold: true
                                        font.pixelSize: theme.textSize + 5
                                        color: theme.accent
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 3

                                    Label {
                                        Layout.fillWidth: true
                                        text: detailCol.scName.length > 0
                                              ? detailCol.scName
                                              : (detailCol.scEmail.length > 0 ? detailCol.scEmail : qsTr("(No name)"))
                                        font.pixelSize: theme.textSize + 6
                                        font.bold: true
                                        color: theme.foreground
                                        wrapMode: Text.Wrap
                                    }

                                    Label {
                                        visible: detailCol.subtitleLine.length > 0
                                        Layout.fillWidth: true
                                        text: detailCol.subtitleLine
                                        font.pixelSize: theme.textSize
                                        color: theme.textMuted
                                        wrapMode: Text.Wrap
                                    }
                                }
                            }

                            Flow {
                                Layout.fillWidth: true
                                spacing: 8

                                AccentButton {
                                    objectName: "contactEmailButton"
                                    text: qsTr("Email")
                                    highlighted: true
                                    enabled: detailCol.scEmail.length > 0
                                    onClicked: backend.composeToEmail(root.formattedAddress(detailCol.scName, detailCol.scEmail))
                                }

                                AccentButton {
                                    objectName: "contactEditButton"
                                    visible: !detailCol.scReadOnly
                                    text: qsTr("Edit")
                                    onClicked: backend.startEditSelectedContact()
                                }

                                AccentButton {
                                    objectName: "contactDeleteButton"
                                    visible: !detailCol.scReadOnly
                                    text: qsTr("Delete")
                                    flat: true
                                    onClicked: backend.deleteSelectedContact()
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

                    // Clickable Fields Card
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.margins: 20
                        spacing: 12

                        Rectangle {
                            id: fieldsCard
                            Layout.fillWidth: true
                            implicitHeight: fieldsCol.implicitHeight + 8
                            color: theme.background
                            border.color: theme.borderColor
                            border.width: 1
                            radius: Math.min(4, theme.radius)

                            ColumnLayout {
                                id: fieldsCol
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.topMargin: 4
                                anchors.bottomMargin: 4
                                spacing: 0

                                // Primary Email (click to compose)
                                Rectangle {
                                    visible: detailCol.scEmail.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: emRow.implicitHeight + 16
                                    color: emMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    RowLayout {
                                        id: emRow
                                        anchors.fill: parent
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            text: qsTr("Email")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.scEmail
                                            font.family: theme.fontMono
                                            color: theme.accent
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: qsTr("Compose")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: emMouse.containsMouse ? theme.foreground : theme.accent
                                        }
                                    }

                                    MouseArea {
                                        id: emMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: backend.composeToEmail(root.formattedAddress(detailCol.scName, detailCol.scEmail))
                                    }
                                }

                                // Secondary Email (click to compose)
                                Rectangle {
                                    visible: detailCol.scSecEmail.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: secEmRow.implicitHeight + 16
                                    color: secEmMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        height: 1
                                        color: theme.borderColor
                                        opacity: 0.5
                                    }

                                    RowLayout {
                                        id: secEmRow
                                        anchors.fill: parent
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            text: qsTr("Secondary Email")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.scSecEmail
                                            font.family: theme.fontMono
                                            color: theme.accent
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: qsTr("Compose")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: secEmMouse.containsMouse ? theme.foreground : theme.accent
                                        }
                                    }

                                    MouseArea {
                                        id: secEmMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: backend.composeToEmail(root.formattedAddress(detailCol.scName, detailCol.scSecEmail))
                                    }
                                }

                                // Phone (click to copy)
                                Rectangle {
                                    visible: detailCol.scPhone.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: phRow.implicitHeight + 16
                                    color: phMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        height: 1
                                        color: theme.borderColor
                                        opacity: 0.5
                                    }

                                    RowLayout {
                                        id: phRow
                                        anchors.fill: parent
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            text: qsTr("Phone")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.scPhone
                                            font.family: theme.fontMono
                                            color: theme.foreground
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: root.copiedFieldKey === "phone" ? qsTr("Copied") : qsTr("Copy")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: root.copiedFieldKey === "phone"
                                                   ? theme.success
                                                   : (phMouse.containsMouse ? theme.foreground : theme.textMuted)
                                        }
                                    }

                                    MouseArea {
                                        id: phMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: root.copyTextValue("phone", detailCol.scPhone)
                                    }
                                }

                                // Organization (click to copy)
                                Rectangle {
                                    visible: detailCol.scOrg.length > 0 || detailCol.scTitle.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: orgRow.implicitHeight + 16
                                    color: orgMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        height: 1
                                        color: theme.borderColor
                                        opacity: 0.5
                                    }

                                    RowLayout {
                                        id: orgRow
                                        anchors.fill: parent
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            text: qsTr("Organization")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.subtitleLine
                                            color: theme.foreground
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            text: root.copiedFieldKey === "org" ? qsTr("Copied") : qsTr("Copy")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: root.copiedFieldKey === "org"
                                                   ? theme.success
                                                   : (orgMouse.containsMouse ? theme.foreground : theme.textMuted)
                                        }
                                    }

                                    MouseArea {
                                        id: orgMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: root.copyTextValue("org", detailCol.subtitleLine)
                                    }
                                }

                                // Birthday (click to copy)
                                Rectangle {
                                    visible: detailCol.scBirthday.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: bdRow.implicitHeight + 16
                                    color: bdMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        height: 1
                                        color: theme.borderColor
                                        opacity: 0.5
                                    }

                                    RowLayout {
                                        id: bdRow
                                        anchors.fill: parent
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            text: qsTr("Birthday")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.scBirthday
                                            font.family: theme.fontMono
                                            color: theme.foreground
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: root.copiedFieldKey === "birthday" ? qsTr("Copied") : qsTr("Copy")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: root.copiedFieldKey === "birthday"
                                                   ? theme.success
                                                   : (bdMouse.containsMouse ? theme.foreground : theme.textMuted)
                                        }
                                    }

                                    MouseArea {
                                        id: bdMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: root.copyTextValue("birthday", detailCol.scBirthday)
                                    }
                                }

                                // Notes (click to copy)
                                Rectangle {
                                    visible: detailCol.scNotes.length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: notesRow.implicitHeight + 18
                                    color: notesMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        height: 1
                                        color: theme.borderColor
                                        opacity: 0.5
                                    }

                                    RowLayout {
                                        id: notesRow
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        anchors.leftMargin: 14
                                        anchors.rightMargin: 14
                                        anchors.topMargin: 9
                                        spacing: 12

                                        Label {
                                            Layout.preferredWidth: 110
                                            Layout.alignment: Qt.AlignTop
                                            text: qsTr("Notes")
                                            color: theme.textMuted
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                        }
                                        Label {
                                            Layout.fillWidth: true
                                            text: detailCol.scNotes
                                            color: theme.foreground
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            Layout.alignment: Qt.AlignTop
                                            text: root.copiedFieldKey === "notes" ? qsTr("Copied") : qsTr("Copy")
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: root.copiedFieldKey === "notes"
                                                   ? theme.success
                                                   : (notesMouse.containsMouse ? theme.foreground : theme.textMuted)
                                        }
                                    }

                                    MouseArea {
                                        id: notesMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: root.copyTextValue("notes", detailCol.scNotes)
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Inline Edit / Create Contact Form
            ColumnLayout {
                anchors.fill: parent
                visible: root.isEditing
                spacing: 0

                // Form header bar
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 40
                    color: theme.surfaceMuted

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 20
                        anchors.rightMargin: 16
                        spacing: 8

                        Label {
                            Layout.fillWidth: true
                            text: root.editingContactId.length > 0 ? qsTr("Edit Contact") : qsTr("New Contact")
                            font.bold: true
                            font.pixelSize: theme.textSize + 2
                            color: theme.foreground
                        }

                        AccentButton {
                            text: qsTr("Cancel")
                            flat: true
                            onClicked: backend.cancelContactEdit()
                        }

                        AccentButton {
                            objectName: "contactSaveButton"
                            text: qsTr("Save")
                            highlighted: true
                            onClicked: root.saveContactForm()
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

                ScrollView {
                    id: contactEditScroll
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical: ThemedScrollBar {}

                    ColumnLayout {
                        width: parent.width
                        spacing: 0

                        FastWheelHandler {
                            flickable: contactEditScroll.contentItem as Flickable
                            wheelStep: 160
                            touchpadScale: 1.5
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            Layout.margins: 20
                            spacing: 10

                            // Address Book
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Address Book"); color: theme.textMuted }
                                ComboBox {
                                    id: bookBox
                                    objectName: "contactBookBox"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    topInset: 0
                                    bottomInset: 0
                                    leftPadding: 10
                                    rightPadding: 28
                                    font.pixelSize: theme.textSize
                                    enabled: root.editingContactId.length === 0
                                    model: backend.addressBooksModel
                                    textRole: "name"
                                    valueRole: "bookId"
                                    Material.roundedScale: theme.radius
                                    background: Rectangle {
                                        color: theme.background
                                        border.color: bookBox.activeFocus || bookBox.popup.visible ? theme.accent : theme.borderColor
                                        border.width: 1
                                        radius: Math.min(4, theme.radius)
                                    }
                                }
                            }

                            // Display Name
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Display Name"); color: theme.textMuted }
                                FlatTextField {
                                    id: displayNameField
                                    objectName: "contactDisplayNameField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("Full name")
                                }
                            }

                            // First / Last Name
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Name"); color: theme.textMuted }
                                FlatTextField {
                                    id: givenNameField
                                    objectName: "contactGivenNameField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("First name")
                                }
                                FlatTextField {
                                    id: familyNameField
                                    objectName: "contactFamilyNameField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("Last name")
                                }
                            }

                            // Email
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Email"); color: theme.textMuted }
                                FlatTextField {
                                    id: emailField
                                    objectName: "contactEmailField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("name@example.com")
                                }
                            }

                            // Secondary Email
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Secondary Email"); color: theme.textMuted }
                                FlatTextField {
                                    id: secondaryEmailField
                                    objectName: "contactSecondaryEmailField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("alternate@example.com")
                                }
                            }

                            // Phone
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Phone"); color: theme.textMuted }
                                FlatTextField {
                                    id: phoneField
                                    objectName: "contactPhoneField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("+1 555 0100")
                                }
                            }

                            // Organization / Title
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Organization"); color: theme.textMuted }
                                FlatTextField {
                                    id: organizationField
                                    objectName: "contactOrganizationField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("Company")
                                }
                                FlatTextField {
                                    id: titleField
                                    objectName: "contactTitleField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    placeholderText: qsTr("Job title")
                                }
                            }

                            // Birthday
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label { Layout.preferredWidth: 110; text: qsTr("Birthday"); color: theme.textMuted }
                                FlatTextField {
                                    id: birthdayField
                                    objectName: "contactBirthdayField"
                                    Layout.fillWidth: true
                                    implicitHeight: 32
                                    font.family: theme.fontMono
                                    placeholderText: qsTr("YYYY-MM-DD")
                                }
                            }

                            // Notes
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10
                                Label {
                                    Layout.preferredWidth: 110
                                    Layout.alignment: Qt.AlignTop
                                    Layout.topMargin: 8
                                    text: qsTr("Notes")
                                    color: theme.textMuted
                                }

                                Rectangle {
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 130
                                    color: theme.background
                                    border.color: notesEditor.activeFocus ? theme.accent : theme.borderColor
                                    border.width: 1
                                    radius: Math.min(4, theme.radius)
                                    clip: true

                                    ScrollView {
                                        id: contactNotesScroll
                                        anchors.fill: parent
                                        anchors.margins: 1
                                        contentWidth: availableWidth
                                        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                                        ScrollBar.vertical: ThemedScrollBar {}

                                        T.TextArea {
                                            id: notesEditor
                                            objectName: "contactNotesEditor"
                                            textFormat: TextEdit.PlainText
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
                                                text: qsTr("Add notes about this contact...")
                                                font: notesEditor.font
                                                color: theme.textMuted
                                                visible: notesEditor.length === 0 && !notesEditor.preeditText
                                                wrapMode: Text.Wrap
                                            }
                                        }
                                    }

                                    FastWheelHandler {
                                        flickable: contactNotesScroll.contentItem as Flickable
                                        wheelStep: 120
                                        touchpadScale: 1.4
                                        chainAtBounds: true
                                    }
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                visible: root.formError.length > 0
                                text: root.formError
                                color: theme.danger
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }
            }
        }
    }
}
