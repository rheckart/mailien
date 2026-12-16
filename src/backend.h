#pragma once

#include "cloud_client.h"
#include "cloud_sync_manager.h"
#include "db_store.h"
#include "desktop_integration.h"
#include "filepicker.h"
#include "gmail_oauth.h"
#include "mail_models.h"
#include "mcp_server.h"
#include "mcp_transport.h"
#include "phase2_manager.h"
#include "rich_text_editor.h"
#include "scam_shield.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "theme.h"

#include <QObject>
#include <QSet>
#include <QTimer>
#include <QtWebEngineQuick/QQuickWebEngineProfile>
#include <atomic>

class MailUrlInterceptor;

class Backend : public QObject {
    Q_OBJECT

    // Models
    Q_PROPERTY(QObject *sidebarModel READ sidebarModel CONSTANT)
    Q_PROPERTY(QObject *threadListModel READ threadListModel CONSTANT)
    Q_PROPERTY(QObject *threadMessagesModel READ threadMessagesModel CONSTANT)
    Q_PROPERTY(QObject *labelPickerModel READ labelPickerModel CONSTANT)
    Q_PROPERTY(QObject *accountsModel READ accountsModel CONSTANT)
    Q_PROPERTY(QObject *identitiesModel READ identitiesModel CONSTANT)
    Q_PROPERTY(QObject *composeAttachmentsModel READ composeAttachmentsModel CONSTANT)
    Q_PROPERTY(QObject *composeEditor READ composeEditor CONSTANT)
    Q_PROPERTY(QObject *correspondentModel READ correspondentModel CONSTANT)
    Q_PROPERTY(QObject *calendarsModel READ calendarsModel CONSTANT)
    Q_PROPERTY(QObject *calendarOccurrencesModel READ calendarOccurrencesModel CONSTANT)
    Q_PROPERTY(QObject *addressBooksModel READ addressBooksModel CONSTANT)
    Q_PROPERTY(QObject *contactsModel READ contactsModel CONSTANT)

    // Navigation & Selection
    Q_PROPERTY(int activeModule READ activeModule WRITE setActiveModule NOTIFY activeModuleChanged)
    Q_PROPERTY(QString currentScope READ currentScope NOTIFY selectionChanged)
    Q_PROPERTY(QString currentScopeTitle READ currentScopeTitle NOTIFY selectionChanged)
    Q_PROPERTY(QString currentFilter READ currentFilter NOTIFY selectionChanged)
    Q_PROPERTY(QString searchQuery READ searchQuery WRITE setSearchQuery NOTIFY selectionChanged)
    Q_PROPERTY(QString selectedThreadId READ selectedThreadId NOTIFY selectedThreadChanged)
    Q_PROPERTY(QString selectedThreadSubject READ selectedThreadSubject NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadIsStarred READ selectedThreadIsStarred NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadIsUnread READ selectedThreadIsUnread NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadInTrash READ selectedThreadInTrash NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadInInbox READ selectedThreadInInbox NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadHasDraft READ selectedThreadHasDraft NOTIFY selectedThreadChanged)
    Q_PROPERTY(bool selectedThreadIsDraftOnly READ selectedThreadIsDraftOnly NOTIFY selectedThreadChanged)
    Q_PROPERTY(QString selectedThreadDraftMessageId READ selectedThreadDraftMessageId NOTIFY selectedThreadChanged)
    Q_PROPERTY(QString selectedThreadOtpCode READ selectedThreadOtpCode NOTIFY selectedThreadChanged)
    Q_PROPERTY(QVariantList selectedThreadLabels READ selectedThreadLabels NOTIFY selectedThreadChanged)
    Q_PROPERTY(QStringList selectedThreadIds READ selectedThreadIds NOTIFY multiSelectionChanged)
    Q_PROPERTY(int selectedThreadCount READ selectedThreadCount NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool hasMultiSelection READ hasMultiSelection NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAnyUnread READ selectedThreadsAnyUnread NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAnyRead READ selectedThreadsAnyRead NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAnyUnstarred READ selectedThreadsAnyUnstarred NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAnyStarred READ selectedThreadsAnyStarred NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAllInTrash READ selectedThreadsAllInTrash NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsAnyInTrash READ selectedThreadsAnyInTrash NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool selectedThreadsSameAccount READ selectedThreadsSameAccount NOTIFY multiSelectionChanged)
    Q_PROPERTY(QString selectedThreadsAccountId READ selectedThreadsAccountId NOTIFY multiSelectionChanged)
    Q_PROPERTY(bool hasAccounts READ hasAccounts NOTIFY accountsChanged)

    // Sync / Status / Banners
    Q_PROPERTY(bool isSyncing READ isSyncing NOTIFY syncStatusChanged)
    Q_PROPERTY(QString syncStatusText READ syncStatusText NOTIFY syncStatusChanged)
    Q_PROPERTY(int pendingOutboxCount READ pendingOutboxCount NOTIFY syncStatusChanged)
    Q_PROPERTY(QString bannerError READ bannerError NOTIFY bannerChanged)
    Q_PROPERTY(QString bannerAccountId READ bannerAccountId NOTIFY bannerChanged)
    Q_PROPERTY(bool bannerNeedsReauth READ bannerNeedsReauth NOTIFY bannerChanged)
    Q_PROPERTY(QString toastText READ toastText NOTIFY toastChanged)

    // Reader & WebEngine
    Q_PROPERTY(bool webEngineAvailable READ webEngineAvailable CONSTANT)
    Q_PROPERTY(QObject *urlInterceptor READ urlInterceptor CONSTANT)
    Q_PROPERTY(QQuickWebEngineProfile *webProfile READ webProfile CONSTANT)
    Q_PROPERTY(bool remoteImagesShown READ remoteImagesShown NOTIFY remoteImagesChanged)
    Q_PROPERTY(bool selectedThreadHasRemoteImages READ selectedThreadHasRemoteImages NOTIFY remoteImagesChanged)
    Q_PROPERTY(QString selectedThreadPrimarySender READ selectedThreadPrimarySender NOTIFY remoteImagesChanged)
    Q_PROPERTY(QStringList trustedImageSenders READ trustedImageSenders NOTIFY remoteImagesChanged)

