#include "gmail_api_provider.h"
#include "html_sanitizer.h"
#include "mime_codec.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <algorithm>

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

void GmailApiProvider::withAccessToken(
    std::function<void(bool ok, const QString &token, const QString &error, bool authError)> cb) {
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
        const QString clientJson = m_secrets->loadSecret(m_account.id, "gmail_oauth_client");
        QString clientId = m_account.oauthClientId;
        QString clientSecret;
        if (!clientJson.isEmpty())
            GmailOAuth::parseClientJson(clientJson.toUtf8(), &clientId, &clientSecret);

        m_oauth.refreshAccessToken(clientId, clientSecret, refresh,
                                   [this, cb = std::move(cb)](const GoogleOAuthResult &res) mutable {
                                       if (!res.ok) {
                                           cb(false, {}, res.errorText, res.authError);
                                           return;
                                       }
                                       m_accessToken = res.accessToken;
                                       m_tokenExpiresAtMs = QDateTime::currentMSecsSinceEpoch() + res.expiresInSec * 1000;
                                       cb(true, m_accessToken, {}, false);
                                   });
        return;
    }
    cb(false, {}, tr("No credential store available."), true);
}

void GmailApiProvider::apiRequest(
    const QString &method, const QString &path, const QByteArray &body,
    std::function<void(bool ok, int httpStatus, const QJsonObject &json, const QString &error, bool authError, bool networkError)> cb) {
    withAccessToken([this, method, path, body, cb = std::move(cb)](bool ok, const QString &token, const QString &err, bool authErr) mutable {
        if (!ok) {
            cb(false, 0, {}, err, authErr, !authErr);
            return;
        }
        const QString urlStr = apiBase() + (path.startsWith('/') ? path : ("/" + path));
        QNetworkRequest req{QUrl(urlStr)};
        req.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        req.setRawHeader("Accept", "application/json");
        if (!body.isEmpty() || method == "POST")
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

        connect(reply, &QNetworkReply::finished, this, [this, reply, cb = std::move(cb)]() mutable {
            reply->deleteLater();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            const QJsonObject obj = QJsonDocument::fromJson(raw).object();

            if (status == 401 || status == 403) {
                m_accessToken.clear();
                const QString msg = obj.value("error").toObject().value("message").toString(
                    tr("Gmail authorization rejected (HTTP %1).").arg(status));
                cb(false, status, obj, msg, true, false);
                return;
            }
            if (status >= 400) {
                const QString msg = obj.value("error").toObject().value("message").toString(
                    tr("Gmail API error HTTP %1").arg(status));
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

            apiRequest("GET", "/settings/sendAs", {}, [this](bool okS, int, const QJsonObject &sendJson, const QString &, bool, bool) {
                if (okS)
                    processSendAsJson(sendJson.value("sendAs").toArray());
            });

            apiRequest("GET", "/threads?maxResults=60", {}, [this, historyId, cb = std::move(cb)](
                                                               bool okT, int, const QJsonObject &thList,
                                                               const QString &errT, bool authErrT, bool) mutable {
                if (!okT) {
                    cb({false, authErrT, 0, {}, {}, errT});
                    return;
                }
                QStringList threadIds;
                for (const auto &tv : thList.value("threads").toArray()) {
                    const QString tid = tv.toObject().value("id").toString();
                    if (!tid.isEmpty())
                        threadIds << tid;
                }
                if (threadIds.isEmpty()) {
                    if (m_db) {
                        if (!historyId.isEmpty())
                            m_db->setSyncCursor(m_account.id, "gmail_history_id", historyId);
                        m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                    }
                    cb({true, false, 0, {}, {}, {}});
                    return;
                }

                auto msgs = std::make_shared<QList<MessageRecord>>();
                auto remaining = std::make_shared<int>(threadIds.size());
                auto failedErr = std::make_shared<QString>();
                auto failedAuth = std::make_shared<bool>(false);
                auto nextIdx = std::make_shared<int>(0);
                auto pump = std::make_shared<std::function<void()>>();

                *pump = [this, threadIds, historyId, msgs, remaining, failedErr, failedAuth, nextIdx, pump, cb]() mutable {
                    while (*nextIdx < threadIds.size()) {
                        const QString tid = threadIds.at((*nextIdx)++);
                        apiRequest("GET", QString("/threads/%1?format=full").arg(tid), {},
                                   [this, historyId, msgs, remaining, failedErr, failedAuth, cb](
                                       bool okM, int, const QJsonObject &thObj, const QString &errM,
                                       bool authErrM, bool) mutable {
                                       if (okM) {
                                           for (const auto &mv : thObj.value("messages").toArray())
                                               msgs->append(messageJsonToRecord(mv.toObject()));
                                       } else if (failedErr->isEmpty()) {
                                           *failedErr = errM;
                                           *failedAuth = authErrM;
                                       }
                                       if (--(*remaining) == 0) {
                                           if (!msgs->isEmpty() && m_db)
                                               m_db->upsertMessagesBatch(m_account.id, *msgs, false);
                                           if (failedErr->isEmpty()) {
                                               if (m_db) {
                                                   if (!historyId.isEmpty())
                                                       m_db->setSyncCursor(m_account.id, "gmail_history_id", historyId);
                                                   m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                                               }
                                               cb({true, false, 0, {}, {}, {}});
                                           } else {
                                               cb({false, *failedAuth, 0, {}, {}, *failedErr});
                                           }
                                       }
                                   });
                    }
                };
                (*pump)();
            });
        });
    });
}

void GmailApiProvider::syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) {
    if (remoteMailboxId.isEmpty()) {
        cb({true, false, 0, {}, {}, {}});
        return;
    }
    apiRequest("GET", QString("/threads?labelIds=%1&maxResults=50").arg(QString::fromLatin1(QUrl::toPercentEncoding(remoteMailboxId))),
               {}, [this, cb = std::move(cb)](bool okT, int, const QJsonObject &thList, const QString &errT,
                                             bool authErrT, bool) mutable {
                   if (!okT) {
                       cb({false, authErrT, 0, {}, {}, errT});
                       return;
                   }
                   QStringList threadIds;
                   for (const auto &tv : thList.value("threads").toArray()) {
                       const QString tid = tv.toObject().value("id").toString();
                       if (!tid.isEmpty())
                           threadIds << tid;
                   }
                   if (threadIds.isEmpty()) {
                       cb({true, false, 0, {}, {}, {}});
                       return;
                   }
                   auto msgs = std::make_shared<QList<MessageRecord>>();
                   auto remaining = std::make_shared<int>(threadIds.size());
                   auto failedErr = std::make_shared<QString>();
                   auto failedAuth = std::make_shared<bool>(false);
                   for (const QString &tid : threadIds) {
                       apiRequest("GET", QString("/threads/%1?format=full").arg(tid), {},
                                  [this, msgs, remaining, failedErr, failedAuth, cb](
                                      bool okM, int, const QJsonObject &thObj, const QString &errM,
                                      bool authErrM, bool) mutable {
                                      if (okM) {
                                          for (const auto &mv : thObj.value("messages").toArray())
                                              msgs->append(messageJsonToRecord(mv.toObject()));
                                      } else if (failedErr->isEmpty()) {
                                          *failedErr = errM;
                                          *failedAuth = authErrM;
                                      }
                                      if (--(*remaining) == 0) {
                                          if (!msgs->isEmpty() && m_db)
                                              m_db->upsertMessagesBatch(m_account.id, *msgs, false);
                                          cb({failedErr->isEmpty(), *failedAuth, 0, {}, {}, *failedErr});
                                      }
                                  });
                   }
               });
}

