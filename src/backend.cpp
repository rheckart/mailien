#include "backend.h"
#include "demo_seed.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "html_sanitizer.h"
#include "jmap_provider.h"
#include "mime_codec.h"
#include "portalfilepicker.h"
#include "web_interceptor.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QUuid>
#include <QWindow>
#include <QtWebEngineQuick/QQuickWebEngineProfile>
#include <algorithm>

namespace {

QString colorHex(const QColor &c) {
    return c.name(QColor::HexRgb);
}

QString cleanPlainMessageBody(const MessageRecord &msg) {
    QString raw = !msg.bodyText.trimmed().isEmpty()
                      ? msg.bodyText
                      : HtmlSanitizer::htmlToPlainText(msg.bodyHtml);
    raw.replace("\r\n", "\n");
    raw.replace('\r', '\n');
    static const QRegularExpression multiBlankRe("\n{3,}");
    raw.replace(multiBlankRe, "\n\n");
    return raw.trimmed();
}

QString quotePlainReply(const MessageRecord &msg) {
    const QString dateStr = QDateTime::fromMSecsSinceEpoch(msg.dateMs).toString(Qt::RFC2822Date);
    const QString sender = EmailAddress{msg.fromName, msg.fromEmail}.formatted();
    const QString raw = cleanPlainMessageBody(msg);
    QStringList quotedLines;
    if (!raw.isEmpty()) {
        for (const QString &line : raw.split('\n'))
            quotedLines << (line.trimmed().isEmpty() ? QString(">") : QString("> " + line));
    }
    return QString("\n\nOn %1, %2 wrote:\n%3").arg(dateStr, sender, quotedLines.join('\n'));
}

} // namespace

