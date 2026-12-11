#pragma once

#include "db_store.h"
#include "mail_provider.h"
#include "secret_store.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

class JmapProvider : public MailProvider {
    Q_OBJECT
public:
    JmapProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent = nullptr);
    ~JmapProvider() override;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "fastmail_jmap"; }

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
    void resetConnections() override;

    void setSseTimersForTest(int watchdogMs, int initialBackoffMs);

signals:
    void sessionUsernameDiscovered(const QString &accountId, const QString &username);

public:
    static QString escapePointerToken(const QString &token);
    static QJsonObject buildEmailPatch(const QString &opType, const QStringList &currentMailboxIds,
                                       const QString &inboxId, const QString &archiveId,
                                       const QString &trashId, const QString &junkId,
                                       const QString &targetLabelId);

private:
    struct SessionInfo {
        bool valid = false;
        QString sessionUrl;
        QString apiUrl;
        QString uploadUrl;
        QString downloadUrl;
        QString eventSourceUrl;
        QString mailAccountId;
        QString username;
        bool supportsSubmission = false;
    };

    void ensureSession(std::function<void(bool ok, const QString &error, bool authError)> cb);
    void fetchSessionUrl(const QUrl &url, int redirectsLeft,
                         std::function<void(bool ok, const QString &error, bool authError)> cb);
    QByteArray authHeaderValue() const;
    void callJmap(const QJsonArray &methodCalls,
                  std::function<void(bool ok, const QJsonArray &responses, const QString &error, bool authError, bool networkError)> cb);

    void fetchThreadsAndMessages(const QStringList &emailIds, const QString &newEmailState,
                                 const QString &newMailboxState, bool updateCursors,
                                 std::function<void(const SyncSummary &summary)> cb);
    void resolveInlineCids(const MessageRecord &msg, std::function<void(bool ok, const QString &error)> cb);
    QString downloadUrlForAttachment(const AttachmentRecord &att) const;
    MessageRecord emailJsonToRecord(const QJsonObject &obj) const;
    void processMailboxesJson(const QJsonArray &list);
    void processIdentitiesJson(const QJsonArray &list);
    void openEventSource();
    void schedulePushReconnect();

    AccountRecord m_account;
    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    SessionInfo m_session;
    QNetworkReply *m_sseReply = nullptr;
    QByteArray m_sseBuffer;
    QTimer m_pushReconnectTimer;
    QTimer m_sseWatchdogTimer;
    int m_sseWatchdogTimeoutMs = 150000;
    int m_pushBackoffInitialMs = 2000;
    int m_pushBackoffMs = 2000;
    bool m_pushEnabled = false;
    bool m_sseOpening = false;
    bool m_sseEverConnected = false;
    bool m_sseNeedsCatchupSync = false;
};
