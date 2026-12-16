#include "backend.h"
#include "demo_seed.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "html_sanitizer.h"
#include "jmap_provider.h"
#include "mime_codec.h"
#include "otp_detector.h"
#include "portalfilepicker.h"
#include "web_interceptor.h"

#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QWindow>
#include <QtWebEngineQuick/QQuickWebEngineProfile>
#include <algorithm>

namespace {

QString colorHex(const QColor &c) {
    return c.name(QColor::HexRgb);
}

bool isDraftMessageRecord(const MessageRecord &msg) {
    if (msg.isDraft)
        return true;
    for (const auto &lb : msg.labels) {
        if (lb.role == "drafts")
            return true;
    }
    return false;
}

QString formatAddresses(const QList<EmailAddress> &list) {
    QStringList out;
    for (const auto &a : list)
        out << a.formatted();
    return out.join(", ");
}

QString draftEditableHtmlBody(const MessageRecord &msg) {
    if (!msg.bodyHtml.trimmed().isEmpty())
        return HtmlSanitizer::sanitize(msg.bodyHtml).sanitizedHtml;
    if (!msg.bodyText.isEmpty()) {
        QString raw = msg.bodyText;
        raw.replace("\r\n", "\n");
        raw.replace('\r', '\n');
        const QString html = HtmlSanitizer::composeTextToHtml(raw);
        return html.isEmpty() ? HtmlSanitizer::plainTextToHtml(raw) : html;
    }
    return {};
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

QString quoteHtmlReply(const MessageRecord &msg) {
    const QString dateStr = QDateTime::fromMSecsSinceEpoch(msg.dateMs).toString(Qt::RFC2822Date);
    const QString sender = EmailAddress{msg.fromName, msg.fromEmail}.formatted();
    const QString raw = cleanPlainMessageBody(msg);
    QString quotedInner = raw.toHtmlEscaped();
    quotedInner.replace('\n', QStringLiteral("<br>"));
    return QStringLiteral("<p>On %1, %2 wrote:</p><blockquote style=\"margin:8px 0;padding-left:12px;border-left:2px solid #888;\">%3</blockquote>")
        .arg(dateStr.toHtmlEscaped(), sender.toHtmlEscaped(), quotedInner);
}

QStringList customLabelRemoteIds(const ThreadRecord &t) {
    QStringList rids;
    for (const auto &lb : t.labels) {
        if (lb.role.isEmpty())
            rids << lb.remoteId;
    }
    return rids;
}

bool threadInTrash(const ThreadRecord &t) {
    for (const auto &lb : t.labels) {
        if (lb.role == QLatin1String("trash"))
            return true;
    }
    return false;
}

bool threadHasRemoteLabel(const ThreadRecord &t, const QString &remoteLabelId) {
    for (const auto &lb : t.labels) {
        if (lb.remoteId == remoteLabelId)
            return true;
    }
    return false;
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
        m_allowedRemoteThreads = m_db->allowedRemoteImages(QStringLiteral("thread"));
        m_allowedRemoteSenders = m_db->allowedRemoteImages(QStringLiteral("sender"));
        m_mcpEnabled = m_db->setting("mcp_enabled", "1") == "1";
        m_mcpAllowSend = m_db->setting("mcp_allow_send", "1") == "1";
        m_mcpAllowPermanentDelete = m_db->setting("mcp_allow_permanent_delete", "1") == "1";
        m_mcpHttpEnabled = m_db->setting("mcp_http_enabled", "0") == "1";
        bool portOk = false;
        const int savedPort = m_db->setting("mcp_http_port", "41937").toInt(&portOk);
        m_mcpHttpPort = (portOk && savedPort >= 1024 && savedPort <= 65535) ? savedPort : 41937;
    }
    updateInterceptorRemotePolicy();
    m_defaultMailClient = DesktopIntegration::isDefaultMailClient({}, false);

    m_syncEngine = new SyncEngine(m_db, m_secrets, this);
    m_syncEngine->setNotificationsEnabled(m_notificationsEnabled);

    m_phase2 = new Phase2Manager(m_db, m_secrets, m_syncEngine, m_demoMode, this);
    m_cloudClient = new CloudClient(m_db, m_secrets, this);
    m_cloudSync = new CloudSyncManager(m_db, m_cloudClient, this);
    if (m_db) {
        QPointer<Backend> self(this);
        QPointer<CloudSyncManager> sync(m_cloudSync);
        m_db->setSyncableMutationCallback([self, sync]() {
            if (!self || self->m_applyingRemoteState || !sync)
                return;
            QMetaObject::invokeMethod(sync, [sync]() {
                if (sync)
                    sync->notifyLocalMutation();
            }, Qt::QueuedConnection);
        });
    }
    m_scamShield = new ScamShield(m_db, m_secrets, m_syncEngine, m_demoMode, this);
    m_scamShield->setCloudClient(m_cloudClient);
    m_mcpServer = new McpServer(m_db, m_syncEngine, m_phase2, m_demoMode, this, m_scamShield);
    m_mcpServer->setPolicy(McpPolicy{m_mcpEnabled, m_mcpAllowSend, m_mcpAllowPermanentDelete});
    m_mcpSocketServer = new McpLocalSocketServer(m_mcpServer, this);
    m_mcpHttpServer = new McpHttpServer(m_mcpServer, this);
    m_mcpHttpToken = loadOrCreateMcpToken();
    m_mcpHttpServer->setBearerToken(m_mcpHttpToken);

    m_scamScanTimer.setSingleShot(true);
    m_scamScanTimer.setInterval(400);
    connect(&m_scamScanTimer, &QTimer::timeout, this, [this] {
        if (m_scamShield && !m_demoMode)
            m_scamShield->scanRecentUnassessed(40);
    });
    connect(m_scamShield, &ScamShield::assessmentUpdated, this, [this](const QString &tid) {
        if (m_db)
            m_threadListModel.setScamRiskMap(m_db->threadScamRiskMap());
        if (tid == m_selectedThreadId)
            refreshSelectedThreadScam();
    });
    connect(m_scamShield, &ScamShield::configChanged, this, &Backend::scamShieldChanged);
    connect(m_scamShield, &ScamShield::trustedSendersChanged, this, &Backend::scamShieldChanged);
    connect(m_cloudClient, &CloudClient::baseUrlChanged, this, [this]() {
        emit cloudAccountChanged();
        emit cloudAuthChanged();
        emit scamShieldChanged();
    });
    connect(m_cloudClient, &CloudClient::authChanged, this, [this]() {
        emit cloudAuthChanged();
        emit cloudAccountChanged();
        emit scamShieldChanged();
    });
    connect(m_cloudClient, &CloudClient::accountStateChanged, this, [this]() {
        if (m_cloudClient && m_cloudClient->isProEntitled() && !m_cloudBillingUrl.isEmpty()) {
            m_cloudBillingUrl.clear();
            m_cloudAccountStatus.clear();
            m_cloudAccountError.clear();
        }
        emit cloudAccountChanged();
        emit cloudSyncChanged();
    });
    connect(m_cloudClient, &CloudClient::sessionExpired, this, [this]() {
        m_cloudAuthBusy = false;
        m_cloudAuthStatus.clear();
        m_cloudAuthError = tr("Your Mailien Cloud session expired. Please sign in again.");
        m_cloudAccountBusy = false;
        m_cloudAccountStatus.clear();
        m_cloudAccountError.clear();
        m_cloudBillingUrl.clear();
        emit cloudAuthChanged();
        emit cloudAccountChanged();
        emit cloudSyncChanged();
    });
    connect(m_cloudClient, &CloudClient::checkoutCompleted, this, [this]() {
        m_cloudBillingBusy = false;
        m_cloudBillingUrl.clear();
        m_cloudAccountStatus.clear();
        m_cloudAccountError.clear();
        emit cloudAccountChanged();
        showToast(tr("Mailien Pro subscription active"));
    });
    connect(m_cloudSync, &CloudSyncManager::remoteStateMerged, this, &Backend::reloadMergedCloudState);
    connect(m_cloudSync, &CloudSyncManager::vaultStateChanged, this, &Backend::cloudSyncChanged);
    connect(m_cloudSync, &CloudSyncManager::syncPaused, this, [this](const QString &) {
        emit cloudSyncChanged();
    });
    connect(m_cloudSync, &CloudSyncManager::syncFailed, this, [this](const QString &) {
        emit cloudSyncChanged();
    });
    connect(m_cloudSync, &CloudSyncManager::syncSucceeded, this, [this](qint64) {
        emit cloudSyncChanged();
    });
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
        const bool listWasEmpty = m_threadListModel.threads().isEmpty();
        refreshThreads();
        if (listWasEmpty && m_selectedThreadId.isEmpty() && !m_threadListModel.threads().isEmpty())
            selectThread(m_threadListModel.threads().first().id);
        else
            refreshSelectedThread();
        if (!m_demoMode && m_scamShield && m_scamShield->config().enabled)
            m_scamScanTimer.start();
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

    if (auto *notifRouter = DesktopIntegration::notificationRouter()) {
        connect(notifRouter, &DesktopNotificationRouter::otpCodeCopied, this,
                [this](const QString &code, const QString &) {
                    if (!code.isEmpty())
                        showToast(tr("Copied code %1").arg(code));
                });
        connect(notifRouter, &DesktopNotificationRouter::otpCopyAndTrashRequested, this,
                &Backend::handleNotificationOtpCopyAndTrash);
        connect(notifRouter, &DesktopNotificationRouter::openThreadRequested, this,
                &Backend::handleNotificationOpenThread);
    }

    if (m_theme) {
        connect(m_theme, &Theme::changed, this, [this] {
            refreshSelectedThread();
            syncComposeEditorTheme();
        });
    }
    syncComposeEditorTheme();
    connect(&m_composeEditor, &RichTextEditor::documentModified, this,
            [this](const QString &cleanHtml, const QString &plainText) {
                if (m_composeBodyHtml != cleanHtml || m_composeBodyText != plainText) {
                    m_composeBodyHtml = cleanHtml;
                    m_composeBodyText = plainText;
                    m_composeDirty = true;
                    scheduleDraftAutosave();
                    emit composeChanged();
                }
            });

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
        if (m_cloudClient && m_cloudClient->isSignedIn()) {
            QPointer<Backend> self(this);
            QTimer::singleShot(0, this, [self]() {
                if (!self || !self->m_cloudClient || !self->m_cloudClient->isSignedIn())
                    return;
                self->m_cloudClient->fetchMe([self](bool ok, const CloudApiError &) {
                    if (!self || !ok)
                        return;
                    if (self->m_cloudSync && self->m_cloudClient->hasSyncMasterKey() && !self->m_cloudSync->isSyncing())
                        self->m_cloudSync->syncNow(nullptr);
                });
            });
        }
    }
}

