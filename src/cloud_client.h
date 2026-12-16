#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QList>
#include <QNetworkAccessManager>
#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>

class DbStore;
class SecretStore;

struct CloudApiError {
    int httpStatus = 0;
    QString code;
    QString message;
    int retryAfterSec = 0;

    bool isOk() const { return httpStatus >= 200 && httpStatus < 300 && code.isEmpty(); }
};

struct CloudScamQuota {
    int limit = -1;
    int remaining = -1;
    qint64 resetEpochSec = 0;
};

struct CloudSyncSnapshot {
    bool present = false;
    qint64 seq = 0;
    int schemaVersion = 1;
    int keyVersion = 1;
    QString alg;
    QByteArray nonce;
    QByteArray ciphertext;
    qint64 updatedAt = 0;
};

struct CloudSyncDelta {
    qint64 seq = 0;
    QString deviceId;
    int schemaVersion = 1;
    int keyVersion = 1;
    QString alg;
    QByteArray nonce;
    QByteArray ciphertext;
    qint64 createdAt = 0;
};

struct CloudSyncFetchResponse {
    qint64 latestSeq = 0;
    int keyVersion = 1;
    QByteArray kdfSalt;
    CloudSyncSnapshot snapshot;
    QList<CloudSyncDelta> deltas;
};

struct CloudSyncPushRequest {
    QString kind = QStringLiteral("delta"); // "delta" or "snapshot"
    qint64 baseSeq = 0;
    int schemaVersion = 1;
    int keyVersion = 1;
    QByteArray kdfSalt;
    QString alg = QStringLiteral("xchacha20-poly1305");
    QByteArray nonce;
    QByteArray ciphertext;
};

struct CloudSyncPushResponse {
    qint64 newSeq = 0;
    bool needsCompaction = false;
    bool conflict = false;
    qint64 latestSeq = 0;
    int keyVersion = 1;
    QByteArray kdfSalt;
    CloudSyncSnapshot snapshot;
    QList<CloudSyncDelta> missedDeltas;
};

class CloudClient : public QObject {
    Q_OBJECT
public:
    static constexpr const char *kDefaultBaseUrl = "https://mailien-api.caballus.tech";
    static constexpr const char *kApiUrlSettingKey = "mailien_cloud_api_url";
    static constexpr const char *kSecretAccountId = "_mailien_cloud";

    CloudClient(DbStore *db, SecretStore *secrets, QObject *parent = nullptr);
    ~CloudClient() override = default;

    static QString normalizeApiUrl(const QString &raw, QString *errorOut = nullptr);

    void setBaseUrl(const QString &url);
    bool updateBaseUrl(const QString &url, QString *errorOut = nullptr);
    QString baseUrl() const { return m_baseUrl; }
    bool isBaseUrlEnvOverridden() const { return m_baseUrlEnvOverridden; }
    bool isCustomBaseUrl() const { return m_baseUrl != QLatin1String(kDefaultBaseUrl); }
    bool isSelfHosted() const { return m_plan == QLatin1String("self_hosted"); }
    QString deviceId() const { return m_deviceId; }

    // Auth & account state getters
    bool isSignedIn() const;
    QString userId() const { return m_userId; }
    QString email() const { return m_email; }
    QString plan() const { return m_plan; }
    QString subscriptionStatus() const { return m_subscriptionStatus; }
    bool isProEntitled() const;
    bool canWriteSync() const;
    bool canReadSync() const;
    bool cancelAtPeriodEnd() const { return m_cancelAtPeriodEnd; }
    qint64 currentPeriodEnd() const { return m_currentPeriodEnd; }
    qint64 graceUntil() const { return m_graceUntil; }
    int aiUsageUsed() const { return m_aiUsageUsed; }
    int aiUsageLimit() const { return m_aiUsageLimit; }
    QString aiUsagePeriod() const { return m_aiUsagePeriod; }
    qint64 syncLatestSeq() const { return m_syncLatestSeq; }
    int syncKeyVersion() const { return m_syncKeyVersion; }
    qint64 syncSnapshotBytes() const { return m_syncSnapshotBytes; }
    bool hasSyncMasterKey() const { return m_syncMasterKey.size() == 32; }

    // Sync key material persisted exclusively in SecretStore (never SQLite)
    QByteArray syncMasterKey() const { return m_syncMasterKey; }
    QByteArray syncKdfSalt() const { return m_syncKdfSalt; }
    bool saveSyncMasterKey(const QByteArray &msk, const QByteArray &salt);
    bool clearSyncMasterKey();