void GmailApiProvider::syncChanges(std::function<void(const SyncSummary &summary)> cb) {
    const QString cursor = m_db ? m_db->syncCursor(m_account.id, "gmail_history_id") : QString();
    if (cursor.isEmpty()) {
        syncInitial(std::move(cb));
        return;
    }

    apiRequest("GET", "/labels", {}, [this](bool okL, int, const QJsonObject &lblJson, const QString &, bool, bool) {
        if (okL)
            processLabelsJson(lblJson.value("labels").toArray());
    });

    apiRequest("GET", QString("/history?startHistoryId=%1").arg(cursor), {},
               [this, cb = std::move(cb)](bool ok, int status, const QJsonObject &hist,
                                          const QString &err, bool authErr, bool) mutable {
                   if (status == 404) {
                       syncInitial(std::move(cb));
                       return;
                   }
                   if (!ok) {
                       cb({false, authErr, 0, {}, {}, err});
                       return;
                   }
                   const QString newHistoryId = hist.value("historyId").toString();
                   QSet<QString> fetchMsgIds;
                   QSet<QString> addedMsgIds;
                   QStringList deletedMsgIds;

                   for (const auto &hv : hist.value("history").toArray()) {
                       const auto h = hv.toObject();
                       for (const auto &av : h.value("messagesAdded").toArray()) {
                           const QString id = av.toObject().value("message").toObject().value("id").toString();
                           if (!id.isEmpty()) {
                               fetchMsgIds.insert(id);
                               addedMsgIds.insert(id);
                           }
                       }
                       for (const auto &lv : h.value("labelsAdded").toArray()) {
                           const QString id = lv.toObject().value("message").toObject().value("id").toString();
                           if (!id.isEmpty())
                               fetchMsgIds.insert(id);
                       }
                       for (const auto &lv : h.value("labelsRemoved").toArray()) {
                           const QString id = lv.toObject().value("message").toObject().value("id").toString();
                           if (!id.isEmpty())
                               fetchMsgIds.insert(id);
                       }
                       for (const auto &dv : h.value("messagesDeleted").toArray()) {
                           const QString id = dv.toObject().value("message").toObject().value("id").toString();
                           if (!id.isEmpty())
                               deletedMsgIds << id;
                       }
                   }

                   if (m_db && !deletedMsgIds.isEmpty())
                       m_db->deleteMessagesByRemoteIds(m_account.id, deletedMsgIds);

                   if (fetchMsgIds.isEmpty()) {
                       if (m_db) {
                           if (!newHistoryId.isEmpty())
                               m_db->setSyncCursor(m_account.id, "gmail_history_id", newHistoryId);
                           m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                       }
                       cb({true, false, 0, {}, {}, {}});
                       return;
                   }

                   auto msgs = std::make_shared<QList<MessageRecord>>();
                   auto remaining = std::make_shared<int>(fetchMsgIds.size());
                   for (const QString &mid : fetchMsgIds) {
                       apiRequest("GET", QString("/messages/%1?format=full").arg(mid), {},
                                  [this, addedMsgIds, newHistoryId, msgs, remaining, cb](
                                      bool okM, int, const QJsonObject &mObj, const QString &, bool, bool) mutable {
                                      if (okM)
                                          msgs->append(messageJsonToRecord(mObj));
                                      if (--(*remaining) == 0) {
                                          int newInbox = 0;
                                          QString latestSender;
                                          QString latestSubj;
                                          for (const auto &m : *msgs) {
                                              if (addedMsgIds.contains(m.remoteId) && !m.isRead
                                                  && m.remoteMailboxIds.contains("INBOX")) {
                                                  ++newInbox;
                                                  latestSender = m.fromName.isEmpty() ? m.fromEmail : m.fromName;
                                                  latestSubj = m.subject;
                                              }
                                          }
                                          if (m_db) {
                                              m_db->upsertMessagesBatch(m_account.id, *msgs);
                                              if (!newHistoryId.isEmpty())
                                                  m_db->setSyncCursor(m_account.id, "gmail_history_id", newHistoryId);
                                              m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
                                          }
                                          cb({true, false, newInbox, latestSender, latestSubj, {}});
                                      }
                                  });
                   }
               });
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
    apiRequest("GET", QString("/messages/%1?format=full").arg(cur.remoteId), {},
               [this, messageId, cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                                     const QString &err, bool, bool) mutable {
                   if (!ok) {
                       cb(false, err);
                       return;
                   }
                   const MessageRecord updated = messageJsonToRecord(obj);
                   m_db->updateMessageBody(messageId, updated.bodyText, updated.bodyHtml,
                                           updated.hasRemoteImages, updated.attachments);
                   cb(true, {});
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
    QSet<QString> threadIds;
    if (m_db) {
        for (const QString &rid : op.targetIds) {
            const MessageRecord m = m_db->message(QString("%1::m::%2").arg(m_account.id, rid));
            threadIds.insert(m.remoteThreadId.isEmpty() ? rid : m.remoteThreadId);
        }
    } else {
        for (const QString &rid : op.targetIds)
            threadIds.insert(rid);
    }

    const QJsonObject payloadObj = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();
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

    auto remaining = std::make_shared<int>(threadIds.size());
    auto finalOutcome = std::make_shared<MutationOutcome>(MutationOutcome{MutationOutcome::Succeeded, {}});

    for (const QString &tid : threadIds) {
        apiRequest(method, QString("/threads/%1%2").arg(tid, suffix), reqBody,
                   [remaining, finalOutcome, cb](bool ok, int, const QJsonObject &,
                                                 const QString &err, bool authErr, bool netErr) mutable {
                       if (!ok && finalOutcome->status == MutationOutcome::Succeeded) {
                           if (authErr)
                               *finalOutcome = {MutationOutcome::AuthError, err};
                           else if (netErr)
                               *finalOutcome = {MutationOutcome::RetryableError, err};
                           else
                               *finalOutcome = {MutationOutcome::RejectedError, err};
                       }
                       if (--(*remaining) == 0)
                           cb(*finalOutcome);
                   });
    }
}

void GmailApiProvider::sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                                   std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) {
    OutboundMimeInput input;
    input.from = EmailAddress{identity.name, identity.email};
    input.to = draft.to;
    input.cc = draft.cc;
    input.bcc = draft.bcc;
    input.subject = draft.subject;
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
               [cb = std::move(cb)](bool ok, int, const QJsonObject &obj,
                                     const QString &err, bool authErr, bool netErr) mutable {
                   if (!ok) {
                       cb({authErr ? MutationOutcome::AuthError
                                   : (netErr ? MutationOutcome::RetryableError : MutationOutcome::RejectedError),
                           err},
                          {});
                       return;
                   }
                   cb({MutationOutcome::Succeeded, {}}, obj.value("id").toString());
               });
}

void GmailApiProvider::startPush() {
    m_syncTimer.start();
}

void GmailApiProvider::stopPush() {
    m_syncTimer.stop();
}
