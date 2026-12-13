#include "cloud_sync_manager.h"
#include "db_store.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <algorithm>
#include <sodium.h>

namespace {

constexpr const char *kLastSeqKey = "mailien_cloud_sync_last_seq";
constexpr const char *kLastExportMsKey = "mailien_cloud_sync_last_export_ms";
constexpr const char *kLastSyncAtKey = "mailien_cloud_sync_last_sync_at";
constexpr const char *kKeyVersionKey = "mailien_cloud_sync_key_version";

QString formatCloudError(const CloudApiError &err, const QString &fallback) {
    if (!err.message.isEmpty())
        return err.message;
    if (!err.code.isEmpty())
        return err.code;
    return fallback;
}

} // namespace

CloudSyncManager::CloudSyncManager(DbStore *db, CloudClient *client, QObject *parent)
    : QObject(parent), m_db(db), m_client(client) {
    m_pushDebounceTimer.setSingleShot(true);
    m_pushDebounceTimer.setInterval(kDefaultPushDebounceMs);
    connect(&m_pushDebounceTimer, &QTimer::timeout, this, [this]() {
        pushPending(nullptr);
    });

    m_pullTimer.setSingleShot(false);
    m_pullTimer.setInterval(kDefaultPullIntervalMs);
    connect(&m_pullTimer, &QTimer::timeout, this, [this]() {
        syncNow(nullptr);
    });

    loadLocalSyncCursors();

    if (m_db) {
        QPointer<CloudSyncManager> self(this);
        m_db->setSyncableMutationCallback([self]() {
            if (!self)
                return;
            QMetaObject::invokeMethod(self, [self]() {
                if (self)
                    self->notifyLocalMutation();
            }, Qt::QueuedConnection);
        });
    }

    if (m_client) {
        connect(m_client, &CloudClient::authChanged, this, &CloudSyncManager::handleAccountStateChanged);
        connect(m_client, &CloudClient::accountStateChanged, this, &CloudSyncManager::handleAccountStateChanged);
        connect(m_client, &CloudClient::sessionExpired, this, [this]() {
            m_pushDebounceTimer.stop();
            m_pullTimer.stop();
            emit vaultStateChanged();
        });
    }

    refreshTimers();

    // Pull on startup when already signed in & unlocked
    if (m_client && m_client->isSignedIn() && m_client->hasSyncMasterKey()) {
        QPointer<CloudSyncManager> self(this);
        QTimer::singleShot(0, this, [self]() {
            if (self && self->m_client && self->m_client->isSignedIn() && self->m_client->hasSyncMasterKey())
                self->syncNow(nullptr);
        });
    }
}

CloudSyncManager::~CloudSyncManager() {
    if (m_db)
        m_db->setSyncableMutationCallback(nullptr);
}

void CloudSyncManager::setPushDebounceMsForTest(int ms) {
    m_pushDebounceTimer.setInterval(std::max(1, ms));
}

void CloudSyncManager::setPullIntervalMsForTest(int ms) {
    m_pullTimer.setInterval(std::max(10, ms));
    if (m_pullTimer.isActive())
        m_pullTimer.start();
}

void CloudSyncManager::loadLocalSyncCursors() {
    if (!m_db)
        return;
    m_lastSeq = m_db->setting(QString::fromLatin1(kLastSeqKey), QStringLiteral("0")).toLongLong();
    m_lastExportMs = m_db->setting(QString::fromLatin1(kLastExportMsKey), QStringLiteral("0")).toLongLong();
    m_lastSyncAtMs = m_db->setting(QString::fromLatin1(kLastSyncAtKey), QStringLiteral("0")).toLongLong();
    m_keyVersion = std::max(1, m_db->setting(QString::fromLatin1(kKeyVersionKey), QStringLiteral("1")).toInt());
}

void CloudSyncManager::persistLocalSyncCursors() {
    if (!m_db)
        return;
    m_db->setSetting(QString::fromLatin1(kLastSeqKey), QString::number(m_lastSeq));
    m_db->setSetting(QString::fromLatin1(kLastExportMsKey), QString::number(m_lastExportMs));
    m_db->setSetting(QString::fromLatin1(kLastSyncAtKey), QString::number(m_lastSyncAtMs));
    m_db->setSetting(QString::fromLatin1(kKeyVersionKey), QString::number(m_keyVersion));
}