Backend::~Backend() {
    blockSignals(true);
    m_scamScanTimer.stop();
    m_toastTimer.stop();
    m_draftAutosaveTimer.stop();

    if (m_db)
        m_db->setSyncableMutationCallback(nullptr);

    auto destroyChild = [this](auto *&child) {
        if (!child)
            return;
        child->disconnect(this);
        delete child;
        child = nullptr;
    };

    // Destroy QObject child services in reverse dependency order before freeing
    // m_db and m_secrets so destructors (e.g., CloudSyncManager::~CloudSyncManager)
    // never touch freed DbStore/SecretStore/sibling pointers.
    destroyChild(m_mcpHttpServer);
    destroyChild(m_mcpSocketServer);
    destroyChild(m_mcpServer);
    destroyChild(m_scamShield);
    destroyChild(m_cloudSync);
    destroyChild(m_cloudClient);
    destroyChild(m_phase2);
    destroyChild(m_syncEngine);
    if (m_webProfile)
        m_webProfile->setUrlRequestInterceptor(nullptr);
    destroyChild(m_webProfile);
    destroyChild(m_interceptor);
    if (m_ownsPicker)
        destroyChild(m_filePicker);

    m_threadMessagesModel.setDbStore(nullptr);
    if (m_ownsDb) {
        delete m_db;
        m_db = nullptr;
    }
    if (m_ownsSecrets) {
        delete m_secrets;
        m_secrets = nullptr;
    }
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

QString Backend::scopeTitleFor(const QString &scope) const {
    if (scope == "unified:inbox") return tr("Inbox");
    if (scope == "unified:starred") return tr("Starred");
    if (scope == "unified:sent") return tr("Sent");
    if (scope == "unified:drafts") return tr("Drafts");
    if (scope == "unified:archive") return tr("Archive");
    if (scope == "unified:trash") return tr("Trash");
    if (scope.startsWith("mailbox:") && m_db) {
        const auto mb = m_db->mailbox(scope.mid(8));
        if (!mb.name.isEmpty())
            return mb.fullPath.isEmpty() ? mb.name : mb.fullPath;
    }
    return tr("Mail");
}

QString Backend::currentScopeTitle() const {
    return scopeTitleFor(m_currentScope);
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
        m_selectedThreadIds.clear();
        m_selectionAnchorId.clear();
        m_selectedWithoutRead = false;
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

    QHash<QString, QStringList> prevSelectedLabels;
    if (!m_selectedThreadIds.isEmpty()) {
        for (const auto &t : m_threadListModel.threads()) {
            if (m_selectedThreadIds.contains(t.id))
                prevSelectedLabels.insert(t.id, customLabelRemoteIds(t));
        }
    }

    const auto list = m_db->queryThreads(m_currentScope, m_currentFilter, m_searchQuery, 200, 0);
    m_threadListModel.setThreads(list);
    m_threadListModel.setScamRiskMap(m_db->threadScamRiskMap());

    QSet<QString> visibleIds;
    visibleIds.reserve(list.size());
    bool selectedLabelsChanged = false;
    for (const auto &t : list) {
        visibleIds.insert(t.id);
        if (m_selectedThreadIds.contains(t.id)) {
            const QStringList rids = customLabelRemoteIds(t);
            if (!prevSelectedLabels.contains(t.id) || prevSelectedLabels.value(t.id) != rids)
                selectedLabelsChanged = true;
        }
    }

    for (auto it = m_selectedThreadIds.begin(); it != m_selectedThreadIds.end();) {
        if (!visibleIds.contains(*it))
            it = m_selectedThreadIds.erase(it);
        else
            ++it;
    }
    if (m_selectedThreadIds.isEmpty() && !m_selectedThreadId.isEmpty() && visibleIds.contains(m_selectedThreadId)) {
        m_selectedThreadIds.insert(m_selectedThreadId);
        if (m_selectionAnchorId.isEmpty() || !visibleIds.contains(m_selectionAnchorId))
            m_selectionAnchorId = m_selectedThreadId;
    }
    if (!m_selectionAnchorId.isEmpty() && !visibleIds.contains(m_selectionAnchorId)) {
        m_selectionAnchorId.clear();
        for (const auto &t : list) {
            if (m_selectedThreadIds.contains(t.id)) {
                m_selectionAnchorId = t.id;
                break;
            }
        }
    }
    bool focusChanged = false;
    if (!m_selectedThreadIds.isEmpty() && (m_selectedThreadId.isEmpty() || !visibleIds.contains(m_selectedThreadId))) {
        for (const auto &t : list) {
            if (m_selectedThreadIds.contains(t.id)) {
                m_selectedThreadId = t.id;
                m_selectedWithoutRead = true;
                focusChanged = true;
                break;
            }
        }
    } else if (m_inBulkRemoval && m_selectedThreadIds.isEmpty() && !m_selectedThreadId.isEmpty()
               && !visibleIds.contains(m_selectedThreadId)) {
        m_selectedThreadId.clear();
        m_selectedWithoutRead = false;
        focusChanged = true;
    }

    if (focusChanged)
        refreshSelectedThread();
    syncMultiSelectionState(selectedLabelsChanged);
}

bool Backend::lookupThreadRecord(const QString &threadId, ThreadRecord *out) const {
    if (threadId.isEmpty())
        return false;
    const int row = m_threadListModel.indexOfThread(threadId);
    if (row >= 0) {
        *out = m_threadListModel.threads().at(row);
        return true;
    }
    if (m_db) {
        *out = m_db->thread(threadId);
        return !out->id.isEmpty();
    }
    return false;
}

bool Backend::applyBulkOrSingleRemoval(const QString &opType, int *countOut) {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return false;
    if (targets.size() == 1) {
        if (m_selectedThreadId != targets.first())
            m_selectedThreadId = targets.first();
        mutateAndAdvance(opType);
        return false;
    }
    m_inBulkRemoval = true;
    m_syncEngine->queueAndExecuteBulkMutation(targets, opType);
    m_inBulkRemoval = false;
    clearBulkSelectionAfterMutation(targets);
    if (countOut)
        *countOut = static_cast<int>(targets.size());
    return true;
}

QStringList Backend::effectiveTargetThreadIds() const {
    if (!m_orderedSelectedThreadIds.isEmpty())
        return m_orderedSelectedThreadIds;
    if (!m_selectedThreadIds.isEmpty()) {
        QStringList out;
        for (const auto &t : m_threadListModel.threads()) {
            if (m_selectedThreadIds.contains(t.id))
                out << t.id;
        }
        if (!out.isEmpty())
            return out;
    }
    if (!m_selectedThreadId.isEmpty())
        return {m_selectedThreadId};
    return {};
}

void Backend::syncMultiSelectionState(bool forceLabelPickerRefresh) {
    m_threadListModel.setSelectedThreadIds(m_selectedThreadIds);

    QStringList orderedIds;
    bool anyUnread = false;
    bool anyRead = false;
    bool anyUnstarred = false;
    bool anyStarred = false;
    bool allInTrash = false;
    bool anyInTrash = false;
    bool sameAccount = false;
    QString accountId;

    for (const auto &t : m_threadListModel.threads()) {
        if (!m_selectedThreadIds.contains(t.id))
            continue;
        if (orderedIds.isEmpty()) {
            allInTrash = true;
            sameAccount = true;
            accountId = t.accountId;
        } else if (t.accountId != accountId) {
            sameAccount = false;
        }
        orderedIds << t.id;
        if (t.unreadCount > 0)
            anyUnread = true;
        else
            anyRead = true;
        if (t.isStarred)
            anyStarred = true;
        else
            anyUnstarred = true;

        const bool inTrash = threadInTrash(t);
        if (inTrash)
            anyInTrash = true;
        else
            allInTrash = false;
    }
    if (!sameAccount)
        accountId.clear();

    const bool selectionIdsChanged = (m_orderedSelectedThreadIds != orderedIds);
    const bool accountChanged = (m_selectedThreadsSameAccount != sameAccount
                                 || m_selectedThreadsAccountId != accountId);
    const bool summaryChanged = selectionIdsChanged
                                || m_selectedThreadsAnyUnread != anyUnread
                                || m_selectedThreadsAnyRead != anyRead
                                || m_selectedThreadsAnyUnstarred != anyUnstarred
                                || m_selectedThreadsAnyStarred != anyStarred
                                || m_selectedThreadsAllInTrash != allInTrash
                                || m_selectedThreadsAnyInTrash != anyInTrash
                                || accountChanged;

    m_orderedSelectedThreadIds = orderedIds;
    m_selectedThreadsAnyUnread = anyUnread;
    m_selectedThreadsAnyRead = anyRead;
    m_selectedThreadsAnyUnstarred = anyUnstarred;
    m_selectedThreadsAnyStarred = anyStarred;
    m_selectedThreadsAllInTrash = allInTrash;
    m_selectedThreadsAnyInTrash = anyInTrash;
    m_selectedThreadsSameAccount = sameAccount;
    m_selectedThreadsAccountId = accountId;

    if (summaryChanged)
        emit multiSelectionChanged();
    if (selectionIdsChanged || accountChanged || forceLabelPickerRefresh)
        refreshLabelPicker();
}

void Backend::clearBulkSelectionAfterMutation(const QStringList &targets) {
    bool anyTargetVisible = false;
    for (const QString &tid : targets) {
        if (m_threadListModel.indexOfThread(tid) >= 0) {
            anyTargetVisible = true;
            break;
        }
    }
    if (!anyTargetVisible)
        selectThread({});
    else
        clearMultiSelection();
}

void Backend::selectThread(const QString &threadId) {
    const QString tid = threadId;
    if (m_selectedThreadId == tid && !tid.isEmpty()
        && !m_selectedWithoutRead
        && m_selectedThreadIds.size() == 1
        && m_selectedThreadIds.contains(tid)
        && m_selectionAnchorId == tid) {
        refreshSelectedThread();
        syncMultiSelectionState();
        return;
    }
    m_selectedWithoutRead = false;
    m_selectedThreadId = tid;
    m_selectedThreadIds = tid.isEmpty() ? QSet<QString>{} : QSet<QString>{tid};
    m_selectionAnchorId = tid;
    updateSelectedThreadRemoteMeta((m_db && !tid.isEmpty()) ? m_db->threadMessages(tid) : QList<MessageRecord>{});
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
    syncMultiSelectionState();
    refreshSelectedThread();
    refreshSelectedThreadScam();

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
                    const QString msgId = msg.id;
                    if (needsCidFetch)
                        m_inlineFetchAttempted.insert(msgId);
                    m_syncEngine->fetchMessageBody(msgId, [this, tid, msgId, needsCidFetch](bool ok, const QString &) {
                        if (!ok && needsCidFetch)
                            m_inlineFetchAttempted.remove(msgId);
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

bool Backend::isThreadSelected(const QString &threadId) const {
    return m_selectedThreadIds.contains(threadId);
}

void Backend::toggleThreadSelection(const QString &threadId) {
    if (threadId.isEmpty())
        return;
    const bool currentlySelected = m_selectedThreadIds.contains(threadId);
    if (!currentlySelected && m_threadListModel.indexOfThread(threadId) < 0)
        return;

    m_selectedWithoutRead = true;
    if (currentlySelected) {
        m_selectedThreadIds.remove(threadId);
        if (m_selectedThreadIds.isEmpty()) {
            m_selectedThreadId.clear();
            m_selectionAnchorId.clear();
        } else {
            if (m_selectedThreadId == threadId || !m_selectedThreadIds.contains(m_selectedThreadId)) {
                QString nextFocus;
                for (const auto &t : m_threadListModel.threads()) {
                    if (m_selectedThreadIds.contains(t.id)) {
                        nextFocus = t.id;
                        break;
                    }
                }
                if (nextFocus.isEmpty())
                    nextFocus = *m_selectedThreadIds.constBegin();
                m_selectedThreadId = nextFocus;
            }
            if (m_selectionAnchorId == threadId || !m_selectedThreadIds.contains(m_selectionAnchorId))
                m_selectionAnchorId = m_selectedThreadId;
        }
    } else {
        m_selectedThreadIds.insert(threadId);
        m_selectedThreadId = threadId;
        m_selectionAnchorId = threadId;
    }

    syncMultiSelectionState();
    refreshSelectedThread();
}

void Backend::selectThreadRangeTo(const QString &threadId, bool additive) {
    if (threadId.isEmpty())
        return;
    const int targetRow = m_threadListModel.indexOfThread(threadId);
    if (targetRow < 0)
        return;

    int anchorRow = -1;
    if (!m_selectionAnchorId.isEmpty())
        anchorRow = m_threadListModel.indexOfThread(m_selectionAnchorId);
    if (anchorRow < 0 && !m_selectedThreadId.isEmpty()) {
        anchorRow = m_threadListModel.indexOfThread(m_selectedThreadId);
        if (anchorRow >= 0)
            m_selectionAnchorId = m_selectedThreadId;
    }
    if (anchorRow < 0) {
        anchorRow = targetRow;
        m_selectionAnchorId = threadId;
    }

    const int lo = std::min(anchorRow, targetRow);
    const int hi = std::max(anchorRow, targetRow);
    QSet<QString> nextIds = additive ? m_selectedThreadIds : QSet<QString>{};
    for (int r = lo; r <= hi; ++r) {
        const QString rid = m_threadListModel.threadIdAt(r);
        if (!rid.isEmpty())
            nextIds.insert(rid);
    }

    m_selectedWithoutRead = true;
    m_selectedThreadIds = nextIds;
    m_selectedThreadId = threadId;
    syncMultiSelectionState();
    refreshSelectedThread();
}

void Backend::selectThreadRangeToIndex(int row, bool additive) {
    const QString tid = m_threadListModel.threadIdAt(row);
    if (!tid.isEmpty())
        selectThreadRangeTo(tid, additive);
}

void Backend::selectAllVisibleThreads() {
    const auto &threads = m_threadListModel.threads();
    if (threads.isEmpty())
        return;
    QSet<QString> allIds;
    allIds.reserve(threads.size());
    for (const auto &t : threads)
        allIds.insert(t.id);

    m_selectedWithoutRead = true;
    m_selectedThreadIds = allIds;
    if (m_selectedThreadId.isEmpty() || !allIds.contains(m_selectedThreadId))
        m_selectedThreadId = threads.first().id;
    if (m_selectionAnchorId.isEmpty() || !allIds.contains(m_selectionAnchorId))
        m_selectionAnchorId = m_selectedThreadId;

    syncMultiSelectionState();
    refreshSelectedThread();
}

void Backend::clearMultiSelection() {
    const bool focusedVisible = !m_selectedThreadId.isEmpty()
                                && m_threadListModel.indexOfThread(m_selectedThreadId) >= 0;
    if (focusedVisible) {
        m_selectedThreadIds = {m_selectedThreadId};
        m_selectionAnchorId = m_selectedThreadId;
    } else {
        m_selectedThreadIds.clear();
        m_selectionAnchorId.clear();
        m_selectedThreadId.clear();
    }
    syncMultiSelectionState();
    refreshSelectedThread();
}

void Backend::focusThreadWithoutRead(const QString &threadId) {
    if (threadId.isEmpty() || m_threadListModel.indexOfThread(threadId) < 0)
        return;
    m_selectedWithoutRead = true;
    m_selectedThreadId = threadId;
    m_selectedThreadIds = {threadId};
    m_selectionAnchorId = threadId;
    syncMultiSelectionState();
    refreshSelectedThread();
}

void Backend::refreshSelectedThread() {
    if (!m_db || m_selectedThreadId.isEmpty()) {
        const bool wasSelected = !m_selectedThread.id.isEmpty() || m_selectedThreadHasDraft
                                 || m_selectedThreadIsDraftOnly || !m_selectedThreadDraftMessageId.isEmpty()
                                 || !m_selectedThreadOtpCode.isEmpty()
                                 || m_threadMessagesModel.rowCount() > 0;
        m_selectedThread = ThreadRecord();
        m_selectedThreadHasDraft = false;
        m_selectedThreadIsDraftOnly = false;
        m_selectedThreadDraftMessageId.clear();
        m_selectedThreadOtpCode.clear();
        const bool remoteMetaChanged = updateSelectedThreadRemoteMeta({});
        updateInterceptorRemotePolicy();
        m_threadMessagesModel.setMessages({}, "#e6e6e9", "#0e0e10", "#FFD60A", "#8b93a6", 14);
        m_labelPickerModel.setItems({});
        if (remoteMetaChanged)
            emit remoteImagesChanged();
        if (wasSelected)
            emit selectedThreadChanged();
        return;
    }
    const ThreadRecord prevThread = m_selectedThread;
    const bool prevHasDraft = m_selectedThreadHasDraft;
    const bool prevIsDraftOnly = m_selectedThreadIsDraftOnly;
    const QString prevDraftMsgId = m_selectedThreadDraftMessageId;
    const QString prevOtpCode = m_selectedThreadOtpCode;

    m_selectedThread = m_db->thread(m_selectedThreadId);
    const auto msgs = m_db->threadMessages(m_selectedThreadId);
    const bool prevRemoteShown = remoteImagesShown();
    const bool remoteMetaChanged = updateSelectedThreadRemoteMeta(msgs);
    if (remoteMetaChanged || prevRemoteShown != remoteImagesShown()) {
        updateInterceptorRemotePolicy();
        emit remoteImagesChanged();
    }
    m_selectedThreadHasDraft = false;
    m_selectedThreadIsDraftOnly = !msgs.isEmpty();
    m_selectedThreadDraftMessageId.clear();
    m_selectedThreadOtpCode.clear();
    for (const auto &m : msgs) {
        if (isDraftMessageRecord(m)) {
            m_selectedThreadHasDraft = true;
            m_selectedThreadDraftMessageId = m.id;
        } else {
            m_selectedThreadIsDraftOnly = false;
        }
    }
    for (int i = msgs.size() - 1; i >= 0; --i) {
        if (isDraftMessageRecord(msgs.at(i)))
            continue;
        const QString code = OtpDetector::extractCode(msgs.at(i));
        if (!code.isEmpty()) {
            m_selectedThreadOtpCode = code;
            break;
        }
    }
    const QString fg = m_theme ? colorHex(m_theme->foreground()) : QString("#e6e6e9");
    const QString bg = m_theme ? colorHex(m_theme->background()) : QString("#0e0e10");
    const QString acc = m_theme ? colorHex(m_theme->accent()) : QString("#FFD60A");
    const QString mut = m_theme ? colorHex(m_theme->textMuted()) : QString("#8b93a6");
    const int sz = m_theme ? m_theme->textSize() + 1 : 14;
    m_threadMessagesModel.setMessages(msgs, fg, bg, acc, mut, sz);

    bool labelsChanged = prevThread.labels.size() != m_selectedThread.labels.size();
    if (!labelsChanged) {
        for (int i = 0; i < prevThread.labels.size(); ++i) {
            if (prevThread.labels[i].id != m_selectedThread.labels[i].id
                || prevThread.labels[i].name != m_selectedThread.labels[i].name
                || prevThread.labels[i].color != m_selectedThread.labels[i].color) {
                labelsChanged = true;
                break;
            }
        }
    }
    if (prevThread.id != m_selectedThread.id || labelsChanged)
        refreshLabelPicker();

    const bool metaChanged = prevThread.id != m_selectedThread.id
                             || prevThread.subject != m_selectedThread.subject
                             || prevThread.isStarred != m_selectedThread.isStarred
                             || prevThread.unreadCount != m_selectedThread.unreadCount
                             || labelsChanged
                             || prevHasDraft != m_selectedThreadHasDraft
                             || prevIsDraftOnly != m_selectedThreadIsDraftOnly
                             || prevDraftMsgId != m_selectedThreadDraftMessageId
                             || prevOtpCode != m_selectedThreadOtpCode;
    if (metaChanged)
        emit selectedThreadChanged();
}

void Backend::refreshLabelPicker() {
    if (!m_db) {
        m_labelPickerModel.setItems({});
        return;
    }
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty()) {
        m_labelPickerModel.setItems({});
        return;
    }

    QString accountId;
    QHash<QString, int> labelCounts;
    int total = 0;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (!lookupThreadRecord(tid, &tr))
            continue;
        if (total == 0) {
            accountId = tr.accountId;
        } else if (tr.accountId != accountId) {
            m_labelPickerModel.setItems({});
            return;
        }
        ++total;
        QSet<QString> seenOnThread;
        for (const auto &rid : customLabelRemoteIds(tr)) {
            if (!rid.isEmpty() && !seenOnThread.contains(rid)) {
                seenOnThread.insert(rid);
                labelCounts[rid] += 1;
            }
        }
    }

    if (total == 0 || accountId.isEmpty()) {
        m_labelPickerModel.setItems({});
        return;
    }

    QList<LabelPickerItem> items;
    for (const auto &mb : m_db->mailboxes(accountId)) {
        if (!mb.role.isEmpty())
            continue;
        const int count = labelCounts.value(mb.remoteId, 0);
        const int state = (count == 0) ? 0 : (count == total ? 2 : 1);
        items << LabelPickerItem{mb.id, mb.remoteId, mb.name, mb.fullPath, mb.color,
                                 state == 2, state};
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

void Backend::advanceSelectionIfMissing(int oldIdx) {
    if (m_selectedThreadId.isEmpty())
        return;
    if (m_threadListModel.indexOfThread(m_selectedThreadId) < 0) {
        const auto &threads = m_threadListModel.threads();
        if (threads.isEmpty()) {
            selectThread({});
        } else {
            const int nextIdx = std::min(std::max(oldIdx, 0), static_cast<int>(threads.size() - 1));
            selectThread(threads.at(nextIdx).id);
        }
    } else {
        refreshSelectedThread();
    }
}

void Backend::mutateAndAdvance(const QString &opType) {
    if (m_selectedThreadId.isEmpty())
        return;
    const int oldIdx = m_threadListModel.indexOfThread(m_selectedThreadId);
    m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, opType);
    advanceSelectionIfMissing(oldIdx);
}

void Backend::archiveSelected() {
    int count = 0;
    if (applyBulkOrSingleRemoval(QStringLiteral("archive"), &count))
        showToast(tr("Archived %Ln conversations", "", count));
}

void Backend::trashSelected() {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    if (targets.size() == 1) {
        if (m_selectedThreadId != targets.first())
            m_selectedThreadId = targets.first();
        mutateAndAdvance(selectedThreadInTrash() ? QString("purge") : QString("trash"));
        return;
    }
    if (selectedThreadsAllInTrash()) {
        m_inBulkRemoval = true;
        m_syncEngine->queueAndExecuteBulkMutation(targets, QStringLiteral("purge"));
        m_inBulkRemoval = false;
        clearBulkSelectionAfterMutation(targets);
        showToast(tr("Deleted %Ln conversations forever", "", static_cast<int>(targets.size())));
        return;
    }
    QStringList nonTrashTargets;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (lookupThreadRecord(tid, &tr) && !threadInTrash(tr))
            nonTrashTargets << tid;
    }
    if (nonTrashTargets.isEmpty())
        return;
    m_inBulkRemoval = true;
    m_syncEngine->queueAndExecuteBulkMutation(nonTrashTargets, QStringLiteral("trash"));
    m_inBulkRemoval = false;
    clearBulkSelectionAfterMutation(nonTrashTargets);
    showToast(tr("Moved %Ln conversations to Trash", "", static_cast<int>(nonTrashTargets.size())));
}

void Backend::purgeSelected() {
    int count = 0;
    if (applyBulkOrSingleRemoval(QStringLiteral("purge"), &count))
        showToast(tr("Deleted %Ln conversations forever", "", count));
}

void Backend::untrashSelected() {
    int count = 0;
    if (applyBulkOrSingleRemoval(QStringLiteral("untrash"), &count))
        showToast(tr("Restored %Ln conversations", "", count));
}

void Backend::markSpamSelected() {
    int count = 0;
    if (applyBulkOrSingleRemoval(QStringLiteral("spam"), &count))
        showToast(tr("Marked %Ln conversations as spam", "", count));
}

void Backend::markSelectedRead() {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    QStringList unreadTargets;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (lookupThreadRecord(tid, &tr) && tr.unreadCount > 0)
            unreadTargets << tid;
    }
    if (unreadTargets.isEmpty())
        return;
    if (targets.size() == 1) {
        m_syncEngine->queueAndExecuteMutation(unreadTargets.first(), QStringLiteral("mark_read"));
        return;
    }
    m_syncEngine->queueAndExecuteBulkMutation(unreadTargets, QStringLiteral("mark_read"));
    if (m_selectedThreadIds.isEmpty())
        selectThread({});
    showToast(tr("Marked %Ln conversations as read", "", static_cast<int>(unreadTargets.size())));
}

void Backend::markSelectedUnread() {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    QStringList readTargets;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (lookupThreadRecord(tid, &tr) && tr.unreadCount == 0)
            readTargets << tid;
    }
    if (readTargets.isEmpty())
        return;
    if (targets.size() == 1) {
        m_syncEngine->queueAndExecuteMutation(readTargets.first(), QStringLiteral("mark_unread"));
        return;
    }
    m_syncEngine->queueAndExecuteBulkMutation(readTargets, QStringLiteral("mark_unread"));
    if (m_selectedThreadIds.isEmpty())
        selectThread({});
    showToast(tr("Marked %Ln conversations as unread", "", static_cast<int>(readTargets.size())));
}

