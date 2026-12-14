#include "mail_models.h"
#include "db_store.h"
#include "html_sanitizer.h"
#include "ical_codec.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QStandardPaths>
#include <QTime>
#include <QVariantMap>

namespace {

QString formatTimeShort(qint64 ms) {
    if (ms <= 0)
        return {};
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(ms);
    const QDate today = QDate::currentDate();
    if (dt.date() == today)
        return QLocale().toString(dt.time(), QLocale::ShortFormat);
    if (dt.date().year() == today.year())
        return dt.toString("MMM d");
    return dt.toString("yyyy-MM-dd");
}

QString formatFileSize(qint64 bytes) {
    if (bytes < 1024)
        return QString("%1 B").arg(bytes);
    if (bytes < 1024 * 1024)
        return QString("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    return QString("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
}

QString formatAddressList(const QList<EmailAddress> &list) {
    QStringList parts;
    for (const auto &a : list)
        parts << a.formatted();
    return parts.join(", ");
}

bool isDraftMessage(const MessageRecord &m) {
    if (m.isDraft)
        return true;
    for (const auto &lb : m.labels) {
        if (lb.role == "drafts")
            return true;
    }
    return false;
}

bool isCalendarAttachment(const AttachmentRecord &att) {
    return att.mimeType.contains("text/calendar", Qt::CaseInsensitive)
           || att.mimeType.contains("application/ics", Qt::CaseInsensitive)
           || att.filename.endsWith(".ics", Qt::CaseInsensitive);
}

QString formatInviteTimeRange(qint64 startMs, qint64 endMs, bool allDay) {
    if (startMs <= 0)
        return {};
    const QDateTime sDt = QDateTime::fromMSecsSinceEpoch(startMs);
    const QDateTime eDt = QDateTime::fromMSecsSinceEpoch(endMs);
    if (allDay) {
        if (endMs > startMs) {
            const QDate ed = (eDt.time() == QTime(0, 0, 0) && eDt.date() > sDt.date())
                                 ? eDt.date().addDays(-1)
                                 : eDt.date();
            if (ed > sDt.date())
                return sDt.toString("ddd, MMM d") + QStringLiteral(" \u2013 ") + ed.toString("ddd, MMM d, yyyy");
        }
        return sDt.toString("ddd, MMM d, yyyy");
    }
    if (endMs > startMs && sDt.date() == eDt.date())
        return sDt.toString("ddd, MMM d, yyyy  HH:mm") + QStringLiteral(" \u2013 ") + eDt.toString("HH:mm");
    if (endMs > startMs)
        return sDt.toString("ddd, MMM d, HH:mm") + QStringLiteral(" \u2013 ") + eDt.toString("ddd, MMM d, yyyy HH:mm");
    return sDt.toString("ddd, MMM d, yyyy  HH:mm");
}

QString findSelfPartStat(const QList<EventAttendee> &attendees, const QString &selfEmail) {
    const QString target = selfEmail.trimmed();
    if (target.isEmpty())
        return {};
    for (const auto &att : attendees) {
        if (att.email.trimmed().compare(target, Qt::CaseInsensitive) == 0)
            return att.partStat.trimmed().toUpper();
    }
    return {};
}

bool sameEmailList(const QList<EmailAddress> &a, const QList<EmailAddress> &b) {
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].email != b[i].email)
            return false;
    }
    return true;
}

bool sameMailboxLabels(const QList<MailboxRecord> &a, const QList<MailboxRecord> &b) {
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].remoteId != b[i].remoteId || a[i].name != b[i].name
            || a[i].fullPath != b[i].fullPath || a[i].role != b[i].role || a[i].color != b[i].color) {
            return false;
        }
    }
    return true;
}

bool sameAttachments(const QList<AttachmentRecord> &a, const QList<AttachmentRecord> &b) {
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].filename != b[i].filename || a[i].mimeType != b[i].mimeType
            || a[i].sizeBytes != b[i].sizeBytes || a[i].contentId != b[i].contentId
            || a[i].isInline != b[i].isInline || a[i].localCachePath != b[i].localCachePath) {
            return false;
        }
    }
    return true;
}

