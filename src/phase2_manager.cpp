#include "phase2_manager.h"
#include "caldav_provider.h"
#include "carddav_provider.h"
#include "desktop_integration.h"
#include "google_calendar_provider.h"
#include "google_contacts_provider.h"
#include "ical_codec.h"
#include "mime_codec.h"
#include "vcard_codec.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QPointer>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTime>
#include <QTimeZone>
#include <QUuid>
#include <algorithm>
#include <memory>

namespace {

bool isOffscreenRun() {
    return !qobject_cast<QGuiApplication *>(QCoreApplication::instance())
           || qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT")
           || QGuiApplication::platformName() == QLatin1String("offscreen");
}

bool isCalendarAttachment(const AttachmentRecord &att) {
    return att.mimeType.contains("text/calendar", Qt::CaseInsensitive)
           || att.mimeType.contains("application/ics", Qt::CaseInsensitive)
           || att.filename.endsWith(".ics", Qt::CaseInsensitive);
}

QString formatAttendeesForEditor(const QList<EventAttendee> &attendees) {
    QStringList parts;
    for (const auto &a : attendees) {
        const QString email = a.email.trimmed();
        const QString name = a.name.trimmed();
        if (!name.isEmpty() && !email.isEmpty())
            parts << QString("%1 <%2>").arg(name, email);
        else if (!email.isEmpty())
            parts << email;
        else if (!name.isEmpty())
            parts << name;
    }
    return parts.join(", ");
}

bool isGoogleApiDisabledError(const QString &err) {
    return err.contains("has not been used in project", Qt::CaseInsensitive)
           || err.contains("is disabled", Qt::CaseInsensitive);
}

bool isGoogleInsufficientScopeError(const QString &err) {
    return err.contains("insufficient", Qt::CaseInsensitive)
           || err.contains("ACCESS_TOKEN_SCOPE_INSUFFICIENT", Qt::CaseInsensitive)
           || err.contains("Insufficient Permission", Qt::CaseInsensitive);
}

struct ResolvedInvite {
    bool found = false;
    CalendarInviteInfo invite;
    CalendarEventRecord parsedEvent;
    CalendarEventRecord dbEvent;
    QString uid;
};

ResolvedInvite resolveMessageInvite(const MessageRecord &msg, const DbStore *db) {
    ResolvedInvite out;
    for (const auto &att : msg.attachments) {
        if (!isCalendarAttachment(att))
            continue;
        if (out.uid.isEmpty() && !att.contentId.trimmed().isEmpty())
            out.uid = att.contentId.trimmed();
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
                    out.invite = info;
                    out.parsedEvent = IcalCodec::parseEvent(bytes);
                    if (!info.uid.trimmed().isEmpty())
                        out.uid = info.uid.trimmed();
                    break;
                }
            }
        }
    }

    if (!out.invite.valid
        && msg.bodyText.contains("BEGIN:VCALENDAR", Qt::CaseInsensitive)
        && msg.bodyText.contains("BEGIN:VEVENT", Qt::CaseInsensitive)) {
        const QByteArray bytes = msg.bodyText.toUtf8();
        const CalendarInviteInfo info = IcalCodec::parseInvite(bytes);
        if (info.valid) {
            out.invite = info;
            out.parsedEvent = IcalCodec::parseEvent(bytes);
            if (!info.uid.trimmed().isEmpty())
                out.uid = info.uid.trimmed();
        }
    }

    if (db && !out.uid.isEmpty())
        out.dbEvent = db->calendarEventByUid(out.uid);

    out.found = out.invite.valid || !out.dbEvent.id.isEmpty();
    return out;
}

void setSelfAttendeePartStat(CalendarEventRecord &ev, const QString &selfEmail,
                             const QString &selfName, const QString &normStat) {
    const QString trimmedEmail = selfEmail.trimmed();
    if (trimmedEmail.isEmpty())
        return;
    bool found = false;
    for (EventAttendee &att : ev.attendees) {
        if (att.email.trimmed().compare(trimmedEmail, Qt::CaseInsensitive) == 0) {
            att.partStat = normStat;
            found = true;
            break;
        }
    }
    if (!found) {
        EventAttendee selfAtt;
        selfAtt.name = selfName.trimmed();
        selfAtt.email = trimmedEmail;
        selfAtt.partStat = normStat;
        selfAtt.role = QStringLiteral("REQ-PARTICIPANT");
        ev.attendees.append(selfAtt);
    }
}

QString occurrenceDedupeKey(const EventOccurrence &occ) {
    const QString normTitle = occ.title.simplified().toLower();
    if (occ.allDay) {
        const QString sDate = QDateTime::fromMSecsSinceEpoch(occ.startMs).date().toString(Qt::ISODate);
        const QString eDate = QDateTime::fromMSecsSinceEpoch(occ.endMs).date().toString(Qt::ISODate);
        return QStringLiteral("A|") + normTitle + QLatin1Char('|') + sDate + QLatin1Char('|') + eDate;
    }
    return QStringLiteral("T|") + normTitle + QLatin1Char('|')
           + QString::number(occ.startMs / 60000LL) + QLatin1Char('|')
           + QString::number(occ.endMs / 60000LL);
}

int occurrencePreferenceScore(const EventOccurrence &occ, const QHash<QString, bool> &defaultCals) {
    int score = 0;
    if (!occ.readOnly)
        score += 100;
    if (defaultCals.value(occ.calendarId))
        score += 40;
    if (!occ.rsvpStatus.trimmed().isEmpty())
        score += 10;
    if (!occ.location.trimmed().isEmpty())
        score += 5;
    if (!occ.description.trimmed().isEmpty())
        score += 5;
    if (!occ.attendees.isEmpty())
        score += 5;
    return score;
}

QList<EventOccurrence> deduplicateOccurrences(const QList<EventOccurrence> &occs,
                                              const QHash<QString, bool> &defaultCals) {
    QHash<QString, int> bestIndex;
    QHash<QString, int> bestScore;
    QList<EventOccurrence> out;
    out.reserve(occs.size());

    for (const EventOccurrence &occ : occs) {
        const QString key = occurrenceDedupeKey(occ);
        const int score = occurrencePreferenceScore(occ, defaultCals);
        auto it = bestIndex.constFind(key);
        if (it == bestIndex.constEnd()) {
            bestIndex.insert(key, out.size());
            bestScore.insert(key, score);
            out.append(occ);
            continue;
        }
        const int idx = it.value();
        const int curScore = bestScore.value(key);
        const EventOccurrence &cur = out[idx];
        const bool tieBetter = (score == curScore)
                               && ((occ.calendarId != cur.calendarId)
                                       ? (occ.calendarId < cur.calendarId)
                                       : (occ.eventId < cur.eventId));
        if (score > curScore || tieBetter) {
            out[idx] = occ;
            bestScore.insert(key, score);
        }
    }

    std::sort(out.begin(), out.end(), [](const EventOccurrence &a, const EventOccurrence &b) {
        if (a.startMs != b.startMs)
            return a.startMs < b.startMs;
        if (a.endMs != b.endMs)
            return a.endMs < b.endMs;
        return a.title.compare(b.title, Qt::CaseInsensitive) < 0;
    });
    return out;
}

} // namespace

Phase2Manager::Phase2Manager(DbStore *db, SecretStore *secrets, SyncEngine *syncEngine,
                             bool demoMode, QObject *parent)
    : QObject(parent),
      m_db(db),
      m_secrets(secrets),
      m_syncEngine(syncEngine),
      m_demoMode(demoMode),
      m_calendarTodayDate(QDate::currentDate().toString("yyyy-MM-dd")),
      m_calendarAnchorDate(m_calendarTodayDate),
      m_trayService(demoMode, this) {
    if (m_db) {
        m_keepInTray = m_db->setting("keep_in_tray", "1") == "1";
        m_eventRemindersEnabled = m_db->setting("event_reminders_enabled", "1") == "1";
        m_deduplicateEvents = m_db->setting("calendar_dedupe_events", "0") == "1";
    }

    connect(&m_trayService, &TrayService::availableChanged, this, [this](bool) {
        emit trayAvailableChanged();
    });
    connect(&m_trayService, &TrayService::activateRequested, this, [this] {
        refreshCurrentDate();
        emit showWindowRequested();
    });
    connect(&m_trayService, &TrayService::composeRequested, this, [this] {
        emit composeRequested();
        emit showWindowRequested();
    });
    connect(&m_trayService, &TrayService::syncRequested, this, [this] {
        emit toastRequested(QStringLiteral("Syncing..."));
        emit syncRequested();
    });
    connect(&m_trayService, &TrayService::quitRequested, this, &Phase2Manager::quitRequested);

    m_trayService.start();

    m_reminderTimer.setInterval(60000);
    connect(&m_reminderTimer, &QTimer::timeout, this, &Phase2Manager::checkRemindersNow);
    if (!m_demoMode && !isOffscreenRun()) {
        m_reminderTimer.start();
        QTimer::singleShot(3500, this, &Phase2Manager::checkRemindersNow);
    }

    m_dateRolloverTimer.setInterval(30000);
    connect(&m_dateRolloverTimer, &QTimer::timeout, this, [this] { refreshCurrentDate(); });
    if (!isOffscreenRun())
        m_dateRolloverTimer.start();

    refreshCalendars();
    refreshOccurrences();
    refreshAddressBooks();
    refreshContacts();
    syncTrayUnreadCount();
}

Phase2Manager::~Phase2Manager() {
    m_dateRolloverTimer.stop();
    m_reminderTimer.stop();
    m_trayService.stop();
}

