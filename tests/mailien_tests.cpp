#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QUrlQuery>
#include <QtTest>

#include "backend.h"
#include "caldav_provider.h"
#include "calendar_types.h"
#include "carddav_provider.h"
#include "cloud_crypto.h"
#include "contact_types.h"
#include "db_store.h"
#include "demo_seed.h"
#include "desktop_integration.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "google_calendar_provider.h"
#include "google_contacts_provider.h"
#include "html_sanitizer.h"
#include "ical_codec.h"
#include "imap_client.h"
#include "jmap_provider.h"
#include "mcp_server.h"
#include "mcp_transport.h"
#include "mime_codec.h"
#include "otp_detector.h"
#include "phase2_manager.h"
#include "phase2_models.h"
#include "scam_shield.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "theme.h"
#include "translator.h"
#include "tray_service.h"
#include "vcard_codec.h"
#include "web_interceptor.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

class MiniHttpServer : public QTcpServer {
public:
    struct Req {
        QString method;
        QString path;
        QByteArray body;
        QHash<QByteArray, QByteArray> headers;
        QByteArray header(const QByteArray &name) const { return headers.value(name.toLower()); }
    };
    struct Resp {
        int status = 200;
        QByteArray body;
        QByteArray contentType = "application/json";
        QList<QPair<QByteArray, QByteArray>> headers;
    };
    std::function<QPair<int, QByteArray>(const Req &)> handler;
    std::function<Resp(const Req &)> richHandler;
    QList<Req> requests;

    bool start() { return listen(QHostAddress::LocalHost, 0); }

protected:
    void incomingConnection(qintptr handle) override {
        auto *sock = new QTcpSocket(this);
        sock->setSocketDescriptor(handle);
        auto buf = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        connect(sock, &QTcpSocket::readyRead, this, [this, sock, buf, handled] {
            if (*handled)
                return;
            *buf += sock->readAll();
            const int hdrEnd = buf->indexOf("\r\n\r\n");
            if (hdrEnd < 0)
                return;
            const QByteArray hdrs = buf->left(hdrEnd);
            const QList<QByteArray> hdrLines = hdrs.split('\n');
            int contentLen = 0;
            QHash<QByteArray, QByteArray> parsedHeaders;
            for (int i = 1; i < hdrLines.size(); ++i) {
                const QByteArray line = hdrLines.at(i).trimmed();
                const int colon = line.indexOf(':');
                if (colon <= 0)
                    continue;
                const QByteArray key = line.left(colon).trimmed().toLower();
                const QByteArray val = line.mid(colon + 1).trimmed();
                parsedHeaders.insert(key, val);
                if (key == "content-length")
                    contentLen = val.toInt();
            }
            if (buf->size() < hdrEnd + 4 + contentLen)
                return;
            *handled = true;

            const QByteArray first = hdrLines.value(0).trimmed();
            const QList<QByteArray> parts = first.split(' ');
            Req req;
            req.method = QString::fromLatin1(parts.value(0));
            req.path = QString::fromLatin1(parts.value(1));
            req.body = buf->mid(hdrEnd + 4, contentLen);
            req.headers = parsedHeaders;
            requests << req;

            Resp resp;
            if (richHandler) {
                resp = richHandler(req);
            } else if (handler) {
                const auto simple = handler(req);
                resp.status = simple.first;
                resp.body = simple.second;
            } else {
                resp.status = 200;
                resp.body = "{}";
            }

            auto reasonForStatus = [](int s) -> QByteArray {
                switch (s) {
                case 200: return "OK";
                case 201: return "Created";
                case 202: return "Accepted";
                case 204: return "No Content";
                case 207: return "Multi-Status";
                case 301: return "Moved Permanently";
                case 302: return "Found";
                case 401: return "Unauthorized";
                case 402: return "Payment Required";
                case 403: return "Forbidden";
                case 404: return "Not Found";
                case 409: return "Conflict";
                case 412: return "Precondition Failed";
                case 429: return "Too Many Requests";
                case 500: return "Internal Server Error";
                case 503: return "Service Unavailable";
                default: return "OK";
                }
            };

            QByteArray wire = "HTTP/1.1 " + QByteArray::number(resp.status) + " "
                              + reasonForStatus(resp.status) + "\r\n";
            if (!resp.contentType.isEmpty() && resp.status != 204)
                wire += "Content-Type: " + resp.contentType + "\r\n";
            for (const auto &h : resp.headers)
                wire += h.first + ": " + h.second + "\r\n";
            wire += "Content-Length: " + QByteArray::number(resp.body.size()) + "\r\n";
            wire += "Connection: close\r\n\r\n";
            wire += resp.body;
            sock->write(wire);
            sock->flush();
            sock->disconnectFromHost();
        });
        connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
    }
};

QObject *findQmlObject(QObject *root, const QString &objectName) {
    if (!root)
        return nullptr;
    QSet<QObject *> visited;
    QList<QObject *> queue{root};
    while (!queue.isEmpty()) {
        QObject *cur = queue.takeFirst();
        if (!cur || visited.contains(cur))
            continue;
        visited.insert(cur);
        if (cur->objectName() == objectName)
            return cur;
        for (QObject *c : cur->children())
            queue.append(c);
        if (auto *item = qobject_cast<QQuickItem *>(cur)) {
            for (QQuickItem *ci : item->childItems())
                queue.append(ci);
        }
        const QVariant contentVar = cur->property("contentItem");
        if (auto *ci = contentVar.value<QObject *>())
            queue.append(ci);
    }
    return nullptr;
}

} // namespace

class TestUrlCapture : public QObject {
    Q_OBJECT
public:
    QStringList opened;
public slots:
    void handle(const QUrl &url) { opened << url.toString(); }
};

class MailienTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePaletteAndModes() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));
        QVERIFY(write(dir.path() + "/shell.toml", "[font]\nbase-size = 15\nfamily = \"JetBrainsMono\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
        QCOMPARE(theme.textSize(), 15);
        QCOMPARE(theme.fontMono(), QString("JetBrainsMono"));

        theme.setThemeMode("dark");
        QVERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#0E1016"));
        theme.setThemeMode("light");
        QVERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#FAFAF7"));
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void dbStoreSchemaLabelsAndFts() {
        DbStore db(":memory:");
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));

        AccountRecord fm;
        fm.id = "acc1";
        fm.provider = "fastmail_jmap";
        fm.displayName = "Maya";
        fm.email = "maya@fastmail.example";
        fm.serverUrl = "https://api.fastmail.com/jmap/session";
        QVERIFY(db.upsertAccount(fm));

        QList<MailboxRecord> boxes{
            {"acc1::mb::in", "acc1", "in", "Inbox", "Inbox", {}, "inbox", {}, 0, 0, 0},
            {"acc1::mb::ar", "acc1", "ar", "Archive", "Archive", {}, "archive", {}, 1, 0, 0},
            {"acc1::mb::tr", "acc1", "tr", "Trash", "Trash", {}, "trash", {}, 2, 0, 0},
            {"acc1::mb::wk", "acc1", "wk", "Work", "Work", {}, {}, "#6C9EFF", 10, 0, 0},
            {"acc1::mb::rel", "acc1", "rel", "Releases", "Work / Releases", "wk", {}, "#8BCBB1", 11, 0, 0},
        };
        QVERIFY(db.upsertMailboxes("acc1", boxes, true));
        const auto mbs = db.mailboxes("acc1");
        QCOMPARE(mbs.size(), 5);
        QCOMPARE(mbs.last().depth, 1);

        MessageRecord m1;
        m1.accountId = "acc1";
        m1.remoteId = "m1";
        m1.remoteThreadId = "t1";
        m1.fromName = "Alice";
        m1.fromEmail = "alice@nordic-dev.example";
        m1.to = {{"Maya", "maya@fastmail.example"}};
        m1.subject = "Fastmail JMAP Labels v0.4";
        m1.bodyText = "Testing multi-label archive and FTS5 punctuation search!";
        m1.dateMs = 10000;
        m1.isRead = false;
        m1.remoteMailboxIds = {"in", "wk", "rel"};
        QVERIFY(db.upsertMessagesBatch("acc1", {m1}));

        QCOMPARE(db.queryThreads("unified:inbox").size(), 1);
        QCOMPARE(db.queryThreads("mailbox:acc1::mb::rel").size(), 1);
        // Safe FTS search with @ and - punctuation
        QCOMPARE(db.queryThreads("unified:inbox", "all", "alice@nordic-dev.example v0.4").size(), 1);

        // Archive thread locally: keeps custom labels (wk, rel), removes inbox, leaves unified:inbox, appears in unified:archive
        QVERIFY(db.applyLocalThreadMutation("acc1::t::t1", "archive"));
        QCOMPARE(db.queryThreads("unified:inbox").size(), 0);
        QCOMPARE(db.queryThreads("unified:archive").size(), 1);
        QCOMPARE(db.queryThreads("mailbox:acc1::mb::wk").size(), 1);
        QVERIFY(!db.searchCorrespondents("alice").isEmpty());
    }

    void mimeCodecAndSanitizer() {
        OutboundMimeInput outIn;
        outIn.from = {"Maya Lin", "maya@fastmail.example"};
        outIn.to = {{"Soren", "soren@nordic.example"}};
        outIn.subject = "Hello Café — Test";
        outIn.bodyText = "Plain body text";
        outIn.bodyHtml = "<p>Rich <b>HTML</b> body</p>";
        const QByteArray raw = MimeCodec::buildRawMime(outIn);
        const ParsedMimeMessage parsed = MimeCodec::parseMessage(raw);
        QCOMPARE(parsed.fromEmail, QString("maya@fastmail.example"));
        QCOMPARE(parsed.to.first().email, QString("soren@nordic.example"));
        QCOMPARE(parsed.subject, QString("Hello Café — Test"));
        QVERIFY(parsed.bodyText.contains("Plain body text"));
        QVERIFY(parsed.bodyHtml.contains("<b>HTML</b>"));

        QHash<QString, MimeInlinePart> cids;
        cids.insert("logo1", MimeInlinePart{"logo1", "image/png", QByteArray("PNGDATA")});
        const QString dirty = "<p><a href=\"https://example.com\">Safe Link</a></p>"
                              "<script>alert(1)</script><iframe src='https://evil.test'></iframe>"
                              "<img src=\"cid:logo1\" onload=\"evil()\">"
                              "<a href=\"javascript:alert(2)\">bad</a>";
        const auto cleanSafe = HtmlSanitizer::sanitize(dirty, cids);
        QVERIFY(!cleanSafe.sanitizedHtml.contains("<script"));
        QVERIFY(!cleanSafe.sanitizedHtml.contains("<iframe"));
        QVERIFY(!cleanSafe.sanitizedHtml.contains("onload"));
        QVERIFY(!cleanSafe.sanitizedHtml.contains("javascript:"));
        QVERIFY(cleanSafe.sanitizedHtml.contains("data:image/png;base64,"));
        QVERIFY(!cleanSafe.hasRemoteImages); // normal <a href="https://..."> does NOT trigger remote image block!

        const auto cleanRemote = HtmlSanitizer::sanitize("<img src=\"https://cdn.example/pic.jpg\">");
        QVERIFY(cleanRemote.hasRemoteImages);

        // Authored rich HTML gets a light paper canvas on dark themes; plain text uses theme bg.
        const QString wrappedRich = HtmlSanitizer::wrapForViewer("<table><tr><td>Alert</td></tr></table>", "#dfede5", "#142620", "#8bcbb1", "#91ad9f", 14);
        QVERIFY(wrappedRich.contains("#FAFAF7"));
        const QString wrappedPlain = HtmlSanitizer::wrapForViewer(HtmlSanitizer::plainTextToHtml("Hello"), "#dfede5", "#142620", "#8bcbb1", "#91ad9f", 14);
        QVERIFY(wrappedPlain.contains("#142620"));
        QVERIFY(!wrappedPlain.contains("#FAFAF7"));

        const QString composedHtml = HtmlSanitizer::composeTextToHtml(
            "Hello **bold** and *italic* <script>\n\n> quoted line");
        QVERIFY(composedHtml.contains("<strong>bold</strong>"));
        QVERIFY(composedHtml.contains("<em>italic</em>"));
        QVERIFY(composedHtml.contains("&lt;script&gt;"));
        QVERIFY(!composedHtml.contains("<script>"));
        QVERIFY(composedHtml.contains("<blockquote"));
        QVERIFY(composedHtml.contains("quoted line</blockquote>"));
        QVERIFY(!composedHtml.contains("background"));
    }

    void jmapProviderMockServerAndSyncEngine() {
        MiniHttpServer server;
        QStringList jmapMethodsSeen;
        QList<QJsonObject> emailSetPayloads;
        bool rejectNextSet = false;

        server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
            if (req.path == "/jmap/api/dl/u1/blob_logo/logo.png?type=image%2Fpng")
                return {200, QByteArray("\x89PNG\r\n\x1a\nMOCK", 12)};
            if (req.path.startsWith("/jmap/api/dl/"))
                return {404, QByteArray("Not Found: ") + req.path.toUtf8()};
            if (req.path == "/jmap/session") {
                const QString apiUrl = QString("http://127.0.0.1:%1/jmap/api").arg(server.serverPort());
                const QJsonObject sess{
                    {"apiUrl", apiUrl},
                    {"uploadUrl", apiUrl + "/upload/{accountId}"},
                    {"downloadUrl", apiUrl + "/dl/{accountId}/{blobId}/{name}?type={type}"},
                    {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u1"}}},
                    {"capabilities", QJsonObject{
                        {"urn:ietf:params:jmap:core", QJsonObject{}},
                        {"urn:ietf:params:jmap:mail", QJsonObject{}},
                        {"urn:ietf:params:jmap:submission", QJsonObject{}},
                    }},
                };
                return {200, QJsonDocument(sess).toJson()};
            }
            const auto doc = QJsonDocument::fromJson(req.body).object();
            QJsonArray resps;
            for (const auto &callV : doc.value("methodCalls").toArray()) {
                const auto call = callV.toArray();
                const QString name = call[0].toString();
                const QJsonObject args = call[1].toObject();
                const QString tag = call[2].toString();
                jmapMethodsSeen << name;

                if (name == "Mailbox/get") {
                    resps.append(QJsonArray{"Mailbox/get", QJsonObject{
                        {"accountId", "u1"},
                        {"state", "mb1"},
                        {"list", QJsonArray{
                            QJsonObject{{"id", "in"}, {"name", "Inbox"}, {"role", "inbox"}, {"sortOrder", 0}, {"unreadEmails", 1}, {"totalEmails", 2}},
                            QJsonObject{{"id", "ar"}, {"name", "Archive"}, {"role", "archive"}, {"sortOrder", 1}, {"unreadEmails", 0}, {"totalEmails", 0}},
                            QJsonObject{{"id", "tr"}, {"name", "Trash"}, {"role", "trash"}, {"sortOrder", 2}, {"unreadEmails", 0}, {"totalEmails", 0}},
                            QJsonObject{{"id", "lbl_work"}, {"name", "Work"}, {"role", QJsonValue::Null}, {"sortOrder", 10}, {"unreadEmails", 5}, {"totalEmails", 9}},
                            QJsonObject{{"id", "lbl_travel"}, {"name", "Travel"}, {"role", QJsonValue::Null}, {"sortOrder", 11}, {"unreadEmails", 3}, {"totalEmails", 4}},
                        }},
                    }, tag});
                } else if (name == "Identity/get") {
                    resps.append(QJsonArray{"Identity/get", QJsonObject{
                        {"accountId", "u1"},
                        {"list", QJsonArray{
                            QJsonObject{{"id", "id1"}, {"name", "Maya"}, {"email", "maya@fastmail.example"}},
                            QJsonObject{{"id", "id2"}, {"name", "Alias"}, {"email", "alias@fastmail.example"}},
                        }},
                    }, tag});
                } else if (name == "Email/query") {
                    const QString filterMb = args.value("filter").toObject().value("inMailbox").toString();
                    if (filterMb == "lbl_travel") {
                        resps.append(QJsonArray{"Email/query", QJsonObject{
                            {"ids", QJsonArray{"e_travel"}},
                        }, tag});
                    } else {
                        resps.append(QJsonArray{"Email/query", QJsonObject{
                            {"ids", QJsonArray{"e_labelled", "e_plain"}},
                        }, tag});
                    }
                } else if (name == "Thread/get") {
                    QJsonArray tList{
                        QJsonObject{{"id", "th_labelled"}, {"emailIds", QJsonArray{"e_labelled"}}},
                        QJsonObject{{"id", "th_plain"}, {"emailIds", QJsonArray{"e_plain"}}},
                    };
                    if (args.value("ids").toArray().contains("th_travel"))
                        tList.append(QJsonObject{{"id", "th_travel"}, {"emailIds", QJsonArray{"e_travel"}}});
                    resps.append(QJsonArray{"Thread/get", QJsonObject{{"list", tList}}, tag});
                } else if (name == "Email/get") {
                    const QJsonArray reqIds = args.value("ids").toArray();
                    QJsonArray list;
                    auto addMsg = [&](const QString &id) {
                        if (id == "e_labelled") {
                            list.append(QJsonObject{
                                {"id", "e_labelled"}, {"threadId", "th_labelled"},
                                {"mailboxIds", QJsonObject{{"in", true}, {"lbl_work", true}}},
                                {"keywords", QJsonObject{{"$seen", false}}},
                                {"subject", "Labelled Task"}, {"receivedAt", "2026-12-01T10:00:00Z"},
                                {"from", QJsonArray{QJsonObject{{"name", "Bob"}, {"email", "bob@test.example"}}}},
                                {"textBody", QJsonArray{QJsonObject{{"partId", "p1"}}}},
                                {"bodyValues", QJsonObject{{"p1", QJsonObject{{"value", "Body 1"}}}}},
                            });
                        } else if (id == "e_plain") {
                            list.append(QJsonObject{
                                {"id", "e_plain"}, {"threadId", "th_plain"},
                                {"mailboxIds", QJsonObject{{"in", true}}},
                                {"keywords", QJsonObject{{"$seen", true}}},
                                {"subject", "Unlabelled Msg"}, {"receivedAt", "2026-12-01T09:00:00Z"},
                                {"from", QJsonArray{QJsonObject{{"name", "Dan"}, {"email", "dan@test.example"}}}},
                                {"textBody", QJsonArray{QJsonObject{{"partId", "p1"}}}},
                                {"htmlBody", QJsonArray{QJsonObject{{"partId", "h1"}}}},
                                {"bodyValues", QJsonObject{
                                    {"p1", QJsonObject{{"value", "Body 2"}}},
                                    {"h1", QJsonObject{{"value", "<p>Receipt <img src=\"cid:logo.png\"/></p>"}}},
                                }},
                                {"attachments", QJsonArray{QJsonObject{
                                    {"partId", "a0"}, {"blobId", "blob_logo"}, {"name", "logo.png"},
                                    {"type", "image/png"}, {"size", 12}, {"disposition", "inline"}, {"cid", "logo.png"},
                                }}},
                            });
                        } else if (id == "e_travel") {
                            list.append(QJsonObject{
                                {"id", "e_travel"}, {"threadId", "th_travel"},
                                {"mailboxIds", QJsonObject{{"lbl_travel", true}}},
                                {"keywords", QJsonObject{{"$seen", false}}},
                                {"subject", "Flight Confirmation"}, {"receivedAt", "2026-11-01T09:00:00Z"},
                                {"from", QJsonArray{QJsonObject{{"name", "Air"}, {"email", "fly@test.example"}}}},
                                {"textBody", QJsonArray{QJsonObject{{"partId", "p1"}}}},
                                {"bodyValues", QJsonObject{{"p1", QJsonObject{{"value", "Boarding pass"}}}}},
                            });
                        }
                    };
                    for (const auto &v : reqIds)
                        addMsg(v.toString());
                    resps.append(QJsonArray{"Email/get", QJsonObject{{"state", "em1"}, {"list", list}}, tag});
                } else if (name == "Email/set") {
                    emailSetPayloads << args;
                    if (rejectNextSet) {
                        rejectNextSet = false;
                        resps.append(QJsonArray{"Email/set", QJsonObject{
                            {"accountId", "u1"},
                            {"notUpdated", QJsonObject{{"e_labelled", QJsonObject{{"type", "forbidden"}, {"description", "Read-only token"}}}}},
                        }, tag});
                    } else {
                        QJsonObject upd;
                        for (const QString &k : args.value("update").toObject().keys())
                            upd.insert(k, QJsonValue::Null);
                        resps.append(QJsonArray{"Email/set", QJsonObject{
                            {"accountId", "u1"},
                            {"updated", upd},
                            {"destroyed", args.value("destroy").toArray()},
                        }, tag});
                    }
                } else if (name == "Mailbox/changes" || name == "Email/changes") {
                    resps.append(QJsonArray{name, QJsonObject{{"newState", "s2"}, {"created", QJsonArray{}}, {"updated", QJsonArray{}}, {"destroyed", QJsonArray{}}}, tag});
                }
            }
            return {200, QJsonDocument(QJsonObject{{"methodResponses", resps}}).toJson()};
        };
        QVERIFY(server.start());

        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        AccountRecord acc;
        acc.id = "test_fm";
        acc.provider = "fastmail_jmap";
        acc.email = "maya@fastmail.example";
        acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(server.serverPort());
        QVERIFY(db.upsertAccount(acc));
        secrets.storeSecret(acc.id, "jmap_token", "fmu1-test");

        SyncEngine engine(&db, &secrets);
        auto *provider = new JmapProvider(acc, &db, &secrets);
        engine.registerProviderForTest(acc.id, provider);

        engine.syncAccount(acc.id);
        QTRY_COMPARE(db.mailboxes(acc.id).size(), 5);
        QTRY_COMPARE(db.queryThreads("mailbox:test_fm::mb::lbl_work").size(), 1);
        QCOMPARE(db.identities(acc.id).size(), 2);

        // Server unread counts must NOT be wiped to local-only counts!
        QCOMPARE(db.mailboxByRemoteId(acc.id, "lbl_work").unreadCount, 5);
        QCOMPARE(db.mailboxByRemoteId(acc.id, "lbl_travel").unreadCount, 3);

        // On-demand syncMailbox loads emails for custom labels on click!
        engine.syncMailbox(acc.id, "lbl_travel");
        QTRY_COMPARE(db.queryThreads("mailbox:test_fm::mb::lbl_travel").size(), 1);

        // Delta sync (syncChanges) refreshes server mailbox counts even when Email/changes is empty!
        db.recalculateMailboxCounts(acc.id);
        QCOMPARE(db.mailboxByRemoteId(acc.id, "lbl_travel").unreadCount, 1);
        engine.syncAccount(acc.id);
        QTRY_COMPARE(db.mailboxByRemoteId(acc.id, "lbl_travel").unreadCount, 3);

        // On-demand fetchMessageBody resolves cid: inline images into data: URIs while preserving attachments!
        QCOMPARE(db.message("test_fm::m::e_plain").attachments.size(), 1);
        bool cidResolved = false;
        engine.fetchMessageBody("test_fm::m::e_plain", [&](bool ok, const QString &) { cidResolved = ok; });
        QTRY_VERIFY(cidResolved);
        const MessageRecord updatedPlain = db.message("test_fm::m::e_plain");
        const QString expectedPngDataUri = QStringLiteral("data:image/png;base64,")
                                           + QString::fromLatin1(QByteArray("\x89PNG\r\n\x1a\nMOCK", 12).toBase64());
        QVERIFY(updatedPlain.bodyHtml.contains(expectedPngDataUri));
        QVERIFY(!updatedPlain.bodyHtml.contains("cid:logo.png"));
        QCOMPARE(updatedPlain.attachments.size(), 1);

        // 1. Archive labelled message -> removes inbox only, does NOT add archive!
        engine.queueAndExecuteMutation("test_fm::t::th_labelled", "archive");
        QTRY_COMPARE(emailSetPayloads.size(), 1);
        const QJsonObject p1 = emailSetPayloads.last().value("update").toObject().value("e_labelled").toObject();
        QVERIFY(p1.contains("mailboxIds/in"));
        QVERIFY(p1.value("mailboxIds/in").isNull());
        QVERIFY(!p1.contains("mailboxIds/ar"));

        // 2. Archive unlabelled message -> removes inbox AND adds archive (via preMailboxIds snapshot)!
        engine.queueAndExecuteMutation("test_fm::t::th_plain", "archive");
        QTRY_COMPARE(emailSetPayloads.size(), 2);
        const QJsonObject p2 = emailSetPayloads.last().value("update").toObject().value("e_plain").toObject();
        QVERIFY(p2.value("mailboxIds/in").isNull());
        QCOMPARE(p2.value("mailboxIds/ar").toBool(), true);

        // 3. Trash replaces mailboxIds with trashId!
        engine.queueAndExecuteMutation("test_fm::t::th_plain", "trash");
        QTRY_COMPARE(emailSetPayloads.size(), 3);
        const QJsonObject p3 = emailSetPayloads.last().value("update").toObject().value("e_plain").toObject();
        QCOMPARE(p3.value("mailboxIds").toObject().value("tr").toBool(), true);

        // 4. Purge destroys message!
        engine.queueAndExecuteMutation("test_fm::t::th_plain", "purge");
        QTRY_COMPARE(emailSetPayloads.size(), 4);
        QCOMPARE(emailSetPayloads.last().value("destroy").toArray().first().toString(), QString("e_plain"));

        // 5. Server rejection surfaces error via SyncEngine::mutationRejected!
        rejectNextSet = true;
        QSignalSpy rejSpy(&engine, &SyncEngine::mutationRejected);
        engine.queueAndExecuteMutation("test_fm::t::th_labelled", "star");
        QTRY_COMPARE(rejSpy.count(), 1);
        QVERIFY(rejSpy.first().at(1).toString().contains("Read-only token"));
    }

    void gmailApiProviderMockServer() {
        MiniHttpServer server;
        QList<MiniHttpServer::Req> captured;
        int gt1Attempts = 0;
        server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
            captured << req;
            if (req.path == "/profile")
                return {200, R"({"emailAddress":"maya@gmail.example","historyId":"100"})"};
            if (req.path == "/labels")
                return {200, R"({"labels":[{"id":"INBOX","name":"INBOX"},{"id":"TRASH","name":"TRASH"},{"id":"Label_1","name":"Engineering"}]})"};
            if (req.path == "/labels/INBOX")
                return {200, R"({"id":"INBOX","name":"INBOX","messagesUnread":7,"messagesTotal":42})"};
            if (req.path == "/settings/sendAs")
                return {200, R"({"sendAs":[{"sendAsEmail":"maya@gmail.example","displayName":"Maya","isDefault":true}]})"};
            if (req.path.startsWith("/threads?"))
                return {200, R"({"threads":[{"id":"gt1"}]})"};
            if (req.path.startsWith("/threads/gt1?format=full")) {
                ++gt1Attempts;
                if (gt1Attempts == 1) {
                    return {403, R"({"error":{"code":403,"message":"Quota exceeded for quota metric 'Total Query Cost'","errors":[{"reason":"rateLimitExceeded"}]}})"};
                }
                if (gt1Attempts == 2) {
                    return {429, R"({"error":{"code":429,"message":"Too Many Requests"}})"};
                }
                const QByteArray bodyB64 = QByteArray("Hello Gmail").toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
                const QJsonObject msg{
                    {"id", "gm1"}, {"threadId", "gt1"},
                    {"labelIds", QJsonArray{"INBOX", "Label_1"}},
                    {"internalDate", "1700000000000"},
                    {"snippet", "Hello Gmail"},
                    {"payload", QJsonObject{
                        {"mimeType", "text/plain"},
                        {"headers", QJsonArray{
                            QJsonObject{{"name", "From"}, {"value", "Devon <devon@test.example>"}},
                            QJsonObject{{"name", "Subject"}, {"value", "OAuth Works"}},
                        }},
                        {"body", QJsonObject{{"data", QString::fromLatin1(bodyB64)}}},
                    }},
                };
                return {200, QJsonDocument(QJsonObject{{"id", "gt1"}, {"messages", QJsonArray{msg}}}).toJson()};
            }
            if (req.path == "/threads/gt1/modify" || req.path == "/threads/gt1/trash")
                return {200, R"({"id":"gt1"})"};
            if (req.path == "/messages/send")
                return {200, R"({"id":"sent_1"})"};
            return {200, "{}"};
        };
        QVERIFY(server.start());

        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        AccountRecord acc;
        acc.id = "test_gm";
        acc.provider = "gmail_oauth";
        acc.email = "maya@gmail.example";
        acc.serverUrl = QString("http://127.0.0.1:%1").arg(server.serverPort());
        QVERIFY(db.upsertAccount(acc));
        secrets.storeSecret(acc.id, "gmail_access_token", "fake-access-token");

        GmailApiProvider gm(acc, &db, &secrets);
        bool synced = false;
        bool syncAuthErr = true;
        gm.syncInitial([&](const SyncSummary &s) {
            synced = s.ok;
            syncAuthErr = s.authError;
        });
        QTRY_VERIFY(synced);
        QVERIFY(!syncAuthErr);
        QCOMPARE(gt1Attempts, 3);
        QCOMPARE(db.mailboxes(acc.id).size(), 3);
        QCOMPARE(db.mailboxByRemoteId(acc.id, "INBOX").unreadCount, 7);
        QCOMPARE(db.queryThreads("mailbox:test_gm::mb::Label_1").size(), 1);

        // Resumed initial sync skips already-cached threads (0 extra GetThread requests)!
        bool resynced = false;
        gm.syncInitial([&](const SyncSummary &s) { resynced = s.ok; });
        QTRY_VERIFY(resynced);
        QCOMPARE(gt1Attempts, 3);
        QCOMPARE(db.mailboxByRemoteId(acc.id, "INBOX").unreadCount, 7);

        OutboxOpRecord archiveOp;
        archiveOp.opType = "archive";
        archiveOp.targetIds = {"gm1"};
        MutationOutcome out;
        bool done = false;
        gm.executeMutation(archiveOp, [&](const MutationOutcome &o) { out = o; done = true; });
        QTRY_VERIFY(done);
        QCOMPARE(out.status, MutationOutcome::Succeeded);

        bool sawModify = false;
        for (const auto &r : captured) {
            if (r.path == "/threads/gt1/modify") {
                sawModify = true;
                const auto obj = QJsonDocument::fromJson(r.body).object();
                QCOMPARE(obj.value("removeLabelIds").toArray().first().toString(), QString("INBOX"));
            }
        }
        QVERIFY(sawModify);
    }

    void gmailImapAndMutf7() {
        QCOMPARE(ImapClient::encodeMutf7("Work & Play"), QString("Work &- Play"));
        QCOMPARE(ImapClient::decodeMutf7("Work &- Play"), QString("Work & Play"));
        const QString jp = QStringLiteral("仕事");
        QCOMPARE(ImapClient::decodeMutf7(ImapClient::encodeMutf7(jp)), jp);

        const QByteArray sampleFetch = "* 1 FETCH (UID 42 FLAGS (\\Seen \\Flagged) X-GM-MSGID 123456789 X-GM-THRID 987654321 "
                                       "X-GM-LABELS (\\Inbox \"Work\" \"Projects/Mailien\") RFC822.SIZE 512)";
        const ImapFetchMessage fm = ImapClient::parseFetchLine(sampleFetch, {});
        QCOMPARE(fm.uid, quint64(42));
        QCOMPARE(fm.xGmMsgId, QString("123456789"));
        QCOMPARE(fm.xGmThrId, QString("987654321"));
        QVERIFY(fm.flags.contains("\\Seen"));
        QVERIFY(fm.gmLabels.contains("Work"));
        QVERIFY(fm.gmLabels.contains("Projects/Mailien"));
        const QStringList mapped = GmailImapProvider::mapGmLabelsToMailboxIds(fm.gmLabels, fm.flags);
        QVERIFY(mapped.contains("INBOX"));
        QVERIFY(mapped.contains("Work"));
        QVERIFY(mapped.contains("STARRED"));

        // Local mock TCP IMAP server test verifying archive (SELECT INBOX -> SEARCH -> \Deleted -> EXPUNGE)
        QTcpServer imapServer;
        QStringList commandsSeen;
        connect(&imapServer, &QTcpServer::newConnection, this, [&] {
            QTcpSocket *sock = imapServer.nextPendingConnection();
            sock->write("* OK Mock Gmail IMAP ready\r\n");
            auto buf = std::make_shared<QByteArray>();
            connect(sock, &QTcpSocket::readyRead, this, [&, sock, buf] {
                *buf += sock->readAll();
                while (true) {
                    const int nl = buf->indexOf('\n');
                    if (nl < 0)
                        break;
                    const QString line = QString::fromUtf8(buf->left(nl)).trimmed();
                    buf->remove(0, nl + 1);
                    const QString tag = line.section(' ', 0, 0);
                    const QString rest = line.section(' ', 1);
                    commandsSeen << rest;
                    if (rest.startsWith("LOGIN")) {
                        sock->write((tag + " OK [CAPABILITY IMAP4rev1 UIDPLUS MOVE X-GM-EXT-1] Logged in\r\n").toUtf8());
                    } else if (rest.startsWith("LIST")) {
                        sock->write("* LIST (\\HasNoChildren) \"/\" \"INBOX\"\r\n");
                        sock->write("* LIST (\\All) \"/\" \"[Gmail]/All Mail\"\r\n");
                        sock->write("* LIST (\\Trash) \"/\" \"[Gmail]/Trash\"\r\n");
                        sock->write("* LIST (\\HasNoChildren) \"/\" \"Work\"\r\n");
                        sock->write((tag + " OK LIST completed\r\n").toUtf8());
                    } else if (rest.startsWith("SELECT")) {
                        sock->write("* 1 EXISTS\r\n");
                        sock->write((tag + " OK [READ-WRITE] Selected\r\n").toUtf8());
                    } else if (rest.startsWith("UID SEARCH")) {
                        sock->write("* SEARCH 42\r\n");
                        sock->write((tag + " OK SEARCH completed\r\n").toUtf8());
                    } else if (rest.startsWith("UID FETCH")) {
                        const QByteArray mime = "From: Bob <bob@test.example>\r\nSubject: IMAP Test\r\n\r\nHello IMAP";
                        sock->write("* 1 FETCH (UID 42 FLAGS (\\Seen) X-GM-MSGID 111222 X-GM-THRID 333444 "
                                    "X-GM-LABELS (\\Inbox \"Work\") BODY[] {"
                                    + QByteArray::number(mime.size()) + "}\r\n" + mime + ")\r\n");
                        sock->write((tag + " OK FETCH completed\r\n").toUtf8());
                    } else if (rest.startsWith("LOGOUT")) {
                        sock->write("* BYE\r\n" + (tag + " OK LOGOUT\r\n").toUtf8());
                        sock->disconnectFromHost();
                    } else {
                        sock->write((tag + " OK Done\r\n").toUtf8());
                    }
                }
            });
        });
        QVERIFY(imapServer.listen(QHostAddress::LocalHost, 0));

        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        AccountRecord acc;
        acc.id = "test_imap";
        acc.provider = "gmail_imap";
        acc.displayName = "Maya";
        acc.email = "maya@gmail.example";
        QVERIFY(db.upsertAccount(acc));
        secrets.storeSecret(acc.id, "gmail_app_password", "abcd efgh ijkl mnop");

        GmailImapProvider imap(acc, &db, &secrets);
        imap.setEndpointsForTest("127.0.0.1", imapServer.serverPort(), false, "127.0.0.1", 0, 2);

        bool synced = false;
        imap.syncInitial([&](const SyncSummary &s) { synced = s.ok; });
        QTRY_VERIFY(synced);
        QCOMPARE(db.queryThreads("mailbox:test_imap::mb::Work").size(), 1);

        OutboxOpRecord archOp;
        archOp.opType = "archive";
        archOp.targetIds = {"111222"};
        bool mutDone = false;
        MutationOutcome mutRes;
        imap.executeMutation(archOp, [&](const MutationOutcome &o) { mutRes = o; mutDone = true; });
        QTRY_VERIFY(mutDone);
        QCOMPARE(mutRes.status, MutationOutcome::Succeeded);
        QVERIFY(commandsSeen.contains("SELECT \"INBOX\""));
        QVERIFY(commandsSeen.contains("UID STORE 42 +FLAGS.SILENT (\\Deleted)"));
        QVERIFY(commandsSeen.contains("UID EXPUNGE 42"));
    }

    void desktopIntegrationMailtoAndHyprland() {
        const MailtoData d = DesktopIntegration::parseMailtoUri(
            "mailto:alice@example.com,bob@example.com?cc=carol@example.com&subject=Hello%20Mailien&body=Hi%20there");
        QVERIFY(d.valid);
        QCOMPARE(d.to, (QStringList{"alice@example.com", "bob@example.com"}));
        QCOMPARE(d.cc, (QStringList{"carol@example.com"}));
        QCOMPARE(d.subject, QString("Hello Mailien"));
        QCOMPARE(d.body, QString("Hi there"));

        QTemporaryDir dir;
        const QString bindings = dir.filePath("bindings.lua");
        const QByteArray initial = "-- Personal bindings\no.bind(\"SUPER + R\", \"Terminal\", \"alacritty\")\n";
        QVERIFY(write(bindings, initial));

        QVERIFY(DesktopIntegration::setDefaultMailClient(true, bindings, false));
        QVERIFY(DesktopIntegration::isDefaultMailClient(bindings, false));

        QVERIFY(DesktopIntegration::setDefaultMailClient(false, bindings, false));
        QVERIFY(!DesktopIntegration::isDefaultMailClient(bindings, false));
        QFile f(bindings);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), initial);
    }

    void backendNonDemoStartupUnreadThread() {
        MiniHttpServer server;
        QStringList methodsSeen;
        server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
            if (req.path == "/jmap/api/dl/u1/blob_logo/logo.png?type=image%2Fpng")
                return {200, QByteArray("\x89PNG\r\n\x1a\nMOCK", 12)};
            if (req.path.startsWith("/jmap/api/dl/"))
                return {404, QByteArray("Not Found: ") + req.path.toUtf8()};
            if (req.path == "/jmap/session") {
                const QString apiUrl = QString("http://127.0.0.1:%1/jmap/api").arg(server.serverPort());
                const QJsonObject sess{
                    {"apiUrl", apiUrl},
                    {"uploadUrl", apiUrl + "/upload/{accountId}"},
                    {"downloadUrl", apiUrl + "/dl/{accountId}/{blobId}/{name}?type={type}"},
                    {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u1"}}},
                    {"capabilities", QJsonObject{
                        {"urn:ietf:params:jmap:core", QJsonObject{}},
                        {"urn:ietf:params:jmap:mail", QJsonObject{}},
                        {"urn:ietf:params:jmap:submission", QJsonObject{}},
                    }},
                };
                return {200, QJsonDocument(sess).toJson()};
            }
            const auto doc = QJsonDocument::fromJson(req.body).object();
            QJsonArray resps;
            for (const auto &callV : doc.value("methodCalls").toArray()) {
                const auto call = callV.toArray();
                const QString name = call[0].toString();
                const QJsonObject args = call[1].toObject();
                const QString tag = call[2].toString();
                methodsSeen << name;

                if (name == "Mailbox/get") {
                    resps.append(QJsonArray{"Mailbox/get", QJsonObject{
                        {"accountId", "u1"},
                        {"state", "mb1"},
                        {"list", QJsonArray{
                            QJsonObject{{"id", "in"}, {"name", "Inbox"}, {"role", "inbox"}, {"sortOrder", 0}, {"unreadEmails", 2}, {"totalEmails", 2}},
                            QJsonObject{{"id", "ar"}, {"name", "Archive"}, {"role", "archive"}, {"sortOrder", 1}, {"unreadEmails", 0}, {"totalEmails", 0}},
                            QJsonObject{{"id", "wk"}, {"name", "Work"}, {"role", QJsonValue::Null}, {"sortOrder", 10}, {"unreadEmails", 1}, {"totalEmails", 1}},
                        }},
                    }, tag});
                } else if (name == "Email/changes" || name == "Mailbox/changes") {
                    resps.append(QJsonArray{name, QJsonObject{{"newState", "s2"}, {"created", QJsonArray{}}, {"updated", QJsonArray{}}, {"destroyed", QJsonArray{}}}, tag});
                } else if (name == "Email/query") {
                    resps.append(QJsonArray{"Email/query", QJsonObject{{"ids", QJsonArray{"m1"}}}, tag});
                } else if (name == "Thread/get") {
                    resps.append(QJsonArray{"Thread/get", QJsonObject{{"list", QJsonArray{QJsonObject{{"id", "t1"}, {"emailIds", QJsonArray{"m1"}}}}}}, tag});
                } else if (name == "Email/get") {
                    resps.append(QJsonArray{"Email/get", QJsonObject{{"state", "em1"}, {"list", QJsonArray{}}}, tag});
                } else if (name == "Email/set") {
                    QJsonObject upd;
                    for (const QString &k : args.value("update").toObject().keys())
                        upd.insert(k, QJsonValue::Null);
                    resps.append(QJsonArray{"Email/set", QJsonObject{{"accountId", "u1"}, {"updated", upd}}, tag});
                }
            }
            return {200, QJsonDocument(QJsonObject{{"methodResponses", resps}}).toJson()};
        };
        QVERIFY(server.start());

        QTemporaryDir dir;
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        AccountRecord acc;
        acc.id = "acc_nd";
        acc.provider = "fastmail_jmap";
        acc.email = "maya@fastmail.example";
        acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(server.serverPort());
        QVERIFY(db.upsertAccount(acc));
        secrets.storeSecret(acc.id, "jmap_token", "fmu1-test");
        db.setSyncCursor(acc.id, "jmap_email_state", "em1");
        db.setSyncCursor(acc.id, "jmap_mailbox_state", "mb1");

        QList<MailboxRecord> mbs;
        MailboxRecord mbInbox;
        mbInbox.id = "acc_nd::mb::in"; mbInbox.accountId = acc.id; mbInbox.remoteId = "in";
        mbInbox.name = "Inbox"; mbInbox.fullPath = "Inbox"; mbInbox.role = "inbox"; mbInbox.unreadCount = 2; mbInbox.totalCount = 2;
        MailboxRecord mbArch;
        mbArch.id = "acc_nd::mb::ar"; mbArch.accountId = acc.id; mbArch.remoteId = "ar";
        mbArch.name = "Archive"; mbArch.fullPath = "Archive"; mbArch.role = "archive";
        MailboxRecord mbWork;
        mbWork.id = "acc_nd::mb::wk"; mbWork.accountId = acc.id; mbWork.remoteId = "wk";
        mbWork.name = "Work"; mbWork.fullPath = "Work"; mbWork.unreadCount = 1; mbWork.totalCount = 1;
        mbs << mbInbox << mbArch << mbWork;
        QVERIFY(db.upsertMailboxes(acc.id, mbs, true));

        MessageRecord m1;
        m1.accountId = acc.id;
        m1.remoteId = "m1";
        m1.remoteThreadId = "t1";
        m1.fromName = "Alice";
        m1.fromEmail = "alice@test.example";
        m1.subject = "Unread Top With CID";
        m1.bodyText = "Unread";
        m1.bodyHtml = "<p>Unread <img src=\"cid:logo.png\"/></p>";
        m1.dateMs = 20000;
        m1.isRead = false;
        m1.remoteMailboxIds = {"in", "wk"};
        AttachmentRecord att;
        att.id = "acc_nd::m::m1::a::0";
        att.messageId = "acc_nd::m::m1";
        att.partId = "a0";
        att.blobId = "blob_logo";
        att.filename = "logo.png";
        att.mimeType = "image/png";
        att.sizeBytes = 12;
        att.contentId = "logo.png";
        att.isInline = true;
        m1.attachments = {att};

        MessageRecord m2;
        m2.accountId = acc.id;
        m2.remoteId = "m2";
        m2.remoteThreadId = "t2";
        m2.fromName = "Bob";
        m2.fromEmail = "bob@test.example";
        m2.subject = "Unread Second";
        m2.bodyText = "Second body";
        m2.dateMs = 10000;
        m2.isRead = false;
        m2.remoteMailboxIds = {"in"};
        QVERIFY(db.upsertMessagesBatch(acc.id, {m1, m2}, false));

        // Constructing Backend with demoMode=false and an unread top thread previously triggered SIGSEGV!
        Backend backend(&theme, &db, &secrets, nullptr, false, false);
        QCOMPARE(backend.selectedThreadId(), QString("acc_nd::t::t1"));
        QCOMPARE(db.thread("acc_nd::t::t1").unreadCount, 0);
        QTRY_VERIFY(db.message("acc_nd::m::m1").bodyHtml.contains("data:image/png;base64,"));

        // Archiving the selected thread advances to the next unread thread without dangling threadId references.
        backend.archiveSelected();
        QCOMPARE(backend.selectedThreadId(), QString("acc_nd::t::t2"));
        QCOMPARE(db.thread("acc_nd::t::t2").unreadCount, 0);

        // Switching scope to Work label selects the archived-but-still-labelled thread cleanly.
        backend.selectScope("mailbox:acc_nd::mb::wk");
        QCOMPARE(backend.selectedThreadId(), QString("acc_nd::t::t1"));
        QTRY_VERIFY(methodsSeen.contains("Email/set"));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Verify row index >= 2 label chips render visibly (regression for Repeater index shadowing)
        auto *threadList = window->findChild<QQuickItem *>("threadList");
        if (!threadList) {
            std::function<QQuickItem *(QQuickItem *)> findItem = [&](QQuickItem *p) -> QQuickItem * {
                for (auto *c : p->childItems()) {
                    if (c->objectName() == "threadList") return c;
                    if (auto *found = findItem(c)) return found;
                }
                return nullptr;
            };
            threadList = findItem(window->contentItem());
        }
        QVERIFY(threadList);
        bool sawTravelChip = false;
        std::function<void(QQuickItem *)> scanChips = [&](QQuickItem *p) {
            if (p->property("text").toString() == "Travel" && p->isVisible())
                sawTravelChip = true;
            for (auto *c : p->childItems())
                scanChips(c);
        };
        scanChips(threadList);
        QVERIFY2(sawTravelChip, "Label chip on thread row >= 2 was hidden!");

        // Regression: HtmlWebView.qml must not reference invalid WebEngineView.html property
        QFile webQml(":/HtmlWebView.qml");
        QVERIFY(webQml.open(QIODevice::ReadOnly));
        QVERIFY(!webQml.readAll().contains("onHtmlChanged"));

        // Demo mode loaded Fastmail + Gmail threads
        const QString firstThread = backend.selectedThreadId();
        QVERIFY(!firstThread.isEmpty());
        QTest::keyClick(window, 'j');
        QTRY_VERIFY(backend.selectedThreadId() != firstThread);

        // Help popup opens on '?' and closes on Escape
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Composer opens on 'c', and typing 'z' inside To field must NOT trigger shortcuts!
        auto *composeOverlay = window->findChild<QObject *>("composeOverlay");
        QVERIFY(composeOverlay);
        QTest::keyClick(window, 'c');
        QTRY_VERIFY(backend.composeOpen());
        QTRY_VERIFY(composeOverlay->property("opened").toBool());
        QTRY_VERIFY(window->activeFocusItem() != nullptr && window->activeFocusItem()->objectName() == QString("composeToField"));
        QTest::keyClick(window, 'z');
        QTRY_COMPARE(backend.composeTo(), QString("z"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.composeOpen());
        QTRY_VERIFY(!composeOverlay->property("visible").toBool());

        // Reply opens with clean quoted HTML (no raw HTML tables) and cursor at top of composeBodyEditor
        QTest::keyClick(window, 'r');
        QTRY_VERIFY(backend.composeOpen());
        QTRY_VERIFY(composeOverlay->property("opened").toBool());
        QTRY_VERIFY(window->activeFocusItem() != nullptr && window->activeFocusItem()->objectName() == QString("composeBodyEditor"));
        QCOMPARE(window->activeFocusItem()->property("cursorPosition").toInt(), 0);
        QVERIFY(backend.composeBodyHtml().contains("wrote:"));
        QVERIFY(backend.composeBodyHtml().contains("<blockquote"));
        QVERIFY(!backend.composeBodyHtml().contains("<table"));
        QVERIFY(!backend.composeBodyHtml().contains("bgcolor"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.composeOpen());
        QTRY_VERIFY(!composeOverlay->property("visible").toBool());

        // Settings opens on Ctrl+,
        auto *settingsDialog = window->findChild<QObject *>("settingsDialog");
        QVERIFY(settingsDialog);
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(backend.settingsOpen());
        QTRY_VERIFY(settingsDialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.settingsOpen());
        QTRY_VERIFY(!settingsDialog->property("visible").toBool());

        // Verify no-op background sync does NOT reset models (prevents periodic WebEngineView flash/repaint glitch)
        auto *sbModel = qobject_cast<QAbstractItemModel *>(backend.sidebarModel());
        auto *tlModel = qobject_cast<QAbstractItemModel *>(backend.threadListModel());
        auto *tmModel = qobject_cast<QAbstractItemModel *>(backend.threadMessagesModel());
        auto *idModel = qobject_cast<QAbstractItemModel *>(backend.identitiesModel());
        auto *accModel = qobject_cast<QAbstractItemModel *>(backend.accountsModel());
        QVERIFY(sbModel && tlModel && tmModel && idModel && accModel);

        backend.selectScope("unified:inbox");
        QTRY_VERIFY(!backend.selectedThreadId().isEmpty());
        QSignalSpy sbResetSpy(sbModel, &QAbstractItemModel::modelReset);
        QSignalSpy tlResetSpy(tlModel, &QAbstractItemModel::modelReset);
        QSignalSpy tmResetSpy(tmModel, &QAbstractItemModel::modelReset);
        QSignalSpy idResetSpy(idModel, &QAbstractItemModel::modelReset);
        QSignalSpy accResetSpy(accModel, &QAbstractItemModel::modelReset);
        QSignalSpy selSpy(&backend, &Backend::selectedThreadChanged);

        emit backend.syncEngine()->accountsChanged();
        emit backend.syncEngine()->mailboxesChanged();
        emit backend.syncEngine()->threadsChanged();
        QCoreApplication::processEvents();

        QCOMPARE(sbResetSpy.count(), 0);
        QCOMPARE(tlResetSpy.count(), 0);
        QCOMPARE(tmResetSpy.count(), 0);
        QCOMPARE(idResetSpy.count(), 0);
        QCOMPARE(accResetSpy.count(), 0);
        QCOMPARE(selSpy.count(), 0);

        // Starring the selected thread updates in-place via dataChanged with 0 model resets
        QSignalSpy tmDataSpy(tmModel, &QAbstractItemModel::dataChanged);
        backend.toggleStarSelected();
        QCoreApplication::processEvents();
        QCOMPARE(tmResetSpy.count(), 0);
        QCOMPARE(tlResetSpy.count(), 0);
        QVERIFY(tmDataSpy.count() >= 1);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void icalCodecAndOccurrences() {
        // 1. Line folding / unfolding (BOM, CRLF/LF, space & tab folds, multi-byte UTF-8 boundary safety)
        const QString longSummary = QStringLiteral("SUMMARY:")
                                    + QStringLiteral("Nordic Roadmap — København Café Review 🚀 ")
                                    + QStringLiteral("with very long agenda items, deliverables, and attendees!");
        const QByteArray folded = IcalCodec::foldLine(longSummary);
        QVERIFY(folded.contains("\r\n "));
        for (const QByteArray &physLine : folded.split('\n')) {
            QByteArray stripped = physLine;
            if (stripped.endsWith('\r'))
                stripped.chop(1);
            QVERIFY2(stripped.size() <= 75, "Folded line exceeded 75 octets");
        }
        const QStringList unfolded = IcalCodec::unfoldLines("\xEF\xBB\xBF" + folded + "\r\nDESCRIPTION:Line1\r\n\tContinued\n");
        QCOMPARE(unfolded.size(), 2);
        QCOMPARE(unfolded.at(0), longSummary);
        QCOMPARE(unfolded.at(1), QString("DESCRIPTION:Line1Continued"));

        QCOMPARE(IcalCodec::escapeText("a\\b;c,d\ne\r\nf"), QString("a\\\\b\\;c\\,d\\ne\\nf"));
        QCOMPARE(IcalCodec::unescapeText("a\\\\b\\;c\\,d\\ne\\Nf\\:g"), QString("a\\b;c,d\ne\nf:g"));

        // 2. VEVENT parsing: VTIMEZONE skip, escaped text, DURATION fallback, VALARM triggers, ORGANIZER, ATTENDEEs
        const QByteArray sampleIcs =
            "BEGIN:VCALENDAR\r\n"
            "VERSION:2.0\r\n"
            "PRODID:-//Test//Test//EN\r\n"
            "BEGIN:VTIMEZONE\r\n"
            "TZID:Europe/Copenhagen\r\n"
            "BEGIN:STANDARD\r\n"
            "DTSTART:19701025T030000\r\n"
            "TZOFFSETFROM:+0200\r\n"
            "TZOFFSETTO:+0100\r\n"
            "END:STANDARD\r\n"
            "END:VTIMEZONE\r\n"
            "BEGIN:VEVENT\r\n"
            "UID:ev-cph-001@mailien.example\r\n"
            "DTSTART;TZID=Europe/Copenhagen:20261215T093000\r\n"
            "DURATION:PT1H30M\r\n"
            "SUMMARY:Q1 Planning\\, Phase 2\\; Review\r\n"
            "DESCRIPTION:Agenda:\\n1. CalDAV\\n2. Contacts\r\n"
            "LOCATION:Boardroom North\r\n"
            "STATUS:CONFIRMED\r\n"
            "ORGANIZER;CN=\"Vance, Clara\":mailto:clara@designworks.example\r\n"
            "ATTENDEE;CN=\"Maya Lin\";ROLE=REQ-PARTICIPANT;PARTSTAT=NEEDS-ACTION:mailto:maya@fastmail.example\r\n"
            "ATTENDEE;CN=Soren;ROLE=OPT-PARTICIPANT;PARTSTAT=ACCEPTED:mailto:soren@nordic.example\r\n"
            "BEGIN:VALARM\r\n"
            "ACTION:DISPLAY\r\n"
            "TRIGGER:-PT45M\r\n"
            "END:VALARM\r\n"
            "BEGIN:VALARM\r\n"
            "ACTION:DISPLAY\r\n"
            "TRIGGER:-PT15M\r\n"
            "END:VALARM\r\n"
            "END:VEVENT\r\n"
            "END:VCALENDAR\r\n";

        bool ok = false;
        const CalendarEventRecord parsed = IcalCodec::parseEvent(sampleIcs, &ok);
        QVERIFY(ok);
        QCOMPARE(parsed.uid, QString("ev-cph-001@mailien.example"));
        QCOMPARE(parsed.title, QString("Q1 Planning, Phase 2; Review"));
        QCOMPARE(parsed.description, QString("Agenda:\n1. CalDAV\n2. Contacts"));
        QCOMPARE(parsed.location, QString("Boardroom North"));
        QCOMPARE(parsed.timezone, QString("Europe/Copenhagen"));
        QVERIFY(!parsed.allDay);
        QCOMPARE(parsed.endMs - parsed.startMs, 90LL * 60LL * 1000LL);
        QCOMPARE(parsed.organizerName, QString("Vance, Clara"));
        QCOMPARE(parsed.organizerEmail, QString("clara@designworks.example"));
        QCOMPARE(parsed.attendees.size(), 2);
        QCOMPARE(parsed.attendees.at(0).email, QString("maya@fastmail.example"));
        QCOMPARE(parsed.attendees.at(0).partStat, QString("NEEDS-ACTION"));
        QCOMPARE(parsed.attendees.at(1).role, QString("OPT-PARTICIPANT"));
        QCOMPARE(parsed.attendees.at(1).partStat, QString("ACCEPTED"));
        QCOMPARE(parsed.reminderMinutes, 15); // Picks earliest/smallest non-negative VALARM trigger

        // Zero-second and multi-day VALARM triggers
        const CalendarEventRecord alarmZero = IcalCodec::parseEvent(
            "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:az\r\nDTSTART:20261215T100000Z\r\n"
            "BEGIN:VALARM\r\nTRIGGER:PT0S\r\nEND:VALARM\r\nEND:VEVENT\r\nEND:VCALENDAR", &ok);
        QVERIFY(ok);
        QCOMPARE(alarmZero.reminderMinutes, 0);

        const CalendarEventRecord alarmDay = IcalCodec::parseEvent(
            "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:ad\r\nDTSTART:20261215T100000Z\r\n"
            "BEGIN:VALARM\r\nTRIGGER:-P1D\r\nEND:VALARM\r\nEND:VEVENT\r\nEND:VCALENDAR", &ok);
        QVERIFY(ok);
        QCOMPARE(alarmDay.reminderMinutes, 1440);

        // Serialization round-trip (timed + all-day)
        CalendarEventRecord toSer = parsed;
        toSer.rrule = "FREQ=WEEKLY;BYDAY=TU;COUNT=4";
        const QByteArray serBytes = IcalCodec::serializeEvent(toSer);
        const CalendarEventRecord roundTrip = IcalCodec::parseEvent(serBytes, &ok);
        QVERIFY(ok);
        QCOMPARE(roundTrip.uid, toSer.uid);
        QCOMPARE(roundTrip.title, toSer.title);
        QCOMPARE(roundTrip.description, toSer.description);
        QCOMPARE(roundTrip.location, toSer.location);
        QCOMPARE(roundTrip.startMs, toSer.startMs);
        QCOMPARE(roundTrip.endMs, toSer.endMs);
        QCOMPARE(roundTrip.rrule, toSer.rrule);
        QCOMPARE(roundTrip.reminderMinutes, 15);
        QCOMPARE(roundTrip.attendees.size(), 2);

        CalendarEventRecord allDayEv;
        allDayEv.uid = "allday-01@mailien.example";
        allDayEv.title = "Winter Summit";
        allDayEv.allDay = true;
        allDayEv.startMs = QDate(2026, 12, 20).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        allDayEv.endMs = QDate(2026, 12, 22).startOfDay(QTimeZone::LocalTime).toMSecsSinceEpoch();
        allDayEv.reminderMinutes = -1;
        const QByteArray allDayBytes = IcalCodec::serializeEvent(allDayEv);
        QVERIFY(allDayBytes.contains("DTSTART;VALUE=DATE:20261220"));
        QVERIFY(allDayBytes.contains("DTEND;VALUE=DATE:20261222"));
        QVERIFY(!allDayBytes.contains("BEGIN:VALARM"));
        const CalendarEventRecord allDayParsed = IcalCodec::parseEvent(allDayBytes, &ok);
        QVERIFY(ok);
        QVERIFY(allDayParsed.allDay);
        QCOMPARE(allDayParsed.startMs, allDayEv.startMs);
        QCOMPARE(allDayParsed.endMs, allDayEv.endMs);

        const QByteArray multiIcs =
            "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
            "BEGIN:VEVENT\r\nUID:m1\r\nDTSTART:20261201T100000Z\r\nDTEND:20261201T110000Z\r\nSUMMARY:First\r\nEND:VEVENT\r\n"
            "BEGIN:VEVENT\r\nUID:m2\r\nDTSTART:20261202T100000Z\r\nDTEND:20261202T110000Z\r\nSUMMARY:Second\r\nEND:VEVENT\r\n"
            "END:VCALENDAR\r\n";
        const QList<CalendarEventRecord> multiParsed = IcalCodec::parseEvents(multiIcs, "acc1", "cal1");
        QCOMPARE(multiParsed.size(), 2);
        QCOMPARE(multiParsed.at(0).title, QString("First"));
        QCOMPARE(multiParsed.at(1).title, QString("Second"));
        QCOMPARE(multiParsed.at(1).accountId, QString("acc1"));
        QCOMPARE(multiParsed.at(1).calendarId, QString("cal1"));

        // 3. Invite parsing + PARTSTAT RSVP reply generation
        const QByteArray inviteIcs =
            "BEGIN:VCALENDAR\r\n"
            "VERSION:2.0\r\n"
            "METHOD:REQUEST\r\n"
            "BEGIN:VEVENT\r\n"
            "UID:inv-900@mailien.example\r\n"
            "DTSTART:20261218T140000Z\r\n"
            "DTEND:20261218T150000Z\r\n"
            "SUMMARY:Architecture Sync\r\n"
            "LOCATION:Room 4B\r\n"
            "ORGANIZER;CN=Clara Vance:mailto:clara@designworks.example\r\n"
            "ATTENDEE;CN=Maya Lin;PARTSTAT=NEEDS-ACTION:mailto:maya@fastmail.example\r\n"
            "END:VEVENT\r\n"
            "END:VCALENDAR\r\n";
        const CalendarInviteInfo invite = IcalCodec::parseInvite(inviteIcs);
        QVERIFY(invite.valid);
        QCOMPARE(invite.method, QString("REQUEST"));
        QCOMPARE(invite.uid, QString("inv-900@mailien.example"));
        QCOMPARE(invite.organizerEmail, QString("clara@designworks.example"));

        for (const QString &stat : QStringList{"ACCEPTED", "TENTATIVE", "DECLINED"}) {
            const QByteArray replyIcs = IcalCodec::buildRsvpReplyIcs(
                invite, "maya@fastmail.example", "Maya Lin", stat);
            const CalendarInviteInfo parsedReply = IcalCodec::parseInvite(replyIcs);
            QVERIFY(parsedReply.valid);
            QCOMPARE(parsedReply.method, QString("REPLY"));
            QCOMPARE(parsedReply.uid, invite.uid);
            const CalendarEventRecord replyEv = IcalCodec::parseEvent(replyIcs, &ok);
            QVERIFY(ok);
            QCOMPARE(replyEv.attendees.size(), 1);
            QCOMPARE(replyEv.attendees.first().email, QString("maya@fastmail.example"));
            QCOMPARE(replyEv.attendees.first().partStat, stat);
        }

        // 4. RRULE expansion: DAILY, WEEKLY + BYDAY, MONTHLY, YEARLY, COUNT, UNTIL, EXDATE, CANCELLED
        auto utcMs = [](int y, int m, int d, int hh, int mm) {
            return QDateTime(QDate(y, m, d), QTime(hh, mm, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        };
        const QHash<QString, QString> colors{{"cal1", "#529972"}};
        const QHash<QString, bool> readOnly{{"cal1", false}};

        // DAILY INTERVAL=2 COUNT=4, plus EXDATE skipping the 2nd date (2026-12-03)
        CalendarEventRecord dailyEv;
        dailyEv.id = "ev_daily";
        dailyEv.calendarId = "cal1";
        dailyEv.title = "Morning Run";
        dailyEv.timezone = "UTC";
        dailyEv.startMs = utcMs(2026, 12, 1, 7, 30);
        dailyEv.endMs = utcMs(2026, 12, 1, 8, 15);
        dailyEv.rrule = "FREQ=DAILY;INTERVAL=2;COUNT=4";
        dailyEv.rawIcs = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nEXDATE:20261203T073000Z\r\nEND:VEVENT\r\nEND:VCALENDAR";
        const auto dailyOccs = IcalCodec::expandOccurrences(
            {dailyEv}, colors, readOnly, utcMs(2026, 12, 1, 0, 0), utcMs(2026, 12, 31, 0, 0));
        QCOMPARE(dailyOccs.size(), 3); // Dec 1, (Dec 3 excluded), Dec 5, Dec 7
        QCOMPARE(dailyOccs.at(0).startMs, utcMs(2026, 12, 1, 7, 30));
        QCOMPARE(dailyOccs.at(1).startMs, utcMs(2026, 12, 5, 7, 30));
        QCOMPARE(dailyOccs.at(2).startMs, utcMs(2026, 12, 7, 7, 30));
        QVERIFY(dailyOccs.at(0).isRecurring);
        QCOMPARE(dailyOccs.at(0).calendarColor, QString("#529972"));

        // WEEKLY with BYDAY=MO,WE,FR and COUNT=6 starting Monday 2026-12-07
        CalendarEventRecord weeklyEv;
        weeklyEv.id = "ev_weekly";
        weeklyEv.calendarId = "cal1";
        weeklyEv.title = "Standup";
        weeklyEv.timezone = "UTC";
        weeklyEv.startMs = utcMs(2026, 12, 7, 9, 0); // Monday
        weeklyEv.endMs = utcMs(2026, 12, 7, 9, 30);
        weeklyEv.rrule = "FREQ=WEEKLY;BYDAY=MO,WE,FR;COUNT=6";
        const auto weeklyOccs = IcalCodec::expandOccurrences(
            {weeklyEv}, colors, readOnly, utcMs(2026, 12, 1, 0, 0), utcMs(2027, 1, 15, 0, 0));
        QCOMPARE(weeklyOccs.size(), 6);
        QCOMPARE(weeklyOccs.at(0).startMs, utcMs(2026, 12, 7, 9, 0));
        QCOMPARE(weeklyOccs.at(1).startMs, utcMs(2026, 12, 9, 9, 0));
        QCOMPARE(weeklyOccs.at(2).startMs, utcMs(2026, 12, 11, 9, 0));
        QCOMPARE(weeklyOccs.at(3).startMs, utcMs(2026, 12, 14, 9, 0));
        QCOMPARE(weeklyOccs.at(5).startMs, utcMs(2026, 12, 18, 9, 0));

        // WEEKLY with UNTIL (inclusive boundary check)
        CalendarEventRecord untilEv = weeklyEv;
        untilEv.id = "ev_until";
        untilEv.rrule = "FREQ=WEEKLY;BYDAY=MO,FR;UNTIL=20261214T090000Z";
        const auto untilOccs = IcalCodec::expandOccurrences(
            {untilEv}, colors, readOnly, utcMs(2026, 12, 1, 0, 0), utcMs(2027, 1, 15, 0, 0));
        QCOMPARE(untilOccs.size(), 3); // Dec 7 (Mo), Dec 11 (Fr), Dec 14 (Mo)
        QCOMPARE(untilOccs.last().startMs, utcMs(2026, 12, 14, 9, 0));

        // MONTHLY with nth weekday (2nd Tuesday) & BYMONTHDAY=-1 (month end)
        CalendarEventRecord monthlyByDay;
        monthlyByDay.id = "ev_m_byday";
        monthlyByDay.calendarId = "cal1";
        monthlyByDay.title = "Patch Tuesday";
        monthlyByDay.timezone = "UTC";
        monthlyByDay.startMs = utcMs(2026, 1, 13, 10, 0); // 2nd Tue of Jan 2026
        monthlyByDay.endMs = utcMs(2026, 1, 13, 11, 0);
        monthlyByDay.rrule = "FREQ=MONTHLY;BYDAY=2TU;COUNT=3";
        const auto mDayOccs = IcalCodec::expandOccurrences(
            {monthlyByDay}, colors, readOnly, utcMs(2026, 1, 1, 0, 0), utcMs(2026, 6, 1, 0, 0));
        QCOMPARE(mDayOccs.size(), 3);
        QCOMPARE(mDayOccs.at(0).startMs, utcMs(2026, 1, 13, 10, 0));
        QCOMPARE(mDayOccs.at(1).startMs, utcMs(2026, 2, 10, 10, 0));
        QCOMPARE(mDayOccs.at(2).startMs, utcMs(2026, 3, 10, 10, 0));

        CalendarEventRecord monthlyLastDay;
        monthlyLastDay.id = "ev_m_last";
        monthlyLastDay.calendarId = "cal1";
        monthlyLastDay.title = "Month Close";
        monthlyLastDay.timezone = "UTC";
        monthlyLastDay.startMs = utcMs(2026, 1, 31, 17, 0);
        monthlyLastDay.endMs = utcMs(2026, 1, 31, 18, 0);
        monthlyLastDay.rrule = "FREQ=MONTHLY;BYMONTHDAY=-1;COUNT=3";
        const auto mLastOccs = IcalCodec::expandOccurrences(
            {monthlyLastDay}, colors, readOnly, utcMs(2026, 1, 1, 0, 0), utcMs(2026, 6, 1, 0, 0));
        QCOMPARE(mLastOccs.size(), 3);
        QCOMPARE(mLastOccs.at(0).startMs, utcMs(2026, 1, 31, 17, 0));
        QCOMPARE(mLastOccs.at(1).startMs, utcMs(2026, 2, 28, 17, 0));
        QCOMPARE(mLastOccs.at(2).startMs, utcMs(2026, 3, 31, 17, 0));

        // YEARLY with BYMONTH + BYDAY + COUNT and CANCELLED exclusion
        CalendarEventRecord yearlyEv;
        yearlyEv.id = "ev_yearly";
        yearlyEv.calendarId = "cal1";
        yearlyEv.title = "Annual Gathering";
        yearlyEv.timezone = "UTC";
        yearlyEv.startMs = utcMs(2025, 11, 27, 12, 0);
        yearlyEv.endMs = utcMs(2025, 11, 27, 14, 0);
        yearlyEv.rrule = "FREQ=YEARLY;BYMONTH=11;BYDAY=4TH;COUNT=3";

        CalendarEventRecord cancelledEv = yearlyEv;
        cancelledEv.id = "ev_cancelled";
        cancelledEv.status = "CANCELLED";

        const auto yOccs = IcalCodec::expandOccurrences(
            {yearlyEv, cancelledEv}, colors, readOnly, utcMs(2025, 1, 1, 0, 0), utcMs(2028, 12, 31, 0, 0));
        QCOMPARE(yOccs.size(), 3);
        QCOMPARE(yOccs.at(0).startMs, utcMs(2025, 11, 27, 12, 0));
        QCOMPARE(yOccs.at(1).startMs, utcMs(2026, 11, 26, 12, 0));
        QCOMPARE(yOccs.at(2).startMs, utcMs(2027, 11, 25, 12, 0));

        // Unbounded RRULE range-jump + date-only UNTIL check
        CalendarEventRecord jumpedDaily;
        jumpedDaily.id = "ev_jump";
        jumpedDaily.calendarId = "cal1";
        jumpedDaily.title = "Jumped Daily";
        jumpedDaily.timezone = "UTC";
        jumpedDaily.startMs = utcMs(2026, 1, 1, 8, 0);
        jumpedDaily.endMs = utcMs(2026, 1, 1, 8, 30);
        jumpedDaily.rrule = "FREQ=DAILY;UNTIL=20260303";
        const auto jumpedOccs = IcalCodec::expandOccurrences(
            {jumpedDaily}, colors, readOnly, utcMs(2026, 3, 1, 0, 0), utcMs(2026, 3, 10, 0, 0));
        QCOMPARE(jumpedOccs.size(), 3); // Mar 1, Mar 2, Mar 3
        QCOMPARE(jumpedOccs.first().startMs, utcMs(2026, 3, 1, 8, 0));
        QCOMPARE(jumpedOccs.last().startMs, utcMs(2026, 3, 3, 8, 0));
    }

    void caldavAndGoogleCalendarMockServers() {
        // --- Part 1: CalDavProvider mock HTTP server ---
        {
            MiniHttpServer davServer;
            const QByteArray expectedAuth = "Basic " + QByteArray("maya@fastmail.example:app-secret-123").toBase64();
            bool allAuthMatched = true;
            QString putCreateIfMatch;
            QString putUpdateIfMatch;
            QByteArray putRsvpBody;
            QString deleteIfMatch;
            QString reportBodySeen;
            QString reportDepthSeen;
            bool force401 = false;

            davServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != expectedAuth)
                    allAuthMatched = false;
                if (force401)
                    return {401, "Unauthorized", "text/plain", {}};

                if (req.method == "PROPFIND" && req.path == "/.well-known/caldav") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\">"
                        "  <d:response>"
                        "    <d:href>/.well-known/caldav</d:href>"
                        "    <d:propstat>"
                        "      <d:prop>"
                        "        <d:current-user-principal><d:href>/dav/principals/maya/</d:href></d:current-user-principal>"
                        "      </d:prop>"
                        "      <d:status>HTTP/1.1 200 OK</d:status>"
                        "    </d:propstat>"
                        "  </d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PROPFIND" && req.path == "/dav/principals/maya/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                        "  <d:response>"
                        "    <d:href>/dav/principals/maya/</d:href>"
                        "    <d:propstat>"
                        "      <d:prop>"
                        "        <c:calendar-home-set><d:href>/dav/calendars/maya/</d:href></c:calendar-home-set>"
                        "      </d:prop>"
                        "      <d:status>HTTP/1.1 200 OK</d:status>"
                        "    </d:propstat>"
                        "  </d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PROPFIND" && req.path == "/dav/calendars/maya/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\" "
                        "xmlns:cs=\"http://calendarserver.org/ns/\" xmlns:apple=\"http://apple.com/ns/ical/\">"
                        "  <d:response>"
                        "    <d:href>/dav/calendars/maya/</d:href>"
                        "    <d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>"
                        "      <d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
                        "  </d:response>"
                        "  <d:response>"
                        "    <d:href>/dav/calendars/maya/tasks/</d:href>"
                        "    <d:propstat><d:prop>"
                        "      <d:resourcetype><d:collection/><c:calendar/></d:resourcetype>"
                        "      <d:displayname>Tasks Only</d:displayname>"
                        "      <c:supported-calendar-component-set><c:comp name=\"VTODO\"/></c:supported-calendar-component-set>"
                        "    </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
                        "  </d:response>"
                        "  <d:response>"
                        "    <d:href>/dav/calendars/maya/work/</d:href>"
                        "    <d:propstat><d:prop>"
                        "      <d:resourcetype><d:collection/><c:calendar/></d:resourcetype>"
                        "      <d:displayname>Work</d:displayname>"
                        "      <apple:calendar-color>#3B82F6FF</apple:calendar-color>"
                        "      <cs:getctag>ctag-work-1</cs:getctag>"
                        "      <c:supported-calendar-component-set><c:comp name=\"VEVENT\"/></c:supported-calendar-component-set>"
                        "      <d:current-user-privilege-set><d:privilege><d:read/></d:privilege><d:privilege><d:write/></d:privilege></d:current-user-privilege-set>"
                        "    </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
                        "  </d:response>"
                        "  <d:response>"
                        "    <d:href>/dav/calendars/maya/holidays/</d:href>"
                        "    <d:propstat><d:prop>"
                        "      <d:resourcetype><d:collection/><c:calendar/></d:resourcetype>"
                        "      <d:displayname>Holidays</d:displayname>"
                        "      <apple:calendar-color>#8B5CF6</apple:calendar-color>"
                        "      <cs:getctag>ctag-hol-1</cs:getctag>"
                        "      <d:current-user-privilege-set><d:privilege><d:read/></d:privilege></d:current-user-privilege-set>"
                        "    </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
                        "  </d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "REPORT" && req.path == "/dav/calendars/maya/work/") {
                    reportDepthSeen = QString::fromLatin1(req.header("depth"));
                    reportBodySeen = QString::fromUtf8(req.body);
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                        "  <d:response>"
                        "    <d:href>/dav/calendars/maya/work/ev-1.ics</d:href>"
                        "    <d:propstat>"
                        "      <d:prop>"
                        "        <d:getetag>\"etag-1\"</d:getetag>"
                        "        <c:calendar-data>BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\n"
                        "UID:dav-ev-1@mailien\r\nDTSTART:20261215T100000Z\r\nDTEND:20261215T110000Z\r\n"
                        "SUMMARY:CalDAV Standup\r\n"
                        "ORGANIZER;CN=Clara:mailto:clara@designworks.example\r\n"
                        "ATTENDEE;CN=Maya;PARTSTAT=NEEDS-ACTION:mailto:maya@fastmail.example\r\n"
                        "END:VEVENT\r\nEND:VCALENDAR\r\n</c:calendar-data>"
                        "      </d:prop>"
                        "      <d:status>HTTP/1.1 200 OK</d:status>"
                        "    </d:propstat>"
                        "  </d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PUT" && req.path == "/dav/calendars/maya/work/new-ev-1@mailien.ics") {
                    putCreateIfMatch = QString::fromLatin1(req.header("if-match"));
                    return {201, {}, "text/plain", {{"ETag", "\"etag-created-1\""}}};
                }

                if (req.method == "PUT" && req.path == "/dav/calendars/maya/work/ev-1.ics") {
                    if (req.body.contains("PARTSTAT=ACCEPTED"))
                        putRsvpBody = req.body;
                    else
                        putUpdateIfMatch = QString::fromLatin1(req.header("if-match"));
                    return {204, {}, {}, {{"ETag", "\"etag-updated-2\""}}};
                }

                if (req.method == "DELETE" && req.path == "/dav/calendars/maya/work/ev-1.ics") {
                    deleteIfMatch = QString::fromLatin1(req.header("if-match"));
                    return {204, {}, {}, {}};
                }

                return {404, "Not Found", "text/plain", {}};
            };
            QVERIFY(davServer.start());

            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "acc_caldav";
            acc.provider = "fastmail_jmap";
            acc.displayName = "Maya Lin";
            acc.email = "maya@fastmail.example";
            acc.caldavUrl = QString("http://127.0.0.1:%1").arg(davServer.serverPort());
            secrets.storeSecret(acc.id, "fastmail_app_password", "app-secret-123");

            CalDavProvider caldav(acc, &secrets);

            // 1. Discover principal -> calendar-home -> list calendars
            bool calDone = false, calOk = false, calAuthErr = true;
            QList<CalendarRecord> cals;
            caldav.syncCalendars([&](bool ok, const QList<CalendarRecord> &list, const QString &, bool authErr) {
                calOk = ok; cals = list; calAuthErr = authErr; calDone = true;
            });
            QTRY_VERIFY(calDone);
            QVERIFY(calOk);
            QVERIFY(!calAuthErr);
            QVERIFY(allAuthMatched);
            QCOMPARE(cals.size(), 2); // VTODO-only collection skipped
            QCOMPARE(cals.at(0).name, QString("Work"));
            QCOMPARE(cals.at(0).color, QString("#3B82F6"));
            QCOMPARE(cals.at(0).ctag, QString("ctag-work-1"));
            QVERIFY(!cals.at(0).readOnly);
            QVERIFY(cals.at(0).isDefault);
            QCOMPARE(cals.at(1).name, QString("Holidays"));
            QVERIFY(cals.at(1).readOnly);

            const CalendarRecord workCal = cals.at(0);

            // 2. REPORT calendar-query
            bool evDone = false, evOk = false;
            QList<CalendarEventRecord> events;
            const qint64 rStart = QDateTime(QDate(2026, 12, 1), QTime(0, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            const qint64 rEnd = QDateTime(QDate(2026, 12, 31), QTime(0, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            caldav.syncEvents(workCal, rStart, rEnd, [&](bool ok, const QList<CalendarEventRecord> &list, const QString &, bool) {
                evOk = ok; events = list; evDone = true;
            });
            QTRY_VERIFY(evDone);
            QVERIFY(evOk);
            QCOMPARE(reportDepthSeen, QString("1"));
            QVERIFY(reportBodySeen.contains("calendar-query"));
            QVERIFY(reportBodySeen.contains("time-range"));
            QCOMPARE(events.size(), 1);
            QCOMPARE(events.first().uid, QString("dav-ev-1@mailien"));
            QCOMPARE(events.first().etag, QString("\"etag-1\""));
            QCOMPARE(events.first().rsvpStatus, QString("NEEDS-ACTION"));

            // 3. PUT create
            CalendarEventRecord newEv;
            newEv.uid = "new-ev-1@mailien";
            newEv.title = "Release Sync";
            newEv.startMs = rStart + 3600000;
            newEv.endMs = rStart + 7200000;
            bool createDone = false, createOk = false;
            CalendarEventRecord created;
            caldav.upsertEvent(workCal, newEv, [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                createOk = ok; created = saved; createDone = true;
            });
            QTRY_VERIFY(createDone);
            QVERIFY(createOk);
            QVERIFY(putCreateIfMatch.isEmpty());
            QVERIFY(created.remoteId.endsWith("/dav/calendars/maya/work/new-ev-1@mailien.ics"));
            QCOMPARE(created.etag, QString("\"etag-created-1\""));

            // 4. PUT update (verifies If-Match)
            CalendarEventRecord toUpdate = events.first();
            toUpdate.title = "CalDAV Standup (Updated)";
            bool updDone = false, updOk = false;
            CalendarEventRecord updated;
            caldav.upsertEvent(workCal, toUpdate, [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                updOk = ok; updated = saved; updDone = true;
            });
            QTRY_VERIFY(updDone);
            QVERIFY(updOk);
            QCOMPARE(putUpdateIfMatch, QString("\"etag-1\""));
            QCOMPARE(updated.etag, QString("\"etag-updated-2\""));

            // 5. RSVP update via CalDAV PUT
            bool rsvpDone = false, rsvpOk = false;
            CalendarEventRecord rsvpSaved;
            caldav.respondToInvite(workCal, updated, "ACCEPTED", [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                rsvpOk = ok; rsvpSaved = saved; rsvpDone = true;
            });
            QTRY_VERIFY(rsvpDone);
            QVERIFY(rsvpOk);
            QCOMPARE(rsvpSaved.rsvpStatus, QString("ACCEPTED"));
            QVERIFY(putRsvpBody.contains("PARTSTAT=ACCEPTED"));

            // 6. DELETE
            bool delDone = false, delOk = false;
            caldav.deleteEvent(workCal, rsvpSaved, [&](bool ok, const QString &, bool) {
                delOk = ok; delDone = true;
            });
            QTRY_VERIFY(delDone);
            QVERIFY(delOk);
            QCOMPARE(deleteIfMatch, QString("\"etag-updated-2\""));

            // 7. Auth failure (401)
            force401 = true;
            bool authTestDone = false, authTestOk = true, authTestAuthErr = false;
            caldav.syncCalendars([&](bool ok, const QList<CalendarRecord> &, const QString &, bool authErr) {
                authTestOk = ok; authTestAuthErr = authErr; authTestDone = true;
            });
            QTRY_VERIFY(authTestDone);
            QVERIFY(!authTestOk);
            QVERIFY(authTestAuthErr);
            QVERIFY(allAuthMatched);

            // 8. Bare-hex colors & HTTP 401 candidate-username fallback
            MiniHttpServer fbServer;
            const QByteArray expectedLoginAuth = "Basic " + QByteArray("login@custom.example:app-secret-123").toBase64();
            int unauthorizedCount = 0;
            fbServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != expectedLoginAuth) {
                    ++unauthorizedCount;
                    return {401, "Unauthorized", "text/plain", {}};
                }
                if (req.method == "PROPFIND" && req.path == "/.well-known/caldav") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                        "  <d:response><d:href>/.well-known/caldav</d:href><d:propstat><d:prop>"
                        "    <c:calendar-home-set><d:href>/dav/calendars/custom/</d:href></c:calendar-home-set>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }
                if (req.method == "PROPFIND" && req.path == "/dav/calendars/custom/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\" xmlns:apple=\"http://apple.com/ns/ical/\">"
                        "  <d:response><d:href>/dav/calendars/custom/personal/</d:href><d:propstat><d:prop>"
                        "    <d:resourcetype><d:collection/><c:calendar/></d:resourcetype>"
                        "    <d:displayname>Personal</d:displayname>"
                        "    <apple:calendar-color>14a434</apple:calendar-color>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "  <d:response><d:href>/dav/calendars/custom/holidays/</d:href><d:propstat><d:prop>"
                        "    <d:resourcetype><d:collection/><c:calendar/></d:resourcetype>"
                        "    <d:displayname>Holidays</d:displayname>"
                        "    <apple:calendar-color>e73359ff</apple:calendar-color>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }
                return {404, "Not Found", "text/plain", {}};
            };
            QVERIFY(fbServer.start());

            AccountRecord fbAcc;
            fbAcc.id = "acc_caldav_fb";
            fbAcc.provider = "fastmail_jmap";
            fbAcc.email = "alias@fastmail.com";
            fbAcc.caldavUrl = QString("http://127.0.0.1:%1").arg(fbServer.serverPort());
            secrets.storeSecret(fbAcc.id, "fastmail_app_password", "app-secret-123");

            CalDavProvider fbCal(fbAcc, &secrets);
            fbCal.setAuthUsernames({"alias@fastmail.com", "login@custom.example"});
            QSignalSpy resolvedSpy(&fbCal, &CalDavProvider::authUsernameResolved);

            bool fbDone = false, fbOk = false;
            QList<CalendarRecord> fbCals;
            fbCal.syncCalendars([&](bool ok, const QList<CalendarRecord> &list, const QString &, bool) {
                fbOk = ok; fbCals = list; fbDone = true;
            });
            QTRY_VERIFY(fbDone);
            QVERIFY(fbOk);
            QCOMPARE(unauthorizedCount, 1);
            QCOMPARE(fbCals.size(), 2);
            QCOMPARE(fbCals.at(0).color, QString("#14A434"));
            QCOMPARE(fbCals.at(1).color, QString("#E73359"));
            QCOMPARE(resolvedSpy.count(), 1);
            QCOMPARE(resolvedSpy.at(0).at(1).toString(), QString("login@custom.example"));
        }

        // --- Part 2: GoogleCalendarProvider mock HTTP server ---
        {
            MiniHttpServer gcalServer;
            int eventsPage1Attempts = 0;
            bool sawBearerAuth = true;
            QJsonObject createdPayload;
            QJsonObject updatedPayload;
            QJsonObject rsvpPatchPayload;
            bool deletedCalled = false;

            gcalServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != "Bearer fake-gcal-token")
                    sawBearerAuth = false;

                if (req.method == "GET" && req.path == "/users/me/calendarList") {
                    const QJsonObject body{
                        {"nextPageToken", "cal_p2"},
                        {"items", QJsonArray{
                            QJsonObject{
                                {"id", "primary"},
                                {"summary", "Maya Calendar"},
                                {"backgroundColor", "#E0A82E"},
                                {"etag", "\"cal1\""},
                                {"selected", true},
                                {"accessRole", "owner"},
                                {"primary", true},
                            },
                        }},
                    };
                    return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "GET" && req.path == "/users/me/calendarList?pageToken=cal_p2") {
                    const QJsonObject body{
                        {"items", QJsonArray{
                            QJsonObject{
                                {"id", "holidays@group.v.calendar.google.com"},
                                {"summary", "Holidays"},
                                {"backgroundColor", "#8B5CF6"},
                                {"etag", "\"cal2\""},
                                {"selected", false},
                                {"accessRole", "reader"},
                            },
                        }},
                    };
                    return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "GET" && req.path.startsWith("/calendars/primary/events?")) {
                    const QUrlQuery q(QUrl("http://localhost" + req.path));
                    const QString pt = q.queryItemValue("pageToken");
                    if (pt.isEmpty()) {
                        ++eventsPage1Attempts;
                        if (eventsPage1Attempts == 1) {
                            return {429, R"({"error":{"code":429,"message":"Too Many Requests"}})",
                                    "application/json", {{"Retry-After", "1"}}};
                        }
                        if (eventsPage1Attempts == 2) {
                            return {403, R"({"error":{"code":403,"message":"Rate Limit Exceeded","errors":[{"reason":"rateLimitExceeded"}]}})",
                                    "application/json", {}};
                        }
                        const QJsonObject body{
                            {"nextPageToken", "ev_p2"},
                            {"items", QJsonArray{
                                QJsonObject{
                                    {"id", "gev1"},
                                    {"etag", "\"ev_et1\""},
                                    {"iCalUID", "gev1@google.com"},
                                    {"summary", "Weekly Design Sync"},
                                    {"location", "Meet"},
                                    {"start", QJsonObject{{"dateTime", "2026-12-15T14:00:00Z"}, {"timeZone", "UTC"}}},
                                    {"end", QJsonObject{{"dateTime", "2026-12-15T15:00:00Z"}, {"timeZone", "UTC"}}},
                                    {"recurrence", QJsonArray{"RRULE:FREQ=WEEKLY;COUNT=3"}},
                                    {"organizer", QJsonObject{{"displayName", "Clara"}, {"email", "clara@designworks.example"}}},
                                    {"attendees", QJsonArray{
                                        QJsonObject{{"email", "maya@gmail.example"}, {"displayName", "Maya"}, {"responseStatus", "needsAction"}, {"self", true}},
                                    }},
                                    {"reminders", QJsonObject{{"useDefault", false}, {"overrides", QJsonArray{QJsonObject{{"method", "popup"}, {"minutes", 10}}}}}},
                                },
                            }},
                        };
                        return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                    }
                    if (pt == "ev_p2") {
                        const QJsonObject body{
                            {"items", QJsonArray{
                                QJsonObject{
                                    {"id", "gev2"},
                                    {"etag", "\"ev_et2\""},
                                    {"iCalUID", "gev2@google.com"},
                                    {"summary", "Nordic Summit"},
                                    {"start", QJsonObject{{"date", "2026-12-20"}}},
                                    {"end", QJsonObject{{"date", "2026-12-21"}}},
                                },
                            }},
                        };
                        return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                    }
                }

                if (req.method == "POST" && req.path == "/calendars/primary/events") {
                    createdPayload = QJsonDocument::fromJson(req.body).object();
                    QJsonObject resp = createdPayload;
                    resp["id"] = "gev_created_1";
                    resp["etag"] = "\"et_new\"";
                    return {200, QJsonDocument(resp).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "PATCH" && req.path == "/calendars/primary/events/gev_created_1") {
                    const QJsonObject obj = QJsonDocument::fromJson(req.body).object();
                    if (obj.contains("attendees") && !obj.contains("summary")) {
                        rsvpPatchPayload = obj;
                        QJsonObject resp{
                            {"id", "gev_created_1"},
                            {"etag", "\"et_rsvp\""},
                            {"summary", "Created Event"},
                            {"start", QJsonObject{{"dateTime", "2026-12-16T10:00:00Z"}}},
                            {"end", QJsonObject{{"dateTime", "2026-12-16T11:00:00Z"}}},
                            {"attendees", obj.value("attendees")},
                        };
                        return {200, QJsonDocument(resp).toJson(QJsonDocument::Compact), "application/json", {}};
                    }
                    updatedPayload = obj;
                    QJsonObject resp = obj;
                    resp["id"] = "gev_created_1";
                    resp["etag"] = "\"et_upd\"";
                    return {200, QJsonDocument(resp).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "DELETE" && req.path == "/calendars/primary/events/gev_created_1") {
                    deletedCalled = true;
                    return {204, {}, {}, {}};
                }

                if (req.method == "DELETE" && req.path == "/calendars/primary/events/always_429")
                    return {429, R"({"error":{"code":429,"message":"Quota exceeded"}})", "application/json", {}};

                return {404, R"({"error":{"code":404,"message":"Not found"}})", "application/json", {}};
            };
            QVERIFY(gcalServer.start());

            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "acc_gcal";
            acc.provider = "gmail_oauth";
            acc.displayName = "Maya Gmail";
            acc.email = "maya@gmail.example";
            secrets.storeSecret(acc.id, "gmail_access_token", "fake-gcal-token");

            GoogleCalendarProvider gcal(acc, &secrets);
            gcal.setApiBase(QString("http://127.0.0.1:%1").arg(gcalServer.serverPort()));

            // 1. Paginated calendarList
            bool calsDone = false, calsOk = false;
            QList<CalendarRecord> cals;
            gcal.syncCalendars([&](bool ok, const QList<CalendarRecord> &list, const QString &, bool) {
                calsOk = ok; cals = list; calsDone = true;
            });
            QTRY_VERIFY(calsDone);
            QVERIFY(calsOk);
            QCOMPARE(cals.size(), 2);
            QVERIFY(cals.at(0).isDefault);
            QVERIFY(!cals.at(0).readOnly);
            QCOMPARE(cals.at(0).color, QString("#E0A82E"));
            QVERIFY(cals.at(1).readOnly);
            QVERIFY(!cals.at(1).visible);

            const CalendarRecord primaryCal = cals.at(0);

            // 2. Paginated events with 429 retry backoff
            bool evDone = false, evOk = false;
            QList<CalendarEventRecord> evs;
            const qint64 tMin = QDateTime(QDate(2026, 12, 1), QTime(0, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            const qint64 tMax = QDateTime(QDate(2026, 12, 31), QTime(0, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            gcal.syncEvents(primaryCal, tMin, tMax, [&](bool ok, const QList<CalendarEventRecord> &list, const QString &, bool) {
                evOk = ok; evs = list; evDone = true;
            });
            QTRY_VERIFY(evDone);
            QVERIFY(evOk);
            QCOMPARE(eventsPage1Attempts, 3); // 429 -> 403 rateLimitExceeded -> 200 OK
            QCOMPARE(evs.size(), 2);
            QCOMPARE(evs.at(0).rrule, QString("FREQ=WEEKLY;COUNT=3"));
            QCOMPARE(evs.at(0).reminderMinutes, 10);
            QCOMPARE(evs.at(0).rsvpStatus, QString("NEEDS-ACTION"));
            QVERIFY(evs.at(1).allDay);

            // 3. Create (POST)
            CalendarEventRecord toCreate;
            toCreate.title = "Created Event";
            toCreate.startMs = QDateTime(QDate(2026, 12, 16), QTime(10, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            toCreate.endMs = QDateTime(QDate(2026, 12, 16), QTime(11, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            toCreate.reminderMinutes = 15;
            bool postDone = false, postOk = false;
            CalendarEventRecord postSaved;
            gcal.upsertEvent(primaryCal, toCreate, [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                postOk = ok; postSaved = saved; postDone = true;
            });
            QTRY_VERIFY(postDone);
            QVERIFY(postOk);
            QCOMPARE(createdPayload.value("summary").toString(), QString("Created Event"));
            QCOMPARE(postSaved.remoteId, QString("gev_created_1"));
            QCOMPARE(postSaved.etag, QString("\"et_new\""));

            // 4. Update (PATCH)
            postSaved.title = "Updated Event";
            bool patchDone = false, patchOk = false;
            CalendarEventRecord patchSaved;
            gcal.upsertEvent(primaryCal, postSaved, [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                patchOk = ok; patchSaved = saved; patchDone = true;
            });
            QTRY_VERIFY(patchDone);
            QVERIFY(patchOk);
            QCOMPARE(updatedPayload.value("summary").toString(), QString("Updated Event"));
            QCOMPARE(patchSaved.etag, QString("\"et_upd\""));

            // 5. Attendee RSVP PATCH
            bool rsvpDone = false, rsvpOk = false;
            CalendarEventRecord rsvpSaved;
            gcal.respondToInvite(primaryCal, patchSaved, "TENTATIVE", [&](bool ok, const CalendarEventRecord &saved, const QString &, bool) {
                rsvpOk = ok; rsvpSaved = saved; rsvpDone = true;
            });
            QTRY_VERIFY(rsvpDone);
            QVERIFY(rsvpOk);
            QCOMPARE(rsvpSaved.rsvpStatus, QString("TENTATIVE"));
            const QJsonArray sentAttendees = rsvpPatchPayload.value("attendees").toArray();
            QCOMPARE(sentAttendees.size(), 1);
            QCOMPARE(sentAttendees.first().toObject().value("responseStatus").toString(), QString("tentative"));
            QCOMPARE(sentAttendees.first().toObject().value("self").toBool(), true);

            // 6. Delete
            bool delDone = false, delOk = false;
            gcal.deleteEvent(primaryCal, rsvpSaved, [&](bool ok, const QString &, bool) {
                delOk = ok; delDone = true;
            });
            QTRY_VERIFY(delDone);
            QVERIFY(delOk);
            QVERIFY(deletedCalled);

            // 7. 429 exhaustion after max retry attempts (non-auth error)
            CalendarEventRecord exhaustEv;
            exhaustEv.remoteId = "always_429";
            bool exDone = false, exOk = true, exAuthErr = true;
            gcal.deleteEvent(primaryCal, exhaustEv, [&](bool ok, const QString &, bool authErr) {
                exOk = ok; exAuthErr = authErr; exDone = true;
            });
            QTRY_VERIFY(exDone);
            QVERIFY(!exOk);
            QVERIFY(!exAuthErr);
            QVERIFY(sawBearerAuth);
        }

        // --- Part 3: Phase2Manager surfaces Google insufficient-scope errors when Calendar activates or Sync runs ---
        {
            QTemporaryDir scopeDir;
            QVERIFY(scopeDir.isValid());

            MiniHttpServer scopeServer;
            scopeServer.richHandler = [](const MiniHttpServer::Req &) -> MiniHttpServer::Resp {
                return {403,
                        "{\"error\":{\"code\":403,\"message\":\"Request had insufficient authentication scopes.\","
                        "\"status\":\"PERMISSION_DENIED\",\"details\":[{\"reason\":\"ACCESS_TOKEN_SCOPE_INSUFFICIENT\"}]}}",
                        "application/json",
                        {}};
            };
            QVERIFY(scopeServer.start());

            DbStore scopeDb(scopeDir.filePath("scope.db"));
            QVERIFY(scopeDb.open());

            AccountRecord gmAcc;
            gmAcc.id = "test_scope_gm";
            gmAcc.provider = "gmail_oauth";
            gmAcc.displayName = "Maya";
            gmAcc.email = "maya@example.com";
            gmAcc.status = "ok";
            QVERIFY(scopeDb.upsertAccount(gmAcc));

            InMemorySecretStore scopeSecrets;
            scopeSecrets.storeSecret(gmAcc.id, "gmail_access_token", "ya29.mail-only");

            SyncEngine syncEng(&scopeDb, &scopeSecrets);
            Phase2Manager mgr(&scopeDb, &scopeSecrets, &syncEng, false);
            auto *gcalMock = new GoogleCalendarProvider(gmAcc, &scopeSecrets);
            gcalMock->setApiBase(QString("http://127.0.0.1:%1").arg(scopeServer.serverPort()));
            mgr.registerProvidersForTest(gmAcc.id, gcalMock, nullptr);

            QSignalSpy bannerSpy(&mgr, &Phase2Manager::errorBannerRequested);
            mgr.syncAll(false);
            QTRY_VERIFY(!mgr.calendarSyncing());
            QCOMPARE(bannerSpy.count(), 0); // silent on Mail tab during startup

            mgr.setActiveModule(1);
            QCOMPARE(bannerSpy.count(), 1);
            QCOMPARE(bannerSpy.last().at(0).toString(), gmAcc.id);
            QVERIFY(bannerSpy.last().at(1).toString().contains("Reconnect"));
            QCOMPARE(bannerSpy.last().at(2).toBool(), true);

            mgr.syncCalendarsNow();
            QTRY_COMPARE(bannerSpy.count(), 2);
            QCOMPARE(bannerSpy.last().at(2).toBool(), true);
        }
    }

    void vcardCodecAndCarddavGoogleContacts() {
        // --- Part 1: VCardCodec 3.0 & 4.0, Quoted-Printable, PHOTO, folding/escaping ---
        {
            const QByteArray v3Bytes =
                "BEGIN:VCARD\r\n"
                "VERSION:3.0\r\n"
                "UID:vc3-100\r\n"
                "FN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:S=C3=B8ren =\r\n"
                "Lindqvist\r\n"
                "N;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:Lindqvist;S=C3=B8ren;;;\r\n"
                "EMAIL;TYPE=WORK,PREF:soren@nordic.example\r\n"
                "EMAIL;TYPE=HOME:soren@home.example\r\n"
                "TEL;TYPE=CELL,VOICE:+45 31 44 82 10\r\n"
                "item1.EMAIL:soren+alt@nordic.example\r\n"
                "item1.X-ABLABEL:_$!<Assistant>!$_\r\n"
                "ORG:Nordic Studio;Wayland\r\n"
                "TITLE:Principal Engineer\r\n"
                "BDAY:19890417\r\n"
                "NOTE;ENCODING=QUOTED-PRINTABLE:Caf=C3=A9=0ALine 2\\, ok\r\n"
                "PHOTO;ENCODING=b;TYPE=PNG:\r\n"
                " iVBORw0KGgo=\r\n"
                "END:VCARD\r\n";

            // Fold / unfold UTF-8 multi-byte safety + ISO-8859-1 Quoted-Printable
            const QByteArray longVcfLine = "NOTE:" + QByteArray("København — ").repeated(10);
            const QByteArray foldedVcf = VCardCodec::foldLine(longVcfLine, 75);
            QVERIFY(foldedVcf.contains("\r\n "));
            for (const QByteArray &phys : foldedVcf.split('\n')) {
                QByteArray cleaned = phys;
                if (cleaned.endsWith('\r'))
                    cleaned.chop(1);
                QVERIFY(cleaned.size() <= 75);
            }
            QCOMPARE(VCardCodec::unfoldLines(QString::fromUtf8(foldedVcf)), QString::fromUtf8(longVcfLine));

            const ContactRecord latin1Qp = VCardCodec::parseVcard(
                "BEGIN:VCARD\r\nVERSION:2.1\r\nFN;CHARSET=ISO-8859-1;ENCODING=QUOTED-PRINTABLE:Ren=E9 Caf=E9\r\nEND:VCARD\r\n");
            QCOMPARE(latin1Qp.displayName, QString("René Café"));

            const ContactRecord c3 = VCardCodec::parseVcard(v3Bytes);
            QCOMPARE(c3.uid, QString("vc3-100"));
            QCOMPARE(c3.displayName, QString("Søren Lindqvist"));
            QCOMPARE(c3.givenName, QString("Søren"));
            QCOMPARE(c3.familyName, QString("Lindqvist"));
            QCOMPARE(c3.emails.size(), 3);
            QCOMPARE(c3.primaryEmail(), QString("soren@nordic.example"));
            QCOMPARE(c3.emails.at(0).label, QString("work"));
            QVERIFY(c3.emails.at(0).isPrimary);
            QCOMPARE(c3.emails.at(2).label, QString("assistant"));
            QCOMPARE(c3.phones.size(), 1);
            QCOMPARE(c3.phones.first().label, QString("cell"));
            QCOMPARE(c3.organization, QString("Nordic Studio, Wayland"));
            QCOMPARE(c3.title, QString("Principal Engineer"));
            QCOMPARE(c3.birthday, QString("1989-04-17"));
            QCOMPARE(c3.notes, QString("Café\nLine 2, ok"));
            QCOMPARE(c3.photoDataUri, QString("data:image/png;base64,iVBORw0KGgo="));

            // vCard 4.0 (PREF=1, VALUE=uri TEL, yearless BDAY, data-URI PHOTO)
            const QByteArray v4Bytes =
                "BEGIN:VCARD\r\n"
                "VERSION:4.0\r\n"
                "UID:urn:uuid:vc4-200\r\n"
                "FN:Devon Park\r\n"
                "N:Park;Devon;;;\r\n"
                "EMAIL;PREF=2;TYPE=home:devon@personal.example\r\n"
                "EMAIL;PREF=1;TYPE=work:devon@osscloud.example\r\n"
                "TEL;VALUE=uri;TYPE=work:tel:+1-206-555-0175\r\n"
                "BDAY:--0614\r\n"
                "PHOTO:data:image/webp;base64,UklGRh4AAABXRUJQ\r\n"
                "END:VCARD\r\n";

            const ContactRecord c4 = VCardCodec::parseVcard(v4Bytes);
            QCOMPARE(c4.uid, QString("urn:uuid:vc4-200"));
            QCOMPARE(c4.displayName, QString("Devon Park"));
            QCOMPARE(c4.primaryEmail(), QString("devon@osscloud.example"));
            QCOMPARE(c4.primaryPhone(), QString("+1-206-555-0175"));
            QCOMPARE(c4.birthday, QString("--06-14"));
            QCOMPARE(c4.photoDataUri, QString("data:image/webp;base64,UklGRh4AAABXRUJQ"));

            // Serialize & round-trip (including folded base64 PHOTO and URI PHOTO)
            const QByteArray serialized = VCardCodec::serializeVcard(c3);
            QVERIFY(serialized.contains("VERSION:3.0"));
            QVERIFY(serialized.contains("PHOTO;ENCODING=b;TYPE=PNG:iVBORw0KGgo="));
            const ContactRecord roundTripped = VCardCodec::parseVcard(serialized);
            QCOMPARE(roundTripped.uid, c3.uid);
            QCOMPARE(roundTripped.displayName, c3.displayName);
            QCOMPARE(roundTripped.primaryEmail(), c3.primaryEmail());
            QCOMPARE(roundTripped.primaryPhone(), c3.primaryPhone());
            QCOMPARE(roundTripped.birthday, c3.birthday);
            QCOMPARE(roundTripped.notes, c3.notes);
            QCOMPARE(roundTripped.photoDataUri, c3.photoDataUri);

            ContactRecord uriPhotoContact;
            uriPhotoContact.uid = "uri-photo-1";
            uriPhotoContact.displayName = "Clara Vance";
            uriPhotoContact.photoDataUri = "https://cdn.example/clara.jpg";
            const QByteArray uriSer = VCardCodec::serializeVcard(uriPhotoContact);
            QVERIFY(uriSer.contains("PHOTO;VALUE=URI:https://cdn.example/clara.jpg"));
            QCOMPARE(VCardCodec::parseVcard(uriSer).photoDataUri, QString("https://cdn.example/clara.jpg"));

            // Multi-vCard parseVcards
            const QList<ContactRecord> multiCards = VCardCodec::parseVcards(v3Bytes + v4Bytes);
            QCOMPARE(multiCards.size(), 2);
            QCOMPARE(multiCards.at(0).uid, QString("vc3-100"));
            QCOMPARE(multiCards.at(1).uid, QString("urn:uuid:vc4-200"));
        }

        // --- Part 2: CardDavProvider mock HTTP server ---
        {
            MiniHttpServer cardServer;
            const QByteArray expectedAuth = "Basic " + QByteArray("maya@fastmail.example:card-secret-456").toBase64();
            bool allAuthOk = true;
            QString putUpdateIfMatch;
            bool sawRootFallback = false;
            bool sawAddressBookQuery = false;
            bool sawDelete = false;

            cardServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != expectedAuth)
                    allAuthOk = false;

                if (req.method == "PROPFIND" && req.path == "/.well-known/carddav")
                    return {404, "Not Found", "text/plain", {}};

                if (req.method == "PROPFIND" && req.path == "/") {
                    sawRootFallback = true;
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\">"
                        "  <d:response><d:href>/</d:href><d:propstat><d:prop>"
                        "    <d:current-user-principal><d:href>/dav/principals/maya/</d:href></d:current-user-principal>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PROPFIND" && req.path == "/dav/principals/maya/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\">"
                        "  <d:response><d:href>/dav/principals/maya/</d:href><d:propstat><d:prop>"
                        "    <card:addressbook-home-set><d:href>/dav/addressbooks/maya/</d:href></card:addressbook-home-set>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PROPFIND" && req.path == "/dav/addressbooks/maya/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\" xmlns:cs=\"http://calendarserver.org/ns/\">"
                        "  <d:response><d:href>/dav/addressbooks/maya/</d:href><d:propstat><d:prop>"
                        "    <d:resourcetype><d:collection/></d:resourcetype>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "  <d:response><d:href>/dav/addressbooks/maya/default/</d:href><d:propstat><d:prop>"
                        "    <d:resourcetype><d:collection/><card:addressbook/></d:resourcetype>"
                        "    <d:displayname>Default</d:displayname>"
                        "    <cs:getctag>ab-ctag-1</cs:getctag>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "REPORT" && req.path == "/dav/addressbooks/maya/default/") {
                    sawAddressBookQuery = req.body.contains("addressbook-query");
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\">"
                        "  <d:response><d:href>/dav/addressbooks/maya/default/astrid.vcf</d:href><d:propstat><d:prop>"
                        "    <d:getetag>\"c-etag-1\"</d:getetag>"
                        "    <card:address-data>BEGIN:VCARD\r\nVERSION:3.0\r\nUID:astrid-uid\r\nFN:Astrid Holm\r\n"
                        "N:Holm;Astrid;;;\r\nEMAIL;TYPE=WORK,PREF:astrid@cphinfra.example\r\nEND:VCARD\r\n</card:address-data>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }

                if (req.method == "PUT" && req.path == "/dav/addressbooks/maya/default/new-c-1.vcf")
                    return {201, {}, "text/plain", {{"ETag", "\"c-etag-new\""}}};

                if (req.method == "PUT" && req.path == "/dav/addressbooks/maya/default/astrid.vcf") {
                    putUpdateIfMatch = QString::fromLatin1(req.header("if-match"));
                    return {204, {}, {}, {{"ETag", "\"c-etag-2\""}}};
                }

                if (req.method == "DELETE" && req.path == "/dav/addressbooks/maya/default/astrid.vcf") {
                    sawDelete = true;
                    return {204, {}, {}, {}};
                }

                return {404, "Not Found", "text/plain", {}};
            };
            QVERIFY(cardServer.start());

            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "acc_carddav";
            acc.provider = "fastmail_jmap";
            acc.email = "maya@fastmail.example";
            acc.carddavUrl = QString("http://127.0.0.1:%1").arg(cardServer.serverPort());
            secrets.storeSecret(acc.id, "fastmail_app_password", "card-secret-456");

            CardDavProvider carddav(acc, &secrets);

            bool booksDone = false, booksOk = false;
            QList<AddressBookRecord> books;
            carddav.syncAddressBooks([&](bool ok, const QList<AddressBookRecord> &list, const QString &, bool) {
                booksOk = ok; books = list; booksDone = true;
            });
            QTRY_VERIFY(booksDone);
            QVERIFY(booksOk);
            QVERIFY(sawRootFallback);
            QCOMPARE(books.size(), 1);
            QCOMPARE(books.first().name, QString("Default"));
            QVERIFY(books.first().isDefault);

            const AddressBookRecord book = books.first();

            bool contactsDone = false, contactsOk = false;
            QList<ContactRecord> contacts;
            carddav.syncContacts(book, [&](bool ok, const QList<ContactRecord> &list, const QString &, bool) {
                contactsOk = ok; contacts = list; contactsDone = true;
            });
            QTRY_VERIFY(contactsDone);
            QVERIFY(contactsOk);
            QVERIFY(sawAddressBookQuery);
            QCOMPARE(contacts.size(), 1);
            QCOMPARE(contacts.first().displayName, QString("Astrid Holm"));
            QCOMPARE(contacts.first().primaryEmail(), QString("astrid@cphinfra.example"));

            // Create new contact (PUT)
            ContactRecord newContact;
            newContact.uid = "new-c-1";
            newContact.displayName = "Liam Chen";
            newContact.emails = {{"work", "liam@compute.example", true}};
            bool cDone = false, cOk = false;
            ContactRecord cSaved;
            carddav.upsertContact(book, newContact, [&](bool ok, const ContactRecord &saved, const QString &, bool) {
                cOk = ok; cSaved = saved; cDone = true;
            });
            QTRY_VERIFY(cDone);
            QVERIFY(cOk);
            QVERIFY(cSaved.remoteId.endsWith("/dav/addressbooks/maya/default/new-c-1.vcf"));
            QCOMPARE(cSaved.etag, QString("\"c-etag-new\""));

            // Update existing contact (PUT with If-Match)
            ContactRecord updContact = contacts.first();
            updContact.title = "Lead Architect";
            bool uDone = false, uOk = false;
            ContactRecord uSaved;
            carddav.upsertContact(book, updContact, [&](bool ok, const ContactRecord &saved, const QString &, bool) {
                uOk = ok; uSaved = saved; uDone = true;
            });
            QTRY_VERIFY(uDone);
            QVERIFY(uOk);
            QCOMPARE(putUpdateIfMatch, QString("\"c-etag-1\""));
            QCOMPARE(uSaved.etag, QString("\"c-etag-2\""));

            // Delete contact (DELETE)
            bool dDone = false, dOk = false;
            carddav.deleteContact(book, uSaved, [&](bool ok, const QString &, bool) {
                dOk = ok; dDone = true;
            });
            QTRY_VERIFY(dDone);
            QVERIFY(dOk);
            QVERIFY(sawDelete);
            QVERIFY(allAuthOk);

            // CardDAV candidate-username fallback on HTTP 401
            MiniHttpServer fbCardServer;
            const QByteArray expectedCardAuth = "Basic " + QByteArray("login@custom.example:app-secret-123").toBase64();
            int cardUnauthorized = 0;
            fbCardServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != expectedCardAuth) {
                    ++cardUnauthorized;
                    return {401, "Unauthorized", "text/plain", {}};
                }
                if (req.method == "PROPFIND" && req.path == "/.well-known/carddav") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\">"
                        "  <d:response><d:href>/.well-known/carddav</d:href><d:propstat><d:prop>"
                        "    <card:addressbook-home-set><d:href>/dav/addressbooks/custom/</d:href></card:addressbook-home-set>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }
                if (req.method == "PROPFIND" && req.path == "/dav/addressbooks/custom/") {
                    const QByteArray xml =
                        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                        "<d:multistatus xmlns:d=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\">"
                        "  <d:response><d:href>/dav/addressbooks/custom/default/</d:href><d:propstat><d:prop>"
                        "    <d:resourcetype><d:collection/><card:addressbook/></d:resourcetype>"
                        "    <d:displayname>Personal</d:displayname>"
                        "  </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                        "</d:multistatus>";
                    return {207, xml, "application/xml; charset=utf-8", {}};
                }
                return {404, "Not Found", "text/plain", {}};
            };
            QVERIFY(fbCardServer.start());

            AccountRecord fbCardAcc;
            fbCardAcc.id = "acc_carddav_fb";
            fbCardAcc.provider = "fastmail_jmap";
            fbCardAcc.email = "alias@fastmail.com";
            fbCardAcc.carddavUrl = QString("http://127.0.0.1:%1").arg(fbCardServer.serverPort());
            secrets.storeSecret(fbCardAcc.id, "fastmail_app_password", "app-secret-123");

            CardDavProvider fbCard(fbCardAcc, &secrets);
            fbCard.setAuthUsernames({"alias@fastmail.com", "login@custom.example"});
            QSignalSpy cardResolvedSpy(&fbCard, &CardDavProvider::authUsernameResolved);

            bool fbCardDone = false, fbCardOk = false;
            QList<AddressBookRecord> fbBooks;
            fbCard.syncAddressBooks([&](bool ok, const QList<AddressBookRecord> &list, const QString &, bool) {
                fbCardOk = ok; fbBooks = list; fbCardDone = true;
            });
            QTRY_VERIFY(fbCardDone);
            QVERIFY(fbCardOk);
            QCOMPARE(cardUnauthorized, 1);
            QCOMPARE(fbBooks.size(), 1);
            QCOMPARE(fbBooks.first().name, QString("Personal"));
            QCOMPARE(cardResolvedSpy.count(), 1);
            QCOMPARE(cardResolvedSpy.at(0).at(1).toString(), QString("login@custom.example"));
        }

        // --- Part 3: GoogleContactsProvider mock HTTP server ---
        {
            MiniHttpServer gpServer;
            bool sawBearer = true;
            QJsonObject createPayload;
            QJsonObject updatePayload;
            bool sawDelete = false;

            gpServer.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
                if (req.header("authorization") != "Bearer fake-people-token")
                    sawBearer = false;

                if (req.method == "GET" && req.path.startsWith("/people/me/connections")) {
                    const QUrlQuery q(QUrl("http://localhost" + req.path));
                    const QString pt = q.queryItemValue("pageToken");
                    if (pt.isEmpty()) {
                        const QJsonObject body{
                            {"nextPageToken", "gp_p2"},
                            {"connections", QJsonArray{
                                QJsonObject{
                                    {"resourceName", "people/c1"},
                                    {"etag", "gp_et1"},
                                    {"names", QJsonArray{QJsonObject{{"displayName", "Devon Park"}, {"givenName", "Devon"}, {"familyName", "Park"}}}},
                                    {"emailAddresses", QJsonArray{QJsonObject{{"value", "devon@osscloud.example"}, {"type", "work"}, {"metadata", QJsonObject{{"primary", true}}}}}},
                                },
                            }},
                        };
                        return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                    }
                    if (pt == "gp_p2") {
                        const QJsonObject body{
                            {"connections", QJsonArray{
                                QJsonObject{
                                    {"resourceName", "people/c2"},
                                    {"etag", "gp_et2"},
                                    {"names", QJsonArray{QJsonObject{{"displayName", "Liam Chen"}, {"givenName", "Liam"}, {"familyName", "Chen"}}}},
                                    {"emailAddresses", QJsonArray{QJsonObject{{"value", "liam@compute.example"}, {"type", "work"}}}},
                                    {"phoneNumbers", QJsonArray{QJsonObject{{"value", "+1 650 555 0163"}, {"type", "mobile"}}}},
                                    {"organizations", QJsonArray{QJsonObject{{"name", "Compute"}, {"title", "Eng Mgr"}}}},
                                    {"birthdays", QJsonArray{QJsonObject{{"date", QJsonObject{{"year", 1988}, {"month", 8}, {"day", 11}}}}}},
                                    {"biographies", QJsonArray{QJsonObject{{"value", "Infra contact"}}}},
                                    {"photos", QJsonArray{QJsonObject{{"url", "https://lh3.example/liam.jpg"}, {"metadata", QJsonObject{{"primary", true}}}}}},
                                },
                            }},
                        };
                        return {200, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json", {}};
                    }
                }

                if (req.method == "POST" && req.path == "/people:createContact") {
                    createPayload = QJsonDocument::fromJson(req.body).object();
                    QJsonObject resp = createPayload;
                    resp["resourceName"] = "people/c99";
                    resp["etag"] = "gp_et99";
                    return {200, QJsonDocument(resp).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "PATCH" && req.path.startsWith("/people/c99:updateContact")) {
                    updatePayload = QJsonDocument::fromJson(req.body).object();
                    QJsonObject resp = updatePayload;
                    resp["resourceName"] = "people/c99";
                    resp["etag"] = "gp_et100";
                    return {200, QJsonDocument(resp).toJson(QJsonDocument::Compact), "application/json", {}};
                }

                if (req.method == "DELETE" && req.path == "/people/c99:deleteContact") {
                    sawDelete = true;
                    return {200, "{}", "application/json", {}};
                }

                return {404, R"({"error":{"code":404,"message":"Not found"}})", "application/json", {}};
            };
            QVERIFY(gpServer.start());

            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "acc_gp";
            acc.provider = "gmail_oauth";
            acc.email = "maya@gmail.example";
            secrets.storeSecret(acc.id, "gmail_access_token", "fake-people-token");

            GoogleContactsProvider gp(acc, &secrets);
            gp.setApiBase(QString("http://127.0.0.1:%1").arg(gpServer.serverPort()));

            bool abDone = false, abOk = false;
            QList<AddressBookRecord> books;
            gp.syncAddressBooks([&](bool ok, const QList<AddressBookRecord> &list, const QString &, bool) {
                abOk = ok; books = list; abDone = true;
            });
            QTRY_VERIFY(abDone);
            QVERIFY(abOk);
            QCOMPARE(books.size(), 1);
            QCOMPARE(books.first().name, QString("Google Contacts"));

            const AddressBookRecord gpBook = books.first();

            bool listDone = false, listOk = false;
            QList<ContactRecord> gpContacts;
            gp.syncContacts(gpBook, [&](bool ok, const QList<ContactRecord> &list, const QString &, bool) {
                listOk = ok; gpContacts = list; listDone = true;
            });
            QTRY_VERIFY(listDone);
            QVERIFY(listOk);
            QCOMPARE(gpContacts.size(), 2);
            QCOMPARE(gpContacts.at(0).remoteId, QString("people/c1"));
            QCOMPARE(gpContacts.at(1).birthday, QString("1988-08-11"));
            QCOMPARE(gpContacts.at(1).organization, QString("Compute"));
            QCOMPARE(gpContacts.at(1).photoDataUri, QString("https://lh3.example/liam.jpg"));

            // createContact
            ContactRecord createdInput;
            createdInput.displayName = "New Person";
            createdInput.givenName = "New";
            createdInput.familyName = "Person";
            createdInput.emails = {{"work", "new@example.com", true}};
            bool crDone = false, crOk = false;
            ContactRecord crSaved;
            gp.upsertContact(gpBook, createdInput, [&](bool ok, const ContactRecord &saved, const QString &, bool) {
                crOk = ok; crSaved = saved; crDone = true;
            });
            QTRY_VERIFY(crDone);
            QVERIFY(crOk);
            QCOMPARE(crSaved.remoteId, QString("people/c99"));
            QCOMPARE(crSaved.etag, QString("gp_et99"));
            QVERIFY(!createPayload.value("names").toArray().isEmpty());

            // updateContact
            crSaved.organization = "Updated Org";
            bool upDone = false, upOk = false;
            ContactRecord upSaved;
            gp.upsertContact(gpBook, crSaved, [&](bool ok, const ContactRecord &saved, const QString &, bool) {
                upOk = ok; upSaved = saved; upDone = true;
            });
            QTRY_VERIFY(upDone);
            QVERIFY(upOk);
            QCOMPARE(upSaved.etag, QString("gp_et100"));
            QCOMPARE(updatePayload.value("organizations").toArray().first().toObject().value("name").toString(),
                     QString("Updated Org"));

            // deleteContact
            bool dlDone = false, dlOk = false;
            gp.deleteContact(gpBook, upSaved, [&](bool ok, const QString &, bool) {
                dlOk = ok; dlDone = true;
            });
            QTRY_VERIFY(dlDone);
            QVERIFY(dlOk);
            QVERIFY(sawDelete);
            QVERIFY(sawBearer);
        }
    }

    void dbStorePhase2AndTrayDesktop() {
        QTemporaryDir dir;
        DbStore db(dir.filePath("mailien_phase2.db"));
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));

        AccountRecord fm;
        fm.id = "acc_fm";
        fm.provider = "fastmail_jmap";
        fm.displayName = "Maya Lin";
        fm.email = "maya@fastmail.example";
        fm.sortOrder = 0;
        QVERIFY(db.upsertAccount(fm));

        IdentityRecord id1{"id_fm_1", fm.id, "id1", "Maya Lin", "maya@fastmail.example", {}, {}, true};
        QVERIFY(db.replaceIdentities(fm.id, {id1}));

        // Calendars CRUD & visibility persistence across sync upserts
        CalendarRecord calPersonal{"cal_p", fm.id, "personal", "Personal", "#529972", "ct1", true, false, true};
        CalendarRecord calWork{"cal_w", fm.id, "work", "Work", "#3B82F6", "ct2", true, false, false};
        CalendarRecord calPruned{"cal_old", fm.id, "old", "Old", "#999999", "ct0", true, false, false};
        QVERIFY(db.upsertCalendars(fm.id, {calPersonal, calWork, calPruned}, true));
        QCOMPARE(db.calendars(fm.id).size(), 3);

        QVERIFY(db.setCalendarVisible(calWork.id, false));
        QVERIFY(!db.calendar(calWork.id).visible);

        // Upsert with pruneMissing=true removes cal_old while preserving cal_w's visible=false
        QVERIFY(db.upsertCalendars(fm.id, {calPersonal, calWork}, true));
        QCOMPARE(db.calendars(fm.id).size(), 2);
        QVERIFY(!db.calendar(calWork.id).visible);

        auto localMs = [](const QDate &d, int h, int m) {
            return QDateTime(d, QTime(h, m, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
        };
        const QDate baseDate(2026, 12, 15);

        CalendarEventRecord ev1;
        ev1.id = "ev_1";
        ev1.accountId = fm.id;
        ev1.calendarId = calPersonal.id;
        ev1.remoteId = "ev1.ics";
        ev1.uid = "uid-ev-1@mailien";
        ev1.title = "Roadmap Review";
        ev1.location = "Boardroom North";
        ev1.startMs = localMs(baseDate, 10, 0);
        ev1.endMs = localMs(baseDate, 11, 0);
        ev1.attendees = {{"Clara Vance", "clara@designworks.example", "ACCEPTED", "CHAIR"}};
        ev1.rsvpStatus = "NEEDS-ACTION";
        ev1.reminderMinutes = 15;

        CalendarEventRecord evAllDay;
        evAllDay.id = "ev_allday";
        evAllDay.accountId = fm.id;
        evAllDay.calendarId = calPersonal.id;
        evAllDay.remoteId = "allday.ics";
        evAllDay.uid = "uid-allday@mailien";
        evAllDay.title = "Summit Day";
        evAllDay.allDay = true;
        evAllDay.startMs = localMs(baseDate.addDays(1), 0, 0);
        evAllDay.endMs = localMs(baseDate.addDays(2), 0, 0);

        CalendarEventRecord evRecurBeforeRange;
        evRecurBeforeRange.id = "ev_recur";
        evRecurBeforeRange.accountId = fm.id;
        evRecurBeforeRange.calendarId = calPersonal.id;
        evRecurBeforeRange.remoteId = "recur.ics";
        evRecurBeforeRange.uid = "uid-recur@mailien";
        evRecurBeforeRange.title = "Daily Standup";
        evRecurBeforeRange.startMs = localMs(baseDate.addDays(-5), 9, 0);
        evRecurBeforeRange.endMs = localMs(baseDate.addDays(-5), 9, 30);
        evRecurBeforeRange.rrule = "FREQ=DAILY;COUNT=10";

        CalendarEventRecord evHiddenCal;
        evHiddenCal.id = "ev_hidden";
        evHiddenCal.accountId = fm.id;
        evHiddenCal.calendarId = calWork.id;
        evHiddenCal.remoteId = "hidden.ics";
        evHiddenCal.uid = "uid-hidden@mailien";
        evHiddenCal.title = "Hidden Work Meeting";
        evHiddenCal.startMs = localMs(baseDate, 13, 0);
        evHiddenCal.endMs = localMs(baseDate, 14, 0);

        QVERIFY(db.upsertCalendarEvents(fm.id, calPersonal.id, {ev1, evAllDay, evRecurBeforeRange}, true));
        QVERIFY(db.upsertCalendarEvents(fm.id, calWork.id, {evHiddenCal}, true));

        // calendarEventByUid
        const CalendarEventRecord byUid = db.calendarEventByUid("uid-ev-1@mailien");
        QCOMPARE(byUid.id, QString("ev_1"));
        QCOMPARE(byUid.rsvpStatus, QString("NEEDS-ACTION"));
        QCOMPARE(byUid.attendees.size(), 1);

        // calendarEventsInRange (visible only vs all)
        const qint64 rStart = localMs(baseDate, 0, 0);
        const qint64 rEnd = localMs(baseDate.addDays(3), 0, 0);
        const auto visibleEvents = db.calendarEventsInRange(rStart, rEnd, true);
        QCOMPARE(visibleEvents.size(), 3); // ev1, evAllDay, evRecurBeforeRange (cal_w excluded)
        const auto allEvents = db.calendarEventsInRange(rStart, rEnd, false);
        QCOMPARE(allEvents.size(), 4);

        // Models: CalendarsModel + CalendarOccurrencesModel
        CalendarsModel calsModel;
        calsModel.setItems({{calPersonal, fm.email}, {calWork, fm.email}});
        QCOMPARE(calsModel.rowCount(), 2);
        QCOMPARE(calsModel.data(calsModel.index(0, 0), CalendarsModel::CalendarIdRole).toString(), QString("cal_p"));
        QCOMPARE(calsModel.data(calsModel.index(0, 0), CalendarsModel::AccountEmailRole).toString(), fm.email);
        QCOMPARE(calsModel.data(calsModel.index(0, 0), CalendarsModel::NameRole).toString(), QString("Personal"));
        QCOMPARE(calsModel.data(calsModel.index(0, 0), CalendarsModel::ColorRole).toString(), QString("#529972"));
        QCOMPARE(calsModel.data(calsModel.index(0, 0), CalendarsModel::VisibleRole).toBool(), true);
        QVERIFY(!calsModel.data(calsModel.index(99, 0), CalendarsModel::NameRole).isValid());

        const QHash<QString, QString> colorMap{{"cal_p", "#529972"}, {"cal_w", "#3B82F6"}};
        const QHash<QString, bool> roMap{{"cal_p", false}, {"cal_w", false}};
        const auto occs = IcalCodec::expandOccurrences(visibleEvents, colorMap, roMap, rStart, rEnd);
        QVERIFY(occs.size() >= 4); // 3 daily occurrences + ev1 + evAllDay

        CalendarOccurrencesModel occModel;
        occModel.setOccurrences(occs);
        QCOMPARE(occModel.rowCount(), occs.size());

        // Find Roadmap Review and Summit Day rows in CalendarOccurrencesModel
        int roadmapRow = -1, allDayRow = -1;
        for (int i = 0; i < occModel.rowCount(); ++i) {
            const QString t = occModel.data(occModel.index(i, 0), CalendarOccurrencesModel::TitleRole).toString();
            if (t == "Roadmap Review") roadmapRow = i;
            if (t == "Summit Day") allDayRow = i;
        }
        QVERIFY(roadmapRow >= 0);
        QVERIFY(allDayRow >= 0);
        QCOMPARE(occModel.data(occModel.index(roadmapRow, 0), CalendarOccurrencesModel::DateIsoRole).toString(),
                 QString("2026-12-15"));
        QCOMPARE(occModel.data(occModel.index(roadmapRow, 0), CalendarOccurrencesModel::StartTimeTextRole).toString(),
                 QString("10:00"));
        QCOMPARE(occModel.data(occModel.index(roadmapRow, 0), CalendarOccurrencesModel::EndTimeTextRole).toString(),
                 QString("11:00"));
        QCOMPARE(occModel.data(occModel.index(roadmapRow, 0), CalendarOccurrencesModel::AttendeesTextRole).toString(),
                 QString("Clara Vance <clara@designworks.example>"));
        QCOMPARE(occModel.data(occModel.index(allDayRow, 0), CalendarOccurrencesModel::StartTimeTextRole).toString(),
                 QString("All Day"));
        QCOMPARE(occModel.data(occModel.index(allDayRow, 0), CalendarOccurrencesModel::EndTimeTextRole).toString(),
                 QString());

        // deleteCalendarEvent
        QVERIFY(db.deleteCalendarEvent("ev_1"));
        QVERIFY(db.calendarEventByUid("uid-ev-1@mailien").id.isEmpty());

        // AddressBooks & Contacts & searchCorrespondents
        AddressBookRecord ab1{"ab_fm", fm.id, "contacts", "Fastmail Contacts", "ct_ab1", false, true};
        AddressBookRecord ab2{"ab_old", fm.id, "old", "Old", "ct_old", false, false};
        QVERIFY(db.upsertAddressBooks(fm.id, {ab1, ab2}, true));
        QCOMPARE(db.addressBooks(fm.id).size(), 2);
        QVERIFY(db.upsertAddressBooks(fm.id, {ab1}, true));
        QCOMPARE(db.addressBooks(fm.id).size(), 1);

        ContactRecord cAstrid;
        cAstrid.id = "c_astrid";
        cAstrid.accountId = fm.id;
        cAstrid.addressBookId = ab1.id;
        cAstrid.uid = "uid-astrid";
        cAstrid.displayName = "Astrid Holm";
        cAstrid.givenName = "Astrid";
        cAstrid.familyName = "Holm";
        cAstrid.emails = {{"work", "astrid@cphinfra.example", true}};
        cAstrid.phones = {{"work", "+45 28 91 04 55", true}};
        cAstrid.organization = "CPH Infra";
        cAstrid.title = "Infra Lead";

        ContactRecord cFallbackName;
        cFallbackName.id = "c_liam";
        cFallbackName.accountId = fm.id;
        cFallbackName.addressBookId = ab1.id;
        cFallbackName.uid = "uid-liam";
        cFallbackName.givenName = "Liam";
        cFallbackName.familyName = "Chen";
        cFallbackName.emails = {{"work", "liam@compute.example", true}};

        QVERIFY(db.upsertContacts(fm.id, ab1.id, {cAstrid, cFallbackName}, true));
        QCOMPARE(db.addressBookContactCount(ab1.id), 2);
        QCOMPARE(db.contacts(ab1.id, "cphinfra").size(), 1);

        // searchCorrespondents includes synced contacts + past mail correspondents + identities
        MessageRecord msg;
        msg.accountId = fm.id;
        msg.remoteId = "m_corr";
        msg.remoteThreadId = "t_corr";
        msg.fromName = "Devon Park";
        msg.fromEmail = "devon@osscloud.example";
        msg.subject = "Correspondent Check";
        msg.bodyText = "Hello";
        msg.dateMs = 50000;
        msg.remoteMailboxIds = {};
        QVERIFY(db.upsertMessagesBatch(fm.id, {msg}));

        QVERIFY(!db.searchCorrespondents("astrid").isEmpty());
        QVERIFY(!db.searchCorrespondents("devon@osscloud").isEmpty());
        QVERIFY(!db.searchCorrespondents("maya@fastmail").isEmpty());

        // AddressBooksModel & ContactsModel
        AddressBooksModel abModel;
        abModel.setItems({{ab1, fm.email, db.addressBookContactCount(ab1.id)}});
        QCOMPARE(abModel.rowCount(), 1);
        QCOMPARE(abModel.data(abModel.index(0, 0), AddressBooksModel::NameRole).toString(), QString("Fastmail Contacts"));
        QCOMPARE(abModel.data(abModel.index(0, 0), AddressBooksModel::ContactCountRole).toInt(), 2);

        ContactsModel contactsModel;
        contactsModel.setContacts(db.contacts(ab1.id, "cphinfra"));
        QCOMPARE(contactsModel.rowCount(), 1);
        QCOMPARE(contactsModel.data(contactsModel.index(0, 0), ContactsModel::DisplayNameRole).toString(),
                 QString("Astrid Holm"));
        QCOMPARE(contactsModel.data(contactsModel.index(0, 0), ContactsModel::InitialsRole).toString(),
                 QString("AH"));

        contactsModel.setContacts(db.contacts(ab1.id));
        QCOMPARE(contactsModel.rowCount(), 2);
        // c_liam comes after c_astrid alphabetically; DisplayNameRole falls back to "Liam Chen"
        QCOMPARE(contactsModel.data(contactsModel.index(1, 0), ContactsModel::DisplayNameRole).toString(),
                 QString("Liam Chen"));

        QVERIFY(db.deleteContact(cAstrid.id));
        QCOMPARE(db.addressBookContactCount(ab1.id), 1);
        QVERIFY(db.contact(cAstrid.id).id.isEmpty());

        // DemoSeed smoke test in separate temp DB (verifies demo Phase 2 data without touching ~/.local/share/mailien)
        {
            DbStore demoDb(dir.filePath("demo_phase2.db"));
            QVERIFY(demoDb.open());
            DemoSeed::seed(&demoDb);
            QCOMPARE(demoDb.calendars().size(), 4);
            QVERIFY(!demoDb.calendarEventByUid("demo-rsvp-roadmap-review@mailien.example").id.isEmpty());
            QCOMPARE(demoDb.addressBooks().size(), 2);
            QCOMPARE(demoDb.contacts().size(), 6);
        }

        // TrayService(true) demo/offscreen safety + unreadCountChanged + DesktopIntegration::notifyReminder
        TrayService tray(true);
        QVERIFY(tray.demoMode());
        QVERIFY(!tray.start());
        QVERIFY(!tray.isAvailable());

        QSignalSpy unreadSpy(&tray, &TrayService::unreadCountChanged);
        tray.setUnreadCount(4);
        QCOMPARE(unreadSpy.count(), 1);
        QCOMPARE(unreadSpy.last().at(0).toInt(), 4);
        QCOMPARE(tray.unreadCount(), 4);
        QCOMPARE(tray.status(), QString("NeedsAttention"));
        QCOMPARE(tray.title(), QString("Mailien (4)"));
        QCOMPARE(tray.tooltipSubtitle(), QString("4 unread messages"));

        tray.setUnreadCount(4); // no redundant signal
        QCOMPARE(unreadSpy.count(), 1);

        tray.setUnreadCount(1);
        QCOMPARE(unreadSpy.count(), 2);
        QCOMPARE(tray.tooltipSubtitle(), QString("1 unread message"));

        tray.setUnreadCount(-5); // clamps to 0
        QCOMPARE(unreadSpy.count(), 3);
        QCOMPARE(tray.unreadCount(), 0);
        QCOMPARE(tray.status(), QString("Active"));
        QCOMPARE(tray.title(), QString("Mailien"));
        QVERIFY(tray.tooltipSubtitle().isEmpty());

        tray.setTooltip("Custom", "Reminder active");
        QCOMPARE(tray.tooltipTitle(), QString("Custom"));
        QCOMPARE(tray.tooltipSubtitle(), QString("Reminder active"));
        tray.stop();

        DesktopIntegration::notifyReminder("Engineering Standup", "Starts in 15 minutes");
        DesktopIntegration::notifyReminder(QString(), QString());
        QCoreApplication::processEvents();

        // DbStore::accountDisplayEmail canonical custom domain resolution
        {
            DbStore dispDb(dir.filePath("display_email.db"));
            QVERIFY(dispDb.open());

            AccountRecord acc1;
            acc1.id = "acc_fm_alias";
            acc1.provider = "fastmail_jmap";
            acc1.email = "maya@fastmail.example";
            QVERIFY(dispDb.upsertAccount(acc1));
            QCOMPARE(dispDb.accountDisplayEmail(acc1), QString("maya@fastmail.example"));

            acc1.extraJson = QStringLiteral("{\"davUsername\":\"login@custom.example\"}");
            QVERIFY(dispDb.upsertAccount(acc1));
            QCOMPARE(dispDb.accountDisplayEmail(acc1), QString("login@custom.example"));

            IdentityRecord wildId{"id_wild", acc1.id, "w", "Wildcard", "*@studio.example", {}, {}, true};
            IdentityRecord customId{"id_cust", acc1.id, "c", "Maya", "maya@custom.example", {}, {}, true};
            QVERIFY(dispDb.replaceIdentities(acc1.id, {wildId, customId}));
            QCOMPARE(dispDb.accountDisplayEmail(acc1), QString("maya@custom.example"));

            AccountRecord acc2;
            acc2.id = "acc_plain";
            acc2.provider = "gmail_oauth";
            acc2.email = "plain@gmail.com";
            QVERIFY(dispDb.upsertAccount(acc2));
            QCOMPARE(dispDb.accountDisplayEmail(acc2), QString("plain@gmail.com"));
        }

        // Phase2Manager calendar deduplication across calendars (single + recurring events)
        {
            DbStore ddDb(dir.filePath("dedupe.db"));
            QVERIFY(ddDb.open());

            AccountRecord acc;
            acc.id = "acc_dd";
            acc.provider = "fastmail_jmap";
            acc.email = "user@fastmail.com";
            QVERIFY(ddDb.upsertAccount(acc));

            CalendarRecord roCal;
            roCal.id = "cal_ro";
            roCal.accountId = acc.id;
            roCal.remoteId = "ro";
            roCal.name = "Shared ReadOnly";
            roCal.color = "#888888";
            roCal.visible = true;
            roCal.readOnly = true;
            roCal.isDefault = false;

            CalendarRecord defCal;
            defCal.id = "cal_def";
            defCal.accountId = acc.id;
            defCal.remoteId = "def";
            defCal.name = "Primary Default";
            defCal.color = "#14A434";
            defCal.visible = true;
            defCal.readOnly = false;
            defCal.isDefault = true;

            QVERIFY(ddDb.upsertCalendars(acc.id, {roCal, defCal}, true));

            const qint64 s1 = QDateTime(QDate(2026, 12, 10), QTime(12, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            const qint64 e1 = QDateTime(QDate(2026, 12, 10), QTime(13, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            CalendarEventRecord evSingleRo;
            evSingleRo.id = "ev_single_ro";
            evSingleRo.accountId = acc.id;
            evSingleRo.calendarId = roCal.id;
            evSingleRo.uid = "uid-single-1";
            evSingleRo.title = "Team Lunch with Alex";
            evSingleRo.startMs = s1;
            evSingleRo.endMs = e1;

            CalendarEventRecord evSingleDef = evSingleRo;
            evSingleDef.id = "ev_single_def";
            evSingleDef.calendarId = defCal.id;
            evSingleDef.uid = "uid-single-2";
            evSingleDef.title = "  team lunch with   alex ";

            // Recurring weekly seeded on two different base weeks that both hit Dec 17
            const qint64 recStartA = QDateTime(QDate(2026, 12, 3), QTime(15, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            const qint64 recEndA = QDateTime(QDate(2026, 12, 3), QTime(16, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            CalendarEventRecord evRecRo;
            evRecRo.id = "ev_rec_ro";
            evRecRo.accountId = acc.id;
            evRecRo.calendarId = roCal.id;
            evRecRo.uid = "uid-rec-1";
            evRecRo.title = "Weekly Design Sync";
            evRecRo.startMs = recStartA;
            evRecRo.endMs = recEndA;
            evRecRo.rrule = "FREQ=WEEKLY;COUNT=4";

            const qint64 recStartB = QDateTime(QDate(2026, 12, 10), QTime(15, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            const qint64 recEndB = QDateTime(QDate(2026, 12, 10), QTime(16, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
            CalendarEventRecord evRecDef = evRecRo;
            evRecDef.id = "ev_rec_def";
            evRecDef.calendarId = defCal.id;
            evRecDef.uid = "uid-rec-2";
            evRecDef.startMs = recStartB;
            evRecDef.endMs = recEndB;
            evRecDef.rrule = "FREQ=WEEKLY;COUNT=3";

            QVERIFY(ddDb.upsertCalendarEvents(acc.id, roCal.id, {evSingleRo, evRecRo}, true));
            QVERIFY(ddDb.upsertCalendarEvents(acc.id, defCal.id, {evSingleDef, evRecDef}, true));

            InMemorySecretStore ddSecrets;
            SyncEngine ddSync(&ddDb, &ddSecrets);
            Phase2Manager ddMgr(&ddDb, &ddSecrets, &ddSync, true);
            ddMgr.setCalendarAnchorDate("2026-12-10");
            ddMgr.setCalendarViewMode("month");

            QVERIFY(!ddMgr.calendarDeduplicateEvents());
            auto *occModel = qobject_cast<CalendarOccurrencesModel *>(ddMgr.calendarOccurrencesModel());
            QVERIFY(occModel);
            const int rawCount = occModel->rowCount();
            QCOMPARE(rawCount, 9); // 2 single copies + (4 + 3) weekly copies

            ddMgr.setCalendarDeduplicateEvents(true);
            QVERIFY(ddMgr.calendarDeduplicateEvents());
            QCOMPARE(ddDb.setting("calendar_dedupe_events"), QString("1"));
            const int dedupedCount = occModel->rowCount();
            QCOMPARE(dedupedCount, 5); // 1 single + Dec 3, 10, 17, 24

            // Verify colliding Dec 10 single event picked the writable default calendar copy
            bool foundSingleDef = false;
            int dec17FeedCount = 0;
            for (const EventOccurrence &o : occModel->occurrences()) {
                if (o.title.contains("alex", Qt::CaseInsensitive)) {
                    QCOMPARE(o.calendarId, defCal.id);
                    foundSingleDef = true;
                }
                if (o.title == "Weekly Design Sync"
                    && QDateTime::fromMSecsSinceEpoch(o.startMs).date() == QDate(2026, 12, 17)) {
                    ++dec17FeedCount;
                    QCOMPARE(o.calendarId, defCal.id);
                }
            }
            QVERIFY(foundSingleDef);
            QCOMPARE(dec17FeedCount, 1);

            ddMgr.setCalendarDeduplicateEvents(false);
            QCOMPARE(occModel->rowCount(), rawCount);
        }

        // Phase2Manager calendar date rollover across midnight / month boundary
        {
            QTemporaryDir rollDir;
            QVERIFY(rollDir.isValid());
            DbStore rollDb(rollDir.path() + "/rollover.sqlite");
            QVERIFY(rollDb.open());

            AccountRecord acc;
            acc.id = "roll_acc";
            acc.provider = "fastmail_jmap";
            acc.email = "roll@example.com";
            QVERIFY(rollDb.upsertAccount(acc));

            CalendarRecord cal;
            cal.id = "roll_acc::cal::default";
            cal.accountId = acc.id;
            cal.remoteId = "/cal/default/";
            cal.name = "Calendar";
            cal.color = "#529972";
            cal.visible = true;
            cal.isDefault = true;
            QVERIFY(rollDb.upsertCalendars(acc.id, {cal}));

            auto makeLocalMs = [](int y, int mo, int d, int h, int mi) {
                return QDateTime(QDate(y, mo, d), QTime(h, mi), QTimeZone::LocalTime).toMSecsSinceEpoch();
            };

            CalendarEventRecord dec31Ev;
            dec31Ev.id = cal.id + "::ev::dec31";
            dec31Ev.accountId = acc.id;
            dec31Ev.calendarId = cal.id;
            dec31Ev.uid = "uid-dec31@test";
            dec31Ev.title = "New Year's Eve";
            dec31Ev.startMs = makeLocalMs(2026, 12, 31, 18, 0);
            dec31Ev.endMs = makeLocalMs(2026, 12, 31, 19, 0);

            CalendarEventRecord jan1Ev;
            jan1Ev.id = cal.id + "::ev::jan1";
            jan1Ev.accountId = acc.id;
            jan1Ev.calendarId = cal.id;
            jan1Ev.uid = "uid-jan1@test";
            jan1Ev.title = "New Year's Day";
            jan1Ev.startMs = makeLocalMs(2027, 1, 1, 10, 0);
            jan1Ev.endMs = makeLocalMs(2027, 1, 1, 11, 0);

            QVERIFY(rollDb.upsertCalendarEvents(acc.id, cal.id, {dec31Ev, jan1Ev}, true));

            InMemorySecretStore rollSecrets;
            SyncEngine rollSync(&rollDb, &rollSecrets);
            Phase2Manager rollMgr(&rollDb, &rollSecrets, &rollSync, true);
            auto *occModel = qobject_cast<CalendarOccurrencesModel *>(rollMgr.calendarOccurrencesModel());
            QVERIFY(occModel);

            // Start tracking 2026-12-31 in agenda mode
            rollMgr.setCalendarViewMode("agenda");
            rollMgr.refreshCurrentDate(QDate(2026, 12, 31));
            rollMgr.setCalendarAnchorDate("2026-12-31");
            QCOMPARE(rollMgr.calendarTodayDate(), QString("2026-12-31"));
            QCOMPARE(rollMgr.calendarAnchorDate(), QString("2026-12-31"));
            QCOMPARE(occModel->rowCount(), 2);

            QSignalSpy viewSpy(&rollMgr, &Phase2Manager::calendarViewChanged);

            // Calling refreshCurrentDate with the same date is a no-op
            rollMgr.refreshCurrentDate(QDate(2026, 12, 31));
            QCOMPARE(viewSpy.count(), 0);

            // Roll over midnight to 2027-01-01 while anchor is tracking today:
            // both calendarTodayDate and calendarAnchorDate advance and occurrences refresh
            rollMgr.refreshCurrentDate(QDate(2027, 1, 1));
            QCOMPARE(viewSpy.count(), 1);
            QCOMPARE(rollMgr.calendarTodayDate(), QString("2027-01-01"));
            QCOMPARE(rollMgr.calendarAnchorDate(), QString("2027-01-01"));
            QCOMPARE(occModel->rowCount(), 1);
            QCOMPARE(occModel->occurrences().first().title, QString("New Year's Day"));

            // If user explicitly navigated to another date, rollover updates today without moving anchor
            rollMgr.setCalendarAnchorDate("2027-01-10");
            viewSpy.clear();
            rollMgr.refreshCurrentDate(QDate(2027, 1, 2));
            QCOMPARE(viewSpy.count(), 1);
            QCOMPARE(rollMgr.calendarTodayDate(), QString("2027-01-02"));
            QCOMPARE(rollMgr.calendarAnchorDate(), QString("2027-01-10"));
        }
    }

    void phase2QmlModulesAndRsvp() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        static QStringList s_qtWarnings;
        static QtMessageHandler s_prevHandler = nullptr;
        s_qtWarnings.clear();
        struct MsgHandlerGuard {
            ~MsgHandlerGuard() {
                qInstallMessageHandler(s_prevHandler);
                s_prevHandler = nullptr;
            }
        } msgGuard;
        s_prevHandler = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &ctx, const QString &msg) {
            if (type >= QtWarningMsg) {
                const QString cat = ctx.category ? QString::fromUtf8(ctx.category) : QString();
                s_qtWarnings << (cat.isEmpty() ? msg : QString("[%1] %2").arg(cat, msg));
            }
            if (s_prevHandler)
                s_prevHandler(type, ctx, msg);
        });

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        struct TranslatorGuard {
            Translator *t = nullptr;
            ~TranslatorGuard() {
                if (t)
                    QCoreApplication::removeTranslator(t);
            }
        } translatorGuard{&translator};

        Theme theme(dir.path());
        DbStore db(dir.filePath("demo_phase2_qml.db"));
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                qmlWarnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        std::function<QQuickItem *(QQuickItem *, const QString &)> findQuickItem =
            [&](QQuickItem *parent, const QString &name) -> QQuickItem * {
            if (!parent)
                return nullptr;
            if (parent->objectName() == name)
                return parent;
            for (QQuickItem *child : parent->childItems()) {
                if (auto *found = findQuickItem(child, name))
                    return found;
            }
            return nullptr;
        };

        // 1. Select demo .ics invite thread (demo_fastmail::t::fm_t5 / fm_m7) and RSVP
        backend.selectThread("demo_fastmail::t::fm_t5");
        QCOMPARE(backend.selectedThreadId(), QString("demo_fastmail::t::fm_t5"));

        auto *msgModel = qobject_cast<QAbstractItemModel *>(backend.threadMessagesModel());
        QVERIFY(msgModel);
        QCOMPARE(msgModel->rowCount(), 1);
        const QModelIndex mIdx = msgModel->index(0, 0);
        QCOMPARE(msgModel->data(mIdx, ThreadMessagesModel::MessageIdRole).toString(), QString("demo_fastmail::m::fm_m7"));
        QCOMPARE(msgModel->data(mIdx, ThreadMessagesModel::HasInviteRole).toBool(), true);
        QCOMPARE(msgModel->data(mIdx, ThreadMessagesModel::InviteTitleRole).toString(), QString("Q1 Product Roadmap Review"));
        QCOMPARE(msgModel->data(mIdx, ThreadMessagesModel::InviteRsvpStatusRole).toString(), QString("NEEDS-ACTION"));

        QTRY_VERIFY([&]() {
            QQuickItem *banner = findQuickItem(window->contentItem(), "inviteBanner");
            return banner && banner->isVisible();
        }());

        backend.rsvpMessageInvite("demo_fastmail::m::fm_m7", "ACCEPTED");
        QCOMPARE(msgModel->data(msgModel->index(0, 0), ThreadMessagesModel::InviteRsvpStatusRole).toString(),
                 QString("ACCEPTED"));
        QCOMPARE(db.calendarEventByUid("demo-rsvp-roadmap-review@mailien.example").rsvpStatus,
                 QString("ACCEPTED"));

        backend.openInviteInCalendar("demo_fastmail::m::fm_m7");
        QCOMPARE(backend.activeModule(), 1);
        QCOMPARE(backend.calendarAnchorDate(), QDate::currentDate().addDays(1).toString("yyyy-MM-dd"));
        QTRY_VERIFY([&]() {
            QQuickItem *calView = findQuickItem(window->contentItem(), "calendarView");
            return calView && calView->isVisible();
        }());

        // 2. Calendar view modes, shortcuts, stepping, and event creation into calendarOccurrencesModel
        backend.setCalendarViewMode("week");
        QCOMPARE(backend.calendarViewMode(), QString("week"));
        backend.setCalendarViewMode("day");
        QCOMPARE(backend.calendarViewMode(), QString("day"));
        backend.setCalendarViewMode("agenda");
        QCOMPARE(backend.calendarViewMode(), QString("agenda"));
        backend.setCalendarViewMode("month");
        QCOMPARE(backend.calendarViewMode(), QString("month"));

        QTest::keyClick(window, 'd');
        QTRY_COMPARE(backend.calendarViewMode(), QString("day"));
        QTest::keyClick(window, 'w');
        QTRY_COMPARE(backend.calendarViewMode(), QString("week"));
        QTest::keyClick(window, 'a');
        QTRY_COMPARE(backend.calendarViewMode(), QString("agenda"));
        QTest::keyClick(window, 'm');
        QTRY_COMPARE(backend.calendarViewMode(), QString("month"));

        const QString anchorBeforeStep = backend.calendarAnchorDate();
        backend.calendarStepPeriod(1);
        QVERIFY(backend.calendarAnchorDate() != anchorBeforeStep);
        backend.calendarStepPeriod(-1);
        QCOMPARE(backend.calendarAnchorDate(), anchorBeforeStep);

        const QString todayIso = QDate::currentDate().toString("yyyy-MM-dd");
        QTest::keyClick(window, 't');
        QTRY_COMPARE(backend.calendarAnchorDate(), todayIso);

        // Verify CalendarView's reactive todayIso / anchorDateIso / weekDays update on date rollover
        {
            QQuickItem *calView = findQuickItem(window->contentItem(), "calendarView");
            QVERIFY(calView);
            QCOMPARE(calView->property("todayIso").toString(), todayIso);
            QCOMPARE(calView->property("anchorDateIso").toString(), todayIso);

            const QDate tomorrow = QDate::currentDate().addDays(1);
            const QString tomorrowIso = tomorrow.toString("yyyy-MM-dd");
            backend.refreshCurrentDateForTest(tomorrow);
            QTRY_COMPARE(calView->property("todayIso").toString(), tomorrowIso);
            QCOMPARE(calView->property("anchorDateIso").toString(), tomorrowIso);
            QCOMPARE(calView->property("miniMonthIso").toString(), tomorrowIso.left(7) + "-01");

            const QVariantList weekDays = calView->property("weekDays").toList();
            QCOMPARE(weekDays.size(), 7);
            bool foundTomorrowAsToday = false;
            for (const QVariant &v : weekDays) {
                const QVariantMap dayMap = v.toMap();
                if (dayMap.value("iso").toString() == tomorrowIso) {
                    QVERIFY(dayMap.value("isToday").toBool());
                    QVERIFY(dayMap.value("isAnchor").toBool());
                    foundTomorrowAsToday = true;
                } else {
                    QVERIFY(!dayMap.value("isToday").toBool());
                }
            }
            QVERIFY(foundTomorrowAsToday);

            // Navigate away from today, then roll forward again: todayIso moves, anchorDateIso stays
            const QDate customAnchor = tomorrow.addDays(5);
            const QString customAnchorIso = customAnchor.toString("yyyy-MM-dd");
            backend.setCalendarAnchorDate(customAnchorIso);
            const QDate dayAfter = tomorrow.addDays(1);
            const QString dayAfterIso = dayAfter.toString("yyyy-MM-dd");
            backend.refreshCurrentDateForTest(dayAfter);
            QTRY_COMPARE(calView->property("todayIso").toString(), dayAfterIso);
            QCOMPARE(calView->property("anchorDateIso").toString(), customAnchorIso);

            // Restore to actual today for remaining checks
            backend.refreshCurrentDateForTest(QDate::currentDate());
            backend.calendarGoToday();
            QTRY_COMPARE(calView->property("todayIso").toString(), todayIso);
            QTRY_COMPARE(calView->property("anchorDateIso").toString(), todayIso);
        }

        QTest::keyClick(window, 'n');
        QTRY_VERIFY(backend.eventEditorOpen());
        QCOMPARE(backend.editingEvent().value("startTime").toString(), QString("10:00"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.eventEditorOpen());

        backend.openNewEvent(todayIso, "14:00");
        QVERIFY(backend.eventEditorOpen());
        auto *eventDialog = window->findChild<QObject *>("eventEditorDialog");
        QVERIFY(eventDialog);
        QTRY_VERIFY(eventDialog->property("opened").toBool());

        QVariantMap evFields = backend.editingEvent();
        evFields.insert("title", QString("QML Phase 2 Verification"));
        evFields.insert("location", QString("Room 42"));
        evFields.insert("description", QString("Created during QML end-to-end test"));
        evFields.insert("startDate", todayIso);
        evFields.insert("startTime", QString("14:00"));
        evFields.insert("endDate", todayIso);
        evFields.insert("endTime", QString("15:00"));
        evFields.insert("allDay", false);
        evFields.insert("reminderMinutes", 15);
        backend.saveEditingEvent(evFields);

        QVERIFY(!backend.eventEditorOpen());
        QTRY_VERIFY(!eventDialog->property("visible").toBool());

        auto *occModel = qobject_cast<QAbstractItemModel *>(backend.calendarOccurrencesModel());
        QVERIFY(occModel);
        bool foundSavedEvent = false;
        for (int i = 0; i < occModel->rowCount(); ++i) {
            const QModelIndex idx = occModel->index(i, 0);
            if (occModel->data(idx, CalendarOccurrencesModel::TitleRole).toString() == QString("QML Phase 2 Verification")) {
                QCOMPARE(occModel->data(idx, CalendarOccurrencesModel::LocationRole).toString(), QString("Room 42"));
                QCOMPARE(occModel->data(idx, CalendarOccurrencesModel::DateIsoRole).toString(), todayIso);
                QCOMPARE(occModel->data(idx, CalendarOccurrencesModel::StartTimeTextRole).toString(), QString("14:00"));
                QCOMPARE(occModel->data(idx, CalendarOccurrencesModel::EndTimeTextRole).toString(), QString("15:00"));
                foundSavedEvent = true;
                break;
            }
        }
        QVERIFY(foundSavedEvent);

        // 3. Contacts module, search, new contact + saveContact, searchCorrespondents, and shortcuts
        backend.setActiveModule(2);
        QCOMPARE(backend.activeModule(), 2);
        QTRY_VERIFY([&]() {
            QQuickItem *contactsView = findQuickItem(window->contentItem(), "contactsView");
            return contactsView && contactsView->isVisible();
        }());

        auto *contactsModel = qobject_cast<QAbstractItemModel *>(backend.contactsModel());
        QVERIFY(contactsModel);
        QCOMPARE(contactsModel->rowCount(), 6);

        backend.setContactsSearchQuery("Soren");
        QCOMPARE(backend.contactsSearchQuery(), QString("Soren"));
        QCOMPARE(contactsModel->rowCount(), 1);
        QCOMPARE(contactsModel->data(contactsModel->index(0, 0), ContactsModel::DisplayNameRole).toString(),
                 QString("Soren Lindqvist"));
        backend.setContactsSearchQuery("");
        QCOMPARE(contactsModel->rowCount(), 6);

        QTest::keyClick(window, 'n');
        QTRY_VERIFY(backend.contactEditing());
        QTest::keyClick(window, 'c');
        QCoreApplication::processEvents();
        QVERIFY(!backend.composeOpen());
        backend.cancelContactEdit();
        QTRY_VERIFY(!backend.contactEditing());

        backend.startNewContact();
        QVERIFY(backend.contactEditing());
        QVariantMap contactFields;
        contactFields.insert("displayName", QString("Freja Nissen"));
        contactFields.insert("givenName", QString("Freja"));
        contactFields.insert("familyName", QString("Nissen"));
        contactFields.insert("email", QString("freja.nissen@nordic.example"));
        contactFields.insert("phone", QString("+45 20 11 22 33"));
        contactFields.insert("organization", QString("Nordic Lab"));
        contactFields.insert("title", QString("QA Architect"));
        backend.saveContact(contactFields);

        QVERIFY(!backend.contactEditing());
        QCOMPARE(contactsModel->rowCount(), 7);
        QCOMPARE(backend.selectedContact().value("displayName").toString(), QString("Freja Nissen"));
        QCOMPARE(backend.selectedContact().value("email").toString(), QString("freja.nissen@nordic.example"));

        backend.searchCorrespondents("freja.nissen@nordic.example");
        auto *corrModel = qobject_cast<QAbstractItemModel *>(backend.correspondentModel());
        QVERIFY(corrModel);
        QCOMPARE(corrModel->rowCount(), 1);
        QCOMPARE(corrModel->data(corrModel->index(0, 0), CorrespondentModel::NameRole).toString(),
                 QString("Freja Nissen"));
        QCOMPARE(corrModel->data(corrModel->index(0, 0), CorrespondentModel::EmailRole).toString(),
                 QString("freja.nissen@nordic.example"));

        // Ctrl+1 / Ctrl+2 / Ctrl+3 module switcher shortcuts
        QTest::keyClick(window, Qt::Key_1, Qt::ControlModifier);
        QTRY_COMPARE(backend.activeModule(), 0);
        QTest::keyClick(window, Qt::Key_2, Qt::ControlModifier);
        QTRY_COMPARE(backend.activeModule(), 1);
        QTest::keyClick(window, Qt::Key_3, Qt::ControlModifier);
        QTRY_COMPARE(backend.activeModule(), 2);

        // 4. Persisted Phase 2 settings toggles
        QVERIFY(backend.keepInTray());
        QVERIFY(backend.eventRemindersEnabled());
        QSignalSpy settingsSpy(&backend, &Backend::settingsChanged);

        backend.setKeepInTray(false);
        QVERIFY(!backend.keepInTray());
        QCOMPARE(db.setting("keep_in_tray"), QString("0"));
        backend.setKeepInTray(true);
        QVERIFY(backend.keepInTray());
        QCOMPARE(db.setting("keep_in_tray"), QString("1"));

        backend.setEventRemindersEnabled(false);
        QVERIFY(!backend.eventRemindersEnabled());
        QCOMPARE(db.setting("event_reminders_enabled"), QString("0"));
        backend.setEventRemindersEnabled(true);
        QVERIFY(backend.eventRemindersEnabled());
        QCOMPARE(db.setting("event_reminders_enabled"), QString("1"));
        QCOMPARE(settingsSpy.count(), 4);

        QCoreApplication::processEvents();
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
        QVERIFY2(s_qtWarnings.isEmpty(), qPrintable(s_qtWarnings.join('\n')));
    }

    void readerPaneScrollingAndNotificationGuard() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        DbStore db(dir.filePath("scroll.db"));
        QVERIFY(db.open());
        DemoSeed::seed(&db);

        // Add a thread with a long body and multiple replies that exceeds the reader viewport
        const QString accId = db.accounts().first().id;
        const MailboxRecord inboxMb = db.mailboxByRole(accId, "inbox");
        QVERIFY(!inboxMb.id.isEmpty());

        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        QString longBody;
        for (int i = 0; i < 80; ++i)
            longBody += QString("Paragraph %1: This is a long email message used to verify vertical scrolling below the fold.\n\n").arg(i + 1);

        const QString threadId = accId + "::t::scroll_thread_1";
        MessageRecord m1;
        m1.id = accId + "::m::scroll_m1";
        m1.accountId = accId;
        m1.remoteId = "scroll_m1";
        m1.threadId = threadId;
        m1.remoteThreadId = "scroll_thread_1";
        m1.subject = "Long Scrollable Thread";
        m1.fromName = "Alice";
        m1.fromEmail = "alice@example.com";
        m1.to = {EmailAddress{"Bob", "bob@example.com"}};
        m1.dateMs = nowMs - 120000;
        m1.snippet = "First long message";
        m1.bodyText = longBody;
        m1.isRead = false;
        m1.remoteMailboxIds = {inboxMb.remoteId};

        MessageRecord m2 = m1;
        m2.id = accId + "::m::scroll_m2";
        m2.remoteId = "scroll_m2";
        m2.fromName = "Bob";
        m2.fromEmail = "bob@example.com";
        m2.dateMs = nowMs - 60000;
        m2.snippet = "Reply below the fold";
        m2.bodyText = longBody;
        m2.isRead = false;

        QVERIFY(db.upsertMessagesBatch(accId, {m1, m2}, true));

        Theme theme(dir.filePath("missing_theme"));
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        Translator translator;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        window->resize(1200, 620);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));

        std::function<QQuickItem *(QQuickItem *, const QString &)> findQuickItem =
            [&](QQuickItem *parent, const QString &objName) -> QQuickItem * {
            if (!parent)
                return nullptr;
            if (parent->objectName() == objName)
                return parent;
            for (QQuickItem *child : parent->childItems()) {
                if (auto *found = findQuickItem(child, objName))
                    return found;
            }
            return nullptr;
        };

        backend.selectThread(threadId);
        QTRY_COMPARE(backend.selectedThreadId(), threadId);

        QQuickItem *msgList = findQuickItem(window->contentItem(), "threadMessagesList");
        QVERIFY(msgList);
        QVERIFY(window->findChild<QObject *>("readerScrollBar") != nullptr);

        QTRY_VERIFY2(msgList->property("contentHeight").toReal() > msgList->height() + 200.0,
                     qPrintable(QString("Expected scrollable contentHeight (%1) > height (%2)")
                                    .arg(msgList->property("contentHeight").toReal())
                                    .arg(msgList->height())));

        // Scroll down and back up via scrollByY (the method HtmlWebView's WheelHandler calls)
        QCOMPARE(msgList->property("contentY").toReal(), 0.0);
        QVariant scrolled = false;
        QVERIFY(QMetaObject::invokeMethod(msgList, "scrollByY",
                                          Q_RETURN_ARG(QVariant, scrolled),
                                          Q_ARG(QVariant, 300.0)));
        QVERIFY(scrolled.toBool());
        QCOMPARE(msgList->property("contentY").toReal(), 300.0);

        // PgDown scrolls further down, PgUp scrolls back up
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QTest::keyClick(window, Qt::Key_PageDown);
        QTRY_VERIFY(msgList->property("contentY").toReal() > 300.0);
        const qreal afterPgDown = msgList->property("contentY").toReal();
        QTest::keyClick(window, Qt::Key_PageUp);
        QTRY_VERIFY(msgList->property("contentY").toReal() < afterPgDown);

        // Switching to a different thread resets reader scroll position to top
        QTest::keyClick(window, 'j');
        QTRY_VERIFY(backend.selectedThreadId() != threadId);
        QTRY_COMPARE(msgList->property("contentY").toReal(), 0.0);

        // Verify HtmlWebView.qml wheel interception and no +16 contentsSize growth loop
        QFile webQml(":/HtmlWebView.qml");
        QVERIFY(webQml.open(QIODevice::ReadOnly));
        const QByteArray webSrc = webQml.readAll();
        QVERIFY(webSrc.contains("webWheelCatcher"));
        QVERIFY(webSrc.contains("acceptedButtons: Qt.NoButton"));
        QVERIFY(webSrc.contains("onWheel:"));
        QVERIFY(webSrc.contains("scrollTarget"));
        QVERIFY(!webSrc.contains("contentsSize.height) + 16"));

        QCoreApplication::processEvents();
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void draftEditingSavingSendingAndDiscarding() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        std::function<QQuickItem *(QQuickItem *, const QString &)> findItem =
            [&](QQuickItem *parent, const QString &objName) -> QQuickItem * {
            if (!parent)
                return nullptr;
            if (parent->objectName() == objName)
                return parent;
            for (QQuickItem *child : parent->childItems()) {
                if (auto *found = findItem(child, objName))
                    return found;
            }
            return nullptr;
        };

        // 1. Switch to Drafts and verify seeded draft is recognized as editable draft-only thread
        backend.selectScope("unified:drafts");
        QTRY_COMPARE(backend.selectedThreadId(), QString("demo_fastmail::t::fm_t6"));
        QVERIFY(backend.selectedThreadHasDraft());
        QVERIFY(backend.selectedThreadIsDraftOnly());
        QCOMPARE(backend.selectedThreadDraftMessageId(), QString("demo_fastmail::m::fm_m8"));

        QQuickItem *editDraftBtn = findItem(window->contentItem(), "editDraftBtn");
        QQuickItem *discardDraftBtn = findItem(window->contentItem(), "discardDraftBtn");
        QQuickItem *draftBanner = findItem(window->contentItem(), "draftBanner");
        QVERIFY(editDraftBtn && editDraftBtn->isVisible());
        QVERIFY(discardDraftBtn && discardDraftBtn->isVisible());
        QVERIFY(draftBanner && draftBanner->isVisible());

        // 2. Press Return to open the selected draft in ComposeOverlay
        auto *composeOverlay = window->findChild<QObject *>("composeOverlay");
        QVERIFY(composeOverlay);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(backend.composeOpen());
        QTRY_VERIFY(composeOverlay->property("opened").toBool());
        QVERIFY(backend.composeEditingDraft());
        QCOMPARE(backend.composeTo(), QString("Soren Lindqvist <soren@nordicstudio.example>"));
        QCOMPARE(backend.composeCc(), QString("Clara Vance <clara@designworks.example>"));
        QCOMPARE(backend.composeSubject(), QString("Draft: v0.5 release notes outline"));
        QVERIFY(backend.composeBodyHtml().contains("Editable drafts"));

        // Verify QML compose fields are populated cleanly and preserve rich HTML hyperlinks
        auto *toField = window->findChild<QObject *>("composeToField");
        auto *ccField = window->findChild<QObject *>("composeCcField");
        auto *subjectField = window->findChild<QObject *>("composeSubjectField");
        auto *bodyEditor = window->findChild<QObject *>("composeBodyEditor");
        QVERIFY(toField && ccField && subjectField && bodyEditor);
        QCOMPARE(toField->property("text").toString(), backend.composeTo());
        QCOMPARE(ccField->property("text").toString(), backend.composeCc());
        QCOMPARE(subjectField->property("text").toString(), backend.composeSubject());
        QVERIFY(backend.composeBodyHtml().contains("href=\"https://omarchy.org/\""));
        auto *richEditor = qobject_cast<RichTextEditor *>(backend.composeEditor());
        QVERIFY(richEditor);
        QVERIFY(richEditor->exportCleanHtml().contains("<a href=\"https://omarchy.org/\">Omarchy</a>"));
        QVERIFY(richEditor->exportCleanHtml().contains("<strong>v0.5 notes</strong>"));
        QVERIFY(richEditor->exportCleanHtml().contains("<ul>"));
        // Verify rendered plain text inside the editor shows "Omarchy" cleanly (not raw "<https://omarchy.org/>")
        QVERIFY(!bodyEditor->property("text").toString().contains("&lt;https://omarchy.org/&gt;"));

        // Verify rich-text formatting actions (bold, italic, underline, strike, link, bullet, quote)
        backend.setComposeBodyHtml("<p>Check Docker and Traefik</p>");
        // Select "Docker" (positions 6..12) and apply hyperlink + bold
        richEditor->updateCursor(12, 6, 12);
        richEditor->applyLink("docker.com", "Docker");
        QVERIFY(backend.composeBodyHtml().contains("<a href=\"https://docker.com\">Docker</a>"));
        QVERIFY(richEditor->exportPlainText().contains("Docker (https://docker.com)"));
        // Cursor inside link exposes currentLinkHref & currentLinkText
        richEditor->updateCursor(8, 8, 8);
        QCOMPARE(richEditor->currentLinkHref(), QString("https://docker.com"));
        QCOMPARE(richEditor->currentLinkText(), QString("Docker"));
        // Edit existing link and verify clean HTML has no dark-mode color baked in
        richEditor->applyLink("https://www.docker.com/", "Docker Engine");
        QVERIFY(backend.composeBodyHtml().contains("<a href=\"https://www.docker.com/\">Docker Engine</a>"));
        QVERIFY(!backend.composeBodyHtml().contains("color:#"));
        // Bold & italic & underline & bullet list & quote
        richEditor->updateCursor(5, 0, 5);
        richEditor->toggleBold();
        richEditor->toggleItalic();
        QVERIFY(backend.composeBodyHtml().contains("<strong><em>Check</em></strong>"));
        richEditor->toggleBulletList();
        QVERIFY(backend.composeBodyHtml().contains("<ul>"));
        QVERIFY(richEditor->exportPlainText().startsWith("- "));
        richEditor->toggleBlockquote();
        QVERIFY(backend.composeBodyHtml().contains("<blockquote"));
        QVERIFY(richEditor->exportPlainText().startsWith("> "));
        // Remove link leaves clean text without anchor
        richEditor->updateCursor(8, 8, 8);
        richEditor->removeLink();
        QVERIFY(!backend.composeBodyHtml().contains("<a href="));

        // Regression: selecting text in bodyEditor, opening the QML link bar (which moves focus to linkUrlField),
        // and applying a URL must link the selected text in-place instead of duplicating it!
        backend.setComposeBodyHtml("<p>Also a bundled offer that beats it.</p>");
        QCoreApplication::processEvents();
        QVERIFY(QMetaObject::invokeMethod(bodyEditor, "forceActiveFocus"));
        QVERIFY(QMetaObject::invokeMethod(bodyEditor, "select", Q_ARG(int, 7), Q_ARG(int, 21))); // "bundled offer "
        QVERIFY(QMetaObject::invokeMethod(composeOverlay, "openLinkBar"));
        auto *linkUrlField = window->findChild<QObject *>("linkUrlField");
        auto *linkTextField = window->findChild<QObject *>("linkTextField");
        QVERIFY(linkUrlField && linkTextField);
        QCOMPARE(linkTextField->property("text").toString(), QString("bundled offer"));
        linkUrlField->setProperty("text", "https://example.com/bundle");
        QVERIFY(QMetaObject::invokeMethod(composeOverlay, "submitLinkBar"));
        QCOMPARE(richEditor->exportPlainText().count("bundled offer"), 1);
        QVERIFY(backend.composeBodyHtml().contains("<a href=\"https://example.com/bundle\">bundled offer</a> that"));

        // Regression: round-tripping blank paragraphs and blockquotes must be 100% idempotent (zero <br> explosion)
        const QString complexHtml = "<p>Paragraph 1</p><p><br></p><p>Paragraph 2</p>"
                                    "<blockquote><p>Quote 1</p><p><br></p><p>Quote 2</p></blockquote>";
        richEditor->setHtmlContent(complexHtml, true);
        const QString rt1 = richEditor->exportCleanHtml();
        richEditor->setHtmlContent(rt1, true);
        const QString rt2 = richEditor->exportCleanHtml();
        richEditor->setHtmlContent(rt2, true);
        const QString rt3 = richEditor->exportCleanHtml();
        QCOMPARE(rt2, rt1);
        QCOMPARE(rt3, rt1);
        QCOMPARE(rt1.count("<br><br><br>"), 0);

        // Regression: speech-to-text / multi-char insert burst after applyLink must not duplicate newlines or corrupt text
        richEditor->setHtmlContent("<p>Check out </p>", true);
        richEditor->updateCursor(10, 10, 10);
        richEditor->applyLink("https://example.com/", "Example");
        QVERIFY(QMetaObject::invokeMethod(bodyEditor, "insert",
                                          Q_ARG(int, bodyEditor->property("cursorPosition").toInt()),
                                          Q_ARG(QString, " and then dictated text with storage, YouTube, and more.")));
        QCoreApplication::processEvents();
        richEditor->flushChanges();
        const QString afterDictation = richEditor->exportPlainText();
        QVERIFY(afterDictation.contains("and then dictated text with storage, YouTube, and more."));
        QCOMPARE(afterDictation.count('\n'), 0);

        // 3. Edit draft subject & long body -> verify body editor scrolls with wheel & cursor
        QString longDraftBody = "<p>Hi Soren,</p><p>Draft editing works end-to-end now with <a href=\"https://traefik.io/\">Traefik</a>!</p>";
        for (int i = 0; i < 40; ++i)
            longDraftBody += QString("<p>Line %1: Reviewing draft scrolling inside the compose body editor.</p>").arg(i + 1);
        backend.setComposeSubject("Final v0.5 release notes");
        backend.setComposeBodyHtml(longDraftBody);

        auto *bodyFlickable = window->findChild<QQuickItem *>("composeBodyFlickable");
        auto *bodyScrollBar = window->findChild<QObject *>("composeBodyScrollBar");
        QVERIFY(bodyFlickable && bodyScrollBar);
        QTRY_VERIFY2(bodyFlickable->property("contentHeight").toReal() > bodyFlickable->height() + 100.0,
                     qPrintable(QString("Compose body not scrollable: contentHeight=%1 height=%2")
                                    .arg(bodyFlickable->property("contentHeight").toReal())
                                    .arg(bodyFlickable->height())));
        QTRY_VERIFY(bodyScrollBar->property("size").toReal() < 1.0);

        // Mouse wheel over compose body scrolls contentY down
        const QPointF flickCenter = bodyFlickable->mapToScene(QPointF(bodyFlickable->width() / 2.0, bodyFlickable->height() / 2.0));
        QWheelEvent wheelDown(flickCenter, window->mapToGlobal(flickCenter), QPoint(), QPoint(0, -240),
                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(window, &wheelDown);
        QTRY_VERIFY2(bodyFlickable->property("contentY").toReal() > 0.0,
                     qPrintable(QString("Wheel did not scroll compose body: contentY=%1")
                                    .arg(bodyFlickable->property("contentY").toReal())));

        // Moving cursor to end of text keeps cursor in view near bottom
        bodyEditor->setProperty("cursorPosition", bodyEditor->property("length").toInt());
        QTRY_VERIFY(bodyFlickable->property("contentY").toReal() > 100.0);

        backend.closeCompose();
        QTRY_VERIFY(!backend.composeOpen());
        QCOMPARE(backend.selectedThreadSubject(), QString("Final v0.5 release notes"));
        QVERIFY(db.message("demo_fastmail::m::fm_m8").bodyHtml.contains("href=\"https://traefik.io/\""));
        QVERIFY(db.message("demo_fastmail::m::fm_m8").bodyText.contains("Draft editing works end-to-end now"));

        // 4. Re-open edited draft and send it -> removes draft from Drafts
        backend.openDraftForThread("demo_fastmail::t::fm_t6");
        QTRY_VERIFY(backend.composeOpen());
        QCOMPARE(backend.composeSubject(), QString("Final v0.5 release notes"));
        QVERIFY(backend.composeBodyHtml().contains("Draft editing works end-to-end now"));
        QVERIFY(backend.composeBodyHtml().contains("href=\"https://traefik.io/\""));
        backend.sendCompose();
        QTRY_VERIFY(!backend.composeOpen());
        QCOMPARE(db.queryThreads("unified:drafts").size(), 0);
        QVERIFY(backend.selectedThreadId().isEmpty());

        // 5. Compose a brand-new message, save as local draft, verify it shows up in Drafts, edit & discard
        backend.openNewCompose();
        QTRY_VERIFY(backend.composeOpen());
        QVERIFY(!backend.composeEditingDraft());
        backend.setComposeTo("clara@designworks.example");
        backend.setComposeSubject("New local draft");
        backend.setComposeBodyHtml("Work in progress body");
        backend.closeCompose();
        QTRY_VERIFY(!backend.composeOpen());

        const auto draftsAfterSave = db.queryThreads("unified:drafts");
        QCOMPARE(draftsAfterSave.size(), 1);
        QCOMPARE(draftsAfterSave.first().subject, QString("New local draft"));
        QVERIFY(draftsAfterSave.first().hasDraft);

        backend.selectThread(draftsAfterSave.first().id);
        QVERIFY(backend.selectedThreadHasDraft());
        QVERIFY(backend.selectedThreadIsDraftOnly());
        backend.discardSelectedDraft();
        QCOMPARE(db.queryThreads("unified:drafts").size(), 0);

        // 6. Mixed thread (received message + draft reply): discarding draft keeps received message intact
        MessageRecord replyDraft;
        replyDraft.accountId = "demo_fastmail";
        replyDraft.remoteId = "fm_m_reply_draft";
        replyDraft.remoteThreadId = "fm_t2";
        replyDraft.fromName = "Maya Lin";
        replyDraft.fromEmail = "maya.lin@fastmail.example";
        replyDraft.to = {{"Clara Vance", "clara@designworks.example"}};
        replyDraft.subject = "Re: Weekend flight itinerary to Copenhagen";
        replyDraft.bodyText = "Thanks Clara, see you Friday!";
        replyDraft.dateMs = QDateTime::currentMSecsSinceEpoch();
        replyDraft.isRead = true;
        replyDraft.isDraft = true;
        replyDraft.remoteMailboxIds = {"fm_drafts"};
        QVERIFY(db.upsertMessagesBatch("demo_fastmail", {replyDraft}, true));

        backend.selectScope("unified:inbox");
        backend.selectThread("demo_fastmail::t::fm_t2");
        QVERIFY(backend.selectedThreadHasDraft());
        QVERIFY(!backend.selectedThreadIsDraftOnly());
        QCOMPARE(backend.selectedThreadDraftMessageId(), QString("demo_fastmail::m::fm_m_reply_draft"));
        QVERIFY(editDraftBtn->isVisible());
        QVERIFY(!discardDraftBtn->isVisible());

        backend.discardDraftMessage("demo_fastmail::m::fm_m_reply_draft");
        QVERIFY(!backend.selectedThreadHasDraft());
        QCOMPARE(db.threadMessages("demo_fastmail::t::fm_t2").size(), 1);
        QCOMPARE(db.threadMessages("demo_fastmail::t::fm_t2").first().remoteId, QString("fm_m4"));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void providerDraftSaveSendAndDelete() {
        // Part 1: Fastmail JMAP saveDraft, sendDraft (destroys old remote draft), deleteDraft
        {
            MiniHttpServer server;
            QStringList destroyedIds;
            QList<QJsonObject> createdEmails;
            int submissionCount = 0;

            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                if (req.path == "/jmap/session") {
                    const QString apiUrl = QString("http://127.0.0.1:%1/jmap/api").arg(server.serverPort());
                    const QJsonObject sess{
                        {"apiUrl", apiUrl},
                        {"uploadUrl", apiUrl + "/upload/{accountId}"},
                        {"downloadUrl", apiUrl + "/dl/{accountId}/{blobId}"},
                        {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u1"}}},
                        {"capabilities", QJsonObject{
                            {"urn:ietf:params:jmap:core", QJsonObject{}},
                            {"urn:ietf:params:jmap:mail", QJsonObject{}},
                            {"urn:ietf:params:jmap:submission", QJsonObject{}},
                        }},
                    };
                    return {200, QJsonDocument(sess).toJson()};
                }
                const auto doc = QJsonDocument::fromJson(req.body).object();
                QJsonArray resps;
                for (const auto &callV : doc.value("methodCalls").toArray()) {
                    const auto call = callV.toArray();
                    const QString name = call[0].toString();
                    const QJsonObject args = call[1].toObject();
                    const QString tag = call[2].toString();
                    if (name == "Email/set") {
                        QJsonObject created;
                        if (args.contains("create")) {
                            const QJsonObject cObj = args.value("create").toObject();
                            for (auto it = cObj.begin(); it != cObj.end(); ++it) {
                                createdEmails << it.value().toObject();
                                const QString newId = QString("e_created_%1").arg(createdEmails.size());
                                created.insert(it.key(), QJsonObject{{"id", newId}, {"threadId", "th_draft"}});
                            }
                        }
                        QJsonArray destArr;
                        for (const auto &dv : args.value("destroy").toArray()) {
                            destroyedIds << dv.toString();
                            destArr.append(dv.toString());
                        }
                        resps.append(QJsonArray{"Email/set", QJsonObject{
                            {"accountId", "u1"},
                            {"created", created},
                            {"destroyed", destArr},
                        }, tag});
                    } else if (name == "EmailSubmission/set") {
                        ++submissionCount;
                        resps.append(QJsonArray{"EmailSubmission/set", QJsonObject{
                            {"accountId", "u1"},
                            {"created", QJsonObject{{"sub0", QJsonObject{{"id", "sub_id_1"}}}}},
                        }, tag});
                    } else if (name == "Mailbox/get") {
                        resps.append(QJsonArray{"Mailbox/get", QJsonObject{{"accountId", "u1"}, {"state", "mb1"}, {"list", QJsonArray{}}}, tag});
                    } else if (name == "Mailbox/changes" || name == "Email/changes") {
                        resps.append(QJsonArray{name, QJsonObject{{"newState", "s2"}, {"created", QJsonArray{}}, {"updated", QJsonArray{}}, {"destroyed", QJsonArray{}}}, tag});
                    } else if (name == "Identity/get") {
                        resps.append(QJsonArray{"Identity/get", QJsonObject{{"accountId", "u1"}, {"list", QJsonArray{}}}, tag});
                    } else if (name == "Email/query") {
                        resps.append(QJsonArray{"Email/query", QJsonObject{{"ids", QJsonArray{}}}, tag});
                    }
                }
                return {200, QJsonDocument(QJsonObject{{"methodResponses", resps}}).toJson()};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "test_fm_drafts";
            acc.provider = "fastmail_jmap";
            acc.email = "maya@fastmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "jmap_token", "fmu1-test");

            QVERIFY(db.upsertMailboxes(acc.id, {
                {acc.id + "::mb::dr", acc.id, "dr", "Drafts", "Drafts", {}, "drafts", {}, 0, 1, 0},
                {acc.id + "::mb::sn", acc.id, "sn", "Sent", "Sent", {}, "sent", {}, 1, 0, 0},
            }, true));
            IdentityRecord idRec{acc.id + "::id::1", acc.id, "id1", "Maya", "maya@fastmail.example", {}, {}, true};
            QVERIFY(db.replaceIdentities(acc.id, {idRec}));

            MessageRecord existingDraft;
            existingDraft.accountId = acc.id;
            existingDraft.remoteId = "e_draft_orig";
            existingDraft.remoteThreadId = "th_draft";
            existingDraft.fromName = "Maya";
            existingDraft.fromEmail = "maya@fastmail.example";
            existingDraft.to = {{"Bob", "bob@test.example"}};
            existingDraft.subject = "Original draft";
            existingDraft.bodyText = "Old body";
            existingDraft.dateMs = QDateTime::currentMSecsSinceEpoch();
            existingDraft.isRead = true;
            existingDraft.isDraft = true;
            existingDraft.remoteMailboxIds = {"dr"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {existingDraft}, true));

            SyncEngine engine(&db, &secrets);
            engine.registerProviderForTest(acc.id, new JmapProvider(acc, &db, &secrets));

            // 1. Save updated draft -> creates new draft & destroys old e_draft_orig
            DraftRecord d;
            d.id = "local_d1";
            d.accountId = acc.id;
            d.remoteDraftId = "e_draft_orig";
            d.identityId = idRec.id;
            d.to = {{"Bob", "bob@test.example"}};
            d.subject = "Updated JMAP draft";
            d.bodyText = "Updated body";
            d.bodyHtml = "<p>Updated body</p>";

            bool saveDone = false;
            QString savedRemoteId;
            engine.saveDraft(d, idRec, "e_draft_orig", [&](bool ok, const QString &rid, const QString &, const QString &) {
                saveDone = ok;
                savedRemoteId = rid;
            });
            QTRY_VERIFY(saveDone);
            QCOMPARE(savedRemoteId, QString("e_created_1"));
            QVERIFY(destroyedIds.contains("e_draft_orig"));
            QVERIFY(db.message(acc.id + "::m::e_draft_orig").id.isEmpty());
            QCOMPARE(db.message(acc.id + "::m::e_created_1").subject, QString("Updated JMAP draft"));

            // 2. Send edited draft -> submits email & destroys e_created_1
            d.remoteDraftId = savedRemoteId;
            bool sendDone = false;
            engine.sendDraft(d, idRec, [&](bool ok, const QString &) { sendDone = ok; });
            QTRY_VERIFY(sendDone);
            QCOMPARE(submissionCount, 1);
            QVERIFY(destroyedIds.contains("e_created_1"));
            QVERIFY(db.message(acc.id + "::m::e_created_1").id.isEmpty());

            // 3. Explicit deleteDraft destroys remote draft
            bool delDone = false;
            engine.deleteDraft(acc.id, "e_other_draft", [&](bool ok, const QString &) { delDone = ok; });
            QTRY_VERIFY(delDone);
            QVERIFY(destroyedIds.contains("e_other_draft"));
        }

        // Part 2: Gmail API saveDraft (PUT /drafts/{id}), sendDraft (POST /messages/send + DELETE /drafts/{id}), deleteDraft
        {
            MiniHttpServer server;
            QStringList requestsSeen;

            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                requestsSeen << (req.method + " " + req.path);
                if (req.method == "GET" && req.path.startsWith("/drafts")) {
                    const QJsonObject out{
                        {"drafts", QJsonArray{
                            QJsonObject{{"id", "d_100"}, {"message", QJsonObject{{"id", "gm_draft_m1"}, {"threadId", "gm_th_1"}}}},
                            QJsonObject{{"id", "d_100"}, {"message", QJsonObject{{"id", "gm_draft_m2"}, {"threadId", "gm_th_1"}}}},
                        }},
                    };
                    return {200, QJsonDocument(out).toJson()};
                }
                if (req.method == "PUT" && req.path == "/drafts/d_100") {
                    const QJsonObject out{
                        {"id", "d_100"},
                        {"message", QJsonObject{{"id", "gm_draft_m2"}, {"threadId", "gm_th_1"}}},
                    };
                    return {200, QJsonDocument(out).toJson()};
                }
                if (req.method == "POST" && req.path == "/messages/send") {
                    return {200, QJsonDocument(QJsonObject{{"id", "gm_sent_1"}, {"threadId", "gm_th_1"}}).toJson()};
                }
                if (req.method == "DELETE" && req.path == "/drafts/d_100") {
                    return {204, {}};
                }
                if (req.method == "GET" && req.path == "/labels") {
                    return {200, QJsonDocument(QJsonObject{{"labels", QJsonArray{}}}).toJson()};
                }
                if (req.method == "GET" && req.path == "/settings/sendAs") {
                    return {200, QJsonDocument(QJsonObject{{"sendAs", QJsonArray{}}}).toJson()};
                }
                if (req.method == "GET" && req.path == "/profile") {
                    return {200, QJsonDocument(QJsonObject{{"historyId", "500"}}).toJson()};
                }
                if (req.method == "GET" && req.path.startsWith("/threads")) {
                    return {200, QJsonDocument(QJsonObject{{"threads", QJsonArray{}}}).toJson()};
                }
                return {200, QByteArray("{}")};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "test_gm_drafts";
            acc.provider = "gmail_oauth";
            acc.email = "maya@gmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "gmail_access_token", "tok_test");

            QVERIFY(db.upsertMailboxes(acc.id, {
                {acc.id + "::mb::DRAFT", acc.id, "DRAFT", "Drafts", "Drafts", {}, "drafts", {}, 0, 1, 0},
            }, true));
            IdentityRecord idRec{acc.id + "::id::1", acc.id, "maya@gmail.example", "Maya", "maya@gmail.example", {}, {}, true};
            QVERIFY(db.replaceIdentities(acc.id, {idRec}));

            MessageRecord gmDraft;
            gmDraft.accountId = acc.id;
            gmDraft.remoteId = "gm_draft_m1";
            gmDraft.remoteThreadId = "gm_th_1";
            gmDraft.subject = "Gmail Draft";
            gmDraft.bodyText = "Initial";
            gmDraft.dateMs = QDateTime::currentMSecsSinceEpoch();
            gmDraft.isRead = true;
            gmDraft.isDraft = true;
            gmDraft.remoteMailboxIds = {"DRAFT"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {gmDraft}, true));

            SyncEngine engine(&db, &secrets);
            engine.registerProviderForTest(acc.id, new GmailApiProvider(acc, &db, &secrets));

            // 1. Update existing Gmail draft via PUT /drafts/d_100
            DraftRecord d;
            d.id = "gm_local_1";
            d.accountId = acc.id;
            d.remoteDraftId = "gm_draft_m1";
            d.threadRemoteId = "gm_th_1";
            d.identityId = idRec.id;
            d.to = {{"Devon", "devon@osscloud.example"}};
            d.subject = "Gmail Draft Edited";
            d.bodyText = "Edited text";
            d.bodyHtml = "<p>Edited text</p>";

            bool saveDone = false;
            QString savedRemoteId;
            engine.saveDraft(d, idRec, "gm_draft_m1", [&](bool ok, const QString &rid, const QString &, const QString &) {
                saveDone = ok;
                savedRemoteId = rid;
            });
            QTRY_VERIFY(saveDone);
            QCOMPARE(savedRemoteId, QString("gm_draft_m2"));
            QVERIFY(requestsSeen.contains("PUT /drafts/d_100"));
            QVERIFY(db.message(acc.id + "::m::gm_draft_m1").id.isEmpty());
            QCOMPARE(db.message(acc.id + "::m::gm_draft_m2").subject, QString("Gmail Draft Edited"));

            // 2. Send edited Gmail draft -> POST /messages/send AND DELETE /drafts/d_100
            d.remoteDraftId = savedRemoteId;
            bool sendDone = false;
            engine.sendDraft(d, idRec, [&](bool ok, const QString &) { sendDone = ok; });
            QTRY_VERIFY(sendDone);
            QVERIFY(requestsSeen.contains("POST /messages/send"));
            QVERIFY(requestsSeen.contains("DELETE /drafts/d_100"));
            QVERIFY(db.message(acc.id + "::m::gm_draft_m2").id.isEmpty());
        }
    }

    void remoteImagesLoadingAndOpaqueWebView() {
        // 1. Protocol-relative image/CSS and link URLs are normalized to https://
        //    so loadHtml(..., "about:blank") resolves them properly, while clickable
        //    <a href="//..."> links alone do NOT trigger remote image blocking.
        const auto protoLinkOnly = HtmlSanitizer::sanitize(
            QStringLiteral("<p><a href=\"//example.com/page\">Link</a></p>"));
        QVERIFY(!protoLinkOnly.hasRemoteImages);
        QVERIFY(protoLinkOnly.sanitizedHtml.contains(QStringLiteral("href=\"https://example.com/page\"")));

        const auto protoSan = HtmlSanitizer::sanitize(
            QStringLiteral("<p><a href=\"//example.com/page\">Link</a><img src=\"//cdn.example.com/hero.png\"><div style=\"background:url(//cdn.example.com/bg.jpg)\"></div></p>"));
        QVERIFY(protoSan.hasRemoteImages);
        QVERIFY(protoSan.sanitizedHtml.contains(QStringLiteral("src=\"https://cdn.example.com/hero.png\"")));
        QVERIFY(protoSan.sanitizedHtml.contains(QStringLiteral("url(https://cdn.example.com/bg.jpg)")));
        QVERIFY(protoSan.sanitizedHtml.contains(QStringLiteral("href=\"https://example.com/page\"")));

        // 2. Backend remote images policy updates BEFORE threadMessagesModel resets when switching threads
        //    and emits remoteImagesChanged so HtmlWebView reloads on "Load Images" or Settings toggle.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QString blockedThreadId;
        QString remoteThreadId;
        const auto threads = db.queryThreads("unified:inbox", "all", {}, 50, 0);
        for (const auto &t : threads) {
            bool hasRemote = false;
            for (const auto &m : db.threadMessages(t.id)) {
                if (m.hasRemoteImages)
                    hasRemote = true;
            }
            if (hasRemote && remoteThreadId.isEmpty())
                remoteThreadId = t.id;
            else if (!hasRemote && blockedThreadId.isEmpty())
                blockedThreadId = t.id;
        }
        QVERIFY(!remoteThreadId.isEmpty());
        QVERIFY(!blockedThreadId.isEmpty());

        backend.selectThread(remoteThreadId);
        QCOMPARE(backend.remoteImagesShown(), false);

        QSignalSpy remoteSpy(&backend, &Backend::remoteImagesChanged);
        backend.allowRemoteImagesForThread();
        QCOMPARE(backend.remoteImagesShown(), true);
        QVERIFY(remoteSpy.count() >= 1);

        // Verify remoteImagesShown is already updated BEFORE modelReset fires when switching threads.
        auto *msgModel = qobject_cast<QAbstractItemModel *>(backend.threadMessagesModel());
        QVERIFY(msgModel);
        bool remoteStateAtReset = true;
        QMetaObject::Connection conn = connect(msgModel, &QAbstractItemModel::modelReset, this, [&] {
            remoteStateAtReset = backend.remoteImagesShown();
        });
        backend.selectThread(blockedThreadId);
        QCOMPARE(remoteStateAtReset, false);
        QCOMPARE(backend.remoteImagesShown(), false);

        remoteStateAtReset = false;
        backend.selectThread(remoteThreadId);
        QCOMPARE(remoteStateAtReset, true);
        QCOMPARE(backend.remoteImagesShown(), true);
        disconnect(conn);

        // Settings toggle ("allow" -> "block" -> "allow") updates remoteImagesShown and persists.
        backend.selectThread(blockedThreadId);
        QCOMPARE(backend.remoteImagesShown(), false);
        remoteSpy.clear();
        backend.setRemoteImagesDefault("allow");
        QCOMPARE(backend.remoteImagesShown(), true);
        QVERIFY(remoteSpy.count() >= 1);
        QCOMPARE(db.setting("remote_images_default"), QString("allow"));

        // Fresh Backend instance honors persisted remote_images_default = "allow" immediately.
        Backend backendAllow(&theme, &db, &secrets, nullptr, false, false);
        QCOMPARE(backendAllow.remoteImagesDefault(), QString("allow"));
        QCOMPARE(backendAllow.remoteImagesShown(), true);

        // 3. Verify QML wiring for remote image reloading and opaque WebEngineView backing.
        QFile readerQml(":/ReaderPane.qml");
        QVERIFY(readerQml.open(QIODevice::ReadOnly));
        const QByteArray readerSrc = readerQml.readAll();
        QVERIFY(readerSrc.contains("loadImagesBtn"));
        QVERIFY(readerSrc.contains("property: \"remoteImagesAllowed\""));
        QVERIFY(readerSrc.contains("value: backend.remoteImagesShown"));
        QVERIFY(readerSrc.indexOf("property: \"remoteImagesAllowed\"")
                < readerSrc.indexOf("property: \"htmlContent\""));

        QFile webQml(":/HtmlWebView.qml");
        QVERIFY(webQml.open(QIODevice::ReadOnly));
        const QByteArray webSrc = webQml.readAll();
        QVERIFY(webSrc.contains("Rectangle {"));
        QVERIFY(webSrc.contains("property bool remoteImagesAllowed: false"));
        QVERIFY(webSrc.contains("onRemoteImagesAllowedChanged:"));
        QVERIFY(webSrc.contains("onRenderProcessTerminated:"));
    }

    void webEngineSoftwareCompositingFlags() {
        QCOMPARE(DesktopIntegration::webEngineChromiumFlags(QString()),
                 QStringLiteral("--disable-gpu-compositing"));
        QCOMPARE(DesktopIntegration::webEngineChromiumFlags(QStringLiteral("--no-sandbox --force-dark-mode")),
                 QStringLiteral("--no-sandbox --force-dark-mode --disable-gpu-compositing"));
        QCOMPARE(DesktopIntegration::webEngineChromiumFlags(QStringLiteral("--disable-gpu-compositing")),
                 QStringLiteral("--disable-gpu-compositing"));
        QCOMPARE(DesktopIntegration::webEngineChromiumFlags(QStringLiteral("--enable-gpu-compositing --no-sandbox")),
                 QStringLiteral("--enable-gpu-compositing --no-sandbox"));
        QCOMPARE(DesktopIntegration::webEngineChromiumFlags(QStringLiteral("--disable-gpu")),
                 QStringLiteral("--disable-gpu"));
    }

    void searchBoxClearButtonAndEscape() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto findItem = [&](const QString &name) -> QQuickItem * {
            std::function<QQuickItem *(QQuickItem *)> walk = [&](QQuickItem *p) -> QQuickItem * {
                if (!p)
                    return nullptr;
                if (p->objectName() == name)
                    return p;
                for (auto *c : p->childItems()) {
                    if (auto *found = walk(c))
                        return found;
                }
                return nullptr;
            };
            return walk(window->contentItem());
        };

        auto clickItem = [&](QQuickItem *item) {
            QVERIFY(item);
            const QPointF pt = item->mapToScene(QPointF(item->width() / 2.0, item->height() / 2.0));
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, pt.toPoint());
        };

        QQuickItem *searchField = findItem("searchField");
        QQuickItem *clearBtn = findItem("searchFieldClearButton");
        QVERIFY(searchField && clearBtn);
        QVERIFY(!clearBtn->isVisible());

        auto typeText = [&](const QString &s) {
            for (QChar ch : s)
                QTest::keyClick(window, ch.toLatin1());
        };

        // Focus search box via '/', type a query, verify clear button appears and clears + drops focus on click
        QTest::keyClick(window, '/');
        QTRY_VERIFY(window->activeFocusItem() == searchField);
        typeText("design");
        QTRY_COMPARE(backend.searchQuery(), QString("design"));
        QTRY_VERIFY(clearBtn->isVisible());

        clickItem(clearBtn);
        QTRY_COMPARE(backend.searchQuery(), QString());
        QCOMPARE(searchField->property("text").toString(), QString());
        QTRY_VERIFY(!clearBtn->isVisible());
        QTRY_VERIFY(!searchField->hasActiveFocus());

        // Clicking a thread in threadList while searchField has focus releases focus so shortcuts work immediately
        QQuickItem *threadList = findItem("threadList");
        QVERIFY(threadList);
        QTest::keyClick(window, '/');
        QTRY_VERIFY(searchField->hasActiveFocus());
        const QPointF firstRowPt = threadList->mapToScene(QPointF(threadList->width() / 2.0, 24.0));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, firstRowPt.toPoint());
        QTRY_VERIFY(!searchField->hasActiveFocus());
        const QString clickedThread = backend.selectedThreadId();
        QVERIFY(!clickedThread.isEmpty());
        QTest::keyClick(window, 'j');
        QTRY_VERIFY(backend.selectedThreadId() != clickedThread);

        // Pressing Enter in searchField drops focus so shortcuts work immediately
        QTest::keyClick(window, '/');
        QTRY_VERIFY(searchField->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!searchField->hasActiveFocus());

        // Empty-state "Clear search" button clears both backend.searchQuery AND searchField.text
        QTest::keyClick(window, '/');
        QTRY_VERIFY(searchField->hasActiveFocus());
        typeText("zzzznomatchxyz");
        QTRY_COMPARE(backend.searchQuery(), QString("zzzznomatchxyz"));
        QQuickItem *emptyClearBtn = findItem("emptyStateClearSearchButton");
        QVERIFY(emptyClearBtn);
        QTRY_VERIFY(emptyClearBtn->isVisible());
        clickItem(emptyClearBtn);
        QTRY_COMPARE(backend.searchQuery(), QString());
        QTRY_COMPARE(searchField->property("text").toString(), QString());

        // Escape clears an active search even when searchField is NOT focused
        searchField->setProperty("text", QString("budget"));
        QTRY_COMPARE(backend.searchQuery(), QString("budget"));
        searchField->setFocus(false);
        QTRY_VERIFY(!searchField->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_COMPARE(backend.searchQuery(), QString());
        QTRY_COMPARE(searchField->property("text").toString(), QString());

        // Contacts search field also has a working clear button
        backend.setActiveModule(2);
        QQuickItem *contactsSearch = findItem("contactsSearchField");
        QQuickItem *contactsClearBtn = findItem("contactsSearchFieldClearButton");
        QVERIFY(contactsSearch && contactsClearBtn);
        QVERIFY(!contactsClearBtn->isVisible());
        contactsSearch->setProperty("text", QString("Alice"));
        QTRY_COMPARE(backend.contactsSearchQuery(), QString("Alice"));
        QTRY_VERIFY(contactsClearBtn->isVisible());
        clickItem(contactsClearBtn);
        QTRY_COMPARE(backend.contactsSearchQuery(), QString());
        QTRY_COMPARE(contactsSearch->property("text").toString(), QString());
        QTRY_VERIFY(!contactsClearBtn->isVisible());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void overnightSyncResilienceAndPushRecovery() {
        // 1. SyncEngine: background continuity, periodic fallback, stuck-sync watchdog, resume recovery, auth skip
        class FakeResilientProvider : public MailProvider {
        public:
            explicit FakeResilientProvider(QString id, QString type, QObject *parent = nullptr)
                : MailProvider(parent), m_id(std::move(id)), m_type(std::move(type)) {}
            QString accountId() const override { return m_id; }
            QString providerType() const override { return m_type; }
            void testConnection(std::function<void(bool, const QString &, bool)> cb) override { cb(true, {}, false); }
            void syncInitial(std::function<void(const SyncSummary &)> cb) override { handleSync(std::move(cb)); }
            void syncChanges(std::function<void(const SyncSummary &)> cb) override { handleSync(std::move(cb)); }
            void syncMailbox(const QString &, std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
            void fetchMessageBody(const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
            void downloadAttachment(const QString &, const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
            void executeMutation(const OutboxOpRecord &, std::function<void(const MutationOutcome &)> cb) override { cb({MutationOutcome::Succeeded, {}}); }
            void sendMessage(const DraftRecord &, const IdentityRecord &,
                             std::function<void(const MutationOutcome &, const QString &)> cb) override { cb({MutationOutcome::Succeeded, {}}, {}); }
            void startPush() override { ++startPushCount; pushRunning = true; }
            void stopPush() override { ++stopPushCount; pushRunning = false; }
            void setActiveMode(bool active) override { lastActiveMode = active; ++activeModeCount; }
            void resetConnections() override { ++resetCount; }

            void handleSync(std::function<void(const SyncSummary &)> cb) {
                ++syncCalls;
                if (hangNextSync) {
                    hangNextSync = false;
                    hungCb = std::move(cb);
                    return;
                }
                if (failAuthNextSync) {
                    failAuthNextSync = false;
                    cb({false, true, 0, {}, {}, "Token revoked"});
                    return;
                }
                cb({true, false, 0, {}, {}, {}});
            }

            QString m_id;
            QString m_type;
            int syncCalls = 0;
            int startPushCount = 0;
            int stopPushCount = 0;
            int activeModeCount = 0;
            int resetCount = 0;
            bool pushRunning = false;
            bool lastActiveMode = true;
            bool hangNextSync = false;
            bool failAuthNextSync = false;
            std::function<void(const SyncSummary &)> hungCb;
        };

        {
            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            SyncEngine engine(&db, &secrets);
            auto *fake = new FakeResilientProvider("test_gm_res", "gmail_oauth");
            engine.registerProviderForTest("test_gm_res", fake);
            fake->startPush();

            // Window blur does NOT stop push on gmail_oauth; it switches active mode instead.
            engine.setResilienceTimersForTest(0, 80, 30, 25, 0);
            engine.setWindowActive(false);
            QCOMPARE(fake->stopPushCount, 0);
            QVERIFY(fake->pushRunning);
            QCOMPARE(fake->lastActiveMode, false);

            // Window focus restores active mode and triggers catch-up sync.
            engine.setWindowActive(true);
            QCOMPARE(fake->lastActiveMode, true);
            QTRY_COMPARE(fake->syncCalls, 1);

            // Stuck-sync watchdog unsticks a hung sync, resets connections, ignores stale callback, and retries.
            fake->hangNextSync = true;
            engine.syncAccount("test_gm_res");
            QVERIFY(engine.isSyncing());
            QCOMPARE(fake->syncCalls, 2);
            QTRY_VERIFY_WITH_TIMEOUT(fake->resetCount >= 1 && fake->syncCalls >= 3 && !engine.isSyncing(), 1500);
            // Invoking the stale hung callback must not corrupt state or emit spurious errors.
            if (fake->hungCb)
                fake->hungCb({false, true, 0, {}, {}, "stale"});
            QVERIFY(!engine.isSyncing());

            // System resume resets connections and runs catch-up sync.
            const int resetsBefore = fake->resetCount;
            const int syncsBefore = fake->syncCalls;
            engine.handleSystemResume();
            QTRY_VERIFY_WITH_TIMEOUT(fake->resetCount > resetsBefore && fake->syncCalls > syncsBefore, 1000);

            // Periodic fallback sync runs automatically without push events, and skips auth-failed accounts until manual syncAll().
            engine.setResilienceTimersForTest(40, 1000, 1000, 25, 60000);
            const int beforePeriodic = fake->syncCalls;
            QTRY_VERIFY_WITH_TIMEOUT(fake->syncCalls >= beforePeriodic + 2, 1000);

            fake->failAuthNextSync = true;
            engine.syncAccount("test_gm_res");
            const int afterAuthFail = fake->syncCalls;
            QTest::qWait(140);
            QCOMPARE(fake->syncCalls, afterAuthFail);
            engine.syncAll();
            QTRY_VERIFY(fake->syncCalls > afterAuthFail);
        }

        // 2. JmapProvider: recovers from failed session discovery AND zombie half-open SSE stream, emitting catch-up sync
        {
            QTcpServer sseServer;
            int sessionAttempts = 0;
            int sseConnections = 0;
            QList<QPointer<QTcpSocket>> openSseSockets;
            connect(&sseServer, &QTcpServer::newConnection, this, [&] {
                QTcpSocket *sock = sseServer.nextPendingConnection();
                auto buf = std::make_shared<QByteArray>();
                auto handled = std::make_shared<bool>(false);
                connect(sock, &QTcpSocket::readyRead, this, [&, sock, buf, handled] {
                    if (*handled)
                        return;
                    *buf += sock->readAll();
                    if (!buf->contains("\r\n\r\n"))
                        return;
                    *handled = true;
                    const QByteArray first = buf->split('\n').value(0).trimmed();
                    const QString path = QString::fromLatin1(first.split(' ').value(1));
                    if (path == "/jmap/session") {
                        ++sessionAttempts;
                        if (sessionAttempts == 1) {
                            sock->write("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                            sock->flush();
                            sock->disconnectFromHost();
                            return;
                        }
                        const QString base = QString("http://127.0.0.1:%1").arg(sseServer.serverPort());
                        const QByteArray body = QJsonDocument(QJsonObject{
                            {"apiUrl", base + "/jmap/api"},
                            {"uploadUrl", base + "/jmap/up/{accountId}"},
                            {"downloadUrl", base + "/jmap/dl/{accountId}/{blobId}"},
                            {"eventSourceUrl", base + "/jmap/events?types={types}&closeafter={closeafter}&ping={ping}"},
                            {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u1"}}},
                            {"capabilities", QJsonObject{{"urn:ietf:params:jmap:core", QJsonObject{}}, {"urn:ietf:params:jmap:mail", QJsonObject{}}}},
                        }).toJson(QJsonDocument::Compact);
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                                    + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                        sock->flush();
                        sock->disconnectFromHost();
                    } else if (path == "/jmap/events?types=Email,Mailbox&closeafter=no&ping=60") {
                        ++sseConnections;
                        openSseSockets << sock;
                        // Keep socket open without sending data -> triggers zombie watchdog on #1, then sends ping on #2
                        sock->write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n\r\n");
                        if (sseConnections >= 2)
                            sock->write("event: ping\ndata: {\"interval\":60}\n\n");
                        sock->flush();
                    }
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
            });
            QVERIFY(sseServer.listen(QHostAddress::LocalHost, 0));

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "test_fm_sse";
            acc.provider = "fastmail_jmap";
            acc.email = "maya@fastmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(sseServer.serverPort());
            secrets.storeSecret(acc.id, "jmap_token", "fmu1-test");

            JmapProvider jmap(acc, &db, &secrets);
            jmap.setSseTimersForTest(120, 30);
            QSignalSpy pushSpy(&jmap, &MailProvider::pushChangesDetected);
            jmap.startPush();

            // Must recover from 503 session failure, detect zombie silent SSE #1 via watchdog, and reconnect #2 with catch-up pushChangesDetected!
            QTRY_VERIFY_WITH_TIMEOUT(sessionAttempts >= 2 && sseConnections >= 2 && pushSpy.count() >= 1, 2500);
            jmap.stopPush();
            for (const QPointer<QTcpSocket> &s : openSseSockets) {
                if (s)
                    s->abort();
            }
        }

        // 3. GmailApiProvider: transparent 401 refresh retry + history pagination + background polling
        {
            MiniHttpServer server;
            int tokenRefreshes = 0;
            bool force401Once = true;
            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                if (req.path == "/oauth/token") {
                    ++tokenRefreshes;
                    const QString tok = QString("fresh-tok-%1").arg(tokenRefreshes);
                    return {200, QJsonDocument(QJsonObject{{"access_token", tok}, {"expires_in", 3600}}).toJson()};
                }
                if (req.path == "/labels") {
                    if (force401Once) {
                        force401Once = false;
                        return {401, R"({"error":{"code":401,"message":"Invalid Credentials"}})"};
                    }
                    return {200, R"({"labels":[{"id":"INBOX","name":"INBOX"}]})"};
                }
                if (req.path == "/labels/INBOX")
                    return {200, R"({"id":"INBOX","name":"INBOX","messagesUnread":2,"messagesTotal":2})"};
                if (req.path == "/history?startHistoryId=100") {
                    return {200, R"({"historyId":"150","nextPageToken":"pg2","history":[{"messagesAdded":[{"message":{"id":"m1"}}]}]})"};
                }
                if (req.path == "/history?startHistoryId=100&pageToken=pg2") {
                    return {200, R"({"historyId":"200","history":[{"messagesAdded":[{"message":{"id":"m2"}}]}]})"};
                }
                if (req.path.startsWith("/messages/m1?format=full") || req.path.startsWith("/messages/m2?format=full")) {
                    const QString id = req.path.contains("/m1") ? "m1" : "m2";
                    const QJsonObject msg{
                        {"id", id}, {"threadId", "t_" + id},
                        {"labelIds", QJsonArray{"INBOX", "UNREAD"}},
                        {"internalDate", "1700000001000"},
                        {"snippet", "Overnight " + id},
                        {"payload", QJsonObject{
                            {"mimeType", "text/plain"},
                            {"headers", QJsonArray{
                                QJsonObject{{"name", "From"}, {"value", "Sender <s@test.example>"}},
                                QJsonObject{{"name", "Subject"}, {"value", "Overnight " + id}},
                            }},
                        }},
                    };
                    return {200, QJsonDocument(msg).toJson()};
                }
                return {200, "{}"};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "test_gm_overnight";
            acc.provider = "gmail_oauth";
            acc.email = "maya@gmail.example";
            acc.oauthClientId = "cid";
            acc.serverUrl = QString("http://127.0.0.1:%1").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            db.setSyncCursor(acc.id, "gmail_history_id", "100");
            secrets.storeSecret(acc.id, "gmail_refresh_token", "ref-tok");

            GmailApiProvider gm(acc, &db, &secrets);
            gm.setTokenEndpoint(QString("http://127.0.0.1:%1/oauth/token").arg(server.serverPort()));

            bool done = false;
            SyncSummary summary;
            gm.syncChanges([&](const SyncSummary &s) { summary = s; done = true; });
            QTRY_VERIFY_WITH_TIMEOUT(done, 2000);
            QVERIFY(summary.ok);
            QVERIFY(!summary.authError);
            QCOMPARE(tokenRefreshes, 2); // initial refresh + transparent 401 refresh retry
            QCOMPARE(summary.newInboxCount, 2);
            QCOMPARE(db.syncCursor(acc.id, "gmail_history_id"), QString("200"));
            QVERIFY(!db.message("test_gm_overnight::m::m1").id.isEmpty());
            QVERIFY(!db.message("test_gm_overnight::m::m2").id.isEmpty());

            // Background mode keeps polling timer running
            gm.setPollIntervalsForTest(30, 50);
            QSignalSpy pollSpy(&gm, &MailProvider::pushChangesDetected);
            gm.startPush();
            gm.setActiveMode(false);
            QTRY_VERIFY_WITH_TIMEOUT(pollSpy.count() >= 2, 1000);
            gm.stopPush();
        }

        // 4. GmailImapProvider: recovers from failed connect error AND unresponsive IDLE DONE refresh
        {
            // Reserve a port, close it so first connect fails with ConnectionRefusedError, then listen on it
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
            const quint16 port = probe.serverPort();
            probe.close();

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "test_imap_idle";
            acc.provider = "gmail_imap";
            acc.email = "maya@gmail.example";
            secrets.storeSecret(acc.id, "gmail_app_password", "app-pw");

            GmailImapProvider imap(acc, &db, &secrets);
            imap.setEndpointsForTest("127.0.0.1", port, false, "127.0.0.1", 0, 2);
            imap.setIdleTimersForTest(80, 60, 30);
            QSignalSpy idlePushSpy(&imap, &MailProvider::pushChangesDetected);

            // Start push while server is down -> errorOccurred must schedule reconnect instead of wedging m_idleSock
            imap.startPush();
            QTest::qWait(50);

            int idleLogins = 0;
            QTcpServer imapServer;
            connect(&imapServer, &QTcpServer::newConnection, this, [&] {
                QTcpSocket *sock = imapServer.nextPendingConnection();
                const int connNum = ++idleLogins;
                sock->write("* OK Mock IDLE ready\r\n");
                auto buf = std::make_shared<QByteArray>();
                connect(sock, &QTcpSocket::readyRead, this, [sock, buf, connNum] {
                    *buf += sock->readAll();
                    while (true) {
                        const int nl = buf->indexOf('\n');
                        if (nl < 0)
                            break;
                        const QString line = QString::fromUtf8(buf->left(nl)).trimmed();
                        buf->remove(0, nl + 1);
                        if (line == "DONE") {
                            // Connection #1 ignores DONE to simulate a half-open dead socket -> watchdog must reconnect!
                            if (connNum >= 2)
                                sock->write("I3 OK IDLE terminated\r\n");
                            continue;
                        }
                        const QString tag = line.section(' ', 0, 0);
                        const QString rest = line.section(' ', 1);
                        if (rest.startsWith("LOGIN") || rest.startsWith("SELECT"))
                            sock->write((tag + " OK\r\n").toUtf8());
                        else if (rest.startsWith("IDLE"))
                            sock->write("+ idling\r\n");
                    }
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
            });
            QVERIFY(imapServer.listen(QHostAddress::LocalHost, port));

            // Must connect after initial refusal (#1), time out on ignored DONE, reconnect (#2), and emit catch-up pushChangesDetected!
            QTRY_VERIFY_WITH_TIMEOUT(idleLogins >= 2 && idlePushSpy.count() >= 1, 2500);
            imap.stopPush();
        }
    }

    void emailLinksAndHtmlButtons() {
        // 1. Amazon-style target="_blank" CTA links and safe GET <form> buttons are preserved,
        //    while POST forms, password forms, and javascript: actions are stripped.
        const QString ctaHtml = QStringLiteral(
            "<a href=\"https://www.amazon.com/gp/r.html?C=1\" target=\"_blank\">Review your subscriptions</a>"
            "<form action=\"https://www.amazon.com/auto-deliveries\" method=\"get\" target=\"_blank\">"
            "<button type=\"submit\">Manage</button></form>"
            "<form action=\"//www.amazon.com/subscriptions\"><input type=\"submit\" value=\"Open\"></form>");
        const auto ctaSan = HtmlSanitizer::sanitize(ctaHtml);
        QVERIFY(!ctaSan.hasRemoteImages);
        QVERIFY(ctaSan.sanitizedHtml.contains(QStringLiteral("target=\"_blank\"")));
        QVERIFY(ctaSan.sanitizedHtml.contains(QStringLiteral("<form action=\"https://www.amazon.com/auto-deliveries\"")));
        QVERIFY(ctaSan.sanitizedHtml.contains(QStringLiteral("<form action=\"https://www.amazon.com/subscriptions\"")));

        const QString unsafeForms = QStringLiteral(
            "<form action=\"https://evil.test/steal\" method=\"post\"><button type=\"submit\">Post</button></form>"
            "<form action=\"https://evil.test/phish\" method=\"get\"><input type=\"password\" name=\"pw\"><button type=\"submit\">Login</button></form>"
            "<form action=\"javascript:alert(1)\"><button type=\"submit\" formmethod=\"post\">Bad</button></form>");
        const auto unsafeSan = HtmlSanitizer::sanitize(unsafeForms);
        QVERIFY(!unsafeSan.sanitizedHtml.contains(QStringLiteral("<form"), Qt::CaseInsensitive));
        QVERIFY(!unsafeSan.sanitizedHtml.contains(QStringLiteral("javascript:"), Qt::CaseInsensitive));
        QVERIFY(!unsafeSan.sanitizedHtml.contains(QStringLiteral("formmethod"), Qt::CaseInsensitive));

        // 2. wrapForViewer normalizes protocol-relative hrefs even for already-cached DB HTML
        //    and sets pointer cursor on HTML buttons.
        const QString wrapped = HtmlSanitizer::wrapForViewer(
            QStringLiteral("<a href=\"//www.amazon.com/auto-deliveries\">Review</a>"),
            "#ffffff", "#111111", "#3399ff", "#888888", 14);
        QVERIFY(wrapped.contains(QStringLiteral("href=\"https://www.amazon.com/auto-deliveries\"")));
        QVERIFY(wrapped.contains(QStringLiteral("cursor: pointer;")));

        // 3. plainTextToHtml auto-links http/https/mailto URLs cleanly and escapes HTML.
        const QString linkedPlain = HtmlSanitizer::plainTextToHtml(
            QStringLiteral("Review at https://www.amazon.com/auto-deliveries?a=1&b=2. "
                           "Also see (https://en.wikipedia.org/wiki/Email_(client)) or mailto:help@example.com! <script>"));
        QVERIFY(linkedPlain.contains(QStringLiteral("<a href=\"https://www.amazon.com/auto-deliveries?a=1&amp;b=2\">https://www.amazon.com/auto-deliveries?a=1&amp;b=2</a>.")));
        QVERIFY(linkedPlain.contains(QStringLiteral("(<a href=\"https://en.wikipedia.org/wiki/Email_(client)\">https://en.wikipedia.org/wiki/Email_(client)</a>)")));
        QVERIFY(linkedPlain.contains(QStringLiteral("<a href=\"mailto:help@example.com\">mailto:help@example.com</a>!")));
        QVERIFY(linkedPlain.contains(QStringLiteral("&lt;script&gt;")));
        QVERIFY(!linkedPlain.contains(QStringLiteral("<script>")));

        // 4. Backend::openExternalLink opens http/https/protocol-relative links via QDesktopServices,
        //    opens mailto: in the composer, and ignores unsafe schemes.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        TestUrlCapture cap;
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &cap, "handle");
        QDesktopServices::setUrlHandler(QStringLiteral("http"), &cap, "handle");

        backend.openExternalLink(QStringLiteral("https://www.amazon.com/auto-deliveries"));
        backend.openExternalLink(QStringLiteral("  //example.com/sub  "));
        backend.openExternalLink(QStringLiteral("http://example.com/plain"));
        backend.openExternalLink(QStringLiteral("javascript:alert(1)"));
        backend.openExternalLink(QStringLiteral("file:///etc/passwd"));

        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("http"));

        QCOMPARE(cap.opened, QStringList({
            QStringLiteral("https://www.amazon.com/auto-deliveries"),
            QStringLiteral("https://example.com/sub"),
            QStringLiteral("http://example.com/plain"),
        }));

        QVERIFY(!backend.composeOpen());
        backend.openExternalLink(QStringLiteral("mailto:support@amazon.com?subject=Help"));
        QVERIFY(backend.composeOpen());
        QCOMPARE(backend.composeTo(), QStringLiteral("support@amazon.com"));
        QCOMPARE(backend.composeSubject(), QStringLiteral("Help"));

        // 5. Verify HtmlWebView.qml handles both newWindowRequested (target="_blank")
        //    and navigationRequested (links + GET form submissions).
        QFile webQml(":/HtmlWebView.qml");
        QVERIFY(webQml.open(QIODevice::ReadOnly));
        const QByteArray webSrc = webQml.readAll();
        QVERIFY(webSrc.contains("onNewWindowRequested:"));
        QVERIFY(webSrc.contains("request.requestedUrl"));
        QVERIFY(webSrc.contains("WebEngineNavigationRequest.LinkClickedNavigation"));
        QVERIFY(webSrc.contains("WebEngineNavigationRequest.FormSubmittedNavigation"));
    }

    void syncButtonLeftOfComposeAndStablePosition() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        QCoreApplication::processEvents();
        QTest::qWait(40);

        auto *syncBtn = window->findChild<QQuickItem *>(QStringLiteral("syncButton"));
        auto *composeBtn = window->findChild<QQuickItem *>(QStringLiteral("composeButton"));
        auto *settingsBtn = window->findChild<QQuickItem *>(QStringLiteral("settingsButton"));
        auto *searchField = window->findChild<QQuickItem *>(QStringLiteral("searchField"));
        QVERIFY(syncBtn);
        QVERIFY(composeBtn);
        QVERIFY(settingsBtn);
        QVERIFY(searchField);

        // Sync button must sit to the left of Compose, and Compose to the left of Settings.
        QVERIFY2(syncBtn->x() + syncBtn->width() <= composeBtn->x(),
                 qPrintable(QString("Expected syncButton (%1+%2) left of composeButton (%3)")
                                .arg(syncBtn->x()).arg(syncBtn->width()).arg(composeBtn->x())));
        QVERIFY(composeBtn->x() + composeBtn->width() <= settingsBtn->x());

        const qreal initialComposeX = composeBtn->x();
        const qreal initialSettingsX = settingsBtn->x();
        const qreal initialSyncWidth = syncBtn->width();
        const qreal initialSearchWidth = searchField->width();

        // Toggling between "Sync" and "Syncing..." must not shift Compose, Settings, or Search.
        syncBtn->setProperty("text", QStringLiteral("Syncing..."));
        QCoreApplication::processEvents();
        QTest::qWait(20);
        QCOMPARE(composeBtn->x(), initialComposeX);
        QCOMPARE(settingsBtn->x(), initialSettingsX);
        QCOMPARE(syncBtn->width(), initialSyncWidth);
        QCOMPARE(searchField->width(), initialSearchWidth);

        syncBtn->setProperty("text", QStringLiteral("Sync"));
        QCoreApplication::processEvents();
        QTest::qWait(20);
        QCOMPARE(composeBtn->x(), initialComposeX);
        QCOMPARE(settingsBtn->x(), initialSettingsX);
        QCOMPARE(syncBtn->width(), initialSyncWidth);
        QCOMPARE(searchField->width(), initialSearchWidth);

        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void inlineCidAndTableImageFixes() {
        // 1. HtmlSanitizer matches cid: case-insensitively and preserves table cell images with explicit width.
        QHash<QString, MimeInlinePart> cids;
        const QByteArray fakeJpg("\xFF\xD8\xFF\xE0JFIF_USPS", 13);
        cids.insert("<mailer-64367.jpg>", MimeInlinePart{"mailer-64367.jpg", "image/jpeg", fakeJpg});
        const auto san = HtmlSanitizer::sanitize(
            "<p><img src=\"cid:MAILER-64367.JPG\" alt=\"campaign\"></p>", cids);
        QVERIFY(san.sanitizedHtml.contains(QStringLiteral("data:image/jpeg;base64,")
                                           + QString::fromLatin1(fakeJpg.toBase64())));
        QVERIFY(!san.sanitizedHtml.contains("cid:", Qt::CaseInsensitive));

        const QString wrapped = HtmlSanitizer::wrapForViewer(
            "<html><head></head><body><table><tr><td><img src=\"https://www.usps.com/email/id/email-light.png\" width=\"40\" height=\"40\"></td></tr></table></body></html>",
            "#dfede5", "#142620", "#8bcbb1", "#91ad9f", 14);
        QVERIFY(wrapped.contains("td img[width], th img[width] { max-width: 100vw; }"));

        // 2. JmapProvider resolves relative RFC 6570 downloadUrl templates without percent-encoding braces.
        {
            MiniHttpServer server;
            QStringList dlPathsSeen;
            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                if (req.path == "/jmap/session") {
                    const QJsonObject sess{
                        {"apiUrl", "/jmap/api"},
                        {"uploadUrl", "/jmap/upload/{accountId}/"},
                        {"downloadUrl", "/jmap/download/{accountId}/{blobId}/{name}?type={type}"},
                        {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u42"}}},
                        {"capabilities", QJsonObject{
                            {"urn:ietf:params:jmap:core", QJsonObject{}},
                            {"urn:ietf:params:jmap:mail", QJsonObject{}},
                        }},
                    };
                    return {200, QJsonDocument(sess).toJson()};
                }
                if (req.path.startsWith("/jmap/download/")) {
                    dlPathsSeen << req.path;
                    if (req.path == "/jmap/download/u42/G_usps_1/mailer-64367.jpg?type=image%2Fjpeg")
                        return {200, fakeJpg};
                    return {404, "bad template"};
                }
                return {404, "not found"};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "fm_rel";
            acc.provider = "fastmail_jmap";
            acc.email = "rob@fastmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "jmap_token", "fmu1-rel");

            MessageRecord m;
            m.id = "fm_rel::m::usps1";
            m.accountId = acc.id;
            m.remoteId = "usps1";
            m.threadId = "fm_rel::t::usps1";
            m.remoteThreadId = "usps1";
            m.subject = "USPS Informed Delivery";
            m.bodyHtml = "<p><img src=\"cid:mailer-64367.jpg\" alt=\"campaign\"></p>";
            m.hasAttachments = true;
            AttachmentRecord att;
            att.id = "fm_rel::m::usps1::a::0";
            att.messageId = m.id;
            att.blobId = "G_usps_1";
            att.filename = "mailer-64367.jpg";
            att.mimeType = "image/jpeg";
            att.sizeBytes = fakeJpg.size();
            att.contentId = "mailer-64367.jpg";
            att.isInline = true;
            m.attachments << att;
            QVERIFY(db.upsertMessagesBatch(acc.id, {m}, false));

            JmapProvider provider(acc, &db, &secrets);
            bool ok = false;
            provider.fetchMessageBody(m.id, [&](bool success, const QString &) { ok = success; });
            QTRY_VERIFY(ok);
            QCOMPARE(dlPathsSeen, QStringList{"/jmap/download/u42/G_usps_1/mailer-64367.jpg?type=image%2Fjpeg"});
            const MessageRecord resolved = db.message(m.id);
            QVERIFY(resolved.bodyHtml.contains(QStringLiteral("data:image/jpeg;base64,")
                                               + QString::fromLatin1(fakeJpg.toBase64())));
            QVERIFY(!resolved.bodyHtml.contains("cid:mailer-64367.jpg"));
            QCOMPARE(resolved.attachments.size(), 1);
        }

        // 3. GmailApiProvider::fetchMessageBody resolves cid: inline images backed by Gmail attachmentIds.
        {
            MiniHttpServer server;
            int attFetches = 0;
            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                if (req.path == "/messages/gm_usps/attachments/ATT_CID_1") {
                    ++attFetches;
                    const QString b64url = QString::fromLatin1(fakeJpg.toBase64(QByteArray::Base64UrlEncoding));
                    return {200, QJsonDocument(QJsonObject{{"size", fakeJpg.size()}, {"data", b64url}}).toJson()};
                }
                return {404, "not found"};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "gm_cid";
            acc.provider = "gmail_oauth";
            acc.email = "rob@gmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "gmail_access_token", "ya29.test");

            MessageRecord m;
            m.id = "gm_cid::m::gm_usps";
            m.accountId = acc.id;
            m.remoteId = "gm_usps";
            m.threadId = "gm_cid::t::gm_usps";
            m.remoteThreadId = "gm_usps";
            m.subject = "USPS Informed Delivery";
            m.bodyHtml = "<p><img src=\"cid:mailer-64367.jpg\" alt=\"campaign\"></p>";
            m.hasAttachments = true;
            AttachmentRecord att;
            att.id = "gm_cid::m::gm_usps::a::0";
            att.messageId = m.id;
            att.blobId = "ATT_CID_1";
            att.filename = "mailer-64367.jpg";
            att.mimeType = "image/jpeg";
            att.sizeBytes = fakeJpg.size();
            att.contentId = "mailer-64367.jpg";
            att.isInline = true;
            m.attachments << att;
            QVERIFY(db.upsertMessagesBatch(acc.id, {m}, false));

            GmailApiProvider provider(acc, &db, &secrets);
            bool ok = false;
            provider.fetchMessageBody(m.id, [&](bool success, const QString &) { ok = success; });
            QTRY_VERIFY(ok);
            QCOMPARE(attFetches, 1);
            const MessageRecord resolved = db.message(m.id);
            QVERIFY(resolved.bodyHtml.contains(QStringLiteral("data:image/jpeg;base64,")
                                               + QString::fromLatin1(fakeJpg.toBase64())));
            QVERIFY(!resolved.bodyHtml.contains("cid:mailer-64367.jpg"));
            QCOMPARE(resolved.attachments.size(), 1);
        }
    }

    void stickyRemoteImagesBarAndPersistedAllowlist() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        AccountRecord acc;
        acc.id = "acc_rem";
        acc.provider = "fastmail_jmap";
        acc.email = "rob@fastmail.example";
        QVERIFY(db.upsertAccount(acc));
        MailboxRecord mb;
        mb.id = "acc_rem::mb::in";
        mb.accountId = acc.id;
        mb.remoteId = "in";
        mb.name = "Inbox";
        mb.role = "inbox";
        QVERIFY(db.upsertMailboxes(acc.id, {mb}));

        auto makeMsg = [&](const QString &rid, const QString &tid, const QString &from, bool hasRemote) {
            MessageRecord m;
            m.id = acc.id + "::m::" + rid;
            m.accountId = acc.id;
            m.remoteId = rid;
            m.threadId = acc.id + "::t::" + tid;
            m.remoteThreadId = tid;
            m.remoteMailboxIds = {"in"};
            m.fromEmail = from;
            m.subject = "Digest " + rid;
            m.bodyHtml = hasRemote ? "<p><img src=\"https://www.usps.com/email/id/email-light.png\" width=\"40\"></p>"
                                   : "<p>Plain body</p>";
            m.hasRemoteImages = hasRemote;
            m.dateMs = 1700000000000;
            return m;
        };

        QVERIFY(db.upsertMessagesBatch(acc.id, {
            makeMsg("m1", "t1", "usps@informeddelivery.usps.com", true),
            makeMsg("m2", "t2", "usps@informeddelivery.usps.com", true),
            makeMsg("m3", "t3", "other@sender.example", true),
            makeMsg("m4", "t4", "plain@sender.example", false),
        }, false));

        // 1. Persisted per-thread approval survives a fresh Backend instance.
        {
            Backend b1(&theme, &db, &secrets, nullptr, false, false);
            b1.selectThread("acc_rem::t::t3");
            QCOMPARE(b1.selectedThreadHasRemoteImages(), true);
            QCOMPARE(b1.selectedThreadPrimarySender(), QString("other@sender.example"));
            QCOMPARE(b1.remoteImagesShown(), false);
            b1.allowRemoteImagesForThread();
            QCOMPARE(b1.remoteImagesShown(), true);
        }
        {
            Backend b2(&theme, &db, &secrets, nullptr, false, false);
            b2.selectThread("acc_rem::t::t3");
            QCOMPARE(b2.remoteImagesShown(), true);
            b2.selectThread("acc_rem::t::t1");
            QCOMPARE(b2.remoteImagesShown(), false);

            // 2. Persisted per-sender approval unlocks other threads from that sender and survives restart.
            b2.allowRemoteImagesForSender();
            QCOMPARE(b2.remoteImagesShown(), true);
            QCOMPARE(b2.trustedImageSenders(), QStringList{"usps@informeddelivery.usps.com"});
            b2.selectThread("acc_rem::t::t2");
            QCOMPARE(b2.remoteImagesShown(), true);
        }
        {
            Backend b3(&theme, &db, &secrets, nullptr, false, false);
            b3.selectThread("acc_rem::t::t2");
            QCOMPARE(b3.remoteImagesShown(), true);
            b3.removeTrustedImageSender("usps@informeddelivery.usps.com");
            QCOMPARE(b3.remoteImagesShown(), false);
            QVERIFY(b3.trustedImageSenders().isEmpty());
        }

        // 3. Sticky notice bar lives outside msgList (above Flickable) and toggles with selection & approval.
        QFile readerQml(":/ReaderPane.qml");
        QVERIFY(readerQml.open(QIODevice::ReadOnly));
        const QByteArray readerSrc = readerQml.readAll();
        QVERIFY(readerSrc.indexOf("objectName: \"remoteImagesBar\"") > 0);
        QVERIFY(readerSrc.indexOf("objectName: \"remoteImagesBar\"")
                < readerSrc.indexOf("objectName: \"threadMessagesList\""));
        QVERIFY(readerSrc.contains("objectName: \"trustSenderImagesBtn\""));

        Backend bQml(&theme, &db, &secrets, nullptr, false, false);
        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &bQml);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);

        auto *bar = window->findChild<QQuickItem *>(QStringLiteral("remoteImagesBar"));
        auto *msgList = window->findChild<QQuickItem *>(QStringLiteral("threadMessagesList"));
        QVERIFY(bar);
        QVERIFY(msgList);

        bQml.selectThread("acc_rem::t::t1");
        QCoreApplication::processEvents();
        QCOMPARE(bar->isVisible(), true);
        // Sticky bar sits above msgList, not inside it.
        QVERIFY(bar->y() + bar->height() <= msgList->y() + 1);

        bQml.selectThread("acc_rem::t::t4");
        QCoreApplication::processEvents();
        QCOMPARE(bar->isVisible(), false);

        bQml.selectThread("acc_rem::t::t1");
        QCoreApplication::processEvents();
        QCOMPARE(bar->isVisible(), true);
        bQml.allowRemoteImagesForSender();
        QCoreApplication::processEvents();
        QCOMPARE(bar->isVisible(), false);
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void mcpServerProtocolMailCalendarContacts() {
        DbStore db(":memory:");
        QVERIFY(db.open());
        DemoSeed::seed(&db);
        InMemorySecretStore secrets;
        SyncEngine sync(&db, &secrets);
        Phase2Manager phase2(&db, &secrets, &sync, true);
        McpServer mcp(&db, &sync, &phase2, true);

        auto rpcSync = [&](const QJsonObject &req) -> QJsonObject {
            QByteArray rawResp;
            bool done = false;
            mcp.handlePayload(QJsonDocument(req).toJson(QJsonDocument::Compact), [&](const QByteArray &r) {
                rawResp = r;
                done = true;
            });
            QElapsedTimer t;
            t.start();
            while (!done && t.elapsed() < 3000)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (!done || rawResp.isEmpty())
                return {};
            return QJsonDocument::fromJson(rawResp).object();
        };

        auto callTool = [&](const QString &name, const QJsonObject &args = {}) -> QJsonObject {
            const QJsonObject resp = rpcSync(QJsonObject{
                {"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", QJsonObject{{"name", name}, {"arguments", args}}}});
            return resp.value("result").toObject();
        };

        // 1. Handshake, notification, ping, tools/list, resources, prompts, batch
        {
            const QJsonObject initResp = rpcSync({
                {"jsonrpc", "2.0"}, {"id", 10}, {"method", "initialize"},
                {"params", QJsonObject{{"protocolVersion", "2025-03-26"}, {"clientInfo", QJsonObject{{"name", "antigravity"}}}}}});
            QCOMPARE(initResp.value("result").toObject().value("protocolVersion").toString(), QString("2025-03-26"));
            QCOMPARE(initResp.value("result").toObject().value("serverInfo").toObject().value("name").toString(), QString("mailien"));

            // Notification produces empty response
            const QJsonObject notifResp = rpcSync({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
            QVERIFY(notifResp.isEmpty());

            const QJsonObject pingResp = rpcSync({{"jsonrpc", "2.0"}, {"id", 11}, {"method", "ping"}});
            QVERIFY(pingResp.contains("result"));

            const QJsonObject toolsResp = rpcSync({{"jsonrpc", "2.0"}, {"id", 12}, {"method", "tools/list"}});
            const QJsonArray tools = toolsResp.value("result").toObject().value("tools").toArray();
            QVERIFY(tools.size() >= 25);

            const QJsonObject resList = rpcSync({{"jsonrpc", "2.0"}, {"id", 13}, {"method", "resources/list"}});
            QVERIFY(resList.value("result").toObject().value("resources").toArray().size() >= 3);

            const QJsonObject resRead = rpcSync({
                {"jsonrpc", "2.0"}, {"id", 14}, {"method", "resources/read"},
                {"params", QJsonObject{{"uri", "mailien://inbox/summary"}}}});
            QVERIFY(!resRead.value("result").toObject().value("contents").toArray().isEmpty());

            const QJsonObject promptGet = rpcSync({
                {"jsonrpc", "2.0"}, {"id", 15}, {"method", "prompts/get"},
                {"params", QJsonObject{{"name", "triage_inbox"}}}});
            QVERIFY(!promptGet.value("result").toObject().value("messages").toArray().isEmpty());

            // Batch JSON-RPC support (one request + one notification -> array of 1 response)
            QByteArray batchResp;
            bool batchDone = false;
            const QJsonArray batchReq{
                QJsonObject{{"jsonrpc", "2.0"}, {"id", "b1"}, {"method", "ping"}},
                QJsonObject{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}};
            mcp.handlePayload(QJsonDocument(batchReq).toJson(QJsonDocument::Compact), [&](const QByteArray &r) {
                batchResp = r;
                batchDone = true;
            });
            QTRY_VERIFY(batchDone);
            const QJsonArray batchArr = QJsonDocument::fromJson(batchResp).array();
            QCOMPARE(batchArr.size(), 1);
            QCOMPARE(batchArr.first().toObject().value("id").toString(), QString("b1"));
        }

        // 2. Accounts, mailboxes, threads, search, get_thread, get_message, download_attachment
        const QJsonObject accs = callTool("list_accounts").value("structuredContent").toObject();
        QVERIFY(accs.value("ok").toBool());
        QVERIFY(accs.value("count").toInt() >= 2);

        const QJsonObject mbs = callTool("list_mailboxes").value("structuredContent").toObject();
        QVERIFY(mbs.value("ok").toBool());
        QVERIFY(mbs.value("count").toInt() > 0);

        const QJsonObject listInbox = callTool("list_threads", {{"scope", "inbox"}, {"limit", 10}})
                                          .value("structuredContent").toObject();
        QVERIFY(listInbox.value("ok").toBool());
        const QJsonArray inboxThreads = listInbox.value("threads").toArray();
        QVERIFY(!inboxThreads.isEmpty());
        const QString firstThreadId = inboxThreads.first().toObject().value("id").toString();

        const QJsonObject threadDetail = callTool("get_thread", {{"thread_id", firstThreadId}, {"format", "both"}})
                                             .value("structuredContent").toObject();
        QVERIFY(threadDetail.value("ok").toBool());
        const QJsonArray msgs = threadDetail.value("messages").toArray();
        QVERIFY(!msgs.isEmpty());
        const QString firstMsgId = msgs.first().toObject().value("id").toString();

        const QJsonObject msgDetail = callTool("get_message", {{"message_id", firstMsgId}})
                                          .value("structuredContent").toObject();
        QVERIFY(msgDetail.value("ok").toBool());
        QCOMPARE(msgDetail.value("id").toString(), firstMsgId);

        const QJsonObject searched = callTool("search_emails", {{"query", threadDetail.value("subject").toString().section(' ', 0, 0)}})
                                         .value("structuredContent").toObject();
        QVERIFY(searched.value("ok").toBool());
        QVERIFY(searched.value("count").toInt() >= 1);

        // Find any attachment in demo messages and test download_attachment
        QString demoAttId;
        for (const auto &v : inboxThreads) {
            const auto tMsgs = db.threadMessages(v.toObject().value("id").toString());
            for (const auto &m : tMsgs) {
                if (!m.attachments.isEmpty()) {
                    demoAttId = m.attachments.first().id;
                    break;
                }
            }
            if (!demoAttId.isEmpty())
                break;
        }
        if (!demoAttId.isEmpty()) {
            QTemporaryDir attDir;
            QVERIFY(attDir.isValid());
            const QString dest = attDir.filePath("downloaded.txt");
            const QJsonObject attRes = callTool("download_attachment", {
                {"attachment_id", demoAttId}, {"dest_path", dest}, {"include_text", true}})
                .value("structuredContent").toObject();
            QVERIFY(attRes.value("ok").toBool());
            QVERIFY(QFile::exists(dest));
            QVERIFY(attRes.value("text_content").toString().contains("Mailien demo attachment"));
        }

        // 3. Organize, star, read/unread, trash, untrash, permanent delete + policy enforcement
        QVERIFY(callTool("update_thread", {{"action", "star"}, {"thread_id", firstThreadId}})
                    .value("structuredContent").toObject().value("ok").toBool());
        QVERIFY(db.thread(firstThreadId).isStarred);

        QVERIFY(callTool("update_thread", {{"action", "mark_read"}, {"thread_id", firstThreadId}})
                    .value("structuredContent").toObject().value("ok").toBool());
        QCOMPARE(db.thread(firstThreadId).unreadCount, 0);

        QVERIFY(callTool("delete_thread", {{"thread_id", firstThreadId}})
                    .value("structuredContent").toObject().value("ok").toBool());
        QVERIFY(callTool("update_thread", {{"action", "untrash"}, {"thread_id", firstThreadId}})
                    .value("structuredContent").toObject().value("ok").toBool());

        // Permanent delete without confirm_permanent fails
        const QJsonObject noConfirm = callTool("delete_thread", {{"thread_id", firstThreadId}, {"permanent", true}});
        QVERIFY(noConfirm.value("isError").toBool());

        // Policy blocks permanent delete when allowPermanentDelete=false
        mcp.setPolicy({true, true, false});
        const QJsonObject blockedPurge = callTool("delete_thread", {
            {"thread_id", firstThreadId}, {"permanent", true}, {"confirm_permanent", true}});
        QVERIFY(blockedPurge.value("isError").toBool());

        // Policy blocks sending when allowSend=false, but reply_to_message(as_draft=true) still succeeds
        mcp.setPolicy({true, false, true});
        const QJsonObject blockedSend = callTool("send_email", {
            {"to", "someone@example.com"}, {"subject", "Blocked"}, {"body_text", "Hello"}});
        QVERIFY(blockedSend.value("isError").toBool());

        const QJsonObject replyDraft = callTool("reply_to_message", {
            {"thread_id", firstThreadId}, {"body_text", "Thanks, will follow up."}, {"as_draft", true}, {"reply_all", true}})
            .value("structuredContent").toObject();
        QVERIFY(replyDraft.value("ok").toBool());
        QVERIFY(replyDraft.value("saved_as_draft").toBool());
        const QString replyDraftId = replyDraft.value("draft_id").toString();
        QVERIFY(!replyDraftId.isEmpty());

        // Re-enable full policy and test send_draft, save_draft, list_drafts, delete_draft, forward_message, send_email
        mcp.setPolicy({true, true, true});
        const QJsonObject draftsList = callTool("list_drafts").value("structuredContent").toObject();
        QVERIFY(draftsList.value("ok").toBool());
        QVERIFY(draftsList.value("count").toInt() >= 1);

        QVERIFY(callTool("send_draft", {{"draft_id", replyDraftId}})
                    .value("structuredContent").toObject().value("ok").toBool());

        const QJsonObject savedDraft = callTool("save_draft", {
            {"to", "bob@example.com"}, {"subject", "Draft Subj"}, {"body_text", "Draft body"}})
            .value("structuredContent").toObject();
        QVERIFY(savedDraft.value("ok").toBool());
        const QString newDraftId = savedDraft.value("draft_id").toString();
        QVERIFY(callTool("delete_draft", {{"draft_id", newDraftId}})
                    .value("structuredContent").toObject().value("ok").toBool());

        QVERIFY(callTool("forward_message", {
            {"message_id", firstMsgId}, {"to", "fwd@example.com"}, {"body_text", "FYI"}})
            .value("structuredContent").toObject().value("ok").toBool());

        QVERIFY(callTool("send_email", {
            {"to", QJsonArray{"alice@example.com", "bob@example.com"}},
            {"subject", "Direct MCP Send"}, {"body_text", "Hello from MCP!"}})
            .value("structuredContent").toObject().value("ok").toBool());

        // 4. Calendar & Contacts CRUD over MCP
        const QJsonObject cals = callTool("list_calendars").value("structuredContent").toObject();
        QVERIFY(cals.value("ok").toBool());
        QVERIFY(cals.value("count").toInt() >= 1);

        const QString today = QDate::currentDate().toString(Qt::ISODate);
        const QJsonObject createdEv = callTool("save_calendar_event", {
            {"title", "MCP Planning Sync"},
            {"start_date", today}, {"start_time", "14:00"}, {"end_time", "15:00"},
            {"location", "Room 42"}, {"attendees", "alex@example.com"}})
            .value("structuredContent").toObject();
        QVERIFY(createdEv.value("ok").toBool());
        const QString evId = createdEv.value("event").toObject().value("id").toString();
        QVERIFY(!evId.isEmpty());

        const QJsonObject listedEvs = callTool("list_calendar_events", {{"start_date", today}, {"end_date", today}})
                                          .value("structuredContent").toObject();
        QVERIFY(listedEvs.value("ok").toBool());
        bool foundCreatedEv = false;
        for (const auto &v : listedEvs.value("events").toArray()) {
            if (v.toObject().value("event_id").toString() == evId)
                foundCreatedEv = true;
        }
        QVERIFY(foundCreatedEv);

        QVERIFY(callTool("delete_calendar_event", {{"event_id", evId}})
                    .value("structuredContent").toObject().value("ok").toBool());

        const QJsonObject books = callTool("list_address_books").value("structuredContent").toObject();
        QVERIFY(books.value("ok").toBool());
        QVERIFY(books.value("count").toInt() >= 1);

        const QJsonObject createdContact = callTool("save_contact", {
            {"display_name", "Ada Lovelace"}, {"email", "ada@analytical.engine"}, {"organization", "Engine Co"}})
            .value("structuredContent").toObject();
        QVERIFY(createdContact.value("ok").toBool());
        const QString contactId = createdContact.value("contact").toObject().value("id").toString();
        QVERIFY(!contactId.isEmpty());

        const QJsonObject foundContacts = callTool("search_contacts", {{"query", "Lovelace"}})
                                              .value("structuredContent").toObject();
        QVERIFY(foundContacts.value("ok").toBool());
        QVERIFY(foundContacts.value("count").toInt() >= 1);

        QVERIFY(callTool("delete_contact", {{"contact_id", contactId}})
                    .value("structuredContent").toObject().value("ok").toBool());

        // 5. Server-verified mutation & send on a non-demo mock provider
        {
            class MockMcpMailProvider : public MailProvider {
            public:
                QString accId;
                QStringList executedOps;
                QList<DraftRecord> sentDrafts;
                MockMcpMailProvider(const QString &id, QObject *p = nullptr) : MailProvider(p), accId(id) {}
                QString accountId() const override { return accId; }
                QString providerType() const override { return "fastmail_jmap"; }
                void testConnection(std::function<void(bool, const QString &, bool)> cb) override { cb(true, {}, false); }
                void syncInitial(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void syncChanges(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void syncMailbox(const QString &, std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void fetchMessageBody(const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
                void downloadAttachment(const QString &, const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
                void executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &)> cb) override {
                    executedOps << op.opType;
                    cb({MutationOutcome::Succeeded, {}});
                }
                void sendMessage(const DraftRecord &draft, const IdentityRecord &,
                                 std::function<void(const MutationOutcome &, const QString &)> cb) override {
                    sentDrafts << draft;
                    cb({MutationOutcome::Succeeded, {}}, "sent_remote_1");
                }
                void startPush() override {}
                void stopPush() override {}
            };

            DbStore liveDb(":memory:");
            QVERIFY(liveDb.open());
            AccountRecord acc;
            acc.id = "test_mcp_live";
            acc.provider = "fastmail_jmap";
            acc.email = "me@live.test";
            QVERIFY(liveDb.upsertAccount(acc));
            IdentityRecord idRec;
            idRec.id = "test_mcp_live::id1";
            idRec.accountId = acc.id;
            idRec.name = "Me";
            idRec.email = "me@live.test";
            idRec.isDefault = true;
            QVERIFY(liveDb.replaceIdentities(acc.id, {idRec}));
            MailboxRecord inboxMb;
            inboxMb.id = acc.id + "::mb::inbox";
            inboxMb.accountId = acc.id;
            inboxMb.remoteId = "mb_inbox";
            inboxMb.name = "Inbox";
            inboxMb.fullPath = "Inbox";
            inboxMb.role = "inbox";
            MailboxRecord trashMb;
            trashMb.id = acc.id + "::mb::trash";
            trashMb.accountId = acc.id;
            trashMb.remoteId = "mb_trash";
            trashMb.name = "Trash";
            trashMb.fullPath = "Trash";
            trashMb.role = "trash";
            QVERIFY(liveDb.upsertMailboxes(acc.id, {inboxMb, trashMb}));
            MessageRecord m;
            m.accountId = acc.id;
            m.remoteId = "rm1";
            m.remoteThreadId = "rt1";
            m.rfcMessageId = "<rm1@live.test>";
            m.fromName = "Sender";
            m.fromEmail = "sender@outside.test";
            m.to = {{"Me", "me@live.test"}};
            m.subject = "Quarterly Update";
            m.bodyText = "Please review Q4 numbers.";
            m.dateMs = QDateTime::currentMSecsSinceEpoch();
            m.remoteMailboxIds = {"mb_inbox"};
            QVERIFY(liveDb.upsertMessagesBatch(acc.id, {m}, true));

            InMemorySecretStore liveSecrets;
            SyncEngine liveSync(&liveDb, &liveSecrets);
            auto *mockProv = new MockMcpMailProvider(acc.id);
            liveSync.registerProviderForTest(acc.id, mockProv);
            McpServer liveMcp(&liveDb, &liveSync, nullptr, false);

            const QString tid = acc.id + "::t::rt1";
            QByteArray rawOut;
            bool done = false;
            liveMcp.handlePayload(QJsonDocument(QJsonObject{
                {"jsonrpc", "2.0"}, {"id", 99}, {"method", "tools/call"},
                {"params", QJsonObject{
                    {"name", "update_thread"},
                    {"arguments", QJsonObject{{"action", "archive"}, {"thread_id", tid}}}}}}).toJson(QJsonDocument::Compact),
                [&](const QByteArray &r) { rawOut = r; done = true; });
            QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
            const QJsonObject sc = QJsonDocument::fromJson(rawOut).object()
                                       .value("result").toObject().value("structuredContent").toObject();
            QVERIFY(sc.value("ok").toBool());
            QCOMPARE(sc.value("results").toArray().first().toObject().value("status").toString(), QString("verified"));
            QCOMPARE(mockProv->executedOps, QStringList{"archive"});

            // Reply sends with proper In-Reply-To & threadRemoteId
            done = false;
            liveMcp.handlePayload(QJsonDocument(QJsonObject{
                {"jsonrpc", "2.0"}, {"id", 100}, {"method", "tools/call"},
                {"params", QJsonObject{
                    {"name", "reply_to_message"},
                    {"arguments", QJsonObject{{"thread_id", tid}, {"body_text", "Looks great!"}}}}}}).toJson(QJsonDocument::Compact),
                [&](const QByteArray &r) { rawOut = r; done = true; });
            QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
            QCOMPARE(mockProv->sentDrafts.size(), 1);
            QCOMPARE(mockProv->sentDrafts.first().replyToMessageId, QString("<rm1@live.test>"));
            QCOMPARE(mockProv->sentDrafts.first().threadRemoteId, QString("rt1"));
            QCOMPARE(mockProv->sentDrafts.first().subject, QString("Re: Quarterly Update"));
        }
    }

    void mcpTransportsAndCliEndToEnd() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(dir.filePath("mcp_test.db"));
        QVERIFY(db.open());
        DemoSeed::seed(&db);
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        // 1. Backend MCP settings & JSON config snippets
        QVERIFY(backend.mcpEnabled());
        QVERIFY(backend.mcpAllowSend());
        QVERIFY(backend.mcpAllowPermanentDelete());
        QVERIFY(!backend.mcpHttpEnabled());
        QVERIFY(backend.mcpToolCount() >= 25);
        QVERIFY(backend.mcpStdioConfigJson().contains("\"--mcp\""));
        QVERIFY(backend.mcpHttpConfigJson().contains("Authorization"));

        const QString oldToken = backend.mcpHttpToken();
        QVERIFY(!oldToken.isEmpty());
        backend.regenerateMcpHttpToken();
        QVERIFY(backend.mcpHttpToken() != oldToken);

        backend.setMcpAllowSend(false);
        QCOMPARE(db.setting("mcp_allow_send"), QString("0"));
        backend.setMcpAllowSend(true);

        // 2. Local UNIX Socket transport round-trip
        const QString sockName = QStringLiteral("mailien-mcp-test-%1").arg(QUuid::createUuid().toString(QUuid::Id128));
        McpLocalSocketServer localServer(backend.mcpServer());
        QVERIFY(localServer.start(sockName));
        QVERIFY(localServer.isRunning());
        {
            QLocalSocket client;
            client.connectToServer(sockName);
            QVERIFY(client.waitForConnected(1500));
            client.write(R"({"jsonrpc":"2.0","id":1,"method":"ping"})" "\n");
            client.flush();
            QTRY_VERIFY_WITH_TIMEOUT(client.bytesAvailable() > 0, 1500);
            const QByteArray line = client.readLine().trimmed();
            const QJsonObject obj = QJsonDocument::fromJson(line).object();
            QCOMPARE(obj.value("id").toInt(), 1);
            QVERIFY(obj.contains("result"));
        }

        // 3. Streamable HTTP transport: /health, auth 401, Origin 403, valid Bearer 200, notification 202
        McpHttpServer httpServer(backend.mcpServer());
        httpServer.setBearerToken(QStringLiteral("test-secret-token-123"));
        QVERIFY(httpServer.start(0)); // ephemeral localhost port
        QVERIFY(httpServer.isRunning());
        const quint16 port = httpServer.port();
        QVERIFY(port > 0);

        auto sendRawHttp = [&](const QByteArray &rawReq) -> QByteArray {
            QTcpSocket s;
            s.connectToHost(QHostAddress::LocalHost, port);
            if (!s.waitForConnected(1500))
                return {};
            s.write(rawReq);
            s.flush();
            QByteArray resp;
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 2000 && s.state() != QAbstractSocket::UnconnectedState) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                if (s.bytesAvailable() > 0)
                    resp += s.readAll();
            }
            resp += s.readAll();
            return resp;
        };

        const QByteArray healthResp = sendRawHttp("GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        QVERIFY(healthResp.startsWith("HTTP/1.1 200 OK"));
        QVERIFY(healthResp.contains("\"mailien\""));

        const QByteArray unauthResp = sendRawHttp(
            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\n\r\n{}");
        QVERIFY(unauthResp.startsWith("HTTP/1.1 401 Unauthorized"));

        const QByteArray badOriginResp = sendRawHttp(
            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: https://evil.example\r\n"
            "Authorization: Bearer test-secret-token-123\r\nContent-Length: 2\r\n\r\n{}");
        QVERIFY(badOriginResp.startsWith("HTTP/1.1 403 Forbidden"));

        const QByteArray body = R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"list_accounts","arguments":{}}})";
        const QByteArray okResp = sendRawHttp(
            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
            "Authorization: Bearer test-secret-token-123\r\nContent-Length: "
            + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        QVERIFY(okResp.startsWith("HTTP/1.1 200 OK"));
        const QByteArray jsonPart = okResp.mid(okResp.indexOf("\r\n\r\n") + 4);
        const QJsonObject httpRpc = QJsonDocument::fromJson(jsonPart).object();
        QCOMPARE(httpRpc.value("id").toInt(), 7);
        QVERIFY(httpRpc.value("result").toObject().value("structuredContent").toObject().value("ok").toBool());

        const QByteArray notifBody = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
        const QByteArray notifHttp = sendRawHttp(
            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
            "Authorization: Bearer test-secret-token-123\r\nContent-Length: "
            + QByteArray::number(notifBody.size()) + "\r\n\r\n" + notifBody);
        QVERIFY(notifHttp.startsWith("HTTP/1.1 202 Accepted"));

        // 4. End-to-end CLI subprocess: `mailien --mcp --demo` over stdio
        const QString mailienBin = QCoreApplication::applicationDirPath() + "/mailien";
        if (QFile::exists(mailienBin)) {
            QProcess proc;
            proc.start(mailienBin, {"--mcp", "--demo"});
            QVERIFY(proc.waitForStarted(3000));
            proc.write(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})" "\n");
            proc.write(R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n");
            proc.write(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"list_threads","arguments":{"scope":"inbox","limit":3}}})" "\n");
            proc.closeWriteChannel();
            QVERIFY(proc.waitForFinished(5000));
            QCOMPARE(proc.exitCode(), 0);
            const QList<QByteArray> outLines = proc.readAllStandardOutput().trimmed().split('\n');
            QCOMPARE(outLines.size(), 2);
            const QJsonObject r1 = QJsonDocument::fromJson(outLines[0]).object();
            const QJsonObject r2 = QJsonDocument::fromJson(outLines[1]).object();
            QCOMPARE(r1.value("id").toInt(), 1);
            QCOMPARE(r1.value("result").toObject().value("serverInfo").toObject().value("name").toString(), QString("mailien"));
            QCOMPARE(r2.value("id").toInt(), 2);
            QVERIFY(r2.value("result").toObject().value("structuredContent").toObject().value("ok").toBool());
            QVERIFY(r2.value("result").toObject().value("structuredContent").toObject().value("count").toInt() >= 1);

            // 5. End-to-end CLI bridge: `mailien --mcp --mcp-socket <sockName>` proxies through localServer!
            QProcess bridgeProc;
            bridgeProc.start(mailienBin, {"--mcp", "--mcp-socket", sockName});
            QVERIFY(bridgeProc.waitForStarted(3000));
            bridgeProc.write(R"({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"list_accounts","arguments":{}}})" "\n");
            bridgeProc.closeWriteChannel();
            QTRY_VERIFY_WITH_TIMEOUT(bridgeProc.state() == QProcess::NotRunning, 5000);
            QCOMPARE(bridgeProc.exitCode(), 0);
            const QByteArray bridgeOut = bridgeProc.readAllStandardOutput().trimmed();
            const QJsonObject br = QJsonDocument::fromJson(bridgeOut).object();
            QCOMPARE(br.value("id").toInt(), 42);
            QVERIFY(br.value("result").toObject().value("structuredContent").toObject().value("ok").toBool());
        }

        // 6. SettingsDialog MCP tab loads cleanly in QML with zero warnings
        Translator translator;
        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        backend.setSettingsTab(4);
        backend.setSettingsOpen(true);
        QCoreApplication::processEvents();
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void multiSelectAndBulkOperations() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        DbStore db(":memory:");
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto findItem = [&](const QString &name) -> QQuickItem * {
            std::function<QQuickItem *(QQuickItem *)> walk = [&](QQuickItem *p) -> QQuickItem * {
                if (!p)
                    return nullptr;
                if (p->objectName() == name)
                    return p;
                for (auto *c : p->childItems()) {
                    if (auto *found = walk(c))
                        return found;
                }
                return nullptr;
            };
            return walk(window->contentItem());
        };

        auto findThreadDelegate = [&](const QString &threadId) -> QQuickItem * {
            QQuickItem *threadList = findItem("threadList");
            if (!threadList)
                return nullptr;
            QQuickItem *contentItem = threadList->property("contentItem").value<QQuickItem *>();
            if (!contentItem)
                return nullptr;
            for (auto *c : contentItem->childItems()) {
                if (c->isVisible() && c->property("threadId").toString() == threadId)
                    return c;
            }
            return nullptr;
        };

        auto clickItem = [&](QQuickItem *item, Qt::KeyboardModifiers mods = Qt::NoModifier) {
            QVERIFY(item);
            QTest::qWait(25);
            QTRY_VERIFY(item->isVisible() && item->width() > 0 && item->height() > 0);
            const QPointF pt = item->mapToScene(QPointF(item->width() / 2.0, item->height() / 2.0));
            QTest::mouseClick(window, Qt::LeftButton, mods, pt.toPoint());
            QCoreApplication::processEvents();
        };

        auto *tlModel = qobject_cast<QAbstractItemModel *>(backend.threadListModel());
        QVERIFY(tlModel);
        QSignalSpy tlResetSpy(tlModel, &QAbstractItemModel::modelReset);

        QQuickItem *bulkPanel = findItem("bulkActionsPanel");
        QQuickItem *selectionBar = findItem("selectionBar");
        QVERIFY(bulkPanel && selectionBar);
        QVERIFY(!bulkPanel->isVisible());
        QVERIFY(!selectionBar->isVisible());

        // Demo unified:inbox order: fm_t1 (read on startup), gm_t1 (unread), fm_t2 (unread), fm_t5 (unread), gm_t2 (read)
        const QString t0 = QStringLiteral("demo_fastmail::t::fm_t1");
        const QString t1 = QStringLiteral("demo_gmail::t::gm_t1");
        const QString t2 = QStringLiteral("demo_fastmail::t::fm_t2");
        const QString t3 = QStringLiteral("demo_fastmail::t::fm_t5");
        const QString t4 = QStringLiteral("demo_gmail::t::gm_t2");
        QCOMPARE(tlModel->rowCount(), 5);
        QCOMPARE(backend.selectedThreadId(), t0);
        QVERIFY(db.thread(t1).unreadCount > 0);
        QVERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);

        // 1. Ctrl+Click selects multiple threads WITHOUT auto-marking unread threads as read
        QQuickItem *del2 = findThreadDelegate(t2);
        QVERIFY(del2);
        clickItem(del2, Qt::ControlModifier);
        QTRY_VERIFY(backend.hasMultiSelection());
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0, t2}));
        QVERIFY(db.thread(t2).unreadCount > 0);
        QTRY_VERIFY(bulkPanel->isVisible());
        QTRY_VERIFY(selectionBar->isVisible());
        QCOMPARE(tlResetSpy.count(), 0);

        // Ctrl+Click again toggles off cleanly
        clickItem(del2, Qt::ControlModifier);
        QTRY_VERIFY(!backend.hasMultiSelection());
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0}));
        QVERIFY(!bulkPanel->isVisible());
        QVERIFY(!selectionBar->isVisible());

        // 2. Shift+Click selects contiguous range from anchor and preserves anchor across repeated Shift+Clicks
        QQuickItem *del1 = findThreadDelegate(t1);
        QQuickItem *del3 = findThreadDelegate(t3);
        QQuickItem *del4 = findThreadDelegate(t4);
        QVERIFY(del1 && del3 && del4);

        // Click row 0 cleanly, Shift+Click row 3 -> [0, 1, 2, 3], then Shift+Click row 1 -> anchor stays at row 0 -> [0, 1]
        clickItem(findThreadDelegate(t0));
        clickItem(del3, Qt::ShiftModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0, t1, t2, t3}));
        QVERIFY(db.thread(t1).unreadCount > 0);
        QVERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);

        clickItem(del1, Qt::ShiftModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0, t1}));
        QVERIFY(db.thread(t1).unreadCount > 0);

        // Ctrl+Shift+Click (additive = true) unions ranges:
        // Start on t0, Ctrl+Click t2 (sets anchor = t2, selected = {t0, t2}), then Ctrl+Shift+Click t4 -> unions {t0, t2} with [2..4] = {t0, t2, t3, t4}
        clickItem(findThreadDelegate(t0));
        clickItem(del2, Qt::ControlModifier);
        clickItem(del4, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0, t2, t3, t4}));
        QVERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);

        // 3. Ctrl+A selects all visible threads without marking unread threads read
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(backend.selectedThreadCount(), 5);
        QVERIFY(db.thread(t1).unreadCount > 0);
        QVERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);
        QCOMPARE(tlResetSpy.count(), 0);

        // Verify selectionBar buttons ("Clear" and "Select All") with 0 model resets
        QQuickItem *clearSelectionBtn = findItem("clearSelectionBtn");
        QQuickItem *selectAllBtn = findItem("selectAllBtn");
        QVERIFY(clearSelectionBtn && selectAllBtn);
        clickItem(clearSelectionBtn);
        QTRY_VERIFY(!backend.hasMultiSelection());
        QCOMPARE(backend.selectedThreadCount(), 1);
        QCOMPARE(tlResetSpy.count(), 0);

        // 4. Escape clears multi-selection back to single thread without clearing active search
        QQuickItem *searchField = findItem("searchField");
        QVERIFY(searchField);
        searchField->setProperty("text", QString("Clara"));
        QTRY_COMPARE(backend.searchQuery(), QString("Clara"));
        QCOMPARE(tlModel->rowCount(), 3); // fm_t6 (draft), fm_t2, fm_t5
        searchField->setFocus(false);
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(backend.selectedThreadCount(), 3);
        QVERIFY(backend.hasMultiSelection());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.hasMultiSelection());
        QCOMPARE(backend.selectedThreadCount(), 1);
        QCOMPARE(backend.searchQuery(), QString("Clara"));
        QCOMPARE(searchField->property("text").toString(), QString("Clara"));
        QVERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);

        // Clear search and verify single selection remains coherent
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_COMPARE(backend.searchQuery(), QString());
        QCOMPARE(tlModel->rowCount(), 5);
        // Also check single-selected t0 survives search hide/restore coherently
        clickItem(findThreadDelegate(t0));
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0}));
        searchField->setProperty("text", QString("Clara"));
        QTRY_COMPARE(tlModel->rowCount(), 3);
        QCOMPARE(backend.selectedThreadCount(), 0);
        searchField->setProperty("text", QString());
        QTRY_COMPARE(tlModel->rowCount(), 5);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0}));
        tlResetSpy.clear();

        // 5. Shift+J / Shift+K extends/contracts selection without marking read
        clickItem(findThreadDelegate(t0));
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0}));
        QTest::keyClick(window, Qt::Key_J, Qt::ShiftModifier);
        QTRY_COMPARE(backend.selectedThreadIds(), (QStringList{t0, t1}));
        QTest::keyClick(window, Qt::Key_J, Qt::ShiftModifier);
        QTRY_COMPARE(backend.selectedThreadIds(), (QStringList{t0, t1, t2}));
        QTest::keyClick(window, Qt::Key_K, Qt::ShiftModifier);
        QTRY_COMPARE(backend.selectedThreadIds(), (QStringList{t0, t1}));
        QVERIFY(db.thread(t1).unreadCount > 0);
        QVERIFY(db.thread(t2).unreadCount > 0);

        // 6. Mixed-account selection disables label editing
        QQuickItem *bulkLabelsBtn = findItem("bulkLabelsBtn");
        QVERIFY(bulkLabelsBtn);
        QVERIFY(!backend.selectedThreadsSameAccount());
        QVERIFY(!bulkLabelsBtn->isEnabled());

        // Select two same-account Fastmail threads: t2 (Travel, unread, unstarred) & t3 (Work, unread, unstarred)
        clickItem(findThreadDelegate(t2), Qt::ControlModifier);
        clickItem(findThreadDelegate(t3), Qt::ControlModifier);
        clickItem(findThreadDelegate(t0), Qt::ControlModifier);
        clickItem(findThreadDelegate(t1), Qt::ControlModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t2, t3}));
        QVERIFY(backend.selectedThreadsSameAccount());
        QVERIFY(bulkLabelsBtn->isEnabled());

        // 7. Bulk Mark Read & Mark Unread
        QQuickItem *bulkMarkReadBtn = findItem("bulkMarkReadBtn");
        QQuickItem *bulkMarkUnreadBtn = findItem("bulkMarkUnreadBtn");
        QVERIFY(bulkMarkReadBtn && bulkMarkUnreadBtn);
        QVERIFY(bulkMarkReadBtn->isVisible());
        clickItem(bulkMarkReadBtn);
        QTRY_COMPARE(db.thread(t2).unreadCount, 0);
        QCOMPARE(db.thread(t3).unreadCount, 0);
        QVERIFY(backend.selectedThreadsAnyRead());
        QVERIFY(!backend.selectedThreadsAnyUnread());
        QVERIFY(bulkMarkUnreadBtn->isVisible());

        clickItem(bulkMarkUnreadBtn);
        QTRY_VERIFY(db.thread(t2).unreadCount > 0);
        QVERIFY(db.thread(t3).unreadCount > 0);
        QVERIFY(backend.selectedThreadsAnyUnread());

        // 8. Bulk Star & Unstar
        QQuickItem *bulkStarBtn = findItem("bulkStarBtn");
        QQuickItem *bulkUnstarBtn = findItem("bulkUnstarBtn");
        QVERIFY(bulkStarBtn && bulkUnstarBtn);
        QVERIFY(bulkStarBtn->isVisible());
        clickItem(bulkStarBtn);
        QTRY_VERIFY(db.thread(t2).isStarred);
        QVERIFY(db.thread(t3).isStarred);
        QVERIFY(bulkUnstarBtn->isVisible());

        clickItem(bulkUnstarBtn);
        QTRY_VERIFY(!db.thread(t2).isStarred);
        QVERIFY(!db.thread(t3).isStarred);

        // 9. Bulk Tristate Labels: t2 has Travel, t3 has Work -> Work is PartiallyChecked (1) -> click adds to all (2) -> click removes from all (0)
        auto *lpModel = qobject_cast<QAbstractItemModel *>(backend.labelPickerModel());
        QVERIFY(lpModel);
        auto checkStateForRemote = [&](const QString &rid) -> int {
            for (int i = 0; i < lpModel->rowCount(); ++i) {
                const QModelIndex idx = lpModel->index(i, 0);
                if (lpModel->data(idx, LabelPickerModel::RemoteIdRole).toString() == rid)
                    return lpModel->data(idx, LabelPickerModel::CheckStateRole).toInt();
            }
            return -1;
        };
        QCOMPARE(checkStateForRemote("fm_work"), 1);
        QCOMPARE(checkStateForRemote("fm_travel"), 1);
        QCOMPARE(checkStateForRemote("fm_receipts"), 0);

        clickItem(bulkLabelsBtn);
        auto *labelPicker = window->findChild<QObject *>("labelPicker");
        QVERIFY(labelPicker);
        QTRY_VERIFY(labelPicker->property("opened").toBool());

        backend.toggleLabelOnSelected("fm_work");
        QTRY_COMPARE(checkStateForRemote("fm_work"), 2);
        auto hasLabel = [](const ThreadRecord &tr, const QString &rid) {
            for (const auto &lb : tr.labels)
                if (lb.remoteId == rid)
                    return true;
            return false;
        };
        QVERIFY(hasLabel(db.thread(t2), "fm_work"));
        QVERIFY(hasLabel(db.thread(t3), "fm_work"));

        backend.toggleLabelOnSelected("fm_work");
        QTRY_COMPARE(checkStateForRemote("fm_work"), 0);
        QVERIFY(!hasLabel(db.thread(t2), "fm_work"));
        QVERIFY(!hasLabel(db.thread(t3), "fm_work"));

        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!labelPicker->property("visible").toBool());
        QCOMPARE(tlResetSpy.count(), 0);

        // 10. Bulk Archive (removes from Inbox while preserving custom labels)
        // Select t0 (has fm_work + fm_releases) and t2 (has fm_travel)
        clickItem(findThreadDelegate(t0));
        clickItem(findThreadDelegate(t2), Qt::ControlModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t0, t2}));
        QQuickItem *bulkArchiveBtn = findItem("bulkArchiveBtn");
        QVERIFY(bulkArchiveBtn && bulkArchiveBtn->isVisible());
        clickItem(bulkArchiveBtn);
        QTRY_COMPARE(tlModel->rowCount(), 3); // t1, t3, t4 remain in Inbox
        QVERIFY(!hasLabel(db.thread(t0), "fm_inbox"));
        QVERIFY(hasLabel(db.thread(t0), "fm_work"));
        QVERIFY(hasLabel(db.thread(t0), "fm_releases"));
        QVERIFY(!hasLabel(db.thread(t2), "fm_inbox"));
        QVERIFY(hasLabel(db.thread(t2), "fm_travel"));

        // 11. Bulk Trash & Restore & Purge
        clickItem(findThreadDelegate(t3));
        clickItem(findThreadDelegate(t4), Qt::ControlModifier);
        QCOMPARE(backend.selectedThreadIds(), (QStringList{t3, t4}));
        QQuickItem *bulkTrashBtn = findItem("bulkTrashBtn");
        QVERIFY(bulkTrashBtn);
        clickItem(bulkTrashBtn);
        QTRY_COMPARE(tlModel->rowCount(), 1); // Only t1 left in Inbox
        QVERIFY(hasLabel(db.thread(t3), "fm_trash"));
        QVERIFY(hasLabel(db.thread(t4), "TRASH"));

        // Switch to unified:trash, select t3 & t4, Restore back to Inbox
        backend.selectScope("unified:trash");
        QTRY_COMPARE(tlModel->rowCount(), 3); // fm_t4, t3, t4
        clickItem(findThreadDelegate(t3));
        clickItem(findThreadDelegate(t4), Qt::ControlModifier);
        QVERIFY(backend.selectedThreadsAllInTrash());
        QQuickItem *bulkRestoreBtn = findItem("bulkRestoreBtn");
        QVERIFY(bulkRestoreBtn && bulkRestoreBtn->isVisible());
        clickItem(bulkRestoreBtn);
        QTRY_COMPARE(tlModel->rowCount(), 1); // Only fm_t4 left in Trash
        QVERIFY(hasLabel(db.thread(t3), "fm_inbox"));
        QVERIFY(hasLabel(db.thread(t4), "INBOX"));

        // Move back to Trash and Purge forever
        backend.selectScope("unified:inbox");
        QTRY_COMPARE(tlModel->rowCount(), 3);
        clickItem(findThreadDelegate(t3));
        clickItem(findThreadDelegate(t4), Qt::ControlModifier);
        clickItem(bulkTrashBtn);
        QTRY_COMPARE(tlModel->rowCount(), 1);

        backend.selectScope("unified:trash");
        QTRY_COMPARE(tlModel->rowCount(), 3);
        clickItem(findThreadDelegate(t3));
        clickItem(findThreadDelegate(t4), Qt::ControlModifier);
        QCOMPARE(bulkTrashBtn->property("text").toString(), QString("Delete Forever"));
        clickItem(bulkTrashBtn);
        QTRY_COMPARE(tlModel->rowCount(), 1);
        QVERIFY(db.thread(t3).id.isEmpty());
        QVERIFY(db.thread(t4).id.isEmpty());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void sidebarRightClickMarkAllReadAndProviders() {
        // 1. QML right-click flow on demo seed
        {
            QTemporaryDir dir;
            Translator translator(dir.path() + "/language");
            QCoreApplication::installTranslator(&translator);
            Theme theme(dir.path());
            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            Backend backend(&theme, &db, &secrets, nullptr, true, false);

            QQmlApplicationEngine engine;
            QStringList warnings;
            connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
                for (const auto &error : errors)
                    warnings << error.toString();
            });
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("backend", &backend);
            engine.load(QUrl("qrc:/Main.qml"));
            QVERIFY(!engine.rootObjects().isEmpty());
            auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
            QVERIFY(window);
            QVERIFY(QTest::qWaitForWindowExposed(window));
            window->requestActivate();
            QVERIFY(QTest::qWaitForWindowActive(window));

            auto findItem = [&](const QString &name) -> QQuickItem * {
                std::function<QQuickItem *(QQuickItem *)> walk = [&](QQuickItem *p) -> QQuickItem * {
                    if (!p)
                        return nullptr;
                    if (p->objectName() == name)
                        return p;
                    for (auto *c : p->childItems()) {
                        if (auto *found = walk(c))
                            return found;
                    }
                    return nullptr;
                };
                return walk(window->contentItem());
            };

            QCOMPARE(backend.currentScope(), QString("unified:inbox"));
            QCOMPARE(db.mailbox("demo_fm_work").unreadCount, 1); // fm_t5 unread; fm_t1 read on startup
            QCOMPARE(db.mailbox("demo_fm_inbox").unreadCount, 2);
            QCOMPARE(db.unifiedUnreadCount("inbox"), 3);
            QVERIFY(db.thread("demo_fastmail::t::fm_t5").unreadCount > 0);

            QQuickItem *sidebarList = findItem("sidebarList");
            QVERIFY(sidebarList);
            QQuickItem *sidebarContent = sidebarList->property("contentItem").value<QQuickItem *>();
            QVERIFY(sidebarContent);
            QQuickItem *workRow = nullptr;
            for (auto *c : sidebarContent->childItems()) {
                if (c->isVisible() && c->property("scope").toString() == QString("mailbox:demo_fm_work")) {
                    workRow = c;
                    break;
                }
            }
            QVERIFY(workRow);

            const QPointF workPt = workRow->mapToScene(QPointF(workRow->width() / 2.0, workRow->height() / 2.0));
            QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, workPt.toPoint());
            QCoreApplication::processEvents();

            auto *sidebarMenu = window->findChild<QObject *>("sidebarContextMenu");
            auto *markAllItem = window->findChild<QObject *>("markAllReadMenuItem");
            QVERIFY(sidebarMenu && markAllItem);
            QTRY_VERIFY(sidebarMenu->property("opened").toBool());
            QCOMPARE(sidebarMenu->property("targetScope").toString(), QString("mailbox:demo_fm_work"));
            QCOMPARE(backend.currentScope(), QString("unified:inbox"));

            QVERIFY(QMetaObject::invokeMethod(markAllItem, "triggered"));
            QCoreApplication::processEvents();

            QCOMPARE(db.mailbox("demo_fm_work").unreadCount, 0);
            QCOMPARE(db.mailbox("demo_fm_inbox").unreadCount, 1);
            QCOMPARE(db.unifiedUnreadCount("inbox"), 2);
            QCOMPARE(db.thread("demo_fastmail::t::fm_t5").unreadCount, 0);

            auto *tlModel = qobject_cast<ThreadListModel *>(backend.threadListModel());
            QVERIFY(tlModel);
            const int t5Row = tlModel->indexOfThread("demo_fastmail::t::fm_t5");
            QVERIFY(t5Row >= 0);
            QCOMPARE(tlModel->data(tlModel->index(t5Row, 0), ThreadListModel::UnreadCountRole).toInt(), 0);

            QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
            QCoreApplication::removeTranslator(&translator);
        }

        // 2. Fastmail JMAP mock server: paginated Email/query + Email/set across cached + uncached msgs, trailing Mailbox/get, and rejection rollback
        {
            MiniHttpServer server;
            QSet<QString> serverSeenIds;
            QStringList queryFiltersSeen;
            QStringList setSeenEmailIds;
            QStringList methodsOrder;
            bool rejectNextSet = false;
            int workServerUnread = 5;
            int rejectServerUnread = 3;
            int inboxServerUnread = 4;

            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                if (req.path == "/jmap/session") {
                    const QString apiUrl = QString("http://127.0.0.1:%1/jmap/api").arg(server.serverPort());
                    const QJsonObject sess{
                        {"apiUrl", apiUrl},
                        {"uploadUrl", apiUrl + "/upload/{accountId}"},
                        {"downloadUrl", apiUrl + "/dl/{accountId}/{blobId}/{name}?type={type}"},
                        {"primaryAccounts", QJsonObject{{"urn:ietf:params:jmap:mail", "u1"}}},
                        {"capabilities", QJsonObject{
                            {"urn:ietf:params:jmap:core", QJsonObject{}},
                            {"urn:ietf:params:jmap:mail", QJsonObject{}},
                        }},
                    };
                    return {200, QJsonDocument(sess).toJson()};
                }
                const auto doc = QJsonDocument::fromJson(req.body).object();
                QJsonArray resps;
                for (const auto &callV : doc.value("methodCalls").toArray()) {
                    const auto call = callV.toArray();
                    const QString name = call[0].toString();
                    const QJsonObject args = call[1].toObject();
                    const QString tag = call[2].toString();
                    methodsOrder << name;

                    if (name == "Mailbox/get") {
                        resps.append(QJsonArray{"Mailbox/get", QJsonObject{
                            {"accountId", "u1"},
                            {"state", "mb2"},
                            {"list", QJsonArray{
                                QJsonObject{{"id", "in"}, {"name", "Inbox"}, {"role", "inbox"}, {"sortOrder", 0}, {"unreadEmails", inboxServerUnread}, {"totalEmails", 8}},
                                QJsonObject{{"id", "ar"}, {"name", "Archive"}, {"role", "archive"}, {"sortOrder", 1}, {"unreadEmails", 0}, {"totalEmails", 0}},
                                QJsonObject{{"id", "lbl_work"}, {"name", "Work"}, {"role", QJsonValue::Null}, {"sortOrder", 10}, {"unreadEmails", workServerUnread}, {"totalEmails", 9}},
                                QJsonObject{{"id", "lbl_reject"}, {"name", "Blocked"}, {"role", QJsonValue::Null}, {"sortOrder", 11}, {"unreadEmails", rejectServerUnread}, {"totalEmails", 4}},
                            }},
                        }, tag});
                    } else if (name == "Email/changes" || name == "Mailbox/changes") {
                        resps.append(QJsonArray{name, QJsonObject{
                            {"newState", "s2"}, {"created", QJsonArray{}}, {"updated", QJsonArray{}}, {"destroyed", QJsonArray{}},
                        }, tag});
                    } else if (name == "Email/query") {
                        const QJsonObject filter = args.value("filter").toObject();
                        const QString inMb = filter.value("inMailbox").toString();
                        const QString notKw = filter.value("notKeyword").toString();
                        queryFiltersSeen << (inMb + "|" + notKw);
                        QJsonArray ids;
                        if (inMb == "lbl_work" && notKw == "$seen") {
                            if (!serverSeenIds.contains("e_cached") && !serverSeenIds.contains("e_srv2")) {
                                ids = QJsonArray{"e_cached", "e_srv2"};
                            } else if (!serverSeenIds.contains("e_srv3")) {
                                ids = QJsonArray{"e_srv3"};
                            }
                        } else if (inMb == "lbl_reject" && notKw == "$seen") {
                            ids = QJsonArray{"e_rej1"};
                        }
                        resps.append(QJsonArray{"Email/query", QJsonObject{{"ids", ids}}, tag});
                    } else if (name == "Email/set") {
                        if (rejectNextSet) {
                            rejectNextSet = false;
                            resps.append(QJsonArray{"Email/set", QJsonObject{
                                {"accountId", "u1"},
                                {"notUpdated", QJsonObject{{"e_rej1", QJsonObject{{"type", "forbidden"}, {"description", "Mailbox locked"}}}}},
                            }, tag});
                        } else {
                            QJsonObject upd;
                            const QJsonObject updates = args.value("update").toObject();
                            for (auto it = updates.constBegin(); it != updates.constEnd(); ++it) {
                                upd.insert(it.key(), QJsonValue::Null);
                                if (it.value().toObject().value("keywords/$seen").toBool()) {
                                    serverSeenIds.insert(it.key());
                                    setSeenEmailIds << it.key();
                                }
                            }
                            if (serverSeenIds.contains("e_cached") && serverSeenIds.contains("e_srv2") && serverSeenIds.contains("e_srv3")) {
                                workServerUnread = 0;
                                inboxServerUnread = 1; // Server authoritative count differs from simple local delta
                            }
                            resps.append(QJsonArray{"Email/set", QJsonObject{
                                {"accountId", "u1"},
                                {"updated", upd},
                            }, tag});
                        }
                    }
                }
                return {200, QJsonDocument(QJsonObject{{"methodResponses", resps}}).toJson()};
            };
            QVERIFY(server.start());

            QTemporaryDir dir;
            Theme theme(dir.path());
            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;

            AccountRecord acc;
            acc.id = "jmap_mark";
            acc.provider = "fastmail_jmap";
            acc.email = "maya@fastmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1/jmap/session").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "jmap_token", "fmu1-test");
            db.setSyncCursor(acc.id, "jmap_email_state", "em1");
            db.setSyncCursor(acc.id, "jmap_mailbox_state", "mb1");

            MailboxRecord mbIn{"jmap_mark::mb::in", acc.id, "in", "Inbox", "Inbox", {}, "inbox", {}, 0, 8, 4};
            MailboxRecord mbAr{"jmap_mark::mb::ar", acc.id, "ar", "Archive", "Archive", {}, "archive", {}, 1, 0, 0};
            MailboxRecord mbWork{"jmap_mark::mb::lbl_work", acc.id, "lbl_work", "Work", "Work", {}, {}, {}, 10, 9, 5};
            MailboxRecord mbRej{"jmap_mark::mb::lbl_reject", acc.id, "lbl_reject", "Blocked", "Blocked", {}, {}, {}, 11, 4, 3};
            QVERIFY(db.upsertMailboxes(acc.id, {mbIn, mbAr, mbWork, mbRej}, true));

            MessageRecord mTop;
            mTop.accountId = acc.id;
            mTop.remoteId = "e_top";
            mTop.remoteThreadId = "th_top";
            mTop.fromName = "Top";
            mTop.fromEmail = "top@test.example";
            mTop.subject = "Already read";
            mTop.bodyText = "Body";
            mTop.dateMs = 30000;
            mTop.isRead = true;
            mTop.remoteMailboxIds = {"in"};

            MessageRecord mCached;
            mCached.accountId = acc.id;
            mCached.remoteId = "e_cached";
            mCached.remoteThreadId = "th_cached";
            mCached.fromName = "Bob";
            mCached.fromEmail = "bob@test.example";
            mCached.subject = "Cached Work Unread";
            mCached.bodyText = "Unread";
            mCached.dateMs = 20000;
            mCached.isRead = false;
            mCached.remoteMailboxIds = {"in", "lbl_work"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {mTop, mCached}, false));

            Backend backend(&theme, &db, &secrets, nullptr, false, false);
            auto *provider = new JmapProvider(acc, &db, &secrets);
            backend.syncEngine()->registerProviderForTest(acc.id, provider);

            // Trigger markScopeAllRead on lbl_work
            backend.markScopeAllRead("mailbox:jmap_mark::mb::lbl_work");
            // Immediately in local SQLite: 0 unread on lbl_work and cached thread, inbox decremented by 1 (4 -> 3)
            QCOMPARE(db.mailbox("jmap_mark::mb::lbl_work").unreadCount, 0);
            QCOMPARE(db.thread("jmap_mark::t::th_cached").unreadCount, 0);
            QCOMPARE(db.mailbox("jmap_mark::mb::in").unreadCount, 3);

            // Wait for outbox to drain after paginated Email/query + Email/set + trailing Mailbox/get
            QTRY_COMPARE(db.pendingOutboxOps(acc.id).size(), 0);
            QVERIFY(queryFiltersSeen.contains("lbl_work|$seen"));
            QCOMPARE(setSeenEmailIds, (QStringList{"e_cached", "e_srv2", "e_srv3"}));
            QCOMPARE(methodsOrder.last(), QString("Mailbox/get"));
            QCOMPARE(db.mailbox("jmap_mark::mb::lbl_work").unreadCount, 0);
            QCOMPARE(db.mailbox("jmap_mark::mb::in").unreadCount, 1);

            // Server rejection triggers mutationRejected + rollback sync restoring server unread count!
            rejectNextSet = true;
            QSignalSpy rejSpy(backend.syncEngine(), &SyncEngine::mutationRejected);
            backend.markScopeAllRead("mailbox:jmap_mark::mb::lbl_reject");
            QCOMPARE(db.mailbox("jmap_mark::mb::lbl_reject").unreadCount, 0);
            QTRY_COMPARE(rejSpy.count(), 1);
            QVERIFY(rejSpy.first().at(1).toString().contains("Mailbox locked"));
            QCOMPARE(db.failedOutboxOps().size(), 1);
            QTRY_COMPARE(db.mailbox("jmap_mark::mb::lbl_reject").unreadCount, 3);
        }

        // 3. Gmail OAuth API mock server: mark_mailbox_read batches, TRASH includeSpamTrash=true, bulk purge via remoteThreadIds
        {
            MiniHttpServer server;
            QList<MiniHttpServer::Req> captured;
            int label1ListCalls = 0;
            server.handler = [&](const MiniHttpServer::Req &req) -> QPair<int, QByteArray> {
                captured << req;
                if (req.path == "/messages?labelIds=Label_1&labelIds=UNREAD&maxResults=500") {
                    ++label1ListCalls;
                    if (label1ListCalls == 1)
                        return {200, R"({"messages":[{"id":"gm_u1"},{"id":"gm_u2"}]})"};
                    if (label1ListCalls == 2)
                        return {200, R"({"messages":[{"id":"gm_u3"}]})"};
                    return {200, R"({})"};
                }
                if (req.path == "/messages?labelIds=TRASH&labelIds=UNREAD&maxResults=500&includeSpamTrash=true") {
                    if (captured.count() > 0) {
                        bool alreadyModified = false;
                        for (const auto &prev : captured) {
                            if (prev.path == "/messages/batchModify" && prev.body.contains("gm_tr1")) {
                                alreadyModified = true;
                                break;
                            }
                        }
                        if (!alreadyModified)
                            return {200, R"({"messages":[{"id":"gm_tr1"}]})"};
                    }
                    return {200, R"({})"};
                }
                if (req.path == "/messages/batchModify")
                    return {200, "{}"};
                if (req.method == "DELETE" && req.path.startsWith("/threads/"))
                    return {200, "{}"};
                return {200, "{}"};
            };
            QVERIFY(server.start());

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "gm_api_test";
            acc.provider = "gmail_oauth";
            acc.email = "maya@gmail.example";
            acc.serverUrl = QString("http://127.0.0.1:%1").arg(server.serverPort());
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "gmail_access_token", "fake-access-token");

            MailboxRecord mbIn{"gm_api_test::mb::INBOX", acc.id, "INBOX", "Inbox", "Inbox", {}, "inbox", {}, 0, 2, 1};
            MailboxRecord mbTr{"gm_api_test::mb::TRASH", acc.id, "TRASH", "Trash", "Trash", {}, "trash", {}, 1, 1, 1};
            MailboxRecord mbLbl{"gm_api_test::mb::Label_1", acc.id, "Label_1", "Work", "Work", {}, {}, {}, 10, 3, 3};
            QVERIFY(db.upsertMailboxes(acc.id, {mbIn, mbTr, mbLbl}, true));

            MessageRecord m1;
            m1.accountId = acc.id; m1.remoteId = "gm_p1"; m1.remoteThreadId = "gt_p1";
            m1.fromEmail = "a@test.example"; m1.subject = "Purge 1"; m1.dateMs = 1000;
            m1.isRead = true; m1.remoteMailboxIds = {"TRASH"};
            MessageRecord m2;
            m2.accountId = acc.id; m2.remoteId = "gm_p2"; m2.remoteThreadId = "gt_p2";
            m2.fromEmail = "b@test.example"; m2.subject = "Purge 2"; m2.dateMs = 2000;
            m2.isRead = true; m2.remoteMailboxIds = {"TRASH"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {m1, m2}, false));

            SyncEngine engine(&db, &secrets);
            auto *gm = new GmailApiProvider(acc, &db, &secrets);
            engine.registerProviderForTest(acc.id, gm);

            // Custom label mark_mailbox_read across multiple batches
            engine.queueAndExecuteMailboxMarkAllRead(mbLbl.id);
            QTRY_COMPARE(db.pendingOutboxOps(acc.id).size(), 0);

            QList<QJsonObject> batchBodies;
            bool sawLabel1Query = false;
            for (const auto &r : captured) {
                if (r.path == "/messages?labelIds=Label_1&labelIds=UNREAD&maxResults=500")
                    sawLabel1Query = true;
                if (r.path == "/messages/batchModify")
                    batchBodies << QJsonDocument::fromJson(r.body).object();
            }
            QVERIFY(sawLabel1Query);
            QCOMPARE(batchBodies.size(), 2);
            QCOMPARE(batchBodies[0].value("ids").toArray(), (QJsonArray{"gm_u1", "gm_u2"}));
            QCOMPARE(batchBodies[0].value("removeLabelIds").toArray(), QJsonArray{"UNREAD"});
            QCOMPARE(batchBodies[1].value("ids").toArray(), QJsonArray{"gm_u3"});
            QCOMPARE(batchBodies[1].value("removeLabelIds").toArray(), QJsonArray{"UNREAD"});

            // TRASH includes &includeSpamTrash=true
            captured.clear();
            engine.queueAndExecuteMailboxMarkAllRead(mbTr.id);
            QTRY_COMPARE(db.pendingOutboxOps(acc.id).size(), 0);
            bool sawTrashInclude = false;
            bool sawTrashModify = false;
            for (const auto &r : captured) {
                if (r.path == "/messages?labelIds=TRASH&labelIds=UNREAD&maxResults=500&includeSpamTrash=true")
                    sawTrashInclude = true;
                if (r.path == "/messages/batchModify" && r.body.contains("gm_tr1"))
                    sawTrashModify = true;
            }
            QVERIFY(sawTrashInclude);
            QVERIFY(sawTrashModify);

            // Bulk purge deletes local SQLite messages immediately, yet provider uses remoteThreadIds from payloadJson
            captured.clear();
            engine.queueAndExecuteBulkMutation({"gm_api_test::t::gt_p1", "gm_api_test::t::gt_p2"}, "purge");
            QVERIFY(db.thread("gm_api_test::t::gt_p1").id.isEmpty());
            QVERIFY(db.thread("gm_api_test::t::gt_p2").id.isEmpty());
            QTRY_COMPARE(db.pendingOutboxOps(acc.id).size(), 0);
            QStringList deletePaths;
            for (const auto &r : captured) {
                if (r.method == "DELETE")
                    deletePaths << r.path;
            }
            deletePaths.sort();
            QCOMPARE(deletePaths, (QStringList{"/threads/gt_p1", "/threads/gt_p2"}));
        }

        // 4. Gmail IMAP mock server: mark_mailbox_read on "Work & Play" -> SELECT "Work &- Play", UID SEARCH UNSEEN, UID STORE +FLAGS.SILENT (\Seen)
        {
            QTcpServer imapServer;
            QStringList commandsSeen;
            connect(&imapServer, &QTcpServer::newConnection, this, [&] {
                QTcpSocket *sock = imapServer.nextPendingConnection();
                sock->write("* OK Mock Gmail IMAP ready\r\n");
                auto buf = std::make_shared<QByteArray>();
                connect(sock, &QTcpSocket::readyRead, this, [&, sock, buf] {
                    *buf += sock->readAll();
                    while (true) {
                        const int nl = buf->indexOf('\n');
                        if (nl < 0)
                            break;
                        const QString line = QString::fromUtf8(buf->left(nl)).trimmed();
                        buf->remove(0, nl + 1);
                        const QString tag = line.section(' ', 0, 0);
                        const QString rest = line.section(' ', 1);
                        commandsSeen << rest;
                        if (rest.startsWith("LOGIN")) {
                            sock->write((tag + " OK [CAPABILITY IMAP4rev1 UIDPLUS MOVE X-GM-EXT-1] Logged in\r\n").toUtf8());
                        } else if (rest.startsWith("SELECT")) {
                            sock->write("* 2 EXISTS\r\n");
                            sock->write((tag + " OK [READ-WRITE] Selected\r\n").toUtf8());
                        } else if (rest.startsWith("UID SEARCH UNSEEN")) {
                            sock->write("* SEARCH 101 102\r\n");
                            sock->write((tag + " OK SEARCH completed\r\n").toUtf8());
                        } else if (rest.startsWith("LOGOUT")) {
                            sock->write("* BYE\r\n" + (tag + " OK LOGOUT\r\n").toUtf8());
                            sock->disconnectFromHost();
                        } else {
                            sock->write((tag + " OK Done\r\n").toUtf8());
                        }
                    }
                });
            });
            QVERIFY(imapServer.listen(QHostAddress::LocalHost, 0));

            DbStore db(":memory:");
            QVERIFY(db.open());
            InMemorySecretStore secrets;
            AccountRecord acc;
            acc.id = "imap_mark_test";
            acc.provider = "gmail_imap";
            acc.displayName = "Maya";
            acc.email = "maya@gmail.example";
            QVERIFY(db.upsertAccount(acc));
            secrets.storeSecret(acc.id, "gmail_app_password", "abcd efgh ijkl mnop");

            GmailImapProvider imap(acc, &db, &secrets);
            imap.setEndpointsForTest("127.0.0.1", imapServer.serverPort(), false, "127.0.0.1", 0, 2);

            OutboxOpRecord op;
            op.id = "op_imap_mark";
            op.accountId = acc.id;
            op.opType = "mark_mailbox_read";
            op.targetIds = {"Work & Play"};
            op.payloadJson = QString::fromUtf8(QJsonDocument(QJsonObject{{"mailboxRemoteId", "Work & Play"}}).toJson(QJsonDocument::Compact));

            bool done = false;
            MutationOutcome out;
            imap.executeMutation(op, [&](const MutationOutcome &o) { out = o; done = true; });
            QTRY_VERIFY(done);
            QCOMPARE(out.status, MutationOutcome::Succeeded);
            QVERIFY(commandsSeen.contains("SELECT \"Work &- Play\""));
            QVERIFY(commandsSeen.contains("UID SEARCH UNSEEN"));
            QVERIFY(commandsSeen.contains("UID STORE 101,102 +FLAGS.SILENT (\\Seen)"));
        }
    }

    void scamShieldLocalHeuristicsAutoLabelAndAiEscalation() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(dir.filePath("scam_shield_test.db"));
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        // Seed account, mailboxes (including "Scam Check"), known contact, and established correspondent
        AccountRecord acc;
        acc.id = "acc_scam";
        acc.provider = "fastmail_jmap";
        acc.email = "rob@example.me";
        QVERIFY(db.upsertAccount(acc));

        IdentityRecord me;
        me.id = "acc_scam::id::me";
        me.accountId = acc.id;
        me.name = "Rob";
        me.email = "rob@example.me";
        me.isDefault = true;
        QVERIFY(db.replaceIdentities(acc.id, {me}));

        MailboxRecord inboxMb{"acc_scam::mb::inbox", acc.id, "mb_inbox", "Inbox", "Inbox", {}, "inbox", {}, 0, 0, 0, 0};
        MailboxRecord sentMb{"acc_scam::mb::sent", acc.id, "mb_sent", "Sent", "Sent", {}, "sent", {}, 1, 0, 0, 0};
        MailboxRecord spamMb{"acc_scam::mb::spam", acc.id, "mb_spam", "Spam", "Spam", {}, "junk", {}, 2, 0, 0, 0};
        MailboxRecord scamLabelMb{"acc_scam::mb::scam", acc.id, "mb_scam_check", "Scam Check", "Scam Check", {}, {}, "#e05252", 3, 0, 0, 0};
        QVERIFY(db.upsertMailboxes(acc.id, {inboxMb, sentMb, spamMb, scamLabelMb}));

        AddressBookRecord book{"acc_scam::ab::1", acc.id, "ab1", "Personal", {}, false, true};
        QVERIFY(db.upsertAddressBooks(acc.id, {book}));
        ContactRecord aunt;
        aunt.id = "acc_scam::c::aunt";
        aunt.accountId = acc.id;
        aunt.addressBookId = book.id;
        aunt.uid = "aunt-uid";
        aunt.displayName = "Beverly Heckart";
        aunt.givenName = "Beverly";
        aunt.familyName = "Heckart";
        aunt.emails = {ContactField{"home", "ready4@charter.net", true}};
        QVERIFY(db.upsertContacts(acc.id, book.id, {aunt}));

        // Prior sent reply establishing friend@barn.org as a real correspondent
        MessageRecord priorSent;
        priorSent.accountId = acc.id;
        priorSent.remoteId = "sent_1";
        priorSent.remoteThreadId = "th_friend";
        priorSent.fromName = "Rob";
        priorSent.fromEmail = "rob@example.me";
        priorSent.to = {{"Mike", "friend@barn.org"}};
        priorSent.subject = "Re: Barn app";
        priorSent.bodyText = "Sounds great, let me know when you log in.";
        priorSent.dateMs = QDateTime::currentMSecsSinceEpoch() - 100000;
        priorSent.remoteMailboxIds = {"mb_sent"};

        // 1. Impersonation + gift-card scam (exact Aunt Beverly attack vector)
        MessageRecord scamMsg;
        scamMsg.accountId = acc.id;
        scamMsg.remoteId = "m_scam";
        scamMsg.remoteThreadId = "th_scam";
        scamMsg.fromName = "Beverly Heckart";
        scamMsg.fromEmail = "ready-4@hotmail.com";
        scamMsg.to = {{"Rob", "rob@example.me"}};
        scamMsg.subject = "Catch up";
        scamMsg.bodyText = "Hi again, could you assist with $300 more of an Apple gift card? Please kindly let me know.";
        scamMsg.dateMs = QDateTime::currentMSecsSinceEpoch() - 5000;
        scamMsg.remoteMailboxIds = {"mb_inbox"};

        // 2. Benign reply from established correspondent
        MessageRecord benignMsg;
        benignMsg.accountId = acc.id;
        benignMsg.remoteId = "m_benign";
        benignMsg.remoteThreadId = "th_friend";
        benignMsg.fromName = "Mike";
        benignMsg.fromEmail = "friend@barn.org";
        benignMsg.to = {{"Rob", "rob@example.me"}};
        benignMsg.subject = "Re: Barn app";
        benignMsg.bodyText = "Thanks Rob! Let me know your address or Venmo so I can thank you for your time.";
        benignMsg.dateMs = QDateTime::currentMSecsSinceEpoch() - 3000;
        benignMsg.remoteMailboxIds = {"mb_inbox"};

        // 3. Deceptive link + DMARC fail + Reply-To mismatch phishing email
        MessageRecord phishMsg;
        phishMsg.accountId = acc.id;
        phishMsg.remoteId = "m_phish";
        phishMsg.remoteThreadId = "th_phish";
        phishMsg.fromName = "Bank Alerts";
        phishMsg.fromEmail = "security@bigbank.com";
        phishMsg.replyToEmail = "collect99@gmail.com";
        phishMsg.authResults = "mx.fastmail.com; dmarc=fail spf=fail";
        phishMsg.to = {{"Rob", "rob@example.me"}};
        phishMsg.subject = "Account will be suspended";
        phishMsg.bodyHtml = "<p>Please verify at <a href=\"https://evil-login.test/steal\">https://www.bigbank.com/verify</a></p>";
        phishMsg.dateMs = QDateTime::currentMSecsSinceEpoch() - 1000;
        phishMsg.remoteMailboxIds = {"mb_inbox"};

        QVERIFY(db.upsertMessagesBatch(acc.id, {priorSent, scamMsg, benignMsg, phishMsg}, true));

        // Verify new header columns persisted in SQLite
        const MessageRecord reloadedPhish = db.message("acc_scam::m::m_phish");
        QCOMPARE(reloadedPhish.replyToEmail, QString("collect99@gmail.com"));
        QVERIFY(reloadedPhish.authResults.contains("dmarc=fail"));

        // Mock provider to verify auto-labeling ("add_label" -> "mb_scam_check") and removal on trust
        class MockScamLabelProvider : public MailProvider {
        public:
            QString accId;
            QList<QPair<QString, QString>> mutations;
            MockScamLabelProvider(const QString &id, QObject *p = nullptr) : MailProvider(p), accId(id) {}
            QString accountId() const override { return accId; }
            QString providerType() const override { return "fastmail_jmap"; }
            void testConnection(std::function<void(bool, const QString &, bool)> cb) override { cb(true, {}, false); }
            void syncInitial(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
            void syncChanges(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
            void syncMailbox(const QString &, std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
            void fetchMessageBody(const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
            void downloadAttachment(const QString &, const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
            void executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &)> cb) override {
                const QJsonObject p = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();
                mutations.append({op.opType, p.value("labelRemoteId").toString()});
                cb({MutationOutcome::Succeeded, {}});
            }
            void sendMessage(const DraftRecord &, const IdentityRecord &,
                             std::function<void(const MutationOutcome &, const QString &)> cb) override {
                cb({MutationOutcome::Succeeded, {}}, "s1");
            }
            void startPush() override {}
            void stopPush() override {}
        };

        Backend backend(&theme, &db, &secrets, nullptr, false, false);
        auto *mockProv = new MockScamLabelProvider(acc.id);
        backend.syncEngine()->registerProviderForTest(acc.id, mockProv);

        // Default auto-label is ON ("Scam Check")
        QVERIFY(backend.scamShieldEnabled());
        QVERIFY(backend.scamShieldAutoLabel());
        QCOMPARE(backend.scamShieldLabelName(), QString("Scam Check"));

        // Run scanRecentUnassessed -> flags scamMsg & phishMsg, leaves benignMsg safe, and auto-applies "Scam Check"!
        backend.scamShield()->scanRecentUnassessed(20);
        QCoreApplication::processEvents();

        const ScamAssessmentRecord scamRes = db.scamAssessment("acc_scam::m::m_scam");
        QCOMPARE(scamRes.effectiveRiskLevel(), QString("likely_scam"));
        QVERIFY(scamRes.score >= 80);
        QVERIFY(!scamRes.reasons.isEmpty());

        const ScamAssessmentRecord phishRes = db.scamAssessment("acc_scam::m::m_phish");
        QCOMPARE(phishRes.effectiveRiskLevel(), QString("likely_scam"));
        QVERIFY(phishRes.score >= 80);

        const ScamAssessmentRecord benignRes = db.scamAssessment("acc_scam::m::m_benign");
        QCOMPARE(benignRes.effectiveRiskLevel(), QString("safe"));

        // Verify server auto-label mutation was fired for "Scam Check" ("mb_scam_check")
        QTRY_VERIFY_WITH_TIMEOUT(mockProv->mutations.size() >= 2, 2000);
        QVERIFY(mockProv->mutations.contains(QPair<QString, QString>{"add_label", "mb_scam_check"}));

        // Verify MCP list_scam_alerts and check_email_scam tools
        {
            QByteArray rawResp;
            bool done = false;
            backend.mcpServer()->handlePayload(
                R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"list_scam_alerts","arguments":{}}})",
                [&](const QByteArray &r) { rawResp = r; done = true; });
            QTRY_VERIFY(done);
            const QJsonObject sc = QJsonDocument::fromJson(rawResp).object()
                                       .value("result").toObject().value("structuredContent").toObject();
            QVERIFY(sc.value("ok").toBool());
            QCOMPARE(sc.value("count").toInt(), 2);
        }

        // Verify AI Escalation with local mock HTTP server: BOTH Gemini and OpenAI/OpenRouter formats!
        {
            QTcpServer mockAiServer;
            QString capturedPath;
            QByteArray capturedAuth;
            QString mode = "gemini";
            connect(&mockAiServer, &QTcpServer::newConnection, this, [&] {
                QTcpSocket *sock = mockAiServer.nextPendingConnection();
                auto buf = std::make_shared<QByteArray>();
                connect(sock, &QTcpSocket::readyRead, this, [sock, buf, &capturedPath, &capturedAuth, &mode] {
                    *buf += sock->readAll();
                    const int hdrEnd = buf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0)
                        return;
                    const QList<QByteArray> lines = buf->left(hdrEnd).split('\n');
                    const QList<QByteArray> reqLine = lines.first().trimmed().split(' ');
                    if (reqLine.size() >= 2)
                        capturedPath = QString::fromUtf8(reqLine[1]);
                    for (int i = 1; i < lines.size(); ++i) {
                        if (lines[i].toLower().startsWith("authorization:"))
                            capturedAuth = lines[i].mid(14).trimmed();
                    }
                    QByteArray jsonResp;
                    if (mode == "gemini") {
                        const QJsonObject verdict{
                            {"verdict", "likely_scam"},
                            {"confidence", 0.98},
                            {"red_flags", QJsonArray{"Lookalike sender address"}},
                            {"summary", "Impersonates contact Beverly Heckart from a hotmail lookalike asking for Apple gift cards."}};
                        const QJsonObject gem{
                            {"candidates", QJsonArray{QJsonObject{
                                {"content", QJsonObject{{"parts", QJsonArray{QJsonObject{
                                    {"text", QString::fromUtf8(QJsonDocument(verdict).toJson(QJsonDocument::Compact))}}}}}}}}}};
                        jsonResp = QJsonDocument(gem).toJson(QJsonDocument::Compact);
                    } else {
                        const QJsonObject verdict{
                            {"verdict", "safe"},
                            {"confidence", 0.95},
                            {"red_flags", QJsonArray{}},
                            {"summary", "Normal friendly message."}};
                        const QJsonObject oai{
                            {"choices", QJsonArray{QJsonObject{
                                {"message", QJsonObject{
                                    {"content", QString::fromUtf8(QJsonDocument(verdict).toJson(QJsonDocument::Compact))}}}}}}};
                        jsonResp = QJsonDocument(oai).toJson(QJsonDocument::Compact);
                    }
                    QByteArray http = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                                      + QByteArray::number(jsonResp.size()) + "\r\nConnection: close\r\n\r\n" + jsonResp;
                    sock->write(http);
                    sock->flush();
                    sock->disconnectFromHost();
                });
                connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
            });
            QVERIFY(mockAiServer.listen(QHostAddress::LocalHost, 0));
            const QString mockUrl = QStringLiteral("http://127.0.0.1:%1/v1beta/models/gemini-2.5-flash:generateContent")
                                        .arg(mockAiServer.serverPort());
            backend.scamShield()->setEndpointOverrideForTest(mockUrl);

            // Gemini check
            backend.setScamShieldAiProvider("gemini");
            backend.saveScamShieldApiKey("gem-test-key-xyz");
            QVERIFY(backend.scamShieldHasApiKey());
            backend.setScamShieldAiEnabled(true);

            bool aiDone = false;
            ScamAssessmentRecord aiRec;
            backend.scamShield()->checkMessage("acc_scam::m::m_scam", true, [&](const ScamAssessmentRecord &r, const QString &err) {
                QVERIFY2(err.isEmpty(), qPrintable(err));
                aiRec = r;
                aiDone = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(aiDone, 3000);
            QVERIFY(capturedPath.contains("key=gem-test-key-xyz"));
            QCOMPARE(aiRec.aiVerdict, QString("likely_scam"));
            QVERIFY(aiRec.aiSummary.contains("Beverly Heckart"));

            // OpenRouter / OpenAI-compatible check + testAiConnection
            mode = "openrouter";
            backend.setScamShieldAiProvider("openrouter");
            backend.saveScamShieldApiKey("or-test-key-789");
            bool testDone = false;
            bool testOk = false;
            backend.scamShield()->testAiConnection([&](bool ok, const QString &) {
                testOk = ok;
                testDone = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(testDone, 3000);
            QVERIFY(testOk);
            QCOMPARE(capturedAuth, QByteArray("Bearer or-test-key-789"));
        }

        // Verify QML sticky scamShieldBar + Trust Sender removes Scam Check label & clears banner
        Translator translator;
        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        auto *scamBar = window->findChild<QQuickItem *>(QStringLiteral("scamShieldBar"));
        QVERIFY(scamBar);

        backend.selectThread("acc_scam::t::th_scam");
        QCoreApplication::processEvents();
        QCOMPARE(scamBar->isVisible(), true);
        QCOMPARE(backend.selectedThreadScamRisk(), QString("likely_scam"));

        // Trust sender clears warning AND removes the "Scam Check" server label
        backend.trustSelectedThreadSender();
        QCoreApplication::processEvents();
        QCOMPARE(scamBar->isVisible(), false);
        QCOMPARE(backend.selectedThreadScamRisk(), QString("safe"));
        QVERIFY(backend.scamShieldTrustedSenders().contains("ready-4@hotmail.com"));
        QTRY_VERIFY_WITH_TIMEOUT(mockProv->mutations.contains(QPair<QString, QString>{"remove_label", "mb_scam_check"}), 2000);

        // Open Settings -> Scam Shield tab (index 5) and verify zero QML warnings
        backend.setSettingsTab(5);
        backend.setSettingsOpen(true);
        QCoreApplication::processEvents();
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void scamShieldDuplicateAiGuardAndSyncableStateBoundary() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // --- Part A: Duplicate-AI Guard & user_verdict == "safe" guard ---
        {
            DbStore db(dir.filePath("dup_ai_guard.db"));
            QVERIFY(db.open());
            InMemorySecretStore secrets;

            AccountRecord acc;
            acc.id = "acc_dup";
            acc.provider = "fastmail_jmap";
            acc.email = "rob@example.me";
            QVERIFY(db.upsertAccount(acc));

            MailboxRecord inboxMb{"acc_dup::mb::inbox", acc.id, "mb_inbox", "Inbox", "Inbox", {}, "inbox", {}, 0, 0, 0, 0};
            MailboxRecord scamMb{"acc_dup::mb::scam", acc.id, "mb_scam_check", "Scam Check", "Scam Check", {}, {}, "#e05252", 1, 0, 0, 0};
            QVERIFY(db.upsertMailboxes(acc.id, {inboxMb, scamMb}));

            class MockMutProvider : public MailProvider {
            public:
                QString accId;
                QList<QPair<QString, QString>> mutations;
                explicit MockMutProvider(const QString &id, QObject *p = nullptr) : MailProvider(p), accId(id) {}
                QString accountId() const override { return accId; }
                QString providerType() const override { return "fastmail_jmap"; }
                void testConnection(std::function<void(bool, const QString &, bool)> cb) override { cb(true, {}, false); }
                void syncInitial(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void syncChanges(std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void syncMailbox(const QString &, std::function<void(const SyncSummary &)> cb) override { cb({true, false, 0, {}, {}, {}}); }
                void fetchMessageBody(const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
                void downloadAttachment(const QString &, const QString &, std::function<void(bool, const QString &)> cb) override { cb(true, {}); }
                void executeMutation(const OutboxOpRecord &op, std::function<void(const MutationOutcome &)> cb) override {
                    const QJsonObject p = QJsonDocument::fromJson(op.payloadJson.toUtf8()).object();
                    mutations.append({op.opType, p.value("labelRemoteId").toString()});
                    cb({MutationOutcome::Succeeded, {}});
                }
                void sendMessage(const DraftRecord &, const IdentityRecord &,
                                 std::function<void(const MutationOutcome &, const QString &)> cb) override {
                    cb({MutationOutcome::Succeeded, {}}, "s1");
                }
                void startPush() override {}
                void stopPush() override {}
            };

            MiniHttpServer aiServer;
            aiServer.handler = [](const MiniHttpServer::Req &) -> QPair<int, QByteArray> {
                const QJsonObject verdict{
                    {"verdict", "likely_scam"},
                    {"confidence", 0.97},
                    {"red_flags", QJsonArray{"Gift card request + spoofed header"}},
                    {"summary", "Confirmed gift-card phishing attempt."}};
                const QJsonObject gem{
                    {"candidates", QJsonArray{QJsonObject{
                        {"content", QJsonObject{{"parts", QJsonArray{QJsonObject{
                            {"text", QString::fromUtf8(QJsonDocument(verdict).toJson(QJsonDocument::Compact))}}}}}}}}}};
                return {200, QJsonDocument(gem).toJson(QJsonDocument::Compact)};
            };
            QVERIFY(aiServer.start());

            SyncEngine syncEngine(&db, &secrets);
            auto *mockProv = new MockMutProvider(acc.id);
            syncEngine.registerProviderForTest(acc.id, mockProv);

            ScamShield shield(&db, &secrets, &syncEngine, false);
            ScamShieldConfig cfg = shield.config();
            cfg.enabled = true;
            cfg.autoLabelEnabled = true;
            cfg.autoLabelName = QStringLiteral("Scam Check");
            cfg.desktopNotifications = false;
            cfg.aiEnabled = true;
            cfg.aiProvider = QStringLiteral("gemini");
            shield.setConfig(cfg);
            QVERIFY(shield.saveApiKey(QStringLiteral("gem-dup-guard-key"), QStringLiteral("gemini")));
            shield.setEndpointOverrideForTest(
                QStringLiteral("http://127.0.0.1:%1/v1beta/models/gemini-2.5-flash:generateContent")
                    .arg(aiServer.serverPort()));

            // 1. Suspicious email that ALREADY carries the "Scam Check" label from another machine
            MessageRecord labeledScam;
            labeledScam.accountId = acc.id;
            labeledScam.remoteId = "m_labeled";
            labeledScam.remoteThreadId = "th_labeled";
            labeledScam.fromName = "Urgent Boss";
            labeledScam.fromEmail = "ceo-fake@gmail.com";
            labeledScam.authResults = "mx.fastmail.com; dmarc=fail spf=fail";
            labeledScam.to = {{"Rob", "rob@example.me"}};
            labeledScam.subject = "Quick favor - Apple gift card";
            labeledScam.bodyText = "Please kindly buy a $200 Apple gift card right now and do not call.";
            labeledScam.dateMs = QDateTime::currentMSecsSinceEpoch() - 2000;
            labeledScam.remoteMailboxIds = {"mb_inbox", "mb_scam_check"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {labeledScam}, true));

            QSignalSpy updatedSpy(&shield, &ScamShield::assessmentUpdated);
            shield.scanRecentUnassessed(20);
            QTest::qWait(150);

            // Local heuristic assessment MUST be persisted & assessmentUpdated emitted,
            // while automatic AI escalation and redundant add_label MUST be skipped.
            const ScamAssessmentRecord localOnly = db.scamAssessment("acc_dup::m::m_labeled");
            QCOMPARE(localOnly.effectiveRiskLevel(), QString("likely_scam"));
            QVERIFY(localOnly.score >= 60);
            QVERIFY(localOnly.aiVerdict.isEmpty());
            QCOMPARE(updatedSpy.count(), 1);
            QCOMPARE(updatedSpy.first().first().toString(), QString("acc_dup::t::th_labeled"));
            QCOMPARE(aiServer.requests.size(), 0);
            QVERIFY(mockProv->mutations.isEmpty());

            // 2. Manual forceAi check MUST still invoke AI even though "Scam Check" is already applied
            bool manualDone = false;
            ScamAssessmentRecord manualRec;
            shield.checkMessage("acc_dup::m::m_labeled", true, [&](const ScamAssessmentRecord &r, const QString &err) {
                QVERIFY2(err.isEmpty(), qPrintable(err));
                manualRec = r;
                manualDone = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(manualDone, 3000);
            QCOMPARE(aiServer.requests.size(), 1);
            QCOMPARE(manualRec.aiVerdict, QString("likely_scam"));
            QVERIFY(manualRec.aiSummary.contains("gift-card"));
            QVERIFY(mockProv->mutations.isEmpty()); // still no redundant add_label

            // 3. Unlabeled suspicious message DOES still trigger automatic AI escalation + add_label
            MessageRecord unlabeledScam = labeledScam;
            unlabeledScam.remoteId = "m_unlabeled";
            unlabeledScam.remoteThreadId = "th_unlabeled";
            unlabeledScam.dateMs = QDateTime::currentMSecsSinceEpoch() - 1000;
            unlabeledScam.remoteMailboxIds = {"mb_inbox"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {unlabeledScam}, true));

            shield.scanRecentUnassessed(20);
            QTRY_COMPARE_WITH_TIMEOUT(aiServer.requests.size(), 2, 3000);
            QTRY_VERIFY_WITH_TIMEOUT(
                mockProv->mutations.contains(QPair<QString, QString>{"add_label", "mb_scam_check"}), 2000);

            // 4. Message with existing userVerdict == "safe" must never be re-flagged or re-labeled
            MessageRecord userSafeMsg = unlabeledScam;
            userSafeMsg.remoteId = "m_user_safe";
            userSafeMsg.remoteThreadId = "th_user_safe";
            userSafeMsg.dateMs = QDateTime::currentMSecsSinceEpoch() - 500;
            userSafeMsg.remoteMailboxIds = {"mb_inbox"};
            QVERIFY(db.upsertMessagesBatch(acc.id, {userSafeMsg}, true));

            ScamAssessmentRecord safeRec;
            safeRec.messageId = "acc_dup::m::m_user_safe";
            safeRec.threadId = "acc_dup::t::th_user_safe";
            safeRec.accountId = acc.id;
            safeRec.riskLevel = QStringLiteral("safe");
            safeRec.score = 0;
            safeRec.userVerdict = QStringLiteral("safe");
            safeRec.checkedAt = QDateTime::currentMSecsSinceEpoch();
            QVERIFY(db.upsertScamAssessment(safeRec));

            const int mutCountBefore = mockProv->mutations.size();
            const int aiCountBefore = aiServer.requests.size();
            const ScamAssessmentRecord localSafe = shield.analyzeMessageLocal(db.message("acc_dup::m::m_user_safe"));
            QCOMPARE(localSafe.effectiveRiskLevel(), QString("safe"));
            QVERIFY(!localSafe.isFlagged());

            bool safeCheckDone = false;
            ScamAssessmentRecord safeCheckRec;
            shield.checkMessage("acc_dup::m::m_user_safe", false, [&](const ScamAssessmentRecord &r, const QString &err) {
                QVERIFY2(err.isEmpty(), qPrintable(err));
                safeCheckRec = r;
                safeCheckDone = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(safeCheckDone, 2000);
            QCOMPARE(safeCheckRec.effectiveRiskLevel(), QString("safe"));
            QCOMPARE(safeCheckRec.userVerdict, QString("safe"));
            QCOMPARE(mockProv->mutations.size(), mutCountBefore);
            QCOMPARE(aiServer.requests.size(), aiCountBefore);
        }

        // --- Part B: Multi-Machine Syncable State Export & Merge Boundary ---
        {
            DbStore dbA(dir.filePath("machine_a.db"));
            DbStore dbB(dir.filePath("machine_b.db"));
            QVERIFY(dbA.open());
            QVERIFY(dbB.open());

            auto seedAccountAndInbox = [](DbStore &db) {
                AccountRecord acc;
                acc.id = "acc_sync";
                acc.provider = "fastmail_jmap";
                acc.email = "rob@example.me";
                QVERIFY(db.upsertAccount(acc));
                MailboxRecord inb{"acc_sync::mb::in", acc.id, "in", "Inbox", "Inbox", {}, "inbox", {}, 0, 0, 0, 0};
                QVERIFY(db.upsertMailboxes(acc.id, {inb}));
            };
            seedAccountAndInbox(dbA);
            seedAccountAndInbox(dbB);

            auto makeMsg = [](const QString &rid, const QString &rtid) {
                MessageRecord m;
                m.accountId = "acc_sync";
                m.remoteId = rid;
                m.remoteThreadId = rtid;
                m.fromName = "Sender";
                m.fromEmail = "sender@example.org";
                m.to = {{"Rob", "rob@example.me"}};
                m.subject = "Subject " + rid;
                m.bodyText = "Body " + rid;
                m.dateMs = 1700000000000LL;
                m.remoteMailboxIds = {"in"};
                return m;
            };

            const MessageRecord shared1 = makeMsg("m_shared_1", "th_1");
            const MessageRecord shared2 = makeMsg("m_shared_2", "th_2");
            const MessageRecord onlyOnA = makeMsg("m_only_on_a", "th_3");
            const MessageRecord autoOnly = makeMsg("m_auto_only", "th_4");

            QVERIFY(dbA.upsertMessagesBatch("acc_sync", {shared1, shared2, onlyOnA, autoOnly}, true));
            // Machine B does NOT have m_only_on_a yet (tests FK safety during merge)
            QVERIFY(dbB.upsertMessagesBatch("acc_sync", {shared1, shared2}, true));

            // Populate Machine A syncable state + secrets
            QVERIFY(dbA.trustScamSender("Alice@Trusted.Example"));
            QVERIFY(dbA.trustScamSender("bob@trusted.example"));
            QVERIFY(dbA.allowRemoteImages("sender", "News@Trusted.Example"));
            QVERIFY(dbA.allowRemoteImages("thread", "acc_sync::t::th_1"));

            // Whitelisted non-secret preferences
            QVERIFY(dbA.setSetting("theme_mode", "dark"));
            QVERIFY(dbA.setSetting("remote_images_default", "allow"));
            QVERIFY(dbA.setSetting("notifications_enabled", "0"));
            QVERIFY(dbA.setSetting("keep_in_tray", "0"));
            QVERIFY(dbA.setSetting("event_reminders_enabled", "1"));
            QVERIFY(dbA.setSetting("calendar_dedupe_events", "1"));
            QVERIFY(dbA.setSetting("scam_shield_enabled", "1"));
            QVERIFY(dbA.setSetting("scam_shield_auto_label", "1"));
            QVERIFY(dbA.setSetting("scam_shield_label_name", "Phish Watch"));
            QVERIFY(dbA.setSetting("scam_shield_notifications", "0"));
            QVERIFY(dbA.setSetting("scam_shield_ai_provider", "openrouter"));
            QVERIFY(dbA.setSetting("scam_shield_ai_model", "google/gemini-2.5-flash"));
            QVERIFY(dbA.setSetting("mcp_allow_send", "0"));
            QVERIFY(dbA.setSetting("mcp_allow_permanent_delete", "0"));

            // Secret / non-whitelisted settings that MUST NEVER be exported
            QVERIFY(dbA.setSetting("mcp_http_token", "super-secret-mcp-token-999"));
            QVERIFY(dbA.setSetting("scam_shield_api_key_gemini", "AIza-SECRET-GEMINI-KEY"));
            QVERIFY(dbA.setSetting("scam_shield_api_key_openai", "sk-SECRET-OPENAI-KEY"));
            QVERIFY(dbA.setSetting("scam_shield_api_key_openrouter", "sk-or-SECRET-OR-KEY"));
            QVERIFY(dbA.setSetting("unlisted_private_setting", "should-not-sync"));

            // User verdicts on Machine A
            ScamAssessmentRecord vShared1;
            vShared1.messageId = "acc_sync::m::m_shared_1";
            vShared1.threadId = "acc_sync::t::th_1";
            vShared1.accountId = "acc_sync";
            vShared1.riskLevel = "safe";
            vShared1.score = 0;
            vShared1.userVerdict = "safe";
            vShared1.checkedAt = 5000;
            QVERIFY(dbA.upsertScamAssessment(vShared1));

            ScamAssessmentRecord vShared2;
            vShared2.messageId = "acc_sync::m::m_shared_2";
            vShared2.threadId = "acc_sync::t::th_2";
            vShared2.accountId = "acc_sync";
            vShared2.riskLevel = "likely_scam";
            vShared2.score = 92;
            vShared2.userVerdict = "scam";
            vShared2.checkedAt = 4000;
            QVERIFY(dbA.upsertScamAssessment(vShared2));

            ScamAssessmentRecord vOnlyA;
            vOnlyA.messageId = "acc_sync::m::m_only_on_a";
            vOnlyA.threadId = "acc_sync::t::th_3";
            vOnlyA.accountId = "acc_sync";
            vOnlyA.riskLevel = "safe";
            vOnlyA.score = 0;
            vOnlyA.userVerdict = "safe";
            vOnlyA.checkedAt = 6000;
            QVERIFY(dbA.upsertScamAssessment(vOnlyA));

            // Automatic assessment with NO user_verdict should NOT be exported in scam_user_verdicts
            ScamAssessmentRecord vAutoOnly;
            vAutoOnly.messageId = "acc_sync::m::m_auto_only";
            vAutoOnly.threadId = "acc_sync::t::th_4";
            vAutoOnly.accountId = "acc_sync";
            vAutoOnly.riskLevel = "suspicious";
            vAutoOnly.score = 40;
            vAutoOnly.checkedAt = 7000;
            QVERIFY(dbA.upsertScamAssessment(vAutoOnly));

            const QJsonObject snap = dbA.exportSyncableState(0);
            QCOMPARE(snap.value("schema_version").toInt(), 1);
            QVERIFY(snap.value("exported_at").toInteger() > 0);
            QCOMPARE(snap.value("scam_trusted_senders").toArray().size(), 2);
            QCOMPARE(snap.value("remote_image_allowlist").toArray().size(), 2);
            QCOMPARE(snap.value("scam_user_verdicts").toArray().size(), 3);

            // Verify ZERO secrets or non-whitelisted keys appear anywhere in the exported snapshot
            const QByteArray snapJson = QJsonDocument(snap).toJson(QJsonDocument::Compact);
            QVERIFY(!snapJson.contains("mcp_http_token"));
            QVERIFY(!snapJson.contains("super-secret-mcp-token-999"));
            QVERIFY(!snapJson.contains("scam_shield_api_key"));
            QVERIFY(!snapJson.contains("AIza-SECRET-GEMINI-KEY"));
            QVERIFY(!snapJson.contains("sk-SECRET-OPENAI-KEY"));
            QVERIFY(!snapJson.contains("sk-or-SECRET-OR-KEY"));
            QVERIFY(!snapJson.contains("unlisted_private_setting"));

            const QJsonObject exportedPrefs = snap.value("preferences").toObject();
            QCOMPARE(exportedPrefs.size(), 14);
            QCOMPARE(exportedPrefs.value("theme_mode").toString(), QString("dark"));
            QCOMPARE(exportedPrefs.value("scam_shield_label_name").toString(), QString("Phish Watch"));
            QCOMPARE(exportedPrefs.value("scam_shield_ai_provider").toString(), QString("openrouter"));

            // Verify sinceMs delta filtering
            const QJsonObject deltaSnap = dbA.exportSyncableState(5500);
            QCOMPARE(deltaSnap.value("scam_user_verdicts").toArray().size(), 1);
            QCOMPARE(deltaSnap.value("scam_user_verdicts").toArray().first().toObject().value("message_id").toString(),
                     QString("acc_sync::m::m_only_on_a"));
            const QJsonObject futureSnap = dbA.exportSyncableState(QDateTime::currentMSecsSinceEpoch() + 60000);
            QVERIFY(futureSnap.value("scam_trusted_senders").toArray().isEmpty());
            QVERIFY(futureSnap.value("remote_image_allowlist").toArray().isEmpty());
            QVERIFY(futureSnap.value("scam_user_verdicts").toArray().isEmpty());

            // Pre-populate Machine B with:
            // - an older local assessment on m_shared_1 (checkedAt=2000 < incoming 5000 -> incoming wins)
            // - a newer local verdict on m_shared_2 (checkedAt=9000 > incoming 4000 -> local wins)
            ScamAssessmentRecord bOldShared1;
            bOldShared1.messageId = "acc_sync::m::m_shared_1";
            bOldShared1.threadId = "acc_sync::t::th_1";
            bOldShared1.accountId = "acc_sync";
            bOldShared1.riskLevel = "likely_scam";
            bOldShared1.score = 85;
            bOldShared1.checkedAt = 2000;
            QVERIFY(dbB.upsertScamAssessment(bOldShared1));

            ScamAssessmentRecord bNewShared2;
            bNewShared2.messageId = "acc_sync::m::m_shared_2";
            bNewShared2.threadId = "acc_sync::t::th_2";
            bNewShared2.accountId = "acc_sync";
            bNewShared2.riskLevel = "safe";
            bNewShared2.score = 0;
            bNewShared2.userVerdict = "safe";
            bNewShared2.checkedAt = 9000;
            QVERIFY(dbB.upsertScamAssessment(bNewShared2));

            // Attempt secret injection via tampered snapshot preferences
            QJsonObject tamperedSnap = snap;
            QJsonObject tamperedPrefs = tamperedSnap.value("preferences").toObject();
            tamperedPrefs.insert("mcp_http_token", "injected-evil-token");
            tamperedPrefs.insert("scam_shield_api_key_gemini", "injected-evil-key");
            tamperedSnap.insert("preferences", tamperedPrefs);

            // Merge twice to verify idempotency and FK safety
            QVERIFY(dbB.mergeSyncableState(tamperedSnap));
            QVERIFY(dbB.mergeSyncableState(tamperedSnap));

            // Verify merged trusted senders & remote image allowlist
            QVERIFY(dbB.isScamSenderTrusted("alice@trusted.example"));
            QVERIFY(dbB.isScamSenderTrusted("bob@trusted.example"));
            QVERIFY(dbB.allowedRemoteImages("sender").contains("news@trusted.example"));
            QVERIFY(dbB.allowedRemoteImages("thread").contains("acc_sync::t::th_1"));

            // Verify whitelisted preferences applied and injected secrets rejected
            QCOMPARE(dbB.setting("theme_mode"), QString("dark"));
            QCOMPARE(dbB.setting("remote_images_default"), QString("allow"));
            QCOMPARE(dbB.setting("scam_shield_label_name"), QString("Phish Watch"));
            QCOMPARE(dbB.setting("scam_shield_ai_provider"), QString("openrouter"));
            QCOMPARE(dbB.setting("mcp_allow_send"), QString("0"));
            QVERIFY(dbB.setting("mcp_http_token").isEmpty());
            QVERIFY(dbB.setting("scam_shield_api_key_gemini").isEmpty());

            // Verify FK-safe skip for message not yet on Machine B
            QVERIFY(dbB.scamAssessment("acc_sync::m::m_only_on_a").messageId.isEmpty());

            // Verify timestamp conflict resolution on verdicts
            const ScamAssessmentRecord bRes1 = dbB.scamAssessment("acc_sync::m::m_shared_1");
            QCOMPARE(bRes1.userVerdict, QString("safe"));
            QCOMPARE(bRes1.effectiveRiskLevel(), QString("safe"));
            QCOMPARE(bRes1.checkedAt, qint64(5000));

            const ScamAssessmentRecord bRes2 = dbB.scamAssessment("acc_sync::m::m_shared_2");
            QCOMPARE(bRes2.userVerdict, QString("safe"));
            QCOMPARE(bRes2.checkedAt, qint64(9000));

            // Now send an even newer verdict for m_shared_2 (checked_at=12000 > 9000) -> updates cleanly
            QJsonObject newerSnap;
            newerSnap.insert("schema_version", 1);
            newerSnap.insert("scam_user_verdicts", QJsonArray{QJsonObject{
                {"message_id", "acc_sync::m::m_shared_2"},
                {"thread_id", "acc_sync::t::th_2"},
                {"account_id", "acc_sync"},
                {"user_verdict", "scam"},
                {"checked_at", 12000}}});
            QVERIFY(dbB.mergeSyncableState(newerSnap));
            const ScamAssessmentRecord bRes2Updated = dbB.scamAssessment("acc_sync::m::m_shared_2");
            QCOMPARE(bRes2Updated.userVerdict, QString("scam"));
            QCOMPARE(bRes2Updated.effectiveRiskLevel(), QString("likely_scam"));
            QCOMPARE(bRes2Updated.checkedAt, qint64(12000));

            // Unsupported future schema_version must be rejected
            QJsonObject badVer;
            badVer.insert("schema_version", 99);
            QVERIFY(!dbB.mergeSyncableState(badVer));
        }
    }

    void otpDetectionAndFalsePositives() {
        // USPS MFA passcode layout (matches real-world email)
        const QString uspsBody =
            "Your Multifactor Authentication (MFA) Temporary Passcode\n\n"
            "Your one-time passcode:\n"
            "508816\n\n"
            "For security reasons, this code will expire in 10 minutes.\n"
            "Copyright 2026 USPS. All Rights Reserved.";
        QCOMPARE(OtpDetector::extractCode("USPS.com Multifactor Authentication", uspsBody),
                 QString("508816"));

        // HTML-only email
        const QString htmlOnly =
            "<html><body><h2>Sign-in verification</h2>"
            "<p>Use verification code <strong>739204</strong> to continue.</p>"
            "<p style=\"color:#123456\">Valid for 15 minutes.</p></body></html>";
        QCOMPARE(OtpDetector::extractCode("Your verification code", {}, htmlOnly),
                 QString("739204"));

        // Google G-prefixed and spaced/hyphenated codes
        QCOMPARE(OtpDetector::extractCode("Google Verification", "G-482913 is your Google verification code."),
                 QString("482913"));
        QCOMPARE(OtpDetector::extractCode("Login code", "Enter 482-913 to verify your account."),
                 QString("482913"));
        QCOMPARE(OtpDetector::extractCode("Security code", "Your OTP is 482 913."),
                 QString("482913"));

        // Uppercase alphanumeric 2FA code
        QCOMPARE(OtpDetector::extractCode("Steam Guard", "Your 2FA code is A9F3K2."),
                 QString("A9F3K2"));

        // False positives must return empty
        QCOMPARE(OtpDetector::extractCode("Weekend flight itinerary",
                                          "Booking reference K9X4LM is confirmed for Friday morning."),
                 QString());
        QCOMPARE(OtpDetector::extractCode("November build runners invoice #INV-8841",
                                          "Total due: $18.40 (Auto-paid)."),
                 QString());
        QCOMPARE(OtpDetector::extractCode("Spring Sale!",
                                          "Use promo code 508816 for 20% off your next order."),
                 QString());
        QCOMPARE(OtpDetector::extractCode("Shipping update",
                                          "Your ZIP code 94107 is eligible for same-day delivery."),
                 QString());
        QCOMPARE(OtpDetector::extractCode("CI summary",
                                          "Claude Code build 482913 passed all checks."),
                 QString());
        QCOMPARE(OtpDetector::extractCode("Support callback",
                                          "Call our verification desk at 800-555-1234."),
                 QString());

        // Drafts should not trigger OTP extraction
        MessageRecord draft;
        draft.isDraft = true;
        draft.subject = "Verification code";
        draft.bodyText = "Your verification code is 654321.";
        QCOMPARE(OtpDetector::extractCode(draft), QString());
    }

    void otpNotificationActionsAndReaderBar() {
        // 1. Verify notification payloads for non-Omarchy vs Omarchy notification servers
        const OtpNotificationPayload stdPayload = DesktopIntegration::buildOtpNotification(
            "USPostalService@usps.com", "USPS.com Multifactor Authentication", "508816", false);
        QCOMPARE(stdPayload.summary, QString("USPostalService@usps.com"));
        QVERIFY(stdPayload.body.contains("508816"));
        QVERIFY(stdPayload.body.contains("USPS.com Multifactor Authentication"));
        QVERIFY(stdPayload.actions.contains("default"));
        QVERIFY(stdPayload.actions.contains("copy_code"));
        QVERIFY(stdPayload.actions.contains("copy_and_delete"));

        const OtpNotificationPayload omarchyPayload = DesktopIntegration::buildOtpNotification(
            "USPostalService@usps.com", "USPS.com Multifactor Authentication", "508816", true);
        QVERIFY(omarchyPayload.body.contains("One-time code: 508816"));
        QVERIFY(omarchyPayload.actions.contains("default"));
        QVERIFY(!omarchyPayload.actions.contains("copy_code"));
        QVERIFY(omarchyPayload.actions.contains("copy_and_delete"));

        // 2. End-to-end notification router + Backend + QML ReaderPane bar
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        DbStore db(dir.path() + "/otp_test.db");
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        AccountRecord acc;
        acc.id = "acc_otp";
        acc.provider = "fastmail_jmap";
        acc.displayName = "OTP Tester";
        acc.email = "otp@example.com";
        db.upsertAccount(acc);
        db.upsertMailboxes(acc.id, {
            {"acc_otp::mb::inbox", acc.id, "mb_inbox", "Inbox", "Inbox", {}, "inbox", {}, 0, 2, 2, 0},
            {"acc_otp::mb::trash", acc.id, "mb_trash", "Trash", "Trash", {}, "trash", {}, 1, 0, 0, 0},
        }, true);

        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        MessageRecord otpMsg;
        otpMsg.accountId = acc.id;
        otpMsg.remoteId = "m_usps";
        otpMsg.remoteThreadId = "t_usps";
        otpMsg.threadId = "acc_otp::t::t_usps";
        otpMsg.fromName = "USPostalService@usps.com";
        otpMsg.fromEmail = "USPostalService@usps.com";
        otpMsg.subject = "USPS.com Multifactor Authentication";
        otpMsg.bodyText = "Your one-time passcode:\n508816\nThis code will expire in 10 minutes.";
        otpMsg.snippet = "Your one-time passcode: 508816";
        otpMsg.dateMs = now;
        otpMsg.isRead = false;
        otpMsg.remoteMailboxIds = {"mb_inbox"};

        MessageRecord otpMsg2 = otpMsg;
        otpMsg2.remoteId = "m_xfinity";
        otpMsg2.remoteThreadId = "t_xfinity";
        otpMsg2.threadId = "acc_otp::t::t_xfinity";
        otpMsg2.fromName = "Xfinity";
        otpMsg2.fromEmail = "alerts@xfinity.com";
        otpMsg2.subject = "We received your phone number transfer request.";
        otpMsg2.bodyText = "We're sending you a verification code: 914270";
        otpMsg2.snippet = "We're sending you a verification code: 914270";
        otpMsg2.dateMs = now - 60000;

        MessageRecord normalMsg;
        normalMsg.accountId = acc.id;
        normalMsg.remoteId = "m_normal";
        normalMsg.remoteThreadId = "t_normal";
        normalMsg.threadId = "acc_otp::t::t_normal";
        normalMsg.fromName = "Newsletter";
        normalMsg.fromEmail = "news@example.com";
        normalMsg.subject = "Weekly digest";
        normalMsg.bodyText = "Here are the top stories from this week.";
        normalMsg.snippet = "Here are the top stories";
        normalMsg.dateMs = now - 120000;
        normalMsg.isRead = false;
        normalMsg.remoteMailboxIds = {"mb_inbox"};

        QVERIFY(db.upsertMessagesBatch(acc.id, {otpMsg, otpMsg2, normalMsg}, true));

        Theme theme;
        Translator translator;
        Backend backend(&theme, &db, &secrets, nullptr, false, false);
        QSignalSpy showSpy(&backend, &Backend::showWindowRequested);

        auto *router = DesktopIntegration::notificationRouter();
        router->clearForTest();

        // Notification "copy_code": copies code, does NOT trash, does NOT steal focus
        router->trackNotification(101, "508816", "acc_otp::t::t_usps");
        router->handleAction(101, "copy_code");
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("508816"));
        QCOMPARE(showSpy.count(), 0);
        {
            const ThreadRecord t = db.thread("acc_otp::t::t_usps");
            bool inTrash = false;
            for (const auto &lb : t.labels)
                if (lb.role == "trash")
                    inTrash = true;
            QVERIFY(!inTrash);
        }

        // Notification "copy_and_delete": copies code AND moves thread to Trash without stealing focus
        router->trackNotification(102, "914270", "acc_otp::t::t_xfinity");
        router->handleAction(102, "copy_and_delete");
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("914270"));
        QCOMPARE(showSpy.count(), 0);
        {
            const ThreadRecord t = db.thread("acc_otp::t::t_xfinity");
            bool inTrash = false;
            for (const auto &lb : t.labels)
                if (lb.role == "trash")
                    inTrash = true;
            QVERIFY(inTrash);
            const auto ops = db.pendingOutboxOps(acc.id);
            QVERIFY(!ops.isEmpty());
            QCOMPARE(ops.last().opType, QString("trash"));
        }

        // Notification "default" click: selects thread and raises window
        router->trackNotification(103, "508816", "acc_otp::t::t_usps");
        router->handleAction(103, "default");
        QCOMPARE(backend.selectedThreadId(), QString("acc_otp::t::t_usps"));
        QCOMPARE(showSpy.count(), 1);
        router->clearForTest();

        // 3. Verify ReaderPane QML OTP bar visibility and buttons
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        QObject *root = engine.rootObjects().first();
        QQuickItem *otpBar = root->findChild<QQuickItem *>("otpCodeBar");
        QVERIFY(otpBar);
        QObject *otpVal = root->findChild<QObject *>("otpCodeValueLabel");
        QVERIFY(otpVal);
        QVERIFY(root->findChild<QObject *>("copyOtpBtn") != nullptr);
        QVERIFY(root->findChild<QObject *>("copyAndDeleteOtpBtn") != nullptr);

        backend.selectThread("acc_otp::t::t_normal");
        QCOMPARE(backend.selectedThreadOtpCode(), QString());
        QVERIFY(!otpBar->property("visible").toBool());

        backend.selectThread("acc_otp::t::t_usps");
        QCOMPARE(backend.selectedThreadOtpCode(), QString("508816"));
        QVERIFY(otpBar->property("visible").toBool());
        QCOMPARE(otpVal->property("text").toString(), QString("508816"));

        QGuiApplication::clipboard()->setText("cleared");
        backend.copySelectedOtpCode();
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("508816"));
        QCOMPARE(backend.selectedThreadId(), QString("acc_otp::t::t_usps"));

        QGuiApplication::clipboard()->setText("cleared2");
        backend.copyAndDeleteSelectedOtp();
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("508816"));
        {
            const ThreadRecord t = db.thread("acc_otp::t::t_usps");
            bool inTrash = false;
            for (const auto &lb : t.labels)
                if (lb.role == "trash")
                    inTrash = true;
            QVERIFY(inTrash);
        }
    }

    void fastScrollingAndPositionIndicators() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        DbStore db(dir.filePath("scroll_indicators.db"));
        QVERIFY(db.open());
        DemoSeed::seed(&db);

        const QString accId = db.accounts().first().id;
        const MailboxRecord inboxMb = db.mailboxByRole(accId, "inbox");
        QVERIFY(!inboxMb.id.isEmpty());

        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        QVector<MessageRecord> msgs;
        for (int i = 0; i < 30; ++i) {
            MessageRecord m;
            m.id = QString("%1::m::scroll_item_%2").arg(accId).arg(i);
            m.accountId = accId;
            m.remoteId = QString("scroll_item_%1").arg(i);
            m.threadId = QString("%1::t::scroll_item_%2").arg(accId).arg(i);
            m.remoteThreadId = QString("scroll_item_%1").arg(i);
            m.subject = QString("Scrollable Subject Line #%1").arg(i + 1);
            m.fromName = QString("Sender %1").arg(i + 1);
            m.fromEmail = QString("sender%1@example.com").arg(i + 1);
            m.to = {EmailAddress{"Maya", "maya@example.com"}};
            m.dateMs = nowMs - (i + 1) * 60000;
            m.snippet = QString("Preview snippet for scrollable conversation %1.").arg(i + 1);
            m.bodyText = QString("Body text for message %1.").arg(i + 1);
            m.isRead = (i % 2 == 0);
            m.remoteMailboxIds = {inboxMb.remoteId};
            msgs.append(m);
        }

        // Also seed a long 2-message thread for ReaderPane tests
        QString longBody;
        for (int i = 0; i < 70; ++i)
            longBody += QString("Paragraph %1: Long email body text for testing fast wheel scroll and scroll position indicators.\n\n").arg(i + 1);
        const QString longThreadId = accId + "::t::long_reader_thread";
        MessageRecord rm1 = msgs.first();
        rm1.id = accId + "::m::long_reader_m1";
        rm1.remoteId = "long_reader_m1";
        rm1.threadId = longThreadId;
        rm1.remoteThreadId = "long_reader_thread";
        rm1.subject = "Very Long Scrollable Email";
        rm1.dateMs = nowMs - 2000;
        rm1.bodyText = longBody;
        MessageRecord rm2 = rm1;
        rm2.id = accId + "::m::long_reader_m2";
        rm2.remoteId = "long_reader_m2";
        rm2.dateMs = nowMs - 1000;
        msgs.append(rm1);
        msgs.append(rm2);
        QVERIFY(db.upsertMessagesBatch(accId, msgs, true));

        Theme theme(dir.filePath("missing_theme"));
        InMemorySecretStore secrets;
        Backend backend(&theme, &db, &secrets, nullptr, true, false);

        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        Translator translator;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        window->resize(1200, 640);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));

        std::function<QQuickItem *(QQuickItem *, const QString &)> findQuickItem =
            [&](QQuickItem *parent, const QString &objName) -> QQuickItem * {
            if (!parent)
                return nullptr;
            if (parent->objectName() == objName)
                return parent;
            for (QQuickItem *child : parent->childItems()) {
                if (auto *found = findQuickItem(child, objName))
                    return found;
            }
            return nullptr;
        };

        // 1. ThreadListPane: scrollbar, fades, position bar, fast wheel scroll, top/bottom jumps
        QQuickItem *threadList = findQuickItem(window->contentItem(), "threadList");
        QQuickItem *threadPosBar = findQuickItem(window->contentItem(), "threadScrollPositionBar");
        QQuickItem *threadFades = findQuickItem(window->contentItem(), "threadScrollFades");
        QObject *threadScrollBar = window->findChild<QObject *>("threadScrollBar");
        QObject *threadPosLabel = window->findChild<QObject *>("threadScrollPosLabel");
        QObject *threadRangeLabel = window->findChild<QObject *>("threadScrollRangeLabel");
        QVERIFY(threadList && threadPosBar && threadFades && threadScrollBar && threadPosLabel && threadRangeLabel);

        QTRY_VERIFY(threadFades->property("scrollable").toBool());
        QTRY_VERIFY(threadPosBar->isVisible());
        QTRY_VERIFY(threadScrollBar->property("overflows").toBool());
        QTRY_COMPARE(threadFades->property("atTop").toBool(), true);
        QTRY_COMPARE(threadFades->property("atBottom").toBool(), false);
        QCOMPARE(threadPosLabel->property("text").toString(), QString("Top"));
        QVERIFY(threadRangeLabel->property("text").toString().contains("/"));

        // Single discrete wheel notch over threadList should advance rapidly (~180px)
        const qreal startThreadY = threadList->property("contentY").toReal();
        const QPointF listCenter = threadList->mapToScene(QPointF(threadList->width() * 0.5, threadList->height() * 0.5));
        QWheelEvent listWheelDown(listCenter, window->mapToGlobal(listCenter), QPoint(), QPoint(0, -120),
                                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(window, &listWheelDown);
        QTRY_VERIFY2(threadList->property("contentY").toReal() - startThreadY >= 150.0,
                     qPrintable(QString("Expected fast wheel step >= 150px, got %1")
                                    .arg(threadList->property("contentY").toReal() - startThreadY)));
        QTRY_COMPARE(threadFades->property("atTop").toBool(), false);
        QVERIFY(threadPosLabel->property("text").toString().contains("%"));

        // Jump to bottom and back to top via ScrollPositionBar actions
        QVERIFY(QMetaObject::invokeMethod(threadPosBar, "jumpBottom"));
        QTRY_COMPARE(threadFades->property("atBottom").toBool(), true);
        QTRY_COMPARE(threadPosLabel->property("text").toString(), QString("Bottom"));

        QVERIFY(QMetaObject::invokeMethod(threadPosBar, "jumpTop"));
        QTRY_COMPARE(threadFades->property("atTop").toBool(), true);
        QTRY_COMPARE(threadPosLabel->property("text").toString(), QString("Top"));

        // 2. ReaderPane: fast wheel scroll, reading progress bar, position bar, Home/End shortcuts
        backend.selectThread(longThreadId);
        QTRY_COMPARE(backend.selectedThreadId(), longThreadId);

        QQuickItem *msgList = findQuickItem(window->contentItem(), "threadMessagesList");
        QQuickItem *readerFades = findQuickItem(window->contentItem(), "readerScrollFades");
        QQuickItem *readerPosBar = findQuickItem(window->contentItem(), "readerScrollPositionBar");
        QQuickItem *readerProgressBar = findQuickItem(window->contentItem(), "readerProgressBar");
        QObject *readerPosLabel = window->findChild<QObject *>("readerScrollPosLabel");
        QVERIFY(msgList && readerFades && readerPosBar && readerProgressBar && readerPosLabel);

        QTRY_VERIFY(readerFades->property("scrollable").toBool());
        QTRY_VERIFY(readerPosBar->isVisible());
        QTRY_VERIFY(readerProgressBar->isVisible());
        QCOMPARE(readerPosLabel->property("text").toString(), QString("Top"));

        // Single discrete wheel notch over ReaderPane should advance rapidly (~180px)
        const QPointF readerCenter = msgList->mapToScene(QPointF(msgList->width() * 0.5, msgList->height() * 0.5));
        QWheelEvent readerWheelDown(readerCenter, window->mapToGlobal(readerCenter), QPoint(), QPoint(0, -120),
                                    Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(window, &readerWheelDown);
        QTRY_VERIFY2(msgList->property("contentY").toReal() >= 150.0,
                     qPrintable(QString("Expected fast reader wheel step >= 150px, got %1")
                                    .arg(msgList->property("contentY").toReal())));
        QTRY_COMPARE(readerFades->property("atTop").toBool(), false);
        QVERIFY(readerFades->property("progress").toReal() > 0.0);

        // End / Home shortcuts jump straight to bottom and top
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QTest::keyClick(window, Qt::Key_End);
        QTRY_COMPARE(readerFades->property("atBottom").toBool(), true);
        QTRY_COMPARE(readerPosLabel->property("text").toString(), QString("Bottom"));

        QTest::keyClick(window, Qt::Key_Home);
        QTRY_COMPARE(readerFades->property("atTop").toBool(), true);
        QTRY_COMPARE(readerPosLabel->property("text").toString(), QString("Top"));

        QCoreApplication::processEvents();
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void settingsDialogMailienProAndScamShieldCloudQml() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(dir.filePath("settings_cloud_qml.db"));
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        AccountRecord acc;
        acc.id = "acc_qml";
        acc.provider = "fastmail_jmap";
        acc.email = "qml@example.me";
        QVERIFY(db.upsertAccount(acc));

        Backend backend(&theme, &db, &secrets, nullptr, false, false);
        backend.scamShield()->saveApiKey("gem-local-byok-key", "gemini");
        backend.setScamShieldAiProvider("gemini");

        Translator translator;
        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        QObject *win = engine.rootObjects().constFirst();
        QObject *dlg = win->findChild<QObject *>("settingsDialog");
        QVERIFY(dlg);

        // Open Settings -> Scam Shield tab (index 5) first so Popup opens and lays out its content
        backend.setSettingsTab(5);
        backend.setSettingsOpen(true);
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 2000);
        QCoreApplication::processEvents();

        // Verify all 7 tabs exist in header tab strip including "Scam Shield" (5) and "Mailien Pro" (6)
        for (int i = 0; i < 7; ++i) {
            QObject *tabBtn = findQmlObject(dlg, QStringLiteral("settingsTabBtn_%1").arg(i));
            QVERIFY2(tabBtn != nullptr, qPrintable(QStringLiteral("Missing settingsTabBtn_%1").arg(i)));
        }
        QCOMPARE(dlg->property("width").toDouble() <= 880.0, true);
        QCOMPARE(findQmlObject(dlg, QStringLiteral("settingsTabBtn_6"))->property("text").toString(),
                 QString("Mailien Pro"));

        QObject *cloudProviderBtn = findQmlObject(dlg, QStringLiteral("scamProviderBtn_mailien_cloud"));
        QVERIFY(cloudProviderBtn);
        QCOMPARE(cloudProviderBtn->property("text").toString(), QString("Mailien Cloud (Pro)"));

        auto *apiKeyRow = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("scamApiKeyRow")));
        auto *baseUrlRow = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("scamBaseUrlRow")));
        auto *cloudStatusRow = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("scamCloudStatusRow")));
        auto *openProBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("openMailienProFromScamBtn")));
        QVERIFY(apiKeyRow && baseUrlRow && cloudStatusRow && openProBtn);

        // Gemini selected: BYOK API Key row visible, cloud status row hidden
        QVERIFY(apiKeyRow->isVisible());
        QVERIFY(!baseUrlRow->isVisible());
        QVERIFY(!cloudStatusRow->isVisible());

        // Custom selected: Base URL + API Key rows visible
        backend.setScamShieldAiProvider("custom");
        QCoreApplication::processEvents();
        QVERIFY(baseUrlRow->isVisible());
        QVERIFY(apiKeyRow->isVisible());

        // Mailien Cloud selected: NO BYOK key required, Base URL & API Key hidden, Cloud status & button shown
        backend.setScamShieldAiProvider("mailien_cloud");
        QCoreApplication::processEvents();
        QCOMPARE(backend.scamShieldAiProvider(), QString("mailien_cloud"));
        QVERIFY(!backend.scamShieldHasApiKey());
        QVERIFY(!baseUrlRow->isVisible());
        QVERIFY(!apiKeyRow->isVisible());
        QVERIFY(cloudStatusRow->isVisible());
        QVERIFY(openProBtn->isVisible());

        // Switching to Tab 6 (Mailien Pro) shows signed-out panel cleanly
        backend.setSettingsTab(6);
        QCoreApplication::processEvents();
        auto *mailienProTab = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("mailienProTab")));
        auto *signedOutPanel = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSignedOutPanel")));
        auto *signedInPanel = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSignedInPanel")));
        QVERIFY(mailienProTab && signedOutPanel && signedInPanel);
        QVERIFY(signedOutPanel->isVisible());
        QVERIFY(!signedInPanel->isVisible());
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
    }

    void backendMailienCloudAuthBillingSyncAndSignOutPreservesLocal() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme themeA(dir.path() + "/themeA");
        Theme themeB(dir.path() + "/themeB");
        QVERIFY(QDir().mkpath(dir.path() + "/themeA"));
        QVERIFY(QDir().mkpath(dir.path() + "/themeB"));
        DbStore dbA(dir.filePath("backend_cloud_a.db"));
        DbStore dbB(dir.filePath("backend_cloud_b.db"));
        QVERIFY(dbA.open());
        QVERIFY(dbB.open());
        InMemorySecretStore secretsA, secretsB;

        // Seed Machine A with a local mail account + scam message + BYOK key + MCP enabled
        AccountRecord localAcc;
        localAcc.id = "acc_local";
        localAcc.provider = "fastmail_jmap";
        localAcc.email = "rob@example.me";
        QVERIFY(dbA.upsertAccount(localAcc));
        QVERIFY(dbA.upsertMailboxes(localAcc.id, {
            {"acc_local::mb::inbox", localAcc.id, "mb_in", "Inbox", "Inbox", {}, "inbox", {}, 0, 1, 1, 0},
        }));

        MessageRecord scamMsg;
        scamMsg.accountId = localAcc.id;
        scamMsg.remoteId = "m_scam";
        scamMsg.remoteThreadId = "th_scam";
        scamMsg.fromName = "CEO";
        scamMsg.fromEmail = "ceo.urgent.gmail@gmail.com";
        scamMsg.authResults = "mx.fastmail.com; dmarc=fail spf=fail";
        scamMsg.to = {{"Rob", "rob@example.me"}};
        scamMsg.subject = "Urgent wire / Apple gift card";
        scamMsg.bodyText = "Are you free right now? Need $500 Apple gift card codes, keep confidential.";
        scamMsg.dateMs = QDateTime::currentMSecsSinceEpoch();
        scamMsg.remoteMailboxIds = {"mb_in"};
        QVERIFY(dbA.upsertMessagesBatch(localAcc.id, {scamMsg}, true));

        struct CloudServerState {
            QString plan = "free";
            QString status = "inactive";
            int aiUsed = 0;
            qint64 latestSeq = 0;
            int keyVersion = 1;
            QString kdfSaltB64;
            bool hasSnapshot = false;
            QJsonObject snapshotObj;
            QList<QJsonObject> deltas;
            bool logoutAllDevicesSeen = false;
            bool failCheckout = false;
        } srv;

        MiniHttpServer mockCloud;
        auto makeJson = [](int status, const QJsonObject &obj, const QList<QPair<QByteArray, QByteArray>> &hdrs = {}) {
            return MiniHttpServer::Resp{status, QJsonDocument(obj).toJson(QJsonDocument::Compact), "application/json", hdrs};
        };
        mockCloud.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
            const QString pathOnly = req.path.section('?', 0, 0);
            const QJsonObject body = req.body.isEmpty() ? QJsonObject() : QJsonDocument::fromJson(req.body).object();

            if (pathOnly == "/v1/auth/start" && req.method == "POST") {
                return makeJson(202, QJsonObject{
                    {"challenge_id", "chg_backend_1"},
                    {"expires_in_sec", 600}
                });
            }
            if (pathOnly == "/v1/auth/verify" && req.method == "POST") {
                if (body.value("code").toString() != "482913") {
                    return makeJson(401, QJsonObject{
                        {"error", QJsonObject{{"code", "invalid_code"}, {"message", "Invalid verification code."}}}
                    });
                }
                return makeJson(200, QJsonObject{
                    {"access_token", "jwt_ui_1"},
                    {"expires_in_sec", 900},
                    {"refresh_token", "mlr_ui_1"},
                    {"user", QJsonObject{
                        {"id", "usr_ui_1"},
                        {"email", "pro@example.com"},
                        {"plan", srv.plan},
                        {"status", srv.status},
                        {"current_period_end", QDateTime::currentSecsSinceEpoch() + 86400 * 30},
                        {"grace_until", QJsonValue::Null}
                    }}
                });
            }
            if (pathOnly == "/v1/auth/me" && req.method == "GET") {
                return makeJson(200, QJsonObject{
                    {"user", QJsonObject{{"id", "usr_ui_1"}, {"email", "pro@example.com"}}},
                    {"subscription", QJsonObject{
                        {"plan", srv.plan},
                        {"status", srv.status},
                        {"cancel_at_period_end", false},
                        {"current_period_end", QDateTime::currentSecsSinceEpoch() + 86400 * 30},
                        {"grace_until", QJsonValue::Null}
                    }},
                    {"ai_usage", QJsonObject{
                        {"period", "2026-12"},
                        {"used", srv.aiUsed},
                        {"limit", 1500}
                    }},
                    {"sync", QJsonObject{
                        {"latest_seq", srv.latestSeq},
                        {"key_version", srv.keyVersion},
                        {"snapshot_bytes", 256}
                    }}
                });
            }
            if (pathOnly == "/v1/auth/logout" && req.method == "POST") {
                srv.logoutAllDevicesSeen = body.value("all_devices").toBool(false);
                return MiniHttpServer::Resp{204, {}, {}, {}};
            }
            if (pathOnly == "/v1/billing/checkout" && req.method == "POST") {
                if (srv.failCheckout) {
                    return makeJson(502, QJsonObject{
                        {"error", QJsonObject{{"code", "billing_unavailable"}, {"message", "Unable to create Stripe checkout session."}}}
                    });
                }
                srv.plan = body.value("plan").toString("pro_monthly");
                srv.status = "active";
                return makeJson(200, QJsonObject{
                    {"checkout_url", "https://checkout.stripe.test/cs_ui_1"}
                });
            }
            if (pathOnly == "/v1/billing/portal" && req.method == "POST") {
                return makeJson(200, QJsonObject{
                    {"portal_url", "https://billing.stripe.test/p_ui_1"}
                });
            }
            if (pathOnly == "/v1/ai/scam-check" && req.method == "POST") {
                srv.aiUsed++;
                return makeJson(200, QJsonObject{
                    {"verdict", "likely_scam"},
                    {"confidence", 0.97},
                    {"red_flags", QJsonArray{"Gift card social engineering"}},
                    {"summary", "Mailien Cloud confirmed gift card scam."},
                    {"model", "gemini-2.5-flash"},
                    {"cached", false},
                    {"usage", QJsonObject{{"used", srv.aiUsed}, {"limit", 1500}}}
                }, {{"X-Quota-Limit", "1500"}, {"X-Quota-Remaining", QByteArray::number(1500 - srv.aiUsed)}});
            }
            if (pathOnly == "/v1/sync" && req.method == "GET") {
                const QUrlQuery q(QUrl(QStringLiteral("http://localhost") + req.path));
                const qint64 sinceSeq = q.queryItemValue("since_seq").toLongLong();
                const bool includeSnap = q.queryItemValue("include_snapshot") == "true";
                QJsonArray deltaArr;
                for (const QJsonObject &d : srv.deltas) {
                    if (d.value("seq").toInteger() > sinceSeq)
                        deltaArr.append(d);
                }
                QJsonObject resp{
                    {"latest_seq", srv.latestSeq},
                    {"key_version", srv.keyVersion},
                    {"kdf_salt_b64", srv.kdfSaltB64},
                    {"deltas", deltaArr}
                };
                if (srv.hasSnapshot && (includeSnap || srv.snapshotObj.value("seq").toInteger() > sinceSeq))
                    resp.insert("snapshot", srv.snapshotObj);
                return makeJson(200, resp);
            }
            if (pathOnly == "/v1/sync" && req.method == "POST") {
                const QString kind = body.value("kind").toString("delta");
                const qint64 baseSeq = body.value("base_seq").toInteger(0);
                if (baseSeq < srv.latestSeq) {
                    QJsonArray missed;
                    for (const QJsonObject &d : srv.deltas) {
                        if (d.value("seq").toInteger() > baseSeq)
                            missed.append(d);
                    }
                    return makeJson(409, QJsonObject{
                        {"latest_seq", srv.latestSeq},
                        {"key_version", srv.keyVersion},
                        {"kdf_salt_b64", srv.kdfSaltB64},
                        {"deltas", missed}
                    });
                }
                srv.latestSeq++;
                srv.keyVersion = body.value("key_version").toInt(1);
                if (!body.value("kdf_salt_b64").toString().isEmpty())
                    srv.kdfSaltB64 = body.value("kdf_salt_b64").toString();
                if (kind == "snapshot") {
                    srv.hasSnapshot = true;
                    srv.snapshotObj = {
                        {"seq", srv.latestSeq},
                        {"schema_version", body.value("schema_version").toInt(1)},
                        {"key_version", srv.keyVersion},
                        {"alg", body.value("alg").toString()},
                        {"nonce_b64", body.value("nonce_b64").toString()},
                        {"ciphertext_b64", body.value("ciphertext_b64").toString()},
                        {"updated_at", QDateTime::currentMSecsSinceEpoch()}
                    };
                    srv.deltas.clear();
                } else {
                    srv.deltas.append(QJsonObject{
                        {"seq", srv.latestSeq},
                        {"device_id", req.header("x-device-id").isEmpty() ? QString() : QString::fromUtf8(req.header("x-device-id"))},
                        {"schema_version", body.value("schema_version").toInt(1)},
                        {"key_version", srv.keyVersion},
                        {"alg", body.value("alg").toString()},
                        {"nonce_b64", body.value("nonce_b64").toString()},
                        {"ciphertext_b64", body.value("ciphertext_b64").toString()},
                        {"created_at", QDateTime::currentMSecsSinceEpoch()}
                    });
                }
                return makeJson(200, QJsonObject{
                    {"new_seq", srv.latestSeq},
                    {"needs_compaction", false}
                });
            }
            if (pathOnly == "/v1/sync" && req.method == "DELETE") {
                srv.latestSeq = 0;
                srv.keyVersion = 1;
                srv.kdfSaltB64.clear();
                srv.hasSnapshot = false;
                srv.snapshotObj = {};
                srv.deltas.clear();
                return MiniHttpServer::Resp{204, {}, {}, {}};
            }
            return MiniHttpServer::Resp{404, {}, {}, {}};
        };
        QVERIFY(mockCloud.start());
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(mockCloud.serverPort());

        Backend backendA(&themeA, &dbA, &secretsA, nullptr, false, false);
        Backend backendB(&themeB, &dbB, &secretsB, nullptr, false, false);
        backendA.cloudClient()->setBaseUrl(baseUrl);
        backendB.cloudClient()->setBaseUrl(baseUrl);
        backendA.cloudSyncManager()->setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        backendB.cloudSyncManager()->setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        backendA.cloudSyncManager()->setPushDebounceMsForTest(20);
        backendB.cloudSyncManager()->setPushDebounceMsForTest(20);
        backendA.cloudClient()->setCheckoutPollingTimingsForTest(20, 40, 2000);

        // Save BYOK Gemini key + enable Scam Shield + MCP before cloud sign-in
        backendA.scamShield()->saveApiKey("keep-my-byok-gemini-key", "gemini");
        backendA.setMcpEnabled(true);
        backendA.setScamShieldEnabled(true);

        // 1. Auth flow on Machine A: wrong OTP rejected, valid OTP signs in & populates profile
        backendA.startCloudAuth("pro@example.com");
        QTRY_COMPARE_WITH_TIMEOUT(backendA.cloudChallengeId(), QString("chg_backend_1"), 3000);
        backendA.verifyCloudAuth("000000", "machine-a");
        QTRY_VERIFY_WITH_TIMEOUT(!backendA.cloudAuthBusy() && !backendA.cloudAuthError().isEmpty(), 3000);
        QVERIFY(!backendA.cloudSignedIn());

        backendA.verifyCloudAuth("482913", "machine-a");
        QTRY_VERIFY_WITH_TIMEOUT(backendA.cloudSignedIn(), 3000);
        QCOMPARE(backendA.cloudEmail(), QString("pro@example.com"));
        QCOMPARE(backendA.cloudUserId(), QString("usr_ui_1"));
        QVERIFY(!backendA.cloudIsProEntitled());

        // 1b. Verify Free-tier SettingsDialog UX: Refresh status label, visible Checkout 502 error inside modal,
        //     and disabled/dimmed vault initialization controls with Pro-required notice.
        {
            Translator translator;
            QQmlApplicationEngine engine;
            QStringList qmlWarnings;
            connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
                for (const auto &e : errs)
                    qmlWarnings << e.toString();
            });
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &themeA);
            engine.rootContext()->setContextProperty("backend", &backendA);
            engine.load(QUrl("qrc:/Main.qml"));
            QVERIFY(!engine.rootObjects().isEmpty());

            QObject *dlg = engine.rootObjects().constFirst()->findChild<QObject *>("settingsDialog");
            QVERIFY(dlg);
            backendA.setSettingsTab(6);
            backendA.setSettingsOpen(true);
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 2000);
            QCoreApplication::processEvents();

            auto *statusLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudAccountStatusLabel")));
            auto *errLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudAccountErrorLabel")));
            auto *proReqLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSyncProRequiredLabel")));
            auto *passField = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudVaultPassphraseField")));
            auto *initBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudInitVaultBtn")));
            auto *resetBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudResetVaultBtn")));
            QVERIFY(statusLbl && errLbl && proReqLbl && passField && initBtn && resetBtn);

            QVERIFY(proReqLbl->isVisible());
            QVERIFY(!passField->isEnabled());
            QVERIFY(!initBtn->isEnabled());
            QVERIFY(initBtn->opacity() < 1.0);
            QVERIFY(!resetBtn->isEnabled());
            QVERIFY(resetBtn->opacity() < 1.0);

            backendA.refreshCloudAccount();
            QTRY_COMPARE_WITH_TIMEOUT(backendA.cloudAccountStatus(), QString("Account status updated."), 3000);
            QCoreApplication::processEvents();
            QVERIFY(statusLbl->isVisible());

            srv.failCheckout = true;
            backendA.startCloudCheckout("pro_monthly");
            QTRY_VERIFY_WITH_TIMEOUT(!backendA.cloudBillingBusy() && !backendA.cloudAccountError().isEmpty(), 3000);
            QCoreApplication::processEvents();
            QVERIFY(errLbl->isVisible());
            QVERIFY(errLbl->property("text").toString().contains("Unable to create Stripe checkout session."));
            srv.failCheckout = false;
            QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
        }

        // 2. Billing checkout + polling activates Pro entitlement, exposes fallback link until active, and portal opens Stripe URL
        TestUrlCapture urlCap;
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &urlCap, "handle");
        backendA.startCloudCheckout("pro_monthly");
        QTRY_VERIFY_WITH_TIMEOUT(urlCap.opened.contains(QString("https://checkout.stripe.test/cs_ui_1")), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backendA.cloudIsProEntitled(), 3000);
        QCOMPARE(backendA.cloudPlan(), QString("pro_monthly"));
        QCOMPARE(backendA.cloudSubscriptionStatus(), QString("active"));
        QVERIFY(!backendA.cloudCheckoutPolling());
        QVERIFY(backendA.cloudBillingUrl().isEmpty());

        backendA.openCloudBillingPortal();
        QTRY_VERIFY_WITH_TIMEOUT(urlCap.opened.contains(QString("https://billing.stripe.test/p_ui_1")), 3000);
        QCOMPARE(backendA.cloudBillingUrl(), QString("https://billing.stripe.test/p_ui_1"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));

        // 3. "mailien_cloud" ScamShield provider works without BYOK key & increments AI usage
        backendA.setScamShieldAiProvider("mailien_cloud");
        backendA.setScamShieldAiEnabled(true);
        QCOMPARE(backendA.scamShieldAiProvider(), QString("mailien_cloud"));
        QVERIFY(!backendA.scamShieldHasApiKey());
        backendA.testScamShieldAi();
        QTRY_VERIFY_WITH_TIMEOUT(!backendA.scamAiTestBusy(), 3000);
        QVERIFY2(backendA.scamAiTestOk(), qPrintable(backendA.scamAiTestResult()));
        QCOMPARE(backendA.cloudAiUsageUsed(), 1);
        QCOMPARE(backendA.cloudAiUsageLimit(), 1500);

        // 4. Configure syncable preferences on A & initialize E2EE vault
        backendA.setThemeMode("dark");
        backendA.setRemoteImagesDefault("allow");
        backendA.setNotificationsEnabled(false);
        backendA.setKeepInTray(false);
        backendA.setEventRemindersEnabled(false);
        backendA.setCalendarDeduplicateEvents(true);
        backendA.setMcpAllowSend(false);
        backendA.setMcpAllowPermanentDelete(false);
        backendA.setScamShieldLabelName("Cloud Watch");
        QVERIFY(dbA.trustScamSender("trusted-cloud@example.com"));
        QVERIFY(dbA.allowRemoteImages("sender", "trusted-img@example.com"));

        backendA.setupCloudSyncVault();
        QTRY_VERIFY_WITH_TIMEOUT(backendA.cloudSyncUnlocked(), 3000);
        const QString recoveryKey = backendA.cloudRecoveryKeyDisplay();
        QVERIFY(!recoveryKey.isEmpty());
        QCOMPARE(backendA.cloudSyncLastSeq(), qint64(1));

        // 5. Sign in on Machine B and unlock vault -> remoteStateMerged updates Backend, Theme, ScamShield, MCP, Phase2!
        backendB.startCloudAuth("pro@example.com");
        QTRY_COMPARE_WITH_TIMEOUT(backendB.cloudChallengeId(), QString("chg_backend_1"), 3000);
        backendB.verifyCloudAuth("482913", "machine-b");
        QTRY_VERIFY_WITH_TIMEOUT(backendB.cloudSignedIn() && backendB.cloudIsProEntitled(), 3000);

        QSignalSpy remoteMergedSpyB(backendB.cloudSyncManager(), &CloudSyncManager::remoteStateMerged);
        backendB.unlockCloudSyncVault(recoveryKey);
        QTRY_VERIFY_WITH_TIMEOUT(backendB.cloudSyncUnlocked(), 3000);
        QCOMPARE(remoteMergedSpyB.count(), 1);

        QCOMPARE(themeB.themeMode(), QString("dark"));
        QCOMPARE(backendB.remoteImagesDefault(), QString("allow"));
        QCOMPARE(backendB.notificationsEnabled(), false);
        QCOMPARE(backendB.keepInTray(), false);
        QCOMPARE(backendB.eventRemindersEnabled(), false);
        QCOMPARE(backendB.calendarDeduplicateEvents(), true);
        QCOMPARE(backendB.mcpAllowSend(), false);
        QCOMPARE(backendB.mcpAllowPermanentDelete(), false);
        QCOMPARE(backendB.scamShieldLabelName(), QString("Cloud Watch"));
        QCOMPARE(backendB.scamShieldAiProvider(), QString("mailien_cloud"));
        QVERIFY(backendB.scamShieldTrustedSenders().contains("trusted-cloud@example.com"));
        QVERIFY(backendB.trustedImageSenders().contains("trusted-img@example.com"));

        // Verify local mutation debounced push on A -> syncCloudNow pull on B
        backendA.setScamShieldLabelName("Cloud Watch 2");
        QTRY_COMPARE_WITH_TIMEOUT(backendA.cloudSyncLastSeq(), qint64(2), 3000);
        backendB.syncCloudNow();
        QTRY_COMPARE_WITH_TIMEOUT(backendB.scamShieldLabelName(), QString("Cloud Watch 2"), 3000);

        // Verify key rotation and vault reset via Backend
        backendA.rotateCloudSyncKey();
        QTRY_VERIFY_WITH_TIMEOUT(!backendA.cloudSyncBusy() && backendA.cloudSyncKeyVersion() == 2, 3000);
        const QString rotatedKey = backendA.cloudRecoveryKeyDisplay();
        QVERIFY(!rotatedKey.isEmpty() && rotatedKey != recoveryKey);

        backendA.resetCloudSyncVault(true);
        QTRY_VERIFY_WITH_TIMEOUT(!backendA.cloudSyncBusy() && backendA.cloudSyncUnlocked() && backendA.cloudSyncKeyVersion() == 1, 3000);
        const QString resetKey = backendA.cloudRecoveryKeyDisplay();
        QVERIFY(!resetKey.isEmpty() && resetKey != rotatedKey);

        // 6. Verify SettingsDialog Tab 6 renders signed-in state, quota card, recovery key box, and past_due banner cleanly
        {
            Translator translator;
            QQmlApplicationEngine engine;
            QStringList qmlWarnings;
            connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
                for (const auto &e : errs)
                    qmlWarnings << e.toString();
            });
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &themeA);
            engine.rootContext()->setContextProperty("backend", &backendA);
            engine.load(QUrl("qrc:/Main.qml"));
            QVERIFY(!engine.rootObjects().isEmpty());

            QObject *dlg = engine.rootObjects().constFirst()->findChild<QObject *>("settingsDialog");
            QVERIFY(dlg);
            backendA.setSettingsTab(6);
            backendA.setSettingsOpen(true);
            QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 2000);
            QCoreApplication::processEvents();

            auto *signedInPanel = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSignedInPanel")));
            auto *quotaCard = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudQuotaCard")));
            auto *recoveryBox = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudRecoveryKeyBox")));
            auto *pastDueBanner = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudPastDueBanner")));
            QVERIFY(signedInPanel && quotaCard && recoveryBox && pastDueBanner);
            QVERIFY(signedInPanel->isVisible());
            QVERIFY(quotaCard->isVisible());
            QVERIFY(recoveryBox->isVisible());
            QVERIFY(!pastDueBanner->isVisible());

            backendA.clearCloudRecoveryKeyDisplay();
            QCoreApplication::processEvents();
            QVERIFY(!recoveryBox->isVisible());

            srv.status = "past_due";
            backendA.refreshCloudAccount();
            QTRY_COMPARE_WITH_TIMEOUT(backendA.cloudSubscriptionStatus(), QString("past_due"), 3000);
            QCoreApplication::processEvents();
            QVERIFY(pastDueBanner->isVisible());
            QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));
        }

        // 7. Sign out NEVER disables local accounts, Scam Shield, local heuristics, BYOK keys, or local MCP
        backendA.signOutCloud(true);
        QTRY_VERIFY_WITH_TIMEOUT(!backendA.cloudSignedIn(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(srv.logoutAllDevicesSeen, 3000);
        QVERIFY(!backendA.cloudSyncUnlocked());
        QVERIFY(backendA.hasAccounts());
        QCOMPARE(dbA.accounts().size(), 1);
        QVERIFY(backendA.scamShieldEnabled());
        QVERIFY(backendA.mcpEnabled());
        QVERIFY(backendA.scamShield()->hasApiKey("gemini"));

        bool localCheckDone = false;
        ScamAssessmentRecord localRec;
        backendA.scamShield()->checkMessage("acc_local::m::m_scam", false, [&](const ScamAssessmentRecord &r, const QString &err) {
            QVERIFY2(err.isEmpty(), qPrintable(err));
            localRec = r;
            localCheckDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(localCheckDone, 3000);
        QVERIFY(localRec.isFlagged());
        QCOMPARE(localRec.effectiveRiskLevel(), QString("likely_scam"));
    }

    void settingsDialogSelfHostedServerUrlAndProUi() {
        struct EnvGuard {
            bool had = qEnvironmentVariableIsSet("MAILIEN_CLOUD_API_URL");
            QByteArray prev = qgetenv("MAILIEN_CLOUD_API_URL");
            ~EnvGuard() {
                if (had)
                    qputenv("MAILIEN_CLOUD_API_URL", prev);
                else
                    qunsetenv("MAILIEN_CLOUD_API_URL");
            }
        } envGuard;
        qunsetenv("MAILIEN_CLOUD_API_URL");

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        DbStore db(dir.filePath("selfhost_ui.db"));
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        // Seed local account + BYOK key to verify switching server URL never touches local state
        AccountRecord localAcc;
        localAcc.id = "acc_sh_local";
        localAcc.provider = "fastmail_jmap";
        localAcc.email = "local@example.me";
        QVERIFY(db.upsertAccount(localAcc));

        int aiLimit = 0;
        int aiUsed = 0;
        qint64 latestSeq = 0;
        MiniHttpServer mockSelfHost;
        auto makeJson = [](int status, const QJsonObject &obj) {
            return MiniHttpServer::Resp{status, QJsonDocument(obj).toJson(QJsonDocument::Compact), "application/json", {}};
        };
        mockSelfHost.richHandler = [&](const MiniHttpServer::Req &req) -> MiniHttpServer::Resp {
            const QString pathOnly = req.path.section('?', 0, 0);
            if (pathOnly == "/v1/auth/start" && req.method == "POST") {
                return makeJson(202, QJsonObject{{"challenge_id", "chg_sh_1"}, {"expires_in_sec", 600}});
            }
            if (pathOnly == "/v1/auth/verify" && req.method == "POST") {
                return makeJson(200, QJsonObject{
                    {"access_token", "jwt_sh_1"},
                    {"expires_in_sec", 900},
                    {"refresh_token", "mlr_sh_1"},
                    {"user", QJsonObject{
                        {"id", "usr_sh_1"},
                        {"email", "selfhost@example.com"},
                        {"plan", "self_hosted"},
                        {"status", "active"}
                    }}
                });
            }
            if (pathOnly == "/v1/auth/me" && req.method == "GET") {
                return makeJson(200, QJsonObject{
                    {"user", QJsonObject{{"id", "usr_sh_1"}, {"email", "selfhost@example.com"}}},
                    {"subscription", QJsonObject{
                        {"plan", "self_hosted"},
                        {"status", "active"},
                        {"cancel_at_period_end", false}
                    }},
                    {"ai_usage", QJsonObject{
                        {"period", "2026-12"},
                        {"used", aiUsed},
                        {"limit", aiLimit}
                    }},
                    {"sync", QJsonObject{
                        {"latest_seq", latestSeq},
                        {"key_version", 1},
                        {"snapshot_bytes", 0}
                    }}
                });
            }
            if (pathOnly == "/v1/auth/logout" && req.method == "POST") {
                return MiniHttpServer::Resp{204, {}, {}, {}};
            }
            return MiniHttpServer::Resp{404, {}, {}, {}};
        };
        QVERIFY(mockSelfHost.start());
        const QString serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(mockSelfHost.serverPort());

        Backend backend(&theme, &db, &secrets, nullptr, false, false);
        backend.scamShield()->saveApiKey("keep-local-byok-key", "gemini");
        backend.setMcpEnabled(true);
        QVERIFY(!backend.cloudApiUrlEnvOverridden());
        QVERIFY(!backend.cloudIsCustomServer());
        QCOMPARE(backend.cloudApiUrl(), backend.cloudDefaultApiUrl());
        QCOMPARE(backend.scamDefaultBaseUrlForProvider("mailien_cloud"), backend.cloudDefaultApiUrl());

        Translator translator;
        QQmlApplicationEngine engine;
        QStringList qmlWarnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                qmlWarnings << e.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        QObject *win = engine.rootObjects().constFirst();
        QObject *dlg = win->findChild<QObject *>("settingsDialog");
        QVERIFY(dlg);

        backend.setSettingsTab(6);
        backend.setSettingsOpen(true);
        QTRY_VERIFY_WITH_TIMEOUT(dlg->property("opened").toBool(), 2000);
        QCoreApplication::processEvents();

        auto *serverToggleBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudServerToggleBtn")));
        auto *serverConfigBox = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudServerConfigBox")));
        auto *apiUrlField = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudApiUrlField")));
        auto *saveApiBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSaveApiUrlBtn")));
        auto *resetApiBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudResetApiUrlBtn")));
        auto *envNotice = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudApiUrlEnvNotice")));
        auto *serverStatusLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudServerStatusLabel")));
        auto *serverErrorLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudServerErrorLabel")));
        QVERIFY(serverToggleBtn && serverConfigBox && apiUrlField && saveApiBtn && resetApiBtn && envNotice && serverStatusLbl && serverErrorLbl);

        // Collapsed by default on default server URL
        QVERIFY(!serverConfigBox->isVisible());
        QVERIFY(!resetApiBtn->isEnabled());
        QVERIFY(!envNotice->isVisible());

        // Toggle expand via button
        QVERIFY(QMetaObject::invokeMethod(serverToggleBtn, "clicked"));
        QCoreApplication::processEvents();
        QVERIFY(serverConfigBox->isVisible());

        // Invalid URL shows error and preserves default URL
        apiUrlField->setProperty("text", QStringLiteral("not-a-valid-url"));
        QVERIFY(QMetaObject::invokeMethod(saveApiBtn, "clicked"));
        QCoreApplication::processEvents();
        QVERIFY(serverErrorLbl->isVisible());
        QVERIFY(!backend.cloudServerError().isEmpty());
        QCOMPARE(backend.cloudApiUrl(), backend.cloudDefaultApiUrl());

        // Valid custom URL normalizes trailing slash, enables Reset, and updates Scam Shield default URL
        apiUrlField->setProperty("text", serverUrl + QStringLiteral("/"));
        QVERIFY(QMetaObject::invokeMethod(saveApiBtn, "clicked"));
        QCoreApplication::processEvents();
        QVERIFY(!serverErrorLbl->isVisible());
        QVERIFY(serverStatusLbl->isVisible());
        QCOMPARE(backend.cloudApiUrl(), serverUrl);
        QVERIFY(backend.cloudIsCustomServer());
        QCOMPARE(apiUrlField->property("text").toString(), serverUrl);
        QVERIFY(resetApiBtn->isEnabled());
        QCOMPARE(backend.scamDefaultBaseUrlForProvider("mailien_cloud"), serverUrl);

        // Sign in to self-hosted server (plan: "self_hosted", ai_usage.limit == 0)
        backend.startCloudAuth("selfhost@example.com");
        QTRY_COMPARE_WITH_TIMEOUT(backend.cloudChallengeId(), QString("chg_sh_1"), 3000);
        backend.verifyCloudAuth("123456", "selfhost-desktop");
        QTRY_VERIFY_WITH_TIMEOUT(backend.cloudSignedIn() && backend.cloudIsSelfHosted(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.cloudIsProEntitled(), 3000);
        QCoreApplication::processEvents();

        auto *planBadgeLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudPlanBadgeLabel")));
        auto *statusBadgeLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudStatusBadgeLabel")));
        auto *subMonthlyBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSubMonthlyBtn")));
        auto *subAnnualBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSubAnnualBtn")));
        auto *manageBillingBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudManageBillingBtn")));
        auto *inactiveNotice = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudInactiveNotice")));
        auto *pastDueBanner = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudPastDueBanner")));
        auto *quotaCard = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudQuotaCard")));
        auto *quotaLabel = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudQuotaLabel")));
        auto *quotaBar = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudQuotaBar")));
        auto *selfHostedNoAiLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudSelfHostedNoAiLabel")));
        auto *initVaultBtn = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("cloudInitVaultBtn")));
        QVERIFY(planBadgeLbl && statusBadgeLbl && subMonthlyBtn && subAnnualBtn && manageBillingBtn
                && inactiveNotice && pastDueBanner && quotaCard && quotaLabel && quotaBar
                && selfHostedNoAiLbl && initVaultBtn);

        QCOMPARE(planBadgeLbl->property("text").toString(), QString("Self-Hosted"));
        QCOMPARE(statusBadgeLbl->property("text").toString(), QString("Active"));
        QVERIFY(!subMonthlyBtn->isVisible());
        QVERIFY(!subAnnualBtn->isVisible());
        QVERIFY(!manageBillingBtn->isVisible());
        QVERIFY(!inactiveNotice->isVisible());
        QVERIFY(!pastDueBanner->isVisible());
        QVERIFY(quotaCard->isVisible());
        QVERIFY(selfHostedNoAiLbl->isVisible());
        QVERIFY(!quotaLabel->isVisible());
        QVERIFY(!quotaBar->isVisible());
        QVERIFY(initVaultBtn->isEnabled());

        // Check Tab 5 (Scam Shield) status row when self-hosted has ai_usage.limit == 0
        backend.setScamShieldAiProvider("mailien_cloud");
        backend.setSettingsTab(5);
        QCoreApplication::processEvents();
        auto *scamStatusLbl = qobject_cast<QQuickItem *>(findQmlObject(dlg, QStringLiteral("scamCloudStatusLabel")));
        QVERIFY(scamStatusLbl);
        QVERIFY(scamStatusLbl->isVisible());
        QVERIFY(scamStatusLbl->property("text").toString().contains("not configured"));
        QVERIFY(!scamStatusLbl->property("text").toString().contains("1500"));

        // When self-hosted server configures AI (limit > 0), quota bar & Tab 5 usage display update dynamically
        aiLimit = 100000;
        aiUsed = 3;
        backend.refreshCloudAccount();
        QTRY_COMPARE_WITH_TIMEOUT(backend.cloudAiUsageLimit(), 100000, 3000);
        QCoreApplication::processEvents();
        QVERIFY(scamStatusLbl->property("text").toString().contains("3 / 100000"));

        backend.setSettingsTab(6);
        QCoreApplication::processEvents();
        QVERIFY(!selfHostedNoAiLbl->isVisible());
        QVERIFY(quotaLabel->isVisible());
        QVERIFY(quotaBar->isVisible());
        QVERIFY(quotaLabel->property("text").toString().contains("3 / 100000"));

        // Reset to Default while signed in -> signs out cleanly without touching local account / BYOK key / MCP
        QVERIFY(QMetaObject::invokeMethod(resetApiBtn, "clicked"));
        QCoreApplication::processEvents();
        QVERIFY(!backend.cloudSignedIn());
        QVERIFY(!backend.cloudIsCustomServer());
        QCOMPARE(backend.cloudApiUrl(), backend.cloudDefaultApiUrl());
        QCOMPARE(apiUrlField->property("text").toString(), backend.cloudDefaultApiUrl());
        QVERIFY(!resetApiBtn->isEnabled());
        QVERIFY(backend.hasAccounts());
        QCOMPARE(db.accounts().size(), 1);
        QVERIFY(backend.scamShield()->hasApiKey("gemini"));
        QVERIFY(backend.mcpEnabled());
        QVERIFY2(qmlWarnings.isEmpty(), qPrintable(qmlWarnings.join('\n')));

        // Env override locks URL controls in SettingsDialog
        qputenv("MAILIEN_CLOUD_API_URL", serverUrl.toUtf8());
        Backend envBackend(&theme, &db, &secrets, nullptr, false, false);
        QVERIFY(envBackend.cloudApiUrlEnvOverridden());
        QCOMPARE(envBackend.cloudApiUrl(), serverUrl);
        QVERIFY(!envBackend.setCloudApiUrl(QStringLiteral("https://other.example.com")));
        QVERIFY(!envBackend.cloudServerError().isEmpty());

        QQmlApplicationEngine envEngine;
        QStringList envWarnings;
        connect(&envEngine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &errs) {
            for (const auto &e : errs)
                envWarnings << e.toString();
        });
        envEngine.rootContext()->setContextProperty("translator", &translator);
        envEngine.rootContext()->setContextProperty("theme", &theme);
        envEngine.rootContext()->setContextProperty("backend", &envBackend);
        envEngine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!envEngine.rootObjects().isEmpty());
        QObject *envDlg = envEngine.rootObjects().constFirst()->findChild<QObject *>("settingsDialog");
        QVERIFY(envDlg);
        envBackend.setSettingsTab(6);
        envBackend.setSettingsOpen(true);
        QTRY_VERIFY_WITH_TIMEOUT(envDlg->property("opened").toBool(), 2000);
        QCoreApplication::processEvents();

        auto *envBox = qobject_cast<QQuickItem *>(findQmlObject(envDlg, QStringLiteral("cloudServerConfigBox")));
        auto *envField = qobject_cast<QQuickItem *>(findQmlObject(envDlg, QStringLiteral("cloudApiUrlField")));
        auto *envSaveBtn = qobject_cast<QQuickItem *>(findQmlObject(envDlg, QStringLiteral("cloudSaveApiUrlBtn")));
        auto *envResetBtn = qobject_cast<QQuickItem *>(findQmlObject(envDlg, QStringLiteral("cloudResetApiUrlBtn")));
        auto *envNoticeLbl = qobject_cast<QQuickItem *>(findQmlObject(envDlg, QStringLiteral("cloudApiUrlEnvNotice")));
        QVERIFY(envBox && envField && envSaveBtn && envResetBtn && envNoticeLbl);
        QVERIFY(envBox->isVisible());
        QVERIFY(envNoticeLbl->isVisible());
        QVERIFY(!envField->isEnabled());
        QVERIFY(!envSaveBtn->isEnabled());
        QVERIFY(!envResetBtn->isEnabled());
        QVERIFY2(envWarnings.isEmpty(), qPrintable(envWarnings.join('\n')));
    }

    void backendOwnedDbAndSecretsCleanTeardown() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Theme theme(dir.path());
        // Matches src/main.cpp where Backend owns DbStore and SecretStore (m_ownsDb/m_ownsSecrets = true).
        // Previously, Backend::~Backend() deleted m_db before QObject::~QObject() destroyed m_cloudSync,
        // causing CloudSyncManager::~CloudSyncManager() to write to freed DbStore memory.
        for (int i = 0; i < 4; ++i) {
            Backend backend(&theme, nullptr, nullptr, nullptr, true, false);
            QVERIFY(backend.hasAccounts());
            backend.setRemoteImagesDefault(QStringLiteral("allow"));
            backend.allowRemoteImagesForSender();
            backend.selectThreadByIndex(0);
            QCoreApplication::processEvents();
        }
    }
};

QTEST_MAIN(MailienTests)
#include "mailien_tests.moc"
