#include "ical_codec.h"

#include <QDate>
#include <QDateTime>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QTime>
#include <QTimeZone>
#include <QUuid>
#include <algorithm>

namespace {

struct ContentLine {
    bool valid = false;
    QString name;
    QHash<QString, QString> params;
    QString value;
};

QString unquoteParam(QString s) {
    s = s.trimmed();
    if (s.size() >= 2 && s.startsWith('"') && s.endsWith('"'))
        s = s.mid(1, s.size() - 2);
    // RFC 6868 parameter value decoding
    s.replace("^^", "^").replace("^n", "\n").replace("^'", "\"");
    return s;
}

QString quoteParamIfNeeded(const QString &s) {
    if (s.contains(':') || s.contains(';') || s.contains(',') || s.contains('"')) {
        QString out = s;
        out.replace('^', "^^").replace('\n', "^n").replace('"', "^'");
        return '"' + out + '"';
    }
    return s;
}

ContentLine parseContentLine(const QString &line) {
    ContentLine out;
    bool inQuotes = false;
    int colonIdx = -1;
    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line[i];
        if (c == '"') {
            inQuotes = !inQuotes;
        } else if (c == ':' && !inQuotes) {
            colonIdx = i;
            break;
        }
    }
    if (colonIdx <= 0)
        return out;

    const QString propPart = line.left(colonIdx);
    out.value = line.mid(colonIdx + 1);

    QStringList segments;
    QString cur;
    inQuotes = false;
    for (int i = 0; i < propPart.size(); ++i) {
        const QChar c = propPart[i];
        if (c == '"') {
            inQuotes = !inQuotes;
            cur += c;
        } else if (c == ';' && !inQuotes) {
            segments << cur;
            cur.clear();
        } else {
            cur += c;
        }
    }
    segments << cur;

    if (segments.isEmpty())
        return out;
    out.name = segments.first().trimmed().toUpper();
    if (out.name.isEmpty())
        return out;

    for (int i = 1; i < segments.size(); ++i) {
        const QString seg = segments[i];
        const int eq = seg.indexOf('=');
        if (eq > 0) {
            const QString pk = seg.left(eq).trimmed().toUpper();
            const QString pv = unquoteParam(seg.mid(eq + 1));
            out.params.insert(pk, pv);
        }
    }
    out.valid = true;
    return out;
}

QTimeZone resolveTimeZone(const QString &rawTzid) {
    QString tzid = rawTzid.trimmed();
    if (tzid.isEmpty())
        return {};
    if (tzid.compare("UTC", Qt::CaseInsensitive) == 0
        || tzid.compare("GMT", Qt::CaseInsensitive) == 0
        || tzid.compare("Z", Qt::CaseInsensitive) == 0) {
        return QTimeZone::UTC;
    }

    QTimeZone direct(tzid.toUtf8());
    if (direct.isValid())
        return direct;

    // Strip VTIMEZONE prefix paths like "/freeassociation.sourceforge.net/America/New_York"
    static const QStringList regions{
        "Africa/", "America/", "Antarctica/", "Arctic/", "Asia/",
        "Atlantic/", "Australia/", "Europe/", "Indian/", "Pacific/", "Etc/"
    };
    for (const QString &reg : regions) {
        const int idx = tzid.indexOf(reg);
        if (idx >= 0) {
            QTimeZone candidate(tzid.mid(idx).toUtf8());
            if (candidate.isValid())
                return candidate;
        }
    }

    // Windows timezone names from Exchange/Outlook invites
    const QByteArray winMapped = QTimeZone::windowsIdToDefaultIanaId(tzid.toUtf8());
    if (!winMapped.isEmpty()) {
        QTimeZone candidate(winMapped);
        if (candidate.isValid())
            return candidate;
    }
    return {};
}