void Backend::toggleReadSelected() {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    if (targets.size() == 1) {
        if (m_selectedThreadId != targets.first())
            m_selectedThreadId = targets.first();
        const ThreadRecord tr = m_db ? m_db->thread(m_selectedThreadId) : m_selectedThread;
        const QString op = (tr.unreadCount > 0) ? QStringLiteral("mark_read") : QStringLiteral("mark_unread");
        m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, op);
        return;
    }
    if (selectedThreadsAnyUnread())
        markSelectedRead();
    else
        markSelectedUnread();
}

void Backend::starSelected(bool starred) {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    QStringList needFlip;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (lookupThreadRecord(tid, &tr) && tr.isStarred != starred)
            needFlip << tid;
    }
    if (needFlip.isEmpty())
        return;
    if (targets.size() == 1) {
        m_syncEngine->queueAndExecuteMutation(needFlip.first(), starred ? QStringLiteral("star") : QStringLiteral("unstar"));
        return;
    }
    m_syncEngine->queueAndExecuteBulkMutation(needFlip, starred ? QStringLiteral("star") : QStringLiteral("unstar"));
    if (m_selectedThreadIds.isEmpty())
        selectThread({});
    showToast(starred ? tr("Starred %Ln conversations", "", static_cast<int>(needFlip.size()))
                      : tr("Removed star from %Ln conversations", "", static_cast<int>(needFlip.size())));
}

void Backend::toggleStarSelected() {
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;
    if (targets.size() == 1) {
        if (m_selectedThreadId != targets.first())
            m_selectedThreadId = targets.first();
        const ThreadRecord tr = m_db ? m_db->thread(m_selectedThreadId) : m_selectedThread;
        const QString op = tr.isStarred ? QStringLiteral("unstar") : QStringLiteral("star");
        m_syncEngine->queueAndExecuteMutation(m_selectedThreadId, op);
        return;
    }
    starSelected(selectedThreadsAnyUnstarred());
}

