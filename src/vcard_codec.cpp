#include "vcard_codec.h"
#include "mime_codec.h"

#include <QRegularExpression>
#include <QStringDecoder>
#include <QUuid>
#include <algorithm>
#include <limits>

namespace {

int findUnquotedColon(const QByteArray &line) {
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"' && (i == 0 || line[i - 1] != '\\'))
            inQuotes = !inQuotes;
        else if (c == ':' && !inQuotes)
            return i;
    }
    return -1;
}

bool isQpHeader(const QByteArray &line) {
    const int colon = findUnquotedColon(line);
    if (colon <= 0)
        return false;
    const QByteArray hdr = line.left(colon).toUpper();
    return hdr.contains("QUOTED-PRINTABLE");
}

QList<QByteArray> splitPhysicalLines(const QByteArray &raw) {
    QList<QByteArray> lines;
    int start = 0;
    const int n = raw.size();
    for (int i = 0; i < n; ++i) {
        if (raw[i] == '\r') {
            lines.append(raw.mid(start, i - start));
            if (i + 1 < n && raw[i + 1] == '\n')
                ++i;
            start = i + 1;
        } else if (raw[i] == '\n') {
            lines.append(raw.mid(start, i - start));
            start = i + 1;
        }
    }
    if (start <= n) {
        const QByteArray tail = raw.mid(start);
        if (!tail.isEmpty())
            lines.append(tail);
    }
    return lines;
}

QList<QByteArray> unfoldByteLines(const QByteArray &raw) {
    const QList<QByteArray> phys = splitPhysicalLines(raw);
    QList<QByteArray> logical;
    for (int i = 0; i < phys.size(); ++i) {
        QByteArray current = phys[i];
        while (i + 1 < phys.size()) {
            const QByteArray &next = phys[i + 1];
            const bool qpSoftBreak = isQpHeader(current) && current.endsWith('=');
            if (!next.isEmpty() && (next[0] == ' ' || next[0] == '\t') && !qpSoftBreak) {
                current += next.mid(1);
                ++i;
                continue;
            }
            if (qpSoftBreak) {
                current.chop(1);
                current += next;
                ++i;
                continue;
            }
            break;
        }
        if (!current.isEmpty())
            logical.append(current);
    }
    return logical;
}

QList<QByteArray> splitUnquotedBytes(const QByteArray &data, char sep, bool respectBackslash) {
    QList<QByteArray> parts;
    int start = 0;
    bool inQuotes = false;
    for (int i = 0; i < data.size(); ++i) {
        const char c = data[i];
        if (respectBackslash && c == '\\' && i + 1 < data.size()) {
            ++i;
            continue;
        }
        if (c == '"') {
            inQuotes = !inQuotes;
        } else if (c == sep && !inQuotes) {
            parts.append(data.mid(start, i - start));
            start = i + 1;
        }
    }
    parts.append(data.mid(start));
    return parts;
}

QString decodeBytesWithCharset(const QByteArray &bytes, const QString &charset) {
    const QString cs = charset.trimmed();
    if (cs.isEmpty() || cs.compare("utf-8", Qt::CaseInsensitive) == 0
        || cs.compare("utf8", Qt::CaseInsensitive) == 0) {
        return QString::fromUtf8(bytes);
    }
    QStringDecoder dec(cs.toLatin1().constData());
    if (dec.isValid())
        return dec.decode(bytes);
    if (cs.compare("latin1", Qt::CaseInsensitive) == 0
        || cs.compare("iso-8859-1", Qt::CaseInsensitive) == 0) {
        return QString::fromLatin1(bytes);
    }
    return QString::fromUtf8(bytes);
}

QString decodeTextComponent(const QByteArray &rawBytes, bool isQp, const QString &charset) {
    const QByteArray bytes = isQp ? MimeCodec::decodeQuotedPrintable(rawBytes) : rawBytes;
    return VCardCodec::unescapeValue(decodeBytesWithCharset(bytes, charset));
}

QString unquote(QString s) {
    s = s.trimmed();
    if (s.size() >= 2 && s.startsWith('"') && s.endsWith('"'))
        return s.mid(1, s.size() - 2);
    return s;
}

QString normalizeBirthday(const QString &raw) {
    const QString s = raw.trimmed();
    static const QRegularExpression fullDateRe("^(\\d{4})-?(\\d{2})-?(\\d{2})(?:T.*)?$");
    if (const auto m = fullDateRe.match(s); m.hasMatch())
        return QString("%1-%2-%3").arg(m.captured(1), m.captured(2), m.captured(3));

    static const QRegularExpression yearlessRe("^--(\\d{2})-?(\\d{2})$");
    if (const auto m = yearlessRe.match(s); m.hasMatch())
        return QString("--%1-%2").arg(m.captured(1), m.captured(2));

    return s;
}

