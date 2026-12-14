#include "jmap_provider.h"
#include "html_sanitizer.h"
#include "mime_codec.h"
#include "otp_detector.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMimeDatabase>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <algorithm>
#include <memory>

namespace {

const char *kCoreCap = "urn:ietf:params:jmap:core";
const char *kMailCap = "urn:ietf:params:jmap:mail";
const char *kSubmissionCap = "urn:ietf:params:jmap:submission";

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

QString resolveUriTemplate(const QUrl &base, const QString &rawTemplate) {
    const QString trimmed = rawTemplate.trimmed();
    if (trimmed.isEmpty())
        return {};
    // QUrl percent-encodes '{' and '}' into %7B / %7D, which breaks RFC 6570
    // JMAP URI templates such as ".../download/{accountId}/{blobId}/{name}?type={type}".
    static constexpr const char *kOpenBraceSentinel = "__JMAP_TPL_OPEN__";
    static constexpr const char *kCloseBraceSentinel = "__JMAP_TPL_CLOSE__";
    QString protectedTpl = trimmed;
    protectedTpl.replace('{', QLatin1String(kOpenBraceSentinel));
    protectedTpl.replace('}', QLatin1String(kCloseBraceSentinel));
    const QUrl resolvedUrl = base.resolved(QUrl(protectedTpl));
    if (!isSafeEndpointUrl(resolvedUrl))
        return {};
    QString resolved = resolvedUrl.toString();
    resolved.replace(QLatin1String(kOpenBraceSentinel), QStringLiteral("{"));
    resolved.replace(QLatin1String(kCloseBraceSentinel), QStringLiteral("}"));
    return resolved;
}

QList<EmailAddress> parseJmapAddresses(const QJsonArray &arr) {
    QList<EmailAddress> out;
    for (const auto &v : arr) {
        const auto obj = v.toObject();
        EmailAddress addr;
        addr.name = obj.value("name").toString().trimmed();
        addr.email = obj.value("email").toString().trimmed();
        if (!addr.email.isEmpty() || !addr.name.isEmpty())
            out << addr;
    }
    return out;
}

QJsonArray toJmapAddresses(const QList<EmailAddress> &list) {
    QJsonArray arr;
    for (const auto &a : list) {
        QJsonObject o;
        if (!a.name.trimmed().isEmpty())
            o["name"] = a.name.trimmed();
        o["email"] = a.email.trimmed();
        arr.append(o);
    }
    return arr;
}

QString formatJmapError(const QJsonObject &errObj, const QString &fallback) {
    const QString type = errObj.value("type").toString();
    const QString desc = errObj.value("description").toString();
    if (!desc.isEmpty())
        return desc;
    if (!type.isEmpty())
        return type;
    return fallback;
}

MutationOutcome outcomeForJmapFailure(const QString &err, bool authErr, bool netErr) {
    if (authErr)
        return {MutationOutcome::AuthError, err};
    if (netErr)
        return {MutationOutcome::RetryableError, err};
    return {MutationOutcome::RejectedError, err};
}

} // namespace

JmapProvider::JmapProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent)
    : MailProvider(parent), m_account(account), m_db(db), m_secrets(secrets) {
    m_pushReconnectTimer.setSingleShot(true);
    connect(&m_pushReconnectTimer, &QTimer::timeout, this, [this] {
        if (m_pushEnabled)
            openEventSource();
    });
    m_sseWatchdogTimer.setSingleShot(true);
    connect(&m_sseWatchdogTimer, &QTimer::timeout, this, [this] {
        if (!m_sseReply)
            return;
        m_sseReply->disconnect(this);
        m_sseReply->abort();
        m_sseReply->deleteLater();
        m_sseReply = nullptr;
        m_nam.clearConnectionCache();
        m_sseNeedsCatchupSync = true;
        m_pushBackoffMs = m_pushBackoffInitialMs;
        schedulePushReconnect();
    });
}

void JmapProvider::setSseTimersForTest(int watchdogMs, int initialBackoffMs) {
    m_sseWatchdogTimeoutMs = std::max(10, watchdogMs);
    m_pushBackoffInitialMs = std::max(10, initialBackoffMs);
    m_pushBackoffMs = m_pushBackoffInitialMs;
}

JmapProvider::~JmapProvider() {
    stopPush();
}

QString JmapProvider::escapePointerToken(const QString &token) {
    QString out = token;
    out.replace('~', "~0");
    out.replace('/', "~1");
    return out;
}

QJsonObject JmapProvider::buildEmailPatch(const QString &opType, const QStringList &currentMailboxIds,
                                          const QString &inboxId, const QString &archiveId,
                                          const QString &trashId, const QString &junkId,
                                          const QString &targetLabelId) {
    QJsonObject patch;
    if (opType == "mark_read") {
        patch.insert("keywords/$seen", true);
    } else if (opType == "mark_unread") {
        patch.insert("keywords/$seen", QJsonValue::Null);
    } else if (opType == "star") {
        patch.insert("keywords/$flagged", true);
    } else if (opType == "unstar") {
        patch.insert("keywords/$flagged", QJsonValue::Null);
    } else if (opType == "trash") {
        if (!trashId.isEmpty()) {
            QJsonObject box;
            box.insert(trashId, true);
            patch.insert("mailboxIds", box);
        }
    } else if (opType == "spam") {
        if (!junkId.isEmpty()) {
            QJsonObject box;
            box.insert(junkId, true);
            patch.insert("mailboxIds", box);
        }
    } else if (opType == "untrash") {
        if (!inboxId.isEmpty()) {
            QJsonObject box;
            box.insert(inboxId, true);
            patch.insert("mailboxIds", box);
        }
    } else if (opType == "archive") {
        if (!inboxId.isEmpty())
            patch.insert("mailboxIds/" + escapePointerToken(inboxId), QJsonValue::Null);
        bool hasRemaining = false;
        for (const QString &id : currentMailboxIds) {
            if (id != inboxId && !id.isEmpty()) {
                hasRemaining = true;
                break;
            }
        }
        if (!hasRemaining && !archiveId.isEmpty())
            patch.insert("mailboxIds/" + escapePointerToken(archiveId), true);
    } else if (opType == "add_label") {
        if (!targetLabelId.isEmpty())
            patch.insert("mailboxIds/" + escapePointerToken(targetLabelId), true);
    } else if (opType == "remove_label") {
        if (!targetLabelId.isEmpty()) {
            patch.insert("mailboxIds/" + escapePointerToken(targetLabelId), QJsonValue::Null);
            bool hasRemaining = false;
            for (const QString &id : currentMailboxIds) {
                if (id != targetLabelId && !id.isEmpty()) {
                    hasRemaining = true;
                    break;
                }
            }
            if (!hasRemaining && !archiveId.isEmpty())
                patch.insert("mailboxIds/" + escapePointerToken(archiveId), true);
        }
    }
    return patch;
}

QByteArray JmapProvider::authHeaderValue() const {
    const QString token = m_secrets ? m_secrets->loadSecret(m_account.id, "jmap_token").trimmed() : QString();
    if (!token.isEmpty())
        return "Bearer " + token.toUtf8();
    const QString appPw = m_secrets ? m_secrets->loadSecret(m_account.id, "fastmail_app_password").trimmed() : QString();
    if (!appPw.isEmpty()) {
        const QByteArray creds = (m_account.email + ":" + appPw).toUtf8().toBase64();
        return "Basic " + creds;
    }
    return {};
}

void JmapProvider::ensureSession(std::function<void(bool ok, const QString &error, bool authError)> cb) {
    if (m_session.valid) {
        cb(true, {}, false);
        return;
    }

    QUrl startUrl;
    if (!m_account.serverUrl.trimmed().isEmpty()) {
        startUrl = QUrl(m_account.serverUrl.trimmed());
    } else {
        const QString domain = m_account.email.section('@', 1, 1).trimmed().toLower();
        if (domain == "fastmail.com" || domain == "fastmail.fm" || domain == "fastmail.net"
            || domain == "messagingengine.com" || domain.isEmpty()) {
            startUrl = QUrl("https://api.fastmail.com/jmap/session");
        } else {
            startUrl = QUrl(QString("https://%1/.well-known/jmap").arg(domain));
        }
    }

    if (!isSafeEndpointUrl(startUrl)) {
        cb(false, tr("JMAP server URL must use HTTPS."), false);
        return;
    }
    fetchSessionUrl(startUrl, 4, std::move(cb));
}

void JmapProvider::fetchSessionUrl(const QUrl &url, int redirectsLeft,
                                   std::function<void(bool ok, const QString &error, bool authError)> cb) {
    const QByteArray auth = authHeaderValue();
    if (auth.isEmpty()) {
        cb(false, tr("Missing Fastmail JMAP API token."), true);
        return;
    }

    QNetworkRequest req(url);
    req.setRawHeader("Authorization", auth);
    req.setRawHeader("Accept", "application/json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setTransferTimeout(15000);

    QNetworkReply *reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, redirectsLeft, cb = std::move(cb)]() mutable {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status >= 300 && status < 400) {
            const QUrl target = url.resolved(reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
            if (redirectsLeft > 0 && isSafeEndpointUrl(target)) {
                fetchSessionUrl(target, redirectsLeft - 1, std::move(cb));
                return;
            }
            cb(false, tr("JMAP discovery redirected to an unsafe or invalid URL."), false);
            return;
        }
        if (status == 401 || status == 403) {
            cb(false, tr("Fastmail rejected the JMAP API token (HTTP %1).").arg(status), true);
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            m_nam.clearConnectionCache();
            cb(false, reply->errorString(), false);
            return;
        }

        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isObject()) {
            cb(false, tr("Invalid JMAP session response."), false);
            return;
        }
        const QJsonObject obj = doc.object();
        const QJsonObject primary = obj.value("primaryAccounts").toObject();
        const QString mailAccId = primary.value(kMailCap).toString();
        const QString apiUrlStr = obj.value("apiUrl").toString();
        if (mailAccId.isEmpty() || apiUrlStr.isEmpty()) {
            cb(false, tr("JMAP session does not advertise mail capabilities."), false);
            return;
        }

        const QUrl resolvedApi = url.resolved(QUrl(apiUrlStr));
        if (!isSafeEndpointUrl(resolvedApi)) {
            cb(false, tr("JMAP apiUrl must use HTTPS."), false);
            return;
        }

        m_session.valid = true;
        m_session.sessionUrl = url.toString();
        m_session.apiUrl = resolvedApi.toString();
        m_session.uploadUrl = resolveUriTemplate(url, obj.value("uploadUrl").toString());
        m_session.downloadUrl = resolveUriTemplate(url, obj.value("downloadUrl").toString());
        m_session.eventSourceUrl = resolveUriTemplate(url, obj.value("eventSourceUrl").toString());
        m_session.mailAccountId = mailAccId;
        m_session.username = obj.value("username").toString().trimmed();
        m_session.supportsSubmission = obj.value("capabilities").toObject().contains(kSubmissionCap);
        if (!m_session.username.isEmpty() && m_db) {
            AccountRecord acc = m_db->account(m_account.id);
            if (!acc.id.isEmpty()) {
                QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
                if (extra.value("davUsername").toString().trimmed() != m_session.username) {
                    extra.insert("davUsername", m_session.username);
                    acc.extraJson = QString::fromUtf8(QJsonDocument(extra).toJson(QJsonDocument::Compact));
                    m_account.extraJson = acc.extraJson;
                    m_db->upsertAccount(acc);
                    emit sessionUsernameDiscovered(m_account.id, m_session.username);
                }
            }
        }
        cb(true, {}, false);
    });
}

