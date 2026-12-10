#include "rich_text_editor.h"
#include "html_sanitizer.h"

#include <QFont>
#include <QFontDatabase>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextFragment>
#include <QTextList>
#include <QUrl>

namespace {

constexpr int kQuoteProp = QTextFormat::UserProperty + 101;
constexpr int kCodeProp = QTextFormat::UserProperty + 102;

QString stripUnsafeEditorStyles(QString html, bool isLightTheme) {
    // Strip embedded <style> blocks so external webmail CSS never overrides editor readability.
    static const QRegularExpression styleBlockRe(
        R"re(<\s*style\b[^>]*>[\s\S]*?<\s*/\s*style\s*>)re",
        QRegularExpression::CaseInsensitiveOption);
    html.remove(styleBlockRe);

    // Strip bgcolor attributes.
    static const QRegularExpression bgAttrRe(
        R"re(\s+bgcolor\s*=\s*(?:"[^"]*"|'[^']*'|[^\s>]+))re",
        QRegularExpression::CaseInsensitiveOption);
    html.remove(bgAttrRe);

    // Clean inline style attributes that would make text invisible in the current theme
    // (e.g. black text on dark theme or white background boxes from Gmail/Fastmail webmail).
    static const QRegularExpression styleAttrRe(
        R"re(\bstyle\s*=\s*(["'])([^"']*)\1)re",
        QRegularExpression::CaseInsensitiveOption);

    QString out;
    out.reserve(html.size());
    int last = 0;
    auto it = styleAttrRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        out += html.mid(last, m.capturedStart() - last);
        const QString quote = m.captured(1);
        const QString decls = m.captured(2);
        QStringList kept;
        for (const QString &part : decls.split(';', Qt::SkipEmptyParts)) {
            const int colon = part.indexOf(':');
            if (colon <= 0)
                continue;
            const QString prop = part.left(colon).trimmed().toLower();
            const QString val = part.mid(colon + 1).trimmed();

            if (prop == "background" || prop == "background-color")
                continue;
            if (prop == "font-size" || prop == "line-height")
                continue;
            if (prop == "font-family") {
                if (val.contains("mono", Qt::CaseInsensitive)
                    || val.contains("courier", Qt::CaseInsensitive)
                    || val.contains("consolas", Qt::CaseInsensitive)) {
                    kept << QStringLiteral("font-family: monospace");
                }
                continue;
            }
            if (prop == "color") {
                QColor c(val);
                if (!c.isValid()) {
                    static const QRegularExpression rgbRe(R"re(rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+))re",
                                                          QRegularExpression::CaseInsensitiveOption);
                    const auto rm = rgbRe.match(val);
                    if (rm.hasMatch())
                        c = QColor(rm.captured(1).toInt(), rm.captured(2).toInt(), rm.captured(3).toInt());
                }
                if (!c.isValid())
                    continue;
                // Drop dark/neutral default text colors on dark themes, and light defaults on light themes.
                if (!isLightTheme && c.lightness() < 120)
                    continue;
                if (isLightTheme && c.lightness() > 195)
                    continue;
            }
            kept << (prop + ": " + val);
        }
        if (!kept.isEmpty())
            out += QStringLiteral("style=") + quote + kept.join("; ") + quote;
        last = m.capturedEnd();
    }
    out += html.mid(last);

    // Ensure <blockquote> tags carry an explicit margin-left so Qt's QTextDocument preserves quote indentation.
    static const QRegularExpression bqOpenRe(R"re(<\s*blockquote(\b[^>]*)>)re",
                                             QRegularExpression::CaseInsensitiveOption);
    out.replace(bqOpenRe, "<blockquote style=\"margin-left:16px;\">");

    return out;
}

