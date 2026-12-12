#pragma once

#include "db_store.h"
#include "gmail_oauth.h"
#include "mail_provider.h"
#include "secret_store.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QTimer>

class GmailApiProvider : public MailProvider {
    Q_OBJECT
public:
    GmailApiProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent = nullptr);
    ~GmailApiProvider() override;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "gmail_oauth"; }

    void setTokenEndpoint(const QString &url) { m_oauth.setTokenEndpoint(url); }

    void testConnection(std::function<void(bool ok, const QString &error, bool authError)> cb) override;
    void syncInitial(std::function<void(const SyncSummary &summary)> cb) override;
    void syncChanges(std::function<void(const SyncSummary &summary)> cb) override;
    void syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) override;
    void fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb) override;
    void downloadAttachment(const QString &attachmentId, const QString &destPath,
                            std::function<void(bool ok, const QString &error)> cb) override;
    void executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &outcome)> cb) override;
    void sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                     std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) override;
    void saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                   std::function<void(const MutationOutcome &outcome, const QString &savedRemoteId,
                                      const QString &savedRemoteThreadId)> cb) override;
    void deleteDraft(const QString &remoteDraftId,
                     std::function<void(const MutationOutcome &outcome)> cb) override;
    void startPush() override;
    void stopPush() override;
    void setActiveMode(bool active) override;
    void resetConnections() override;

    void setPollIntervalsForTest(int activeMs, int backgroundMs);

    static QString mapSystemLabelRole(const QString &gmailLabelId);

private:
    using ApiCallback = std::function<void(bool ok, int httpStatus, const QJsonObject &json,
                                           const QString &error, bool authError, bool networkError)>;
    using TokenCallback = std::function<void(bool ok, const QString &token, const QString &error, bool authError)>;

    QString apiBase() const;
    bool isLoopbackApi() const;
    void withAccessToken(TokenCallback cb);
    void apiRequest(const QString &method, const QString &path, const QByteArray &body, ApiCallback cb);
    void apiRequestAttempt(const QString &method, const QString &path, const QByteArray &body,
                           int attempt, ApiCallback cb);
    void fetchBatchPaced(const QStringList &ids, const QString &pathPrefix, bool isThread,
                         std::function<void(bool ok, const QList<MessageRecord> &msgs,
                                            const QString &error, bool authError)> cb);
    void fetchThreadsPaced(const QStringList &threadIds,
                           std::function<void(bool ok, const QList<MessageRecord> &msgs,
                                              const QString &error, bool authError)> cb);
    void fetchMessagesPaced(const QStringList &messageIds,
                            std::function<void(bool ok, const QList<MessageRecord> &msgs,
                                               const QString &error, bool authError)> cb);
    void refreshInboxLabelCount(std::function<void()> cb);

    void processLabelsJson(const QJsonArray &labels);
    void processSendAsJson(const QJsonArray &sendAs);
    MessageRecord messageJsonToRecord(const QJsonObject &msgObj) const;
    void resolveInlineCids(const MessageRecord &msg, std::function<void(bool ok, const QString &error)> cb);

    AccountRecord m_account;
    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    GmailOAuth m_oauth;
    QString m_accessToken;
    qint64 m_tokenExpiresAtMs = 0;
    bool m_refreshingToken = false;
    QList<TokenCallback> m_pendingTokenCbs;
    QTimer m_syncTimer;
    int m_activePollMs = 90000;
    int m_backgroundPollMs = 180000;
    bool m_activeMode = true;
    bool m_pushEnabled = false;
};
