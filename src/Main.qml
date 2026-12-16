import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 1200
    height: 760
    minimumWidth: 760
    minimumHeight: 500
    visible: true
    title: "Mailien"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property bool sidebarVisible: true
    property bool forceQuitRequested: false

    readonly property bool typing: (activeFocusItem !== null
                                    && (activeFocusItem instanceof TextInput || activeFocusItem instanceof TextEdit))
                                   || backend.composeOpen
                                   || backend.settingsOpen
                                   || Boolean(backend.eventEditorOpen)
                                   || (backend.activeModule === 2 && Boolean(backend.contactEditing))
                                   || labelPicker.opened
                                   || help.opened

    onActiveChanged: {
        if (active && backend)
            backend.refreshCurrentDate()
    }

    onVisibleChanged: {
        if (visible && backend)
            backend.refreshCurrentDate()
    }

    onClosing: function(close) {
        if (!win.forceQuitRequested && backend && backend.keepInTray && backend.trayAvailable) {
            close.accepted = false
            win.hide()
        }
    }

    Connections {
        target: backend
        function onShowWindowRequested() {
            win.show()
            win.raise()
            win.requestActivate()
        }
        function onQuitRequested() {
            win.forceQuitRequested = true
            Qt.quit()
        }
    }

    // Single-key Omamail shortcuts (disabled while typing or inside modals)
    Shortcut { sequence: "j"; enabled: !win.typing && backend.activeModule === 0; onActivated: moveThreadSelection(1) }
    Shortcut { sequence: "k"; enabled: !win.typing && backend.activeModule === 0; onActivated: moveThreadSelection(-1) }
    Shortcut { sequence: "e"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.archiveSelected() }
    Shortcut { sequence: "#"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.trashSelected() }
    Shortcut { sequence: "l"; enabled: !win.typing && backend.activeModule === 0; onActivated: labelPicker.open() }
    Shortcut { sequence: "s"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.toggleStarSelected() }
    Shortcut { sequence: "u"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.toggleReadSelected() }
    Shortcut { sequence: "r"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection; onActivated: backend.openReply(false) }
    Shortcut { sequence: "a"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection; onActivated: backend.openReply(true) }
    Shortcut { sequence: "f"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection; onActivated: backend.openForward() }
    Shortcut { sequence: "c"; enabled: !win.typing; onActivated: backend.openNewCompose() }
    Shortcut { sequence: "Return"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadHasDraft; onActivated: backend.openSelectedDraft() }
    Shortcut { sequence: "Enter"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadHasDraft; onActivated: backend.openSelectedDraft() }
    Shortcut { sequence: "Ctrl+A"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.selectAllVisibleThreads() }
    Shortcut { sequence: "Shift+J"; enabled: !win.typing && backend.activeModule === 0; onActivated: extendThreadSelection(1) }
    Shortcut { sequence: "Shift+K"; enabled: !win.typing && backend.activeModule === 0; onActivated: extendThreadSelection(-1) }
    Shortcut { sequence: "Shift+Down"; enabled: !win.typing && backend.activeModule === 0; onActivated: extendThreadSelection(1) }
    Shortcut { sequence: "Shift+Up"; enabled: !win.typing && backend.activeModule === 0; onActivated: extendThreadSelection(-1) }
    Shortcut { sequence: "/"; enabled: !win.typing && backend.activeModule === 0; onActivated: searchField.forceActiveFocus() }
    Shortcut { sequence: "["; enabled: !win.typing && backend.activeModule === 0; onActivated: win.sidebarVisible = !win.sidebarVisible }
    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: { win.forceQuitRequested = true; Qt.quit() } }

    // Calendar shortcuts (disabled while typing or inside modals)
    Shortcut { sequence: "m"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.setCalendarViewMode("month") }
    Shortcut { sequence: "w"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.setCalendarViewMode("week") }
    Shortcut { sequence: "d"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.setCalendarViewMode("day") }
    Shortcut { sequence: "a"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.setCalendarViewMode("agenda") }
    Shortcut { sequence: "t"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.calendarGoToday() }
    Shortcut { sequence: "n"; enabled: !win.typing && backend.activeModule === 1; onActivated: backend.openNewEvent(backend.calendarAnchorDate, "10:00") }

    // Contacts shortcuts (disabled while typing or inside modals)
    Shortcut { sequence: "n"; enabled: !win.typing && backend.activeModule === 2; onActivated: backend.startNewContact() }

    // Standard desktop shortcuts
    Shortcut { sequence: "Ctrl+1"; onActivated: backend.setActiveModule(0) }
    Shortcut { sequence: "Ctrl+2"; onActivated: backend.setActiveModule(1) }
    Shortcut { sequence: "Ctrl+3"; onActivated: backend.setActiveModule(2) }
    Shortcut { sequence: "Ctrl+N"; onActivated: backend.openNewCompose() }
    Shortcut { sequence: "Ctrl+R"; enabled: !backend.composeOpen && !backend.hasMultiSelection; onActivated: backend.openReply(false) }
    Shortcut { sequence: "Ctrl+Shift+R"; enabled: !backend.composeOpen && !backend.hasMultiSelection; onActivated: backend.openReply(true) }
    Shortcut { sequence: "Ctrl+F"; enabled: !backend.composeOpen && !backend.hasMultiSelection; onActivated: backend.openForward() }
    Shortcut { sequence: "Ctrl+E"; onActivated: { backend.setActiveModule(0); searchField.forceActiveFocus() } }
    Shortcut { sequence: "Ctrl+,"; onActivated: backend.setSettingsOpen(!backend.settingsOpen) }
    Shortcut { sequence: "Ctrl+Q"; context: Qt.ApplicationShortcut; onActivated: { win.forceQuitRequested = true; Qt.quit() } }
    Shortcut { sequence: "Delete"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.trashSelected() }
    Shortcut { sequence: "Shift+Delete"; enabled: !win.typing && backend.activeModule === 0; onActivated: backend.purgeSelected() }
    Shortcut { sequence: "PgDown"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadId.length > 0; onActivated: readerPane.scrollByPage(1) }
    Shortcut { sequence: "PgUp"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadId.length > 0; onActivated: readerPane.scrollByPage(-1) }
    Shortcut { sequence: "Home"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadId.length > 0; onActivated: readerPane.scrollToTop() }
    Shortcut { sequence: "End"; enabled: !win.typing && backend.activeModule === 0 && !backend.hasMultiSelection && backend.selectedThreadId.length > 0; onActivated: readerPane.scrollToBottom() }
    Shortcut {
        sequence: "Escape"
        enabled: !help.opened && !labelPicker.opened && !backend.composeOpen && !backend.settingsOpen && !Boolean(backend.eventEditorOpen)
                 && (searchField.activeFocus
                     || (!win.typing && backend.activeModule === 0 && (backend.hasMultiSelection || backend.searchQuery.length > 0)))
        onActivated: {
            if (!searchField.activeFocus && backend.hasMultiSelection) {
                backend.clearMultiSelection()
                mainRoot.forceActiveFocus()
            } else {
                searchField.text = ""
                backend.setSearchQuery("")
                mainRoot.forceActiveFocus()
            }
        }
    }

    function moveThreadSelection(delta) {
        let list = threadPane.listView
        if (!list) return
        let count = list.count
        if (count <= 0) return
        let cur = list.currentIndex
        if (cur < 0) {
            for (let i = 0; i < count; ++i) {
                let itemId = backend.threadListModel.data(backend.threadListModel.index(i, 0), Qt.UserRole + 1)
                if (itemId === backend.selectedThreadId) { cur = i; break }
            }
        }
        let next = Math.max(0, Math.min(count - 1, cur + delta))
        list.currentIndex = next
        backend.selectThreadByIndex(next)
    }

    function extendThreadSelection(delta) {
        let list = threadPane.listView
        if (!list) return
        let count = list.count
        if (count <= 0) return
        let cur = -1
        if (backend.selectedThreadId.length > 0) {
            for (let i = 0; i < count; ++i) {
                let itemId = backend.threadListModel.data(backend.threadListModel.index(i, 0), Qt.UserRole + 1)
                if (itemId === backend.selectedThreadId) { cur = i; break }
            }
        }
        if (cur < 0)
            cur = list.currentIndex
        let next = Math.max(0, Math.min(count - 1, cur + delta))
        list.currentIndex = next
        backend.selectThreadRangeToIndex(next, false)
    }

    Item {
        id: mainRoot
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // Top Chrome Bar (42px)
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 42
                color: theme.surfaceMuted

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    spacing: 8

                    // Module switcher
                    Row {
                        spacing: 2
                        Repeater {
                            model: [qsTr("Mail"), qsTr("Calendar"), qsTr("Contacts")]
                            delegate: AccentButton {
                                required property int index
                                required property string modelData
                                text: modelData
                                flat: backend.activeModule !== index
                                highlighted: backend.activeModule === index
                                implicitHeight: 28
                                onClicked: backend.setActiveModule(index)
                            }
                        }
                    }

                    // Search field
                    FlatTextField {
                        id: searchField
                        objectName: "searchField"
                        Layout.fillWidth: true
                        Layout.maximumWidth: 420
                        implicitHeight: 28
                        clearable: true
                        clearToolTip: qsTr("Clear search")
                        placeholderText: qsTr("Search mail (/)")
                        text: backend.searchQuery
                        onTextChanged: {
                            if (text !== backend.searchQuery)
                                backend.setSearchQuery(text)
                        }
                        onAccepted: mainRoot.forceActiveFocus()
                        onCleared: mainRoot.forceActiveFocus()
                        Keys.onDownPressed: {
                            mainRoot.forceActiveFocus()
                            moveThreadSelection(1)
                        }
                        Connections {
                            target: backend
                            function onSelectionChanged() {
                                if (searchField.text !== backend.searchQuery)
                                    searchField.text = backend.searchQuery
                            }
                        }
                    }

                    Item { Layout.fillWidth: true }

                    AccentButton {
                        id: syncButton
                        objectName: "syncButton"
                        text: backend.isSyncing ? qsTr("Syncing...") : qsTr("Sync")
                        flat: true
                        implicitHeight: 28
                        Layout.minimumWidth: Math.ceil(Math.max(syncMetrics.width, syncMetrics.advanceWidth,
                                                                syncingMetrics.width, syncingMetrics.advanceWidth))
                                             + leftPadding + rightPadding + 2
                        Layout.preferredWidth: Layout.minimumWidth
                        onClicked: backend.syncNow()

                        TextMetrics {
                            id: syncMetrics
                            font: syncButton.font
                            text: qsTr("Sync")
                        }

                        TextMetrics {
                            id: syncingMetrics
                            font: syncButton.font
                            text: qsTr("Syncing...")
                        }
                    }

                    AccentButton {
                        id: composeButton
                        objectName: "composeButton"
                        text: qsTr("Compose")
                        highlighted: true
                        implicitHeight: 28
                        onClicked: backend.openNewCompose()
                    }

                    AccentButton {
                        id: settingsButton
                        objectName: "settingsButton"
                        text: qsTr("Settings")
                        flat: true
                        implicitHeight: 28
                        onClicked: backend.setSettingsOpen(true)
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

            // Explicit Server Error / Reauth Banner (never silent)
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: bannerRow.implicitHeight + 14
                visible: backend.bannerError.length > 0
                color: theme.surfaceRaised

                RowLayout {
                    id: bannerRow
                    anchors.fill: parent
                    anchors.leftMargin: 14
                    anchors.rightMargin: 14
                    spacing: 10

                    Label {
                        Layout.fillWidth: true
                        text: backend.bannerError
                        color: backend.bannerNeedsReauth ? theme.warning : theme.danger
                        wrapMode: Text.Wrap
                    }
                    AccentButton {
                        visible: backend.bannerNeedsReauth
                        text: qsTr("Reconnect")
                        highlighted: true
                        onClicked: backend.reconnectGmailAccount(backend.bannerAccountId)
                    }
                    AccentButton {
                        visible: !backend.bannerNeedsReauth
                        text: qsTr("Retry")
                        onClicked: backend.retryFailedMutations()
                    }
                    AccentButton {
                        text: qsTr("Dismiss")
                        flat: true
                        onClicked: backend.dismissBanner()
                    }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: 1
                    color: theme.borderStrong
                }
            }

            // Workspace Stack (Mail | Calendar | Contacts)
            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: backend.activeModule

                Item {
                    id: mailPanes
                    property int sidebarWidth: 225
                    property int listWidth: 350

                    TapHandler {
                        grabPermissions: PointerHandler.TakeOverForbidden
                        onPressedChanged: if (pressed) mainRoot.forceActiveFocus()
                    }

                    RowLayout {
                        anchors.fill: parent
                        spacing: 0

                        SidebarPane {
                            id: sidebarPane
                            visible: win.sidebarVisible
                            Layout.preferredWidth: mailPanes.sidebarWidth
                            Layout.minimumWidth: 170
                            Layout.fillHeight: true
                        }

                        // Resizable handle between sidebar and thread list
                        Rectangle {
                            visible: win.sidebarVisible
                            Layout.preferredWidth: 3
                            Layout.fillHeight: true
                            color: sbDrag.containsMouse || sbDrag.pressed ? theme.accent : "transparent"
                            MouseArea {
                                id: sbDrag
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.SplitHCursor
                                property real startX: 0
                                property int startW: 225
                                onPressed: function(mouse) {
                                    startX = mapToGlobal(mouse.x, 0).x
                                    startW = sidebarPane.width
                                }
                                onPositionChanged: function(mouse) {
                                    if (!pressed) return
                                    let dx = mapToGlobal(mouse.x, 0).x - startX
                                    if (win.rightToLeft) dx = -dx
                                    mailPanes.sidebarWidth = Math.max(170, Math.min(340, Math.round(startW + dx)))
                                }
                            }
                        }

                        ThreadListPane {
                            id: threadPane
                            Layout.preferredWidth: mailPanes.listWidth
                            Layout.minimumWidth: 260
                            Layout.fillHeight: true
                            onRequestOpenLabelPicker: labelPicker.open()
                        }

                        // Resizable handle between thread list and reader
                        Rectangle {
                            Layout.preferredWidth: 3
                            Layout.fillHeight: true
                            color: tlDrag.containsMouse || tlDrag.pressed ? theme.accent : "transparent"
                            MouseArea {
                                id: tlDrag
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.SplitHCursor
                                property real startX: 0
                                property int startW: 350
                                onPressed: function(mouse) {
                                    startX = mapToGlobal(mouse.x, 0).x
                                    startW = threadPane.width
                                }
                                onPositionChanged: function(mouse) {
                                    if (!pressed) return
                                    let dx = mapToGlobal(mouse.x, 0).x - startX
                                    if (win.rightToLeft) dx = -dx
                                    mailPanes.listWidth = Math.max(260, Math.min(520, Math.round(startW + dx)))
                                }
                            }
                        }

                        ReaderPane {
                            id: readerPane
                            Layout.fillWidth: true
                            Layout.minimumWidth: 320
                            Layout.fillHeight: true
                            onRequestOpenLabelPicker: labelPicker.open()
                        }
                    }
                }

                CalendarView {
                    rightToLeft: win.rightToLeft
                }

                ContactsView {
                    rightToLeft: win.rightToLeft
                }
            }

            // Compact Omamail Status Line (28px)
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 28
                color: theme.surfaceMuted

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    height: 1
                    color: theme.borderColor
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 8
                    anchors.rightMargin: 12
                    spacing: 10

                    AccentButton {
                        text: win.sidebarVisible ? "◧" : "▤"
                        flat: true
                        implicitWidth: 26
                        implicitHeight: 22
                        leftPadding: 4
                        rightPadding: 4
                        topPadding: 0
                        bottomPadding: 0
                        onClicked: win.sidebarVisible = !win.sidebarVisible
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Toggle sidebar ([)")
                    }

                    Label {
                        text: backend.syncStatusText
                        font.family: theme.fontMono
                        font.pixelSize: Math.max(10, theme.textSize - 2)
                        color: backend.pendingOutboxCount > 0 ? theme.warning : theme.textMuted
                    }

                    Label {
                        visible: backend.toastText.length > 0
                        text: "•  " + backend.toastText
                        font.pixelSize: Math.max(10, theme.textSize - 2)
                        color: theme.accent
                    }

                    Item { Layout.fillWidth: true }

                    // Compact mono keycap hints
                    Row {
                        spacing: 10
                        Repeater {
                            model: [
                                { k: "j/k", a: qsTr("move") },
                                { k: "e", a: qsTr("archive") },
                                { k: "#", a: qsTr("trash") },
                                { k: "l", a: qsTr("label") },
                                { k: "r", a: qsTr("reply") },
                                { k: "c", a: qsTr("compose") },
                                { k: "?", a: qsTr("keys") }
                            ]
                            delegate: Row {
                                required property var modelData
                                spacing: 4
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    implicitWidth: Math.max(16, kLbl.implicitWidth + 8)
                                    height: 16
                                    radius: Math.min(2, theme.radius)
                                    color: theme.surfaceRaised
                                    border.color: theme.borderColor
                                    Label {
                                        id: kLbl
                                        anchors.centerIn: parent
                                        text: modelData.k
                                        font.family: theme.fontMono
                                        font.pixelSize: 10
                                        color: theme.textMuted
                                    }
                                }
                                Label {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: modelData.a
                                    font.pixelSize: 11
                                    color: theme.textFaint
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    LabelPickerPopup {
        id: labelPicker
        rightToLeft: win.rightToLeft
    }

    ComposeOverlay {
        rightToLeft: win.rightToLeft
    }

    EventEditorDialog {
        rightToLeft: win.rightToLeft
    }

    SettingsDialog {
        rightToLeft: win.rightToLeft
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        Overlay.modal: Rectangle {
            color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
        }
        background: Rectangle {
            color: theme.background
            border.color: theme.borderStrong
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                text: qsTr("Keyboard Shortcuts")
                font.bold: true
                font.pixelSize: theme.textSize + 2
            }

            Repeater {
                model: [
                    { keys: "j / k", action: qsTr("Next / previous conversation") },
                    { keys: "Shift+J / K", action: qsTr("Extend selection") },
                    { keys: "Ctrl+A", action: qsTr("Select all conversations") },
                    { keys: "e", action: qsTr("Archive conversation (keeps custom labels)") },
                    { keys: "# / Del", action: qsTr("Move to Trash (Delete forever when in Trash)") },
                    { keys: "l", action: qsTr("Apply or remove labels") },
                    { keys: "s / u", action: qsTr("Star / toggle unread") },
                    { keys: "r / a / f", action: qsTr("Reply / Reply All / Forward") },
                    { keys: "c / Ctrl+N", action: qsTr("Compose new message") },
                    { keys: "Enter", action: qsTr("Edit selected draft") },
                    { keys: "/ / Ctrl+E", action: qsTr("Search mail") },
                    { keys: "[", action: qsTr("Toggle sidebar") },
                    { keys: "Ctrl+,", action: qsTr("Open Settings") },
                    { keys: "?", action: qsTr("Show or hide shortcuts") },
                    { keys: "Q / Ctrl+Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 20

                    Rectangle {
                        Layout.preferredWidth: 104
                        implicitHeight: 22
                        radius: Math.min(3, theme.radius)
                        color: theme.surfaceRaised
                        border.color: theme.borderColor

                        Label {
                            anchors.centerIn: parent
                            text: modelData.keys
                            color: theme.accent
                            font.family: theme.fontMono
                            font.pixelSize: Math.max(11, theme.textSize - 2)
                            font.bold: true
                        }
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
