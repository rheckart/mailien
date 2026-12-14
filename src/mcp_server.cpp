#include "mcp_server.h"
#include "html_sanitizer.h"
#include "ical_codec.h"
#include "mime_codec.h"
#include "rich_text_editor.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <memory>

namespace {

constexpr const char *kDefaultProtocolVersion = "2025-03-26";

QString isoTime(qint64 ms) {
    if (ms <= 0)
        return {};
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::utc()).toString(Qt::ISODateWithMs);
}

QJsonObject emailAddrToJson(const EmailAddress &a) {
    QJsonObject o;
    o["name"] = a.name;
    o["email"] = a.email;
    o["formatted"] = a.formatted();
    return o;
}

QJsonArray emailListToJsonArray(const QList<EmailAddress> &list) {
    QJsonArray arr;
    for (const auto &a : list)
        arr.append(emailAddrToJson(a));
    return arr;
}

QJsonObject mailboxToJson(const MailboxRecord &mb) {
    QJsonObject o;
    o["id"] = mb.id;
    o["account_id"] = mb.accountId;
    o["remote_id"] = mb.remoteId;
    o["name"] = mb.name;
    o["full_path"] = mb.fullPath;
    o["role"] = mb.role;
    if (!mb.parentRemoteId.isEmpty())
        o["parent_remote_id"] = mb.parentRemoteId;
    if (!mb.color.isEmpty())
        o["color"] = mb.color;
    o["total_count"] = mb.totalCount;
    o["unread_count"] = mb.unreadCount;
    o["depth"] = mb.depth;
    return o;
}

QJsonObject threadToJson(const ThreadRecord &tr) {
    QJsonObject o;
    o["id"] = tr.id;
    o["account_id"] = tr.accountId;
    o["account_email"] = tr.accountEmail;
    o["provider"] = tr.provider;
    o["remote_thread_id"] = tr.remoteThreadId;
    o["subject"] = tr.subject;
    o["snippet"] = tr.snippet;
    o["participants"] = emailListToJsonArray(tr.participants);
    o["last_message_at"] = isoTime(tr.lastMessageAt);
    o["last_message_at_ms"] = tr.lastMessageAt;
    o["message_count"] = tr.messageCount;
    o["unread_count"] = tr.unreadCount;
    o["is_unread"] = tr.unreadCount > 0;
    o["is_starred"] = tr.isStarred;
    o["has_attachments"] = tr.hasAttachments;
    o["has_draft"] = tr.hasDraft;
    QJsonArray labels;
    for (const auto &lb : tr.labels) {
        QJsonObject lo;
        lo["id"] = lb.id;
        lo["remote_id"] = lb.remoteId;
        lo["name"] = lb.name;
        lo["full_path"] = lb.fullPath;
        lo["role"] = lb.role;
        labels.append(lo);
    }
    o["labels"] = labels;
    return o;
}

QString cleanPlainBody(const MessageRecord &msg) {
    QString raw = !msg.bodyText.trimmed().isEmpty()
                      ? msg.bodyText
                      : HtmlSanitizer::htmlToPlainText(msg.bodyHtml);
    raw.replace("\r\n", "\n");
    raw.replace('\r', '\n');
    static const QRegularExpression multiBlankRe(QStringLiteral("\n{3,}"));
    raw.replace(multiBlankRe, QStringLiteral("\n\n"));
    return raw.trimmed();
}

QString truncateBody(const QString &body, int maxChars, bool *truncatedOut) {
    if (truncatedOut)
        *truncatedOut = false;
    if (maxChars > 0 && body.size() > maxChars) {
        if (truncatedOut)
            *truncatedOut = true;
        return body.left(maxChars) + QStringLiteral("\n...[truncated]");
    }
    return body;
}

QJsonObject messageToJson(const MessageRecord &msg, const QString &format, int maxBodyChars) {
    QJsonObject o;
    o["id"] = msg.id;
    o["account_id"] = msg.accountId;
    o["thread_id"] = msg.threadId;
    o["remote_id"] = msg.remoteId;
    o["remote_thread_id"] = msg.remoteThreadId;
    if (!msg.rfcMessageId.isEmpty())
        o["rfc_message_id"] = msg.rfcMessageId;
    if (!msg.inReplyTo.isEmpty())
        o["in_reply_to"] = msg.inReplyTo;
    if (!msg.referencesHdr.isEmpty())
        o["references"] = msg.referencesHdr;
    o["from"] = emailAddrToJson(EmailAddress{msg.fromName, msg.fromEmail});
    o["to"] = emailListToJsonArray(msg.to);
    o["cc"] = emailListToJsonArray(msg.cc);
    if (!msg.bcc.isEmpty())
        o["bcc"] = emailListToJsonArray(msg.bcc);
    o["subject"] = msg.subject;
    o["snippet"] = msg.snippet;
    o["date"] = isoTime(msg.dateMs);
    o["date_ms"] = msg.dateMs;
    o["is_read"] = msg.isRead;
    o["is_starred"] = msg.isStarred;
    o["is_draft"] = msg.isDraft;
    o["has_attachments"] = msg.hasAttachments;
    o["size_bytes"] = msg.sizeBytes;

    QJsonArray labels;
    for (const auto &lb : msg.labels) {
        QJsonObject lo;
        lo["id"] = lb.id;
        lo["remote_id"] = lb.remoteId;
        lo["name"] = lb.name;
        lo["full_path"] = lb.fullPath;
        lo["role"] = lb.role;
        labels.append(lo);
    }
    o["labels"] = labels;

    bool truncated = false;
    const QString fmt = format.trimmed().toLower();
    if (fmt == "html") {
        const QString html = !msg.bodyHtml.isEmpty() ? msg.bodyHtml : HtmlSanitizer::plainTextToHtml(msg.bodyText);
        o["body_html"] = truncateBody(html, maxBodyChars, &truncated);
    } else if (fmt == "both") {
        bool t1 = false, t2 = false;
        o["body_text"] = truncateBody(cleanPlainBody(msg), maxBodyChars, &t1);
        o["body_html"] = truncateBody(msg.bodyHtml, maxBodyChars, &t2);
        truncated = t1 || t2;
    } else {
        o["body_text"] = truncateBody(cleanPlainBody(msg), maxBodyChars, &truncated);
    }
    if (truncated)
        o["body_truncated"] = true;

    QJsonArray atts;
    QJsonObject inviteObj;
    for (const auto &att : msg.attachments) {
        QJsonObject ao;
        ao["id"] = att.id;
        ao["filename"] = att.filename;
        ao["mime_type"] = att.mimeType;
        ao["size_bytes"] = att.sizeBytes;
        ao["is_inline"] = att.isInline;
        if (!att.localCachePath.isEmpty())
            ao["local_cache_path"] = att.localCachePath;
        atts.append(ao);

        if (inviteObj.isEmpty()
            && (att.mimeType.contains("text/calendar", Qt::CaseInsensitive)
                || att.mimeType.contains("application/ics", Qt::CaseInsensitive)
                || att.filename.endsWith(".ics", Qt::CaseInsensitive))
            && !att.localCachePath.isEmpty() && QFile::exists(att.localCachePath)) {
            QFile f(att.localCachePath);
            if (f.open(QIODevice::ReadOnly)) {
                const CalendarInviteInfo inv = IcalCodec::parseInvite(f.readAll());
                if (inv.valid) {
                    inviteObj["uid"] = inv.uid;
                    inviteObj["method"] = inv.method;
                    inviteObj["title"] = inv.title;
                    inviteObj["location"] = inv.location;
                    inviteObj["organizer_name"] = inv.organizerName;
                    inviteObj["organizer_email"] = inv.organizerEmail;
                    inviteObj["start"] = isoTime(inv.startMs);
                    inviteObj["end"] = isoTime(inv.endMs);
                    inviteObj["all_day"] = inv.allDay;
                }
            }
        }
    }
    o["attachments"] = atts;
    if (!inviteObj.isEmpty())
        o["calendar_invite"] = inviteObj;
    return o;
}

QJsonObject contactToJson(const ContactRecord &c) {
    QJsonObject o;
    o["id"] = c.id;
    o["account_id"] = c.accountId;
    o["address_book_id"] = c.addressBookId;
    o["display_name"] = c.displayName;
    o["given_name"] = c.givenName;
    o["family_name"] = c.familyName;
    o["primary_email"] = c.primaryEmail();
    o["primary_phone"] = c.primaryPhone();
    QJsonArray emails;
    for (const auto &e : c.emails) {
        QJsonObject eo;
        eo["label"] = e.label;
        eo["value"] = e.value;
        eo["is_primary"] = e.isPrimary;
        emails.append(eo);
    }
    o["emails"] = emails;
    QJsonArray phones;
    for (const auto &p : c.phones) {
        QJsonObject po;
        po["label"] = p.label;
        po["value"] = p.value;
        po["is_primary"] = p.isPrimary;
        phones.append(po);
    }
    o["phones"] = phones;
    o["organization"] = c.organization;
    o["title"] = c.title;
    o["birthday"] = c.birthday;
    o["notes"] = c.notes;
    return o;
}

QJsonObject eventToJson(const CalendarEventRecord &ev) {
    QJsonObject o;
    o["id"] = ev.id;
    o["account_id"] = ev.accountId;
    o["calendar_id"] = ev.calendarId;
    o["uid"] = ev.uid;
    o["title"] = ev.title;
    o["location"] = ev.location;
    o["description"] = ev.description;
    o["start"] = isoTime(ev.startMs);
    o["start_ms"] = ev.startMs;
    o["end"] = isoTime(ev.endMs);
    o["end_ms"] = ev.endMs;
    o["all_day"] = ev.allDay;
    o["timezone"] = ev.timezone;
    o["rrule"] = ev.rrule;
    o["status"] = ev.status;
    o["rsvp_status"] = ev.rsvpStatus;
    o["reminder_minutes"] = ev.reminderMinutes;
    if (!ev.organizerEmail.isEmpty())
        o["organizer"] = emailAddrToJson(EmailAddress{ev.organizerName, ev.organizerEmail});
    QJsonArray attendees;
    for (const auto &a : ev.attendees) {
        QJsonObject ao;
        ao["name"] = a.name;
        ao["email"] = a.email;
        ao["part_stat"] = a.partStat;
        ao["role"] = a.role;
        attendees.append(ao);
    }
    o["attendees"] = attendees;
    return o;
}

QList<EmailAddress> parseRecipientParam(const QJsonValue &val) {
    if (val.isString())
        return MimeCodec::parseAddressList(val.toString());
    if (val.isArray()) {
        QList<EmailAddress> out;
        for (const auto &item : val.toArray()) {
            if (item.isString()) {
                out << MimeCodec::parseAddressList(item.toString());
            } else if (item.isObject()) {
                const QJsonObject obj = item.toObject();
                const QString email = obj.value("email").toString().trimmed();
                if (!email.isEmpty())
                    out << EmailAddress{obj.value("name").toString().trimmed(), email};
            }
        }
        return out;
    }
    return {};
}

QStringList parseStringListParam(const QJsonValue &val) {
    QStringList out;
    if (val.isString()) {
        const QString s = val.toString().trimmed();
        if (!s.isEmpty())
            out << s;
    } else if (val.isArray()) {
        for (const auto &item : val.toArray()) {
            const QString s = item.toString().trimmed();
            if (!s.isEmpty() && !out.contains(s))
                out << s;
        }
    }
    return out;
}

QStringList collectThreadIds(const QJsonObject &args) {
    QStringList ids = parseStringListParam(args.value("thread_ids"));
    const QString single = args.value("thread_id").toString().trimmed();
    if (!single.isEmpty() && !ids.contains(single))
        ids.prepend(single);
    return ids;
}

QString parseAddressesString(const QJsonValue &val) {
    if (val.isString())
        return val.toString().trimmed();
    if (val.isArray()) {
        QStringList parts;
        for (const auto &item : val.toArray()) {
            if (item.isString()) {
                const QString s = item.toString().trimmed();
                if (!s.isEmpty())
                    parts << s;
            } else if (item.isObject()) {
                const QJsonObject obj = item.toObject();
                const QString email = obj.value("email").toString().trimmed();
                const QString name = obj.value("name").toString().trimmed();
                if (!email.isEmpty())
                    parts << EmailAddress{name, email}.formatted();
            }
        }
        return parts.join(", ");
    }
    return {};
}

qint64 parseIsoDateMs(const QString &str, bool endOfDayIfDateOnly) {
    const QString s = str.trimmed();
    if (s.isEmpty())
        return 0;
    const QDate dateOnly = QDate::fromString(s, Qt::ISODate);
    if (dateOnly.isValid() && s.size() <= 10) {
        if (endOfDayIfDateOnly)
            return dateOnly.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch() - 1;
        return dateOnly.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
    }
    const QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (dt.isValid())
        return dt.toMSecsSinceEpoch();
    const QDateTime dt2 = QDateTime::fromString(s, Qt::ISODate);
    if (dt2.isValid())
        return dt2.toMSecsSinceEpoch();
    return 0;
}

bool isDraftMessage(const MessageRecord &msg) {
    if (msg.isDraft)
        return true;
    for (const auto &lb : msg.labels) {
        if (lb.role == "drafts")
            return true;
    }
    return false;
}

QString quoteHtmlReply(const MessageRecord &msg) {
    const QString dateStr = QDateTime::fromMSecsSinceEpoch(msg.dateMs).toString(Qt::RFC2822Date);
    const QString sender = EmailAddress{msg.fromName, msg.fromEmail}.formatted();
    const QString raw = cleanPlainBody(msg);
    QString quotedInner = raw.toHtmlEscaped();
    quotedInner.replace('\n', QStringLiteral("<br>"));
    return QStringLiteral("<p>On %1, %2 wrote:</p><blockquote style=\"margin:8px 0;padding-left:12px;border-left:2px solid #888;\">%3</blockquote>")
        .arg(dateStr.toHtmlEscaped(), sender.toHtmlEscaped(), quotedInner);
}

QString quotePlainReply(const MessageRecord &msg) {
    const QString dateStr = QDateTime::fromMSecsSinceEpoch(msg.dateMs).toString(Qt::RFC2822Date);
    const QString sender = EmailAddress{msg.fromName, msg.fromEmail}.formatted();
    const QString raw = cleanPlainBody(msg);
    QStringList lines = raw.split('\n');
    for (QString &line : lines)
        line.prepend(QStringLiteral("> "));
    return QStringLiteral("\n\nOn %1, %2 wrote:\n%3").arg(dateStr, sender, lines.join('\n'));
}

QString buildBodyHtmlFromInput(const QString &bodyText, const QString &bodyHtml) {
    if (!bodyHtml.trimmed().isEmpty())
        return bodyHtml;
    if (bodyText.isEmpty())
        return {};
    const QString html = HtmlSanitizer::composeTextToHtml(bodyText);
    return html.isEmpty() ? HtmlSanitizer::plainTextToHtml(bodyText) : html;
}

QString buildBodyTextFromInput(const QString &bodyText, const QString &bodyHtml) {
    if (!bodyText.isEmpty())
        return bodyText;
    if (bodyHtml.isEmpty())
        return {};
    return HtmlSanitizer::htmlToPlainText(bodyHtml);
}

QJsonObject makeErrorResult(const QString &msg) {
    QJsonObject o;
    o["ok"] = false;
    o["error"] = msg;
    return o;
}

QJsonObject makeJsonRpcError(const QJsonValue &id, int code, const QString &message) {
    QJsonObject err;
    err["code"] = code;
    err["message"] = message;
    QJsonObject resp;
    resp["jsonrpc"] = QStringLiteral("2.0");
    resp["id"] = id.isUndefined() ? QJsonValue(QJsonValue::Null) : id;
    resp["error"] = err;
    return resp;
}

QJsonObject makeJsonRpcResult(const QJsonValue &id, const QJsonValue &result) {
    QJsonObject resp;
    resp["jsonrpc"] = QStringLiteral("2.0");
    resp["id"] = id;
    resp["result"] = result;
    return resp;
}

QJsonObject makeToolCallResponse(const QJsonObject &payload, bool isError) {
    QJsonObject textContent;
    textContent["type"] = QStringLiteral("text");
    textContent["text"] = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Indented));

    QJsonObject res;
    res["content"] = QJsonArray{textContent};
    res["structuredContent"] = payload;
    if (isError)
        res["isError"] = true;
    return res;
}

QJsonObject propStr(const QString &desc, const QStringList &enumVals = {}) {
    QJsonObject o;
    o["type"] = QStringLiteral("string");
    o["description"] = desc;
    if (!enumVals.isEmpty()) {
        QJsonArray arr;
        for (const QString &e : enumVals)
            arr.append(e);
        o["enum"] = arr;
    }
    return o;
}

QJsonObject propBool(const QString &desc) {
    QJsonObject o;
    o["type"] = QStringLiteral("boolean");
    o["description"] = desc;
    return o;
}

QJsonObject propInt(const QString &desc) {
    QJsonObject o;
    o["type"] = QStringLiteral("integer");
    o["description"] = desc;
    return o;
}

QJsonObject propStrArray(const QString &desc) {
    QJsonObject o;
    o["type"] = QStringLiteral("array");
    o["items"] = QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}};
    o["description"] = desc;
    return o;
}

QJsonObject propRecipients(const QString &desc) {
    QJsonObject o;
    o["description"] = desc + QStringLiteral(" Accepts either a comma-separated string (e.g. \"Alice <a@example.com>, b@example.com\") or an array of email strings.");
    o["oneOf"] = QJsonArray{
        QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}},
        QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}};
    return o;
}

