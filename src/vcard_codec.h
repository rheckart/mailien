#pragma once

#include "contact_types.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

class VCardCodec {
public:
    static QList<ContactRecord> parseVcards(const QByteArray &data);
    static ContactRecord parseVcard(const QByteArray &data);
    static QByteArray serializeVcard(const ContactRecord &contact);

    static QString unfoldLines(const QString &raw);
    static QByteArray foldLine(const QByteArray &line, int maxOctets = 75);
    static QString unescapeValue(const QString &value);
    static QString escapeValue(const QString &value);
    static QStringList splitEscaped(const QString &value, QChar sep);
};