    // Composer
    Q_PROPERTY(bool composeOpen READ composeOpen NOTIFY composeChanged)
    Q_PROPERTY(bool composeEditingDraft READ composeEditingDraft NOTIFY composeChanged)
    Q_PROPERTY(QString composeAccountId READ composeAccountId NOTIFY composeChanged)
    Q_PROPERTY(int composeIdentityIndex READ composeIdentityIndex WRITE setComposeIdentityIndex NOTIFY composeChanged)
    Q_PROPERTY(QString composeTo READ composeTo WRITE setComposeTo NOTIFY composeChanged)
    Q_PROPERTY(QString composeCc READ composeCc WRITE setComposeCc NOTIFY composeChanged)
    Q_PROPERTY(QString composeBcc READ composeBcc WRITE setComposeBcc NOTIFY composeChanged)
    Q_PROPERTY(QString composeSubject READ composeSubject WRITE setComposeSubject NOTIFY composeChanged)
    Q_PROPERTY(QString composeBodyHtml READ composeBodyHtml WRITE setComposeBodyHtml NOTIFY composeChanged)
    Q_PROPERTY(bool composeSending READ composeSending NOTIFY composeChanged)
    Q_PROPERTY(QString composeError READ composeError NOTIFY composeChanged)
    Q_PROPERTY(QString composeDraftSavedText READ composeDraftSavedText NOTIFY composeChanged)

    // Settings & Onboarding
    Q_PROPERTY(bool settingsOpen READ settingsOpen WRITE setSettingsOpen NOTIFY settingsChanged)
    Q_PROPERTY(int settingsTab READ settingsTab WRITE setSettingsTab NOTIFY settingsChanged)
    Q_PROPERTY(bool defaultMailClient READ defaultMailClient NOTIFY settingsChanged)
    Q_PROPERTY(bool notificationsEnabled READ notificationsEnabled NOTIFY settingsChanged)
    Q_PROPERTY(QString remoteImagesDefault READ remoteImagesDefault NOTIFY settingsChanged)
    Q_PROPERTY(bool keepInTray READ keepInTray NOTIFY settingsChanged)
    Q_PROPERTY(bool trayAvailable READ trayAvailable NOTIFY trayAvailableChanged)
    Q_PROPERTY(bool eventRemindersEnabled READ eventRemindersEnabled NOTIFY settingsChanged)
    Q_PROPERTY(bool oauthBusy READ oauthBusy NOTIFY oauthChanged)
    Q_PROPERTY(QString oauthStatusText READ oauthStatusText NOTIFY oauthChanged)
    Q_PROPERTY(QString oauthAuthUrl READ oauthAuthUrl NOTIFY oauthChanged)
    Q_PROPERTY(QString importedOAuthClientId READ importedOAuthClientId NOTIFY oauthChanged)
    Q_PROPERTY(QString importedOAuthClientSecret READ importedOAuthClientSecret NOTIFY oauthChanged)
    Q_PROPERTY(bool accountTestBusy READ accountTestBusy NOTIFY accountTestChanged)
    Q_PROPERTY(QString accountTestResult READ accountTestResult NOTIFY accountTestChanged)
    Q_PROPERTY(bool accountTestOk READ accountTestOk NOTIFY accountTestChanged)

    // MCP Server
    Q_PROPERTY(bool mcpEnabled READ mcpEnabled NOTIFY mcpChanged)
    Q_PROPERTY(bool mcpAllowSend READ mcpAllowSend NOTIFY mcpChanged)
    Q_PROPERTY(bool mcpAllowPermanentDelete READ mcpAllowPermanentDelete NOTIFY mcpChanged)
    Q_PROPERTY(bool mcpHttpEnabled READ mcpHttpEnabled NOTIFY mcpChanged)
    Q_PROPERTY(int mcpHttpPort READ mcpHttpPort NOTIFY mcpChanged)
    Q_PROPERTY(QString mcpHttpToken READ mcpHttpToken NOTIFY mcpChanged)
    Q_PROPERTY(QString mcpHttpUrl READ mcpHttpUrl NOTIFY mcpChanged)
    Q_PROPERTY(bool mcpHttpRunning READ mcpHttpRunning NOTIFY mcpChanged)
    Q_PROPERTY(bool mcpLocalSocketRunning READ mcpLocalSocketRunning NOTIFY mcpChanged)
    Q_PROPERTY(int mcpToolCount READ mcpToolCount CONSTANT)
    Q_PROPERTY(QString mcpStdioConfigJson READ mcpStdioConfigJson NOTIFY mcpChanged)
    Q_PROPERTY(QString mcpHttpConfigJson READ mcpHttpConfigJson NOTIFY mcpChanged)

    // Scam Shield
    Q_PROPERTY(QString selectedThreadScamRisk READ selectedThreadScamRisk NOTIFY scamShieldChanged)
    Q_PROPERTY(int selectedThreadScamScore READ selectedThreadScamScore NOTIFY scamShieldChanged)
    Q_PROPERTY(QStringList selectedThreadScamReasons READ selectedThreadScamReasons NOTIFY scamShieldChanged)
    Q_PROPERTY(QString selectedThreadScamSummary READ selectedThreadScamSummary NOTIFY scamShieldChanged)
    Q_PROPERTY(bool selectedThreadScamAiChecked READ selectedThreadScamAiChecked NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamCheckBusy READ scamCheckBusy NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamShieldEnabled READ scamShieldEnabled NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamShieldAutoLabel READ scamShieldAutoLabel NOTIFY scamShieldChanged)
    Q_PROPERTY(QString scamShieldLabelName READ scamShieldLabelName NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamShieldNotifications READ scamShieldNotifications NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamShieldAiEnabled READ scamShieldAiEnabled NOTIFY scamShieldChanged)
    Q_PROPERTY(QString scamShieldAiProvider READ scamShieldAiProvider NOTIFY scamShieldChanged)
    Q_PROPERTY(QString scamShieldAiModel READ scamShieldAiModel NOTIFY scamShieldChanged)
    Q_PROPERTY(QString scamShieldAiBaseUrl READ scamShieldAiBaseUrl NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamShieldHasApiKey READ scamShieldHasApiKey NOTIFY scamShieldChanged)
    Q_PROPERTY(QStringList scamShieldTrustedSenders READ scamShieldTrustedSenders NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamAiTestBusy READ scamAiTestBusy NOTIFY scamShieldChanged)
    Q_PROPERTY(bool scamAiTestOk READ scamAiTestOk NOTIFY scamShieldChanged)
    Q_PROPERTY(QString scamAiTestResult READ scamAiTestResult NOTIFY scamShieldChanged)

