#include "gmail_api_provider.h"
#include "html_sanitizer.h"
#include "mime_codec.h"
#include "otp_detector.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <memory>

namespace {

QByteArray decodeBase64Url(const QString &input) {
    return QByteArray::fromBase64(input.toLatin1(), QByteArray::Base64UrlEncoding);
}

QString findHeader(const QJsonArray &headers, const QString &name) {
    for (const auto &v : headers) {
        const auto o = v.toObject();
        if (o.value("name").toString().compare(name, Qt::CaseInsensitive) == 0)
            return o.value("value").toString();
    }
    return {};
}

void walkGmailPayload(const QJsonObject &part, QString &plainText, QString &htmlText,
                      QHash<QString, MimeInlinePart> &inlineParts,
                      QList<AttachmentRecord> &attachments, const QString &msgLocalId,
                      int &attIndex) {
    const QString mimeType = part.value("mimeType").toString().toLower();
    const QString filename = part.value("filename").toString();
    const QJsonObject body = part.value("body").toObject();
    const QString partId = part.value("partId").toString();
    const QJsonArray headers = part.value("headers").toArray();

    QString cid = findHeader(headers, "Content-ID").trimmed();
    if (cid.startsWith('<') && cid.endsWith('>') && cid.size() >= 2)
        cid = cid.mid(1, cid.size() - 2);
    const QString disp = findHeader(headers, "Content-Disposition").section(';', 0, 0).trimmed().toLower();

    if (mimeType.startsWith("multipart/")) {
        for (const auto &sub : part.value("parts").toArray())
            walkGmailPayload(sub.toObject(), plainText, htmlText, inlineParts, attachments, msgLocalId, attIndex);
        return;
    }

    const QByteArray rawData = body.contains("data") ? decodeBase64Url(body.value("data").toString()) : QByteArray();

    if (!cid.isEmpty() && mimeType.startsWith("image/") && !rawData.isEmpty()) {
        inlineParts.insert(cid, MimeInlinePart{cid, mimeType, rawData});
    }

    if (!filename.isEmpty() || disp == "attachment" || body.contains("attachmentId")) {
        AttachmentRecord att;
        att.id = QString("%1::a::%2").arg(msgLocalId).arg(attIndex++);
        att.messageId = msgLocalId;
        att.partId = partId;
        att.blobId = body.value("attachmentId").toString();
        att.filename = filename.isEmpty() ? QString("attachment-%1").arg(attIndex) : filename;
        att.mimeType = mimeType.isEmpty() ? QString("application/octet-stream") : mimeType;
        att.sizeBytes = body.value("size").toInteger();
        att.contentId = cid;
        att.isInline = (disp == "inline" && !cid.isEmpty());
        attachments << att;
        return;
    }

    if (mimeType == "text/plain" && plainText.isEmpty() && !rawData.isEmpty()) {
        plainText = QString::fromUtf8(rawData);
    } else if (mimeType == "text/html" && htmlText.isEmpty() && !rawData.isEmpty()) {
        htmlText = QString::fromUtf8(rawData);
    }
}

QString unescapeBasicHtmlEntities(QString s) {
    s.replace("&#39;", "'").replace("&quot;", "\"").replace("&amp;", "&")
     .replace("&lt;", "<").replace("&gt;", ">");
    return s;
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

QStringList filterUncachedThreadIds(const QJsonObject &thList, const DbStore *db, const QString &accountId) {
    QStringList missing;
    for (const auto &tv : thList.value("threads").toArray()) {
        const QString tid = tv.toObject().value("id").toString();
        if (!tid.isEmpty() && (!db || db->threadByRemoteId(accountId, tid).messageCount == 0))
            missing << tid;
    }
    return missing;
}

MutationOutcome outcomeForApiFailure(const QString &err, bool authErr, bool netErr) {
    if (authErr)
        return {MutationOutcome::AuthError, err};
    if (netErr)
        return {MutationOutcome::RetryableError, err};
    return {MutationOutcome::RejectedError, err};
}

} // namespace

GmailApiProvider::GmailApiProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent)
    : MailProvider(parent), m_account(account), m_db(db), m_secrets(secrets) {
    m_syncTimer.setInterval(90000);
    connect(&m_syncTimer, &QTimer::timeout, this, &MailProvider::pushChangesDetected);
}

GmailApiProvider::~GmailApiProvider() {
    stopPush();
}

QString GmailApiProvider::mapSystemLabelRole(const QString &gmailLabelId) {
    if (gmailLabelId == "INBOX")
        return "inbox";
    if (gmailLabelId == "SENT")
        return "sent";
    if (gmailLabelId == "DRAFT")
        return "drafts";
    if (gmailLabelId == "TRASH")
        return "trash";
    if (gmailLabelId == "SPAM")
        return "junk";
    if (gmailLabelId == "STARRED")
        return "starred";
    return {};
}

QString GmailApiProvider::apiBase() const {
    if (!m_account.serverUrl.trimmed().isEmpty()) {
        QString base = m_account.serverUrl.trimmed();
        while (base.endsWith('/'))
            base.chop(1);
        return base;
    }
    return "https://gmail.googleapis.com/gmail/v1/users/me";
}

bool GmailApiProvider::isLoopbackApi() const {
    const QString host = QUrl(apiBase()).host().toLower();
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

void GmailApiProvider::withAccessToken(TokenCallback cb) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_accessToken.isEmpty() && now + 60000 < m_tokenExpiresAtMs) {
        cb(true, m_accessToken, {}, false);
        return;
    }

    if (m_secrets) {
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

        m_oauth.refreshAccessToken(clientId, clientSecret, refresh,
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
        return;
    }
    cb(false, {}, tr("No credential store available."), true);
}

void GmailApiProvider::apiRequest(const QString &method, const QString &path, const QByteArray &body, ApiCallback cb) {
    apiRequestAttempt(method, path, body, 0, std::move(cb));
}