void Backend::toggleLabelOnSelected(const QString &remoteLabelId) {
    if (!m_db || remoteLabelId.isEmpty())
        return;
    const QStringList targets = effectiveTargetThreadIds();
    if (targets.isEmpty())
        return;

    QString accountId;
    QStringList missingTargets;
    for (const QString &tid : targets) {
        ThreadRecord tr;
        if (!lookupThreadRecord(tid, &tr))
            continue;
        if (accountId.isEmpty())
            accountId = tr.accountId;
        else if (tr.accountId != accountId)
            return;

        if (!threadHasRemoteLabel(tr, remoteLabelId))
            missingTargets << tid;
    }

    if (targets.size() == 1) {
        if (m_selectedThreadId != targets.first())
            m_selectedThreadId = targets.first();
        const bool hasLabel = missingTargets.isEmpty();
        m_syncEngine->queueAndExecuteMutation(m_selectedThreadId,
                                              hasLabel ? QStringLiteral("remove_label") : QStringLiteral("add_label"),
                                              remoteLabelId);
        return;
    }

    if (missingTargets.isEmpty())
        m_syncEngine->queueAndExecuteBulkMutation(targets, QStringLiteral("remove_label"), remoteLabelId);
    else
        m_syncEngine->queueAndExecuteBulkMutation(missingTargets, QStringLiteral("add_label"), remoteLabelId);
    if (m_selectedThreadIds.isEmpty())
        selectThread({});
}

void Backend::markScopeAllRead(const QString &scope) {
    if (!m_db || !m_syncEngine || scope.isEmpty())
        return;
    if (scope.startsWith(QLatin1String("mailbox:"))) {
        const MailboxRecord mb = m_db->mailbox(scope.mid(8));
        if (mb.id.isEmpty())
            return;
        m_syncEngine->queueAndExecuteMailboxMarkAllRead(mb.id);
        refreshSelectedThread();
        showToast(tr("Marked all in %1 as read").arg(mb.fullPath.isEmpty() ? mb.name : mb.fullPath));
        return;
    }
    if (scope.startsWith(QLatin1String("unified:"))) {
        const QString role = scope.mid(8);
        QHash<QString, QStringList> fallbackByAccount;
        bool queriedFallback = false;
        for (const auto &acc : m_db->accounts()) {
            const MailboxRecord mb = m_db->mailboxByRole(acc.id, role);
            if (!mb.id.isEmpty()) {
                m_syncEngine->queueAndExecuteMailboxMarkAllRead(mb.id);
            } else if (role == QLatin1String("starred") || role == QLatin1String("archive")) {
                if (!queriedFallback) {
                    queriedFallback = true;
                    for (const QString &tid : m_db->unreadThreadIdsInScope(scope)) {
                        const ThreadRecord t = m_db->thread(tid);
                        if (!t.id.isEmpty() && !t.accountId.isEmpty())
                            fallbackByAccount[t.accountId] << tid;
                    }
                }
                const QStringList accTids = fallbackByAccount.value(acc.id);
                if (!accTids.isEmpty())
                    m_syncEngine->queueAndExecuteBulkMutation(accTids, QStringLiteral("mark_read"));
            }
        }
        refreshSelectedThread();
        showToast(tr("Marked all in %1 as read").arg(scopeTitleFor(scope)));
    }
}

void Backend::copySelectedOtpCode() {
    if (m_selectedThreadOtpCode.isEmpty())
        return;
    DesktopIntegration::copySensitiveToClipboard(m_selectedThreadOtpCode);
    showToast(tr("Copied code %1").arg(m_selectedThreadOtpCode));
}

void Backend::copyAndDeleteSelectedOtp() {
    if (m_selectedThreadOtpCode.isEmpty() || m_selectedThreadId.isEmpty())
        return;
    const QString code = m_selectedThreadOtpCode;
    const bool wasInTrash = selectedThreadInTrash();
    DesktopIntegration::copySensitiveToClipboard(code);
    trashSelected();
    showToast(wasInTrash ? tr("Copied code %1 and deleted email").arg(code)
                         : tr("Copied code %1 and moved email to Trash").arg(code));
}

void Backend::handleNotificationOtpCopyAndTrash(const QString &code, const QString &threadId) {
    if (!threadId.isEmpty() && m_db && m_syncEngine) {
        const ThreadRecord rec = m_db->thread(threadId);
        if (!rec.id.isEmpty()) {
            bool alreadyInTrash = false;
            for (const auto &lb : rec.labels) {
                if (lb.role == QLatin1String("trash")) {
                    alreadyInTrash = true;
                    break;
                }
            }
            if (!alreadyInTrash) {
                const int oldIdx = (m_selectedThreadId == threadId)
                                       ? m_threadListModel.indexOfThread(threadId)
                                       : -1;
                m_syncEngine->queueAndExecuteMutation(threadId, QStringLiteral("trash"));
                if (m_selectedThreadId == threadId)
                    advanceSelectionIfMissing(oldIdx);
            }
        }
    }
    if (!code.isEmpty())
        showToast(tr("Copied code %1 and moved email to Trash").arg(code));
}

void Backend::handleNotificationOpenThread(const QString &threadId) {
    setActiveModule(0);
    if (!threadId.isEmpty() && m_db && !m_db->thread(threadId).id.isEmpty()) {
        if (m_threadListModel.indexOfThread(threadId) < 0) {
            if (!m_searchQuery.isEmpty())
                setSearchQuery({});
            if (m_currentFilter != QLatin1String("all"))
                setFilter(QStringLiteral("all"));
            if (m_threadListModel.indexOfThread(threadId) < 0 && m_currentScope != QLatin1String("unified:inbox"))
                selectScope(QStringLiteral("unified:inbox"));
        }
        selectThread(threadId);
    }
    emit showWindowRequested();
}

bool Backend::updateSelectedThreadRemoteMeta(const QList<MessageRecord> &msgs) {
    bool hasRemote = false;
    QSet<QString> remoteSenders;
    QString primarySender;
    QString fallbackSender;
    for (const auto &m : msgs) {
        if (isDraftMessageRecord(m))
            continue;
        const QString sender = m.fromEmail.trimmed().toLower();
        if (!sender.isEmpty())
            fallbackSender = sender;
        if (m.hasRemoteImages) {
            hasRemote = true;
            if (!sender.isEmpty()) {
                remoteSenders.insert(sender);
                primarySender = sender;
            }
        }
    }
    if (primarySender.isEmpty())
        primarySender = fallbackSender;

    const bool changed = (m_selectedThreadHasRemoteImages != hasRemote
                          || m_selectedThreadPrimarySender != primarySender
                          || m_selectedThreadRemoteSenders != remoteSenders);
    m_selectedThreadHasRemoteImages = hasRemote;
    m_selectedThreadPrimarySender = primarySender;
    m_selectedThreadRemoteSenders = remoteSenders;
    return changed;
}

bool Backend::remoteImagesShown() const {
    if (m_remoteImagesDefault == "allow")
        return true;
    if (m_allowedRemoteThreads.contains(m_selectedThreadId))
        return true;
    if (!m_selectedThreadRemoteSenders.isEmpty()) {
        for (const QString &sender : m_selectedThreadRemoteSenders) {
            if (!m_allowedRemoteSenders.contains(sender))
                return false;
        }
        return true;
    }
    return false;
}

QStringList Backend::trustedImageSenders() const {
    QStringList out(m_allowedRemoteSenders.begin(), m_allowedRemoteSenders.end());
    std::sort(out.begin(), out.end());
    return out;
}

void Backend::updateInterceptorRemotePolicy() {
    if (m_interceptor)
        m_interceptor->setAllowRemote(remoteImagesShown());
}

void Backend::allowRemoteImagesForThread() {
    if (m_selectedThreadId.isEmpty())
        return;
    m_allowedRemoteThreads.insert(m_selectedThreadId);
    if (m_db)
        m_db->allowRemoteImages(QStringLiteral("thread"), m_selectedThreadId);
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
    refreshSelectedThread();
    refreshSelectedThreadScam();
}

void Backend::allowRemoteImagesForSender() {
    if (m_selectedThreadId.isEmpty())
        return;
    QSet<QString> toAllow = m_selectedThreadRemoteSenders;
    if (toAllow.isEmpty() && !m_selectedThreadPrimarySender.isEmpty())
        toAllow.insert(m_selectedThreadPrimarySender);
    if (toAllow.isEmpty()) {
        allowRemoteImagesForThread();
        return;
    }
    for (const QString &sender : toAllow) {
        m_allowedRemoteSenders.insert(sender);
        if (m_db)
            m_db->allowRemoteImages(QStringLiteral("sender"), sender);
    }
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
    refreshSelectedThread();
    refreshSelectedThreadScam();
    if (!m_selectedThreadPrimarySender.isEmpty())
        showToast(tr("Always loading remote images from %1").arg(m_selectedThreadPrimarySender));
}

void Backend::removeTrustedImageSender(const QString &sender) {
    const QString norm = sender.trimmed().toLower();
    if (norm.isEmpty())
        return;
    m_allowedRemoteSenders.remove(norm);
    if (m_db)
        m_db->disallowRemoteImages(QStringLiteral("sender"), norm);
    updateInterceptorRemotePolicy();
    emit remoteImagesChanged();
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
    QString trimmed = url.trimmed();
    if (trimmed.startsWith(QLatin1String("//")))
        trimmed.prepend(QLatin1String("https:"));
    const QUrl u(trimmed);
    const QString scheme = u.scheme().toLower();
    if (scheme == QLatin1String("http") || scheme == QLatin1String("https"))
        QDesktopServices::openUrl(u);
    else if (scheme == QLatin1String("mailto"))
        openMailto(trimmed);
}

// Composer
void Backend::syncComposeEditorTheme() {
    if (m_theme) {
        m_composeEditor.setThemeColors(m_theme->foreground(), m_theme->background(),
                                       m_theme->accent(), m_theme->textMuted(), m_theme->light());
    }
}

