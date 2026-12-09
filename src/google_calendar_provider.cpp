#include "google_calendar_provider.h"

#include <QDate>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTime>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>

namespace {

bool isLoopbackHost(const QUrl &url) {
    const QString host = url.host().toLower();
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

bool isSafeEndpointUrl(const QUrl &url) {
    if (!url.isValid())
        return false;
    const QString scheme = url.scheme().toLower();
    return scheme == "https" || (scheme == "http" && isLoopbackHost(url));
}

bool isRateLimitOrQuotaError(int status, const QJsonObject &obj, const QString &msg) {
    if (status == 429)
        return true;
    if (status == 403 || status == 500 || status == 503) {
        const QJsonArray errors = obj.value("error").toObject().value("errors").toArray();
        for (const auto &v : errors) {
            const QString reason = v.toObject().value("reason").toString();
            if (reason == "rateLimitExceeded" || reason == "userRateLimitExceeded"
                || reason == "quotaExceeded" || reason == "backendError") {
                return true;
            }
        }
        if (msg.contains("Quota exceeded", Qt::CaseInsensitive)
            || msg.contains("Rate Limit", Qt::CaseInsensitive)
            || msg.contains("Too Many Requests", Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

QString googleRespToIcalPartStat(const QString &resp) {
    const QString low = resp.trimmed().toLower();
    if (low == "accepted")
        return "ACCEPTED";
    if (low == "tentative")
        return "TENTATIVE";
    if (low == "declined")
        return "DECLINED";
    return "NEEDS-ACTION";
}

QString icalPartStatToGoogleResp(const QString &partStat) {
    const QString up = partStat.trimmed().toUpper();
    if (up == "ACCEPTED")
        return "accepted";
    if (up == "TENTATIVE")
        return "tentative";
    if (up == "DECLINED")
        return "declined";
    return "needsAction";
}

QString encodePathSegment(const QString &segment) {
    return QString::fromLatin1(QUrl::toPercentEncoding(segment));
}

QJsonObject eventRecordToJson(const CalendarEventRecord &ev, bool isUpdate) {
    QJsonObject obj;
    obj["summary"] = ev.title;
    if (!ev.description.isEmpty() || isUpdate)
        obj["description"] = ev.description;
    if (!ev.location.isEmpty() || isUpdate)
        obj["location"] = ev.location;
    if (!ev.status.trimmed().isEmpty())
        obj["status"] = ev.status.trimmed().toLower();

    QJsonObject startObj;
    QJsonObject endObj;
    if (ev.allDay) {
        const QDate sd = QDateTime::fromMSecsSinceEpoch(ev.startMs, QTimeZone::LocalTime).date();
        const QDateTime endDt = QDateTime::fromMSecsSinceEpoch(ev.endMs, QTimeZone::LocalTime);
        QDate ed = (endDt.time() > QTime(0, 0, 0)) ? endDt.date().addDays(1) : endDt.date();
        if (!ed.isValid() || ed <= sd)
            ed = sd.addDays(1);
        startObj["date"] = sd.toString("yyyy-MM-dd");
        endObj["date"] = ed.toString("yyyy-MM-dd");
    } else {
        const qint64 endMs = ev.endMs >= ev.startMs ? ev.endMs : ev.startMs;
        QTimeZone tz;
        if (!ev.timezone.trimmed().isEmpty() && ev.timezone.compare("UTC", Qt::CaseInsensitive) != 0)
            tz = QTimeZone(ev.timezone.toUtf8());
        if (tz.isValid()) {
            startObj["dateTime"] = QDateTime::fromMSecsSinceEpoch(ev.startMs, tz).toString(Qt::ISODate);
            startObj["timeZone"] = QString::fromUtf8(tz.id());
            endObj["dateTime"] = QDateTime::fromMSecsSinceEpoch(endMs, tz).toString(Qt::ISODate);
            endObj["timeZone"] = QString::fromUtf8(tz.id());
        } else {
            startObj["dateTime"] = QDateTime::fromMSecsSinceEpoch(ev.startMs, QTimeZone::UTC).toString(Qt::ISODate);
            endObj["dateTime"] = QDateTime::fromMSecsSinceEpoch(endMs, QTimeZone::UTC).toString(Qt::ISODate);
        }
    }
    obj["start"] = startObj;
    obj["end"] = endObj;

    if (!ev.rrule.trimmed().isEmpty()) {
        QString rr = ev.rrule.trimmed();
        if (!rr.startsWith("RRULE:", Qt::CaseInsensitive))
            rr = "RRULE:" + rr;
        obj["recurrence"] = QJsonArray{rr};
    } else if (isUpdate) {
        obj["recurrence"] = QJsonArray{};
    }

    if (!ev.attendees.isEmpty()) {
        QJsonArray arr;
        for (const EventAttendee &att : ev.attendees) {
            if (att.email.trimmed().isEmpty())
                continue;
            QJsonObject aObj;
            aObj["email"] = att.email.trimmed();
            if (!att.name.trimmed().isEmpty())
                aObj["displayName"] = att.name.trimmed();
            aObj["responseStatus"] = icalPartStatToGoogleResp(att.partStat);
            if (att.role.compare("OPT-PARTICIPANT", Qt::CaseInsensitive) == 0)
                aObj["optional"] = true;
            arr.append(aObj);
        }
        obj["attendees"] = arr;
    }

    QJsonObject remObj;
    remObj["useDefault"] = false;
    if (ev.reminderMinutes >= 0) {
        QJsonObject ov;
        ov["method"] = "popup";
        ov["minutes"] = ev.reminderMinutes;
        remObj["overrides"] = QJsonArray{ov};
    } else {
        remObj["overrides"] = QJsonArray{};
    }
    obj["reminders"] = remObj;
    return obj;
}

} // namespace

GoogleCalendarProvider::GoogleCalendarProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent)
    : CalendarProvider(parent), m_account(account), m_secrets(secrets) {}

void GoogleCalendarProvider::setApiBase(const QString &url) {
    QString base = url.trimmed();
    while (base.endsWith('/'))
        base.chop(1);
    m_apiBase = base.isEmpty() ? QString("https://www.googleapis.com/calendar/v3") : base;
}

QString GoogleCalendarProvider::apiBase() const {
    return m_apiBase;
}

bool GoogleCalendarProvider::isLoopbackApi() const {
    return isLoopbackHost(QUrl(apiBase()));
}

void GoogleCalendarProvider::withAccessToken(TokenCallback cb) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_accessToken.isEmpty() && now + 60000 < m_tokenExpiresAtMs) {
        cb(true, m_accessToken, {}, false);
        return;
    }

    if (!m_secrets) {
        cb(false, {}, "No credential store available.", true);
        return;
    }

    const QString direct = m_secrets->loadSecret(m_account.id, "gmail_access_token").trimmed();
    const QString refresh = m_secrets->loadSecret(m_account.id, "gmail_refresh_token").trimmed();
    if (!direct.isEmpty() && refresh.isEmpty()) {
        m_accessToken = direct;
        m_tokenExpiresAtMs = now + 3600 * 1000;
        cb(true, m_accessToken, {}, false);
        return;
    }

    m_pendingTokenCbs.append(std::move(cb));
    if (m_refreshingToken)
        return;
    m_refreshingToken = true;

    const QString clientJson = m_secrets->loadSecret(m_account.id, "gmail_oauth_client");
    QString clientId = m_account.oauthClientId;
    QString clientSecret;
    if (!clientJson.isEmpty())
        GmailOAuth::parseClientJson(clientJson.toUtf8(), &clientId, &clientSecret);

    m_oauth.refreshAccessToken(
        clientId, clientSecret, refresh,
        [this](const GoogleOAuthResult &res) {
            m_refreshingToken = false;
            QList<TokenCallback> cbs;
            cbs.swap(m_pendingTokenCbs);
            if (res.ok) {
                m_accessToken = res.accessToken;
                m_tokenExpiresAtMs = QDateTime::currentMSecsSinceEpoch() + res.expiresInSec * 1000;
            }
            for (auto &pendingCb : cbs)
                pendingCb(res.ok, res.ok ? m_accessToken : QString(), res.errorText, res.authError);
        });
}

void GoogleCalendarProvider::apiRequest(const QString &method, const QString &path,
                                        const QByteArray &body, ApiCallback cb) {
    apiRequestAttempt(method, path, body, 0, std::move(cb));
}

void GoogleCalendarProvider::apiRequestAttempt(const QString &method, const QString &path,
                                               const QByteArray &body, int attempt, ApiCallback cb) {
    const QUrl baseUrl(apiBase());
    if (!isSafeEndpointUrl(baseUrl)) {
        cb(false, 0, {}, "Google Calendar API URL must use HTTPS.", false, false);
        return;
    }

    withAccessToken([this, method, path, body, attempt, cb = std::move(cb)](
                        bool ok, const QString &token, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb(false, 0, {}, err, authErr, !authErr);
            return;
        }
        const QString urlStr = apiBase() + (path.startsWith('/') ? path : ("/" + path));
        QNetworkRequest req{QUrl(urlStr)};
        req.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        req.setRawHeader("Accept", "application/json");
        if (!body.isEmpty() || method == "POST" || method == "PATCH")
            req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setTransferTimeout(25000);

        QNetworkReply *reply = nullptr;
        if (method == "GET")
            reply = m_nam.get(req);
        else if (method == "POST")
            reply = m_nam.post(req, body);
        else if (method == "DELETE")
            reply = m_nam.deleteResource(req);
        else
            reply = m_nam.sendCustomRequest(req, method.toLatin1(), body);

        connect(reply, &QNetworkReply::finished, this,
                [this, reply, method, path, body, attempt, cb = std::move(cb)]() mutable {
                    reply->deleteLater();
                    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    const QByteArray retryAfterHdr = reply->rawHeader("Retry-After");
                    const QByteArray raw = reply->readAll();
                    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                    const QString apiMsg = obj.value("error").toObject().value("message").toString();

                    if (isRateLimitOrQuotaError(status, obj, apiMsg)) {
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google Calendar API error HTTP %1").arg(status)
                                                : apiMsg;
                        if (attempt < 4) {
                            int delayMs = 20;
                            if (!isLoopbackApi()) {
                                static constexpr int kBackoffMs[4] = {1200, 2500, 5000, 10000};
                                delayMs = kBackoffMs[attempt];
                                bool okNum = false;
                                const int retrySec = QString::fromLatin1(retryAfterHdr).trimmed().toInt(&okNum);
                                if (okNum && retrySec > 0)
                                    delayMs = std::clamp(retrySec * 1000, 1000, 15000);
                            }
                            QTimer::singleShot(delayMs, this,
                                               [this, method, path, body, attempt, cb = std::move(cb)]() mutable {
                                                   apiRequestAttempt(method, path, body, attempt + 1, std::move(cb));
                                               });
                            return;
                        }
                        cb(false, status, obj, msg, false, true);
                        return;
                    }
                    if (status == 401 || status == 403) {
                        m_accessToken.clear();
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google Calendar authorization rejected (HTTP %1).").arg(status)
                                                : apiMsg;
                        cb(false, status, obj, msg, true, false);
                        return;
                    }
                    if (status >= 400) {
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google Calendar API error HTTP %1").arg(status)
                                                : apiMsg;
                        cb(false, status, obj, msg, false, status >= 500);
                        return;
                    }
                    if (reply->error() != QNetworkReply::NoError) {
                        cb(false, status, obj, reply->errorString(), false, true);
                        return;
                    }
                    cb(true, status, obj, {}, false, false);
                });
    });
}

void GoogleCalendarProvider::syncCalendars(
    std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                       const QString &error, bool authError)> cb) {
    auto acc = std::make_shared<QList<CalendarRecord>>();
    fetchCalendarListPage({}, acc, std::move(cb));
}

