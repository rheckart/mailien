#pragma once

#include "mail_types.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>

struct MimeInlinePart {
    QString contentId;
    QString mimeType;
    QByteArray data;
};

struct MimeAttachmentPart {
    QString partId;
    QString filename;
    QString mimeType;
    QByteArray data;
    qint64 sizeBytes = 0;
    QString contentId;
    bool isInline = false;
};

struct ParsedMimeMessage {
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
    qint64 dateMs = 0;
    QString bodyText;
    QString bodyHtml;
    QHash<QString, MimeInlinePart> inlineParts;
    QList<MimeAttachmentPart> attachments;
};

struct OutboundMimeInput {
    EmailAddress from;
    QList<EmailAddress> to;
    QList<EmailAddress> cc;
    QList<EmailAddress> bcc;
    QString subject;
    QString rfcMessageId;
    QString inReplyTo;
    QString referencesHdr;
    QString bodyText;
    QString bodyHtml;
    QStringList attachmentPaths;
    bool includeBccHeader = false;
};

class MimeCodec {
public:
    static ParsedMimeMessage parseMessage(const QByteArray &raw);
    static QByteArray buildRawMime(const OutboundMimeInput &input);

    static QString decodeRfc2047(const QString &input);
    static QString encodeRfc2047(const QString &input);
    static QList<EmailAddress> parseAddressList(const QString &header);
    static qint64 parseRfc2822Date(const QString &dateStr);
    static QByteArray decodeQuotedPrintable(const QByteArray &input);
    static QString snippetFromBody(const QString &plainText, const QString &htmlText);
};