QString Backend::activeComposeHtmlBodyWithSignature(const IdentityRecord &id) const {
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

QString Backend::resolvedComposeHtml() const {
    if (m_composeBodyHtml.trimmed().isEmpty())
        return {};
    if (RichTextEditor::looksLikeHtml(m_composeBodyHtml))
        return m_composeBodyHtml;
    const QString html = HtmlSanitizer::composeTextToHtml(m_composeBodyHtml);
    return html.isEmpty() ? HtmlSanitizer::plainTextToHtml(m_composeBodyHtml) : html;
}

QString Backend::resolvedComposePlainText() const {
    if (!m_composeBodyText.isEmpty())
        return m_composeBodyText;
    if (m_composeBodyHtml.isEmpty())
        return {};
    if (RichTextEditor::looksLikeHtml(m_composeBodyHtml))
        return HtmlSanitizer::htmlToPlainText(m_composeBodyHtml);
    return m_composeBodyHtml;
}

void Backend::openNewCompose() {
    m_draftAutosaveTimer.stop();
    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeRemoteDraftId.clear();
    m_composeRemoteDraftAccountId.clear();
    m_composeLocalRemoteId.clear();
    m_composeLocalAccountId.clear();
    m_composeEditingDraft = false;
    m_composeDirty = false;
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
    m_composeBodyText.clear();
    m_composeEditor.setHtmlContent(m_composeBodyHtml, true);
    m_composeOpen = true;
    emit composeChanged();
}

void Backend::openDraftMessage(const QString &messageId) {
    if (!m_db || messageId.isEmpty())
        return;
    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty() || !isDraftMessageRecord(msg))
        return;

    m_draftAutosaveTimer.stop();

    DraftRecord savedDraft;
    for (const auto &d : m_db->drafts(msg.accountId)) {
        if ((!d.remoteDraftId.isEmpty() && d.remoteDraftId == msg.remoteId)
            || (QStringLiteral("local_draft_") + d.id == msg.remoteId)) {
            savedDraft = d;
            break;
        }
    }

    if (!savedDraft.id.isEmpty()) {
        m_composeDraftId = savedDraft.id;
    } else if (msg.remoteId.startsWith(QStringLiteral("local_draft_"))) {
        m_composeDraftId = msg.remoteId.mid(12);
    } else {
        m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }

    if (!msg.remoteId.startsWith(QStringLiteral("local_draft_"))) {
        m_composeRemoteDraftId = msg.remoteId;
        m_composeRemoteDraftAccountId = msg.accountId;
    } else {
        m_composeRemoteDraftId = savedDraft.remoteDraftId;
        m_composeRemoteDraftAccountId = savedDraft.remoteDraftId.isEmpty() ? QString() : msg.accountId;
    }
    m_composeLocalRemoteId = msg.remoteId;
    m_composeLocalAccountId = msg.accountId;
    m_composeEditingDraft = true;
    m_composeDirty = false;
    m_composeAccountId = msg.accountId;

    const auto ids = m_identitiesModel.identities();
    int pickedIdx = -1;
    if (!savedDraft.identityId.isEmpty()) {
        for (int i = 0; i < ids.size(); ++i) {
            if (ids[i].id == savedDraft.identityId) {
                pickedIdx = i;
                break;
            }
        }
    }
    if (pickedIdx < 0 && !msg.fromEmail.isEmpty()) {
        for (int i = 0; i < ids.size(); ++i) {
            if (ids[i].accountId == msg.accountId
                && ids[i].email.compare(msg.fromEmail, Qt::CaseInsensitive) == 0) {
                pickedIdx = i;
                break;
            }
        }
    }
    if (pickedIdx < 0) {
        for (int i = 0; i < ids.size(); ++i) {
            if (ids[i].accountId == msg.accountId && ids[i].isDefault) {
                pickedIdx = i;
                break;
            }
        }
    }
    if (pickedIdx < 0) {
        for (int i = 0; i < ids.size(); ++i) {
            if (ids[i].accountId == msg.accountId) {
                pickedIdx = i;
                break;
            }
        }
    }
    if (pickedIdx < 0 && !ids.isEmpty())
        pickedIdx = 0;
    m_composeIdentityIndex = pickedIdx;

    m_composeTo = formatAddresses(msg.to);
    m_composeCc = formatAddresses(msg.cc);
    m_composeBcc = formatAddresses(msg.bcc);
    m_composeSubject = msg.subject;
    m_composeReplyToMessageId = !msg.inReplyTo.isEmpty() ? msg.inReplyTo : savedDraft.replyToMessageId;
    if (!msg.remoteThreadId.isEmpty() && !msg.remoteThreadId.startsWith(QStringLiteral("local_draft_")))
        m_composeThreadRemoteId = msg.remoteThreadId;
    else
        m_composeThreadRemoteId = savedDraft.threadRemoteId;
    m_composeBodyHtml = draftEditableHtmlBody(msg);
    m_composeBodyText = msg.bodyText;
    m_composeEditor.setHtmlContent(m_composeBodyHtml, true);

    QStringList attPaths;
    for (const QString &p : savedDraft.attachmentPaths) {
        if (!p.isEmpty() && QFile::exists(p) && !attPaths.contains(p))
            attPaths << p;
    }
    const QString expectedDraftId = m_composeDraftId;
    for (const auto &att : msg.attachments) {
        if (att.isInline)
            continue;
        if (!att.localCachePath.isEmpty() && QFile::exists(att.localCachePath)) {
            if (!attPaths.contains(att.localCachePath))
                attPaths << att.localCachePath;
        } else if (!m_demoMode && !att.id.isEmpty()) {
            QString safeMsg = msg.id;
            safeMsg.replace('/', '_');
            safeMsg.replace(':', '_');
            const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                                     + "/draft_attachments/" + safeMsg;
            QDir().mkpath(cacheDir);
            const QString safeName = att.filename.isEmpty() ? QStringLiteral("attachment") : att.filename;
            const QString destPath = cacheDir + "/" + safeName;
            if (QFile::exists(destPath)) {
                if (!attPaths.contains(destPath))
                    attPaths << destPath;
            } else {
                m_syncEngine->downloadAttachment(att.id, destPath, [this, expectedDraftId, destPath](bool ok, const QString &) {
                    if (!ok || !m_composeOpen || m_composeDraftId != expectedDraftId)
                        return;
                    QStringList cur = m_composeAttachmentsModel.paths();
                    if (!cur.contains(destPath)) {
                        cur << destPath;
                        m_composeAttachmentsModel.setPaths(cur);
                    }
                });
            }
        }
    }
    m_composeAttachmentsModel.setPaths(attPaths);
    m_composeError.clear();
    m_composeDraftSavedText.clear();
    m_composeOpen = true;
    emit composeChanged();

    if (!m_demoMode && msg.bodyText.isEmpty() && msg.bodyHtml.isEmpty()
        && !msg.remoteId.startsWith(QStringLiteral("local_draft_"))) {
        m_syncEngine->fetchMessageBody(msg.id, [this, messageId, expectedDraftId](bool ok, const QString &) {
            if (!ok || !m_db || !m_composeOpen || m_composeDraftId != expectedDraftId || m_composeDirty)
                return;
            const MessageRecord refreshed = m_db->message(messageId);
            const QString body = draftEditableHtmlBody(refreshed);
            if (!body.isEmpty()) {
                m_composeBodyHtml = body;
                m_composeBodyText = refreshed.bodyText;
                m_composeEditor.setHtmlContent(m_composeBodyHtml, true);
                emit composeChanged();
            }
        });
    }
}

void Backend::openSelectedDraft() {
    if (!m_selectedThreadDraftMessageId.isEmpty())
        openDraftMessage(m_selectedThreadDraftMessageId);
}

void Backend::openDraftForThread(const QString &threadId) {
    if (!m_db || threadId.isEmpty())
        return;
    if (m_selectedThreadId != threadId)
        selectThread(threadId);
    const auto msgs = m_db->threadMessages(threadId);
    QString draftId;
    for (const auto &m : msgs) {
        if (isDraftMessageRecord(m))
            draftId = m.id;
    }
    if (!draftId.isEmpty())
        openDraftMessage(draftId);
}

void Backend::discardDraftMessage(const QString &messageId) {
    if (!m_db || messageId.isEmpty())
        return;
    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty() || !isDraftMessageRecord(msg))
        return;

    const int oldIdx = m_threadListModel.indexOfThread(m_selectedThreadId);

    for (const auto &d : m_db->drafts(msg.accountId)) {
        if ((!d.remoteDraftId.isEmpty() && d.remoteDraftId == msg.remoteId)
            || (QStringLiteral("local_draft_") + d.id == msg.remoteId)) {
            m_db->deleteDraft(d.id);
        }
    }
    m_db->deleteMessagesByRemoteIds(msg.accountId, {msg.remoteId});

    if (!m_demoMode && !msg.remoteId.startsWith(QStringLiteral("local_draft_"))) {
        m_syncEngine->deleteDraft(msg.accountId, msg.remoteId, [](bool, const QString &) {});
    }

    refreshSidebar();
    refreshThreads();
    advanceSelectionIfMissing(oldIdx);
    showToast(tr("Draft discarded"));
}

void Backend::discardSelectedDraft() {
    if (!m_selectedThreadDraftMessageId.isEmpty())
        discardDraftMessage(m_selectedThreadDraftMessageId);
}

void Backend::openReply(bool replyAll) {
    if (!m_db || m_selectedThreadId.isEmpty())
        return;
    const auto msgs = m_db->threadMessages(m_selectedThreadId);
    if (msgs.isEmpty())
        return;
    const MessageRecord &last = msgs.last();

    m_draftAutosaveTimer.stop();
    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeRemoteDraftId.clear();
    m_composeRemoteDraftAccountId.clear();
    m_composeLocalRemoteId.clear();
    m_composeLocalAccountId.clear();
    m_composeEditingDraft = false;
    m_composeDirty = false;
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
    m_composeBodyHtml = (sig.isEmpty() ? QStringLiteral("<p><br></p>") : sig) + quoteHtmlReply(last);
    m_composeBodyText.clear();
    m_composeEditor.setHtmlContent(m_composeBodyHtml, true);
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

    m_draftAutosaveTimer.stop();
    m_composeDraftId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_composeRemoteDraftId.clear();
    m_composeRemoteDraftAccountId.clear();
    m_composeLocalRemoteId.clear();
    m_composeLocalAccountId.clear();
    m_composeEditingDraft = false;
    m_composeDirty = false;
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
    const QString fwdBody = cleanPlainMessageBody(last).toHtmlEscaped().replace('\n', QStringLiteral("<br>"));
    const QString fwdHeader = QStringLiteral("<p>---------- Forwarded message ----------<br>From: %1<br>Subject: %2</p><p>%3</p>")
                                  .arg(EmailAddress{last.fromName, last.fromEmail}.formatted().toHtmlEscaped(),
                                       last.subject.toHtmlEscaped(), fwdBody);
    m_composeBodyHtml = (sig.isEmpty() ? QStringLiteral("<p><br></p>") : sig) + fwdHeader;
    m_composeBodyText.clear();
    m_composeEditor.setHtmlContent(m_composeBodyHtml, true);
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
    if (!data.body.isEmpty()) {
        const QString bodyHtml = HtmlSanitizer::composeTextToHtml(data.body);
        m_composeBodyHtml = (bodyHtml.isEmpty() ? HtmlSanitizer::plainTextToHtml(data.body) : bodyHtml)
                            + m_composeBodyHtml;
        m_composeBodyText.clear();
        m_composeEditor.setHtmlContent(m_composeBodyHtml, true);
    }
    m_composeDirty = true;
    emit composeChanged();
}

void Backend::closeCompose() {
    m_draftAutosaveTimer.stop();
    m_composeEditor.flushChanges();
    const bool hadEdits = m_composeDirty;
    saveDraftNow();

    const bool hasContent = !m_composeLocalRemoteId.isEmpty() && !m_composeAccountId.isEmpty();
    const bool shouldSyncRemote = hadEdits && hasContent && !m_demoMode;

    DraftRecord syncDraftRec;
    IdentityRecord syncIdentity;
    QString oldLocalRemoteId;
    QString oldThreadId;
    if (shouldSyncRemote) {
        const auto ids = m_identitiesModel.identities();
        if (m_composeIdentityIndex >= 0 && m_composeIdentityIndex < ids.size()) {
            syncIdentity = ids[m_composeIdentityIndex];
            syncDraftRec.id = m_composeDraftId;
            syncDraftRec.accountId = syncIdentity.accountId;
            syncDraftRec.remoteDraftId = (m_composeRemoteDraftAccountId == syncIdentity.accountId)
                                             ? m_composeRemoteDraftId
                                             : QString();
            syncDraftRec.identityId = syncIdentity.id;
            syncDraftRec.replyToMessageId = m_composeReplyToMessageId;
            syncDraftRec.threadRemoteId = m_composeThreadRemoteId;
            syncDraftRec.to = MimeCodec::parseAddressList(m_composeTo);
            syncDraftRec.cc = MimeCodec::parseAddressList(m_composeCc);
            syncDraftRec.bcc = MimeCodec::parseAddressList(m_composeBcc);
            syncDraftRec.subject = m_composeSubject;
            syncDraftRec.bodyHtml = resolvedComposeHtml();
            syncDraftRec.bodyText = resolvedComposePlainText();
            syncDraftRec.attachmentPaths = m_composeAttachmentsModel.paths();
            syncDraftRec.updatedAt = QDateTime::currentMSecsSinceEpoch();
            oldLocalRemoteId = m_composeLocalRemoteId;
            const QString effectiveTid = !m_composeThreadRemoteId.isEmpty() ? m_composeThreadRemoteId : oldLocalRemoteId;
            oldThreadId = QString("%1::t::%2").arg(syncIdentity.accountId, effectiveTid);
        }
    }

    m_composeOpen = false;
    m_composeDirty = false;
    if (hadEdits && hasContent) {
        refreshSidebar();
        refreshThreads();
        refreshSelectedThread();
    }
    emit composeChanged();

    if (shouldSyncRemote && !syncIdentity.accountId.isEmpty()) {
        m_syncEngine->saveDraft(syncDraftRec, syncIdentity, oldLocalRemoteId,
                                [this, draftId = syncDraftRec.id, oldThreadId, accountId = syncIdentity.accountId](
                                    bool ok, const QString &savedRemoteId, const QString &savedRemoteThreadId,
                                    const QString &) {
                                    if (!ok || savedRemoteId.isEmpty())
                                        return;
                                    const QString newThreadId = QString("%1::t::%2").arg(accountId, savedRemoteThreadId);
                                    if (m_selectedThreadId == oldThreadId && !oldThreadId.isEmpty() && newThreadId != oldThreadId)
                                        selectThread(newThreadId);
                                    if (m_composeOpen && m_composeDraftId == draftId) {
                                        m_composeRemoteDraftId = savedRemoteId;
                                        m_composeRemoteDraftAccountId = accountId;
                                        m_composeLocalRemoteId = savedRemoteId;
                                        m_composeLocalAccountId = accountId;
                                        m_composeThreadRemoteId = savedRemoteThreadId;
                                    }
                                });
    }
}

void Backend::discardCompose() {
    m_draftAutosaveTimer.stop();
    const int oldIdx = m_threadListModel.indexOfThread(m_selectedThreadId);
    const QString draftId = m_composeDraftId;
    const QString localAcc = m_composeLocalAccountId.isEmpty() ? m_composeAccountId : m_composeLocalAccountId;
    const QString localRid = m_composeLocalRemoteId;
    const QString remoteAcc = m_composeRemoteDraftAccountId.isEmpty() ? m_composeAccountId : m_composeRemoteDraftAccountId;
    const QString remoteRid = m_composeRemoteDraftId;

    if (m_db) {
        if (!draftId.isEmpty())
            m_db->deleteDraft(draftId);
        QStringList localDeletes;
        if (!localRid.isEmpty())
            localDeletes << localRid;
        if (!draftId.isEmpty()) {
            const QString synthetic = QStringLiteral("local_draft_") + draftId;
            if (!localDeletes.contains(synthetic))
                localDeletes << synthetic;
        }
        if (!localAcc.isEmpty() && !localDeletes.isEmpty())
            m_db->deleteMessagesByRemoteIds(localAcc, localDeletes);
        if (!remoteAcc.isEmpty() && !remoteRid.isEmpty()
            && (remoteAcc != localAcc || !localDeletes.contains(remoteRid))) {
            m_db->deleteMessagesByRemoteIds(remoteAcc, {remoteRid});
        }
    }

    if (!m_demoMode && !remoteAcc.isEmpty() && !remoteRid.isEmpty()
        && !remoteRid.startsWith(QStringLiteral("local_draft_"))) {
        m_syncEngine->deleteDraft(remoteAcc, remoteRid, [](bool, const QString &) {});
    }

    m_composeOpen = false;
    m_composeEditingDraft = false;
    m_composeDirty = false;
    m_composeRemoteDraftId.clear();
    m_composeRemoteDraftAccountId.clear();
    m_composeLocalRemoteId.clear();
    m_composeLocalAccountId.clear();
    m_composeDraftSavedText.clear();
    emit composeChanged();

    refreshSidebar();
    refreshThreads();
    advanceSelectionIfMissing(oldIdx);
    showToast(tr("Draft discarded"));
}