void Phase2Manager::reloadAccounts(const QString &forceRecreateAccountId) {
    if (!m_db || m_demoMode) {
        for (auto *p : m_calendarProviders)
            p->deleteLater();
        m_calendarProviders.clear();
        for (auto *p : m_contactsProviders)
            p->deleteLater();
        m_contactsProviders.clear();
        m_calendarErrors.clear();
        m_contactsErrors.clear();
        refreshCalendars();
        refreshOccurrences();
        refreshAddressBooks();
        refreshContacts();
        syncTrayUnreadCount();
        return;
    }

    if (!forceRecreateAccountId.isEmpty()) {
        if (auto *oldCal = m_calendarProviders.take(forceRecreateAccountId))
            oldCal->deleteLater();
        if (auto *oldCon = m_contactsProviders.take(forceRecreateAccountId))
            oldCon->deleteLater();
        m_calendarErrors.remove(forceRecreateAccountId);
        m_contactsErrors.remove(forceRecreateAccountId);
    }

    const auto accounts = m_db->accounts();
    QSet<QString> validCalIds;
    QSet<QString> validContactIds;

    for (const AccountRecord &acc : accounts) {
        if (acc.id.startsWith("demo_"))
            continue;

        if (acc.provider == "fastmail_jmap") {
            QString appPw = m_secrets ? m_secrets->loadSecret(acc.id, "fastmail_app_password").trimmed() : QString();
            if (appPw.isEmpty() && m_secrets)
                appPw = m_secrets->loadSecret(acc.id, "caldav_password").trimmed();
            if (!appPw.isEmpty()) {
                validCalIds.insert(acc.id);
                validContactIds.insert(acc.id);
                const QStringList davUsers = buildFastmailDavUsernames(acc);
                CalDavProvider *calProv = nullptr;
                if (!m_calendarProviders.contains(acc.id)) {
                    calProv = new CalDavProvider(acc, m_secrets, this);
                    connect(calProv, &CalDavProvider::authUsernameResolved,
                            this, &Phase2Manager::persistDavUsername);
                    m_calendarProviders.insert(acc.id, calProv);
                } else {
                    calProv = qobject_cast<CalDavProvider *>(m_calendarProviders.value(acc.id));
                }
                if (calProv)
                    calProv->setAuthUsernames(davUsers);

                CardDavProvider *cardProv = nullptr;
                if (!m_contactsProviders.contains(acc.id)) {
                    cardProv = new CardDavProvider(acc, m_secrets, this);
                    connect(cardProv, &CardDavProvider::authUsernameResolved,
                            this, &Phase2Manager::persistDavUsername);
                    m_contactsProviders.insert(acc.id, cardProv);
                } else {
                    cardProv = qobject_cast<CardDavProvider *>(m_contactsProviders.value(acc.id));
                }
                if (cardProv)
                    cardProv->setAuthUsernames(davUsers);
            }
        } else if (acc.provider == "gmail_oauth") {
            bool calContactsDisabled = false;
            if (!acc.extraJson.isEmpty()) {
                const QJsonObject obj = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
                if (obj.contains("calendarContacts") && !obj.value("calendarContacts").toBool(true))
                    calContactsDisabled = true;
            }
            const bool hasCreds = !calContactsDisabled && m_secrets
                                  && (!m_secrets->loadSecret(acc.id, "gmail_refresh_token").trimmed().isEmpty()
                                      || !m_secrets->loadSecret(acc.id, "gmail_access_token").trimmed().isEmpty());
            if (hasCreds) {
                validCalIds.insert(acc.id);
                validContactIds.insert(acc.id);
                if (!m_calendarProviders.contains(acc.id))
                    m_calendarProviders.insert(acc.id, new GoogleCalendarProvider(acc, m_secrets, this));
                if (!m_contactsProviders.contains(acc.id))
                    m_contactsProviders.insert(acc.id, new GoogleContactsProvider(acc, m_secrets, this));
            }
        }
    }

    for (const QString &id : m_calendarProviders.keys()) {
        if (!validCalIds.contains(id) && !id.startsWith("test_")) {
            if (auto *p = m_calendarProviders.take(id))
                p->deleteLater();
            m_calendarErrors.remove(id);
        }
    }
    for (const QString &id : m_contactsProviders.keys()) {
        if (!validContactIds.contains(id) && !id.startsWith("test_")) {
            if (auto *p = m_contactsProviders.take(id))
                p->deleteLater();
            m_contactsErrors.remove(id);
        }
    }

    refreshCalendars();
    refreshOccurrences();
    refreshAddressBooks();
    refreshContacts();
    syncTrayUnreadCount();
}

void Phase2Manager::registerProvidersForTest(const QString &accountId,
                                             CalendarProvider *calProv,
                                             ContactsProvider *contactsProv) {
    if (accountId.isEmpty())
        return;
    if (calProv) {
        if (auto *old = m_calendarProviders.take(accountId))
            old->deleteLater();
        calProv->setParent(this);
        m_calendarProviders.insert(accountId, calProv);
    }
    if (contactsProv) {
        if (auto *old = m_contactsProviders.take(accountId))
            old->deleteLater();
        contactsProv->setParent(this);
        m_contactsProviders.insert(accountId, contactsProv);
    }
}

void Phase2Manager::syncAll(bool userInitiated) {
    if (m_demoMode)
        return;
    reloadAccounts();
    syncCalendarsInternal({}, userInitiated);
    syncContactsInternal({}, userInitiated);
}

void Phase2Manager::syncAccount(const QString &accountId) {
    if (m_demoMode || accountId.isEmpty() || accountId.startsWith("demo_"))
        return;
    reloadAccounts();
    syncCalendarsInternal(accountId, false);
    syncContactsInternal(accountId, false);
}

void Phase2Manager::setActiveModule(int moduleIndex) {
    m_activeModule = moduleIndex;
    if (moduleIndex == 1) {
        refreshCurrentDate();
        if (!m_calendarErrors.isEmpty()) {
            const auto it = m_calendarErrors.constBegin();
            emit errorBannerRequested(it.key(), it.value().message, it.value().needsReauth);
        } else if (!m_demoMode && m_db && m_db->calendars().isEmpty() && !m_calendarSyncing) {
            syncCalendarsInternal({}, false);
        }
    } else if (moduleIndex == 2) {
        if (!m_contactsErrors.isEmpty()) {
            const auto it = m_contactsErrors.constBegin();
            emit errorBannerRequested(it.key(), it.value().message, it.value().needsReauth);
        } else if (!m_demoMode && m_db && m_db->contacts().isEmpty() && !m_contactsSyncing) {
            syncContactsInternal({}, false);
        }
    }
}

QStringList Phase2Manager::buildFastmailDavUsernames(const AccountRecord &acc) const {
    QStringList out;
    auto appendUnique = [&out](const QString &raw) {
        const QString s = raw.trimmed();
        if (!s.isEmpty() && !s.contains('*') && !out.contains(s, Qt::CaseInsensitive))
            out.append(s);
    };

    if (!acc.extraJson.isEmpty()) {
        const QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
        appendUnique(extra.value(QStringLiteral("davUsername")).toString());
    }

    QList<IdentityRecord> ids;
    if (m_db) {
        ids = m_db->identities(acc.id);
        for (const IdentityRecord &id : ids) {
            if (id.isDefault)
                appendUnique(id.email);
        }
    }
    appendUnique(acc.email);
    for (const IdentityRecord &id : ids)
        appendUnique(id.email);

    return out;
}

void Phase2Manager::persistDavUsername(const QString &accountId, const QString &username) {
    const QString trimmed = username.trimmed();
    if (!m_db || accountId.isEmpty() || trimmed.isEmpty())
        return;
    AccountRecord acc = m_db->account(accountId);
    if (acc.id.isEmpty())
        return;
    QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
    if (extra.value(QStringLiteral("davUsername")).toString().trimmed() == trimmed)
        return;
    extra.insert(QStringLiteral("davUsername"), trimmed);
    acc.extraJson = QString::fromUtf8(QJsonDocument(extra).toJson(QJsonDocument::Compact));
    m_db->upsertAccount(acc);
}

void Phase2Manager::recordSyncError(bool isCalendar, const QString &accountId, const QString &providerType,
                                    const QString &rawErr, bool authErr, bool surfaceNow) {
    if (rawErr.trimmed().isEmpty())
        return;
    const QString accEmail = m_db ? m_db->accountDisplayEmail(m_db->account(accountId)) : QString();
    const QString prefix = accEmail.isEmpty() ? QString() : (accEmail + QStringLiteral(": "));

    SyncErrorEntry entry;
    if (providerType == "google_calendar" || providerType == "google_contacts") {
        const QString kind = isCalendar ? QStringLiteral("Calendar") : QStringLiteral("Contacts");
        if (isGoogleApiDisabledError(rawErr)) {
            entry.needsReauth = false;
            entry.message = prefix + rawErr;
        } else if (authErr || isGoogleInsufficientScopeError(rawErr)) {
            entry.needsReauth = true;
            entry.message = prefix + QString("Google %1 permissions missing \u2014 click Reconnect to authorize.").arg(kind);
        } else {
            entry.needsReauth = false;
            entry.message = prefix + rawErr;
        }
    } else if (providerType == "caldav" || providerType == "carddav") {
        const QString kind = (providerType == "caldav") ? QStringLiteral("CalDAV") : QStringLiteral("CardDAV");
        entry.needsReauth = false;
        if (authErr) {
            entry.message = prefix + QString("Fastmail %1 login failed \u2014 check your Fastmail App Password in Settings.").arg(kind);
        } else {
            entry.message = prefix + rawErr;
        }
    } else {
        entry.needsReauth = authErr;
        entry.message = prefix + rawErr;
    }

    auto &store = isCalendar ? m_calendarErrors : m_contactsErrors;
    store.insert(accountId, entry);
    if (surfaceNow)
        emit errorBannerRequested(accountId, entry.message, entry.needsReauth);
}

void Phase2Manager::clearSyncError(bool isCalendar, const QString &accountId) {
    auto &store = isCalendar ? m_calendarErrors : m_contactsErrors;
    store.remove(accountId);
}

void Phase2Manager::refreshCalendars() {
    if (!m_db)
        return;
    QHash<QString, QString> accEmails;
    for (const auto &acc : m_db->accounts())
        accEmails.insert(acc.id, m_db->accountDisplayEmail(acc));

    QList<CalendarItem> items;
    for (const auto &cal : m_db->calendars())
        items.append(CalendarItem{cal, accEmails.value(cal.accountId)});
    m_calendarsModel.setItems(items);
}

QList<EventOccurrence> Phase2Manager::listOccurrencesInRange(qint64 rangeStartMs, qint64 rangeEndMs,
                                                             bool onlyVisibleCalendars) const {
    if (!m_db)
        return {};
    const QList<CalendarEventRecord> events = m_db->calendarEventsInRange(rangeStartMs, rangeEndMs, onlyVisibleCalendars);
    if (events.isEmpty())
        return {};

    QHash<QString, QString> colors;
    QHash<QString, bool> readOnly;
    QHash<QString, bool> defaultCals;
    for (const auto &cal : m_db->calendars()) {
        colors.insert(cal.id, cal.color);
        readOnly.insert(cal.id, cal.readOnly);
        defaultCals.insert(cal.id, cal.isDefault);
    }
    QList<EventOccurrence> occs = IcalCodec::expandOccurrences(
        events, colors, readOnly, rangeStartMs, rangeEndMs);
    if (m_deduplicateEvents)
        occs = deduplicateOccurrences(occs, defaultCals);
    return occs;
}

QList<EventOccurrence> Phase2Manager::expandRangeOccurrences(qint64 rangeStartMs, qint64 rangeEndMs) const {
    return listOccurrencesInRange(rangeStartMs, rangeEndMs, true);
}

