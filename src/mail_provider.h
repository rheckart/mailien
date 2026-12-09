#pragma once

#include "mail_types.h"

#include <QObject>
#include <QString>
#include <functional>

struct MutationOutcome {
    enum Status { Succeeded, RetryableError, RejectedError, AuthError };
    Status status = Succeeded;
    QString errorText;
};

struct SyncSummary {
    bool ok = false;
    bool authError = false;
    int newInboxCount = 0;
    QString latestSender;
    QString latestSubject;
    QString errorText;
};

class MailProvider : public QObject {
    Q_OBJECT
public:
    explicit MailProvider(QObject *parent = nullptr) : QObject(parent) {}
    ~MailProvider() override = default;

    virtual QString accountId() const = 0;
    virtual QString providerType() const = 0;

    virtual void testConnection(std::function<void(bool ok, const QString &error, bool authError)> cb) = 0;
    virtual void syncInitial(std::function<void(const SyncSummary &summary)> cb) = 0;
    virtual void syncChanges(std::function<void(const SyncSummary &summary)> cb) = 0;
    virtual void syncMailbox(const QString &remoteMailboxId, std::function<void(const SyncSummary &summary)> cb) = 0;
    virtual void fetchMessageBody(const QString &messageId, std::function<void(bool ok, const QString &error)> cb) = 0;
    virtual void downloadAttachment(const QString &attachmentId, const QString &destPath,
                                    std::function<void(bool ok, const QString &error)> cb) = 0;
    virtual void executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &outcome)> cb) = 0;
    virtual void sendMessage(const DraftRecord &draft, const IdentityRecord &identity,
                             std::function<void(const MutationOutcome &outcome, const QString &sentRemoteId)> cb) = 0;
    virtual void startPush() = 0;
    virtual void stopPush() = 0;

signals:
    void pushChangesDetected();
};
