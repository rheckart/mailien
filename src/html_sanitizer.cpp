#include "html_sanitizer.h"

#include <QColor>
#include <QRegularExpression>
#include <QTextDocument>
#include <QUrl>

namespace {

QString normalizeProtocolRelativeUrls(QString html) {
    // Normalize protocol-relative URLs (href="//...", src="//...", action="//...", url(//...))
    // to https:// because loadHtml(..., "about:blank") cannot resolve "//host/..." against about:blank.
    static const QRegularExpression protoRelAttrRe(
        R"re((\b(?:src|poster|background|href|action|formaction)\s*=\s*)(["'])\s*//)re",
        QRegularExpression::CaseInsensitiveOption);
    html.replace(protoRelAttrRe, QStringLiteral("\\1\\2https://"));

    static const QRegularExpression protoRelCssRe(
        R"re((url\(\s*["']?)\s*//)re",
        QRegularExpression::CaseInsensitiveOption);
    html.replace(protoRelCssRe, QStringLiteral("\\1https://"));
    return html;
}

QString sanitizeForms(const QString &html) {
    // Allow navigation-only GET forms with http(s) actions (used by some email CTA buttons)
    // while stripping POST forms, forms without http(s) actions, and any form containing password inputs.
    static const QRegularExpression formOpenRe(
        R"re(<\s*form\b[^>]*>)re",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression formCloseRe(
        R"re(<\s*/\s*form\s*>)re",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression methodRe(
        R"re(\bmethod\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))re",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression httpActionRe(
        R"re(\baction\s*=\s*(?:"\s*https?://[^"]*"|'\s*https?://[^']*'|https?://[^\s>]+))re",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression passwordInputRe(
        R"re(<\s*input\b[^>]*\btype\s*=\s*(?:"password"|'password'|password\b))re",
        QRegularExpression::CaseInsensitiveOption);

    QString out;
    out.reserve(html.size());
    int pos = 0;
    auto it = formOpenRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        if (m.capturedStart() < pos)
            continue;
        out += html.mid(pos, m.capturedStart() - pos);

        const QString openTag = m.captured(0);
        bool safeMethod = true;
        const auto methodMatch = methodRe.match(openTag);
        if (methodMatch.hasMatch()) {
            QString methodVal = methodMatch.captured(1);
            if (methodVal.isEmpty())
                methodVal = methodMatch.captured(2);
            if (methodVal.isEmpty())
                methodVal = methodMatch.captured(3);
            safeMethod = (methodVal.trimmed().compare(QLatin1String("get"), Qt::CaseInsensitive) == 0);
        }

        const bool hasHttpAction = httpActionRe.match(openTag).hasMatch();
        const auto closeMatch = formCloseRe.match(html, m.capturedEnd());
        const int bodyEnd = closeMatch.hasMatch() ? closeMatch.capturedStart() : html.size();
        const QString inner = html.mid(m.capturedEnd(), bodyEnd - m.capturedEnd());
        const bool hasPassword = passwordInputRe.match(inner).hasMatch();

        if (safeMethod && hasHttpAction && !hasPassword) {
            out += openTag;
            pos = m.capturedEnd();
        } else {
            // Strip the unsafe <form ...> tag (and its matching </form> if present), preserving inner text/buttons.
            out += inner;
            pos = closeMatch.hasMatch() ? closeMatch.capturedEnd() : html.size();
        }
    }
    out += html.mid(pos);
    return out;
}

QString escapePlainSegment(QString seg) {
    seg = seg.toHtmlEscaped();
    seg.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    return seg;
}

} // namespace

HtmlSanitizeResult HtmlSanitizer::sanitize(const QString &rawHtml,
                                           const QHash<QString, MimeInlinePart> &inlineParts) {
    HtmlSanitizeResult result;
    if (rawHtml.isEmpty())
        return result;

    QString out = rawHtml;

    // Strip dangerous container elements completely.
    static const QRegularExpression blockTags(
        R"re(<\s*(script|iframe|object|embed|applet|noscript)\b[^>]*>[\s\S]*?<\s*/\s*\1\s*>)re",
        QRegularExpression::CaseInsensitiveOption);
    out.remove(blockTags);

    // Strip self-closing / unclosed dangerous tags, meta refresh, and base tags.
    static const QRegularExpression singleDangerous(
        R"re(<\s*/?\s*(script|iframe|object|embed|applet|base)\b[^>]*>)re",
        QRegularExpression::CaseInsensitiveOption);
    out.remove(singleDangerous);

    static const QRegularExpression metaRefresh(
        R"re(<\s*meta\b[^>]*http-equiv\s*=\s*["']?refresh["']?[^>]*>)re",
        QRegularExpression::CaseInsensitiveOption);
    out.remove(metaRefresh);