void Phase2Manager::refreshOccurrences() {
    if (!m_db)
        return;

    QDate anchor = QDate::fromString(m_calendarAnchorDate, Qt::ISODate);
    if (!anchor.isValid())
        anchor = QDate::currentDate();

    qint64 rangeStartMs = 0;
    qint64 rangeEndMs = 0;
    if (m_calendarViewMode == "agenda") {
        rangeStartMs = anchor.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        rangeEndMs = anchor.addDays(31).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
    } else {
        const QDate firstOfMonth(anchor.year(), anchor.month(), 1);
        rangeStartMs = firstOfMonth.addDays(-14).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        rangeEndMs = firstOfMonth.addDays(50).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
    }

    m_calendarOccurrencesModel.setOccurrences(expandRangeOccurrences(rangeStartMs, rangeEndMs));
}

void Phase2Manager::setCalendarDeduplicateEvents(bool enabled) {
    if (m_deduplicateEvents == enabled)
        return;
    m_deduplicateEvents = enabled;
    if (m_db)
        m_db->setSetting("calendar_dedupe_events", enabled ? "1" : "0");
    emit calendarViewChanged();
    refreshOccurrences();
}

void Phase2Manager::refreshAccountLabels() {
    refreshCalendars();
    refreshAddressBooks();
}

QString Phase2Manager::calendarHeaderTitle() const {
    QDate anchor = QDate::fromString(m_calendarAnchorDate, Qt::ISODate);
    if (!anchor.isValid())
        anchor = QDate::currentDate();

    if (m_calendarViewMode == "day")
        return anchor.toString("dddd, MMM d, yyyy");

    if (m_calendarViewMode == "week") {
        const int firstDow = static_cast<int>(QLocale().firstDayOfWeek());
        const int offset = (anchor.dayOfWeek() - firstDow + 7) % 7;
        const QDate ws = anchor.addDays(-offset);
        const QDate we = ws.addDays(6);
        if (ws.year() == we.year() && ws.month() == we.month())
            return QString("%1 %2 \u2013 %3, %4").arg(ws.toString("MMM")).arg(ws.day()).arg(we.day()).arg(ws.year());
        if (ws.year() == we.year())
            return QString("%1 \u2013 %2, %3").arg(ws.toString("MMM d"), we.toString("MMM d")).arg(ws.year());
        return QString("%1 \u2013 %2").arg(ws.toString("MMM d, yyyy"), we.toString("MMM d, yyyy"));
    }

    if (m_calendarViewMode == "agenda") {
        const QDate end = anchor.addDays(30);
        if (anchor.year() == end.year())
            return QString("%1 \u2013 %2, %3").arg(anchor.toString("MMM d"), end.toString("MMM d")).arg(end.year());
        return QString("%1 \u2013 %2").arg(anchor.toString("MMM d, yyyy"), end.toString("MMM d, yyyy"));
    }

    return anchor.toString("MMMM yyyy");
}

void Phase2Manager::setCalendarViewMode(const QString &mode) {
    const QString norm = mode.trimmed().toLower();
    if (norm != "day" && norm != "week" && norm != "month" && norm != "agenda")
        return;
    if (m_calendarViewMode != norm) {
        m_calendarViewMode = norm;
        emit calendarViewChanged();
        refreshOccurrences();
    }
}

void Phase2Manager::setCalendarAnchorDate(const QString &isoDate) {
    const QDate parsed = QDate::fromString(isoDate.trimmed(), Qt::ISODate);
    if (!parsed.isValid())
        return;
    const QString norm = parsed.toString("yyyy-MM-dd");
    if (m_calendarAnchorDate != norm) {
        m_calendarAnchorDate = norm;
        emit calendarViewChanged();
        refreshOccurrences();
    }
}

void Phase2Manager::calendarStepPeriod(int delta) {
    if (delta == 0)
        return;
    QDate anchor = QDate::fromString(m_calendarAnchorDate, Qt::ISODate);
    if (!anchor.isValid())
        anchor = QDate::currentDate();

    if (m_calendarViewMode == "day")
        anchor = anchor.addDays(delta);
    else if (m_calendarViewMode == "week")
        anchor = anchor.addDays(delta * 7);
    else if (m_calendarViewMode == "agenda")
        anchor = anchor.addDays(delta * 30);
    else
        anchor = anchor.addMonths(delta);

    setCalendarAnchorDate(anchor.toString("yyyy-MM-dd"));
}

void Phase2Manager::calendarGoToday() {
    const QDate today = QDate::currentDate();
    refreshCurrentDate(today);
    setCalendarAnchorDate(today.toString("yyyy-MM-dd"));
}

void Phase2Manager::refreshCurrentDate(const QDate &today) {
    const QDate effectiveToday = today.isValid() ? today : QDate::currentDate();
    const QString newTodayIso = effectiveToday.toString("yyyy-MM-dd");
    if (newTodayIso == m_calendarTodayDate)
        return;

    const QString previousTodayIso = m_calendarTodayDate;
    m_calendarTodayDate = newTodayIso;

    bool anchorMoved = false;
    if (m_calendarAnchorDate.isEmpty() || m_calendarAnchorDate == previousTodayIso) {
        m_calendarAnchorDate = newTodayIso;
        anchorMoved = true;
    }

    emit calendarViewChanged();
    if (anchorMoved)
        refreshOccurrences();
}

void Phase2Manager::toggleCalendarVisible(const QString &calendarId) {
    if (!m_db || calendarId.isEmpty())
        return;
    const CalendarRecord cal = m_db->calendar(calendarId);
    if (cal.id.isEmpty())
        return;
    m_db->setCalendarVisible(calendarId, !cal.visible);
    refreshCalendars();
    refreshOccurrences();
}

void Phase2Manager::syncCalendarsNow() {
    refreshCurrentDate();
    if (m_demoMode) {
        emit toastRequested(QStringLiteral("Demo accounts up to date"));
        return;
    }
    reloadAccounts();
    syncCalendarsInternal({}, true);
}

void Phase2Manager::syncCalendarsInternal(const QString &onlyAccountId, bool userInitiated) {
    if (!m_db || m_demoMode)
        return;
    if (onlyAccountId.isEmpty() && m_calendarSyncing)
        return;

    QList<CalendarProvider *> targets;
    if (!onlyAccountId.isEmpty()) {
        if (auto *p = m_calendarProviders.value(onlyAccountId))
            targets << p;
    } else {
        targets = m_calendarProviders.values();
    }

    if (targets.isEmpty()) {
        if (userInitiated)
            emit toastRequested(QStringLiteral("No calendar accounts configured"));
        return;
    }

    QDate anchor = QDate::fromString(m_calendarAnchorDate, Qt::ISODate);
    if (!anchor.isValid())
        anchor = QDate::currentDate();
    const QDate today = QDate::currentDate();
    const QDate minDate = std::min(anchor, today).addDays(-180);
    const QDate maxDate = std::max(anchor, today).addDays(365);
    const qint64 syncStartMs = minDate.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
    const qint64 syncEndMs = maxDate.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();

    ++m_calendarSyncGeneration;
    ++m_calendarActiveJobs;
    m_calendarSyncing = true;
    emit calendarSyncChanged();

    QStringList targetIds;
    for (CalendarProvider *prov : targets)
        targetIds << prov->accountId();

    auto remaining = std::make_shared<int>(targets.size());
    auto accountHadError = std::make_shared<QSet<QString>>();
    auto finishStep = [this, remaining, targetIds, accountHadError]() {
        if (--(*remaining) == 0) {
            for (const QString &id : targetIds) {
                if (!accountHadError->contains(id))
                    clearSyncError(true, id);
            }
            m_calendarActiveJobs = qMax(0, m_calendarActiveJobs - 1);
            if (m_calendarActiveJobs == 0) {
                m_calendarSyncing = false;
                emit calendarSyncChanged();
            }
            refreshCalendars();
            refreshOccurrences();
            emit inviteUpdated();
            if (!isOffscreenRun())
                checkRemindersNow();
        }
    };

    QPointer<Phase2Manager> self(this);
    for (CalendarProvider *prov : targets) {
        const QString accId = prov->accountId();
        const QString provType = prov->providerType();
        const bool surfaceNow = userInitiated || (m_activeModule == 1);
        prov->syncCalendars(
            [this, self, accId, prov, provType, syncStartMs, syncEndMs, surfaceNow,
             remaining, accountHadError, finishStep](
                bool ok, const QList<CalendarRecord> &cals, const QString &err, bool authErr) mutable {
                if (!self)
                    return;
                if (!ok) {
                    accountHadError->insert(accId);
                    recordSyncError(true, accId, provType, err, authErr, surfaceNow);
                    finishStep();
                    return;
                }

                m_db->upsertCalendars(accId, cals, true);
                refreshCalendars();

                if (cals.isEmpty()) {
                    finishStep();
                    return;
                }

                *remaining += cals.size();
                for (const CalendarRecord &cal : cals) {
                    prov->syncEvents(
                        cal, syncStartMs, syncEndMs,
                        [this, self, accId, cal, provType, surfaceNow, accountHadError, finishStep](
                            bool evOk, const QList<CalendarEventRecord> &events,
                            const QString &evErr, bool evAuthErr) mutable {
                            if (!self)
                                return;
                            if (evOk) {
                                m_db->upsertCalendarEvents(accId, cal.id, events, true);
                            } else {
                                accountHadError->insert(accId);
                                recordSyncError(true, accId, provType, evErr, evAuthErr, surfaceNow);
                            }
                            finishStep();
                        });
                }
                finishStep();
            });
    }
}

CalendarRecord Phase2Manager::pickWritableCalendar(const QString &preferredAccountId) const {
    if (!m_db)
        return {};
    const auto all = m_db->calendars();
    if (!preferredAccountId.isEmpty()) {
        for (const auto &c : all) {
            if (c.accountId == preferredAccountId && !c.readOnly && c.isDefault)
                return c;
        }
        for (const auto &c : all) {
            if (c.accountId == preferredAccountId && !c.readOnly)
                return c;
        }
    }
    for (const auto &c : all) {
        if (!c.readOnly && c.isDefault)
            return c;
    }
    for (const auto &c : all) {
        if (!c.readOnly)
            return c;
    }
    return all.isEmpty() ? CalendarRecord() : all.first();
}

AddressBookRecord Phase2Manager::pickWritableAddressBook(const QString &preferredAccountId) const {
    if (!m_db)
        return {};
    const auto all = m_db->addressBooks();
    if (!preferredAccountId.isEmpty()) {
        for (const auto &b : all) {
            if (b.accountId == preferredAccountId && !b.readOnly && b.isDefault)
                return b;
        }
        for (const auto &b : all) {
            if (b.accountId == preferredAccountId && !b.readOnly)
                return b;
        }
    }
    for (const auto &b : all) {
        if (!b.readOnly && b.isDefault)
            return b;
    }
    for (const auto &b : all) {
        if (!b.readOnly)
            return b;
    }
    return all.isEmpty() ? AddressBookRecord() : all.first();
}

