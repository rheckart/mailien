#include "caldav_provider.h"
#include "ical_codec.h"

#include <QDateTime>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimeZone>
#include <QUuid>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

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

QString formatIfMatchHeader(const QString &rawEtag) {
    const QString et = rawEtag.trimmed();
    if (et.isEmpty() || et == "*" || et.startsWith('"') || et.startsWith("W/\""))
        return et;
    return '"' + et + '"';
}

QString normalizeCalDavColor(const QString &raw) {
    QString s = raw.trimmed();
    if (s.startsWith('#'))
        s = s.mid(1);
    auto isHex = [](const QString &str) {
        if (str.isEmpty())
            return false;
        for (QChar c : str) {
            const ushort u = c.unicode();
            const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
            if (!ok)
                return false;
        }
        return true;
    };
    if (s.size() == 8 && isHex(s)) {
        const QString aa = s.mid(6, 2).toUpper();
        const QString rgb = s.left(6).toUpper();
        return (aa == "FF") ? ("#" + rgb) : ("#" + aa + rgb);
    }
    if (s.size() == 6 && isHex(s))
        return "#" + s.toUpper();
    return raw.trimmed();
}

QString sanitizeUidForFilename(QString uid) {
    uid = uid.trimmed();
    for (int i = 0; i < uid.size(); ++i) {
        const QChar c = uid[i];
        if (!c.isLetterOrNumber() && c != '-' && c != '_' && c != '.' && c != '@')
            uid[i] = '_';
    }
    if (uid.isEmpty())
        uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return uid + ".ics";
}

QByteArray buildDiscoveryPropfindXml(bool includePrincipal) {
    QByteArray xml;
    QXmlStreamWriter w(&xml);
    w.setAutoFormatting(false);
    w.writeStartDocument();
    w.writeNamespace("DAV:", "d");
    w.writeNamespace("urn:ietf:params:xml:ns:caldav", "c");
    w.writeStartElement("DAV:", "propfind");
    w.writeStartElement("DAV:", "prop");
    if (includePrincipal)
        w.writeEmptyElement("DAV:", "current-user-principal");
    w.writeEmptyElement("urn:ietf:params:xml:ns:caldav", "calendar-home-set");
    w.writeEndElement(); // prop
    w.writeEndElement(); // propfind
    w.writeEndDocument();
    return xml;
}

QByteArray buildCalendarsPropfindXml() {
    QByteArray xml;
    QXmlStreamWriter w(&xml);
    w.setAutoFormatting(false);
    w.writeStartDocument();
    w.writeNamespace("DAV:", "d");
    w.writeNamespace("urn:ietf:params:xml:ns:caldav", "c");
    w.writeNamespace("http://calendarserver.org/ns/", "cs");
    w.writeNamespace("http://apple.com/ns/ical/", "apple");
    w.writeStartElement("DAV:", "propfind");
    w.writeStartElement("DAV:", "prop");
    w.writeEmptyElement("DAV:", "resourcetype");
    w.writeEmptyElement("DAV:", "displayname");
    w.writeEmptyElement("http://apple.com/ns/ical/", "calendar-color");
    w.writeEmptyElement("http://calendarserver.org/ns/", "getctag");
    w.writeEmptyElement("urn:ietf:params:xml:ns:caldav", "supported-calendar-component-set");
    w.writeEmptyElement("DAV:", "current-user-privilege-set");
    w.writeEndElement(); // prop
    w.writeEndElement(); // propfind
    w.writeEndDocument();
    return xml;
}