bool sameSidebarEntry(const SidebarEntry &a, const SidebarEntry &b) {
    return a.isSectionHeader == b.isSectionHeader && a.isAccountHeader == b.isAccountHeader
           && a.scope == b.scope && a.accountId == b.accountId && a.label == b.label
           && a.subLabel == b.subLabel && a.role == b.role && a.color == b.color
           && a.status == b.status && a.depth == b.depth && a.unreadCount == b.unreadCount
           && a.isCustomLabel == b.isCustomLabel && a.expanded == b.expanded;
}

bool sameThreadRecord(const ThreadRecord &a, const ThreadRecord &b) {
    return a.id == b.id && a.accountId == b.accountId && a.accountEmail == b.accountEmail
           && a.provider == b.provider && a.remoteThreadId == b.remoteThreadId
           && a.subject == b.subject && a.snippet == b.snippet
           && a.lastMessageAt == b.lastMessageAt && a.messageCount == b.messageCount
           && a.unreadCount == b.unreadCount && a.isStarred == b.isStarred
           && a.hasAttachments == b.hasAttachments && a.hasDraft == b.hasDraft
           && sameEmailList(a.participants, b.participants)
           && sameMailboxLabels(a.labels, b.labels);
}

bool sameMessageRecord(const MessageRecord &a, const MessageRecord &b) {
    return a.id == b.id && a.accountId == b.accountId && a.threadId == b.threadId
           && a.remoteId == b.remoteId && a.fromName == b.fromName && a.fromEmail == b.fromEmail
           && a.subject == b.subject && a.snippet == b.snippet
           && a.bodyText == b.bodyText && a.bodyHtml == b.bodyHtml
           && a.dateMs == b.dateMs && a.isRead == b.isRead && a.isStarred == b.isStarred
           && a.isDraft == b.isDraft && a.hasAttachments == b.hasAttachments
           && a.hasRemoteImages == b.hasRemoteImages
           && sameEmailList(a.to, b.to) && sameEmailList(a.cc, b.cc) && sameEmailList(a.bcc, b.bcc)
           && sameMailboxLabels(a.labels, b.labels)
           && sameAttachments(a.attachments, b.attachments);
}

bool sameAccountRecord(const AccountRecord &a, const AccountRecord &b) {
    return a.id == b.id && a.provider == b.provider && a.displayName == b.displayName
           && a.email == b.email && a.serverUrl == b.serverUrl && a.hasAppPassword == b.hasAppPassword
           && a.oauthClientId == b.oauthClientId && a.status == b.status
           && a.lastError == b.lastError && a.lastSyncAt == b.lastSyncAt;
}

bool sameIdentityRecord(const IdentityRecord &a, const IdentityRecord &b) {
    return a.id == b.id && a.accountId == b.accountId && a.remoteId == b.remoteId
           && a.name == b.name && a.email == b.email && a.replyTo == b.replyTo
           && a.signatureHtml == b.signatureHtml && a.isDefault == b.isDefault;
}

bool sameLabelPickerItem(const LabelPickerItem &a, const LabelPickerItem &b) {
    return a.mailboxId == b.mailboxId && a.remoteId == b.remoteId && a.name == b.name
           && a.fullPath == b.fullPath && a.color == b.color
           && a.checked == b.checked && a.checkState == b.checkState;
}

bool sameLabelPickerMetadata(const LabelPickerItem &a, const LabelPickerItem &b) {
    return a.mailboxId == b.mailboxId && a.remoteId == b.remoteId && a.name == b.name
           && a.fullPath == b.fullPath && a.color == b.color;
}

} // namespace

// SidebarModel
int SidebarModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_entries.size();
}

QVariant SidebarModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const auto &e = m_entries.at(index.row());
    switch (role) {
    case IsSectionHeaderRole: return e.isSectionHeader;
    case IsAccountHeaderRole: return e.isAccountHeader;
    case ScopeRole: return e.scope;
    case AccountIdRole: return e.accountId;
    case LabelRole: return e.label;
    case SubLabelRole: return e.subLabel;
    case MailRoleRole: return e.role;
    case ColorRole: return e.color;
    case StatusRole: return e.status;
    case DepthRole: return e.depth;
    case UnreadCountRole: return e.unreadCount;
    case IsCustomLabelRole: return e.isCustomLabel;
    case ExpandedRole: return e.expanded;
    default: return {};
    }
}