QVariantMap Phase2Manager::eventToVariantMap(const CalendarEventRecord &ev, bool readOnly) const {
    QVariantMap m;
    m.insert("id", ev.id);
    m.insert("calendarId", ev.calendarId);
    m.insert("title", ev.title);
    m.insert("location", ev.location);
    m.insert("description", ev.description);
    m.insert("allDay", ev.allDay);

    const QDateTime sDt = QDateTime::fromMSecsSinceEpoch(ev.startMs);
    const QDateTime eDt = QDateTime::fromMSecsSinceEpoch(ev.endMs);
    m.insert("startDate", sDt.date().toString("yyyy-MM-dd"));
    if (ev.allDay) {
        QDate inclusiveEnd = (eDt.time() == QTime(0, 0, 0) && eDt.date() > sDt.date())
                                 ? eDt.date().addDays(-1)
                                 : eDt.date();
        if (!inclusiveEnd.isValid() || inclusiveEnd < sDt.date())
            inclusiveEnd = sDt.date();
        m.insert("startTime", QString());
        m.insert("endDate", inclusiveEnd.toString("yyyy-MM-dd"));
        m.insert("endTime", QString());
    } else {
        m.insert("startTime", sDt.toString("HH:mm"));
        m.insert("endDate", eDt.isValid() ? eDt.date().toString("yyyy-MM-dd") : sDt.date().toString("yyyy-MM-dd"));
        m.insert("endTime", eDt.isValid() ? eDt.toString("HH:mm") : sDt.toString("HH:mm"));
    }

    m.insert("rrule", ev.rrule);
    m.insert("reminderMinutes", ev.reminderMinutes);
    m.insert("attendees", formatAttendeesForEditor(ev.attendees));
    m.insert("readOnly", readOnly);
    return m;
}

void Phase2Manager::openNewEvent(const QString &isoDate, const QString &startTime) {
    QDate d = QDate::fromString(isoDate.trimmed(), Qt::ISODate);
    if (!d.isValid())
        d = QDate::fromString(m_calendarAnchorDate, Qt::ISODate);
    if (!d.isValid())
        d = QDate::currentDate();

    const QString dateStr = d.toString("yyyy-MM-dd");
    const QString trimmedTime = startTime.trimmed();
    const bool allDay = trimmedTime.isEmpty();

    QString sTime;
    QString eTime;
    if (!allDay) {
        QTime st = QTime::fromString(trimmedTime, "HH:mm");
        if (!st.isValid())
            st = QTime(9, 0);
        sTime = st.toString("HH:mm");
        QTime et = st.addSecs(3600);
        if (et < st)
            et = QTime(23, 59);
        eTime = et.toString("HH:mm");
    }

    const CalendarRecord cal = pickWritableCalendar({});
    QVariantMap m;
    m.insert("id", QString());
    m.insert("calendarId", cal.id);
    m.insert("title", QString());
    m.insert("location", QString());
    m.insert("description", QString());
    m.insert("startDate", dateStr);
    m.insert("startTime", sTime);
    m.insert("endDate", dateStr);
    m.insert("endTime", eTime);
    m.insert("allDay", allDay);
    m.insert("rrule", QString());
    m.insert("reminderMinutes", 15);
    m.insert("attendees", QString());
    m.insert("readOnly", cal.readOnly);

    m_editingEvent = m;
    m_eventEditorOpen = true;
    emit eventEditorChanged();
}

void Phase2Manager::openEditEvent(const QString &eventId) {
    if (!m_db || eventId.isEmpty())
        return;
    const CalendarEventRecord ev = m_db->calendarEvent(eventId);
    if (ev.id.isEmpty())
        return;
    const CalendarRecord cal = m_db->calendar(ev.calendarId);
    m_editingEvent = eventToVariantMap(ev, cal.readOnly);
    m_eventEditorOpen = true;
    emit eventEditorChanged();
}

void Phase2Manager::closeEventEditor() {
    if (m_eventEditorOpen) {
        m_eventEditorOpen = false;
        emit eventEditorChanged();
    }
}

void Phase2Manager::saveEditingEvent(const QVariantMap &fields) {
    if (!m_db)
        return;

    const QString id = fields.value("id").toString().trimmed();
    const bool isExisting = !id.isEmpty();
    CalendarEventRecord ev;
    QString previousCalendarId;
    QString previousRemoteId;
    QString previousEtag;

    if (isExisting) {
        ev = m_db->calendarEvent(id);
        if (ev.id.isEmpty())
            return;
        previousCalendarId = ev.calendarId;
        previousRemoteId = ev.remoteId;
        previousEtag = ev.etag;
    }

    QString targetCalId = fields.value("calendarId").toString().trimmed();
    CalendarRecord cal = targetCalId.isEmpty() ? pickWritableCalendar({}) : m_db->calendar(targetCalId);
    if (cal.id.isEmpty())
        cal = pickWritableCalendar({});
    if (cal.id.isEmpty()) {
        emit toastRequested(QStringLiteral("No calendar available"));
        return;
    }
    if (cal.readOnly) {
        emit toastRequested(QStringLiteral("Selected calendar is read-only"));
        return;
    }

    const QDate sDate = QDate::fromString(fields.value("startDate").toString().trimmed(), Qt::ISODate);
    QDate eDate = QDate::fromString(fields.value("endDate").toString().trimmed(), Qt::ISODate);
    if (!sDate.isValid())
        return;
    if (!eDate.isValid() || eDate < sDate)
        eDate = sDate;

    const bool allDay = fields.value("allDay").toBool();
    qint64 startMs = 0;
    qint64 endMs = 0;
    if (allDay) {
        startMs = sDate.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        endMs = eDate.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        ev.timezone.clear();
    } else {
        QTime sTime = QTime::fromString(fields.value("startTime").toString().trimmed(), "HH:mm");
        QTime eTime = QTime::fromString(fields.value("endTime").toString().trimmed(), "HH:mm");
        if (!sTime.isValid())
            sTime = QTime(9, 0);
        if (!eTime.isValid())
            eTime = sTime.addSecs(3600);
        startMs = QDateTime(sDate, sTime, QTimeZone::LocalTime).toMSecsSinceEpoch();
        endMs = QDateTime(eDate, eTime, QTimeZone::LocalTime).toMSecsSinceEpoch();
        if (endMs < startMs)
            endMs = startMs + 3600LL * 1000LL;
        if (ev.timezone.isEmpty())
            ev.timezone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    }

    const QList<EventAttendee> prevAttendees = ev.attendees;
    const QList<EmailAddress> parsedAddrs = MimeCodec::parseAddressList(fields.value("attendees").toString());
    QList<EventAttendee> nextAttendees;
    for (const auto &addr : parsedAddrs) {
        EventAttendee att;
        att.name = addr.name.trimmed();
        att.email = addr.email.trimmed();
        att.partStat = QStringLiteral("NEEDS-ACTION");
        att.role = QStringLiteral("REQ-PARTICIPANT");
        for (const auto &old : prevAttendees) {
            if (old.email.trimmed().compare(att.email, Qt::CaseInsensitive) == 0) {
                att.partStat = old.partStat;
                att.role = old.role;
                if (att.name.isEmpty())
                    att.name = old.name;
                break;
            }
        }
        nextAttendees << att;
    }

    ev.accountId = cal.accountId;
    ev.calendarId = cal.id;
    ev.title = fields.value("title").toString().trimmed();
    ev.location = fields.value("location").toString().trimmed();
    ev.description = fields.value("description").toString();
    ev.startMs = startMs;
    ev.endMs = endMs;
    ev.allDay = allDay;
    ev.rrule = fields.value("rrule").toString().trimmed();
    bool remOk = false;
    const int remVal = fields.value("reminderMinutes").toInt(&remOk);
    ev.reminderMinutes = remOk ? remVal : -1;
    ev.attendees = nextAttendees;

    const bool movedCalendar = isExisting && !previousCalendarId.isEmpty() && previousCalendarId != cal.id;
    if (movedCalendar) {
        ev.remoteId.clear();
        ev.etag.clear();
        ev.id.clear();
        m_db->deleteCalendarEvent(id);
    }

    if (ev.uid.trimmed().isEmpty())
        ev.uid = QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien";
    if (ev.id.trimmed().isEmpty())
        ev.id = QString("%1::ev::%2").arg(cal.id, ev.uid);
    if (ev.status.isEmpty())
        ev.status = QStringLiteral("CONFIRMED");
    ev.rawIcs = QString::fromUtf8(IcalCodec::serializeEvent(ev));

    m_db->upsertCalendarEvents(cal.accountId, cal.id, {ev}, false);
    m_eventEditorOpen = false;
    emit eventEditorChanged();
    refreshOccurrences();
    emit inviteUpdated();
    if (!isOffscreenRun())
        checkRemindersNow();

    if (!m_demoMode) {
        if (movedCalendar && !previousRemoteId.isEmpty()) {
            const CalendarRecord oldCal = m_db->calendar(previousCalendarId);
            if (auto *oldProv = m_calendarProviders.value(oldCal.accountId)) {
                CalendarEventRecord oldStub;
                oldStub.id = id;
                oldStub.calendarId = previousCalendarId;
                oldStub.remoteId = previousRemoteId;
                oldStub.etag = previousEtag;
                oldProv->deleteEvent(oldCal, oldStub, [](bool, const QString &, bool) {});
            }
        }
        if (auto *prov = m_calendarProviders.value(cal.accountId)) {
            QPointer<Phase2Manager> self(this);
            prov->upsertEvent(
                cal, ev,
                [this, self, cal, prov](bool ok, const CalendarEventRecord &saved,
                                        const QString &err, bool authErr) {
                    if (!self)
                        return;
                    if (ok) {
                        m_db->upsertCalendarEvents(cal.accountId, cal.id, {saved}, false);
                        refreshOccurrences();
                        emit inviteUpdated();
                    } else if (!err.isEmpty()) {
                        emit errorBannerRequested(cal.accountId, err,
                                                  authErr && prov->providerType() == "google_calendar");
                    }
                });
        }
    }
}

void Phase2Manager::deleteEditingEvent() {
    if (!m_db)
        return;
    const QString id = m_editingEvent.value("id").toString().trimmed();
    if (id.isEmpty())
        return;
    const CalendarEventRecord ev = m_db->calendarEvent(id);
    if (ev.id.isEmpty())
        return;
    const CalendarRecord cal = m_db->calendar(ev.calendarId);
    if (cal.readOnly)
        return;

    m_db->deleteCalendarEvent(ev.id);
    m_eventEditorOpen = false;
    emit eventEditorChanged();
    refreshOccurrences();
    emit inviteUpdated();

    if (!m_demoMode && !ev.remoteId.isEmpty()) {
        if (auto *prov = m_calendarProviders.value(cal.accountId)) {
            QPointer<Phase2Manager> self(this);
            prov->deleteEvent(
                cal, ev,
                [this, self, cal, prov](bool ok, const QString &err, bool authErr) {
                    if (!self)
                        return;
                    if (!ok && !err.isEmpty()) {
                        emit errorBannerRequested(cal.accountId, err,
                                                  authErr && prov->providerType() == "google_calendar");
                        syncCalendarsInternal(cal.accountId, false);
                    }
                });
        }
    }
}