QString formatBlockInnerHtml(const QTextBlock &block,
                             const std::function<bool(const QTextCharFormat &)> &isCodeFn) {
    struct Span {
        QString text;
        QString href;
        bool bold = false;
        bool italic = false;
        bool underline = false;
        bool strike = false;
        bool code = false;
    };

    QList<Span> spans;
    for (auto it = block.begin(); !it.atEnd(); ++it) {
        const QTextFragment frag = it.fragment();
        if (!frag.isValid())
            continue;
        const QString text = frag.text();
        if (text.isEmpty())
            continue;
        const QTextCharFormat fmt = frag.charFormat();
        Span s;
        s.text = text;
        s.href = fmt.isAnchor() ? fmt.anchorHref().trimmed() : QString();
        s.bold = fmt.fontWeight() >= QFont::Bold;
        s.italic = fmt.fontItalic();
        s.underline = fmt.fontUnderline() && s.href.isEmpty();
        s.strike = fmt.fontStrikeOut();
        s.code = isCodeFn(fmt);
        if (!spans.isEmpty() && spans.last().href == s.href && spans.last().bold == s.bold
            && spans.last().italic == s.italic && spans.last().underline == s.underline
            && spans.last().strike == s.strike && spans.last().code == s.code) {
            spans.last().text += s.text;
        } else {
            spans << s;
        }
    }

    // Qt's HTML parser represents <p><br></p> as a block containing a single U+2028 line separator.
    // Treat that lone separator as an empty block so round-tripping never multiplies <br> tags.
    if (spans.size() == 1 && spans.first().text == QString(QChar(0x2028)))
        return {};

    auto formatStyledText = [](const Span &s) -> QString {
        QString esc = s.text.toHtmlEscaped();
        esc.replace(QChar(0x2028), QStringLiteral("<br>"));
        esc.replace(QChar('\n'), QStringLiteral("<br>"));
        if (s.code)
            esc = QStringLiteral("<code>%1</code>").arg(esc);
        if (s.strike)
            esc = QStringLiteral("<s>%1</s>").arg(esc);
        if (s.underline)
            esc = QStringLiteral("<u>%1</u>").arg(esc);
        if (s.italic)
            esc = QStringLiteral("<em>%1</em>").arg(esc);
        if (s.bold)
            esc = QStringLiteral("<strong>%1</strong>").arg(esc);
        return esc;
    };

    QString out;
    int i = 0;
    while (i < spans.size()) {
        if (!spans[i].href.isEmpty()) {
            const QString href = spans[i].href;
            QString inner;
            while (i < spans.size() && spans[i].href == href) {
                inner += formatStyledText(spans[i]);
                ++i;
            }
            out += QStringLiteral("<a href=\"%1\">%2</a>").arg(href.toHtmlEscaped(), inner);
        } else {
            out += formatStyledText(spans[i]);
            ++i;
        }
    }
    return out;
}

QString formatBlockPlainText(const QTextBlock &block) {
    struct LinkGroup {
        QString text;
        QString href;
    };
    QList<LinkGroup> groups;
    for (auto it = block.begin(); !it.atEnd(); ++it) {
        const QTextFragment frag = it.fragment();
        if (!frag.isValid())
            continue;
        QString txt = frag.text();
        txt.replace(QChar(0x2028), QChar('\n'));
        const QTextCharFormat fmt = frag.charFormat();
        const QString href = fmt.isAnchor() ? fmt.anchorHref().trimmed() : QString();
        if (!groups.isEmpty() && groups.last().href == href)
            groups.last().text += txt;
        else
            groups << LinkGroup{txt, href};
    }

    QString out;
    for (const auto &g : groups) {
        if (!g.href.isEmpty()) {
            const QString trimmedText = g.text.trimmed();
            QString cleanHref = g.href;
            if (cleanHref.endsWith('/'))
                cleanHref.chop(1);
            QString cleanText = trimmedText;
            if (cleanText.endsWith('/'))
                cleanText.chop(1);
            if (!trimmedText.isEmpty() && cleanText.compare(cleanHref, Qt::CaseInsensitive) != 0
                && !trimmedText.contains(g.href, Qt::CaseInsensitive)) {
                out += QStringLiteral("%1 (%2)").arg(g.text, g.href);
            } else {
                out += g.text;
            }
        } else {
            out += g.text;
        }
    }
    return out;
}

} // namespace

RichTextEditor::RichTextEditor(QObject *parent) : QObject(parent) {
    m_modifyDebounceTimer.setSingleShot(true);
    m_modifyDebounceTimer.setInterval(250);
    connect(&m_modifyDebounceTimer, &QTimer::timeout, this, &RichTextEditor::flushChanges);
}

void RichTextEditor::setThemeColors(const QColor &fg, const QColor &bg, const QColor &accent,
                                    const QColor &muted, bool isLight) {
    m_fg = fg;
    m_bg = bg;
    m_accent = accent;
    m_muted = muted;
    m_isLight = isLight;
    applyDocumentStyleSheet();
}

void RichTextEditor::applyDocumentStyleSheet() {
    if (!m_doc)
        return;
    const QString css = QStringLiteral(
        "a { color: %1; text-decoration: underline; } "
        "blockquote { margin-left: 16px; color: %2; } "
        "code, pre { font-family: monospace; }")
        .arg(m_accent.name(QColor::HexRgb), m_muted.name(QColor::HexRgb));
    m_doc->setDefaultStyleSheet(css);
}

