// Mailien — native Fastmail (JMAP) and Gmail client for Omarchy.

#include <QCoreApplication>
#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <QtWebEngineQuick>
#include <cstdio>
#include <memory>

#include "backend.h"
#include "db_store.h"
#include "demo_seed.h"
#include "desktop_integration.h"
#include "mcp_server.h"
#include "mcp_transport.h"
#include "phase2_manager.h"
#include "scam_shield.h"
#include "secret_store.h"
#include "sync_engine.h"
#include "theme.h"
#include "translator.h"

namespace {

void stderrQtMessageHandler(QtMsgType, const QMessageLogContext &, const QString &msg) {
    const QByteArray bytes = msg.toUtf8();
    std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

int runMcpMode(int argc, char *argv[], bool demoMode, bool standalone, bool enableHttp,
               int httpPortOverride, const QString &dbPathArg, const QString &socketNameArg) {
    // Keep stdout 100% pure JSON-RPC 2.0 for MCP stdio clients.
    qInstallMessageHandler(stderrQtMessageHandler);

    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("mailien"));
    app.setApplicationVersion(QStringLiteral(MAILIEN_VERSION));

    // When running in default user mode, proxy transparently to a running Mailien GUI
    // instance if available so UI state and provider connections stay unified.
    if (!demoMode && dbPathArg.isEmpty() && !standalone && !enableHttp) {
        auto *bridge = new McpStdioSocketBridge(&app);
        if (bridge->connectAndStart(socketNameArg, 200)) {
            QObject::connect(bridge, &McpStdioSocketBridge::finished, &app, &QCoreApplication::quit);
            return app.exec();
        }
        delete bridge;
    }

    const QString dbPath = demoMode
                               ? QStringLiteral(":memory:")
                               : (dbPathArg.isEmpty()
                                      ? (QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/mailien.db")
                                      : dbPathArg);
    DbStore db(dbPath);
    QString dbErr;
    if (!db.open(&dbErr)) {
        std::fprintf(stderr, "mailien --mcp: failed to open database (%s): %s\n",
                     qPrintable(dbPath), qPrintable(dbErr));
        return 1;
    }
    if (demoMode)
        DemoSeed::seed(&db);

    std::unique_ptr<SecretStore> secrets;
    if (demoMode)
        secrets = std::make_unique<InMemorySecretStore>();
    else
        secrets = std::make_unique<LibsecretStore>();

    SyncEngine syncEngine(&db, secrets.get());
    syncEngine.setNotificationsEnabled(false);
    Phase2Manager phase2(&db, secrets.get(), &syncEngine, demoMode);
    ScamShield scamShield(&db, secrets.get(), &syncEngine, demoMode);
    if (!demoMode) {
        syncEngine.reloadAccounts();
        phase2.reloadAccounts();
    }

    McpServer mcp(&db, &syncEngine, &phase2, demoMode, nullptr, &scamShield);
    McpPolicy policy;
    policy.enabled = db.setting(QStringLiteral("mcp_enabled"), QStringLiteral("1")) == QLatin1String("1");
    policy.allowSend = db.setting(QStringLiteral("mcp_allow_send"), QStringLiteral("1")) == QLatin1String("1");
    policy.allowPermanentDelete = db.setting(QStringLiteral("mcp_allow_permanent_delete"), QStringLiteral("1")) == QLatin1String("1");
    mcp.setPolicy(policy);

    std::unique_ptr<McpHttpServer> httpServer;
    if (enableHttp) {
        httpServer = std::make_unique<McpHttpServer>(&mcp);
        QString token = secrets->loadSecret(QStringLiteral("_mailien_mcp"), QStringLiteral("http_bearer_token")).trimmed();
        if (token.isEmpty())
            token = db.setting(QStringLiteral("mcp_http_token")).trimmed();
        if (token.isEmpty()) {
            token = McpHttpServer::generateBearerToken();
            if (!secrets->storeSecret(QStringLiteral("_mailien_mcp"), QStringLiteral("http_bearer_token"), token))
                db.setSetting(QStringLiteral("mcp_http_token"), token);
        }
        httpServer->setBearerToken(token);
        bool portOk = false;
        const int savedPort = db.setting(QStringLiteral("mcp_http_port"), QStringLiteral("41937")).toInt(&portOk);
        const int port = (httpPortOverride > 0) ? httpPortOverride : (portOk ? savedPort : 41937);
        if (!httpServer->start(static_cast<quint16>(port))) {
            std::fprintf(stderr, "mailien --mcp: failed to bind HTTP server on 127.0.0.1:%d\n", port);
            return 1;
        }
        std::fprintf(stderr, "Mailien MCP HTTP listening on %s\n", qPrintable(httpServer->endpointUrl()));
    }

    McpStdioTransport stdio(&mcp);
    QObject::connect(&stdio, &McpStdioTransport::finished, &app, &QCoreApplication::quit);
    stdio.start();
    return app.exec();
}

} // namespace

int main(int argc, char *argv[]) {
    bool demoMode = false;
    bool startInBackground = false;
    bool mcpMode = false;
    bool mcpStandalone = false;
    bool mcpHttp = false;
    int mcpPort = 0;
    QString mcpDbPath;
    QString mcpSocketName;
    QString launchArg;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == "--demo")
            demoMode = true;
        else if (arg == "--background")
            startInBackground = true;
        else if (arg == "--mcp" || (i == 1 && arg == "mcp"))
            mcpMode = true;
        else if (arg == "--standalone")
            mcpStandalone = true;
        else if (arg == "--mcp-http")
            mcpHttp = true;
        else if (arg == "--mcp-port" && i + 1 < argc)
            mcpPort = QString::fromLocal8Bit(argv[++i]).toInt();
        else if (arg == "--db" && i + 1 < argc)
            mcpDbPath = QString::fromLocal8Bit(argv[++i]);
        else if (arg == "--mcp-socket" && i + 1 < argc)
            mcpSocketName = QString::fromLocal8Bit(argv[++i]);
        else if (arg.startsWith("mailto:", Qt::CaseInsensitive))
            launchArg = arg;
    }

    if (mcpMode)
        return runMcpMode(argc, argv, demoMode, mcpStandalone, mcpHttp, mcpPort, mcpDbPath, mcpSocketName);

    const bool offscreen = qEnvironmentVariable("QT_QPA_PLATFORM") == "offscreen"
                           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT");
    if (!offscreen) {
        // Mailien is a fully opaque desktop window. Request an explicit 8-8-8-0
        // RGB format (avoiding both ARGB8888 alpha punch-through and RGB565
        // fallback) and, on Hyprland (which never uses Qt CSD), avoid QtWayland's
        // automatic ARGB8888 CSD surface promotion.
        QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
        fmt.setRedBufferSize(8);
        fmt.setGreenBufferSize(8);
        fmt.setBlueBufferSize(8);
        fmt.setAlphaBufferSize(0);
        QSurfaceFormat::setDefaultFormat(fmt);
        if (!qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE")
            && !qEnvironmentVariableIsSet("QT_WAYLAND_DISABLE_WINDOWDECORATION")) {
            qputenv("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1");
        }
        // Use Chromium's software compositor for static HTML emails so Wayland
        // workspace-switch suspend/unexpose and tray hide/show cycles cannot
        // invalidate imported DMABuf/EGLImage textures and turn the email body
        // black. Qt Quick's UI and scrolling remain GPU-accelerated.
        const QString mergedFlags = DesktopIntegration::webEngineChromiumFlags(
            qEnvironmentVariable("QTWEBENGINE_CHROMIUM_FLAGS"));
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS", mergedFlags.toUtf8());
        QtWebEngineQuick::initialize();
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName("mailien");
    app.setApplicationVersion(QStringLiteral(MAILIEN_VERSION));
    app.setDesktopFileName("mailien");
    app.setWindowIcon(QIcon::fromTheme("mailien", QIcon(":/mailien.png")));

    if (!demoMode && !offscreen) {
        const QString forwardArg = !launchArg.isEmpty()
                                       ? launchArg
                                       : (startInBackground ? QStringLiteral("--background") : QStringLiteral("--show"));
        if (DesktopIntegration::sendToRunningInstance(forwardArg))
            return 0;
    }

    QQuickStyle::setStyle("Material");

    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend(&theme, nullptr, nullptr, nullptr, demoMode, !offscreen);

    auto updateQuitPolicy = [&]() {
        const bool quitWhenClosed = offscreen || demoMode || !backend.keepInTray() || !backend.trayAvailable();
        QGuiApplication::setQuitOnLastWindowClosed(quitWhenClosed);
    };
    updateQuitPolicy();
    QObject::connect(&backend, &Backend::settingsChanged, &app, updateQuitPolicy);
    QObject::connect(&backend, &Backend::trayAvailableChanged, &app, updateQuitPolicy);

    DesktopIntegration desktop;
    if (!demoMode && !offscreen) {
        desktop.startInstanceServer();
        QObject::connect(&desktop, &DesktopIntegration::launchRequested, &backend, &Backend::handleLaunchArg);
        backend.startMcpTransports(mcpSocketName);
    }

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    if (startInBackground && !demoMode && !offscreen && backend.keepInTray() && backend.trayAvailable())
        engine.setInitialProperties({{QStringLiteral("visible"), false}});
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    if (!launchArg.isEmpty())
        backend.handleLaunchArg(launchArg);

    if (!demoMode && !offscreen) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())) {
            auto bringToFront = [win]() {
                win->show();
                win->raise();
                win->requestActivate();
            };
            QObject::connect(&desktop, &DesktopIntegration::launchRequested, win,
                             [bringToFront](const QString &arg) {
                                 if (arg != QLatin1String("--background"))
                                     bringToFront();
                             });
            QObject::connect(&backend, &Backend::showWindowRequested, win, bringToFront);
            QObject::connect(win, &QWindow::activeChanged, &backend, [win, &backend] {
                backend.setWindowActive(win->isActive());
            });
        }
    }

    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
