#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

class SmtpClient {
public:
    enum class Security { ImplicitTls, StartTls, Plain };

    static bool send(const QString &host, quint16 port, Security security,
                     const QString &username, const QString &password,
                     const QString &fromAddr, const QStringList &rcptAddrs,
                     const QByteArray &rawMime, QString *errorOut = nullptr,
                     bool *authErrorOut = nullptr);
};