void GmailApiProvider::apiRequestAttempt(const QString &method, const QString &path, const QByteArray &body,
                                         int attempt, ApiCallback cb) {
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
        if (!body.isEmpty() || method == "POST" || method == "PUT")
            req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setTransferTimeout(25000);

        QNetworkReply *reply = nullptr;
        if (method == "GET")
            reply = m_nam.get(req);
        else if (method == "POST")
            reply = m_nam.post(req, body);
        else if (method == "PUT")
            reply = m_nam.put(req, body);
        else if (method == "DELETE")
            reply = m_nam.deleteResource(req);
        else
            reply = m_nam.sendCustomRequest(req, method.toLatin1(), body);

        connect(reply, &QNetworkReply::finished, this, [this, reply, method, path, body, attempt, cb = std::move(cb)]() mutable {
            reply->deleteLater();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray retryAfterHdr = reply->rawHeader("Retry-After");
            const QByteArray raw = reply->readAll();
            const QJsonObject obj = QJsonDocument::fromJson(raw).object();
            const QString apiMsg = obj.value("error").toObject().value("message").toString();

            if (isRateLimitOrQuotaError(status, obj, apiMsg)) {
                const QString msg = apiMsg.isEmpty() ? tr("Gmail API error HTTP %1").arg(status) : apiMsg;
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
                    QTimer::singleShot(delayMs, this, [this, method, path, body, attempt, cb = std::move(cb)]() mutable {
                        apiRequestAttempt(method, path, body, attempt + 1, std::move(cb));
                    });
                    return;
                }
                cb(false, status, obj, msg, false, true);
                return;
            }
            if (status == 401) {
                m_accessToken.clear();
                m_tokenExpiresAtMs = 0;
                const bool hasRefresh = m_secrets && !m_secrets->loadSecret(m_account.id, "gmail_refresh_token").trimmed().isEmpty();
                if (attempt == 0 && hasRefresh) {
                    apiRequestAttempt(method, path, body, attempt + 1, std::move(cb));
                    return;
                }
                const QString msg = apiMsg.isEmpty() ? tr("Gmail authorization rejected (HTTP %1).").arg(status) : apiMsg;
                cb(false, status, obj, msg, true, false);
                return;
            }
            if (status == 403) {
                m_accessToken.clear();
                m_tokenExpiresAtMs = 0;
                const QString msg = apiMsg.isEmpty() ? tr("Gmail authorization rejected (HTTP %1).").arg(status) : apiMsg;
                cb(false, status, obj, msg, true, false);
                return;
            }
            if (status >= 400) {
                const QString msg = apiMsg.isEmpty() ? tr("Gmail API error HTTP %1").arg(status) : apiMsg;
                cb(false, status, obj, msg, false, status >= 500);
                return;
            }
            if (reply->error() != QNetworkReply::NoError) {
                m_nam.clearConnectionCache();
                cb(false, status, obj, reply->errorString(), false, true);
                return;
            }
            cb(true, status, obj, {}, false, false);
        });
    });
}

void GmailApiProvider::testConnection(std::function<void(bool ok, const QString &error, bool authError)> cb) {
    apiRequest("GET", "/profile", {}, [cb = std::move(cb)](bool ok, int, const QJsonObject &, const QString &err, bool authErr, bool) mutable {
        cb(ok, err, authErr);
    });
}

void GmailApiProvider::processLabelsJson(const QJsonArray &labels) {
    static const QSet<QString> hiddenSystem{"UNREAD", "IMPORTANT", "CHAT", "CATEGORY_PERSONAL",
                                           "CATEGORY_SOCIAL", "CATEGORY_PROMOTIONS", "CATEGORY_UPDATES",
                                           "CATEGORY_FORUMS"};
    QList<MailboxRecord> out;
    int sortOrder = 10;
    for (const auto &v : labels) {
        const auto o = v.toObject();
        const QString rid = o.value("id").toString();
        if (hiddenSystem.contains(rid))
            continue;
        MailboxRecord mb;
        mb.accountId = m_account.id;
        mb.remoteId = rid;
        mb.id = QString("%1::mb::%2").arg(m_account.id, rid);
        mb.role = mapSystemLabelRole(rid);
        mb.name = o.value("name").toString();
        if (mb.role == "inbox") mb.name = "Inbox";
        else if (mb.role == "sent") mb.name = "Sent";
        else if (mb.role == "drafts") mb.name = "Drafts";
        else if (mb.role == "trash") mb.name = "Trash";
        else if (mb.role == "junk") mb.name = "Spam";
        else if (mb.role == "starred") mb.name = "Starred";

        if (mb.name.contains('/')) {
            mb.fullPath = mb.name.split('/').join(" / ");
            mb.parentRemoteId = mb.name.section('/', 0, -2);
            mb.name = mb.name.section('/', -1, -1);
        } else {
            mb.fullPath = mb.name;
        }
        mb.color = o.value("color").toObject().value("backgroundColor").toString();
        mb.totalCount = o.value("messagesTotal").toInt();
        mb.unreadCount = o.value("messagesUnread").toInt();
        mb.sortOrder = mb.role.isEmpty() ? sortOrder++ : 0;
        out << mb;
    }
    if (m_db)
        m_db->upsertMailboxes(m_account.id, out, true);
}