Backend::Backend(Theme *theme, DbStore *db, SecretStore *secrets, FilePicker *filePicker,
                 bool demoMode, bool webEngineAvail, QObject *parent)
    : QObject(parent),
      m_theme(theme),
      m_db(db),
      m_secrets(secrets),
      m_filePicker(filePicker),
      m_demoMode(demoMode),
      m_webEngineAvailable(webEngineAvail) {
    if (!m_db) {
        const QString dbPath = m_demoMode ? QString(":memory:")
                                          : (QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/mailien.db");
        m_db = new DbStore(dbPath);
        m_db->open();
        m_ownsDb = true;
    }
    if (!m_secrets) {
        if (m_demoMode)
            m_secrets = new InMemorySecretStore();
        else
            m_secrets = new LibsecretStore();
        m_ownsSecrets = true;
    }
    if (!m_filePicker) {
        m_filePicker = new PortalFilePicker(this);
        m_ownsPicker = true;
    }
    if (m_webEngineAvailable) {
        m_interceptor = new MailUrlInterceptor(this);
        m_webProfile = new QQuickWebEngineProfile(this);
        m_webProfile->setOffTheRecord(true);
        m_webProfile->setUrlRequestInterceptor(m_interceptor);
    }

    if (m_demoMode)
        DemoSeed::seed(m_db);
    m_threadMessagesModel.setDbStore(m_db);

    if (m_db) {
        if (m_theme) {
            const QString savedTheme = m_db->setting("theme_mode", "omarchy");
            m_theme->setThemeMode(savedTheme);
        }
        m_remoteImagesDefault = m_db->setting("remote_images_default", "block");
        m_notificationsEnabled = m_db->setting("notifications_enabled", "1") == "1";
    }
    m_defaultMailClient = DesktopIntegration::isDefaultMailClient({}, false);

    m_syncEngine = new SyncEngine(m_db, m_secrets, this);
    m_syncEngine->setNotificationsEnabled(m_notificationsEnabled);

    m_phase2 = new Phase2Manager(m_db, m_secrets, m_syncEngine, m_demoMode, this);
    connect(m_phase2, &Phase2Manager::calendarViewChanged, this, &Backend::calendarViewChanged);
    connect(m_phase2, &Phase2Manager::calendarSyncChanged, this, &Backend::calendarSyncChanged);
    connect(m_phase2, &Phase2Manager::eventEditorChanged, this, &Backend::eventEditorChanged);
    connect(m_phase2, &Phase2Manager::contactsChanged, this, &Backend::contactsChanged);
    connect(m_phase2, &Phase2Manager::contactsSyncChanged, this, &Backend::contactsSyncChanged);
    connect(m_phase2, &Phase2Manager::settingsChanged, this, &Backend::settingsChanged);
    connect(m_phase2, &Phase2Manager::trayAvailableChanged, this, &Backend::trayAvailableChanged);
    connect(m_phase2, &Phase2Manager::showWindowRequested, this, &Backend::showWindowRequested);
    connect(m_phase2, &Phase2Manager::quitRequested, this, &Backend::quitRequested);
    connect(m_phase2, &Phase2Manager::composeRequested, this, [this] { openNewCompose(); });
    connect(m_phase2, &Phase2Manager::switchModuleRequested, this, [this](int idx) { setActiveModule(idx); });
    connect(m_phase2, &Phase2Manager::toastRequested, this, [this](const QString &text) { showToast(text); });
    connect(m_phase2, &Phase2Manager::syncRequested, this, [this] { syncNow(); });
    connect(m_phase2, &Phase2Manager::inviteUpdated, this, [this] { m_threadMessagesModel.refreshInvites(); });
    connect(m_phase2, &Phase2Manager::errorBannerRequested, this,
            [this](const QString &accId, const QString &err, bool needsReauth) {
                m_bannerAccountId = accId;
                m_bannerError = err;
                m_bannerNeedsReauth = needsReauth;
                emit bannerChanged();
            });

    connect(m_syncEngine, &SyncEngine::syncStateChanged, this, &Backend::syncStatusChanged);
    connect(m_syncEngine, &SyncEngine::outboxChanged, this, &Backend::syncStatusChanged);
    connect(m_syncEngine, &SyncEngine::accountsChanged, this, &Backend::refreshAccountsAndIdentities);
    connect(m_syncEngine, &SyncEngine::accountMetadataUpdated, this, [this](const QString &accId) {
        if (m_phase2) {
            m_phase2->reloadAccounts();
            if (!m_demoMode)
                m_phase2->syncAccount(accId);
        }
    });
    connect(m_syncEngine, &SyncEngine::mailboxesChanged, this, &Backend::refreshSidebar);
    connect(m_syncEngine, &SyncEngine::threadsChanged, this, [this] {
        refreshThreads();
        if (m_selectedThreadId.isEmpty() && !m_threadListModel.threads().isEmpty())
            selectThread(m_threadListModel.threads().first().id);
        else
            refreshSelectedThread();
    });
    connect(m_syncEngine, &SyncEngine::accountAuthRequired, this, [this](const QString &accId, const QString &err) {
        m_bannerAccountId = accId;
        m_bannerError = err;
        m_bannerNeedsReauth = true;
        emit bannerChanged();
    });
    connect(m_syncEngine, &SyncEngine::mutationRejected, this, [this](const QString &accId, const QString &err) {
        m_bannerAccountId = accId;
        m_bannerError = err;
        m_bannerNeedsReauth = false;
        emit bannerChanged();
    });

    if (m_theme) {
        connect(m_theme, &Theme::changed, this, &Backend::refreshSelectedThread);
    }

    m_toastTimer.setSingleShot(true);
    m_toastTimer.setInterval(3500);
    connect(&m_toastTimer, &QTimer::timeout, this, [this] {
        m_toastText.clear();
        emit toastChanged();
    });

    m_draftAutosaveTimer.setSingleShot(true);
    m_draftAutosaveTimer.setInterval(1200);
    connect(&m_draftAutosaveTimer, &QTimer::timeout, this, &Backend::saveDraftNow);

    connect(&m_oauth, &GmailOAuth::authUrlGenerated, this, [this](const QString &url) {
        m_oauthAuthUrl = url;
        emit oauthChanged();
    });

    refreshAccountsAndIdentities();
    refreshSidebar();
    refreshThreads();
    if (!m_demoMode) {
        m_syncEngine->reloadAccounts();
        if (m_phase2)
            m_phase2->reloadAccounts();
    }
    if (!m_threadListModel.threads().isEmpty())
        selectThread(m_threadListModel.threads().first().id);

    if (!m_demoMode) {
        m_syncEngine->flushOutbox();
        QTimer::singleShot(300, this, [this] {
            m_syncEngine->syncAll();
            if (m_phase2)
                m_phase2->syncAll();
        });
    }
}

Backend::~Backend() {
    if (m_ownsDb)
        delete m_db;
    if (m_ownsSecrets)
        delete m_secrets;
}

QObject *Backend::urlInterceptor() const {
    return m_interceptor;
}

QQuickWebEngineProfile *Backend::webProfile() const {
    return m_webProfile;
}

bool Backend::hasAccounts() const {
    return m_db && !m_db->accounts().isEmpty();
}

void Backend::setActiveModule(int m) {
    if (m_activeModule != m) {
        m_activeModule = m;
        emit activeModuleChanged();
        if (m_phase2)
            m_phase2->setActiveModule(m);
    }
}

QString Backend::currentScopeTitle() const {
    if (m_currentScope == "unified:inbox") return tr("Inbox");
    if (m_currentScope == "unified:starred") return tr("Starred");
    if (m_currentScope == "unified:sent") return tr("Sent");
    if (m_currentScope == "unified:drafts") return tr("Drafts");
    if (m_currentScope == "unified:archive") return tr("Archive");
    if (m_currentScope == "unified:trash") return tr("Trash");
    if (m_currentScope.startsWith("mailbox:") && m_db) {
        const auto mb = m_db->mailbox(m_currentScope.mid(8));
        if (!mb.name.isEmpty())
            return mb.fullPath;
    }
    return tr("Mail");
}

void Backend::setSearchQuery(const QString &q) {
    if (m_searchQuery != q) {
        m_searchQuery = q;
        emit selectionChanged();
        refreshThreads();
    }
}

void Backend::selectScope(const QString &scope) {
    const QString targetScope = scope;
    if (m_currentScope != targetScope) {
        m_currentScope = targetScope;
        emit selectionChanged();
        refreshThreads();
        if (!m_threadListModel.threads().isEmpty())
            selectThread(m_threadListModel.threads().first().id);
        else
            selectThread({});
        if (!m_demoMode && m_db && targetScope.startsWith("mailbox:")) {
            const MailboxRecord mb = m_db->mailbox(targetScope.mid(8));
            if (!mb.remoteId.isEmpty())
                m_syncEngine->syncMailbox(mb.accountId, mb.remoteId);
        }
    }
}

void Backend::setFilter(const QString &filter) {
    if (m_currentFilter != filter) {
        m_currentFilter = filter;
        emit selectionChanged();
        refreshThreads();
    }
}

void Backend::toggleAccountExpanded(const QString &accountId) {
    if (m_collapsedAccounts.contains(accountId))
        m_collapsedAccounts.remove(accountId);
    else
        m_collapsedAccounts.insert(accountId);
    refreshSidebar();
}

void Backend::refreshSidebar() {
    if (!m_db)
        return;

    QList<SidebarEntry> entries;
    entries << SidebarEntry{true, false, {}, {}, tr("Unified"), {}, {}, {}, {}, 0, 0, false, true};
    auto addUnified = [&](const QString &scope, const QString &label, const QString &role) {
        entries << SidebarEntry{false, false, scope, {}, label, {}, role, {}, {}, 0,
                                m_db->unifiedUnreadCount(role), false, true};
    };
    addUnified("unified:inbox", tr("Inbox"), "inbox");
    addUnified("unified:starred", tr("Starred"), "starred");
    addUnified("unified:sent", tr("Sent"), "sent");
    addUnified("unified:drafts", tr("Drafts"), "drafts");
    addUnified("unified:archive", tr("Archive"), "archive");
    addUnified("unified:trash", tr("Trash"), "trash");

    const auto accs = m_db->accounts();
    for (const auto &acc : accs) {
        const bool expanded = !m_collapsedAccounts.contains(acc.id);
        SidebarEntry hdr;
        hdr.isAccountHeader = true;
        hdr.accountId = acc.id;
        hdr.label = m_db->accountDisplayEmail(acc);
        hdr.subLabel = acc.provider == "fastmail_jmap" ? "JMAP"
                     : (acc.provider == "gmail_oauth" ? "Gmail" : "IMAP");
        hdr.status = acc.status;
        hdr.expanded = expanded;
        entries << hdr;

        if (!expanded)
            continue;

        const auto mbs = m_db->mailboxes(acc.id);
        bool insertedLabelsHdr = false;
        for (const auto &mb : mbs) {
            if ((mb.role == "memos" || mb.role == "snoozed" || mb.role == "scheduled")
                && mb.totalCount == 0 && mb.unreadCount == 0) {
                continue;
            }
            if (mb.role.isEmpty() && !insertedLabelsHdr) {
                insertedLabelsHdr = true;
                entries << SidebarEntry{true, false, {}, acc.id, tr("Labels"), {}, {}, {}, {}, 0, 0, false, true};
            }
            SidebarEntry item;
            item.scope = "mailbox:" + mb.id;
            item.accountId = acc.id;
            item.label = mb.name;
            item.role = mb.role;
            item.color = mb.color;
            item.depth = mb.depth;
            item.unreadCount = mb.unreadCount;
            item.isCustomLabel = mb.role.isEmpty();
            entries << item;
        }
    }
    m_sidebarModel.setEntries(entries);
    if (m_phase2)
        m_phase2->syncTrayUnreadCount();
}

void Backend::refreshThreads() {
    if (!m_db)
        return;
    const auto list = m_db->queryThreads(m_currentScope, m_currentFilter, m_searchQuery, 200, 0);
    m_threadListModel.setThreads(list);
}

void Backend::selectThread(const QString &threadId) {
    const QString tid = threadId;
    if (m_selectedThreadId == tid && !tid.isEmpty()) {
        refreshSelectedThread();
        return;
    }
    m_selectedThreadId = tid;
    refreshSelectedThread();
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();

    if (!tid.isEmpty() && m_db) {
        const auto tr = m_db->thread(tid);
        if (tr.unreadCount > 0) {
            m_syncEngine->queueAndExecuteMutation(tid, "mark_read");
        }
        if (!m_demoMode) {
            for (const auto &msg : m_db->threadMessages(tid)) {
                const bool emptyBody = msg.bodyHtml.isEmpty() && msg.bodyText.isEmpty();
                bool needsCidFetch = false;
                if (!emptyBody && !m_inlineFetchAttempted.contains(msg.id)
                    && msg.bodyHtml.contains("cid:", Qt::CaseInsensitive)) {
                    for (const auto &att : msg.attachments) {
                        if (!att.contentId.isEmpty() && !att.blobId.isEmpty()) {
                            needsCidFetch = true;
                            break;
                        }
                    }
                }
                if (emptyBody || needsCidFetch) {
                    if (needsCidFetch)
                        m_inlineFetchAttempted.insert(msg.id);
                    m_syncEngine->fetchMessageBody(msg.id, [this, tid](bool ok, const QString &) {
                        if (ok && m_selectedThreadId == tid)
                            refreshSelectedThread();
                    });
                }
                for (const auto &att : msg.attachments) {
                    const bool isCal = att.mimeType.contains("text/calendar", Qt::CaseInsensitive)
                                       || att.mimeType.contains("application/ics", Qt::CaseInsensitive)
                                       || att.filename.endsWith(".ics", Qt::CaseInsensitive);
                    if (!isCal || m_inviteFetchAttempted.contains(att.id)
                        || att.sizeBytes > 512 * 1024) {
                        continue;
                    }
                    QString safeId = att.id;
                    safeId.replace('/', '_');
                    const QString inviteDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/invites";
                    const QString destPath = inviteDir + "/" + safeId + ".ics";
                    const bool alreadyCached = (!att.localCachePath.isEmpty() && QFile::exists(att.localCachePath))
                                               || QFile::exists(destPath);
                    if (alreadyCached)
                        continue;
                    m_inviteFetchAttempted.insert(att.id);
                    QDir().mkpath(inviteDir);
                    m_syncEngine->downloadAttachment(att.id, destPath, [this, tid](bool ok, const QString &) {
                        if (ok && m_selectedThreadId == tid)
                            refreshSelectedThread();
                    });
                }
            }
        }
    }
}

void Backend::selectThreadByIndex(int row) {
    const QString tid = m_threadListModel.threadIdAt(row);
    if (!tid.isEmpty())
        selectThread(tid);
}

void Backend::refreshSelectedThread() {
    if (!m_db || m_selectedThreadId.isEmpty()) {
        m_selectedThread = ThreadRecord();
        m_threadMessagesModel.setMessages({}, "#e6e6e9", "#0e0e10", "#FFD60A", "#8b93a6", 14);
        m_labelPickerModel.setItems({});
        emit selectedThreadChanged();
        return;
    }
    m_selectedThread = m_db->thread(m_selectedThreadId);
    const auto msgs = m_db->threadMessages(m_selectedThreadId);
    const QString fg = m_theme ? colorHex(m_theme->foreground()) : QString("#e6e6e9");
    const QString bg = m_theme ? colorHex(m_theme->background()) : QString("#0e0e10");
    const QString acc = m_theme ? colorHex(m_theme->accent()) : QString("#FFD60A");
    const QString mut = m_theme ? colorHex(m_theme->textMuted()) : QString("#8b93a6");
    const int sz = m_theme ? m_theme->textSize() + 1 : 14;
    m_threadMessagesModel.setMessages(msgs, fg, bg, acc, mut, sz);
    refreshLabelPicker();
    emit selectedThreadChanged();
}

void Backend::refreshLabelPicker() {
    if (!m_db || m_selectedThread.id.isEmpty()) {
        m_labelPickerModel.setItems({});
        return;
    }
    QSet<QString> activeRemote;
    for (const auto &lb : m_selectedThread.labels)
        activeRemote.insert(lb.remoteId);

    QList<LabelPickerItem> items;
    for (const auto &mb : m_db->mailboxes(m_selectedThread.accountId)) {
        if (!mb.role.isEmpty())
            continue;
        items << LabelPickerItem{mb.id, mb.remoteId, mb.name, mb.fullPath, mb.color,
                                 activeRemote.contains(mb.remoteId)};
    }
    m_labelPickerModel.setItems(items);
}

void Backend::setLabelPickerFilter(const QString &query) {
    m_labelPickerModel.setFilter(query);
}

void Backend::toggleThreadMessageExpanded(int row) {
    m_threadMessagesModel.toggleExpanded(row);
}

bool Backend::selectedThreadInTrash() const {
    for (const auto &lb : m_selectedThread.labels)
        if (lb.role == "trash")
            return true;
    return false;
}

bool Backend::selectedThreadInInbox() const {
    for (const auto &lb : m_selectedThread.labels)
        if (lb.role == "inbox")
            return true;
    return false;
}

QVariantList Backend::selectedThreadLabels() const {
    QVariantList out;
    for (const auto &lb : m_selectedThread.labels) {
        if (!lb.role.isEmpty())
            continue;
        QVariantMap m;
        m.insert("id", lb.id);
        m.insert("remoteId", lb.remoteId);
        m.insert("name", lb.name);
        m.insert("fullPath", lb.fullPath);
        m.insert("color", lb.color);
        out << m;
    }
    return out;
}

void Backend::mutateAndAdvance(const QString &opType) {
    if (m_selectedThreadId.isEmpty())
        return;
    const int oldIdx = m_threadListModel.indexOfThread(m_selectedThreadId);
    m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, opType);
    if (m_threadListModel.indexOfThread(m_selectedThreadId) < 0) {
        const auto &threads = m_threadListModel.threads();
        if (threads.isEmpty()) {
            selectThread({});
        } else {
            const int nextIdx = std::min(std::max(oldIdx, 0), static_cast<int>(threads.size() - 1));
            selectThread(threads.at(nextIdx).id);
        }
    }
}