void Phase2Manager::refreshAddressBooks() {
    if (!m_db)
        return;
    QHash<QString, QString> accEmails;
    for (const auto &acc : m_db->accounts())
        accEmails.insert(acc.id, m_db->accountDisplayEmail(acc));

    QList<AddressBookItem> items;
    for (const auto &book : m_db->addressBooks()) {
        items.append(AddressBookItem{book, accEmails.value(book.accountId),
                                     m_db->addressBookContactCount(book.id)});
    }
    m_addressBooksModel.setItems(items);
}

void Phase2Manager::refreshContacts() {
    if (!m_db)
        return;
    const QList<ContactRecord> list = m_db->contacts(m_selectedAddressBookId, m_contactsSearchQuery);
    m_contactsModel.setContacts(list);

    if (!m_contactEditing) {
        bool stillExists = false;
        if (!m_selectedContactId.isEmpty()) {
            for (const auto &c : list) {
                if (c.id == m_selectedContactId) {
                    stillExists = true;
                    break;
                }
            }
        }
        if (!stillExists)
            m_selectedContactId = list.isEmpty() ? QString() : list.first().id;
    }
}

QVariantMap Phase2Manager::contactToVariantMap(const ContactRecord &c, bool readOnly) const {
    QVariantMap m;
    if (c.id.isEmpty())
        return m;
    const QString primEmail = c.primaryEmail();
    QString secEmail;
    for (const auto &f : c.emails) {
        const QString val = f.value.trimmed();
        if (!val.isEmpty() && val.compare(primEmail, Qt::CaseInsensitive) != 0) {
            secEmail = val;
            break;
        }
    }
    m.insert("id", c.id);
    m.insert("addressBookId", c.addressBookId);
    m.insert("displayName", c.displayName);
    m.insert("givenName", c.givenName);
    m.insert("familyName", c.familyName);
    m.insert("email", primEmail);
    m.insert("secondaryEmail", secEmail);
    m.insert("phone", c.primaryPhone());
    m.insert("organization", c.organization);
    m.insert("title", c.title);
    m.insert("birthday", c.birthday);
    m.insert("notes", c.notes);
    m.insert("photoDataUri", c.photoDataUri);
    m.insert("readOnly", readOnly);
    return m;
}

QVariantMap Phase2Manager::selectedContact() const {
    if (!m_db || (m_contactEditing && m_creatingNewContact) || m_selectedContactId.isEmpty())
        return {};
    const ContactRecord c = m_db->contact(m_selectedContactId);
    if (c.id.isEmpty())
        return {};
    const AddressBookRecord book = m_db->addressBook(c.addressBookId);
    return contactToVariantMap(c, book.readOnly);
}

void Phase2Manager::selectAddressBook(const QString &bookId) {
    if (m_selectedAddressBookId != bookId || m_contactEditing) {
        m_selectedAddressBookId = bookId;
        m_contactEditing = false;
        m_creatingNewContact = false;
        refreshContacts();
        emit contactsChanged();
    }
}

void Phase2Manager::setContactsSearchQuery(const QString &query) {
    if (m_contactsSearchQuery != query) {
        m_contactsSearchQuery = query;
        refreshContacts();
        emit contactsChanged();
    }
}

void Phase2Manager::selectContact(const QString &contactId) {
    if (m_selectedContactId != contactId || m_contactEditing) {
        m_selectedContactId = contactId;
        m_contactEditing = false;
        m_creatingNewContact = false;
        emit contactsChanged();
    }
}

void Phase2Manager::startNewContact() {
    m_creatingNewContact = true;
    m_contactEditing = true;
    emit contactsChanged();
}

void Phase2Manager::startEditSelectedContact() {
    if (!m_db || m_selectedContactId.isEmpty())
        return;
    const ContactRecord c = m_db->contact(m_selectedContactId);
    if (c.id.isEmpty())
        return;
    if (m_db->addressBook(c.addressBookId).readOnly) {
        emit toastRequested(QStringLiteral("Address book is read-only"));
        return;
    }
    m_creatingNewContact = false;
    m_contactEditing = true;
    emit contactsChanged();
}

void Phase2Manager::cancelContactEdit() {
    if (m_contactEditing || m_creatingNewContact) {
        m_contactEditing = false;
        m_creatingNewContact = false;
        emit contactsChanged();
    }
}

void Phase2Manager::saveContact(const QVariantMap &fields) {
    if (!m_db)
        return;

    const QString id = fields.value("id").toString().trimmed();
    ContactRecord c;
    if (!id.isEmpty()) {
        c = m_db->contact(id);
        if (c.id.isEmpty())
            return;
    }

    QString targetBookId = fields.value("addressBookId").toString().trimmed();
    AddressBookRecord book = targetBookId.isEmpty() ? pickWritableAddressBook({}) : m_db->addressBook(targetBookId);
    if (book.id.isEmpty())
        book = pickWritableAddressBook({});
    if (book.id.isEmpty()) {
        emit toastRequested(QStringLiteral("No address book available"));
        return;
    }
    if (book.readOnly) {
        emit toastRequested(QStringLiteral("Address book is read-only"));
        return;
    }

    const QString oldPrimaryEmail = c.primaryEmail();
    QString oldSecondaryEmail;
    for (const auto &f : c.emails) {
        const QString val = f.value.trimmed();
        if (!val.isEmpty() && val.compare(oldPrimaryEmail, Qt::CaseInsensitive) != 0) {
            oldSecondaryEmail = val;
            break;
        }
    }
    const QString oldPrimaryPhone = c.primaryPhone();

    c.accountId = book.accountId;
    c.addressBookId = book.id;
    c.displayName = fields.value("displayName").toString().trimmed();
    c.givenName = fields.value("givenName").toString().trimmed();
    c.familyName = fields.value("familyName").toString().trimmed();
    c.organization = fields.value("organization").toString().trimmed();
    c.title = fields.value("title").toString().trimmed();
    c.birthday = fields.value("birthday").toString().trimmed();
    c.notes = fields.value("notes").toString();

    const QString newEmail = fields.value("email").toString().trimmed();
    const QString newSecEmail = fields.value("secondaryEmail").toString().trimmed();
    QList<ContactField> nextEmails;
    if (!newEmail.isEmpty())
        nextEmails << ContactField{QStringLiteral("work"), newEmail, true};
    if (!newSecEmail.isEmpty() && newSecEmail.compare(newEmail, Qt::CaseInsensitive) != 0)
        nextEmails << ContactField{QStringLiteral("home"), newSecEmail, nextEmails.isEmpty()};
    for (const auto &f : c.emails) {
        const QString val = f.value.trimmed();
        if (val.isEmpty())
            continue;
        if (val.compare(oldPrimaryEmail, Qt::CaseInsensitive) == 0
            || val.compare(oldSecondaryEmail, Qt::CaseInsensitive) == 0
            || val.compare(newEmail, Qt::CaseInsensitive) == 0
            || val.compare(newSecEmail, Qt::CaseInsensitive) == 0) {
            continue;
        }
        ContactField extra = f;
        extra.isPrimary = false;
        nextEmails << extra;
    }
    c.emails = nextEmails;

    const QString newPhone = fields.value("phone").toString().trimmed();
    QList<ContactField> nextPhones;
    if (!newPhone.isEmpty())
        nextPhones << ContactField{QStringLiteral("mobile"), newPhone, true};
    for (const auto &f : c.phones) {
        const QString val = f.value.trimmed();
        if (val.isEmpty())
            continue;
        if (val.compare(oldPrimaryPhone, Qt::CaseInsensitive) == 0
            || val.compare(newPhone, Qt::CaseInsensitive) == 0) {
            continue;
        }
        ContactField extra = f;
        extra.isPrimary = false;
        nextPhones << extra;
    }
    c.phones = nextPhones;

    if (c.uid.trimmed().isEmpty())
        c.uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (c.id.trimmed().isEmpty())
        c.id = QString("%1::c::%2").arg(book.id, c.uid);
    c.updatedAt = QDateTime::currentMSecsSinceEpoch();
    c.rawVcard = QString::fromUtf8(VCardCodec::serializeVcard(c));

    m_db->upsertContacts(book.accountId, book.id, {c}, false);
    m_contactEditing = false;
    m_creatingNewContact = false;
    m_selectedContactId = c.id;
    refreshAddressBooks();
    refreshContacts();
    emit contactsChanged();

    if (!m_demoMode) {
        if (auto *prov = m_contactsProviders.value(book.accountId)) {
            QPointer<Phase2Manager> self(this);
            const QString localId = c.id;
            prov->upsertContact(
                book, c,
                [this, self, book, localId, prov](bool ok, const ContactRecord &saved,
                                                  const QString &err, bool authErr) {
                    if (!self)
                        return;
                    if (ok) {
                        m_db->upsertContacts(book.accountId, book.id, {saved}, false);
                        if (m_selectedContactId == localId && !saved.id.isEmpty())
                            m_selectedContactId = saved.id;
                        refreshAddressBooks();
                        refreshContacts();
                        emit contactsChanged();
                    } else if (!err.isEmpty()) {
                        emit errorBannerRequested(book.accountId, err,
                                                  authErr && prov->providerType() == "google_contacts");
                    }
                });
        }
    }
}

void Phase2Manager::deleteSelectedContact() {
    if (!m_db || m_selectedContactId.isEmpty())
        return;
    const ContactRecord c = m_db->contact(m_selectedContactId);
    if (c.id.isEmpty())
        return;
    const AddressBookRecord book = m_db->addressBook(c.addressBookId);
    if (book.readOnly)
        return;

    m_db->deleteContact(c.id);
    m_selectedContactId.clear();
    m_contactEditing = false;
    m_creatingNewContact = false;
    refreshAddressBooks();
    refreshContacts();
    emit contactsChanged();

    if (!m_demoMode && !c.remoteId.isEmpty()) {
        if (auto *prov = m_contactsProviders.value(book.accountId)) {
            QPointer<Phase2Manager> self(this);
            prov->deleteContact(
                book, c,
                [this, self, book, prov](bool ok, const QString &err, bool authErr) {
                    if (!self)
                        return;
                    if (!ok && !err.isEmpty()) {
                        emit errorBannerRequested(book.accountId, err,
                                                  authErr && prov->providerType() == "google_contacts");
                        syncContactsInternal(book.accountId, false);
                    }
                });
        }
    }
}

