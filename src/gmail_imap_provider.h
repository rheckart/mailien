#pragma once

#include "db_store.h"
#include "imap_client.h"
#include "mail_provider.h"
#include "secret_store.h"

#include <QMutex>
#include <QSslSocket>
#include <QThread>
#include <QTimer>

class GmailImapProvider : public MailProvider {
    Q_OBJECT
public:
    GmailImapProvider(const AccountRecord &account, DbStore *db, SecretStore *secrets, QObject *parent = nullptr);
    ~GmailImapProvider() override;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "gmail_imap"; }

    void setEndpointsForTest(const QString &imapHost, quint16 imapPort, bool imapTls,
                             const QString &smtpHost, quint16 smtpPort, int smtpSec);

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
    void deleteDraft(const QString &remoteDraftId,
                     std::function<void(const MutationOutcome &outcome)> cb) override;
    void startPush() override;
    void stopPush() override;
    void resetConnections() override;

    void setIdleTimersForTest(int refreshMs, int responseTimeoutMs, int reconnectMs);

    static QStringList mapGmLabelsToMailboxIds(const QStringList &gmLabels, const QStringList &flags,
                                               const QString &extraSystemRole = {});

private:
    QString loadPassword() const;
    void dispatchWork(std::function<void()> fn);
    QList<MailboxRecord> buildMailboxesFromFolders(const QList<ImapFolder> &folders,
                                                   QString *allMailRaw, QString *trashRaw,
                                                   QString *spamRaw, QString *draftsRaw = nullptr,
                                                   QString *sentRaw = nullptr) const;
    MessageRecord fetchedToMessageRecord(const ImapFetchMessage &fm, const QString &extraSystemRole = {}) const;

    void openIdleSocket();
    void closeIdleSocket();
    void scheduleIdleReconnect();

    AccountRecord m_account;
    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;

    QString m_imapHost = "imap.gmail.com";
    quint16 m_imapPort = 993;
    bool m_imapTls = true;
    QString m_smtpHost = "smtp.gmail.com";
    quint16 m_smtpPort = 465;
    int m_smtpSec = 0; // 0=ImplicitTls, 1=StartTls, 2=Plain

    QThread *m_workerThread = nullptr;
    QObject *m_workerObj = nullptr;
    QMutex m_imapLock;

    // Dedicated IDLE connection on main thread event loop (non-blocking async QSslSocket)
    QSslSocket *m_idleSock = nullptr;
    QTimer m_idleRefreshTimer;
    QTimer m_idleReconnectTimer;
    QTimer m_idleResponseTimer;
    int m_idleState = 0; // 0=closed, 1=greeting, 2=login, 3=select, 4=idling
    int m_idleResponseTimeoutMs = 20000;
    int m_idleReconnectInitialMs = 5000;
    int m_idleReconnectBackoffMs = 5000;
    int m_idleTagSeq = 0;
    QByteArray m_idleActiveTag;
    bool m_idleAwaitingDone = false;
    bool m_idleEverConnected = false;
    bool m_idleNeedsCatchupSync = false;
    bool m_pushEnabled = false;
    QByteArray m_idleBuf;
};
