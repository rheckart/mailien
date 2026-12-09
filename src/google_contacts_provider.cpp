#include "google_contacts_provider.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <algorithm>

namespace {

bool isLoopbackUrl(const QUrl &url) {
    const QString host = url.host().toLower();
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

bool isSafeApiUrl(const QUrl &url) {
    if (!url.isValid())
        return false;
    const QString scheme = url.scheme().toLower();
    return scheme == "https" || (scheme == "http" && isLoopbackUrl(url));
}

bool isRateLimitOrQuotaError(int status, const QJsonObject &obj, const QString &msg) {
    if (status == 429)
        return true;
    if (status == 403 || status == 500 || status == 503) {
        const QJsonObject errObj = obj.value("error").toObject();
        if (errObj.value("status").toString() == "RESOURCE_EXHAUSTED")
            return true;
        const QJsonArray errors = errObj.value("errors").toArray();
        for (const auto &v : errors) {
            const QString reason = v.toObject().value("reason").toString();
            if (reason == "rateLimitExceeded" || reason == "userRateLimitExceeded"
                || reason == "quotaExceeded" || reason == "backendError") {
                return true;
            }
        }
        if (msg.contains("Quota exceeded", Qt::CaseInsensitive)
            || msg.contains("Rate Limit", Qt::CaseInsensitive)
            || msg.contains("Too Many Requests", Qt::CaseInsensitive)
            || msg.contains("Resource has been exhausted", Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

QJsonObject pickPrimaryObject(const QJsonArray &arr) {
    if (arr.isEmpty())
        return {};
    for (const auto &v : arr) {
        const QJsonObject o = v.toObject();
        if (o.value("metadata").toObject().value("primary").toBool(false))
            return o;
    }
    return arr.first().toObject();
}

QString pickPhotoUrl(const QJsonArray &arr) {
    QString fallback;
    for (const auto &v : arr) {
        const QJsonObject o = v.toObject();
        const QString url = o.value("url").toString().trimmed();
        if (url.isEmpty() || o.value("default").toBool(false))
            continue;
        if (o.value("metadata").toObject().value("primary").toBool(false))
            return url;
        if (fallback.isEmpty())
            fallback = url;
    }
    return fallback;
}

QString normalizeResourceName(QString resourceName) {
    resourceName = resourceName.trimmed();
    while (resourceName.startsWith('/'))
        resourceName.remove(0, 1);
    if (!resourceName.isEmpty() && !resourceName.startsWith("people/"))
        resourceName = "people/" + resourceName;
    return resourceName;
}

} // namespace

GoogleContactsProvider::GoogleContactsProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent)
    : ContactsProvider(parent), m_account(account), m_secrets(secrets) {}

void GoogleContactsProvider::setApiBase(const QString &url) {
    QString clean = url.trimmed();
    while (clean.endsWith('/'))
        clean.chop(1);
    if (!clean.isEmpty())
        m_apiBase = clean;
}

QString GoogleContactsProvider::apiBase() const {
    return m_apiBase;
}

bool GoogleContactsProvider::isLoopbackApi() const {
    return isLoopbackUrl(QUrl(apiBase()));
}

void GoogleContactsProvider::withAccessToken(TokenCallback cb) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_accessToken.isEmpty() && now + 60000 < m_tokenExpiresAtMs) {
        cb(true, m_accessToken, {}, false);
        return;
    }

    if (!m_secrets) {
        cb(false, {}, "No credential store available.", true);
        return;
    }

    const QString direct = m_secrets->loadSecret(m_account.id, "gmail_access_token");
    const QString refresh = m_secrets->loadSecret(m_account.id, "gmail_refresh_token");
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

void GoogleContactsProvider::apiRequest(const QString &method, const QString &path,
                                        const QByteArray &body, ApiCallback cb) {
    apiRequestAttempt(method, path, body, 0, false, std::move(cb));
}

void GoogleContactsProvider::apiRequestAttempt(const QString &method, const QString &path,
                                               const QByteArray &body, int attempt,
                                               bool retriedAfter401, ApiCallback cb) {
    const QUrl baseUrl(apiBase());
    if (!isSafeApiUrl(baseUrl)) {
        cb(false, 0, {}, "Google People API base URL must use HTTPS (or loopback HTTP for tests).", false);
        return;
    }

    withAccessToken([this, method, path, body, attempt, retriedAfter401, cb = std::move(cb)](
                        bool ok, const QString &token, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb(false, 0, {}, err, authErr);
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
                [this, reply, method, path, body, attempt, retriedAfter401, cb = std::move(cb)]() mutable {
                    reply->deleteLater();
                    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    const QByteArray retryAfterHdr = reply->rawHeader("Retry-After");
                    const QByteArray raw = reply->readAll();
                    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                    const QString apiMsg = obj.value("error").toObject().value("message").toString();

                    if (isRateLimitOrQuotaError(status, obj, apiMsg)) {
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google People API error HTTP %1").arg(status)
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
                                               [this, method, path, body, attempt, retriedAfter401, cb = std::move(cb)]() mutable {
                                                   apiRequestAttempt(method, path, body, attempt + 1,
                                                                     retriedAfter401, std::move(cb));
                                               });
                            return;
                        }
                        cb(false, status, obj, msg, false);
                        return;
                    }

                    if (status == 401 && !retriedAfter401 && m_secrets
                        && !m_secrets->loadSecret(m_account.id, "gmail_refresh_token").isEmpty()) {
                        m_accessToken.clear();
                        m_tokenExpiresAtMs = 0;
                        apiRequestAttempt(method, path, body, attempt, true, std::move(cb));
                        return;
                    }

                    if (status == 401 || status == 403) {
                        m_accessToken.clear();
                        m_tokenExpiresAtMs = 0;
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google Contacts authorization rejected (HTTP %1).").arg(status)
                                                : apiMsg;
                        cb(false, status, obj, msg, true);
                        return;
                    }

                    if (status >= 400) {
                        const QString msg = apiMsg.isEmpty()
                                                ? QString("Google People API error HTTP %1").arg(status)
                                                : apiMsg;
                        cb(false, status, obj, msg, false);
                        return;
                    }

                    if (reply->error() != QNetworkReply::NoError) {
                        cb(false, status, obj, reply->errorString(), false);
                        return;
                    }

                    cb(true, status, obj, {}, false);
                });
    });
}