QString cleanAppleLabel(QString raw) {
    raw = raw.trimmed();
    if (raw.startsWith("_$!<") && raw.endsWith(">!$_") && raw.size() > 8)
        raw = raw.mid(4, raw.size() - 8);
    return raw.trimmed().toLower();
}

QString sniffImageMimeFromBase64(const QByteArray &b64, const QStringList &types) {
    for (const QString &t : types) {
        const QString low = t.trimmed().toLower();
        if (low.startsWith("image/"))
            return low;
        if (low == "png")
            return "image/png";
        if (low == "jpg" || low == "jpeg")
            return "image/jpeg";
        if (low == "gif")
            return "image/gif";
        if (low == "webp")
            return "image/webp";
        if (low == "svg")
            return "image/svg+xml";
    }
    if (b64.startsWith("iVBOR"))
        return "image/png";
    if (b64.startsWith("/9j/"))
        return "image/jpeg";
    if (b64.startsWith("R0lGOD"))
        return "image/gif";
    if (b64.startsWith("UklGR"))
        return "image/webp";
    if (b64.startsWith("PHN2Zz"))
        return "image/svg+xml";
    return "image/jpeg";
}

QString selectFieldLabel(const QStringList &types) {
    QString voiceFallback;
    for (const QString &t : types) {
        const QString low = t.trimmed().toLower();
        if (low.isEmpty() || low == "internet" || low == "pref")
            continue;
        if (low == "voice") {
            voiceFallback = low;
            continue;
        }
        return low;
    }
    return voiceFallback;
}

struct ParsedProp {
    QString group;
    QString name;
    QStringList types;
    QString encoding;
    QString charset;
    QString valueType;
    int prefRank = -1;
    bool hasPrefType = false;
    QByteArray rawValue;
};

ParsedProp parseLine(const QByteArray &line) {
    ParsedProp prop;
    const int colon = findUnquotedColon(line);
    if (colon <= 0)
        return prop;

    const QByteArray headerBytes = line.left(colon);
    prop.rawValue = line.mid(colon + 1);

    const QList<QByteArray> segments = splitUnquotedBytes(headerBytes, ';', false);
    if (segments.isEmpty())
        return prop;

    const QString nameToken = QString::fromUtf8(segments.first()).trimmed();
    const int dot = nameToken.indexOf('.');
    if (dot >= 0) {
        prop.group = nameToken.left(dot).trimmed().toLower();
        prop.name = nameToken.mid(dot + 1).trimmed().toUpper();
    } else {
        prop.name = nameToken.toUpper();
    }

    for (int i = 1; i < segments.size(); ++i) {
        const QString param = QString::fromUtf8(segments[i]).trimmed();
        if (param.isEmpty())
            continue;
        const int eq = param.indexOf('=');
        if (eq < 0) {
            const QString bare = param.toUpper();
            if (bare == "QUOTED-PRINTABLE")
                prop.encoding = "QUOTED-PRINTABLE";
            else if (bare == "BASE64" || bare == "B")
                prop.encoding = "B";
            else if (bare == "PREF")
                prop.hasPrefType = true;
            else
                prop.types.append(bare.toLower());
            continue;
        }
        const QString key = param.left(eq).trimmed().toUpper();
        const QString val = unquote(param.mid(eq + 1));
        if (key == "ENCODING") {
            prop.encoding = val.toUpper();
        } else if (key == "CHARSET") {
            prop.charset = val;
        } else if (key == "VALUE") {
            prop.valueType = val.toUpper();
        } else if (key == "PREF") {
            bool ok = false;
            const int rank = val.toInt(&ok);
            if (ok && rank > 0) {
                prop.prefRank = rank;
                if (rank == 1)
                    prop.hasPrefType = true;
            } else if (val.compare("yes", Qt::CaseInsensitive) == 0
                       || val.compare("true", Qt::CaseInsensitive) == 0) {
                prop.hasPrefType = true;
                prop.prefRank = 1;
            }
        } else if (key == "TYPE") {
            const QStringList tParts = val.split(',', Qt::SkipEmptyParts);
            for (const QString &tp : tParts) {
                const QString clean = unquote(tp).toLower();
                if (clean == "pref")
                    prop.hasPrefType = true;
                else if (!clean.isEmpty())
                    prop.types.append(clean);
            }
        }
    }
    return prop;
}

