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
        {LabelsRole, "labels"},
    };
}

void ThreadListModel::setThreads(const QList<ThreadRecord> &threads) {
    beginResetModel();
    m_threads = threads;
    endResetModel();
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
        {DateTextRole, "dateText"},
        {SnippetRole, "snippet"},
        {BodyTextRole, "bodyText"},
        {BodyHtmlRole, "bodyHtml"},
        {RawBodyHtmlRole, "rawBodyHtml"},
        {IsReadRole, "isRead"},
        {IsStarredRole, "isStarred"},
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
            if (!m.isRead)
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
    };
}

void LabelPickerModel::setItems(const QList<LabelPickerItem> &items) {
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
