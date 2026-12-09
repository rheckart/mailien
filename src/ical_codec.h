#pragma once

#include "calendar_types.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

class IcalCodec {
public:
    static QStringList unfoldLines(const QByteArray &ics);
    static QByteArray foldLine(const QString &line);

    static QString escapeText(const QString &text);
    static QString unescapeText(const QString &text);

    static qint64 parseIcalDateTime(const QString &value, const QString &tzid,
                                    bool *allDayOut = nullptr, QString *tzOut = nullptr);

    static QList<CalendarEventRecord> parseEvents(const QByteArray &ics,
                                                  const QString &accountId = {},
                                                  const QString &calendarId = {});
    static CalendarEventRecord parseEvent(const QByteArray &ics, bool *ok = nullptr);
    static QByteArray serializeEvent(const CalendarEventRecord &ev);

    static CalendarInviteInfo parseInvite(const QByteArray &ics);
    static QByteArray buildRsvpReplyIcs(const CalendarInviteInfo &invite,
                                         const QString &attendeeEmail,
                                         const QString &attendeeName,
                                         const QString &partStat);

    static QList<EventOccurrence> expandOccurrences(
        const QList<CalendarEventRecord> &events,
        const QHash<QString, QString> &calendarColors,
        const QHash<QString, bool> &calendarReadOnly,
        qint64 rangeStartMs, qint64 rangeEndMs);
};
