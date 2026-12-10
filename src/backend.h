#pragma once

#include "db_store.h"
#include "desktop_integration.h"
#include "filepicker.h"
#include "gmail_oauth.h"
#include "mail_models.h"
#include "phase2_manager.h"
#include "rich_text_editor.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "theme.h"

#include <QObject>
#include <QSet>
#include <QTimer>
#include <QtWebEngineQuick/QQuickWebEngineProfile>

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
    Q_PROPERTY(QVariantList selectedThreadLabels READ selectedThreadLabels NOTIFY selectedThreadChanged)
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

    // Calendar & Contacts
    Q_PROPERTY(QString calendarViewMode READ calendarViewMode WRITE setCalendarViewMode NOTIFY calendarViewChanged)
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
    QVariantList selectedThreadLabels() const;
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
    bool keepInTray() const { return m_phase2->keepInTray(); }
    bool trayAvailable() const { return m_phase2->trayAvailable(); }
    bool eventRemindersEnabled() const { return m_phase2->eventRemindersEnabled(); }
    bool oauthBusy() const { return m_oauthBusy; }
    QString oauthStatusText() const { return m_oauthStatusText; }
    QString oauthAuthUrl() const { return m_oauthAuthUrl; }
    QString importedOAuthClientId() const { return m_importedOAuthClientId; }
    QString importedOAuthClientSecret() const { return m_importedOAuthClientSecret; }
    bool accountTestBusy() const { return m_accountTestBusy; }
    QString accountTestResult() const { return m_accountTestResult; }
    bool accountTestOk() const { return m_accountTestOk; }

    QString calendarViewMode() const { return m_phase2->calendarViewMode(); }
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
    Q_INVOKABLE void toggleAccountExpanded(const QString &accountId);
    Q_INVOKABLE void toggleThreadMessageExpanded(int row);
    Q_INVOKABLE void setLabelPickerFilter(const QString &query);

    Q_INVOKABLE void archiveSelected();
    Q_INVOKABLE void trashSelected();
    Q_INVOKABLE void purgeSelected();
    Q_INVOKABLE void untrashSelected();
    Q_INVOKABLE void markSpamSelected();
    Q_INVOKABLE void toggleReadSelected();
    Q_INVOKABLE void toggleStarSelected();
    Q_INVOKABLE void toggleLabelOnSelected(const QString &remoteLabelId);

    Q_INVOKABLE void allowRemoteImagesForThread();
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

    SyncEngine *syncEngine() const { return m_syncEngine; }
    DbStore *db() const { return m_db; }

signals:
    void activeModuleChanged();
    void selectionChanged();
    void selectedThreadChanged();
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

private:
    void refreshSidebar();
    void refreshThreads();
    void refreshSelectedThread();
    void refreshLabelPicker();
    void refreshAccountsAndIdentities();
    void updateInterceptorRemotePolicy();
    void mutateAndAdvance(const QString &opType);
    void advanceSelectionIfMissing(int oldIdx);
    void showToast(const QString &text);
    void scheduleDraftAutosave();
    void syncComposeEditorTheme();
    QString activeComposeHtmlBodyWithSignature(const IdentityRecord &id) const;
    QString resolvedComposeHtml() const;
    QString resolvedComposePlainText() const;

    Theme *m_theme = nullptr;
    DbStore *m_db = nullptr;
    bool m_ownsDb = false;
    SecretStore *m_secrets = nullptr;
    bool m_ownsSecrets = false;
    FilePicker *m_filePicker = nullptr;
    bool m_ownsPicker = false;
    SyncEngine *m_syncEngine = nullptr;
    Phase2Manager *m_phase2 = nullptr;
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
    ThreadRecord m_selectedThread;
    bool m_selectedThreadHasDraft = false;
    bool m_selectedThreadIsDraftOnly = false;
    QString m_selectedThreadDraftMessageId;
    QSet<QString> m_allowedRemoteThreads;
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
};