QJsonObject makeToolDef(const QString &name, const QString &description,
                        const QJsonObject &properties, const QStringList &required,
                        bool readOnly, bool destructive, bool idempotent, bool openWorld) {
    QJsonObject schema;
    schema["type"] = QStringLiteral("object");
    schema["properties"] = properties;
    if (!required.isEmpty()) {
        QJsonArray req;
        for (const QString &r : required)
            req.append(r);
        schema["required"] = req;
    }

    QJsonObject annotations;
    annotations["readOnlyHint"] = readOnly;
    annotations["destructiveHint"] = destructive;
    annotations["idempotentHint"] = idempotent;
    annotations["openWorldHint"] = openWorld;

    QJsonObject t;
    t["name"] = name;
    t["description"] = description;
    t["inputSchema"] = schema;
    t["annotations"] = annotations;
    return t;
}

} // namespace

McpServer::McpServer(DbStore *db, SyncEngine *syncEngine, Phase2Manager *phase2,
                     bool demoMode, QObject *parent, ScamShield *scamShield)
    : QObject(parent), m_db(db), m_syncEngine(syncEngine), m_phase2(phase2),
      m_scamShield(scamShield), m_demoMode(demoMode) {}

QJsonArray McpServer::listToolsJson() const {
    QJsonArray tools;

    // 1. Accounts & Mailboxes
    tools.append(makeToolDef(
        QStringLiteral("list_accounts"),
        QStringLiteral("List all configured Mailien email accounts (Fastmail JMAP, Gmail OAuth, Gmail IMAP), their sync status, and sending identities/aliases."),
        QJsonObject{}, {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("list_mailboxes"),
        QStringLiteral("List all mailboxes, system folders, and custom labels across accounts with total/unread counts and unified unread summary."),
        QJsonObject{{QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID to filter mailboxes."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("sync_mail"),
        QStringLiteral("Trigger a live sync from connected email servers (or a specific mailbox/label, and optionally calendars and contacts) and wait for completion."),
        QJsonObject{
            {QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID to sync. Omit to sync all accounts."))},
            {QStringLiteral("mailbox"), propStr(QStringLiteral("Optional mailbox/label name, full path, remote ID, or local ID to fetch older messages from the server."))},
            {QStringLiteral("include_calendar"), propBool(QStringLiteral("Also sync calendars (default false)."))},
            {QStringLiteral("include_contacts"), propBool(QStringLiteral("Also sync contacts (default false)."))},
            {QStringLiteral("wait"), propBool(QStringLiteral("Wait for mail sync to finish before returning (default true)."))},
            {QStringLiteral("timeout_seconds"), propInt(QStringLiteral("Max seconds to wait for sync (default 25, max 60)."))}},
        {}, false, false, true, true));

    // 2. Reading & Searching Email
    tools.append(makeToolDef(
        QStringLiteral("list_threads"),
        QStringLiteral("List email conversation threads from a folder, label, or unified view with optional unread/starred filter and full-text search query."),
        QJsonObject{
            {QStringLiteral("scope"), propStr(QStringLiteral("Scope to list: 'unified:inbox' (default), 'inbox', 'starred', 'sent', 'drafts', 'trash', 'archive', 'all', 'account:<id>', or 'mailbox:<id>'."))},
            {QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID filter."))},
            {QStringLiteral("label"), propStr(QStringLiteral("Optional label or mailbox name, full path, remote ID, or mailbox ID."))},
            {QStringLiteral("filter"), propStr(QStringLiteral("Optional thread filter."), {QStringLiteral("all"), QStringLiteral("unread"), QStringLiteral("starred")})},
            {QStringLiteral("query"), propStr(QStringLiteral("Optional full-text search query."))},
            {QStringLiteral("limit"), propInt(QStringLiteral("Maximum threads to return (default 25, max 200)."))},
            {QStringLiteral("offset"), propInt(QStringLiteral("Pagination offset (default 0)."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("search_emails"),
        QStringLiteral("Search emails across accounts using full-text search and structured filters (sender, recipient, subject, label, date range, attachments, unread/starred)."),
        QJsonObject{
            {QStringLiteral("query"), propStr(QStringLiteral("Full-text query matching subject, sender, recipients, and body."))},
            {QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID to search within."))},
            {QStringLiteral("from"), propStr(QStringLiteral("Filter by sender name or email substring."))},
            {QStringLiteral("to"), propStr(QStringLiteral("Filter by recipient name or email substring."))},
            {QStringLiteral("subject"), propStr(QStringLiteral("Filter by subject substring."))},
            {QStringLiteral("label"), propStr(QStringLiteral("Filter by label/folder name, path, or ID."))},
            {QStringLiteral("has_attachments"), propBool(QStringLiteral("If true, only return threads with attachments."))},
            {QStringLiteral("unread_only"), propBool(QStringLiteral("If true, only return unread threads."))},
            {QStringLiteral("starred_only"), propBool(QStringLiteral("If true, only return starred threads."))},
            {QStringLiteral("include_trash_spam"), propBool(QStringLiteral("Include Trash and Junk/Spam threads (default false)."))},
            {QStringLiteral("after_date"), propStr(QStringLiteral("Only threads with messages on or after ISO date/datetime (e.g. '2026-01-01')."))},
            {QStringLiteral("before_date"), propStr(QStringLiteral("Only threads with messages on or before ISO date/datetime."))},
            {QStringLiteral("limit"), propInt(QStringLiteral("Maximum results (default 25, max 200)."))},
            {QStringLiteral("offset"), propInt(QStringLiteral("Pagination offset (default 0)."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("get_thread"),
        QStringLiteral("Read a full email conversation thread and all of its messages in chronological order. Automatically fetches uncached message bodies from the mail server."),
        QJsonObject{
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Thread ID returned by list_threads or search_emails."))},
            {QStringLiteral("format"), propStr(QStringLiteral("Body format to return (default 'text')."), {QStringLiteral("text"), QStringLiteral("html"), QStringLiteral("both")})},
            {QStringLiteral("fetch_missing_bodies"), propBool(QStringLiteral("Fetch uncached message bodies from server (default true)."))},
            {QStringLiteral("max_body_chars"), propInt(QStringLiteral("Max characters per message body (default 50000; 0 for unlimited)."))},
            {QStringLiteral("mark_as_read"), propBool(QStringLiteral("Mark the thread as read after fetching (default false)."))}},
        {QStringLiteral("thread_id")}, true, false, true, true));

    tools.append(makeToolDef(
        QStringLiteral("get_message"),
        QStringLiteral("Read a single email message by ID, including headers, body, labels, attachments, and calendar invite details if present."),
        QJsonObject{
            {QStringLiteral("message_id"), propStr(QStringLiteral("Message ID from get_thread or list_drafts."))},
            {QStringLiteral("format"), propStr(QStringLiteral("Body format to return (default 'text')."), {QStringLiteral("text"), QStringLiteral("html"), QStringLiteral("both")})},
            {QStringLiteral("fetch_body"), propBool(QStringLiteral("Fetch message body from server if not yet cached (default true)."))},
            {QStringLiteral("max_body_chars"), propInt(QStringLiteral("Max characters for message body (default 50000; 0 for unlimited)."))}},
        {QStringLiteral("message_id")}, true, false, true, true));

    tools.append(makeToolDef(
        QStringLiteral("download_attachment"),
        QStringLiteral("Download an email attachment to a local file path and optionally return text content for small text files."),
        QJsonObject{
            {QStringLiteral("attachment_id"), propStr(QStringLiteral("Attachment ID from get_thread or get_message."))},
            {QStringLiteral("dest_path"), propStr(QStringLiteral("Optional destination file path. Defaults to Mailien's attachment cache directory."))},
            {QStringLiteral("include_text"), propBool(QStringLiteral("If true and the file is UTF-8 text <= 256 KB, include its text_content in the result (default false)."))}},
        {QStringLiteral("attachment_id")}, true, false, true, true));

    // 3. Organizing & Deleting Email
    tools.append(makeToolDef(
        QStringLiteral("update_thread"),
        QStringLiteral("Apply a server-verified organization action to one or more threads: archive, trash, untrash, spam, purge, mark_read, mark_unread, star, unstar, add_label, or remove_label."),
        QJsonObject{
            {QStringLiteral("action"), propStr(QStringLiteral("Action to perform."), {
                QStringLiteral("archive"), QStringLiteral("trash"), QStringLiteral("untrash"),
                QStringLiteral("purge"), QStringLiteral("spam"),
                QStringLiteral("mark_read"), QStringLiteral("mark_unread"),
                QStringLiteral("star"), QStringLiteral("unstar"),
                QStringLiteral("add_label"), QStringLiteral("remove_label")})},
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Single thread ID to modify."))},
            {QStringLiteral("thread_ids"), propStrArray(QStringLiteral("Array of thread IDs for batch operations."))},
            {QStringLiteral("label"), propStr(QStringLiteral("Label/mailbox name, full path, remote ID, or local ID (required for add_label and remove_label)."))}},
        {QStringLiteral("action")}, false, true, false, true));

    tools.append(makeToolDef(
        QStringLiteral("delete_thread"),
        QStringLiteral("Move one or more threads to Trash (default), or permanently delete (purge) them from the mail server when permanent=true and confirm_permanent=true."),
        QJsonObject{
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Single thread ID to delete."))},
            {QStringLiteral("thread_ids"), propStrArray(QStringLiteral("Array of thread IDs to delete."))},
            {QStringLiteral("permanent"), propBool(QStringLiteral("If true, permanently purge instead of moving to Trash (default false)."))},
            {QStringLiteral("confirm_permanent"), propBool(QStringLiteral("Must be true when permanent=true to confirm irreversible deletion."))}},
        {}, false, true, false, true));

    // 4. Composing, Replying, Forwarding & Drafts
    tools.append(makeToolDef(
        QStringLiteral("send_email"),
        QStringLiteral("Compose and immediately send a new email from a configured account/identity."),
        QJsonObject{
            {QStringLiteral("to"), propRecipients(QStringLiteral("Primary recipient(s)."))},
            {QStringLiteral("cc"), propRecipients(QStringLiteral("Optional CC recipient(s)."))},
            {QStringLiteral("bcc"), propRecipients(QStringLiteral("Optional BCC recipient(s)."))},
            {QStringLiteral("subject"), propStr(QStringLiteral("Email subject line."))},
            {QStringLiteral("body_text"), propStr(QStringLiteral("Plain-text email body."))},
            {QStringLiteral("body_html"), propStr(QStringLiteral("Optional HTML email body."))},
            {QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID to send from."))},
            {QStringLiteral("identity_id"), propStr(QStringLiteral("Optional identity/alias ID to send from."))},
            {QStringLiteral("from_email"), propStr(QStringLiteral("Optional sender email address matching a configured identity/alias."))},
            {QStringLiteral("attachments"), propStrArray(QStringLiteral("Optional list of local file paths to attach."))},
            {QStringLiteral("include_signature"), propBool(QStringLiteral("Append the identity's configured signature (default false)."))}},
        {QStringLiteral("subject")}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("reply_to_message"),
        QStringLiteral("Reply or Reply All to a specific message or thread with proper In-Reply-To/References threading headers. Can send immediately or save as a draft (as_draft=true)."),
        QJsonObject{
            {QStringLiteral("message_id"), propStr(QStringLiteral("Message ID to reply to (provide message_id or thread_id)."))},
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Thread ID to reply to (replies to the latest non-draft message)."))},
            {QStringLiteral("body_text"), propStr(QStringLiteral("Plain-text reply body."))},
            {QStringLiteral("body_html"), propStr(QStringLiteral("Optional HTML reply body."))},
            {QStringLiteral("reply_all"), propBool(QStringLiteral("Reply to all recipients in To and Cc (default false)."))},
            {QStringLiteral("to"), propRecipients(QStringLiteral("Optional override for To recipients."))},
            {QStringLiteral("cc"), propRecipients(QStringLiteral("Optional override or additional Cc recipients."))},
            {QStringLiteral("bcc"), propRecipients(QStringLiteral("Optional Bcc recipients."))},
            {QStringLiteral("subject"), propStr(QStringLiteral("Optional subject override (defaults to 'Re: <original subject>')."))},
            {QStringLiteral("identity_id"), propStr(QStringLiteral("Optional identity ID to send from."))},
            {QStringLiteral("from_email"), propStr(QStringLiteral("Optional sender email matching a configured identity."))},
            {QStringLiteral("attachments"), propStrArray(QStringLiteral("Optional list of local file paths to attach."))},
            {QStringLiteral("quote_original"), propBool(QStringLiteral("Include quoted original message below reply (default true)."))},
            {QStringLiteral("include_signature"), propBool(QStringLiteral("Append the identity's signature (default false)."))},
            {QStringLiteral("as_draft"), propBool(QStringLiteral("Save as a draft instead of sending immediately (default false)."))}},
        {}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("forward_message"),
        QStringLiteral("Forward a message or thread to one or more recipients, optionally with an introductory note. Can send immediately or save as a draft (as_draft=true)."),
        QJsonObject{
            {QStringLiteral("message_id"), propStr(QStringLiteral("Message ID to forward (provide message_id or thread_id)."))},
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Thread ID to forward (forwards latest non-draft message)."))},
            {QStringLiteral("to"), propRecipients(QStringLiteral("Recipient(s) to forward to."))},
            {QStringLiteral("cc"), propRecipients(QStringLiteral("Optional CC recipient(s)."))},
            {QStringLiteral("bcc"), propRecipients(QStringLiteral("Optional BCC recipient(s)."))},
            {QStringLiteral("body_text"), propStr(QStringLiteral("Optional plain-text note placed above the forwarded message."))},
            {QStringLiteral("body_html"), propStr(QStringLiteral("Optional HTML note placed above the forwarded message."))},
            {QStringLiteral("subject"), propStr(QStringLiteral("Optional subject override (defaults to 'Fwd: <original subject>')."))},
            {QStringLiteral("identity_id"), propStr(QStringLiteral("Optional identity ID."))},
            {QStringLiteral("from_email"), propStr(QStringLiteral("Optional sender email."))},
            {QStringLiteral("attachments"), propStrArray(QStringLiteral("Optional list of local file paths to attach."))},
            {QStringLiteral("include_signature"), propBool(QStringLiteral("Append the identity's signature (default false)."))},
            {QStringLiteral("as_draft"), propBool(QStringLiteral("Save as a draft instead of sending immediately (default false)."))}},
        {}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("list_drafts"),
        QStringLiteral("List all saved drafts (local and synced remote drafts), optionally filtered by account_id."),
        QJsonObject{{QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID filter."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("save_draft"),
        QStringLiteral("Create a new draft or update an existing draft, syncing it to the remote mail server when supported."),
        QJsonObject{
            {QStringLiteral("draft_id"), propStr(QStringLiteral("Optional existing draft ID to update."))},
            {QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID."))},
            {QStringLiteral("identity_id"), propStr(QStringLiteral("Optional identity ID."))},
            {QStringLiteral("from_email"), propStr(QStringLiteral("Optional sender email."))},
            {QStringLiteral("to"), propRecipients(QStringLiteral("Recipient(s)."))},
            {QStringLiteral("cc"), propRecipients(QStringLiteral("Optional CC recipient(s)."))},
            {QStringLiteral("bcc"), propRecipients(QStringLiteral("Optional BCC recipient(s)."))},
            {QStringLiteral("subject"), propStr(QStringLiteral("Draft subject."))},
            {QStringLiteral("body_text"), propStr(QStringLiteral("Plain-text draft body."))},
            {QStringLiteral("body_html"), propStr(QStringLiteral("Optional HTML draft body."))},
            {QStringLiteral("reply_to_message_id"), propStr(QStringLiteral("Optional RFC Message-ID or Mailien message ID this draft replies to."))},
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Optional Mailien thread ID to attach this draft to."))},
            {QStringLiteral("attachments"), propStrArray(QStringLiteral("Optional list of local file paths to attach."))}},
        {}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("delete_draft"),
        QStringLiteral("Discard and delete a draft locally and on the remote server by draft_id or message_id."),
        QJsonObject{
            {QStringLiteral("draft_id"), propStr(QStringLiteral("Draft ID from list_drafts or save_draft."))},
            {QStringLiteral("message_id"), propStr(QStringLiteral("Draft message ID from get_thread or list_drafts."))}},
        {}, false, true, true, true));

    tools.append(makeToolDef(
        QStringLiteral("send_draft"),
        QStringLiteral("Send an existing saved draft by draft_id or message_id."),
        QJsonObject{
            {QStringLiteral("draft_id"), propStr(QStringLiteral("Draft ID from list_drafts or save_draft."))},
            {QStringLiteral("message_id"), propStr(QStringLiteral("Draft message ID from get_thread or list_drafts."))}},
        {}, false, false, false, true));

    // 5. Calendar & Invites
    tools.append(makeToolDef(
        QStringLiteral("list_calendars"),
        QStringLiteral("List all synchronized calendars (Fastmail CalDAV, Google Calendar) with visibility and read-only status."),
        QJsonObject{{QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID filter."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("list_calendar_events"),
        QStringLiteral("List calendar events (including expanded recurring RRULE occurrences) within a date range."),
        QJsonObject{
            {QStringLiteral("start_date"), propStr(QStringLiteral("Start ISO date (YYYY-MM-DD, defaults to today)."))},
            {QStringLiteral("end_date"), propStr(QStringLiteral("End ISO date (YYYY-MM-DD, defaults to start_date + 7 days)."))},
            {QStringLiteral("calendar_id"), propStr(QStringLiteral("Optional calendar ID filter."))},
            {QStringLiteral("only_visible"), propBool(QStringLiteral("Only include calendars currently marked visible in Mailien (default false)."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("save_calendar_event"),
        QStringLiteral("Create a new calendar event or update an existing event (syncing to CalDAV / Google Calendar)."),
        QJsonObject{
            {QStringLiteral("event_id"), propStr(QStringLiteral("Optional existing event ID to update."))},
            {QStringLiteral("calendar_id"), propStr(QStringLiteral("Optional target calendar ID (defaults to primary writable calendar)."))},
            {QStringLiteral("title"), propStr(QStringLiteral("Event title/summary."))},
            {QStringLiteral("start_date"), propStr(QStringLiteral("Start date in YYYY-MM-DD format."))},
            {QStringLiteral("start_time"), propStr(QStringLiteral("Start time in HH:mm 24-hour format (ignored when all_day=true)."))},
            {QStringLiteral("end_date"), propStr(QStringLiteral("End date in YYYY-MM-DD format (defaults to start_date)."))},
            {QStringLiteral("end_time"), propStr(QStringLiteral("End time in HH:mm 24-hour format (defaults to start_time + 1 hour)."))},
            {QStringLiteral("all_day"), propBool(QStringLiteral("Whether this is an all-day event (default false)."))},
            {QStringLiteral("location"), propStr(QStringLiteral("Optional event location."))},
            {QStringLiteral("description"), propStr(QStringLiteral("Optional event notes/description."))},
            {QStringLiteral("attendees"), propRecipients(QStringLiteral("Optional attendee list."))},
            {QStringLiteral("rrule"), propStr(QStringLiteral("Optional RFC 5545 recurrence rule (e.g. 'FREQ=WEEKLY;BYDAY=MO,WE,FR')."))},
            {QStringLiteral("reminder_minutes"), propInt(QStringLiteral("Minutes before event for reminder (-1 for none, default 15)."))}},
        {QStringLiteral("title"), QStringLiteral("start_date")}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("delete_calendar_event"),
        QStringLiteral("Delete a calendar event locally and on the remote calendar server."),
        QJsonObject{{QStringLiteral("event_id"), propStr(QStringLiteral("Event ID to delete."))}},
        {QStringLiteral("event_id")}, false, true, true, true));

    tools.append(makeToolDef(
        QStringLiteral("rsvp_invite"),
        QStringLiteral("Respond to an inline .ics calendar invitation on an email message (ACCEPTED, TENTATIVE, or DECLINED)."),
        QJsonObject{
            {QStringLiteral("message_id"), propStr(QStringLiteral("Message ID containing the calendar invite."))},
            {QStringLiteral("status"), propStr(QStringLiteral("RSVP status."), {QStringLiteral("ACCEPTED"), QStringLiteral("TENTATIVE"), QStringLiteral("DECLINED")})}},
        {QStringLiteral("message_id"), QStringLiteral("status")}, false, false, true, true));

    // 6. Contacts
    tools.append(makeToolDef(
        QStringLiteral("list_address_books"),
        QStringLiteral("List all synchronized address books (Fastmail CardDAV, Google Contacts) with contact counts."),
        QJsonObject{{QStringLiteral("account_id"), propStr(QStringLiteral("Optional account ID filter."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("search_contacts"),
        QStringLiteral("Search synced contacts and optionally past email correspondents by name, email, phone, or organization."),
        QJsonObject{
            {QStringLiteral("query"), propStr(QStringLiteral("Optional search text (omit to list all contacts)."))},
            {QStringLiteral("address_book_id"), propStr(QStringLiteral("Optional address book ID filter."))},
            {QStringLiteral("include_correspondents"), propBool(QStringLiteral("Also return matching past email correspondents (default true)."))},
            {QStringLiteral("limit"), propInt(QStringLiteral("Maximum results (default 50, max 200)."))}},
        {}, true, false, true, false));

    tools.append(makeToolDef(
        QStringLiteral("save_contact"),
        QStringLiteral("Create a new contact or update an existing contact (syncing to CardDAV / Google Contacts)."),
        QJsonObject{
            {QStringLiteral("contact_id"), propStr(QStringLiteral("Optional existing contact ID to update."))},
            {QStringLiteral("address_book_id"), propStr(QStringLiteral("Optional target address book ID."))},
            {QStringLiteral("display_name"), propStr(QStringLiteral("Full display name."))},
            {QStringLiteral("given_name"), propStr(QStringLiteral("First / given name."))},
            {QStringLiteral("family_name"), propStr(QStringLiteral("Last / family name."))},
            {QStringLiteral("email"), propStr(QStringLiteral("Primary email address."))},
            {QStringLiteral("secondary_email"), propStr(QStringLiteral("Secondary email address."))},
            {QStringLiteral("phone"), propStr(QStringLiteral("Primary phone number."))},
            {QStringLiteral("organization"), propStr(QStringLiteral("Company / organization."))},
            {QStringLiteral("title"), propStr(QStringLiteral("Job title."))},
            {QStringLiteral("birthday"), propStr(QStringLiteral("Birthday (YYYY-MM-DD)."))},
            {QStringLiteral("notes"), propStr(QStringLiteral("Additional notes."))}},
        {}, false, false, false, true));

    tools.append(makeToolDef(
        QStringLiteral("delete_contact"),
        QStringLiteral("Delete a contact locally and on the remote server."),
        QJsonObject{{QStringLiteral("contact_id"), propStr(QStringLiteral("Contact ID to delete."))}},
        {QStringLiteral("contact_id")}, false, true, true, true));

    // 7. Scam Shield
    tools.append(makeToolDef(
        QStringLiteral("check_email_scam"),
        QStringLiteral("Run Mailien Scam Shield (contact impersonation, SPF/DKIM/DMARC header checks, phishing/gift-card heuristics, and optional AI verification) on a thread or message."),
        QJsonObject{
            {QStringLiteral("thread_id"), propStr(QStringLiteral("Thread ID to check (provide thread_id or message_id)."))},
            {QStringLiteral("message_id"), propStr(QStringLiteral("Specific message ID to check."))},
            {QStringLiteral("use_ai"), propBool(QStringLiteral("Force AI verification using Mailien's configured Scam Shield AI provider (default false)."))}},
        {}, true, false, true, true));

    tools.append(makeToolDef(
        QStringLiteral("list_scam_alerts"),
        QStringLiteral("List threads currently flagged as suspicious or likely scam by Mailien Scam Shield."),
        QJsonObject{{QStringLiteral("limit"), propInt(QStringLiteral("Maximum alerts to return (default 50, max 200)."))}},
        {}, true, false, true, false));

    return tools;
}

QJsonArray McpServer::listResourcesJson() const {
    return QJsonArray{
        QJsonObject{
            {QStringLiteral("uri"), QStringLiteral("mailien://accounts")},
            {QStringLiteral("name"), QStringLiteral("Mailien Accounts")},
            {QStringLiteral("description"), QStringLiteral("Configured email accounts and sending identities.")},
            {QStringLiteral("mimeType"), QStringLiteral("application/json")}},
        QJsonObject{
            {QStringLiteral("uri"), QStringLiteral("mailien://mailboxes")},
            {QStringLiteral("name"), QStringLiteral("Mailien Mailboxes")},
            {QStringLiteral("description"), QStringLiteral("All mailboxes, labels, and unread counts.")},
            {QStringLiteral("mimeType"), QStringLiteral("application/json")}},
        QJsonObject{
            {QStringLiteral("uri"), QStringLiteral("mailien://inbox/summary")},
            {QStringLiteral("name"), QStringLiteral("Inbox Summary")},
            {QStringLiteral("description"), QStringLiteral("Unified unread counts and the 20 most recent inbox threads.")},
            {QStringLiteral("mimeType"), QStringLiteral("application/json")}}};
}

QJsonArray McpServer::listResourceTemplatesJson() const {
    return QJsonArray{
        QJsonObject{
            {QStringLiteral("uriTemplate"), QStringLiteral("mailien://thread/{threadId}")},
            {QStringLiteral("name"), QStringLiteral("Email Thread")},
            {QStringLiteral("description"), QStringLiteral("Read a full email conversation thread by ID.")},
            {QStringLiteral("mimeType"), QStringLiteral("application/json")}},
        QJsonObject{
            {QStringLiteral("uriTemplate"), QStringLiteral("mailien://message/{messageId}")},
            {QStringLiteral("name"), QStringLiteral("Email Message")},
            {QStringLiteral("description"), QStringLiteral("Read a single email message by ID.")},
            {QStringLiteral("mimeType"), QStringLiteral("application/json")}}};
}

QJsonArray McpServer::listPromptsJson() const {
    return QJsonArray{
        QJsonObject{
            {QStringLiteral("name"), QStringLiteral("triage_inbox")},
            {QStringLiteral("description"), QStringLiteral("Review unread inbox threads, categorize by urgency, and propose archive/reply/delete actions.")},
            {QStringLiteral("arguments"), QJsonArray{
                QJsonObject{{QStringLiteral("name"), QStringLiteral("account_id")},
                            {QStringLiteral("description"), QStringLiteral("Optional account ID to focus on.")},
                            {QStringLiteral("required"), false}}}}},
        QJsonObject{
            {QStringLiteral("name"), QStringLiteral("draft_reply")},
            {QStringLiteral("description"), QStringLiteral("Read a thread and prepare a thoughtful reply draft for review.")},
            {QStringLiteral("arguments"), QJsonArray{
                QJsonObject{{QStringLiteral("name"), QStringLiteral("thread_id")},
                            {QStringLiteral("description"), QStringLiteral("Thread ID to reply to.")},
                            {QStringLiteral("required"), true}},
                QJsonObject{{QStringLiteral("name"), QStringLiteral("intent")},
                            {QStringLiteral("description"), QStringLiteral("Short instruction on what the reply should say.")},
                            {QStringLiteral("required"), false}}}}},
        QJsonObject{
            {QStringLiteral("name"), QStringLiteral("daily_briefing")},
            {QStringLiteral("description"), QStringLiteral("Summarize today's calendar schedule alongside important unread emails.")},
            {QStringLiteral("arguments"), QJsonArray{}}}};
}

void McpServer::handlePayload(const QByteArray &rawJson,
                              std::function<void(const QByteArray &responseJson)> respond) {
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(rawJson, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || (!doc.isObject() && !doc.isArray())) {
        const QJsonObject err = makeJsonRpcError(QJsonValue::Null, -32700,
                                                 QStringLiteral("Parse error: ") + parseErr.errorString());
        respond(QJsonDocument(err).toJson(QJsonDocument::Compact));
        return;
    }

    if (doc.isObject()) {
        handleSingleRequest(doc.object(), [respond = std::move(respond)](const QJsonObject &resp, bool hasResp) mutable {
            if (!hasResp)
                respond({});
            else
                respond(QJsonDocument(resp).toJson(QJsonDocument::Compact));
        });
        return;
    }

    const QJsonArray batch = doc.array();
    if (batch.isEmpty()) {
        const QJsonObject err = makeJsonRpcError(QJsonValue::Null, -32600, QStringLiteral("Empty JSON-RPC batch."));
        respond(QJsonDocument(err).toJson(QJsonDocument::Compact));
        return;
    }

    struct BatchState {
        int remaining = 0;
        QList<std::pair<bool, QJsonObject>> responses;
        std::function<void(const QByteArray &)> respond;
    };
    auto state = std::make_shared<BatchState>();
    state->remaining = batch.size();
    state->responses.resize(batch.size(), {false, QJsonObject{}});
    state->respond = std::move(respond);

    for (int i = 0; i < batch.size(); ++i) {
        const QJsonValue item = batch.at(i);
        if (!item.isObject()) {
            state->responses[i] = {true, makeJsonRpcError(QJsonValue::Null, -32600, QStringLiteral("Invalid Request in batch."))};
            if (--state->remaining == 0) {
                QJsonArray out;
                for (const auto &entry : state->responses)
                    if (entry.first)
                        out.append(entry.second);
                state->respond(out.isEmpty() ? QByteArray{} : QJsonDocument(out).toJson(QJsonDocument::Compact));
            }
            continue;
        }
        handleSingleRequest(item.toObject(), [state, i](const QJsonObject &resp, bool hasResp) {
            state->responses[i] = {hasResp, resp};
            if (--state->remaining == 0) {
                QJsonArray out;
                for (const auto &entry : state->responses)
                    if (entry.first)
                        out.append(entry.second);
                state->respond(out.isEmpty() ? QByteArray{} : QJsonDocument(out).toJson(QJsonDocument::Compact));
            }
        });
    }
}

void McpServer::handleSingleRequest(const QJsonObject &req,
                                    std::function<void(const QJsonObject &response, bool hasResponse)> cb) {
    const bool hasId = req.contains(QStringLiteral("id"));
    const QJsonValue id = req.value(QStringLiteral("id"));
    const QString jsonrpc = req.value(QStringLiteral("jsonrpc")).toString();
    const QString method = req.value(QStringLiteral("method")).toString();

    if (jsonrpc != QLatin1String("2.0") || method.isEmpty()) {
        if (!hasId) {
            cb({}, false);
            return;
        }
        cb(makeJsonRpcError(id, -32600, QStringLiteral("Invalid Request")), true);
        return;
    }

    // Notifications have no "id" and must not produce a response.
    if (!hasId) {
        cb({}, false);
        return;
    }

    if (!m_policy.enabled && method != QLatin1String("ping")) {
        cb(makeJsonRpcError(id, -32001, QStringLiteral("Mailien MCP server is disabled in Settings.")), true);
        return;
    }

    const QJsonObject params = req.value(QStringLiteral("params")).toObject();

    if (method == QLatin1String("initialize")) {
        const QString clientProto = params.value(QStringLiteral("protocolVersion")).toString();
        QString negotiated = QString::fromLatin1(kDefaultProtocolVersion);
        if (clientProto == QLatin1String("2024-11-05") || clientProto == QLatin1String("2025-03-26"))
            negotiated = clientProto;

        QJsonObject caps;
        caps["tools"] = QJsonObject{{QStringLiteral("listChanged"), false}};
        caps["resources"] = QJsonObject{{QStringLiteral("subscribe"), false}, {QStringLiteral("listChanged"), false}};
        caps["prompts"] = QJsonObject{{QStringLiteral("listChanged"), false}};

        QJsonObject serverInfo;
        serverInfo["name"] = QStringLiteral("mailien");
        serverInfo["version"] = QStringLiteral(MAILIEN_VERSION);

        QJsonObject res;
        res["protocolVersion"] = negotiated;
        res["capabilities"] = caps;
        res["serverInfo"] = serverInfo;
        res["instructions"] = QStringLiteral(
            "Mailien MCP gives full access to the user's configured Fastmail and Gmail accounts, "
            "calendars, and contacts. Use list_accounts and list_mailboxes to discover accounts/labels, "
            "list_threads/search_emails/get_thread/get_message to read mail, update_thread/delete_thread to organize or delete, "
            "and send_email/reply_to_message/forward_message/save_draft/send_draft to compose and reply.");
        cb(makeJsonRpcResult(id, res), true);
        return;
    }

    if (method == QLatin1String("ping")) {
        cb(makeJsonRpcResult(id, QJsonObject{}), true);
        return;
    }

    if (method == QLatin1String("tools/list")) {
        cb(makeJsonRpcResult(id, QJsonObject{{QStringLiteral("tools"), listToolsJson()}}), true);
        return;
    }

    if (method == QLatin1String("tools/call")) {
        const QString toolName = params.value(QStringLiteral("name")).toString().trimmed();
        if (toolName.isEmpty()) {
            cb(makeJsonRpcError(id, -32602, QStringLiteral("Missing required 'name' parameter.")), true);
            return;
        }
        const QJsonObject arguments = params.value(QStringLiteral("arguments")).toObject();
        QPointer<McpServer> self(this);
        dispatchTool(toolName, arguments, [self, id, toolName, cb = std::move(cb)](const QJsonObject &result, bool isError) mutable {
            if (self)
                emit self->toolExecuted(toolName, !isError);
            cb(makeJsonRpcResult(id, makeToolCallResponse(result, isError)), true);
        });
        return;
    }

    if (method == QLatin1String("resources/list")) {
        cb(makeJsonRpcResult(id, QJsonObject{{QStringLiteral("resources"), listResourcesJson()}}), true);
        return;
    }

    if (method == QLatin1String("resources/templates/list")) {
        cb(makeJsonRpcResult(id, QJsonObject{{QStringLiteral("resourceTemplates"), listResourceTemplatesJson()}}), true);
        return;
    }

    if (method == QLatin1String("resources/read")) {
        const QString uri = params.value(QStringLiteral("uri")).toString().trimmed();
        if (uri.isEmpty()) {
            cb(makeJsonRpcError(id, -32602, QStringLiteral("Missing required 'uri' parameter.")), true);
            return;
        }
        dispatchResourceRead(uri, [id, cb = std::move(cb)](const QJsonObject &res, int errCode, const QString &errMsg) mutable {
            if (errCode != 0)
                cb(makeJsonRpcError(id, errCode, errMsg), true);
            else
                cb(makeJsonRpcResult(id, res), true);
        });
        return;
    }

    if (method == QLatin1String("prompts/list")) {
        cb(makeJsonRpcResult(id, QJsonObject{{QStringLiteral("prompts"), listPromptsJson()}}), true);
        return;
    }

    if (method == QLatin1String("prompts/get")) {
        const QString name = params.value(QStringLiteral("name")).toString().trimmed();
        int errCode = 0;
        QString errMsg;
        const QJsonObject res = dispatchPromptGet(name, params.value(QStringLiteral("arguments")).toObject(), &errCode, &errMsg);
        if (errCode != 0)
            cb(makeJsonRpcError(id, errCode, errMsg), true);
        else
            cb(makeJsonRpcResult(id, res), true);
        return;
    }

    cb(makeJsonRpcError(id, -32601, QStringLiteral("Method not found: ") + method), true);
}

void McpServer::dispatchResourceRead(const QString &uri,
                                     std::function<void(const QJsonObject &, int, const QString &)> cb) {
    auto finishJson = [uri, cb = std::move(cb)](const QJsonObject &payload) mutable {
        QJsonObject content;
        content["uri"] = uri;
        content["mimeType"] = QStringLiteral("application/json");
        content["text"] = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Indented));
        cb(QJsonObject{{QStringLiteral("contents"), QJsonArray{content}}}, 0, {});
    };

    if (uri == QLatin1String("mailien://accounts")) {
        toolListAccounts({}, [finishJson = std::move(finishJson)](const QJsonObject &res, bool) mutable {
            finishJson(res);
        });
        return;
    }
    if (uri == QLatin1String("mailien://mailboxes")) {
        toolListMailboxes({}, [finishJson = std::move(finishJson)](const QJsonObject &res, bool) mutable {
            finishJson(res);
        });
        return;
    }
    if (uri == QLatin1String("mailien://inbox/summary")) {
        QJsonObject summary;
        if (m_db) {
            QJsonObject unread;
            unread["inbox"] = m_db->unifiedUnreadCount(QStringLiteral("inbox"));
            unread["starred"] = m_db->unifiedUnreadCount(QStringLiteral("starred"));
            unread["drafts"] = m_db->unifiedUnreadCount(QStringLiteral("drafts"));
            summary["unread"] = unread;
            QJsonArray recent;
            for (const auto &tr : m_db->queryThreads(QStringLiteral("unified:inbox"), QStringLiteral("all"), {}, 20, 0))
                recent.append(threadToJson(tr));
            summary["recent_inbox_threads"] = recent;
        }
        finishJson(summary);
        return;
    }
    if (uri.startsWith(QLatin1String("mailien://thread/"))) {
        const QString threadId = QUrl::fromPercentEncoding(uri.mid(17).toUtf8());
        toolGetThread(QJsonObject{{QStringLiteral("thread_id"), threadId}},
                      [uri, cb = std::move(cb)](const QJsonObject &res, bool isErr) mutable {
                          if (isErr) {
                              cb({}, -32002, res.value(QStringLiteral("error")).toString());
                              return;
                          }
                          QJsonObject content;
                          content["uri"] = uri;
                          content["mimeType"] = QStringLiteral("application/json");
                          content["text"] = QString::fromUtf8(QJsonDocument(res).toJson(QJsonDocument::Indented));
                          cb(QJsonObject{{QStringLiteral("contents"), QJsonArray{content}}}, 0, {});
                      });
        return;
    }
    if (uri.startsWith(QLatin1String("mailien://message/"))) {
        const QString msgId = QUrl::fromPercentEncoding(uri.mid(18).toUtf8());
        toolGetMessage(QJsonObject{{QStringLiteral("message_id"), msgId}},
                       [uri, cb = std::move(cb)](const QJsonObject &res, bool isErr) mutable {
                           if (isErr) {
                               cb({}, -32002, res.value(QStringLiteral("error")).toString());
                               return;
                           }
                           QJsonObject content;
                           content["uri"] = uri;
                           content["mimeType"] = QStringLiteral("application/json");
                           content["text"] = QString::fromUtf8(QJsonDocument(res).toJson(QJsonDocument::Indented));
                           cb(QJsonObject{{QStringLiteral("contents"), QJsonArray{content}}}, 0, {});
                       });
        return;
    }
    cb({}, -32002, QStringLiteral("Resource not found: ") + uri);
}

QJsonObject McpServer::dispatchPromptGet(const QString &name, const QJsonObject &args,
                                         int *errCode, QString *errMsg) const {
    auto msgObj = [](const QString &text) {
        return QJsonObject{
            {QStringLiteral("role"), QStringLiteral("user")},
            {QStringLiteral("content"), QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), text}}}};
    };

    if (name == QLatin1String("triage_inbox")) {
        const QString acc = args.value(QStringLiteral("account_id")).toString().trimmed();
        const QString focus = acc.isEmpty() ? QStringLiteral("all accounts") : (QStringLiteral("account ") + acc);
        return QJsonObject{
            {QStringLiteral("description"), QStringLiteral("Triage unread inbox emails")},
            {QStringLiteral("messages"), QJsonArray{msgObj(
                QStringLiteral("List unread inbox threads across %1 using list_threads(scope='unified:inbox', filter='unread'). "
                               "Group them into Urgent/Action Required, Needs Reply, FYI/Newsletters, and Spam/Deletable. "
                               "Summarize each group concisely and ask before executing destructive actions.").arg(focus))}}};
    }
    if (name == QLatin1String("draft_reply")) {
        const QString tid = args.value(QStringLiteral("thread_id")).toString().trimmed();
        if (tid.isEmpty()) {
            *errCode = -32602;
            *errMsg = QStringLiteral("Missing required prompt argument 'thread_id'.");
            return {};
        }
        const QString intent = args.value(QStringLiteral("intent")).toString().trimmed();
        const QString intentClause = intent.isEmpty()
                                         ? QStringLiteral("Draft an appropriate, clear, concise reply.")
                                         : QStringLiteral("Reply intent: %1").arg(intent);
        return QJsonObject{
            {QStringLiteral("description"), QStringLiteral("Draft a reply to an email thread")},
            {QStringLiteral("messages"), QJsonArray{msgObj(
                QStringLiteral("Read thread '%1' with get_thread, then save a reply draft using reply_to_message(thread_id='%1', as_draft=true). %2")
                    .arg(tid, intentClause))}}};
    }
    if (name == QLatin1String("daily_briefing")) {
        const QString today = QDate::currentDate().toString(Qt::ISODate);
        return QJsonObject{
            {QStringLiteral("description"), QStringLiteral("Daily schedule and unread email briefing")},
            {QStringLiteral("messages"), QJsonArray{msgObj(
                QStringLiteral("Create a concise daily briefing for %1: call list_calendar_events(start_date='%1', end_date='%1') "
                               "and list_threads(scope='unified:inbox', filter='unread', limit=20), then summarize today's meetings "
                               "and top priority unread emails.").arg(today))}}};
    }

    *errCode = -32602;
    *errMsg = QStringLiteral("Unknown prompt: ") + name;
    return {};
}

void McpServer::dispatchTool(const QString &name, const QJsonObject &args,
                             std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_db) {
        cb(makeErrorResult(QStringLiteral("Mailien database is not open.")), true);
        return;
    }

    if (name == QLatin1String("list_accounts")) { toolListAccounts(args, std::move(cb)); return; }
    if (name == QLatin1String("list_mailboxes")) { toolListMailboxes(args, std::move(cb)); return; }
    if (name == QLatin1String("sync_mail")) { toolSyncMail(args, std::move(cb)); return; }
    if (name == QLatin1String("list_threads")) { toolListThreads(args, std::move(cb)); return; }
    if (name == QLatin1String("search_emails")) { toolSearchEmails(args, std::move(cb)); return; }
    if (name == QLatin1String("get_thread")) { toolGetThread(args, std::move(cb)); return; }
    if (name == QLatin1String("get_message")) { toolGetMessage(args, std::move(cb)); return; }
    if (name == QLatin1String("download_attachment")) { toolDownloadAttachment(args, std::move(cb)); return; }
    if (name == QLatin1String("update_thread")) { toolUpdateThread(args, std::move(cb)); return; }
    if (name == QLatin1String("delete_thread")) { toolDeleteThread(args, std::move(cb)); return; }
    if (name == QLatin1String("send_email")) { toolSendEmail(args, std::move(cb)); return; }
    if (name == QLatin1String("reply_to_message")) { toolReplyToMessage(args, std::move(cb)); return; }
    if (name == QLatin1String("forward_message")) { toolForwardMessage(args, std::move(cb)); return; }
    if (name == QLatin1String("list_drafts")) { toolListDrafts(args, std::move(cb)); return; }
    if (name == QLatin1String("save_draft")) { toolSaveDraft(args, std::move(cb)); return; }
    if (name == QLatin1String("delete_draft")) { toolDeleteDraft(args, std::move(cb)); return; }
    if (name == QLatin1String("send_draft")) { toolSendDraft(args, std::move(cb)); return; }
    if (name == QLatin1String("list_calendars")) { toolListCalendars(args, std::move(cb)); return; }
    if (name == QLatin1String("list_calendar_events")) { toolListCalendarEvents(args, std::move(cb)); return; }
    if (name == QLatin1String("save_calendar_event")) { toolSaveCalendarEvent(args, std::move(cb)); return; }
    if (name == QLatin1String("delete_calendar_event")) { toolDeleteCalendarEvent(args, std::move(cb)); return; }
    if (name == QLatin1String("rsvp_invite")) { toolRsvpInvite(args, std::move(cb)); return; }
    if (name == QLatin1String("list_address_books")) { toolListAddressBooks(args, std::move(cb)); return; }
    if (name == QLatin1String("search_contacts")) { toolSearchContacts(args, std::move(cb)); return; }
    if (name == QLatin1String("save_contact")) { toolSaveContact(args, std::move(cb)); return; }
    if (name == QLatin1String("delete_contact")) { toolDeleteContact(args, std::move(cb)); return; }
    if (name == QLatin1String("check_email_scam")) { toolCheckEmailScam(args, std::move(cb)); return; }
    if (name == QLatin1String("list_scam_alerts")) { toolListScamAlerts(args, std::move(cb)); return; }

    cb(makeErrorResult(QStringLiteral("Unknown tool: ") + name), true);
}

bool McpServer::resolveIdentity(const QString &accountId, const QString &identityId,
                                const QString &fromEmail, IdentityRecord *out, QString *errOut) const {
    if (!m_db) {
        if (errOut)
            *errOut = QStringLiteral("Database unavailable.");
        return false;
    }
    const QList<IdentityRecord> all = m_db->allIdentities();
    if (all.isEmpty()) {
        // Fallback to account records if identities haven't been populated yet
        const auto accs = m_db->accounts();
        for (const auto &acc : accs) {
            if (!accountId.isEmpty() && acc.id != accountId)
                continue;
            IdentityRecord id;
            id.id = acc.id + QStringLiteral("::default");
            id.accountId = acc.id;
            id.name = acc.displayName;
            id.email = m_db->accountDisplayEmail(acc);
            id.isDefault = true;
            *out = id;
            return true;
        }
        if (errOut)
            *errOut = QStringLiteral("No sending accounts or identities are configured.");
        return false;
    }

    if (!identityId.trimmed().isEmpty()) {
        for (const auto &id : all) {
            if (id.id == identityId.trimmed()) {
                *out = id;
                return true;
            }
        }
        if (errOut)
            *errOut = QStringLiteral("Identity not found: ") + identityId;
        return false;
    }

    if (!fromEmail.trimmed().isEmpty()) {
        const QString wanted = fromEmail.trimmed();
        for (const auto &id : all) {
            if (id.email.compare(wanted, Qt::CaseInsensitive) == 0
                && (accountId.isEmpty() || id.accountId == accountId)) {
                *out = id;
                return true;
            }
        }
        if (errOut)
            *errOut = QStringLiteral("No configured sending identity matches from_email: ") + wanted;
        return false;
    }

    if (!accountId.trimmed().isEmpty()) {
        const QString acc = accountId.trimmed();
        for (const auto &id : all) {
            if (id.accountId == acc && id.isDefault) {
                *out = id;
                return true;
            }
        }
        for (const auto &id : all) {
            if (id.accountId == acc) {
                *out = id;
                return true;
            }
        }
        if (errOut)
            *errOut = QStringLiteral("No sending identity found for account_id: ") + acc;
        return false;
    }

    for (const auto &id : all) {
        if (id.isDefault) {
            *out = id;
            return true;
        }
    }
    *out = all.first();
    return true;
}

QString McpServer::resolveMailboxRemoteId(const QString &accountId, const QString &labelSpec) const {
    if (!m_db || accountId.isEmpty() || labelSpec.trimmed().isEmpty())
        return {};
    const QString needle = labelSpec.trimmed();
    const auto mbs = m_db->mailboxes(accountId);
    for (const auto &mb : mbs) {
        if (mb.remoteId == needle || mb.id == needle)
            return mb.remoteId;
    }
    for (const auto &mb : mbs) {
        if (mb.fullPath.compare(needle, Qt::CaseInsensitive) == 0
            || mb.name.compare(needle, Qt::CaseInsensitive) == 0
            || (!mb.role.isEmpty() && mb.role.compare(needle, Qt::CaseInsensitive) == 0)) {
            return mb.remoteId;
        }
    }
    return {};
}

QString McpServer::formatSignatureHtml(const IdentityRecord &id) const {
    const QString trimmedSig = id.signatureHtml.trimmed();
    if (trimmedSig.isEmpty())
        return {};
    if (RichTextEditor::looksLikeHtml(trimmedSig))
        return QStringLiteral("<p><br></p><p>-- </p>") + HtmlSanitizer::sanitize(trimmedSig).sanitizedHtml;
    QString esc = trimmedSig.toHtmlEscaped();
    esc.replace("\r\n", "\n");
    esc.replace('\n', QStringLiteral("<br>"));
    return QStringLiteral("<p><br></p><p>-- <br>%1</p>").arg(esc);
}

// ---------- Mail Tools ----------

void McpServer::toolListAccounts(const QJsonObject &, std::function<void(const QJsonObject &, bool)> cb) {
    QJsonArray accountsArr;
    for (const auto &acc : m_db->accounts()) {
        QJsonObject ao;
        ao["id"] = acc.id;
        ao["provider"] = acc.provider;
        ao["display_name"] = acc.displayName;
        ao["email"] = m_db->accountDisplayEmail(acc);
        ao["status"] = acc.status;
        ao["last_sync_at"] = isoTime(acc.lastSyncAt);
        if (!acc.lastError.isEmpty())
            ao["last_error"] = acc.lastError;
        QJsonArray idsArr;
        for (const auto &id : m_db->identities(acc.id)) {
            QJsonObject io;
            io["id"] = id.id;
            io["name"] = id.name;
            io["email"] = id.email;
            if (!id.replyTo.isEmpty())
                io["reply_to"] = id.replyTo;
            io["is_default"] = id.isDefault;
            idsArr.append(io);
        }
        ao["identities"] = idsArr;
        accountsArr.append(ao);
    }

    QJsonObject res;
    res["ok"] = true;
    res["count"] = accountsArr.size();
    res["accounts"] = accountsArr;
    res["policy"] = QJsonObject{
        {QStringLiteral("allow_send"), m_policy.allowSend},
        {QStringLiteral("allow_permanent_delete"), m_policy.allowPermanentDelete}};
    cb(res, false);
}

void McpServer::toolListMailboxes(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString filterAccountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    QJsonArray mailboxesArr;
    for (const auto &acc : m_db->accounts()) {
        if (!filterAccountId.isEmpty() && acc.id != filterAccountId)
            continue;
        for (const auto &mb : m_db->mailboxes(acc.id))
            mailboxesArr.append(mailboxToJson(mb));
    }

    QJsonObject unifiedUnread;
    unifiedUnread["inbox"] = m_db->unifiedUnreadCount(QStringLiteral("inbox"));
    unifiedUnread["starred"] = m_db->unifiedUnreadCount(QStringLiteral("starred"));
    unifiedUnread["sent"] = m_db->unifiedUnreadCount(QStringLiteral("sent"));
    unifiedUnread["drafts"] = m_db->unifiedUnreadCount(QStringLiteral("drafts"));
    unifiedUnread["trash"] = m_db->unifiedUnreadCount(QStringLiteral("trash"));
    unifiedUnread["junk"] = m_db->unifiedUnreadCount(QStringLiteral("junk"));

    QJsonObject res;
    res["ok"] = true;
    res["unified_unread"] = unifiedUnread;
    res["count"] = mailboxesArr.size();
    res["mailboxes"] = mailboxesArr;
    cb(res, false);
}

void McpServer::toolSyncMail(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    const QString mailboxSpec = args.value(QStringLiteral("mailbox")).toString().trimmed();
    const bool includeCalendar = args.value(QStringLiteral("include_calendar")).toBool(false);
    const bool includeContacts = args.value(QStringLiteral("include_contacts")).toBool(false);
    const bool wait = args.value(QStringLiteral("wait")).toBool(true);
    const int timeoutSec = std::clamp(args.value(QStringLiteral("timeout_seconds")).toInt(25), 1, 60);

    if (m_demoMode) {
        QJsonObject res;
        res["ok"] = true;
        res["demo_mode"] = true;
        res["synced"] = true;
        res["unified_inbox_unread"] = m_db->unifiedUnreadCount(QStringLiteral("inbox"));
        cb(res, false);
        return;
    }

    if (!m_syncEngine) {
        cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
        return;
    }

    if (!mailboxSpec.isEmpty()) {
        m_syncEngine->reloadAccounts();
        QString targetAccId = accountId;
        QString targetRemoteId;
        const MailboxRecord direct = m_db->mailbox(mailboxSpec);
        if (!direct.id.isEmpty()) {
            targetAccId = direct.accountId;
            targetRemoteId = direct.remoteId;
        } else if (!targetAccId.isEmpty()) {
            targetRemoteId = resolveMailboxRemoteId(targetAccId, mailboxSpec);
        } else {
            for (const auto &acc : m_db->accounts()) {
                const QString rid = resolveMailboxRemoteId(acc.id, mailboxSpec);
                if (!rid.isEmpty()) {
                    targetAccId = acc.id;
                    targetRemoteId = rid;
                    break;
                }
            }
        }
        if (targetAccId.isEmpty() || targetRemoteId.isEmpty()) {
            cb(makeErrorResult(QStringLiteral("Mailbox/label not found: ") + mailboxSpec), true);
            return;
        }
        m_syncEngine->syncMailboxAsync(targetAccId, targetRemoteId,
                                       [targetAccId, targetRemoteId, mailboxSpec, cb = std::move(cb)](bool ok, const QString &err) mutable {
                                           if (!ok) {
                                               cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Mailbox sync failed.") : err), true);
                                               return;
                                           }
                                           QJsonObject res;
                                           res["ok"] = true;
                                           res["completed"] = true;
                                           res["account_id"] = targetAccId;
                                           res["mailbox"] = mailboxSpec;
                                           res["remote_mailbox_id"] = targetRemoteId;
                                           cb(res, false);
                                       });
        return;
    }

    if (!accountId.isEmpty()) {
        m_syncEngine->reloadAccounts();
        if (!m_syncEngine->provider(accountId)) {
            cb(makeErrorResult(QStringLiteral("Account not found or provider unavailable: ") + accountId), true);
            return;
        }
        m_syncEngine->syncAccount(accountId);
    } else {
        m_syncEngine->syncAll();
    }

    if (includeCalendar && m_phase2)
        m_phase2->syncCalendarsNow();
    if (includeContacts && m_phase2)
        m_phase2->syncContactsNow();

    auto buildStatus = [this, accountId](bool completed) {
        QJsonObject res;
        res["ok"] = true;
        res["completed"] = completed;
        res["is_syncing"] = m_syncEngine ? m_syncEngine->isSyncing() : false;
        res["unified_inbox_unread"] = m_db ? m_db->unifiedUnreadCount(QStringLiteral("inbox")) : 0;
        QJsonArray accs;
        if (m_db) {
            for (const auto &acc : m_db->accounts()) {
                if (!accountId.isEmpty() && acc.id != accountId)
                    continue;
                QJsonObject ao;
                ao["id"] = acc.id;
                ao["email"] = m_db->accountDisplayEmail(acc);
                ao["status"] = acc.status;
                ao["last_sync_at"] = isoTime(acc.lastSyncAt);
                if (!acc.lastError.isEmpty())
                    ao["last_error"] = acc.lastError;
                accs.append(ao);
            }
        }
        res["accounts"] = accs;
        return res;
    };

    if (!wait || !m_syncEngine->isSyncing()) {
        cb(buildStatus(!m_syncEngine->isSyncing()), false);
        return;
    }

    auto done = std::make_shared<bool>(false);
    auto conn = std::make_shared<QMetaObject::Connection>();
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<McpServer> self(this);

    auto finish = [self, done, conn, timer, buildStatus, cb = std::move(cb)](bool completed) mutable {
        if (*done)
            return;
        *done = true;
        QObject::disconnect(*conn);
        timer->stop();
        timer->deleteLater();
        if (!self)
            return;
        cb(buildStatus(completed), false);
    };

    auto finishPtr = std::make_shared<decltype(finish)>(std::move(finish));
    *conn = connect(m_syncEngine, &SyncEngine::syncStateChanged, this, [this, finishPtr]() {
        if (!m_syncEngine || !m_syncEngine->isSyncing())
            (*finishPtr)(true);
    });
    connect(timer, &QTimer::timeout, this, [finishPtr]() { (*finishPtr)(false); });
    timer->start(timeoutSec * 1000);
}

void McpServer::toolListThreads(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    QString scope = args.value(QStringLiteral("scope")).toString(QStringLiteral("unified:inbox")).trimmed();
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    const QString labelSpec = args.value(QStringLiteral("label")).toString().trimmed();
    const QString filter = args.value(QStringLiteral("filter")).toString(QStringLiteral("all")).trimmed().toLower();
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(25), 1, 200);
    const int offset = std::max(0, args.value(QStringLiteral("offset")).toInt(0));

    // Normalize convenient shorthands
    static const QSet<QString> kRoles = {
        QStringLiteral("inbox"), QStringLiteral("starred"), QStringLiteral("sent"),
        QStringLiteral("drafts"), QStringLiteral("trash"), QStringLiteral("archive")};
    if (kRoles.contains(scope.toLower()))
        scope = QStringLiteral("unified:") + scope.toLower();
    else if (scope.compare(QStringLiteral("all"), Qt::CaseInsensitive) == 0)
        scope.clear();

    // If label is specified and matches a single mailbox ID directly, use mailbox:<id>
    QString effectiveScope = scope;
    bool postFilterByAccount = !accountId.isEmpty();
    bool postFilterByLabel = !labelSpec.isEmpty();

    if (!labelSpec.isEmpty()) {
        if (labelSpec.startsWith(QLatin1String("mailbox:"))) {
            effectiveScope = labelSpec;
            postFilterByLabel = false;
        } else {
            const MailboxRecord directMb = m_db->mailbox(labelSpec);
            if (!directMb.id.isEmpty()) {
                effectiveScope = QStringLiteral("mailbox:") + directMb.id;
                postFilterByLabel = false;
            } else if (!accountId.isEmpty()) {
                const QString remoteId = resolveMailboxRemoteId(accountId, labelSpec);
                if (!remoteId.isEmpty()) {
                    const MailboxRecord mb = m_db->mailboxByRemoteId(accountId, remoteId);
                    if (!mb.id.isEmpty()) {
                        effectiveScope = QStringLiteral("mailbox:") + mb.id;
                        postFilterByLabel = false;
                        postFilterByAccount = false;
                    }
                }
            }
        }
    } else if (!accountId.isEmpty() && scope.startsWith(QLatin1String("unified:"))) {
        const QString role = scope.mid(8);
        if (role != QLatin1String("starred") && role != QLatin1String("archive")) {
            const MailboxRecord mb = m_db->mailboxByRole(accountId, role);
            if (!mb.id.isEmpty()) {
                effectiveScope = QStringLiteral("mailbox:") + mb.id;
                postFilterByAccount = false;
            }
        }
    } else if (!accountId.isEmpty() && effectiveScope.isEmpty()) {
        effectiveScope = QStringLiteral("account:") + accountId;
        postFilterByAccount = false;
    }

    const int fetchLimit = (postFilterByAccount || postFilterByLabel) ? 500 : (limit + 1);
    const int fetchOffset = (postFilterByAccount || postFilterByLabel) ? 0 : offset;
    QList<ThreadRecord> threads = m_db->queryThreads(effectiveScope, filter, query, fetchLimit, fetchOffset);

    if (postFilterByAccount || postFilterByLabel) {
        QList<ThreadRecord> filtered;
        for (const auto &tr : threads) {
            if (postFilterByAccount && tr.accountId != accountId)
                continue;
            if (postFilterByLabel) {
                bool matched = false;
                for (const auto &lb : tr.labels) {
                    if (lb.id == labelSpec || lb.remoteId == labelSpec
                        || lb.name.compare(labelSpec, Qt::CaseInsensitive) == 0
                        || lb.fullPath.compare(labelSpec, Qt::CaseInsensitive) == 0
                        || (!lb.role.isEmpty() && lb.role.compare(labelSpec, Qt::CaseInsensitive) == 0)) {
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                    continue;
            }
            filtered << tr;
        }
        const bool hasMore = filtered.size() > offset + limit;
        QJsonArray arr;
        for (int i = offset; i < filtered.size() && arr.size() < limit; ++i)
            arr.append(threadToJson(filtered.at(i)));
        QJsonObject res;
        res["ok"] = true;
        res["scope"] = effectiveScope.isEmpty() ? QStringLiteral("all") : effectiveScope;
        res["count"] = arr.size();
        res["total_matched"] = filtered.size();
        res["has_more"] = hasMore;
        res["threads"] = arr;
        cb(res, false);
        return;
    }

    const bool hasMore = threads.size() > limit;
    if (hasMore)
        threads.resize(limit);
    QJsonArray arr;
    for (const auto &tr : threads)
        arr.append(threadToJson(tr));

    QJsonObject res;
    res["ok"] = true;
    res["scope"] = effectiveScope.isEmpty() ? QStringLiteral("all") : effectiveScope;
    res["count"] = arr.size();
    res["has_more"] = hasMore;
    res["threads"] = arr;
    cb(res, false);
}

void McpServer::toolSearchEmails(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    const QString fromFilter = args.value(QStringLiteral("from")).toString().trimmed();
    const QString toFilter = args.value(QStringLiteral("to")).toString().trimmed();
    const QString subjectFilter = args.value(QStringLiteral("subject")).toString().trimmed();
    const QString labelFilter = args.value(QStringLiteral("label")).toString().trimmed();
    const bool hasAttachments = args.value(QStringLiteral("has_attachments")).toBool(false);
    const bool unreadOnly = args.value(QStringLiteral("unread_only")).toBool(false);
    const bool starredOnly = args.value(QStringLiteral("starred_only")).toBool(false);
    const bool includeTrashSpam = args.value(QStringLiteral("include_trash_spam")).toBool(false);
    const qint64 afterMs = parseIsoDateMs(args.value(QStringLiteral("after_date")).toString(), false);
    const qint64 beforeMs = parseIsoDateMs(args.value(QStringLiteral("before_date")).toString(), true);
    const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(25), 1, 200);
    const int offset = std::max(0, args.value(QStringLiteral("offset")).toInt(0));

    const QString baseScope = accountId.isEmpty() ? QString() : (QStringLiteral("account:") + accountId);
    const QString baseFilter = unreadOnly ? QStringLiteral("unread")
                                          : (starredOnly ? QStringLiteral("starred") : QStringLiteral("all"));
    const QList<ThreadRecord> candidates = m_db->queryThreads(baseScope, baseFilter, query, 500, 0);

    QList<ThreadRecord> matched;
    for (const auto &tr : candidates) {
        if (unreadOnly && tr.unreadCount <= 0)
            continue;
        if (starredOnly && !tr.isStarred)
            continue;
        if (hasAttachments && !tr.hasAttachments)
            continue;
        if (afterMs > 0 && tr.lastMessageAt < afterMs)
            continue;
        if (beforeMs > 0 && tr.lastMessageAt > beforeMs)
            continue;
        if (!subjectFilter.isEmpty() && !tr.subject.contains(subjectFilter, Qt::CaseInsensitive))
            continue;

        if (!includeTrashSpam) {
            bool inTrashOrJunk = false;
            for (const auto &lb : tr.labels) {
                if (lb.role == "trash" || lb.role == "junk") {
                    inTrashOrJunk = true;
                    break;
                }
            }
            if (inTrashOrJunk)
                continue;
        }

        if (!labelFilter.isEmpty()) {
            bool hasLabel = false;
            for (const auto &lb : tr.labels) {
                if (lb.id == labelFilter || lb.remoteId == labelFilter
                    || lb.name.compare(labelFilter, Qt::CaseInsensitive) == 0
                    || lb.fullPath.compare(labelFilter, Qt::CaseInsensitive) == 0
                    || (!lb.role.isEmpty() && lb.role.compare(labelFilter, Qt::CaseInsensitive) == 0)) {
                    hasLabel = true;
                    break;
                }
            }
            if (!hasLabel)
                continue;
        }

        if (!fromFilter.isEmpty() || !toFilter.isEmpty()) {
            const auto msgs = m_db->threadMessages(tr.id);
            bool fromOk = fromFilter.isEmpty();
            bool toOk = toFilter.isEmpty();
            for (const auto &m : msgs) {
                if (!fromOk && (m.fromEmail.contains(fromFilter, Qt::CaseInsensitive)
                                || m.fromName.contains(fromFilter, Qt::CaseInsensitive))) {
                    fromOk = true;
                }
                if (!toOk) {
                    for (const auto &r : m.to + m.cc) {
                        if (r.email.contains(toFilter, Qt::CaseInsensitive)
                            || r.name.contains(toFilter, Qt::CaseInsensitive)) {
                            toOk = true;
                            break;
                        }
                    }
                }
                if (fromOk && toOk)
                    break;
            }
            if (!fromOk || !toOk)
                continue;
        }

        matched << tr;
    }

    const bool hasMore = matched.size() > offset + limit;
    QJsonArray arr;
    for (int i = offset; i < matched.size() && arr.size() < limit; ++i)
        arr.append(threadToJson(matched.at(i)));

    QJsonObject res;
    res["ok"] = true;
    res["count"] = arr.size();
    res["total_matched"] = matched.size();
    res["has_more"] = hasMore;
    res["threads"] = arr;
    cb(res, false);
}

void McpServer::toolGetThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString threadId = args.value(QStringLiteral("thread_id")).toString().trimmed();
    if (threadId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'thread_id'.")), true);
        return;
    }
    const QString format = args.value(QStringLiteral("format")).toString(QStringLiteral("text"));
    const bool fetchMissing = args.value(QStringLiteral("fetch_missing_bodies")).toBool(true);
    const int maxBodyChars = args.value(QStringLiteral("max_body_chars")).toInt(50000);
    const bool markAsRead = args.value(QStringLiteral("mark_as_read")).toBool(false);

    const ThreadRecord tr = m_db->thread(threadId);
    if (tr.id.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Thread not found: ") + threadId), true);
        return;
    }

    const auto msgs = m_db->threadMessages(threadId);
    QStringList missingBodyMsgIds;
    if (fetchMissing && m_syncEngine && !m_demoMode) {
        for (const auto &m : msgs) {
            if (m.bodyText.isEmpty() && m.bodyHtml.isEmpty()
                && !m.remoteId.startsWith(QLatin1String("local_draft_"))) {
                missingBodyMsgIds << m.id;
            }
        }
    }

    auto buildAndReply = [this, threadId, format, maxBodyChars, markAsRead, cb = std::move(cb)]() mutable {
        const ThreadRecord freshTr = m_db->thread(threadId);
        const auto freshMsgs = m_db->threadMessages(threadId);
        if (markAsRead && freshTr.unreadCount > 0 && m_syncEngine)
            m_syncEngine->queueAndExecuteMutation(threadId, QStringLiteral("mark_read"));

        QJsonObject res = threadToJson(freshTr);
        res["ok"] = true;
        QJsonArray msgArr;
        for (const auto &m : freshMsgs)
            msgArr.append(messageToJson(m, format, maxBodyChars));
        res["messages"] = msgArr;
        cb(res, false);
    };

    if (missingBodyMsgIds.isEmpty()) {
        buildAndReply();
        return;
    }

    auto remaining = std::make_shared<int>(missingBodyMsgIds.size());
    auto finishPtr = std::make_shared<decltype(buildAndReply)>(std::move(buildAndReply));
    QPointer<McpServer> self(this);
    for (const QString &mid : missingBodyMsgIds) {
        m_syncEngine->fetchMessageBody(mid, [self, remaining, finishPtr](bool, const QString &) {
            if (--(*remaining) == 0 && self)
                (*finishPtr)();
        });
    }
}

void McpServer::toolGetMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    if (messageId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'message_id'.")), true);
        return;
    }
    const QString format = args.value(QStringLiteral("format")).toString(QStringLiteral("text"));
    const bool fetchBody = args.value(QStringLiteral("fetch_body")).toBool(true);
    const int maxBodyChars = args.value(QStringLiteral("max_body_chars")).toInt(50000);

    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Message not found: ") + messageId), true);
        return;
    }

    auto buildAndReply = [this, messageId, format, maxBodyChars, cb = std::move(cb)]() mutable {
        const MessageRecord fresh = m_db->message(messageId);
        QJsonObject res = messageToJson(fresh, format, maxBodyChars);
        res["ok"] = true;
        cb(res, false);
    };

    if (fetchBody && m_syncEngine && !m_demoMode && msg.bodyText.isEmpty() && msg.bodyHtml.isEmpty()
        && !msg.remoteId.startsWith(QLatin1String("local_draft_"))) {
        QPointer<McpServer> self(this);
        auto finishPtr = std::make_shared<decltype(buildAndReply)>(std::move(buildAndReply));
        m_syncEngine->fetchMessageBody(messageId, [self, finishPtr](bool, const QString &) {
            if (self)
                (*finishPtr)();
        });
        return;
    }
    buildAndReply();
}

void McpServer::toolDownloadAttachment(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString attId = args.value(QStringLiteral("attachment_id")).toString().trimmed();
    if (attId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'attachment_id'.")), true);
        return;
    }
    const bool includeText = args.value(QStringLiteral("include_text")).toBool(false);

    const QString msgId = attId.section(QStringLiteral("::a::"), 0, 0);
    const MessageRecord msg = m_db->message(msgId);
    AttachmentRecord found;
    for (const auto &a : msg.attachments) {
        if (a.id == attId) {
            found = a;
            break;
        }
    }
    if (found.id.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Attachment not found: ") + attId), true);
        return;
    }

    QString destPath = args.value(QStringLiteral("dest_path")).toString().trimmed();
    if (destPath.isEmpty()) {
        const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/attachments";
        QDir().mkpath(cacheDir);
        QString safeName = found.filename.isEmpty() ? QStringLiteral("attachment") : QFileInfo(found.filename).fileName();
        safeName.replace('/', '_');
        destPath = cacheDir + "/" + safeName;
    } else {
        QDir().mkpath(QFileInfo(destPath).absolutePath());
    }

    auto buildReply = [found, destPath, includeText, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to download attachment.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["attachment_id"] = found.id;
        res["filename"] = found.filename;
        res["mime_type"] = found.mimeType;
        res["path"] = destPath;
        QFileInfo fi(destPath);
        res["size_bytes"] = fi.exists() ? fi.size() : found.sizeBytes;
        if (includeText && fi.exists() && fi.size() <= 256 * 1024) {
            QFile f(destPath);
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = f.readAll();
                if (!bytes.contains('\0'))
                    res["text_content"] = QString::fromUtf8(bytes);
            }
        }
        cb(res, false);
    };

    if (!found.localCachePath.isEmpty() && QFile::exists(found.localCachePath)
        && found.localCachePath == destPath) {
        buildReply(true, {});
        return;
    }

    if (!m_syncEngine) {
        cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
        return;
    }
    m_syncEngine->downloadAttachment(attId, destPath, std::move(buildReply));
}

void McpServer::toolUpdateThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();
    static const QSet<QString> kValidActions = {
        QStringLiteral("archive"), QStringLiteral("trash"), QStringLiteral("untrash"),
        QStringLiteral("purge"), QStringLiteral("spam"),
        QStringLiteral("mark_read"), QStringLiteral("mark_unread"),
        QStringLiteral("star"), QStringLiteral("unstar"),
        QStringLiteral("add_label"), QStringLiteral("remove_label")};
    if (!kValidActions.contains(action)) {
        cb(makeErrorResult(QStringLiteral("Invalid action: ") + action), true);
        return;
    }

    if (action == QLatin1String("purge") && !m_policy.allowPermanentDelete) {
        cb(makeErrorResult(QStringLiteral("Permanent deletion (purge) is disabled in Mailien MCP Settings.")), true);
        return;
    }

    const QStringList threadIds = collectThreadIds(args);
    if (threadIds.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide 'thread_id' or 'thread_ids'.")), true);
        return;
    }

    const QString labelSpec = args.value(QStringLiteral("label")).toString().trimmed();
    const bool needsLabel = (action == QLatin1String("add_label") || action == QLatin1String("remove_label"));
    if (needsLabel && labelSpec.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Action '%1' requires a 'label' parameter.").arg(action)), true);
        return;
    }

    if (!m_syncEngine) {
        cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
        return;
    }

    struct BatchCtx {
        int remaining = 0;
        int succeeded = 0;
        int failed = 0;
        QList<QJsonObject> results;
        QString action;
        std::function<void(const QJsonObject &, bool)> cb;
    };
    auto ctx = std::make_shared<BatchCtx>();
    ctx->remaining = threadIds.size();
    ctx->results.resize(threadIds.size());
    ctx->action = action;
    ctx->cb = std::move(cb);

    auto completeOne = [ctx](int idx, const QString &tid, bool ok, const QString &status, const QString &error) {
        QJsonObject item;
        item["thread_id"] = tid;
        item["ok"] = ok;
        item["status"] = status;
        if (!error.isEmpty())
            item["error"] = error;
        ctx->results[idx] = item;
        if (ok)
            ++ctx->succeeded;
        else
            ++ctx->failed;

        if (--ctx->remaining == 0) {
            QJsonArray arr;
            for (const auto &r : ctx->results)
                arr.append(r);
            QJsonObject res;
            res["ok"] = ctx->failed == 0;
            res["action"] = ctx->action;
            res["succeeded"] = ctx->succeeded;
            res["failed"] = ctx->failed;
            res["results"] = arr;
            ctx->cb(res, ctx->failed > 0 && ctx->succeeded == 0);
        }
    };

    for (int i = 0; i < threadIds.size(); ++i) {
        const QString tid = threadIds.at(i);
        const ThreadRecord tr = m_db->thread(tid);
        if (tr.id.isEmpty()) {
            completeOne(i, tid, false, QStringLiteral("not_found"), QStringLiteral("Thread not found."));
            continue;
        }
        QString resolvedLabelRemoteId;
        if (needsLabel) {
            resolvedLabelRemoteId = resolveMailboxRemoteId(tr.accountId, labelSpec);
            if (resolvedLabelRemoteId.isEmpty()) {
                completeOne(i, tid, false, QStringLiteral("invalid_label"),
                            QStringLiteral("Label not found for account %1: %2").arg(tr.accountId, labelSpec));
                continue;
            }
        }
        m_syncEngine->executeMutationAsync(tid, action, resolvedLabelRemoteId,
                                           [completeOne, i, tid](bool ok, const QString &status, const QString &err) {
                                               completeOne(i, tid, ok, status, err);
                                           });
    }
}

void McpServer::toolDeleteThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const bool permanent = args.value(QStringLiteral("permanent")).toBool(false);
    if (permanent) {
        if (!m_policy.allowPermanentDelete) {
            cb(makeErrorResult(QStringLiteral("Permanent deletion is disabled in Mailien MCP Settings.")), true);
            return;
        }
        if (!args.value(QStringLiteral("confirm_permanent")).toBool(false)) {
            cb(makeErrorResult(QStringLiteral("Permanent deletion requires confirm_permanent=true.")), true);
            return;
        }
    }
    QJsonObject forwarded = args;
    forwarded[QStringLiteral("action")] = permanent ? QStringLiteral("purge") : QStringLiteral("trash");
    toolUpdateThread(forwarded, std::move(cb));
}

void McpServer::toolSendEmail(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_policy.allowSend) {
        cb(makeErrorResult(QStringLiteral("Sending email is disabled in Mailien MCP Settings. You can still save drafts via save_draft.")), true);
        return;
    }

    const QList<EmailAddress> toAddrs = parseRecipientParam(args.value(QStringLiteral("to")));
    const QList<EmailAddress> ccAddrs = parseRecipientParam(args.value(QStringLiteral("cc")));
    const QList<EmailAddress> bccAddrs = parseRecipientParam(args.value(QStringLiteral("bcc")));
    if (toAddrs.isEmpty() && ccAddrs.isEmpty() && bccAddrs.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("At least one recipient (to, cc, or bcc) is required.")), true);
        return;
    }

    IdentityRecord identity;
    QString idErr;
    if (!resolveIdentity(args.value(QStringLiteral("account_id")).toString(),
                         args.value(QStringLiteral("identity_id")).toString(),
                         args.value(QStringLiteral("from_email")).toString(),
                         &identity, &idErr)) {
        cb(makeErrorResult(idErr), true);
        return;
    }

    const QStringList attachments = parseStringListParam(args.value(QStringLiteral("attachments")));
    for (const QString &p : attachments) {
        if (!QFile::exists(p)) {
            cb(makeErrorResult(QStringLiteral("Attachment file not found: ") + p), true);
            return;
        }
    }

    QString bodyText = args.value(QStringLiteral("body_text")).toString();
    QString bodyHtml = args.value(QStringLiteral("body_html")).toString();
    if (args.value(QStringLiteral("include_signature")).toBool(false)) {
        const QString sigHtml = formatSignatureHtml(identity);
        if (!sigHtml.isEmpty()) {
            bodyHtml = buildBodyHtmlFromInput(bodyText, bodyHtml) + sigHtml;
            bodyText = buildBodyTextFromInput(bodyText, bodyHtml);
        }
    }

    DraftRecord draft;
    draft.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    draft.accountId = identity.accountId;
    draft.identityId = identity.id;
    draft.to = toAddrs;
    draft.cc = ccAddrs;
    draft.bcc = bccAddrs;
    draft.subject = args.value(QStringLiteral("subject")).toString();
    draft.bodyHtml = buildBodyHtmlFromInput(bodyText, bodyHtml);
    draft.bodyText = buildBodyTextFromInput(bodyText, bodyHtml);
    draft.attachmentPaths = attachments;
    draft.updatedAt = QDateTime::currentMSecsSinceEpoch();

    if (!m_syncEngine) {
        cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
        return;
    }

    m_syncEngine->sendDraft(draft, identity, [draft, identity, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to send email.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["sent"] = true;
        res["account_id"] = identity.accountId;
        res["from"] = emailAddrToJson(EmailAddress{identity.name, identity.email});
        res["to"] = emailListToJsonArray(draft.to);
        res["cc"] = emailListToJsonArray(draft.cc);
        res["bcc"] = emailListToJsonArray(draft.bcc);
        res["subject"] = draft.subject;
        cb(res, false);
    });
}

void McpServer::toolReplyToMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const bool asDraft = args.value(QStringLiteral("as_draft")).toBool(false);
    if (!asDraft && !m_policy.allowSend) {
        cb(makeErrorResult(QStringLiteral("Sending email is disabled in Mailien MCP Settings. Pass as_draft=true to save a reply draft instead.")), true);
        return;
    }

    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    const QString threadId = args.value(QStringLiteral("thread_id")).toString().trimmed();
    if (messageId.isEmpty() && threadId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide either 'message_id' or 'thread_id'.")), true);
        return;
    }

    MessageRecord orig;
    if (!messageId.isEmpty()) {
        orig = m_db->message(messageId);
    } else {
        const auto msgs = m_db->threadMessages(threadId);
        for (int i = msgs.size() - 1; i >= 0; --i) {
            if (!isDraftMessage(msgs.at(i))) {
                orig = msgs.at(i);
                break;
            }
        }
        if (orig.id.isEmpty() && !msgs.isEmpty())
            orig = msgs.last();
    }

    if (orig.id.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Target message or thread not found.")), true);
        return;
    }

    IdentityRecord identity;
    QString idErr;
    if (!resolveIdentity(orig.accountId,
                         args.value(QStringLiteral("identity_id")).toString(),
                         args.value(QStringLiteral("from_email")).toString(),
                         &identity, &idErr)) {
        cb(makeErrorResult(idErr), true);
        return;
    }

    const QStringList attachments = parseStringListParam(args.value(QStringLiteral("attachments")));
    for (const QString &p : attachments) {
        if (!QFile::exists(p)) {
            cb(makeErrorResult(QStringLiteral("Attachment file not found: ") + p), true);
            return;
        }
    }

    const bool replyAll = args.value(QStringLiteral("reply_all")).toBool(false);
    QList<EmailAddress> toAddrs = parseRecipientParam(args.value(QStringLiteral("to")));
    if (toAddrs.isEmpty() && !orig.fromEmail.isEmpty())
        toAddrs << EmailAddress{orig.fromName, orig.fromEmail};

    QList<EmailAddress> ccAddrs = parseRecipientParam(args.value(QStringLiteral("cc")));
    if (replyAll) {
        QSet<QString> seen;
        seen.insert(identity.email.toLower());
        for (const auto &a : toAddrs)
            seen.insert(a.email.toLower());
        for (const auto &a : ccAddrs)
            seen.insert(a.email.toLower());
        for (const auto &a : orig.to + orig.cc) {
            const QString lower = a.email.trimmed().toLower();
            if (!lower.isEmpty() && !seen.contains(lower)) {
                seen.insert(lower);
                ccAddrs << a;
            }
        }
    }
    const QList<EmailAddress> bccAddrs = parseRecipientParam(args.value(QStringLiteral("bcc")));

    if (!asDraft && toAddrs.isEmpty() && ccAddrs.isEmpty() && bccAddrs.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Could not determine reply recipient.")), true);
        return;
    }

    QString subject = args.value(QStringLiteral("subject")).toString().trimmed();
    if (subject.isEmpty()) {
        subject = orig.subject;
        if (!subject.startsWith(QLatin1String("Re:"), Qt::CaseInsensitive))
            subject = QStringLiteral("Re: ") + subject;
    }

    const bool quoteOrig = args.value(QStringLiteral("quote_original")).toBool(true);
    const bool includeSig = args.value(QStringLiteral("include_signature")).toBool(false);
    const QString userText = args.value(QStringLiteral("body_text")).toString();
    const QString userHtml = args.value(QStringLiteral("body_html")).toString();

    auto finalizeReply = [this, origId = orig.id, identity, toAddrs, ccAddrs, bccAddrs, subject,
                          attachments, quoteOrig, includeSig, userText, userHtml, asDraft,
                          cb = std::move(cb)]() mutable {
        const MessageRecord freshOrig = m_db->message(origId);
        QString html = buildBodyHtmlFromInput(userText, userHtml);
        QString text = buildBodyTextFromInput(userText, userHtml);

        if (includeSig) {
            const QString sigHtml = formatSignatureHtml(identity);
            if (!sigHtml.isEmpty()) {
                html += sigHtml;
                text += QStringLiteral("\n\n-- \n") + HtmlSanitizer::htmlToPlainText(sigHtml).trimmed();
            }
        }
        if (quoteOrig) {
            html += quoteHtmlReply(freshOrig);
            text += quotePlainReply(freshOrig);
        }

        DraftRecord draft;
        draft.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        draft.accountId = identity.accountId;
        draft.identityId = identity.id;
        draft.replyToMessageId = freshOrig.rfcMessageId;
        draft.threadRemoteId = freshOrig.remoteThreadId;
        draft.to = toAddrs;
        draft.cc = ccAddrs;
        draft.bcc = bccAddrs;
        draft.subject = subject;
        draft.bodyHtml = html;
        draft.bodyText = text;
        draft.attachmentPaths = attachments;
        draft.updatedAt = QDateTime::currentMSecsSinceEpoch();

        if (!m_syncEngine) {
            cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
            return;
        }

        if (asDraft) {
            const QString localRid = QStringLiteral("local_draft_") + draft.id;
            m_db->saveDraft(draft);
            MessageRecord localMsg;
            localMsg.accountId = draft.accountId;
            localMsg.remoteId = localRid;
            localMsg.remoteThreadId = !draft.threadRemoteId.isEmpty() ? draft.threadRemoteId : localRid;
            localMsg.inReplyTo = draft.replyToMessageId;
            localMsg.fromName = identity.name;
            localMsg.fromEmail = identity.email;
            localMsg.to = draft.to;
            localMsg.cc = draft.cc;
            localMsg.bcc = draft.bcc;
            localMsg.subject = draft.subject;
            localMsg.bodyText = draft.bodyText;
            localMsg.bodyHtml = draft.bodyHtml;
            localMsg.snippet = MimeCodec::snippetFromBody(draft.bodyText, draft.bodyHtml);
            localMsg.dateMs = draft.updatedAt;
            localMsg.isRead = true;
            localMsg.isDraft = true;
            localMsg.hasAttachments = !draft.attachmentPaths.isEmpty();
            const MailboxRecord draftsMb = m_db->mailboxByRole(draft.accountId, QStringLiteral("drafts"));
            if (!draftsMb.remoteId.isEmpty())
                localMsg.remoteMailboxIds = {draftsMb.remoteId};
            m_db->upsertMessagesBatch(draft.accountId, {localMsg}, draft.accountId.startsWith("demo_"));

            m_syncEngine->saveDraft(draft, identity, localRid,
                                    [draft, identity, cb = std::move(cb)](
                                        bool ok, const QString &savedRemoteId, const QString &savedRemoteThreadId,
                                        const QString &err) mutable {
                                        QJsonObject res;
                                        res["ok"] = true;
                                        res["saved_as_draft"] = true;
                                        res["draft_id"] = draft.id;
                                        res["account_id"] = identity.accountId;
                                        res["remote_synced"] = ok;
                                        if (!savedRemoteId.isEmpty())
                                            res["remote_draft_id"] = savedRemoteId;
                                        if (!savedRemoteThreadId.isEmpty())
                                            res["thread_id"] = QString("%1::t::%2").arg(identity.accountId, savedRemoteThreadId);
                                        if (!ok && !err.isEmpty())
                                            res["remote_sync_note"] = err;
                                        res["to"] = emailListToJsonArray(draft.to);
                                        res["cc"] = emailListToJsonArray(draft.cc);
                                        res["subject"] = draft.subject;
                                        cb(res, false);
                                    });
            return;
        }

        m_syncEngine->sendDraft(draft, identity, [draft, identity, freshOrig, cb = std::move(cb)](bool ok, const QString &err) mutable {
            if (!ok) {
                cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to send reply.") : err), true);
                return;
            }
            QJsonObject res;
            res["ok"] = true;
            res["sent"] = true;
            res["in_reply_to_message_id"] = freshOrig.id;
            res["thread_id"] = freshOrig.threadId;
            res["account_id"] = identity.accountId;
            res["from"] = emailAddrToJson(EmailAddress{identity.name, identity.email});
            res["to"] = emailListToJsonArray(draft.to);
            res["cc"] = emailListToJsonArray(draft.cc);
            res["subject"] = draft.subject;
            cb(res, false);
        });
    };

    if (quoteOrig && m_syncEngine && !m_demoMode && orig.bodyText.isEmpty() && orig.bodyHtml.isEmpty()
        && !orig.remoteId.startsWith(QLatin1String("local_draft_"))) {
        QPointer<McpServer> self(this);
        auto finPtr = std::make_shared<decltype(finalizeReply)>(std::move(finalizeReply));
        m_syncEngine->fetchMessageBody(orig.id, [self, finPtr](bool, const QString &) {
            if (self)
                (*finPtr)();
        });
        return;
    }
    finalizeReply();
}

void McpServer::toolForwardMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const bool asDraft = args.value(QStringLiteral("as_draft")).toBool(false);
    if (!asDraft && !m_policy.allowSend) {
        cb(makeErrorResult(QStringLiteral("Sending email is disabled in Mailien MCP Settings. Pass as_draft=true to save a draft instead.")), true);
        return;
    }

    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    const QString threadId = args.value(QStringLiteral("thread_id")).toString().trimmed();
    if (messageId.isEmpty() && threadId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide either 'message_id' or 'thread_id'.")), true);
        return;
    }

    MessageRecord orig;
    if (!messageId.isEmpty()) {
        orig = m_db->message(messageId);
    } else {
        const auto msgs = m_db->threadMessages(threadId);
        for (int i = msgs.size() - 1; i >= 0; --i) {
            if (!isDraftMessage(msgs.at(i))) {
                orig = msgs.at(i);
                break;
            }
        }
        if (orig.id.isEmpty() && !msgs.isEmpty())
            orig = msgs.last();
    }
    if (orig.id.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Target message or thread not found.")), true);
        return;
    }

    const QList<EmailAddress> toAddrs = parseRecipientParam(args.value(QStringLiteral("to")));
    const QList<EmailAddress> ccAddrs = parseRecipientParam(args.value(QStringLiteral("cc")));
    const QList<EmailAddress> bccAddrs = parseRecipientParam(args.value(QStringLiteral("bcc")));
    if (!asDraft && toAddrs.isEmpty() && ccAddrs.isEmpty() && bccAddrs.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide at least one recipient ('to', 'cc', or 'bcc') to forward.")), true);
        return;
    }

    IdentityRecord identity;
    QString idErr;
    if (!resolveIdentity(orig.accountId,
                         args.value(QStringLiteral("identity_id")).toString(),
                         args.value(QStringLiteral("from_email")).toString(),
                         &identity, &idErr)) {
        cb(makeErrorResult(idErr), true);
        return;
    }

    const QStringList attachments = parseStringListParam(args.value(QStringLiteral("attachments")));
    for (const QString &p : attachments) {
        if (!QFile::exists(p)) {
            cb(makeErrorResult(QStringLiteral("Attachment file not found: ") + p), true);
            return;
        }
    }

    QString subject = args.value(QStringLiteral("subject")).toString().trimmed();
    if (subject.isEmpty()) {
        subject = orig.subject;
        if (!subject.startsWith(QLatin1String("Fwd:"), Qt::CaseInsensitive))
            subject = QStringLiteral("Fwd: ") + subject;
    }

    const bool includeSig = args.value(QStringLiteral("include_signature")).toBool(false);
    const QString userText = args.value(QStringLiteral("body_text")).toString();
    const QString userHtml = args.value(QStringLiteral("body_html")).toString();

    auto finalizeFwd = [this, origId = orig.id, identity, toAddrs, ccAddrs, bccAddrs, subject,
                        attachments, includeSig, userText, userHtml, asDraft,
                        cb = std::move(cb)]() mutable {
        const MessageRecord freshOrig = m_db->message(origId);
        const QString origPlain = cleanPlainBody(freshOrig);
        const QString origFrom = EmailAddress{freshOrig.fromName, freshOrig.fromEmail}.formatted();
        const QString origDate = QDateTime::fromMSecsSinceEpoch(freshOrig.dateMs).toString(Qt::RFC2822Date);

        QString fwdHtmlBody = origPlain.toHtmlEscaped();
        fwdHtmlBody.replace('\n', QStringLiteral("<br>"));
        const QString fwdBlockHtml = QStringLiteral(
            "<p>---------- Forwarded message ----------<br>From: %1<br>Date: %2<br>Subject: %3</p><p>%4</p>")
            .arg(origFrom.toHtmlEscaped(), origDate.toHtmlEscaped(), freshOrig.subject.toHtmlEscaped(), fwdHtmlBody);
        const QString fwdBlockText = QStringLiteral(
            "\n\n---------- Forwarded message ----------\nFrom: %1\nDate: %2\nSubject: %3\n\n%4")
            .arg(origFrom, origDate, freshOrig.subject, origPlain);

        QString html = buildBodyHtmlFromInput(userText, userHtml);
        QString text = buildBodyTextFromInput(userText, userHtml);
        if (includeSig) {
            const QString sigHtml = formatSignatureHtml(identity);
            if (!sigHtml.isEmpty()) {
                html += sigHtml;
                text += QStringLiteral("\n\n-- \n") + HtmlSanitizer::htmlToPlainText(sigHtml).trimmed();
            }
        }
        html += fwdBlockHtml;
        text += fwdBlockText;

        DraftRecord draft;
        draft.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        draft.accountId = identity.accountId;
        draft.identityId = identity.id;
        draft.to = toAddrs;
        draft.cc = ccAddrs;
        draft.bcc = bccAddrs;
        draft.subject = subject;
        draft.bodyHtml = html;
        draft.bodyText = text;
        draft.attachmentPaths = attachments;
        draft.updatedAt = QDateTime::currentMSecsSinceEpoch();

        if (!m_syncEngine) {
            cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
            return;
        }

        if (asDraft) {
            const QString localRid = QStringLiteral("local_draft_") + draft.id;
            m_db->saveDraft(draft);
            MessageRecord localMsg;
            localMsg.accountId = draft.accountId;
            localMsg.remoteId = localRid;
            localMsg.remoteThreadId = localRid;
            localMsg.fromName = identity.name;
            localMsg.fromEmail = identity.email;
            localMsg.to = draft.to;
            localMsg.cc = draft.cc;
            localMsg.bcc = draft.bcc;
            localMsg.subject = draft.subject;
            localMsg.bodyText = draft.bodyText;
            localMsg.bodyHtml = draft.bodyHtml;
            localMsg.snippet = MimeCodec::snippetFromBody(draft.bodyText, draft.bodyHtml);
            localMsg.dateMs = draft.updatedAt;
            localMsg.isRead = true;
            localMsg.isDraft = true;
            localMsg.hasAttachments = !draft.attachmentPaths.isEmpty();
            const MailboxRecord draftsMb = m_db->mailboxByRole(draft.accountId, QStringLiteral("drafts"));
            if (!draftsMb.remoteId.isEmpty())
                localMsg.remoteMailboxIds = {draftsMb.remoteId};
            m_db->upsertMessagesBatch(draft.accountId, {localMsg}, draft.accountId.startsWith("demo_"));

            m_syncEngine->saveDraft(draft, identity, localRid,
                                    [draft, identity, cb = std::move(cb)](
                                        bool ok, const QString &savedRemoteId, const QString &,
                                        const QString &err) mutable {
                                        QJsonObject res;
                                        res["ok"] = true;
                                        res["saved_as_draft"] = true;
                                        res["draft_id"] = draft.id;
                                        res["account_id"] = identity.accountId;
                                        res["remote_synced"] = ok;
                                        if (!savedRemoteId.isEmpty())
                                            res["remote_draft_id"] = savedRemoteId;
                                        if (!ok && !err.isEmpty())
                                            res["remote_sync_note"] = err;
                                        res["to"] = emailListToJsonArray(draft.to);
                                        res["subject"] = draft.subject;
                                        cb(res, false);
                                    });
            return;
        }

        m_syncEngine->sendDraft(draft, identity, [draft, identity, freshOrig, cb = std::move(cb)](bool ok, const QString &err) mutable {
            if (!ok) {
                cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to forward email.") : err), true);
                return;
            }
            QJsonObject res;
            res["ok"] = true;
            res["sent"] = true;
            res["forwarded_message_id"] = freshOrig.id;
            res["account_id"] = identity.accountId;
            res["from"] = emailAddrToJson(EmailAddress{identity.name, identity.email});
            res["to"] = emailListToJsonArray(draft.to);
            res["cc"] = emailListToJsonArray(draft.cc);
            res["subject"] = draft.subject;
            cb(res, false);
        });
    };

    if (m_syncEngine && !m_demoMode && orig.bodyText.isEmpty() && orig.bodyHtml.isEmpty()
        && !orig.remoteId.startsWith(QLatin1String("local_draft_"))) {
        QPointer<McpServer> self(this);
        auto finPtr = std::make_shared<decltype(finalizeFwd)>(std::move(finalizeFwd));
        m_syncEngine->fetchMessageBody(orig.id, [self, finPtr](bool, const QString &) {
            if (self)
                (*finPtr)();
        });
        return;
    }
    finalizeFwd();
}

void McpServer::toolListDrafts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    QJsonArray out;
    QSet<QString> seenRemoteIds;

    for (const auto &d : m_db->drafts(accountId)) {
        QJsonObject o;
        o["draft_id"] = d.id;
        o["account_id"] = d.accountId;
        o["remote_draft_id"] = d.remoteDraftId;
        o["identity_id"] = d.identityId;
        o["reply_to_message_id"] = d.replyToMessageId;
        o["thread_remote_id"] = d.threadRemoteId;
        o["to"] = emailListToJsonArray(d.to);
        o["cc"] = emailListToJsonArray(d.cc);
        o["bcc"] = emailListToJsonArray(d.bcc);
        o["subject"] = d.subject;
        o["snippet"] = MimeCodec::snippetFromBody(d.bodyText, d.bodyHtml);
        o["body_text"] = d.bodyText;
        o["updated_at"] = isoTime(d.updatedAt);
        QJsonArray attArr;
        for (const QString &p : d.attachmentPaths)
            attArr.append(p);
        o["attachments"] = attArr;
        if (!d.remoteDraftId.isEmpty())
            seenRemoteIds.insert(d.accountId + "::" + d.remoteDraftId);
        seenRemoteIds.insert(d.accountId + "::local_draft_" + d.id);
        out.append(o);
    }

    // Also include synced remote drafts that aren't in the local drafts table yet
    for (const auto &tr : m_db->queryThreads(QStringLiteral("unified:drafts"), QStringLiteral("all"), {}, 200, 0)) {
        if (!accountId.isEmpty() && tr.accountId != accountId)
            continue;
        for (const auto &m : m_db->threadMessages(tr.id)) {
            if (!isDraftMessage(m))
                continue;
            const QString key = m.accountId + "::" + m.remoteId;
            if (seenRemoteIds.contains(key))
                continue;
            seenRemoteIds.insert(key);
            QJsonObject o;
            o["message_id"] = m.id;
            o["thread_id"] = m.threadId;
            o["account_id"] = m.accountId;
            o["remote_draft_id"] = m.remoteId;
            o["to"] = emailListToJsonArray(m.to);
            o["cc"] = emailListToJsonArray(m.cc);
            o["subject"] = m.subject;
            o["snippet"] = m.snippet;
            o["body_text"] = cleanPlainBody(m);
            o["updated_at"] = isoTime(m.dateMs);
            out.append(o);
        }
    }

    QJsonObject res;
    res["ok"] = true;
    res["count"] = out.size();
    res["drafts"] = out;
    cb(res, false);
}

void McpServer::toolSaveDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString existingDraftId = args.value(QStringLiteral("draft_id")).toString().trimmed();
    DraftRecord draft;
    QString oldLocalRemoteId;
    if (!existingDraftId.isEmpty()) {
        draft = m_db->draft(existingDraftId);
        if (draft.id.isEmpty()) {
            cb(makeErrorResult(QStringLiteral("Draft not found: ") + existingDraftId), true);
            return;
        }
        oldLocalRemoteId = !draft.remoteDraftId.isEmpty()
                               ? draft.remoteDraftId
                               : (QStringLiteral("local_draft_") + draft.id);
    } else {
        draft.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        oldLocalRemoteId = QStringLiteral("local_draft_") + draft.id;
    }

    const QString accountArg = args.value(QStringLiteral("account_id")).toString().trimmed();
    const QString identityArg = args.value(QStringLiteral("identity_id")).toString().trimmed();
    const QString fromEmailArg = args.value(QStringLiteral("from_email")).toString().trimmed();

    IdentityRecord identity;
    QString idErr;
    if (!resolveIdentity(accountArg.isEmpty() ? draft.accountId : accountArg,
                         identityArg.isEmpty() ? draft.identityId : identityArg,
                         fromEmailArg, &identity, &idErr)) {
        cb(makeErrorResult(idErr), true);
        return;
    }

    draft.accountId = identity.accountId;
    draft.identityId = identity.id;
    if (args.contains(QStringLiteral("to")))
        draft.to = parseRecipientParam(args.value(QStringLiteral("to")));
    if (args.contains(QStringLiteral("cc")))
        draft.cc = parseRecipientParam(args.value(QStringLiteral("cc")));
    if (args.contains(QStringLiteral("bcc")))
        draft.bcc = parseRecipientParam(args.value(QStringLiteral("bcc")));
    if (args.contains(QStringLiteral("subject")))
        draft.subject = args.value(QStringLiteral("subject")).toString();

    if (args.contains(QStringLiteral("body_text")) || args.contains(QStringLiteral("body_html"))) {
        const QString bt = args.value(QStringLiteral("body_text")).toString();
        const QString bh = args.value(QStringLiteral("body_html")).toString();
        draft.bodyHtml = buildBodyHtmlFromInput(bt, bh);
        draft.bodyText = buildBodyTextFromInput(bt, bh);
    }

    if (args.contains(QStringLiteral("reply_to_message_id"))) {
        const QString ref = args.value(QStringLiteral("reply_to_message_id")).toString().trimmed();
        const MessageRecord refMsg = m_db->message(ref);
        if (!refMsg.id.isEmpty()) {
            draft.replyToMessageId = refMsg.rfcMessageId;
            if (draft.threadRemoteId.isEmpty())
                draft.threadRemoteId = refMsg.remoteThreadId;
        } else {
            draft.replyToMessageId = ref;
        }
    }
    if (args.contains(QStringLiteral("thread_id"))) {
        const ThreadRecord tr = m_db->thread(args.value(QStringLiteral("thread_id")).toString().trimmed());
        if (!tr.id.isEmpty())
            draft.threadRemoteId = tr.remoteThreadId;
    }
    if (args.contains(QStringLiteral("attachments"))) {
        const QStringList atts = parseStringListParam(args.value(QStringLiteral("attachments")));
        for (const QString &p : atts) {
            if (!QFile::exists(p)) {
                cb(makeErrorResult(QStringLiteral("Attachment file not found: ") + p), true);
                return;
            }
        }
        draft.attachmentPaths = atts;
    }

    draft.updatedAt = QDateTime::currentMSecsSinceEpoch();
    m_db->saveDraft(draft);

    MessageRecord localMsg;
    localMsg.accountId = draft.accountId;
    localMsg.remoteId = oldLocalRemoteId;
    localMsg.remoteThreadId = !draft.threadRemoteId.isEmpty() ? draft.threadRemoteId : oldLocalRemoteId;
    localMsg.inReplyTo = draft.replyToMessageId;
    localMsg.fromName = identity.name;
    localMsg.fromEmail = identity.email;
    localMsg.to = draft.to;
    localMsg.cc = draft.cc;
    localMsg.bcc = draft.bcc;
    localMsg.subject = draft.subject;
    localMsg.bodyText = draft.bodyText;
    localMsg.bodyHtml = draft.bodyHtml;
    localMsg.snippet = MimeCodec::snippetFromBody(draft.bodyText, draft.bodyHtml);
    localMsg.dateMs = draft.updatedAt;
    localMsg.isRead = true;
    localMsg.isDraft = true;
    localMsg.hasAttachments = !draft.attachmentPaths.isEmpty();
    const MailboxRecord draftsMb = m_db->mailboxByRole(draft.accountId, QStringLiteral("drafts"));
    if (!draftsMb.remoteId.isEmpty())
        localMsg.remoteMailboxIds = {draftsMb.remoteId};
    m_db->upsertMessagesBatch(draft.accountId, {localMsg}, draft.accountId.startsWith("demo_"));

    if (!m_syncEngine) {
        QJsonObject res;
        res["ok"] = true;
        res["draft_id"] = draft.id;
        res["remote_synced"] = false;
        cb(res, false);
        return;
    }

    m_syncEngine->saveDraft(draft, identity, oldLocalRemoteId,
                            [draft, identity, cb = std::move(cb)](
                                bool ok, const QString &savedRemoteId, const QString &savedRemoteThreadId,
                                const QString &err) mutable {
                                QJsonObject res;
                                res["ok"] = true;
                                res["draft_id"] = draft.id;
                                res["account_id"] = identity.accountId;
                                res["remote_synced"] = ok;
                                if (!savedRemoteId.isEmpty())
                                    res["remote_draft_id"] = savedRemoteId;
                                if (!savedRemoteThreadId.isEmpty())
                                    res["thread_id"] = QString("%1::t::%2").arg(identity.accountId, savedRemoteThreadId);
                                if (!ok && !err.isEmpty())
                                    res["remote_sync_note"] = err;
                                res["subject"] = draft.subject;
                                cb(res, false);
                            });
}

void McpServer::toolDeleteDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString draftId = args.value(QStringLiteral("draft_id")).toString().trimmed();
    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    if (draftId.isEmpty() && messageId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide either 'draft_id' or 'message_id'.")), true);
        return;
    }

    QString accountId;
    QString remoteDraftId;
    QStringList localRemoteDeletes;
    QString resolvedDraftId = draftId;

    if (!draftId.isEmpty()) {
        const DraftRecord d = m_db->draft(draftId);
        if (d.id.isEmpty()) {
            cb(makeErrorResult(QStringLiteral("Draft not found: ") + draftId), true);
            return;
        }
        accountId = d.accountId;
        remoteDraftId = d.remoteDraftId;
        localRemoteDeletes << (QStringLiteral("local_draft_") + d.id);
        if (!d.remoteDraftId.isEmpty())
            localRemoteDeletes << d.remoteDraftId;
        m_db->deleteDraft(d.id);
    } else {
        const MessageRecord msg = m_db->message(messageId);
        if (msg.id.isEmpty() || !isDraftMessage(msg)) {
            cb(makeErrorResult(QStringLiteral("Draft message not found: ") + messageId), true);
            return;
        }
        accountId = msg.accountId;
        if (!msg.remoteId.startsWith(QLatin1String("local_draft_")))
            remoteDraftId = msg.remoteId;
        localRemoteDeletes << msg.remoteId;
        for (const auto &d : m_db->drafts(msg.accountId)) {
            if ((!d.remoteDraftId.isEmpty() && d.remoteDraftId == msg.remoteId)
                || (QStringLiteral("local_draft_") + d.id == msg.remoteId)) {
                resolvedDraftId = d.id;
                m_db->deleteDraft(d.id);
            }
        }
    }

    if (!accountId.isEmpty() && !localRemoteDeletes.isEmpty())
        m_db->deleteMessagesByRemoteIds(accountId, localRemoteDeletes);

    if (m_syncEngine) {
        emit m_syncEngine->mailboxesChanged();
        emit m_syncEngine->threadsChanged();
    }

    if (!m_demoMode && m_syncEngine && !remoteDraftId.isEmpty()
        && !remoteDraftId.startsWith(QLatin1String("local_draft_"))) {
        m_syncEngine->deleteDraft(accountId, remoteDraftId,
                                  [resolvedDraftId, messageId, cb = std::move(cb)](bool ok, const QString &err) mutable {
                                      QJsonObject res;
                                      res["ok"] = ok;
                                      res["deleted"] = true;
                                      if (!resolvedDraftId.isEmpty())
                                          res["draft_id"] = resolvedDraftId;
                                      if (!messageId.isEmpty())
                                          res["message_id"] = messageId;
                                      if (!ok && !err.isEmpty())
                                          res["error"] = err;
                                      cb(res, !ok);
                                  });
        return;
    }

    QJsonObject res;
    res["ok"] = true;
    res["deleted"] = true;
    if (!resolvedDraftId.isEmpty())
        res["draft_id"] = resolvedDraftId;
    if (!messageId.isEmpty())
        res["message_id"] = messageId;
    cb(res, false);
}

void McpServer::toolSendDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_policy.allowSend) {
        cb(makeErrorResult(QStringLiteral("Sending email is disabled in Mailien MCP Settings.")), true);
        return;
    }
    const QString draftId = args.value(QStringLiteral("draft_id")).toString().trimmed();
    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    if (draftId.isEmpty() && messageId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide either 'draft_id' or 'message_id'.")), true);
        return;
    }

    DraftRecord draft;
    if (!draftId.isEmpty()) {
        draft = m_db->draft(draftId);
        if (draft.id.isEmpty()) {
            cb(makeErrorResult(QStringLiteral("Draft not found: ") + draftId), true);
            return;
        }
    } else {
        const MessageRecord msg = m_db->message(messageId);
        if (msg.id.isEmpty() || !isDraftMessage(msg)) {
            cb(makeErrorResult(QStringLiteral("Draft message not found: ") + messageId), true);
            return;
        }
        for (const auto &d : m_db->drafts(msg.accountId)) {
            if ((!d.remoteDraftId.isEmpty() && d.remoteDraftId == msg.remoteId)
                || (QStringLiteral("local_draft_") + d.id == msg.remoteId)) {
                draft = d;
                break;
            }
        }
        if (draft.id.isEmpty()) {
            draft.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            draft.accountId = msg.accountId;
            draft.remoteDraftId = msg.remoteId.startsWith(QLatin1String("local_draft_")) ? QString() : msg.remoteId;
            draft.replyToMessageId = msg.inReplyTo;
            draft.threadRemoteId = msg.remoteThreadId;
            draft.to = msg.to;
            draft.cc = msg.cc;
            draft.bcc = msg.bcc;
            draft.subject = msg.subject;
            draft.bodyHtml = msg.bodyHtml;
            draft.bodyText = msg.bodyText;
        }
    }

    if (draft.to.isEmpty() && draft.cc.isEmpty() && draft.bcc.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Draft has no recipients.")), true);
        return;
    }

    IdentityRecord identity;
    QString idErr;
    if (!resolveIdentity(draft.accountId, draft.identityId, {}, &identity, &idErr)) {
        cb(makeErrorResult(idErr), true);
        return;
    }
    if (!m_syncEngine) {
        cb(makeErrorResult(QStringLiteral("SyncEngine is unavailable.")), true);
        return;
    }

    m_syncEngine->sendDraft(draft, identity, [draft, identity, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to send draft.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["sent"] = true;
        res["draft_id"] = draft.id;
        res["account_id"] = identity.accountId;
        res["to"] = emailListToJsonArray(draft.to);
        res["subject"] = draft.subject;
        cb(res, false);
    });
}

// ---------- Calendar & Invite Tools ----------

void McpServer::toolListCalendars(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    QJsonArray arr;
    for (const auto &cal : m_db->calendars(accountId)) {
        QJsonObject o;
        o["id"] = cal.id;
        o["account_id"] = cal.accountId;
        o["remote_id"] = cal.remoteId;
        o["name"] = cal.name;
        o["color"] = cal.color;
        o["visible"] = cal.visible;
        o["read_only"] = cal.readOnly;
        o["is_default"] = cal.isDefault;
        arr.append(o);
    }
    QJsonObject res;
    res["ok"] = true;
    res["count"] = arr.size();
    res["calendars"] = arr;
    cb(res, false);
}

void McpServer::toolListCalendarEvents(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    QDate startDate = QDate::fromString(args.value(QStringLiteral("start_date")).toString().trimmed(), Qt::ISODate);
    if (!startDate.isValid())
        startDate = QDate::currentDate();
    QDate endDate = QDate::fromString(args.value(QStringLiteral("end_date")).toString().trimmed(), Qt::ISODate);
    if (!endDate.isValid() || endDate < startDate)
        endDate = startDate.addDays(7);

    const QString calendarId = args.value(QStringLiteral("calendar_id")).toString().trimmed();
    const bool onlyVisible = args.value(QStringLiteral("only_visible")).toBool(false);

    const qint64 rangeStartMs = startDate.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
    const qint64 rangeEndMs = endDate.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();

    QJsonArray arr;
    if (m_phase2) {
        const auto occs = m_phase2->listOccurrencesInRange(rangeStartMs, rangeEndMs, onlyVisible);
        for (const auto &occ : occs) {
            if (!calendarId.isEmpty() && occ.calendarId != calendarId)
                continue;
            QJsonObject o;
            o["occurrence_id"] = occ.occurrenceId;
            o["event_id"] = occ.eventId;
            o["calendar_id"] = occ.calendarId;
            o["title"] = occ.title;
            o["location"] = occ.location;
            o["description"] = occ.description;
            o["start"] = isoTime(occ.startMs);
            o["start_ms"] = occ.startMs;
            o["end"] = isoTime(occ.endMs);
            o["end_ms"] = occ.endMs;
            o["all_day"] = occ.allDay;
            o["is_recurring"] = occ.isRecurring;
            if (!occ.rrule.isEmpty())
                o["rrule"] = occ.rrule;
            o["reminder_minutes"] = occ.reminderMinutes;
            o["rsvp_status"] = occ.rsvpStatus;
            o["read_only"] = occ.readOnly;
            QJsonArray atts;
            for (const auto &a : occ.attendees) {
                atts.append(QJsonObject{
                    {QStringLiteral("name"), a.name},
                    {QStringLiteral("email"), a.email},
                    {QStringLiteral("part_stat"), a.partStat}});
            }
            o["attendees"] = atts;
            arr.append(o);
        }
    } else {
        for (const auto &ev : m_db->calendarEventsInRange(rangeStartMs, rangeEndMs, onlyVisible)) {
            if (!calendarId.isEmpty() && ev.calendarId != calendarId)
                continue;
            arr.append(eventToJson(ev));
        }
    }

    QJsonObject res;
    res["ok"] = true;
    res["start_date"] = startDate.toString(Qt::ISODate);
    res["end_date"] = endDate.toString(Qt::ISODate);
    res["count"] = arr.size();
    res["events"] = arr;
    cb(res, false);
}

void McpServer::toolSaveCalendarEvent(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_phase2) {
        cb(makeErrorResult(QStringLiteral("Calendar manager is unavailable.")), true);
        return;
    }

    QVariantMap fields;
    if (args.contains(QStringLiteral("event_id")))
        fields.insert(QStringLiteral("id"), args.value(QStringLiteral("event_id")).toString());
    if (args.contains(QStringLiteral("calendar_id")))
        fields.insert(QStringLiteral("calendarId"), args.value(QStringLiteral("calendar_id")).toString());
    if (args.contains(QStringLiteral("title")))
        fields.insert(QStringLiteral("title"), args.value(QStringLiteral("title")).toString());
    if (args.contains(QStringLiteral("start_date")))
        fields.insert(QStringLiteral("startDate"), args.value(QStringLiteral("start_date")).toString());
    if (args.contains(QStringLiteral("start_time")))
        fields.insert(QStringLiteral("startTime"), args.value(QStringLiteral("start_time")).toString());
    if (args.contains(QStringLiteral("end_date")))
        fields.insert(QStringLiteral("endDate"), args.value(QStringLiteral("end_date")).toString());
    if (args.contains(QStringLiteral("end_time")))
        fields.insert(QStringLiteral("endTime"), args.value(QStringLiteral("end_time")).toString());
    fields.insert(QStringLiteral("allDay"), args.value(QStringLiteral("all_day")).toBool(false));
    if (args.contains(QStringLiteral("location")))
        fields.insert(QStringLiteral("location"), args.value(QStringLiteral("location")).toString());
    if (args.contains(QStringLiteral("description")))
        fields.insert(QStringLiteral("description"), args.value(QStringLiteral("description")).toString());
    if (args.contains(QStringLiteral("attendees")))
        fields.insert(QStringLiteral("attendees"), parseAddressesString(args.value(QStringLiteral("attendees"))));
    if (args.contains(QStringLiteral("rrule")))
        fields.insert(QStringLiteral("rrule"), args.value(QStringLiteral("rrule")).toString());
    if (args.contains(QStringLiteral("reminder_minutes")))
        fields.insert(QStringLiteral("reminderMinutes"), args.value(QStringLiteral("reminder_minutes")).toInt(15));
    else if (!args.contains(QStringLiteral("event_id")))
        fields.insert(QStringLiteral("reminderMinutes"), 15);

    m_phase2->upsertEventDirect(fields, [cb = std::move(cb)](bool ok, const CalendarEventRecord &ev, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to save calendar event.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["event"] = eventToJson(ev);
        cb(res, false);
    });
}

void McpServer::toolDeleteCalendarEvent(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_phase2) {
        cb(makeErrorResult(QStringLiteral("Calendar manager is unavailable.")), true);
        return;
    }
    const QString eventId = args.value(QStringLiteral("event_id")).toString().trimmed();
    if (eventId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'event_id'.")), true);
        return;
    }
    m_phase2->deleteEventDirect(eventId, [eventId, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to delete calendar event.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["deleted"] = true;
        res["event_id"] = eventId;
        cb(res, false);
    });
}

void McpServer::toolRsvpInvite(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_phase2) {
        cb(makeErrorResult(QStringLiteral("Calendar manager is unavailable.")), true);
        return;
    }
    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    const QString status = args.value(QStringLiteral("status")).toString().trimmed().toUpper();
    if (messageId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'message_id'.")), true);
        return;
    }
    if (status != QLatin1String("ACCEPTED") && status != QLatin1String("TENTATIVE") && status != QLatin1String("DECLINED")) {
        cb(makeErrorResult(QStringLiteral("Invalid RSVP status; expected ACCEPTED, TENTATIVE, or DECLINED.")), true);
        return;
    }
    m_phase2->rsvpMessageInviteAsync(messageId, status, [messageId, status, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to send RSVP.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["message_id"] = messageId;
        res["status"] = status;
        cb(res, false);
    });
}

// ---------- Contacts Tools ----------

void McpServer::toolListAddressBooks(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    QJsonArray arr;
    for (const auto &book : m_db->addressBooks(accountId)) {
        QJsonObject o;
        o["id"] = book.id;
        o["account_id"] = book.accountId;
        o["remote_id"] = book.remoteId;
        o["name"] = book.name;
        o["read_only"] = book.readOnly;
        o["is_default"] = book.isDefault;
        o["contact_count"] = m_db->addressBookContactCount(book.id);
        arr.append(o);
    }
    QJsonObject res;
    res["ok"] = true;
    res["count"] = arr.size();
    res["address_books"] = arr;
    cb(res, false);
}

void McpServer::toolSearchContacts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    const QString bookId = args.value(QStringLiteral("address_book_id")).toString().trimmed();
    const bool includeCorrespondents = args.value(QStringLiteral("include_correspondents")).toBool(true);
    const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(50), 1, 200);

    const auto list = m_db->contacts(bookId, query);
    QJsonArray contactsArr;
    for (int i = 0; i < list.size() && i < limit; ++i)
        contactsArr.append(contactToJson(list.at(i)));

    QJsonObject res;
    res["ok"] = true;
    res["count"] = contactsArr.size();
    res["contacts"] = contactsArr;

    if (includeCorrespondents && bookId.isEmpty()) {
        QJsonArray corrArr;
        for (const auto &c : m_db->searchCorrespondents(query, std::min(limit, 50))) {
            corrArr.append(QJsonObject{
                {QStringLiteral("name"), c.name},
                {QStringLiteral("email"), c.email},
                {QStringLiteral("display"), c.display()}});
        }
        res["correspondents"] = corrArr;
    }
    cb(res, false);
}

void McpServer::toolSaveContact(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_phase2) {
        cb(makeErrorResult(QStringLiteral("Contacts manager is unavailable.")), true);
        return;
    }
    QVariantMap fields;
    if (args.contains(QStringLiteral("contact_id")))
        fields.insert(QStringLiteral("id"), args.value(QStringLiteral("contact_id")).toString());
    if (args.contains(QStringLiteral("address_book_id")))
        fields.insert(QStringLiteral("addressBookId"), args.value(QStringLiteral("address_book_id")).toString());
    if (args.contains(QStringLiteral("display_name")))
        fields.insert(QStringLiteral("displayName"), args.value(QStringLiteral("display_name")).toString());
    if (args.contains(QStringLiteral("given_name")))
        fields.insert(QStringLiteral("givenName"), args.value(QStringLiteral("given_name")).toString());
    if (args.contains(QStringLiteral("family_name")))
        fields.insert(QStringLiteral("familyName"), args.value(QStringLiteral("family_name")).toString());
    if (args.contains(QStringLiteral("email")))
        fields.insert(QStringLiteral("email"), args.value(QStringLiteral("email")).toString());
    if (args.contains(QStringLiteral("secondary_email")))
        fields.insert(QStringLiteral("secondaryEmail"), args.value(QStringLiteral("secondary_email")).toString());
    if (args.contains(QStringLiteral("phone")))
        fields.insert(QStringLiteral("phone"), args.value(QStringLiteral("phone")).toString());
    if (args.contains(QStringLiteral("organization")))
        fields.insert(QStringLiteral("organization"), args.value(QStringLiteral("organization")).toString());
    if (args.contains(QStringLiteral("title")))
        fields.insert(QStringLiteral("title"), args.value(QStringLiteral("title")).toString());
    if (args.contains(QStringLiteral("birthday")))
        fields.insert(QStringLiteral("birthday"), args.value(QStringLiteral("birthday")).toString());
    if (args.contains(QStringLiteral("notes")))
        fields.insert(QStringLiteral("notes"), args.value(QStringLiteral("notes")).toString());

    m_phase2->upsertContactDirect(fields, [cb = std::move(cb)](bool ok, const ContactRecord &c, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to save contact.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["contact"] = contactToJson(c);
        cb(res, false);
    });
}

