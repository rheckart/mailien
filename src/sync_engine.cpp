#include "sync_engine.h"
#include "desktop_integration.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "jmap_provider.h"
#include "mime_codec.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>

SyncEngine::SyncEngine(DbStore *db, SecretStore *secrets, QObject *parent)
    : QObject(parent), m_db(db), m_secrets(secrets) {
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(15000);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] { flushOutbox(); });
}

SyncEngine::~SyncEngine() {
    for (auto *p : m_providers)
        p->stopPush();
}

MailProvider *SyncEngine::createProvider(const AccountRecord &acc) {
    if (acc.provider == "fastmail_jmap")
        return new JmapProvider(acc, m_db, m_secrets, this);
    if (acc.provider == "gmail_oauth")
        return new GmailApiProvider(acc, m_db, m_secrets, this);
    if (acc.provider == "gmail_imap")
        return new GmailImapProvider(acc, m_db, m_secrets, this);
    return nullptr;
}

void SyncEngine::registerProviderForTest(const QString &accountId, MailProvider *provider) {
    if (auto *old = m_providers.take(accountId)) {
        old->stopPush();
        old->deleteLater();
    }
    provider->setParent(this);
    connect(provider, &MailProvider::pushChangesDetected, this, [this, accountId] { syncAccount(accountId); });
    m_providers.insert(accountId, provider);
}

void SyncEngine::reloadAccounts() {
    if (!m_db)
        return;
    const auto accs = m_db->accounts();
    QSet<QString> validIds;
    for (const auto &acc : accs) {
        if (acc.id.startsWith("demo_"))
            continue;
        validIds.insert(acc.id);
        if (!m_providers.contains(acc.id)) {
            if (auto *p = createProvider(acc)) {
                connect(p, &MailProvider::pushChangesDetected, this, [this, id = acc.id] { syncAccount(id); });
                if (auto *jmap = qobject_cast<JmapProvider *>(p)) {
                    connect(jmap, &JmapProvider::sessionUsernameDiscovered, this,
                            [this](const QString &accId, const QString &) {
                                emit accountMetadataUpdated(accId);
                            });
                }
                m_providers.insert(acc.id, p);
                if (m_windowActive)
                    p->startPush();
            }
        }
    }
    for (const QString &existingId : m_providers.keys()) {
        if (!validIds.contains(existingId) && !existingId.startsWith("test_")) {
            auto *p = m_providers.take(existingId);
            p->stopPush();
            p->deleteLater();
        }
    }
}

void SyncEngine::setWindowActive(bool active) {
    m_windowActive = active;
    for (auto *p : m_providers) {
        if (active)
            p->startPush();
        else if (p->providerType() == "gmail_oauth")
            p->stopPush();
    }
}

void SyncEngine::syncAll() {
    reloadAccounts();
    for (const QString &id : m_providers.keys())
        syncAccount(id);
}

void SyncEngine::syncAccount(const QString &accountId) {
    auto *p = m_providers.value(accountId);
    if (!p || m_syncingAccounts.contains(accountId))
        return;

    m_syncingAccounts.insert(accountId);
    if (m_db)
        m_db->updateAccountStatus(accountId, "syncing");
    emit syncStateChanged();
    emit accountsChanged();

    const bool hadCursor = m_db && (!m_db->syncCursor(accountId, "jmap_email_state").isEmpty()
                                    || !m_db->syncCursor(accountId, "gmail_history_id").isEmpty()
                                    || !m_db->syncCursor(accountId, "imap_last_uid").isEmpty());

    auto finish = [this, accountId, hadCursor](const SyncSummary &sum) {
        m_syncingAccounts.remove(accountId);
        if (m_db) {
            if (sum.ok) {
                m_db->updateAccountStatus(accountId, "ok", {}, QDateTime::currentMSecsSinceEpoch());
            } else {
                m_db->updateAccountStatus(accountId, sum.authError ? "needs_reauth" : "error", sum.errorText);
            }
        }
        emit syncStateChanged();
        emit accountsChanged();
        emit mailboxesChanged();
        emit threadsChanged();
        if (!sum.ok && sum.authError)
            emit accountAuthRequired(accountId, sum.errorText);
        if (sum.ok && hadCursor && m_notificationsEnabled && sum.newInboxCount > 0) {
            const QString title = sum.newInboxCount == 1
                                      ? (sum.latestSender.isEmpty() ? tr("New email") : sum.latestSender)
                                      : tr("%Ln new emails", "", sum.newInboxCount);
            DesktopIntegration::notifyNewMail(title, sum.latestSubject);
        }
    };

    if (hadCursor)
        p->syncChanges(std::move(finish));
    else
        p->syncInitial(std::move(finish));
}