    // Mailien Cloud / Pro (Auth, Subscription & E2EE Sync)
    Q_PROPERTY(QString cloudApiUrl READ cloudApiUrl NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudDefaultApiUrl READ cloudDefaultApiUrl CONSTANT)
    Q_PROPERTY(bool cloudApiUrlEnvOverridden READ cloudApiUrlEnvOverridden NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudIsCustomServer READ cloudIsCustomServer NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudIsSelfHosted READ cloudIsSelfHosted NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudServerStatus READ cloudServerStatus NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudServerError READ cloudServerError NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudSignedIn READ cloudSignedIn NOTIFY cloudAuthChanged)
    Q_PROPERTY(bool cloudAuthBusy READ cloudAuthBusy NOTIFY cloudAuthChanged)
    Q_PROPERTY(QString cloudAuthStatus READ cloudAuthStatus NOTIFY cloudAuthChanged)
    Q_PROPERTY(QString cloudAuthError READ cloudAuthError NOTIFY cloudAuthChanged)
    Q_PROPERTY(QString cloudChallengeId READ cloudChallengeId NOTIFY cloudAuthChanged)
    Q_PROPERTY(QString cloudEmail READ cloudEmail NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudUserId READ cloudUserId NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudPlan READ cloudPlan NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudSubscriptionStatus READ cloudSubscriptionStatus NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudIsProEntitled READ cloudIsProEntitled NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudCancelAtPeriodEnd READ cloudCancelAtPeriodEnd NOTIFY cloudAccountChanged)
    Q_PROPERTY(qint64 cloudCurrentPeriodEnd READ cloudCurrentPeriodEnd NOTIFY cloudAccountChanged)
    Q_PROPERTY(qint64 cloudGraceUntil READ cloudGraceUntil NOTIFY cloudAccountChanged)
    Q_PROPERTY(int cloudAiUsageUsed READ cloudAiUsageUsed NOTIFY cloudAccountChanged)
    Q_PROPERTY(int cloudAiUsageLimit READ cloudAiUsageLimit NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudAiUsagePeriod READ cloudAiUsagePeriod NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudCheckoutPolling READ cloudCheckoutPolling NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudBillingBusy READ cloudBillingBusy NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudAccountBusy READ cloudAccountBusy NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudAccountStatus READ cloudAccountStatus NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudAccountError READ cloudAccountError NOTIFY cloudAccountChanged)
    Q_PROPERTY(QString cloudBillingUrl READ cloudBillingUrl NOTIFY cloudAccountChanged)
    Q_PROPERTY(bool cloudSyncUnlocked READ cloudSyncUnlocked NOTIFY cloudSyncChanged)
    Q_PROPERTY(bool cloudSyncBusy READ cloudSyncBusy NOTIFY cloudSyncChanged)
    Q_PROPERTY(bool cloudSyncPaused READ cloudSyncPaused NOTIFY cloudSyncChanged)
    Q_PROPERTY(QString cloudSyncPauseReason READ cloudSyncPauseReason NOTIFY cloudSyncChanged)
    Q_PROPERTY(QString cloudSyncError READ cloudSyncError NOTIFY cloudSyncChanged)
    Q_PROPERTY(qint64 cloudSyncLastSeq READ cloudSyncLastSeq NOTIFY cloudSyncChanged)
    Q_PROPERTY(qint64 cloudSyncLastSyncAtMs READ cloudSyncLastSyncAtMs NOTIFY cloudSyncChanged)
    Q_PROPERTY(int cloudSyncKeyVersion READ cloudSyncKeyVersion NOTIFY cloudSyncChanged)
    Q_PROPERTY(QString cloudRecoveryKeyDisplay READ cloudRecoveryKeyDisplay NOTIFY cloudSyncChanged)

    // Calendar & Contacts
    Q_PROPERTY(QString calendarViewMode READ calendarViewMode WRITE setCalendarViewMode NOTIFY calendarViewChanged)
    Q_PROPERTY(QString calendarTodayDate READ calendarTodayDate NOTIFY calendarViewChanged)
    Q_PROPERTY(QString calendarAnchorDate READ calendarAnchorDate WRITE setCalendarAnchorDate NOTIFY calendarViewChanged)
    Q_PROPERTY(QString calendarHeaderTitle READ calendarHeaderTitle NOTIFY calendarViewChanged)
    Q_PROPERTY(bool calendarDeduplicateEvents READ calendarDeduplicateEvents NOTIFY calendarViewChanged)
    Q_PROPERTY(bool calendarSyncing READ calendarSyncing NOTIFY calendarSyncChanged)
    Q_PROPERTY(bool eventEditorOpen READ eventEditorOpen NOTIFY eventEditorChanged)
    Q_PROPERTY(QVariantMap editingEvent READ editingEvent NOTIFY eventEditorChanged)
    Q_PROPERTY(QString selectedAddressBookId READ selectedAddressBookId NOTIFY contactsChanged)
    Q_PROPERTY(QString contactsSearchQuery READ contactsSearchQuery WRITE setContactsSearchQuery NOTIFY contactsChanged)
    Q_PROPERTY(QString selectedContactId READ selectedContactId NOTIFY contactsChanged)
    Q_PROPERTY(QVariantMap selectedContact READ selectedContact NOTIFY contactsChanged)
    Q_PROPERTY(bool contactEditing READ contactEditing NOTIFY contactsChanged)
    Q_PROPERTY(bool contactsSyncing READ contactsSyncing NOTIFY contactsSyncChanged)

public:
    Backend(Theme *theme = nullptr, DbStore *db = nullptr, SecretStore *secrets = nullptr,
            FilePicker *filePicker = nullptr, bool demoMode = false, bool webEngineAvail = false,
            QObject *parent = nullptr);
    ~Backend() override;

    // Models
    QObject *sidebarModel() { return &m_sidebarModel; }
    QObject *threadListModel() { return &m_threadListModel; }
    QObject *threadMessagesModel() { return &m_threadMessagesModel; }
    QObject *labelPickerModel() { return &m_labelPickerModel; }
    QObject *accountsModel() { return &m_accountsModel; }
    QObject *identitiesModel() { return &m_identitiesModel; }
    QObject *composeAttachmentsModel() { return &m_composeAttachmentsModel; }
    QObject *composeEditor() { return &m_composeEditor; }
    QObject *correspondentModel() { return &m_correspondentModel; }
    QObject *calendarsModel() { return m_phase2->calendarsModel(); }
    QObject *calendarOccurrencesModel() { return m_phase2->calendarOccurrencesModel(); }
    QObject *addressBooksModel() { return m_phase2->addressBooksModel(); }
    QObject *contactsModel() { return m_phase2->contactsModel(); }