    // Strip inline event handlers (onclick=, onload=, onerror=, etc.).
    static const QRegularExpression eventAttrs(
        R"re(\s+on[a-z]+\s*=\s*(?:"[^"]*"|'[^']*'|[^\s>]+))re",
        QRegularExpression::CaseInsensitiveOption);
    out.remove(eventAttrs);

    // Strip formmethod="post" on buttons/inputs so submit controls cannot force POST.
    static const QRegularExpression postFormMethodAttr(
        R"re(\s+formmethod\s*=\s*(?:"\s*post\s*"|'\s*post\s*'|post\b))re",
        QRegularExpression::CaseInsensitiveOption);
    out.remove(postFormMethodAttr);

    // Neutralize javascript:/vbscript:/data:text/html URIs in href/src/action/formaction.
    static const QRegularExpression unsafeUri(
        R"re((href|src|action|formaction)\s*=\s*(["'])\s*(?:javascript|vbscript|data\s*:\s*text/html)\s*:[^"']*\2)re",
        QRegularExpression::CaseInsensitiveOption);
    out.replace(unsafeUri, "\\1=\\2#\\2");

    // Inline cid: images from MIME parts.
    if (!inlineParts.isEmpty()) {
        static const QRegularExpression cidRe(R"re((src\s*=\s*)(["'])\s*cid:([^"']+)\2)re",
                                              QRegularExpression::CaseInsensitiveOption);
        QHash<QString, const MimeInlinePart *> lowerLookup;
        lowerLookup.reserve(inlineParts.size());
        for (auto pit = inlineParts.constBegin(); pit != inlineParts.constEnd(); ++pit) {
            QString key = pit.key().trimmed();
            if (key.startsWith('<') && key.endsWith('>') && key.size() >= 2)
                key = key.mid(1, key.size() - 2).trimmed();
            if (!key.isEmpty())
                lowerLookup.insert(key.toLower(), &pit.value());
        }
        QString rewritten;
        int last = 0;
        auto it = cidRe.globalMatch(out);
        while (it.hasNext()) {
            const auto m = it.next();
            rewritten += out.mid(last, m.capturedStart() - last);
            QString cid = m.captured(3).trimmed();
            if (cid.startsWith('<') && cid.endsWith('>') && cid.size() >= 2)
                cid = cid.mid(1, cid.size() - 2).trimmed();
            const MimeInlinePart *foundPart = nullptr;
            auto exact = inlineParts.constFind(cid);
            if (exact != inlineParts.constEnd()) {
                foundPart = &exact.value();
            } else {
                foundPart = lowerLookup.value(cid.toLower(), nullptr);
                if (!foundPart && cid.contains('%')) {
                    const QString decoded = QUrl::fromPercentEncoding(cid.toUtf8()).trimmed();
                    foundPart = lowerLookup.value(decoded.toLower(), nullptr);
                }
            }
            if (foundPart && !foundPart->data.isEmpty()) {
                const QString mime = foundPart->mimeType.isEmpty() ? QString("image/png") : foundPart->mimeType;
                const QString b64 = QString::fromLatin1(foundPart->data.toBase64());
                rewritten += m.captured(1) + m.captured(2) + "data:" + mime + ";base64," + b64 + m.captured(2);
            } else {
                rewritten += m.captured(0);
            }
            last = m.capturedEnd();
        }
        rewritten += out.mid(last);
        out = rewritten;
    }

    out = normalizeProtocolRelativeUrls(out);
    out = sanitizeForms(out);

    // Detect remote images/stylesheets/media (clickable <a href="..."> links do NOT count).
    static const QRegularExpression remoteAttrRe(
        R"re(\b(?:src|srcset|poster|background)\s*=\s*(?:["']\s*https?:|https?:))re",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression remoteCssRe(
        R"re((?:url\(\s*["']?\s*https?:|@import\s+[^;]*https?:|<\s*link\b[^>]*href\s*=\s*["']\s*https?:))re",
        QRegularExpression::CaseInsensitiveOption);
    result.hasRemoteImages = remoteAttrRe.match(out).hasMatch() || remoteCssRe.match(out).hasMatch();
    result.sanitizedHtml = out;
    return result;
}