QByteArray buildCalendarQueryReportXml(qint64 rangeStartMs, qint64 rangeEndMs) {
    QByteArray xml;
    QXmlStreamWriter w(&xml);
    w.setAutoFormatting(false);
    w.writeStartDocument();
    w.writeNamespace("DAV:", "d");
    w.writeNamespace("urn:ietf:params:xml:ns:caldav", "c");
    w.writeStartElement("urn:ietf:params:xml:ns:caldav", "calendar-query");

    w.writeStartElement("DAV:", "prop");
    w.writeEmptyElement("DAV:", "getetag");
    w.writeEmptyElement("urn:ietf:params:xml:ns:caldav", "calendar-data");
    w.writeEndElement(); // prop

    w.writeStartElement("urn:ietf:params:xml:ns:caldav", "filter");
    w.writeStartElement("urn:ietf:params:xml:ns:caldav", "comp-filter");
    w.writeAttribute("name", "VCALENDAR");
    w.writeStartElement("urn:ietf:params:xml:ns:caldav", "comp-filter");
    w.writeAttribute("name", "VEVENT");
    if (rangeStartMs > 0 && rangeEndMs > rangeStartMs) {
        w.writeEmptyElement("urn:ietf:params:xml:ns:caldav", "time-range");
        w.writeAttribute("start", QDateTime::fromMSecsSinceEpoch(rangeStartMs, QTimeZone::UTC)
                                      .toString("yyyyMMdd'T'HHmmss'Z'"));
        w.writeAttribute("end", QDateTime::fromMSecsSinceEpoch(rangeEndMs, QTimeZone::UTC)
                                    .toString("yyyyMMdd'T'HHmmss'Z'"));
    }
    w.writeEndElement(); // comp-filter VEVENT
    w.writeEndElement(); // comp-filter VCALENDAR
    w.writeEndElement(); // filter

    w.writeEndElement(); // calendar-query
    w.writeEndDocument();
    return xml;
}

struct DavPropBag {
    QString href;
    QString displayName;
    QString color;
    QString ctag;
    QString etag;
    QString calendarData;
    QString currentUserPrincipalHref;
    QString calendarHomeSetHref;
    bool isCalendar = false;
    bool hasCompSet = false;
    bool supportsVevent = false;
    bool hasPrivSet = false;
    bool hasWritePriv = false;
};

QString readHrefInside(QXmlStreamReader &xml, QStringView containerName) {
    QString href;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == containerName)
            break;
        if (xml.isStartElement()) {
            if (xml.name() == QLatin1String("href")) {
                if (href.isEmpty())
                    href = xml.readElementText().trimmed();
                else
                    xml.skipCurrentElement();
            } else {
                xml.skipCurrentElement();
            }
        }
    }
    return href;
}

void parseResourceType(QXmlStreamReader &xml, DavPropBag &bag) {
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == QLatin1String("resourcetype"))
            break;
        if (xml.isStartElement()) {
            if (xml.name() == QLatin1String("calendar"))
                bag.isCalendar = true;
            xml.skipCurrentElement();
        }
    }
}

void parseSupportedCompSet(QXmlStreamReader &xml, DavPropBag &bag) {
    bag.hasCompSet = true;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == QLatin1String("supported-calendar-component-set"))
            break;
        if (xml.isStartElement()) {
            if (xml.name() == QLatin1String("comp")) {
                const QString compName = xml.attributes().value("name").toString().trimmed().toUpper();
                if (compName == "VEVENT")
                    bag.supportsVevent = true;
            }
            xml.skipCurrentElement();
        }
    }
}

void parsePrivilegeSet(QXmlStreamReader &xml, DavPropBag &bag) {
    bag.hasPrivSet = true;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == QLatin1String("current-user-privilege-set"))
            break;
        if (xml.isStartElement()) {
            if (xml.name() == QLatin1String("privilege")) {
                while (!xml.atEnd()) {
                    xml.readNext();
                    if (xml.isEndElement() && xml.name() == QLatin1String("privilege"))
                        break;
                    if (xml.isStartElement()) {
                        const QStringView n = xml.name();
                        if (n == QLatin1String("write")
                            || n == QLatin1String("write-content")
                            || n == QLatin1String("all")) {
                            bag.hasWritePriv = true;
                        }
                        xml.skipCurrentElement();
                    }
                }
            } else {
                xml.skipCurrentElement();
            }
        }
    }
}