void GoogleContactsProvider::syncAddressBooks(
    std::function<void(bool ok, const QList<AddressBookRecord> &books,
                       const QString &error, bool authError)> cb) {
    AddressBookRecord book;
    book.accountId = m_account.id;
    book.remoteId = "google-contacts";
    book.id = QString("%1::ab::%2").arg(m_account.id, book.remoteId);
    book.name = "Google Contacts";
    book.readOnly = false;
    book.isDefault = true;
    cb(true, {book}, {}, false);
}

void GoogleContactsProvider::syncContacts(
    const AddressBookRecord &book,
    std::function<void(bool ok, const QList<ContactRecord> &contacts,
                       const QString &error, bool authError)> cb) {
    fetchConnectionsPage(book, {}, {}, {}, 500, std::move(cb));
}

void GoogleContactsProvider::fetchConnectionsPage(
    const AddressBookRecord &book, const QString &pageToken,
    QList<ContactRecord> accumulated, QSet<QString> seenTokens, int pagesLeft,
    std::function<void(bool ok, const QList<ContactRecord> &contacts,
                       const QString &error, bool authError)> cb) {
    QString path = "/people/me/connections?personFields=names,emailAddresses,phoneNumbers,organizations,biographies,birthdays,photos&pageSize=200";
    if (!pageToken.isEmpty())
        path += "&pageToken=" + QString::fromLatin1(QUrl::toPercentEncoding(pageToken));

    const QString bookId = book.id.isEmpty()
                               ? QString("%1::ab::google-contacts").arg(m_account.id)
                               : book.id;

    apiRequest("GET", path, {},
               [this, book, bookId, accumulated = std::move(accumulated),
                seenTokens = std::move(seenTokens), pagesLeft, cb = std::move(cb)](
                   bool ok, int, const QJsonObject &obj, const QString &err, bool authErr) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   const QJsonArray conns = obj.value("connections").toArray();
                   for (const auto &cv : conns)
                       accumulated.append(personJsonToRecord(cv.toObject(), bookId));

                   const QString nextToken = obj.value("nextPageToken").toString().trimmed();
                   if (!nextToken.isEmpty() && !seenTokens.contains(nextToken) && pagesLeft > 1) {
                       seenTokens.insert(nextToken);
                       fetchConnectionsPage(book, nextToken, std::move(accumulated),
                                            std::move(seenTokens), pagesLeft - 1, std::move(cb));
                       return;
                   }
                   cb(true, accumulated, {}, false);
               });
}