void GmailApiProvider::processSendAsJson(const QJsonArray &sendAs) {
    QList<IdentityRecord> out;
    for (const auto &v : sendAs) {
        const auto o = v.toObject();
        IdentityRecord id;
        id.accountId = m_account.id;
        id.remoteId = o.value("sendAsEmail").toString();
        id.id = QString("%1::id::%2").arg(m_account.id, id.remoteId);
        id.name = o.value("displayName").toString();
        id.email = id.remoteId;
        id.replyTo = o.value("replyToAddress").toString();
        id.signatureHtml = o.value("signature").toString();
        id.isDefault = o.value("isDefault").toBool(false);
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

MessageRecord GmailApiProvider::messageJsonToRecord(const QJsonObject &msgObj) const {
    MessageRecord m;
    m.accountId = m_account.id;
    m.remoteId = msgObj.value("id").toString();
    m.remoteThreadId = msgObj.value("threadId").toString();
    if (m.remoteThreadId.isEmpty())
        m.remoteThreadId = m.remoteId;
    m.id = QString("%1::m::%2").arg(m_account.id, m.remoteId);
    m.threadId = QString("%1::t::%2").arg(m_account.id, m.remoteThreadId);

    const QJsonObject payload = msgObj.value("payload").toObject();
    const QJsonArray headers = payload.value("headers").toArray();
    m.rfcMessageId = findHeader(headers, "Message-ID").trimmed();
    m.inReplyTo = findHeader(headers, "In-Reply-To").trimmed();
    m.referencesHdr = findHeader(headers, "References").trimmed();
    const auto replyToList = MimeCodec::parseAddressList(findHeader(headers, "Reply-To"));
    if (!replyToList.isEmpty())
        m.replyToEmail = replyToList.first().email.trimmed();
    const auto returnPathList = MimeCodec::parseAddressList(findHeader(headers, "Return-Path"));
    if (!returnPathList.isEmpty())
        m.returnPath = returnPathList.first().email.trimmed();
    m.authResults = findHeader(headers, "Authentication-Results").trimmed();
    m.subject = MimeCodec::decodeRfc2047(findHeader(headers, "Subject"));

    const auto fromList = MimeCodec::parseAddressList(findHeader(headers, "From"));
    if (!fromList.isEmpty()) {
        m.fromName = fromList.first().name;
        m.fromEmail = fromList.first().email;
    }
    m.to = MimeCodec::parseAddressList(findHeader(headers, "To"));
    m.cc = MimeCodec::parseAddressList(findHeader(headers, "Cc"));
    m.bcc = MimeCodec::parseAddressList(findHeader(headers, "Bcc"));

    const qint64 internalDate = msgObj.value("internalDate").toString().toLongLong();
    m.dateMs = internalDate > 0 ? internalDate : MimeCodec::parseRfc2822Date(findHeader(headers, "Date"));
    m.sizeBytes = msgObj.value("sizeEstimate").toInteger();

    QSet<QString> labelSet;
    for (const auto &lv : msgObj.value("labelIds").toArray()) {
        const QString lid = lv.toString();
        labelSet.insert(lid);
        m.remoteMailboxIds << lid;
    }
    m.isRead = !labelSet.contains("UNREAD");
    m.isStarred = labelSet.contains("STARRED");
    m.isDraft = labelSet.contains("DRAFT");

    QString plainText;
    QString rawHtml;
    QHash<QString, MimeInlinePart> inlineParts;
    int attIndex = 0;
    walkGmailPayload(payload, plainText, rawHtml, inlineParts, m.attachments, m.id, attIndex);

    m.bodyText = plainText;
    if (!rawHtml.isEmpty()) {
        const auto san = HtmlSanitizer::sanitize(rawHtml, inlineParts);
        m.bodyHtml = san.sanitizedHtml;
        m.hasRemoteImages = san.hasRemoteImages;
    }
    m.snippet = unescapeBasicHtmlEntities(msgObj.value("snippet").toString()).trimmed();
    if (m.snippet.isEmpty())
        m.snippet = MimeCodec::snippetFromBody(m.bodyText, m.bodyHtml);
    m.hasAttachments = !m.attachments.isEmpty();
    return m;
}

void GmailApiProvider::fetchBatchPaced(
    const QStringList &ids, const QString &pathPrefix, bool isThread,
    std::function<void(bool ok, const QList<MessageRecord> &msgs, const QString &error, bool authError)> cb) {
    if (ids.isEmpty()) {
        cb(true, {}, {}, false);
        return;
    }

    struct BatchState {
        QStringList ids;
        int nextIdx = 0;
        int inFlight = 0;
        qint64 nextLaunchAtMs = 0;
        bool dispatchScheduled = false;
        bool completed = false;
        QList<MessageRecord> msgs;
        QString failedErr;
        bool failedAuth = false;
    };

    auto st = std::make_shared<BatchState>();
    st->ids = ids;
    const int spacingMs = isLoopbackApi() ? 0 : 250;
    auto pump = std::make_shared<std::function<void()>>();

    *pump = [this, st, pathPrefix, isThread, spacingMs, pump, cb]() mutable {
        if (st->completed)
            return;
        if ((st->nextIdx >= st->ids.size() || !st->failedErr.isEmpty()) && st->inFlight == 0) {
            st->completed = true;
            cb(st->failedErr.isEmpty(), st->msgs, st->failedErr, st->failedAuth);
            return;
        }
        static constexpr int kMaxConcurrent = 3;
        while (st->inFlight < kMaxConcurrent && st->nextIdx < st->ids.size() && st->failedErr.isEmpty()) {
            if (spacingMs > 0) {
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (now < st->nextLaunchAtMs) {
                    if (!st->dispatchScheduled) {
                        st->dispatchScheduled = true;
                        const int waitMs = static_cast<int>(st->nextLaunchAtMs - now);
                        QTimer::singleShot(waitMs, this, [st, pump]() {
                            st->dispatchScheduled = false;
                            (*pump)();
                        });
                    }
                    break;
                }
                st->nextLaunchAtMs = now + spacingMs;
            }

            const QString id = st->ids.at(st->nextIdx++);
            st->inFlight++;
            apiRequest("GET", QString("%1%2?format=full").arg(pathPrefix, id), {},
                       [this, st, isThread, pump](bool okM, int, const QJsonObject &obj,
                                                  const QString &errM, bool authErrM, bool) mutable {
                           st->inFlight--;
                           if (okM) {
                               if (isThread) {
                                   for (const auto &mv : obj.value("messages").toArray())
                                       st->msgs.append(messageJsonToRecord(mv.toObject()));
                               } else {
                                   st->msgs.append(messageJsonToRecord(obj));
                               }
                           } else if (st->failedErr.isEmpty()) {
                               st->failedErr = errM;
                               st->failedAuth = authErrM;
                           }
                           (*pump)();
                       });
        }
    };
    (*pump)();
}

void GmailApiProvider::fetchThreadsPaced(
    const QStringList &threadIds,
    std::function<void(bool ok, const QList<MessageRecord> &msgs, const QString &error, bool authError)> cb) {
    fetchBatchPaced(threadIds, "/threads/", true, std::move(cb));
}

void GmailApiProvider::fetchMessagesPaced(
    const QStringList &messageIds,
    std::function<void(bool ok, const QList<MessageRecord> &msgs, const QString &error, bool authError)> cb) {
    fetchBatchPaced(messageIds, "/messages/", false, std::move(cb));
}

void GmailApiProvider::refreshInboxLabelCount(std::function<void()> cb) {
    apiRequest("GET", "/labels/INBOX", {}, [this, cb = std::move(cb)](
                                              bool ok, int, const QJsonObject &obj,
                                              const QString &, bool, bool) mutable {
        if (ok && m_db && obj.contains("messagesUnread")) {
            MailboxRecord inbox = m_db->mailboxByRemoteId(m_account.id, "INBOX");
            if (!inbox.id.isEmpty()) {
                inbox.unreadCount = obj.value("messagesUnread").toInt();
                inbox.totalCount = obj.value("messagesTotal").toInt();
                m_db->upsertMailboxes(m_account.id, {inbox}, false);
            }
        }
        cb();
    });
}

void GmailApiProvider::syncInitial(std::function<void(const SyncSummary &summary)> cb) {
    apiRequest("GET", "/profile", {}, [this, cb = std::move(cb)](bool ok, int, const QJsonObject &prof,
                                                                 const QString &err, bool authErr, bool) mutable {
        if (!ok) {
            cb({false, authErr, 0, {}, {}, err});
            return;
        }
        const QString historyId = prof.value("historyId").toString();

        apiRequest("GET", "/labels", {}, [this, historyId, cb = std::move(cb)](bool okL, int, const QJsonObject &lblJson,
                                                                               const QString &errL, bool authErrL, bool) mutable {
            if (!okL) {
                cb({false, authErrL, 0, {}, {}, errL});
                return;
            }
            processLabelsJson(lblJson.value("labels").toArray());

            apiRequest("GET", "/settings/sendAs", {}, [this, historyId, cb = std::move(cb)](
                                                          bool okS, int, const QJsonObject &sendJson,
                                                          const QString &, bool, bool) mutable {
                if (okS)
                    processSendAsJson(sendJson.value("sendAs").toArray());

                apiRequest("GET", "/threads?maxResults=25", {}, [this, historyId, cb = std::move(cb)](
                                                                   bool okT, int, const QJsonObject &thList,
                                                                   const QString &errT, bool authErrT, bool) mutable {
                    if (!okT) {
                        cb({false, authErrT, 0, {}, {}, errT});
                        return;
                    }
                    const QStringList missingThreadIds = filterUncachedThreadIds(thList, m_db, m_account.id);
                    if (missingThreadIds.isEmpty()) {
                        if (m_db)
                            m_db->recalculateMailboxCounts(m_account.id);
                        refreshInboxLabelCount([this, historyId, cb = std::move(cb)]() mutable {
                            if (m_db) {
                                if (!historyId.isEmpty())
                                    m_db->setSyncCursor(m_account.id, "gmail_history_id", historyId);
                                m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                            }
                            cb({true, false, 0, {}, {}, {}});
                        });
                        return;
                    }

                    fetchThreadsPaced(missingThreadIds, [this, historyId, cb = std::move(cb)](
                                                            bool okBatch, const QList<MessageRecord> &msgs,
                                                            const QString &batchErr, bool batchAuthErr) mutable {
                        if (!msgs.isEmpty() && m_db)
                            m_db->upsertMessagesBatch(m_account.id, msgs, true);
                        if (!okBatch) {
                            cb({false, batchAuthErr, 0, {}, {}, batchErr});
                            return;
                        }
                        refreshInboxLabelCount([this, historyId, cb = std::move(cb)]() mutable {
                            if (m_db) {
                                if (!historyId.isEmpty())
                                    m_db->setSyncCursor(m_account.id, "gmail_history_id", historyId);
                                m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                            }
                            cb({true, false, 0, {}, {}, {}});
                        });
                    });
                });
            });
        });
    });
}

void GmailApiProvider::syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) {
    if (remoteMailboxId.isEmpty()) {
        cb({true, false, 0, {}, {}, {}});
        return;
    }
    apiRequest("GET", QString("/threads?labelIds=%1&maxResults=20").arg(QString::fromLatin1(QUrl::toPercentEncoding(remoteMailboxId))),
               {}, [this, cb = std::move(cb)](bool okT, int, const QJsonObject &thList, const QString &errT,
                                             bool authErrT, bool) mutable {
                   if (!okT) {
                       cb({false, authErrT, 0, {}, {}, errT});
                       return;
                   }
                   const QStringList missingThreadIds = filterUncachedThreadIds(thList, m_db, m_account.id);
                   if (missingThreadIds.isEmpty()) {
                       cb({true, false, 0, {}, {}, {}});
                       return;
                   }
                   fetchThreadsPaced(missingThreadIds, [this, cb = std::move(cb)](
                                                           bool okBatch, const QList<MessageRecord> &msgs,
                                                           const QString &batchErr, bool batchAuthErr) mutable {
                       if (!msgs.isEmpty() && m_db)
                           m_db->upsertMessagesBatch(m_account.id, msgs, false);
                       cb({okBatch, batchAuthErr, 0, {}, {}, batchErr});
                   });
               });
}

void GmailApiProvider::syncChanges(std::function<void(const SyncSummary &summary)> cb) {
    const QString cursor = m_db ? m_db->syncCursor(m_account.id, "gmail_history_id") : QString();
    if (cursor.isEmpty()) {
        syncInitial(std::move(cb));
        return;
    }

    apiRequest("GET", "/labels", {}, [this, cursor, cb = std::move(cb)](
                                         bool okL, int, const QJsonObject &lblJson,
                                         const QString &, bool, bool) mutable {
        if (okL)
            processLabelsJson(lblJson.value("labels").toArray());

        struct HistoryAccum {
            QString latestHistoryId;
            QSet<QString> fetchMsgIds;
            QSet<QString> addedMsgIds;
            QStringList deletedMsgIds;
            int pagesFetched = 0;
        };
        auto acc = std::make_shared<HistoryAccum>();
        auto fetchPage = std::make_shared<std::function<void(const QString &)>>();
        auto sharedCb = std::make_shared<std::function<void(const SyncSummary &)>>(std::move(cb));

        *fetchPage = [this, cursor, acc, fetchPage, sharedCb](const QString &pageToken) mutable {
            QString path = QString("/history?startHistoryId=%1").arg(cursor);
            if (!pageToken.isEmpty())
                path += QString("&pageToken=%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(pageToken)));

            apiRequest("GET", path, {},
                       [this, acc, fetchPage, sharedCb](bool ok, int status, const QJsonObject &hist,
                                                        const QString &err, bool authErr, bool) mutable {
                           if (status == 404) {
                               syncInitial(std::move(*sharedCb));
                               return;
                           }
                           if (!ok) {
                               (*sharedCb)({false, authErr, 0, {}, {}, err});
                               return;
                           }
                           const QString pageHistoryId = hist.value("historyId").toString();
                           if (!pageHistoryId.isEmpty())
                               acc->latestHistoryId = pageHistoryId;

                           for (const auto &hv : hist.value("history").toArray()) {
                               const auto h = hv.toObject();
                               for (const auto &av : h.value("messagesAdded").toArray()) {
                                   const QString id = av.toObject().value("message").toObject().value("id").toString();
                                   if (!id.isEmpty()) {
                                       acc->fetchMsgIds.insert(id);
                                       acc->addedMsgIds.insert(id);
                                   }
                               }
                               for (const auto &lv : h.value("labelsAdded").toArray()) {
                                   const QString id = lv.toObject().value("message").toObject().value("id").toString();
                                   if (!id.isEmpty())
                                       acc->fetchMsgIds.insert(id);
                               }
                               for (const auto &lv : h.value("labelsRemoved").toArray()) {
                                   const QString id = lv.toObject().value("message").toObject().value("id").toString();
                                   if (!id.isEmpty())
                                       acc->fetchMsgIds.insert(id);
                               }
                               for (const auto &dv : h.value("messagesDeleted").toArray()) {
                                   const QString id = dv.toObject().value("message").toObject().value("id").toString();
                                   if (!id.isEmpty())
                                       acc->deletedMsgIds << id;
                               }
                           }

                           const QString nextToken = hist.value("nextPageToken").toString();
                           if (!nextToken.isEmpty() && ++acc->pagesFetched < 10) {
                               (*fetchPage)(nextToken);
                               return;
                           }

                           if (m_db && !acc->deletedMsgIds.isEmpty())
                               m_db->deleteMessagesByRemoteIds(m_account.id, acc->deletedMsgIds);

                           if (acc->fetchMsgIds.isEmpty()) {
                               refreshInboxLabelCount([this, newHistoryId = acc->latestHistoryId, sharedCb]() mutable {
                                   if (m_db) {
                                       if (!newHistoryId.isEmpty())
                                           m_db->setSyncCursor(m_account.id, "gmail_history_id", newHistoryId);
                                       m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                                   }
                                   (*sharedCb)({true, false, 0, {}, {}, {}});
                               });
                               return;
                           }

                           const QStringList msgIdList(acc->fetchMsgIds.begin(), acc->fetchMsgIds.end());
                           fetchMessagesPaced(msgIdList, [this, addedMsgIds = acc->addedMsgIds,
                                                          newHistoryId = acc->latestHistoryId, sharedCb](
                                                             bool okBatch, const QList<MessageRecord> &msgs,
                                                             const QString &batchErr, bool batchAuthErr) mutable {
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
                               for (const auto &m : msgs) {
                                   if (addedMsgIds.contains(m.remoteId) && !m.isRead
                                       && m.remoteMailboxIds.contains("INBOX")) {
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
                               if (!msgs.isEmpty() && m_db)
                                   m_db->upsertMessagesBatch(m_account.id, msgs, true);
                               if (!okBatch) {
                                   (*sharedCb)({false, batchAuthErr, 0, {}, {}, batchErr});
                                   return;
                               }
                               refreshInboxLabelCount([this, newHistoryId, newInbox, latestSender, latestSubj,
                                                       latestThreadId, otpCode, otpSender, otpSubj, otpThreadId,
                                                       sharedCb]() mutable {
                                   if (m_db) {
                                       if (!newHistoryId.isEmpty())
                                           m_db->setSyncCursor(m_account.id, "gmail_history_id", newHistoryId);
                                       m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                                   }
                                   (*sharedCb)({true, false, newInbox, latestSender, latestSubj, {},
                                                latestThreadId, otpCode, otpSender, otpSubj, otpThreadId});
                               });
                           });
                       });
        };
        (*fetchPage)({});
    });
}

void GmailApiProvider::resolveInlineCids(const MessageRecord &msg, std::function<void(bool ok, const QString &error)> cb) {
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
        if (cid.isEmpty() || seenCids.contains(cid.toLower()))
            continue;
        if (msg.bodyHtml.contains(cid, Qt::CaseInsensitive)) {
            seenCids.insert(cid.toLower());
            toFetch.append({cid, att});
        }
    }

    if (toFetch.isEmpty()) {
        cb(true, {});
        return;
    }

    auto inlineParts = std::make_shared<QHash<QString, MimeInlinePart>>();
    auto lastErr = std::make_shared<QString>();
    auto fetchNext = std::make_shared<std::function<void(int)>>();

    *fetchNext = [this, msg, toFetch, inlineParts, lastErr, fetchNext, cb = std::move(cb)](int idx) mutable {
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
        apiRequest("GET", QString("/messages/%1/attachments/%2").arg(msg.remoteId, att.blobId), {},
                   [cid, att, idx, inlineParts, lastErr, fetchNext](bool ok, int, const QJsonObject &obj,
                                                                    const QString &err, bool, bool) mutable {
                       if (ok) {
                           const QByteArray bytes = decodeBase64Url(obj.value("data").toString());
                           if (!bytes.isEmpty()) {
                               const QString mime = att.mimeType.isEmpty()
                                                        ? QString("application/octet-stream")
                                                        : att.mimeType;
                               inlineParts->insert(cid, MimeInlinePart{cid, mime, bytes});
                           }
                       } else {
                           *lastErr = err;
                       }
                       (*fetchNext)(idx + 1);
                   });
    };
    (*fetchNext)(0);
}

void GmailApiProvider::fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No DB");
        return;
    }
    const MessageRecord cur = m_db->message(messageId);
    if (cur.remoteId.isEmpty()) {
        cb(false, tr("Message not found."));
        return;
    }
    if (!cur.bodyHtml.isEmpty() || !cur.bodyText.isEmpty()) {
        resolveInlineCids(cur, std::move(cb));
        return;
    }
    apiRequest("GET", QString("/messages/%1?format=full").arg(cur.remoteId), {},
               [this, messageId, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                                     const QString &err, bool, bool) mutable {
                   if (!ok) {
                       cb(false, err);
                       return;
                   }
                   MessageRecord updated = messageJsonToRecord(obj);
                   updated.id = messageId;
                   m_db->updateMessageBody(messageId, updated.bodyText, updated.bodyHtml,
                                           updated.hasRemoteImages, updated.attachments);
                   resolveInlineCids(updated, std::move(cb));
               });
}

void GmailApiProvider::downloadAttachment(const QString &attachmentId, const QString &destPath,
                                          std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No DB");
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
        cb(false, tr("Gmail attachment ID missing."));
        return;
    }
    apiRequest("GET", QString("/messages/%1/attachments/%2").arg(m.remoteId, target.blobId), {},
               [this, attachmentId, destPath, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                                                 const QString &err, bool, bool) mutable {
                   if (!ok) {
                       cb(false, err);
                       return;
                   }
                   const QByteArray data = decodeBase64Url(obj.value("data").toString());
                   QSaveFile out(destPath);
                   out.setDirectWriteFallback(false);
                   if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
                       cb(false, out.errorString());
                       return;
                   }
                   if (m_db)
                       m_db->updateAttachmentCachePath(attachmentId, destPath);
                   cb(true, {});
               });
}