void JmapProvider::callJmap(
    const QJsonArray &methodCalls,
    std::function<void(bool ok, const QJsonArray &responses, const QString &error, bool authError, bool networkError)> cb) {
    ensureSession([this, methodCalls, cb = std::move(cb)](bool ok, const QString &error, bool authError) mutable {
        if (!ok) {
            cb(false, {}, error, authError, !authError);
            return;
        }
        const QByteArray auth = authHeaderValue();
        if (auth.isEmpty()) {
            cb(false, {}, tr("Missing Fastmail JMAP API token."), true, false);
            return;
        }

        QJsonArray usingCaps;
        usingCaps.append(kCoreCap);
        usingCaps.append(kMailCap);
        if (m_session.supportsSubmission)
            usingCaps.append(kSubmissionCap);

        QJsonObject payload;
        payload["using"] = usingCaps;
        payload["methodCalls"] = methodCalls;

        QNetworkRequest req{QUrl(m_session.apiUrl)};
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setRawHeader("Authorization", auth);
        req.setRawHeader("Accept", "application/json");
        req.setTransferTimeout(25000);

        QNetworkReply *reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        connect(reply, &QNetworkReply::finished, this, [this, reply, cb = std::move(cb)]() mutable {
            reply->deleteLater();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status == 401 || status == 403) {
                m_session.valid = false;
                cb(false, {}, tr("Fastmail authentication expired or rejected (HTTP %1).").arg(status), true, false);
                return;
            }
            if (reply->error() != QNetworkReply::NoError) {
                const bool netErr = reply->error() != QNetworkReply::ContentAccessDenied
                                    && reply->error() != QNetworkReply::AuthenticationRequiredError;
                if (netErr)
                    m_nam.clearConnectionCache();
                cb(false, {}, reply->errorString(), false, netErr);
                return;
            }
            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            if (!doc.isObject() || !doc.object().value("methodResponses").isArray()) {
                cb(false, {}, tr("Malformed JMAP method response."), false, false);
                return;
            }
            cb(true, doc.object().value("methodResponses").toArray(), {}, false, false);
        });
    });
}

void JmapProvider::testConnection(std::function<void(bool ok, const QString &error, bool authError)> cb) {
    m_session.valid = false;
    ensureSession(std::move(cb));
}

void JmapProvider::processMailboxesJson(const QJsonArray &list) {
    QHash<QString, QJsonObject> byId;
    for (const auto &v : list) {
        const auto o = v.toObject();
        byId.insert(o.value("id").toString(), o);
    }

    QList<MailboxRecord> out;
    for (const auto &v : list) {
        const auto o = v.toObject();
        MailboxRecord mb;
        mb.accountId = m_account.id;
        mb.remoteId = o.value("id").toString();
        mb.id = QString("%1::mb::%2").arg(m_account.id, mb.remoteId);
        mb.name = o.value("name").toString();
        mb.parentRemoteId = o.value("parentId").toString();
        mb.role = o.value("role").toString().toLower();
        mb.sortOrder = o.value("sortOrder").toInt();
        mb.totalCount = o.value("totalEmails").toInt();
        mb.unreadCount = o.value("unreadEmails").toInt();

        QStringList pathParts{mb.name};
        QString parent = mb.parentRemoteId;
        QSet<QString> seen;
        while (!parent.isEmpty() && byId.contains(parent) && !seen.contains(parent)) {
            seen.insert(parent);
            const auto pObj = byId.value(parent);
            pathParts.prepend(pObj.value("name").toString());
            parent = pObj.value("parentId").toString();
        }
        mb.fullPath = pathParts.join(" / ");
        out << mb;
    }
    if (m_db)
        m_db->upsertMailboxes(m_account.id, out, true);
}

void JmapProvider::processIdentitiesJson(const QJsonArray &list) {
    QList<IdentityRecord> out;
    for (int i = 0; i < list.size(); ++i) {
        const auto o = list.at(i).toObject();
        IdentityRecord id;
        id.accountId = m_account.id;
        id.remoteId = o.value("id").toString();
        id.id = QString("%1::id::%2").arg(m_account.id, id.remoteId);
        id.name = o.value("name").toString();
        id.email = o.value("email").toString();
        const auto replyToArr = o.value("replyTo").toArray();
        if (!replyToArr.isEmpty())
            id.replyTo = replyToArr.first().toObject().value("email").toString();
        id.signatureHtml = o.value("htmlSignature").toString();
        if (id.signatureHtml.isEmpty() && !o.value("textSignature").toString().isEmpty())
            id.signatureHtml = HtmlSanitizer::plainTextToHtml(o.value("textSignature").toString());
        id.isDefault = (id.email.compare(m_account.email, Qt::CaseInsensitive) == 0) || (i == 0 && out.isEmpty());
        out << id;
    }
    if (out.isEmpty()) {
        IdentityRecord fallback;
        fallback.id = m_account.id + "::id::default";
        fallback.accountId = m_account.id;
        fallback.name = m_account.displayName;
        fallback.email = m_account.email;
        fallback.isDefault = true;
        out << fallback;
    }
    if (m_db)
        m_db->replaceIdentities(m_account.id, out);
}

MessageRecord JmapProvider::emailJsonToRecord(const QJsonObject &obj) const {
    MessageRecord m;
    m.accountId = m_account.id;
    m.remoteId = obj.value("id").toString();
    m.remoteThreadId = obj.value("threadId").toString();
    if (m.remoteThreadId.isEmpty())
        m.remoteThreadId = m.remoteId;
    m.id = QString("%1::m::%2").arg(m_account.id, m.remoteId);
    m.threadId = QString("%1::t::%2").arg(m_account.id, m.remoteThreadId);

    const auto msgIds = obj.value("messageId").toArray();
    if (!msgIds.isEmpty())
        m.rfcMessageId = "<" + msgIds.first().toString() + ">";
    const auto inRep = obj.value("inReplyTo").toArray();
    if (!inRep.isEmpty())
        m.inReplyTo = "<" + inRep.first().toString() + ">";
    const auto refs = obj.value("references").toArray();
    QStringList refList;
    for (const auto &r : refs)
        refList << "<" + r.toString() + ">";
    m.referencesHdr = refList.join(" ");

    const auto fromArr = parseJmapAddresses(obj.value("from").toArray());
    if (!fromArr.isEmpty()) {
        m.fromName = fromArr.first().name;
        m.fromEmail = fromArr.first().email;
    }
    const auto replyToArr = parseJmapAddresses(obj.value("replyTo").toArray());
    if (!replyToArr.isEmpty())
        m.replyToEmail = replyToArr.first().email.trimmed();
    const QString rawRetPath = obj.value("header:Return-Path:asText").toString().trimmed();
    if (!rawRetPath.isEmpty()) {
        const auto rpList = MimeCodec::parseAddressList(rawRetPath);
        m.returnPath = !rpList.isEmpty() ? rpList.first().email.trimmed() : rawRetPath;
    }
    m.authResults = obj.value("header:Authentication-Results:asText").toString().trimmed();
    m.to = parseJmapAddresses(obj.value("to").toArray());
    m.cc = parseJmapAddresses(obj.value("cc").toArray());
    m.bcc = parseJmapAddresses(obj.value("bcc").toArray());
    m.subject = obj.value("subject").toString();
    m.sizeBytes = obj.value("size").toInteger();

    const QDateTime dt = QDateTime::fromString(obj.value("receivedAt").toString(), Qt::ISODateWithMs);
    const QDateTime dtFallback = dt.isValid() ? dt : QDateTime::fromString(obj.value("receivedAt").toString(), Qt::ISODate);
    m.dateMs = dtFallback.isValid() ? dtFallback.toMSecsSinceEpoch() : QDateTime::currentMSecsSinceEpoch();

    const QJsonObject kw = obj.value("keywords").toObject();
    m.isRead = kw.value("$seen").toBool(false);
    m.isStarred = kw.value("$flagged").toBool(false);
    m.isDraft = kw.value("$draft").toBool(false);

    const QJsonObject mbIds = obj.value("mailboxIds").toObject();
    for (auto it = mbIds.begin(); it != mbIds.end(); ++it) {
        if (it.value().toBool(false))
            m.remoteMailboxIds << it.key();
    }

    const QJsonObject bodyValues = obj.value("bodyValues").toObject();
    QStringList textParts;
    QStringList htmlParts;
    for (const auto &v : obj.value("textBody").toArray()) {
        const QString partId = v.toObject().value("partId").toString();
        const QString val = bodyValues.value(partId).toObject().value("value").toString();
        if (!val.isEmpty())
            textParts << val;
    }
    for (const auto &v : obj.value("htmlBody").toArray()) {
        const QString partId = v.toObject().value("partId").toString();
        const QString val = bodyValues.value(partId).toObject().value("value").toString();
        if (!val.isEmpty())
            htmlParts << val;
    }
    m.bodyText = textParts.join("\n");
    const QString rawHtml = htmlParts.join("\n");
    if (!rawHtml.isEmpty()) {
        const auto sanitized = HtmlSanitizer::sanitize(rawHtml);
        m.bodyHtml = sanitized.sanitizedHtml;
        m.hasRemoteImages = sanitized.hasRemoteImages;
    }
    m.snippet = obj.value("preview").toString().trimmed();
    if (m.snippet.isEmpty())
        m.snippet = MimeCodec::snippetFromBody(m.bodyText, m.bodyHtml);

    const auto atts = obj.value("attachments").toArray();
    for (int i = 0; i < atts.size(); ++i) {
        const auto ao = atts.at(i).toObject();
        AttachmentRecord att;
        att.id = QString("%1::a::%2").arg(m.id).arg(i);
        att.messageId = m.id;
        att.partId = ao.value("partId").toString();
        att.blobId = ao.value("blobId").toString();
        att.filename = ao.value("name").toString();
        if (att.filename.isEmpty())
            att.filename = QString("attachment-%1").arg(i + 1);
        att.mimeType = ao.value("type").toString("application/octet-stream");
        att.sizeBytes = ao.value("size").toInteger();
        att.contentId = ao.value("cid").toString();
        att.isInline = ao.value("disposition").toString() == "inline";
        m.attachments << att;
    }
    m.hasAttachments = obj.value("hasAttachment").toBool(false) || !m.attachments.isEmpty();
    return m;
}

