import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    objectName: "calendarView"
    color: theme.background

    property bool rightToLeft: false

    LayoutMirroring.childrenInherit: true
    Binding {
        target: root
        property: "LayoutMirroring.enabled"
        value: true
        when: root.rightToLeft
    }

    readonly property string todayIso: (backend.calendarTodayDate && backend.calendarTodayDate.length >= 10)
                                       ? backend.calendarTodayDate
                                       : Qt.formatDate(new Date(), "yyyy-MM-dd")
    readonly property string anchorDateIso: (backend.calendarAnchorDate && backend.calendarAnchorDate.length >= 10)
                                            ? backend.calendarAnchorDate
                                            : todayIso
    readonly property string anchorTracker: backend.calendarAnchorDate
    onAnchorTrackerChanged: syncMiniMonthToAnchor()

    property string miniMonthIso: anchorDateIso.slice(0, 7) + "-01"
    property var occByDate: ({})
    property int occRevision: 0

    readonly property int firstDow: Qt.locale().firstDayOfWeek % 7
    readonly property var miniMonthDays: buildMonthGrid(miniMonthIso, firstDow)
    readonly property var monthGridDays: buildMonthGrid(anchorDateIso, firstDow)
    readonly property var weekDays: buildWeekDays(anchorDateIso, firstDow, todayIso)
    readonly property bool weekHasAllDay: hasAnyAllDay(weekDays, occRevision)
    readonly property var dayAllEvents: occurrencesForDate(anchorDateIso, occRevision)
    readonly property var dayAllDayEvents: dayAllEvents.filter(function(ev) { return ev.allDay })
    readonly property var dayTimedLayoutEvents: layoutTimedEvents(dayAllEvents.filter(function(ev) { return !ev.allDay }))

    function pad2(n) {
        return (n < 10 ? "0" : "") + String(n)
    }

    function parseIsoDate(iso) {
        if (!iso || iso.length < 10) {
            let now = new Date()
            return new Date(now.getFullYear(), now.getMonth(), now.getDate(), 12, 0, 0, 0)
        }
        let parts = iso.split("-")
        let y = parseInt(parts[0], 10)
        let m = parseInt(parts[1], 10) - 1
        let d = parseInt(parts[2], 10)
        if (isNaN(y) || isNaN(m) || isNaN(d))
            return new Date()
        return new Date(y, m, d, 12, 0, 0, 0)
    }

    function formatIsoDate(dt) {
        return String(dt.getFullYear()).padStart(4, "0") + "-"
               + pad2(dt.getMonth() + 1) + "-"
               + pad2(dt.getDate())
    }

    function jsDowToQtDow(jsDow) {
        return jsDow === 0 ? 7 : jsDow
    }

    function safeColor(hex) {
        if (hex && typeof hex === "string" && /^#([0-9a-fA-F]{3}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})$/.test(hex))
            return hex
        return theme.accent
    }

    function syncMiniMonthToAnchor() {
        let monthStart = anchorDateIso.slice(0, 7) + "-01"
        if (miniMonthIso !== monthStart)
            miniMonthIso = monthStart
    }

    function stepMiniMonth(delta) {
        let dt = parseIsoDate(miniMonthIso)
        dt.setDate(1)
        dt.setMonth(dt.getMonth() + delta)
        miniMonthIso = formatIsoDate(dt)
    }

    function buildMonthGrid(anchorIso, startDow) {
        let dt = parseIsoDate(anchorIso)
        let targetYear = dt.getFullYear()
        let targetMonth = dt.getMonth()
        let firstOfMonth = new Date(targetYear, targetMonth, 1, 12, 0, 0, 0)
        let offset = (firstOfMonth.getDay() - startDow + 7) % 7
        let cells = []
        for (let i = 0; i < 42; ++i) {
            let cellDt = new Date(targetYear, targetMonth, 1 - offset + i, 12, 0, 0, 0)
            cells.push({
                iso: formatIsoDate(cellDt),
                dayNum: cellDt.getDate(),
                monthNum: cellDt.getMonth(),
                inMonth: cellDt.getMonth() === targetMonth
            })
        }
        return cells
    }

    function buildWeekDays(anchorIso, startDow, todayIsoValue) {
        let dt = parseIsoDate(anchorIso)
        let offset = (dt.getDay() - startDow + 7) % 7
        let start = new Date(dt.getFullYear(), dt.getMonth(), dt.getDate() - offset, 12, 0, 0, 0)
        let days = []
        for (let i = 0; i < 7; ++i) {
            let d = new Date(start.getFullYear(), start.getMonth(), start.getDate() + i, 12, 0, 0, 0)
            let iso = formatIsoDate(d)
            days.push({
                iso: iso,
                dayNum: d.getDate(),
                weekdayShort: Qt.locale().dayName(jsDowToQtDow(d.getDay()), Locale.ShortFormat),
                isToday: iso === todayIsoValue,
                isAnchor: iso === anchorIso
            })
        }
        return days
    }

    function occurrencesForDate(iso, rev) {
        void(rev)
        return (iso && occByDate[iso]) ? occByDate[iso] : []
    }

    function hasAnyAllDay(days, rev) {
        void(rev)
        for (let i = 0; i < days.length; ++i) {
            let list = occByDate[days[i].iso]
            if (!list) continue
            for (let j = 0; j < list.length; ++j) {
                if (list[j].allDay)
                    return true
            }
        }
        return false
    }

    function parseMinutesOfDay(timeText, fallbackMs) {
        if (timeText && timeText.length >= 4) {
            let m = /^(\d{1,2}):(\d{2})/.exec(timeText.trim())
            if (m)
                return Math.max(0, Math.min(1439, parseInt(m[1], 10) * 60 + parseInt(m[2], 10)))
        }
        let ms = Number(fallbackMs)
        if (!isNaN(ms) && ms > 0) {
            let d = new Date(ms)
            return d.getHours() * 60 + d.getMinutes()
        }
        return 9 * 60
    }

    function layoutTimedEvents(events) {
        if (!events || events.length === 0)
            return []
        let items = events.map(function(ev) {
            let startMin = parseMinutesOfDay(ev.startTimeText, ev.startMs)
            let durMin = 60
            let sMs = Number(ev.startMs)
            let eMs = Number(ev.endMs)
            if (!isNaN(sMs) && !isNaN(eMs) && eMs > sMs) {
                durMin = Math.round((eMs - sMs) / 60000)
            } else if (ev.endTimeText && ev.endTimeText.length >= 4) {
                let endMin = parseMinutesOfDay(ev.endTimeText, 0)
                if (endMin > startMin)
                    durMin = endMin - startMin
            }
            durMin = Math.max(25, Math.min(1440 - startMin, durMin))
            return {
                ev: ev,
                startMin: startMin,
                endMin: startMin + durMin,
                lane: 0,
                laneCount: 1
            }
        })
        items.sort(function(a, b) {
            return a.startMin !== b.startMin ? (a.startMin - b.startMin) : (a.endMin - b.endMin)
        })

        // Sweep active intervals to assign non-overlapping lanes per cluster
        let clusterStart = 0
        while (clusterStart < items.length) {
            let clusterEnd = clusterStart + 1
            let maxEnd = items[clusterStart].endMin
            while (clusterEnd < items.length && items[clusterEnd].startMin < maxEnd) {
                maxEnd = Math.max(maxEnd, items[clusterEnd].endMin)
                clusterEnd += 1
            }
            let laneEnds = []
            for (let i = clusterStart; i < clusterEnd; ++i) {
                let placed = false
                for (let l = 0; l < laneEnds.length; ++l) {
                    if (laneEnds[l] <= items[i].startMin) {
                        items[i].lane = l
                        laneEnds[l] = items[i].endMin
                        placed = true
                        break
                    }
                }
                if (!placed) {
                    items[i].lane = laneEnds.length
                    laneEnds.push(items[i].endMin)
                }
            }
            let totalLanes = Math.max(1, laneEnds.length)
            for (let i = clusterStart; i < clusterEnd; ++i)
                items[i].laneCount = totalLanes
            clusterStart = clusterEnd
        }
        return items
    }

    function formatSectionDate(iso) {
        if (!iso || iso.length < 10)
            return ""
        let dt = parseIsoDate(iso)
        return Qt.formatDate(dt, "dddd, MMM d, yyyy")
    }

    function formatBadgeMonth(iso) {
        if (!iso || iso.length < 10)
            return ""
        return Qt.formatDate(parseIsoDate(iso), "MMM").toUpperCase()
    }

    function formatBadgeDay(iso) {
        if (!iso || iso.length < 10)
            return ""
        return String(parseIsoDate(iso).getDate())
    }

    function formatTimeRange(allDay, startText, endText) {
        if (allDay)
            return qsTr("All Day")
        if (startText && endText)
            return startText + " – " + endText
        return startText || ""
    }

    function scheduleOccRebuild() {
        Qt.callLater(root.rebuildOccurrences)
    }

    function rebuildOccurrences() {
        let grouped = {}
        let n = occRepeater.count
        for (let i = 0; i < n; ++i) {
            let it = occRepeater.itemAt(i)
            if (!it)
                continue
            let iso = it.dateIso || ""
            if (!grouped[iso])
                grouped[iso] = []
            grouped[iso].push({
                occurrenceId: it.occurrenceId,
                eventId: it.eventId,
                calendarId: it.calendarId,
                calendarColor: it.calendarColor,
                title: it.title,
                location: it.location,
                description: it.description,
                startMs: it.startMs,
                endMs: it.endMs,
                dateIso: it.dateIso,
                startTimeText: it.startTimeText,
                endTimeText: it.endTimeText,
                allDay: it.allDay,
                isRecurring: it.isRecurring,
                rrule: it.rrule,
                reminderMinutes: it.reminderMinutes,
                rsvpStatus: it.rsvpStatus,
                attendeesText: it.attendeesText,
                readOnly: it.readOnly
            })
        }
        let keys = Object.keys(grouped)
        for (let k = 0; k < keys.length; ++k) {
            grouped[keys[k]].sort(function(a, b) {
                if (a.allDay !== b.allDay)
                    return a.allDay ? -1 : 1
                return Number(a.startMs) - Number(b.startMs)
            })
        }
        occByDate = grouped
        occRevision += 1
    }

    Component.onCompleted: rebuildOccurrences()

    // Hidden mirror of backend.calendarOccurrencesModel so Month/Week/Day views group cleanly by role name
    Item {
        visible: false
        Repeater {
            id: occRepeater
            model: backend.calendarOccurrencesModel
            onItemAdded: root.scheduleOccRebuild()
            onItemRemoved: root.scheduleOccRebuild()
            onCountChanged: root.scheduleOccRebuild()

            delegate: Item {
                required property int index
                required property string occurrenceId
                required property string eventId
                required property string calendarId
                required property string calendarColor
                required property string title
                required property string location
                required property string description
                required property var startMs
                required property var endMs
                required property string dateIso
                required property string startTimeText
                required property string endTimeText
                required property bool allDay
                required property bool isRecurring
                required property string rrule
                required property int reminderMinutes
                required property string rsvpStatus
                required property string attendeesText
                required property bool readOnly

                onDateIsoChanged: root.scheduleOccRebuild()
                onStartMsChanged: root.scheduleOccRebuild()
                onEndMsChanged: root.scheduleOccRebuild()
                onTitleChanged: root.scheduleOccRebuild()
                onCalendarColorChanged: root.scheduleOccRebuild()
                onAllDayChanged: root.scheduleOccRebuild()
                onIsRecurringChanged: root.scheduleOccRebuild()
                onLocationChanged: root.scheduleOccRebuild()
                onRsvpStatusChanged: root.scheduleOccRebuild()
            }
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // Left Pane (225px, theme.surfaceMuted)
        Rectangle {
            Layout.preferredWidth: 225
            Layout.minimumWidth: 200
            Layout.fillHeight: true
            color: theme.surfaceMuted

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 12
                spacing: 12

                AccentButton {
                    objectName: "newEventButton"
                    Layout.fillWidth: true
                    implicitHeight: 32
                    text: qsTr("+ New Event")
                    highlighted: true
                    onClicked: backend.openNewEvent(root.anchorDateIso, "09:00")
                }

                // Compact Mini Month Grid
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 4

                        Label {
                            Layout.fillWidth: true
                            text: Qt.formatDate(root.parseIsoDate(root.miniMonthIso), "MMM yyyy")
                            font.bold: true
                            font.pixelSize: theme.textSize
                            color: theme.foreground
                            elide: Text.ElideRight
                        }

                        AccentButton {
                            text: "<"
                            flat: true
                            implicitWidth: 24
                            implicitHeight: 24
                            leftPadding: 2
                            rightPadding: 2
                            onClicked: root.stepMiniMonth(-1)
                        }

                        AccentButton {
                            text: ">"
                            flat: true
                            implicitWidth: 24
                            implicitHeight: 24
                            leftPadding: 2
                            rightPadding: 2
                            onClicked: root.stepMiniMonth(1)
                        }
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: 7
                        columnSpacing: 2
                        rowSpacing: 2

                        Repeater {
                            model: 7
                            delegate: Label {
                                required property int index
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: Qt.locale().dayName(root.jsDowToQtDow((root.firstDow + index) % 7), Locale.NarrowFormat)
                                font.pixelSize: Math.max(10, theme.textSize - 3)
                                color: theme.textMuted
                            }
                        }

                        Repeater {
                            model: root.miniMonthDays
                            delegate: Rectangle {
                                id: miniCell
                                required property int index
                                required property var modelData
                                readonly property bool isSelected: modelData.iso === root.anchorDateIso
                                readonly property bool isToday: modelData.iso === root.todayIso
                                readonly property bool hasEvents: (root.occRevision >= 0)
                                                                  && Boolean(root.occByDate[modelData.iso]
                                                                             && root.occByDate[modelData.iso].length > 0)

                                Layout.fillWidth: true
                                implicitHeight: 24
                                radius: Math.min(4, theme.radius)
                                color: isSelected
                                       ? theme.accent
                                       : (miniCellMouse.containsMouse ? theme.surfaceRaised : "transparent")
                                border.color: isToday && !isSelected ? theme.accent : "transparent"
                                border.width: 1

                                Label {
                                    anchors.centerIn: parent
                                    anchors.verticalCenterOffset: miniCell.hasEvents ? -2 : 0
                                    text: String(miniCell.modelData.dayNum)
                                    font.family: theme.fontMono
                                    font.pixelSize: Math.max(10, theme.textSize - 2)
                                    font.bold: miniCell.isSelected || miniCell.isToday
                                    color: miniCell.isSelected
                                           ? theme.accentForeground
                                           : (miniCell.modelData.inMonth ? theme.foreground : theme.textMuted)
                                }

                                Rectangle {
                                    visible: miniCell.hasEvents
                                    anchors.horizontalCenter: parent.horizontalCenter
                                    anchors.bottom: parent.bottom
                                    anchors.bottomMargin: 2
                                    width: 4
                                    height: 4
                                    radius: 2
                                    color: miniCell.isSelected ? theme.accentForeground : theme.accent
                                }

                                MouseArea {
                                    id: miniCellMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onClicked: backend.setCalendarAnchorDate(miniCell.modelData.iso)
                                }
                            }
                        }
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 1
                    color: theme.borderColor
                }

                Rectangle {
                    objectName: "dedupeEventsRow"
                    Layout.fillWidth: true
                    Layout.preferredHeight: dedupeRow.implicitHeight + 8
                    radius: Math.min(4, theme.radius)
                    color: dedupeMouse.containsMouse ? theme.surfaceRaised : "transparent"

                    RowLayout {
                        id: dedupeRow
                        anchors.fill: parent
                        anchors.leftMargin: 4
                        anchors.rightMargin: 6
                        spacing: 6

                        CheckBox {
                            id: dedupeCheck
                            objectName: "dedupeEventsCheck"
                            checked: Boolean(backend.calendarDeduplicateEvents)
                            focusPolicy: Qt.NoFocus
                            padding: 0
                            onClicked: backend.setCalendarDeduplicateEvents(!backend.calendarDeduplicateEvents)
                        }

                        Label {
                            Layout.fillWidth: true
                            text: qsTr("Deduplicate events")
                            font.pixelSize: theme.textSize - 1
                            color: theme.foreground
                            elide: Text.ElideRight
                        }
                    }

                    MouseArea {
                        id: dedupeMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: backend.setCalendarDeduplicateEvents(!backend.calendarDeduplicateEvents)
                    }
                }

                Label {
                    text: qsTr("Calendars")
                    font.pixelSize: Math.max(11, theme.textSize - 2)
                    font.bold: true
                    color: theme.textMuted
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    ListView {
                        id: calendarsList
                        objectName: "calendarsList"
                        anchors.fill: parent
                        clip: true
                        spacing: 2
                        model: backend.calendarsModel
                        boundsBehavior: Flickable.StopAtBounds
                        maximumFlickVelocity: 5000
                        flickDeceleration: 1800

                        FastWheelHandler {
                            flickable: calendarsList
                            wheelStep: 150
                            touchpadScale: 1.5
                        }

                        ScrollBar.vertical: ThemedScrollBar {}

                    delegate: Rectangle {
                        id: calRow
                        required property int index
                        required property var model
                        required property string calendarId
                        required property string accountEmail
                        required property string name
                        required property bool readOnly

                        readonly property bool calVisible: Boolean(calRow.model.visible)
                        readonly property color calDotColor: root.safeColor(calRow.model.color)

                        width: ListView.view.width
                        height: calCol.implicitHeight + 10
                        radius: Math.min(4, theme.radius)
                        color: calMouse.containsMouse ? theme.surfaceRaised : "transparent"

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 4
                            anchors.rightMargin: 6
                            spacing: 6

                            CheckBox {
                                checked: calRow.calVisible
                                focusPolicy: Qt.NoFocus
                                padding: 0
                                onClicked: backend.toggleCalendarVisible(calRow.calendarId)
                            }

                            Rectangle {
                                Layout.preferredWidth: 8
                                Layout.preferredHeight: 8
                                radius: 4
                                color: calRow.calDotColor
                                opacity: calRow.calVisible ? 1.0 : 0.4
                            }

                            ColumnLayout {
                                id: calCol
                                Layout.fillWidth: true
                                spacing: 1

                                Label {
                                    Layout.fillWidth: true
                                    text: calRow.name
                                    font.pixelSize: theme.textSize - 1
                                    color: calRow.calVisible ? theme.foreground : theme.textMuted
                                    elide: Text.ElideRight
                                }

                                Label {
                                    visible: calRow.accountEmail.length > 0
                                    Layout.fillWidth: true
                                    text: calRow.accountEmail
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                    elide: Text.ElideRight
                                }
                            }

                            Rectangle {
                                visible: calRow.readOnly
                                implicitWidth: roLbl.implicitWidth + 8
                                implicitHeight: 16
                                radius: Math.min(3, theme.radius)
                                color: theme.background
                                border.color: theme.borderColor

                                Label {
                                    id: roLbl
                                    anchors.centerIn: parent
                                    text: qsTr("Read-only")
                                    font.pixelSize: Math.max(9, theme.textSize - 4)
                                    color: theme.textMuted
                                }
                            }
                        }

                        MouseArea {
                            id: calMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: backend.toggleCalendarVisible(calRow.calendarId)
                        }
                    }

                    Label {
                        anchors.centerIn: parent
                        visible: calendarsList.count === 0
                        width: parent.width - 16
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: qsTr("No calendars yet")
                        font.pixelSize: Math.max(11, theme.textSize - 1)
                        color: theme.textMuted
                    }
                    }

                    ScrollEdgeFades {
                        anchors.fill: calendarsList
                        target: calendarsList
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

        // Main Pane
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            // Top 40px Bar
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 40
                color: theme.background

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    spacing: 8

                    AccentButton {
                        text: "<"
                        implicitWidth: 28
                        implicitHeight: 26
                        leftPadding: 4
                        rightPadding: 4
                        onClicked: backend.calendarStepPeriod(-1)
                    }

                    AccentButton {
                        text: qsTr("Today")
                        implicitHeight: 26
                        onClicked: backend.calendarGoToday()
                    }

                    AccentButton {
                        text: ">"
                        implicitWidth: 28
                        implicitHeight: 26
                        leftPadding: 4
                        rightPadding: 4
                        onClicked: backend.calendarStepPeriod(1)
                    }

                    Label {
                        Layout.fillWidth: true
                        Layout.leftMargin: 4
                        text: backend.calendarHeaderTitle
                        font.pixelSize: theme.textSize + 2
                        font.bold: true
                        color: theme.foreground
                        elide: Text.ElideRight
                    }

                    AccentButton {
                        text: backend.calendarSyncing ? qsTr("Syncing...") : qsTr("Sync")
                        flat: true
                        enabled: !backend.calendarSyncing
                        implicitHeight: 26
                        onClicked: backend.syncCalendarsNow()
                    }

                    // Segmented Day | Week | Month | Agenda switcher
                    Row {
                        spacing: 0
                        Repeater {
                            model: [
                                { id: "day", text: qsTr("Day") },
                                { id: "week", text: qsTr("Week") },
                                { id: "month", text: qsTr("Month") },
                                { id: "agenda", text: qsTr("Agenda") }
                            ]
                            delegate: Rectangle {
                                id: viewSeg
                                required property int index
                                required property var modelData
                                readonly property bool active: backend.calendarViewMode === modelData.id

                                implicitWidth: viewSegLbl.implicitWidth + 14
                                height: 24
                                color: active ? theme.accent : theme.surfaceRaised
                                border.color: theme.borderColor
                                border.width: 1

                                Label {
                                    id: viewSegLbl
                                    anchors.centerIn: parent
                                    text: viewSeg.modelData.text
                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                    color: viewSeg.active ? theme.accentForeground : theme.textMuted
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    onClicked: backend.setCalendarViewMode(viewSeg.modelData.id)
                                }
                            }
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

            // View Stack: 0 = Day, 1 = Week, 2 = Month, 3 = Agenda
            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: backend.calendarViewMode === "day"
                              ? 0
                              : (backend.calendarViewMode === "week"
                                 ? 1
                                 : (backend.calendarViewMode === "agenda" ? 3 : 2))

                // 0: Day View (focused single-day timeline with hourly slots / event cards + details)
                RowLayout {
                    id: dayViewRoot
                    spacing: 0

                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 0

                        // Day subheader
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 34
                            color: theme.surfaceMuted

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                spacing: 8

                                Label {
                                    Layout.fillWidth: true
                                    text: root.formatSectionDate(root.anchorDateIso)
                                    font.bold: true
                                    color: theme.foreground
                                    elide: Text.ElideRight
                                }

                                Rectangle {
                                    visible: root.anchorDateIso === root.todayIso
                                    implicitWidth: todayBadgeLbl.implicitWidth + 10
                                    implicitHeight: 18
                                    radius: Math.min(3, theme.radius)
                                    color: theme.accent

                                    Label {
                                        id: todayBadgeLbl
                                        anchors.centerIn: parent
                                        text: qsTr("Today")
                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                        font.bold: true
                                        color: theme.accentForeground
                                    }
                                }

                                AccentButton {
                                    text: qsTr("+ New Event")
                                    flat: true
                                    implicitHeight: 24
                                    onClicked: backend.openNewEvent(root.anchorDateIso, "09:00")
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

                        // All-day strip
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: allDayFlow.implicitHeight + 12
                            visible: root.dayAllDayEvents.length > 0
                            color: theme.background

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                anchors.topMargin: 6
                                anchors.bottomMargin: 6
                                spacing: 10

                                Label {
                                    Layout.preferredWidth: 46
                                    text: qsTr("All Day")
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                }

                                Flow {
                                    id: allDayFlow
                                    Layout.fillWidth: true
                                    spacing: 6

                                    Repeater {
                                        model: root.dayAllDayEvents
                                        delegate: Rectangle {
                                            id: dayAdChip
                                            required property int index
                                            required property var modelData
                                            readonly property color chipColor: root.safeColor(modelData.calendarColor)

                                            implicitWidth: adRow.implicitWidth + 14
                                            implicitHeight: 22
                                            radius: Math.min(3, theme.radius)
                                            color: Qt.alpha(chipColor, theme.light ? 0.16 : 0.24)
                                            border.color: adMouse.containsMouse ? chipColor : theme.borderColor
                                            border.width: 1

                                            Row {
                                                id: adRow
                                                anchors.centerIn: parent
                                                spacing: 5
                                                Rectangle {
                                                    anchors.verticalCenter: parent.verticalCenter
                                                    width: 6
                                                    height: 6
                                                    radius: 3
                                                    color: dayAdChip.chipColor
                                                }
                                                Label {
                                                    anchors.verticalCenter: parent.verticalCenter
                                                    text: (dayAdChip.modelData.isRecurring ? "↻ " : "") + dayAdChip.modelData.title
                                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                                    font.bold: true
                                                    color: theme.foreground
                                                }
                                            }

                                            MouseArea {
                                                id: adMouse
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                onClicked: backend.openEditEvent(dayAdChip.modelData.eventId)
                                            }
                                        }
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

                        // Scrollable 24-hour timeline
                        Item {
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            clip: true

                            readonly property int hourHeight: 52

                            Flickable {
                                id: dayTimelineFlick
                                anchors.fill: parent
                                contentWidth: width
                                contentHeight: 24 * 52
                                boundsBehavior: Flickable.StopAtBounds
                                maximumFlickVelocity: 5000
                                flickDeceleration: 1800
                                Component.onCompleted: contentY = 7 * 52

                                FastWheelHandler {
                                    flickable: dayTimelineFlick
                                    wheelStep: 168
                                    touchpadScale: 1.5
                                }

                                ScrollBar.vertical: ThemedScrollBar {}

                                Item {
                                    width: dayTimelineFlick.width
                                    height: 24 * 52

                                    // Hourly slot grid
                                    Repeater {
                                        model: 24
                                        delegate: Item {
                                            id: hourSlot
                                            required property int index
                                            readonly property string slotTime: root.pad2(index) + ":00"

                                            y: index * 52
                                            width: parent.width
                                            height: 52

                                            Rectangle {
                                                anchors.left: parent.left
                                                anchors.right: parent.right
                                                anchors.top: parent.top
                                                height: 1
                                                color: theme.borderColor
                                                opacity: 0.55
                                            }

                                            Rectangle {
                                                anchors.left: parent.left
                                                anchors.leftMargin: 58
                                                anchors.right: parent.right
                                                y: 26
                                                height: 1
                                                color: theme.borderColor
                                                opacity: 0.22
                                            }

                                            Label {
                                                anchors.left: parent.left
                                                anchors.leftMargin: 8
                                                anchors.top: parent.top
                                                anchors.topMargin: 4
                                                width: 46
                                                text: hourSlot.slotTime
                                                font.family: theme.fontMono
                                                font.pixelSize: Math.max(10, theme.textSize - 2)
                                                color: theme.textMuted
                                            }

                                            Rectangle {
                                                anchors.fill: parent
                                                anchors.leftMargin: 58
                                                color: slotMouse.containsMouse ? Qt.alpha(theme.accent, 0.06) : "transparent"

                                                MouseArea {
                                                    id: slotMouse
                                                    anchors.fill: parent
                                                    hoverEnabled: true
                                                    onClicked: backend.openNewEvent(root.anchorDateIso, hourSlot.slotTime)
                                                }
                                            }
                                        }
                                    }

                                    // Left gutter hairline
                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.leftMargin: 58
                                        anchors.top: parent.top
                                        anchors.bottom: parent.bottom
                                        width: 1
                                        color: theme.borderColor
                                    }

                                    // Positioned timed event cards
                                    Repeater {
                                        model: root.dayTimedLayoutEvents
                                        delegate: Rectangle {
                                            id: timedCard
                                            required property int index
                                            required property var modelData
                                            readonly property var ev: modelData.ev
                                            readonly property color evColor: root.safeColor(ev.calendarColor)
                                            readonly property real areaWidth: Math.max(120, parent.width - 72)
                                            readonly property real laneW: areaWidth / Math.max(1, modelData.laneCount)

                                            anchors.left: parent.left
                                            anchors.leftMargin: 64 + modelData.lane * laneW
                                            y: Math.round((modelData.startMin / 60.0) * 52) + 1
                                            width: Math.max(60, laneW - 4)
                                            height: Math.max(26, Math.round(((modelData.endMin - modelData.startMin) / 60.0) * 52) - 2)
                                            radius: Math.min(4, theme.radius)
                                            color: timedMouse.containsMouse
                                                   ? Qt.alpha(evColor, theme.light ? 0.24 : 0.34)
                                                   : Qt.alpha(evColor, theme.light ? 0.14 : 0.22)
                                            border.color: timedMouse.containsMouse ? evColor : Qt.alpha(evColor, 0.65)
                                            border.width: 1
                                            clip: true

                                            Rectangle {
                                                anchors.left: parent.left
                                                anchors.top: parent.top
                                                anchors.bottom: parent.bottom
                                                width: 3
                                                color: timedCard.evColor
                                            }

                                            ColumnLayout {
                                                anchors.fill: parent
                                                anchors.leftMargin: 8
                                                anchors.rightMargin: 6
                                                anchors.topMargin: 4
                                                anchors.bottomMargin: 4
                                                spacing: 2

                                                RowLayout {
                                                    Layout.fillWidth: true
                                                    spacing: 4

                                                    Label {
                                                        Layout.fillWidth: true
                                                        text: (timedCard.ev.isRecurring ? "↻ " : "") + timedCard.ev.title
                                                        font.bold: true
                                                        font.pixelSize: Math.max(11, theme.textSize - 1)
                                                        color: theme.foreground
                                                        elide: Text.ElideRight
                                                    }

                                                    Label {
                                                        text: root.formatTimeRange(false, timedCard.ev.startTimeText, timedCard.ev.endTimeText)
                                                        font.family: theme.fontMono
                                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                                        color: theme.textMuted
                                                    }
                                                }

                                                Label {
                                                    visible: timedCard.height >= 42 && timedCard.ev.location.length > 0
                                                    Layout.fillWidth: true
                                                    text: timedCard.ev.location
                                                    font.pixelSize: Math.max(10, theme.textSize - 2)
                                                    color: theme.textMuted
                                                    elide: Text.ElideRight
                                                }
                                            }

                                            MouseArea {
                                                id: timedMouse
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                onClicked: backend.openEditEvent(timedCard.ev.eventId)
                                            }
                                        }
                                    }
                                }
                            }

                            ScrollEdgeFades {
                                anchors.fill: dayTimelineFlick
                                target: dayTimelineFlick
                                fadeColor: theme.background
                            }
                        }
                    }

                    // Right Day Details Panel
                    Rectangle {
                        Layout.preferredWidth: 290
                        Layout.minimumWidth: 220
                        Layout.fillHeight: true
                        color: theme.surfaceMuted

                        Rectangle {
                            anchors.left: parent.left
                            anchors.top: parent.top
                            anchors.bottom: parent.bottom
                            width: 1
                            color: theme.borderColor
                        }

                        ColumnLayout {
                            anchors.fill: parent
                            spacing: 0

                            Rectangle {
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                color: theme.surfaceMuted

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 12
                                    anchors.rightMargin: 12
                                    spacing: 6

                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("Day Details")
                                        font.bold: true
                                        font.pixelSize: theme.textSize
                                        color: theme.foreground
                                    }

                                    Rectangle {
                                        visible: root.dayAllEvents.length > 0
                                        implicitWidth: dayCntLbl.implicitWidth + 10
                                        implicitHeight: 18
                                        radius: Math.min(3, theme.radius)
                                        color: theme.surfaceRaised
                                        border.color: theme.borderColor

                                        Label {
                                            id: dayCntLbl
                                            anchors.centerIn: parent
                                            text: String(root.dayAllEvents.length)
                                            font.family: theme.fontMono
                                            font.pixelSize: Math.max(10, theme.textSize - 3)
                                            color: theme.textMuted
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

                            Item {
                                Layout.fillWidth: true
                                Layout.fillHeight: true

                                ListView {
                                    id: dayDetailsList
                                    anchors.fill: parent
                                    anchors.margins: 10
                                    clip: true
                                    spacing: 8
                                    model: root.dayAllEvents
                                    boundsBehavior: Flickable.StopAtBounds
                                    maximumFlickVelocity: 5000
                                    flickDeceleration: 1800

                                    FastWheelHandler {
                                        flickable: dayDetailsList
                                        wheelStep: 150
                                        touchpadScale: 1.5
                                    }

                                    ScrollBar.vertical: ThemedScrollBar {}

                                    delegate: Rectangle {
                                        id: detailCard
                                        required property int index
                                        required property var modelData
                                        readonly property color evColor: root.safeColor(modelData.calendarColor)

                                        width: ListView.view.width
                                        implicitHeight: detailCol.implicitHeight + 18
                                        color: theme.background
                                        border.color: detailMouse.containsMouse ? theme.borderStrong : theme.borderColor
                                        border.width: 1
                                        radius: Math.min(4, theme.radius)

                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            width: 3
                                            color: detailCard.evColor
                                        }

                                        ColumnLayout {
                                            id: detailCol
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.top: parent.top
                                            anchors.leftMargin: 12
                                            anchors.rightMargin: 10
                                            anchors.topMargin: 9
                                            spacing: 4

                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 6

                                                Label {
                                                    Layout.fillWidth: true
                                                    text: detailCard.modelData.title
                                                    font.bold: true
                                                    font.pixelSize: theme.textSize
                                                    color: theme.foreground
                                                    wrapMode: Text.Wrap
                                                }

                                                AccentButton {
                                                    text: detailCard.modelData.readOnly ? qsTr("View") : qsTr("Edit")
                                                    flat: true
                                                    implicitHeight: 22
                                                    onClicked: backend.openEditEvent(detailCard.modelData.eventId)
                                                }
                                            }

                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 6

                                                Label {
                                                    text: root.formatTimeRange(detailCard.modelData.allDay,
                                                                               detailCard.modelData.startTimeText,
                                                                               detailCard.modelData.endTimeText)
                                                    font.family: theme.fontMono
                                                    font.pixelSize: Math.max(10, theme.textSize - 2)
                                                    color: theme.accent
                                                }

                                                Label {
                                                    visible: detailCard.modelData.isRecurring
                                                    text: "↻"
                                                    font.pixelSize: Math.max(11, theme.textSize - 2)
                                                    color: theme.textMuted
                                                }

                                                Rectangle {
                                                    visible: detailCard.modelData.rsvpStatus.length > 0
                                                    implicitWidth: rsvpLbl.implicitWidth + 8
                                                    implicitHeight: 16
                                                    radius: Math.min(3, theme.radius)
                                                    color: theme.surfaceMuted
                                                    border.color: theme.borderColor

                                                    Label {
                                                        id: rsvpLbl
                                                        anchors.centerIn: parent
                                                        text: detailCard.modelData.rsvpStatus
                                                        font.pixelSize: Math.max(9, theme.textSize - 4)
                                                        color: theme.textMuted
                                                    }
                                                }
                                            }

                                            Label {
                                                visible: detailCard.modelData.location.length > 0
                                                Layout.fillWidth: true
                                                text: qsTr("Location: %1").arg(detailCard.modelData.location)
                                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                                color: theme.textMuted
                                                wrapMode: Text.Wrap
                                            }

                                            Label {
                                                visible: detailCard.modelData.attendeesText.length > 0
                                                Layout.fillWidth: true
                                                text: qsTr("Attendees: %1").arg(detailCard.modelData.attendeesText)
                                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                                color: theme.textMuted
                                                wrapMode: Text.Wrap
                                            }

                                            Label {
                                                visible: detailCard.modelData.description.length > 0
                                                Layout.fillWidth: true
                                                text: detailCard.modelData.description
                                                font.pixelSize: Math.max(11, theme.textSize - 2)
                                                color: theme.textMuted
                                                wrapMode: Text.Wrap
                                                maximumLineCount: 4
                                                elide: Text.ElideRight
                                            }
                                        }

                                        MouseArea {
                                            id: detailMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            z: -1
                                            onClicked: backend.openEditEvent(detailCard.modelData.eventId)
                                        }
                                    }
                                }

                                ScrollEdgeFades {
                                    anchors.fill: dayDetailsList
                                    target: dayDetailsList
                                    fadeColor: theme.surfaceMuted
                                }

                                ColumnLayout {
                                    anchors.centerIn: parent
                                    width: parent.width - 32
                                    spacing: 10
                                    visible: root.dayAllEvents.length === 0

                                    Label {
                                        Layout.fillWidth: true
                                        horizontalAlignment: Text.AlignHCenter
                                        wrapMode: Text.Wrap
                                        text: qsTr("No events scheduled for this day")
                                        color: theme.textMuted
                                    }

                                    AccentButton {
                                        Layout.alignment: Qt.AlignHCenter
                                        text: qsTr("+ New Event")
                                        highlighted: true
                                        onClicked: backend.openNewEvent(root.anchorDateIso, "09:00")
                                    }
                                }
                            }
                        }
                    }
                }

                // 1: Week View (7-day column strip with all-day row + chronological event cards)
                ColumnLayout {
                    id: weekViewRoot
                    spacing: 0

                    // 7-day header strip
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 42
                        color: theme.surfaceMuted

                        RowLayout {
                            anchors.fill: parent
                            spacing: 0

                            Rectangle {
                                Layout.preferredWidth: 56
                                Layout.fillHeight: true
                                color: "transparent"

                                Rectangle {
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    anchors.right: parent.right
                                    width: 1
                                    color: theme.borderColor
                                }
                            }

                            Repeater {
                                model: root.weekDays
                                delegate: Rectangle {
                                    id: wkHdr
                                    required property int index
                                    required property var modelData
                                    Layout.fillWidth: true
                                    Layout.fillHeight: true
                                    color: modelData.isAnchor
                                           ? theme.selectionBg
                                           : (wkHdrMouse.containsMouse ? theme.surfaceRaised : "transparent")

                                    RowLayout {
                                        anchors.centerIn: parent
                                        spacing: 6

                                        Label {
                                            text: wkHdr.modelData.weekdayShort
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            color: wkHdr.modelData.isToday ? theme.accent : theme.textMuted
                                            font.bold: wkHdr.modelData.isToday || wkHdr.modelData.isAnchor
                                        }

                                        Rectangle {
                                            implicitWidth: Math.max(22, wkNumLbl.implicitWidth + 8)
                                            implicitHeight: 22
                                            radius: 11
                                            color: wkHdr.modelData.isToday ? theme.accent : "transparent"

                                            Label {
                                                id: wkNumLbl
                                                anchors.centerIn: parent
                                                text: String(wkHdr.modelData.dayNum)
                                                font.family: theme.fontMono
                                                font.pixelSize: Math.max(11, theme.textSize - 1)
                                                font.bold: wkHdr.modelData.isToday || wkHdr.modelData.isAnchor
                                                color: wkHdr.modelData.isToday ? theme.accentForeground : theme.foreground
                                            }
                                        }
                                    }

                                    Rectangle {
                                        anchors.top: parent.top
                                        anchors.bottom: parent.bottom
                                        anchors.right: parent.right
                                        width: 1
                                        color: theme.borderColor
                                        visible: wkHdr.index < 6
                                    }

                                    MouseArea {
                                        id: wkHdrMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: backend.setCalendarAnchorDate(wkHdr.modelData.iso)
                                    }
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

                    // All-day row
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: Math.max(30, wkAllDayRow.implicitHeight)
                        visible: root.weekHasAllDay
                        color: theme.background

                        RowLayout {
                            id: wkAllDayRow
                            anchors.fill: parent
                            spacing: 0

                            Rectangle {
                                Layout.preferredWidth: 56
                                Layout.fillHeight: true
                                color: "transparent"

                                Label {
                                    anchors.centerIn: parent
                                    text: qsTr("All Day")
                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                    color: theme.textMuted
                                }

                                Rectangle {
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    anchors.right: parent.right
                                    width: 1
                                    color: theme.borderColor
                                }
                            }

                            Repeater {
                                model: root.weekDays
                                delegate: Rectangle {
                                    id: wkAdCell
                                    required property int index
                                    required property var modelData
                                    readonly property var dayAllDay: root.occurrencesForDate(modelData.iso, root.occRevision)
                                                                     .filter(function(ev) { return ev.allDay })

                                    Layout.fillWidth: true
                                    Layout.fillHeight: true
                                    implicitHeight: wkAdCol.implicitHeight + 8
                                    color: wkAdBgMouse.containsMouse ? theme.surfaceRaised : "transparent"

                                    MouseArea {
                                        id: wkAdBgMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: backend.openNewEvent(wkAdCell.modelData.iso, "")
                                    }

                                    ColumnLayout {
                                        id: wkAdCol
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: parent.top
                                        anchors.margins: 4
                                        spacing: 3

                                        Repeater {
                                            model: wkAdCell.dayAllDay
                                            delegate: Rectangle {
                                                id: wkAdChip
                                                required property int index
                                                required property var modelData
                                                readonly property color chipColor: root.safeColor(modelData.calendarColor)

                                                Layout.fillWidth: true
                                                implicitHeight: 20
                                                radius: Math.min(3, theme.radius)
                                                color: Qt.alpha(chipColor, theme.light ? 0.18 : 0.26)
                                                border.color: wkAdChipMouse.containsMouse ? chipColor : "transparent"
                                                border.width: 1

                                                Rectangle {
                                                    anchors.left: parent.left
                                                    anchors.top: parent.top
                                                    anchors.bottom: parent.bottom
                                                    width: 3
                                                    color: wkAdChip.chipColor
                                                }

                                                Label {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 6
                                                    anchors.rightMargin: 4
                                                    verticalAlignment: Text.AlignVCenter
                                                    text: (wkAdChip.modelData.isRecurring ? "↻ " : "") + wkAdChip.modelData.title
                                                    font.pixelSize: Math.max(10, theme.textSize - 2)
                                                    font.bold: true
                                                    color: theme.foreground
                                                    elide: Text.ElideRight
                                                }

                                                MouseArea {
                                                    id: wkAdChipMouse
                                                    anchors.fill: parent
                                                    hoverEnabled: true
                                                    onClicked: backend.openEditEvent(wkAdChip.modelData.eventId)
                                                }
                                            }
                                        }
                                    }

                                    Rectangle {
                                        anchors.top: parent.top
                                        anchors.bottom: parent.bottom
                                        anchors.right: parent.right
                                        width: 1
                                        color: theme.borderColor
                                        visible: wkAdCell.index < 6
                                    }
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

                    // 7-day chronological column strip
                    Item {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true

                        Flickable {
                            id: wkFlick
                            anchors.fill: parent
                            contentWidth: width
                            contentHeight: Math.max(height, wkColumnsRow.implicitHeight)
                            boundsBehavior: Flickable.StopAtBounds
                            maximumFlickVelocity: 5000
                            flickDeceleration: 1800

                            FastWheelHandler {
                                flickable: wkFlick
                                wheelStep: 168
                                touchpadScale: 1.5
                            }

                            ScrollBar.vertical: ThemedScrollBar {}

                            RowLayout {
                                id: wkColumnsRow
                                width: wkFlick.width
                                height: Math.max(wkFlick.height, implicitHeight)
                                spacing: 0

                                Rectangle {
                                    Layout.preferredWidth: 56
                                    Layout.fillHeight: true
                                    color: theme.surfaceMuted

                                    Label {
                                        anchors.horizontalCenter: parent.horizontalCenter
                                        anchors.top: parent.top
                                        anchors.topMargin: 10
                                        text: qsTr("Events")
                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                        color: theme.textMuted
                                    }

                                    Rectangle {
                                        anchors.top: parent.top
                                        anchors.bottom: parent.bottom
                                        anchors.right: parent.right
                                        width: 1
                                        color: theme.borderColor
                                    }
                                }

                                Repeater {
                                    model: root.weekDays
                                    delegate: Rectangle {
                                        id: wkDayCol
                                        required property int index
                                        required property var modelData
                                        readonly property var dayTimed: root.occurrencesForDate(modelData.iso, root.occRevision)
                                                                        .filter(function(ev) { return !ev.allDay })

                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        implicitHeight: wkCardList.implicitHeight + 16
                                        color: modelData.isAnchor
                                               ? Qt.alpha(theme.selectionBg, 0.35)
                                               : (wkColMouse.containsMouse ? Qt.alpha(theme.surfaceRaised, 0.45) : theme.background)

                                        MouseArea {
                                            id: wkColMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onClicked: backend.openNewEvent(wkDayCol.modelData.iso, "09:00")
                                        }

                                        ColumnLayout {
                                            id: wkCardList
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.top: parent.top
                                            anchors.margins: 6
                                            spacing: 6

                                            Repeater {
                                                model: wkDayCol.dayTimed
                                                delegate: Rectangle {
                                                    id: wkCard
                                                    required property int index
                                                    required property var modelData
                                                    readonly property color cardColor: root.safeColor(modelData.calendarColor)

                                                    Layout.fillWidth: true
                                                    implicitHeight: wkCardCol.implicitHeight + 12
                                                    radius: Math.min(4, theme.radius)
                                                    color: wkCardMouse.containsMouse
                                                           ? Qt.alpha(cardColor, theme.light ? 0.22 : 0.32)
                                                           : Qt.alpha(cardColor, theme.light ? 0.13 : 0.20)
                                                    border.color: wkCardMouse.containsMouse ? cardColor : theme.borderColor
                                                    border.width: 1

                                                    Rectangle {
                                                        anchors.left: parent.left
                                                        anchors.top: parent.top
                                                        anchors.bottom: parent.bottom
                                                        width: 3
                                                        color: wkCard.cardColor
                                                    }

                                                    ColumnLayout {
                                                        id: wkCardCol
                                                        anchors.fill: parent
                                                        anchors.leftMargin: 8
                                                        anchors.rightMargin: 6
                                                        anchors.topMargin: 6
                                                        anchors.bottomMargin: 6
                                                        spacing: 2

                                                        RowLayout {
                                                            Layout.fillWidth: true
                                                            spacing: 4

                                                            Label {
                                                                Layout.fillWidth: true
                                                                text: root.formatTimeRange(false, wkCard.modelData.startTimeText, wkCard.modelData.endTimeText)
                                                                font.family: theme.fontMono
                                                                font.pixelSize: Math.max(10, theme.textSize - 3)
                                                                color: theme.textMuted
                                                                elide: Text.ElideRight
                                                            }

                                                            Label {
                                                                visible: wkCard.modelData.isRecurring
                                                                text: "↻"
                                                                font.pixelSize: Math.max(10, theme.textSize - 3)
                                                                color: theme.textMuted
                                                            }
                                                        }

                                                        Label {
                                                            Layout.fillWidth: true
                                                            text: wkCard.modelData.title
                                                            font.bold: true
                                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                                            color: theme.foreground
                                                            wrapMode: Text.WordWrap
                                                            maximumLineCount: 2
                                                            elide: Text.ElideRight
                                                        }

                                                        Label {
                                                            visible: wkCard.modelData.location.length > 0
                                                            Layout.fillWidth: true
                                                            text: wkCard.modelData.location
                                                            font.pixelSize: Math.max(10, theme.textSize - 3)
                                                            color: theme.textMuted
                                                            elide: Text.ElideRight
                                                        }
                                                    }

                                                    MouseArea {
                                                        id: wkCardMouse
                                                        anchors.fill: parent
                                                        hoverEnabled: true
                                                        onClicked: backend.openEditEvent(wkCard.modelData.eventId)
                                                    }
                                                }
                                            }
                                        }

                                        Rectangle {
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            anchors.right: parent.right
                                            width: 1
                                            color: theme.borderColor
                                            visible: wkDayCol.index < 6
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // 2: Month View (7-column calendar grid showing day numbers + colored event chips)
                ColumnLayout {
                    id: monthViewRoot
                    spacing: 0

                    // Weekday header bar
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 28
                        color: theme.surfaceMuted

                        RowLayout {
                            anchors.fill: parent
                            spacing: 0

                            Repeater {
                                model: 7
                                delegate: Rectangle {
                                    required property int index
                                    Layout.fillWidth: true
                                    Layout.fillHeight: true
                                    color: "transparent"

                                    Label {
                                        anchors.centerIn: parent
                                        text: Qt.locale().dayName(root.jsDowToQtDow((root.firstDow + index) % 7), Locale.ShortFormat)
                                        font.pixelSize: Math.max(11, theme.textSize - 2)
                                        font.bold: true
                                        color: theme.textMuted
                                    }

                                    Rectangle {
                                        anchors.top: parent.top
                                        anchors.bottom: parent.bottom
                                        anchors.right: parent.right
                                        width: 1
                                        color: theme.borderColor
                                        visible: index < 6
                                    }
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

                    // 6x7 responsive day cells grid
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 0

                        Repeater {
                            model: 6
                            delegate: RowLayout {
                                id: weekRowItem
                                required property int index
                                readonly property int weekRow: index

                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                spacing: 0

                                Repeater {
                                    model: 7
                                    delegate: Rectangle {
                                        id: monthCell
                                        required property int index
                                        readonly property var cellDay: root.monthGridDays[weekRowItem.weekRow * 7 + index]
                                                                       || ({ iso: "", dayNum: 1, monthNum: 0, inMonth: true })
                                        readonly property bool isToday: cellDay.iso === root.todayIso
                                        readonly property bool isSelected: cellDay.iso === root.anchorDateIso
                                        readonly property var dayEvents: root.occurrencesForDate(cellDay.iso, root.occRevision)
                                        readonly property int maxChips: Math.max(1, Math.min(4, Math.floor((height - 32) / 21)))

                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        clip: true
                                        color: isSelected
                                               ? Qt.alpha(theme.selectionBg, 0.55)
                                               : (monthCellMouse.containsMouse
                                                  ? theme.surfaceRaised
                                                  : (cellDay.inMonth ? theme.background : theme.surfaceMuted))

                                        MouseArea {
                                            id: monthCellMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onClicked: {
                                                if (monthCell.cellDay.iso.length > 0)
                                                    backend.openNewEvent(monthCell.cellDay.iso, "09:00")
                                            }
                                        }

                                        ColumnLayout {
                                            anchors.fill: parent
                                            anchors.margins: 5
                                            spacing: 3

                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: 4

                                                Rectangle {
                                                    implicitWidth: Math.max(20, dayNumLbl.implicitWidth + 8)
                                                    implicitHeight: 20
                                                    radius: 10
                                                    color: monthCell.isToday ? theme.accent : "transparent"

                                                    Label {
                                                        id: dayNumLbl
                                                        anchors.centerIn: parent
                                                        text: String(monthCell.cellDay.dayNum)
                                                        font.family: theme.fontMono
                                                        font.pixelSize: Math.max(11, theme.textSize - 2)
                                                        font.bold: monthCell.isToday || monthCell.isSelected
                                                        color: monthCell.isToday
                                                               ? theme.accentForeground
                                                               : (monthCell.cellDay.inMonth ? theme.foreground : theme.textMuted)
                                                    }
                                                }

                                                Item { Layout.fillWidth: true }

                                                Label {
                                                    visible: monthCellMouse.containsMouse
                                                    text: "+"
                                                    font.bold: true
                                                    font.pixelSize: Math.max(11, theme.textSize - 1)
                                                    color: theme.textMuted
                                                }
                                            }

                                            Repeater {
                                                model: monthCell.dayEvents.slice(0, monthCell.maxChips)
                                                delegate: Rectangle {
                                                    id: mChip
                                                    required property int index
                                                    required property var modelData
                                                    readonly property color chipColor: root.safeColor(modelData.calendarColor)

                                                    Layout.fillWidth: true
                                                    implicitHeight: 19
                                                    radius: Math.min(3, theme.radius)
                                                    color: mChipMouse.containsMouse
                                                           ? Qt.alpha(chipColor, theme.light ? 0.24 : 0.34)
                                                           : Qt.alpha(chipColor, theme.light ? 0.14 : 0.22)
                                                    border.color: mChipMouse.containsMouse ? chipColor : "transparent"
                                                    border.width: 1

                                                    Rectangle {
                                                        anchors.left: parent.left
                                                        anchors.top: parent.top
                                                        anchors.bottom: parent.bottom
                                                        width: 3
                                                        color: mChip.chipColor
                                                    }

                                                    Label {
                                                        anchors.fill: parent
                                                        anchors.leftMargin: 6
                                                        anchors.rightMargin: 4
                                                        verticalAlignment: Text.AlignVCenter
                                                        text: (mChip.modelData.allDay ? "" : (mChip.modelData.startTimeText + " "))
                                                              + (mChip.modelData.isRecurring ? "↻ " : "")
                                                              + mChip.modelData.title
                                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                                        color: theme.foreground
                                                        elide: Text.ElideRight
                                                    }

                                                    MouseArea {
                                                        id: mChipMouse
                                                        anchors.fill: parent
                                                        hoverEnabled: true
                                                        onClicked: backend.openEditEvent(mChip.modelData.eventId)
                                                    }
                                                }
                                            }

                                            Item {
                                                visible: monthCell.dayEvents.length > monthCell.maxChips
                                                Layout.fillWidth: true
                                                implicitHeight: moreEventsLbl.implicitHeight

                                                Label {
                                                    id: moreEventsLbl
                                                    anchors.left: parent.left
                                                    anchors.right: parent.right
                                                    text: qsTr("+%1 more").arg(monthCell.dayEvents.length - monthCell.maxChips)
                                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                                    font.bold: true
                                                    color: theme.accent
                                                    elide: Text.ElideRight
                                                }

                                                MouseArea {
                                                    anchors.fill: parent
                                                    onClicked: {
                                                        backend.setCalendarAnchorDate(monthCell.cellDay.iso)
                                                        backend.setCalendarViewMode("day")
                                                    }
                                                }
                                            }

                                            Item { Layout.fillHeight: true }
                                        }

                                        // Cell grid hairlines
                                        Rectangle {
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            anchors.right: parent.right
                                            width: 1
                                            color: theme.borderColor
                                            visible: monthCell.index < 6
                                        }
                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.bottom: parent.bottom
                                            height: 1
                                            color: theme.borderColor
                                            visible: weekRowItem.weekRow < 5
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // 3: Agenda View (chronological upcoming list grouped with date badges, time, location, recurrence)
                Item {
                    id: agendaViewRoot

                    ColumnLayout {
                        anchors.fill: parent
                        spacing: 0

                        Item {
                            Layout.fillWidth: true
                            Layout.fillHeight: true

                            ListView {
                                id: agendaList
                                objectName: "agendaList"
                                anchors.fill: parent
                                clip: true
                                model: backend.calendarOccurrencesModel
                                spacing: 6
                                topMargin: 10
                                bottomMargin: 20
                                boundsBehavior: Flickable.StopAtBounds
                                maximumFlickVelocity: 5000
                                flickDeceleration: 1800

                                FastWheelHandler {
                                    flickable: agendaList
                                    wheelStep: 180
                                    touchpadScale: 1.6
                                }

                                ScrollBar.vertical: ThemedScrollBar {
                                    id: agendaScrollBar
                                }

                                footer: Item {
                                    width: agendaList.width
                                    height: agendaList.count > 0 ? 28 : 0

                                    Label {
                                        anchors.centerIn: parent
                                        visible: agendaScrollFades.scrollable && agendaList.count > 0
                                        text: qsTr("— End of list —")
                                        font.family: theme.fontMono
                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                        color: theme.textFaint
                                    }
                                }

                        section.property: "dateIso"
                        section.criteria: ViewSection.FullString
                        section.delegate: Rectangle {
                            id: secHdr
                            required property string section
                            width: ListView.view.width
                            height: 32
                            color: theme.surfaceMuted

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 16
                                anchors.rightMargin: 16
                                spacing: 8

                                Label {
                                    text: root.formatSectionDate(secHdr.section)
                                    font.bold: true
                                    font.pixelSize: theme.textSize
                                    color: theme.foreground
                                }

                                Rectangle {
                                    visible: secHdr.section === root.todayIso
                                    implicitWidth: secTodayLbl.implicitWidth + 10
                                    implicitHeight: 18
                                    radius: Math.min(3, theme.radius)
                                    color: theme.accent

                                    Label {
                                        id: secTodayLbl
                                        anchors.centerIn: parent
                                        text: qsTr("Today")
                                        font.pixelSize: Math.max(10, theme.textSize - 3)
                                        font.bold: true
                                        color: theme.accentForeground
                                    }
                                }

                                Item { Layout.fillWidth: true }
                            }

                            Rectangle {
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                height: 1
                                color: theme.borderColor
                            }
                        }

                        delegate: Item {
                            id: agRow
                            required property int index
                            required property string eventId
                            required property string calendarColor
                            required property string title
                            required property string location
                            required property string description
                            required property string dateIso
                            required property string startTimeText
                            required property string endTimeText
                            required property bool allDay
                            required property bool isRecurring
                            required property string rsvpStatus
                            required property string attendeesText
                            required property bool readOnly

                            readonly property color evColor: root.safeColor(calendarColor)

                            width: ListView.view.width
                            height: agCard.implicitHeight + 2

                            Rectangle {
                                id: agCard
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.leftMargin: 16
                                anchors.rightMargin: 16
                                implicitHeight: agLayout.implicitHeight + 16
                                radius: Math.min(4, theme.radius)
                                color: agMouse.containsMouse ? theme.surfaceRaised : theme.background
                                border.color: agMouse.containsMouse ? theme.borderStrong : theme.borderColor
                                border.width: 1

                                Rectangle {
                                    anchors.left: parent.left
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    width: 4
                                    color: agRow.evColor
                                }

                                RowLayout {
                                    id: agLayout
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.top: parent.top
                                    anchors.leftMargin: 14
                                    anchors.rightMargin: 12
                                    anchors.topMargin: 8
                                    spacing: 12

                                    // Date badge
                                    Rectangle {
                                        Layout.preferredWidth: 44
                                        Layout.preferredHeight: 40
                                        radius: Math.min(4, theme.radius)
                                        color: agRow.dateIso === root.todayIso ? theme.accent : theme.surfaceMuted
                                        border.color: agRow.dateIso === root.todayIso ? theme.accent : theme.borderColor

                                        ColumnLayout {
                                            anchors.centerIn: parent
                                            spacing: 0

                                            Label {
                                                Layout.alignment: Qt.AlignHCenter
                                                text: root.formatBadgeMonth(agRow.dateIso)
                                                font.family: theme.fontMono
                                                font.pixelSize: Math.max(9, theme.textSize - 4)
                                                font.bold: true
                                                color: agRow.dateIso === root.todayIso ? theme.accentForeground : theme.foreground
                                            }
                                            Label {
                                                Layout.alignment: Qt.AlignHCenter
                                                text: root.formatBadgeDay(agRow.dateIso)
                                                font.family: theme.fontMono
                                                font.pixelSize: theme.textSize + 1
                                                font.bold: true
                                                color: agRow.dateIso === root.todayIso ? theme.accentForeground : theme.foreground
                                            }
                                        }
                                    }

                                    // Time column
                                    Label {
                                        Layout.preferredWidth: 112
                                        text: root.formatTimeRange(agRow.allDay, agRow.startTimeText, agRow.endTimeText)
                                        font.family: theme.fontMono
                                        font.pixelSize: Math.max(11, theme.textSize - 2)
                                        color: agRow.allDay ? theme.accent : theme.textMuted
                                        elide: Text.ElideRight
                                    }

                                    // Title, location, attendees
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 6

                                            Label {
                                                Layout.fillWidth: true
                                                text: agRow.title
                                                font.bold: true
                                                font.pixelSize: theme.textSize
                                                color: theme.foreground
                                                elide: Text.ElideRight
                                            }

                                            Rectangle {
                                                visible: agRow.isRecurring
                                                implicitWidth: recLbl.implicitWidth + 10
                                                implicitHeight: 18
                                                radius: Math.min(3, theme.radius)
                                                color: theme.surfaceMuted
                                                border.color: theme.borderColor

                                                Label {
                                                    id: recLbl
                                                    anchors.centerIn: parent
                                                    text: "↻ " + qsTr("Recurring")
                                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                                    color: theme.textMuted
                                                }
                                            }

                                            Rectangle {
                                                visible: agRow.rsvpStatus.length > 0
                                                implicitWidth: agRsvpLbl.implicitWidth + 10
                                                implicitHeight: 18
                                                radius: Math.min(3, theme.radius)
                                                color: theme.surfaceMuted
                                                border.color: theme.borderColor

                                                Label {
                                                    id: agRsvpLbl
                                                    anchors.centerIn: parent
                                                    text: agRow.rsvpStatus
                                                    font.pixelSize: Math.max(10, theme.textSize - 3)
                                                    color: theme.textMuted
                                                }
                                            }
                                        }

                                        Label {
                                            visible: agRow.location.length > 0
                                            Layout.fillWidth: true
                                            text: agRow.location
                                            font.pixelSize: Math.max(11, theme.textSize - 1)
                                            color: theme.textMuted
                                            elide: Text.ElideRight
                                        }

                                        Label {
                                            visible: agRow.attendeesText.length > 0
                                            Layout.fillWidth: true
                                            text: agRow.attendeesText
                                            font.pixelSize: Math.max(10, theme.textSize - 2)
                                            color: theme.textMuted
                                            elide: Text.ElideRight
                                        }
                                    }
                                }

                                MouseArea {
                                    id: agMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onClicked: backend.openEditEvent(agRow.eventId)
                                }
                            }
                        }
                    }

                            ScrollEdgeFades {
                                id: agendaScrollFades
                                anchors.fill: agendaList
                                target: agendaList
                                fadeColor: theme.background
                            }

                            // Agenda empty state
                            ColumnLayout {
                                anchors.centerIn: parent
                                width: Math.min(parent.width - 48, 320)
                                spacing: 12
                                visible: agendaList.count === 0

                                Label {
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    wrapMode: Text.Wrap
                                    text: qsTr("No upcoming events in this range")
                                    color: theme.textMuted
                                    font.pixelSize: theme.textSize + 1
                                }

                                AccentButton {
                                    Layout.alignment: Qt.AlignHCenter
                                    text: qsTr("+ New Event")
                                    highlighted: true
                                    onClicked: backend.openNewEvent(root.anchorDateIso, "09:00")
                                }
                            }
                        }

                        ScrollPositionBar {
                            id: agendaScrollPositionBar
                            objectName: "agendaScrollPositionBar"
                            target: agendaList
                            metrics: agendaScrollFades
                            showItemRange: true
                        }
                    }
                }
            }
        }
    }
}