void GmailApiProvider::executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &outcome)> cb) {
    const QJsonObject payloadObj = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();

    if (op.opType == "mark_mailbox_read") {
        QString mailboxRemoteId = payloadObj.value("mailboxRemoteId").toString();
        if (mailboxRemoteId.isEmpty())
            mailboxRemoteId = op.targetIds.value(0);
        if (mailboxRemoteId.isEmpty()) {
            cb({MutationOutcome::RejectedError, QStringLiteral("Missing target mailbox for mark_mailbox_read.")});
            return;
        }

        struct MarkMailboxReadState {
            QSet<QString> seenIds;
            int iterations = 0;
        };
        static constexpr int kMaxIterations = 50;
        auto state = std::make_shared<MarkMailboxReadState>();
        auto step = std::make_shared<std::function<void()>>();

        QString queryPath = QString("/messages?labelIds=%1&labelIds=UNREAD&maxResults=500")
                                .arg(QString::fromUtf8(QUrl::toPercentEncoding(mailboxRemoteId)));
        if (mailboxRemoteId == "TRASH" || mailboxRemoteId == "SPAM")
            queryPath += QStringLiteral("&includeSpamTrash=true");

        *step = [this, queryPath, state, step, cb]() mutable {
            if (state->iterations >= kMaxIterations) {
                auto doneCb = std::move(cb);
                *step = nullptr;
                doneCb({MutationOutcome::Succeeded, {}});
                return;
            }

            apiRequest("GET", queryPath, {},
                       [this, state, step, cb](bool ok, int, const QJsonObject &obj,
                                               const QString &err, bool authErr, bool netErr) mutable {
                           if (!ok) {
                               auto doneCb = std::move(cb);
                               *step = nullptr;
                               doneCb(outcomeForApiFailure(err, authErr, netErr));
                               return;
                           }

                           QJsonArray batchIds;
                           for (const auto &v : obj.value("messages").toArray()) {
                               const QString msgId = v.toObject().value("id").toString();
                               if (!msgId.isEmpty() && !state->seenIds.contains(msgId)) {
                                   state->seenIds.insert(msgId);
                                   batchIds.append(msgId);
                               }
                           }

                           if (batchIds.isEmpty() || state->iterations >= kMaxIterations) {
                               auto doneCb = std::move(cb);
                               *step = nullptr;
                               doneCb({MutationOutcome::Succeeded, {}});
                               return;
                           }

                           ++state->iterations;
                           QJsonObject modBody;
                           modBody.insert("ids", batchIds);
                           modBody.insert("removeLabelIds", QJsonArray{"UNREAD"});
                           const QByteArray rawBody = QJsonDocument(modBody).toJson(QJsonDocument::Compact);

                           apiRequest("POST", "/messages/batchModify", rawBody,
                                      [step, cb](bool okMod, int, const QJsonObject &,
                                                 const QString &errMod, bool authErrMod, bool netErrMod) mutable {
                                          if (!okMod) {
                                              auto doneCb = std::move(cb);
                                              *step = nullptr;
                                              doneCb(outcomeForApiFailure(errMod, authErrMod, netErrMod));
                                              return;
                                          }
                                          (*step)();
                                      });
                       });
        };

        (*step)();
        return;
    }

    QStringList threadIds;
    QSet<QString> seenThreadIds;
    const QJsonArray remoteThrArr = payloadObj.value("remoteThreadIds").toArray();
    for (const auto &v : remoteThrArr) {
        const QString tid = v.toString();
        if (!tid.isEmpty() && !seenThreadIds.contains(tid)) {
            seenThreadIds.insert(tid);
            threadIds << tid;
        }
    }
    if (threadIds.isEmpty()) {
        if (m_db) {
            for (const QString &rid : op.targetIds) {
                const MessageRecord m = m_db->message(QString("%1::m::%2").arg(m_account.id, rid));
                const QString tid = m.remoteThreadId.isEmpty() ? rid : m.remoteThreadId;
                if (!tid.isEmpty() && !seenThreadIds.contains(tid)) {
                    seenThreadIds.insert(tid);
                    threadIds << tid;
                }
            }
        } else {
            for (const QString &rid : op.targetIds) {
                if (!rid.isEmpty() && !seenThreadIds.contains(rid)) {
                    seenThreadIds.insert(rid);
                    threadIds << rid;
                }
            }
        }
    }
    if (threadIds.isEmpty()) {
        cb({MutationOutcome::Succeeded, {}});
        return;
    }

    const QString labelId = payloadObj.value("labelRemoteId").toString();

    QString method = "POST";
    QString suffix = "/modify";
    QJsonObject bodyObj;
    if (op.opType == "archive") {
        bodyObj.insert("removeLabelIds", QJsonArray{"INBOX"});
    } else if (op.opType == "trash") {
        suffix = "/trash";
    } else if (op.opType == "untrash") {
        suffix = "/untrash";
    } else if (op.opType == "purge") {
        method = "DELETE";
        suffix.clear();
    } else if (op.opType == "spam") {
        bodyObj.insert("addLabelIds", QJsonArray{"SPAM"});
        bodyObj.insert("removeLabelIds", QJsonArray{"INBOX"});
    } else if (op.opType == "mark_read") {
        bodyObj.insert("removeLabelIds", QJsonArray{"UNREAD"});
    } else if (op.opType == "mark_unread") {
        bodyObj.insert("addLabelIds", QJsonArray{"UNREAD"});
    } else if (op.opType == "star") {
        bodyObj.insert("addLabelIds", QJsonArray{"STARRED"});
    } else if (op.opType == "unstar") {
        bodyObj.insert("removeLabelIds", QJsonArray{"STARRED"});
    } else if (op.opType == "add_label") {
        bodyObj.insert("addLabelIds", QJsonArray{labelId});
    } else if (op.opType == "remove_label") {
        bodyObj.insert("removeLabelIds", QJsonArray{labelId});
    }

    const QByteArray reqBody = (method == "POST" && !bodyObj.isEmpty())
                                   ? QJsonDocument(bodyObj).toJson(QJsonDocument::Compact)
                                   : QByteArray();

    if (threadIds.size() == 1) {
        apiRequest(method, QString("/threads/%1%2").arg(threadIds.first(), suffix), reqBody,
                   [cb](bool ok, int, const QJsonObject &,
                        const QString &err, bool authErr, bool netErr) mutable {
                       cb(ok ? MutationOutcome{MutationOutcome::Succeeded, {}}
                             : outcomeForApiFailure(err, authErr, netErr));
                   });
        return;
    }

    struct MutBatchState {
        QStringList threadIds;
        int nextIdx = 0;
        int inFlight = 0;
        qint64 nextLaunchAtMs = 0;
        bool dispatchScheduled = false;
        bool completed = false;
        MutationOutcome finalOutcome{MutationOutcome::Succeeded, {}};
    };

    auto st = std::make_shared<MutBatchState>();
    st->threadIds = threadIds;
    const int spacingMs = isLoopbackApi() ? 0 : 250;
    auto pump = std::make_shared<std::function<void()>>();

    *pump = [this, st, method, suffix, reqBody, spacingMs, pump, cb]() mutable {
        if (st->completed)
            return;
        if ((st->nextIdx >= st->threadIds.size() || st->finalOutcome.status != MutationOutcome::Succeeded)
            && st->inFlight == 0) {
            st->completed = true;
            auto doneCb = std::move(cb);
            const MutationOutcome outcome = st->finalOutcome;
            *pump = nullptr;
            doneCb(outcome);
            return;
        }
        static constexpr int kMaxConcurrent = 3;
        while (st->inFlight < kMaxConcurrent
               && st->nextIdx < st->threadIds.size()
               && st->finalOutcome.status == MutationOutcome::Succeeded) {
            if (spacingMs > 0) {
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (now < st->nextLaunchAtMs) {
                    if (!st->dispatchScheduled) {
                        st->dispatchScheduled = true;
                        const int waitMs = static_cast<int>(st->nextLaunchAtMs - now);
                        QTimer::singleShot(waitMs, this, [st, pump]() {
                            st->dispatchScheduled = false;
                            if (!st->completed && *pump)
                                (*pump)();
                        });
                    }
                    break;
                }
                st->nextLaunchAtMs = now + spacingMs;
            }

            const QString tid = st->threadIds.at(st->nextIdx++);
            st->inFlight++;
            apiRequest(method, QString("/threads/%1%2").arg(tid, suffix), reqBody,
                       [st, pump](bool ok, int, const QJsonObject &,
                                  const QString &err, bool authErr, bool netErr) mutable {
                           st->inFlight--;
                           if (!ok && st->finalOutcome.status == MutationOutcome::Succeeded)
                               st->finalOutcome = outcomeForApiFailure(err, authErr, netErr);
                           (*pump)();
                       });
        }
    };
    (*pump)();
}