struct PendingField {
    ContactField field;
    QString group;
    int prefRank = -1;
};

void finalizeFieldList(QList<PendingField> &pending, const QHash<QString, QString> &groupLabels,
                       QList<ContactField> &out) {
    bool anyPrimary = false;
    int bestPrefIdx = -1;
    int bestPrefRank = std::numeric_limits<int>::max();

    for (int i = 0; i < pending.size(); ++i) {
        if (pending[i].field.label.isEmpty() && !pending[i].group.isEmpty()
            && groupLabels.contains(pending[i].group)) {
            pending[i].field.label = groupLabels.value(pending[i].group);
        }
        if (pending[i].field.isPrimary)
            anyPrimary = true;
        if (pending[i].prefRank > 0 && pending[i].prefRank < bestPrefRank) {
            bestPrefRank = pending[i].prefRank;
            bestPrefIdx = i;
        }
    }
    if (!anyPrimary && bestPrefIdx >= 0)
        pending[bestPrefIdx].field.isPrimary = true;

    for (const auto &item : pending)
        out.append(item.field);
}

QByteArray buildTypeParam(const ContactField &f, bool defaultInternet) {
    QStringList types;
    const QString lbl = f.label.trimmed().toUpper();
    if (!lbl.isEmpty())
        types.append(lbl);
    else if (defaultInternet && !f.isPrimary)
        types.append("INTERNET");
    if (f.isPrimary)
        types.append("PREF");
    if (types.isEmpty())
        return {};
    return ";TYPE=" + types.join(',').toUtf8();
}

} // namespace

QString VCardCodec::unfoldLines(const QString &raw) {
    QString out = raw;
    out.replace("\r\n", "\n");
    out.replace('\r', '\n');
    out.replace("\n ", "");
    out.replace("\n\t", "");
    return out;
}

QByteArray VCardCodec::foldLine(const QByteArray &line, int maxOctets) {
    if (maxOctets < 2 || line.size() <= maxOctets)
        return line;

    QByteArray out;
    out.reserve(line.size() + (line.size() / maxOctets) * 3);
    int pos = 0;
    bool first = true;
    while (pos < line.size()) {
        const int limit = first ? maxOctets : (maxOctets - 1);
        int take = std::min(limit, static_cast<int>(line.size() - pos));
        if (pos + take < line.size()) {
            // Do not split inside a multi-byte UTF-8 character sequence.
            int adjusted = take;
            while (adjusted > 1 && (static_cast<unsigned char>(line[pos + adjusted]) & 0xC0) == 0x80)
                --adjusted;
            if (adjusted > 0)
                take = adjusted;
        }
        if (!first)
            out.append("\r\n ");
        out.append(line.mid(pos, take));
        pos += take;
        first = false;
    }
    return out;
}

QString VCardCodec::unescapeValue(const QString &value) {
    QString out;
    out.reserve(value.size());
    for (int i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size()) {
            const QChar next = value[i + 1];
            if (next == 'n' || next == 'N') {
                out.append('\n');
                ++i;
                continue;
            }
            if (next == ',' || next == ';' || next == '\\') {
                out.append(next);
                ++i;
                continue;
            }
        }
        out.append(value[i]);
    }
    return out;
}

QString VCardCodec::escapeValue(const QString &value) {
    QString out;
    out.reserve(value.size() + 8);
    for (int i = 0; i < value.size(); ++i) {
        const QChar c = value[i];
        if (c == '\\') {
            out.append("\\\\");
        } else if (c == '\r') {
            if (i + 1 < value.size() && value[i + 1] == '\n')
                ++i;
            out.append("\\n");
        } else if (c == '\n') {
            out.append("\\n");
        } else if (c == ',') {
            out.append("\\,");
        } else if (c == ';') {
            out.append("\\;");
        } else {
            out.append(c);
        }
    }
    return out;
}

QStringList VCardCodec::splitEscaped(const QString &value, QChar sep) {
    QStringList parts;
    QString current;
    for (int i = 0; i < value.size(); ++i) {
        const QChar c = value[i];
        if (c == '\\' && i + 1 < value.size()) {
            current.append(c);
            current.append(value[i + 1]);
            ++i;
            continue;
        }
        if (c == sep) {
            parts.append(current);
            current.clear();
        } else {
            current.append(c);
        }
    }
    parts.append(current);
    return parts;
}