    int activeModule() const { return m_activeModule; }
    Q_INVOKABLE void setActiveModule(int m);
    QString currentScope() const { return m_currentScope; }
    QString currentScopeTitle() const;
    QString currentFilter() const { return m_currentFilter; }
    QString searchQuery() const { return m_searchQuery; }
    Q_INVOKABLE void setSearchQuery(const QString &q);

    QString selectedThreadId() const { return m_selectedThreadId; }
    QString selectedThreadSubject() const { return m_selectedThread.subject; }
    bool selectedThreadIsStarred() const { return m_selectedThread.isStarred; }
    bool selectedThreadIsUnread() const { return m_selectedThread.unreadCount > 0; }
    bool selectedThreadInTrash() const;
    bool selectedThreadInInbox() const;
    bool selectedThreadHasDraft() const { return m_selectedThreadHasDraft; }
    bool selectedThreadIsDraftOnly() const { return m_selectedThreadIsDraftOnly; }
    QString selectedThreadDraftMessageId() const { return m_selectedThreadDraftMessageId; }
    QString selectedThreadOtpCode() const { return m_selectedThreadOtpCode; }
    QVariantList selectedThreadLabels() const;
    QStringList selectedThreadIds() const { return m_orderedSelectedThreadIds; }
    int selectedThreadCount() const { return m_orderedSelectedThreadIds.size(); }
    bool hasMultiSelection() const { return m_orderedSelectedThreadIds.size() > 1; }
    bool selectedThreadsAnyUnread() const { return m_selectedThreadsAnyUnread; }
    bool selectedThreadsAnyRead() const { return m_selectedThreadsAnyRead; }
    bool selectedThreadsAnyUnstarred() const { return m_selectedThreadsAnyUnstarred; }
    bool selectedThreadsAnyStarred() const { return m_selectedThreadsAnyStarred; }
    bool selectedThreadsAllInTrash() const { return m_selectedThreadsAllInTrash; }
    bool selectedThreadsAnyInTrash() const { return m_selectedThreadsAnyInTrash; }
    bool selectedThreadsSameAccount() const { return m_selectedThreadsSameAccount; }
    QString selectedThreadsAccountId() const { return m_selectedThreadsAccountId; }
    bool hasAccounts() const;

    bool isSyncing() const { return m_syncEngine ? m_syncEngine->isSyncing() : false; }
    QString syncStatusText() const;
    int pendingOutboxCount() const;
    QString bannerError() const { return m_bannerError; }
    QString bannerAccountId() const { return m_bannerAccountId; }
    bool bannerNeedsReauth() const { return m_bannerNeedsReauth; }
    QString toastText() const { return m_toastText; }

    bool webEngineAvailable() const { return m_webEngineAvailable; }
    QObject *urlInterceptor() const;
    QQuickWebEngineProfile *webProfile() const;
    bool remoteImagesShown() const;
    bool selectedThreadHasRemoteImages() const { return m_selectedThreadHasRemoteImages; }
    QString selectedThreadPrimarySender() const { return m_selectedThreadPrimarySender; }
    QStringList trustedImageSenders() const;

    bool composeOpen() const { return m_composeOpen; }
    bool composeEditingDraft() const { return m_composeEditingDraft; }
    QString composeAccountId() const { return m_composeAccountId; }
    int composeIdentityIndex() const { return m_composeIdentityIndex; }
    Q_INVOKABLE void setComposeIdentityIndex(int idx);
    QString composeTo() const { return m_composeTo; }
    Q_INVOKABLE void setComposeTo(const QString &v);
    QString composeCc() const { return m_composeCc; }
    Q_INVOKABLE void setComposeCc(const QString &v);
    QString composeBcc() const { return m_composeBcc; }
    Q_INVOKABLE void setComposeBcc(const QString &v);
    QString composeSubject() const { return m_composeSubject; }
    Q_INVOKABLE void setComposeSubject(const QString &v);
    QString composeBodyHtml() const { return m_composeBodyHtml; }
    Q_INVOKABLE void setComposeBodyHtml(const QString &v);
    bool composeSending() const { return m_composeSending; }
    QString composeError() const { return m_composeError; }
    QString composeDraftSavedText() const { return m_composeDraftSavedText; }

    bool settingsOpen() const { return m_settingsOpen; }
    Q_INVOKABLE void setSettingsOpen(bool open);
    int settingsTab() const { return m_settingsTab; }
    Q_INVOKABLE void setSettingsTab(int tab);
    bool defaultMailClient() const { return m_defaultMailClient; }
    bool notificationsEnabled() const { return m_notificationsEnabled; }
    QString remoteImagesDefault() const { return m_remoteImagesDefault; }
    bool keepInTray() const { return m_phase2 ? m_phase2->keepInTray() : false; }
    bool trayAvailable() const { return m_phase2 ? m_phase2->trayAvailable() : false; }
    bool eventRemindersEnabled() const { return m_phase2 ? m_phase2->eventRemindersEnabled() : false; }
    bool oauthBusy() const { return m_oauthBusy; }
    QString oauthStatusText() const { return m_oauthStatusText; }
    QString oauthAuthUrl() const { return m_oauthAuthUrl; }
    QString importedOAuthClientId() const { return m_importedOAuthClientId; }
    QString importedOAuthClientSecret() const { return m_importedOAuthClientSecret; }
    bool accountTestBusy() const { return m_accountTestBusy; }
    QString accountTestResult() const { return m_accountTestResult; }
    bool accountTestOk() const { return m_accountTestOk; }

    bool mcpEnabled() const { return m_mcpEnabled; }
    bool mcpAllowSend() const { return m_mcpAllowSend; }
    bool mcpAllowPermanentDelete() const { return m_mcpAllowPermanentDelete; }
    bool mcpHttpEnabled() const { return m_mcpHttpEnabled; }
    int mcpHttpPort() const { return m_mcpHttpPort; }
    QString mcpHttpToken() const { return m_mcpHttpToken; }
    QString mcpHttpUrl() const;
    bool mcpHttpRunning() const { return m_mcpHttpServer && m_mcpHttpServer->isRunning(); }
    bool mcpLocalSocketRunning() const { return m_mcpSocketServer && m_mcpSocketServer->isRunning(); }
    int mcpToolCount() const { return m_mcpServer ? m_mcpServer->listToolsJson().size() : 0; }
    QString mcpStdioConfigJson() const;
    QString mcpHttpConfigJson() const;

