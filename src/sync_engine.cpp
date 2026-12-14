#include "sync_engine.h"
#include "desktop_integration.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "jmap_provider.h"
#include "mime_codec.h"

#include <QDBusConnection>
#include <QDateTime>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>

namespace {

bool isOffscreenRun() {
    return !qobject_cast<QGuiApplication *>(QCoreApplication::instance())
           || qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT")
           || QGuiApplication::platformName() == QLatin1String("offscreen");
}

QString buildMutationPayloadJson(const QString &labelRemoteId, const QJsonObject &preMailboxIds,
                                 const QJsonArray &remoteThreadIds) {
    QJsonObject payloadObj;
    if (!labelRemoteId.isEmpty())
        payloadObj.insert(QStringLiteral("labelRemoteId"), labelRemoteId);
    if (!preMailboxIds.isEmpty())
        payloadObj.insert(QStringLiteral("preMailboxIds"), preMailboxIds);
    if (!remoteThreadIds.isEmpty())
        payloadObj.insert(QStringLiteral("remoteThreadIds"), remoteThreadIds);
    if (payloadObj.isEmpty())
        return {};
    return QString::fromUtf8(QJsonDocument(payloadObj).toJson(QJsonDocument::Compact));
}

} // namespace

SyncEngine::SyncEngine(DbStore *db, SecretStore *secrets, QObject *parent)
    : QObject(parent), m_db(db), m_secrets(secrets) {
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(15000);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] { flushOutbox(); });

    m_periodicSyncTimer.setInterval(5 * 60 * 1000);
    connect(&m_periodicSyncTimer, &QTimer::timeout, this, [this] {
        checkStuckSyncs();
        syncAllInternal(false);
        flushOutbox();
    });
    m_periodicSyncTimer.start();

    m_monoClock.start();
    m_lastHealthWallMs = QDateTime::currentMSecsSinceEpoch();
    m_lastHealthMonoMs = m_monoClock.elapsed();

    m_healthTimer.setInterval(30000);
    connect(&m_healthTimer, &QTimer::timeout, this, &SyncEngine::checkHealth);
    m_healthTimer.start();

    m_resumeTimer.setSingleShot(true);
    m_resumeTimer.setInterval(2500);
    connect(&m_resumeTimer, &QTimer::timeout, this, &SyncEngine::performResumeRecovery);

    if (!isOffscreenRun()) {
        QDBusConnection::systemBus().connect(
            QStringLiteral("org.freedesktop.login1"),
            QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"),
            QStringLiteral("PrepareForSleep"),
            this, SLOT(onPrepareForSleep(bool)));

        if (QNetworkInformation::loadDefaultBackend()) {
            if (auto *netInfo = QNetworkInformation::instance()) {
                m_lastReachability = netInfo->reachability();
                connect(netInfo, &QNetworkInformation::reachabilityChanged, this,
                        [this](QNetworkInformation::Reachability reachability) {
                            const bool wasOffline = m_lastReachability != QNetworkInformation::Reachability::Online;
                            m_lastReachability = reachability;
                            if (reachability == QNetworkInformation::Reachability::Online && wasOffline)
                                handleSystemResume();
                        });
            }
        }
    }
}

SyncEngine::~SyncEngine() {
    m_periodicSyncTimer.stop();
    m_healthTimer.stop();
    m_resumeTimer.stop();
    for (auto *p : m_providers)
        p->stopPush();
}

void SyncEngine::setResilienceTimersForTest(int periodicSyncMs, int syncTimeoutMs, int healthCheckMs,
                                            int resumeDebounceMs, int windowSyncThresholdMs) {
    m_syncTimeoutMs = std::max(10, syncTimeoutMs);
    m_windowSyncThresholdMs = std::max(0, windowSyncThresholdMs);
    if (periodicSyncMs > 0)
        m_periodicSyncTimer.start(periodicSyncMs);
    else
        m_periodicSyncTimer.stop();
    if (healthCheckMs > 0)
        m_healthTimer.start(healthCheckMs);
    else
        m_healthTimer.stop();
    m_resumeTimer.setInterval(std::max(10, resumeDebounceMs));
}

void SyncEngine::onPrepareForSleep(bool goingToSleep) {
    if (!goingToSleep)
        handleSystemResume();
}