QHash<int, QByteArray> SidebarModel::roleNames() const {
    return {
        {IsSectionHeaderRole, "isSectionHeader"},
        {IsAccountHeaderRole, "isAccountHeader"},
        {ScopeRole, "scope"},
        {AccountIdRole, "accountId"},
        {LabelRole, "label"},
        {SubLabelRole, "subLabel"},
        {MailRoleRole, "mailRole"},
        {ColorRole, "labelColor"},
        {StatusRole, "accountStatus"},
        {DepthRole, "depth"},
        {UnreadCountRole, "unreadCount"},
        {IsCustomLabelRole, "isCustomLabel"},
        {ExpandedRole, "expanded"},
    };
}

void SidebarModel::setEntries(const QList<SidebarEntry> &entries) {
    if (m_entries.size() == entries.size()) {
        bool sameStructure = true;
        for (int i = 0; i < entries.size(); ++i) {
            if (m_entries[i].isSectionHeader != entries[i].isSectionHeader
                || m_entries[i].isAccountHeader != entries[i].isAccountHeader
                || m_entries[i].scope != entries[i].scope
                || m_entries[i].accountId != entries[i].accountId) {
                sameStructure = false;
                break;
            }
        }
        if (sameStructure) {
            for (int i = 0; i < entries.size(); ++i) {
                if (!sameSidebarEntry(m_entries[i], entries[i])) {
                    m_entries[i] = entries[i];
                    const QModelIndex idx = index(i);
                    emit dataChanged(idx, idx);
                }
            }
            return;
        }
    }
    beginResetModel();
    m_entries = entries;
    endResetModel();
}

// ThreadListModel
int ThreadListModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_threads.size();
}

QVariant ThreadListModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_threads.size())
        return {};
    const auto &t = m_threads.at(index.row());
    switch (role) {
    case ThreadIdRole: return t.id;
    case AccountIdRole: return t.accountId;
    case AccountEmailRole: return t.accountEmail;
    case ProviderRole: return t.provider;
    case SenderTextRole: {
        QStringList names;
        for (const auto &p : t.participants)
            names << (p.name.isEmpty() ? p.email : p.name);
        return names.isEmpty() ? t.accountEmail : names.join(", ");
    }
    case SubjectRole: return t.subject.isEmpty() ? tr("(no subject)") : t.subject;
    case SnippetRole: return t.snippet;
    case TimeTextRole: return formatTimeShort(t.lastMessageAt);
    case MessageCountRole: return t.messageCount;
    case UnreadCountRole: return t.unreadCount;
    case IsStarredRole: return t.isStarred;
    case HasAttachmentsRole: return t.hasAttachments;
    case HasDraftRole: return t.hasDraft;
    case LabelsRole: {
        QVariantList list;
        for (const auto &lb : t.labels) {
            if (!lb.role.isEmpty())
                continue;
            QVariantMap m;
            m.insert("id", lb.id);
            m.insert("remoteId", lb.remoteId);
            m.insert("name", lb.name);
            m.insert("color", lb.color);
            list << m;
        }
        return list;
    }
    case IsSelectedRole: return m_selectedIds.contains(t.id);
    case ScamRiskRole: return m_scamRisk.value(t.id);
    default: return {};
    }
}

QHash<int, QByteArray> ThreadListModel::roleNames() const {
    return {
        {ThreadIdRole, "threadId"},
        {AccountIdRole, "accountId"},
        {AccountEmailRole, "accountEmail"},
        {ProviderRole, "provider"},
        {SenderTextRole, "senderText"},
        {SubjectRole, "subject"},
        {SnippetRole, "snippet"},
        {TimeTextRole, "timeText"},
        {MessageCountRole, "messageCount"},
        {UnreadCountRole, "unreadCount"},
        {IsStarredRole, "isStarred"},
        {HasAttachmentsRole, "hasAttachments"},
        {HasDraftRole, "hasDraft"},
        {LabelsRole, "labels"},
        {IsSelectedRole, "isSelected"},
        {ScamRiskRole, "scamRisk"},
    };
}