    QString selectedThreadScamRisk() const { return m_selectedThreadScam.effectiveRiskLevel(); }
    int selectedThreadScamScore() const { return m_selectedThreadScam.score; }
    QStringList selectedThreadScamReasons() const { return m_selectedThreadScam.reasons; }
    QString selectedThreadScamSummary() const { return m_selectedThreadScam.aiSummary; }
    bool selectedThreadScamAiChecked() const { return !m_selectedThreadScam.aiVerdict.isEmpty(); }
    bool scamCheckBusy() const { return m_scamCheckBusy; }
    bool scamShieldEnabled() const { return m_scamShield ? m_scamShield->config().enabled : true; }
    bool scamShieldAutoLabel() const { return m_scamShield ? m_scamShield->config().autoLabelEnabled : true; }
    QString scamShieldLabelName() const { return m_scamShield ? m_scamShield->config().autoLabelName : QStringLiteral("Scam Check"); }
    bool scamShieldNotifications() const { return m_scamShield ? m_scamShield->config().desktopNotifications : true; }
    bool scamShieldAiEnabled() const { return m_scamShield ? m_scamShield->config().aiEnabled : false; }
    QString scamShieldAiProvider() const { return m_scamShield ? m_scamShield->config().aiProvider : QStringLiteral("gemini"); }
    QString scamShieldAiModel() const { return m_scamShield ? m_scamShield->config().aiModel : QString(); }
    QString scamShieldAiBaseUrl() const { return m_scamShield ? m_scamShield->config().aiBaseUrl : QString(); }
    bool scamShieldHasApiKey() const { return m_scamShield ? m_scamShield->hasApiKey() : false; }
    QStringList scamShieldTrustedSenders() const { return m_scamShield ? m_scamShield->trustedSenders() : QStringList{}; }
    bool scamAiTestBusy() const { return m_scamAiTestBusy; }
    bool scamAiTestOk() const { return m_scamAiTestOk; }
    QString scamAiTestResult() const { return m_scamAiTestResult; }

    // Mailien Cloud / Pro getters
    QString cloudApiUrl() const { return m_cloudClient ? m_cloudClient->baseUrl() : cloudDefaultApiUrl(); }
    QString cloudDefaultApiUrl() const { return QString::fromLatin1(CloudClient::kDefaultBaseUrl); }
    bool cloudApiUrlEnvOverridden() const { return m_cloudClient ? m_cloudClient->isBaseUrlEnvOverridden() : false; }
    bool cloudIsCustomServer() const { return m_cloudClient ? m_cloudClient->isCustomBaseUrl() : false; }
    bool cloudIsSelfHosted() const { return m_cloudClient ? m_cloudClient->isSelfHosted() : false; }
    QString cloudServerStatus() const { return m_cloudServerStatus; }
    QString cloudServerError() const { return m_cloudServerError; }
    bool cloudSignedIn() const { return m_cloudClient ? m_cloudClient->isSignedIn() : false; }
    bool cloudAuthBusy() const { return m_cloudAuthBusy; }
    QString cloudAuthStatus() const { return m_cloudAuthStatus; }
    QString cloudAuthError() const { return m_cloudAuthError; }
    QString cloudChallengeId() const { return m_cloudChallengeId; }
    QString cloudEmail() const { return m_cloudClient ? m_cloudClient->email() : QString(); }
    QString cloudUserId() const { return m_cloudClient ? m_cloudClient->userId() : QString(); }
    QString cloudPlan() const { return m_cloudClient ? m_cloudClient->plan() : QStringLiteral("free"); }
    QString cloudSubscriptionStatus() const { return m_cloudClient ? m_cloudClient->subscriptionStatus() : QStringLiteral("inactive"); }
    bool cloudIsProEntitled() const { return m_cloudClient ? m_cloudClient->isProEntitled() : false; }
    bool cloudCancelAtPeriodEnd() const { return m_cloudClient ? m_cloudClient->cancelAtPeriodEnd() : false; }
    qint64 cloudCurrentPeriodEnd() const { return m_cloudClient ? m_cloudClient->currentPeriodEnd() : 0; }
    qint64 cloudGraceUntil() const { return m_cloudClient ? m_cloudClient->graceUntil() : 0; }
    int cloudAiUsageUsed() const { return m_cloudClient ? m_cloudClient->aiUsageUsed() : 0; }
    int cloudAiUsageLimit() const { return m_cloudClient ? m_cloudClient->aiUsageLimit() : 0; }
    QString cloudAiUsagePeriod() const { return m_cloudClient ? m_cloudClient->aiUsagePeriod() : QString(); }
    bool cloudCheckoutPolling() const { return m_cloudClient ? m_cloudClient->isCheckoutPolling() : false; }
    bool cloudBillingBusy() const { return m_cloudBillingBusy; }
    bool cloudAccountBusy() const { return m_cloudAccountBusy; }
    QString cloudAccountStatus() const { return m_cloudAccountStatus; }
    QString cloudAccountError() const { return m_cloudAccountError; }
    QString cloudBillingUrl() const { return m_cloudBillingUrl; }
    bool cloudSyncUnlocked() const { return m_cloudClient ? m_cloudClient->hasSyncMasterKey() : false; }
    bool cloudSyncBusy() const { return m_cloudVaultBusy || (m_cloudSync && m_cloudSync->isSyncing()); }
    bool cloudSyncPaused() const { return m_cloudSync ? m_cloudSync->isPaused() : false; }
    QString cloudSyncPauseReason() const { return m_cloudSync ? m_cloudSync->pauseReason() : QString(); }
    QString cloudSyncError() const;
    qint64 cloudSyncLastSeq() const { return m_cloudSync ? m_cloudSync->lastSeq() : 0; }
    qint64 cloudSyncLastSyncAtMs() const { return m_cloudSync ? m_cloudSync->lastSyncAtMs() : 0; }
    int cloudSyncKeyVersion() const { return m_cloudSync ? m_cloudSync->keyVersion() : 1; }
    QString cloudRecoveryKeyDisplay() const { return m_cloudRecoveryKeyDisplay; }

