#include "gmail_imap_provider.h"
#include "html_sanitizer.h"
#include "mime_codec.h"
#include "otp_detector.h"
#include "smtp_client.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QSaveFile>
#include <QSet>
#include <QUuid>
#include <algorithm>

namespace {

bool hasAttr(const ImapFolder &f, const QString &attr) {
    for (const QString &a : f.attributes) {
        if (a.compare(attr, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

QString uidListToSet(const QList<quint64> &uids) {
    QStringList parts;
    for (quint64 u : uids)
        parts << QString::number(u);
    return parts.join(',');
}

} // namespace

GmailImapProvider::GmailImapProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent)
    : MailProvider(parent), m_account(account), m_db(db), m_secrets(secrets) {
    m_workerThread = new QThread(this);
    m_workerObj = new QObject();
    m_workerObj->moveToThread(m_workerThread);
    connect(m_workerThread, &QThread::finished, m_workerObj, &QObject::deleteLater);
    m_workerThread->start();

    m_idleRefreshTimer.setInterval(14 * 60 * 1000);
    connect(&m_idleRefreshTimer, &QTimer::timeout, this, [this] {
        if (m_idleSock && m_idleState == 4 && !m_idleAwaitingDone) {
            m_idleAwaitingDone = true;
            m_idleSock->write("DONE\r\n");
            m_idleResponseTimer.start(m_idleResponseTimeoutMs);
        }
    });
    m_idleResponseTimer.setSingleShot(true);
    connect(&m_idleResponseTimer, &QTimer::timeout, this, [this] {
        if (m_pushEnabled && m_idleSock)
            scheduleIdleReconnect();
    });
    m_idleReconnectTimer.setSingleShot(true);
    m_idleReconnectTimer.setInterval(m_idleReconnectInitialMs);
    connect(&m_idleReconnectTimer, &QTimer::timeout, this, [this] {
        if (m_pushEnabled)
            openIdleSocket();
    });
}

void GmailImapProvider::setIdleTimersForTest(int refreshMs, int responseTimeoutMs, int reconnectMs) {
    m_idleRefreshTimer.setInterval(std::max(10, refreshMs));
    m_idleResponseTimeoutMs = std::max(10, responseTimeoutMs);
    m_idleReconnectInitialMs = std::max(10, reconnectMs);
    m_idleReconnectBackoffMs = m_idleReconnectInitialMs;
}

GmailImapProvider::~GmailImapProvider() {
    stopPush();
    m_workerThread->quit();
    m_workerThread->wait(5000);
}

void GmailImapProvider::setEndpointsForTest(const QString &imapHost, quint16 imapPort, bool imapTls,
                                            const QString &smtpHost, quint16 smtpPort, int smtpSec) {
    m_imapHost = imapHost;
    m_imapPort = imapPort;
    m_imapTls = imapTls;
    m_smtpHost = smtpHost;
    m_smtpPort = smtpPort;
    m_smtpSec = smtpSec;
}

QString GmailImapProvider::loadPassword() const {
    return m_secrets ? m_secrets->loadSecret(m_account.id, "gmail_app_password").trimmed() : QString();
}

void GmailImapProvider::dispatchWork(std::function<void()> fn) {
    QMetaObject::invokeMethod(m_workerObj, std::move(fn), Qt::QueuedConnection);
}

QStringList GmailImapProvider::mapGmLabelsToMailboxIds(const QStringList &gmLabels, const QStringList &flags,
                                                       const QString &extraSystemRole) {
    QSet<QString> ids;
    for (const QString &lbl : gmLabels) {
        if (lbl.compare("\\Inbox", Qt::CaseInsensitive) == 0)
            ids.insert("INBOX");
        else if (lbl.compare("\\Sent", Qt::CaseInsensitive) == 0)
            ids.insert("SENT");
        else if (lbl.compare("\\Trash", Qt::CaseInsensitive) == 0)
            ids.insert("TRASH");
        else if (lbl.compare("\\Junk", Qt::CaseInsensitive) == 0)
            ids.insert("SPAM");
        else if (lbl.compare("\\Draft", Qt::CaseInsensitive) == 0)
            ids.insert("DRAFT");
        else if (lbl.compare("\\Starred", Qt::CaseInsensitive) == 0)
            ids.insert("STARRED");
        else if (!lbl.startsWith('\\'))
            ids.insert(lbl);
    }
    if (flags.contains("\\Flagged", Qt::CaseInsensitive))
        ids.insert("STARRED");
    if (flags.contains("\\Draft", Qt::CaseInsensitive))
        ids.insert("DRAFT");
    if (!extraSystemRole.isEmpty())
        ids.insert(extraSystemRole);
    return ids.values();
}

QList<MailboxRecord> GmailImapProvider::buildMailboxesFromFolders(const QList<ImapFolder> &folders,
                                                                  QString *allMailRaw, QString *trashRaw,
                                                                  QString *spamRaw, QString *draftsRaw,
                                                                  QString *sentRaw) const {
    QList<MailboxRecord> out;
    auto addSys = [&](const QString &rid, const QString &name, const QString &role) {
        MailboxRecord mb;
        mb.id = QString("%1::mb::%2").arg(m_account.id, rid);
        mb.accountId = m_account.id;
        mb.remoteId = rid;
        mb.name = name;
        mb.fullPath = name;
        mb.role = role;
        out << mb;
    };
    addSys("INBOX", "Inbox", "inbox");
    addSys("STARRED", "Starred", "starred");
    addSys("SENT", "Sent", "sent");
    addSys("DRAFT", "Drafts", "drafts");
    addSys("TRASH", "Trash", "trash");
    addSys("SPAM", "Spam", "junk");

    int sortOrd = 20;
    for (const auto &f : folders) {
        if (hasAttr(f, "\\All") && allMailRaw)
            *allMailRaw = f.rawPath;
        if (hasAttr(f, "\\Trash") && trashRaw)
            *trashRaw = f.rawPath;
        if (hasAttr(f, "\\Junk") && spamRaw)
            *spamRaw = f.rawPath;
        if (hasAttr(f, "\\Drafts") && draftsRaw)
            *draftsRaw = f.rawPath;
        if (hasAttr(f, "\\Sent") && sentRaw)
            *sentRaw = f.rawPath;

        if (!f.selectable)
            continue;
        if (f.rawPath.compare("INBOX", Qt::CaseInsensitive) == 0)
            continue;
        if (f.displayPath.startsWith("[Gmail]", Qt::CaseInsensitive)
            || f.displayPath.startsWith("[Google Mail]", Qt::CaseInsensitive))
            continue;
        if (hasAttr(f, "\\All") || hasAttr(f, "\\Trash") || hasAttr(f, "\\Junk")
            || hasAttr(f, "\\Sent") || hasAttr(f, "\\Drafts") || hasAttr(f, "\\Flagged")
            || hasAttr(f, "\\Important"))
            continue;

        MailboxRecord mb;
        mb.id = QString("%1::mb::%2").arg(m_account.id, f.displayPath);
        mb.accountId = m_account.id;
        mb.remoteId = f.displayPath;
        if (!f.delimiter.isEmpty() && f.displayPath.contains(f.delimiter)) {
            mb.name = f.displayPath.section(f.delimiter, -1, -1);
            mb.parentRemoteId = f.displayPath.section(f.delimiter, 0, -2);
            mb.fullPath = f.displayPath.split(f.delimiter).join(" / ");
        } else {
            mb.name = f.displayPath;
            mb.fullPath = f.displayPath;
        }
        mb.sortOrder = sortOrd++;
        out << mb;
    }
    return out;
}

MessageRecord GmailImapProvider::fetchedToMessageRecord(const ImapFetchMessage &fm,
                                                        const QString &extraSystemRole) const {
    const ParsedMimeMessage parsed = MimeCodec::parseMessage(fm.bodyBytes.isEmpty() ? fm.headerBytes : fm.bodyBytes);
    MessageRecord m;
    m.accountId = m_account.id;
    m.remoteId = fm.xGmMsgId.isEmpty() ? QString("uid_%1").arg(fm.uid) : fm.xGmMsgId;
    m.remoteThreadId = fm.xGmThrId.isEmpty() ? m.remoteId : fm.xGmThrId;
    m.id = QString("%1::m::%2").arg(m_account.id, m.remoteId);
    m.threadId = QString("%1::t::%2").arg(m_account.id, m.remoteThreadId);

    m.rfcMessageId = parsed.rfcMessageId;
    m.inReplyTo = parsed.inReplyTo;
    m.referencesHdr = parsed.referencesHdr;
    m.replyToEmail = parsed.replyToEmail;
    m.returnPath = parsed.returnPath;
    m.authResults = parsed.authResults;
    m.fromName = parsed.fromName;
    m.fromEmail = parsed.fromEmail;
    m.to = parsed.to;
    m.cc = parsed.cc;
    m.bcc = parsed.bcc;
    m.subject = parsed.subject;
    m.dateMs = parsed.dateMs > 0 ? parsed.dateMs
             : (fm.internalDateMs > 0 ? fm.internalDateMs : QDateTime::currentMSecsSinceEpoch());
    m.sizeBytes = fm.rfcSize;

    m.isRead = fm.flags.contains("\\Seen", Qt::CaseInsensitive);
    m.isStarred = fm.flags.contains("\\Flagged", Qt::CaseInsensitive)
                  || fm.gmLabels.contains("\\Starred", Qt::CaseInsensitive);
    m.isDraft = fm.flags.contains("\\Draft", Qt::CaseInsensitive)
                || fm.gmLabels.contains("\\Draft", Qt::CaseInsensitive);

    m.remoteMailboxIds = mapGmLabelsToMailboxIds(fm.gmLabels, fm.flags, extraSystemRole);

    m.bodyText = parsed.bodyText;
    if (!parsed.bodyHtml.isEmpty()) {
        const auto san = HtmlSanitizer::sanitize(parsed.bodyHtml, parsed.inlineParts);
        m.bodyHtml = san.sanitizedHtml;
        m.hasRemoteImages = san.hasRemoteImages;
    }
    m.snippet = MimeCodec::snippetFromBody(m.bodyText, m.bodyHtml);

    for (int i = 0; i < parsed.attachments.size(); ++i) {
        const auto &ap = parsed.attachments.at(i);
        AttachmentRecord att;
        att.id = QString("%1::a::%2").arg(m.id).arg(i);
        att.messageId = m.id;
        att.partId = ap.partId;
        att.blobId = ap.partId;
        att.filename = ap.filename;
        att.mimeType = ap.mimeType;
        att.sizeBytes = ap.sizeBytes;
        att.contentId = ap.contentId;
        att.isInline = ap.isInline;
        m.attachments << att;
    }
    m.hasAttachments = !m.attachments.isEmpty();
    return m;
}

void GmailImapProvider::testConnection(std::function<void(bool ok, const QString &error, bool authError)> cb) {
    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb(false, tr("Missing Gmail App Password."), true);
        return;
    }
    dispatchWork([this, pw, cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        bool authErr = false;
        const bool ok = client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls,
                                               m_account.email, pw, &err, &authErr);
        client.disconnect();
        QMetaObject::invokeMethod(this, [cb = std::move(cb), ok, err, authErr]() mutable {
            cb(ok, err, authErr);
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::syncInitial(std::function<void(const SyncSummary &summary)> cb) {
    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb({false, true, 0, {}, {}, tr("Missing Gmail App Password.")});
        return;
    }

    dispatchWork([this, pw, cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        bool authErr = false;
        if (!client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &err, &authErr)) {
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err, authErr]() mutable {
                cb({false, authErr, 0, {}, {}, err});
            }, Qt::QueuedConnection);
            return;
        }

        QList<ImapFolder> folders;
        if (!client.listFolders(&folders, &err)) {
            client.disconnect();
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err]() mutable {
                cb({false, false, 0, {}, {}, err});
            }, Qt::QueuedConnection);
            return;
        }

        QString allMailRaw = "[Gmail]/All Mail";
        QString trashRaw = "[Gmail]/Trash";
        QString spamRaw = "[Gmail]/Spam";
        QString draftsRaw = "[Gmail]/Drafts";
        QString sentRaw = "[Gmail]/Sent Mail";
        const QList<MailboxRecord> mbs = buildMailboxesFromFolders(folders, &allMailRaw, &trashRaw, &spamRaw, &draftsRaw, &sentRaw);

        if (m_db) {
            m_db->upsertMailboxes(m_account.id, mbs, true);
            IdentityRecord id;
            id.id = m_account.id + "::id::default";
            id.accountId = m_account.id;
            id.name = m_account.displayName;
            id.email = m_account.email;
            id.isDefault = true;
            m_db->replaceIdentities(m_account.id, {id});
        }

        const bool hasGmExt = client.hasCapability("X-GM-EXT-1");
        const QString fetchItems = hasGmExt
                                       ? "UID FLAGS INTERNALDATE RFC822.SIZE X-GM-MSGID X-GM-THRID X-GM-LABELS BODY.PEEK[]"
                                       : "UID FLAGS INTERNALDATE RFC822.SIZE BODY.PEEK[]";

        QList<MessageRecord> allMessages;
        quint64 maxAllUid = 0;

        auto syncFolder = [&](const QString &rawBox, int limit, const QString &extraRole, quint64 *highestUid) {
            if (!client.selectMailbox(rawBox, nullptr, &err))
                return;
            QList<quint64> uids;
            if (!client.searchUids("ALL", &uids, &err) || uids.isEmpty())
                return;
            std::sort(uids.begin(), uids.end());
            if (highestUid)
                *highestUid = uids.last();
            if (uids.size() > limit)
                uids = uids.mid(uids.size() - limit);
            QList<ImapFetchMessage> fetched;
            if (client.fetchMessages(uidListToSet(uids), fetchItems, &fetched, &err)) {
                for (const auto &fm : fetched)
                    allMessages << fetchedToMessageRecord(fm, extraRole);
            }
        };

        syncFolder(allMailRaw, 80, {}, &maxAllUid);
        if (allMessages.isEmpty()) {
            // Non-Gmail or mock server without [Gmail]/All Mail -> sync INBOX directly.
            syncFolder("INBOX", 80, "INBOX", &maxAllUid);
        }
        syncFolder(trashRaw, 30, "TRASH", nullptr);
        syncFolder(spamRaw, 20, "SPAM", nullptr);

        client.disconnect();

        if (m_db) {
            m_db->upsertMessagesBatch(m_account.id, allMessages, true);
            if (maxAllUid > 0)
                m_db->setSyncCursor(m_account.id, "imap_last_uid", QString::number(maxAllUid));
            m_db->setSyncCursor(m_account.id, "imap_all_mail_box", allMailRaw);
            m_db->setSyncCursor(m_account.id, "imap_trash_box", trashRaw);
            m_db->setSyncCursor(m_account.id, "imap_spam_box", spamRaw);
            m_db->setSyncCursor(m_account.id, "imap_drafts_box", draftsRaw);
            m_db->setSyncCursor(m_account.id, "imap_sent_box", sentRaw);
            m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
        }

        QMetaObject::invokeMethod(this, [cb = std::move(cb)]() mutable {
            cb({true, false, 0, {}, {}, {}});
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) {
    Q_UNUSED(remoteMailboxId);
    syncChanges(std::move(cb));
}

void GmailImapProvider::syncChanges(std::function<void(const SyncSummary &summary)> cb) {
    const QString lastUidStr = m_db ? m_db->syncCursor(m_account.id, "imap_last_uid") : QString();
    if (lastUidStr.isEmpty()) {
        syncInitial(std::move(cb));
        return;
    }

    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb({false, true, 0, {}, {}, tr("Missing Gmail App Password.")});
        return;
    }

    dispatchWork([this, pw, lastUid = lastUidStr.toULongLong(), cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        bool authErr = false;
        if (!client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &err, &authErr)) {
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err, authErr]() mutable {
                cb({false, authErr, 0, {}, {}, err});
            }, Qt::QueuedConnection);
            return;
        }

        QString allMailRaw = m_db ? m_db->syncCursor(m_account.id, "imap_all_mail_box") : QString("[Gmail]/All Mail");
        if (!client.selectMailbox(allMailRaw, nullptr, &err))
            allMailRaw = "INBOX";

        const bool hasGmExt = client.hasCapability("X-GM-EXT-1");
        const QString fullItems = hasGmExt
                                      ? "UID FLAGS INTERNALDATE RFC822.SIZE X-GM-MSGID X-GM-THRID X-GM-LABELS BODY.PEEK[]"
                                      : "UID FLAGS INTERNALDATE RFC822.SIZE BODY.PEEK[]";

        QList<MessageRecord> newMsgs;
        quint64 newMaxUid = lastUid;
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

        if (client.selectMailbox(allMailRaw, nullptr, &err)) {
            QList<quint64> uids;
            if (client.searchUids(QString("UID %1:*").arg(lastUid + 1), &uids, &err)) {
                QList<quint64> trulyNew;
                for (quint64 u : uids) {
                    if (u > lastUid) {
                        trulyNew << u;
                        newMaxUid = std::max(newMaxUid, u);
                    }
                }
                if (!trulyNew.isEmpty()) {
                    QList<ImapFetchMessage> fetched;
                    if (client.fetchMessages(uidListToSet(trulyNew), fullItems, &fetched, &err)) {
                        for (const auto &fm : fetched) {
                            const MessageRecord mr = fetchedToMessageRecord(fm);
                            if (!mr.isRead && mr.remoteMailboxIds.contains("INBOX")) {
                                ++newInbox;
                                const QString sender = mr.fromName.isEmpty() ? mr.fromEmail : mr.fromName;
                                const QString tid = !mr.threadId.isEmpty()
                                                        ? mr.threadId
                                                        : QString("%1::t::%2").arg(m_account.id, mr.remoteThreadId.isEmpty() ? mr.remoteId : mr.remoteThreadId);
                                if (mr.dateMs >= latestInboxDateMs) {
                                    latestInboxDateMs = mr.dateMs;
                                    latestSender = sender;
                                    latestSubj = mr.subject;
                                    latestThreadId = tid;
                                }
                                const QString foundOtp = OtpDetector::extractCode(mr);
                                if (!foundOtp.isEmpty() && mr.dateMs >= latestOtpDateMs) {
                                    latestOtpDateMs = mr.dateMs;
                                    otpCode = foundOtp;
                                    otpSender = sender;
                                    otpSubj = mr.subject;
                                    otpThreadId = tid;
                                }
                            }
                            newMsgs << mr;
                        }
                    }
                }
            }

            // Refresh flags & X-GM-LABELS on recent existing messages so external changes reflect locally.
            if (hasGmExt && m_db) {
                const quint64 startRefresh = lastUid > 60 ? lastUid - 60 : 1;
                QList<ImapFetchMessage> meta;
                if (client.fetchMessages(QString("%1:%2").arg(startRefresh).arg(lastUid),
                                         "UID FLAGS X-GM-MSGID X-GM-LABELS", &meta, &err)) {
                    for (const auto &fm : meta) {
                        if (!fm.xGmMsgId.isEmpty()) {
                            const QStringList lbls = mapGmLabelsToMailboxIds(fm.gmLabels, fm.flags);
                            const bool isRead = fm.flags.contains("\\Seen", Qt::CaseInsensitive);
                            const bool isStar = fm.flags.contains("\\Flagged", Qt::CaseInsensitive)
                                                || fm.gmLabels.contains("\\Starred", Qt::CaseInsensitive);
                            m_db->updateMessageRemoteState(m_account.id, fm.xGmMsgId, lbls, isRead, isStar);
                        }
                    }
                }
            }
        }

        client.disconnect();
        if (m_db) {
            if (!newMsgs.isEmpty())
                m_db->upsertMessagesBatch(m_account.id, newMsgs, true);
            if (newMaxUid > lastUid)
                m_db->setSyncCursor(m_account.id, "imap_last_uid", QString::number(newMaxUid));
            m_db->updateAccountStatus(m_account.id, "ok", {}, QDateTime::currentMSecsSinceEpoch());
        }

        QMetaObject::invokeMethod(this, [cb = std::move(cb), newInbox, latestSender, latestSubj,
                                         latestThreadId, otpCode, otpSender, otpSubj, otpThreadId]() mutable {
            cb({true, false, newInbox, latestSender, latestSubj, {},
                latestThreadId, otpCode, otpSender, otpSubj, otpThreadId});
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::fetchMessageBody(const QString &, std::function<void(bool ok, const QString &error)> cb) {
    cb(true, {});
}

void GmailImapProvider::downloadAttachment(const QString &attachmentId, const QString &destPath,
                                           std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No database");
        return;
    }
    const QString msgId = attachmentId.section("::a::", 0, 0);
    const MessageRecord m = m_db->message(msgId);
    const QString pw = loadPassword();
    if (m.remoteId.isEmpty() || pw.isEmpty()) {
        cb(false, tr("Missing message or credentials."));
        return;
    }

    dispatchWork([this, m, attachmentId, destPath, pw, cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        if (!client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &err)) {
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err]() mutable { cb(false, err); }, Qt::QueuedConnection);
            return;
        }
        const QString allMail = m_db->syncCursor(m_account.id, "imap_all_mail_box");
        client.selectMailbox(allMail.isEmpty() ? QString("[Gmail]/All Mail") : allMail);
        QList<quint64> uids;
        if (m.remoteId.startsWith("uid_")) {
            uids << m.remoteId.mid(4).toULongLong();
        } else {
            client.searchUids(QString("X-GM-MSGID %1").arg(m.remoteId), &uids, &err);
        }
        bool saved = false;
        if (!uids.isEmpty()) {
            QList<ImapFetchMessage> fetched;
            if (client.fetchMessages(QString::number(uids.first()), "UID BODY.PEEK[]", &fetched, &err) && !fetched.isEmpty()) {
                const ParsedMimeMessage parsed = MimeCodec::parseMessage(fetched.first().bodyBytes);
                const int idx = attachmentId.section("::a::", -1, -1).toInt();
                if (idx >= 0 && idx < parsed.attachments.size()) {
                    QSaveFile out(destPath);
                    out.setDirectWriteFallback(false);
                    const QByteArray &data = parsed.attachments.at(idx).data;
                    if (out.open(QIODevice::WriteOnly) && out.write(data) == data.size() && out.commit()) {
                        m_db->updateAttachmentCachePath(attachmentId, destPath);
                        saved = true;
                    } else {
                        err = out.errorString();
                    }
                }
            }
        }
        client.disconnect();
        QMetaObject::invokeMethod(this, [cb = std::move(cb), saved, err]() mutable {
            cb(saved, saved ? QString() : (err.isEmpty() ? QString("Attachment not found on server.") : err));
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &outcome)> cb) {
    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb({MutationOutcome::AuthError, tr("Missing Gmail App Password.")});
        return;
    }

    dispatchWork([this, op, pw, cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        bool authErr = false;
        if (!client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &err, &authErr)) {
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err, authErr]() mutable {
                cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err});
            }, Qt::QueuedConnection);
            return;
        }