void ThreadListModel::setThreads(const QList<ThreadRecord> &threads) {
    if (m_threads.size() == threads.size()) {
        bool sameIds = true;
        for (int i = 0; i < threads.size(); ++i) {
            if (m_threads[i].id != threads[i].id) {
                sameIds = false;
                break;
            }
        }
        if (sameIds) {
            for (int i = 0; i < threads.size(); ++i) {
                if (!sameThreadRecord(m_threads[i], threads[i])) {
                    m_threads[i] = threads[i];
                    const QModelIndex idx = index(i);
                    emit dataChanged(idx, idx);
                }
            }
            return;
        }
    }
    beginResetModel();
    m_threads = threads;
    endResetModel();
}

void ThreadListModel::setScamRiskMap(const QHash<QString, QString> &riskMap) {
    if (m_scamRisk == riskMap)
        return;
    m_scamRisk = riskMap;
    if (!m_threads.isEmpty())
        emit dataChanged(index(0), index(m_threads.size() - 1), {ScamRiskRole});
}

int ThreadListModel::indexOfThread(const QString &threadId) const {
    for (int i = 0; i < m_threads.size(); ++i)
        if (m_threads.at(i).id == threadId)
            return i;
    return -1;
}

QString ThreadListModel::threadIdAt(int row) const {
    if (row < 0 || row >= m_threads.size())
        return {};
    return m_threads.at(row).id;
}

void ThreadListModel::setSelectedThreadIds(const QSet<QString> &ids) {
    if (m_selectedIds == ids)
        return;
    const QSet<QString> prev = m_selectedIds;
    m_selectedIds = ids;
    for (int i = 0; i < m_threads.size(); ++i) {
        const QString &tid = m_threads.at(i).id;
        if (prev.contains(tid) != m_selectedIds.contains(tid)) {
            const QModelIndex idx = index(i);
            emit dataChanged(idx, idx, {IsSelectedRole});
        }
    }
}

// ThreadMessagesModel
int ThreadMessagesModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_messages.size();
}

QVariant ThreadMessagesModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_messages.size())
        return {};
    const auto &m = m_messages.at(index.row());
    switch (role) {
    case MessageIdRole: return m.id;
    case FromNameRole: return m.fromName.isEmpty() ? m.fromEmail : m.fromName;
    case FromEmailRole: return m.fromEmail;
    case ToTextRole: return formatAddressList(m.to);
    case CcTextRole: return formatAddressList(m.cc);
    case BccTextRole: return formatAddressList(m.bcc);
    case DateTextRole:
        return m.dateMs > 0 ? QLocale().toString(QDateTime::fromMSecsSinceEpoch(m.dateMs), QLocale::ShortFormat)
                            : QString();
    case SnippetRole: return m.snippet;
    case BodyTextRole: return m.bodyText;
    case BodyHtmlRole: {
        const QString base = !m.bodyHtml.isEmpty() ? m.bodyHtml : HtmlSanitizer::plainTextToHtml(m.bodyText);
        return HtmlSanitizer::wrapForViewer(base, m_fgHex, m_bgHex, m_accentHex, m_mutedHex, m_fontSize);
    }
    case RawBodyHtmlRole:
        return !m.bodyHtml.isEmpty() ? m.bodyHtml : HtmlSanitizer::plainTextToHtml(m.bodyText);
    case IsReadRole: return m.isRead;
    case IsStarredRole: return m.isStarred;
    case IsDraftRole: return isDraftMessage(m);
    case HasRemoteImagesRole: return m.hasRemoteImages;
    case ExpandedRole: return m_expandedIds.contains(m.id);
    case AttachmentsRole: {
        QVariantList out;
        for (const auto &att : m.attachments) {
            if (att.isInline)
                continue;
            QVariantMap map;
            map.insert("id", att.id);
            map.insert("filename", att.filename);
            map.insert("mimeType", att.mimeType);
            map.insert("sizeText", formatFileSize(att.sizeBytes));
            map.insert("localCachePath", att.localCachePath);
            out << map;
        }
        return out;
    }
    case HasInviteRole:
        return (index.row() < m_invites.size()) ? m_invites.at(index.row()).hasInvite : false;
    case InviteTitleRole:
        return (index.row() < m_invites.size()) ? m_invites.at(index.row()).title : QString();
    case InviteTimeTextRole:
        return (index.row() < m_invites.size()) ? m_invites.at(index.row()).timeText : QString();
    case InviteOrganizerRole:
        return (index.row() < m_invites.size()) ? m_invites.at(index.row()).organizer : QString();
    case InviteRsvpStatusRole:
        return (index.row() < m_invites.size()) ? m_invites.at(index.row()).rsvpStatus : QString();
    default: return {};
    }
}