void CloudSyncManager::resetLocalSyncCursors() {
    m_lastSeq = 0;
    m_lastExportMs = 0;
    m_lastSyncAtMs = 0;
    m_keyVersion = 1;
    m_hasPendingLocalMutation = false;
    m_needsCompaction = false;
    persistLocalSyncCursors();
}

void CloudSyncManager::refreshTimers() {
    const bool ready = m_client && m_client->isSignedIn() && m_client->hasSyncMasterKey();
    if (ready) {
        if (!m_pullTimer.isActive())
            m_pullTimer.start();
    } else {
        m_pullTimer.stop();
        m_pushDebounceTimer.stop();
    }
}

void CloudSyncManager::handleAccountStateChanged() {
    if (!m_client)
        return;
    if (!m_client->isSignedIn()) {
        if (m_client->userId().isEmpty()) {
            // Explicit logout cleared user identity -> reset sync cursors cleanly.
            resetLocalSyncCursors();
        }
        m_paused = false;
        m_pauseReason.clear();
    } else if (m_paused && m_client->canWriteSync()) {
        m_paused = false;
        m_pauseReason.clear();
    }
    refreshTimers();
    emit vaultStateChanged();
}

void CloudSyncManager::pauseSync(const QString &reason) {
    m_paused = true;
    m_pauseReason = reason;
    m_pushDebounceTimer.stop();
    emit syncPaused(reason);
    emit vaultStateChanged();
}

void CloudSyncManager::notifyLocalMutation() {
    if (!m_db || !m_client || !m_client->isSignedIn() || !m_client->hasSyncMasterKey())
        return;
    if (m_paused || !m_client->canWriteSync())
        return;
    m_hasPendingLocalMutation = true;
    m_pushDebounceTimer.start();
}

void CloudSyncManager::setupNewVault(std::function<void(bool, const QString &, const QString &)> cb) {
    setupNewVault(QString(), std::move(cb));
}

void CloudSyncManager::setupNewVault(const QString &customPassphrase,
                                     std::function<void(bool, const QString &, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn()) {
        if (cb)
            cb(false, {}, QStringLiteral("Sign in to Mailien Cloud before setting up encrypted sync."));
        return;
    }

    auto proceed = [this, customPassphrase, cb = std::move(cb)]() mutable {
        if (!m_client->canWriteSync()) {
            const QString msg = QStringLiteral("An active Mailien Pro subscription is required for cloud sync.");
            pauseSync(msg);
            if (cb)
                cb(false, {}, msg);
            return;
        }

        const QString recoveryKey = customPassphrase.trimmed().isEmpty()
                                        ? CloudCrypto::generateRecoveryKey()
                                        : CloudCrypto::normalizeRecoveryKeyOrPassphrase(customPassphrase);
        if (recoveryKey.isEmpty()) {
            if (cb)
                cb(false, {}, QStringLiteral("Recovery key or passphrase cannot be empty."));
            return;
        }

        const QByteArray salt = CloudCrypto::generateSalt();
        QString err;
        QByteArray msk = CloudCrypto::deriveMasterKey(recoveryKey, salt, m_kdfParams, &err);
        if (msk.isEmpty()) {
            if (cb)
                cb(false, {}, err);
            return;
        }

        const QJsonObject snap = m_db->exportSyncableState(0);
        const qint64 exportTs = snap.value(QStringLiteral("exported_at")).toInteger(QDateTime::currentMSecsSinceEpoch());
        const int keyVer = 1;

        QByteArray nonce;
        QByteArray ciphertext;
        if (!CloudCrypto::encryptSyncPayload(msk, snap, m_client->userId(), kSchemaVersion, keyVer,
                                             QStringLiteral("snapshot"), &nonce, &ciphertext, &err)) {
            sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));
            if (cb)
                cb(false, {}, err);
            return;
        }

        CloudSyncPushRequest req;
        req.kind = QStringLiteral("snapshot");
        req.baseSeq = m_client->syncLatestSeq();
        req.schemaVersion = kSchemaVersion;
        req.keyVersion = keyVer;
        req.kdfSalt = salt;
        req.alg = QString::fromLatin1(CloudCrypto::kSyncAlgorithm);
        req.nonce = nonce;
        req.ciphertext = ciphertext;

        QPointer<CloudSyncManager> self(this);
        m_client->pushSync(req, [this, self, msk, salt, recoveryKey, exportTs, keyVer, cb = std::move(cb)](bool ok, const CloudSyncPushResponse &resp, const CloudApiError &apiErr) mutable {
            if (!self) {
                sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));
                return;
            }
            if (!ok) {
                sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));
                if (apiErr.httpStatus == 402)
                    pauseSync(formatCloudError(apiErr, QStringLiteral("Subscription inactive.")));
                const QString msg = formatCloudError(apiErr, QStringLiteral("Failed to create cloud sync vault."));
                m_lastError = msg;
                emit syncFailed(msg);
                if (cb)
                    cb(false, {}, msg);
                return;
            }

            m_client->saveSyncMasterKey(msk, salt);
            sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));

            m_lastSeq = resp.newSeq;
            m_lastExportMs = exportTs;
            m_lastSyncAtMs = QDateTime::currentMSecsSinceEpoch();
            m_keyVersion = keyVer;
            m_hasPendingLocalMutation = false;
            m_needsCompaction = false;
            m_paused = false;
            m_pauseReason.clear();
            m_lastError.clear();
            persistLocalSyncCursors();
            refreshTimers();

            emit syncSucceeded(resp.newSeq);
            emit vaultStateChanged();
            if (cb)
                cb(true, recoveryKey, {});
        });
    };

    if (m_client->userId().isEmpty()) {
        QPointer<CloudSyncManager> self(this);
        m_client->fetchMe([this, self, proceed = std::move(proceed), cb](bool ok, const CloudApiError &apiErr) mutable {
            if (!self)
                return;
            if (!ok || m_client->userId().isEmpty()) {
                if (cb)
                    cb(false, {}, formatCloudError(apiErr, QStringLiteral("Failed to load account profile.")));
                return;
            }
            proceed();
        });
        return;
    }

    proceed();
}