void Backend::scheduleDraftAutosave() {
    if (m_composeOpen)
        m_draftAutosaveTimer.start();
}

void Backend::saveDraftNow() {
    m_composeEditor.flushChanges();
    if (!m_db || m_composeAccountId.isEmpty() || !m_composeDirty)
        return;
    const QString plainBody = resolvedComposePlainText();
    if (m_composeTo.trimmed().isEmpty() && m_composeCc.trimmed().isEmpty() && m_composeBcc.trimmed().isEmpty()
        && m_composeSubject.trimmed().isEmpty() && plainBody.trimmed().isEmpty()
        && m_composeAttachmentsModel.paths().isEmpty()) {
        return;
    }

    const auto ids = m_identitiesModel.identities();
    IdentityRecord identity;
    if (m_composeIdentityIndex >= 0 && m_composeIdentityIndex < ids.size())
        identity = ids[m_composeIdentityIndex];

    DraftRecord d;
    d.id = m_composeDraftId;
    d.accountId = m_composeAccountId;
    d.remoteDraftId = (m_composeRemoteDraftAccountId == m_composeAccountId) ? m_composeRemoteDraftId : QString();
    d.identityId = identity.id;
    d.replyToMessageId = m_composeReplyToMessageId;
    d.threadRemoteId = m_composeThreadRemoteId;
    d.to = MimeCodec::parseAddressList(m_composeTo);
    d.cc = MimeCodec::parseAddressList(m_composeCc);
    d.bcc = MimeCodec::parseAddressList(m_composeBcc);
    d.subject = m_composeSubject;
    d.bodyHtml = resolvedComposeHtml();
    d.bodyText = plainBody;
    d.attachmentPaths = m_composeAttachmentsModel.paths();
    d.updatedAt = QDateTime::currentMSecsSinceEpoch();
    m_db->saveDraft(d);

    if (!m_composeLocalAccountId.isEmpty() && m_composeLocalAccountId != m_composeAccountId
        && !m_composeLocalRemoteId.isEmpty()) {
        if (m_composeLocalRemoteId.startsWith(QStringLiteral("local_draft_")))
            m_db->deleteMessagesByRemoteIds(m_composeLocalAccountId, {m_composeLocalRemoteId});
        m_composeLocalRemoteId.clear();
    }

    const QString localRemoteId = !m_composeLocalRemoteId.isEmpty()
                                      ? m_composeLocalRemoteId
                                      : (QStringLiteral("local_draft_") + m_composeDraftId);
    m_composeLocalRemoteId = localRemoteId;
    m_composeLocalAccountId = m_composeAccountId;

    MessageRecord msg;
    msg.accountId = m_composeAccountId;
    msg.remoteId = localRemoteId;
    msg.remoteThreadId = !m_composeThreadRemoteId.isEmpty() ? m_composeThreadRemoteId : localRemoteId;
    msg.inReplyTo = m_composeReplyToMessageId;
    msg.fromName = identity.name;
    msg.fromEmail = identity.email;
    msg.to = d.to;
    msg.cc = d.cc;
    msg.bcc = d.bcc;
    msg.subject = d.subject;
    msg.bodyText = d.bodyText;
    msg.bodyHtml = d.bodyHtml;
    msg.snippet = MimeCodec::snippetFromBody(d.bodyText, d.bodyHtml);
    msg.dateMs = d.updatedAt;
    msg.isRead = true;
    msg.isDraft = true;
    msg.hasAttachments = !d.attachmentPaths.isEmpty();
    const MailboxRecord draftsMb = m_db->mailboxByRole(m_composeAccountId, "drafts");
    if (!draftsMb.remoteId.isEmpty())
        msg.remoteMailboxIds = {draftsMb.remoteId};

    m_db->upsertMessagesBatch(m_composeAccountId, {msg}, m_composeAccountId.startsWith("demo_"));
    if (!m_composeOpen) {
        refreshSidebar();
        refreshThreads();
        refreshSelectedThread();
    }

    m_composeDraftSavedText = tr("Draft saved locally");
    emit composeChanged();
}