ContactRecord GoogleContactsProvider::personJsonToRecord(const QJsonObject &obj, const QString &bookId) const {
    ContactRecord c;
    c.accountId = m_account.id;
    c.addressBookId = bookId;
    c.remoteId = obj.value("resourceName").toString().trimmed();
    c.etag = obj.value("etag").toString();
    c.uid = c.remoteId;
    if (!c.remoteId.isEmpty())
        c.id = QString("%1::c::%2").arg(m_account.id, c.remoteId);

    const QJsonObject nameObj = pickPrimaryObject(obj.value("names").toArray());
    if (!nameObj.isEmpty()) {
        c.displayName = nameObj.value("displayName").toString().trimmed();
        c.givenName = nameObj.value("givenName").toString().trimmed();
        c.familyName = nameObj.value("familyName").toString().trimmed();
        if (c.displayName.isEmpty())
            c.displayName = (c.givenName + " " + c.familyName).trimmed();
    }

    for (const auto &ev : obj.value("emailAddresses").toArray()) {
        const QJsonObject eo = ev.toObject();
        const QString val = eo.value("value").toString().trimmed();
        if (val.isEmpty())
            continue;
        ContactField f;
        f.value = val;
        f.label = eo.value("type").toString().trimmed().toLower();
        if (f.label.isEmpty())
            f.label = eo.value("formattedType").toString().trimmed().toLower();
        f.isPrimary = eo.value("metadata").toObject().value("primary").toBool(false);
        c.emails.append(f);
    }

    for (const auto &pv : obj.value("phoneNumbers").toArray()) {
        const QJsonObject po = pv.toObject();
        const QString val = po.value("value").toString().trimmed();
        if (val.isEmpty())
            continue;
        ContactField f;
        f.value = val;
        f.label = po.value("type").toString().trimmed().toLower();
        if (f.label.isEmpty())
            f.label = po.value("formattedType").toString().trimmed().toLower();
        f.isPrimary = po.value("metadata").toObject().value("primary").toBool(false);
        c.phones.append(f);
    }

    const QJsonObject orgObj = pickPrimaryObject(obj.value("organizations").toArray());
    if (!orgObj.isEmpty()) {
        c.organization = orgObj.value("name").toString().trimmed();
        c.title = orgObj.value("title").toString().trimmed();
    }

    const QJsonObject bioObj = pickPrimaryObject(obj.value("biographies").toArray());
    if (!bioObj.isEmpty())
        c.notes = bioObj.value("value").toString();

    const QJsonObject bdayObj = pickPrimaryObject(obj.value("birthdays").toArray());
    if (!bdayObj.isEmpty()) {
        const QJsonObject d = bdayObj.value("date").toObject();
        const int year = d.value("year").toInt();
        const int month = d.value("month").toInt();
        const int day = d.value("day").toInt();
        if (month > 0 && day > 0) {
            if (year > 0) {
                c.birthday = QString("%1-%2-%3")
                                 .arg(year, 4, 10, QChar('0'))
                                 .arg(month, 2, 10, QChar('0'))
                                 .arg(day, 2, 10, QChar('0'));
            } else {
                c.birthday = QString("--%1-%2")
                                 .arg(month, 2, 10, QChar('0'))
                                 .arg(day, 2, 10, QChar('0'));
            }
        } else {
            c.birthday = bdayObj.value("text").toString().trimmed();
        }
    }

    c.photoDataUri = pickPhotoUrl(obj.value("photos").toArray());
    c.updatedAt = QDateTime::currentMSecsSinceEpoch();
    return c;
}