void JmapProvider::syncInitial(std::function<void(const SyncSummary &summary)> cb) {
    ensureSession([this, cb = std::move(cb)](bool ok, const QString &error, bool authError) mutable {
        if (!ok) {
            cb({false, authError, 0, {}, {}, error});
            return;
        }
        QJsonArray calls;
        calls.append(QJsonArray{"Mailbox/get", QJsonObject{{"accountId", m_session.mailAccountId}}, "mb"});
        calls.append(QJsonArray{"Identity/get", QJsonObject{{"accountId", m_session.mailAccountId}}, "id"});
        calls.append(QJsonArray{
            "Email/query",
            QJsonObject{
                {"accountId", m_session.mailAccountId},
                {"sort", QJsonArray{QJsonObject{{"property", "receivedAt"}, {"isAscending", false}}}},
                {"collapseThreads", true},
                {"limit", 120},
            },
            "q"});

        callJmap(calls, [this, cb = std::move(cb)](bool ok2, const QJsonArray &resps, const QString &err2,
                                                  bool authErr2, bool) mutable {
            if (!ok2) {
                cb({false, authErr2, 0, {}, {}, err2});
                return;
            }
            QString mailboxState;
            QStringList queryEmailIds;
            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() < 3)
                    continue;
                const QString name = arr[0].toString();
                const QJsonObject args = arr[1].toObject();
                const QString tag = arr[2].toString();
                if (name == "error") {
                    cb({false, false, 0, {}, {}, formatJmapError(args, tr("JMAP sync failed."))});
                    return;
                }
                if (tag == "mb" && name == "Mailbox/get") {
                    mailboxState = args.value("state").toString();
                    processMailboxesJson(args.value("list").toArray());
                } else if (tag == "id" && name == "Identity/get") {
                    processIdentitiesJson(args.value("list").toArray());
                } else if (tag == "q" && name == "Email/query") {
                    for (const auto &idv : args.value("ids").toArray())
                        queryEmailIds << idv.toString();
                }
            }

            if (queryEmailIds.isEmpty()) {
                if (m_db) {
                    if (!mailboxState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", mailboxState);
                    m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                }
                cb({true, false, 0, {}, {}, {}});
                return;
            }

            // Fetch Inbox emails too so the full Inbox is loaded even if older than the latest 120 global messages.
            const QString inboxRemoteId = m_db ? m_db->mailboxByRole(m_account.id, "inbox").remoteId : QString();
            QJsonArray qIdsArr;
            for (const QString &eid : queryEmailIds)
                qIdsArr.append(eid);
            QJsonArray getThreadsCalls;
            if (!inboxRemoteId.isEmpty()) {
                getThreadsCalls.append(QJsonArray{
                    "Email/query",
                    QJsonObject{
                        {"accountId", m_session.mailAccountId},
                        {"filter", QJsonObject{{"inMailbox", inboxRemoteId}}},
                        {"sort", QJsonArray{QJsonObject{{"property", "receivedAt"}, {"isAscending", false}}}},
                        {"collapseThreads", true},
                        {"limit", 100},
                    },
                    "qi"});
            }
            getThreadsCalls.append(QJsonArray{
                "Email/get",
                QJsonObject{{"accountId", m_session.mailAccountId},
                            {"ids", qIdsArr},
                            {"properties", QJsonArray{"id", "threadId"}}},
                "e0"});

            callJmap(getThreadsCalls, [this, queryEmailIds, mailboxState, cb = std::move(cb)](
                                          bool ok3, const QJsonArray &resps3, const QString &err3,
                                          bool authErr3, bool) mutable {
                if (!ok3) {
                    cb({false, authErr3, 0, {}, {}, err3});
                    return;
                }
                QSet<QString> threadIds;
                QStringList extraInboxIds;
                QSet<QString> knownQuerySet(queryEmailIds.begin(), queryEmailIds.end());
                QString emailState;
                for (const auto &r : resps3) {
                    const auto arr = r.toArray();
                    if (arr.size() < 3)
                        continue;
                    if (arr[2].toString() == "qi" && arr[0].toString() == "Email/query") {
                        for (const auto &v : arr[1].toObject().value("ids").toArray()) {
                            const QString id = v.toString();
                            if (!id.isEmpty() && !knownQuerySet.contains(id)) {
                                knownQuerySet.insert(id);
                                extraInboxIds << id;
                            }
                        }
                    } else if (arr[0].toString() == "Email/get") {
                        emailState = arr[1].toObject().value("state").toString();
                        for (const auto &e : arr[1].toObject().value("list").toArray())
                            threadIds.insert(e.toObject().value("threadId").toString());
                    }
                }
                const QStringList combinedQueryIds = queryEmailIds + extraInboxIds;
                if (!extraInboxIds.isEmpty()) {
                    QJsonArray extraArr;
                    for (const QString &id : extraInboxIds)
                        extraArr.append(id);
                    QJsonArray extraCall;
                    extraCall.append(QJsonArray{
                        "Email/get",
                        QJsonObject{{"accountId", m_session.mailAccountId},
                                    {"ids", extraArr},
                                    {"properties", QJsonArray{"id", "threadId"}}},
                        "e1"});
                    callJmap(extraCall, [this, combinedQueryIds, threadIds, emailState, mailboxState, cb = std::move(cb)](
                                            bool okE, const QJsonArray &respsE, const QString &, bool, bool) mutable {
                        if (okE) {
                            for (const auto &r : respsE) {
                                const auto arr = r.toArray();
                                if (arr.size() >= 2 && arr[0].toString() == "Email/get") {
                                    for (const auto &e : arr[1].toObject().value("list").toArray())
                                        threadIds.insert(e.toObject().value("threadId").toString());
                                }
                            }
                        }
                        QJsonArray thArr;
                        for (const QString &tid : threadIds)
                            if (!tid.isEmpty())
                                thArr.append(tid);
                        if (thArr.isEmpty()) {
                            fetchThreadsAndMessages(combinedQueryIds, emailState, mailboxState, true, std::move(cb));
                            return;
                        }
                        QJsonArray thCalls;
                        thCalls.append(QJsonArray{"Thread/get", QJsonObject{{"accountId", m_session.mailAccountId}, {"ids", thArr}}, "t0"});
                        callJmap(thCalls, [this, combinedQueryIds, emailState, mailboxState, cb = std::move(cb)](
                                              bool ok4, const QJsonArray &resps4, const QString &, bool, bool) mutable {
                            QStringList allEmailIds;
                            QSet<QString> seen;
                            if (ok4) {
                                for (const auto &r : resps4) {
                                    const auto arr = r.toArray();
                                    if (arr.size() >= 2 && arr[0].toString() == "Thread/get") {
                                        for (const auto &th : arr[1].toObject().value("list").toArray()) {
                                            for (const auto &eid : th.toObject().value("emailIds").toArray()) {
                                                const QString s = eid.toString();
                                                if (!s.isEmpty() && !seen.contains(s)) {
                                                    seen.insert(s);
                                                    allEmailIds << s;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            if (allEmailIds.isEmpty())
                                allEmailIds = combinedQueryIds;
                            fetchThreadsAndMessages(allEmailIds, emailState, mailboxState, true, std::move(cb));
                        });
                    });
                    return;
                }

                QJsonArray thArr;
                for (const QString &tid : threadIds)
                    if (!tid.isEmpty())
                        thArr.append(tid);

                if (thArr.isEmpty()) {
                    fetchThreadsAndMessages(combinedQueryIds, emailState, mailboxState, true, std::move(cb));
                    return;
                }

                QJsonArray thCalls;
                thCalls.append(QJsonArray{
                    "Thread/get",
                    QJsonObject{{"accountId", m_session.mailAccountId}, {"ids", thArr}},
                    "t0"});
                callJmap(thCalls, [this, combinedQueryIds, emailState, mailboxState, cb = std::move(cb)](
                                      bool ok4, const QJsonArray &resps4, const QString &, bool, bool) mutable {
                    QStringList allEmailIds;
                    QSet<QString> seen;
                    if (ok4) {
                        for (const auto &r : resps4) {
                            const auto arr = r.toArray();
                            if (arr.size() >= 2 && arr[0].toString() == "Thread/get") {
                                for (const auto &th : arr[1].toObject().value("list").toArray()) {
                                    for (const auto &eid : th.toObject().value("emailIds").toArray()) {
                                        const QString s = eid.toString();
                                        if (!s.isEmpty() && !seen.contains(s)) {
                                            seen.insert(s);
                                            allEmailIds << s;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (allEmailIds.isEmpty())
                        allEmailIds = combinedQueryIds;
                    fetchThreadsAndMessages(allEmailIds, emailState, mailboxState, true, std::move(cb));
                });
            });
        });
    });
}

void JmapProvider::syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) {
    if (remoteMailboxId.isEmpty()) {
        cb({true, false, 0, {}, {}, {}});
        return;
    }
    ensureSession([this, remoteMailboxId, cb = std::move(cb)](bool ok, const QString &error, bool authError) mutable {
        if (!ok) {
            cb({false, authError, 0, {}, {}, error});
            return;
        }
        QJsonArray calls;
        calls.append(QJsonArray{"Mailbox/get", QJsonObject{{"accountId", m_session.mailAccountId}}, "mb"});
        calls.append(QJsonArray{
            "Email/query",
            QJsonObject{
                {"accountId", m_session.mailAccountId},
                {"filter", QJsonObject{{"inMailbox", remoteMailboxId}}},
                {"sort", QJsonArray{QJsonObject{{"property", "receivedAt"}, {"isAscending", false}}}},
                {"collapseThreads", true},
                {"limit", 80},
            },
            "qm"});

        callJmap(calls, [this, cb = std::move(cb)](bool ok2, const QJsonArray &resps, const QString &err2,
                                                  bool authErr2, bool) mutable {
            if (!ok2) {
                cb({false, authErr2, 0, {}, {}, err2});
                return;
            }
            QString mbState;
            QStringList queryIds;
            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() < 3)
                    continue;
                if (arr[0].toString() == "Mailbox/get") {
                    mbState = arr[1].toObject().value("state").toString();
                    processMailboxesJson(arr[1].toObject().value("list").toArray());
                } else if (arr[0].toString() == "Email/query") {
                    for (const auto &v : arr[1].toObject().value("ids").toArray())
                        queryIds << v.toString();
                } else if (arr[0].toString() == "error") {
                    cb({false, false, 0, {}, {}, formatJmapError(arr[1].toObject(), tr("JMAP mailbox sync failed."))});
                    return;
                }
            }
            if (queryIds.isEmpty()) {
                if (m_db && !mbState.isEmpty())
                    m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", mbState);
                cb({true, false, 0, {}, {}, {}});
                return;
            }
            QJsonArray qArr;
            for (const QString &id : queryIds)
                qArr.append(id);
            QJsonArray egCall;
            egCall.append(QJsonArray{
                "Email/get",
                QJsonObject{{"accountId", m_session.mailAccountId},
                            {"ids", qArr},
                            {"properties", QJsonArray{"id", "threadId"}}},
                "e0"});
            callJmap(egCall, [this, queryIds, mbState, cb = std::move(cb)](
                                 bool ok3, const QJsonArray &resps3, const QString &err3,
                                 bool authErr3, bool) mutable {
                if (!ok3) {
                    cb({false, authErr3, 0, {}, {}, err3});
                    return;
                }
                QSet<QString> threadIds;
                for (const auto &r : resps3) {
                    const auto arr = r.toArray();
                    if (arr.size() >= 2 && arr[0].toString() == "Email/get") {
                        for (const auto &e : arr[1].toObject().value("list").toArray())
                            threadIds.insert(e.toObject().value("threadId").toString());
                    }
                }
                QJsonArray thArr;
                for (const QString &tid : threadIds)
                    if (!tid.isEmpty())
                        thArr.append(tid);
                if (thArr.isEmpty()) {
                    fetchThreadsAndMessages(queryIds, {}, mbState, false, std::move(cb));
                    return;
                }
                QJsonArray thCalls;
                thCalls.append(QJsonArray{"Thread/get", QJsonObject{{"accountId", m_session.mailAccountId}, {"ids", thArr}}, "t0"});
                callJmap(thCalls, [this, queryIds, mbState, cb = std::move(cb)](
                                      bool ok4, const QJsonArray &resps4, const QString &, bool, bool) mutable {
                    QStringList allEmailIds;
                    QSet<QString> seen;
                    if (ok4) {
                        for (const auto &r : resps4) {
                            const auto arr = r.toArray();
                            if (arr.size() >= 2 && arr[0].toString() == "Thread/get") {
                                for (const auto &th : arr[1].toObject().value("list").toArray()) {
                                    for (const auto &eid : th.toObject().value("emailIds").toArray()) {
                                        const QString s = eid.toString();
                                        if (!s.isEmpty() && !seen.contains(s)) {
                                            seen.insert(s);
                                            allEmailIds << s;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (allEmailIds.isEmpty())
                        allEmailIds = queryIds;
                    fetchThreadsAndMessages(allEmailIds, {}, mbState, false, std::move(cb));
                });
            });
        });
    });
}

void JmapProvider::fetchThreadsAndMessages(const QStringList &emailIds, const QString &newEmailState,
                                           const QString &newMailboxState, bool updateCursors,
                                           std::function<void(const SyncSummary &summary)> cb) {
    if (emailIds.isEmpty()) {
        if (m_db && updateCursors) {
            if (!newEmailState.isEmpty())
                m_db->setSyncCursor(m_account.id, "jmap_email_state", newEmailState);
            if (!newMailboxState.isEmpty())
                m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", newMailboxState);
            m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
        }
        cb({true, false, 0, {}, {}, {}});
        return;
    }

    // Batch Email/get in chunks of 100 IDs so large threads stay within JMAP server maxObjectsInGet.
    auto allMsgs = std::make_shared<QList<MessageRecord>>();
    auto finalEmailState = std::make_shared<QString>(newEmailState);
    auto fetchChunk = std::make_shared<std::function<void(int)>>();
    const QJsonArray props{
        "id", "blobId", "threadId", "mailboxIds", "keywords", "size", "receivedAt",
        "from", "replyTo", "to", "cc", "bcc", "subject", "preview", "messageId", "inReplyTo",
        "references", "header:Return-Path:asText", "header:Authentication-Results:asText",
        "hasAttachment", "attachments", "textBody", "htmlBody", "bodyValues"};

    *fetchChunk = [this, emailIds, props, allMsgs, finalEmailState, newMailboxState, updateCursors, fetchChunk, cb](int offset) mutable {
        if (offset >= emailIds.size()) {
            if (m_db) {
                m_db->upsertMessagesBatch(m_account.id, *allMsgs, false);
                if (updateCursors) {
                    if (!finalEmailState->isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_email_state", *finalEmailState);
                    if (!newMailboxState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", newMailboxState);
                    m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                } else if (!newMailboxState.isEmpty()) {
                    m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", newMailboxState);
                }
            }
            cb({true, false, 0, {}, {}, {}});
            return;
        }

        const int end = std::min(offset + 100, static_cast<int>(emailIds.size()));
        QJsonArray idsArr;
        for (int i = offset; i < end; ++i)
            idsArr.append(emailIds.at(i));

        QJsonArray calls;
        calls.append(QJsonArray{
            "Email/get",
            QJsonObject{
                {"accountId", m_session.mailAccountId},
                {"ids", idsArr},
                {"properties", props},
                {"bodyProperties", QJsonArray{"partId", "blobId", "size", "name", "type", "charset", "disposition", "cid"}},
                {"fetchTextBodyValues", true},
                {"fetchHTMLBodyValues", true},
                {"maxBodyValueBytes", 524288},
            },
            "eg"});

        callJmap(calls, [this, end, allMsgs, finalEmailState, fetchChunk, cb](
                            bool ok, const QJsonArray &resps, const QString &err, bool authErr, bool) mutable {
            if (!ok) {
                cb({false, authErr, 0, {}, {}, err});
                return;
            }
            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() >= 2 && arr[0].toString() == "Email/get") {
                    const auto args = arr[1].toObject();
                    if (!args.value("state").toString().isEmpty())
                        *finalEmailState = args.value("state").toString();
                    for (const auto &v : args.value("list").toArray())
                        allMsgs->append(emailJsonToRecord(v.toObject()));
                } else if (arr.size() >= 2 && arr[0].toString() == "error") {
                    cb({false, false, 0, {}, {}, formatJmapError(arr[1].toObject(), tr("Failed to fetch JMAP messages."))});
                    return;
                }
            }
            (*fetchChunk)(end);
        });
    };
    (*fetchChunk)(0);
}

void JmapProvider::syncChanges(std::function<void(const SyncSummary &summary)> cb) {
    const QString emailState = m_db ? m_db->syncCursor(m_account.id, "jmap_email_state") : QString();
    const QString mbState = m_db ? m_db->syncCursor(m_account.id, "jmap_mailbox_state") : QString();
    if (emailState.isEmpty() || mbState.isEmpty()) {
        syncInitial(std::move(cb));
        return;
    }

    ensureSession([this, emailState, cb = std::move(cb)](bool ok, const QString &error, bool authError) mutable {
        if (!ok) {
            cb({false, authError, 0, {}, {}, error});
            return;
        }
        QJsonArray calls;
        calls.append(QJsonArray{"Mailbox/get", QJsonObject{{"accountId", m_session.mailAccountId}}, "mbg"});
        calls.append(QJsonArray{
            "Email/changes",
            QJsonObject{{"accountId", m_session.mailAccountId}, {"sinceState", emailState}, {"maxChanges", 200}},
            "ec"});

        callJmap(calls, [this, cb = std::move(cb)](bool ok2, const QJsonArray &resps, const QString &err2,
                                                  bool authErr2, bool) mutable {
            if (!ok2) {
                cb({false, authErr2, 0, {}, {}, err2});
                return;
            }
            bool needFullReset = false;
            QString newMbState;
            QString newEmailState;
            QStringList fetchIds;
            QStringList createdIds;
            QStringList destroyedIds;

            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() < 3)
                    continue;
                const QString name = arr[0].toString();
                const QJsonObject args = arr[1].toObject();
                if (name == "error") {
                    if (args.value("type").toString() == "cannotCalculateChanges") {
                        needFullReset = true;
                        break;
                    }
                    cb({false, false, 0, {}, {}, formatJmapError(args, tr("JMAP delta sync failed."))});
                    return;
                }
                if (name == "Mailbox/get") {
                    newMbState = args.value("state").toString();
                    processMailboxesJson(args.value("list").toArray());
                } else if (name == "Email/changes") {
                    newEmailState = args.value("newState").toString();
                    for (const auto &v : args.value("created").toArray()) {
                        createdIds << v.toString();
                        fetchIds << v.toString();
                    }
                    for (const auto &v : args.value("updated").toArray())
                        fetchIds << v.toString();
                    for (const auto &v : args.value("destroyed").toArray())
                        destroyedIds << v.toString();
                }
            }

            if (needFullReset) {
                syncInitial(std::move(cb));
                return;
            }

            if (m_db && !destroyedIds.isEmpty())
                m_db->deleteMessagesByRemoteIds(m_account.id, destroyedIds);

            if (fetchIds.isEmpty()) {
                if (m_db) {
                    if (!newMbState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", newMbState);
                    if (!newEmailState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_email_state", newEmailState);
                    m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                }
                cb({true, false, 0, {}, {}, {}});
                return;
            }

            QJsonArray nextCalls;
            QJsonArray idsArr;
            for (const QString &id : fetchIds)
                idsArr.append(id);
            nextCalls.append(QJsonArray{
                "Email/get",
                QJsonObject{
                    {"accountId", m_session.mailAccountId},
                    {"ids", idsArr},
                    {"properties", QJsonArray{"id", "blobId", "threadId", "mailboxIds", "keywords", "size",
                                              "receivedAt", "from", "replyTo", "to", "cc", "bcc", "subject", "preview",
                                              "messageId", "inReplyTo", "references",
                                              "header:Return-Path:asText", "header:Authentication-Results:asText",
                                              "hasAttachment", "attachments", "textBody", "htmlBody", "bodyValues"}},
                    {"bodyProperties", QJsonArray{"partId", "blobId", "size", "name", "type", "charset", "disposition", "cid"}},
                    {"fetchTextBodyValues", true},
                    {"fetchHTMLBodyValues", true},
                    {"maxBodyValueBytes", 524288},
                },
                "eg"});

            callJmap(nextCalls, [this, createdIds, newMbState, newEmailState, cb = std::move(cb)](
                                    bool ok3, const QJsonArray &resps3, const QString &err3,
                                    bool authErr3, bool) mutable {
                if (!ok3) {
                    cb({false, authErr3, 0, {}, {}, err3});
                    return;
                }
                QList<MessageRecord> msgs;
                for (const auto &r : resps3) {
                    const auto arr = r.toArray();
                    if (arr.size() >= 2 && arr[0].toString() == "Email/get") {
                        for (const auto &v : arr[1].toObject().value("list").toArray())
                            msgs << emailJsonToRecord(v.toObject());
                    }
                }
                int newInbox = 0;
                QString latestSender;
                QString latestSubj;
                QString latestThreadId;
                qint64 latestInboxDateMs = -1;
                QString otpCode;
                QString otpSender;
                QString otpSubj;
                QString otpThreadId;
                qint64 latestOtpDateMs = -1;
                const QString inboxRemote = m_db ? m_db->mailboxByRole(m_account.id, "inbox").remoteId : QString();
                QSet<QString> createdSet(createdIds.begin(), createdIds.end());
                for (const auto &m : msgs) {
                    if (createdSet.contains(m.remoteId) && !m.isRead && m.remoteMailboxIds.contains(inboxRemote)) {
                        ++newInbox;
                        const QString sender = m.fromName.isEmpty() ? m.fromEmail : m.fromName;
                        const QString tid = !m.threadId.isEmpty()
                                                ? m.threadId
                                                : QString("%1::t::%2").arg(m_account.id, m.remoteThreadId.isEmpty() ? m.remoteId : m.remoteThreadId);
                        if (m.dateMs >= latestInboxDateMs) {
                            latestInboxDateMs = m.dateMs;
                            latestSender = sender;
                            latestSubj = m.subject;
                            latestThreadId = tid;
                        }
                        const QString foundOtp = OtpDetector::extractCode(m);
                        if (!foundOtp.isEmpty() && m.dateMs >= latestOtpDateMs) {
                            latestOtpDateMs = m.dateMs;
                            otpCode = foundOtp;
                            otpSender = sender;
                            otpSubj = m.subject;
                            otpThreadId = tid;
                        }
                    }
                }
                if (m_db) {
                    m_db->upsertMessagesBatch(m_account.id, msgs, false);
                    if (!newMbState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_mailbox_state", newMbState);
                    if (!newEmailState.isEmpty())
                        m_db->setSyncCursor(m_account.id, "jmap_email_state", newEmailState);
                    m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                }
                cb({true, false, newInbox, latestSender, latestSubj, {}, latestThreadId, otpCode, otpSender, otpSubj, otpThreadId});
            });
        });
    });
}

QString JmapProvider::downloadUrlForAttachment(const AttachmentRecord &att) const {
    QString dlUrl = m_session.downloadUrl;
    dlUrl.replace("{accountId}", QUrl::toPercentEncoding(m_session.mailAccountId));
    dlUrl.replace("{blobId}", QUrl::toPercentEncoding(att.blobId));
    dlUrl.replace("{type}", QUrl::toPercentEncoding(att.mimeType.isEmpty() ? QString("application/octet-stream") : att.mimeType));
    dlUrl.replace("{name}", QUrl::toPercentEncoding(att.filename.isEmpty() ? QString("file") : att.filename));
    return dlUrl;
}

void JmapProvider::resolveInlineCids(const MessageRecord &msg, std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db || !msg.bodyHtml.contains("cid:", Qt::CaseInsensitive)) {
        cb(true, {});
        return;
    }

    QList<std::pair<QString, AttachmentRecord>> toFetch;
    QSet<QString> seenCids;
    for (const auto &att : msg.attachments) {
        if (att.contentId.isEmpty() || att.blobId.isEmpty())
            continue;
        if (att.sizeBytes < 0 || att.sizeBytes > 5 * 1024 * 1024)
            continue;
        QString cid = att.contentId.trimmed();
        if (cid.startsWith('<') && cid.endsWith('>') && cid.size() >= 2)
            cid = cid.mid(1, cid.size() - 2).trimmed();
        if (cid.isEmpty() || seenCids.contains(cid))
            continue;
        if (msg.bodyHtml.contains(cid, Qt::CaseInsensitive)) {
            seenCids.insert(cid);
            toFetch.append({cid, att});
        }
    }

    if (toFetch.isEmpty()) {
        cb(true, {});
        return;
    }

    ensureSession([this, msg, toFetch, cb = std::move(cb)](bool ok, const QString &err, bool) mutable {
        if (!ok) {
            cb(false, err);
            return;
        }
        auto inlineParts = std::make_shared<QHash<QString, MimeInlinePart>>();
        auto lastErr = std::make_shared<QString>();
        auto fetchNext = std::make_shared<std::function<void(int)>>();

        *fetchNext = [this, msg, toFetch, inlineParts, lastErr, fetchNext, cb](int idx) mutable {
            if (idx >= toFetch.size()) {
                if (!inlineParts->isEmpty()) {
                    const auto sanitized = HtmlSanitizer::sanitize(msg.bodyHtml, *inlineParts);
                    m_db->updateMessageBody(msg.id, msg.bodyText, sanitized.sanitizedHtml,
                                            sanitized.hasRemoteImages, {});
                    cb(true, {});
                } else {
                    cb(false, *lastErr);
                }
                return;
            }

            const QString cid = toFetch.at(idx).first;
            const AttachmentRecord att = toFetch.at(idx).second;
            const QString dlUrl = downloadUrlForAttachment(att);
            if (dlUrl.isEmpty()) {
                *lastErr = tr("Missing JMAP download URL.");
                (*fetchNext)(idx + 1);
                return;
            }
            QNetworkRequest req{QUrl(dlUrl)};
            req.setRawHeader("Authorization", authHeaderValue());
            req.setTransferTimeout(20000);
            QNetworkReply *reply = m_nam.get(req);
            connect(reply, &QNetworkReply::finished, this,
                    [reply, cid, att, idx, inlineParts, lastErr, fetchNext]() mutable {
                reply->deleteLater();
                if (reply->error() == QNetworkReply::NoError) {
                    const QByteArray bytes = reply->readAll();
                    if (!bytes.isEmpty()) {
                        const QString mime = att.mimeType.isEmpty()
                                                 ? QString("application/octet-stream")
                                                 : att.mimeType;
                        inlineParts->insert(cid, MimeInlinePart{cid, mime, bytes});
                    }
                } else {
                    *lastErr = reply->errorString();
                }
                (*fetchNext)(idx + 1);
            });
        };
        (*fetchNext)(0);
    });
}

void JmapProvider::fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No database");
        return;
    }
    const MessageRecord m = m_db->message(messageId);
    if (m.remoteId.isEmpty()) {
        cb(false, tr("Message not found."));
        return;
    }
    if (!m.bodyHtml.isEmpty() || !m.bodyText.isEmpty()) {
        resolveInlineCids(m, std::move(cb));
        return;
    }
    QJsonArray calls;
    calls.append(QJsonArray{
        "Email/get",
        QJsonObject{
            {"accountId", m_session.mailAccountId},
            {"ids", QJsonArray{m.remoteId}},
            {"properties", QJsonArray{"id", "threadId", "mailboxIds", "keywords", "from", "to", "cc", "bcc",
                                      "subject", "receivedAt", "preview", "hasAttachment", "attachments",
                                      "textBody", "htmlBody", "bodyValues"}},
            {"bodyProperties", QJsonArray{"partId", "blobId", "size", "name", "type", "charset", "disposition", "cid"}},
            {"fetchTextBodyValues", true},
            {"fetchHTMLBodyValues", true},
        },
        "body"});
    callJmap(calls, [this, messageId, cb = std::move(cb)](bool ok, const QJsonArray &resps, const QString &err,
                                                          bool, bool) mutable {
        if (!ok) {
            cb(false, err);
            return;
        }
        MessageRecord updated;
        bool hasUpdated = false;
        for (const auto &r : resps) {
            const auto arr = r.toArray();
            if (arr.size() >= 2 && arr[0].toString() == "Email/get") {
                const auto list = arr[1].toObject().value("list").toArray();
                if (!list.isEmpty()) {
                    updated = emailJsonToRecord(list.first().toObject());
                    updated.id = messageId;
                    m_db->updateMessageBody(messageId, updated.bodyText, updated.bodyHtml,
                                            updated.hasRemoteImages, updated.attachments);
                    hasUpdated = true;
                }
            }
        }
        if (hasUpdated)
            resolveInlineCids(updated, std::move(cb));
        else
            cb(true, {});
    });
}

void JmapProvider::downloadAttachment(const QString &attachmentId, const QString &destPath,
                                      std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No database");
        return;
    }
    const QString msgId = attachmentId.section("::a::", 0, 0);
    const MessageRecord m = m_db->message(msgId);
    AttachmentRecord target;
    for (const auto &att : m.attachments) {
        if (att.id == attachmentId) {
            target = att;
            break;
        }
    }
    if (target.blobId.isEmpty()) {
        cb(false, tr("Attachment blob ID not found."));
        return;
    }

    ensureSession([this, target, attachmentId, destPath, cb = std::move(cb)](bool ok, const QString &err, bool) mutable {
        if (!ok) {
            cb(false, err);
            return;
        }
        const QString dlUrl = downloadUrlForAttachment(target);
        if (dlUrl.isEmpty()) {
            cb(false, tr("Missing JMAP download URL."));
            return;
        }
        QNetworkRequest req{QUrl(dlUrl)};
        req.setRawHeader("Authorization", authHeaderValue());
        req.setTransferTimeout(60000);
        QNetworkReply *reply = m_nam.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, attachmentId, destPath, cb = std::move(cb)]() mutable {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                cb(false, reply->errorString());
                return;
            }
            QSaveFile out(destPath);
            out.setDirectWriteFallback(false);
            if (!out.open(QIODevice::WriteOnly)) {
                cb(false, out.errorString());
                return;
            }
            const QByteArray bytes = reply->readAll();
            if (out.write(bytes) != bytes.size() || !out.commit()) {
                cb(false, out.errorString());
                return;
            }
            if (m_db)
                m_db->updateAttachmentCachePath(attachmentId, destPath);
            cb(true, {});
        });
    });
}

void JmapProvider::executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &outcome)> cb) {
    ensureSession([this, op, cb = std::move(cb)](bool ok, const QString &error, bool authError) mutable {
        if (!ok) {
            cb({authError ? MutationOutcome::AuthError : MutationOutcome::RetryableError, error});
            return;
        }

        const QJsonObject payloadObj = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();

        if (op.opType == "mark_mailbox_read") {
            QString mailboxRemoteId = payloadObj.value("mailboxRemoteId").toString();
            if (mailboxRemoteId.isEmpty())
                mailboxRemoteId = op.targetIds.value(0);
            if (mailboxRemoteId.isEmpty()) {
                cb({MutationOutcome::RejectedError, tr("Target mailbox for %1 was not found on Fastmail.").arg(op.opType)});
                return;
            }

            struct MarkMailboxReadState {
                QSet<QString> seenIds;
                int iterations = 0;
            };
            static constexpr int kMaxIterations = 100;
            auto state = std::make_shared<MarkMailboxReadState>();
            auto step = std::make_shared<std::function<void()>>();

            auto finishWithMailboxGet = [this, cb]() mutable {
                QJsonArray mbCalls;
                mbCalls.append(QJsonArray{"Mailbox/get", QJsonObject{{"accountId", m_session.mailAccountId}}, "mb"});
                callJmap(mbCalls, [this, cb](bool okMb, const QJsonArray &respsMb, const QString &, bool, bool) mutable {
                    if (okMb) {
                        for (const auto &r : respsMb) {
                            const auto arr = r.toArray();
                            if (arr.size() >= 2 && arr[0].toString() == "Mailbox/get")
                                processMailboxesJson(arr[1].toObject().value("list").toArray());
                        }
                    }
                    cb({MutationOutcome::Succeeded, {}});
                });
            };

            *step = [this, mailboxRemoteId, state, step, finishWithMailboxGet, cb]() mutable {
                if (state->iterations >= kMaxIterations) {
                    auto finish = finishWithMailboxGet;
                    *step = nullptr;
                    finish();
                    return;
                }

                QJsonArray queryCalls;
                queryCalls.append(QJsonArray{
                    "Email/query",
                    QJsonObject{
                        {"accountId", m_session.mailAccountId},
                        {"filter", QJsonObject{{"inMailbox", mailboxRemoteId}, {"notKeyword", "$seen"}}},
                        {"position", 0},
                        {"limit", 100},
                    },
                    "q0",
                });

                callJmap(queryCalls, [this, state, step, finishWithMailboxGet, cb](
                                         bool okQ, const QJsonArray &respsQ, const QString &errQ,
                                         bool authErrQ, bool netErrQ) mutable {
                    if (!okQ) {
                        auto doneCb = std::move(cb);
                        *step = nullptr;
                        doneCb(outcomeForJmapFailure(errQ, authErrQ, netErrQ));
                        return;
                    }

                    bool sawQuery = false;
                    QStringList batchIds;
                    QSet<QString> batchSeen;
                    for (const auto &r : respsQ) {
                        const auto arr = r.toArray();
                        if (arr.size() < 2)
                            continue;
                        if (arr[0].toString() == "error") {
                            auto doneCb = std::move(cb);
                            *step = nullptr;
                            doneCb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("JMAP mutation rejected."))});
                            return;
                        }
                        if (arr[0].toString() == "Email/query") {
                            sawQuery = true;
                            for (const auto &v : arr[1].toObject().value("ids").toArray()) {
                                const QString eid = v.toString();
                                if (!eid.isEmpty() && !state->seenIds.contains(eid) && !batchSeen.contains(eid)) {
                                    batchSeen.insert(eid);
                                    batchIds << eid;
                                }
                            }
                        }
                    }

                    if (!sawQuery) {
                        auto doneCb = std::move(cb);
                        *step = nullptr;
                        doneCb({MutationOutcome::RejectedError, tr("JMAP mutation rejected.")});
                        return;
                    }

                    if (batchIds.isEmpty() || state->iterations >= kMaxIterations) {
                        auto finish = std::move(finishWithMailboxGet);
                        *step = nullptr;
                        finish();
                        return;
                    }

                    for (const QString &eid : batchIds)
                        state->seenIds.insert(eid);
                    ++state->iterations;

                    QJsonObject updateMap;
                    const QJsonObject seenPatch{{"keywords/$seen", true}};
                    for (const QString &eid : batchIds)
                        updateMap.insert(eid, seenPatch);

                    QJsonArray setCalls;
                    setCalls.append(QJsonArray{
                        "Email/set",
                        QJsonObject{{"accountId", m_session.mailAccountId}, {"update", updateMap}},
                        "mut",
                    });

                    callJmap(setCalls, [this, batchIds, step, cb](
                                           bool okS, const QJsonArray &respsS, const QString &errS,
                                           bool authErrS, bool netErrS) mutable {
                        if (!okS) {
                            auto doneCb = std::move(cb);
                            *step = nullptr;
                            doneCb(outcomeForJmapFailure(errS, authErrS, netErrS));
                            return;
                        }

                        for (const auto &r : respsS) {
                            const auto arr = r.toArray();
                            if (arr.size() < 2)
                                continue;
                            if (arr[0].toString() == "error") {
                                auto doneCb = std::move(cb);
                                *step = nullptr;
                                doneCb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("JMAP mutation rejected."))});
                                return;
                            }
                            if (arr[0].toString() == "Email/set") {
                                const QJsonObject setResp = arr[1].toObject();
                                const QJsonObject notUpdated = setResp.value("notUpdated").toObject();
                                if (!notUpdated.isEmpty()) {
                                    auto doneCb = std::move(cb);
                                    const QString firstKey = notUpdated.keys().first();
                                    const QString errMsg = formatJmapError(notUpdated.value(firstKey).toObject(), tr("Fastmail rejected the update."));
                                    *step = nullptr;
                                    doneCb({MutationOutcome::RejectedError, errMsg});
                                    return;
                                }
                                const QJsonObject updated = setResp.value("updated").toObject();
                                for (const QString &eid : batchIds) {
                                    if (!updated.contains(eid)) {
                                        auto doneCb = std::move(cb);
                                        const QString errMsg = tr("Fastmail did not confirm update of message %1.").arg(eid);
                                        *step = nullptr;
                                        doneCb({MutationOutcome::RejectedError, errMsg});
                                        return;
                                    }
                                }
                                (*step)();
                                return;
                            }
                        }
                        auto doneCb = std::move(cb);
                        *step = nullptr;
                        doneCb({MutationOutcome::RejectedError, tr("Missing Email/set confirmation from Fastmail.")});
                    });
                });
            };

            (*step)();
            return;
        }

        const QString inboxId = m_db ? m_db->mailboxByRole(m_account.id, "inbox").remoteId : QString();
        const QString archiveId = m_db ? m_db->mailboxByRole(m_account.id, "archive").remoteId : QString();
        const QString trashId = m_db ? m_db->mailboxByRole(m_account.id, "trash").remoteId : QString();
        const QString junkId = m_db ? m_db->mailboxByRole(m_account.id, "junk").remoteId : QString();
        const QString targetLabelId = payloadObj.value("labelRemoteId").toString();

        QJsonObject setArgs{{"accountId", m_session.mailAccountId}};

        if (op.opType == "purge") {
            QJsonArray destroyArr;
            for (const QString &rid : op.targetIds)
                destroyArr.append(rid);
            setArgs.insert("destroy", destroyArr);
        } else {
            const QJsonObject preMbObj = payloadObj.value("preMailboxIds").toObject();
            QJsonObject updateMap;
            for (const QString &rid : op.targetIds) {
                QStringList currentMbs;
                if (preMbObj.contains(rid)) {
                    for (const auto &v : preMbObj.value(rid).toArray())
                        currentMbs << v.toString();
                } else if (m_db) {
                    const MessageRecord msg = m_db->message(QString("%1::m::%2").arg(m_account.id, rid));
                    currentMbs = msg.remoteMailboxIds;
                }
                const QJsonObject patch = buildEmailPatch(op.opType, currentMbs, inboxId, archiveId,
                                                          trashId, junkId, targetLabelId);
                if (!patch.isEmpty())
                    updateMap.insert(rid, patch);
            }
            if (updateMap.isEmpty()) {
                cb({MutationOutcome::RejectedError, tr("Target mailbox for %1 was not found on Fastmail.").arg(op.opType)});
                return;
            }
            setArgs.insert("update", updateMap);
        }

        QJsonArray calls;
        calls.append(QJsonArray{"Email/set", setArgs, "mut"});

        callJmap(calls, [this, op, cb = std::move(cb)](bool ok2, const QJsonArray &resps, const QString &err2,
                                                      bool authErr2, bool netErr2) mutable {
            if (!ok2) {
                cb(outcomeForJmapFailure(err2, authErr2, netErr2));
                return;
            }

            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() < 2)
                    continue;
                if (arr[0].toString() == "error") {
                    cb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("JMAP mutation rejected."))});
                    return;
                }
                if (arr[0].toString() == "Email/set") {
                    const QJsonObject args = arr[1].toObject();
                    if (op.opType == "purge") {
                        const QJsonObject notDestroyed = args.value("notDestroyed").toObject();
                        if (!notDestroyed.isEmpty()) {
                            const QString firstKey = notDestroyed.keys().first();
                            cb({MutationOutcome::RejectedError,
                                formatJmapError(notDestroyed.value(firstKey).toObject(), tr("Fastmail refused to purge message."))});
                            return;
                        }
                        const QJsonArray destroyed = args.value("destroyed").toArray();
                        QSet<QString> done;
                        for (const auto &v : destroyed)
                            done.insert(v.toString());
                        for (const QString &rid : op.targetIds) {
                            if (!done.contains(rid)) {
                                cb({MutationOutcome::RejectedError, tr("Fastmail did not confirm deletion of all messages.")});
                                return;
                            }
                        }
                        cb({MutationOutcome::Succeeded, {}});
                        return;
                    } else {
                        const QJsonObject notUpdated = args.value("notUpdated").toObject();
                        if (!notUpdated.isEmpty()) {
                            const QString firstKey = notUpdated.keys().first();
                            cb({MutationOutcome::RejectedError,
                                formatJmapError(notUpdated.value(firstKey).toObject(), tr("Fastmail rejected the update."))});
                            return;
                        }
                        const QJsonObject updated = args.value("updated").toObject();
                        for (const QString &rid : op.targetIds) {
                            if (!updated.contains(rid)) {
                                cb({MutationOutcome::RejectedError, tr("Fastmail did not confirm update of message %1.").arg(rid)});
                                return;
                            }
                        }
                        cb({MutationOutcome::Succeeded, {}});
                        return;
                    }
                }
            }
            cb({MutationOutcome::RejectedError, tr("Missing Email/set confirmation from Fastmail.")});
        });
    });
}

