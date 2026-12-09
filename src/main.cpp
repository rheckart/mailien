// Mailien — native Fastmail (JMAP) and Gmail client for Omarchy.

#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>
#include <QtWebEngineQuick>

#include "backend.h"
#include "desktop_integration.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    bool demoMode = false;
    QString launchArg;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == "--demo")
            demoMode = true;
        else if (arg.startsWith("mailto:", Qt::CaseInsensitive))
            launchArg = arg;
    }

    const bool offscreen = qEnvironmentVariable("QT_QPA_PLATFORM") == "offscreen"
                           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT");
    if (!offscreen)
        QtWebEngineQuick::initialize();

    QGuiApplication app(argc, argv);
    app.setApplicationName("mailien");
    app.setApplicationVersion("0.1.0");
    app.setDesktopFileName("mailien");
    app.setWindowIcon(QIcon::fromTheme("mailien", QIcon(":/mailien.svg")));

    if (!demoMode && !offscreen) {
        if (DesktopIntegration::sendToRunningInstance(launchArg.isEmpty() ? QString("--show") : launchArg))
            return 0;
    }

    QQuickStyle::setStyle("Material");

    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend(&theme, nullptr, nullptr, nullptr, demoMode, !offscreen);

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
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    if (!launchArg.isEmpty())
        backend.handleLaunchArg(launchArg);

    if (!demoMode && !offscreen) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())) {
            QObject::connect(&desktop, &DesktopIntegration::launchRequested, win, [win](const QString &) {
                win->show();
                win->raise();
                win->requestActivate();
            });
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