QJsonObject GoogleContactsProvider::recordToPersonJson(const ContactRecord &contact, bool isUpdate) const {
    QJsonObject person;
    if (isUpdate && !contact.etag.trimmed().isEmpty())
        person.insert("etag", contact.etag.trimmed());

    QJsonObject nameObj;
    if (!contact.givenName.trimmed().isEmpty())
        nameObj.insert("givenName", contact.givenName.trimmed());
    if (!contact.familyName.trimmed().isEmpty())
        nameObj.insert("familyName", contact.familyName.trimmed());
    if (!contact.displayName.trimmed().isEmpty()) {
        nameObj.insert("displayName", contact.displayName.trimmed());
        if (contact.givenName.trimmed().isEmpty() && contact.familyName.trimmed().isEmpty())
            nameObj.insert("unstructuredName", contact.displayName.trimmed());
    }
    if (!nameObj.isEmpty())
        person.insert("names", QJsonArray{nameObj});
    else if (isUpdate)
        person.insert("names", QJsonArray{});

    QJsonArray emailArr;
    for (const auto &f : contact.emails) {
        const QString val = f.value.trimmed();
        if (val.isEmpty())
            continue;
        QJsonObject eo;
        eo.insert("value", val);
        if (!f.label.trimmed().isEmpty())
            eo.insert("type", f.label.trimmed().toLower());
        emailArr.append(eo);
    }
    person.insert("emailAddresses", emailArr);

    QJsonArray phoneArr;
    for (const auto &f : contact.phones) {
        const QString val = f.value.trimmed();
        if (val.isEmpty())
            continue;
        QJsonObject po;
        po.insert("value", val);
        if (!f.label.trimmed().isEmpty())
            po.insert("type", f.label.trimmed().toLower());
        phoneArr.append(po);
    }
    person.insert("phoneNumbers", phoneArr);

    if (!contact.organization.trimmed().isEmpty() || !contact.title.trimmed().isEmpty()) {
        QJsonObject orgObj;
        if (!contact.organization.trimmed().isEmpty())
            orgObj.insert("name", contact.organization.trimmed());
        if (!contact.title.trimmed().isEmpty())
            orgObj.insert("title", contact.title.trimmed());
        person.insert("organizations", QJsonArray{orgObj});
    } else if (isUpdate) {
        person.insert("organizations", QJsonArray{});
    }

    if (!contact.notes.isEmpty()) {
        person.insert("biographies", QJsonArray{QJsonObject{
                                         {"value", contact.notes},
                                         {"contentType", "TEXT_PLAIN"},
                                     }});
    } else if (isUpdate) {
        person.insert("biographies", QJsonArray{});
    }

    const QString bday = contact.birthday.trimmed();
    if (!bday.isEmpty()) {
        static const QRegularExpression fullRe("^(\\d{4})-?(\\d{2})-?(\\d{2})$");
        static const QRegularExpression yearlessRe("^--(\\d{2})-?(\\d{2})$");
        if (const auto m = fullRe.match(bday); m.hasMatch()) {
            person.insert("birthdays", QJsonArray{QJsonObject{
                                           {"date", QJsonObject{
                                                        {"year", m.captured(1).toInt()},
                                                        {"month", m.captured(2).toInt()},
                                                        {"day", m.captured(3).toInt()},
                                                    }},
                                       }});
        } else if (const auto m = yearlessRe.match(bday); m.hasMatch()) {
            person.insert("birthdays", QJsonArray{QJsonObject{
                                           {"date", QJsonObject{
                                                        {"month", m.captured(1).toInt()},
                                                        {"day", m.captured(2).toInt()},
                                                    }},
                                       }});
        } else {
            person.insert("birthdays", QJsonArray{QJsonObject{{"text", bday}}});
        }
    } else if (isUpdate) {
        person.insert("birthdays", QJsonArray{});
    }

    return person;
}