bool CloudSyncManager::decryptAndMergeResponse(const QByteArray &msk,
                                               const CloudSyncSnapshot &snapshot,
                                               const QList<CloudSyncDelta> &deltas,
                                               bool includeSameDevice,
                                               bool *anyMergedOut,
                                               qint64 *maxSeqOut,
                                               QString *errorOut) {
    if (anyMergedOut)
        *anyMergedOut = false;
    if (maxSeqOut)
        *maxSeqOut = m_lastSeq;

    bool anyMerged = false;
    qint64 maxSeq = m_lastSeq;
    const QString uid = m_client->userId();
    const QString ownDeviceId = m_client->deviceId();

    if (snapshot.present && snapshot.seq > m_lastSeq) {
        QJsonObject payload;
        if (!CloudCrypto::decryptSyncPayload(msk, snapshot.nonce, snapshot.ciphertext, uid,
                                             snapshot.schemaVersion, snapshot.keyVersion,
                                             QStringLiteral("snapshot"), &payload, errorOut)) {
            return false;
        }
        if (!m_db->mergeSyncableState(payload)) {
            if (errorOut)
                *errorOut = QStringLiteral("Failed to merge decrypted snapshot into local database.");
            return false;
        }
        anyMerged = true;
        maxSeq = std::max(maxSeq, snapshot.seq);
    }

    QList<CloudSyncDelta> sorted = deltas;
    std::sort(sorted.begin(), sorted.end(), [](const CloudSyncDelta &a, const CloudSyncDelta &b) {
        return a.seq < b.seq;
    });

    const qint64 snapshotWatermark = (snapshot.present && snapshot.seq > m_lastSeq)
                                         ? snapshot.seq
                                         : m_lastSeq;

    for (const CloudSyncDelta &d : sorted) {
        if (d.seq <= snapshotWatermark)
            continue;
        maxSeq = std::max(maxSeq, d.seq);
        if (!includeSameDevice && !d.deviceId.isEmpty() && d.deviceId == ownDeviceId)
            continue;

        QJsonObject payload;
        if (!CloudCrypto::decryptSyncPayload(msk, d.nonce, d.ciphertext, uid,
                                             d.schemaVersion, d.keyVersion,
                                             QStringLiteral("delta"), &payload, errorOut)) {
            return false;
        }
        if (!m_db->mergeSyncableState(payload)) {
            if (errorOut)
                *errorOut = QStringLiteral("Failed to merge decrypted delta into local database.");
            return false;
        }
        anyMerged = true;
    }

    if (anyMergedOut)
        *anyMergedOut = anyMerged;
    if (maxSeqOut)
        *maxSeqOut = maxSeq;
    return true;
}

