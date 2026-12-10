#pragma once

#include "db_store.h"
#include "mail_provider.h"
#include "secret_store.h"

#include <QEventLoopLocker>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <memory>

class SyncEngine : public QObject {
    Q_OBJECT
public:
    SyncEngine(DbStore *db, SecretStore *secrets, QObject *parent = nullptr);
    ~SyncEngine() override;

    void reloadAccounts();
    void registerProviderForTest(const QString &accountId, MailProvider *provider);
    MailProvider *provider(const QString &accountId) const { return m_providers.value(accountId); }

    bool isSyncing() const { return !m_syncingAccounts.isEmpty(); }
    void setNotificationsEnabled(bool enabled) { m_notificationsEnabled = enabled; }
    void setWindowActive(bool active);

    void syncAll();
    void syncAccount(const QString &accountId);
    void syncMailbox(const QString &accountId, const QString &remoteMailboxId);

    void queueAndExecuteMutation(const QString &threadId, const QString &opType, const QString &labelRemoteId = {});
    void flushOutbox(const QString &accountId = {});
    void sendDraft(const DraftRecord &draft, const IdentityRecord &identity,
                   std::function<void(bool ok, const QString &error)> cb);
    void saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                   const QString &oldLocalRemoteId,
                   std::function<void(bool ok, const QString &savedRemoteId,
                                      const QString &savedRemoteThreadId, const QString &error)> cb);
    void deleteDraft(const QString &accountId, const QString &remoteDraftId,
                     std::function<void(bool ok, const QString &error)> cb);
    void fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb);
    void downloadAttachment(const QString &attachmentId, const QString &destPath,
                            std::function<void(bool ok, const QString &error)> cb);

signals:
    void syncStateChanged();
    void accountsChanged();
    void accountMetadataUpdated(const QString &accountId);
    void mailboxesChanged();
    void threadsChanged();
    void outboxChanged();
    void accountAuthRequired(const QString &accountId, const QString &errorText);
    void mutationRejected(const QString &accountId, const QString &errorText);

private:
    MailProvider *createProvider(const AccountRecord &acc);
    void processNextOutboxOp(const QString &accountId);

    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    QHash<QString, MailProvider *> m_providers;
    QSet<QString> m_syncingAccounts;
    QSet<QString> m_syncingMailboxes;
    QSet<QString> m_flushingAccounts;
    QTimer m_retryTimer;
    bool m_notificationsEnabled = true;
    bool m_windowActive = true;
};