void McpServer::toolDeleteContact(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_phase2) {
        cb(makeErrorResult(QStringLiteral("Contacts manager is unavailable.")), true);
        return;
    }
    const QString contactId = args.value(QStringLiteral("contact_id")).toString().trimmed();
    if (contactId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Missing required 'contact_id'.")), true);
        return;
    }
    m_phase2->deleteContactDirect(contactId, [contactId, cb = std::move(cb)](bool ok, const QString &err) mutable {
        if (!ok) {
            cb(makeErrorResult(err.isEmpty() ? QStringLiteral("Failed to delete contact.") : err), true);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        res["deleted"] = true;
        res["contact_id"] = contactId;
        cb(res, false);
    });
}

void McpServer::toolCheckEmailScam(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    if (!m_scamShield) {
        cb(makeErrorResult(QStringLiteral("Scam Shield is unavailable.")), true);
        return;
    }
    const QString threadId = args.value(QStringLiteral("thread_id")).toString().trimmed();
    const QString messageId = args.value(QStringLiteral("message_id")).toString().trimmed();
    const bool useAi = args.value(QStringLiteral("use_ai")).toBool(false);
    if (threadId.isEmpty() && messageId.isEmpty()) {
        cb(makeErrorResult(QStringLiteral("Provide either 'thread_id' or 'message_id'.")), true);
        return;
    }
    auto finish = [cb = std::move(cb)](const ScamAssessmentRecord &rec, const QString &aiErr) mutable {
        if (rec.messageId.isEmpty()) {
            cb(makeErrorResult(aiErr.isEmpty() ? QStringLiteral("Target message or thread not found.") : aiErr), true);
            return;
        }
        QJsonArray reasons;
        for (const QString &r : rec.reasons)
            reasons.append(r);
        QJsonObject res;
        res["ok"] = true;
        res["message_id"] = rec.messageId;
        res["thread_id"] = rec.threadId;
        res["risk_level"] = rec.effectiveRiskLevel();
        res["local_risk_level"] = rec.riskLevel;
        res["score"] = rec.score;
        res["reasons"] = reasons;
        if (!rec.aiVerdict.isEmpty())
            res["ai_verdict"] = rec.aiVerdict;
        if (!rec.aiSummary.isEmpty())
            res["ai_summary"] = rec.aiSummary;
        if (!rec.aiProvider.isEmpty())
            res["ai_provider"] = rec.aiProvider;
        if (!rec.userVerdict.isEmpty())
            res["user_verdict"] = rec.userVerdict;
        if (!aiErr.isEmpty())
            res["ai_note"] = aiErr;
        cb(res, false);
    };
    if (!messageId.isEmpty())
        m_scamShield->checkMessage(messageId, useAi, std::move(finish));
    else
        m_scamShield->checkThread(threadId, useAi, std::move(finish));
}

void McpServer::toolListScamAlerts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb) {
    const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(50), 1, 200);
    QJsonArray arr;
    for (const auto &rec : m_db->flaggedScamAssessments(limit)) {
        const ThreadRecord tr = m_db->thread(rec.threadId);
        QJsonArray reasons;
        for (const QString &r : rec.reasons)
            reasons.append(r);
        QJsonObject o;
        o["message_id"] = rec.messageId;
        o["thread_id"] = rec.threadId;
        o["account_id"] = rec.accountId;
        o["subject"] = tr.subject;
        o["risk_level"] = rec.effectiveRiskLevel();
        o["score"] = rec.score;
        o["reasons"] = reasons;
        if (!rec.aiVerdict.isEmpty())
            o["ai_verdict"] = rec.aiVerdict;
        if (!rec.aiSummary.isEmpty())
            o["ai_summary"] = rec.aiSummary;
        o["checked_at"] = isoTime(rec.checkedAt);
        arr.append(o);
    }
    QJsonObject res;
    res["ok"] = true;
    res["count"] = arr.size();
    res["alerts"] = arr;
    cb(res, false);
}