void parseProp(QXmlStreamReader &xml, DavPropBag &bag) {
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == QLatin1String("prop"))
            break;
        if (!xml.isStartElement())
            continue;

        const QStringView n = xml.name();
        if (n == QLatin1String("displayname")) {
            bag.displayName = xml.readElementText().trimmed();
        } else if (n == QLatin1String("calendar-color")) {
            bag.color = normalizeCalDavColor(xml.readElementText());
        } else if (n == QLatin1String("getctag")) {
            bag.ctag = xml.readElementText().trimmed();
        } else if (n == QLatin1String("getetag")) {
            bag.etag = xml.readElementText().trimmed();
        } else if (n == QLatin1String("calendar-data")) {
            bag.calendarData = xml.readElementText();
        } else if (n == QLatin1String("resourcetype")) {
            parseResourceType(xml, bag);
        } else if (n == QLatin1String("supported-calendar-component-set")) {
            parseSupportedCompSet(xml, bag);
        } else if (n == QLatin1String("current-user-privilege-set")) {
            parsePrivilegeSet(xml, bag);
        } else if (n == QLatin1String("current-user-principal")) {
            bag.currentUserPrincipalHref = readHrefInside(xml, n);
        } else if (n == QLatin1String("calendar-home-set")) {
            bag.calendarHomeSetHref = readHrefInside(xml, n);
        } else {
            xml.skipCurrentElement();
        }
    }
}

void mergePropBag(DavPropBag &dst, const DavPropBag &src) {
    if (!src.displayName.isEmpty())
        dst.displayName = src.displayName;
    if (!src.color.isEmpty())
        dst.color = src.color;
    if (!src.ctag.isEmpty())
        dst.ctag = src.ctag;
    if (!src.etag.isEmpty())
        dst.etag = src.etag;
    if (!src.calendarData.isEmpty())
        dst.calendarData = src.calendarData;
    if (!src.currentUserPrincipalHref.isEmpty())
        dst.currentUserPrincipalHref = src.currentUserPrincipalHref;
    if (!src.calendarHomeSetHref.isEmpty())
        dst.calendarHomeSetHref = src.calendarHomeSetHref;
    if (src.isCalendar)
        dst.isCalendar = true;
    if (src.hasCompSet) {
        dst.hasCompSet = true;
        if (src.supportsVevent)
            dst.supportsVevent = true;
    }
    if (src.hasPrivSet) {
        dst.hasPrivSet = true;
        if (src.hasWritePriv)
            dst.hasWritePriv = true;
    }
}

DavPropBag parseDavResponse(QXmlStreamReader &xml) {
    DavPropBag out;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement() && xml.name() == QLatin1String("response"))
            break;
        if (!xml.isStartElement())
            continue;

        if (xml.name() == QLatin1String("href")) {
            if (out.href.isEmpty())
                out.href = xml.readElementText().trimmed();
            else
                xml.skipCurrentElement();
        } else if (xml.name() == QLatin1String("propstat")) {
            DavPropBag temp;
            QString statusText;
            while (!xml.atEnd()) {
                xml.readNext();
                if (xml.isEndElement() && xml.name() == QLatin1String("propstat"))
                    break;
                if (!xml.isStartElement())
                    continue;
                if (xml.name() == QLatin1String("status"))
                    statusText = xml.readElementText().trimmed();
                else if (xml.name() == QLatin1String("prop"))
                    parseProp(xml, temp);
                else
                    xml.skipCurrentElement();
            }
            if (statusText.isEmpty() || statusText.contains(" 200 "))
                mergePropBag(out, temp);
        } else {
            xml.skipCurrentElement();
        }
    }
    return out;
}

QList<DavPropBag> parseMultiStatus(const QByteArray &xmlBytes) {
    QList<DavPropBag> responses;
    QXmlStreamReader xml(xmlBytes);
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && xml.name() == QLatin1String("response"))
            responses << parseDavResponse(xml);
    }
    return responses;
}

} // namespace

CalDavProvider::CalDavProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent)
    : CalendarProvider(parent), m_account(account), m_secrets(secrets) {}