QHash<int, QByteArray> ThreadMessagesModel::roleNames() const {
    return {
        {MessageIdRole, "messageId"},
        {FromNameRole, "fromName"},
        {FromEmailRole, "fromEmail"},
        {ToTextRole, "toText"},
        {CcTextRole, "ccText"},
        {BccTextRole, "bccText"},
        {DateTextRole, "dateText"},
        {SnippetRole, "snippet"},
        {BodyTextRole, "bodyText"},
        {BodyHtmlRole, "bodyHtml"},
        {RawBodyHtmlRole, "rawBodyHtml"},
        {IsReadRole, "isRead"},
        {IsStarredRole, "isStarred"},
        {IsDraftRole, "isDraft"},
        {HasRemoteImagesRole, "hasRemoteImages"},
        {ExpandedRole, "expanded"},
        {AttachmentsRole, "attachments"},
        {HasInviteRole, "hasInvite"},
        {InviteTitleRole, "inviteTitle"},
        {InviteTimeTextRole, "inviteTimeText"},
        {InviteOrganizerRole, "inviteOrganizer"},
        {InviteRsvpStatusRole, "inviteRsvpStatus"},
    };
}

MessageInviteSummary ThreadMessagesModel::resolveInvite(const MessageRecord &m) const {
    MessageInviteSummary out;
    CalendarInviteInfo inviteInfo;
    CalendarEventRecord parsedEv;
    QString candidateUid;

    for (const auto &att : m.attachments) {
        if (!isCalendarAttachment(att))
            continue;
        if (candidateUid.isEmpty() && !att.contentId.trimmed().isEmpty())
            candidateUid = att.contentId.trimmed();
        QString cachePath = att.localCachePath;
        if (cachePath.isEmpty()) {
            QString safeId = att.id;
            safeId.replace('/', '_');
            cachePath = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                        + "/invites/" + safeId + ".ics";
        }
        if (!cachePath.isEmpty()) {
            QFile f(cachePath);
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = f.readAll();
                const CalendarInviteInfo info = IcalCodec::parseInvite(bytes);
                if (info.valid) {
                    inviteInfo = info;
                    parsedEv = IcalCodec::parseEvent(bytes);
                    if (!inviteInfo.uid.trimmed().isEmpty())
                        candidateUid = inviteInfo.uid.trimmed();
                    break;
                }
            }
        }
    }

    if (!inviteInfo.valid
        && m.bodyText.contains("BEGIN:VCALENDAR", Qt::CaseInsensitive)
        && m.bodyText.contains("BEGIN:VEVENT", Qt::CaseInsensitive)) {
        const QByteArray bytes = m.bodyText.toUtf8();
        const CalendarInviteInfo info = IcalCodec::parseInvite(bytes);
        if (info.valid) {
            inviteInfo = info;
            parsedEv = IcalCodec::parseEvent(bytes);
            if (!inviteInfo.uid.trimmed().isEmpty())
                candidateUid = inviteInfo.uid.trimmed();
        }
    }

    CalendarEventRecord dbEv;
    if (m_db && !candidateUid.isEmpty())
        dbEv = m_db->calendarEventByUid(candidateUid);

    if (!inviteInfo.valid && dbEv.id.isEmpty())
        return out;

    out.hasInvite = true;
    const QString selfEmail = m_db ? m_db->account(m.accountId).email : QString();

    if (inviteInfo.valid) {
        out.title = inviteInfo.title;
        out.timeText = formatInviteTimeRange(inviteInfo.startMs, inviteInfo.endMs, inviteInfo.allDay);
        const QString orgFormatted = EmailAddress{inviteInfo.organizerName, inviteInfo.organizerEmail}.formatted();
        out.organizer = orgFormatted.isEmpty() ? EmailAddress{m.fromName, m.fromEmail}.formatted() : orgFormatted;
        out.rsvpStatus = findSelfPartStat(parsedEv.attendees, selfEmail);
    }

    if (!dbEv.id.isEmpty()) {
        if (!inviteInfo.valid) {
            out.title = dbEv.title;
            out.timeText = formatInviteTimeRange(dbEv.startMs, dbEv.endMs, dbEv.allDay);
            const QString orgFormatted = EmailAddress{dbEv.organizerName, dbEv.organizerEmail}.formatted();
            out.organizer = orgFormatted.isEmpty() ? EmailAddress{m.fromName, m.fromEmail}.formatted() : orgFormatted;
        }
        const QString dbStatus = dbEv.rsvpStatus.trimmed().toUpper();
        if (!dbStatus.isEmpty()) {
            out.rsvpStatus = dbStatus;
        } else {
            const QString attStatus = findSelfPartStat(dbEv.attendees, selfEmail);
            if (!attStatus.isEmpty())
                out.rsvpStatus = attStatus;
        }
    }

    if (out.rsvpStatus.isEmpty() && inviteInfo.method == "REQUEST")
        out.rsvpStatus = QStringLiteral("NEEDS-ACTION");

    return out;
}