void GmailApiProvider::sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                                   std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) {
    OutboundMimeInput input;
    input.from = EmailAddress{identity.name, identity.email};
    input.to = draft.to;
    input.cc = draft.cc;
    input.bcc = draft.bcc;
    input.subject = draft.subject;
    input.inReplyTo = draft.replyToMessageId;
    input.bodyText = draft.bodyText;
    input.bodyHtml = draft.bodyHtml;
    input.attachmentPaths = draft.attachmentPaths;
    input.includeBccHeader = true;

    const QByteArray rawMime = MimeCodec::buildRawMime(input);
    const QByteArray b64Url = rawMime.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);

    QJsonObject payload;
    payload["raw"] = QString::fromLatin1(b64Url);
    if (!draft.threadRemoteId.isEmpty())
        payload["threadId"] = draft.threadRemoteId;

    apiRequest("POST", "/messages/send", QJsonDocument(payload).toJson(QJsonDocument::Compact),
               [this, draft, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                                 const QString &err, bool authErr, bool netErr) mutable {
                   if (!ok) {
                       cb({authErr ? MutationOutcome::AuthError
                                   : (netErr ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                           err},
                          {});
                       return;
                   }
                   const QString sentId = obj.value("id").toString();
                   if (!draft.remoteDraftId.isEmpty() && !draft.remoteDraftId.startsWith("local_draft_")) {
                       deleteDraft(draft.remoteDraftId, [cb = std::move(cb), sentId](const MutationOutcome &) mutable {
                           cb({MutationOutcome::Succeeded, {}}, sentId);
                       });
                   } else {
                       cb({MutationOutcome::Succeeded, {}}, sentId);
                   }
               });
}

