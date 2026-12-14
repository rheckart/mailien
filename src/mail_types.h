#pragma once

#include <QColor>
#include <QList>
#include <QString>
#include <QStringList>
#include <QtGlobal>

struct EmailAddress {
    QString name;
    QString email;

    QString formatted() const {
        if (name.trimmed().isEmpty())
            return email.trimmed();
        return QString("%1 <%2>").arg(name.trimmed(), email.trimmed());
    }
};

struct AccountRecord {
    QString id;
    QString provider; // "fastmail_jmap", "gmail_oauth", "gmail_imap"
    QString displayName;
    QString email;
    QString serverUrl;
    QString caldavUrl;
    QString carddavUrl;
    bool hasAppPassword = false;
    QString oauthClientId;
    QString status = "ok"; // "ok", "syncing", "needs_reauth", "error"
    QString lastError;
    qint64 lastSyncAt = 0;
    int sortOrder = 0;
    QString extraJson;
};

struct IdentityRecord {
    QString id;
    QString accountId;
    QString remoteId;
    QString name;
    QString email;
    QString replyTo;
    QString signatureHtml;
    bool isDefault = false;
};

struct MailboxRecord {
    QString id;
    QString accountId;
    QString remoteId;
    QString name;
    QString fullPath;
    QString parentRemoteId;
    QString role; // "inbox", "archive", "sent", "drafts", "trash", "junk", "starred", ""
    QString color;
    int sortOrder = 0;
    int totalCount = 0;
    int unreadCount = 0;
    int depth = 0;
};

struct AttachmentRecord {
    QString id;
    QString messageId;
    QString partId;
    QString blobId;
    QString filename;
    QString mimeType;
    qint64 sizeBytes = 0;
    QString contentId;
    bool isInline = false;
    QString localCachePath;
};

struct MessageRecord {
    QString id;
    QString accountId;
    QString threadId;
    QString remoteId;
    QString remoteThreadId;
    QString rfcMessageId;
    QString inReplyTo;
    QString referencesHdr;
    QString replyToEmail;
    QString returnPath;
    QString authResults;
    QString fromName;
    QString fromEmail;
    QList<EmailAddress> to;
    QList<EmailAddress> cc;
    QList<EmailAddress> bcc;
    QString subject;
    QString snippet;
    QString bodyText;
    QString bodyHtml;
    qint64 dateMs = 0;
    bool isRead = false;
    bool isStarred = false;
    bool isDraft = false;
    bool hasAttachments = false;
    bool hasRemoteImages = false;
    qint64 sizeBytes = 0;
    QStringList remoteMailboxIds;
    QList<MailboxRecord> labels;
    QList<AttachmentRecord> attachments;
};

struct ThreadRecord {
    QString id;
    QString accountId;
    QString accountEmail;
    QString provider;
    QString remoteThreadId;
    QString subject;
    QString snippet;
    QList<EmailAddress> participants;
    qint64 lastMessageAt = 0;
    int messageCount = 0;
    int unreadCount = 0;
    bool isStarred = false;
    bool hasAttachments = false;
    bool hasDraft = false;
    QList<MailboxRecord> labels;
};

struct DraftRecord {
    QString id;
    QString accountId;
    QString remoteDraftId;
    QString identityId;
    QString replyToMessageId;
    QString threadRemoteId;
    QList<EmailAddress> to;
    QList<EmailAddress> cc;
    QList<EmailAddress> bcc;
    QString subject;
    QString bodyHtml;
    QString bodyText;
    QStringList attachmentPaths;
    qint64 updatedAt = 0;
};

struct OutboxOpRecord {
    QString id;
    QString accountId;
    QString opType; // "archive", "trash", "purge", "untrash", "spam", "mark_read", "mark_unread", "star", "unstar", "add_label", "remove_label", "send"
    QStringList targetIds; // remote message or thread IDs depending on op
    QString payloadJson;
    QString status = "pending"; // "pending", "queued", "failed"
    QString errorText;
    int attempts = 0;
    qint64 createdAt = 0;
    qint64 updatedAt = 0;
};

struct CorrespondentRecord {
    QString name;
    QString email;
    QString display() const {
        if (name.trimmed().isEmpty())
            return email;
        return QString("%1 <%2>").arg(name.trimmed(), email);
    }
};

struct ScamAssessmentRecord {
    QString messageId;
    QString threadId;
    QString accountId;
    QString riskLevel; // "safe", "suspicious", "likely_scam"
    int score = 0;     // 0..100
    QStringList reasons;
    QString aiVerdict; // "", "safe", "suspicious", "likely_scam"
    QString aiSummary;
    QString aiProvider;
    QString userVerdict; // "", "safe", "scam"
    qint64 checkedAt = 0;

    QString effectiveRiskLevel() const {
        if (userVerdict == QLatin1String("safe"))
            return QStringLiteral("safe");
        if (userVerdict == QLatin1String("scam"))
            return QStringLiteral("likely_scam");
        if (!aiVerdict.isEmpty())
            return aiVerdict;
        return riskLevel.isEmpty() ? QStringLiteral("safe") : riskLevel;
    }

    bool isFlagged() const {
        const QString eff = effectiveRiskLevel();
        return eff == QLatin1String("suspicious") || eff == QLatin1String("likely_scam");
    }
};