void CloudSyncManager::unlockWithRecoveryKey(const QString &keyOrPassphrase,
                                             std::function<void(bool, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn()) {
        if (cb)
            cb(false, QStringLiteral("Sign in to Mailien Cloud before unlocking sync."));
        return;
    }

    const QString normalized = CloudCrypto::normalizeRecoveryKeyOrPassphrase(keyOrPassphrase);
    if (normalized.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Recovery key or passphrase cannot be empty."));
        return;
    }

    auto proceed = [this, normalized, cb = std::move(cb)]() mutable {
        QPointer<CloudSyncManager> self(this);
        m_client->fetchSync(0, true, [this, self, normalized, cb = std::move(cb)](bool ok, const CloudSyncFetchResponse &resp, const CloudApiError &apiErr) {
            if (!self)
                return;
            if (!ok) {
                if (apiErr.httpStatus == 402)
                    pauseSync(formatCloudError(apiErr, QStringLiteral("Subscription inactive.")));
                const QString msg = formatCloudError(apiErr, QStringLiteral("Failed to fetch cloud sync vault."));
                if (cb)
                    cb(false, msg);
                return;
            }
            if (resp.kdfSalt.size() != CloudCrypto::kSaltBytes) {
                if (cb)
                    cb(false, QStringLiteral("Cloud sync vault has not been initialized yet."));
                return;
            }
            if (!resp.snapshot.present && resp.deltas.isEmpty()) {
                if (cb)
                    cb(false, QStringLiteral("Cloud sync vault contains no encrypted data."));
                return;
            }

            QString err;
            QByteArray msk = CloudCrypto::deriveMasterKey(normalized, resp.kdfSalt, m_kdfParams, &err);
            if (msk.isEmpty()) {
                if (cb)
                    cb(false, err);
                return;
            }

            // Reset cursor temporarily to decrypt full vault cleanly
            const qint64 prevSeq = m_lastSeq;
            m_lastSeq = 0;
            bool anyMerged = false;
            qint64 maxSeq = 0;
            if (!decryptAndMergeResponse(msk, resp.snapshot, resp.deltas, true, &anyMerged, &maxSeq, &err)) {
                m_lastSeq = prevSeq;
                sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));
                const QString msg = err.isEmpty() ? QStringLiteral("Invalid Recovery Key.") : err;
                m_lastError = msg;
                emit syncFailed(msg);
                if (cb)
                    cb(false, msg);
                return;
            }

            m_client->saveSyncMasterKey(msk, resp.kdfSalt);
            sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));

            m_lastSeq = std::max(resp.latestSeq, maxSeq);
            m_keyVersion = std::max(1, resp.keyVersion);
            m_lastExportMs = QDateTime::currentMSecsSinceEpoch();
            m_lastSyncAtMs = m_lastExportMs;
            m_hasPendingLocalMutation = false;
            m_needsCompaction = false;
            m_lastError.clear();
            persistLocalSyncCursors();
            refreshTimers();

            if (anyMerged)
                emit remoteStateMerged();
            emit syncSucceeded(m_lastSeq);
            emit vaultStateChanged();
            if (cb)
                cb(true, {});
        });
    };

    if (m_client->userId().isEmpty()) {
        QPointer<CloudSyncManager> self(this);
        m_client->fetchMe([this, self, proceed = std::move(proceed), cb](bool ok, const CloudApiError &apiErr) mutable {
            if (!self)
                return;
            if (!ok || m_client->userId().isEmpty()) {
                if (cb)
                    cb(false, formatCloudError(apiErr, QStringLiteral("Failed to load account profile.")));
                return;
            }
            proceed();
        });
        return;
    }

    proceed();
}

void CloudSyncManager::rotateSyncKey(std::function<void(bool, const QString &, const QString &)> cb) {
    rotateSyncKey(QString(), std::move(cb));
}

