#pragma once

#include "mail_types.h"

#include <QAbstractListModel>
#include <QSet>
#include <QVariantList>

struct SidebarEntry {
    bool isSectionHeader = false;
    bool isAccountHeader = false;
    QString scope;
    QString accountId;
    QString label;
    QString subLabel;
    QString role;
    QString color;
    QString status;
    int depth = 0;
    int unreadCount = 0;
    bool isCustomLabel = false;
    bool expanded = true;
};

class SidebarModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        IsSectionHeaderRole = Qt::UserRole + 1,
        IsAccountHeaderRole,
        ScopeRole,
        AccountIdRole,
        LabelRole,
        SubLabelRole,
        MailRoleRole,
        ColorRole,
        StatusRole,
        DepthRole,
        UnreadCountRole,
        IsCustomLabelRole,
        ExpandedRole,
    };
    explicit SidebarModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setEntries(const QList<SidebarEntry> &entries);

private:
    QList<SidebarEntry> m_entries;
};

class ThreadListModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        ThreadIdRole = Qt::UserRole + 1,
        AccountIdRole,
        AccountEmailRole,
        ProviderRole,
        SenderTextRole,
        SubjectRole,
        SnippetRole,
        TimeTextRole,
        MessageCountRole,
        UnreadCountRole,
        IsStarredRole,
        HasAttachmentsRole,
        HasDraftRole,
        LabelsRole,
        IsSelectedRole,
        ScamRiskRole,
    };
    explicit ThreadListModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setThreads(const QList<ThreadRecord> &threads);
    void setScamRiskMap(const QHash<QString, QString> &riskMap);
    const QList<ThreadRecord> &threads() const { return m_threads; }
    int indexOfThread(const QString &threadId) const;
    QString threadIdAt(int row) const;
    void setSelectedThreadIds(const QSet<QString> &ids);

private:
    QList<ThreadRecord> m_threads;
    QSet<QString> m_selectedIds;
    QHash<QString, QString> m_scamRisk;
};

class DbStore;

struct MessageInviteSummary {
    bool hasInvite = false;
    QString title;
    QString timeText;
    QString organizer;
    QString rsvpStatus;

    bool operator==(const MessageInviteSummary &o) const {
        return hasInvite == o.hasInvite && title == o.title && timeText == o.timeText
               && organizer == o.organizer && rsvpStatus == o.rsvpStatus;
    }
    bool operator!=(const MessageInviteSummary &o) const { return !(*this == o); }
};

class ThreadMessagesModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        MessageIdRole = Qt::UserRole + 1,
        FromNameRole,
        FromEmailRole,
        ToTextRole,
        CcTextRole,
        BccTextRole,
        DateTextRole,
        SnippetRole,
        BodyTextRole,
        BodyHtmlRole,
        RawBodyHtmlRole,
        IsReadRole,
        IsStarredRole,
        IsDraftRole,
        HasRemoteImagesRole,
        ExpandedRole,
        AttachmentsRole,
        HasInviteRole,
        InviteTitleRole,
        InviteTimeTextRole,
        InviteOrganizerRole,
        InviteRsvpStatusRole,
    };
    explicit ThreadMessagesModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setDbStore(DbStore *db) { m_db = db; }
    void setMessages(const QList<MessageRecord> &messages, const QString &fgHex,
                     const QString &bgHex, const QString &accentHex, const QString &mutedHex,
                     int fontSizePx);
    void refreshInvites();
    void toggleExpanded(int row);
    void setAllExpanded(bool expanded);

private:
    MessageInviteSummary resolveInvite(const MessageRecord &m) const;

    DbStore *m_db = nullptr;
    QList<MessageRecord> m_messages;
    QList<MessageInviteSummary> m_invites;
    QSet<QString> m_expandedIds;
    QString m_fgHex = "#e6e6e9";
    QString m_bgHex = "#0e0e10";
    QString m_accentHex = "#FFD60A";
    QString m_mutedHex = "#8b93a6";
    int m_fontSize = 14;
};

struct LabelPickerItem {
    QString mailboxId;
    QString remoteId;
    QString name;
    QString fullPath;
    QString color;
    bool checked = false;
    int checkState = 0; // 0 = Qt::Unchecked, 1 = Qt::PartiallyChecked, 2 = Qt::Checked
};

class LabelPickerModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        MailboxIdRole = Qt::UserRole + 1,
        RemoteIdRole,
        NameRole,
        FullPathRole,
        ColorRole,
        CheckedRole,
        CheckStateRole,
    };
    explicit LabelPickerModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setItems(const QList<LabelPickerItem> &items);
    void setFilter(const QString &query);

private:
    void rebuildFiltered();

    QList<LabelPickerItem> m_all;
    QList<LabelPickerItem> m_filtered;
    QString m_filter;
};

class AccountsModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        AccountIdRole = Qt::UserRole + 1,
        ProviderRole,
        ProviderLabelRole,
        DisplayNameRole,
        EmailRole,
        ServerUrlRole,
        HasAppPasswordRole,
        OAuthClientIdRole,
        StatusRole,
        LastErrorRole,
        LastSyncTextRole,
    };
    explicit AccountsModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setAccounts(const QList<AccountRecord> &accounts);

private:
    QList<AccountRecord> m_accounts;
};

class IdentitiesModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        IdentityIdRole = Qt::UserRole + 1,
        AccountIdRole,
        NameRole,
        EmailRole,
        FormattedRole,
        SignatureHtmlRole,
        IsDefaultRole,
    };
    explicit IdentitiesModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setIdentities(const QList<IdentityRecord> &identities);
    const QList<IdentityRecord> &identities() const { return m_identities; }

private:
    QList<IdentityRecord> m_identities;
};

class ComposeAttachmentsModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles { PathRole = Qt::UserRole + 1, FilenameRole, SizeTextRole };
    explicit ComposeAttachmentsModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setPaths(const QStringList &paths);
    QStringList paths() const { return m_paths; }

private:
    QStringList m_paths;
};

class CorrespondentModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles { NameRole = Qt::UserRole + 1, EmailRole, DisplayRole };
    explicit CorrespondentModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setCorrespondents(const QList<CorrespondentRecord> &list);

private:
    QList<CorrespondentRecord> m_list;
};