void RichTextEditor::attach(QQuickTextDocument *quickDoc) {
    if (m_doc) {
        disconnect(m_doc, nullptr, this, nullptr);
    }
    m_doc = quickDoc ? quickDoc->textDocument() : nullptr;
    if (!m_doc)
        return;

    applyDocumentStyleSheet();
    connect(m_doc, &QTextDocument::contentsChange, this, &RichTextEditor::onContentsChange);
    connect(m_doc, &QTextDocument::contentsChanged, this, &RichTextEditor::onContentsChanged);

    if (!m_pendingLoadHtml.isNull()) {
        const QString toLoad = m_pendingLoadHtml;
        m_pendingLoadHtml.clear();
        setHtmlContent(toLoad, true);
    } else {
        refreshFormatState();
    }
}

void RichTextEditor::updateCursor(int cursorPosition, int selectionStart, int selectionEnd) {
    if (m_cursorPos == cursorPosition && m_selStart == selectionStart && m_selEnd == selectionEnd)
        return;
    const bool moved = (m_cursorPos != cursorPosition);
    m_cursorPos = cursorPosition;
    m_selStart = selectionStart;
    m_selEnd = selectionEnd;
    if (moved || m_selStart != m_selEnd)
        m_hasPendingFormat = false;
    refreshFormatState();
}

bool RichTextEditor::looksLikeHtml(const QString &text) {
    static const QRegularExpression htmlTagRe(
        R"re(<\s*(?:p|div|br|a|b|strong|i|em|u|s|del|strike|code|pre|ul|ol|li|blockquote|span|h[1-6]|html|body)\b[^>]*>)re",
        QRegularExpression::CaseInsensitiveOption);
    return htmlTagRe.match(text).hasMatch();
}

QString RichTextEditor::normalizeLinkUrl(const QString &rawUrl) {
    const QString trimmed = rawUrl.trimmed();
    if (trimmed.isEmpty())
        return {};
    const QString lower = trimmed.toLower();
    if (lower.startsWith("javascript:") || lower.startsWith("vbscript:") || lower.startsWith("data:"))
        return {};
    if (lower.startsWith("http://") || lower.startsWith("https://")
        || lower.startsWith("mailto:") || lower.startsWith("tel:")) {
        return trimmed;
    }
    if (trimmed.contains('@') && !trimmed.contains('/') && !trimmed.contains(' '))
        return QStringLiteral("mailto:") + trimmed;
    return QStringLiteral("https://") + trimmed;
}

QString RichTextEditor::prepareHtmlForEditor(const QString &htmlOrPlain, bool isLightTheme,
                                             const QString &accentHex, const QString &mutedHex) {
    if (htmlOrPlain.isEmpty())
        return {};

    QString html;
    if (looksLikeHtml(htmlOrPlain)) {
        const auto sanitized = HtmlSanitizer::sanitize(htmlOrPlain);
        html = stripUnsafeEditorStyles(sanitized.sanitizedHtml, isLightTheme);
    } else {
        html = HtmlSanitizer::composeTextToHtml(htmlOrPlain);
        if (html.isEmpty())
            html = HtmlSanitizer::plainTextToHtml(htmlOrPlain);
    }

    // Inject link/quote style hint so Qt's HTML parser colors links cleanly on load.
    const QString styleTag = QStringLiteral(
        "<style>a { color: %1; text-decoration: underline; } "
        "blockquote { margin-left: 16px; color: %2; } "
        "code, pre { font-family: monospace; }</style>")
        .arg(accentHex, mutedHex);

    if (html.contains("<head", Qt::CaseInsensitive)) {
        const int headEnd = html.indexOf("</head>", 0, Qt::CaseInsensitive);
        if (headEnd >= 0) {
            html.insert(headEnd, styleTag);
            return html;
        }
    }
    return styleTag + html;
}

void RichTextEditor::setHtmlContent(const QString &htmlOrPlain, bool clearUndo) {
    m_modifyDebounceTimer.stop();
    m_dirtyExport = false;
    if (!m_doc) {
        m_pendingLoadHtml = htmlOrPlain;
        return;
    }
    m_loading = true;
    m_hasPendingFormat = false;
    applyDocumentStyleSheet();
    const QString prepared = prepareHtmlForEditor(
        htmlOrPlain, m_isLight, m_accent.name(QColor::HexRgb), m_muted.name(QColor::HexRgb));
    if (prepared.isEmpty())
        m_doc->clear();
    else
        m_doc->setHtml(prepared);

    // Tag imported blockquotes and code spans with custom properties so round-tripping is exact.
    QTextCursor c(m_doc);
    for (QTextBlock blk = m_doc->begin(); blk.isValid(); blk = blk.next()) {
        if (!blk.textList() && blk.blockFormat().leftMargin() >= 12.0) {
            c.setPosition(blk.position());
            QTextBlockFormat bf = blk.blockFormat();
            bf.setProperty(kQuoteProp, true);
            c.setBlockFormat(bf);
        }
    }
    if (clearUndo)
        m_doc->clearUndoRedoStacks();
    m_loading = false;
    m_cursorPos = 0;
    m_selStart = 0;
    m_selEnd = 0;
    refreshFormatState();
}