void CalDavProvider::setBaseUrl(const QString &url) {
    m_account.caldavUrl = url;
    m_principalUrl.clear();
    m_calendarHomeUrl.clear();
}

void CalDavProvider::setAuthUsernames(const QStringList &usernames) {
    QStringList clean;
    for (const QString &raw : usernames) {
        const QString u = raw.trimmed();
        if (!u.isEmpty() && !clean.contains(u, Qt::CaseInsensitive))
            clean.append(u);
    }
    if (clean == m_authUsernames)
        return;
    const QString prevActive = activeAuthUsername();
    m_authUsernames = clean;
    m_authUsernameIndex = 0;
    m_resolvedUsernameEmitted = false;
    if (activeAuthUsername() != prevActive) {
        m_principalUrl.clear();
        m_calendarHomeUrl.clear();
    }
}

QString CalDavProvider::activeAuthUsername() const {
    if (m_authUsernameIndex >= 0 && m_authUsernameIndex < m_authUsernames.size())
        return m_authUsernames[m_authUsernameIndex];
    return m_account.email.trimmed();
}

QByteArray CalDavProvider::authHeaderValue() const {
    const QString user = activeAuthUsername();
    if (!m_secrets || user.isEmpty())
        return {};
    QString pw = m_secrets->loadSecret(m_account.id, "fastmail_app_password").trimmed();
    if (pw.isEmpty())
        pw = m_secrets->loadSecret(m_account.id, "caldav_password").trimmed();
    if (pw.isEmpty())
        return {};
    const QByteArray creds = (user + ":" + pw).toUtf8().toBase64();
    return "Basic " + creds;
}

QUrl CalDavProvider::configuredBaseUrl() const {
    const QString raw = m_account.caldavUrl.trimmed();
    if (raw.isEmpty())
        return QUrl("https://caldav.fastmail.com");
    return QUrl(raw);
}

QUrl CalDavProvider::resolveCalendarUrl(const CalendarRecord &calendar) const {
    const QUrl raw(calendar.remoteId.trimmed());
    if (!raw.isRelative())
        return raw;
    if (m_calendarHomeUrl.isValid() && !m_calendarHomeUrl.isEmpty())
        return m_calendarHomeUrl.resolved(raw);
    return configuredBaseUrl().resolved(raw);
}

void CalDavProvider::sendDavRequest(const QString &method, const QUrl &url,
                                    const QString &depthHeader, const QString &contentType,
                                    const QString &ifMatch, const QByteArray &body,
                                    int redirectsLeft, DavCallback cb) {
    const int retries = qMax(0, static_cast<int>(m_authUsernames.size()) - 1);
    sendDavRequestWithAuthRetry(method, url, depthHeader, contentType, ifMatch, body,
                                redirectsLeft, retries, std::move(cb));
}