void SyncEngine::handleSystemResume() {
    if (m_providers.isEmpty())
        return;
    m_resumeTimer.start();
}

void SyncEngine::checkHealth() {
    const qint64 nowWall = QDateTime::currentMSecsSinceEpoch();
    const qint64 nowMono = m_monoClock.elapsed();
    const qint64 wallDelta = nowWall - m_lastHealthWallMs;
    const qint64 monoDelta = nowMono - m_lastHealthMonoMs;
    m_lastHealthWallMs = nowWall;
    m_lastHealthMonoMs = nowMono;

    if (wallDelta - monoDelta > 60000 || wallDelta > m_healthTimer.interval() + 90000) {
        handleSystemResume();
        return;
    }
    checkStuckSyncs();
}

void SyncEngine::checkStuckSyncs() {
    if (m_syncingAccounts.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList stuckIds;
    for (const QString &accId : std::as_const(m_syncingAccounts)) {
        const qint64 started = m_syncStartedAtMs.value(accId, 0);
        if (started > 0 && now - started >= m_syncTimeoutMs)
            stuckIds << accId;
    }
    if (stuckIds.isEmpty())
        return;
    for (const QString &accId : stuckIds) {
        m_syncingAccounts.remove(accId);
        m_syncStartedAtMs.remove(accId);
        ++m_syncGeneration[accId];
        if (auto *p = m_providers.value(accId))
            p->resetConnections();
    }
    emit syncStateChanged();
    for (const QString &accId : stuckIds)
        syncAccount(accId);
}

void SyncEngine::performResumeRecovery() {
    if (m_providers.isEmpty())
        return;
    const bool hadStuck = !m_syncingAccounts.isEmpty();
    for (const QString &accId : m_syncingAccounts.values()) {
        ++m_syncGeneration[accId];
        m_syncStartedAtMs.remove(accId);
    }
    m_syncingAccounts.clear();
    if (hadStuck)
        emit syncStateChanged();

    for (auto *p : m_providers) {
        p->resetConnections();
        p->setActiveMode(m_windowActive);
    }
    syncAllInternal(false);
    flushOutbox();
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
        if (acc.status != "needs_reauth")
            m_authFailedAccounts.remove(acc.id);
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
                p->setActiveMode(m_windowActive);
                p->startPush();
            }
        }
    }
    for (const QString &existingId : m_providers.keys()) {
        if (!validIds.contains(existingId) && !existingId.startsWith("test_")) {
            auto *p = m_providers.take(existingId);
            p->stopPush();
            p->deleteLater();
            m_syncingAccounts.remove(existingId);
            m_syncStartedAtMs.remove(existingId);
            m_authFailedAccounts.remove(existingId);
            ++m_syncGeneration[existingId];
        }
    }
}

void SyncEngine::setWindowActive(bool active) {
    const bool becameActive = active && !m_windowActive;
    m_windowActive = active;
    for (auto *p : m_providers)
        p->setActiveMode(active);
    if (becameActive && !m_providers.isEmpty()) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (m_lastSyncAllMs == 0 || now - m_lastSyncAllMs >= m_windowSyncThresholdMs)
            syncAllInternal(false);
    }
}

void SyncEngine::syncAll() {
    reloadAccounts();
    m_authFailedAccounts.clear();
    syncAllInternal(true);
}

void SyncEngine::syncAllInternal(bool includeAuthFailed) {
    if (m_providers.isEmpty())
        return;
    m_lastSyncAllMs = QDateTime::currentMSecsSinceEpoch();
    for (const QString &id : m_providers.keys()) {
        if (!includeAuthFailed && m_authFailedAccounts.contains(id))
            continue;
        syncAccount(id);
    }
}