void CloudSyncManager::rotateSyncKey(const QString &newPassphrase,
                                     std::function<void(bool, const QString &, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn() || !m_client->hasSyncMasterKey()) {
        if (cb)
            cb(false, {}, QStringLiteral("Unlock cloud sync before rotating the sync key."));
        return;
    }
    if (!m_client->canWriteSync()) {
        const QString msg = QStringLiteral("An active Mailien Pro subscription is required to rotate the sync key.");
        pauseSync(msg);
        if (cb)
            cb(false, {}, msg);
        return;
    }

    const QString newRecoveryKey = newPassphrase.trimmed().isEmpty()
                                       ? CloudCrypto::generateRecoveryKey()
                                       : CloudCrypto::normalizeRecoveryKeyOrPassphrase(newPassphrase);
    if (newRecoveryKey.isEmpty()) {
        if (cb)
            cb(false, {}, QStringLiteral("New recovery key or passphrase cannot be empty."));
        return;
    }

    const QByteArray newSalt = CloudCrypto::generateSalt();
    QString err;
    QByteArray newMsk = CloudCrypto::deriveMasterKey(newRecoveryKey, newSalt, m_kdfParams, &err);
    if (newMsk.isEmpty()) {
        if (cb)
            cb(false, {}, err);
        return;
    }

    const QByteArray oldMsk = m_client->syncMasterKey();
    const int newKeyVer = std::max(m_keyVersion, m_client->syncKeyVersion()) + 1;
    pushRotateSnapshotWithRetry(oldMsk, newMsk, newSalt, newKeyVer, newRecoveryKey,
                                std::max(m_lastSeq, m_client->syncLatestSeq()), 0, std::move(cb));
}

void CloudSyncManager::pushRotateSnapshotWithRetry(const QByteArray &oldMsk,
                                                   const QByteArray &newMsk,
                                                   const QByteArray &newSalt,
                                                   int newKeyVersion,
                                                   const QString &newRecoveryKey,
                                                   qint64 baseSeq,
                                                   int retryCount,
                                                   std::function<void(bool, const QString &, const QString &)> cb) {
    const QJsonObject snap = m_db->exportSyncableState(0);
    const qint64 exportTs = snap.value(QStringLiteral("exported_at")).toInteger(QDateTime::currentMSecsSinceEpoch());

    QString err;
    QByteArray nonce;
    QByteArray ciphertext;
    if (!CloudCrypto::encryptSyncPayload(newMsk, snap, m_client->userId(), kSchemaVersion, newKeyVersion,
                                         QStringLiteral("snapshot"), &nonce, &ciphertext, &err)) {
        if (cb)
            cb(false, {}, err);
        return;
    }

    CloudSyncPushRequest req;
    req.kind = QStringLiteral("snapshot");
    req.baseSeq = baseSeq;
    req.schemaVersion = kSchemaVersion;
    req.keyVersion = newKeyVersion;
    req.kdfSalt = newSalt;
    req.alg = QString::fromLatin1(CloudCrypto::kSyncAlgorithm);
    req.nonce = nonce;
    req.ciphertext = ciphertext;

    QPointer<CloudSyncManager> self(this);
    m_client->pushSync(req, [this, self, oldMsk, newMsk, newSalt, newKeyVersion, newRecoveryKey, exportTs, retryCount, cb = std::move(cb)](bool ok, const CloudSyncPushResponse &resp, const CloudApiError &apiErr) mutable {
        if (!self)
            return;

        if (!ok && resp.conflict) {
            if (retryCount >= kMaxConflictRetries) {
                const QString msg = QStringLiteral("Key rotation conflicted too many times; retry.");
                m_lastError = msg;
                emit syncFailed(msg);
                if (cb)
                    cb(false, {}, msg);
                return;
            }
            bool anyMerged = false;
            qint64 maxSeq = m_lastSeq;
            QString mergeErr;
            if (!decryptAndMergeResponse(oldMsk, resp.snapshot, resp.missedDeltas, false, &anyMerged, &maxSeq, &mergeErr)) {
                m_lastError = mergeErr;
                emit syncFailed(mergeErr);
                if (cb)
                    cb(false, {}, mergeErr);
                return;
            }
            m_lastSeq = std::max({m_lastSeq, resp.latestSeq, maxSeq});
            persistLocalSyncCursors();
            if (anyMerged)
                emit remoteStateMerged();
            pushRotateSnapshotWithRetry(oldMsk, newMsk, newSalt, newKeyVersion, newRecoveryKey,
                                        m_lastSeq, retryCount + 1, std::move(cb));
            return;
        }

        if (!ok) {
            if (apiErr.httpStatus == 402)
                pauseSync(formatCloudError(apiErr, QStringLiteral("Subscription inactive.")));
            const QString msg = formatCloudError(apiErr, QStringLiteral("Failed to rotate sync key."));
            m_lastError = msg;
            emit syncFailed(msg);
            if (cb)
                cb(false, {}, msg);
            return;
        }

        m_client->saveSyncMasterKey(newMsk, newSalt);
        m_lastSeq = resp.newSeq;
        m_lastExportMs = exportTs;
        m_lastSyncAtMs = QDateTime::currentMSecsSinceEpoch();
        m_keyVersion = newKeyVersion;
        m_hasPendingLocalMutation = false;
        m_needsCompaction = false;
        m_lastError.clear();
        persistLocalSyncCursors();

        emit syncSucceeded(resp.newSeq);
        emit vaultStateChanged();
        if (cb)
            cb(true, newRecoveryKey, {});
    });
}