qint64 parseIsoDurationMs(const QString &dur, bool *okOut = nullptr) {
    if (okOut)
        *okOut = false;
    static const QRegularExpression re(
        R"re(^([+-])?P(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?$)re",
        QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(dur.trimmed());
    if (!m.hasMatch())
        return 0;

    bool anyField = false;
    for (int g = 2; g <= 7; ++g) {
        if (!m.captured(g).isEmpty()) {
            anyField = true;
            break;
        }
    }
    if (!anyField)
        return 0;

    const qint64 sign = (m.captured(1) == "-") ? -1 : 1;
    const qint64 weeks = m.captured(2).toLongLong();
    const qint64 days = m.captured(3).toLongLong();
    const qint64 hours = m.captured(4).toLongLong();
    const qint64 mins = m.captured(5).toLongLong();
    const qint64 secs = m.captured(6).toLongLong();

    const qint64 totalSecs = ((weeks * 7 + days) * 86400LL) + hours * 3600LL + mins * 60LL + secs;
    if (okOut)
        *okOut = true;
    return sign * totalSecs * 1000LL;
}

QString stripMailto(QString v) {
    v = v.trimmed();
    if (v.startsWith("mailto:", Qt::CaseInsensitive))
        v = v.mid(7).trimmed();
    return v;
}

QString formatUtcTimestamp(qint64 ms) {
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString("yyyyMMdd'T'HHmmss'Z'");
}

void appendFolded(QByteArray &out, const QString &line) {
    out += IcalCodec::foldLine(line);
    out += "\r\n";
}

struct ParsedVEvent {
    CalendarEventRecord event;
    QStringList rawLines;
    QList<qint64> exdateMs;
    QSet<QDate> exdateDates;
    bool hasDtStart = false;
    bool hasDtEnd = false;
    qint64 durationMs = 0;
    bool hasDuration = false;
};

struct ByDaySpec {
    int nth = 0; // 0 = every occurrence in period, +n/-n = nth weekday
    int dow = 0; // Qt::Monday (1) .. Qt::Sunday (7)
};

struct ParsedRRule {
    bool valid = false;
    QString freq; // DAILY, WEEKLY, MONTHLY, YEARLY
    int interval = 1;
    int count = 0;
    bool hasUntil = false;
    bool untilIsDateOnly = false;
    qint64 untilMs = 0;
    QDate untilDate;
    int wkst = Qt::Monday;
    QList<ByDaySpec> byDay;
    QList<int> byMonth;
    QList<int> byMonthDay;
};

int parseDayOfWeekToken(const QString &tok) {
    const QString u = tok.trimmed().toUpper();
    if (u == "MO") return Qt::Monday;
    if (u == "TU") return Qt::Tuesday;
    if (u == "WE") return Qt::Wednesday;
    if (u == "TH") return Qt::Thursday;
    if (u == "FR") return Qt::Friday;
    if (u == "SA") return Qt::Saturday;
    if (u == "SU") return Qt::Sunday;
    return 0;
}

ParsedRRule parseRRule(const QString &rruleStr, const QTimeZone &eventTz) {
    ParsedRRule out;
    QString clean = rruleStr.trimmed();
    if (clean.startsWith("RRULE:", Qt::CaseInsensitive))
        clean = clean.mid(6).trimmed();
    if (clean.isEmpty())
        return out;

    for (const QString &part : clean.split(';', Qt::SkipEmptyParts)) {
        const int eq = part.indexOf('=');
        if (eq <= 0)
            continue;
        const QString key = part.left(eq).trimmed().toUpper();
        const QString val = part.mid(eq + 1).trimmed();

        if (key == "FREQ") {
            out.freq = val.toUpper();
        } else if (key == "INTERVAL") {
            out.interval = qMax(1, val.toInt());
        } else if (key == "COUNT") {
            out.count = qMax(0, val.toInt());
        } else if (key == "WKST") {
            const int d = parseDayOfWeekToken(val);
            if (d > 0)
                out.wkst = d;
        } else if (key == "UNTIL") {
            bool isDateOnly = false;
            const QString tzHint = (eventTz == QTimeZone::LocalTime)
                                       ? QString()
                                       : QString::fromUtf8(eventTz.id());
            const qint64 ms = IcalCodec::parseIcalDateTime(val, tzHint, &isDateOnly);
            if (ms != 0 || val.startsWith("1970")) {
                out.hasUntil = true;
                out.untilIsDateOnly = isDateOnly;
                if (isDateOnly) {
                    out.untilDate = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::LocalTime).date();
                    out.untilMs = QDateTime(out.untilDate, QTime(23, 59, 59, 999), eventTz).toMSecsSinceEpoch();
                } else {
                    out.untilMs = ms;
                    out.untilDate = QDateTime::fromMSecsSinceEpoch(ms, eventTz).date();
                }
            }
        } else if (key == "BYDAY") {
            static const QRegularExpression byDayRe(R"re(^([+-]?\d+)?(MO|TU|WE|TH|FR|SA|SU)$)re",
                                                    QRegularExpression::CaseInsensitiveOption);
            for (const QString &tok : val.split(',', Qt::SkipEmptyParts)) {
                const auto m = byDayRe.match(tok.trimmed());
                if (m.hasMatch()) {
                    ByDaySpec spec;
                    spec.nth = m.captured(1).isEmpty() ? 0 : m.captured(1).toInt();
                    spec.dow = parseDayOfWeekToken(m.captured(2));
                    if (spec.dow > 0)
                        out.byDay << spec;
                }
            }
        } else if (key == "BYMONTH") {
            for (const QString &tok : val.split(',', Qt::SkipEmptyParts)) {
                const int m = tok.trimmed().toInt();
                if (m >= 1 && m <= 12)
                    out.byMonth << m;
            }
            std::sort(out.byMonth.begin(), out.byMonth.end());
            out.byMonth.erase(std::unique(out.byMonth.begin(), out.byMonth.end()), out.byMonth.end());
        } else if (key == "BYMONTHDAY") {
            for (const QString &tok : val.split(',', Qt::SkipEmptyParts)) {
                const int md = tok.trimmed().toInt();
                if (md != 0 && md >= -31 && md <= 31)
                    out.byMonthDay << md;
            }
        }
    }

    out.valid = (out.freq == "DAILY" || out.freq == "WEEKLY"
                 || out.freq == "MONTHLY" || out.freq == "YEARLY");
    return out;
}

