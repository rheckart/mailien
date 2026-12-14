#include "mime_codec.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QRegularExpression>
#include <QStringDecoder>
#include <QTextDocument>
#include <QUuid>

namespace {

int splitHeaderBody(const QByteArray &raw) {
    int idx = raw.indexOf("\r\n\r\n");
    if (idx >= 0)
        return idx;
    return raw.indexOf("\n\n");
}

int headerBodyDelimLen(const QByteArray &raw, int idx) {
    if (idx < 0)
        return 0;
    if (raw.mid(idx, 4) == "\r\n\r\n")
        return 4;
    return 2;
}

QList<QPair<QString, QString>> parseRawHeaders(const QByteArray &headerBytes) {
    QList<QPair<QString, QString>> out;
    QByteArray normalized = headerBytes;
    normalized.replace("\r\n", "\n");
    const QList<QByteArray> lines = normalized.split('\n');
    QString currentKey;
    QByteArray currentVal;
    for (const QByteArray &line : lines) {
        if (!line.isEmpty() && (line[0] == ' ' || line[0] == '\t')) {
            if (!currentKey.isEmpty())
                currentVal += ' ' + line.trimmed();
            continue;
        }
        if (!currentKey.isEmpty()) {
            out << qMakePair(currentKey.toLower(), QString::fromLatin1(currentVal).trimmed());
            currentKey.clear();
            currentVal.clear();
        }
        const int colon = line.indexOf(':');
        if (colon > 0) {
            currentKey = QString::fromLatin1(line.left(colon)).trimmed();
            currentVal = line.mid(colon + 1).trimmed();
        }
    }
    if (!currentKey.isEmpty())
        out << qMakePair(currentKey.toLower(), QString::fromLatin1(currentVal).trimmed());
    return out;
}

QString headerValue(const QList<QPair<QString, QString>> &headers, const QString &name) {
    const QString low = name.toLower();
    for (const auto &h : headers)
        if (h.first == low)
            return h.second;
    return {};
}

QString extractHeaderParam(const QString &header, const QString &paramName) {
    const QString target = paramName.toLower();
    // Try RFC 2231 param*=charset'lang'encoded first
    const QRegularExpression extRe(QString("(?:^|;)\\s*%1\\*\\s*=\\s*([^;]+)").arg(QRegularExpression::escape(target)),
                                   QRegularExpression::CaseInsensitiveOption);
    if (const auto m = extRe.match(header); m.hasMatch()) {
        const QString raw = m.captured(1).trimmed();
        const QStringList parts = raw.split('\'');
        if (parts.size() >= 3) {
            const QByteArray pct = QByteArray::fromPercentEncoding(parts.mid(2).join("'").toLatin1());
            QStringDecoder dec(parts[0].toLatin1().constData());
            return dec.isValid() ? dec.decode(pct) : QString::fromUtf8(pct);
        }
    }
    const QRegularExpression re(
        QString("(?:^|;)\\s*%1\\s*=\\s*(?:\"([^\"]*)\"|([^;\\s]+))").arg(QRegularExpression::escape(target)),
        QRegularExpression::CaseInsensitiveOption);
    if (const auto m = re.match(header); m.hasMatch()) {
        const QString val = m.captured(1).isEmpty() ? m.captured(2) : m.captured(1);
        return MimeCodec::decodeRfc2047(val.trimmed());
    }
    return {};
}

QString decodeBytesWithCharset(const QByteArray &data, const QString &charset) {
    if (charset.isEmpty())
        return QString::fromUtf8(data);
    QStringDecoder dec(charset.trimmed().toLatin1().constData());
    if (dec.isValid())
        return dec.decode(data);
    if (charset.trimmed().compare("latin1", Qt::CaseInsensitive) == 0
        || charset.trimmed().compare("iso-8859-1", Qt::CaseInsensitive) == 0)
        return QString::fromLatin1(data);
    return QString::fromUtf8(data);
}

QByteArray decodeTransferEncoding(const QByteArray &body, const QString &cte) {
    const QString enc = cte.trimmed().toLower();
    if (enc == "base64") {
        QByteArray cleaned;
        cleaned.reserve(body.size());
        for (char c : body) {
            if (c != '\r' && c != '\n' && c != ' ' && c != '\t')
                cleaned.append(c);
        }
        return QByteArray::fromBase64(cleaned);
    }
    if (enc == "quoted-printable")
        return MimeCodec::decodeQuotedPrintable(body);
    return body;
}

void parseEntity(const QByteArray &rawEntity, ParsedMimeMessage &out, int depth, int &partSeq) {
    if (depth > 16)
        return;
    const int sep = splitHeaderBody(rawEntity);
    QByteArray headerBytes;
    QByteArray bodyBytes;
    if (sep >= 0) {
        headerBytes = rawEntity.left(sep);
        bodyBytes = rawEntity.mid(sep + headerBodyDelimLen(rawEntity, sep));
    } else {
        bodyBytes = rawEntity;
    }

    const auto headers = parseRawHeaders(headerBytes);
    if (depth == 0) {
        out.rfcMessageId = headerValue(headers, "message-id").trimmed();
        out.inReplyTo = headerValue(headers, "in-reply-to").trimmed();
        out.referencesHdr = headerValue(headers, "references").trimmed();
        const auto replyToList = MimeCodec::parseAddressList(headerValue(headers, "reply-to"));
        if (!replyToList.isEmpty())
            out.replyToEmail = replyToList.first().email.trimmed();
        const auto returnPathList = MimeCodec::parseAddressList(headerValue(headers, "return-path"));
        if (!returnPathList.isEmpty())
            out.returnPath = returnPathList.first().email.trimmed();
        out.authResults = headerValue(headers, "authentication-results").trimmed();
        out.subject = MimeCodec::decodeRfc2047(headerValue(headers, "subject"));
        out.dateMs = MimeCodec::parseRfc2822Date(headerValue(headers, "date"));
        const auto fromList = MimeCodec::parseAddressList(headerValue(headers, "from"));
        if (!fromList.isEmpty()) {
            out.fromName = fromList.first().name;
            out.fromEmail = fromList.first().email;
        }
        out.to = MimeCodec::parseAddressList(headerValue(headers, "to"));
        out.cc = MimeCodec::parseAddressList(headerValue(headers, "cc"));
        out.bcc = MimeCodec::parseAddressList(headerValue(headers, "bcc"));
    }

    QString ctHeader = headerValue(headers, "content-type");
    if (ctHeader.isEmpty())
        ctHeader = "text/plain; charset=utf-8";
    const QString mimeType = ctHeader.section(';', 0, 0).trimmed().toLower();
    const QString charset = extractHeaderParam(ctHeader, "charset");
    const QString boundary = extractHeaderParam(ctHeader, "boundary");
    const QString cte = headerValue(headers, "content-transfer-encoding");
    const QString dispHeader = headerValue(headers, "content-disposition");
    const QString disp = dispHeader.section(';', 0, 0).trimmed().toLower();
    QString cid = headerValue(headers, "content-id").trimmed();
    if (cid.startsWith('<') && cid.endsWith('>') && cid.size() >= 2)
        cid = cid.mid(1, cid.size() - 2);
    QString filename = extractHeaderParam(dispHeader, "filename");
    if (filename.isEmpty())
        filename = extractHeaderParam(ctHeader, "name");

    if (mimeType.startsWith("multipart/") && !boundary.isEmpty()) {
        const QByteArray marker = "--" + boundary.toLatin1();
        int pos = bodyBytes.indexOf(marker);
        while (pos >= 0) {
            pos += marker.size();
            if (bodyBytes.mid(pos, 2) == "--")
                break;
            if (bodyBytes.mid(pos, 2) == "\r\n")
                pos += 2;
            else if (bodyBytes.mid(pos, 1) == "\n")
                pos += 1;
            const int next = bodyBytes.indexOf(marker, pos);
            if (next < 0)
                break;
            QByteArray part = bodyBytes.mid(pos, next - pos);
            if (part.endsWith("\r\n"))
                part.chop(2);
            else if (part.endsWith('\n'))
                part.chop(1);
            parseEntity(part, out, depth + 1, partSeq);
            pos = next;
        }
        return;
    }

    const QByteArray decoded = decodeTransferEncoding(bodyBytes, cte);
    const bool isAttachment = disp == "attachment"
                              || (!filename.isEmpty() && mimeType != "text/plain" && mimeType != "text/html");

    if (!cid.isEmpty() && mimeType.startsWith("image/")) {
        MimeInlinePart inlinePart;
        inlinePart.contentId = cid;
        inlinePart.mimeType = mimeType;
        inlinePart.data = decoded;
        out.inlineParts.insert(cid, inlinePart);
    }

    if (isAttachment || (!cid.isEmpty() && disp == "attachment")) {
        MimeAttachmentPart att;
        att.partId = QString::number(++partSeq);
        att.filename = filename.isEmpty() ? QString("attachment-%1").arg(att.partId) : filename;
        att.mimeType = mimeType.isEmpty() ? QString("application/octet-stream") : mimeType;
        att.data = decoded;
        att.sizeBytes = decoded.size();
        att.contentId = cid;
        att.isInline = (disp == "inline" && !cid.isEmpty());
        out.attachments << att;
        return;
    }

    if (mimeType == "text/plain" && out.bodyText.isEmpty()) {
        out.bodyText = decodeBytesWithCharset(decoded, charset);
    } else if (mimeType == "text/html" && out.bodyHtml.isEmpty()) {
        out.bodyHtml = decodeBytesWithCharset(decoded, charset);
    } else if (mimeType.startsWith("text/") && out.bodyText.isEmpty()) {
        out.bodyText = decodeBytesWithCharset(decoded, charset);
    } else if (!mimeType.startsWith("multipart/") && !decoded.isEmpty() && cid.isEmpty()) {
        MimeAttachmentPart att;
        att.partId = QString::number(++partSeq);
        att.filename = filename.isEmpty() ? QString("part-%1").arg(att.partId) : filename;
        att.mimeType = mimeType;
        att.data = decoded;
        att.sizeBytes = decoded.size();
        out.attachments << att;
    }
}

QByteArray formatAddressHeader(const QList<EmailAddress> &list) {
    QByteArrayList parts;
    for (const auto &a : list) {
        if (a.email.trimmed().isEmpty())
            continue;
        if (a.name.trimmed().isEmpty())
            parts << a.email.trimmed().toUtf8();
        else
            parts << MimeCodec::encodeRfc2047(a.name.trimmed()).toLatin1() + " <" + a.email.trimmed().toUtf8() + ">";
    }
    return parts.join(", ");
}

QByteArray wrapBase64(const QByteArray &raw) {
    const QByteArray b64 = raw.toBase64();
    QByteArray out;
    for (int i = 0; i < b64.size(); i += 76) {
        out += b64.mid(i, 76);
        out += "\r\n";
    }
    return out;
}

} // namespace