QString HtmlSanitizer::wrapForViewer(const QString &sanitizedFragmentOrHtml,
                                     const QString &fgHex,
                                     const QString &bgHex,
                                     const QString &accentHex,
                                     const QString &mutedHex,
                                     int fontSizePx) {
    const QString normalizedHtml = normalizeProtocolRelativeUrls(sanitizedFragmentOrHtml);

    // Authored rich HTML emails (tables, explicit CSS colors, backgrounds) often assume
    // a light paper background and specify dark text without setting root background.
    static const QRegularExpression authoredRichRe(
        R"re(<\s*(?:table|style)\b|\b(?:bgcolor|color\s*:|background(?:-color)?\s*:))re",
        QRegularExpression::CaseInsensitiveOption);
    const bool isDarkBg = QColor(bgHex).lightness() < 128;
    const bool authoredRich = authoredRichRe.match(normalizedHtml).hasMatch();

    const QString effFg = (authoredRich && isDarkBg) ? QString("#1F2330") : fgHex;
    const QString effBg = (authoredRich && isDarkBg) ? QString("#FAFAF7") : bgHex;
    const QString effLink = (authoredRich && isDarkBg) ? QString("#2F5FD0") : accentHex;
    const QString effMuted = (authoredRich && isDarkBg) ? QString("#5B6273") : mutedHex;
    const QString padCss = (authoredRich && isDarkBg) ? QString("14px") : QString("0");
    const QString radiusCss = (authoredRich && isDarkBg) ? QString("4px") : QString("0");

    const QString css = QString(R"css(
        :root { color: %1; background-color: %2; font-family: system-ui, -apple-system, sans-serif; font-size: %3px; line-height: 1.55; }
        html, body { margin: 0; padding: %6; border-radius: %7; color: %1; background-color: %2; word-wrap: break-word; overflow-wrap: anywhere; }
        a { color: %4; }
        button, input[type="submit"], input[type="button"] { cursor: pointer; }
        img { max-width: 100%; height: auto; }
        td img[width], th img[width] { max-width: 100vw; }
        pre, code { font-family: monospace; white-space: pre-wrap; }
        blockquote { margin: 8px 0; padding-left: 12px; border-left: 2px solid %5; color: %5; }
        table { max-width: 100%; }
    )css").arg(effFg, effBg, QString::number(fontSizePx), effLink, effMuted, padCss, radiusCss);

    if (normalizedHtml.contains("<html", Qt::CaseInsensitive)) {
        const int headEnd = normalizedHtml.indexOf("</head>", 0, Qt::CaseInsensitive);
        if (headEnd >= 0) {
            QString copy = normalizedHtml;
            copy.insert(headEnd, "<style>" + css + "</style>");
            return copy;
        }
        const int bodyStart = normalizedHtml.indexOf("<body", 0, Qt::CaseInsensitive);
        if (bodyStart >= 0) {
            QString copy = normalizedHtml;
            copy.insert(bodyStart, "<head><meta charset=\"utf-8\"><style>" + css + "</style></head>");
            return copy;
        }
    }
    return QString("<!doctype html><html><head><meta charset=\"utf-8\"><style>%1</style></head><body>%2</body></html>")
        .arg(css, normalizedHtml);
}

QString HtmlSanitizer::htmlToPlainText(const QString &html) {
    if (html.isEmpty())
        return {};
    QTextDocument doc;
    doc.setHtml(html);
    return doc.toPlainText();
}