void SyncEngine::syncMailbox(const QString &accountId, const QString &remoteMailboxId) {
    auto *p = m_providers.value(accountId);
    const QString key = accountId + ":" + remoteMailboxId;
    if (!p || remoteMailboxId.isEmpty() || m_syncingMailboxes.contains(key))
        return;

    m_syncingMailboxes.insert(key);
    p->syncMailbox(remoteMailboxId, [this, accountId, key](const SyncSummary &sum) {
        m_syncingMailboxes.remove(key);
        if (!sum.ok && sum.authError)
            emit accountAuthRequired(accountId, sum.errorText);
        emit mailboxesChanged();
        emit threadsChanged();
        emit syncStateChanged();
    });
}

void SyncEngine::queueAndExecuteMutation(const QString &threadId, const QString &opType,
                                         const QString &labelRemoteId) {
    const QString tid = threadId;
    const QString opName = opType;
    const QString labelId = labelRemoteId;
    if (!m_db)
        return;
    const ThreadRecord tr = m_db->thread(tid);
    if (tr.id.isEmpty())
        return;
    const QStringList remoteIds = m_db->threadMessageRemoteIds(tid);
    if (remoteIds.isEmpty())
        return;

    QJsonObject preMailboxIds;
    for (const auto &msg : m_db->threadMessages(tid)) {
        QJsonArray arr;
        for (const QString &mbRemoteId : msg.remoteMailboxIds)
            arr.append(mbRemoteId);
        preMailboxIds.insert(msg.remoteId, arr);
    }

    // Apply immediately in local SQLite for responsive UI.
    m_db->applyLocalThreadMutation(tid, opName, labelId);
    emit mailboxesChanged();
    emit threadsChanged();

    if (tr.accountId.startsWith("demo_"))
        return;

    OutboxOpRecord op;
    op.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    op.accountId = tr.accountId;
    op.opType = opName;
    op.targetIds = remoteIds;
    QJsonObject payloadObj;
    if (!labelId.isEmpty())
        payloadObj.insert("labelRemoteId", labelId);
    if (!preMailboxIds.isEmpty())
        payloadObj.insert("preMailboxIds", preMailboxIds);
    if (!payloadObj.isEmpty())
        op.payloadJson = QString::fromUtf8(QJsonDocument(payloadObj).toJson(QJsonDocument::Compact));
    op.status = "pending";
    op.createdAt = QDateTime::currentMSecsSinceEpoch();
    op.updatedAt = op.createdAt;
    m_db->enqueueOutboxOp(op);
    emit outboxChanged();

    flushOutbox(tr.accountId);
}

void SyncEngine::flushOutbox(const QString &accountId) {
    if (!m_db)
        return;
    if (!accountId.isEmpty()) {
        if (!m_flushingAccounts.contains(accountId)) {
            m_flushingAccounts.insert(accountId);
            processNextOutboxOp(accountId);
        }
        return;
    }
    for (const QString &id : m_providers.keys())
        flushOutbox(id);
}