void SyncEngine::syncAccount(const QString &accountId) {
    auto *p = m_providers.value(accountId);
    if (!p)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_syncingAccounts.contains(accountId)) {
        const qint64 started = m_syncStartedAtMs.value(accountId, 0);
        if (started == 0 || now - started < m_syncTimeoutMs)
            return;
        m_syncingAccounts.remove(accountId);
        m_syncStartedAtMs.remove(accountId);
        ++m_syncGeneration[accountId];
        p->resetConnections();
    }

    const quint64 gen = ++m_syncGeneration[accountId];
    m_syncingAccounts.insert(accountId);
    m_syncStartedAtMs.insert(accountId, now);
    if (m_db)
        m_db->updateAccountStatus(accountId, "syncing");
    emit syncStateChanged();
    emit accountsChanged();

    const bool hadCursor = m_db && (!m_db->syncCursor(accountId, "jmap_email_state").isEmpty()
                                    || !m_db->syncCursor(accountId, "gmail_history_id").isEmpty()
                                    || !m_db->syncCursor(accountId, "imap_last_uid").isEmpty());

    auto finish = [this, accountId, hadCursor, gen](const SyncSummary &sum) {
        if (m_syncGeneration.value(accountId) != gen)
            return;
        m_syncingAccounts.remove(accountId);
        m_syncStartedAtMs.remove(accountId);
        if (sum.ok) {
            m_authFailedAccounts.remove(accountId);
            m_lastSyncAllMs = QDateTime::currentMSecsSinceEpoch();
        } else if (sum.authError) {
            m_authFailedAccounts.insert(accountId);
        }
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
            if (!sum.otpCode.isEmpty()) {
                const QString title = sum.otpSender.isEmpty() ? tr("One-time code") : sum.otpSender;
                DesktopIntegration::notifyOneTimeCode(title, sum.otpSubject, sum.otpCode, sum.otpThreadId);
            } else {
                const QString title = sum.newInboxCount == 1
                                          ? (sum.latestSender.isEmpty() ? tr("New email") : sum.latestSender)
                                          : tr("%Ln new emails", "", sum.newInboxCount);
                DesktopIntegration::notifyNewMail(title, sum.latestSubject, sum.latestThreadId);
            }
        }
    };

    if (hadCursor)
        p->syncChanges(std::move(finish));
    else
        p->syncInitial(std::move(finish));
}

void SyncEngine::syncMailbox(const QString &accountId, const QString &remoteMailboxId) {
    syncMailboxAsync(accountId, remoteMailboxId, nullptr);
}

void SyncEngine::syncMailboxAsync(const QString &accountId, const QString &remoteMailboxId,
                                  std::function<void(bool ok, const QString &error)> cb) {
    auto *p = m_providers.value(accountId);
    const QString key = accountId + ":" + remoteMailboxId;
    if (!p || remoteMailboxId.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Account provider or mailbox unavailable."));
        return;
    }
    if (m_syncingMailboxes.contains(key)) {
        if (cb)
            cb(true, QStringLiteral("Mailbox sync already in progress."));
        return;
    }

    m_syncingMailboxes.insert(key);
    p->syncMailbox(remoteMailboxId, [this, accountId, key, cb = std::move(cb)](const SyncSummary &sum) mutable {
        m_syncingMailboxes.remove(key);
        if (!sum.ok && sum.authError)
            emit accountAuthRequired(accountId, sum.errorText);
        emit mailboxesChanged();
        emit threadsChanged();
        emit syncStateChanged();
        if (cb)
            cb(sum.ok, sum.errorText);
    });
}

void SyncEngine::queueAndExecuteMutation(const QString &threadId, const QString &opType,
                                         const QString &labelRemoteId) {
    executeMutationAsync(threadId, opType, labelRemoteId, nullptr);
}