void GoogleContactsProvider::upsertContact(
    const AddressBookRecord &book, const ContactRecord &contact,
    std::function<void(bool ok, const ContactRecord &saved,
                       const QString &error, bool authError)> cb) {
    const QString resName = normalizeResourceName(contact.remoteId);
    const bool isUpdate = !resName.isEmpty();

    const QString method = isUpdate ? QString("PATCH") : QString("POST");
    const QString path = isUpdate
                             ? QString("/%1:updateContact?updatePersonFields=names,emailAddresses,phoneNumbers,organizations,biographies,birthdays")
                                   .arg(resName)
                             : QString("/people:createContact");

    const QJsonObject payload = recordToPersonJson(contact, isUpdate);
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    const QString bookId = !contact.addressBookId.isEmpty()
                               ? contact.addressBookId
                               : (book.id.isEmpty() ? QString("%1::ab::google-contacts").arg(m_account.id) : book.id);

    apiRequest(method, path, body,
               [this, contact, bookId, cb = std::move(cb)](
                   bool ok, int, const QJsonObject &obj, const QString &err, bool authErr) mutable {
                   if (!ok) {
                       cb(false, {}, err, authErr);
                       return;
                   }
                   ContactRecord saved = personJsonToRecord(obj, bookId);
                   if (saved.remoteId.isEmpty())
                       saved.remoteId = normalizeResourceName(contact.remoteId);
                   if (saved.uid.isEmpty())
                       saved.uid = !saved.remoteId.isEmpty() ? saved.remoteId : contact.uid;
                   if (saved.id.isEmpty() && !saved.remoteId.isEmpty())
                       saved.id = QString("%1::c::%2").arg(m_account.id, saved.remoteId);
                   if (saved.displayName.isEmpty())
                       saved.displayName = contact.displayName;
                   if (saved.givenName.isEmpty())
                       saved.givenName = contact.givenName;
                   if (saved.familyName.isEmpty())
                       saved.familyName = contact.familyName;
                   if (saved.emails.isEmpty())
                       saved.emails = contact.emails;
                   if (saved.phones.isEmpty())
                       saved.phones = contact.phones;
                   if (saved.organization.isEmpty())
                       saved.organization = contact.organization;
                   if (saved.title.isEmpty())
                       saved.title = contact.title;
                   if (saved.birthday.isEmpty())
                       saved.birthday = contact.birthday;
                   if (saved.notes.isEmpty())
                       saved.notes = contact.notes;
                   if (saved.photoDataUri.isEmpty())
                       saved.photoDataUri = contact.photoDataUri;
                   cb(true, saved, {}, false);
               });
}

void GoogleContactsProvider::deleteContact(
    const AddressBookRecord &, const ContactRecord &contact,
    std::function<void(bool ok, const QString &error, bool authError)> cb) {
    const QString resName = normalizeResourceName(contact.remoteId);
    if (resName.isEmpty()) {
        cb(false, "Cannot delete Google contact without resourceName.", false);
        return;
    }
    const QString path = QString("/%1:deleteContact").arg(resName);
    apiRequest("DELETE", path, {},
               [cb = std::move(cb)](bool ok, int, const QJsonObject &, const QString &err, bool authErr) mutable {
                   cb(ok, err, authErr);
               });
}