void ThreadMessagesModel::setMessages(const QList<MessageRecord> &messages, const QString &fgHex,
                                      const QString &bgHex, const QString &accentHex, const QString &mutedHex,
                                      int fontSizePx) {
    const bool themeChanged = (m_fgHex != fgHex || m_bgHex != bgHex || m_accentHex != accentHex
                               || m_mutedHex != mutedHex || m_fontSize != fontSizePx);

    if (m_messages.size() == messages.size()) {
        bool sameIds = true;
        for (int i = 0; i < messages.size(); ++i) {
            if (m_messages[i].id != messages[i].id) {
                sameIds = false;
                break;
            }
        }
        if (sameIds) {
            m_fgHex = fgHex;
            m_bgHex = bgHex;
            m_accentHex = accentHex;
            m_mutedHex = mutedHex;
            m_fontSize = fontSizePx;
            for (int i = 0; i < messages.size(); ++i) {
                const MessageInviteSummary nextInv = resolveInvite(messages.at(i));
                const bool invChanged = (i >= m_invites.size() || m_invites.at(i) != nextInv);
                const bool msgChanged = !sameMessageRecord(m_messages.at(i), messages.at(i));
                if (msgChanged || invChanged || themeChanged) {
                    m_messages[i] = messages.at(i);
                    if (i < m_invites.size())
                        m_invites[i] = nextInv;
                    else
                        m_invites.append(nextInv);
                    const QModelIndex idx = index(i);
                    if (!msgChanged && !invChanged && themeChanged)
                        emit dataChanged(idx, idx, {BodyHtmlRole});
                    else
                        emit dataChanged(idx, idx);
                }
            }
            return;
        }
    }

    beginResetModel();
    m_messages = messages;
    m_invites.clear();
    m_invites.reserve(m_messages.size());
    for (const auto &m : m_messages)
        m_invites.append(resolveInvite(m));
    m_fgHex = fgHex;
    m_bgHex = bgHex;
    m_accentHex = accentHex;
    m_mutedHex = mutedHex;
    m_fontSize = fontSizePx;
    m_expandedIds.clear();
    if (!m_messages.isEmpty()) {
        for (const auto &m : m_messages) {
            if (!m.isRead || isDraftMessage(m))
                m_expandedIds.insert(m.id);
        }
        m_expandedIds.insert(m_messages.last().id);
    }
    endResetModel();
}

void ThreadMessagesModel::refreshInvites() {
    for (int i = 0; i < m_messages.size(); ++i) {
        const MessageInviteSummary next = resolveInvite(m_messages.at(i));
        if (i >= m_invites.size()) {
            m_invites.append(next);
        } else if (m_invites.at(i) != next) {
            m_invites[i] = next;
            const QModelIndex idx = index(i);
            emit dataChanged(idx, idx, {HasInviteRole, InviteTitleRole, InviteTimeTextRole,
                                        InviteOrganizerRole, InviteRsvpStatusRole});
        }
    }
}

void ThreadMessagesModel::toggleExpanded(int row) {
    if (row < 0 || row >= m_messages.size())
        return;
    const QString id = m_messages.at(row).id;
    if (m_expandedIds.contains(id))
        m_expandedIds.remove(id);
    else
        m_expandedIds.insert(id);
    const QModelIndex idx = index(row);
    emit dataChanged(idx, idx, {ExpandedRole});
}

