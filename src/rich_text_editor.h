#pragma once

#include <QColor>
#include <QObject>
#include <QPointer>
#include <QQuickTextDocument>
#include <QString>
#include <QTextCharFormat>
#include <QTextDocument>
#include <QTimer>

class RichTextEditor : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool bold READ bold NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool italic READ italic NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool underline READ underline NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool strikethrough READ strikethrough NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool inlineCode READ inlineCode NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool bulletList READ bulletList NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool numberedList READ numberedList NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool blockquote READ blockquote NOTIFY cursorFormatChanged)
    Q_PROPERTY(QString currentLinkHref READ currentLinkHref NOTIFY cursorFormatChanged)
    Q_PROPERTY(QString currentLinkText READ currentLinkText NOTIFY cursorFormatChanged)
    Q_PROPERTY(QString selectedText READ selectedText NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY cursorFormatChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY cursorFormatChanged)

public:
    explicit RichTextEditor(QObject *parent = nullptr);

    void setThemeColors(const QColor &fg, const QColor &bg, const QColor &accent, const QColor &muted, bool isLight);

    bool bold() const { return m_bold; }
    bool italic() const { return m_italic; }
    bool underline() const { return m_underline; }
    bool strikethrough() const { return m_strikethrough; }
    bool inlineCode() const { return m_inlineCode; }
    bool bulletList() const { return m_bulletList; }
    bool numberedList() const { return m_numberedList; }
    bool blockquote() const { return m_blockquote; }
    QString currentLinkHref() const { return m_currentLinkHref; }
    QString currentLinkText() const { return m_currentLinkText; }
    QString selectedText() const { return m_selectedText; }
    bool canUndo() const { return m_doc && m_doc->isUndoAvailable(); }
    bool canRedo() const { return m_doc && m_doc->isRedoAvailable(); }

    Q_INVOKABLE void attach(QQuickTextDocument *quickDoc);
    Q_INVOKABLE void updateCursor(int cursorPosition, int selectionStart, int selectionEnd);
    Q_INVOKABLE void setHtmlContent(const QString &htmlOrPlain, bool clearUndo = true);
    Q_INVOKABLE void flushChanges();
    Q_INVOKABLE QString exportCleanHtml() const;
    Q_INVOKABLE QString exportPlainText() const;

    Q_INVOKABLE void toggleBold();
    Q_INVOKABLE void toggleItalic();
    Q_INVOKABLE void toggleUnderline();
    Q_INVOKABLE void toggleStrikethrough();
    Q_INVOKABLE void toggleInlineCode();
    Q_INVOKABLE void toggleBulletList();
    Q_INVOKABLE void toggleNumberedList();
    Q_INVOKABLE void toggleBlockquote();
    Q_INVOKABLE void applyLink(const QString &url, const QString &displayText = {});
    Q_INVOKABLE void removeLink();
    Q_INVOKABLE void clearFormatting();
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();

    static QString normalizeLinkUrl(const QString &rawUrl);
    static QString prepareHtmlForEditor(const QString &htmlOrPlain, bool isLightTheme,
                                        const QString &accentHex, const QString &mutedHex);
    static bool looksLikeHtml(const QString &text);

signals:
    void cursorFormatChanged();
    void documentModified(const QString &cleanHtml, const QString &plainText);
    void cursorMovedByEditor(int newCursorPosition);

private slots:
    void onContentsChange(int position, int charsRemoved, int charsAdded);
    void onContentsChanged();

private:
    void applyDocumentStyleSheet();
    QTextCursor makeCursor() const;
    bool findLinkAtPosition(int pos, int *startOut, int *endOut, QString *hrefOut, QString *textOut) const;
    void applyToggleCharFormat(std::function<void(QTextCharFormat &)> mutator, bool pendingToggleOnly);
    void toggleListStyle(QTextListFormat::Style style);
    void refreshFormatState();
    void emitModifiedNow();
    bool isQuoteBlock(const QTextBlock &block) const;
    bool isCodeFormat(const QTextCharFormat &fmt) const;

    QPointer<QTextDocument> m_doc;
    QColor m_fg = QColor("#e6e6e9");
    QColor m_bg = QColor("#0e0e10");
    QColor m_accent = QColor("#FFD60A");
    QColor m_muted = QColor("#8b93a6");
    bool m_isLight = false;

    int m_cursorPos = 0;
    int m_selStart = 0;
    int m_selEnd = 0;

    bool m_bold = false;
    bool m_italic = false;
    bool m_underline = false;
    bool m_strikethrough = false;
    bool m_inlineCode = false;
    bool m_bulletList = false;
    bool m_numberedList = false;
    bool m_blockquote = false;
    QString m_currentLinkHref;
    QString m_currentLinkText;
    QString m_selectedText;

    bool m_hasPendingFormat = false;
    QTextCharFormat m_pendingFormat;
    bool m_loading = false;
    bool m_applyingInternal = false;
    bool m_dirtyExport = false;
    QTimer m_modifyDebounceTimer;
    QString m_pendingLoadHtml;
};