void Phase2Manager::syncContactsNow() {
    if (m_demoMode) {
        emit toastRequested(QStringLiteral("Demo accounts up to date"));
        return;
    }
    reloadAccounts();
    syncContactsInternal({}, true);
}

void Phase2Manager::syncContactsInternal(const QString &onlyAccountId, bool userInitiated) {
    if (!m_db || m_demoMode)
        return;
    if (onlyAccountId.isEmpty() && m_contactsSyncing)
        return;

    QList<ContactsProvider *> targets;
    if (!onlyAccountId.isEmpty()) {
        if (auto *p = m_contactsProviders.value(onlyAccountId))
            targets << p;
    } else {
        targets = m_contactsProviders.values();
    }

    if (targets.isEmpty()) {
        if (userInitiated)
            emit toastRequested(QStringLiteral("No contacts accounts configured"));
        return;
    }

    ++m_contactsSyncGeneration;
    ++m_contactsActiveJobs;
    m_contactsSyncing = true;
    emit contactsSyncChanged();

    QStringList targetIds;
    for (ContactsProvider *prov : targets)
        targetIds << prov->accountId();

    auto remaining = std::make_shared<int>(targets.size());
    auto accountHadError = std::make_shared<QSet<QString>>();
    auto finishStep = [this, remaining, targetIds, accountHadError]() {
        if (--(*remaining) == 0) {
            for (const QString &id : targetIds) {
                if (!accountHadError->contains(id))
                    clearSyncError(false, id);
            }
            m_contactsActiveJobs = qMax(0, m_contactsActiveJobs - 1);
            if (m_contactsActiveJobs == 0) {
                m_contactsSyncing = false;
                emit contactsSyncChanged();
            }
            refreshAddressBooks();
            refreshContacts();
            emit contactsChanged();
        }
    };

    QPointer<Phase2Manager> self(this);
    for (ContactsProvider *prov : targets) {
        const QString accId = prov->accountId();
        const QString provType = prov->providerType();
        const bool surfaceNow = userInitiated || (m_activeModule == 2);
        prov->syncAddressBooks(
            [this, self, accId, prov, provType, surfaceNow, remaining, accountHadError, finishStep](
                bool ok, const QList<AddressBookRecord> &books, const QString &err, bool authErr) mutable {
                if (!self)
                    return;
                if (!ok) {
                    accountHadError->insert(accId);
                    recordSyncError(false, accId, provType, err, authErr, surfaceNow);
                    finishStep();
                    return;
                }

                m_db->upsertAddressBooks(accId, books, true);
                refreshAddressBooks();

                if (books.isEmpty()) {
                    finishStep();
                    return;
                }

                *remaining += books.size();
                for (const AddressBookRecord &book : books) {
                    prov->syncContacts(
                        book,
                        [this, self, accId, book, provType, surfaceNow, accountHadError, finishStep](
                            bool cOk, const QList<ContactRecord> &contacts,
                            const QString &cErr, bool cAuthErr) mutable {
                            if (!self)
                                return;
                            if (cOk) {
                                m_db->upsertContacts(accId, book.id, contacts, true);
                            } else {
                                accountHadError->insert(accId);
                                recordSyncError(false, accId, provType, cErr, cAuthErr, surfaceNow);
                            }
                            finishStep();
                        });
                }
                finishStep();
            });
    }
}

void Phase2Manager::rsvpMessageInvite(const QString &messageId, const QString &partStat) {
    rsvpMessageInviteAsync(messageId, partStat, nullptr);
}

void Phase2Manager::rsvpMessageInviteAsync(const QString &messageId, const QString &partStat,
                                           std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db || messageId.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Invalid message_id."));
        return;
    }

    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Message not found."));
        return;
    }

    const ResolvedInvite details = resolveMessageInvite(msg, m_db);
    if (!details.found) {
        if (cb)
            cb(false, QStringLiteral("Message does not contain a calendar invitation."));
        return;
    }

    QString normStat = partStat.trimmed().toUpper();
    if (normStat != "ACCEPTED" && normStat != "TENTATIVE" && normStat != "DECLINED")
        normStat = QStringLiteral("ACCEPTED");

    const AccountRecord msgAcc = m_db->account(msg.accountId);
    CalendarEventRecord ev = details.dbEvent;

    if (ev.id.isEmpty()) {
        const CalendarRecord targetCal = pickWritableCalendar(msg.accountId);
        if (targetCal.id.isEmpty()) {
            emit toastRequested(QStringLiteral("No writable calendar available"));
            if (cb)
                cb(false, QStringLiteral("No writable calendar available."));
            return;
        }
        ev = details.parsedEvent;
        ev.accountId = targetCal.accountId;
        ev.calendarId = targetCal.id;
        if (ev.uid.trimmed().isEmpty())
            ev.uid = details.uid.isEmpty() ? (QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien") : details.uid;
        ev.id = QString("%1::ev::%2").arg(targetCal.id, ev.uid);
        if (ev.title.isEmpty())
            ev.title = details.invite.title.isEmpty() ? msg.subject : details.invite.title;
        if (ev.startMs == 0)
            ev.startMs = details.invite.startMs;
        if (ev.endMs == 0)
            ev.endMs = details.invite.endMs;
        ev.allDay = details.invite.allDay;
        if (ev.organizerEmail.isEmpty()) {
            ev.organizerName = !details.invite.organizerName.isEmpty() ? details.invite.organizerName : msg.fromName;
            ev.organizerEmail = !details.invite.organizerEmail.isEmpty() ? details.invite.organizerEmail : msg.fromEmail;
        }
    }

    const AccountRecord calAcc = m_db->account(ev.accountId);
    const QString calDisplayEmail = calAcc.id.isEmpty() ? QString() : m_db->accountDisplayEmail(calAcc);
    const QString msgDisplayEmail = msgAcc.id.isEmpty() ? QString() : m_db->accountDisplayEmail(msgAcc);
    const QString selfEmail = !calDisplayEmail.isEmpty() ? calDisplayEmail : msgDisplayEmail;
    const QString selfName = !calAcc.displayName.isEmpty() ? calAcc.displayName : msgAcc.displayName;
    ev.rsvpStatus = normStat;
    setSelfAttendeePartStat(ev, selfEmail, selfName, normStat);
    ev.rawIcs = QString::fromUtf8(IcalCodec::serializeEvent(ev));

    m_db->upsertCalendarEvents(ev.accountId, ev.calendarId, {ev}, false);
    refreshOccurrences();
    emit inviteUpdated();
    if (!isOffscreenRun())
        checkRemindersNow();

    const QString statusLabel = (normStat == "ACCEPTED")
                                    ? QStringLiteral("Accepted")
                                    : (normStat == "TENTATIVE" ? QStringLiteral("Tentative")
                                                               : QStringLiteral("Declined"));
    emit toastRequested(statusLabel + QStringLiteral(": ") + ev.title);

    if (m_demoMode) {
        if (cb)
            cb(true, {});
        return;
    }

    const CalendarRecord cal = m_db->calendar(ev.calendarId);
    CalendarProvider *calProv = m_calendarProviders.value(ev.accountId);
    if (calProv && !cal.id.isEmpty() && !cal.readOnly
        && (!ev.remoteId.isEmpty() || calProv->providerType() == "caldav")) {
        QPointer<Phase2Manager> self(this);
        calProv->respondToInvite(
            cal, ev, normStat,
            [this, self, cal, calProv, cb = std::move(cb)](bool ok, const CalendarEventRecord &updated,
                                                           const QString &err, bool authErr) mutable {
                if (!self) {
                    if (cb)
                        cb(false, QStringLiteral("Manager destroyed."));
                    return;
                }
                if (ok) {
                    m_db->upsertCalendarEvents(cal.accountId, cal.id, {updated}, false);
                    refreshOccurrences();
                    emit inviteUpdated();
                    if (cb)
                        cb(true, {});
                } else {
                    if (!err.isEmpty())
                        emit errorBannerRequested(cal.accountId, err,
                                                  authErr && calProv->providerType() == "google_calendar");
                    if (cb)
                        cb(false, err.isEmpty() ? QStringLiteral("Failed to sync RSVP.") : err);
                }
            });
    } else if (details.invite.valid && !details.invite.organizerEmail.trimmed().isEmpty()
               && m_syncEngine && m_syncEngine->provider(msg.accountId)) {
        const auto ids = m_db->identities(msg.accountId);
        IdentityRecord identity;
        for (const auto &cand : ids) {
            if (cand.isDefault) {
                identity = cand;
                break;
            }
        }
        if (identity.id.isEmpty() && !ids.isEmpty())
            identity = ids.first();
        if (identity.email.isEmpty()) {
            identity.email = msgAcc.email;
            identity.name = msgAcc.displayName;
        }

        const QByteArray replyIcs = IcalCodec::buildRsvpReplyIcs(
            details.invite, identity.email, identity.name, normStat);
        const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/invites";
        QDir().mkpath(cacheDir);
        const QString replyPath = cacheDir + "/rsvp-" + QUuid::createUuid().toString(QUuid::Id128) + ".ics";
        QSaveFile f(replyPath);
        f.setDirectWriteFallback(false);
        if (f.open(QIODevice::WriteOnly) && f.write(replyIcs) == replyIcs.size() && f.commit()) {
            DraftRecord draft;
            draft.accountId = msg.accountId;
            draft.identityId = identity.id;
            draft.to = {EmailAddress{details.invite.organizerName, details.invite.organizerEmail}};
            draft.subject = statusLabel + QStringLiteral(": ") + ev.title;
            draft.bodyText = QString("%1 has %2: %3").arg(identity.email, statusLabel.toLower(), ev.title);
            draft.bodyHtml = QString("<p>%1</p>").arg(draft.bodyText.toHtmlEscaped());
            draft.attachmentPaths = {replyPath};
            m_syncEngine->sendDraft(draft, identity, [replyPath, cb = std::move(cb)](bool ok, const QString &err) mutable {
                QFile::remove(replyPath);
                if (cb)
                    cb(ok, err);
            });
        } else if (cb) {
            cb(false, QStringLiteral("Failed to create RSVP reply attachment."));
        }
    } else if (cb) {
        cb(true, {});
    }
}