QString HtmlSanitizer::plainTextToHtml(const QString &text) {
    QString norm = text;
    norm.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    norm.replace(QLatin1Char('\r'), QLatin1Char('\n'));

    static const QRegularExpression urlRe(
        R"re((https?://[^\s<>"'`]+|mailto:[^\s<>"'`@]+@[^\s<>"'`]+))re",
        QRegularExpression::CaseInsensitiveOption);

    QString out;
    out.reserve(norm.size() + 32);
    int last = 0;
    auto it = urlRe.globalMatch(norm);
    while (it.hasNext()) {
        const auto m = it.next();
        out += escapePlainSegment(norm.mid(last, m.capturedStart() - last));

        QString url = m.captured(1);
        QString trailing;
        while (!url.isEmpty()) {
            const QChar c = url.back();
            bool strip = (c == QLatin1Char('.') || c == QLatin1Char(',') || c == QLatin1Char(';')
                          || c == QLatin1Char(':') || c == QLatin1Char('!') || c == QLatin1Char('?'));
            if (!strip && c == QLatin1Char(')'))
                strip = (url.count(QLatin1Char(')')) > url.count(QLatin1Char('(')));
            else if (!strip && c == QLatin1Char(']'))
                strip = (url.count(QLatin1Char(']')) > url.count(QLatin1Char('[')));
            else if (!strip && c == QLatin1Char('}'))
                strip = (url.count(QLatin1Char('}')) > url.count(QLatin1Char('{')));
            if (!strip)
                break;
            trailing.prepend(c);
            url.chop(1);
        }

        const bool validUrl = url.startsWith(QLatin1String("mailto:"), Qt::CaseInsensitive)
                                  ? (url.size() > 7 && url.contains(QLatin1Char('@')))
                                  : (url.indexOf(QLatin1String("://")) + 3 < url.size());
        if (validUrl) {
            const QString escUrl = url.toHtmlEscaped();
            out += QStringLiteral("<a href=\"%1\">%1</a>").arg(escUrl);
            out += escapePlainSegment(trailing);
        } else {
            out += escapePlainSegment(m.captured(0));
        }
        last = m.capturedEnd();
    }
    out += escapePlainSegment(norm.mid(last));
    return QStringLiteral("<div style=\"white-space: pre-wrap;\">%1</div>").arg(out);
}

QString HtmlSanitizer::composeTextToHtml(const QString &plainText) {
    QString norm = plainText;
    norm.replace("\r\n", "\n");
    norm.replace('\r', '\n');
    if (norm.trimmed().isEmpty())
        return {};

    auto formatInline = [](const QString &line) {
        QString esc = line.toHtmlEscaped();
        static const QRegularExpression boldRe(R"re(\*\*([^*\n]+?)\*\*)re");
        static const QRegularExpression italicRe(R"re(\*([^\s*\n](?:[^*\n]*?[^\s*\n])?)\*)re");
        esc.replace(boldRe, "<strong>\\1</strong>");
        esc.replace(italicRe, "<em>\\1</em>");
        return esc;
    };

    const QStringList lines = norm.split('\n');
    QStringList blocks;
    int i = 0;
    while (i < lines.size()) {
        if (lines[i].startsWith('>')) {
            QStringList quoteLines;
            while (i < lines.size() && lines[i].startsWith('>')) {
                QString q = lines[i].mid(1);
                if (q.startsWith(' '))
                    q.remove(0, 1);
                quoteLines << formatInline(q);
                ++i;
            }
            blocks << QString("<blockquote style=\"margin:8px 0;padding-left:12px;border-left:2px solid #888;\">%1</blockquote>")
                          .arg(quoteLines.join("<br>"));
        } else if (lines[i].trimmed().isEmpty()) {
            ++i;
        } else {
            QStringList paraLines;
            while (i < lines.size() && !lines[i].startsWith('>') && !lines[i].trimmed().isEmpty()) {
                paraLines << formatInline(lines[i]);
                ++i;
            }
            blocks << QString("<p>%1</p>").arg(paraLines.join("<br>"));
        }
    }
    return blocks.join('\n');
}
