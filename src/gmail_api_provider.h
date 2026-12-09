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
    void startPush() override;
    void stopPush() override;

    static QString mapSystemLabelRole(const QString &gmailLabelId);

private:
    QString apiBase() const;
    void withAccessToken(std::function<void(bool ok, const QString &token, const QString &error, bool authError)> cb);
    void apiRequest(const QString &method, const QString &path, const QByteArray &body,
                    std::function<void(bool ok, int httpStatus, const QJsonObject &json, const QString &error, bool authError, bool networkError)> cb);

    void processLabelsJson(const QJsonArray &labels);
    void processSendAsJson(const QJsonArray &sendAs);
    MessageRecord messageJsonToRecord(const QJsonObject &msgObj) const;

    AccountRecord m_account;
    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    GmailOAuth m_oauth;
    QString m_accessToken;
    qint64 m_tokenExpiresAtMs = 0;
    QTimer m_syncTimer;
};