    QString accessToken() const { return m_accessToken; }
    QString refreshToken() const { return m_refreshToken; }

    // Auth endpoints
    void startAuth(const QString &email,
                   std::function<void(bool ok, const QString &challengeId, int expiresInSec, const CloudApiError &err)> cb);
    void verifyAuth(const QString &challengeId,
                    const QString &codeOrToken,
                    const QString &deviceName,
                    std::function<void(bool ok, const CloudApiError &err)> cb,
                    bool isMagicToken = false);
    void refreshSession(std::function<void(bool ok, const CloudApiError &err)> cb = nullptr);
    void logout(bool allDevices = false,
                std::function<void(bool ok, const CloudApiError &err)> cb = nullptr);
    void fetchMe(std::function<void(bool ok, const CloudApiError &err)> cb = nullptr);

    // Billing endpoints & checkout polling
    void createCheckoutSession(const QString &plan,
                               std::function<void(bool ok, const QString &checkoutUrl, const CloudApiError &err)> cb);
    void startCheckoutPolling();
    void stopCheckoutPolling();
    bool isCheckoutPolling() const { return m_checkoutPolling; }
    void setCheckoutPollingTimingsForTest(int initialDelayMs, int maxDelayMs, int maxDurationMs);

    void createPortalSession(std::function<void(bool ok, const QString &portalUrl, const CloudApiError &err)> cb);

    // Encrypted sync endpoints
    void fetchSync(qint64 sinceSeq,
                   bool includeSnapshot,
                   std::function<void(bool ok, const CloudSyncFetchResponse &resp, const CloudApiError &err)> cb);
    void pushSync(const CloudSyncPushRequest &req,
                  std::function<void(bool ok, const CloudSyncPushResponse &resp, const CloudApiError &err)> cb);
    void deleteSyncVault(std::function<void(bool ok, const CloudApiError &err)> cb);

    // AI Scam-Check endpoint (auto-refreshes JWT once on 401)
    void scamCheck(const QJsonObject &requestPayload,
                   std::function<void(bool ok, const QJsonObject &responseJson, const CloudScamQuota &quota, const CloudApiError &err)> cb);

signals:
    void baseUrlChanged();
    void accountStateChanged();
    void sessionExpired();
    void authChanged();
    void checkoutCompleted();

private:
    using RawReplyCb = std::function<void(int httpStatus, const QByteArray &rawBody, const QList<QPair<QByteArray, QByteArray>> &headers, const CloudApiError &err)>;

    void loadPersistedState();
    void ensureDeviceId();
    void applyAuthResponse(const QJsonObject &root);
    void clearAuthTokensOnly();
    void clearAllCloudState();
    void scheduleNextCheckoutPoll();
    void runCheckoutPollTick();

    void sendRequest(const QByteArray &method,
                     const QString &pathAndQuery,
                     const QByteArray &body,
                     bool authenticated,
                     bool allowRefresh,
                     int timeoutMs,
                     RawReplyCb cb);

    static CloudApiError parseErrorResponse(int httpStatus,
                                            const QByteArray &rawBody,
                                            const QList<QPair<QByteArray, QByteArray>> &headers,
                                            const QString &networkErrorString);

    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;

    QString m_baseUrl;
    bool m_baseUrlEnvOverridden = false;
    QString m_deviceId;

    QString m_accessToken;
    QString m_refreshToken;
    QByteArray m_syncMasterKey;
    QByteArray m_syncKdfSalt;

    QString m_userId;
    QString m_email;
    QString m_plan = QStringLiteral("free");
    QString m_subscriptionStatus = QStringLiteral("inactive");
    bool m_cancelAtPeriodEnd = false;
    qint64 m_currentPeriodEnd = 0;
    qint64 m_graceUntil = 0;
    int m_aiUsageUsed = 0;
    int m_aiUsageLimit = 0;
    QString m_aiUsagePeriod;
    qint64 m_syncLatestSeq = 0;
    int m_syncKeyVersion = 1;
    qint64 m_syncSnapshotBytes = 0;

    bool m_refreshInFlight = false;
    QList<std::function<void(bool, const CloudApiError &)>> m_refreshWaiters;

    bool m_checkoutPolling = false;
    int m_checkoutPollDelayMs = 3000;
    int m_checkoutPollInitialMs = 3000;
    int m_checkoutPollMaxDelayMs = 10000;
    int m_checkoutPollMaxDurationMs = 5 * 60 * 1000;
    QElapsedTimer m_checkoutElapsed;
    QTimer m_checkoutTimer;
};