void Backend::setComposeIdentityIndex(int idx) {
    const auto ids = m_identitiesModel.identities();
    if (idx >= 0 && idx < ids.size() && idx != m_composeIdentityIndex) {
        m_composeIdentityIndex = idx;
        m_composeAccountId = ids[idx].accountId;
        m_composeDirty = true;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeTo(const QString &v) {
    if (m_composeTo != v) {
        m_composeTo = v;
        m_composeDirty = true;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeCc(const QString &v) {
    if (m_composeCc != v) {
        m_composeCc = v;
        m_composeDirty = true;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeBcc(const QString &v) {
    if (m_composeBcc != v) {
        m_composeBcc = v;
        m_composeDirty = true;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeSubject(const QString &v) {
    if (m_composeSubject != v) {
        m_composeSubject = v;
        m_composeDirty = true;
        scheduleDraftAutosave();
        emit composeChanged();
    }
}

void Backend::setComposeBodyHtml(const QString &v) {
    if (m_composeBodyHtml != v) {
        m_composeBodyHtml = v;
        m_composeBodyText.clear();
        m_composeEditor.setHtmlContent(v, false);
        m_composeDirty = true;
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
        m_composeDirty = true;
        scheduleDraftAutosave();
    });
}

void Backend::removeComposeAttachment(int index) {
    QStringList cur = m_composeAttachmentsModel.paths();
    if (index >= 0 && index < cur.size()) {
        cur.removeAt(index);
        m_composeAttachmentsModel.setPaths(cur);
        m_composeDirty = true;
        scheduleDraftAutosave();
    }
}

void Backend::sendCompose() {
    m_draftAutosaveTimer.stop();
    m_composeEditor.flushChanges();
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
    draft.remoteDraftId = (m_composeRemoteDraftAccountId == identity.accountId) ? m_composeRemoteDraftId : QString();
    draft.identityId = identity.id;
    draft.replyToMessageId = m_composeReplyToMessageId;
    draft.threadRemoteId = m_composeThreadRemoteId;
    draft.to = toAddrs;
    draft.cc = ccAddrs;
    draft.bcc = bccAddrs;
    draft.subject = m_composeSubject;
    draft.bodyHtml = resolvedComposeHtml();
    draft.bodyText = resolvedComposePlainText();
    draft.attachmentPaths = m_composeAttachmentsModel.paths();

    const int oldIdx = m_threadListModel.indexOfThread(m_selectedThreadId);
    const QString oldLocalAcc = m_composeLocalAccountId;
    const QString oldLocalRid = m_composeLocalRemoteId;
    const QString oldRemoteAcc = m_composeRemoteDraftAccountId;
    const QString oldRemoteRid = m_composeRemoteDraftId;

    m_composeSending = true;
    m_composeError.clear();
    emit composeChanged();

    m_syncEngine->sendDraft(draft, identity, [this, draft, oldIdx, oldLocalAcc, oldLocalRid, oldRemoteAcc, oldRemoteRid](
                                                 bool ok, const QString &err) {
        m_composeSending = false;
        if (ok) {
            if (m_db) {
                if (!oldLocalAcc.isEmpty() && !oldLocalRid.isEmpty()
                    && (oldLocalAcc != draft.accountId || oldLocalRid != draft.remoteDraftId)) {
                    m_db->deleteMessagesByRemoteIds(oldLocalAcc, {oldLocalRid});
                }
                if (!oldRemoteAcc.isEmpty() && !oldRemoteRid.isEmpty() && oldRemoteAcc != draft.accountId) {
                    m_db->deleteMessagesByRemoteIds(oldRemoteAcc, {oldRemoteRid});
                    if (!m_demoMode && !oldRemoteRid.startsWith(QStringLiteral("local_draft_")))
                        m_syncEngine->deleteDraft(oldRemoteAcc, oldRemoteRid, [](bool, const QString &) {});
                }
            }
            m_composeOpen = false;
            m_composeEditingDraft = false;
            m_composeDirty = false;
            m_composeRemoteDraftId.clear();
            m_composeRemoteDraftAccountId.clear();
            m_composeLocalRemoteId.clear();
            m_composeLocalAccountId.clear();
            m_composeDraftSavedText.clear();
            refreshSidebar();
            refreshThreads();
            advanceSelectionIfMissing(oldIdx);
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

void Backend::refreshCurrentDate() {
    if (m_phase2)
        m_phase2->refreshCurrentDate();
}

void Backend::refreshCurrentDateForTest(const QDate &today) {
    if (m_phase2)
        m_phase2->refreshCurrentDate(today);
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
    m_composeDirty = true;
    emit composeChanged();
}

void Backend::syncContactsNow() {
    if (m_phase2)
        m_phase2->syncContactsNow();
}

QString Backend::loadOrCreateMcpToken() {
    QString token;
    if (m_secrets)
        token = m_secrets->loadSecret(QStringLiteral("_mailien_mcp"), QStringLiteral("http_bearer_token")).trimmed();
    if (token.isEmpty() && m_db)
        token = m_db->setting(QStringLiteral("mcp_http_token")).trimmed();
    if (token.isEmpty()) {
        token = McpHttpServer::generateBearerToken();
        bool storedInKeyring = false;
        if (m_secrets)
            storedInKeyring = m_secrets->storeSecret(QStringLiteral("_mailien_mcp"), QStringLiteral("http_bearer_token"), token);
        if (!storedInKeyring && m_db)
            m_db->setSetting(QStringLiteral("mcp_http_token"), token);
    }
    return token;
}

void Backend::startMcpTransports(const QString &socketName) {
    m_mcpTransportsActive = true;
    m_mcpSocketName = socketName;
    applyMcpPolicyAndTransports();
}

void Backend::applyMcpPolicyAndTransports() {
    if (m_mcpServer)
        m_mcpServer->setPolicy(McpPolicy{m_mcpEnabled, m_mcpAllowSend, m_mcpAllowPermanentDelete});

    if (m_mcpTransportsActive) {
        if (m_mcpEnabled) {
            if (m_mcpSocketServer && !m_mcpSocketServer->isRunning())
                m_mcpSocketServer->start(m_mcpSocketName);
            if (m_mcpHttpServer) {
                m_mcpHttpServer->setBearerToken(m_mcpHttpToken);
                if (m_mcpHttpEnabled) {
                    if (!m_mcpHttpServer->isRunning() || m_mcpHttpServer->port() != static_cast<quint16>(m_mcpHttpPort)) {
                        if (!m_mcpHttpServer->start(static_cast<quint16>(m_mcpHttpPort)))
                            showToast(tr("Could not start MCP HTTP server on port %1").arg(m_mcpHttpPort));
                    }
                } else {
                    m_mcpHttpServer->stop();
                }
            }
        } else {
            if (m_mcpSocketServer)
                m_mcpSocketServer->stop();
            if (m_mcpHttpServer)
                m_mcpHttpServer->stop();
        }
    }
    emit mcpChanged();
}

QString Backend::mcpHttpUrl() const {
    const int p = (m_mcpHttpServer && m_mcpHttpServer->isRunning()) ? m_mcpHttpServer->port() : m_mcpHttpPort;
    return QStringLiteral("http://127.0.0.1:%1/mcp").arg(p);
}

QString Backend::mcpStdioConfigJson() const {
    QJsonObject server;
    server["command"] = QStringLiteral("mailien");
    server["args"] = QJsonArray{QStringLiteral("--mcp")};
    QJsonObject root;
    root["mcpServers"] = QJsonObject{{QStringLiteral("mailien"), server}};
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

QString Backend::mcpHttpConfigJson() const {
    QJsonObject headers;
    headers["Authorization"] = QStringLiteral("Bearer ") + m_mcpHttpToken;
    QJsonObject server;
    server["url"] = mcpHttpUrl();
    server["headers"] = headers;
    QJsonObject root;
    root["mcpServers"] = QJsonObject{{QStringLiteral("mailien"), server}};
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

void Backend::setMcpEnabled(bool enabled) {
    if (m_mcpEnabled == enabled)
        return;
    m_mcpEnabled = enabled;
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_enabled"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    applyMcpPolicyAndTransports();
}

void Backend::setMcpAllowSend(bool enabled) {
    if (m_mcpAllowSend == enabled)
        return;
    m_mcpAllowSend = enabled;
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_allow_send"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    applyMcpPolicyAndTransports();
}

void Backend::setMcpAllowPermanentDelete(bool enabled) {
    if (m_mcpAllowPermanentDelete == enabled)
        return;
    m_mcpAllowPermanentDelete = enabled;
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_allow_permanent_delete"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    applyMcpPolicyAndTransports();
}

void Backend::setMcpHttpEnabled(bool enabled) {
    if (m_mcpHttpEnabled == enabled)
        return;
    m_mcpHttpEnabled = enabled;
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_http_enabled"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    applyMcpPolicyAndTransports();
}

void Backend::setMcpHttpPort(int port) {
    const int clamped = std::clamp(port, 1024, 65535);
    if (m_mcpHttpPort == clamped)
        return;
    m_mcpHttpPort = clamped;
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_http_port"), QString::number(clamped));
    applyMcpPolicyAndTransports();
}

void Backend::regenerateMcpHttpToken() {
    m_mcpHttpToken = McpHttpServer::generateBearerToken();
    bool storedInKeyring = false;
    if (m_secrets)
        storedInKeyring = m_secrets->storeSecret(QStringLiteral("_mailien_mcp"), QStringLiteral("http_bearer_token"), m_mcpHttpToken);
    if (m_db)
        m_db->setSetting(QStringLiteral("mcp_http_token"), storedInKeyring ? QString() : m_mcpHttpToken);
    applyMcpPolicyAndTransports();
    showToast(tr("MCP HTTP token regenerated"));
}

void Backend::copyToClipboard(const QString &text, const QString &toastMessage) {
    if (auto *cb = QGuiApplication::clipboard())
        cb->setText(text);
    if (!toastMessage.isEmpty())
        showToast(toastMessage);
}

void Backend::refreshSelectedThreadScam() {
    ScamAssessmentRecord next;
    if (m_db && !m_selectedThreadId.isEmpty()) {
        next = m_db->threadScamAssessment(m_selectedThreadId);
        // If no assessment cached yet and Scam Shield is enabled, run fast local check on open
        if (next.messageId.isEmpty() && m_scamShield && m_scamShield->config().enabled) {
            const auto msgs = m_db->threadMessages(m_selectedThreadId);
            for (int i = msgs.size() - 1; i >= 0; --i) {
                if (!msgs[i].isDraft) {
                    const ScamAssessmentRecord local = m_scamShield->analyzeMessageLocal(msgs[i]);
                    if (!local.messageId.isEmpty()) {
                        m_db->upsertScamAssessment(local);
                        if (local.isFlagged())
                            m_threadListModel.setScamRiskMap(m_db->threadScamRiskMap());
                        next = local;
                        break;
                    }
                }
            }
        }
    }
    m_selectedThreadScam = next;
    emit scamShieldChanged();
}

void Backend::checkSelectedThreadScam(bool forceAi) {
    if (!m_scamShield || m_selectedThreadId.isEmpty())
        return;
    m_scamCheckBusy = true;
    emit scamShieldChanged();
    const QString tid = m_selectedThreadId;
    m_scamShield->checkThread(tid, forceAi, [this, tid, forceAi](const ScamAssessmentRecord &rec, const QString &err) {
        m_scamCheckBusy = false;
        if (tid == m_selectedThreadId)
            m_selectedThreadScam = rec;
        if (m_db)
            m_threadListModel.setScamRiskMap(m_db->threadScamRiskMap());
        emit scamShieldChanged();
        if (!err.isEmpty()) {
            showToast(err);
        } else {
            const QString eff = rec.effectiveRiskLevel();
            if (eff == QLatin1String("likely_scam"))
                showToast(tr("Scam Shield: Likely scam detected"));
            else if (eff == QLatin1String("suspicious"))
                showToast(tr("Scam Shield: Suspicious signals found"));
            else if (forceAi)
                showToast(tr("Scam Shield: Looks safe"));
        }
    });
}

void Backend::trustSelectedThreadSender() {
    if (!m_scamShield || m_selectedThreadId.isEmpty())
        return;
    m_scamShield->markThreadSafeAndTrust(m_selectedThreadId);
    refreshSelectedThreadScam();
    refreshThreads();
    showToast(tr("Sender marked safe and trusted"));
}

void Backend::markSelectedThreadAsScam() {
    if (!m_scamShield || m_selectedThreadId.isEmpty())
        return;
    m_scamShield->markThreadAsScam(m_selectedThreadId);
    markSpamSelected();
    showToast(tr("Marked as scam and moved to Spam"));
}

void Backend::setScamShieldEnabled(bool enabled) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.enabled = enabled;
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldAutoLabel(bool enabled) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.autoLabelEnabled = enabled;
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldLabelName(const QString &name) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.autoLabelName = name.trimmed().isEmpty() ? QStringLiteral("Scam Check") : name.trimmed();
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldNotifications(bool enabled) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.desktopNotifications = enabled;
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldAiEnabled(bool enabled) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.aiEnabled = enabled;
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldAiProvider(const QString &provider) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    const QString prevDefault = ScamShield::defaultModelForProvider(cfg.aiProvider);
    cfg.aiProvider = provider.trimmed().toLower();
    if (cfg.aiModel.isEmpty() || cfg.aiModel == prevDefault)
        cfg.aiModel = ScamShield::defaultModelForProvider(cfg.aiProvider);
    if (cfg.aiProvider != QLatin1String("custom"))
        cfg.aiBaseUrl.clear();
    else if (cfg.aiBaseUrl.isEmpty())
        cfg.aiBaseUrl = ScamShield::defaultBaseUrlForProvider(cfg.aiProvider);
    m_scamShield->setConfig(cfg);
    m_scamAiTestResult.clear();
    emit scamShieldChanged();
}

void Backend::setScamShieldAiModel(const QString &model) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.aiModel = model.trimmed();
    m_scamShield->setConfig(cfg);
}

void Backend::setScamShieldAiBaseUrl(const QString &baseUrl) {
    if (!m_scamShield)
        return;
    auto cfg = m_scamShield->config();
    cfg.aiBaseUrl = baseUrl.trimmed();
    m_scamShield->setConfig(cfg);
}

void Backend::saveScamShieldApiKey(const QString &apiKey) {
    if (!m_scamShield)
        return;
    m_scamShield->saveApiKey(apiKey);
    showToast(apiKey.trimmed().isEmpty() ? tr("AI API key cleared") : tr("AI API key saved securely"));
}

void Backend::testScamShieldAi() {
    if (!m_scamShield)
        return;
    m_scamAiTestBusy = true;
    m_scamAiTestOk = false;
    m_scamAiTestResult = tr("Testing AI connection...");
    emit scamShieldChanged();
    m_scamShield->testAiConnection([this](bool ok, const QString &msg) {
        m_scamAiTestBusy = false;
        m_scamAiTestOk = ok;
        m_scamAiTestResult = msg;
        emit scamShieldChanged();
    });
}

void Backend::removeTrustedScamSender(const QString &email) {
    if (m_scamShield)
        m_scamShield->removeTrustedSender(email);
}

QString Backend::scamDefaultModelForProvider(const QString &provider) const {
    return ScamShield::defaultModelForProvider(provider);
}

QString Backend::scamDefaultBaseUrlForProvider(const QString &provider) const {
    if (provider.trimmed().toLower() == QLatin1String("mailien_cloud") && m_cloudClient)
        return m_cloudClient->baseUrl();
    return ScamShield::defaultBaseUrlForProvider(provider);
}

QString Backend::cloudSyncError() const {
    if (!m_cloudSyncUiError.isEmpty())
        return m_cloudSyncUiError;
    return m_cloudSync ? m_cloudSync->lastError() : QString();
}

bool Backend::setCloudApiUrl(const QString &url) {
    if (!m_cloudClient)
        return false;
    const bool wasSignedIn = m_cloudClient->isSignedIn();
    const QString prevUrl = m_cloudClient->baseUrl();

    QString err;
    if (!m_cloudClient->updateBaseUrl(url, &err)) {
        m_cloudServerError = err;
        m_cloudServerStatus.clear();
        emit cloudAccountChanged();
        return false;
    }

    m_cloudServerError.clear();
    m_cloudChallengeId.clear();
    m_cloudAuthBusy = false;
    m_cloudAuthStatus.clear();
    m_cloudAuthError.clear();
    m_cloudBillingBusy = false;
    m_cloudAccountBusy = false;
    m_cloudBillingUrl.clear();
    m_cloudAccountStatus.clear();
    m_cloudAccountError.clear();
    m_cloudVaultBusy = false;
    m_cloudRecoveryKeyDisplay.clear();
    m_cloudSyncUiError.clear();

    const QString newUrl = m_cloudClient->baseUrl();
    const bool isDefault = (newUrl == cloudDefaultApiUrl());
    if (wasSignedIn && prevUrl != newUrl) {
        m_cloudServerStatus = isDefault
            ? tr("Server URL reset to default (%1) and signed out of previous server.").arg(newUrl)
            : tr("Server URL updated to %1 and signed out of previous server.").arg(newUrl);
    } else {
        m_cloudServerStatus = isDefault
            ? tr("Server URL reset to default (%1).").arg(newUrl)
            : tr("Server URL saved: %1").arg(newUrl);
    }

    emit cloudAuthChanged();
    emit cloudAccountChanged();
    emit cloudSyncChanged();
    emit scamShieldChanged();
    showToast(isDefault ? tr("Cloud server URL reset to default") : tr("Cloud server URL updated"));
    return true;
}

void Backend::resetCloudApiUrl() {
    setCloudApiUrl(QString());
}

void Backend::startCloudAuth(const QString &email) {
    if (!m_cloudClient)
        return;
    const QString trimmed = email.trimmed();
    if (trimmed.isEmpty() || !trimmed.contains(QLatin1Char('@'))) {
        m_cloudAuthError = tr("Enter a valid email address.");
        m_cloudAuthStatus.clear();
        emit cloudAuthChanged();
        return;
    }

    m_cloudAuthBusy = true;
    m_cloudAuthError.clear();
    m_cloudAuthStatus = tr("Sending login code...");
    emit cloudAuthChanged();

    QPointer<Backend> self(this);
    m_cloudClient->startAuth(trimmed, [self, trimmed](bool ok, const QString &challengeId, int expiresInSec, const CloudApiError &err) {
        if (!self)
            return;
        self->m_cloudAuthBusy = false;
        if (!ok) {
            self->m_cloudAuthStatus.clear();
            self->m_cloudAuthError = err.message.isEmpty() ? tr("Failed to start Mailien Cloud sign-in.") : err.message;
        } else {
            self->m_cloudChallengeId = challengeId;
            self->m_cloudAuthError.clear();
            const int mins = std::max(1, expiresInSec / 60);
            self->m_cloudAuthStatus = tr("Sent a 6-digit login code to %1 (valid for %2 min).").arg(trimmed).arg(mins);
        }
        emit self->cloudAuthChanged();
    });
}

void Backend::verifyCloudAuth(const QString &codeOrToken, const QString &deviceName) {
    if (!m_cloudClient)
        return;
    QString raw = codeOrToken.trimmed();
    QString effectiveChallengeId = m_cloudChallengeId;
    bool isMagicToken = false;

    if (raw.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
        || raw.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)) {
        const QUrl u(raw);
        const QUrlQuery q(u);
        const QString qChallenge = q.queryItemValue(QStringLiteral("challenge_id")).trimmed();
        const QString qToken = q.queryItemValue(QStringLiteral("token")).trimmed();
        if (!qChallenge.isEmpty())
            effectiveChallengeId = qChallenge;
        if (!qToken.isEmpty()) {
            raw = qToken;
            isMagicToken = true;
        }
    }

    if (!isMagicToken) {
        QString digitsOnly = raw;
        digitsOnly.remove(QLatin1Char(' '));
        digitsOnly.remove(QLatin1Char('-'));
        static const QRegularExpression sixDigitsRe(QStringLiteral("^\\d{6}$"));
        if (sixDigitsRe.match(digitsOnly).hasMatch()) {
            raw = digitsOnly;
            isMagicToken = false;
        } else {
            isMagicToken = true;
        }
    }

    if (effectiveChallengeId.isEmpty()) {
        m_cloudAuthError = tr("Request a login code first.");
        emit cloudAuthChanged();
        return;
    }
    if (raw.isEmpty()) {
        m_cloudAuthError = tr("Enter your 6-digit login code or verification token.");
        emit cloudAuthChanged();
        return;
    }

    m_cloudAuthBusy = true;
    m_cloudAuthError.clear();
    m_cloudAuthStatus = tr("Verifying login code...");
    emit cloudAuthChanged();

    QPointer<Backend> self(this);
    m_cloudClient->verifyAuth(effectiveChallengeId, raw, deviceName, [self](bool ok, const CloudApiError &err) {
        if (!self)
            return;
        self->m_cloudAuthBusy = false;
        if (!ok) {
            self->m_cloudAuthStatus.clear();
            self->m_cloudAuthError = err.message.isEmpty() ? tr("Verification failed.") : err.message;
            emit self->cloudAuthChanged();
            return;
        }
        self->m_cloudChallengeId.clear();
        self->m_cloudAuthError.clear();
        self->m_cloudAuthStatus.clear();
        self->m_cloudAccountBusy = false;
        self->m_cloudAccountStatus.clear();
        self->m_cloudAccountError.clear();
        self->m_cloudBillingUrl.clear();
        emit self->cloudAuthChanged();
        emit self->cloudAccountChanged();
        emit self->cloudSyncChanged();
        self->showToast(tr("Signed in to Mailien Cloud"));

        if (self->m_cloudClient) {
            self->m_cloudClient->fetchMe([self](bool meOk, const CloudApiError &) {
                if (!self || !meOk)
                    return;
                if (self->m_cloudSync && self->m_cloudClient->hasSyncMasterKey() && !self->m_cloudSync->isSyncing())
                    self->m_cloudSync->syncNow(nullptr);
            });
        }
    }, isMagicToken);
}

void Backend::cancelCloudAuth() {
    m_cloudAuthBusy = false;
    m_cloudChallengeId.clear();
    m_cloudAuthStatus.clear();
    m_cloudAuthError.clear();
    emit cloudAuthChanged();
}

void Backend::signOutCloud(bool allDevices) {
    m_cloudAuthBusy = false;
    m_cloudChallengeId.clear();
    m_cloudAuthStatus.clear();
    m_cloudAuthError.clear();
    m_cloudBillingBusy = false;
    m_cloudAccountBusy = false;
    m_cloudAccountStatus.clear();
    m_cloudAccountError.clear();
    m_cloudBillingUrl.clear();
    m_cloudVaultBusy = false;
    m_cloudSyncUiError.clear();
    m_cloudRecoveryKeyDisplay.clear();

    if (m_cloudClient) {
        QPointer<Backend> self(this);
        m_cloudClient->logout(allDevices, [self](bool, const CloudApiError &) {
            if (!self)
                return;
            emit self->cloudAuthChanged();
            emit self->cloudAccountChanged();
            emit self->cloudSyncChanged();
        });
    }
    emit cloudAuthChanged();
    emit cloudAccountChanged();
    emit cloudSyncChanged();
    showToast(tr("Signed out of Mailien Cloud"));
}

void Backend::refreshCloudAccount() {
    if (!m_cloudClient || !m_cloudClient->isSignedIn() || m_cloudAccountBusy)
        return;
    m_cloudAccountBusy = true;
    m_cloudAccountError.clear();
    m_cloudAccountStatus = tr("Refreshing account status...");
    emit cloudAccountChanged();

    QPointer<Backend> self(this);
    m_cloudClient->fetchMe([self](bool ok, const CloudApiError &err) {
        if (!self)
            return;
        self->m_cloudAccountBusy = false;
        if (ok) {
            self->m_cloudAccountError.clear();
            self->m_cloudAccountStatus = tr("Account status updated.");
        } else {
            self->m_cloudAccountStatus.clear();
            self->m_cloudAccountError = err.message.isEmpty() ? tr("Failed to refresh account status.") : err.message;
            self->showToast(self->m_cloudAccountError);
        }
        emit self->cloudAccountChanged();
        emit self->cloudSyncChanged();
    });
}

void Backend::startCloudCheckout(const QString &plan) {
    if (!m_cloudClient || !m_cloudClient->isSignedIn())
        return;
    const QString targetPlan = plan.trimmed().isEmpty() ? QStringLiteral("pro_monthly") : plan.trimmed();
    m_cloudBillingBusy = true;
    m_cloudAccountError.clear();
    m_cloudBillingUrl.clear();
    m_cloudAccountStatus = tr("Opening Stripe Checkout...");
    emit cloudAccountChanged();

    QPointer<Backend> self(this);
    m_cloudClient->createCheckoutSession(targetPlan, [self](bool ok, const QString &checkoutUrl, const CloudApiError &err) {
        if (!self)
            return;
        self->m_cloudBillingBusy = false;
        if (!ok) {
            self->m_cloudAccountStatus.clear();
            self->m_cloudAccountError = err.message.isEmpty() ? tr("Failed to start checkout.") : err.message;
            emit self->cloudAccountChanged();
            self->showToast(self->m_cloudAccountError);
            return;
        }
        self->m_cloudBillingUrl = checkoutUrl;
        const bool opened = QDesktopServices::openUrl(QUrl(checkoutUrl));
        if (opened) {
            self->m_cloudAccountError.clear();
            self->m_cloudAccountStatus = tr("Checkout opened in your browser. Waiting for confirmation...");
        } else {
            self->m_cloudAccountStatus.clear();
            self->m_cloudAccountError = tr("Could not open your browser automatically. Use Copy Link below to open Stripe Checkout.");
        }
        if (self->m_cloudClient)
            self->m_cloudClient->startCheckoutPolling();
        emit self->cloudAccountChanged();
    });
}

void Backend::openCloudBillingPortal() {
    if (!m_cloudClient || !m_cloudClient->isSignedIn())
        return;
    m_cloudBillingBusy = true;
    m_cloudAccountError.clear();
    m_cloudBillingUrl.clear();
    m_cloudAccountStatus = tr("Opening Stripe Billing Portal...");
    emit cloudAccountChanged();

    QPointer<Backend> self(this);
    m_cloudClient->createPortalSession([self](bool ok, const QString &portalUrl, const CloudApiError &err) {
        if (!self)
            return;
        self->m_cloudBillingBusy = false;
        if (!ok) {
            self->m_cloudAccountStatus.clear();
            self->m_cloudAccountError = err.message.isEmpty() ? tr("Failed to open billing portal.") : err.message;
            emit self->cloudAccountChanged();
            self->showToast(self->m_cloudAccountError);
            return;
        }
        self->m_cloudBillingUrl = portalUrl;
        const bool opened = QDesktopServices::openUrl(QUrl(portalUrl));
        if (opened) {
            self->m_cloudAccountError.clear();
            self->m_cloudAccountStatus = tr("Billing portal opened in your browser.");
        } else {
            self->m_cloudAccountStatus.clear();
            self->m_cloudAccountError = tr("Could not open your browser automatically. Use Copy Link below to open the Billing Portal.");
        }
        emit self->cloudAccountChanged();
    });
}

void Backend::clearCloudRecoveryKeyDisplay() {
    if (m_cloudRecoveryKeyDisplay.isEmpty())
        return;
    m_cloudRecoveryKeyDisplay.clear();
    emit cloudSyncChanged();
}

void Backend::setupCloudSyncVault(const QString &customPassphrase) {
    if (!m_cloudSync)
        return;
    m_cloudVaultBusy = true;
    m_cloudSyncUiError.clear();
    m_cloudRecoveryKeyDisplay.clear();
    emit cloudSyncChanged();

    QPointer<Backend> self(this);
    m_cloudSync->setupNewVault(customPassphrase, [self](bool ok, const QString &recoveryKey, const QString &error) {
        if (!self)
            return;
        self->m_cloudVaultBusy = false;
        if (ok) {
            self->m_cloudRecoveryKeyDisplay = recoveryKey;
            self->m_cloudSyncUiError.clear();
            self->showToast(tr("Encrypted sync vault initialized"));
        } else {
            self->m_cloudSyncUiError = error;
        }
        emit self->cloudSyncChanged();
    });
}

void Backend::unlockCloudSyncVault(const QString &keyOrPassphrase) {
    if (!m_cloudSync)
        return;
    m_cloudVaultBusy = true;
    m_cloudSyncUiError.clear();
    emit cloudSyncChanged();

    QPointer<Backend> self(this);
    m_cloudSync->unlockWithRecoveryKey(keyOrPassphrase, [self](bool ok, const QString &error) {
        if (!self)
            return;
        self->m_cloudVaultBusy = false;
        if (ok) {
            self->m_cloudSyncUiError.clear();
            self->showToast(tr("Encrypted sync vault unlocked"));
        } else {
            self->m_cloudSyncUiError = error;
        }
        emit self->cloudSyncChanged();
    });
}

void Backend::syncCloudNow() {
    if (!m_cloudSync)
        return;
    m_cloudSyncUiError.clear();
    QPointer<Backend> self(this);
    m_cloudSync->syncNow([self](bool ok, const QString &error) {
        if (!self)
            return;
        if (ok) {
            self->m_cloudSyncUiError.clear();
            self->showToast(tr("Cloud sync complete"));
        } else {
            self->m_cloudSyncUiError = error;
        }
        emit self->cloudSyncChanged();
    });
    emit cloudSyncChanged();
}

void Backend::rotateCloudSyncKey(const QString &newPassphrase) {
    if (!m_cloudSync)
        return;
    m_cloudVaultBusy = true;
    m_cloudSyncUiError.clear();
    m_cloudRecoveryKeyDisplay.clear();
    emit cloudSyncChanged();

    QPointer<Backend> self(this);
    m_cloudSync->rotateSyncKey(newPassphrase, [self](bool ok, const QString &newRecoveryKey, const QString &error) {
        if (!self)
            return;
        self->m_cloudVaultBusy = false;
        if (ok) {
            self->m_cloudRecoveryKeyDisplay = newRecoveryKey;
            self->m_cloudSyncUiError.clear();
            self->showToast(tr("Sync recovery key rotated"));
        } else {
            self->m_cloudSyncUiError = error;
        }
        emit self->cloudSyncChanged();
    });
}

void Backend::resetCloudSyncVault(bool reuploadFromLocal) {
    if (!m_cloudSync)
        return;
    m_cloudVaultBusy = true;
    m_cloudSyncUiError.clear();
    m_cloudRecoveryKeyDisplay.clear();
    emit cloudSyncChanged();

    QPointer<Backend> self(this);
    m_cloudSync->resetSyncVault(reuploadFromLocal, [self, reuploadFromLocal](bool ok, const QString &newRecoveryKey, const QString &error) {
        if (!self)
            return;
        self->m_cloudVaultBusy = false;
        if (ok) {
            self->m_cloudRecoveryKeyDisplay = newRecoveryKey;
            self->m_cloudSyncUiError.clear();
            self->showToast(reuploadFromLocal
                                ? tr("Cloud sync vault reset and re-uploaded")
                                : tr("Cloud sync vault cleared"));
        } else {
            self->m_cloudSyncUiError = error;
        }
        emit self->cloudSyncChanged();
    });
}

void Backend::reloadMergedCloudState() {
    if (!m_db)
        return;
    m_applyingRemoteState = true;

    if (m_theme) {
        const QString savedTheme = m_db->setting(QStringLiteral("theme_mode"), QStringLiteral("omarchy"));
        m_theme->setThemeMode(savedTheme);
    }

    m_remoteImagesDefault = m_db->setting(QStringLiteral("remote_images_default"), QStringLiteral("block"));
    m_allowedRemoteThreads = m_db->allowedRemoteImages(QStringLiteral("thread"));
    m_allowedRemoteSenders = m_db->allowedRemoteImages(QStringLiteral("sender"));
    updateInterceptorRemotePolicy();

    m_notificationsEnabled = m_db->setting(QStringLiteral("notifications_enabled"), QStringLiteral("1")) == QLatin1String("1");
    if (m_syncEngine)
        m_syncEngine->setNotificationsEnabled(m_notificationsEnabled);

    if (m_scamShield)
        m_scamShield->loadConfig();
    m_threadListModel.setScamRiskMap(m_db->threadScamRiskMap());
    refreshSelectedThreadScam();

    m_mcpAllowSend = m_db->setting(QStringLiteral("mcp_allow_send"), QStringLiteral("1")) == QLatin1String("1");
    m_mcpAllowPermanentDelete = m_db->setting(QStringLiteral("mcp_allow_permanent_delete"), QStringLiteral("1")) == QLatin1String("1");
    applyMcpPolicyAndTransports();

    if (m_phase2) {
        m_phase2->setKeepInTray(m_db->setting(QStringLiteral("keep_in_tray"), QStringLiteral("1")) == QLatin1String("1"));
        m_phase2->setEventRemindersEnabled(m_db->setting(QStringLiteral("event_reminders_enabled"), QStringLiteral("1")) == QLatin1String("1"));
        m_phase2->setCalendarDeduplicateEvents(m_db->setting(QStringLiteral("calendar_dedupe_events"), QStringLiteral("0")) == QLatin1String("1"));
    }

    m_applyingRemoteState = false;

    refreshSelectedThread();
    emit settingsChanged();
    emit remoteImagesChanged();
    emit scamShieldChanged();
    emit mcpChanged();
    emit calendarViewChanged();
}