QList<QDate> matchByDayInRange(const QDate &first, const QDate &last, const QList<ByDaySpec> &specs) {
    QList<QDate> result;
    for (const ByDaySpec &spec : specs) {
        QList<QDate> matches;
        for (QDate d = first; d <= last; d = d.addDays(1)) {
            if (d.dayOfWeek() == spec.dow)
                matches << d;
        }
        if (spec.nth == 0) {
            result << matches;
        } else if (spec.nth > 0) {
            if (spec.nth <= matches.size())
                result << matches[spec.nth - 1];
        } else {
            const int idx = matches.size() + spec.nth;
            if (idx >= 0 && idx < matches.size())
                result << matches[idx];
        }
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

QList<QDate> matchMonthDays(int year, int month, const QList<int> &byMonthDay) {
    QList<QDate> out;
    const int dim = QDate(year, month, 1).daysInMonth();
    for (int md : byMonthDay) {
        const int day = md > 0 ? md : (dim + 1 + md);
        if (day >= 1 && day <= dim)
            out << QDate(year, month, day);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

QPair<QList<qint64>, QSet<QDate>> extractExdates(const QString &rawIcs) {
    QPair<QList<qint64>, QSet<QDate>> res;
    if (rawIcs.isEmpty() || !rawIcs.contains("EXDATE", Qt::CaseInsensitive))
        return res;
    const QStringList lines = IcalCodec::unfoldLines(rawIcs.toUtf8());
    for (const QString &line : lines) {
        const ContentLine cl = parseContentLine(line);
        if (!cl.valid || cl.name != "EXDATE")
            continue;
        const QString tzid = cl.params.value("TZID");
        const bool forceDate = cl.params.value("VALUE").compare("DATE", Qt::CaseInsensitive) == 0;
        for (const QString &tok : cl.value.split(',', Qt::SkipEmptyParts)) {
            bool isDate = forceDate;
            const qint64 ms = IcalCodec::parseIcalDateTime(tok.trimmed(), tzid, &isDate);
            if (isDate)
                res.second.insert(QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::LocalTime).date());
            else if (ms != 0)
                res.first.append(ms);
        }
    }
    return res;
}

} // namespace

QStringList IcalCodec::unfoldLines(const QByteArray &ics) {
    QByteArray clean = ics;
    if (clean.startsWith("\xEF\xBB\xBF"))
        clean.remove(0, 3);
    clean.replace("\r\n", "\n");
    clean.replace('\r', '\n');

    QByteArray unfolded;
    unfolded.reserve(clean.size());
    for (int i = 0; i < clean.size(); ++i) {
        const char c = clean[i];
        if (c == '\n' && i + 1 < clean.size() && (clean[i + 1] == ' ' || clean[i + 1] == '\t')) {
            ++i; // Skip both '\n' and the single folding whitespace octet
            continue;
        }
        unfolded.append(c);
    }

    QStringList out;
    for (const QByteArray &rawLine : unfolded.split('\n')) {
        if (!rawLine.isEmpty())
            out << QString::fromUtf8(rawLine);
    }
    return out;
}

QByteArray IcalCodec::foldLine(const QString &line) {
    QString clean = line;
    clean.remove('\r');
    clean.remove('\n');

    QByteArray out;
    int lineBytes = 0;
    static constexpr int kMaxOctets = 75;

    for (int i = 0; i < clean.size(); ++i) {
        QString chStr;
        if (clean[i].isHighSurrogate() && i + 1 < clean.size() && clean[i + 1].isLowSurrogate()) {
            chStr = clean.mid(i, 2);
            ++i;
        } else {
            chStr = clean.mid(i, 1);
        }
        const QByteArray utf8 = chStr.toUtf8();
        if (lineBytes > 0 && lineBytes + utf8.size() > kMaxOctets) {
            out += "\r\n ";
            lineBytes = 1;
        }
        out += utf8;
        lineBytes += utf8.size();
    }
    return out;
}

QString IcalCodec::escapeText(const QString &text) {
    QString out;
    out.reserve(text.size() + 16);
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        if (c == '\\') {
            out += "\\\\";
        } else if (c == ';') {
            out += "\\;";
        } else if (c == ',') {
            out += "\\,";
        } else if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
            out += "\\n";
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    return out;
}

QString IcalCodec::unescapeText(const QString &text) {
    QString out;
    out.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            const QChar next = text[i + 1];
            if (next == 'n' || next == 'N') {
                out += '\n';
                ++i;
                continue;
            }
            if (next == '\\' || next == ',' || next == ';' || next == ':') {
                out += next;
                ++i;
                continue;
            }
        }
        out += c;
    }
    return out;
}

qint64 IcalCodec::parseIcalDateTime(const QString &value, const QString &tzid,
                                    bool *allDayOut, QString *tzOut) {
    const QString v = value.trimmed();
    if (allDayOut)
        *allDayOut = false;

    if (v.isEmpty())
        return 0;

    // DATE: yyyyMMdd
    if (v.size() == 8) {
        const QDate d = QDate::fromString(v, "yyyyMMdd");
        if (d.isValid()) {
            if (allDayOut)
                *allDayOut = true;
            return d.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        }
    }
    // ISO DATE: yyyy-MM-dd
    if (v.size() == 10 && v[4] == '-' && v[7] == '-') {
        const QDate d = QDate::fromString(v, Qt::ISODate);
        if (d.isValid()) {
            if (allDayOut)
                *allDayOut = true;
            return d.startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        }
    }

    // DATE-TIME: yyyyMMddTHHmmss[Z] or yyyyMMddTHHmm[Z]
    static const QRegularExpression dtRe(R"re(^(\d{4})(\d{2})(\d{2})T(\d{2})(\d{2})(\d{2})?(Z)?$)re",
                                         QRegularExpression::CaseInsensitiveOption);
    if (const auto m = dtRe.match(v); m.hasMatch()) {
        const QDate d(m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).toInt());
        const QTime t(m.captured(4).toInt(), m.captured(5).toInt(),
                      m.captured(6).isEmpty() ? 0 : m.captured(6).toInt());
        if (!d.isValid() || !t.isValid())
            return 0;

        const bool isUtc = !m.captured(7).isEmpty();
        if (isUtc) {
            if (tzOut && tzOut->isEmpty())
                *tzOut = "UTC";
            return QDateTime(d, t, QTimeZone::UTC).toMSecsSinceEpoch();
        }
        if (!tzid.trimmed().isEmpty()) {
            const QTimeZone tz = resolveTimeZone(tzid);
            if (tzOut)
                *tzOut = tz.isValid() ? QString::fromUtf8(tz.id()) : tzid.trimmed();
            return QDateTime(d, t, tz.isValid() ? tz : QTimeZone::LocalTime).toMSecsSinceEpoch();
        }
        return QDateTime(d, t, QTimeZone::LocalTime).toMSecsSinceEpoch();
    }

    // Lenient ISO 8601 fallback
    QDateTime iso = QDateTime::fromString(v, Qt::ISODateWithMs);
    if (!iso.isValid())
        iso = QDateTime::fromString(v, Qt::ISODate);
    if (iso.isValid()) {
        if (tzOut && tzOut->isEmpty())
            *tzOut = QString::fromUtf8(iso.timeZone().id());
        return iso.toMSecsSinceEpoch();
    }
    return 0;
}