void CloudSyncManager::resetSyncVault(std::function<void(bool, const QString &, const QString &)> cb) {
    resetSyncVault(true, std::move(cb));
}

void CloudSyncManager::resetSyncVault(bool reuploadFromLocal,
                                      std::function<void(bool, const QString &, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn()) {
        if (cb)
            cb(false, {}, QStringLiteral("Sign in to Mailien Cloud before resetting the sync vault."));
        return;
    }

    QPointer<CloudSyncManager> self(this);
    m_client->deleteSyncVault([this, self, reuploadFromLocal, cb = std::move(cb)](bool ok, const CloudApiError &apiErr) mutable {
        if (!self)
            return;
        if (!ok) {
            const QString msg = formatCloudError(apiErr, QStringLiteral("Failed to delete cloud sync vault."));
            m_lastError = msg;
            emit syncFailed(msg);
            if (cb)
                cb(false, {}, msg);
            return;
        }

        m_pushDebounceTimer.stop();
        m_client->clearSyncMasterKey();
        resetLocalSyncCursors();
        m_paused = false;
        m_pauseReason.clear();
        m_lastError.clear();
        refreshTimers();
        emit vaultStateChanged();

        if (!reuploadFromLocal) {
            if (cb)
                cb(true, {}, {});
            return;
        }

        setupNewVault(std::move(cb));
    });
}

void CloudSyncManager::syncNow(std::function<void(bool, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn() || !m_client->hasSyncMasterKey()) {
        if (cb)
            cb(false, QStringLiteral("Cloud sync is not signed in or unlocked."));
        return;
    }

    if (cb)
        m_syncWaiters.append(std::move(cb));
    if (m_syncInFlight)
        return;

    m_syncInFlight = true;
    m_pushDebounceTimer.stop();

    auto startSync = [this]() {
        const bool writable = m_client->canWriteSync();
        const bool readable = m_client->canReadSync();
        if (!readable && !writable) {
            const QString msg = QStringLiteral("Subscription inactive — sync paused.");
            pauseSync(msg);
            finishSyncCycle(false, msg);
            return;
        }
        if (!writable && readable) {
            pauseSync(QStringLiteral("Subscription canceled — sync is read-only for 30 days."));
        }
        performPullAndOptionalPush(writable, false);
    };

    if (m_client->userId().isEmpty()) {
        QPointer<CloudSyncManager> self(this);
        m_client->fetchMe([this, self, startSync = std::move(startSync)](bool ok, const CloudApiError &apiErr) mutable {
            if (!self)
                return;
            if (!ok || m_client->userId().isEmpty()) {
                finishSyncCycle(false, formatCloudError(apiErr, QStringLiteral("Failed to load account profile.")));
                return;
            }
            startSync();
        });
        return;
    }

    startSync();
}

