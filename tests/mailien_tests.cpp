#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "db_store.h"
#include "desktop_integration.h"
#include "gmail_api_provider.h"
#include "gmail_imap_provider.h"
#include "html_sanitizer.h"
#include "imap_client.h"
#include "jmap_provider.h"
#include "mime_codec.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "theme.h"
#include "translator.h"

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
    };
    std::function<QPair<int, QByteArray>(const Req &)> handler;
    QList<Req> requests;

    bool start() { return listen(QHostAddress::LocalHost, 0); }

protected:
    void incomingConnection(qintptr handle) override {
        auto *sock = new QTcpSocket(this);
        sock->setSocketDescriptor(handle);
        auto buf = std::make_shared<QByteArray>();
        connect(sock, &QTcpSocket::readyRead, this, [this, sock, buf] {
            *buf += sock->readAll();
            const int hdrEnd = buf->indexOf("\r\n\r\n");
            if (hdrEnd < 0)
                return;
            const QByteArray hdrs = buf->left(hdrEnd);
            int contentLen = 0;
            for (const QByteArray &line : hdrs.split('\n')) {
                if (line.toLower().startsWith("content-length:"))
                    contentLen = line.mid(15).trimmed().toInt();
            }
            if (buf->size() < hdrEnd + 4 + contentLen)
                return;
            const QByteArray first = hdrs.split('\n').value(0).trimmed();
            const QList<QByteArray> parts = first.split(' ');
            Req req;
            req.method = QString::fromLatin1(parts.value(0));
            req.path = QString::fromLatin1(parts.value(1));
            req.body = buf->mid(hdrEnd + 4, contentLen);
            requests << req;

            const auto resp = handler ? handler(req) : qMakePair(200, QByteArray("{}"));
            const QByteArray wire = QString("HTTP/1.1 %1 OK\r\nContent-Type: application/json\r\nContent-Length: %2\r\nConnection: close\r\n\r\n")
                                        .arg(resp.first)
                                        .arg(resp.second.size())
                                        .toLatin1()
                                    + resp.second;
            sock->write(wire);
            sock->flush();
            sock->disconnectFromHost();
        });
        connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
    }
};

} // namespace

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
            if (req.path == "/jmap/api/dl/u1/blob_logo")
                return {200, QByteArray("\x89PNG\r\n\x1a\nMOCK", 12)};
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
        QVERIFY(updatedPlain.bodyHtml.contains("data:image/png;base64,"));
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
            if (req.path == "/jmap/api/dl/u1/blob_logo")
                return {200, QByteArray("\x89PNG\r\n\x1a\nMOCK", 12)};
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

        // Reply opens with plain quoted text (no raw HTML tables) and cursor at top of composeBodyEditor
        QTest::keyClick(window, 'r');
        QTRY_VERIFY(backend.composeOpen());
        QTRY_VERIFY(composeOverlay->property("opened").toBool());
        QTRY_VERIFY(window->activeFocusItem() != nullptr && window->activeFocusItem()->objectName() == QString("composeBodyEditor"));
        QCOMPARE(window->activeFocusItem()->property("cursorPosition").toInt(), 0);
        QVERIFY(backend.composeBodyHtml().contains("wrote:"));
        QVERIFY(backend.composeBodyHtml().contains("> "));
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

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(MailienTests)
#include "mailien_tests.moc"