void Backend::archiveSelected() {
    mutateAndAdvance("archive");
}

void Backend::trashSelected() {
    if (m_selectedThreadId.isEmpty())
        return;
    mutateAndAdvance(selectedThreadInTrash() ? QString("purge") : QString("trash"));
}

void Backend::purgeSelected() {
    mutateAndAdvance("purge");
}

void Backend::untrashSelected() {
    mutateAndAdvance("untrash");
}

void Backend::markSpamSelected() {
    mutateAndAdvance("spam");
}

void Backend::toggleReadSelected() {
    if (m_selectedThreadId.isEmpty())
        return;
    const QString op = (m_selectedThread.unreadCount > 0) ? "mark_read" : "mark_unread";
    m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, op);
}

void Backend::toggleStarSelected() {
    if (m_selectedThreadId.isEmpty())
        return;
    const QString op = m_selectedThread.isStarred ? "unstar" : "star";
    m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, op);
}

void Backend::toggleLabelOnSelected(const QString &remoteLabelId) {
    if (m_selectedThreadId.isEmpty() || remoteLabelId.isEmpty())
        return;
    bool hasLabel = false;
    for (const auto &lb : m_selectedThread.labels) {
        if (lb.remoteId == remoteLabelId) {
            hasLabel = true;
            break;
        }
    }
    m_syncEngine->queueAndExecuteMutation(m_selectedThreadId,
                                          hasLabel ? QString("remove_label") : QString("add_label"),
                                          remoteLabelId);
}