bool RichTextEditor::isQuoteBlock(const QTextBlock &block) const {
    if (block.textList())
        return false;
    const QTextBlockFormat bf = block.blockFormat();
    return bf.boolProperty(kQuoteProp) || bf.leftMargin() >= 12.0
           || bf.intProperty(QTextFormat::BlockQuoteLevel) > 0;
}

bool RichTextEditor::isCodeFormat(const QTextCharFormat &fmt) const {
    if (fmt.boolProperty(kCodeProp))
        return true;
    if (fmt.fontFixedPitch())
        return true;
    const QStringList fams = fmt.fontFamilies().toStringList();
    for (const QString &f : fams) {
        if (f.contains("mono", Qt::CaseInsensitive)
            || f.contains("courier", Qt::CaseInsensitive)
            || f.contains("consolas", Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

QString RichTextEditor::exportCleanHtml() const {
    if (!m_doc)
        return {};
    if (m_doc->toPlainText().trimmed().isEmpty())
        return {};

    auto codeCheck = [this](const QTextCharFormat &fmt) { return isCodeFormat(fmt); };

    QStringList out;
    QString openListTag;
    bool inQuote = false;
    QStringList quoteLines;

    auto flushQuote = [&]() {
        if (!inQuote)
            return;
        out << QStringLiteral("<blockquote style=\"margin:8px 0;padding-left:12px;border-left:2px solid #888;\">%1</blockquote>")
                   .arg(quoteLines.join(QStringLiteral("<br>")));
        quoteLines.clear();
        inQuote = false;
    };
    auto flushList = [&]() {
        if (openListTag.isEmpty())
            return;
        out << QStringLiteral("</%1>").arg(openListTag);
        openListTag.clear();
    };

    for (QTextBlock block = m_doc->begin(); block.isValid(); block = block.next()) {
        const QString inner = formatBlockInnerHtml(block, codeCheck);

        if (QTextList *list = block.textList()) {
            flushQuote();
            const auto st = list->format().style();
            const QString tag = (st == QTextListFormat::ListDecimal
                                 || st == QTextListFormat::ListLowerAlpha
                                 || st == QTextListFormat::ListUpperAlpha
                                 || st == QTextListFormat::ListLowerRoman
                                 || st == QTextListFormat::ListUpperRoman)
                                    ? QStringLiteral("ol")
                                    : QStringLiteral("ul");
            if (openListTag != tag) {
                flushList();
                openListTag = tag;
                out << QStringLiteral("<%1>").arg(tag);
            }
            out << QStringLiteral("<li>%1</li>").arg(inner.isEmpty() ? QStringLiteral("<br>") : inner);
            continue;
        }

        flushList();

        if (isQuoteBlock(block)) {
            inQuote = true;
            quoteLines << inner;
            continue;
        }

        flushQuote();

        const int heading = block.blockFormat().headingLevel();
        if (heading >= 1 && heading <= 6) {
            out << QStringLiteral("<h%1>%2</h%1>").arg(heading).arg(inner.isEmpty() ? QStringLiteral("<br>") : inner);
        } else if (inner.isEmpty()) {
            out << QStringLiteral("<p><br></p>");
        } else {
            out << QStringLiteral("<p>%1</p>").arg(inner);
        }
    }

    flushQuote();
    flushList();
    return out.join('\n');
}

QString RichTextEditor::exportPlainText() const {
    if (!m_doc)
        return {};
    QStringList lines;
    for (QTextBlock block = m_doc->begin(); block.isValid(); block = block.next()) {
        const QString txt = formatBlockPlainText(block);
        if (QTextList *list = block.textList()) {
            const auto st = list->format().style();
            const bool ordered = (st == QTextListFormat::ListDecimal
                                  || st == QTextListFormat::ListLowerAlpha
                                  || st == QTextListFormat::ListUpperAlpha
                                  || st == QTextListFormat::ListLowerRoman
                                  || st == QTextListFormat::ListUpperRoman);
            if (ordered)
                lines << QStringLiteral("%1. %2").arg(list->itemNumber(block) + 1).arg(txt);
            else
                lines << QStringLiteral("- %1").arg(txt);
        } else if (isQuoteBlock(block)) {
            lines << (txt.trimmed().isEmpty() ? QStringLiteral(">") : (QStringLiteral("> ") + txt));
        } else {
            lines << txt;
        }
    }
    return lines.join('\n');
}

QTextCursor RichTextEditor::makeCursor() const {
    QTextCursor c(m_doc);
    if (!m_doc)
        return c;
    const int maxPos = std::max(0, m_doc->characterCount() - 1);
    const int s = std::clamp(m_selStart, 0, maxPos);
    const int e = std::clamp(m_selEnd, 0, maxPos);
    if (s != e) {
        c.setPosition(s);
        c.setPosition(e, QTextCursor::KeepAnchor);
    } else {
        c.setPosition(std::clamp(m_cursorPos, 0, maxPos));
    }
    return c;
}

bool RichTextEditor::findLinkAtPosition(int pos, int *startOut, int *endOut,
                                        QString *hrefOut, QString *textOut) const {
    if (!m_doc)
        return false;
    const int maxPos = std::max(0, m_doc->characterCount() - 1);
    const int clamped = std::clamp(pos, 0, maxPos);
    const QTextBlock block = m_doc->findBlock(clamped);
    if (!block.isValid())
        return false;

    auto anchorAt = [&](int p) -> QString {
        if (p < block.position() || p >= block.position() + block.length())
            return {};
        QTextCursor tc(m_doc);
        tc.setPosition(std::min(p + 1, maxPos));
        const QTextCharFormat fmt = tc.charFormat();
        return fmt.isAnchor() ? fmt.anchorHref().trimmed() : QString();
    };

    QString targetHref = anchorAt(clamped);
    int probe = clamped;
    if (targetHref.isEmpty() && clamped > block.position()) {
        targetHref = anchorAt(clamped - 1);
        probe = clamped - 1;
    }
    if (targetHref.isEmpty())
        return false;

    int start = probe;
    while (start > block.position() && anchorAt(start - 1) == targetHref)
        --start;
    int end = probe + 1;
    const int blockEnd = block.position() + block.length() - 1;
    while (end < blockEnd && anchorAt(end) == targetHref)
        ++end;

    if (startOut)
        *startOut = start;
    if (endOut)
        *endOut = end;
    if (hrefOut)
        *hrefOut = targetHref;
    if (textOut) {
        QTextCursor tc(m_doc);
        tc.setPosition(start);
        tc.setPosition(end, QTextCursor::KeepAnchor);
        *textOut = tc.selectedText();
    }
    return true;
}

void RichTextEditor::applyToggleCharFormat(std::function<void(QTextCharFormat &)> mutator, bool pendingToggleOnly) {
    if (!m_doc)
        return;
    QTextCursor c = makeCursor();
    QTextCharFormat fmt;
    mutator(fmt);

    if (c.hasSelection()) {
        m_applyingInternal = true;
        c.mergeCharFormat(fmt);
        m_applyingInternal = false;
        m_hasPendingFormat = false;
        refreshFormatState();
        emitModifiedNow();
        return;
    }

    // No selection: if cursor is strictly inside a word (not at word boundary), toggle that word.
    if (!pendingToggleOnly) {
        QTextCursor wordCheck = c;
        wordCheck.select(QTextCursor::WordUnderCursor);
        const int ws = wordCheck.selectionStart();
        const int we = wordCheck.selectionEnd();
        if (wordCheck.hasSelection() && c.position() > ws && c.position() < we) {
            m_applyingInternal = true;
            wordCheck.mergeCharFormat(fmt);
            m_applyingInternal = false;
            m_hasPendingFormat = false;
            refreshFormatState();
            emitModifiedNow();
            return;
        }
    }

    // Otherwise store pending format for the next typed characters.
    if (!m_hasPendingFormat) {
        m_pendingFormat = c.charFormat();
        m_hasPendingFormat = true;
    }
    mutator(m_pendingFormat);
    refreshFormatState();
}

void RichTextEditor::toggleBold() {
    const bool next = !m_bold;
    applyToggleCharFormat([next](QTextCharFormat &f) {
        f.setFontWeight(next ? QFont::Bold : QFont::Normal);
    }, false);
}

void RichTextEditor::toggleItalic() {
    const bool next = !m_italic;
    applyToggleCharFormat([next](QTextCharFormat &f) {
        f.setFontItalic(next);
    }, false);
}

void RichTextEditor::toggleUnderline() {
    const bool next = !m_underline;
    applyToggleCharFormat([next](QTextCharFormat &f) {
        f.setFontUnderline(next);
    }, false);
}

void RichTextEditor::toggleStrikethrough() {
    const bool next = !m_strikethrough;
    applyToggleCharFormat([next](QTextCharFormat &f) {
        f.setFontStrikeOut(next);
    }, false);
}

void RichTextEditor::toggleInlineCode() {
    const bool next = !m_inlineCode;
    applyToggleCharFormat([next](QTextCharFormat &f) {
        if (next) {
            const QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
            f.setFontFamilies({mono.family(), QStringLiteral("monospace")});
            f.setFontFixedPitch(true);
            f.setProperty(kCodeProp, true);
        } else {
            f.clearProperty(QTextFormat::FontFamilies);
            f.setFontFixedPitch(false);
            f.setProperty(kCodeProp, false);
        }
    }, false);
}

void RichTextEditor::toggleListStyle(QTextListFormat::Style style) {
    if (!m_doc)
        return;
    QTextCursor c = makeCursor();
    m_applyingInternal = true;
    c.beginEditBlock();

    const int startPos = c.hasSelection() ? c.selectionStart() : c.position();
    const int endPos = c.hasSelection() ? c.selectionEnd() : c.position();
    QTextBlock firstBlk = m_doc->findBlock(startPos);
    QTextBlock lastBlk = m_doc->findBlock(endPos);

    bool allAlreadyStyle = true;
    for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
        QTextList *lst = b.textList();
        if (!lst || lst->format().style() != style) {
            allAlreadyStyle = false;
            break;
        }
        if (b == lastBlk)
            break;
    }

    if (allAlreadyStyle) {
        for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
            if (QTextList *lst = b.textList())
                lst->remove(b);
            QTextCursor bc(b);
            QTextBlockFormat bf = b.blockFormat();
            bf.setIndent(0);
            bc.setBlockFormat(bf);
            if (b == lastBlk)
                break;
        }
    } else {
        // Remove quote formatting if converting to list.
        for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
            if (isQuoteBlock(b)) {
                QTextCursor bc(b);
                QTextBlockFormat bf = b.blockFormat();
                bf.setLeftMargin(0);
                bf.setProperty(kQuoteProp, false);
                bc.setBlockFormat(bf);
            }
            if (b == lastBlk)
                break;
        }
        QTextListFormat listFmt;
        listFmt.setStyle(style);
        c.createList(listFmt);
    }

    c.endEditBlock();
    m_applyingInternal = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::toggleBulletList() {
    toggleListStyle(QTextListFormat::ListDisc);
}

void RichTextEditor::toggleNumberedList() {
    toggleListStyle(QTextListFormat::ListDecimal);
}

void RichTextEditor::toggleBlockquote() {
    if (!m_doc)
        return;
    QTextCursor c = makeCursor();
    m_applyingInternal = true;
    c.beginEditBlock();

    const int startPos = c.hasSelection() ? c.selectionStart() : c.position();
    const int endPos = c.hasSelection() ? c.selectionEnd() : c.position();
    QTextBlock firstBlk = m_doc->findBlock(startPos);
    QTextBlock lastBlk = m_doc->findBlock(endPos);

    bool allQuoted = true;
    for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
        if (!isQuoteBlock(b)) {
            allQuoted = false;
            break;
        }
        if (b == lastBlk)
            break;
    }

    for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
        if (!allQuoted) {
            if (QTextList *lst = b.textList())
                lst->remove(b);
        }
        QTextCursor bc(b);
        QTextBlockFormat bf = b.blockFormat();
        if (allQuoted) {
            bf.setLeftMargin(0);
            bf.setProperty(kQuoteProp, false);
        } else {
            bf.setLeftMargin(16);
            bf.setProperty(kQuoteProp, true);
        }
        bc.setBlockFormat(bf);
        if (b == lastBlk)
            break;
    }

    c.endEditBlock();
    m_applyingInternal = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::applyLink(const QString &url, const QString &displayText) {
    if (!m_doc)
        return;
    const QString normUrl = normalizeLinkUrl(url);
    if (normUrl.isEmpty())
        return;

    QTextCursor c = makeCursor();
    m_applyingInternal = true;
    c.beginEditBlock();

    if (!c.hasSelection()) {
        int ls = 0, le = 0;
        if (findLinkAtPosition(c.position(), &ls, &le, nullptr, nullptr)) {
            c.setPosition(ls);
            c.setPosition(le, QTextCursor::KeepAnchor);
        }
    }

    QTextCharFormat linkFmt = c.hasSelection() ? c.charFormat() : QTextCharFormat();
    linkFmt.setAnchor(true);
    linkFmt.setAnchorHref(normUrl);
    linkFmt.setForeground(QBrush(m_accent));
    linkFmt.setFontUnderline(true);

    const QString existingSel = c.selectedText();
    const QString label = !displayText.trimmed().isEmpty()
                              ? displayText.trimmed()
                              : (!existingSel.trimmed().isEmpty() ? existingSel.trimmed() : normUrl);

    int endPosAfter = c.selectionStart();
    if (c.hasSelection() && label == existingSel.trimmed()) {
        // Trim any accidental leading/trailing whitespace out of the link span so surrounding spaces stay unlinked.
        int leadSpaces = 0;
        while (leadSpaces < existingSel.size() && existingSel.at(leadSpaces).isSpace())
            ++leadSpaces;
        int trailSpaces = 0;
        while (trailSpaces < existingSel.size() - leadSpaces
               && existingSel.at(existingSel.size() - 1 - trailSpaces).isSpace()) {
            ++trailSpaces;
        }
        const int linkStart = c.selectionStart() + leadSpaces;
        const int linkEnd = c.selectionEnd() - trailSpaces;
        if (linkEnd > linkStart) {
            c.setPosition(linkStart);
            c.setPosition(linkEnd, QTextCursor::KeepAnchor);
            c.mergeCharFormat(linkFmt);
            endPosAfter = linkEnd;
        } else {
            c.insertText(label, linkFmt);
            endPosAfter = c.position();
        }
    } else {
        c.insertText(label, linkFmt);
        endPosAfter = c.position();
    }

    // Prepare plain non-link pending format so typing after the link doesn't stay trapped in the link.
    QTextCharFormat plainFmt;
    plainFmt.setAnchor(false);
    plainFmt.setAnchorHref(QString());
    plainFmt.setFontUnderline(false);
    plainFmt.clearForeground();
    m_pendingFormat = plainFmt;
    m_hasPendingFormat = true;

    c.endEditBlock();
    m_applyingInternal = false;

    m_cursorPos = endPosAfter;
    m_selStart = endPosAfter;
    m_selEnd = endPosAfter;
    emit cursorMovedByEditor(endPosAfter);
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::removeLink() {
    if (!m_doc)
        return;
    QTextCursor c = makeCursor();
    if (!c.hasSelection()) {
        int ls = 0, le = 0;
        if (!findLinkAtPosition(c.position(), &ls, &le, nullptr, nullptr))
            return;
        c.setPosition(ls);
        c.setPosition(le, QTextCursor::KeepAnchor);
    }

    m_applyingInternal = true;
    QTextCharFormat clearFmt;
    clearFmt.setAnchor(false);
    clearFmt.setAnchorHref(QString());
    clearFmt.setFontUnderline(false);
    clearFmt.clearForeground();
    c.mergeCharFormat(clearFmt);
    m_applyingInternal = false;
    m_hasPendingFormat = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::clearFormatting() {
    if (!m_doc)
        return;
    QTextCursor c = makeCursor();
    m_applyingInternal = true;
    c.beginEditBlock();

    if (c.hasSelection()) {
        QTextCharFormat plain;
        c.setCharFormat(plain);
    }

    const int startPos = c.hasSelection() ? c.selectionStart() : c.position();
    const int endPos = c.hasSelection() ? c.selectionEnd() : c.position();
    QTextBlock firstBlk = m_doc->findBlock(startPos);
    QTextBlock lastBlk = m_doc->findBlock(endPos);
    for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
        if (QTextList *lst = b.textList())
            lst->remove(b);
        QTextCursor bc(b);
        QTextBlockFormat bf;
        bc.setBlockFormat(bf);
        if (b == lastBlk)
            break;
    }

    c.endEditBlock();
    m_applyingInternal = false;
    m_hasPendingFormat = true;
    m_pendingFormat = QTextCharFormat();
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::undo() {
    if (!m_doc || !m_doc->isUndoAvailable())
        return;
    m_applyingInternal = true;
    m_doc->undo();
    m_applyingInternal = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::redo() {
    if (!m_doc || !m_doc->isRedoAvailable())
        return;
    m_applyingInternal = true;
    m_doc->redo();
    m_applyingInternal = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::flushChanges() {
    m_modifyDebounceTimer.stop();
    if (!m_dirtyExport || !m_doc || m_loading)
        return;
    m_dirtyExport = false;
    refreshFormatState();
    emitModifiedNow();
}

void RichTextEditor::onContentsChange(int position, int charsRemoved, int charsAdded) {
    Q_UNUSED(charsRemoved);
    if (m_loading || m_applyingInternal || !m_doc || charsAdded <= 0)
        return;

    // Never mutate QTextDocument synchronously inside contentsChange (Qt forbids re-entrant
    // edit blocks inside finishEdit(), which can corrupt IME / speech-to-text / paste commits).
    if (m_hasPendingFormat) {
        const QTextCharFormat fmtToApply = m_pendingFormat;
        m_hasPendingFormat = false;
        const int start = position;
        const int count = charsAdded;
        QMetaObject::invokeMethod(this, [this, start, count, fmtToApply]() {
            if (!m_doc || m_loading || m_applyingInternal)
                return;
            const int maxPos = std::max(0, m_doc->characterCount() - 1);
            if (start < 0 || start >= maxPos)
                return;
            const int end = std::min(start + count, maxPos);
            if (end <= start)
                return;
            m_applyingInternal = true;
            QTextCursor c(m_doc);
            c.setPosition(start);
            c.setPosition(end, QTextCursor::KeepAnchor);
            c.mergeCharFormat(fmtToApply);
            m_applyingInternal = false;
            refreshFormatState();
        }, Qt::QueuedConnection);
        return;
    }

    // If user typed a single space or newline right at the end of a hyperlink, clear link format
    // asynchronously after Qt's current edit block finishes.
    if (charsAdded == 1) {
        const QChar ch = m_doc->characterAt(position);
        if (ch == QChar(' ') || ch == QChar('\t')) {
            const int start = position;
            QMetaObject::invokeMethod(this, [this, start]() {
                if (!m_doc || m_loading || m_applyingInternal)
                    return;
                const int maxPos = std::max(0, m_doc->characterCount() - 1);
                if (start < 0 || start >= maxPos)
                    return;
                QTextCursor c(m_doc);
                c.setPosition(start);
                c.setPosition(start + 1, QTextCursor::KeepAnchor);
                if (c.charFormat().isAnchor()) {
                    m_applyingInternal = true;
                    QTextCharFormat plain;
                    plain.setAnchor(false);
                    plain.setAnchorHref(QString());
                    plain.setFontUnderline(false);
                    plain.clearForeground();
                    c.mergeCharFormat(plain);
                    m_applyingInternal = false;
                    refreshFormatState();
                }
            }, Qt::QueuedConnection);
        }
    }
}

void RichTextEditor::onContentsChanged() {
    if (m_loading || m_applyingInternal)
        return;
    m_dirtyExport = true;
    m_modifyDebounceTimer.start();
}

void RichTextEditor::refreshFormatState() {
    if (!m_doc)
        return;
    const QTextCursor c = makeCursor();
    const QTextCharFormat fmt = m_hasPendingFormat ? m_pendingFormat : c.charFormat();
    const QTextBlock block = c.block();
    QTextList *list = block.textList();

    m_bold = fmt.fontWeight() >= QFont::Bold;
    m_italic = fmt.fontItalic();
    m_strikethrough = fmt.fontStrikeOut();
    m_inlineCode = isCodeFormat(fmt);

    QString href, linkText;
    if (findLinkAtPosition(c.position(), nullptr, nullptr, &href, &linkText)) {
        m_currentLinkHref = href;
        m_currentLinkText = linkText;
    } else {
        m_currentLinkHref.clear();
        m_currentLinkText.clear();
    }
    m_underline = fmt.fontUnderline() && m_currentLinkHref.isEmpty();

    m_bulletList = false;
    m_numberedList = false;
    if (list) {
        const auto st = list->format().style();
        if (st == QTextListFormat::ListDecimal || st == QTextListFormat::ListLowerAlpha
            || st == QTextListFormat::ListUpperAlpha || st == QTextListFormat::ListLowerRoman
            || st == QTextListFormat::ListUpperRoman) {
            m_numberedList = true;
        } else {
            m_bulletList = true;
        }
    }
    m_blockquote = isQuoteBlock(block);
    m_selectedText = c.hasSelection() ? c.selectedText() : QString();
    emit cursorFormatChanged();
}

void RichTextEditor::emitModifiedNow() {
    if (!m_doc || m_loading)
        return;
    m_modifyDebounceTimer.stop();
    m_dirtyExport = false;
    emit documentModified(exportCleanHtml(), exportPlainText());
}
