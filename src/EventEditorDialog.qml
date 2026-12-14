import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

Popup {
    id: root
    objectName: "eventEditorDialog"
    property bool rightToLeft: false

    anchors.centerIn: Overlay.overlay
    width: Math.min(parent ? parent.width - 64 : 580, 580)
    height: Math.min(parent ? parent.height - 64 : 640, 640)
    visible: backend.eventEditorOpen
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    padding: 0
    onClosed: if (backend.eventEditorOpen) backend.closeEventEditor()

    Overlay.modal: Rectangle {
        color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
    }

    background: Rectangle {
        color: theme.background
        border.color: theme.borderStrong
        border.width: 1
        radius: theme.radius
    }

    property string editingEventId: ""
    property bool isReadOnly: false
    property string originalRrule: ""
    property bool recurrenceTouched: false
    property string validationError: ""
    readonly property bool isExisting: editingEventId.length > 0

    readonly property var editingTracker: backend.editingEvent
    onEditingTrackerChanged: if (root.visible) loadFromEditingEvent()

    onVisibleChanged: {
        if (visible) {
            loadFromEditingEvent()
            if (!isReadOnly)
                titleField.forceActiveFocus()
        }
    }

    onOpened: {
        if (!isReadOnly)
            titleField.forceActiveFocus()
    }

    component CalMetaItem: Item {
        required property int index
        required property var model
        required property bool readOnly
    }

    function firstWritableCalendarIndex() {
        for (let i = 0; i < calMetaRepeater.count; ++i) {
            let it = calMetaRepeater.itemAt(i) as CalMetaItem
            if (it && !it.readOnly)
                return i
        }
        return 0
    }

    function calendarColorAt(idx) {
        if (idx >= 0 && idx < calMetaRepeater.count) {
            let it = calMetaRepeater.itemAt(idx) as CalMetaItem
            if (it && it.model && it.model.color && it.model.color.length > 0)
                return it.model.color
        }
        return theme.accent
    }

    function rruleIndexFor(rule) {
        if (!rule || rule.length === 0)
            return 0
        let upper = rule.toUpperCase()
        if (upper.indexOf("FREQ=DAILY") >= 0) return 1
        if (upper.indexOf("FREQ=WEEKLY") >= 0) return 2
        if (upper.indexOf("FREQ=MONTHLY") >= 0) return 3
        if (upper.indexOf("FREQ=YEARLY") >= 0) return 4
        return 0
    }

    function loadFromEditingEvent() {
        let ev = backend.editingEvent || ({})
        editingEventId = ev.id ? String(ev.id) : ""
        isReadOnly = Boolean(ev.readOnly)
        validationError = ""

        titleField.text = ev.title ? String(ev.title) : ""

        let calId = ev.calendarId ? String(ev.calendarId) : ""
        if (calId.length > 0) {
            let cIdx = calendarBox.indexOfValue(calId)
            calendarBox.currentIndex = cIdx >= 0 ? cIdx : (calendarBox.count > 0 ? firstWritableCalendarIndex() : -1)
        } else if (calendarBox.count > 0) {
            calendarBox.currentIndex = firstWritableCalendarIndex()
        }

        allDayCheck.checked = Boolean(ev.allDay)
        startDateField.text = ev.startDate ? String(ev.startDate) : Qt.formatDate(new Date(), "yyyy-MM-dd")
        startTimeField.text = (ev.startTime && String(ev.startTime).length > 0) ? String(ev.startTime) : "09:00"
        endDateField.text = (ev.endDate && String(ev.endDate).length > 0) ? String(ev.endDate) : startDateField.text
        endTimeField.text = (ev.endTime && String(ev.endTime).length > 0) ? String(ev.endTime) : "10:00"
        locationField.text = ev.location ? String(ev.location) : ""

        originalRrule = ev.rrule ? String(ev.rrule) : ""
        recurrenceTouched = false
        recurrenceBox.currentIndex = rruleIndexFor(originalRrule)

        let remVal = (ev.reminderMinutes !== undefined && ev.reminderMinutes !== null) ? Number(ev.reminderMinutes) : -1
        let rIdx = reminderBox.indexOfValue(remVal)
        reminderBox.currentIndex = rIdx >= 0 ? rIdx : 0

        attendeesField.text = ev.attendees
                              ? (Array.isArray(ev.attendees) ? ev.attendees.join(", ") : String(ev.attendees))
                              : ""
        descriptionEditor.text = ev.description ? String(ev.description) : ""
    }

    function isValidIsoDate(s) {
        let m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(s)
        if (!m) return false
        let y = parseInt(m[1], 10)
        let mo = parseInt(m[2], 10)
        let d = parseInt(m[3], 10)
        if (mo < 1 || mo > 12 || d < 1 || d > 31) return false
        let dt = new Date(y, mo - 1, d, 12, 0, 0, 0)
        return dt.getFullYear() === y && (dt.getMonth() + 1) === mo && dt.getDate() === d
    }

    function normalizeTime(s) {
        let m = /^(\d{1,2}):(\d{2})$/.exec(s)
        if (!m) return null
        let h = parseInt(m[1], 10)
        let min = parseInt(m[2], 10)
        if (h < 0 || h > 23 || min < 0 || min > 59) return null
        return (h < 10 ? "0" : "") + String(h) + ":" + (min < 10 ? "0" : "") + String(min)
    }

    function saveEvent() {
        if (isReadOnly)
            return

        let title = titleField.text.trim()
        if (title.length === 0) {
            validationError = qsTr("Event title is required.")
            titleField.forceActiveFocus()
            return
        }

        let sDate = startDateField.text.trim()
        let eDate = endDateField.text.trim()
        if (eDate.length === 0)
            eDate = sDate

        if (!isValidIsoDate(sDate) || !isValidIsoDate(eDate)) {
            validationError = qsTr("Enter dates in YYYY-MM-DD format.")
            return
        }

        let sTime = ""
        let eTime = ""
        if (!allDayCheck.checked) {
            let normStart = normalizeTime(startTimeField.text.trim())
            let normEnd = normalizeTime(endTimeField.text.trim())
            if (!normStart || !normEnd) {
                validationError = qsTr("Enter times in HH:MM format.")
                return
            }
            sTime = normStart
            eTime = normEnd
        }

        let rruleVal = recurrenceTouched
                       ? (recurrenceBox.currentValue !== undefined ? String(recurrenceBox.currentValue) : "")
                       : (originalRrule.length > 0 && rruleIndexFor(originalRrule) === recurrenceBox.currentIndex
                          ? originalRrule
                          : (recurrenceBox.currentValue !== undefined ? String(recurrenceBox.currentValue) : ""))

        let remVal = reminderBox.currentValue !== undefined ? Number(reminderBox.currentValue) : -1

        validationError = ""
        backend.saveEditingEvent({
            id: editingEventId,
            calendarId: calendarBox.currentValue !== undefined && calendarBox.currentValue !== null
                        ? String(calendarBox.currentValue)
                        : "",
            title: title,
            location: locationField.text.trim(),
            description: descriptionEditor.text,
            startDate: sDate,
            startTime: sTime,
            endDate: eDate,
            endTime: eTime,
            allDay: allDayCheck.checked,
            rrule: rruleVal,
            reminderMinutes: remVal,
            attendees: attendeesField.text.trim()
        })
    }

    Shortcut {
        sequence: "Ctrl+Return"
        enabled: root.visible && !root.isReadOnly
        onActivated: root.saveEvent()
    }

    // Hidden metadata repeater for calendarsModel (readOnly + color without role-name collision)
    Item {
        visible: false
        Repeater {
            id: calMetaRepeater
            model: backend.calendarsModel
            delegate: CalMetaItem {}
        }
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
                    text: root.isReadOnly
                          ? qsTr("Event Details")
                          : (root.isExisting ? qsTr("Edit Event") : qsTr("New Event"))
                    font.bold: true
                    font.pixelSize: theme.textSize + 2
                    elide: Text.ElideRight
                }

                Rectangle {
                    visible: root.isReadOnly
                    implicitWidth: roBadgeLbl.implicitWidth + 10
                    implicitHeight: 20
                    radius: Math.min(3, theme.radius)
                    color: theme.surfaceRaised
                    border.color: theme.borderColor

                    Label {
                        id: roBadgeLbl
                        anchors.centerIn: parent
                        text: qsTr("Read-only")
                        font.pixelSize: Math.max(10, theme.textSize - 3)
                        color: theme.textMuted
                    }
                }

                AccentButton {
                    text: qsTr("Close")
                    flat: true
                    onClicked: backend.closeEventEditor()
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

        // Scrollable form body
        ScrollView {
            id: eventFormScroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            contentWidth: availableWidth
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical: ThemedScrollBar {}

            ColumnLayout {
                width: parent.width
                spacing: 0

                FastWheelHandler {
                    flickable: eventFormScroll.contentItem as Flickable
                    wheelStep: 160
                    touchpadScale: 1.5
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.margins: 16
                    spacing: 10

                    // Title
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Title")
                            color: theme.textMuted
                        }

                        FlatTextField {
                            id: titleField
                            objectName: "eventTitleField"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            enabled: !root.isReadOnly
                            placeholderText: qsTr("Event title")
                        }
                    }

                    // Calendar + All Day
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Calendar")
                            color: theme.textMuted
                        }

                        Rectangle {
                            Layout.preferredWidth: 10
                            Layout.preferredHeight: 10
                            radius: 5
                            color: root.calendarColorAt(calendarBox.currentIndex)
                        }

                        ComboBox {
                            id: calendarBox
                            objectName: "eventCalendarBox"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            topInset: 0
                            bottomInset: 0
                            leftPadding: 10
                            rightPadding: 28
                            font.pixelSize: theme.textSize
                            enabled: !root.isReadOnly
                            model: backend.calendarsModel
                            textRole: "name"
                            valueRole: "calendarId"
                            Material.roundedScale: theme.radius
                            background: Rectangle {
                                color: theme.background
                                border.color: calendarBox.activeFocus || calendarBox.popup.visible ? theme.accent : theme.borderColor
                                border.width: 1
                                radius: Math.min(4, theme.radius)
                            }
                        }

                        CheckBox {
                            id: allDayCheck
                            objectName: "eventAllDayCheck"
                            text: qsTr("All Day")
                            enabled: !root.isReadOnly
                            focusPolicy: Qt.NoFocus
                            onToggled: {
                                if (!checked) {
                                    if (startTimeField.text.trim().length === 0)
                                        startTimeField.text = "09:00"
                                    if (endTimeField.text.trim().length === 0)
                                        endTimeField.text = "10:00"
                                }
                            }
                        }
                    }

                    // Start Date / Time
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Starts")
                            color: theme.textMuted
                        }

                        FlatTextField {
                            id: startDateField
                            objectName: "eventStartDateField"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            enabled: !root.isReadOnly
                            font.family: theme.fontMono
                            placeholderText: qsTr("YYYY-MM-DD")
                        }

                        FlatTextField {
                            id: startTimeField
                            objectName: "eventStartTimeField"
                            Layout.preferredWidth: 100
                            implicitHeight: 32
                            enabled: !root.isReadOnly && !allDayCheck.checked
                            opacity: allDayCheck.checked ? 0.45 : 1.0
                            font.family: theme.fontMono
                            placeholderText: qsTr("HH:MM")
                        }
                    }

                    // End Date / Time
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Ends")
                            color: theme.textMuted
                        }

                        FlatTextField {
                            id: endDateField
                            objectName: "eventEndDateField"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            enabled: !root.isReadOnly
                            font.family: theme.fontMono
                            placeholderText: qsTr("YYYY-MM-DD")
                        }

                        FlatTextField {
                            id: endTimeField
                            objectName: "eventEndTimeField"
                            Layout.preferredWidth: 100
                            implicitHeight: 32
                            enabled: !root.isReadOnly && !allDayCheck.checked
                            opacity: allDayCheck.checked ? 0.45 : 1.0
                            font.family: theme.fontMono
                            placeholderText: qsTr("HH:MM")
                        }
                    }

                    // Location
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Location")
                            color: theme.textMuted
                        }

                        FlatTextField {
                            id: locationField
                            objectName: "eventLocationField"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            enabled: !root.isReadOnly
                            placeholderText: qsTr("Room, address, or video link")
                        }
                    }

                    // Recurrence + Reminder
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Repeat")
                            color: theme.textMuted
                        }

                        ComboBox {
                            id: recurrenceBox
                            objectName: "eventRecurrenceBox"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            topInset: 0
                            bottomInset: 0
                            leftPadding: 10
                            rightPadding: 28
                            font.pixelSize: theme.textSize
                            enabled: !root.isReadOnly
                            textRole: "label"
                            valueRole: "value"
                            Material.roundedScale: theme.radius
                            model: [
                                { label: qsTr("None"), value: "" },
                                { label: qsTr("Daily"), value: "FREQ=DAILY" },
                                { label: qsTr("Weekly"), value: "FREQ=WEEKLY" },
                                { label: qsTr("Monthly"), value: "FREQ=MONTHLY" },
                                { label: qsTr("Yearly"), value: "FREQ=YEARLY" }
                            ]
                            background: Rectangle {
                                color: theme.background
                                border.color: recurrenceBox.activeFocus || recurrenceBox.popup.visible ? theme.accent : theme.borderColor
                                border.width: 1
                                radius: Math.min(4, theme.radius)
                            }
                            onActivated: root.recurrenceTouched = true
                        }

                        Label {
                            text: qsTr("Reminder")
                            color: theme.textMuted
                        }

                        ComboBox {
                            id: reminderBox
                            objectName: "eventReminderBox"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            topInset: 0
                            bottomInset: 0
                            leftPadding: 10
                            rightPadding: 28
                            font.pixelSize: theme.textSize
                            enabled: !root.isReadOnly
                            textRole: "label"
                            valueRole: "value"
                            Material.roundedScale: theme.radius
                            model: [
                                { label: qsTr("None"), value: -1 },
                                { label: qsTr("At start"), value: 0 },
                                { label: qsTr("5 min"), value: 5 },
                                { label: qsTr("15 min"), value: 15 },
                                { label: qsTr("30 min"), value: 30 },
                                { label: qsTr("1 hour"), value: 60 }
                            ]
                            background: Rectangle {
                                color: theme.background
                                border.color: reminderBox.activeFocus || reminderBox.popup.visible ? theme.accent : theme.borderColor
                                border.width: 1
                                radius: Math.min(4, theme.radius)
                            }
                        }
                    }

                    // Attendees
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            text: qsTr("Attendees")
                            color: theme.textMuted
                        }

                        FlatTextField {
                            id: attendeesField
                            objectName: "eventAttendeesField"
                            Layout.fillWidth: true
                            implicitHeight: 32
                            enabled: !root.isReadOnly
                            placeholderText: qsTr("alice@example.com, bob@example.com")
                        }
                    }

                    // Description
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 88
                            Layout.alignment: Qt.AlignTop
                            Layout.topMargin: 8
                            text: qsTr("Description")
                            color: theme.textMuted
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 150
                            color: theme.surfaceMuted
                            border.color: descriptionEditor.activeFocus ? theme.accent : theme.borderColor
                            border.width: 1
                            radius: Math.min(4, theme.radius)
                            clip: true

                            ScrollView {
                                id: eventDescScroll
                                anchors.fill: parent
                                anchors.margins: 1
                                contentWidth: availableWidth
                                ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                                ScrollBar.vertical: ThemedScrollBar {}

                                T.TextArea {
                                    id: descriptionEditor
                                    objectName: "eventDescriptionEditor"
                                    textFormat: TextEdit.PlainText
                                    wrapMode: TextEdit.Wrap
                                    selectByMouse: true
                                    readOnly: root.isReadOnly
                                    padding: 10
                                    color: theme.foreground
                                    selectionColor: theme.accent
                                    selectedTextColor: theme.accentForeground
                                    font.pixelSize: theme.textSize

                                    Text {
                                        anchors.fill: parent
                                        anchors.margins: 10
                                        text: qsTr("Notes, agenda, or meeting details...")
                                        font: descriptionEditor.font
                                        color: theme.textFaint
                                        visible: descriptionEditor.length === 0 && !descriptionEditor.preeditText
                                        wrapMode: Text.Wrap
                                    }
                                }
                            }

                            FastWheelHandler {
                                flickable: eventDescScroll.contentItem as Flickable
                                wheelStep: 120
                                touchpadScale: 1.4
                                chainAtBounds: true
                            }
                        }
                    }
                }
            }
        }

        // Validation error
        Label {
            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            Layout.topMargin: 6
            visible: root.validationError.length > 0
            text: root.validationError
            color: theme.danger
            wrapMode: Text.Wrap
        }

        // Footer
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 54
            color: theme.background

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: theme.borderColor
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 8

                AccentButton {
                    objectName: "eventDeleteButton"
                    visible: root.isExisting && !root.isReadOnly
                    text: qsTr("Delete")
                    onClicked: backend.deleteEditingEvent()
                }

                Item { Layout.fillWidth: true }

                AccentButton {
                    text: qsTr("Cancel")
                    flat: true
                    onClicked: backend.closeEventEditor()
                }

                AccentButton {
                    objectName: "eventSaveButton"
                    visible: !root.isReadOnly
                    text: qsTr("Save")
                    highlighted: true
                    onClicked: root.saveEvent()
                }
            }
        }
    }
}