void SyncEngine::processNextOutboxOp(const QString &accountId) {
    if (!m_db) {
        m_flushingAccounts.remove(accountId);
        return;
    }
    const auto ops = m_db->pendingOutboxOps(accountId);
    if (ops.isEmpty()) {
        m_flushingAccounts.remove(accountId);
        emit outboxChanged();
        return;
    }
    auto *p = m_providers.value(accountId);
    if (!p) {
        m_flushingAccounts.remove(accountId);
        return;
    }

    const OutboxOpRecord op = ops.first();
    auto locker = std::make_shared<QEventLoopLocker>();
    p->executeMutation(op, [this, accountId, op, locker](const MutationOutcome &outcome) {
        Q_UNUSED(locker);
        if (outcome.status == MutationOutcome::Succeeded) {
            m_db->markOutboxOpDone(op.id);
            emit outboxChanged();
            processNextOutboxOp(accountId);
        } else if (outcome.status == MutationOutcome::RetryableError) {
            m_db->markOutboxOpQueued(op.id, outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            if (!m_retryTimer.isActive())
                m_retryTimer.start();
        } else if (outcome.status == MutationOutcome::AuthError) {
            m_db->markOutboxOpQueued(op.id, outcome.errorText);
            m_db->updateAccountStatus(accountId, "needs_reauth", outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            emit accountsChanged();
            emit accountAuthRequired(accountId, outcome.errorText);
        } else {
            // Rejected by server: mark failed, trigger rollback sync from server, and surface error!
            m_db->markOutboxOpFailed(op.id, outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            emit mutationRejected(accountId, outcome.errorText);
            syncAccount(accountId);
        }
    });
}

void SyncEngine::sendDraft(const DraftRecord &draft, const IdentityRecord &identity,
                           std::function<void(bool ok, const QString &error)> cb) {
    auto cleanupLocalDraft = [this, draft]() {
        if (!m_db)
            return;
        if (!draft.id.isEmpty())
            m_db->deleteDraft(draft.id);
        QStringList toDelete;
        if (!draft.remoteDraftId.isEmpty())
            toDelete << draft.remoteDraftId;
        if (!draft.id.isEmpty()) {
            const QString localRid = QStringLiteral("local_draft_") + draft.id;
            if (!toDelete.contains(localRid))
                toDelete << localRid;
        }
        if (!toDelete.isEmpty())
            m_db->deleteMessagesByRemoteIds(draft.accountId, toDelete);
        emit mailboxesChanged();
        emit threadsChanged();
    };

    if (draft.accountId.startsWith("demo_")) {
        cleanupLocalDraft();
        cb(true, {});
        return;
    }
    auto *p = m_providers.value(draft.accountId);
    if (!p) {
        cb(false, tr("Account provider is not connected."));
        return;
    }
    auto locker = std::make_shared<QEventLoopLocker>();
    p->sendMessage(draft, identity, [this, draft, cleanupLocalDraft, locker, cb = std::move(cb)](
                                        const MutationOutcome &outcome, const QString &) mutable {
        Q_UNUSED(locker);
        if (outcome.status == MutationOutcome::Succeeded) {
            cleanupLocalDraft();
            syncAccount(draft.accountId);
            cb(true, {});
        } else {
            if (outcome.status == MutationOutcome::AuthError)
                emit accountAuthRequired(draft.accountId, outcome.errorText);
            else
                emit mutationRejected(draft.accountId, outcome.errorText);
            cb(false, outcome.errorText);
        }
    });
}

void SyncEngine::saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                           const QString &oldLocalRemoteId,
                           std::function<void(bool ok, const QString &savedRemoteId,
                                              const QString &savedRemoteThreadId, const QString &error)> cb) {
    if (draft.accountId.startsWith("demo_")) {
        cb(true, oldLocalRemoteId, draft.threadRemoteId, {});
        return;
    }
    auto *p = m_providers.value(draft.accountId);
    if (!p) {
        cb(false, {}, {}, tr("Account provider is not connected."));
        return;
    }
    auto locker = std::make_shared<QEventLoopLocker>();
    p->saveDraft(draft, identity, [this, draft, identity, oldLocalRemoteId, locker, cb = std::move(cb)](
                                      const MutationOutcome &outcome, const QString &savedRemoteId,
                                      const QString &savedRemoteThreadId) mutable {
        Q_UNUSED(locker);
        if (outcome.status == MutationOutcome::Succeeded && !savedRemoteId.isEmpty()) {
            const QString effectiveThreadId = !savedRemoteThreadId.isEmpty()
                                                  ? savedRemoteThreadId
                                                  : (!draft.threadRemoteId.isEmpty() ? draft.threadRemoteId : savedRemoteId);
            if (m_db) {
                QStringList staleIds;
                if (!oldLocalRemoteId.isEmpty() && oldLocalRemoteId != savedRemoteId)
                    staleIds << oldLocalRemoteId;
                if (!draft.remoteDraftId.isEmpty() && draft.remoteDraftId != savedRemoteId
                    && !staleIds.contains(draft.remoteDraftId)) {
                    staleIds << draft.remoteDraftId;
                }
                if (!staleIds.isEmpty())
                    m_db->deleteMessagesByRemoteIds(draft.accountId, staleIds);

                DraftRecord updatedDraft = draft;
                updatedDraft.remoteDraftId = savedRemoteId;
                updatedDraft.threadRemoteId = effectiveThreadId;
                updatedDraft.updatedAt = QDateTime::currentMSecsSinceEpoch();
                m_db->saveDraft(updatedDraft);

                MessageRecord msg;
                msg.accountId = draft.accountId;
                msg.remoteId = savedRemoteId;
                msg.remoteThreadId = effectiveThreadId;
                msg.inReplyTo = draft.replyToMessageId;
                msg.fromName = identity.name;
                msg.fromEmail = identity.email;
                msg.to = draft.to;
                msg.cc = draft.cc;
                msg.bcc = draft.bcc;
                msg.subject = draft.subject;
                msg.bodyText = draft.bodyText;
                msg.bodyHtml = draft.bodyHtml;
                msg.snippet = MimeCodec::snippetFromBody(draft.bodyText, draft.bodyHtml);
                msg.dateMs = updatedDraft.updatedAt;
                msg.isRead = true;
                msg.isDraft = true;
                msg.hasAttachments = !draft.attachmentPaths.isEmpty();
                const MailboxRecord draftsMb = m_db->mailboxByRole(draft.accountId, "drafts");
                if (!draftsMb.remoteId.isEmpty())
                    msg.remoteMailboxIds = {draftsMb.remoteId};
                m_db->upsertMessagesBatch(draft.accountId, {msg}, false);
            }
            emit mailboxesChanged();
            emit threadsChanged();
            cb(true, savedRemoteId, effectiveThreadId, {});
        } else {
            if (outcome.status == MutationOutcome::AuthError)
                emit accountAuthRequired(draft.accountId, outcome.errorText);
            cb(false, {}, {}, outcome.errorText);
        }
    });
}

void SyncEngine::deleteDraft(const QString &accountId, const QString &remoteDraftId,
                             std::function<void(bool ok, const QString &error)> cb) {
    if (accountId.startsWith("demo_") || remoteDraftId.isEmpty() || remoteDraftId.startsWith("local_draft_")) {
        cb(true, {});
        return;
    }
    auto *p = m_providers.value(accountId);
    if (!p) {
        cb(false, tr("Account provider is not connected."));
        return;
    }
    auto locker = std::make_shared<QEventLoopLocker>();
    p->deleteDraft(remoteDraftId, [this, accountId, locker, cb = std::move(cb)](const MutationOutcome &outcome) mutable {
        Q_UNUSED(locker);
        if (outcome.status == MutationOutcome::Succeeded) {
            cb(true, {});
        } else {
            if (outcome.status == MutationOutcome::AuthError)
                emit accountAuthRequired(accountId, outcome.errorText);
            else
                emit mutationRejected(accountId, outcome.errorText);
            cb(false, outcome.errorText);
        }
    });
}

void SyncEngine::fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No DB");
        return;
    }
    const MessageRecord m = m_db->message(messageId);
    if (m.accountId.startsWith("demo_")) {
        cb(true, {});
        return;
    }
    if (auto *p = m_providers.value(m.accountId))
        p->fetchMessageBody(messageId, std::move(cb));
    else
        cb(false, tr("Provider unavailable."));
}

void SyncEngine::downloadAttachment(const QString &attachmentId, const QString &destPath,
                                    std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db) {
        cb(false, "No DB");
        return;
    }
    const QString msgId = attachmentId.section("::a::", 0, 0);
    const MessageRecord m = m_db->message(msgId);
    if (m.accountId.startsWith("demo_")) {
        QSaveFile f(destPath);
        f.setDirectWriteFallback(false);
        if (f.open(QIODevice::WriteOnly)) {
            f.write("Mailien demo attachment content.\n");
            f.commit();
            cb(true, {});
        } else {
            cb(false, f.errorString());
        }
        return;
    }
    if (auto *p = m_providers.value(m.accountId))
        p->downloadAttachment(attachmentId, destPath, std::move(cb));
    else
        cb(false, tr("Provider unavailable."));
}
