#pragma once

#include "calendar_types.h"

#include <QList>
#include <QObject>
#include <QString>
#include <functional>

class CalendarProvider : public QObject {
    Q_OBJECT
public:
    explicit CalendarProvider(QObject *parent = nullptr) : QObject(parent) {}
    ~CalendarProvider() override = default;

    virtual QString accountId() const = 0;
    virtual QString providerType() const = 0;

    virtual void syncCalendars(
        std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                           const QString &error, bool authError)> cb) = 0;

    virtual void syncEvents(
        const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
        std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                           const QString &error, bool authError)> cb) = 0;

    virtual void upsertEvent(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        std::function<void(bool ok, const CalendarEventRecord &savedEvent,
                           const QString &error, bool authError)> cb) = 0;

    virtual void deleteEvent(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        std::function<void(bool ok, const QString &error, bool authError)> cb) = 0;

    virtual void respondToInvite(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        const QString &partStat,
        std::function<void(bool ok, const CalendarEventRecord &updatedEvent,
                           const QString &error, bool authError)> cb) = 0;
};