bool Backend::remoteImagesShown() const {
    return m_remoteImagesDefault == "allow" || m_allowedRemoteThreads.contains(m_selectedThreadId);
}

void Backend::updateInterceptorRemotePolicy() {
    if (m_interceptor)
        m_interceptor->setAllowRemote(remoteImagesShown());
}

void Backend::allowRemoteImagesForThread() {
    if (m_selectedThreadId.isEmpty())
        return;
    m_allowedRemoteThreads.insert(m_selectedThreadId);
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
    refreshSelectedThread();
}

void Backend::saveAttachment(const QString &attachmentId, const QString &filename) {
    if (!m_filePicker)
        return;
    QWindow *win = qApp->allWindows().isEmpty() ? nullptr : qApp->allWindows().first();
    m_filePicker->saveFile(win, tr("Save Attachment"), filename, [this, attachmentId](const QString &path) {
        if (path.isEmpty())
            return;
        m_syncEngine->downloadAttachment(attachmentId, path, [this, path](bool ok, const QString &err) {
            if (ok)
                showToast(tr("Saved to %1").arg(path));
            else
                showToast(err);
        });
    });
}

void Backend::openAttachment(const QString &attachmentId, const QString &filename) {
    const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/attachments";
    QDir().mkpath(cacheDir);
    const QString safeName = filename.isEmpty() ? QString("attachment") : filename;
    const QString dest = cacheDir + "/" + safeName;
    m_syncEngine->downloadAttachment(attachmentId, dest, [this, dest](bool ok, const QString &err) {
        if (ok)
            QDesktopServices::openUrl(QUrl::fromLocalFile(dest));
        else
            showToast(err);
    });
}

void Backend::openExternalLink(const QString &url) {
    const QUrl u(url);
    const QString scheme = u.scheme().toLower();
    if (scheme == "http" || scheme == "https")
        QDesktopServices::openUrl(u);
    else if (scheme == "mailto")
        openMailto(url);
}

// Composer
QString Backend::activeComposeHtmlBodyWithSignature(const IdentityRecord &id) const {
    const QString sigText = HtmlSanitizer::htmlToPlainText(id.signatureHtml).trimmed();
    if (sigText.isEmpty())
        return {};
    return "\n\n-- \n" + sigText;
}

void Backend::openNewCompose() {
    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeTo.clear();
    m_composeCc.clear();
    m_composeBcc.clear();
    m_composeSubject.clear();
    m_composeReplyToMessageId.clear();
    m_composeThreadRemoteId.clear();
    m_composeAttachmentsModel.setPaths({});
    m_composeError.clear();
    m_composeDraftSavedText.clear();

    const auto ids = m_identitiesModel.identities();
    m_composeIdentityIndex = ids.isEmpty() ? -1 : 0;
    m_composeAccountId = ids.isEmpty() ? QString() : ids.first().accountId;
    m_composeBodyHtml = ids.isEmpty() ? QString() : activeComposeHtmlBodyWithSignature(ids.first());
    m_composeOpen = true;
    emit composeChanged();
}

void Backend::openReply(bool replyAll) {
    if (!m_db || m_selectedThreadId.isEmpty())
        return;
    const auto msgs = m_db->threadMessages(m_selectedThreadId);
    if (msgs.isEmpty())
        return;
    const MessageRecord &last = msgs.last();

    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeReplyToMessageId = last.rfcMessageId;
    m_composeThreadRemoteId = last.remoteThreadId;
    m_composeAttachmentsModel.setPaths({});
    m_composeError.clear();
    m_composeDraftSavedText.clear();

    QString subj = last.subject;
    if (!subj.startsWith("Re:", Qt::CaseInsensitive))
        subj = "Re: " + subj;
    m_composeSubject = subj;

    const auto ids = m_identitiesModel.identities();
    int pickedIdx = 0;
    for (int i = 0; i < ids.size(); ++i) {
        if (ids[i].accountId == last.accountId && ids[i].isDefault) {
            pickedIdx = i;
            break;
        }
    }
    m_composeIdentityIndex = ids.isEmpty() ? -1 : pickedIdx;
    m_composeAccountId = last.accountId;

    QStringList toList;
    if (!last.fromEmail.isEmpty())
        toList << EmailAddress{last.fromName, last.fromEmail}.formatted();
    m_composeTo = toList.join(", ");

    QStringList ccList;
    if (replyAll) {
        const QString myEmail = (pickedIdx >= 0 && pickedIdx < ids.size()) ? ids[pickedIdx].email.toLower() : QString();
        for (const auto &a : last.to + last.cc) {
            if (a.email.toLower() != myEmail && a.email.toLower() != last.fromEmail.toLower())
                ccList << a.formatted();
        }
    }
    m_composeCc = ccList.join(", ");
    m_composeBcc.clear();

    const QString sig = (pickedIdx >= 0 && pickedIdx < ids.size()) ? activeComposeHtmlBodyWithSignature(ids[pickedIdx]) : QString();
    m_composeBodyHtml = sig + quotePlainReply(last);
    m_composeOpen = true;
    emit composeChanged();
}