void GoogleCalendarProvider::fetchCalendarListPage(
    const QString &pageToken, std::shared_ptr<QList<CalendarRecord>> acc,
    std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                       const QString &error, bool authError)> cb) {
    QString path = "/users/me/calendarList";
    if (!pageToken.isEmpty()) {
        QUrlQuery q;
        q.addQueryItem("pageToken", pageToken);
        path += "?" + q.toString(QUrl::FullyEncoded);
    }

    apiRequest("GET", path, {},
               [this, acc, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                               const QString &err, bool authErr, bool) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   for (const auto &v : obj.value("items").toArray()) {
                       const QJsonObject item = v.toObject();
                       CalendarRecord cal;
                       cal.accountId = m_account.id;
                       cal.remoteId = item.value("id").toString();
                       cal.id = QString("%1::cal::%2").arg(m_account.id, cal.remoteId);
                       cal.name = item.value("summaryOverride").toString();
                       if (cal.name.isEmpty())
                           cal.name = item.value("summary").toString();
                       if (cal.name.isEmpty())
                           cal.name = cal.remoteId;
                       cal.color = item.value("backgroundColor").toString();
                       cal.ctag = item.value("etag").toString();
                       cal.visible = item.value("selected").toBool(true);
                       const QString accessRole = item.value("accessRole").toString().toLower();
                       cal.readOnly = (accessRole == "reader" || accessRole == "freebusyreader");
                       cal.isDefault = item.value("primary").toBool(false);
                       acc->append(cal);
                   }

                   const QString nextToken = obj.value("nextPageToken").toString();
                   if (!nextToken.isEmpty()) {
                       fetchCalendarListPage(nextToken, acc, std::move(cb));
                       return;
                   }
                   cb(true, *acc, {}, false);
               });
}

