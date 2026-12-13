#pragma once

#include "db_store.h"
#include "secret_store.h"
#include "sync_engine.h"

#include <QNetworkAccessManager>
#include <QObject>
#include <QSet>
#include <QString>
#include <functional>

class CloudClient;

struct ScamShieldConfig {
    bool enabled = true;
    bool autoLabelEnabled = true;               // Default ON for mobile visibility
    QString autoLabelName = QStringLiteral("Scam Check");
    bool desktopNotifications = true;
    bool aiEnabled = false;
    QString aiProvider = QStringLiteral("gemini"); // "gemini", "openai", "openrouter", "anthropic", "custom"
    QString aiModel;                               // Empty => defaultModelForProvider(aiProvider)
    QString aiBaseUrl;                             // Optional override (e.g. Ollama http://127.0.0.1:11434/v1)
    int aiEscalationThreshold = 25;
};

class ScamShield : public QObject {
    Q_OBJECT
public:
    ScamShield(DbStore *db, SecretStore *secrets, SyncEngine *syncEngine,
               bool demoMode = false, QObject *parent = nullptr,
               CloudClient *cloudClient = nullptr);
    ~ScamShield() override = default;

    void setCloudClient(CloudClient *client);
    CloudClient *cloudClient() const { return m_cloudClient; }

    static QString defaultModelForProvider(const QString &provider);
    static QString defaultBaseUrlForProvider(const QString &provider);

    void loadConfig();
    void setConfig(const ScamShieldConfig &cfg);
    ScamShieldConfig config() const { return m_config; }

    QString loadApiKey(const QString &provider = {}) const;
    bool saveApiKey(const QString &apiKey, const QString &provider = {});
    bool hasApiKey(const QString &provider = {}) const;

    // Fast deterministic local analysis using contacts, correspondence history, auth headers, and content/link heuristics.
    ScamAssessmentRecord analyzeMessageLocal(const MessageRecord &msg) const;

    // Scans unassessed recent inbound Inbox messages, persists local results, escalates suspicious ones to AI if configured,
    // and applies the configured server label (e.g. "Scam Check") for mobile visibility.
    void scanRecentUnassessed(int limit = 40);

    // Evaluates a specific message (or latest inbound message of a thread), optionally forcing AI verification.
    void checkMessage(const QString &messageId, bool forceAi,
                      std::function<void(const ScamAssessmentRecord &assessment, const QString &aiError)> cb = nullptr);
    void checkThread(const QString &threadId, bool forceAi,
                     std::function<void(const ScamAssessmentRecord &assessment, const QString &aiError)> cb = nullptr);

    // User verdicts & trust allowlist
    void markThreadSafeAndTrust(const QString &threadId);
    void markThreadAsScam(const QString &threadId);
    void removeTrustedSender(const QString &email);
    QStringList trustedSenders() const;

    // Test the configured AI provider/key with a tiny live JSON request.
    void testAiConnection(std::function<void(bool ok, const QString &message)> cb);

    // Helper for unit tests to point AI requests at a local mock HTTP server.
    void setEndpointOverrideForTest(const QString &url) { m_testEndpointOverride = url; }

signals:
    void assessmentUpdated(const QString &threadId);
    void configChanged();
    void trustedSendersChanged();

private:
    bool isOwnAddress(const QString &email) const;
    bool hasAutoLabel(const MessageRecord &msg) const;
    bool hasAiCredentials() const;
    void runAiVerification(const MessageRecord &msg, const ScamAssessmentRecord &localRec,
                           std::function<void(const ScamAssessmentRecord &merged, const QString &aiError)> cb,
                           bool forceFresh = false);
    void applyAiVerdictAndPersist(const MessageRecord &msg, const ScamAssessmentRecord &localRec,
                                  const QString &provider, const QJsonObject &parsed,
                                  std::function<void(const ScamAssessmentRecord &merged, const QString &aiError)> cb);
    void maybeApplyAutoLabelAndNotify(const MessageRecord &msg, const ScamAssessmentRecord &rec);
    void maybeRemoveAutoLabel(const QString &threadId, const QString &accountId);
    QString findAccountLabelRemoteId(const QString &accountId, const QString &labelName) const;

    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    SyncEngine *m_syncEngine = nullptr;
    CloudClient *m_cloudClient = nullptr;
    bool m_demoMode = false;
    ScamShieldConfig m_config;
    QNetworkAccessManager m_nam;
    QSet<QString> m_inFlightAi;
    QString m_testEndpointOverride;
};
