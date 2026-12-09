#include "imap_client.h"

#include <QDateTime>
#include <QRegularExpression>
#include <algorithm>

namespace {

const QByteArray kMutf7Chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+,";

QByteArray encodeMutf7Base64(const QList<quint16> &utf16Units) {
    QByteArray raw;
    raw.reserve(utf16Units.size() * 2);
    for (quint16 u : utf16Units) {
        raw.append(static_cast<char>((u >> 8) & 0xFF));
        raw.append(static_cast<char>(u & 0xFF));
    }
    QByteArray b64 = raw.toBase64(QByteArray::Base64Encoding | QByteArray::OmitTrailingEquals);
    b64.replace('/', ',');
    return b64;
}

QString decodeMutf7Base64(QByteArray b64) {
    b64.replace(',', '/');
    const QByteArray raw = QByteArray::fromBase64(b64);
    QString out;
    for (int i = 0; i + 1 < raw.size(); i += 2) {
        const ushort unit = (static_cast<unsigned char>(raw[i]) << 8) | static_cast<unsigned char>(raw[i + 1]);
        out += QChar(unit);
    }
    return out;
}

} // namespace

ImapClient::~ImapClient() {
    disconnect();
}

void ImapClient::disconnect() {
    if (m_sock) {
        if (m_sock->state() == QAbstractSocket::ConnectedState) {
            m_sock->write("ZZZ LOGOUT\r\n");
            m_sock->waitForBytesWritten(500);
            m_sock->disconnectFromHost();
        }
        delete m_sock;
        m_sock = nullptr;
    }
    m_readBuf.clear();
    m_capabilities.clear();
}

bool ImapClient::isConnected() const {
    return m_sock && m_sock->state() == QAbstractSocket::ConnectedState;
}