void CalDavProvider::sendDavRequestWithAuthRetry(const QString &method, const QUrl &url,
                                                 const QString &depthHeader, const QString &contentType,
                                                 const QString &ifMatch, const QByteArray &body,
                                                 int redirectsLeft, int authRetriesLeft, DavCallback cb) {
    if (!isSafeEndpointUrl(url)) {
        cb(false, 0, url, {}, {}, {}, "CalDAV endpoint URL must use HTTPS.", false);
        return;
    }
    const QByteArray auth = authHeaderValue();
    if (auth.isEmpty()) {
        cb(false, 0, url, {}, {}, {}, "Missing Fastmail App Password for CalDAV.", true);
        return;
    }
    const int usedAuthIdx = m_authUsernameIndex;

    QNetworkRequest req(url);
    req.setRawHeader("Authorization", auth);
    req.setRawHeader("User-Agent", "Mailien/1.0");
    if (!depthHeader.isEmpty())
        req.setRawHeader("Depth", depthHeader.toUtf8());
    if (!contentType.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
    if (!ifMatch.isEmpty())
        req.setRawHeader("If-Match", formatIfMatchHeader(ifMatch).toUtf8());
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setTransferTimeout(25000);

    QNetworkReply *reply = nullptr;
    const QString upperMethod = method.toUpper();
    if (upperMethod == "PUT")
        reply = m_nam.put(req, body);
    else if (upperMethod == "DELETE")
        reply = m_nam.deleteResource(req);
    else
        reply = m_nam.sendCustomRequest(req, upperMethod.toLatin1(), body);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, upperMethod, url, depthHeader, contentType, ifMatch, body,
             redirectsLeft, authRetriesLeft, usedAuthIdx, cb = std::move(cb)]() mutable {
                reply->deleteLater();
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    QUrl redir = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                    if (redir.isEmpty())
                        redir = QUrl(QString::fromUtf8(reply->rawHeader("Location")).trimmed());
                    const QUrl target = url.resolved(redir);
                    if (redirectsLeft > 0 && target.isValid() && isSafeEndpointUrl(target)) {
                        sendDavRequestWithAuthRetry(upperMethod, target, depthHeader, contentType, ifMatch, body,
                                                    redirectsLeft - 1, authRetriesLeft, std::move(cb));
                        return;
                    }
                    cb(false, status, url, {}, {}, {},
                       "CalDAV request redirected to an unsafe or invalid URL.", false);
                    return;
                }

                const QByteArray respBody = reply->readAll();
                const QString etag = QString::fromUtf8(reply->rawHeader("ETag")).trimmed();
                const QString location = QString::fromUtf8(reply->rawHeader("Location")).trimmed();

                if (status == 401 && authRetriesLeft > 0) {
                    bool canRetry = false;
                    if (m_authUsernameIndex == usedAuthIdx && m_authUsernameIndex + 1 < m_authUsernames.size()) {
                        ++m_authUsernameIndex;
                        m_calendarHomeUrl.clear();
                        m_principalUrl.clear();
                        canRetry = true;
                    } else if (usedAuthIdx < m_authUsernameIndex) {
                        canRetry = true;
                    }
                    if (canRetry) {
                        sendDavRequestWithAuthRetry(upperMethod, url, depthHeader, contentType, ifMatch, body,
                                                    redirectsLeft, authRetriesLeft - 1, std::move(cb));
                        return;
                    }
                }

                if (status == 401 || status == 403) {
                    m_calendarHomeUrl.clear();
                    m_principalUrl.clear();
                    cb(false, status, url, respBody, etag, location,
                       QString("CalDAV authentication failed (HTTP %1).").arg(status), true);
                    return;
                }
                if (status >= 400) {
                    cb(false, status, url, respBody, etag, location,
                       QString("CalDAV error HTTP %1").arg(status), false);
                    return;
                }
                if (reply->error() != QNetworkReply::NoError) {
                    cb(false, status, url, respBody, etag, location, reply->errorString(), false);
                    return;
                }
                if (!m_resolvedUsernameEmitted) {
                    const QString resolved = activeAuthUsername();
                    if (!resolved.isEmpty()) {
                        m_resolvedUsernameEmitted = true;
                        emit authUsernameResolved(m_account.id, resolved);
                    }
                }
                cb(true, status, url, respBody, etag, location, {}, false);
            });
}