void JmapProvider::sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                               std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) {
    ensureSession([this, draft, identity, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err}, {});
            return;
        }
        if (!m_session.supportsSubmission) {
            cb({MutationOutcome::RejectedError, tr("This Fastmail API token lacks Email Submission permission.")}, {});
            return;
        }

        const QString draftsId = m_db ? m_db->mailboxByRole(m_account.id, "drafts").remoteId : QString();
        const QString sentId = m_db ? m_db->mailboxByRole(m_account.id, "sent").remoteId : QString();
        if (draftsId.isEmpty() || sentId.isEmpty()) {
            cb({MutationOutcome::RejectedError, tr("Fastmail Drafts or Sent mailbox was not synced yet.")}, {});
            return;
        }

        // Upload attachments first, sequentially via recursive helper.
        struct UploadedAtt {
            QString blobId;
            QString type;
            QString name;
            qint64 size = 0;
        };
        auto uploaded = std::make_shared<QList<UploadedAtt>>();
        auto uploadNext = std::make_shared<std::function<void(int)>>();
        *uploadNext = [this, draft, identity, draftsId, sentId, uploaded, uploadNext, cb](int index) mutable {
            if (index >= draft.attachmentPaths.size()) {
                QJsonObject emailObj;
                QJsonObject draftBoxes;
                draftBoxes.insert(draftsId, true);
                emailObj["mailboxIds"] = draftBoxes;
                emailObj["keywords"] = QJsonObject{{"$draft", true}, {"$seen", true}};
                emailObj["from"] = toJmapAddresses({EmailAddress{identity.name, identity.email}});
                emailObj["to"] = toJmapAddresses(draft.to);
                if (!draft.cc.isEmpty())
                    emailObj["cc"] = toJmapAddresses(draft.cc);
                if (!draft.bcc.isEmpty())
                    emailObj["bcc"] = toJmapAddresses(draft.bcc);
                emailObj["subject"] = draft.subject;
                if (!draft.replyToMessageId.isEmpty()) {
                    QString inRep = draft.replyToMessageId.trimmed();
                    if (inRep.startsWith('<') && inRep.endsWith('>') && inRep.size() > 2)
                        inRep = inRep.mid(1, inRep.size() - 2);
                    if (!inRep.isEmpty())
                        emailObj["inReplyTo"] = QJsonArray{inRep};
                }

                QString plain = draft.bodyText;
                if (plain.isEmpty() && !draft.bodyHtml.isEmpty())
                    plain = HtmlSanitizer::htmlToPlainText(draft.bodyHtml);

                QJsonObject bodyValues;
                bodyValues["text"] = QJsonObject{{"value", plain}};
                emailObj["textBody"] = QJsonArray{QJsonObject{{"partId", "text"}, {"type", "text/plain"}}};
                if (!draft.bodyHtml.isEmpty()) {
                    bodyValues["html"] = QJsonObject{{"value", draft.bodyHtml}};
                    emailObj["htmlBody"] = QJsonArray{QJsonObject{{"partId", "html"}, {"type", "text/html"}}};
                }
                emailObj["bodyValues"] = bodyValues;

                if (!uploaded->isEmpty()) {
                    QJsonArray atts;
                    for (const auto &u : *uploaded) {
                        atts.append(QJsonObject{
                            {"blobId", u.blobId},
                            {"type", u.type},
                            {"name", u.name},
                            {"disposition", "attachment"},
                        });
                    }
                    emailObj["attachments"] = atts;
                }

                QJsonObject onSuccessPatch;
                onSuccessPatch["keywords/$draft"] = QJsonValue::Null;
                onSuccessPatch["mailboxIds/" + escapePointerToken(draftsId)] = QJsonValue::Null;
                onSuccessPatch["mailboxIds/" + escapePointerToken(sentId)] = true;

                QJsonObject submissionCreate;
                submissionCreate["identityId"] = identity.remoteId;
                submissionCreate["emailId"] = "#draftMsg";

                QJsonArray calls;
                calls.append(QJsonArray{
                    "Email/set",
                    QJsonObject{{"accountId", m_session.mailAccountId},
                                {"create", QJsonObject{{"draftMsg", emailObj}}}},
                    "ec"});
                calls.append(QJsonArray{
                    "EmailSubmission/set",
                    QJsonObject{
                        {"accountId", m_session.mailAccountId},
                        {"create", QJsonObject{{"sub0", submissionCreate}}},
                        {"onSuccessUpdateEmail", QJsonObject{{"#sub0", onSuccessPatch}}},
                    },
                    "sc"});

                callJmap(calls, [this, draft, cb](bool ok2, const QJsonArray &resps, const QString &err2,
                                                  bool authErr2, bool netErr2) mutable {
                    if (!ok2) {
                        cb({authErr2 ? MutationOutcome::AuthError
                                     : (netErr2 ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                            err2},
                           {});
                        return;
                    }
                    QString createdEmailId;
                    bool subOk = false;
                    for (const auto &r : resps) {
                        const auto arr = r.toArray();
                        if (arr.size() < 2)
                            continue;
                        if (arr[0].toString() == "error") {
                            cb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("Send rejected."))}, {});
                            return;
                        }
                        if (arr[0].toString() == "Email/set") {
                            const auto notCreated = arr[1].toObject().value("notCreated").toObject();
                            if (!notCreated.isEmpty()) {
                                cb({MutationOutcome::RejectedError,
                                    formatJmapError(notCreated.value("draftMsg").toObject(), tr("Could not create message."))},
                                   {});
                                return;
                            }
                            createdEmailId = arr[1].toObject().value("created").toObject().value("draftMsg").toObject().value("id").toString();
                        } else if (arr[0].toString() == "EmailSubmission/set") {
                            const auto notCreated = arr[1].toObject().value("notCreated").toObject();
                            if (!notCreated.isEmpty()) {
                                cb({MutationOutcome::RejectedError,
                                    formatJmapError(notCreated.value("sub0").toObject(), tr("Fastmail refused to send message."))},
                                   {});
                                return;
                            }
                            if (arr[1].toObject().value("created").toObject().contains("sub0"))
                                subOk = true;
                        }
                    }
                    if (subOk) {
                        if (!draft.remoteDraftId.isEmpty()
                            && !draft.remoteDraftId.startsWith("local_draft_")
                            && draft.remoteDraftId != createdEmailId) {
                            deleteDraft(draft.remoteDraftId, [cb = std::move(cb), createdEmailId](const MutationOutcome &) mutable {
                                cb({MutationOutcome::Succeeded, {}}, createdEmailId);
                            });
                        } else {
                            cb({MutationOutcome::Succeeded, {}}, createdEmailId);
                        }
                    } else {
                        cb({MutationOutcome::RejectedError, tr("Fastmail did not confirm email submission.")}, {});
                    }
                });
                return;
            }

            const QString path = draft.attachmentPaths.at(index);
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                cb({MutationOutcome::RejectedError, tr("Cannot read attachment %1").arg(path)}, {});
                return;
            }
            const QByteArray bytes = file.readAll();
            const QFileInfo fi(path);
            const QString mime = QMimeDatabase().mimeTypeForFile(fi).name();
            QString upUrl = m_session.uploadUrl;
            upUrl.replace("{accountId}", QUrl::toPercentEncoding(m_session.mailAccountId));

            QNetworkRequest req{QUrl(upUrl)};
            req.setRawHeader("Authorization", authHeaderValue());
            req.setHeader(QNetworkRequest::ContentTypeHeader, mime);
            req.setTransferTimeout(60000);
            QNetworkReply *reply = m_nam.post(req, bytes);
            connect(reply, &QNetworkReply::finished, this, [reply, mime, fi, index, uploaded, uploadNext, cb]() mutable {
                reply->deleteLater();
                if (reply->error() != QNetworkReply::NoError) {
                    cb({MutationOutcome::RetryableError, reply->errorString()}, {});
                    return;
                }
                const auto doc = QJsonDocument::fromJson(reply->readAll()).object();
                const QString blobId = doc.value("blobId").toString();
                if (blobId.isEmpty()) {
                    cb({MutationOutcome::RejectedError, tr("Fastmail upload failed.")}, {});
                    return;
                }
                uploaded->append({blobId, mime, fi.fileName(), doc.value("size").toInteger()});
                (*uploadNext)(index + 1);
            });
        };
        (*uploadNext)(0);
    });
}