void GmailApiProvider::saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                                 std::function<void(const MutationOutcome &outcome, const QString &savedRemoteId,
                                                    const QString &savedRemoteThreadId)> cb) {
    OutboundMimeInput input;
    input.from = EmailAddress{identity.name, identity.email};
    input.to = draft.to;
    input.cc = draft.cc;
    input.bcc = draft.bcc;
    input.subject = draft.subject;
    input.inReplyTo = draft.replyToMessageId;
    input.bodyText = draft.bodyText;
    input.bodyHtml = draft.bodyHtml;
    input.attachmentPaths = draft.attachmentPaths;
    input.includeBccHeader = true;

    const QByteArray rawMime = MimeCodec::buildRawMime(input);
    const QByteArray b64Url = rawMime.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);

    QJsonObject msgObj;
    msgObj["raw"] = QString::fromLatin1(b64Url);
    if (!draft.threadRemoteId.isEmpty())
        msgObj["threadId"] = draft.threadRemoteId;
    QJsonObject payload;
    payload["message"] = msgObj;
    const QByteArray reqBody = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    auto handleDraftResponse = [cb](bool ok, int, const QJsonObject &obj,
                                    const QString &err, bool authErr, bool netErr) mutable {
        if (!ok) {
            cb({authErr ? MutationOutcome::AuthError
                        : (netErr ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                err},
               {}, {});
            return;
        }
        const QJsonObject savedMsg = obj.value("message").toObject();
        const QString savedId = savedMsg.value("id").toString();
        const QString savedTid = savedMsg.value("threadId").toString();
        cb({MutationOutcome::Succeeded, {}}, savedId, savedTid);
    };

    if (!draft.remoteDraftId.isEmpty() && !draft.remoteDraftId.startsWith("local_draft_")) {
        apiRequest("GET", "/drafts?maxResults=100", {},
                   [this, targetMsgId = draft.remoteDraftId, reqBody, handleDraftResponse = std::move(handleDraftResponse)](
                       bool ok, int, const QJsonObject &obj, const QString &, bool, bool) mutable {
                       QString gmailDraftId;
                       if (ok) {
                           for (const auto &v : obj.value("drafts").toArray()) {
                               const QJsonObject d = v.toObject();
                               if (d.value("message").toObject().value("id").toString() == targetMsgId) {
                                   gmailDraftId = d.value("id").toString();
                                   break;
                               }
                           }
                       }
                       if (!gmailDraftId.isEmpty())
                           apiRequest("PUT", QString("/drafts/%1").arg(gmailDraftId), reqBody, std::move(handleDraftResponse));
                       else
                           apiRequest("POST", "/drafts", reqBody, std::move(handleDraftResponse));
                   });
    } else {
        apiRequest("POST", "/drafts", reqBody, std::move(handleDraftResponse));
    }
}

