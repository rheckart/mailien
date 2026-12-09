#include "smtp_client.h"

#include <QSslSocket>

namespace {

bool readSmtpReply(QSslSocket &sock, int *codeOut, QString *textOut) {
    QByteArray buf;
    while (true) {
        if (!sock.canReadLine()) {
            if (!sock.waitForReadyRead(15000)) {
                *textOut = sock.errorString();
                return false;
            }
        }
        while (sock.canReadLine()) {
            const QByteArray line = sock.readLine();
            buf += line;
            if (line.size() >= 4 && line[3] == ' ') {
                *codeOut = line.left(3).toInt();
                *textOut = QString::fromUtf8(buf).trimmed();
                return true;
            }
        }
    }
}

bool writeSmtpCmd(QSslSocket &sock, const QByteArray &cmd, int expectedPrefix,
                  int *codeOut, QString *textOut) {
    if (sock.write(cmd) != cmd.size() || !sock.waitForBytesWritten(15000)) {
        *textOut = sock.errorString();
        return false;
    }
    if (!readSmtpReply(sock, codeOut, textOut))
        return false;
    return (*codeOut / 100) == expectedPrefix;
}

QByteArray dotStuffMime(const QByteArray &raw) {
    QByteArray norm = raw;
    norm.replace("\r\n", "\n");
    norm.replace('\n', "\r\n");
    QByteArray out;
    out.reserve(norm.size() + 64);
    const QList<QByteArray> lines = norm.split('\n');
    for (int i = 0; i < lines.size(); ++i) {
        QByteArray line = lines[i];
        if (line.endsWith('\r'))
            line.chop(1);
        if (line.startsWith('.'))
            out += '.';
        out += line;
        if (i + 1 < lines.size())
            out += "\r\n";
    }
    if (!out.endsWith("\r\n"))
        out += "\r\n";
    out += ".\r\n";
    return out;
}

} // namespace

bool SmtpClient::send(const QString &host, quint16 port, Security security,
                      const QString &username, const QString &password,
                      const QString &fromAddr, const QStringList &rcptAddrs,
                      const QByteArray &rawMime, QString *errorOut, bool *authErrorOut) {
    if (authErrorOut)
        *authErrorOut = false;

    QSslSocket sock;
    if (security == Security::ImplicitTls) {
        sock.connectToHostEncrypted(host, port);
        if (!sock.waitForEncrypted(15000)) {
            if (errorOut)
                *errorOut = sock.errorString();
            return false;
        }
    } else {
        sock.connectToHost(host, port);
        if (!sock.waitForConnected(15000)) {
            if (errorOut)
                *errorOut = sock.errorString();
            return false;
        }
    }

    int code = 0;
    QString text;
    if (!readSmtpReply(sock, &code, &text) || (code / 100) != 2) {
        if (errorOut)
            *errorOut = text;
        return false;
    }

    if (!writeSmtpCmd(sock, "EHLO mailien.local\r\n", 2, &code, &text)) {
        if (errorOut)
            *errorOut = text;
        return false;
    }

    if (security == Security::StartTls) {
        if (!writeSmtpCmd(sock, "STARTTLS\r\n", 2, &code, &text)) {
            if (errorOut)
                *errorOut = text;
            return false;
        }
        sock.startClientEncryption();
        if (!sock.waitForEncrypted(15000)) {
            if (errorOut)
                *errorOut = sock.errorString();
            return false;
        }
        if (!writeSmtpCmd(sock, "EHLO mailien.local\r\n", 2, &code, &text)) {
            if (errorOut)
                *errorOut = text;
            return false;
        }
    }

    // AUTH PLAIN
    QByteArray plainToken;
    plainToken.append('\0');
    plainToken.append(username.toUtf8());
    plainToken.append('\0');
    plainToken.append(password.toUtf8());
    if (!writeSmtpCmd(sock, "AUTH PLAIN " + plainToken.toBase64() + "\r\n", 2, &code, &text)) {
        // Fallback to AUTH LOGIN
        if (!writeSmtpCmd(sock, "AUTH LOGIN\r\n", 3, &code, &text)
            || !writeSmtpCmd(sock, username.toUtf8().toBase64() + "\r\n", 3, &code, &text)
            || !writeSmtpCmd(sock, password.toUtf8().toBase64() + "\r\n", 2, &code, &text)) {
            if (authErrorOut)
                *authErrorOut = (code == 535 || code == 534);
            if (errorOut)
                *errorOut = text;
            return false;
        }
    }

    if (!writeSmtpCmd(sock, "MAIL FROM:<" + fromAddr.toUtf8() + ">\r\n", 2, &code, &text)) {
        if (errorOut)
            *errorOut = text;
        return false;
    }
    for (const QString &rcpt : rcptAddrs) {
        if (rcpt.trimmed().isEmpty())
            continue;
        if (!writeSmtpCmd(sock, "RCPT TO:<" + rcpt.trimmed().toUtf8() + ">\r\n", 2, &code, &text)) {
            if (errorOut)
                *errorOut = text;
            return false;
        }
    }

    if (!writeSmtpCmd(sock, "DATA\r\n", 3, &code, &text)) {
        if (errorOut)
            *errorOut = text;
        return false;
    }

    const QByteArray stuffed = dotStuffMime(rawMime);
    if (!writeSmtpCmd(sock, stuffed, 2, &code, &text)) {
        if (errorOut)
            *errorOut = text;
        return false;
    }

    sock.write("QUIT\r\n");
    sock.waitForBytesWritten(500);
    sock.disconnectFromHost();
    return true;
}