void CalDavProvider::ensureCalendarHome(std::function<void(bool ok, const QString &error, bool authError)> cb) {
    if (m_calendarHomeUrl.isValid() && !m_calendarHomeUrl.isEmpty()) {
        cb(true, {}, false);
        return;
    }

    QUrl startUrl = configuredBaseUrl();
    if (!isSafeEndpointUrl(startUrl)) {
        cb(false, "CalDAV server URL must use HTTPS.", false);
        return;
    }
    if (startUrl.path().isEmpty() || startUrl.path() == "/")
        startUrl.setPath("/.well-known/caldav");

    sendDavRequest(
        "PROPFIND", startUrl, "0", "application/xml; charset=utf-8", {},
        buildDiscoveryPropfindXml(true), 5,
        [this, cb = std::move(cb)](bool ok, int, const QUrl &finalUrl, const QByteArray &body,
                                   const QString &, const QString &, const QString &err,
                                   bool authErr) mutable {
            if (!ok) {
                cb(false, err, authErr);
                return;
            }
            const QList<DavPropBag> bags = parseMultiStatus(body);
            QString principalHref;
            QString homeHref;
            for (const DavPropBag &bag : bags) {
                if (homeHref.isEmpty() && !bag.calendarHomeSetHref.isEmpty())
                    homeHref = bag.calendarHomeSetHref;
                if (principalHref.isEmpty() && !bag.currentUserPrincipalHref.isEmpty())
                    principalHref = bag.currentUserPrincipalHref;
            }

            if (!homeHref.isEmpty()) {
                const QUrl resolvedHome = finalUrl.resolved(QUrl(homeHref));
                if (!isSafeEndpointUrl(resolvedHome)) {
                    cb(false, "CalDAV calendar-home-set redirected to an unsafe URL.", false);
                    return;
                }
                m_calendarHomeUrl = resolvedHome;
                cb(true, {}, false);
                return;
            }

            if (principalHref.isEmpty()) {
                cb(false, "CalDAV server did not advertise current-user-principal or calendar-home-set.", false);
                return;
            }

            const QUrl principalUrl = finalUrl.resolved(QUrl(principalHref));
            if (!isSafeEndpointUrl(principalUrl)) {
                cb(false, "CalDAV principal URL is unsafe.", false);
                return;
            }
            m_principalUrl = principalUrl;

            sendDavRequest(
                "PROPFIND", principalUrl, "0", "application/xml; charset=utf-8", {},
                buildDiscoveryPropfindXml(false), 5,
                [this, cb = std::move(cb)](bool ok2, int, const QUrl &pFinalUrl, const QByteArray &pBody,
                                           const QString &, const QString &, const QString &err2,
                                           bool authErr2) mutable {
                    if (!ok2) {
                        cb(false, err2, authErr2);
                        return;
                    }
                    const QList<DavPropBag> pBags = parseMultiStatus(pBody);
                    QString homeHref2;
                    for (const DavPropBag &bag : pBags) {
                        if (!bag.calendarHomeSetHref.isEmpty()) {
                            homeHref2 = bag.calendarHomeSetHref;
                            break;
                        }
                    }
                    if (homeHref2.isEmpty()) {
                        cb(false, "CalDAV principal did not advertise calendar-home-set.", false);
                        return;
                    }
                    const QUrl resolvedHome = pFinalUrl.resolved(QUrl(homeHref2));
                    if (!isSafeEndpointUrl(resolvedHome)) {
                        cb(false, "CalDAV calendar-home-set URL is unsafe.", false);
                        return;
                    }
                    m_calendarHomeUrl = resolvedHome;
                    cb(true, {}, false);
                });
        });
}

void CalDavProvider::syncCalendars(
    std::function<void(bool ok, const QList<CalendarRecord> &calendars,
                       const QString &error, bool authError)> cb) {
    ensureCalendarHome([this, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb(false, {}, err, authErr);
            return;
        }
        sendDavRequest(
            "PROPFIND", m_calendarHomeUrl, "1", "application/xml; charset=utf-8", {},
            buildCalendarsPropfindXml(), 5,
            [this, cb = std::move(cb)](bool ok2, int, const QUrl &finalUrl, const QByteArray &body,
                                       const QString &, const QString &, const QString &err2,
                                       bool authErr2) mutable {
                if (!ok2) {
                    cb(false, {}, err2, authErr2);
                    return;
                }

                const QList<DavPropBag> bags = parseMultiStatus(body);
                QList<CalendarRecord> calendars;
                bool markedDefault = false;

                for (const DavPropBag &bag : bags) {
                    if (!bag.isCalendar)
                        continue;
                    if (bag.hasCompSet && !bag.supportsVevent)
                        continue;

                    const QUrl calUrl = bag.href.isEmpty() ? finalUrl : finalUrl.resolved(QUrl(bag.href));
                    if (!isSafeEndpointUrl(calUrl))
                        continue;

                    CalendarRecord cal;
                    cal.accountId = m_account.id;
                    cal.remoteId = calUrl.toString();
                    cal.id = QString("%1::cal::%2").arg(m_account.id, cal.remoteId);
                    cal.name = bag.displayName;
                    if (cal.name.isEmpty()) {
                        const QStringList parts = calUrl.path().split('/', Qt::SkipEmptyParts);
                        cal.name = parts.isEmpty() ? QString("Calendar") : parts.last();
                    }
                    cal.color = bag.color;
                    cal.ctag = bag.ctag;
                    cal.visible = true;
                    cal.readOnly = bag.hasPrivSet && !bag.hasWritePriv;
                    if (!cal.readOnly && !markedDefault) {
                        cal.isDefault = true;
                        markedDefault = true;
                    }
                    calendars << cal;
                }

                if (!markedDefault && !calendars.isEmpty())
                    calendars[0].isDefault = true;

                cb(true, calendars, {}, false);
            });
    });
}