QList<CalendarEventRecord> IcalCodec::parseEvents(const QByteArray &ics,
                                                  const QString &accountId,
                                                  const QString &calendarId) {
    const QStringList lines = unfoldLines(ics);
    QStringList componentStack;
    QList<ParsedVEvent> parsed;
    ParsedVEvent current;
    bool inEvent = false;

    for (const QString &line : lines) {
        const ContentLine cl = parseContentLine(line);
        if (!cl.valid)
            continue;

        if (cl.name == "BEGIN") {
            const QString comp = cl.value.trimmed().toUpper();
            componentStack.push_back(comp);
            if (comp == "VEVENT") {
                current = ParsedVEvent{};
                current.event.accountId = accountId;
                current.event.calendarId = calendarId;
                current.rawLines << line;
                inEvent = true;
            } else if (inEvent) {
                current.rawLines << line;
            }
            continue;
        }

        if (cl.name == "END") {
            const QString comp = cl.value.trimmed().toUpper();
            if (inEvent)
                current.rawLines << line;
            if (comp == "VEVENT" && inEvent) {
                if (current.hasDtStart && !current.hasDtEnd) {
                    if (current.hasDuration) {
                        current.event.endMs = current.event.startMs + current.durationMs;
                    } else if (current.event.allDay) {
                        const QDate sd = QDateTime::fromMSecsSinceEpoch(current.event.startMs, QTimeZone::LocalTime).date();
                        current.event.endMs = sd.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
                    } else {
                        current.event.endMs = current.event.startMs;
                    }
                } else if (current.event.allDay && current.event.endMs <= current.event.startMs && current.event.startMs != 0) {
                    const QDate sd = QDateTime::fromMSecsSinceEpoch(current.event.startMs, QTimeZone::LocalTime).date();
                    current.event.endMs = sd.addDays(1).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
                }
                parsed << current;
                inEvent = false;
            }
            if (!componentStack.isEmpty() && componentStack.last() == comp)
                componentStack.pop_back();
            else if (componentStack.contains(comp)) {
                while (!componentStack.isEmpty() && componentStack.last() != comp)
                    componentStack.pop_back();
                if (!componentStack.isEmpty())
                    componentStack.pop_back();
            }
            continue;
        }

        if (!inEvent || componentStack.isEmpty())
            continue;

        current.rawLines << line;
        const QString top = componentStack.last();

        if (top == "VALARM") {
            if (cl.name == "TRIGGER") {
                const QString valType = cl.params.value("VALUE").toUpper();
                if (valType.isEmpty() || valType == "DURATION") {
                    bool okDur = false;
                    const qint64 durMs = parseIsoDurationMs(cl.value, &okDur);
                    if (okDur) {
                        const int mins = durMs <= 0 ? static_cast<int>((-durMs) / 60000) : 0;
                        if (current.event.reminderMinutes < 0 || mins < current.event.reminderMinutes)
                            current.event.reminderMinutes = mins;
                    }
                }
            }
            continue;
        }

        if (top != "VEVENT")
            continue;

        if (cl.name == "UID") {
            current.event.uid = cl.value.trimmed();
        } else if (cl.name == "SUMMARY") {
            current.event.title = unescapeText(cl.value);
        } else if (cl.name == "DESCRIPTION") {
            current.event.description = unescapeText(cl.value);
        } else if (cl.name == "LOCATION") {
            current.event.location = unescapeText(cl.value);
        } else if (cl.name == "STATUS") {
            current.event.status = cl.value.trimmed().toUpper();
        } else if (cl.name == "RRULE") {
            current.event.rrule = cl.value.trimmed();
        } else if (cl.name == "DTSTART") {
            const bool isDateParam = cl.params.value("VALUE").compare("DATE", Qt::CaseInsensitive) == 0;
            bool parsedAllDay = isDateParam;
            QString tzOut;
            const qint64 ms = parseIcalDateTime(cl.value, cl.params.value("TZID"), &parsedAllDay, &tzOut);
            current.event.startMs = ms;
            current.event.allDay = isDateParam || parsedAllDay;
            if (!tzOut.isEmpty())
                current.event.timezone = tzOut;
            current.hasDtStart = true;
        } else if (cl.name == "DTEND") {
            bool parsedAllDay = cl.params.value("VALUE").compare("DATE", Qt::CaseInsensitive) == 0;
            QString tzOut;
            current.event.endMs = parseIcalDateTime(cl.value, cl.params.value("TZID"), &parsedAllDay, &tzOut);
            current.hasDtEnd = true;
        } else if (cl.name == "DURATION") {
            bool okDur = false;
            const qint64 durMs = parseIsoDurationMs(cl.value, &okDur);
            if (okDur) {
                current.durationMs = durMs;
                current.hasDuration = true;
            }
        } else if (cl.name == "ORGANIZER") {
            current.event.organizerName = unescapeText(cl.params.value("CN"));
            current.event.organizerEmail = stripMailto(cl.value);
        } else if (cl.name == "ATTENDEE") {
            EventAttendee att;
            att.name = unescapeText(cl.params.value("CN"));
            att.email = stripMailto(cl.value);
            const QString ps = cl.params.value("PARTSTAT").trimmed().toUpper();
            att.partStat = ps.isEmpty() ? QString("NEEDS-ACTION") : ps;
            att.role = cl.params.value("ROLE").trimmed().toUpper();
            if (!att.email.isEmpty() || !att.name.isEmpty())
                current.event.attendees << att;
        }
    }

    QList<CalendarEventRecord> out;
    out.reserve(parsed.size());
    const QString fullRaw = QString::fromUtf8(ics);
    for (auto &pe : parsed) {
        if (parsed.size() == 1) {
            pe.event.rawIcs = fullRaw;
        } else {
            QStringList wrapped{"BEGIN:VCALENDAR", "VERSION:2.0"};
            wrapped << pe.rawLines << "END:VCALENDAR";
            pe.event.rawIcs = wrapped.join("\r\n");
        }
        out << pe.event;
    }
    return out;
}