void CloudSyncManager::pushPending(std::function<void(bool, const QString &)> cb) {
    if (!m_db || !m_client || !m_client->isSignedIn() || !m_client->hasSyncMasterKey()) {
        if (cb)
            cb(false, QStringLiteral("Cloud sync is not signed in or unlocked."));
        return;
    }
    if (!m_hasPendingLocalMutation && !m_needsCompaction) {
        if (cb)
            cb(true, {});
        return;
    }

    if (cb)
        m_syncWaiters.append(std::move(cb));
    if (m_syncInFlight)
        return;

    m_syncInFlight = true;
    m_pushDebounceTimer.stop();

    auto startPush = [this]() {
        if (!m_client->canWriteSync()) {
            const QString msg = m_client->canReadSync()
                                    ? QStringLiteral("Subscription canceled — sync is read-only for 30 days.")
                                    : QStringLiteral("Subscription inactive — sync paused.");
            pauseSync(msg);
            finishSyncCycle(false, msg);
            return;
        }
        const QString kind = m_needsCompaction ? QStringLiteral("snapshot") : QStringLiteral("delta");
        pushWithConflictRetry(kind, m_lastSeq, 0, nullptr);
    };

    if (m_client->userId().isEmpty()) {
        QPointer<CloudSyncManager> self(this);
        m_client->fetchMe([this, self, startPush = std::move(startPush)](bool ok, const CloudApiError &apiErr) mutable {
            if (!self)
                return;
            if (!ok || m_client->userId().isEmpty()) {
                finishSyncCycle(false, formatCloudError(apiErr, QStringLiteral("Failed to load account profile.")));
                return;
            }
            startPush();
        });
        return;
    }

    startPush();
}

void CloudSyncManager::performPullAndOptionalPush(bool allowPush, bool forceIncludeSnapshot) {
    const bool includeSnapshot = forceIncludeSnapshot || (m_lastSeq == 0);
    QPointer<CloudSyncManager> self(this);

    m_client->fetchSync(m_lastSeq, includeSnapshot, [this, self, allowPush, includeSnapshot](bool ok, const CloudSyncFetchResponse &resp, const CloudApiError &apiErr) {
        if (!self)
            return;
        if (!ok) {
            if (apiErr.httpStatus == 402)
                pauseSync(formatCloudError(apiErr, QStringLiteral("Subscription inactive.")));
            finishSyncCycle(false, formatCloudError(apiErr, QStringLiteral("Failed to pull cloud sync state.")));
            return;
        }

        qint64 highestSeenSeq = m_lastSeq;
        if (resp.snapshot.present)
            highestSeenSeq = std::max(highestSeenSeq, resp.snapshot.seq);
        for (const CloudSyncDelta &d : resp.deltas)
            highestSeenSeq = std::max(highestSeenSeq, d.seq);

        // If another device compacted deltas into a snapshot (snapshot.seq > m_lastSeq)
        // and the server omitted the snapshot when include_snapshot=false, re-fetch with
        // include_snapshot=true before advancing m_lastSeq.
        if (!includeSnapshot && !resp.snapshot.present && resp.latestSeq > highestSeenSeq) {
            performPullAndOptionalPush(allowPush, true);
            return;
        }

        const QByteArray msk = m_client->syncMasterKey();
        if (msk.size() != CloudCrypto::kMasterKeyBytes) {
            finishSyncCycle(false, QStringLiteral("Sync master key is unavailable."));
            return;
        }

        bool anyMerged = false;
        qint64 maxSeq = m_lastSeq;
        QString err;
        if (!decryptAndMergeResponse(msk, resp.snapshot, resp.deltas, m_lastSeq == 0, &anyMerged, &maxSeq, &err)) {
            finishSyncCycle(false, err);
            return;
        }

        m_lastSeq = std::max(resp.latestSeq, maxSeq);
        if (resp.keyVersion > 0)
            m_keyVersion = resp.keyVersion;
        m_lastSyncAtMs = QDateTime::currentMSecsSinceEpoch();
        persistLocalSyncCursors();

        if (anyMerged)
            emit remoteStateMerged();

        if (allowPush && (m_needsCompaction || m_hasPendingLocalMutation)) {
            const QString kind = m_needsCompaction ? QStringLiteral("snapshot") : QStringLiteral("delta");
            pushWithConflictRetry(kind, m_lastSeq, 0, nullptr);
            return;
        }

        finishSyncCycle(true, {});
    });
}