void Backend::openForward() {
    if (!m_db || m_selectedThreadId.isEmpty())
        return;
    const auto msgs = m_db->threadMessages(m_selectedThreadId);
    if (msgs.isEmpty())
        return;
    const MessageRecord &last = msgs.last();

    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeReplyToMessageId.clear();
    m_composeThreadRemoteId.clear();
    m_composeAttachmentsModel.setPaths({});
    m_composeError.clear();
    m_composeDraftSavedText.clear();

    QString subj = last.subject;
    if (!subj.startsWith("Fwd:", Qt::CaseInsensitive))
        subj = "Fwd: " + subj;
    m_composeSubject = subj;
    m_composeTo.clear();
    m_composeCc.clear();
    m_composeBcc.clear();

    const auto ids = m_identitiesModel.identities();
    int pickedIdx = 0;
    for (int i = 0; i < ids.size(); ++i) {
        if (ids[i].accountId == last.accountId && ids[i].isDefault) {
            pickedIdx = i;
            break;
        }
    }
    m_composeIdentityIndex = ids.isEmpty() ? -1 : pickedIdx;
    m_composeAccountId = last.accountId;

    const QString sig = (pickedIdx >= 0 && pickedIdx < ids.size()) ? activeComposeHtmlBodyWithSignature(ids[pickedIdx]) : QString();
    const QString fwdBody = cleanPlainMessageBody(last);
    m_composeBodyHtml = sig + QString("\n\n---------- Forwarded message ----------\nFrom: %1\nSubject: %2\n\n%3")
                                  .arg(EmailAddress{last.fromName, last.fromEmail}.formatted(),
                                       last.subject, fwdBody);
    m_composeOpen = true;
    emit composeChanged();
}

void Backend::openMailto(const QString &uri) {
    const MailtoData data = DesktopIntegration::parseMailtoUri(uri);
    openNewCompose();
    if (!data.valid)
        return;
    m_composeTo = data.to.join(", ");
    m_composeCc = data.cc.join(", ");
    m_composeBcc = data.bcc.join(", ");
    m_composeSubject = data.subject;
    if (!data.body.isEmpty())
        m_composeBodyHtml = data.body + "\n\n" + m_composeBodyHtml;
    emit composeChanged();
}

void Backend::closeCompose() {
    saveDraftNow();
    m_composeOpen = false;
    emit composeChanged();
}

void Backend::discardCompose() {
    m_draftAutosaveTimer.stop();
    if (m_db && !m_composeDraftId.isEmpty())
        m_db->deleteDraft(m_composeDraftId);
    m_composeOpen = false;
    m_composeDraftSavedText.clear();
    emit composeChanged();
}

void Backend::scheduleDraftAutosave() {
    if (m_composeOpen)
        m_draftAutosaveTimer.start();
}

void Backend::saveDraftNow() {
    if (!m_db || m_composeAccountId.isEmpty())
        return;
    if (m_composeTo.trimmed().isEmpty() && m_composeSubject.trimmed().isEmpty()
        && m_composeBodyHtml.trimmed().isEmpty()) {
        return;
    }

    DraftRecord d;
    d.id = m_composeDraftId;
    d.accountId = m_composeAccountId;
    const auto ids = m_identitiesModel.identities();
    if (m_composeIdentityIndex >= 0 && m_composeIdentityIndex < ids.size())
        d.identityId = ids[m_composeIdentityIndex].id;
    d.replyToMessageId = m_composeReplyToMessageId;
    d.threadRemoteId = m_composeThreadRemoteId;
    d.to = MimeCodec::parseAddressList(m_composeTo);
    d.cc = MimeCodec::parseAddressList(m_composeCc);
    d.bcc = MimeCodec::parseAddressList(m_composeBcc);
    d.subject = m_composeSubject;
    d.bodyText = m_composeBodyHtml;
    d.bodyHtml = HtmlSanitizer::composeTextToHtml(m_composeBodyHtml);
    d.attachmentPaths = m_composeAttachmentsModel.paths();
    d.updatedAt = QDateTime::currentMSecsSinceEpoch();
    m_db->saveDraft(d);
    m_composeDraftSavedText = tr("Draft saved locally");
    emit composeChanged();
}

void Backend::setComposeIdentityIndex(int idx) {
    const auto ids = m_identitiesModel.identities();
    if (idx >= 0 && idx < ids.size() && idx != m_composeIdentityIndex) {
        m_composeIdentityIndex = idx;
        m_composeAccountId = ids[idx].accountId;
        emit composeChanged();
    }
}