CalendarEventRecord IcalCodec::parseEvent(const QByteArray &ics, bool *ok) {
    const QList<CalendarEventRecord> events = parseEvents(ics);
    if (events.isEmpty()) {
        if (ok)
            *ok = false;
        return {};
    }
    if (ok)
        *ok = true;
    return events.first();
}

QByteArray IcalCodec::serializeEvent(const CalendarEventRecord &ev) {
    const QString uid = ev.uid.trimmed().isEmpty()
                            ? (QUuid::createUuid().toString(QUuid::WithoutBraces) + "@mailien")
                            : ev.uid.trimmed();

    QByteArray out;
    appendFolded(out, "BEGIN:VCALENDAR");
    appendFolded(out, "VERSION:2.0");
    appendFolded(out, "PRODID:-//Mailien//Mailien Calendar//EN");
    appendFolded(out, "CALSCALE:GREGORIAN");
    appendFolded(out, "BEGIN:VEVENT");
    appendFolded(out, "UID:" + uid);
    appendFolded(out, "DTSTAMP:" + formatUtcTimestamp(QDateTime::currentMSecsSinceEpoch()));

    if (ev.allDay) {
        const QDate sd = QDateTime::fromMSecsSinceEpoch(ev.startMs, QTimeZone::LocalTime).date();
        const QDateTime endDt = QDateTime::fromMSecsSinceEpoch(ev.endMs, QTimeZone::LocalTime);
        QDate ed = (endDt.time() > QTime(0, 0, 0)) ? endDt.date().addDays(1) : endDt.date();
        if (!ed.isValid() || ed <= sd)
            ed = sd.addDays(1);
        appendFolded(out, "DTSTART;VALUE=DATE:" + sd.toString("yyyyMMdd"));
        appendFolded(out, "DTEND;VALUE=DATE:" + ed.toString("yyyyMMdd"));
    } else {
        const qint64 endMs = ev.endMs >= ev.startMs ? ev.endMs : ev.startMs;
        const QTimeZone tz = (!ev.timezone.isEmpty() && ev.timezone.compare("UTC", Qt::CaseInsensitive) != 0)
                                 ? resolveTimeZone(ev.timezone)
                                 : QTimeZone();
        if (tz.isValid()) {
            const QString tzName = QString::fromUtf8(tz.id());
            const QString sStr = QDateTime::fromMSecsSinceEpoch(ev.startMs, tz).toString("yyyyMMdd'T'HHmmss");
            const QString eStr = QDateTime::fromMSecsSinceEpoch(endMs, tz).toString("yyyyMMdd'T'HHmmss");
            appendFolded(out, QString("DTSTART;TZID=%1:%2").arg(quoteParamIfNeeded(tzName), sStr));
            appendFolded(out, QString("DTEND;TZID=%1:%2").arg(quoteParamIfNeeded(tzName), eStr));
        } else {
            appendFolded(out, "DTSTART:" + formatUtcTimestamp(ev.startMs));
            appendFolded(out, "DTEND:" + formatUtcTimestamp(endMs));
        }
    }

    appendFolded(out, "SUMMARY:" + escapeText(ev.title));
    if (!ev.description.isEmpty())
        appendFolded(out, "DESCRIPTION:" + escapeText(ev.description));
    if (!ev.location.isEmpty())
        appendFolded(out, "LOCATION:" + escapeText(ev.location));
    appendFolded(out, "STATUS:" + (ev.status.trimmed().isEmpty() ? QString("CONFIRMED") : ev.status.trimmed().toUpper()));

    if (!ev.rrule.trimmed().isEmpty()) {
        QString rr = ev.rrule.trimmed();
        if (rr.startsWith("RRULE:", Qt::CaseInsensitive))
            rr = rr.mid(6).trimmed();
        appendFolded(out, "RRULE:" + rr);
    }

    if (!ev.organizerEmail.trimmed().isEmpty()) {
        QString orgLine = "ORGANIZER";
        if (!ev.organizerName.trimmed().isEmpty())
            orgLine += ";CN=" + quoteParamIfNeeded(ev.organizerName.trimmed());
        orgLine += ":mailto:" + ev.organizerEmail.trimmed();
        appendFolded(out, orgLine);
    }

    for (const EventAttendee &att : ev.attendees) {
        if (att.email.trimmed().isEmpty())
            continue;
        QString line = "ATTENDEE";
        if (!att.name.trimmed().isEmpty())
            line += ";CN=" + quoteParamIfNeeded(att.name.trimmed());
        if (!att.role.trimmed().isEmpty())
            line += ";ROLE=" + att.role.trimmed().toUpper();
        const QString ps = att.partStat.trimmed().isEmpty() ? QString("NEEDS-ACTION") : att.partStat.trimmed().toUpper();
        line += ";PARTSTAT=" + ps;
        line += ":mailto:" + att.email.trimmed();
        appendFolded(out, line);
    }

    if (ev.reminderMinutes >= 0) {
        appendFolded(out, "BEGIN:VALARM");
        appendFolded(out, "ACTION:DISPLAY");
        appendFolded(out, "DESCRIPTION:Reminder");
        if (ev.reminderMinutes == 0)
            appendFolded(out, "TRIGGER:PT0S");
        else
            appendFolded(out, QString("TRIGGER:-PT%1M").arg(ev.reminderMinutes));
        appendFolded(out, "END:VALARM");
    }

    appendFolded(out, "END:VEVENT");
    appendFolded(out, "END:VCALENDAR");
    return out;
}