void SyncEngine::queueAndExecuteBulkMutation(const QStringList &threadIds, const QString &opType,
                                             const QString &labelRemoteId) {
    if (!m_db || threadIds.isEmpty())
        return;

    struct MsgSnapshot {
        QString remoteId;
        QString remoteThreadId;
        QStringList remoteMailboxIds;
    };

    QStringList validThreadIds;
    QSet<QString> seenThreadIds;
    QStringList accountOrder;
    QHash<QString, QList<MsgSnapshot>> byAccount;

    for (const QString &rawTid : threadIds) {
        if (rawTid.isEmpty() || seenThreadIds.contains(rawTid))
            continue;
        seenThreadIds.insert(rawTid);

        const ThreadRecord tr = m_db->thread(rawTid);
        if (tr.id.isEmpty())
            continue;
        const QList<MessageRecord> msgs = m_db->threadMessages(rawTid);
        if (msgs.isEmpty())
            continue;

        QList<MsgSnapshot> threadSnaps;
        for (const auto &msg : msgs) {
            if (msg.remoteId.isEmpty())
                continue;
            MsgSnapshot snap;
            snap.remoteId = msg.remoteId;
            snap.remoteThreadId = msg.remoteThreadId.isEmpty() ? tr.remoteThreadId : msg.remoteThreadId;
            snap.remoteMailboxIds = msg.remoteMailboxIds;
            threadSnaps.append(snap);
        }
        if (threadSnaps.isEmpty())
            continue;

        validThreadIds.append(rawTid);
        if (!byAccount.contains(tr.accountId))
            accountOrder.append(tr.accountId);
        byAccount[tr.accountId].append(threadSnaps);
    }

    if (validThreadIds.isEmpty())
        return;

    m_db->applyLocalThreadsMutation(validThreadIds, opType, labelRemoteId);
    emit mailboxesChanged();
    emit threadsChanged();

    static constexpr int kMaxBatchSize = 100;
    qint64 opTimestamp = QDateTime::currentMSecsSinceEpoch();
    for (const QString &accountId : accountOrder) {
        if (accountId.startsWith("demo_"))
            continue;

        const QList<MsgSnapshot> &acctMsgs = byAccount.value(accountId);
        if (acctMsgs.isEmpty())
            continue;

        for (int i = 0; i < acctMsgs.size(); i += kMaxBatchSize) {
            const int end = std::min(i + kMaxBatchSize, static_cast<int>(acctMsgs.size()));
            QStringList batchRemoteIds;
            QJsonObject batchPreMailboxIds;
            QJsonArray batchRemoteThreadIds;
            QSet<QString> seenBatchThreads;
            batchRemoteIds.reserve(end - i);

            for (int j = i; j < end; ++j) {
                const MsgSnapshot &snap = acctMsgs.at(j);
                batchRemoteIds.append(snap.remoteId);

                QJsonArray mbArr;
                for (const QString &mbRid : snap.remoteMailboxIds)
                    mbArr.append(mbRid);
                batchPreMailboxIds.insert(snap.remoteId, mbArr);

                if (!snap.remoteThreadId.isEmpty() && !seenBatchThreads.contains(snap.remoteThreadId)) {
                    seenBatchThreads.insert(snap.remoteThreadId);
                    batchRemoteThreadIds.append(snap.remoteThreadId);
                }
            }

            OutboxOpRecord op;
            op.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            op.accountId = accountId;
            op.opType = opType;
            op.targetIds = batchRemoteIds;
            op.payloadJson = buildMutationPayloadJson(labelRemoteId, batchPreMailboxIds, batchRemoteThreadIds);
            op.status = QStringLiteral("pending");
            op.createdAt = opTimestamp++;
            op.updatedAt = op.createdAt;
            m_db->enqueueOutboxOp(op);
        }

        emit outboxChanged();
        flushOutbox(accountId);
    }
}

void SyncEngine::queueAndExecuteMailboxMarkAllRead(const QString &mailboxId) {
    if (!m_db || mailboxId.isEmpty())
        return;
    const MailboxRecord mb = m_db->mailbox(mailboxId);
    if (mb.id.isEmpty())
        return;
    m_db->markMailboxAllRead(mailboxId);
    emit mailboxesChanged();
    emit threadsChanged();
    if (mb.accountId.startsWith("demo_"))
        return;

    OutboxOpRecord op;
    op.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    op.accountId = mb.accountId;
    op.opType = QStringLiteral("mark_mailbox_read");
    op.targetIds = {mb.remoteId};
    QJsonObject payloadObj;
    payloadObj.insert(QStringLiteral("mailboxRemoteId"), mb.remoteId);
    payloadObj.insert(QStringLiteral("mailboxRole"), mb.role);
    op.payloadJson = QString::fromUtf8(QJsonDocument(payloadObj).toJson(QJsonDocument::Compact));
    op.status = QStringLiteral("pending");
    op.createdAt = QDateTime::currentMSecsSinceEpoch();
    op.updatedAt = op.createdAt;
    m_db->enqueueOutboxOp(op);
    emit outboxChanged();
    flushOutbox(mb.accountId);
}