CalendarEventRecord GoogleCalendarProvider::eventJsonToRecord(const CalendarRecord &calendar,
                                                              const QJsonObject &obj) const {
    CalendarEventRecord ev;
    ev.accountId = m_account.id;
    ev.calendarId = calendar.id;
    ev.remoteId = obj.value("id").toString();
    ev.id = QString("%1::ev::%2").arg(calendar.id, ev.remoteId);
    ev.etag = obj.value("etag").toString();
    ev.uid = obj.value("iCalUID").toString();
    if (ev.uid.isEmpty())
        ev.uid = ev.remoteId;
    ev.title = obj.value("summary").toString();
    ev.description = obj.value("description").toString();
    ev.location = obj.value("location").toString();
    const QString statusStr = obj.value("status").toString().trimmed().toUpper();
    ev.status = statusStr.isEmpty() ? QString("CONFIRMED") : statusStr;

    const QJsonObject startObj = obj.value("start").toObject();
    const QJsonObject endObj = obj.value("end").toObject();
    const QString startDateStr = startObj.value("date").toString();
    if (!startDateStr.isEmpty()) {
        ev.allDay = true;
        const QDate sd = QDate::fromString(startDateStr, Qt::ISODate);
        QDate ed = QDate::fromString(endObj.value("date").toString(), Qt::ISODate);
        if (!ed.isValid() || ed <= sd)
            ed = sd.addDays(1);
        ev.startMs = sd.isValid() ? sd.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch() : 0;
        ev.endMs = ed.isValid() ? ed.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch() : ev.startMs;
    } else {
        ev.allDay = false;
        const QString sIso = startObj.value("dateTime").toString();
        const QString eIso = endObj.value("dateTime").toString();
        QDateTime sdt = QDateTime::fromString(sIso, Qt::ISODateWithMs);
        if (!sdt.isValid())
            sdt = QDateTime::fromString(sIso, Qt::ISODate);
        QDateTime edt = QDateTime::fromString(eIso, Qt::ISODateWithMs);
        if (!edt.isValid())
            edt = QDateTime::fromString(eIso, Qt::ISODate);
        ev.startMs = sdt.isValid() ? sdt.toMSecsSinceEpoch() : 0;
        ev.endMs = edt.isValid() ? edt.toMSecsSinceEpoch() : ev.startMs;
        ev.timezone = startObj.value("timeZone").toString();
    }

    for (const auto &rv : obj.value("recurrence").toArray()) {
        const QString line = rv.toString().trimmed();
        if (line.startsWith("RRULE:", Qt::CaseInsensitive)) {
            ev.rrule = line.mid(6).trimmed();
            break;
        }
    }

    const QJsonObject orgObj = obj.value("organizer").toObject();
    ev.organizerName = orgObj.value("displayName").toString();
    ev.organizerEmail = orgObj.value("email").toString();

    for (const auto &av : obj.value("attendees").toArray()) {
        const QJsonObject aObj = av.toObject();
        EventAttendee att;
        att.name = aObj.value("displayName").toString();
        att.email = aObj.value("email").toString();
        att.partStat = googleRespToIcalPartStat(aObj.value("responseStatus").toString());
        att.role = aObj.value("optional").toBool(false) ? QString("OPT-PARTICIPANT")
                                                        : QString("REQ-PARTICIPANT");
        ev.attendees << att;

        if (aObj.value("self").toBool(false)
            || (!m_account.email.trimmed().isEmpty()
                && att.email.compare(m_account.email.trimmed(), Qt::CaseInsensitive) == 0)) {
            ev.rsvpStatus = att.partStat;
        }
    }

    const QJsonArray overrides = obj.value("reminders").toObject().value("overrides").toArray();
    for (const auto &ov : overrides) {
        const int mins = ov.toObject().value("minutes").toInt(-1);
        if (mins >= 0 && (ev.reminderMinutes < 0 || mins < ev.reminderMinutes))
            ev.reminderMinutes = mins;
    }

    return ev;
}