QList<ContactRecord> VCardCodec::parseVcards(const QByteArray &data) {
    QList<ContactRecord> results;
    const QList<QByteArray> lines = unfoldByteLines(data);

    bool inCard = false;
    ContactRecord current;
    QList<PendingField> pendingEmails;
    QList<PendingField> pendingPhones;
    QHash<QString, QString> groupLabels;
    QByteArrayList rawCardLines;

    for (const QByteArray &line : lines) {
        const ParsedProp prop = parseLine(line);
        if (prop.name.isEmpty())
            continue;

        if (prop.name == "BEGIN" && QString::fromUtf8(prop.rawValue).trimmed().compare("VCARD", Qt::CaseInsensitive) == 0) {
            inCard = true;
            current = ContactRecord{};
            pendingEmails.clear();
            pendingPhones.clear();
            groupLabels.clear();
            rawCardLines.clear();
            rawCardLines.append(line);
            continue;
        }

        if (!inCard)
            continue;

        rawCardLines.append(line);

        if (prop.name == "END" && QString::fromUtf8(prop.rawValue).trimmed().compare("VCARD", Qt::CaseInsensitive) == 0) {
            finalizeFieldList(pendingEmails, groupLabels, current.emails);
            finalizeFieldList(pendingPhones, groupLabels, current.phones);
            if (current.displayName.trimmed().isEmpty())
                current.displayName = (current.givenName + " " + current.familyName).trimmed();
            current.rawVcard = QString::fromUtf8(rawCardLines.join("\r\n") + "\r\n");
            results.append(current);
            inCard = false;
            continue;
        }

        const bool isQp = (prop.encoding == "QUOTED-PRINTABLE");

        if (prop.name == "UID") {
            current.uid = decodeTextComponent(prop.rawValue, isQp, prop.charset).trimmed();
        } else if (prop.name == "FN") {
            current.displayName = decodeTextComponent(prop.rawValue, isQp, prop.charset).trimmed();
        } else if (prop.name == "N") {
            const QList<QByteArray> comps = splitUnquotedBytes(prop.rawValue, ';', true);
            if (comps.size() > 0)
                current.familyName = decodeTextComponent(comps[0], isQp, prop.charset).trimmed();
            if (comps.size() > 1)
                current.givenName = decodeTextComponent(comps[1], isQp, prop.charset).trimmed();
        } else if (prop.name == "EMAIL") {
            QString val = decodeTextComponent(prop.rawValue, isQp, prop.charset).trimmed();
            if (val.startsWith("mailto:", Qt::CaseInsensitive))
                val = val.mid(7).trimmed();
            if (!val.isEmpty()) {
                PendingField pf;
                pf.field.value = val;
                pf.field.label = selectFieldLabel(prop.types);
                pf.field.isPrimary = prop.hasPrefType;
                pf.group = prop.group;
                pf.prefRank = prop.prefRank;
                pendingEmails.append(pf);
            }
        } else if (prop.name == "TEL") {
            QString val = decodeTextComponent(prop.rawValue, isQp, prop.charset).trimmed();
            if (val.startsWith("tel:", Qt::CaseInsensitive))
                val = val.mid(4).trimmed();
            if (!val.isEmpty()) {
                PendingField pf;
                pf.field.value = val;
                pf.field.label = selectFieldLabel(prop.types);
                pf.field.isPrimary = prop.hasPrefType;
                pf.group = prop.group;
                pf.prefRank = prop.prefRank;
                pendingPhones.append(pf);
            }
        } else if (prop.name == "ORG") {
            const QList<QByteArray> comps = splitUnquotedBytes(prop.rawValue, ';', true);
            QStringList orgParts;
            for (const QByteArray &c : comps) {
                const QString part = decodeTextComponent(c, isQp, prop.charset).trimmed();
                if (!part.isEmpty())
                    orgParts.append(part);
            }
            if (!orgParts.isEmpty())
                current.organization = orgParts.join(", ");
        } else if (prop.name == "TITLE") {
            current.title = decodeTextComponent(prop.rawValue, isQp, prop.charset).trimmed();
        } else if (prop.name == "BDAY") {
            current.birthday = normalizeBirthday(decodeTextComponent(prop.rawValue, isQp, prop.charset));
        } else if (prop.name == "NOTE") {
            current.notes = decodeTextComponent(prop.rawValue, isQp, prop.charset);
        } else if (prop.name == "PHOTO") {
            const QString rawStr = QString::fromUtf8(prop.rawValue).trimmed();
            if (rawStr.startsWith("data:", Qt::CaseInsensitive)) {
                current.photoDataUri = rawStr;
            } else if (prop.valueType == "URI"
                       || rawStr.startsWith("http://", Qt::CaseInsensitive)
                       || rawStr.startsWith("https://", Qt::CaseInsensitive)) {
                current.photoDataUri = rawStr;
            } else if (!rawStr.isEmpty()) {
                QByteArray cleaned;
                cleaned.reserve(prop.rawValue.size());
                for (char ch : prop.rawValue) {
                    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
                        cleaned.append(ch);
                }
                if (!cleaned.isEmpty()) {
                    const QString mime = sniffImageMimeFromBase64(cleaned, prop.types);
                    current.photoDataUri = QString("data:%1;base64,%2").arg(mime, QString::fromLatin1(cleaned));
                }
            }
        } else if (prop.name == "X-ABLABEL" && !prop.group.isEmpty()) {
            const QString lbl = cleanAppleLabel(decodeTextComponent(prop.rawValue, isQp, prop.charset));
            if (!lbl.isEmpty())
                groupLabels.insert(prop.group, lbl);
        }
    }

    return results;
}