    QString calendarViewMode() const { return m_phase2->calendarViewMode(); }
    QString calendarTodayDate() const { return m_phase2->calendarTodayDate(); }
    QString calendarAnchorDate() const { return m_phase2->calendarAnchorDate(); }
    QString calendarHeaderTitle() const { return m_phase2->calendarHeaderTitle(); }
    bool calendarDeduplicateEvents() const { return m_phase2->calendarDeduplicateEvents(); }
    bool calendarSyncing() const { return m_phase2->calendarSyncing(); }
    bool eventEditorOpen() const { return m_phase2->eventEditorOpen(); }
    QVariantMap editingEvent() const { return m_phase2->editingEvent(); }
    QString selectedAddressBookId() const { return m_phase2->selectedAddressBookId(); }
    QString contactsSearchQuery() const { return m_phase2->contactsSearchQuery(); }
    QString selectedContactId() const { return m_phase2->selectedContactId(); }
    QVariantMap selectedContact() const { return m_phase2->selectedContact(); }
    bool contactEditing() const { return m_phase2->contactEditing(); }
    bool contactsSyncing() const { return m_phase2->contactsSyncing(); }

    // Mail navigation & actions
    Q_INVOKABLE void selectScope(const QString &scope);
    Q_INVOKABLE void setFilter(const QString &filter);
    Q_INVOKABLE void selectThread(const QString &threadId);
    Q_INVOKABLE void selectThreadByIndex(int row);
    Q_INVOKABLE bool isThreadSelected(const QString &threadId) const;
    Q_INVOKABLE void toggleThreadSelection(const QString &threadId);
    Q_INVOKABLE void selectThreadRangeTo(const QString &threadId, bool additive = false);
    Q_INVOKABLE void selectThreadRangeToIndex(int row, bool additive = false);
    Q_INVOKABLE void selectAllVisibleThreads();
    Q_INVOKABLE void clearMultiSelection();
    Q_INVOKABLE void focusThreadWithoutRead(const QString &threadId);
    Q_INVOKABLE void toggleAccountExpanded(const QString &accountId);
    Q_INVOKABLE void toggleThreadMessageExpanded(int row);
    Q_INVOKABLE void setLabelPickerFilter(const QString &query);

    Q_INVOKABLE void archiveSelected();
    Q_INVOKABLE void trashSelected();
    Q_INVOKABLE void purgeSelected();
    Q_INVOKABLE void untrashSelected();
    Q_INVOKABLE void markSpamSelected();
    Q_INVOKABLE void markSelectedRead();
    Q_INVOKABLE void markSelectedUnread();
    Q_INVOKABLE void toggleReadSelected();
    Q_INVOKABLE void starSelected(bool starred);
    Q_INVOKABLE void toggleStarSelected();
    Q_INVOKABLE void toggleLabelOnSelected(const QString &remoteLabelId);
    Q_INVOKABLE void markScopeAllRead(const QString &scope);
    Q_INVOKABLE void copySelectedOtpCode();
    Q_INVOKABLE void copyAndDeleteSelectedOtp();

    Q_INVOKABLE void allowRemoteImagesForThread();
    Q_INVOKABLE void allowRemoteImagesForSender();
    Q_INVOKABLE void removeTrustedImageSender(const QString &sender);
    Q_INVOKABLE void saveAttachment(const QString &attachmentId, const QString &filename);
    Q_INVOKABLE void openAttachment(const QString &attachmentId, const QString &filename);
    Q_INVOKABLE void openExternalLink(const QString &url);

    // Composer
    Q_INVOKABLE void openNewCompose();
    Q_INVOKABLE void openDraftMessage(const QString &messageId);
    Q_INVOKABLE void openSelectedDraft();
    Q_INVOKABLE void openDraftForThread(const QString &threadId);
    Q_INVOKABLE void discardDraftMessage(const QString &messageId);
    Q_INVOKABLE void discardSelectedDraft();
    Q_INVOKABLE void openReply(bool replyAll);
    Q_INVOKABLE void openForward();
    Q_INVOKABLE void openMailto(const QString &uri);
    Q_INVOKABLE void closeCompose();
    Q_INVOKABLE void discardCompose();
    Q_INVOKABLE void saveDraftNow();
    Q_INVOKABLE void addComposeAttachment();
    Q_INVOKABLE void removeComposeAttachment(int index);
    Q_INVOKABLE void sendCompose();
    Q_INVOKABLE void searchCorrespondents(const QString &query);

    // Accounts & Settings
    Q_INVOKABLE void addFastmailAccount(const QString &displayName, const QString &email,
                                        const QString &jmapToken, const QString &appPassword,
                                        const QString &serverUrl);
    Q_INVOKABLE void updateFastmailAppPassword(const QString &accountId, const QString &appPassword);
    Q_INVOKABLE void addGmailImapAccount(const QString &displayName, const QString &email,
                                         const QString &appPassword);
    Q_INVOKABLE void importGoogleOAuthJson();
    Q_INVOKABLE void startGoogleOAuthSignIn(const QString &clientId, const QString &clientSecret,
                                            bool includeCalendarContacts);
    Q_INVOKABLE void cancelGoogleOAuthSignIn();
    Q_INVOKABLE void testAccount(const QString &accountId);
    Q_INVOKABLE void reconnectGmailAccount(const QString &accountId);
    Q_INVOKABLE void removeAccount(const QString &accountId);
    Q_INVOKABLE void saveIdentitySignature(const QString &identityId, const QString &signatureHtml);
    Q_INVOKABLE void setThemeMode(const QString &mode);
    Q_INVOKABLE void setRemoteImagesDefault(const QString &mode);
    Q_INVOKABLE void setNotificationsEnabled(bool enabled);
    Q_INVOKABLE void setKeepInTray(bool enabled);
    Q_INVOKABLE void setEventRemindersEnabled(bool enabled);
    Q_INVOKABLE void setDefaultMailClient(bool enabled);
    Q_INVOKABLE void setMcpEnabled(bool enabled);
    Q_INVOKABLE void setMcpAllowSend(bool enabled);
    Q_INVOKABLE void setMcpAllowPermanentDelete(bool enabled);
    Q_INVOKABLE void setMcpHttpEnabled(bool enabled);
    Q_INVOKABLE void setMcpHttpPort(int port);
    Q_INVOKABLE void regenerateMcpHttpToken();
    Q_INVOKABLE void copyToClipboard(const QString &text, const QString &toastMessage = {});
    Q_INVOKABLE void checkSelectedThreadScam(bool forceAi = true);
    Q_INVOKABLE void trustSelectedThreadSender();
    Q_INVOKABLE void markSelectedThreadAsScam();
    Q_INVOKABLE void setScamShieldEnabled(bool enabled);
    Q_INVOKABLE void setScamShieldAutoLabel(bool enabled);
    Q_INVOKABLE void setScamShieldLabelName(const QString &name);
    Q_INVOKABLE void setScamShieldNotifications(bool enabled);
    Q_INVOKABLE void setScamShieldAiEnabled(bool enabled);
    Q_INVOKABLE void setScamShieldAiProvider(const QString &provider);
    Q_INVOKABLE void setScamShieldAiModel(const QString &model);
    Q_INVOKABLE void setScamShieldAiBaseUrl(const QString &baseUrl);
    Q_INVOKABLE void saveScamShieldApiKey(const QString &apiKey);
    Q_INVOKABLE void testScamShieldAi();
    Q_INVOKABLE void removeTrustedScamSender(const QString &email);
    Q_INVOKABLE QString scamDefaultModelForProvider(const QString &provider) const;
    Q_INVOKABLE QString scamDefaultBaseUrlForProvider(const QString &provider) const;
    Q_INVOKABLE void syncNow();
    Q_INVOKABLE void retryFailedMutations();
    Q_INVOKABLE void dismissBanner();
    Q_INVOKABLE void setWindowActive(bool active);
    Q_INVOKABLE void handleLaunchArg(const QString &arg);

