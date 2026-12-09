#pragma once

#include "contact_types.h"

#include <QList>
#include <QObject>
#include <QString>
#include <functional>

class ContactsProvider : public QObject {
    Q_OBJECT
public:
    explicit ContactsProvider(QObject *parent = nullptr) : QObject(parent) {}
    ~ContactsProvider() override = default;

    virtual QString accountId() const = 0;
    virtual QString providerType() const = 0;

    virtual void syncAddressBooks(
        std::function<void(bool ok, const QList<AddressBookRecord> &books,
                           const QString &error, bool authError)> cb) = 0;
    virtual void syncContacts(
        const AddressBookRecord &book,
        std::function<void(bool ok, const QList<ContactRecord> &contacts,
                           const QString &error, bool authError)> cb) = 0;
    virtual void upsertContact(
        const AddressBookRecord &book, const ContactRecord &contact,
        std::function<void(bool ok, const ContactRecord &saved,
                           const QString &error, bool authError)> cb) = 0;
    virtual void deleteContact(
        const AddressBookRecord &book, const ContactRecord &contact,
        std::function<void(bool ok, const QString &error, bool authError)> cb) = 0;
};