QByteArray MimeCodec::decodeQuotedPrintable(const QByteArray &input) {
    QByteArray out;
    out.reserve(input.size());
    for (int i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '=') {
            if (i + 1 < input.size() && input[i + 1] == '\n') {
                ++i;
                continue;
            }
            if (i + 2 < input.size() && input[i + 1] == '\r' && input[i + 2] == '\n') {
                i += 2;
                continue;
            }
            if (i + 2 < input.size()) {
                bool ok = false;
                const int val = input.mid(i + 1, 2).toInt(&ok, 16);
                if (ok) {
                    out.append(static_cast<char>(val));
                    i += 2;
                    continue;
                }
            }
        }
        out.append(c);
    }
    return out;
}

QString MimeCodec::decodeRfc2047(const QString &input) {
    if (!input.contains("=?"))
        return input.trimmed();
    static const QRegularExpression re(R"re(=\?([^?\s]+)\?([BbQq])\?([^?]*)\?=)re");
    QString out;
    int lastEnd = 0;
    bool prevWasEncoded = false;
    auto it = re.globalMatch(input);
    while (it.hasNext()) {
        const auto m = it.next();
        const QString between = input.mid(lastEnd, m.capturedStart() - lastEnd);
        if (!(prevWasEncoded && between.trimmed().isEmpty()))
            out += between;
        const QString charset = m.captured(1);
        const QString enc = m.captured(2).toUpper();
        QByteArray payload = m.captured(3).toLatin1();
        QByteArray decoded;
        if (enc == "B") {
            decoded = QByteArray::fromBase64(payload);
        } else {
            payload.replace('_', ' ');
            decoded = decodeQuotedPrintable(payload);
        }
        out += decodeBytesWithCharset(decoded, charset);
        lastEnd = m.capturedEnd();
        prevWasEncoded = true;
    }
    out += input.mid(lastEnd);
    return out.trimmed();
}