void GoogleCalendarProvider::syncEvents(
    const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
    std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                       const QString &error, bool authError)> cb) {
    auto acc = std::make_shared<QList<CalendarEventRecord>>();
    fetchEventsPage(calendar, rangeStartMs, rangeEndMs, {}, acc, std::move(cb));
}

void GoogleCalendarProvider::fetchEventsPage(
    const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
    const QString &pageToken, std::shared_ptr<QList<CalendarEventRecord>> acc,
    std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                       const QString &error, bool authError)> cb) {
    QUrlQuery q;
    q.addQueryItem("singleEvents", "false");
    q.addQueryItem("maxResults", "250");
    if (rangeStartMs > 0) {
        q.addQueryItem("timeMin", QDateTime::fromMSecsSinceEpoch(rangeStartMs, QTimeZone::UTC)
                                      .toString(Qt::ISODate));
    }
    if (rangeEndMs > 0) {
        q.addQueryItem("timeMax", QDateTime::fromMSecsSinceEpoch(rangeEndMs, QTimeZone::UTC)
                                      .toString(Qt::ISODate));
    }
    if (!pageToken.isEmpty())
        q.addQueryItem("pageToken", pageToken);

    const QString path = QString("/calendars/%1/events?%2")
                             .arg(encodePathSegment(calendar.remoteId), q.toString(QUrl::FullyEncoded));

    apiRequest("GET", path, {},
               [this, calendar, rangeStartMs, rangeEndMs, acc, cb = std::move(cb)](
                   bool ok, int, const QJsonObject &obj, const QString &err,
                   bool authErr, bool) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   for (const auto &v : obj.value("items").toArray())
                       acc->append(eventJsonToRecord(calendar, v.toObject()));

                   const QString nextToken = obj.value("nextPageToken").toString();
                   if (!nextToken.isEmpty()) {
                       fetchEventsPage(calendar, rangeStartMs, rangeEndMs, nextToken, acc, std::move(cb));
                       return;
                   }
                   cb(true, *acc, {}, false);
               });
}