        const QString allMailBox = m_db && !m_db->syncCursor(m_account.id, "imap_all_mail_box").isEmpty()
                                       ? m_db->syncCursor(m_account.id, "imap_all_mail_box")
                                       : QString("[Gmail]/All Mail");
        const QString trashBox = m_db && !m_db->syncCursor(m_account.id, "imap_trash_box").isEmpty()
                                     ? m_db->syncCursor(m_account.id, "imap_trash_box")
                                     : QString("[Gmail]/Trash");
        const QString spamBox = m_db && !m_db->syncCursor(m_account.id, "imap_spam_box").isEmpty()
                                    ? m_db->syncCursor(m_account.id, "imap_spam_box")
                                    : QString("[Gmail]/Spam");
        const QString draftsBox = m_db && !m_db->syncCursor(m_account.id, "imap_drafts_box").isEmpty()
                                      ? m_db->syncCursor(m_account.id, "imap_drafts_box")
                                      : QString("[Gmail]/Drafts");
        const QString sentBox = m_db && !m_db->syncCursor(m_account.id, "imap_sent_box").isEmpty()
                                    ? m_db->syncCursor(m_account.id, "imap_sent_box")
                                    : QString("[Gmail]/Sent Mail");
        const QJsonObject payloadObj = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();
        const QString labelRemote = payloadObj.value("labelRemoteId").toString();