QString MimeCodec::encodeRfc2047(const QString &input) {
    bool asciiOnly = true;
    for (QChar ch : input) {
        if (ch.unicode() > 0x7E || ch.unicode() < 0x20) {
            asciiOnly = false;
            break;
        }
    }
    if (asciiOnly) {
        if (input.contains(',') || input.contains(';') || input.contains('<') || input.contains('>')) {
            QString escaped = input;
            escaped.replace('\\', "\\\\").replace('"', "\\\"");
            return '"' + escaped + '"';
        }
        return input;
    }
    return QString("=?UTF-8?B?%1?=").arg(QString::fromLatin1(input.toUtf8().toBase64()));
}

QList<EmailAddress> MimeCodec::parseAddressList(const QString &header) {
    QList<EmailAddress> out;
    if (header.trimmed().isEmpty())
        return out;

    QStringList tokens;
    QString current;
    bool inQuotes = false;
    int angleDepth = 0;
    for (int i = 0; i < header.size(); ++i) {
        const QChar c = header[i];
        if (c == '"' && (i == 0 || header[i - 1] != '\\'))
            inQuotes = !inQuotes;
        else if (!inQuotes && c == '<')
            ++angleDepth;
        else if (!inQuotes && c == '>' && angleDepth > 0)
            --angleDepth;
        if (c == ',' && !inQuotes && angleDepth == 0) {
            tokens << current.trimmed();
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.trimmed().isEmpty())
        tokens << current.trimmed();

    static const QRegularExpression angleRe(R"re(^(.*)<\s*([^<>\s]+)\s*>\s*$)re");
    for (const QString &tok : tokens) {
        if (const auto m = angleRe.match(tok); m.hasMatch()) {
            QString name = m.captured(1).trimmed();
            if (name.startsWith('"') && name.endsWith('"') && name.size() >= 2)
                name = name.mid(1, name.size() - 2);
            name = decodeRfc2047(name).trimmed();
            const QString email = m.captured(2).trimmed();
            if (!email.isEmpty())
                out << EmailAddress{name, email};
        } else if (tok.contains('@')) {
            out << EmailAddress{{}, tok.trimmed()};
        }
    }
    return out;
}

qint64 MimeCodec::parseRfc2822Date(const QString &dateStr) {
    QString clean = dateStr.trimmed();
    if (clean.isEmpty())
        return 0;
    clean.remove(QRegularExpression(R"re(\s*\([^)]*\)\s*$)re"));
    QDateTime dt = QDateTime::fromString(clean, Qt::RFC2822Date);
    if (dt.isValid())
        return dt.toMSecsSinceEpoch();
    dt = QDateTime::fromString(clean, Qt::ISODate);
    if (dt.isValid())
        return dt.toMSecsSinceEpoch();
    return 0;
}

ParsedMimeMessage MimeCodec::parseMessage(const QByteArray &raw) {
    ParsedMimeMessage out;
    int seq = 0;
    parseEntity(raw, out, 0, seq);
    return out;
}

QString MimeCodec::snippetFromBody(const QString &plainText, const QString &htmlText) {
    QString text = plainText.trimmed();
    if (text.isEmpty() && !htmlText.isEmpty()) {
        QTextDocument doc;
        doc.setHtml(htmlText);
        text = doc.toPlainText();
    }
    text.replace(QRegularExpression("\\s+"), " ");
    text = text.trimmed();
    if (text.size() > 160)
        text = text.left(157).trimmed() + "...";
    return text;
}

QByteArray MimeCodec::buildRawMime(const OutboundMimeInput &input) {
    QByteArray out;
    const QString msgId = input.rfcMessageId.isEmpty()
                              ? QString("<%1@mailien.local>").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
                              : input.rfcMessageId;

    out += "From: " + formatAddressHeader({input.from}) + "\r\n";
    if (!input.to.isEmpty())
        out += "To: " + formatAddressHeader(input.to) + "\r\n";
    if (!input.cc.isEmpty())
        out += "Cc: " + formatAddressHeader(input.cc) + "\r\n";
    if (input.includeBccHeader && !input.bcc.isEmpty())
        out += "Bcc: " + formatAddressHeader(input.bcc) + "\r\n";
    out += "Subject: " + encodeRfc2047(input.subject).toUtf8() + "\r\n";
    out += "Date: " + QDateTime::currentDateTimeUtc().toString(Qt::RFC2822Date).toLatin1() + "\r\n";
    out += "Message-ID: " + msgId.toUtf8() + "\r\n";
    if (!input.inReplyTo.isEmpty())
        out += "In-Reply-To: " + input.inReplyTo.toUtf8() + "\r\n";
    if (!input.referencesHdr.isEmpty())
        out += "References: " + input.referencesHdr.toUtf8() + "\r\n";
    out += "MIME-Version: 1.0\r\n";

    const QString altBoundary = "mailien_alt_" + QUuid::createUuid().toString(QUuid::Id128);
    const QString mixBoundary = "mailien_mix_" + QUuid::createUuid().toString(QUuid::Id128);

    QString plain = input.bodyText;
    if (plain.isEmpty() && !input.bodyHtml.isEmpty()) {
        QTextDocument doc;
        doc.setHtml(input.bodyHtml);
        plain = doc.toPlainText();
    }

    auto writeAltBody = [&](QByteArray &dst) {
        dst += "Content-Type: multipart/alternative; boundary=\"" + altBoundary.toLatin1() + "\"\r\n\r\n";
        dst += "--" + altBoundary.toLatin1() + "\r\n";
        dst += "Content-Type: text/plain; charset=utf-8\r\n";
        dst += "Content-Transfer-Encoding: base64\r\n\r\n";
        dst += wrapBase64(plain.toUtf8());

        if (!input.bodyHtml.isEmpty()) {
            dst += "--" + altBoundary.toLatin1() + "\r\n";
            dst += "Content-Type: text/html; charset=utf-8\r\n";
            dst += "Content-Transfer-Encoding: base64\r\n\r\n";
            dst += wrapBase64(input.bodyHtml.toUtf8());
        }
        dst += "--" + altBoundary.toLatin1() + "--\r\n";
    };

    if (input.attachmentPaths.isEmpty()) {
        writeAltBody(out);
        return out;
    }

    QMimeDatabase mimeDb;
    out += "Content-Type: multipart/mixed; boundary=\"" + mixBoundary.toLatin1() + "\"\r\n\r\n";
    out += "--" + mixBoundary.toLatin1() + "\r\n";
    writeAltBody(out);

    for (const QString &path : input.attachmentPaths) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QByteArray bytes = file.readAll();
        const QFileInfo fi(path);
        const QString mime = mimeDb.mimeTypeForFile(fi).name();
        const QString encodedName = encodeRfc2047(fi.fileName());

        out += "--" + mixBoundary.toLatin1() + "\r\n";
        out += "Content-Type: " + mime.toLatin1() + "; name=\"" + encodedName.toLatin1() + "\"\r\n";
        out += "Content-Disposition: attachment; filename=\"" + encodedName.toLatin1() + "\"\r\n";
        out += "Content-Transfer-Encoding: base64\r\n\r\n";
        out += wrapBase64(bytes);
    }
    out += "--" + mixBoundary.toLatin1() + "--\r\n";
    return out;
}