CalendarInviteInfo IcalCodec::parseInvite(const QByteArray &ics) {
    CalendarInviteInfo info;
    const QStringList lines = unfoldLines(ics);
    bool inCalendar = false;
    QStringList stack;
    for (const QString &line : lines) {
        const ContentLine cl = parseContentLine(line);
        if (!cl.valid)
            continue;
        if (cl.name == "BEGIN") {
            const QString c = cl.value.trimmed().toUpper();
            if (c == "VCALENDAR")
                inCalendar = true;
            stack.push_back(c);
        } else if (cl.name == "END") {
            if (!stack.isEmpty())
                stack.pop_back();
        } else if (inCalendar && stack.size() == 1 && stack.first() == "VCALENDAR" && cl.name == "METHOD") {
            info.method = cl.value.trimmed().toUpper();
        }
    }

    const QList<CalendarEventRecord> events = parseEvents(ics);
    if (events.isEmpty())
        return {};
    const CalendarEventRecord &ev = events.first();
    if (ev.uid.isEmpty() && ev.startMs == 0 && ev.title.isEmpty())
        return {};

    info.valid = true;
    info.uid = ev.uid;
    info.title = ev.title;
    info.location = ev.location;
    info.description = ev.description;
    info.organizerName = ev.organizerName;
    info.organizerEmail = ev.organizerEmail;
    info.startMs = ev.startMs;
    info.endMs = ev.endMs;
    info.allDay = ev.allDay;
    info.rrule = ev.rrule;
    info.rawIcs = QString::fromUtf8(ics);
    return info;
}

QByteArray IcalCodec::buildRsvpReplyIcs(const CalendarInviteInfo &invite,
                                        const QString &attendeeEmail,
                                        const QString &attendeeName,
                                        const QString &partStat) {
    const QString normStat = partStat.trimmed().isEmpty()
                                 ? QString("ACCEPTED")
                                 : partStat.trimmed().toUpper();

    QByteArray out;
    appendFolded(out, "BEGIN:VCALENDAR");
    appendFolded(out, "VERSION:2.0");
    appendFolded(out, "PRODID:-//Mailien//Mailien Calendar//EN");
    appendFolded(out, "METHOD:REPLY");
    appendFolded(out, "BEGIN:VEVENT");
    appendFolded(out, "UID:" + invite.uid.trimmed());
    appendFolded(out, "DTSTAMP:" + formatUtcTimestamp(QDateTime::currentMSecsSinceEpoch()));

    if (invite.startMs != 0 || invite.allDay) {
        if (invite.allDay) {
            const QDate sd = QDateTime::fromMSecsSinceEpoch(invite.startMs, QTimeZone::LocalTime).date();
            const QDateTime endDt = QDateTime::fromMSecsSinceEpoch(invite.endMs, QTimeZone::LocalTime);
            QDate ed = (endDt.time() > QTime(0, 0, 0)) ? endDt.date().addDays(1) : endDt.date();
            if (!ed.isValid() || ed <= sd)
                ed = sd.addDays(1);
            appendFolded(out, "DTSTART;VALUE=DATE:" + sd.toString("yyyyMMdd"));
            appendFolded(out, "DTEND;VALUE=DATE:" + ed.toString("yyyyMMdd"));
        } else {
            const qint64 endMs = invite.endMs >= invite.startMs ? invite.endMs : invite.startMs;
            appendFolded(out, "DTSTART:" + formatUtcTimestamp(invite.startMs));
            appendFolded(out, "DTEND:" + formatUtcTimestamp(endMs));
        }
    }

    if (!invite.title.isEmpty())
        appendFolded(out, "SUMMARY:" + escapeText(invite.title));
    if (!invite.location.isEmpty())
        appendFolded(out, "LOCATION:" + escapeText(invite.location));

    if (!invite.organizerEmail.trimmed().isEmpty()) {
        QString orgLine = "ORGANIZER";
        if (!invite.organizerName.trimmed().isEmpty())
            orgLine += ";CN=" + quoteParamIfNeeded(invite.organizerName.trimmed());
        orgLine += ":mailto:" + invite.organizerEmail.trimmed();
        appendFolded(out, orgLine);
    }

    if (!attendeeEmail.trimmed().isEmpty()) {
        QString attLine = "ATTENDEE";
        if (!attendeeName.trimmed().isEmpty())
            attLine += ";CN=" + quoteParamIfNeeded(attendeeName.trimmed());
        attLine += ";PARTSTAT=" + normStat;
        attLine += ":mailto:" + attendeeEmail.trimmed();
        appendFolded(out, attLine);
    }

    appendFolded(out, "END:VEVENT");
    appendFolded(out, "END:VCALENDAR");
    return out;
}