void Phase2Manager::upsertEventDirect(const QVariantMap &fields,
                                      std::function<void(bool ok, const CalendarEventRecord &ev, const QString &error)> cb) {
    if (!m_db) {
        if (cb)
            cb(false, {}, QStringLiteral("Database unavailable."));
        return;
    }

    const QString id = fields.value("id").toString().trimmed();
    const bool isExisting = !id.isEmpty();
    CalendarEventRecord ev;
    QString previousCalendarId;
    QString previousRemoteId;
    QString previousEtag;

    if (isExisting) {
        ev = m_db->calendarEvent(id);
        if (ev.id.isEmpty()) {
            if (cb)
                cb(false, {}, QStringLiteral("Calendar event not found."));
            return;
        }
        previousCalendarId = ev.calendarId;
        previousRemoteId = ev.remoteId;
        previousEtag = ev.etag;
    }

    const QString targetCalId = fields.value("calendarId").toString().trimmed();
    CalendarRecord cal = targetCalId.isEmpty()
                             ? (isExisting ? m_db->calendar(ev.calendarId) : pickWritableCalendar({}))
                             : m_db->calendar(targetCalId);
    if (cal.id.isEmpty())
        cal = pickWritableCalendar({});
    if (cal.id.isEmpty()) {
        if (cb)
            cb(false, {}, QStringLiteral("No calendar available."));
        return;
    }
    if (cal.readOnly) {
        if (cb)
            cb(false, {}, QStringLiteral("Selected calendar is read-only."));
        return;
    }

    const QDate sDate = QDate::fromString(fields.value("startDate").toString().trimmed(), Qt::ISODate);
    QDate eDate = QDate::fromString(fields.value("endDate").toString().trimmed(), Qt::ISODate);
    if (!sDate.isValid()) {
        if (cb)
            cb(false, {}, QStringLiteral("Invalid start_date (expected YYYY-MM-DD)."));
        return;
    }
    if (!eDate.isValid() || eDate < sDate)
        eDate = sDate;

    const bool allDay = fields.value("allDay").toBool();
    qint64 startMs = 0;
    qint64 endMs = 0;
    if (allDay) {
        startMs = sDate.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        endMs = eDate.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        ev.timezone.clear();
    } else {
        QTime sTime = QTime::fromString(fields.value("startTime").toString().trimmed(), "HH:mm");
        QTime eTime = QTime::fromString(fields.value("endTime").toString().trimmed(), "HH:mm");
        if (!sTime.isValid())
            sTime = QTime(9, 0);
        if (!eTime.isValid())
            eTime = sTime.addSecs(3600);
        startMs = QDateTime(sDate, sTime, QTimeZone::LocalTime).toMSecsSinceEpoch();
        endMs = QDateTime(eDate, eTime, QTimeZone::LocalTime).toMSecsSinceEpoch();
        if (endMs < startMs)
            endMs = startMs + 3600LL * 1000LL;
        if (ev.timezone.isEmpty())
            ev.timezone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    }

    if (fields.contains("attendees")) {
        const QList<EventAttendee> prevAttendees = ev.attendees;
        const QList<EmailAddress> parsedAddrs = MimeCodec::parseAddressList(fields.value("attendees").toString());
        QList<EventAttendee> nextAttendees;
        for (const auto &addr : parsedAddrs) {
            EventAttendee att;
            att.name = addr.name.trimmed();
            att.email = addr.email.trimmed();
            att.partStat = QStringLiteral("NEEDS-ACTION");
            att.role = QStringLiteral("REQ-PARTICIPANT");
            for (const auto &old : prevAttendees) {
                if (old.email.trimmed().compare(att.email, Qt::CaseInsensitive) == 0) {
                    att.partStat = old.partStat;
                    att.role = old.role;
                    if (att.name.isEmpty())
                        att.name = old.name;
                    break;
                }
            }
            nextAttendees << att;
        }
        ev.attendees = nextAttendees;
    }

    ev.accountId = cal.accountId;
    ev.calendarId = cal.id;
    if (fields.contains("title") || !isExisting)
        ev.title = fields.value("title").toString().trimmed();
    if (fields.contains("location") || !isExisting)
        ev.location = fields.value("location").toString().trimmed();
    if (fields.contains("description") || !isExisting)
        ev.description = fields.value("description").toString();
    ev.startMs = startMs;
    ev.endMs = endMs;
    ev.allDay = allDay;
    if (fields.contains("rrule") || !isExisting)
        ev.rrule = fields.value("rrule").toString().trimmed();
    if (fields.contains("reminderMinutes") || !isExisting) {
        bool remOk = false;
        const int remVal = fields.value("reminderMinutes").toInt(&remOk);
        ev.reminderMinutes = remOk ? remVal : -1;
    }

    const bool movedCalendar = isExisting && !previousCalendarId.isEmpty() && previousCalendarId != cal.id;
    if (movedCalendar) {
        ev.remoteId.clear();
        ev.etag.clear();
        ev.id.clear();
        m_db->deleteCalendarEvent(id);
    }

    if (ev.uid.trimmed().isEmpty())
        ev.uid = QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien";
    if (ev.id.trimmed().isEmpty())
        ev.id = QString("%1::ev::%2").arg(cal.id, ev.uid);
    if (ev.status.isEmpty())
        ev.status = QStringLiteral("CONFIRMED");
    ev.rawIcs = QString::fromUtf8(IcalCodec::serializeEvent(ev));

    m_db->upsertCalendarEvents(cal.accountId, cal.id, {ev}, false);
    refreshOccurrences();
    emit inviteUpdated();
    if (!isOffscreenRun())
        checkRemindersNow();

    if (m_demoMode) {
        if (cb)
            cb(true, ev, {});
        return;
    }

    if (movedCalendar && !previousRemoteId.isEmpty()) {
        const CalendarRecord oldCal = m_db->calendar(previousCalendarId);
        if (auto *oldProv = m_calendarProviders.value(oldCal.accountId)) {
            CalendarEventRecord oldStub;
            oldStub.id = id;
            oldStub.calendarId = previousCalendarId;
            oldStub.remoteId = previousRemoteId;
            oldStub.etag = previousEtag;
            oldProv->deleteEvent(oldCal, oldStub, [](bool, const QString &, bool) {});
        }
    }
    if (auto *prov = m_calendarProviders.value(cal.accountId)) {
        QPointer<Phase2Manager> self(this);
        prov->upsertEvent(
            cal, ev,
            [this, self, cal, prov, cb = std::move(cb)](bool ok, const CalendarEventRecord &saved,
                                                        const QString &err, bool authErr) mutable {
                if (!self) {
                    if (cb)
                        cb(false, {}, QStringLiteral("Manager destroyed."));
                    return;
                }
                if (ok) {
                    m_db->upsertCalendarEvents(cal.accountId, cal.id, {saved}, false);
                    refreshOccurrences();
                    emit inviteUpdated();
                    if (cb)
                        cb(true, saved, {});
                } else {
                    if (!err.isEmpty())
                        emit errorBannerRequested(cal.accountId, err,
                                                  authErr && prov->providerType() == "google_calendar");
                    if (cb)
                        cb(false, {}, err.isEmpty() ? QStringLiteral("Failed to sync event.") : err);
                }
            });
    } else if (cb) {
        cb(true, ev, {});
    }
}

void Phase2Manager::deleteEventDirect(const QString &eventId,
                                      std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db || eventId.trimmed().isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Invalid event_id."));
        return;
    }
    const CalendarEventRecord ev = m_db->calendarEvent(eventId.trimmed());
    if (ev.id.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Calendar event not found."));
        return;
    }
    const CalendarRecord cal = m_db->calendar(ev.calendarId);
    if (cal.readOnly) {
        if (cb)
            cb(false, QStringLiteral("Calendar is read-only."));
        return;
    }

    m_db->deleteCalendarEvent(ev.id);
    refreshOccurrences();
    emit inviteUpdated();

    if (m_demoMode || ev.remoteId.isEmpty()) {
        if (cb)
            cb(true, {});
        return;
    }
    if (auto *prov = m_calendarProviders.value(cal.accountId)) {
        QPointer<Phase2Manager> self(this);
        prov->deleteEvent(
            cal, ev,
            [this, self, cal, prov, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
                if (!self) {
                    if (cb)
                        cb(false, QStringLiteral("Manager destroyed."));
                    return;
                }
                if (ok) {
                    if (cb)
                        cb(true, {});
                } else {
                    if (!err.isEmpty())
                        emit errorBannerRequested(cal.accountId, err,
                                                  authErr && prov->providerType() == "google_calendar");
                    syncCalendarsInternal(cal.accountId, false);
                    if (cb)
                        cb(false, err.isEmpty() ? QStringLiteral("Failed to delete remote event.") : err);
                }
            });
    } else if (cb) {
        cb(true, {});
    }
}

