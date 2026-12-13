#include "otp_detector.h"
#include "html_sanitizer.h"

#include <QList>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <utility>

namespace {

constexpr int kMaxScanChars = 32768;
constexpr int kNearBefore = 32;
constexpr int kNearAfter = 140;

struct Candidate {
    QString code;
    int score = 0;
    int pos = 0;
};

QString normalizeText(const QString &raw) {
    if (raw.isEmpty())
        return {};
    QString t = raw.left(kMaxScanChars);
    t.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    t.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    t.replace(QChar(0x00A0), QLatin1Char(' '));
    return t;
}

// Mask URLs, email addresses, hex colors, and ISO/slash dates with spaces of equal length
// so character offsets remain stable while preventing false-positive digit runs.
QString maskNoise(QString text) {
    auto blankMatches = [&](const QRegularExpression &re) {
        auto it = re.globalMatch(text);
        while (it.hasNext()) {
            const auto m = it.next();
            const int start = m.capturedStart();
            const int len = m.capturedLength();
            for (int i = 0; i < len; ++i) {
                if (text[start + i] != QLatin1Char('\n'))
                    text[start + i] = QLatin1Char(' ');
            }
        }
    };

    static const QRegularExpression urlRe(QStringLiteral(R"(https?://\S+)"),
                                          QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression emailRe(QStringLiteral(R"(\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b)"));
    static const QRegularExpression hexColorRe(QStringLiteral(R"(#[0-9A-Fa-f]{6}\b)"));
    static const QRegularExpression isoDateRe(QStringLiteral(R"(\b(?:19|20)\d{2}[-/]\d{1,2}[-/]\d{1,2}\b)"));
    static const QRegularExpression slashDateRe(QStringLiteral(R"(\b\d{1,2}/\d{1,2}/(?:19|20)\d{2}\b)"));
    static const QRegularExpression phoneRe(
        QStringLiteral(R"((?:\+\d{1,3}[\s.-]?)?(?:\(\d{3}\)|\b\d{3})[\s.-]\d{3}[\s.-]\d{4}\b)"));

    blankMatches(urlRe);
    blankMatches(emailRe);
    blankMatches(hexColorRe);
    blankMatches(isoDateRe);
    blankMatches(slashDateRe);
    blankMatches(phoneRe);
    return text;
}

bool isRejectedCodePrefixWord(const QString &wordLower) {
    static const QSet<QString> kRejected = {
        QStringLiteral("zip"),        QStringLiteral("postal"),      QStringLiteral("area"),
        QStringLiteral("promo"),      QStringLiteral("promotional"), QStringLiteral("coupon"),
        QStringLiteral("discount"),   QStringLiteral("voucher"),     QStringLiteral("offer"),
        QStringLiteral("referral"),   QStringLiteral("gift"),        QStringLiteral("error"),
        QStringLiteral("status"),     QStringLiteral("exit"),        QStringLiteral("return"),
        QStringLiteral("http"),       QStringLiteral("color"),       QStringLiteral("colour"),
        QStringLiteral("hex"),        QStringLiteral("source"),      QStringLiteral("vs"),
        QStringLiteral("claude"),     QStringLiteral("qr"),          QStringLiteral("bar"),
        QStringLiteral("dress"),      QStringLiteral("country"),     QStringLiteral("routing"),
        QStringLiteral("swift"),      QStringLiteral("iban"),        QStringLiteral("sort"),
        QStringLiteral("tracking"),   QStringLiteral("order"),       QStringLiteral("booking"),
        QStringLiteral("reservation"),QStringLiteral("flight"),      QStringLiteral("product"),
        QStringLiteral("item"),       QStringLiteral("sku"),         QStringLiteral("hs"),
        QStringLiteral("tax"),        QStringLiteral("building"),    QStringLiteral("penal"),
        QStringLiteral("civil"),      QStringLiteral("airport"),     QStringLiteral("currency"),
        QStringLiteral("language"),   QStringLiteral("branch"),      QStringLiteral("merchant"),
    };
    return kRejected.contains(wordLower);
}

bool isStrongOtpKeyword(const QString &kwLower) {
    return kwLower.contains(QLatin1String("one"))
           || kwLower.contains(QLatin1String("passcode"))
           || kwLower.contains(QLatin1String("otp"))
           || kwLower.contains(QLatin1String("2fa"))
           || kwLower.contains(QLatin1String("mfa"))
           || kwLower.contains(QLatin1String("factor"))
           || kwLower.contains(QLatin1String("verification"))
           || kwLower.contains(QLatin1String("security"))
           || kwLower.contains(QLatin1String("temporary"))
           || kwLower.contains(QLatin1String("authentication"))
           || kwLower.contains(QLatin1String("login"))
           || kwLower.contains(QLatin1String("sign-in"))
           || kwLower.contains(QLatin1String("sign in"));
}

bool isProductNameCode(const QString &t, int at, const QString &word) {
    if (word.compare(QLatin1String("code"), Qt::CaseInsensitive) != 0)
        return false;

    const int sliceStart = std::max(0, at - 24);
    const QString before = t.mid(sliceStart, at - sliceStart);
    static const QRegularExpression prevWordRe(QStringLiteral(R"(([A-Za-z][\w.-]*)\s+$)"));
    const auto m = prevWordRe.match(before);
    if (!m.hasMatch())
        return false;

    const QString prev = m.captured(1);
    const QString prevLower = prev.toLower();
    if (isRejectedCodePrefixWord(prevLower))
        return true;

    // Capitalized product name before capitalized "Code" (e.g. "Claude Code", "VS Code")
    if (!word.isEmpty() && word[0].isUpper()) {
        static const QRegularExpression capWordRe(QStringLiteral(R"(^(?:[A-Z][a-z]+|[A-Z]{2,})$)"));
        static const QRegularExpression authPrefixRe(
            QStringLiteral(R"(^(?:one|time|otp|verification|verify|passcode|pin|2fa|mfa|security|login|access|auth|authentication|confirmation|confirm|temporary|temp|recovery|backup|reset)$)"),
            QRegularExpression::CaseInsensitiveOption);
        if (capWordRe.match(prev).hasMatch() && !authPrefixRe.match(prev).hasMatch())
            return true;
    }
    return false;
}

bool isRejectedAroundMatch(const QString &t, int matchStart, int matchEnd) {
    // Reject currency amounts, hashtags/issue IDs, or percentages/units.
    if (matchStart > 0) {
        const QChar prev = t[matchStart - 1];
        if (prev == QLatin1Char('$') || prev == QChar(0x20AC) || prev == QChar(0x00A3)
            || prev == QChar(0x00A5) || prev == QLatin1Char('+') || prev == QLatin1Char('(')) {
            return true;
        }
        // Reject decimal numbers like 12.3456
        if (prev == QLatin1Char('.') && matchStart >= 2 && t[matchStart - 2].isDigit())
            return true;
    }
    if (matchEnd < t.size()) {
        const QString tail = t.mid(matchEnd, 12);
        static const QRegularExpression unitRe(
            QStringLiteral(R"(^\s*(?:%|px\b|pt\b|em\b|rem\b|ms\b|kb\b|mb\b|gb\b|tb\b|am\b|pm\b|usd\b|eur\b|gbp\b|cad\b|aud\b))"),
            QRegularExpression::CaseInsensitiveOption);
        if (unitRe.match(tail).hasMatch())
            return true;
        // Reject decimal numbers like 1234.56
        if (tail.startsWith(QLatin1Char('.')) && tail.size() >= 2 && tail[1].isDigit())
            return true;
    }

    // Reject if immediately preceded by non-OTP identifier words (Order #, Invoice #, Case #, etc.)
    const int lookbackStart = std::max(0, matchStart - 28);
    const QString lookback = t.mid(lookbackStart, matchStart - lookbackStart);
    static const QRegularExpression nonOtpPrefixRe(
        QStringLiteral(R"(\b(?:order|invoice|receipt|ticket|case|claim|account|policy|member|customer|reference|ref|booking|reservation|flight|tracking|shipment|zip|postal|po\s+box|p\.o\.\s*box|suite|ste|apt|unit|ext|phone|tel|fax|call|dial|usd|total|amount|balance|promo|coupon|discount)\s*(?:#|no\.?|num(?:ber)?)?\s*:?\s*$)"),
        QRegularExpression::CaseInsensitiveOption);
    if (nonOtpPrefixRe.match(lookback).hasMatch())
        return true;

    return false;
}

bool isYear(const QString &digits) {
    static const QRegularExpression yearRe(QStringLiteral(R"(^(?:19|20)\d\d$)"));
    return yearRe.match(digits).hasMatch();
}

struct KeywordSpan {
    int start = 0;
    int end = 0;
    int keywordStart = 0;
    int keywordEnd = 0;
    bool strong = false;
};

QList<KeywordSpan> findKeywordSpans(const QString &t) {
    static const QRegularExpression kwRe(
        QStringLiteral(
            R"(\b(?:one[\s-]?time[\s-]?(?:pass)?(?:code|password|pin)|verification[\s-]?code|security[\s-]?code|authentication[\s-]?code|login[\s-]?code|sign[\s-]?in[\s-]?code|access[\s-]?code|confirmation[\s-]?code|temporary[\s-]?(?:pass)?(?:code|password|pin)|two[\s-]?factor|multi[\s-]?factor|multifactor|security[\s-]?key|passcode|one[\s-]?time|verification|verify|otp|2fa|mfa|pin|code)\b)"),
        QRegularExpression::CaseInsensitiveOption);

    QList<KeywordSpan> spans;
    auto it = kwRe.globalMatch(t);
    while (it.hasNext() && spans.size() < 24) {
        const auto m = it.next();
        const int idx = m.capturedStart();
        const int end = m.capturedEnd();
        const QString word = m.captured(0);
        if (isProductNameCode(t, idx, word))
            continue;
        KeywordSpan sp;
        sp.start = std::max(0, idx - kNearBefore);
        sp.end = std::min(static_cast<int>(t.size()), end + kNearAfter);
        sp.keywordStart = idx;
        sp.keywordEnd = end;
        sp.strong = isStrongOtpKeyword(word.toLower());
        spans.append(sp);
    }
    return spans;
}

bool isStandaloneLine(const QString &t, int start, int end) {
    int ls = start;
    while (ls > 0 && t[ls - 1] != QLatin1Char('\n'))
        --ls;
    int le = end;
    while (le < t.size() && t[le] != QLatin1Char('\n'))
        ++le;
    const QString before = t.mid(ls, start - ls).trimmed();
    const QString after = t.mid(end, le - end).trimmed();
    return before.isEmpty() && after.isEmpty();
}

int scoreCandidate(const QString &t, const QString &normalizedCode, int start, int end,
                   const QList<KeywordSpan> &spans, bool subjectHasOtpKeyword, bool isNumeric) {
    int bestDistance = 10000;
    bool afterKeyword = false;
    bool nearStrong = false;
    for (const auto &sp : spans) {
        if (start >= sp.start && start < sp.end) {
            int dist = 0;
            if (start >= sp.keywordEnd) {
                dist = start - sp.keywordEnd;
                afterKeyword = true;
            } else if (end <= sp.keywordStart) {
                dist = sp.keywordStart - end;
            }
            if (dist < bestDistance) {
                bestDistance = dist;
                nearStrong = sp.strong;
            } else if (dist == bestDistance && sp.strong) {
                nearStrong = true;
            }
        }
    }

    int score = 0;
    if (isNumeric)
        score += 40;
    if (nearStrong)
        score += 25;
    if (subjectHasOtpKeyword)
        score += 10;
    if (afterKeyword)
        score += 12;
    if (isStandaloneLine(t, start, end))
        score += 20;

    // 6-digit codes are by far the most common OTP length; 5/7/8 next; 4 slightly lower.
    const int len = normalizedCode.size();
    if (len == 6)
        score += 18;
    else if (len == 5 || len == 7 || len == 8)
        score += 10;
    else if (len == 4)
        score += 4;

    // Closer to keyword is better.
    score += std::max(0, 30 - bestDistance / 4);
    return score;
}

QString pickBestCode(const QString &t, const QList<KeywordSpan> &spans, bool subjectHasOtpKeyword) {
    // 1. Numeric codes: "508816", "482 913", "482-913", "G-482913".
    static const QRegularExpression numRe(
        QStringLiteral(R"((?:^|[^\w-])((?:[A-Za-z]-)?\d{2,4}[ \t-]\d{2,5}|(?:[A-Za-z]-)?\d{4,8})(?![\w-]))"));

    QList<Candidate> numericCandidates;
    {
        auto it = numRe.globalMatch(t);
        while (it.hasNext()) {
            const auto m = it.next();
            const int start = m.capturedStart(1);
            const int end = m.capturedEnd(1);
            const QString raw = m.captured(1);

            const bool insideSpan = std::any_of(spans.cbegin(), spans.cend(),
                                                [start](const KeywordSpan &sp) { return start >= sp.start && start < sp.end; });
            const bool standalone = isStandaloneLine(t, start, end);
            if (!insideSpan && !(subjectHasOtpKeyword && standalone))
                continue;
            if (isRejectedAroundMatch(t, start, end))
                continue;

            QString value = raw;
            static const QRegularExpression leadLetterRe(QStringLiteral(R"(^[A-Za-z]-)"));
            value.remove(leadLetterRe);
            static const QRegularExpression sepRe(QStringLiteral(R"([\s-])"));
            value.remove(sepRe);

            if (value.size() < 4 || value.size() > 8)
                continue;
            if (isYear(value))
                continue;

            const int sc = scoreCandidate(t, value, start, end, spans, subjectHasOtpKeyword, true);
            numericCandidates.append(Candidate{value, sc, start});
        }
    }

    if (!numericCandidates.isEmpty()) {
        std::stable_sort(numericCandidates.begin(), numericCandidates.end(),
                         [](const Candidate &a, const Candidate &b) {
                             if (a.score != b.score)
                                 return a.score > b.score;
                             return a.pos < b.pos;
                         });
        return numericCandidates.first().code;
    }

    // 2. Fallback: uppercase alphanumeric codes with at least one digit and one letter (e.g. "A9F3K2").
    if (spans.isEmpty())
        return {};

    static const QRegularExpression alnumRe(QStringLiteral(R"((?:^|[^\w-])([A-Z0-9]{5,8})(?![\w-]))"));
    QList<Candidate> alnumCandidates;
    {
        auto it = alnumRe.globalMatch(t);
        while (it.hasNext()) {
            const auto m = it.next();
            const int start = m.capturedStart(1);
            const int end = m.capturedEnd(1);
            const QString raw = m.captured(1);

            const bool insideSpan = std::any_of(spans.cbegin(), spans.cend(),
                                                [start](const KeywordSpan &sp) { return start >= sp.start && start < sp.end; });
            if (!insideSpan)
                continue;
            if (isRejectedAroundMatch(t, start, end))
                continue;

            bool hasDigit = false;
            bool hasUpper = false;
            for (const QChar ch : raw) {
                if (ch.isDigit())
                    hasDigit = true;
                else if (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z'))
                    hasUpper = true;
            }
            if (!hasDigit || !hasUpper)
                continue;

            const int sc = scoreCandidate(t, raw, start, end, spans, subjectHasOtpKeyword, false);
            alnumCandidates.append(Candidate{raw, sc, start});
        }
    }

    if (!alnumCandidates.isEmpty()) {
        std::stable_sort(alnumCandidates.begin(), alnumCandidates.end(),
                         [](const Candidate &a, const Candidate &b) {
                             if (a.score != b.score)
                                 return a.score > b.score;
                             return a.pos < b.pos;
                         });
        return alnumCandidates.first().code;
    }

    return {};
}

} // namespace

QString OtpDetector::extractCode(const QString &subject,
                                 const QString &bodyText,
                                 const QString &bodyHtml,
                                 const QString &snippet) {
    const QString normSubject = normalizeText(subject);
    auto scanWithBody = [&](const QString &bodyPlain) -> QString {
        QString combined;
        if (!normSubject.isEmpty() && !bodyPlain.isEmpty())
            combined = normSubject + QLatin1Char('\n') + bodyPlain;
        else if (!bodyPlain.isEmpty())
            combined = bodyPlain;
        else
            combined = normSubject;

        if (combined.trimmed().isEmpty())
            return {};

        const QString maskedSubject = maskNoise(normSubject);
        const bool subjectHasOtpKeyword = !findKeywordSpans(maskedSubject).isEmpty();

        const QString masked = maskNoise(combined);
        const QList<KeywordSpan> spans = findKeywordSpans(masked);
        if (spans.isEmpty() && !subjectHasOtpKeyword)
            return {};

        return pickBestCode(masked, spans, subjectHasOtpKeyword);
    };

    const QString normText = normalizeText(bodyText);
    if (!normText.trimmed().isEmpty()) {
        const QString found = scanWithBody(normText);
        if (!found.isEmpty())
            return found;
    }

    if (!bodyHtml.trimmed().isEmpty()) {
        const QString htmlPlain = normalizeText(HtmlSanitizer::htmlToPlainText(bodyHtml));
        if (!htmlPlain.trimmed().isEmpty()) {
            const QString found = scanWithBody(htmlPlain);
            if (!found.isEmpty())
                return found;
        }
    }

    const QString normSnippet = normalizeText(snippet);
    if (!normSnippet.trimmed().isEmpty()) {
        const QString found = scanWithBody(normSnippet);
        if (!found.isEmpty())
            return found;
    }

    return scanWithBody({});
}

QString OtpDetector::extractCode(const MessageRecord &message) {
    if (message.isDraft)
        return {};
    return extractCode(message.subject, message.bodyText, message.bodyHtml, message.snippet);
}
