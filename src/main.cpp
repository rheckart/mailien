// Mailien — native Fastmail (JMAP) and Gmail client for Omarchy.

#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSurfaceFormat>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <QtWebEngineQuick>

#include "backend.h"
#include "desktop_integration.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    bool demoMode = false;
    bool startInBackground = false;
    QString launchArg;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == "--demo")
            demoMode = true;
        else if (arg == "--background")
            startInBackground = true;
        else if (arg.startsWith("mailto:", Qt::CaseInsensitive))
            launchArg = arg;
    }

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