void Phase2Manager::upsertContactDirect(const QVariantMap &fields,
                                        std::function<void(bool ok, const ContactRecord &contact, const QString &error)> cb) {
    if (!m_db) {
        if (cb)
            cb(false, {}, QStringLiteral("Database unavailable."));
        return;
    }
    const QString id = fields.value("id").toString().trimmed();
    ContactRecord c;
    const bool isExisting = !id.isEmpty();
    if (isExisting) {
        c = m_db->contact(id);
        if (c.id.isEmpty()) {
            if (cb)
                cb(false, {}, QStringLiteral("Contact not found."));
            return;
        }
    }

    const QString targetBookId = fields.value("addressBookId").toString().trimmed();
    AddressBookRecord book = targetBookId.isEmpty()
                                 ? (isExisting ? m_db->addressBook(c.addressBookId) : pickWritableAddressBook({}))
                                 : m_db->addressBook(targetBookId);
    if (book.id.isEmpty())
        book = pickWritableAddressBook({});
    if (book.id.isEmpty()) {
        if (cb)
            cb(false, {}, QStringLiteral("No address book available."));
        return;
    }
    if (book.readOnly) {
        if (cb)
            cb(false, {}, QStringLiteral("Address book is read-only."));
        return;
    }

    const QString oldPrimaryEmail = c.primaryEmail();
    QString oldSecondaryEmail;
    for (const auto &f : c.emails) {
        const QString val = f.value.trimmed();
        if (!val.isEmpty() && val.compare(oldPrimaryEmail, Qt::CaseInsensitive) != 0) {
            oldSecondaryEmail = val;
            break;
        }
    }
    const QString oldPrimaryPhone = c.primaryPhone();

    c.accountId = book.accountId;
    c.addressBookId = book.id;
    if (fields.contains("displayName") || !isExisting)
        c.displayName = fields.value("displayName").toString().trimmed();
    if (fields.contains("givenName") || !isExisting)
        c.givenName = fields.value("givenName").toString().trimmed();
    if (fields.contains("familyName") || !isExisting)
        c.familyName = fields.value("familyName").toString().trimmed();
    if (fields.contains("organization") || !isExisting)
        c.organization = fields.value("organization").toString().trimmed();
    if (fields.contains("title") || !isExisting)
        c.title = fields.value("title").toString().trimmed();
    if (fields.contains("birthday") || !isExisting)
        c.birthday = fields.value("birthday").toString().trimmed();
    if (fields.contains("notes") || !isExisting)
        c.notes = fields.value("notes").toString();

    if (fields.contains("email") || fields.contains("secondaryEmail")) {
        const QString newEmail = fields.contains("email") ? fields.value("email").toString().trimmed() : oldPrimaryEmail;
        const QString newSecEmail = fields.contains("secondaryEmail") ? fields.value("secondaryEmail").toString().trimmed() : oldSecondaryEmail;
        QList<ContactField> nextEmails;
        if (!newEmail.isEmpty())
            nextEmails << ContactField{QStringLiteral("work"), newEmail, true};
        if (!newSecEmail.isEmpty() && newSecEmail.compare(newEmail, Qt::CaseInsensitive) != 0)
            nextEmails << ContactField{QStringLiteral("home"), newSecEmail, nextEmails.isEmpty()};
        for (const auto &f : c.emails) {
            const QString val = f.value.trimmed();
            if (val.isEmpty())
                continue;
            if (val.compare(oldPrimaryEmail, Qt::CaseInsensitive) == 0
                || val.compare(oldSecondaryEmail, Qt::CaseInsensitive) == 0
                || val.compare(newEmail, Qt::CaseInsensitive) == 0
                || val.compare(newSecEmail, Qt::CaseInsensitive) == 0) {
                continue;
            }
            ContactField extra = f;
            extra.isPrimary = false;
            nextEmails << extra;
        }
        c.emails = nextEmails;
    }

    if (fields.contains("phone")) {
        const QString newPhone = fields.value("phone").toString().trimmed();
        QList<ContactField> nextPhones;
        if (!newPhone.isEmpty())
            nextPhones << ContactField{QStringLiteral("mobile"), newPhone, true};
        for (const auto &f : c.phones) {
            const QString val = f.value.trimmed();
            if (val.isEmpty())
                continue;
            if (val.compare(oldPrimaryPhone, Qt::CaseInsensitive) == 0
                || val.compare(newPhone, Qt::CaseInsensitive) == 0) {
                continue;
            }
            ContactField extra = f;
            extra.isPrimary = false;
            nextPhones << extra;
        }
        c.phones = nextPhones;
    }

    if (c.uid.trimmed().isEmpty())
        c.uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (c.id.trimmed().isEmpty())
        c.id = QString("%1::c::%2").arg(book.id, c.uid);
    c.updatedAt = QDateTime::currentMSecsSinceEpoch();
    c.rawVcard = QString::fromUtf8(VCardCodec::serializeVcard(c));

    m_db->upsertContacts(book.accountId, book.id, {c}, false);
    refreshAddressBooks();
    refreshContacts();
    emit contactsChanged();

    if (m_demoMode) {
        if (cb)
            cb(true, c, {});
        return;
    }
    if (auto *prov = m_contactsProviders.value(book.accountId)) {
        QPointer<Phase2Manager> self(this);
        prov->upsertContact(
            book, c,
            [this, self, book, prov, cb = std::move(cb)](bool ok, const ContactRecord &saved,
                                                         const QString &err, bool authErr) mutable {
                if (!self) {
                    if (cb)
                        cb(false, {}, QStringLiteral("Manager destroyed."));
                    return;
                }
                if (ok) {
                    m_db->upsertContacts(book.accountId, book.id, {saved}, false);
                    refreshAddressBooks();
                    refreshContacts();
                    emit contactsChanged();
                    if (cb)
                        cb(true, saved, {});
                } else {
                    if (!err.isEmpty())
                        emit errorBannerRequested(book.accountId, err,
                                                  authErr && prov->providerType() == "google_contacts");
                    if (cb)
                        cb(false, {}, err.isEmpty() ? QStringLiteral("Failed to sync contact.") : err);
                }
            });
    } else if (cb) {
        cb(true, c, {});
    }
}

void Phase2Manager::deleteContactDirect(const QString &contactId,
                                        std::function<void(bool ok, const QString &error)> cb) {
    if (!m_db || contactId.trimmed().isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Invalid contact_id."));
        return;
    }
    const ContactRecord c = m_db->contact(contactId.trimmed());
    if (c.id.isEmpty()) {
        if (cb)
            cb(false, QStringLiteral("Contact not found."));
        return;
    }
    const AddressBookRecord book = m_db->addressBook(c.addressBookId);
    if (book.readOnly) {
        if (cb)
            cb(false, QStringLiteral("Address book is read-only."));
        return;
    }

    m_db->deleteContact(c.id);
    if (m_selectedContactId == c.id)
        m_selectedContactId.clear();
    refreshAddressBooks();
    refreshContacts();
    emit contactsChanged();

    if (m_demoMode || c.remoteId.isEmpty()) {
        if (cb)
            cb(true, {});
        return;
    }
    if (auto *prov = m_contactsProviders.value(book.accountId)) {
        QPointer<Phase2Manager> self(this);
        prov->deleteContact(
            book, c,
            [this, self, book, prov, cb = std::move(cb)](bool ok, const QString &err, bool authErr) mutable {
                if (!self) {
                    if (cb)
                        cb(false, QStringLiteral("Manager destroyed."));
                    return;
                }
                if (ok) {
                    if (cb)
                        cb(true, {});
                } else {
                    if (!err.isEmpty())
                        emit errorBannerRequested(book.accountId, err,
                                                  authErr && prov->providerType() == "google_contacts");
                    syncContactsInternal(book.accountId, false);
                    if (cb)
                        cb(false, err.isEmpty() ? QStringLiteral("Failed to delete remote contact.") : err);
                }
            });
    } else if (cb) {
        cb(true, {});
    }
}

void Phase2Manager::openInviteInCalendar(const QString &messageId) {
    if (!m_db || messageId.isEmpty())
        return;

    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty())
        return;

    const ResolvedInvite details = resolveMessageInvite(msg, m_db);
    if (!details.found)
        return;

    CalendarEventRecord ev = details.dbEvent;
    if (ev.id.isEmpty()) {
        const CalendarRecord targetCal = pickWritableCalendar(msg.accountId);
        if (targetCal.id.isEmpty()) {
            emit switchModuleRequested(1);
            return;
        }
        ev = details.parsedEvent;
        ev.accountId = targetCal.accountId;
        ev.calendarId = targetCal.id;
        if (ev.uid.trimmed().isEmpty())
            ev.uid = details.uid.isEmpty() ? (QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien") : details.uid;
        ev.id = QString("%1::ev::%2").arg(targetCal.id, ev.uid);
        if (ev.title.isEmpty())
            ev.title = details.invite.title.isEmpty() ? msg.subject : details.invite.title;
        if (ev.startMs == 0)
            ev.startMs = details.invite.startMs;
        if (ev.endMs == 0)
            ev.endMs = details.invite.endMs;
        ev.allDay = details.invite.allDay;
        if (ev.rsvpStatus.isEmpty())
            ev.rsvpStatus = QStringLiteral("NEEDS-ACTION");
        ev.rawIcs = QString::fromUtf8(IcalCodec::serializeEvent(ev));

        m_db->upsertCalendarEvents(targetCal.accountId, targetCal.id, {ev}, false);
        emit inviteUpdated();

        if (!m_demoMode && !targetCal.readOnly) {
            if (auto *calProv = m_calendarProviders.value(targetCal.accountId)) {
                QPointer<Phase2Manager> self(this);
                calProv->upsertEvent(targetCal, ev, [this, self, targetCal](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                    if (self && ok) {
                        m_db->upsertCalendarEvents(targetCal.accountId, targetCal.id, {saved}, false);
                        refreshOccurrences();
                        emit inviteUpdated();
                    }
                });
            }
        }
    }

    const CalendarRecord cal = m_db->calendar(ev.calendarId);
    if (!cal.id.isEmpty() && !cal.visible) {
        m_db->setCalendarVisible(cal.id, true);
        refreshCalendars();
    }

    if (ev.startMs > 0) {
        const QString iso = QDateTime::fromMSecsSinceEpoch(ev.startMs).date().toString("yyyy-MM-dd");
        setCalendarAnchorDate(iso);
    } else {
        refreshOccurrences();
    }
    emit switchModuleRequested(1);
}

void Phase2Manager::setKeepInTray(bool enabled) {
    if (m_keepInTray == enabled)
        return;
    m_keepInTray = enabled;
    if (m_db)
        m_db->setSetting("keep_in_tray", enabled ? "1" : "0");
    emit settingsChanged();
}

void Phase2Manager::setEventRemindersEnabled(bool enabled) {
    if (m_eventRemindersEnabled == enabled)
        return;
    m_eventRemindersEnabled = enabled;
    if (m_db)
        m_db->setSetting("event_reminders_enabled", enabled ? "1" : "0");
    emit settingsChanged();
    if (enabled && !m_demoMode && !isOffscreenRun())
        checkRemindersNow();
}

void Phase2Manager::syncTrayUnreadCount() {
    if (!m_db)
        return;
    m_trayService.setUnreadCount(m_db->unifiedUnreadCount("inbox"));
}

void Phase2Manager::checkRemindersNow() {
    if (!m_eventRemindersEnabled || !m_db || m_demoMode || isOffscreenRun())
        return;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 windowStartMs = nowMs - 60000LL;
    const qint64 windowEndMs = nowMs + 7LL * 24LL * 3600LL * 1000LL;

    const QList<EventOccurrence> occs = expandRangeOccurrences(windowStartMs, windowEndMs);
    if (occs.isEmpty())
        return;

    if (m_firedReminders.size() > 500)
        m_firedReminders.clear();

    for (const EventOccurrence &occ : occs) {
        if (occ.reminderMinutes < 0)
            continue;
        if (occ.rsvpStatus.compare("DECLINED", Qt::CaseInsensitive) == 0)
            continue;

        const qint64 remindAtMs = occ.startMs - static_cast<qint64>(occ.reminderMinutes) * 60000LL;
        if (nowMs < remindAtMs || nowMs > occ.startMs + 60000LL)
            continue;

        const QString key = occ.occurrenceId + "::" + QString::number(occ.reminderMinutes);
        if (m_firedReminders.contains(key))
            continue;
        m_firedReminders.insert(key);

        const QString title = occ.title.trimmed().isEmpty() ? QStringLiteral("Calendar reminder") : occ.title.trimmed();
        const QDateTime startDt = QDateTime::fromMSecsSinceEpoch(occ.startMs);
        QString body;
        if (occ.allDay) {
            body = startDt.toString("ddd, MMM d");
        } else {
            const int minsLeft = qMax(0, static_cast<int>((occ.startMs - nowMs + 30000LL) / 60000LL));
            const QString when = startDt.toString("HH:mm");
            body = (minsLeft == 0)
                       ? QString("Starting now (%1)").arg(when)
                       : QString("In %1 min (%2)").arg(minsLeft).arg(when);
        }
        if (!occ.location.trimmed().isEmpty())
            body += QStringLiteral(" \u2022 ") + occ.location.trimmed();

        DesktopIntegration::notifyReminder(title, body);
    }
}