    // Invites, Calendar & Contacts
    Q_INVOKABLE void rsvpMessageInvite(const QString &messageId, const QString &partStat);
    Q_INVOKABLE void openInviteInCalendar(const QString &messageId);
    Q_INVOKABLE void setCalendarViewMode(const QString &mode);
    Q_INVOKABLE void setCalendarAnchorDate(const QString &isoDate);
    Q_INVOKABLE void setCalendarDeduplicateEvents(bool enabled);
    Q_INVOKABLE void calendarStepPeriod(int delta);
    Q_INVOKABLE void calendarGoToday();
    Q_INVOKABLE void refreshCurrentDate();
    void refreshCurrentDateForTest(const QDate &today);
    Q_INVOKABLE void toggleCalendarVisible(const QString &calendarId);
    Q_INVOKABLE void syncCalendarsNow();
    Q_INVOKABLE void openNewEvent(const QString &isoDate = {}, const QString &startTime = {});
    Q_INVOKABLE void openEditEvent(const QString &eventId);
    Q_INVOKABLE void closeEventEditor();
    Q_INVOKABLE void saveEditingEvent(const QVariantMap &fields);
    Q_INVOKABLE void deleteEditingEvent();
    Q_INVOKABLE void selectAddressBook(const QString &bookId);
    Q_INVOKABLE void setContactsSearchQuery(const QString &query);
    Q_INVOKABLE void selectContact(const QString &contactId);
    Q_INVOKABLE void startNewContact();
    Q_INVOKABLE void startEditSelectedContact();
    Q_INVOKABLE void cancelContactEdit();
    Q_INVOKABLE void saveContact(const QVariantMap &fields);
    Q_INVOKABLE void deleteSelectedContact();
    Q_INVOKABLE void composeToEmail(const QString &email, const QString &name = {});
    Q_INVOKABLE void syncContactsNow();

    // Mailien Cloud / Pro
    Q_INVOKABLE bool setCloudApiUrl(const QString &url);
    Q_INVOKABLE void resetCloudApiUrl();
    Q_INVOKABLE void startCloudAuth(const QString &email);
    Q_INVOKABLE void verifyCloudAuth(const QString &codeOrToken, const QString &deviceName = {});
    Q_INVOKABLE void cancelCloudAuth();
    Q_INVOKABLE void signOutCloud(bool allDevices = false);
    Q_INVOKABLE void refreshCloudAccount();
    Q_INVOKABLE void startCloudCheckout(const QString &plan);
    Q_INVOKABLE void openCloudBillingPortal();
    Q_INVOKABLE void clearCloudRecoveryKeyDisplay();
    Q_INVOKABLE void setupCloudSyncVault(const QString &customPassphrase = {});
    Q_INVOKABLE void unlockCloudSyncVault(const QString &keyOrPassphrase);
    Q_INVOKABLE void syncCloudNow();
    Q_INVOKABLE void rotateCloudSyncKey(const QString &newPassphrase = {});
    Q_INVOKABLE void resetCloudSyncVault(bool reuploadFromLocal = true);

    SyncEngine *syncEngine() const { return m_syncEngine; }
    DbStore *db() const { return m_db; }
    McpServer *mcpServer() const { return m_mcpServer; }
    ScamShield *scamShield() const { return m_scamShield; }
    CloudClient *cloudClient() const { return m_cloudClient; }
    CloudSyncManager *cloudSyncManager() const { return m_cloudSync; }
    void startMcpTransports(const QString &socketName = {});

signals:
    void activeModuleChanged();
    void selectionChanged();
    void selectedThreadChanged();
    void multiSelectionChanged();
    void accountsChanged();
    void syncStatusChanged();
    void bannerChanged();
    void toastChanged();
    void remoteImagesChanged();
    void composeChanged();
    void settingsChanged();
    void trayAvailableChanged();
    void showWindowRequested();
    void quitRequested();
    void calendarViewChanged();
    void calendarSyncChanged();
    void eventEditorChanged();
    void contactsChanged();
    void contactsSyncChanged();
    void oauthChanged();
    void accountTestChanged();
    void mcpChanged();
    void scamShieldChanged();
    void cloudAuthChanged();
    void cloudAccountChanged();
    void cloudSyncChanged();

private:
    void refreshSidebar();
    void refreshThreads();
    void refreshSelectedThread();
    void refreshLabelPicker();
    void refreshAccountsAndIdentities();
    QString scopeTitleFor(const QString &scope) const;
    QStringList effectiveTargetThreadIds() const;
    bool lookupThreadRecord(const QString &threadId, ThreadRecord *out) const;
    bool applyBulkOrSingleRemoval(const QString &opType, int *countOut);
    void syncMultiSelectionState(bool forceLabelPickerRefresh = false);
    void clearBulkSelectionAfterMutation(const QStringList &targets);
    void updateInterceptorRemotePolicy();
    bool updateSelectedThreadRemoteMeta(const QList<MessageRecord> &msgs);
    void mutateAndAdvance(const QString &opType);
    void advanceSelectionIfMissing(int oldIdx);
    void showToast(const QString &text);
    void scheduleDraftAutosave();
    void syncComposeEditorTheme();
    QString activeComposeHtmlBodyWithSignature(const IdentityRecord &id) const;
    QString resolvedComposeHtml() const;
    QString resolvedComposePlainText() const;
    void applyMcpPolicyAndTransports();
    QString loadOrCreateMcpToken();
    void refreshSelectedThreadScam();
    void handleNotificationOtpCopyAndTrash(const QString &code, const QString &threadId);
    void handleNotificationOpenThread(const QString &threadId);
    void reloadMergedCloudState();

