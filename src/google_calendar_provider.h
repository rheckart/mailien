#pragma once

#include "calendar_provider.h"
#include "gmail_oauth.h"
#include "mail_types.h"
#include "secret_store.h"

#include <QJsonObject>
#include <QList>
#include <QNetworkAccessManager>
#include <functional>
#include <memory>

class GoogleCalendarProvider : public CalendarProvider {
    Q_OBJECT
public:
    GoogleCalendarProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent = nullptr);
    ~GoogleCalendarProvider() override = default;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "google_calendar"; }

    void setApiBase(const QString &url);
    void setTokenEndpoint(const QString &url) { m_oauth.setTokenEndpoint(url); }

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
    using ApiCallback = std::function<void(bool ok, int httpStatus, const QJsonObject &json,
                                           const QString &error, bool authError, bool networkError)>;
    using TokenCallback = std::function<void(bool ok, const QString &token,
                                             const QString &error, bool authError)>;

    QString apiBase() const;
    bool isLoopbackApi() const;
    void withAccessToken(TokenCallback cb);
    void apiRequest(const QString &method, const QString &path, const QByteArray &body, ApiCallback cb);
    void apiRequestAttempt(const QString &method, const QString &path, const QByteArray &body,
                           int attempt, ApiCallback cb);

    void fetchCalendarListPage(const QString &pageToken,
                               std::shared_ptr<QList<CalendarRecord>> acc,
                               std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                                                  const QString &error, bool authError)> cb);
    void fetchEventsPage(const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
                         const QString &pageToken,
                         std::shared_ptr<QList<CalendarEventRecord>> acc,
                         std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                                            const QString &error, bool authError)> cb);
    CalendarEventRecord eventJsonToRecord(const CalendarRecord &calendar, const QJsonObject &obj) const;

    AccountRecord m_account;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    GmailOAuth m_oauth;
    QString m_apiBase = "https://www.googleapis.com/calendar/v3";
    QString m_accessToken;
    qint64 m_tokenExpiresAtMs = 0;
    bool m_refreshingToken = false;
    QList<TokenCallback> m_pendingTokenCbs;
};
