#include "phase2_models.h"

#include <QDateTime>
#include <QStringList>

namespace {

QString formatAttendeesText(const QList<EventAttendee> &attendees) {
    QStringList parts;
    for (const auto &a : attendees) {
        const QString name = a.name.trimmed();
        const QString email = a.email.trimmed();
        if (!name.isEmpty() && !email.isEmpty())
            parts << QString("%1 <%2>").arg(name, email);
        else if (!email.isEmpty())
            parts << email;
        else if (!name.isEmpty())
            parts << name;
    }
    return parts.join(", ");
}

QString effectiveContactDisplayName(const ContactRecord &c) {
    const QString disp = c.displayName.trimmed();
    if (!disp.isEmpty())
        return disp;
    return (c.givenName.trimmed() + " " + c.familyName.trimmed()).trimmed();
}

} // namespace

// CalendarsModel
int CalendarsModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_items.size();
}

QVariant CalendarsModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return {};
    const auto &item = m_items.at(index.row());
    switch (role) {
    case CalendarIdRole: return item.calendar.id;
    case AccountIdRole: return item.calendar.accountId;
    case AccountEmailRole: return item.accountEmail;
    case NameRole: return item.calendar.name;
    case ColorRole: return item.calendar.color;
    case VisibleRole: return item.calendar.visible;
    case ReadOnlyRole: return item.calendar.readOnly;
    default: return {};
    }
}

QHash<int, QByteArray> CalendarsModel::roleNames() const {
    return {
        {CalendarIdRole, "calendarId"},
        {AccountIdRole, "accountId"},
        {AccountEmailRole, "accountEmail"},
        {NameRole, "name"},
        {ColorRole, "color"},
        {VisibleRole, "visible"},
        {ReadOnlyRole, "readOnly"},
    };
}

void CalendarsModel::setItems(const QList<CalendarItem> &items) {
    beginResetModel();
    m_items = items;
    endResetModel();
}

// CalendarOccurrencesModel
int CalendarOccurrencesModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_occurrences.size();
}

QVariant CalendarOccurrencesModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_occurrences.size())
        return {};
    const auto &o = m_occurrences.at(index.row());
    switch (role) {
    case OccurrenceIdRole: return o.occurrenceId;
    case EventIdRole: return o.eventId;
    case CalendarIdRole: return o.calendarId;
    case CalendarColorRole: return o.calendarColor;
    case TitleRole: return o.title;
    case LocationRole: return o.location;
    case DescriptionRole: return o.description;
    case StartMsRole: return QVariant::fromValue(o.startMs);
    case EndMsRole: return QVariant::fromValue(o.endMs);
    case DateIsoRole:
        return QDateTime::fromMSecsSinceEpoch(o.startMs).date().toString("yyyy-MM-dd");
    case StartTimeTextRole:
        return o.allDay ? QString("All Day") : QDateTime::fromMSecsSinceEpoch(o.startMs).toString("HH:mm");
    case EndTimeTextRole:
        return o.allDay ? QString() : QDateTime::fromMSecsSinceEpoch(o.endMs).toString("HH:mm");
    case AllDayRole: return o.allDay;
    case IsRecurringRole: return o.isRecurring;
    case RruleRole: return o.rrule;
    case ReminderMinutesRole: return o.reminderMinutes;
    case RsvpStatusRole: return o.rsvpStatus;
    case AttendeesTextRole: return formatAttendeesText(o.attendees);
    case ReadOnlyRole: return o.readOnly;
    default: return {};
    }
}

QHash<int, QByteArray> CalendarOccurrencesModel::roleNames() const {
    return {
        {OccurrenceIdRole, "occurrenceId"},
        {EventIdRole, "eventId"},
        {CalendarIdRole, "calendarId"},
        {CalendarColorRole, "calendarColor"},
        {TitleRole, "title"},
        {LocationRole, "location"},
        {DescriptionRole, "description"},
        {StartMsRole, "startMs"},
        {EndMsRole, "endMs"},
        {DateIsoRole, "dateIso"},
        {StartTimeTextRole, "startTimeText"},
        {EndTimeTextRole, "endTimeText"},
        {AllDayRole, "allDay"},
        {IsRecurringRole, "isRecurring"},
        {RruleRole, "rrule"},
        {ReminderMinutesRole, "reminderMinutes"},
        {RsvpStatusRole, "rsvpStatus"},
        {AttendeesTextRole, "attendeesText"},
        {ReadOnlyRole, "readOnly"},
    };
}

void CalendarOccurrencesModel::setOccurrences(const QList<EventOccurrence> &occurrences) {
    beginResetModel();
    m_occurrences = occurrences;
    endResetModel();
}

// AddressBooksModel
int AddressBooksModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_items.size();
}

QVariant AddressBooksModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return {};
    const auto &item = m_items.at(index.row());
    switch (role) {
    case BookIdRole: return item.book.id;
    case AccountIdRole: return item.book.accountId;
    case AccountEmailRole: return item.accountEmail;
    case NameRole: return item.book.name;
    case ContactCountRole: return item.contactCount;
    case ReadOnlyRole: return item.book.readOnly;
    default: return {};
    }
}

QHash<int, QByteArray> AddressBooksModel::roleNames() const {
    return {
        {BookIdRole, "bookId"},
        {AccountIdRole, "accountId"},
        {AccountEmailRole, "accountEmail"},
        {NameRole, "name"},
        {ContactCountRole, "contactCount"},
        {ReadOnlyRole, "readOnly"},
    };
}

void AddressBooksModel::setItems(const QList<AddressBookItem> &items) {
    beginResetModel();
    m_items = items;
    endResetModel();
}

// ContactsModel
int ContactsModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_contacts.size();
}

QVariant ContactsModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_contacts.size())
        return {};
    const auto &c = m_contacts.at(index.row());
    switch (role) {
    case ContactIdRole: return c.id;
    case AddressBookIdRole: return c.addressBookId;
    case DisplayNameRole: return effectiveContactDisplayName(c);
    case PrimaryEmailRole: return c.primaryEmail();
    case PrimaryPhoneRole: return c.primaryPhone();
    case OrganizationRole: return c.organization;
    case TitleRole: return c.title;
    case InitialsRole: return c.initials();
    case PhotoDataUriRole: return c.photoDataUri;
    default: return {};
    }
}

QHash<int, QByteArray> ContactsModel::roleNames() const {
    return {
        {ContactIdRole, "contactId"},
        {AddressBookIdRole, "addressBookId"},
        {DisplayNameRole, "displayName"},
        {PrimaryEmailRole, "primaryEmail"},
        {PrimaryPhoneRole, "primaryPhone"},
        {OrganizationRole, "organization"},
        {TitleRole, "title"},
        {InitialsRole, "initials"},
        {PhotoDataUriRole, "photoDataUri"},
    };
}

void ContactsModel::setContacts(const QList<ContactRecord> &contacts) {
    beginResetModel();
    m_contacts = contacts;
    endResetModel();
}
