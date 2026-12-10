#include "html_sanitizer.h"

#include <QColor>
#include <QRegularExpression>
#include <QTextDocument>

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

    // Strip self-closing / unclosed dangerous tags, meta refresh, base, and form open/close tags.
    static const QRegularExpression singleDangerous(
        R"re(<\s*/?\s*(script|iframe|object|embed|applet|form|base)\b[^>]*>)re",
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

    // Neutralize javascript:/vbscript:/data:text/html URIs in href/src/action/formaction.
    static const QRegularExpression unsafeUri(
        R"re((href|src|action|formaction)\s*=\s*(["'])\s*(?:javascript|vbscript|data\s*:\s*text/html)\s*:[^"']*\2)re",
        QRegularExpression::CaseInsensitiveOption);
    out.replace(unsafeUri, "\\1=\\2#\\2");

    // Inline cid: images from MIME parts.
    if (!inlineParts.isEmpty()) {
        static const QRegularExpression cidRe(R"re((src\s*=\s*)(["'])cid:([^"']+)\2)re",
                                              QRegularExpression::CaseInsensitiveOption);
        QString rewritten;
        int last = 0;
        auto it = cidRe.globalMatch(out);
        while (it.hasNext()) {
            const auto m = it.next();
            rewritten += out.mid(last, m.capturedStart() - last);
            QString cid = m.captured(3).trimmed();
            if (cid.startsWith('<') && cid.endsWith('>') && cid.size() >= 2)
                cid = cid.mid(1, cid.size() - 2);
            auto found = inlineParts.constFind(cid);
            if (found != inlineParts.constEnd() && !found->data.isEmpty()) {
                const QString mime = found->mimeType.isEmpty() ? QString("image/png") : found->mimeType;
                const QString b64 = QString::fromLatin1(found->data.toBase64());
                rewritten += m.captured(1) + m.captured(2) + "data:" + mime + ";base64," + b64 + m.captured(2);
            } else {
                rewritten += m.captured(0);
            }
            last = m.capturedEnd();
        }
        rewritten += out.mid(last);
        out = rewritten;
    }

    // Normalize protocol-relative resource URLs (src="//...", url(//...)) to https://
    // because loadHtml(..., "about:blank") cannot resolve "//host/..." against about:blank.
    static const QRegularExpression protoRelAttrRe(
        R"re((\b(?:src|poster|background)\s*=\s*)(["'])\s*//)re",
        QRegularExpression::CaseInsensitiveOption);
    out.replace(protoRelAttrRe, "\\1\\2https://");

    static const QRegularExpression protoRelCssRe(
        R"re((url\(\s*["']?)\s*//)re",
        QRegularExpression::CaseInsensitiveOption);
    out.replace(protoRelCssRe, "\\1https://");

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
    // Authored rich HTML emails (tables, explicit CSS colors, backgrounds) often assume
    // a light paper background and specify dark text without setting root background.
    static const QRegularExpression authoredRichRe(
        R"re(<\s*(?:table|style)\b|\b(?:bgcolor|color\s*:|background(?:-color)?\s*:))re",
        QRegularExpression::CaseInsensitiveOption);
    const bool isDarkBg = QColor(bgHex).lightness() < 128;
    const bool authoredRich = authoredRichRe.match(sanitizedFragmentOrHtml).hasMatch();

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
        img { max-width: 100%; height: auto; }
        pre, code { font-family: monospace; white-space: pre-wrap; }
        blockquote { margin: 8px 0; padding-left: 12px; border-left: 2px solid %5; color: %5; }
        table { max-width: 100%; }
    )css").arg(effFg, effBg, QString::number(fontSizePx), effLink, effMuted, padCss, radiusCss);

    if (sanitizedFragmentOrHtml.contains("<html", Qt::CaseInsensitive)) {
        const int headEnd = sanitizedFragmentOrHtml.indexOf("</head>", 0, Qt::CaseInsensitive);
        if (headEnd >= 0) {
            QString copy = sanitizedFragmentOrHtml;
            copy.insert(headEnd, "<style>" + css + "</style>");
            return copy;
        }
        const int bodyStart = sanitizedFragmentOrHtml.indexOf("<body", 0, Qt::CaseInsensitive);
        if (bodyStart >= 0) {
            QString copy = sanitizedFragmentOrHtml;
            copy.insert(bodyStart, "<head><meta charset=\"utf-8\"><style>" + css + "</style></head>");
            return copy;
        }
    }
    return QString("<!doctype html><html><head><meta charset=\"utf-8\"><style>%1</style></head><body>%2</body></html>")
        .arg(css, sanitizedFragmentOrHtml);
}

QString HtmlSanitizer::htmlToPlainText(const QString &html) {
    if (html.isEmpty())
        return {};
    QTextDocument doc;
    doc.setHtml(html);
    return doc.toPlainText();
}

QString HtmlSanitizer::plainTextToHtml(const QString &text) {
    QString esc = text.toHtmlEscaped();
    esc.replace("\r\n", "\n");
    esc.replace('\n', "<br>");
    return QString("<div style=\"white-space: pre-wrap;\">%1</div>").arg(esc);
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