void CalDavProvider::syncEvents(
    const CalendarRecord &calendar, qint64 rangeStartMs, qint64 rangeEndMs,
    std::function<void(bool ok, const QList<CalendarEventRecord> &events,
                       const QString &error, bool authError)> cb) {
    const QUrl calUrl = resolveCalendarUrl(calendar);
    if (!isSafeEndpointUrl(calUrl)) {
        cb(false, {}, "Invalid CalDAV calendar URL.", false);
        return;
    }

    sendDavRequest(
        "REPORT", calUrl, "1", "application/xml; charset=utf-8", {},
        buildCalendarQueryReportXml(rangeStartMs, rangeEndMs), 5,
        [this, calendar, cb = std::move(cb)](bool ok, int, const QUrl &finalUrl, const QByteArray &body,
                                             const QString &, const QString &, const QString &err,
                                             bool authErr) mutable {
            if (!ok) {
                cb(false, {}, err, authErr);
                return;
            }

            const QList<DavPropBag> bags = parseMultiStatus(body);
            QList<CalendarEventRecord> events;

            for (const DavPropBag &bag : bags) {
                if (bag.calendarData.trimmed().isEmpty())
                    continue;
                const QUrl evUrl = bag.href.isEmpty() ? finalUrl : finalUrl.resolved(QUrl(bag.href));
                const QList<CalendarEventRecord> parsed = IcalCodec::parseEvents(
                    bag.calendarData.toUtf8(), m_account.id, calendar.id);

                for (int idx = 0; idx < parsed.size(); ++idx) {
                    CalendarEventRecord ev = parsed[idx];
                    ev.remoteId = evUrl.toString();
                    ev.id = (parsed.size() == 1)
                                ? QString("%1::ev::%2").arg(calendar.id, ev.remoteId)
                                : QString("%1::ev::%2::%3").arg(calendar.id, ev.remoteId).arg(idx);
                    ev.etag = bag.etag;
                    QStringList matchEmails = m_authUsernames;
                    if (!m_account.email.trimmed().isEmpty())
                        matchEmails.prepend(m_account.email.trimmed());
                    for (const EventAttendee &att : ev.attendees) {
                        bool matched = false;
                        for (const QString &em : matchEmails) {
                            if (!em.isEmpty() && att.email.compare(em, Qt::CaseInsensitive) == 0) {
                                ev.rsvpStatus = att.partStat;
                                matched = true;
                                break;
                            }
                        }
                        if (matched)
                            break;
                    }
                    events << ev;
                }
            }

            cb(true, events, {}, false);
        });
}

