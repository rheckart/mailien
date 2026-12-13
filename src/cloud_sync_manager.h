#pragma once

#include "cloud_client.h"
#include "cloud_crypto.h"

#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>

class DbStore;

class CloudSyncManager : public QObject {
    Q_OBJECT
public:
    static constexpr int kSchemaVersion = 1;
    static constexpr int kDefaultPushDebounceMs = 5000;
    static constexpr int kDefaultPullIntervalMs = 5 * 60 * 1000;
    static constexpr int kMaxConflictRetries = 3;

    CloudSyncManager(DbStore *db, CloudClient *client, QObject *parent = nullptr);
    ~CloudSyncManager() override;

    // Test / configuration overrides
    void setKdfParamsForTest(const CloudCrypto::KdfParams &params) { m_kdfParams = params; }
    void setPushDebounceMsForTest(int ms);
    void setPullIntervalMsForTest(int ms);

    // State inspection for Backend / UI
    bool isSyncing() const { return m_syncInFlight; }
    bool isPaused() const { return m_paused; }
    QString pauseReason() const { return m_pauseReason; }
    QString lastError() const { return m_lastError; }
    qint64 lastSeq() const { return m_lastSeq; }
    qint64 lastSyncAtMs() const { return m_lastSyncAtMs; }
    int keyVersion() const { return m_keyVersion; }

    // Vault lifecycle
    void setupNewVault(std::function<void(bool ok, const QString &recoveryKey, const QString &error)> cb = nullptr);
    void setupNewVault(const QString &customPassphrase,
                       std::function<void(bool ok, const QString &recoveryKey, const QString &error)> cb = nullptr);

    void unlockWithRecoveryKey(const QString &keyOrPassphrase,
                               std::function<void(bool ok, const QString &error)> cb = nullptr);

    void rotateSyncKey(std::function<void(bool ok, const QString &newRecoveryKey, const QString &error)> cb = nullptr);
    void rotateSyncKey(const QString &newPassphrase,
                       std::function<void(bool ok, const QString &newRecoveryKey, const QString &error)> cb = nullptr);

    void resetSyncVault(std::function<void(bool ok, const QString &newRecoveryKey, const QString &error)> cb = nullptr);
    void resetSyncVault(bool reuploadFromLocal,
                        std::function<void(bool ok, const QString &newRecoveryKey, const QString &error)> cb = nullptr);

    // Sync triggers
    void syncNow(std::function<void(bool ok, const QString &error)> cb = nullptr);
    void pushPending(std::function<void(bool ok, const QString &error)> cb = nullptr);
    void notifyLocalMutation();

signals:
    void remoteStateMerged();
    void syncSucceeded(qint64 seq);
    void syncFailed(const QString &error);
    void syncPaused(const QString &reason);
    void vaultStateChanged();

private:
    void loadLocalSyncCursors();
    void persistLocalSyncCursors();
    void resetLocalSyncCursors();
    void refreshTimers();
    void handleAccountStateChanged();

    void performPullAndOptionalPush(bool allowPush,
                                    std::function<void(bool ok, const QString &error)> cb);
    void pushWithConflictRetry(const QString &initialKind,
                               qint64 baseSeq,
                               int retryCount,
                               std::function<void(bool ok, const QString &error)> cb);
    void pushRotateSnapshotWithRetry(const QByteArray &oldMsk,
                                    const QByteArray &newMsk,
                                    const QByteArray &newSalt,
                                    int newKeyVersion,
                                    const QString &newRecoveryKey,
                                    qint64 baseSeq,
                                    int retryCount,
                                    std::function<void(bool ok, const QString &newRecoveryKey, const QString &error)> cb);

    bool decryptAndMergeResponse(const QByteArray &msk,
                                 const CloudSyncSnapshot &snapshot,
                                 const QList<CloudSyncDelta> &deltas,
                                 bool includeSameDevice,
                                 bool *anyMergedOut,
                                 qint64 *maxSeqOut,
                                 QString *errorOut);

    void pauseSync(const QString &reason);
    void finishSyncCycle(bool ok, const QString &error);

    DbStore *m_db = nullptr;
    CloudClient *m_client = nullptr;
    CloudCrypto::KdfParams m_kdfParams = CloudCrypto::KdfParams::defaults();

    QTimer m_pushDebounceTimer;
    QTimer m_pullTimer;

    qint64 m_lastSeq = 0;
    qint64 m_lastExportMs = 0;
    qint64 m_lastSyncAtMs = 0;
    int m_keyVersion = 1;

    bool m_syncInFlight = false;
    bool m_hasPendingLocalMutation = false;
    bool m_needsCompaction = false;
    bool m_paused = false;
    QString m_pauseReason;
    QString m_lastError;

    QList<std::function<void(bool, const QString &)>> m_syncWaiters;
};