QList<EventOccurrence> IcalCodec::expandOccurrences(
    const QList<CalendarEventRecord> &events,
    const QHash<QString, QString> &calendarColors,
    const QHash<QString, bool> &calendarReadOnly,
    qint64 rangeStartMs, qint64 rangeEndMs) {
    QList<EventOccurrence> out;
    if (rangeEndMs <= rangeStartMs)
        return out;

    static constexpr int kMaxOccurrencesPerEvent = 500;
    static constexpr int kMaxRuleSteps = 50000;

    auto makeOccurrence = [&](const CalendarEventRecord &ev, qint64 startMs, qint64 endMs, bool recurring) {
        EventOccurrence occ;
        occ.occurrenceId = ev.id + "::" + QString::number(startMs);
        occ.eventId = ev.id;
        occ.calendarId = ev.calendarId;
        occ.calendarColor = calendarColors.value(ev.calendarId);
        occ.title = ev.title;
        occ.location = ev.location;
        occ.description = ev.description;
        occ.startMs = startMs;
        occ.endMs = endMs;
        occ.allDay = ev.allDay;
        occ.isRecurring = recurring;
        occ.rrule = ev.rrule;
        occ.reminderMinutes = ev.reminderMinutes;
        occ.rsvpStatus = ev.rsvpStatus;
        occ.readOnly = calendarReadOnly.value(ev.calendarId, false);
        occ.attendees = ev.attendees;
        return occ;
    };

    auto overlapsRange = [&](qint64 startMs, qint64 endMs) {
        if (endMs > startMs)
            return endMs > rangeStartMs && startMs < rangeEndMs;
        return startMs >= rangeStartMs && startMs < rangeEndMs;
    };

    for (const CalendarEventRecord &ev : events) {
        if (ev.status.compare("CANCELLED", Qt::CaseInsensitive) == 0)
            continue;

        const qint64 baseEndMs = ev.endMs >= ev.startMs ? ev.endMs : ev.startMs;

        if (ev.rrule.trimmed().isEmpty()) {
            if (overlapsRange(ev.startMs, baseEndMs))
                out << makeOccurrence(ev, ev.startMs, baseEndMs, false);
            continue;
        }

        QTimeZone tz = QTimeZone::LocalTime;
        if (!ev.allDay && !ev.timezone.isEmpty()) {
            const QTimeZone resolved = resolveTimeZone(ev.timezone);
            if (resolved.isValid())
                tz = resolved;
        }

        const ParsedRRule rule = parseRRule(ev.rrule, tz);
        if (!rule.valid) {
            if (overlapsRange(ev.startMs, baseEndMs))
                out << makeOccurrence(ev, ev.startMs, baseEndMs, false);
            continue;
        }

        const QDateTime startDt = QDateTime::fromMSecsSinceEpoch(ev.startMs, tz);
        const QDate startDate = startDt.date();
        const QTime startTime = startDt.time();
        const qint64 durationMs = qMax<qint64>(0, baseEndMs - ev.startMs);
        int allDaySpanDays = 1;
        if (ev.allDay) {
            const QDate endDate = QDateTime::fromMSecsSinceEpoch(baseEndMs, tz).date();
            allDaySpanDays = qMax(1, static_cast<int>(startDate.daysTo(endDate)));
        }

        const auto exdates = extractExdates(ev.rawIcs);
        const QDate rangeStartDate = QDateTime::fromMSecsSinceEpoch(rangeStartMs, tz).date();

        qint64 step = 0;
        if (rule.count == 0) {
            const QDate jumpTarget = rangeStartDate.addDays(-qMax(2, allDaySpanDays + 1));
            if (jumpTarget > startDate) {
                if (rule.freq == "DAILY") {
                    const qint64 s = startDate.daysTo(jumpTarget) / rule.interval;
                    if (s > 1)
                        step = s - 1;
                } else if (rule.freq == "WEEKLY") {
                    const int deltaWkst = (startDate.dayOfWeek() - rule.wkst + 7) % 7;
                    const QDate firstWeekStart = startDate.addDays(-deltaWkst);
                    const qint64 s = (firstWeekStart.daysTo(jumpTarget) / 7) / rule.interval;
                    if (s > 1)
                        step = s - 1;
                } else if (rule.freq == "MONTHLY") {
                    const qint64 months = (jumpTarget.year() - startDate.year()) * 12
                                          + (jumpTarget.month() - startDate.month());
                    const qint64 s = months / rule.interval;
                    if (s > 1)
                        step = s - 1;
                } else if (rule.freq == "YEARLY") {
                    const qint64 s = (jumpTarget.year() - startDate.year()) / rule.interval;
                    if (s > 1)
                        step = s - 1;
                }
            }
        }

        int totalCountSeen = 0;
        int emitted = 0;
        bool stop = false;

        const int deltaWkst = (startDate.dayOfWeek() - rule.wkst + 7) % 7;
        const QDate firstWeekStart = startDate.addDays(-deltaWkst);

        for (int iter = 0; iter < kMaxRuleSteps && !stop; ++iter, ++step) {
            QList<QDate> candidates;

            if (rule.freq == "DAILY") {
                const QDate d = startDate.addDays(step * rule.interval);
                if (rule.byDay.isEmpty()) {
                    candidates << d;
                } else {
                    for (const ByDaySpec &spec : rule.byDay) {
                        if (d.dayOfWeek() == spec.dow) {
                            candidates << d;
                            break;
                        }
                    }
                }
            } else if (rule.freq == "WEEKLY") {
                if (rule.byDay.isEmpty()) {
                    candidates << startDate.addDays(step * 7 * rule.interval);
                } else {
                    const QDate weekStart = firstWeekStart.addDays(step * 7 * rule.interval);
                    QSet<int> wantedDows;
                    for (const ByDaySpec &spec : rule.byDay)
                        wantedDows.insert(spec.dow);
                    for (int offset = 0; offset < 7; ++offset) {
                        const QDate d = weekStart.addDays(offset);
                        if (d >= startDate && wantedDows.contains(d.dayOfWeek()))
                            candidates << d;
                    }
                }
            } else if (rule.freq == "MONTHLY") {
                const qint64 totalMonths = (static_cast<qint64>(startDate.year()) * 12 + (startDate.month() - 1))
                                           + step * rule.interval;
                const int year = static_cast<int>(totalMonths / 12);
                const int month = static_cast<int>(totalMonths % 12) + 1;
                if (year > 9999)
                    break;
                const QDate monthFirst(year, month, 1);
                const QDate monthLast(year, month, monthFirst.daysInMonth());

                QList<QDate> raw;
                if (!rule.byDay.isEmpty()) {
                    raw = matchByDayInRange(monthFirst, monthLast, rule.byDay);
                } else if (!rule.byMonthDay.isEmpty()) {
                    raw = matchMonthDays(year, month, rule.byMonthDay);
                } else if (startDate.day() <= monthFirst.daysInMonth()) {
                    raw << QDate(year, month, startDate.day());
                }
                for (const QDate &d : raw) {
                    if (d >= startDate)
                        candidates << d;
                }
            } else if (rule.freq == "YEARLY") {
                const qint64 year64 = static_cast<qint64>(startDate.year()) + step * rule.interval;
                if (year64 > 9999)
                    break;
                const int year = static_cast<int>(year64);

                QList<QDate> raw;
                if (!rule.byDay.isEmpty() && rule.byMonth.isEmpty()) {
                    raw = matchByDayInRange(QDate(year, 1, 1), QDate(year, 12, 31), rule.byDay);
                } else {
                    const QList<int> months = rule.byMonth.isEmpty() ? QList<int>{startDate.month()} : rule.byMonth;
                    for (int m : months) {
                        const QDate mFirst(year, m, 1);
                        const QDate mLast(year, m, mFirst.daysInMonth());
                        if (!rule.byDay.isEmpty()) {
                            raw << matchByDayInRange(mFirst, mLast, rule.byDay);
                        } else if (!rule.byMonthDay.isEmpty()) {
                            raw << matchMonthDays(year, m, rule.byMonthDay);
                        } else if (startDate.day() <= mFirst.daysInMonth()) {
                            raw << QDate(year, m, startDate.day());
                        }
                    }
                }
                for (const QDate &d : raw) {
                    if (d >= startDate)
                        candidates << d;
                }
            }

            // Early termination if the period itself starts after UNTIL or rangeEndMs
            if (candidates.isEmpty()) {
                QDate periodStart;
                if (rule.freq == "DAILY")
                    periodStart = startDate.addDays(step * rule.interval);
                else if (rule.freq == "WEEKLY")
                    periodStart = firstWeekStart.addDays(step * 7 * rule.interval);
                else if (rule.freq == "MONTHLY") {
                    const qint64 tm = (static_cast<qint64>(startDate.year()) * 12 + (startDate.month() - 1))
                                      + step * rule.interval;
                    periodStart = QDate(static_cast<int>(tm / 12), static_cast<int>(tm % 12) + 1, 1);
                } else {
                    periodStart = QDate(static_cast<int>(startDate.year() + step * rule.interval), 1, 1);
                }
                if (periodStart.isValid()) {
                    const qint64 periodMs = periodStart.startOfDay(tz).toMSecsSinceEpoch();
                    if (periodMs >= rangeEndMs || (rule.hasUntil && periodMs > rule.untilMs))
                        break;
                }
                continue;
            }

            for (const QDate &occDate : candidates) {
                const qint64 occStartMs = ev.allDay
                                              ? occDate.startOfDay(tz).toMSecsSinceEpoch()
                                              : QDateTime(occDate, startTime, tz).toMSecsSinceEpoch();
                const qint64 occEndMs = ev.allDay
                                            ? occDate.addDays(allDaySpanDays).startOfDay(tz).toMSecsSinceEpoch()
                                            : occStartMs + durationMs;

                if (rule.hasUntil) {
                    if (rule.untilIsDateOnly ? (occDate > rule.untilDate) : (occStartMs > rule.untilMs)) {
                        stop = true;
                        break;
                    }
                }

                ++totalCountSeen;
                if (rule.count > 0 && totalCountSeen > rule.count) {
                    stop = true;
                    break;
                }

                if (occStartMs >= rangeEndMs) {
                    stop = true;
                    break;
                }

                if (exdates.second.contains(occDate) || exdates.first.contains(occStartMs))
                    continue;

                if (overlapsRange(occStartMs, occEndMs)) {
                    out << makeOccurrence(ev, occStartMs, occEndMs, true);
                    if (++emitted >= kMaxOccurrencesPerEvent) {
                        stop = true;
                        break;
                    }
                }
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const EventOccurrence &a, const EventOccurrence &b) {
        if (a.startMs != b.startMs)
            return a.startMs < b.startMs;
        if (a.endMs != b.endMs)
            return a.endMs < b.endMs;
        return a.title < b.title;
    });
    return out;
}