void Backend::setComposeTo(const QString &v) {
    if (m_composeTo != v) {
        m_composeTo = v;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeCc(const QString &v) {
    if (m_composeCc != v) {
        m_composeCc = v;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeBcc(const QString &v) {
    if (m_composeBcc != v) {
        m_composeBcc = v;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeSubject(const QString &v) {
    if (m_composeSubject != v) {
        m_composeSubject = v;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeBodyHtml(const QString &v) {
    if (m_composeBodyHtml != v) {
        m_composeBodyHtml = v;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::addComposeAttachment() {
    if (!m_filePicker)
        return;
    QWindow *win = qApp->allWindows().isEmpty() ? nullptr : qApp->allWindows().first();
    m_filePicker->openFiles(win, tr("Attach Files"), true, {}, [this](const QStringList &paths) {
        if (paths.isEmpty())
            return;
        QStringList cur = m_composeAttachmentsModel.paths();
        for (const QString &p : paths)
            if (!cur.contains(p))
                cur << p;
        m_composeAttachmentsModel.setPaths(cur);
        scheduleDraftAutosave();
    });
}

void Backend::removeComposeAttachment(int index) {
    QStringList cur = m_composeAttachmentsModel.paths();
    if (index >= 0 && index < cur.size()) {
        cur.removeAt(index);
        m_composeAttachmentsModel.setPaths(cur);
        scheduleDraftAutosave();
    }
}

void Backend::sendCompose() {
    const auto toAddrs = MimeCodec::parseAddressList(m_composeTo);
    const auto ccAddrs = MimeCodec::parseAddressList(m_composeCc);
    const auto bccAddrs = MimeCodec::parseAddressList(m_composeBcc);
    if (toAddrs.isEmpty() && ccAddrs.isEmpty() && bccAddrs.isEmpty()) {
        m_composeError = tr("Add at least one recipient before sending.");
        emit composeChanged();
        return;
    }
    const auto ids = m_identitiesModel.identities();
    if (m_composeIdentityIndex < 0 || m_composeIdentityIndex >= ids.size()) {
        m_composeError = tr("No sending account or identity configured.");
        emit composeChanged();
        return;
    }

    const IdentityRecord identity = ids[m_composeIdentityIndex];
    DraftRecord draft;
    draft.id = m_composeDraftId;
    draft.accountId = identity.accountId;
    draft.identityId = identity.id;
    draft.replyToMessageId = m_composeReplyToMessageId;
    draft.threadRemoteId = m_composeThreadRemoteId;
    draft.to = toAddrs;
    draft.cc = ccAddrs;
    draft.bcc = bccAddrs;
    draft.subject = m_composeSubject;
    draft.bodyText = m_composeBodyHtml;
    draft.bodyHtml = HtmlSanitizer::composeTextToHtml(m_composeBodyHtml);
    draft.attachmentPaths = m_composeAttachmentsModel.paths();

    m_composeSending = true;
    m_composeError.clear();
    emit composeChanged();

    m_syncEngine->sendDraft(draft, identity, [this](bool ok, const QString &err) {
        m_composeSending = false;
        if (ok) {
            m_composeOpen = false;
            showToast(tr("Message sent"));
        } else {
            m_composeError = err;
        }
        emit composeChanged();
    });
}

void Backend::searchCorrespondents(const QString &query) {
    if (!m_db)
        return;
    m_correspondentModel.setCorrespondents(m_db->searchCorrespondents(query, 12));
}

// Settings & Accounts
void Backend::setSettingsOpen(bool open) {
    if (m_settingsOpen != open) {
        m_settingsOpen = open;
        if (open) {
            m_accountTestResult.clear();
            emit accountTestChanged();
        }
        emit settingsChanged();
    }
}

void Backend::setSettingsTab(int tab) {
    if (m_settingsTab != tab) {
        m_settingsTab = tab;
        emit settingsChanged();
    }
}

void Backend::refreshAccountsAndIdentities() {
    if (!m_db)
        return;
    QList<AccountRecord> accounts = m_db->accounts();
    for (AccountRecord &acc : accounts)
        acc.email = m_db->accountDisplayEmail(acc);
    m_accountsModel.setAccounts(accounts);
    m_identitiesModel.setIdentities(m_db->allIdentities());
    if (m_phase2)
        m_phase2->refreshAccountLabels();
    emit accountsChanged();
}

void Backend::addFastmailAccount(const QString &displayName, const QString &email,
                                   const QString &jmapToken, const QString &appPassword,
                                   const QString &serverUrl) {
    if (email.trimmed().isEmpty() || jmapToken.trimmed().isEmpty()) {
        m_accountTestOk = false;
        m_accountTestResult = tr("Email and Fastmail JMAP API Token are required.");
        emit accountTestChanged();
        return;
    }

    AccountRecord acc;
    acc.id = "fm_" + QUuid::createUuid().toString(QUuid::Id128).left(12);
    acc.provider = "fastmail_jmap";
    acc.displayName = displayName.trimmed().isEmpty() ? email.trimmed() : displayName.trimmed();
    acc.email = email.trimmed();
    acc.serverUrl = serverUrl.trimmed().isEmpty() ? QString("https://api.fastmail.com/jmap/session") : serverUrl.trimmed();
    acc.caldavUrl = "https://caldav.fastmail.com";
    acc.carddavUrl = "https://carddav.fastmail.com";
    acc.hasAppPassword = !appPassword.trimmed().isEmpty();

    QString secErr;
    m_secrets->storeSecret(acc.id, "jmap_token", jmapToken.trimmed(), &secErr);
    if (!appPassword.trimmed().isEmpty())
        m_secrets->storeSecret(acc.id, "fastmail_app_password", appPassword.trimmed(), &secErr);

    m_accountTestBusy = true;
    m_accountTestResult = tr("Testing Fastmail JMAP connection...");
    m_accountTestOk = false;
    emit accountTestChanged();

    auto *probe = new JmapProvider(acc, nullptr, m_secrets, this);
    probe->testConnection([this, acc, probe](bool ok, const QString &err, bool) {
        probe->deleteLater();
        m_accountTestBusy = false;
        if (!ok) {
            m_secrets->deleteAllForAccount(acc.id);
            m_accountTestOk = false;
            m_accountTestResult = err;
            emit accountTestChanged();
            return;
        }
        m_db->upsertAccount(acc);
        refreshAccountsAndIdentities();
        refreshSidebar();
        m_syncEngine->reloadAccounts();
        m_syncEngine->syncAccount(acc.id);
        if (m_phase2) {
            m_phase2->reloadAccounts(acc.id);
            if (!m_demoMode)
                m_phase2->syncAccount(acc.id);
        }
        m_accountTestOk = true;
        m_accountTestResult = tr("Connected Fastmail account %1.").arg(acc.email);
        emit accountTestChanged();
    });
}

void Backend::updateFastmailAppPassword(const QString &accountId, const QString &appPassword) {
    if (!m_db || !m_secrets || accountId.isEmpty())
        return;
    AccountRecord acc = m_db->account(accountId);
    if (acc.id.isEmpty())
        return;

    const QString trimmed = appPassword.trimmed();
    if (trimmed.isEmpty()) {
        m_secrets->storeSecret(accountId, "fastmail_app_password", QString());
        acc.hasAppPassword = false;
        m_db->upsertAccount(acc);
        refreshAccountsAndIdentities();
        if (m_phase2)
            m_phase2->reloadAccounts(accountId);
        return;
    }

    QString secErr;
    if (!m_secrets->storeSecret(accountId, "fastmail_app_password", trimmed, &secErr)) {
        m_accountTestOk = false;
        m_accountTestResult = secErr;
        emit accountTestChanged();
        return;
    }
    if (acc.caldavUrl.isEmpty())
        acc.caldavUrl = QStringLiteral("https://caldav.fastmail.com");
    if (acc.carddavUrl.isEmpty())
        acc.carddavUrl = QStringLiteral("https://carddav.fastmail.com");
    acc.hasAppPassword = true;
    m_db->upsertAccount(acc);
    refreshAccountsAndIdentities();
    if (m_phase2) {
        m_phase2->reloadAccounts(accountId);
        if (!m_demoMode)
            m_phase2->syncAccount(accountId);
    }
    showToast(QStringLiteral("App password updated"));
}

void Backend::addGmailImapAccount(const QString &displayName, const QString &email,
                                    const QString &appPassword) {
    if (email.trimmed().isEmpty() || appPassword.trimmed().isEmpty()) {
        m_accountTestOk = false;
        m_accountTestResult = tr("Gmail address and App Password are required.");
        emit accountTestChanged();
        return;
    }

    AccountRecord acc;
    acc.id = "gm_imap_" + QUuid::createUuid().toString(QUuid::Id128).left(10);
    acc.provider = "gmail_imap";
    acc.displayName = displayName.trimmed().isEmpty() ? email.trimmed() : displayName.trimmed();
    acc.email = email.trimmed();
    acc.hasAppPassword = true;

    QString secErr;
    m_secrets->storeSecret(acc.id, "gmail_app_password", appPassword.trimmed(), &secErr);

    m_accountTestBusy = true;
    m_accountTestResult = tr("Testing Gmail IMAP connection...");
    m_accountTestOk = false;
    emit accountTestChanged();

    auto *probe = new GmailImapProvider(acc, nullptr, m_secrets, this);
    probe->testConnection([this, acc, probe](bool ok, const QString &err, bool) {
        probe->deleteLater();
        m_accountTestBusy = false;
        if (!ok) {
            m_secrets->deleteAllForAccount(acc.id);
            m_accountTestOk = false;
            m_accountTestResult = err;
            emit accountTestChanged();
            return;
        }
        m_db->upsertAccount(acc);
        refreshAccountsAndIdentities();
        refreshSidebar();
        m_syncEngine->reloadAccounts();
        m_syncEngine->syncAccount(acc.id);
        m_accountTestOk = true;
        m_accountTestResult = tr("Connected Gmail IMAP account %1.").arg(acc.email);
        emit accountTestChanged();
    });
}

void Backend::importGoogleOAuthJson() {
    if (!m_filePicker)
        return;
    QWindow *win = qApp->allWindows().isEmpty() ? nullptr : qApp->allWindows().first();
    m_filePicker->openFiles(win, tr("Select Google OAuth Client JSON"), false, {"*.json"},
                            [this](const QStringList &paths) {
                                if (paths.isEmpty())
                                    return;
                                QFile f(paths.first());
                                if (!f.open(QIODevice::ReadOnly)) {
                                    m_oauthStatusText = f.errorString();
                                    emit oauthChanged();
                                    return;
                                }
                                QString id, secret, err;
                                if (!GmailOAuth::parseClientJson(f.readAll(), &id, &secret, &err)) {
                                    m_oauthStatusText = err;
                                    emit oauthChanged();
                                    return;
                                }
                                m_importedOAuthClientId = id;
                                m_importedOAuthClientSecret = secret;
                                m_oauthStatusText = tr("Loaded OAuth client ID %1").arg(id.left(24) + "...");
                                emit oauthChanged();
                            });
}

void Backend::startGoogleOAuthSignIn(const QString &clientId, const QString &clientSecret,
                                     bool includeCalendarContacts) {
    m_oauthBusy = true;
    m_oauthStatusText = tr("Waiting for Google sign-in in your browser...");
    m_oauthAuthUrl.clear();
    emit oauthChanged();
    showToast(m_oauthStatusText);

    m_oauth.startAuthFlow(
        clientId, clientSecret, includeCalendarContacts,
        [this, clientId = clientId.trimmed(), clientSecret = clientSecret.trimmed(),
         includeCalendarContacts](const GoogleOAuthResult &res) {
            m_oauthBusy = false;
            if (!res.ok) {
                m_oauthStatusText = res.errorText;
                emit oauthChanged();
                showToast(m_oauthStatusText);
                return;
            }
            if (res.refreshToken.isEmpty()) {
                m_oauthStatusText = tr("Google did not return a refresh token. Revoke prior app consent and try again.");
                emit oauthChanged();
                showToast(m_oauthStatusText);
                return;
            }

            // Reconnect existing account if same email already exists as gmail_oauth.
            AccountRecord acc;
            for (const auto &existing : m_db->accounts()) {
                if (existing.provider == "gmail_oauth"
                    && existing.email.compare(res.email, Qt::CaseInsensitive) == 0) {
                    acc = existing;
                    break;
                }
            }
            if (acc.id.isEmpty())
                acc.id = "gm_api_" + QUuid::createUuid().toString(QUuid::Id128).left(10);
            acc.provider = "gmail_oauth";
            acc.email = res.email;
            acc.displayName = res.name.isEmpty() ? res.email : res.name;
            acc.oauthClientId = clientId;
            acc.status = "ok";
            acc.lastError.clear();
            {
                QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
                extra.insert(QStringLiteral("calendarContacts"), includeCalendarContacts);
                acc.extraJson = QString::fromUtf8(QJsonDocument(extra).toJson(QJsonDocument::Compact));
            }

            const QString clientJson = QString::fromUtf8(
                QJsonDocument(QJsonObject{{"installed", QJsonObject{{"client_id", clientId}, {"client_secret", clientSecret}}}})
                    .toJson(QJsonDocument::Compact));
            m_secrets->storeSecret(acc.id, "gmail_oauth_client", clientJson);
            m_secrets->storeSecret(acc.id, "gmail_refresh_token", res.refreshToken);
            m_secrets->storeSecret(acc.id, "gmail_access_token", res.accessToken);

            m_db->upsertAccount(acc);
            if (m_bannerAccountId == acc.id)
                dismissBanner();
            refreshAccountsAndIdentities();
            refreshSidebar();
            m_syncEngine->reloadAccounts();
            m_syncEngine->syncAccount(acc.id);
            m_syncEngine->flushOutbox(acc.id);
            if (m_phase2) {
                m_phase2->reloadAccounts(acc.id);
                if (!m_demoMode)
                    m_phase2->syncAccount(acc.id);
            }

            m_oauthStatusText = tr("Signed in to %1.").arg(acc.email);
            emit oauthChanged();
            showToast(m_oauthStatusText);
        });
}

void Backend::cancelGoogleOAuthSignIn() {
    m_oauth.cancelAuthFlow();
    m_oauthBusy = false;
    m_oauthStatusText = tr("Sign-in cancelled.");
    emit oauthChanged();
}

void Backend::testAccount(const QString &accountId) {
    auto *p = m_syncEngine->provider(accountId);
    if (!p)
        return;
    m_accountTestBusy = true;
    m_accountTestResult = tr("Testing connection...");
    emit accountTestChanged();
    p->testConnection([this](bool ok, const QString &err, bool) {
        m_accountTestBusy = false;
        m_accountTestOk = ok;
        m_accountTestResult = ok ? tr("Connection verified.") : err;
        emit accountTestChanged();
    });
}

void Backend::reconnectGmailAccount(const QString &accountId) {
    if (!m_db)
        return;
    const AccountRecord acc = m_db->account(accountId);
    const QString clientJson = m_secrets->loadSecret(accountId, "gmail_oauth_client");
    QString id = acc.oauthClientId;
    QString secret;
    if (!clientJson.isEmpty())
        GmailOAuth::parseClientJson(clientJson.toUtf8(), &id, &secret);
    if (id.isEmpty()) {
        setSettingsTab(0);
        setSettingsOpen(true);
        return;
    }
    bool includeCalContacts = true;
    if (!acc.extraJson.isEmpty()) {
        const QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
        includeCalContacts = extra.value(QStringLiteral("calendarContacts")).toBool(true);
    }
    startGoogleOAuthSignIn(id, secret, includeCalContacts);
}

void Backend::removeAccount(const QString &accountId) {
    if (!m_db)
        return;
    m_secrets->deleteAllForAccount(accountId);
    m_db->removeAccount(accountId);
    m_syncEngine->reloadAccounts();
    if (m_phase2)
        m_phase2->reloadAccounts();
    refreshAccountsAndIdentities();
    refreshSidebar();
    refreshThreads();
    if (!m_threadListModel.threads().isEmpty())
        selectThread(m_threadListModel.threads().first().id);
    else
        selectThread({});
}

void Backend::saveIdentitySignature(const QString &identityId, const QString &signatureHtml) {
    if (!m_db)
        return;
    m_db->updateIdentitySignature(identityId, signatureHtml);
    refreshAccountsAndIdentities();
    showToast(tr("Signature saved"));
}

void Backend::setThemeMode(const QString &mode) {
    if (m_theme)
        m_theme->setThemeMode(mode);
    if (m_db)
        m_db->setSetting("theme_mode", mode);
    emit settingsChanged();
}

void Backend::setRemoteImagesDefault(const QString &mode) {
    m_remoteImagesDefault = (mode == "allow") ? "allow" : "block";
    if (m_db)
        m_db->setSetting("remote_images_default", m_remoteImagesDefault);
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
    emit settingsChanged();
}

void Backend::setNotificationsEnabled(bool enabled) {
    m_notificationsEnabled = enabled;
    if (m_db)
        m_db->setSetting("notifications_enabled", enabled ? "1" : "0");
    if (m_syncEngine)
        m_syncEngine->setNotificationsEnabled(enabled);
    emit settingsChanged();
}

void Backend::setDefaultMailClient(bool enabled) {
    QString err;
    if (DesktopIntegration::setDefaultMailClient(enabled, {}, !m_demoMode, &err)) {
        m_defaultMailClient = enabled;
        showToast(enabled ? tr("Mailien set as default mail client") : tr("Default mail client restored"));
    } else {
        showToast(err);
    }
    emit settingsChanged();
}

void Backend::syncNow() {
    if (!m_demoMode) {
        m_syncEngine->syncAll();
        if (m_phase2)
            m_phase2->syncAll(true);
    } else {
        showToast(tr("Demo accounts up to date"));
    }
}

void Backend::retryFailedMutations() {
    dismissBanner();
    m_syncEngine->flushOutbox();
}

void Backend::dismissBanner() {
    m_bannerError.clear();
    m_bannerAccountId.clear();
    m_bannerNeedsReauth = false;
    emit bannerChanged();
}

void Backend::setWindowActive(bool active) {
    if (m_syncEngine)
        m_syncEngine->setWindowActive(active);
}

void Backend::handleLaunchArg(const QString &arg) {
    if (arg.startsWith("mailto:", Qt::CaseInsensitive))
        openMailto(arg);
    if (arg != QLatin1String("--background"))
        emit showWindowRequested();
}

QString Backend::syncStatusText() const {
    if (isSyncing())
        return tr("Syncing...");
    const int pending = pendingOutboxCount();
    if (pending > 0)
        return tr("%Ln pending", "", pending);
    return tr("Synced");
}

int Backend::pendingOutboxCount() const {
    return m_db ? m_db->pendingOutboxCount() : 0;
}

void Backend::showToast(const QString &text) {
    m_toastText = text;
    emit toastChanged();
    m_toastTimer.start();
}

void Backend::setKeepInTray(bool enabled) {
    if (m_phase2)
        m_phase2->setKeepInTray(enabled);
}

void Backend::setEventRemindersEnabled(bool enabled) {
    if (m_phase2)
        m_phase2->setEventRemindersEnabled(enabled);
}

void Backend::rsvpMessageInvite(const QString &messageId, const QString &partStat) {
    if (m_phase2)
        m_phase2->rsvpMessageInvite(messageId, partStat);
}

void Backend::openInviteInCalendar(const QString &messageId) {
    if (m_phase2)
        m_phase2->openInviteInCalendar(messageId);
}

void Backend::setCalendarViewMode(const QString &mode) {
    if (m_phase2)
        m_phase2->setCalendarViewMode(mode);
}

void Backend::setCalendarAnchorDate(const QString &isoDate) {
    if (m_phase2)
        m_phase2->setCalendarAnchorDate(isoDate);
}

void Backend::setCalendarDeduplicateEvents(bool enabled) {
    if (m_phase2)
        m_phase2->setCalendarDeduplicateEvents(enabled);
}

void Backend::calendarStepPeriod(int delta) {
    if (m_phase2)
        m_phase2->calendarStepPeriod(delta);
}

void Backend::calendarGoToday() {
    if (m_phase2)
        m_phase2->calendarGoToday();
}

void Backend::toggleCalendarVisible(const QString &calendarId) {
    if (m_phase2)
        m_phase2->toggleCalendarVisible(calendarId);
}

void Backend::syncCalendarsNow() {
    if (m_phase2)
        m_phase2->syncCalendarsNow();
}

void Backend::openNewEvent(const QString &isoDate, const QString &startTime) {
    if (m_phase2)
        m_phase2->openNewEvent(isoDate, startTime);
}

void Backend::openEditEvent(const QString &eventId) {
    if (m_phase2)
        m_phase2->openEditEvent(eventId);
}

void Backend::closeEventEditor() {
    if (m_phase2)
        m_phase2->closeEventEditor();
}

void Backend::saveEditingEvent(const QVariantMap &fields) {
    if (m_phase2)
        m_phase2->saveEditingEvent(fields);
}

void Backend::deleteEditingEvent() {
    if (m_phase2)
        m_phase2->deleteEditingEvent();
}

void Backend::selectAddressBook(const QString &bookId) {
    if (m_phase2)
        m_phase2->selectAddressBook(bookId);
}

void Backend::setContactsSearchQuery(const QString &query) {
    if (m_phase2)
        m_phase2->setContactsSearchQuery(query);
}

void Backend::selectContact(const QString &contactId) {
    if (m_phase2)
        m_phase2->selectContact(contactId);
}

void Backend::startNewContact() {
    if (m_phase2)
        m_phase2->startNewContact();
}

void Backend::startEditSelectedContact() {
    if (m_phase2)
        m_phase2->startEditSelectedContact();
}

void Backend::cancelContactEdit() {
    if (m_phase2)
        m_phase2->cancelContactEdit();
}

void Backend::saveContact(const QVariantMap &fields) {
    if (m_phase2)
        m_phase2->saveContact(fields);
}

void Backend::deleteSelectedContact() {
    if (m_phase2)
        m_phase2->deleteSelectedContact();
}

void Backend::composeToEmail(const QString &email, const QString &name) {
    const QString trimmedEmail = email.trimmed();
    if (trimmedEmail.isEmpty())
        return;
    openNewCompose();
    const QString trimmedName = name.trimmed();
    m_composeTo = trimmedName.isEmpty()
                      ? trimmedEmail
                      : EmailAddress{trimmedName, trimmedEmail}.formatted();
    emit composeChanged();
}

void Backend::syncContactsNow() {
    if (m_phase2)
        m_phase2->syncContactsNow();
}