void GoogleCalendarProvider::upsertEvent(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    std::function<void(bool ok, const CalendarEventRecord &savedEvent,
                       const QString &error, bool authError)> cb) {
    const bool isUpdate = !event.remoteId.trimmed().isEmpty();
    const QString method = isUpdate ? QString("PATCH") : QString("POST");
    QString path = QString("/calendars/%1/events").arg(encodePathSegment(calendar.remoteId));
    if (isUpdate)
        path += "/" + encodePathSegment(event.remoteId);

    const QByteArray payload = QJsonDocument(eventRecordToJson(event, isUpdate))
                                   .toJson(QJsonDocument::Compact);

    apiRequest(method, path, payload,
               [this, calendar, event, cb = std::move(cb)](
                   bool ok, int, const QJsonObject &obj, const QString &err,
                   bool authErr, bool) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   if (obj.contains("start")) {
                       cb(true, eventJsonToRecord(calendar, obj), {}, false);
                       return;
                   }
                   CalendarEventRecord saved = event;
                   saved.accountId = m_account.id;
                   saved.calendarId = calendar.id;
                   if (!obj.value("id").toString().isEmpty())
                       saved.remoteId = obj.value("id").toString();
                   if (!saved.remoteId.isEmpty())
                       saved.id = QString("%1::ev::%2").arg(calendar.id, saved.remoteId);
                   if (!obj.value("etag").toString().isEmpty())
                       saved.etag = obj.value("etag").toString();
                   cb(true, saved, {}, false);
               });
}