void ThreadMessagesModel::setAllExpanded(bool expanded) {
    if (m_messages.isEmpty())
        return;
    m_expandedIds.clear();
    if (expanded) {
        for (const auto &m : m_messages)
            m_expandedIds.insert(m.id);
    }
    emit dataChanged(index(0), index(m_messages.size() - 1), {ExpandedRole});
}

// LabelPickerModel
int LabelPickerModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_filtered.size();
}

QVariant LabelPickerModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_filtered.size())
        return {};
    const auto &it = m_filtered.at(index.row());
    switch (role) {
    case MailboxIdRole: return it.mailboxId;
    case RemoteIdRole: return it.remoteId;
    case NameRole: return it.name;
    case FullPathRole: return it.fullPath;
    case ColorRole: return it.color;
    case CheckedRole: return it.checked;
    case CheckStateRole: return it.checkState;
    default: return {};
    }
}

QHash<int, QByteArray> LabelPickerModel::roleNames() const {
    return {
        {MailboxIdRole, "mailboxId"},
        {RemoteIdRole, "remoteId"},
        {NameRole, "name"},
        {FullPathRole, "fullPath"},
        {ColorRole, "labelColor"},
        {CheckedRole, "checked"},
        {CheckStateRole, "checkState"},
    };
}

void LabelPickerModel::setItems(const QList<LabelPickerItem> &items) {
    if (m_all.size() == items.size()) {
        bool allSame = true;
        bool sameMeta = true;
        for (int i = 0; i < items.size(); ++i) {
            if (!sameLabelPickerItem(m_all.at(i), items.at(i)))
                allSame = false;
            if (!sameLabelPickerMetadata(m_all.at(i), items.at(i))) {
                sameMeta = false;
                break;
            }
        }
        if (allSame)
            return;
        if (sameMeta) {
            m_all = items;
            int filteredIdx = 0;
            for (const auto &it : m_all) {
                if (m_filter.isEmpty() || it.fullPath.toLower().contains(m_filter)
                    || it.name.toLower().contains(m_filter)) {
                    if (filteredIdx < m_filtered.size()) {
                        if (!sameLabelPickerItem(m_filtered.at(filteredIdx), it)) {
                            m_filtered[filteredIdx] = it;
                            const QModelIndex idx = index(filteredIdx);
                            emit dataChanged(idx, idx, {CheckedRole, CheckStateRole});
                        }
                        ++filteredIdx;
                    } else {
                        rebuildFiltered();
                        return;
                    }
                }
            }
            if (filteredIdx == m_filtered.size())
                return;
        }
    }
    m_all = items;
    rebuildFiltered();
}

void LabelPickerModel::setFilter(const QString &query) {
    m_filter = query.trimmed().toLower();
    rebuildFiltered();
}

void LabelPickerModel::rebuildFiltered() {
    beginResetModel();
    m_filtered.clear();
    for (const auto &it : m_all) {
        if (m_filter.isEmpty() || it.fullPath.toLower().contains(m_filter)
            || it.name.toLower().contains(m_filter)) {
            m_filtered << it;
        }
    }
    endResetModel();
}

// AccountsModel
int AccountsModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_accounts.size();
}

QVariant AccountsModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_accounts.size())
        return {};
    const auto &a = m_accounts.at(index.row());
    switch (role) {
    case AccountIdRole: return a.id;
    case ProviderRole: return a.provider;
    case ProviderLabelRole:
        if (a.provider == "fastmail_jmap") return tr("Fastmail (JMAP)");
        if (a.provider == "gmail_oauth") return tr("Gmail (OAuth API)");
        return tr("Gmail (App Password IMAP)");
    case DisplayNameRole: return a.displayName;
    case EmailRole: return a.email;
    case ServerUrlRole: return a.serverUrl;
    case HasAppPasswordRole: return a.hasAppPassword;
    case OAuthClientIdRole: return a.oauthClientId;
    case StatusRole: return a.status;
    case LastErrorRole: return a.lastError;
    case LastSyncTextRole:
        return a.lastSyncAt > 0
                   ? QLocale().toString(QDateTime::fromMSecsSinceEpoch(a.lastSyncAt), QLocale::ShortFormat)
                   : tr("Never");
    default: return {};
    }
}

