#pragma once

#include "calendar_provider.h"
#include "calendar_types.h"
#include "contact_types.h"
#include "contacts_provider.h"
#include "db_store.h"
#include "phase2_models.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "tray_service.h"

#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantMap>

class Phase2Manager : public QObject {
    Q_OBJECT
public:
    Phase2Manager(DbStore *db, SecretStore *secrets, SyncEngine *syncEngine,
                  bool demoMode, QObject *parent = nullptr);
    ~Phase2Manager() override;

    // Models
    QObject *calendarsModel() { return &m_calendarsModel; }
    QObject *calendarOccurrencesModel() { return &m_calendarOccurrencesModel; }
    QObject *addressBooksModel() { return &m_addressBooksModel; }
    QObject *contactsModel() { return &m_contactsModel; }

    // Calendar state
    QString calendarViewMode() const { return m_calendarViewMode; }
    QString calendarAnchorDate() const { return m_calendarAnchorDate; }
    QString calendarHeaderTitle() const;
    bool calendarSyncing() const { return m_calendarSyncing; }
    bool eventEditorOpen() const { return m_eventEditorOpen; }
    QVariantMap editingEvent() const { return m_editingEvent; }

    void setCalendarViewMode(const QString &mode);
    void setCalendarAnchorDate(const QString &isoDate);
    void calendarStepPeriod(int delta);
    void calendarGoToday();
    void toggleCalendarVisible(const QString &calendarId);
    void syncCalendarsNow();
    void openNewEvent(const QString &isoDate, const QString &startTime);
    void openEditEvent(const QString &eventId);
    void closeEventEditor();
    void saveEditingEvent(const QVariantMap &fields);
    void deleteEditingEvent();

    // Contacts state
    QString selectedAddressBookId() const { return m_selectedAddressBookId; }
    QString contactsSearchQuery() const { return m_contactsSearchQuery; }
    QString selectedContactId() const { return m_selectedContactId; }
    QVariantMap selectedContact() const;
    bool contactEditing() const { return m_contactEditing; }
    bool contactsSyncing() const { return m_contactsSyncing; }

    void selectAddressBook(const QString &bookId);
    void setContactsSearchQuery(const QString &query);
    void selectContact(const QString &contactId);
    void startNewContact();
    void startEditSelectedContact();
    void cancelContactEdit();
    void saveContact(const QVariantMap &fields);
    void deleteSelectedContact();
    void syncContactsNow();

    // Invites
    void rsvpMessageInvite(const QString &messageId, const QString &partStat);
    void openInviteInCalendar(const QString &messageId);

    // Tray & settings
    bool keepInTray() const { return m_keepInTray; }
    bool trayAvailable() const { return m_trayService.isAvailable(); }
    bool eventRemindersEnabled() const { return m_eventRemindersEnabled; }
    void setKeepInTray(bool enabled);
    void setEventRemindersEnabled(bool enabled);
    void syncTrayUnreadCount();
    void checkRemindersNow();

    // Account lifecycle
    void reloadAccounts(const QString &forceRecreateAccountId = {});
    void syncAll();
    void syncAccount(const QString &accountId);

signals:
    void calendarViewChanged();
    void calendarSyncChanged();
    void eventEditorChanged();
    void contactsChanged();
    void contactsSyncChanged();
    void inviteUpdated();
    void settingsChanged();
    void trayAvailableChanged();
    void showWindowRequested();
    void composeRequested();
    void syncRequested();
    void quitRequested();
    void switchModuleRequested(int moduleIndex);
    void toastRequested(const QString &text);
    void errorBannerRequested(const QString &accountId, const QString &error, bool needsReauth);

private:
    void refreshCalendars();
    void refreshOccurrences();
    void refreshAddressBooks();
    void refreshContacts();

    void syncCalendarsInternal(const QString &onlyAccountId, bool userInitiated);
    void syncContactsInternal(const QString &onlyAccountId, bool userInitiated);

    CalendarRecord pickWritableCalendar(const QString &preferredAccountId) const;
    AddressBookRecord pickWritableAddressBook(const QString &preferredAccountId) const;
    QVariantMap eventToVariantMap(const CalendarEventRecord &ev, bool readOnly) const;
    QVariantMap contactToVariantMap(const ContactRecord &c, bool readOnly) const;

    DbStore *m_db = nullptr;
    SecretStore *m_secrets = nullptr;
    SyncEngine *m_syncEngine = nullptr;
    bool m_demoMode = false;

    CalendarsModel m_calendarsModel;
    CalendarOccurrencesModel m_calendarOccurrencesModel;
    AddressBooksModel m_addressBooksModel;
    ContactsModel m_contactsModel;

    QHash<QString, CalendarProvider *> m_calendarProviders;
    QHash<QString, ContactsProvider *> m_contactsProviders;

    QString m_calendarViewMode = QStringLiteral("month");
    QString m_calendarAnchorDate;
    bool m_calendarSyncing = false;
    int m_calendarSyncGeneration = 0;
    bool m_eventEditorOpen = false;
    QVariantMap m_editingEvent;

    QString m_selectedAddressBookId;
    QString m_contactsSearchQuery;
    QString m_selectedContactId;
    bool m_contactEditing = false;
    bool m_creatingNewContact = false;
    bool m_contactsSyncing = false;
    int m_contactsSyncGeneration = 0;

    TrayService m_trayService;
    QTimer m_reminderTimer;
    QSet<QString> m_firedReminders;
    bool m_keepInTray = true;
    bool m_eventRemindersEnabled = true;
};
