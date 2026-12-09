#pragma once

#include "calendar_provider.h"
#include "mail_types.h"
#include "secret_store.h"

#include <QNetworkAccessManager>
#include <QStringList>
#include <QUrl>
#include <functional>

class CalDavProvider : public CalendarProvider {
    Q_OBJECT
public:
    CalDavProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent = nullptr);
    ~CalDavProvider() override = default;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "caldav"; }

    void setBaseUrl(const QString &url);
    void setAuthUsernames(const QStringList &usernames);
    QString activeAuthUsername() const;

signals:
    void authUsernameResolved(const QString &accountId, const QString &username);

public:
    void syncCalendars(
        std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                           const QString &error, bool authError)> cb) override;

    void syncEvents(
        const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
        std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                           const QString &error, bool authError)> cb) override;

    void upsertEvent(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        std::function<void(bool ok, const CalendarEventRecord &savedEvent,
                           const QString &error, bool authError)> cb) override;

    void deleteEvent(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        std::function<void(bool ok, const QString &error, bool authError)> cb) override;

    void respondToInvite(
        const CalendarRecord &calendar, const CalendarEventRecord &event,
        const QString &partStat,
        std::function<void(bool ok, const CalendarEventRecord &updatedEvent,
                           const QString &error, bool authError)> cb) override;

private:
    using DavCallback = std::function<void(bool ok, int status, const QUrl &finalUrl,
                                           const QByteArray &body, const QString &etag,
                                           const QString &location,
                                           const QString &error, bool authError)>;

    QByteArray authHeaderValue() const;
    QUrl configuredBaseUrl() const;
    QUrl resolveCalendarUrl(const CalendarRecord &calendar) const;
    void sendDavRequest(const QString &method, const QUrl &url,
                        const QString &depthHeader, const QString &contentType,
                        const QString &ifMatch, const QByteArray &body,
                        int redirectsLeft, DavCallback cb);
    void sendDavRequestWithAuthRetry(const QString &method, const QUrl &url,
                                     const QString &depthHeader, const QString &contentType,
                                     const QString &ifMatch, const QByteArray &body,
                                     int redirectsLeft, int authRetriesLeft, DavCallback cb);
    void ensureCalendarHome(std::function<void(bool ok, const QString &error, bool authError)> cb);

    AccountRecord m_account;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    QUrl m_principalUrl;
    QUrl m_calendarHomeUrl;
    QStringList m_authUsernames;
    int m_authUsernameIndex = 0;
    bool m_resolvedUsernameEmitted = false;
};