void JmapProvider::saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                             std::function<void(const MutationOutcome &outcome, const QString &savedRemoteId,
                                                const QString &savedRemoteThreadId)> cb) {
    ensureSession([this, draft, identity, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err}, {}, {});
            return;
        }
        const QString draftsId = m_db ? m_db->mailboxByRole(m_account.id, "drafts").remoteId : QString();
        if (draftsId.isEmpty()) {
            cb({MutationOutcome::RejectedError, tr("Fastmail Drafts or Sent mailbox was not synced yet.")}, {}, {});
            return;
        }

        struct UploadedAtt {
            QString blobId;
            QString type;
            QString name;
            qint64 size = 0;
        };
        auto uploaded = std::make_shared<QList<UploadedAtt>>();
        auto uploadNext = std::make_shared<std::function<void(int)>>();
        *uploadNext = [this, draft, identity, draftsId, uploaded, uploadNext, cb](int index) mutable {
            if (index >= draft.attachmentPaths.size()) {
                QJsonObject emailObj;
                QJsonObject draftBoxes;
                draftBoxes.insert(draftsId, true);
                emailObj["mailboxIds"] = draftBoxes;
                emailObj["keywords"] = QJsonObject{{"$draft", true}, {"$seen", true}};
                emailObj["from"] = toJmapAddresses({EmailAddress{identity.name, identity.email}});
                if (!draft.to.isEmpty())
                    emailObj["to"] = toJmapAddresses(draft.to);
                if (!draft.cc.isEmpty())
                    emailObj["cc"] = toJmapAddresses(draft.cc);
                if (!draft.bcc.isEmpty())
                    emailObj["bcc"] = toJmapAddresses(draft.bcc);
                emailObj["subject"] = draft.subject;
                if (!draft.replyToMessageId.isEmpty()) {
                    QString inRep = draft.replyToMessageId.trimmed();
                    if (inRep.startsWith('<') && inRep.endsWith('>') && inRep.size() > 2)
                        inRep = inRep.mid(1, inRep.size() - 2);
                    if (!inRep.isEmpty())
                        emailObj["inReplyTo"] = QJsonArray{inRep};
                }

                QString plain = draft.bodyText;
                if (plain.isEmpty() && !draft.bodyHtml.isEmpty())
                    plain = HtmlSanitizer::htmlToPlainText(draft.bodyHtml);

                QJsonObject bodyValues;
                bodyValues["text"] = QJsonObject{{"value", plain}};
                emailObj["textBody"] = QJsonArray{QJsonObject{{"partId", "text"}, {"type", "text/plain"}}};
                if (!draft.bodyHtml.isEmpty()) {
                    bodyValues["html"] = QJsonObject{{"value", draft.bodyHtml}};
                    emailObj["htmlBody"] = QJsonArray{QJsonObject{{"partId", "html"}, {"type", "text/html"}}};
                }
                emailObj["bodyValues"] = bodyValues;

                if (!uploaded->isEmpty()) {
                    QJsonArray atts;
                    for (const auto &u : *uploaded) {
                        atts.append(QJsonObject{
                            {"blobId", u.blobId},
                            {"type", u.type},
                            {"name", u.name},
                            {"disposition", "attachment"},
                        });
                    }
                    emailObj["attachments"] = atts;
                }

                QJsonArray calls;
                calls.append(QJsonArray{
                    "Email/set",
                    QJsonObject{{"accountId", m_session.mailAccountId},
                                {"create", QJsonObject{{"draftMsg", emailObj}}}},
                    "ds"});

                callJmap(calls, [this, draft, cb](bool ok2, const QJsonArray &resps, const QString &err2,
                                                  bool authErr2, bool netErr2) mutable {
                    if (!ok2) {
                        cb({authErr2 ? MutationOutcome::AuthError
                                     : (netErr2 ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                            err2},
                           {}, {});
                        return;
                    }
                    QString createdEmailId;
                    QString createdThreadId;
                    for (const auto &r : resps) {
                        const auto arr = r.toArray();
                        if (arr.size() < 2)
                            continue;
                        if (arr[0].toString() == "error") {
                            cb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("Could not create message."))}, {}, {});
                            return;
                        }
                        if (arr[0].toString() == "Email/set") {
                            const auto notCreated = arr[1].toObject().value("notCreated").toObject();
                            if (!notCreated.isEmpty()) {
                                cb({MutationOutcome::RejectedError,
                                    formatJmapError(notCreated.value("draftMsg").toObject(), tr("Could not create message."))},
                                   {}, {});
                                return;
                            }
                            const QJsonObject created = arr[1].toObject().value("created").toObject().value("draftMsg").toObject();
                            createdEmailId = created.value("id").toString();
                            createdThreadId = created.value("threadId").toString();
                        }
                    }
                    if (createdEmailId.isEmpty()) {
                        cb({MutationOutcome::RejectedError, tr("Could not create message.")}, {}, {});
                        return;
                    }
                    if (!draft.remoteDraftId.isEmpty()
                        && !draft.remoteDraftId.startsWith("local_draft_")
                        && draft.remoteDraftId != createdEmailId) {
                        deleteDraft(draft.remoteDraftId, [cb = std::move(cb), createdEmailId, createdThreadId](const MutationOutcome &) mutable {
                            cb({MutationOutcome::Succeeded, {}}, createdEmailId, createdThreadId);
                        });
                    } else {
                        cb({MutationOutcome::Succeeded, {}}, createdEmailId, createdThreadId);
                    }
                });
                return;
            }

            const QString path = draft.attachmentPaths.at(index);
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                cb({MutationOutcome::RejectedError, tr("Cannot read attachment %1").arg(path)}, {}, {});
                return;
            }
            const QByteArray bytes = file.readAll();
            const QFileInfo fi(path);
            const QString mime = QMimeDatabase().mimeTypeForFile(fi).name();
            QString upUrl = m_session.uploadUrl;
            upUrl.replace("{accountId}", QUrl::toPercentEncoding(m_session.mailAccountId));

            QNetworkRequest req{QUrl(upUrl)};
            req.setRawHeader("Authorization", authHeaderValue());
            req.setHeader(QNetworkRequest::ContentTypeHeader, mime);
            req.setTransferTimeout(60000);
            QNetworkReply *reply = m_nam.post(req, bytes);
            connect(reply, &QNetworkReply::finished, this, [reply, mime, fi, index, uploaded, uploadNext, cb]() mutable {
                reply->deleteLater();
                if (reply->error() != QNetworkReply::NoError) {
                    cb({MutationOutcome::RetryableError, reply->errorString()}, {}, {});
                    return;
                }
                const auto doc = QJsonDocument::fromJson(reply->readAll()).object();
                const QString blobId = doc.value("blobId").toString();
                if (blobId.isEmpty()) {
                    cb({MutationOutcome::RejectedError, tr("Fastmail upload failed.")}, {}, {});
                    return;
                }
                uploaded->append({blobId, mime, fi.fileName(), doc.value("size").toInteger()});
                (*uploadNext)(index + 1);
            });
        };
        (*uploadNext)(0);
    });
}