        auto findUidsInCurrent = [&](const QString &remoteId) -> QList<quint64> {
            QList<quint64> uids;
            if (remoteId.startsWith("uid_")) {
                uids << remoteId.mid(4).toULongLong();
                return uids;
            }
            client.searchUids(QString("X-GM-MSGID %1").arg(remoteId), &uids);
            return uids;
        };

        bool ok = true;
        if (op.opType == "archive") {
            if (!client.selectMailbox("INBOX", nullptr, &err)) {
                ok = false;
            } else {
                QList<quint64> uids;
                for (const QString &rid : op.targetIds)
                    uids << findUidsInCurrent(rid);
                if (!uids.isEmpty()) {
                    const QString set = uidListToSet(uids);
                    ok = client.uidStore(set, "+FLAGS.SILENT", "(\\Deleted)", &err)
                         && client.uidExpunge(set, &err);
                }
            }
        } else if (op.opType == "trash" || op.opType == "spam") {
            const QString dest = (op.opType == "trash") ? trashBox : spamBox;
            if (!client.selectMailbox(allMailBox, nullptr, &err))
                client.selectMailbox("INBOX", nullptr, &err);
            QList<quint64> uids;
            for (const QString &rid : op.targetIds)
                uids << findUidsInCurrent(rid);
            if (!uids.isEmpty())
                ok = client.uidMoveOrCopy(uidListToSet(uids), dest, &err);
        } else if (op.opType == "purge") {
            bool purged = false;
            for (const QString &box : QStringList{trashBox, draftsBox}) {
                if (client.selectMailbox(box, nullptr, &err)) {
                    QList<quint64> uids;
                    for (const QString &rid : op.targetIds)
                        uids << findUidsInCurrent(rid);
                    if (!uids.isEmpty()) {
                        const QString set = uidListToSet(uids);
                        ok = client.uidStore(set, "+FLAGS.SILENT", "(\\Deleted)", &err)
                             && client.uidExpunge(set, &err);
                        purged = true;
                        break;
                    }
                }
            }
            if (!purged && !err.isEmpty())
                ok = false;
        } else if (op.opType == "untrash") {
            if (client.selectMailbox(trashBox, nullptr, &err)) {
                QList<quint64> uids;
                for (const QString &rid : op.targetIds)
                    uids << findUidsInCurrent(rid);
                if (!uids.isEmpty())
                    ok = client.uidMoveOrCopy(uidListToSet(uids), "INBOX", &err);
            } else {
                ok = false;
            }
        } else if (op.opType == "mark_read" || op.opType == "mark_unread" || op.opType == "star" || op.opType == "unstar") {
            if (!client.selectMailbox(allMailBox, nullptr, &err))
                client.selectMailbox("INBOX", nullptr, &err);
            QList<quint64> uids;
            for (const QString &rid : op.targetIds)
                uids << findUidsInCurrent(rid);
            if (!uids.isEmpty()) {
                const QString action = (op.opType == "mark_read" || op.opType == "star") ? "+FLAGS.SILENT" : "-FLAGS.SILENT";
                const QString val = (op.opType == "mark_read" || op.opType == "mark_unread") ? "(\\Seen)" : "(\\Flagged)";
                ok = client.uidStore(uidListToSet(uids), action, val, &err);
            }
        } else if (op.opType == "add_label" || op.opType == "remove_label") {
            if (!client.selectMailbox(allMailBox, nullptr, &err))
                client.selectMailbox("INBOX", nullptr, &err);
            QList<quint64> uids;
            for (const QString &rid : op.targetIds)
                uids << findUidsInCurrent(rid);
            if (!uids.isEmpty()) {
                const QString action = (op.opType == "add_label") ? "+X-GM-LABELS" : "-X-GM-LABELS";
                const QString mutf7Lbl = ImapClient::quoteImapString(ImapClient::encodeMutf7(labelRemote));
                ok = client.uidStore(uidListToSet(uids), action, QString("(%1)").arg(mutf7Lbl), &err);
            }
        } else if (op.opType == "mark_mailbox_read") {
            QString mailboxRemoteId = payloadObj.value("mailboxRemoteId").toString();
            if (mailboxRemoteId.isEmpty())
                mailboxRemoteId = op.targetIds.value(0);
            if (mailboxRemoteId.isEmpty()) {
                ok = false;
                err = QStringLiteral("Missing target mailbox for mark_mailbox_read.");
            } else {
                QString targetBox;
                QString criteria = QStringLiteral("UNSEEN");
                bool allowInboxFallback = false;
                if (mailboxRemoteId == "INBOX") {
                    targetBox = QStringLiteral("INBOX");
                } else if (mailboxRemoteId == "TRASH") {
                    targetBox = trashBox;
                } else if (mailboxRemoteId == "SPAM") {
                    targetBox = spamBox;
                } else if (mailboxRemoteId == "DRAFT") {
                    targetBox = draftsBox;
                } else if (mailboxRemoteId == "SENT") {
                    targetBox = sentBox;
                } else if (mailboxRemoteId == "STARRED") {
                    targetBox = allMailBox;
                    criteria = QStringLiteral("UNSEEN FLAGGED");
                    allowInboxFallback = true;
                } else {
                    targetBox = ImapClient::encodeMutf7(mailboxRemoteId);
                }

                bool selected = client.selectMailbox(targetBox, nullptr, &err);
                if (!selected && allowInboxFallback && targetBox != QLatin1String("INBOX")) {
                    err.clear();
                    selected = client.selectMailbox(QStringLiteral("INBOX"), nullptr, &err);
                }
                if (!selected) {
                    ok = false;
                } else {
                    QList<quint64> uids;
                    if (!client.searchUids(criteria, &uids, &err)) {
                        ok = false;
                    } else if (!uids.isEmpty()) {
                        for (int i = 0; i < uids.size(); i += 200) {
                            const QList<quint64> chunk = uids.mid(i, 200);
                            if (!client.uidStore(uidListToSet(chunk), "+FLAGS.SILENT", "(\\Seen)", &err)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
            }
        }

        client.disconnect();
        QMetaObject::invokeMethod(this, [cb = std::move(cb), ok, err]() mutable {
            if (ok)
                cb({MutationOutcome::Succeeded, {}});
            else
                cb({MutationOutcome::RejectedError, err});
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                                    std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) {
    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb({MutationOutcome::AuthError, tr("Missing Gmail App Password.")}, {});
        return;
    }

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
    input.rfcMessageId = QString("<%1@mailien.local>").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QByteArray rawMime = MimeCodec::buildRawMime(input);

    QStringList rcpts;
    for (const auto &a : draft.to) rcpts << a.email;
    for (const auto &a : draft.cc) rcpts << a.email;
    for (const auto &a : draft.bcc) rcpts << a.email;

    const QString oldRemoteDraftId = (!draft.remoteDraftId.isEmpty() && !draft.remoteDraftId.startsWith("local_draft_"))
                                         ? draft.remoteDraftId
                                         : QString();

    dispatchWork([this, pw, identity, rcpts, rawMime, msgId = input.rfcMessageId, oldRemoteDraftId, cb = std::move(cb)]() mutable {
        QString err;
        bool authErr = false;
        const auto sec = static_cast<SmtpClient::Security>(m_smtpSec);
        const bool ok = SmtpClient::send(m_smtpHost, m_smtpPort, sec, m_account.email, pw,
                                         identity.email, rcpts, rawMime, &err, &authErr);
        if (ok && !oldRemoteDraftId.isEmpty()) {
            QMutexLocker lock(&m_imapLock);
            ImapClient client;
            QString imapErr;
            bool imapAuth = false;
            if (client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &imapErr, &imapAuth)) {
                const QString draftsBox = m_db && !m_db->syncCursor(m_account.id, "imap_drafts_box").isEmpty()
                                              ? m_db->syncCursor(m_account.id, "imap_drafts_box")
                                              : QString("[Gmail]/Drafts");
                const QString allMailBox = m_db && !m_db->syncCursor(m_account.id, "imap_all_mail_box").isEmpty()
                                               ? m_db->syncCursor(m_account.id, "imap_all_mail_box")
                                               : QString("[Gmail]/All Mail");
                for (const QString &box : QStringList{draftsBox, allMailBox}) {
                    if (!client.selectMailbox(box, nullptr, &imapErr))
                        continue;
                    QList<quint64> uids;
                    if (oldRemoteDraftId.startsWith("uid_"))
                        uids << oldRemoteDraftId.mid(4).toULongLong();
                    else
                        client.searchUids(QString("X-GM-MSGID %1").arg(oldRemoteDraftId), &uids);
                    if (!uids.isEmpty()) {
                        const QString set = uidListToSet(uids);
                        client.uidStore(set, "+FLAGS.SILENT", "(\\Deleted)", &imapErr);
                        client.uidExpunge(set, &imapErr);
                        break;
                    }
                }
                client.disconnect();
            }
        }
        QMetaObject::invokeMethod(this, [cb = std::move(cb), ok, err, authErr, msgId]() mutable {
            if (ok)
                cb({MutationOutcome::Succeeded, {}}, msgId);
            else
                cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err}, {});
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::deleteDraft(const QString &remoteDraftId,
                                    std::function<void(const MutationOutcome &outcome)> cb) {
    if (remoteDraftId.isEmpty() || remoteDraftId.startsWith("local_draft_")) {
        cb({MutationOutcome::Succeeded, {}});
        return;
    }
    const QString pw = loadPassword();
    if (pw.isEmpty()) {
        cb({MutationOutcome::AuthError, tr("Missing Gmail App Password.")});
        return;
    }
    dispatchWork([this, remoteDraftId, pw, cb = std::move(cb)]() mutable {
        QMutexLocker lock(&m_imapLock);
        ImapClient client;
        QString err;
        bool authErr = false;
        if (!client.connectAndLogin(m_imapHost, m_imapPort, m_imapTls, m_account.email, pw, &err, &authErr)) {
            QMetaObject::invokeMethod(this, [cb = std::move(cb), err, authErr]() mutable {
                cb({authErr ? MutationOutcome::AuthError : MutationOutcome::RetryableError, err});
            }, Qt::QueuedConnection);
            return;
        }
        const QString draftsBox = m_db && !m_db->syncCursor(m_account.id, "imap_drafts_box").isEmpty()
                                      ? m_db->syncCursor(m_account.id, "imap_drafts_box")
                                      : QString("[Gmail]/Drafts");
        const QString allMailBox = m_db && !m_db->syncCursor(m_account.id, "imap_all_mail_box").isEmpty()
                                       ? m_db->syncCursor(m_account.id, "imap_all_mail_box")
                                       : QString("[Gmail]/All Mail");
        bool ok = true;
        for (const QString &box : QStringList{draftsBox, allMailBox}) {
            if (!client.selectMailbox(box, nullptr, &err))
                continue;
            QList<quint64> uids;
            if (remoteDraftId.startsWith("uid_"))
                uids << remoteDraftId.mid(4).toULongLong();
            else
                client.searchUids(QString("X-GM-MSGID %1").arg(remoteDraftId), &uids);
            if (!uids.isEmpty()) {
                const QString set = uidListToSet(uids);
                ok = client.uidStore(set, "+FLAGS.SILENT", "(\\Deleted)", &err)
                     && client.uidExpunge(set, &err);
                break;
            }
        }
        client.disconnect();
        QMetaObject::invokeMethod(this, [cb = std::move(cb), ok, err]() mutable {
            if (ok)
                cb({MutationOutcome::Succeeded, {}});
            else
                cb({MutationOutcome::RejectedError, err});
        }, Qt::QueuedConnection);
    });
}

void GmailImapProvider::startPush() {
    m_pushEnabled = true;
    openIdleSocket();
}

void GmailImapProvider::stopPush() {
    m_pushEnabled = false;
    m_idleRefreshTimer.stop();
    m_idleResponseTimer.stop();
    m_idleReconnectTimer.stop();
    closeIdleSocket();
}

void GmailImapProvider::resetConnections() {
    m_idleReconnectBackoffMs = m_idleReconnectInitialMs;
    m_idleRefreshTimer.stop();
    m_idleResponseTimer.stop();
    m_idleReconnectTimer.stop();
    closeIdleSocket();
    if (m_pushEnabled) {
        m_idleNeedsCatchupSync = true;
        openIdleSocket();
    }
}

void GmailImapProvider::closeIdleSocket() {
    m_idleRefreshTimer.stop();
    m_idleResponseTimer.stop();
    if (m_idleSock) {
        m_idleSock->disconnect(this);
        if (m_idleSock->state() == QAbstractSocket::ConnectedState)
            m_idleSock->write("DONE\r\nI9 LOGOUT\r\n");
        m_idleSock->abort();
        m_idleSock->deleteLater();
        m_idleSock = nullptr;
    }
    m_idleState = 0;
    m_idleAwaitingDone = false;
    m_idleActiveTag.clear();
    m_idleBuf.clear();
}

void GmailImapProvider::scheduleIdleReconnect() {
    closeIdleSocket();
    if (!m_pushEnabled)
        return;
    if (m_idleEverConnected)
        m_idleNeedsCatchupSync = true;
    m_idleReconnectTimer.start(m_idleReconnectBackoffMs);
    m_idleReconnectBackoffMs = std::min(m_idleReconnectBackoffMs * 2, 60000);
}

void GmailImapProvider::openIdleSocket() {
    if (!m_pushEnabled || m_idleSock)
        return;
    const QString pw = loadPassword();
    if (pw.isEmpty())
        return;

    m_idleSock = new QSslSocket(this);
    m_idleState = 1;
    m_idleAwaitingDone = false;
    m_idleTagSeq = 2;
    m_idleActiveTag.clear();
    m_idleResponseTimer.start(m_idleResponseTimeoutMs);

    connect(m_idleSock, &QSslSocket::readyRead, this, [this, pw] {
        if (!m_idleSock)
            return;
        m_idleBuf += m_idleSock->readAll();
        while (m_idleSock) {
            const int nl = m_idleBuf.indexOf('\n');
            if (nl < 0)
                break;
            const QByteArray line = m_idleBuf.left(nl + 1).trimmed();
            m_idleBuf.remove(0, nl + 1);
            if (line.startsWith("* BYE")) {
                scheduleIdleReconnect();
                return;
            }
            if (m_idleState == 1 && line.startsWith("* OK")) {
                m_idleState = 2;
                const QString cmd = QString("I1 LOGIN %1 %2\r\n")
                                        .arg(ImapClient::quoteImapString(m_account.email),
                                             ImapClient::quoteImapString(pw));
                m_idleSock->write(cmd.toUtf8());
                m_idleResponseTimer.start(m_idleResponseTimeoutMs);
            } else if (m_idleState == 2 && line.startsWith("I1 OK")) {
                m_idleState = 3;
                m_idleSock->write("I2 SELECT INBOX\r\n");
                m_idleResponseTimer.start(m_idleResponseTimeoutMs);
            } else if (m_idleState == 2 && (line.startsWith("I1 NO") || line.startsWith("I1 BAD"))) {
                scheduleIdleReconnect();
                return;
            } else if (m_idleState == 3 && line.startsWith("I2 OK")) {
                m_idleState = 4;
                m_idleReconnectBackoffMs = m_idleReconnectInitialMs;
                m_idleEverConnected = true;
                m_idleActiveTag = "I" + QByteArray::number(++m_idleTagSeq);
                m_idleSock->write(m_idleActiveTag + " IDLE\r\n");
                m_idleResponseTimer.start(m_idleResponseTimeoutMs);
                m_idleRefreshTimer.start();
                if (m_idleNeedsCatchupSync) {
                    m_idleNeedsCatchupSync = false;
                    emit pushChangesDetected();
                }
            } else if (m_idleState == 3 && (line.startsWith("I2 NO") || line.startsWith("I2 BAD"))) {
                scheduleIdleReconnect();
                return;
            } else if (m_idleState == 4) {
                if (line.startsWith('+')) {
                    m_idleResponseTimer.stop();
                } else if (m_idleAwaitingDone && !m_idleActiveTag.isEmpty() && line.startsWith(m_idleActiveTag + " OK")) {
                    m_idleAwaitingDone = false;
                    m_idleResponseTimer.stop();
                    m_idleActiveTag = "I" + QByteArray::number(++m_idleTagSeq);
                    m_idleSock->write(m_idleActiveTag + " IDLE\r\n");
                    m_idleResponseTimer.start(m_idleResponseTimeoutMs);
                } else if (!m_idleActiveTag.isEmpty()
                           && (line.startsWith(m_idleActiveTag + " NO") || line.startsWith(m_idleActiveTag + " BAD"))) {
                    scheduleIdleReconnect();
                    return;
                } else if (line.contains(" EXISTS") || line.contains(" EXPUNGE")) {
                    emit pushChangesDetected();
                }
            }
        }
    });
    connect(m_idleSock, &QSslSocket::disconnected, this, [this] {
        scheduleIdleReconnect();
    });
    connect(m_idleSock, &QAbstractSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        scheduleIdleReconnect();
    });
    connect(m_idleSock, &QSslSocket::sslErrors, this, [this](const QList<QSslError> &) {
        scheduleIdleReconnect();
    });

    if (m_imapTls)
        m_idleSock->connectToHostEncrypted(m_imapHost, m_imapPort);
    else
        m_idleSock->connectToHost(m_imapHost, m_imapPort);
}