void CalDavProvider::upsertEvent(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    std::function<void(bool ok, const CalendarEventRecord &savedEvent,
                       const QString &error, bool authError)> cb) {
    const QUrl calUrl = resolveCalendarUrl(calendar);
    if (!isSafeEndpointUrl(calUrl)) {
        cb(false, {}, "Invalid CalDAV calendar URL.", false);
        return;
    }

    CalendarEventRecord copy = event;
    copy.accountId = m_account.id;
    copy.calendarId = calendar.id;
    if (copy.uid.trimmed().isEmpty())
        copy.uid = QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien";

    const bool isUpdate = !copy.remoteId.trimmed().isEmpty();
    QUrl targetUrl;
    if (isUpdate) {
        const QUrl raw(copy.remoteId.trimmed());
        targetUrl = raw.isRelative() ? calUrl.resolved(raw) : raw;
    } else {
        QUrl dirUrl = calUrl;
        if (!dirUrl.path().endsWith('/'))
            dirUrl.setPath(dirUrl.path() + "/");
        const QString fileName = sanitizeUidForFilename(copy.uid);
        targetUrl = dirUrl.resolved(QUrl(QString::fromLatin1(QUrl::toPercentEncoding(fileName, "-_.@"))));
    }

    const QByteArray icsBytes = IcalCodec::serializeEvent(copy);
    const QString ifMatch = isUpdate ? copy.etag : QString();

    sendDavRequest(
        "PUT", targetUrl, {}, "text/calendar; charset=utf-8", ifMatch, icsBytes, 5,
        [calendar, targetUrl, copy, icsBytes, cb = std::move(cb)](
            bool ok, int, const QUrl &finalUrl, const QByteArray &, const QString &etag,
            const QString &location, const QString &err, bool authErr) mutable {
            if (!ok) {
                cb(false, {}, err, authErr);
                return;
            }
            QUrl savedUrl = finalUrl.isValid() ? finalUrl : targetUrl;
            if (!location.isEmpty()) {
                const QUrl locUrl = savedUrl.resolved(QUrl(location));
                if (isSafeEndpointUrl(locUrl))
                    savedUrl = locUrl;
            }
            copy.remoteId = savedUrl.toString();
            copy.id = QString("%1::ev::%2").arg(calendar.id, copy.remoteId);
            if (!etag.isEmpty())
                copy.etag = etag;
            copy.rawIcs = QString::fromUtf8(icsBytes);
            cb(true, copy, {}, false);
        });
}

void CalDavProvider::deleteEvent(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    std::function<void(bool ok, const QString &error, bool authError)> cb) {
    if (event.remoteId.trimmed().isEmpty()) {
        cb(false, "Cannot delete CalDAV event without remoteId.", false);
        return;
    }
    const QUrl calUrl = resolveCalendarUrl(calendar);
    const QUrl raw(event.remoteId.trimmed());
    const QUrl targetUrl = raw.isRelative() ? calUrl.resolved(raw) : raw;

    sendDavRequest(
        "DELETE", targetUrl, {}, {}, event.etag, {}, 5,
        [cb = std::move(cb)](bool ok, int, const QUrl &, const QByteArray &,
                              const QString &, const QString &, const QString &err,
                              bool authErr) mutable {
            cb(ok, err, authErr);
        });
}

void CalDavProvider::respondToInvite(
    const CalendarRecord &calendar, const CalendarEventRecord &event,
    const QString &partStat,
    std::function<void(bool ok, const CalendarEventRecord &updatedEvent,
                       const QString &error, bool authError)> cb) {
    const QString normStat = partStat.trimmed().isEmpty()
                                 ? QString("ACCEPTED")
                                 : partStat.trimmed().toUpper();
    CalendarEventRecord updated = event;
    updated.rsvpStatus = normStat;

    const QString selfEmail = m_account.email.trimmed();
    bool foundSelf = false;
    if (!selfEmail.isEmpty()) {
        for (EventAttendee &att : updated.attendees) {
            if (att.email.compare(selfEmail, Qt::CaseInsensitive) == 0) {
                att.partStat = normStat;
                foundSelf = true;
                break;
            }
        }
    }
    if (!foundSelf && !selfEmail.isEmpty()) {
        EventAttendee selfAtt;
        selfAtt.name = m_account.displayName;
        selfAtt.email = selfEmail;
        selfAtt.partStat = normStat;
        selfAtt.role = "REQ-PARTICIPANT";
        updated.attendees << selfAtt;
    }

    upsertEvent(calendar, updated, std::move(cb));
}