void JmapProvider::deleteDraft(const QString &remoteDraftId,
                               std::function<void(const MutationOutcome &outcome)> cb) {
    if (remoteDraftId.isEmpty() || remoteDraftId.startsWith("local_draft_")) {
        cb({MutationOutcome::Succeeded, {}});
        return;
    }
    ensureSession([this, remoteDraftId, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err});
            return;
        }
        QJsonArray calls;
        calls.append(QJsonArray{
            "Email/set",
            QJsonObject{{"accountId", m_session.mailAccountId},
                        {"destroy", QJsonArray{remoteDraftId}}},
            "dd"});
        callJmap(calls, [remoteDraftId, cb = std::move(cb)](bool ok2, const QJsonArray &resps, const QString &err2,
                                                            bool authErr2, bool netErr2) mutable {
            if (!ok2) {
                cb({authErr2 ? MutationOutcome::AuthError
                             : (netErr2 ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                    err2});
                return;
            }
            for (const auto &r : resps) {
                const auto arr = r.toArray();
                if (arr.size() < 2)
                    continue;
                if (arr[0].toString() == "error") {
                    cb({MutationOutcome::RejectedError, formatJmapError(arr[1].toObject(), tr("Fastmail refused to purge message."))});
                    return;
                }
                if (arr[0].toString() == "Email/set") {
                    const QJsonObject notDestroyed = arr[1].toObject().value("notDestroyed").toObject();
                    if (notDestroyed.contains(remoteDraftId)) {
                        const QJsonObject errObj = notDestroyed.value(remoteDraftId).toObject();
                        if (errObj.value("type").toString() != "notFound") {
                            cb({MutationOutcome::RejectedError, formatJmapError(errObj, tr("Fastmail refused to purge message."))});
                            return;
                        }
                    }
                }
            }
            cb({MutationOutcome::Succeeded, {}});
        });
    });
}