void SyncEngine::executeMutationAsync(const QString &threadId, const QString &opType,
                                      const QString &labelRemoteId,
                                      std::function<void(bool ok, const QString &status, const QString &error)> cb) {
    const QString tid = threadId;
    const QString opName = opType;
    const QString labelId = labelRemoteId;
    if (!m_db) {
        if (cb)
            cb(false, QStringLiteral("error"), QStringLiteral("Database unavailable."));
        return;
    }
    const ThreadRecord tr = m_db->thread(tid);
    if (tr.id.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("not_found"), QStringLiteral("Thread not found."));
        return;
    }
    const QStringList remoteIds = m_db->threadMessageRemoteIds(tid);
    if (remoteIds.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("not_found"), QStringLiteral("Thread has no messages."));
        return;
    }

    QJsonObject preMailboxIds;
    QJsonArray remoteThreadIds;
    QSet<QString> seenRemoteThreadIds;
    for (const auto &msg : m_db->threadMessages(tid)) {
        QJsonArray arr;
        for (const QString &mbRemoteId : msg.remoteMailboxIds)
            arr.append(mbRemoteId);
        preMailboxIds.insert(msg.remoteId, arr);
        const QString rtid = msg.remoteThreadId.isEmpty() ? tr.remoteThreadId : msg.remoteThreadId;
        if (!rtid.isEmpty() && !seenRemoteThreadIds.contains(rtid)) {
            seenRemoteThreadIds.insert(rtid);
            remoteThreadIds.append(rtid);
        }
    }
    if (remoteThreadIds.isEmpty() && !tr.remoteThreadId.isEmpty())
        remoteThreadIds.append(tr.remoteThreadId);

    // Apply immediately in local SQLite for responsive UI.
    m_db->applyLocalThreadMutation(tid, opName, labelId);
    emit mailboxesChanged();
    emit threadsChanged();

    if (tr.accountId.startsWith("demo_")) {
        if (cb)
            cb(true, QStringLiteral("demo_succeeded"), {});
        return;
    }

    OutboxOpRecord op;
    op.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    op.accountId = tr.accountId;
    op.opType = opName;
    op.targetIds = remoteIds;
    op.payloadJson = buildMutationPayloadJson(labelId, preMailboxIds, remoteThreadIds);
    op.status = "pending";
    op.createdAt = QDateTime::currentMSecsSinceEpoch();
    op.updatedAt = op.createdAt;
    m_db->enqueueOutboxOp(op);
    if (cb) {
        if (!m_providers.contains(tr.accountId)) {
            emit outboxChanged();
            cb(true, QStringLiteral("queued"), QStringLiteral("Account provider not connected; queued in outbox."));
            return;
        }
        m_opCallbacks.insert(op.id, std::move(cb));
    }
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
        auto cb = m_opCallbacks.take(op.id);
        if (outcome.status == MutationOutcome::Succeeded) {
            m_db->markOutboxOpDone(op.id);
            emit outboxChanged();
            if (op.opType == QLatin1String("mark_mailbox_read")) {
                emit mailboxesChanged();
                emit threadsChanged();
            }
            if (cb)
                cb(true, QStringLiteral("verified"), {});
            processNextOutboxOp(accountId);
        } else if (outcome.status == MutationOutcome::RetryableError) {
            m_db->markOutboxOpQueued(op.id, outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            if (cb)
                cb(true, QStringLiteral("queued"), outcome.errorText);
            if (!m_retryTimer.isActive())
                m_retryTimer.start();
        } else if (outcome.status == MutationOutcome::AuthError) {
            m_db->markOutboxOpQueued(op.id, outcome.errorText);
            m_db->updateAccountStatus(accountId, "needs_reauth", outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            emit accountsChanged();
            emit accountAuthRequired(accountId, outcome.errorText);
            if (cb)
                cb(false, QStringLiteral("needs_reauth"), outcome.errorText);
        } else {
            // Rejected by server: mark failed, trigger rollback sync from server, and surface error!
            m_db->markOutboxOpFailed(op.id, outcome.errorText);
            m_flushingAccounts.remove(accountId);
            emit outboxChanged();
            emit mutationRejected(accountId, outcome.errorText);
            if (cb)
                cb(false, QStringLiteral("rejected"), outcome.errorText);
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