    Theme *m_theme = nullptr;
    DbStore *m_db = nullptr;
    bool m_ownsDb = false;
    SecretStore *m_secrets = nullptr;
    bool m_ownsSecrets = false;
    FilePicker *m_filePicker = nullptr;
    bool m_ownsPicker = false;
    SyncEngine *m_syncEngine = nullptr;
    Phase2Manager *m_phase2 = nullptr;
    CloudClient *m_cloudClient = nullptr;
    CloudSyncManager *m_cloudSync = nullptr;
    ScamShield *m_scamShield = nullptr;
    McpServer *m_mcpServer = nullptr;
    McpLocalSocketServer *m_mcpSocketServer = nullptr;
    McpHttpServer *m_mcpHttpServer = nullptr;
    bool m_mcpTransportsActive = false;
    QString m_mcpSocketName;
    bool m_mcpEnabled = true;
    bool m_mcpAllowSend = true;
    bool m_mcpAllowPermanentDelete = true;
    bool m_mcpHttpEnabled = false;
    int m_mcpHttpPort = 41937;
    QString m_mcpHttpToken;
    GmailOAuth m_oauth;
    MailUrlInterceptor *m_interceptor = nullptr;
    QQuickWebEngineProfile *m_webProfile = nullptr;
    bool m_demoMode = false;
    bool m_webEngineAvailable = false;

    SidebarModel m_sidebarModel;
    ThreadListModel m_threadListModel;
    ThreadMessagesModel m_threadMessagesModel;
    LabelPickerModel m_labelPickerModel;
    AccountsModel m_accountsModel;
    IdentitiesModel m_identitiesModel;
    ComposeAttachmentsModel m_composeAttachmentsModel;
    RichTextEditor m_composeEditor;
    CorrespondentModel m_correspondentModel;

    int m_activeModule = 0;
    QString m_currentScope = "unified:inbox";
    QString m_currentFilter = "all";
    QString m_searchQuery;
    QSet<QString> m_collapsedAccounts;

    QString m_selectedThreadId;
    QSet<QString> m_selectedThreadIds;
    QString m_selectionAnchorId;
    QStringList m_orderedSelectedThreadIds;
    bool m_selectedThreadsAnyUnread = false;
    bool m_selectedThreadsAnyRead = false;
    bool m_selectedThreadsAnyUnstarred = false;
    bool m_selectedThreadsAnyStarred = false;
    bool m_selectedThreadsAllInTrash = false;
    bool m_selectedThreadsAnyInTrash = false;
    bool m_selectedThreadsSameAccount = false;
    QString m_selectedThreadsAccountId;
    bool m_selectedWithoutRead = false;
    bool m_inBulkRemoval = false;
    ThreadRecord m_selectedThread;
    bool m_selectedThreadHasDraft = false;
    bool m_selectedThreadIsDraftOnly = false;
    QString m_selectedThreadDraftMessageId;
    QString m_selectedThreadOtpCode;
    bool m_selectedThreadHasRemoteImages = false;
    QString m_selectedThreadPrimarySender;
    QSet<QString> m_selectedThreadRemoteSenders;
    QSet<QString> m_allowedRemoteThreads;
    QSet<QString> m_allowedRemoteSenders;
    QSet<QString> m_inlineFetchAttempted;
    QSet<QString> m_inviteFetchAttempted;

    QString m_bannerError;
    QString m_bannerAccountId;
    bool m_bannerNeedsReauth = false;
    QString m_toastText;
    QTimer m_toastTimer;

    bool m_composeOpen = false;
    bool m_composeEditingDraft = false;
    bool m_composeDirty = false;
    QString m_composeDraftId;
    QString m_composeRemoteDraftId;
    QString m_composeRemoteDraftAccountId;
    QString m_composeLocalRemoteId;
    QString m_composeLocalAccountId;
    QString m_composeAccountId;
    int m_composeIdentityIndex = 0;
    QString m_composeTo;
    QString m_composeCc;
    QString m_composeBcc;
    QString m_composeSubject;
    QString m_composeBodyHtml;
    QString m_composeBodyText;
    QString m_composeReplyToMessageId;
    QString m_composeThreadRemoteId;
    bool m_composeSending = false;
    QString m_composeError;
    QString m_composeDraftSavedText;
    QTimer m_draftAutosaveTimer;

    bool m_settingsOpen = false;
    int m_settingsTab = 0;
    bool m_defaultMailClient = false;
    bool m_notificationsEnabled = true;
    QString m_remoteImagesDefault = "block";
    bool m_oauthBusy = false;
    QString m_oauthStatusText;
    QString m_oauthAuthUrl;
    QString m_importedOAuthClientId;
    QString m_importedOAuthClientSecret;
    bool m_accountTestBusy = false;
    QString m_accountTestResult;
    bool m_accountTestOk = false;

    ScamAssessmentRecord m_selectedThreadScam;
    bool m_scamCheckBusy = false;
    bool m_scamAiTestBusy = false;
    bool m_scamAiTestOk = false;
    QString m_scamAiTestResult;
    QTimer m_scamScanTimer;

    QString m_cloudServerStatus;
    QString m_cloudServerError;
    bool m_cloudAuthBusy = false;
    QString m_cloudAuthStatus;
    QString m_cloudAuthError;
    QString m_cloudChallengeId;
    bool m_cloudBillingBusy = false;
    bool m_cloudAccountBusy = false;
    QString m_cloudAccountStatus;
    QString m_cloudAccountError;
    QString m_cloudBillingUrl;
    bool m_cloudVaultBusy = false;
    QString m_cloudSyncUiError;
    QString m_cloudRecoveryKeyDisplay;
    std::atomic<bool> m_applyingRemoteState{false};
};