void JmapProvider::startPush() {
    m_pushEnabled = true;
    openEventSource();
}

void JmapProvider::stopPush() {
    m_pushEnabled = false;
    m_sseOpening = false;
    m_pushReconnectTimer.stop();
    m_sseWatchdogTimer.stop();
    if (m_sseReply) {
        m_sseReply->disconnect(this);
        m_sseReply->abort();
        m_sseReply->deleteLater();
        m_sseReply = nullptr;
    }
}

void JmapProvider::resetConnections() {
    m_nam.clearConnectionCache();
    m_pushBackoffMs = m_pushBackoffInitialMs;
    m_pushReconnectTimer.stop();
    m_sseWatchdogTimer.stop();
    m_sseOpening = false;
    if (m_sseReply) {
        m_sseReply->disconnect(this);
        m_sseReply->abort();
        m_sseReply->deleteLater();
        m_sseReply = nullptr;
    }
    if (m_pushEnabled) {
        m_sseNeedsCatchupSync = true;
        openEventSource();
    }
}

void JmapProvider::schedulePushReconnect() {
    if (!m_pushEnabled)
        return;
    m_pushReconnectTimer.start(m_pushBackoffMs);
    m_pushBackoffMs = std::min(m_pushBackoffMs * 2, 60000);
}

