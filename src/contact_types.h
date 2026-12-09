#pragma once

#include <QList>
#include <QRegularExpression>
#include <QString>
#include <QtGlobal>

struct ContactField {
    QString label;
    QString value;
    bool isPrimary = false;
};

struct AddressBookRecord {
    QString id;
    QString accountId;
    QString remoteId;
    QString name;
    QString ctag;
    bool readOnly = false;
    bool isDefault = false;
};

struct ContactRecord {
    QString id;
    QString accountId;
    QString addressBookId;
    QString remoteId;
    QString etag;
    QString uid;
    QString displayName;
    QString givenName;
    QString familyName;
    QList<ContactField> emails;
    QList<ContactField> phones;
    QString organization;
    QString title;
    QString birthday;
    QString notes;
    QString photoDataUri;
    QString rawVcard;
    qint64 updatedAt = 0;

    QString primaryEmail() const {
        QString fallback;
        for (const auto &f : emails) {
            const QString val = f.value.trimmed();
            if (val.isEmpty())
                continue;
            if (f.isPrimary)
                return val;
            if (fallback.isEmpty())
                fallback = val;
        }
        return fallback;
    }

    QString primaryPhone() const {
        QString fallback;
        for (const auto &f : phones) {
            const QString val = f.value.trimmed();
            if (val.isEmpty())
                continue;
            if (f.isPrimary)
                return val;
            if (fallback.isEmpty())
                fallback = val;
        }
        return fallback;
    }

    QString initials() const {
        const QString g = givenName.trimmed();
        const QString f = familyName.trimmed();
        if (!g.isEmpty() && !f.isEmpty())
            return (QString(g.at(0)) + QString(f.at(0))).toUpper();

        QString src = displayName.trimmed();
        if (src.isEmpty())
            src = organization.trimmed();
        if (src.isEmpty())
            src = primaryEmail().section('@', 0, 0).trimmed();
        if (src.isEmpty())
            return "?";

        static const QRegularExpression wsRe("\\s+");
        const QStringList parts = src.split(wsRe, Qt::SkipEmptyParts);
        if (parts.size() >= 2)
            return (QString(parts.first().at(0)) + QString(parts.last().at(0))).toUpper();
        return QString(parts.first().at(0)).toUpper();
    }
};
