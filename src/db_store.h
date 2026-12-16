#pragma once

#include "calendar_types.h"
#include "contact_types.h"
#include "mail_types.h"

#include <QHash>
#include <QJsonObject>
#include <QRecursiveMutex>
#include <QSet>
#include <QString>
#include <functional>
#include <sqlite3.h>

class DbStore {
public:
    explicit DbStore(const QString &dbPath = {});
    ~DbStore();

    bool open(QString *errorOut = nullptr);
    bool isOpen() const { return m_db != nullptr; }
    QString dbPath() const { return m_dbPath; }

    // Accounts
    bool upsertAccount(const AccountRecord &account);
    AccountRecord account(const QString &accountId) const;
    QList<AccountRecord> accounts() const;
    QString accountDisplayEmail(const AccountRecord &acc) const;
    bool updateAccountStatus(const QString &accountId, const QString &status, const QString &lastError = {},
                             qint64 lastSyncAt = -1);
    bool removeAccount(const QString &accountId);

    // Identities / Aliases
    bool replaceIdentities(const QString &accountId, const QList<IdentityRecord> &identities);
    QList<IdentityRecord> identities(const QString &accountId) const;
    QList<IdentityRecord> allIdentities() const;
    IdentityRecord identity(const QString &identityId) const;
    bool updateIdentitySignature(const QString &identityId, const QString &signatureHtml);

    // Mailboxes & Labels
    bool upsertMailboxes(const QString &accountId, const QList<MailboxRecord> &mailboxes, bool pruneMissing = true);
    QList<MailboxRecord> mailboxes(const QString &accountId) const;
    MailboxRecord mailbox(const QString &mailboxId) const;
    MailboxRecord mailboxByRemoteId(const QString &accountId, const QString &remoteId) const;
    MailboxRecord mailboxByRole(const QString &accountId, const QString &role) const;
    int unifiedUnreadCount(const QString &role) const;
    void recalculateMailboxCounts(const QString &accountId);

    // Messages & Threads
    bool upsertMessagesBatch(const QString &accountId, const QList<MessageRecord> &messages,
                             bool recalculateCounts = false);
    bool updateMessageBody(const QString &messageId, const QString &bodyText, const QString &bodyHtml,
                           bool hasRemoteImages, const QList<AttachmentRecord> &attachments = {});
    bool updateAttachmentCachePath(const QString &attachmentId, const QString &localPath);
    bool deleteMessagesByRemoteIds(const QString &accountId, const QStringList &remoteIds);
    bool pruneAccountMessagesNotIn(const QString &accountId, const QStringList &keepRemoteIds);
    bool updateMessageRemoteState(const QString &accountId, const QString &remoteId,
                                  const QStringList &remoteMailboxIds, bool isRead, bool isStarred);

    QList<ThreadRecord> queryThreads(const QString &scope, const QString &filter = "all",
                                     const QString &searchQuery = {}, int limit = 200, int offset = 0) const;
    ThreadRecord thread(const QString &threadId) const;
    ThreadRecord threadByRemoteId(const QString &accountId, const QString &remoteThreadId) const;
    QList<MessageRecord> threadMessages(const QString &threadId) const;
    MessageRecord message(const QString &messageId) const;
    QList<MailboxRecord> threadLabels(const QString &threadId) const;
    QStringList threadMessageRemoteIds(const QString &threadId) const;

    // Optimistic local state update (reverted automatically by sync on server failure)
    bool applyLocalThreadMutation(const QString &threadId, const QString &opType, const QString &labelRemoteId = {});
    bool applyLocalThreadsMutation(const QStringList &threadIds, const QString &opType, const QString &labelRemoteId = {});
    bool markMailboxAllRead(const QString &mailboxId, int *affectedLocalMessagesOut = nullptr);
    QStringList unreadThreadIdsInScope(const QString &scope) const;

    // Drafts
    bool saveDraft(const DraftRecord &draft);
    DraftRecord draft(const QString &draftId) const;
    QList<DraftRecord> drafts(const QString &accountId = {}) const;
    bool deleteDraft(const QString &draftId);

    // Outbox Operations
    bool enqueueOutboxOp(const OutboxOpRecord &op);
    QList<OutboxOpRecord> pendingOutboxOps(const QString &accountId = {}) const;
    QList<OutboxOpRecord> failedOutboxOps() const;
    int pendingOutboxCount() const;
    bool markOutboxOpDone(const QString &opId);
    bool markOutboxOpQueued(const QString &opId, const QString &errorText);
    bool markOutboxOpFailed(const QString &opId, const QString &errorText);
    bool dismissFailedOutboxOp(const QString &opId);

    // Sync state
    QString syncCursor(const QString &accountId, const QString &scope) const;
    bool setSyncCursor(const QString &accountId, const QString &scope, const QString &cursor);