void JmapProvider::openEventSource() {
    if (!m_pushEnabled || m_sseReply || m_sseOpening)
        return;
    m_sseOpening = true;
    ensureSession([this](bool ok, const QString &, bool authError) {
        m_sseOpening = false;
        if (!m_pushEnabled)
            return;
        if (!ok) {
            m_sseNeedsCatchupSync = true;
            if (!authError)
                schedulePushReconnect();
            return;
        }
        if (m_session.eventSourceUrl.isEmpty() || m_sseReply)
            return;

        QString sseUrl = m_session.eventSourceUrl;
        sseUrl.replace("{types}", "Email,Mailbox");
        sseUrl.replace("{closeafter}", "no");
        sseUrl.replace("{ping}", "60");

        QNetworkRequest req{QUrl(sseUrl)};
        req.setRawHeader("Authorization", authHeaderValue());
        req.setRawHeader("Accept", "text/event-stream");
        req.setRawHeader("Cache-Control", "no-cache");

        m_sseBuffer.clear();
        m_sseReply = m_nam.get(req);
        m_sseWatchdogTimer.start(m_sseWatchdogTimeoutMs);

        auto markAlive = [this]() {
            if (!m_sseReply)
                return;
            m_sseWatchdogTimer.start(m_sseWatchdogTimeoutMs);
            m_pushBackoffMs = m_pushBackoffInitialMs;
            m_sseEverConnected = true;
            if (m_sseNeedsCatchupSync) {
                m_sseNeedsCatchupSync = false;
                emit pushChangesDetected();
            }
        };

        connect(m_sseReply, &QNetworkReply::metaDataChanged, this, [this, markAlive] {
            if (!m_sseReply)
                return;
            const int status = m_sseReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status >= 200 && status < 300)
                markAlive();
        });
        connect(m_sseReply, &QNetworkReply::readyRead, this, [this, markAlive] {
            if (!m_sseReply)
                return;
            markAlive();
            m_sseBuffer += m_sseReply->readAll();
            while (true) {
                int idx = m_sseBuffer.indexOf("\n\n");
                int sepLen = 2;
                const int crIdx = m_sseBuffer.indexOf("\r\n\r\n");
                if (crIdx >= 0 && (idx < 0 || crIdx < idx)) {
                    idx = crIdx;
                    sepLen = 4;
                }
                if (idx < 0)
                    break;
                const QByteArray eventBlock = m_sseBuffer.left(idx);
                m_sseBuffer.remove(0, idx + sepLen);
                const QList<QByteArray> lines = eventBlock.split('\n');
                QString eventType;
                QByteArray data;
                for (QByteArray line : lines) {
                    if (line.endsWith('\r'))
                        line.chop(1);
                    if (line.startsWith("event:"))
                        eventType = QString::fromUtf8(line.mid(6)).trimmed();
                    else if (line.startsWith("data:"))
                        data += line.mid(5).trimmed();
                }
                if (eventType == "state" && !data.isEmpty()) {
                    const auto doc = QJsonDocument::fromJson(data).object();
                    const auto changed = doc.value("changed").toObject();
                    if (changed.contains(m_session.mailAccountId))
                        emit pushChangesDetected();
                }
            }
        });
        connect(m_sseReply, &QNetworkReply::finished, this, [this] {
            m_sseWatchdogTimer.stop();
            bool authErr = false;
            if (m_sseReply) {
                const int status = m_sseReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (status == 401 || status == 403) {
                    m_session.valid = false;
                    authErr = true;
                }
                if (m_sseReply->error() != QNetworkReply::NoError)
                    m_nam.clearConnectionCache();
                m_sseReply->deleteLater();
                m_sseReply = nullptr;
            }
            if (m_sseEverConnected)
                m_sseNeedsCatchupSync = true;
            if (!authErr)
                schedulePushReconnect();
        });
    });
}
