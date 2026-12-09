#pragma once

#include "mime_codec.h"

#include <QHash>
#include <QString>

struct HtmlSanitizeResult {
    QString sanitizedHtml;
    bool hasRemoteImages = false;
};

class HtmlSanitizer {
public:
    static HtmlSanitizeResult sanitize(const QString &rawHtml,
                                       const QHash<QString, MimeInlinePart> &inlineParts = {});

    static QString wrapForViewer(const QString &sanitizedFragmentOrHtml,
                                 const QString &fgHex,
                                 const QString &bgHex,
                                 const QString &accentHex,
                                 const QString &mutedHex,
                                 int fontSizePx = 14);

    static QString htmlToPlainText(const QString &html);
    static QString plainTextToHtml(const QString &text);
    static QString composeTextToHtml(const QString &plainText);
};