    // Settings
    QString setting(const QString &key, const QString &defaultValue = {}) const;
    bool setSetting(const QString &key, const QString &value);

    // Remote image allowlist ("thread" or "sender")
    bool allowRemoteImages(const QString &kind, const QString &value);
    bool disallowRemoteImages(const QString &kind, const QString &value);
    QSet<QString> allowedRemoteImages(const QString &kind) const;

    // Scam Shield assessments, allowlist & local trust graph
    bool upsertScamAssessment(const ScamAssessmentRecord &assessment);
    ScamAssessmentRecord scamAssessment(const QString &messageId) const;
    ScamAssessmentRecord threadScamAssessment(const QString &threadId) const;
    QList<ScamAssessmentRecord> flaggedScamAssessments(int limit = 100) const;
    QHash<QString, QString> threadScamRiskMap() const;
    bool trustScamSender(const QString &email);
    bool untrustScamSender(const QString &email);
    QStringList trustedScamSenders() const;
    bool isScamSenderTrusted(const QString &email) const;
    bool hasSentReplyTo(const QString &email) const;
    QStringList knownEmailsForDisplayName(const QString &displayName) const;
    QList<CorrespondentRecord> allKnownContactsAndCorrespondents() const;
    QList<MessageRecord> unassessedRecentInboundMessages(int limit = 60) const;

    // Clean non-secret syncable state boundary (for multi-machine sync / Mailien Cloud)
    static const QSet<QString> &syncablePreferenceKeys();
    QJsonObject exportSyncableState(qint64 sinceMs = 0) const;
    bool mergeSyncableState(const QJsonObject &snapshot);
    void setSyncableMutationCallback(std::function<void()> cb);

    // Contacts / Correspondents autocomplete (Phase 1 past correspondents + identities + synced contacts)
    QList<CorrespondentRecord> searchCorrespondents(const QString &query, int limit = 15) const;

    // Calendars & Events
    bool upsertCalendars(const QString &accountId, const QList<CalendarRecord> &calendars, bool pruneMissing = true);
    QList<CalendarRecord> calendars(const QString &accountId = {}) const;
    CalendarRecord calendar(const QString &calendarId) const;
    bool setCalendarVisible(const QString &calendarId, bool visible);

    bool upsertCalendarEvents(const QString &accountId, const QString &calendarId,
                              const QList<CalendarEventRecord> &events, bool pruneMissing = false);
    QList<CalendarEventRecord> calendarEvents(const QString &accountId = {}, const QString &calendarId = {}) const;
    QList<CalendarEventRecord> calendarEventsInRange(qint64 rangeStartMs, qint64 rangeEndMs,
                                                     bool onlyVisibleCalendars = true) const;
    CalendarEventRecord calendarEvent(const QString &eventId) const;
    CalendarEventRecord calendarEventByUid(const QString &uid) const;
    bool deleteCalendarEvent(const QString &eventId);

    // Address Books & Contacts
    bool upsertAddressBooks(const QString &accountId, const QList<AddressBookRecord> &books, bool pruneMissing = true);
    QList<AddressBookRecord> addressBooks(const QString &accountId = {}) const;
    AddressBookRecord addressBook(const QString &bookId) const;
    int addressBookContactCount(const QString &bookId) const;

    bool upsertContacts(const QString &accountId, const QString &bookId,
                        const QList<ContactRecord> &contacts, bool pruneMissing = false);
    QList<ContactRecord> contacts(const QString &addressBookId = {}, const QString &searchQuery = {}) const;
    ContactRecord contact(const QString &contactId) const;
    bool deleteContact(const QString &contactId);

    static QString makeFtsQuery(const QString &raw);
    static QString emailListToJson(const QList<EmailAddress> &list);
    static QList<EmailAddress> emailListFromJson(const QString &json);

private:
    bool initSchema(QString *errorOut);
    bool exec(const QString &sql, QString *errorOut = nullptr) const;
    bool applyLocalThreadMutationLocked(const QString &threadId, const QString &opType,
                                        const QString &labelRemoteId,
                                        QString *affectedAccountOut = nullptr,
                                        QHash<QString, int> *unreadDeltasOut = nullptr);
    void applyMailboxUnreadDeltasLocked(const QString &accountId, const QHash<QString, int> &unreadDeltas);
    void recalculateThreadRollup(const QString &threadId);
    QList<MailboxRecord> labelsForMessage(const QString &messageId) const;
    QList<AttachmentRecord> attachmentsForMessage(const QString &messageId) const;

    QString m_dbPath;
    sqlite3 *m_db = nullptr;
    mutable QRecursiveMutex m_mutex;
    std::function<void()> m_syncMutationCb;
};
