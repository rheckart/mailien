#include "carddav_provider.h"
#include "vcard_codec.h"

#include <QDateTime>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUuid>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

namespace {

const char *kDavNs = "DAV:";
const char *kCardDavNs = "urn:ietf:params:xml:ns:carddav";
const char *kCalServerNs = "http://calendarserver.org/ns/";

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

bool isRedirectStatus(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

QByteArray buildPropfindPrincipalAndHomeXml() {
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument("1.0");
    w.writeNamespace(kDavNs, "d");
    w.writeNamespace(kCardDavNs, "card");
    w.writeStartElement(kDavNs, "propfind");
    w.writeStartElement(kDavNs, "prop");
    w.writeEmptyElement(kDavNs, "current-user-principal");
    w.writeEmptyElement(kCardDavNs, "addressbook-home-set");
    w.writeEndElement();
    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

QByteArray buildPropfindHomeSetXml() {
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument("1.0");
    w.writeNamespace(kDavNs, "d");
    w.writeNamespace(kCardDavNs, "card");
    w.writeStartElement(kDavNs, "propfind");
    w.writeStartElement(kDavNs, "prop");
    w.writeEmptyElement(kCardDavNs, "addressbook-home-set");
    w.writeEndElement();
    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

QByteArray buildPropfindAddressBooksXml() {
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument("1.0");
    w.writeNamespace(kDavNs, "d");
    w.writeNamespace(kCardDavNs, "card");
    w.writeNamespace(kCalServerNs, "cs");
    w.writeStartElement(kDavNs, "propfind");
    w.writeStartElement(kDavNs, "prop");
    w.writeEmptyElement(kDavNs, "resourcetype");
    w.writeEmptyElement(kDavNs, "displayname");
    w.writeEmptyElement(kCalServerNs, "getctag");
    w.writeEndElement();
    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

QByteArray buildReportAddressBookQueryXml() {
    QByteArray out;
    QXmlStreamWriter w(&out);
    w.writeStartDocument("1.0");
    w.writeNamespace(kDavNs, "d");
    w.writeNamespace(kCardDavNs, "card");
    w.writeStartElement(kCardDavNs, "addressbook-query");
    w.writeStartElement(kDavNs, "prop");
    w.writeEmptyElement(kDavNs, "getetag");
    w.writeEmptyElement(kCardDavNs, "address-data");
    w.writeEndElement();
    w.writeEmptyElement(kCardDavNs, "filter");
    w.writeEndElement();
    w.writeEndDocument();
    return out;
}

struct DavResponseItem {
    QString href;
    QString currentUserPrincipalHref;
    QString addressBookHomeSetHref;
    QString displayName;
    QString getctag;
    QString getetag;
    QString addressData;
    bool isAddressBook = false;
};

QString readHrefChild(QXmlStreamReader &r) {
    QString href;
    while (r.readNextStartElement()) {
        if (r.name() == QStringLiteral("href"))
            href = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        else
            r.skipCurrentElement();
    }
    return href;
}

bool readResourceType(QXmlStreamReader &r) {
    bool isAb = false;
    while (r.readNextStartElement()) {
        if (r.name() == QStringLiteral("addressbook"))
            isAb = true;
        r.skipCurrentElement();
    }
    return isAb;
}

void readPropElement(QXmlStreamReader &r, DavResponseItem &item) {
    while (r.readNextStartElement()) {
        const auto name = r.name();
        if (name == QStringLiteral("current-user-principal")) {
            item.currentUserPrincipalHref = readHrefChild(r);
        } else if (name == QStringLiteral("addressbook-home-set")) {
            item.addressBookHomeSetHref = readHrefChild(r);
        } else if (name == QStringLiteral("resourcetype")) {
            if (readResourceType(r))
                item.isAddressBook = true;
        } else if (name == QStringLiteral("displayname")) {
            item.displayName = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        } else if (name == QStringLiteral("getctag")) {
            item.getctag = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        } else if (name == QStringLiteral("getetag")) {
            item.getetag = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        } else if (name == QStringLiteral("address-data")) {
            item.addressData = r.readElementText(QXmlStreamReader::IncludeChildElements);
        } else {
            r.skipCurrentElement();
        }
    }
}

void readPropstatElement(QXmlStreamReader &r, DavResponseItem &target) {
    DavResponseItem tmp;
    QString statusText;
    while (r.readNextStartElement()) {
        const auto name = r.name();
        if (name == QStringLiteral("prop"))
            readPropElement(r, tmp);
        else if (name == QStringLiteral("status"))
            statusText = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        else
            r.skipCurrentElement();
    }
    const bool okStatus = statusText.isEmpty() || statusText.contains(" 200 ")
                          || statusText.endsWith(" 200") || statusText.startsWith("200");
    if (!okStatus)
        return;

    if (!tmp.currentUserPrincipalHref.isEmpty())
        target.currentUserPrincipalHref = tmp.currentUserPrincipalHref;
    if (!tmp.addressBookHomeSetHref.isEmpty())
        target.addressBookHomeSetHref = tmp.addressBookHomeSetHref;
    if (!tmp.displayName.isEmpty())
        target.displayName = tmp.displayName;
    if (!tmp.getctag.isEmpty())
        target.getctag = tmp.getctag;
    if (!tmp.getetag.isEmpty())
        target.getetag = tmp.getetag;
    if (!tmp.addressData.isEmpty())
        target.addressData = tmp.addressData;
    if (tmp.isAddressBook)
        target.isAddressBook = true;
}

DavResponseItem readResponseElement(QXmlStreamReader &r) {
    DavResponseItem item;
    while (r.readNextStartElement()) {
        const auto name = r.name();
        if (name == QStringLiteral("href"))
            item.href = r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        else if (name == QStringLiteral("propstat"))
            readPropstatElement(r, item);
        else
            r.skipCurrentElement();
    }
    return item;
}

QList<DavResponseItem> parseMultiStatusXml(const QByteArray &xml) {
    QList<DavResponseItem> items;
    QXmlStreamReader r(xml);
    while (r.readNextStartElement()) {
        if (r.name() == QStringLiteral("multistatus")) {
            while (r.readNextStartElement()) {
                if (r.name() == QStringLiteral("response"))
                    items.append(readResponseElement(r));
                else
                    r.skipCurrentElement();
            }
        } else if (r.name() == QStringLiteral("response")) {
            items.append(readResponseElement(r));
        } else {
            r.skipCurrentElement();
        }
    }
    return items;
}

QString sanitizeUidForFilename(QString uid) {
    uid = uid.trimmed();
    if (uid.startsWith("urn:uuid:", Qt::CaseInsensitive))
        uid = uid.mid(9);
    QString out;
    out.reserve(uid.size());
    for (QChar ch : uid) {
        if (ch.isLetterOrNumber() || ch == '.' || ch == '_' || ch == '-')
            out.append(ch);
        else
            out.append('_');
    }
    if (out.isEmpty())
        out = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return out;
}

QString fallbackNameFromUrl(const QUrl &url) {
    const QStringList segs = url.path().split('/', Qt::SkipEmptyParts);
    return segs.isEmpty() ? QString("Contacts") : segs.last();
}

} // namespace

CardDavProvider::CardDavProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent)
    : ContactsProvider(parent), m_account(account), m_secrets(secrets) {}

void CardDavProvider::setBaseUrl(const QString &url) {
    m_account.carddavUrl = url.trimmed();
    m_homeSetUrl = QUrl();
}

void CardDavProvider::setAuthUsernames(const QStringList &usernames) {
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
    if (activeAuthUsername() != prevActive)
        m_homeSetUrl = QUrl();
}

QString CardDavProvider::activeAuthUsername() const {
    if (m_authUsernameIndex >= 0 && m_authUsernameIndex < m_authUsernames.size())
        return m_authUsernames[m_authUsernameIndex];
    return m_account.email.trimmed();
}

QUrl CardDavProvider::baseUrl() const {
    QString raw = m_account.carddavUrl.trimmed();
    if (raw.isEmpty())
        raw = "https://carddav.fastmail.com";
    return QUrl(raw);
}

QByteArray CardDavProvider::authHeaderValue() const {
    const QString user = activeAuthUsername();
    if (!m_secrets || user.isEmpty())
        return {};
    const QString appPw = m_secrets->loadSecret(m_account.id, "fastmail_app_password").trimmed();
    if (appPw.isEmpty())
        return {};
    const QByteArray creds = (user + ":" + appPw).toUtf8().toBase64();
    return "Basic " + creds;
}

void CardDavProvider::sendDavRequest(const QUrl &url, const QByteArray &method, const QByteArray &depth,
                                     const QByteArray &body, const QByteArray &contentType,
                                     const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                     int redirectsLeft, DavCallback cb) {
    const int retries = qMax(0, static_cast<int>(m_authUsernames.size()) - 1);
    sendDavRequestWithAuthRetry(url, method, depth, body, contentType, extraHeaders,
                                redirectsLeft, retries, std::move(cb));
}

void CardDavProvider::sendDavRequestWithAuthRetry(const QUrl &url, const QByteArray &method, const QByteArray &depth,
                                                  const QByteArray &body, const QByteArray &contentType,
                                                  const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                                  int redirectsLeft, int authRetriesLeft, DavCallback cb) {
    if (!isSafeEndpointUrl(url)) {
        cb(false, 0, url, {}, {}, {}, "CardDAV URL must use HTTPS (or loopback HTTP for tests).", false);
        return;
    }
    const QByteArray auth = authHeaderValue();
    if (auth.isEmpty()) {
        cb(false, 0, url, {}, {}, {}, "Missing Fastmail app password for CardDAV.", true);
        return;
    }
    const int usedAuthIdx = m_authUsernameIndex;

    QNetworkRequest req(url);
    req.setRawHeader("Authorization", auth);
    if (!depth.isEmpty())
        req.setRawHeader("Depth", depth);
    if (!contentType.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
    for (const auto &hdr : extraHeaders)
        req.setRawHeader(hdr.first, hdr.second);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setTransferTimeout(45000);

    QNetworkReply *reply = m_nam.sendCustomRequest(req, method, body);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, url, method, depth, body, contentType, extraHeaders,
             redirectsLeft, authRetriesLeft, usedAuthIdx, cb = std::move(cb)]() mutable {
                reply->deleteLater();
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (isRedirectStatus(status)) {
                    QUrl rawTarget = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                    if (!rawTarget.isValid())
                        rawTarget = QUrl(QString::fromUtf8(reply->rawHeader("Location")));
                    const QUrl target = url.resolved(rawTarget);
                    if (redirectsLeft > 0 && isSafeEndpointUrl(target)) {
                        sendDavRequestWithAuthRetry(target, method, depth, body, contentType, extraHeaders,
                                                    redirectsLeft - 1, authRetriesLeft, std::move(cb));
                        return;
                    }
                    cb(false, status, url, {}, {}, {}, "CardDAV redirected to an unsafe or invalid URL.", false);
                    return;
                }

                const QByteArray respBody = reply->readAll();
                const QString etag = QString::fromUtf8(reply->rawHeader("ETag")).trimmed();
                const QString location = QString::fromUtf8(reply->rawHeader("Location")).trimmed();

                if (status == 401 && authRetriesLeft > 0) {
                    bool canRetry = false;
                    if (m_authUsernameIndex == usedAuthIdx && m_authUsernameIndex + 1 < m_authUsernames.size()) {
                        ++m_authUsernameIndex;
                        m_homeSetUrl = QUrl();
                        canRetry = true;
                    } else if (usedAuthIdx < m_authUsernameIndex) {
                        canRetry = true;
                    }
                    if (canRetry) {
                        sendDavRequestWithAuthRetry(url, method, depth, body, contentType, extraHeaders,
                                                    redirectsLeft, authRetriesLeft - 1, std::move(cb));
                        return;
                    }
                }

                if (status == 401 || status == 403) {
                    m_homeSetUrl = QUrl();
                    cb(false, status, url, respBody, etag, location,
                       QString("CardDAV authentication failed (HTTP %1).").arg(status), true);
                    return;
                }
                if (status >= 400) {
                    cb(false, status, url, respBody, etag, location,
                       QString("CardDAV request failed (HTTP %1).").arg(status), false);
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

void CardDavProvider::ensureHomeSet(HomeSetCallback cb) {
    if (m_homeSetUrl.isValid() && isSafeEndpointUrl(m_homeSetUrl)) {
        cb(true, m_homeSetUrl, {}, false);
        return;
    }

    m_pendingDiscoveryCbs.append(std::move(cb));
    if (m_discoveringHomeSet)
        return;
    m_discoveringHomeSet = true;

    const QUrl root = baseUrl();
    if (!isSafeEndpointUrl(root)) {
        finishHomeSetDiscovery(false, {}, "CardDAV URL must use HTTPS (or loopback HTTP for tests).", false);
        return;
    }

    const QString path = root.path();
    const bool isRootOnly = (path.isEmpty() || path == "/");
    const QUrl startUrl = isRootOnly ? root.resolved(QUrl("/.well-known/carddav")) : root;
    discoverFromUrl(startUrl, isRootOnly, [this](bool ok, const QUrl &homeSetUrl, const QString &err, bool authErr) {
        finishHomeSetDiscovery(ok, homeSetUrl, err, authErr);
    });
}

void CardDavProvider::finishHomeSetDiscovery(bool ok, const QUrl &homeSetUrl, const QString &error, bool authError) {
    m_discoveringHomeSet = false;
    if (ok)
        m_homeSetUrl = homeSetUrl;
    QList<HomeSetCallback> cbs;
    cbs.swap(m_pendingDiscoveryCbs);
    for (auto &cb : cbs)
        cb(ok, homeSetUrl, error, authError);
}

void CardDavProvider::discoverFromUrl(const QUrl &url, bool allowRootFallback, HomeSetCallback cb) {
    sendDavRequest(
        url, "PROPFIND", "0", buildPropfindPrincipalAndHomeXml(), "application/xml; charset=utf-8", {}, 5,
        [this, url, allowRootFallback, cb = std::move(cb)](
            bool ok, int status, const QUrl &finalUrl, const QByteArray &body,
            const QString &, const QString &, const QString &err, bool authErr) mutable {
            if (!ok) {
                if (!authErr && allowRootFallback && (status == 404 || status == 405)) {
                    discoverFromUrl(baseUrl().resolved(QUrl("/")), false, std::move(cb));
                    return;
                }
                cb(false, {}, err, authErr);
                return;
            }

            const QList<DavResponseItem> items = parseMultiStatusXml(body);
            for (const auto &item : items) {
                if (!item.addressBookHomeSetHref.isEmpty()) {
                    const QUrl homeUrl = finalUrl.resolved(QUrl(item.addressBookHomeSetHref));
                    if (!isSafeEndpointUrl(homeUrl)) {
                        cb(false, {}, "CardDAV addressbook-home-set URL is unsafe.", false);
                        return;
                    }
                    cb(true, homeUrl, {}, false);
                    return;
                }
            }
            for (const auto &item : items) {
                if (!item.currentUserPrincipalHref.isEmpty()) {
                    const QUrl principalUrl = finalUrl.resolved(QUrl(item.currentUserPrincipalHref));
                    if (!isSafeEndpointUrl(principalUrl)) {
                        cb(false, {}, "CardDAV principal URL is unsafe.", false);
                        return;
                    }
                    fetchHomeSetFromPrincipal(principalUrl, std::move(cb));
                    return;
                }
            }
            cb(false, {}, "CardDAV discovery did not return current-user-principal or addressbook-home-set.", false);
        });
}

void CardDavProvider::fetchHomeSetFromPrincipal(const QUrl &principalUrl, HomeSetCallback cb) {
    sendDavRequest(
        principalUrl, "PROPFIND", "0", buildPropfindHomeSetXml(), "application/xml; charset=utf-8", {}, 5,
        [cb = std::move(cb)](bool ok, int, const QUrl &finalUrl, const QByteArray &body,
                             const QString &, const QString &, const QString &err, bool authErr) mutable {
            if (!ok) {
                cb(false, {}, err, authErr);
                return;
            }
            const QList<DavResponseItem> items = parseMultiStatusXml(body);
            for (const auto &item : items) {
                if (!item.addressBookHomeSetHref.isEmpty()) {
                    const QUrl homeUrl = finalUrl.resolved(QUrl(item.addressBookHomeSetHref));
                    if (!isSafeEndpointUrl(homeUrl)) {
                        cb(false, {}, "CardDAV addressbook-home-set URL is unsafe.", false);
                        return;
                    }
                    cb(true, homeUrl, {}, false);
                    return;
                }
            }
            cb(false, {}, "CardDAV principal response missing addressbook-home-set.", false);
        });
}

QUrl CardDavProvider::resolveBookUrl(const AddressBookRecord &book) const {
    const QUrl raw(book.remoteId.trimmed());
    if (!raw.isValid())
        return {};
    if (!raw.isRelative())
        return raw;
    const QUrl anchor = m_homeSetUrl.isValid() ? m_homeSetUrl : baseUrl();
    return anchor.resolved(raw);
}

QUrl CardDavProvider::resolveContactUrl(const AddressBookRecord &book, const ContactRecord &contact,
                                        const QString &uidForCreate) const {
    const QUrl bookUrl = resolveBookUrl(book);
    if (!contact.remoteId.trimmed().isEmpty()) {
        const QUrl raw(contact.remoteId.trimmed());
        return raw.isRelative() ? bookUrl.resolved(raw) : raw;
    }
    QUrl dirUrl = bookUrl;
    QString path = dirUrl.path();
    if (!path.endsWith('/')) {
        path += '/';
        dirUrl.setPath(path);
    }
    const QString file = sanitizeUidForFilename(uidForCreate) + ".vcf";
    return dirUrl.resolved(QUrl(file));
}

void CardDavProvider::syncAddressBooks(
    std::function<void(bool ok, const QList<AddressBookRecord> &books,
                       const QString &error, bool authError)> cb) {
    ensureHomeSet([this, cb = std::move(cb)](bool ok, const QUrl &homeSetUrl,
                                            const QString &err, bool authErr) mutable {
        if (!ok) {
            cb(false, {}, err, authErr);
            return;
        }
        sendDavRequest(
            homeSetUrl, "PROPFIND", "1", buildPropfindAddressBooksXml(),
            "application/xml; charset=utf-8", {}, 5,
            [this, cb = std::move(cb)](bool okP, int, const QUrl &finalUrl, const QByteArray &body,
                                       const QString &, const QString &, const QString &errP, bool authErrP) mutable {
                if (!okP) {
                    cb(false, {}, errP, authErrP);
                    return;
                }
                const QList<DavResponseItem> items = parseMultiStatusXml(body);
                QList<AddressBookRecord> books;
                int defaultIdx = -1;
                for (const auto &item : items) {
                    if (!item.isAddressBook || item.href.isEmpty())
                        continue;
                    const QUrl bookUrl = finalUrl.resolved(QUrl(item.href));
                    if (!isSafeEndpointUrl(bookUrl))
                        continue;

                    AddressBookRecord ab;
                    ab.accountId = m_account.id;
                    ab.remoteId = bookUrl.toString();
                    ab.id = QString("%1::ab::%2").arg(m_account.id, ab.remoteId);
                    ab.name = item.displayName.isEmpty() ? fallbackNameFromUrl(bookUrl) : item.displayName;
                    ab.ctag = item.getctag;
                    ab.readOnly = false;
                    if (defaultIdx < 0
                        && (ab.name.compare("Default", Qt::CaseInsensitive) == 0
                            || ab.name.compare("Contacts", Qt::CaseInsensitive) == 0
                            || ab.remoteId.contains("default", Qt::CaseInsensitive))) {
                        defaultIdx = books.size();
                    }
                    books.append(ab);
                }
                if (!books.isEmpty()) {
                    const int idx = defaultIdx >= 0 ? defaultIdx : 0;
                    books[idx].isDefault = true;
                }
                cb(true, books, {}, false);
            });
    });
}

void CardDavProvider::syncContacts(
    const AddressBookRecord &book,
    std::function<void(bool ok, const QList<ContactRecord> &contacts,
                       const QString &error, bool authError)> cb) {
    const QUrl bookUrl = resolveBookUrl(book);
    if (!isSafeEndpointUrl(bookUrl)) {
        cb(false, {}, "Invalid or unsafe CardDAV address book URL.", false);
        return;
    }

    sendDavRequest(
        bookUrl, "REPORT", "1", buildReportAddressBookQueryXml(),
        "application/xml; charset=utf-8", {}, 5,
        [this, book, cb = std::move(cb)](bool ok, int, const QUrl &finalUrl, const QByteArray &body,
                                         const QString &, const QString &, const QString &err, bool authErr) mutable {
            if (!ok) {
                cb(false, {}, err, authErr);
                return;
            }
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            const QList<DavResponseItem> items = parseMultiStatusXml(body);
            QList<ContactRecord> contacts;
            for (const auto &item : items) {
                if (item.addressData.trimmed().isEmpty())
                    continue;
                ContactRecord c = VCardCodec::parseVcard(item.addressData.toUtf8());
                const QUrl itemUrl = item.href.isEmpty() ? QUrl() : finalUrl.resolved(QUrl(item.href));
                c.accountId = m_account.id;
                c.addressBookId = book.id;
                c.remoteId = itemUrl.isValid() ? itemUrl.toString() : item.href;
                if (c.uid.isEmpty() && itemUrl.isValid()) {
                    QString seg = fallbackNameFromUrl(itemUrl);
                    if (seg.endsWith(".vcf", Qt::CaseInsensitive))
                        seg.chop(4);
                    c.uid = seg;
                }
                const QString idKey = !c.remoteId.isEmpty() ? c.remoteId : c.uid;
                c.id = QString("%1::c::%2").arg(m_account.id, idKey);
                c.etag = item.getetag;
                c.rawVcard = item.addressData;
                c.updatedAt = now;
                contacts.append(c);
            }
            cb(true, contacts, {}, false);
        });
}

void CardDavProvider::upsertContact(
    const AddressBookRecord &book, const ContactRecord &contact,
    std::function<void(bool ok, const ContactRecord &saved,
                       const QString &error, bool authError)> cb) {
    ContactRecord toSave = contact;
    toSave.accountId = m_account.id;
    if (toSave.addressBookId.isEmpty())
        toSave.addressBookId = book.id;
    if (toSave.uid.trimmed().isEmpty())
        toSave.uid = QUuid::createUuid().toString(QUuid::WithoutBraces);

    const bool isUpdate = !contact.remoteId.trimmed().isEmpty();
    const QUrl targetUrl = resolveContactUrl(book, contact, toSave.uid);
    if (!isSafeEndpointUrl(targetUrl)) {
        cb(false, {}, "Invalid or unsafe CardDAV contact URL.", false);
        return;
    }

    const QByteArray vcardBytes = VCardCodec::serializeVcard(toSave);
    toSave.rawVcard = QString::fromUtf8(vcardBytes);
    toSave.updatedAt = QDateTime::currentMSecsSinceEpoch();

    QList<QPair<QByteArray, QByteArray>> headers;
    if (isUpdate && !contact.etag.trimmed().isEmpty())
        headers.append({"If-Match", contact.etag.trimmed().toUtf8()});

    sendDavRequest(
        targetUrl, "PUT", {}, vcardBytes, "text/vcard; charset=utf-8", headers, 5,
        [this, toSave, cb = std::move(cb)](bool ok, int, const QUrl &finalUrl, const QByteArray &,
                                           const QString &etag, const QString &location,
                                           const QString &err, bool authErr) mutable {
            if (!ok) {
                cb(false, {}, err, authErr);
                return;
            }
            const QUrl savedUrl = location.isEmpty() ? finalUrl : finalUrl.resolved(QUrl(location));
            toSave.remoteId = savedUrl.toString();
            if (!etag.isEmpty())
                toSave.etag = etag;
            if (toSave.id.isEmpty())
                toSave.id = QString("%1::c::%2").arg(m_account.id, toSave.remoteId);
            cb(true, toSave, {}, false);
        });
}

void CardDavProvider::deleteContact(
    const AddressBookRecord &book, const ContactRecord &contact,
    std::function<void(bool ok, const QString &error, bool authError)> cb) {
    if (contact.remoteId.trimmed().isEmpty()) {
        cb(false, "Cannot delete CardDAV contact without remoteId.", false);
        return;
    }
    const QUrl targetUrl = resolveContactUrl(book, contact, contact.uid);
    if (!isSafeEndpointUrl(targetUrl)) {
        cb(false, "Invalid or unsafe CardDAV contact URL.", false);
        return;
    }

    sendDavRequest(
        targetUrl, "DELETE", {}, {}, {}, {}, 5,
        [cb = std::move(cb)](bool ok, int, const QUrl &, const QByteArray &,
                             const QString &, const QString &, const QString &err, bool authErr) mutable {
            cb(ok, err, authErr);
        });
}
