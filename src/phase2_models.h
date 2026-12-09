#pragma once

#include "calendar_types.h"
#include "contact_types.h"

#include <QAbstractListModel>
#include <QList>
#include <QString>

struct CalendarItem {
    CalendarRecord calendar;
    QString accountEmail;
};

class CalendarsModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        CalendarIdRole = Qt::UserRole + 1,
        AccountIdRole,
        AccountEmailRole,
        NameRole,
        ColorRole,
        VisibleRole,
        ReadOnlyRole,
    };
    explicit CalendarsModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setItems(const QList<CalendarItem> &items);
    const QList<CalendarItem> &items() const { return m_items; }

private:
    QList<CalendarItem> m_items;
};

class CalendarOccurrencesModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        OccurrenceIdRole = Qt::UserRole + 1,
        EventIdRole,
        CalendarIdRole,
        CalendarColorRole,
        TitleRole,
        LocationRole,
        DescriptionRole,
        StartMsRole,
        EndMsRole,
        DateIsoRole,
        StartTimeTextRole,
        EndTimeTextRole,
        AllDayRole,
        IsRecurringRole,
        RruleRole,
        ReminderMinutesRole,
        RsvpStatusRole,
        AttendeesTextRole,
        ReadOnlyRole,
    };
    explicit CalendarOccurrencesModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setOccurrences(const QList<EventOccurrence> &occurrences);
    const QList<EventOccurrence> &occurrences() const { return m_occurrences; }

private:
    QList<EventOccurrence> m_occurrences;
};

struct AddressBookItem {
    AddressBookRecord book;
    QString accountEmail;
    int contactCount = 0;
};

class AddressBooksModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        BookIdRole = Qt::UserRole + 1,
        AccountIdRole,
        AccountEmailRole,
        NameRole,
        ContactCountRole,
        ReadOnlyRole,
    };
    explicit AddressBooksModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setItems(const QList<AddressBookItem> &items);
    const QList<AddressBookItem> &items() const { return m_items; }

private:
    QList<AddressBookItem> m_items;
};

class ContactsModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        ContactIdRole = Qt::UserRole + 1,
        AddressBookIdRole,
        DisplayNameRole,
        PrimaryEmailRole,
        PrimaryPhoneRole,
        OrganizationRole,
        TitleRole,
        InitialsRole,
        PhotoDataUriRole,
    };
    explicit ContactsModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setContacts(const QList<ContactRecord> &contacts);
    const QList<ContactRecord> &contacts() const { return m_contacts; }

private:
    QList<ContactRecord> m_contacts;
};