void GoogleCalendarProvider::deleteEvent(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    std::function<void(bool ok, const QString &error, bool authError)> cb) {
    if (event.remoteId.trimmed().isEmpty()) {
        cb(false, "Cannot delete Google Calendar event without remoteId.", false);
        return;
    }
    const QString path = QString("/calendars/%1/events/%2")
                             .arg(encodePathSegment(calendar.remoteId), encodePathSegment(event.remoteId));
    apiRequest("DELETE", path, {},
               [cb = std::move(cb)](bool ok, int, const QJsonObject &,
                                     const QString &err, bool authErr, bool) mutable {
                   cb(ok, err, authErr);
               });
}

void GoogleCalendarProvider::respondToInvite(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    const QString &partStat,
    std::function<void(bool ok, const CalendarEventRecord &updatedEvent,
                       const QString &error, bool authError)> cb) {
    if (event.remoteId.trimmed().isEmpty()) {
        cb(false, {}, "Cannot RSVP to Google Calendar event without remoteId.", false);
        return;
    }

    const QString googleResp = icalPartStatToGoogleResp(partStat);
    const QString icalStat = googleRespToIcalPartStat(googleResp);
    const QString selfEmail = m_account.email.trimmed();

    QJsonArray attendeesArr;
    bool foundSelf = false;
    QList<EventAttendee> updatedAttendees = event.attendees;

    for (EventAttendee &att : updatedAttendees) {
        QJsonObject aObj;
        aObj["email"] = att.email.trimmed();
        if (!att.name.trimmed().isEmpty())
            aObj["displayName"] = att.name.trimmed();
        if (!selfEmail.isEmpty() && att.email.compare(selfEmail, Qt::CaseInsensitive) == 0) {
            att.partStat = icalStat;
            aObj["responseStatus"] = googleResp;
            aObj["self"] = true;
            foundSelf = true;
        } else {
            aObj["responseStatus"] = icalPartStatToGoogleResp(att.partStat);
        }
        if (att.role.compare("OPT-PARTICIPANT", Qt::CaseInsensitive) == 0)
            aObj["optional"] = true;
        attendeesArr.append(aObj);
    }

    if (!foundSelf && !selfEmail.isEmpty()) {
        EventAttendee selfAtt;
        selfAtt.name = m_account.displayName;
        selfAtt.email = selfEmail;
        selfAtt.partStat = icalStat;
        selfAtt.role = "REQ-PARTICIPANT";
        updatedAttendees << selfAtt;

        QJsonObject aObj;
        aObj["email"] = selfEmail;
        if (!m_account.displayName.trimmed().isEmpty())
            aObj["displayName"] = m_account.displayName.trimmed();
        aObj["responseStatus"] = googleResp;
        aObj["self"] = true;
        attendeesArr.append(aObj);
    }

    QJsonObject patch;
    patch["attendees"] = attendeesArr;

    const QString path = QString("/calendars/%1/events/%2")
                             .arg(encodePathSegment(calendar.remoteId), encodePathSegment(event.remoteId));

    apiRequest("PATCH", path, QJsonDocument(patch).toJson(QJsonDocument::Compact),
               [this, calendar, event, updatedAttendees, icalStat, cb = std::move(cb)](
                   bool ok, int, const QJsonObject &obj, const QString &err,
                   bool authErr, bool) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   if (obj.contains("start")) {
                       CalendarEventRecord rec = eventJsonToRecord(calendar, obj);
                       if (rec.rsvpStatus.isEmpty())
                           rec.rsvpStatus = icalStat;
                       cb(true, rec, {}, false);
                       return;
                   }
                   CalendarEventRecord rec = event;
                   rec.attendees = updatedAttendees;
                   rec.rsvpStatus = icalStat;
                   if (!obj.value("etag").toString().isEmpty())
                       rec.etag = obj.value("etag").toString();
                   cb(true, rec, {}, false);
               });
}
