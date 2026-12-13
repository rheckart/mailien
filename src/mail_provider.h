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
    QString latestThreadId;
    QString otpCode;
    QString otpSender;
    QString otpSubject;
    QString otpThreadId;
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
    virtual void saveDraft(const DraftRecord &draft, const IdentityRecord &identity,
                           std::function<void(const MutationOutcome &outcome, const QString &savedRemoteId,
                                              const QString &savedRemoteThreadId)> cb) {
        Q_UNUSED(draft);
        Q_UNUSED(identity);
        cb({MutationOutcome::RejectedError, tr("Remote draft saving is not supported by this provider.")}, {}, {});
    }
    virtual void deleteDraft(const QString &remoteDraftId,
                             std::function<void(const MutationOutcome &outcome)> cb) {
        Q_UNUSED(remoteDraftId);
        cb({MutationOutcome::Succeeded, {}});
    }
    virtual void startPush() = 0;
    virtual void stopPush() = 0;
    virtual void setActiveMode(bool active) { Q_UNUSED(active); }
    virtual void resetConnections() {}

signals:
    void pushChangesDetected();
};
