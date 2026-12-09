#pragma once

#include <QList>
#include <QString>
#include <QtGlobal>

struct EventAttendee {
    QString name;
    QString email;
    QString partStat = "NEEDS-ACTION"; // "NEEDS-ACTION", "ACCEPTED", "TENTATIVE", "DECLINED"
    QString role;
};

struct CalendarRecord {
    QString id;
    QString accountId;
    QString remoteId;
    QString name;
    QString color;
    QString ctag;
    bool visible = true;
    bool readOnly = false;
    bool isDefault = false;
};

struct CalendarEventRecord {
    QString id;
    QString accountId;
    QString calendarId;
    QString remoteId;
    QString etag;
    QString uid;
    QString title;
    QString description;
    QString location;
    qint64 startMs = 0;
    qint64 endMs = 0;
    bool allDay = false;
    QString timezone;
    QString rrule;
    QString status = "CONFIRMED";
    QString organizerName;
    QString organizerEmail;
    QList<EventAttendee> attendees;
    QString rsvpStatus;
    int reminderMinutes = -1;
    QString rawIcs;
};

struct EventOccurrence {
    QString occurrenceId;
    QString eventId;
    QString calendarId;
    QString calendarColor;
    QString title;
    QString location;
    QString description;
    qint64 startMs = 0;
    qint64 endMs = 0;
    bool allDay = false;
    bool isRecurring = false;
    QString rrule;
    int reminderMinutes = -1;
    QString rsvpStatus;
    bool readOnly = false;
    QList<EventAttendee> attendees;
};

struct CalendarInviteInfo {
    bool valid = false;
    QString method;
    QString uid;
    QString title;
    QString location;
    QString description;
    QString organizerName;
    QString organizerEmail;
    qint64 startMs = 0;
    qint64 endMs = 0;
    bool allDay = false;
    QString rrule;
    QString rawIcs;
};