bool ImapClient::hasCapability(const QString &cap) const {
    for (const QString &c : m_capabilities) {
        if (c.compare(cap, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

QString ImapClient::encodeMutf7(const QString &input) {
    QString out;
    QList<quint16> run;
    auto flush = [&] {
        if (!run.isEmpty()) {
            out += '&';
            out += QString::fromLatin1(encodeMutf7Base64(run));
            out += '-';
            run.clear();
        }
    };
    for (QChar qc : input) {
        const quint16 ch = qc.unicode();
        if (ch >= 0x20 && ch <= 0x7E) {
            flush();
            if (ch == '&')
                out += "&-";
            else
                out += QChar(ch);
        } else {
            run << ch;
        }
    }
    flush();
    return out;
}

QString ImapClient::decodeMutf7(const QString &input) {
    QString out;
    for (int i = 0; i < input.size(); ++i) {
        if (input[i] != '&') {
            out += input[i];
            continue;
        }
        const int dash = input.indexOf('-', i + 1);
        if (dash < 0) {
            out += input.mid(i);
            break;
        }
        if (dash == i + 1) {
            out += '&';
        } else {
            out += decodeMutf7Base64(input.mid(i + 1, dash - i - 1).toLatin1());
        }
        i = dash;
    }
    return out;
}

QString ImapClient::quoteImapString(const QString &raw) {
    QString escaped = raw;
    escaped.replace('\\', "\\\\").replace('"', "\\\"");
    return '"' + escaped + '"';
}

QStringList ImapClient::parseQuotedList(const QByteArray &slice) {
    QStringList out;
    int i = 0;
    const int n = slice.size();
    while (i < n) {
        while (i < n && (slice[i] == ' ' || slice[i] == '\t'))
            ++i;
        if (i >= n)
            break;
        if (slice[i] == '"') {
            ++i;
            QByteArray val;
            while (i < n && slice[i] != '"') {
                if (slice[i] == '\\' && i + 1 < n)
                    ++i;
                val.append(slice[i++]);
            }
            if (i < n && slice[i] == '"')
                ++i;
            out << decodeMutf7(QString::fromLatin1(val));
        } else {
            QByteArray val;
            while (i < n && slice[i] != ' ' && slice[i] != ')')
                val.append(slice[i++]);
            if (!val.isEmpty())
                out << decodeMutf7(QString::fromLatin1(val));
        }
    }
    return out;
}

bool ImapClient::readLineWithTimeout(QByteArray *lineOut, int timeoutMs) {
    while (true) {
        const int nl = m_readBuf.indexOf('\n');
        if (nl >= 0) {
            *lineOut = m_readBuf.left(nl + 1);
            m_readBuf.remove(0, nl + 1);
            return true;
        }
        if (!m_sock || !m_sock->waitForReadyRead(timeoutMs))
            return false;
        m_readBuf += m_sock->readAll();
    }
}

bool ImapClient::readExactWithTimeout(int bytes, QByteArray *out, int timeoutMs) {
    while (m_readBuf.size() < bytes) {
        if (!m_sock || !m_sock->waitForReadyRead(timeoutMs))
            return false;
        m_readBuf += m_sock->readAll();
    }
    *out = m_readBuf.left(bytes);
    m_readBuf.remove(0, bytes);
    return true;
}

bool ImapClient::waitForGreeting(QString *errorOut) {
    QByteArray line;
    if (!readLineWithTimeout(&line, 15000)) {
        if (errorOut)
            *errorOut = m_sock ? m_sock->errorString() : QString("Timed out waiting for IMAP greeting");
        return false;
    }
    if (!line.startsWith("* OK") && !line.startsWith("* PREAUTH")) {
        if (errorOut)
            *errorOut = QString::fromUtf8(line).trimmed();
        return false;
    }
    const int capStart = line.indexOf("[CAPABILITY ");
    if (capStart >= 0) {
        const int capEnd = line.indexOf(']', capStart);
        if (capEnd > capStart)
            m_capabilities = QString::fromLatin1(line.mid(capStart + 12, capEnd - capStart - 12))
                                 .split(' ', Qt::SkipEmptyParts);
    }
    return true;
}

bool ImapClient::connectAndLogin(const QString &host, quint16 port, bool useTls,
                                 const QString &user, const QString &password,
                                 QString *errorOut, bool *authErrorOut) {
    disconnect();
    if (authErrorOut)
        *authErrorOut = false;

    m_sock = new QSslSocket();
    if (useTls) {
        m_sock->connectToHostEncrypted(host, port);
        if (!m_sock->waitForEncrypted(15000)) {
            if (errorOut)
                *errorOut = m_sock->errorString();
            disconnect();
            return false;
        }
    } else {
        m_sock->connectToHost(host, port);
        if (!m_sock->waitForConnected(15000)) {
            if (errorOut)
                *errorOut = m_sock->errorString();
            disconnect();
            return false;
        }
    }

    if (!waitForGreeting(errorOut)) {
        disconnect();
        return false;
    }

    const ImapCommandResult loginRes = runCommand(
        QString("LOGIN %1 %2").arg(quoteImapString(user), quoteImapString(password)));
    if (!loginRes.ok) {
        if (authErrorOut)
            *authErrorOut = loginRes.authError || loginRes.statusTag == "NO";
        if (errorOut)
            *errorOut = loginRes.statusText;
        disconnect();
        return false;
    }

    // Extract CAPABILITY from LOGIN [CAPABILITY ...] or send CAPABILITY explicitly.
    if (loginRes.statusText.contains("[CAPABILITY ", Qt::CaseInsensitive)) {
        const int s = loginRes.statusText.indexOf("[CAPABILITY ", 0, Qt::CaseInsensitive);
        const int e = loginRes.statusText.indexOf(']', s);
        if (e > s)
            m_capabilities = loginRes.statusText.mid(s + 12, e - s - 12).split(' ', Qt::SkipEmptyParts);
    }
    if (m_capabilities.isEmpty()) {
        const auto capRes = runCommand("CAPABILITY");
        for (const QByteArray &l : capRes.untaggedLines) {
            if (l.startsWith("* CAPABILITY "))
                m_capabilities = QString::fromLatin1(l.mid(13)).trimmed().split(' ', Qt::SkipEmptyParts);
        }
    }
    return true;
}

ImapCommandResult ImapClient::runCommand(const QString &command) {
    ImapCommandResult res;
    if (!isConnected()) {
        res.networkError = true;
        res.statusText = "Not connected to IMAP server.";
        return res;
    }
    const QString tag = QString("M%1").arg(++m_tagSeq, 4, 10, QChar('0'));
    const QByteArray wire = (tag + " " + command + "\r\n").toUtf8();
    if (m_sock->write(wire) != wire.size() || !m_sock->waitForBytesWritten(15000)) {
        res.networkError = true;
        res.statusText = m_sock->errorString();
        return res;
    }

    static const QRegularExpression litRe(R"re(\{(\d+)\}\r?\n$)re");
    const QByteArray tagPrefix = tag.toLatin1() + " ";

    while (true) {
        QByteArray combinedLine;
        QList<QByteArray> lineLiterals;

        while (true) {
            QByteArray chunk;
            if (!readLineWithTimeout(&chunk, 30000)) {
                res.networkError = true;
                res.statusText = m_sock ? m_sock->errorString() : QString("IMAP read timeout");
                return res;
            }
            combinedLine += chunk;
            const auto m = litRe.match(QString::fromLatin1(chunk));
            if (!m.hasMatch())
                break;

            const int litSize = m.captured(1).toInt();
            QByteArray litBytes;
            if (litSize > 0 && !readExactWithTimeout(litSize, &litBytes, 30000)) {
                res.networkError = true;
                res.statusText = "IMAP literal truncated";
                return res;
            }
            lineLiterals << litBytes;
            // Replace {N}\r\n marker with a sentinel token so parsers can locate literal index cleanly.
            const int markerPos = combinedLine.lastIndexOf('{');
            if (markerPos >= 0) {
                combinedLine.truncate(markerPos);
                combinedLine += QByteArray("<<LIT:") + QByteArray::number(lineLiterals.size() - 1) + ">>";
            }
        }

        if (combinedLine.startsWith(tagPrefix)) {
            const QByteArray rest = combinedLine.mid(tagPrefix.size()).trimmed();
            const int sp = rest.indexOf(' ');
            res.statusTag = QString::fromLatin1(sp >= 0 ? rest.left(sp) : rest).toUpper();
            res.statusText = QString::fromUtf8(sp >= 0 ? rest.mid(sp + 1) : QByteArray()).trimmed();
            res.ok = (res.statusTag == "OK");
            res.authError = res.statusText.contains("AUTHENTICATIONFAILED", Qt::CaseInsensitive)
                            || res.statusText.contains("Invalid credentials", Qt::CaseInsensitive);
            return res;
        }
        res.untaggedLines << combinedLine.trimmed();
        res.untaggedLiterals << lineLiterals;
    }
}

bool ImapClient::listFolders(QList<ImapFolder> *foldersOut, QString *errorOut) {
    const auto res = runCommand("LIST \"\" \"*\"");
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }

    static const QRegularExpression listRe(
        R"re(^\*\s+LIST\s+\(([^)]*)\)\s+(?:"([^"]*)"|NIL)\s+(?:"([^"]*)"|([^\s]+)))re",
        QRegularExpression::CaseInsensitiveOption);

    foldersOut->clear();
    for (int i = 0; i < res.untaggedLines.size(); ++i) {
        const QString line = QString::fromLatin1(res.untaggedLines.at(i));
        const auto m = listRe.match(line);
        if (!m.hasMatch())
            continue;
        ImapFolder f;
        f.attributes = m.captured(1).split(' ', Qt::SkipEmptyParts);
        f.delimiter = m.captured(2);
        f.rawPath = m.captured(3).isEmpty() ? m.captured(4) : m.captured(3);
        f.displayPath = decodeMutf7(f.rawPath);
        f.selectable = !f.attributes.contains("\\Noselect", Qt::CaseInsensitive)
                       && !f.attributes.contains("\\NonExistent", Qt::CaseInsensitive);
        foldersOut->append(f);
    }
    return true;
}

bool ImapClient::selectMailbox(const QString &rawMailbox, quint64 *uidNextOut, QString *errorOut) {
    const auto res = runCommand("SELECT " + quoteImapString(rawMailbox));
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }
    if (uidNextOut) {
        *uidNextOut = 0;
        for (const QByteArray &l : res.untaggedLines) {
            const int idx = l.indexOf("[UIDNEXT ");
            if (idx >= 0) {
                const int end = l.indexOf(']', idx);
                if (end > idx)
                    *uidNextOut = l.mid(idx + 9, end - idx - 9).toULongLong();
            }
        }
    }
    return true;
}

bool ImapClient::searchUids(const QString &criteria, QList<quint64> *uidsOut, QString *errorOut) {
    const auto res = runCommand("UID SEARCH " + criteria);
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }
    uidsOut->clear();
    for (const QByteArray &l : res.untaggedLines) {
        if (l.startsWith("* SEARCH")) {
            for (const QByteArray &tok : l.mid(8).split(' ')) {
                bool ok = false;
                const quint64 uid = tok.trimmed().toULongLong(&ok);
                if (ok && uid > 0)
                    uidsOut->append(uid);
            }
        }
    }
    return true;
}

ImapFetchMessage ImapClient::parseFetchLine(const QByteArray &line, const QList<QByteArray> &literals) {
    ImapFetchMessage msg;

    static const QRegularExpression uidRe(R"re(\bUID\s+(\d+))re");
    if (const auto m = uidRe.match(QString::fromLatin1(line)); m.hasMatch())
        msg.uid = m.captured(1).toULongLong();

    static const QRegularExpression gmMsgRe(R"re(\bX-GM-MSGID\s+(\d+))re");
    if (const auto m = gmMsgRe.match(QString::fromLatin1(line)); m.hasMatch())
        msg.xGmMsgId = m.captured(1);

    static const QRegularExpression gmThrRe(R"re(\bX-GM-THRID\s+(\d+))re");
    if (const auto m = gmThrRe.match(QString::fromLatin1(line)); m.hasMatch())
        msg.xGmThrId = m.captured(1);

    static const QRegularExpression sizeRe(R"re(\bRFC822\.SIZE\s+(\d+))re");
    if (const auto m = sizeRe.match(QString::fromLatin1(line)); m.hasMatch())
        msg.rfcSize = m.captured(1).toLongLong();

    static const QRegularExpression dateRe(R"re(\bINTERNALDATE\s+"([^"]+)")re");
    if (const auto m = dateRe.match(QString::fromLatin1(line)); m.hasMatch()) {
        const QDateTime dt = QDateTime::fromString(m.captured(1), "d-MMM-yyyy HH:mm:ss tttt");
        if (dt.isValid())
            msg.internalDateMs = dt.toMSecsSinceEpoch();
    }

    const int flagsStart = line.indexOf("FLAGS (");
    if (flagsStart >= 0) {
        const int end = line.indexOf(')', flagsStart + 7);
        if (end > flagsStart)
            msg.flags = QString::fromLatin1(line.mid(flagsStart + 7, end - flagsStart - 7))
                            .split(' ', Qt::SkipEmptyParts);
    }

    const int lblStart = line.indexOf("X-GM-LABELS (");
    if (lblStart >= 0) {
        // Walk respecting quotes so ")" inside a quoted label doesn't prematurely end list.
        int i = lblStart + 13;
        bool inQ = false;
        while (i < line.size()) {
            if (line[i] == '"' && (i == 0 || line[i - 1] != '\\'))
                inQ = !inQ;
            else if (!inQ && line[i] == ')')
                break;
            ++i;
        }
        QByteArray slice = line.mid(lblStart + 13, i - (lblStart + 13));
        // Replace <<LIT:k>> inside X-GM-LABELS if Gmail sent a UTF-8/MUTF-7 literal label.
        static const QRegularExpression litTokenRe(R"re(<<LIT:(\d+)>>)re");
        QString s = QString::fromLatin1(slice);
        auto it = litTokenRe.globalMatch(s);
        while (it.hasNext()) {
            const auto m = it.next();
            const int idx = m.captured(1).toInt();
            if (idx >= 0 && idx < literals.size()) {
                msg.gmLabels << decodeMutf7(QString::fromUtf8(literals[idx]));
                slice.replace(m.captured(0).toLatin1(), "");
            }
        }
        msg.gmLabels << parseQuotedList(slice);
    }

    // Match BODY[...] <<LIT:k>>
    static const QRegularExpression bodyLitRe(R"re(BODY\[([^\]]*)\]\s*<<LIT:(\d+)>>)re");
    auto bit = bodyLitRe.globalMatch(QString::fromLatin1(line));
    while (bit.hasNext()) {
        const auto m = bit.next();
        const QString section = m.captured(1).toUpper();
        const int idx = m.captured(2).toInt();
        if (idx >= 0 && idx < literals.size()) {
            if (section == "HEADER")
                msg.headerBytes = literals[idx];
            else
                msg.bodyBytes = literals[idx];
        }
    }
    return msg;
}

bool ImapClient::fetchMessages(const QString &uidSeq, const QString &items,
                               QList<ImapFetchMessage> *out, QString *errorOut) {
    const auto res = runCommand(QString("UID FETCH %1 (%2)").arg(uidSeq, items));
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }
    out->clear();
    for (int i = 0; i < res.untaggedLines.size(); ++i) {
        const QByteArray &line = res.untaggedLines.at(i);
        if (line.contains(" FETCH ("))
            out->append(parseFetchLine(line, res.untaggedLiterals.at(i)));
    }
    return true;
}

bool ImapClient::uidStore(const QString &uidSeq, const QString &action, const QString &value, QString *errorOut) {
    const auto res = runCommand(QString("UID STORE %1 %2 %3").arg(uidSeq, action, value));
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }
    return true;
}

bool ImapClient::uidMoveOrCopy(const QString &uidSeq, const QString &destRawMailbox, QString *errorOut) {
    const QString dest = quoteImapString(destRawMailbox);
    if (hasCapability("MOVE")) {
        const auto res = runCommand(QString("UID MOVE %1 %2").arg(uidSeq, dest));
        if (!res.ok) {
            if (errorOut)
                *errorOut = res.statusText;
            return false;
        }
        return true;
    }
    const auto copyRes = runCommand(QString("UID COPY %1 %2").arg(uidSeq, dest));
    if (!copyRes.ok) {
        if (errorOut)
            *errorOut = copyRes.statusText;
        return false;
    }
    if (!uidStore(uidSeq, "+FLAGS.SILENT", "(\\Deleted)", errorOut))
        return false;
    return uidExpunge(uidSeq, errorOut);
}

bool ImapClient::uidExpunge(const QString &uidSeq, QString *errorOut) {
    const auto res = hasCapability("UIDPLUS")
                           ? runCommand(QString("UID EXPUNGE %1").arg(uidSeq))
                           : runCommand("EXPUNGE");
    if (!res.ok) {
        if (errorOut)
            *errorOut = res.statusText;
        return false;
    }
    return true;
}