void GmailApiProvider::deleteDraft(const QString &remoteDraftId,
                                   std::function<void(const MutationOutcome &outcome)> cb) {
    if (remoteDraftId.isEmpty() || remoteDraftId.startsWith("local_draft_")) {
        cb({MutationOutcome::Succeeded, {}});
        return;
    }
    apiRequest("GET", "/drafts?maxResults=100", {},
               [this, remoteDraftId, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                                         const QString &err, bool authErr, bool netErr) mutable {
                   if (!ok) {
                       cb({authErr ? MutationOutcome::AuthError
                                   : (netErr ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                           err});
                       return;
                   }
                   QString gmailDraftId;
                   for (const auto &v : obj.value("drafts").toArray()) {
                       const QJsonObject d = v.toObject();
                       if (d.value("message").toObject().value("id").toString() == remoteDraftId) {
                           gmailDraftId = d.value("id").toString();
                           break;
                       }
                   }
                   if (gmailDraftId.isEmpty()) {
                       cb({MutationOutcome::Succeeded, {}});
                       return;
                   }
                   apiRequest("DELETE", QString("/drafts/%1").arg(gmailDraftId), {},
                              [cb = std::move(cb)](bool delOk, int status, const QJsonObject &,
                                                   const QString &delErr, bool delAuthErr, bool delNetErr) mutable {
                                  if (!delOk && status != 404) {
                                      cb({delAuthErr ? MutationOutcome::AuthError
                                                     : (delNetErr ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                                          delErr});
                                      return;
                                  }
                                  cb({MutationOutcome::Succeeded, {}});
                              });
               });
}

void GmailApiProvider::setPollIntervalsForTest(int activeMs, int backgroundMs) {
    m_activePollMs = std::max(10, activeMs);
    m_backgroundPollMs = std::max(10, backgroundMs);
    m_syncTimer.setInterval(m_activeMode ? m_activePollMs : m_backgroundPollMs);
}

void GmailApiProvider::startPush() {
    m_pushEnabled = true;
    m_syncTimer.setInterval(m_activeMode ? m_activePollMs : m_backgroundPollMs);
    if (!m_syncTimer.isActive())
        m_syncTimer.start();
}

void GmailApiProvider::stopPush() {
    m_pushEnabled = false;
    m_syncTimer.stop();
}

void GmailApiProvider::setActiveMode(bool active) {
    m_activeMode = active;
    const int targetInterval = m_activeMode ? m_activePollMs : m_backgroundPollMs;
    if (m_syncTimer.interval() != targetInterval)
        m_syncTimer.setInterval(targetInterval);
    if (m_pushEnabled && !m_syncTimer.isActive())
        m_syncTimer.start();
}

void GmailApiProvider::resetConnections() {
    m_nam.clearConnectionCache();
    m_oauth.resetConnections();
    if (m_pushEnabled && !m_syncTimer.isActive())
        m_syncTimer.start();
}