QHash<int, QByteArray> AccountsModel::roleNames() const {
    return {
        {AccountIdRole, "accountId"},
        {ProviderRole, "provider"},
        {ProviderLabelRole, "providerLabel"},
        {DisplayNameRole, "displayName"},
        {EmailRole, "email"},
        {ServerUrlRole, "serverUrl"},
        {HasAppPasswordRole, "hasAppPassword"},
        {OAuthClientIdRole, "oauthClientId"},
        {StatusRole, "status"},
        {LastErrorRole, "lastError"},
        {LastSyncTextRole, "lastSyncText"},
    };
}

void AccountsModel::setAccounts(const QList<AccountRecord> &accounts) {
    if (m_accounts.size() == accounts.size()) {
        bool sameIds = true;
        for (int i = 0; i < accounts.size(); ++i) {
            if (m_accounts[i].id != accounts[i].id) {
                sameIds = false;
                break;
            }
        }
        if (sameIds) {
            for (int i = 0; i < accounts.size(); ++i) {
                if (!sameAccountRecord(m_accounts[i], accounts[i])) {
                    m_accounts[i] = accounts[i];
                    const QModelIndex idx = index(i);
                    emit dataChanged(idx, idx);
                }
            }
            return;
        }
    }
    beginResetModel();
    m_accounts = accounts;
    endResetModel();
}

// IdentitiesModel
int IdentitiesModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_identities.size();
}

QVariant IdentitiesModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_identities.size())
        return {};
    const auto &i = m_identities.at(index.row());
    switch (role) {
    case IdentityIdRole: return i.id;
    case AccountIdRole: return i.accountId;
    case NameRole: return i.name;
    case EmailRole: return i.email;
    case FormattedRole: return EmailAddress{i.name, i.email}.formatted();
    case SignatureHtmlRole: return i.signatureHtml;
    case IsDefaultRole: return i.isDefault;
    default: return {};
    }
}

QHash<int, QByteArray> IdentitiesModel::roleNames() const {
    return {
        {IdentityIdRole, "identityId"},
        {AccountIdRole, "accountId"},
        {NameRole, "name"},
        {EmailRole, "email"},
        {FormattedRole, "formatted"},
        {SignatureHtmlRole, "signatureHtml"},
        {IsDefaultRole, "isDefault"},
    };
}

void IdentitiesModel::setIdentities(const QList<IdentityRecord> &identities) {
    if (m_identities.size() == identities.size()) {
        bool sameIds = true;
        for (int i = 0; i < identities.size(); ++i) {
            if (m_identities[i].id != identities[i].id) {
                sameIds = false;
                break;
            }
        }
        if (sameIds) {
            for (int i = 0; i < identities.size(); ++i) {
                if (!sameIdentityRecord(m_identities[i], identities[i])) {
                    m_identities[i] = identities[i];
                    const QModelIndex idx = index(i);
                    emit dataChanged(idx, idx);
                }
            }
            return;
        }
    }
    beginResetModel();
    m_identities = identities;
    endResetModel();
}

// ComposeAttachmentsModel
int ComposeAttachmentsModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_paths.size();
}

QVariant ComposeAttachmentsModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_paths.size())
        return {};
    const QFileInfo fi(m_paths.at(index.row()));
    switch (role) {
    case PathRole: return m_paths.at(index.row());
    case FilenameRole: return fi.fileName();
    case SizeTextRole: return formatFileSize(fi.size());
    default: return {};
    }
}

QHash<int, QByteArray> ComposeAttachmentsModel::roleNames() const {
    return {{PathRole, "path"}, {FilenameRole, "filename"}, {SizeTextRole, "sizeText"}};
}

void ComposeAttachmentsModel::setPaths(const QStringList &paths) {
    beginResetModel();
    m_paths = paths;
    endResetModel();
}

// CorrespondentModel
int CorrespondentModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_list.size();
}

QVariant CorrespondentModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_list.size())
        return {};
    const auto &c = m_list.at(index.row());
    switch (role) {
    case NameRole: return c.name;
    case EmailRole: return c.email;
    case DisplayRole: return c.display();
    default: return {};
    }
}

QHash<int, QByteArray> CorrespondentModel::roleNames() const {
    return {{NameRole, "name"}, {EmailRole, "email"}, {DisplayRole, "display"}};
}

void CorrespondentModel::setCorrespondents(const QList<CorrespondentRecord> &list) {
    beginResetModel();
    m_list = list;
    endResetModel();
}