ContactRecord VCardCodec::parseVcard(const QByteArray &data) {
    const QList<ContactRecord> list = parseVcards(data);
    return list.isEmpty() ? ContactRecord{} : list.first();
}

QByteArray VCardCodec::serializeVcard(const ContactRecord &contact) {
    QByteArrayList outLines;
    auto addLine = [&outLines](const QByteArray &line) {
        outLines.append(foldLine(line, 75));
    };

    const QString uid = contact.uid.trimmed().isEmpty()
                            ? QUuid::createUuid().toString(QUuid::WithoutBraces)
                            : contact.uid.trimmed();

    QString fn = contact.displayName.trimmed();
    if (fn.isEmpty())
        fn = (contact.givenName.trimmed() + " " + contact.familyName.trimmed()).trimmed();
    if (fn.isEmpty())
        fn = contact.primaryEmail();
    if (fn.isEmpty())
        fn = "Unnamed Contact";

    addLine("BEGIN:VCARD");
    addLine("VERSION:3.0");
    addLine("UID:" + escapeValue(uid).toUtf8());
    addLine("FN:" + escapeValue(fn).toUtf8());

    if (!contact.givenName.trimmed().isEmpty() || !contact.familyName.trimmed().isEmpty()) {
        addLine("N:" + escapeValue(contact.familyName.trimmed()).toUtf8() + ";"
                + escapeValue(contact.givenName.trimmed()).toUtf8() + ";;;");
    } else {
        addLine("N:;;;;");
    }

    for (const auto &em : contact.emails) {
        const QString val = em.value.trimmed();
        if (val.isEmpty())
            continue;
        addLine("EMAIL" + buildTypeParam(em, true) + ":" + val.toUtf8());
    }

    for (const auto &ph : contact.phones) {
        const QString val = ph.value.trimmed();
        if (val.isEmpty())
            continue;
        addLine("TEL" + buildTypeParam(ph, false) + ":" + val.toUtf8());
    }

    if (!contact.organization.trimmed().isEmpty())
        addLine("ORG:" + escapeValue(contact.organization.trimmed()).toUtf8());
    if (!contact.title.trimmed().isEmpty())
        addLine("TITLE:" + escapeValue(contact.title.trimmed()).toUtf8());
    if (!contact.birthday.trimmed().isEmpty())
        addLine("BDAY:" + escapeValue(contact.birthday.trimmed()).toUtf8());
    if (!contact.notes.isEmpty())
        addLine("NOTE:" + escapeValue(contact.notes).toUtf8());

    const QString photo = contact.photoDataUri.trimmed();
    if (!photo.isEmpty()) {
        static const QRegularExpression dataUriRe("^data:([^;]+);base64,(.+)$",
                                                  QRegularExpression::CaseInsensitiveOption
                                                      | QRegularExpression::DotMatchesEverythingOption);
        if (const auto m = dataUriRe.match(photo); m.hasMatch()) {
            const QString mime = m.captured(1).trimmed().toLower();
            QString subtype = mime.section('/', 1, 1).toUpper();
            if (subtype.contains('+'))
                subtype = subtype.section('+', 0, 0);
            if (subtype.isEmpty())
                subtype = "JPEG";
            QString b64 = m.captured(2);
            b64.remove(QRegularExpression("\\s+"));
            addLine("PHOTO;ENCODING=b;TYPE=" + subtype.toUtf8() + ":" + b64.toUtf8());
        } else if (photo.startsWith("http://", Qt::CaseInsensitive)
                   || photo.startsWith("https://", Qt::CaseInsensitive)) {
            addLine("PHOTO;VALUE=URI:" + photo.toUtf8());
        }
    }

    addLine("END:VCARD");
    return outLines.join("\r\n") + "\r\n";
}