void CloudSyncManager::pushWithConflictRetry(const QString &initialKind,
                                             qint64 baseSeq,
                                             int retryCount,
                                             std::function<void(bool, const QString &)>) {
    const QString kind = (initialKind == QLatin1String("snapshot") || m_needsCompaction)
                             ? QStringLiteral("snapshot")
                             : QStringLiteral("delta");
    const qint64 sinceMs = (kind == QLatin1String("snapshot")) ? 0 : m_lastExportMs;

    const QJsonObject payloadObj = m_db->exportSyncableState(sinceMs);
    const qint64 exportTs = payloadObj.value(QStringLiteral("exported_at")).toInteger(QDateTime::currentMSecsSinceEpoch());
    const QByteArray msk = m_client->syncMasterKey();
    const QByteArray salt = m_client->syncKdfSalt();

    QString err;
    QByteArray nonce;
    QByteArray ciphertext;
    if (!CloudCrypto::encryptSyncPayload(msk, payloadObj, m_client->userId(), kSchemaVersion,
                                         m_keyVersion, kind, &nonce, &ciphertext, &err)) {
        finishSyncCycle(false, err);
        return;
    }

    // Clear dirty flag right before push; if a new mutation happens during flight it re-arms.
    const bool hadPending = m_hasPendingLocalMutation;
    m_hasPendingLocalMutation = false;

    CloudSyncPushRequest req;
    req.kind = kind;
    req.baseSeq = baseSeq;
    req.schemaVersion = kSchemaVersion;
    req.keyVersion = m_keyVersion;
    req.kdfSalt = salt;
    req.alg = QString::fromLatin1(CloudCrypto::kSyncAlgorithm);
    req.nonce = nonce;
    req.ciphertext = ciphertext;

    QPointer<CloudSyncManager> self(this);
    m_client->pushSync(req, [this, self, kind, hadPending, exportTs, retryCount](bool ok, const CloudSyncPushResponse &resp, const CloudApiError &apiErr) {
        if (!self)
            return;

        if (!ok && resp.conflict) {
            if (hadPending)
                m_hasPendingLocalMutation = true;

            if (retryCount >= kMaxConflictRetries) {
                finishSyncCycle(false, QStringLiteral("Sync conflict persisted after %1 retries.").arg(kMaxConflictRetries));
                return;
            }

            const QByteArray msk = m_client->syncMasterKey();
            bool anyMerged = false;
            qint64 maxSeq = m_lastSeq;
            QString mergeErr;
            if (!decryptAndMergeResponse(msk, resp.snapshot, resp.missedDeltas, false, &anyMerged, &maxSeq, &mergeErr)) {
                finishSyncCycle(false, mergeErr);
                return;
            }

            m_lastSeq = std::max({m_lastSeq, resp.latestSeq, maxSeq});
            persistLocalSyncCursors();
            if (anyMerged)
                emit remoteStateMerged();

            pushWithConflictRetry(kind, m_lastSeq, retryCount + 1, nullptr);
            return;
        }

        if (!ok) {
            if (hadPending)
                m_hasPendingLocalMutation = true;
            if (apiErr.httpStatus == 402)
                pauseSync(formatCloudError(apiErr, QStringLiteral("Subscription inactive.")));
            finishSyncCycle(false, formatCloudError(apiErr, QStringLiteral("Failed to push encrypted sync state.")));
            return;
        }

        m_lastSeq = resp.newSeq;
        m_lastExportMs = exportTs;
        m_lastSyncAtMs = QDateTime::currentMSecsSinceEpoch();
        if (kind == QLatin1String("snapshot"))
            m_needsCompaction = false;
        persistLocalSyncCursors();

        if (resp.needsCompaction && kind != QLatin1String("snapshot")) {
            m_needsCompaction = true;
            pushWithConflictRetry(QStringLiteral("snapshot"), m_lastSeq, 0, nullptr);
            return;
        }

        finishSyncCycle(true, {});
    });
}

void CloudSyncManager::finishSyncCycle(bool ok, const QString &error) {
    m_syncInFlight = false;
    if (ok) {
        m_lastError.clear();
        emit syncSucceeded(m_lastSeq);
    } else {
        m_lastError = error;
        emit syncFailed(error);
    }
    emit vaultStateChanged();

    const auto waiters = std::move(m_syncWaiters);
    m_syncWaiters.clear();
    for (const auto &w : waiters) {
        if (w)
            w(ok, error);
    }

    if (ok && (m_hasPendingLocalMutation || m_needsCompaction)
        && m_client && m_client->isSignedIn() && m_client->hasSyncMasterKey()
        && !m_paused && m_client->canWriteSync()) {
        m_pushDebounceTimer.start();
    }
}
