#include "portalfilepicker.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QGuiApplication>
#include <QUrl>
#include <QWindow>

PortalFilePicker::PortalFilePicker(QObject *parent) : FilePicker(parent) {}

QString PortalFilePicker::parentWindowId(QWindow *window) {
    if (!window)
        return {};
    if (QGuiApplication::platformName() == "xcb")
        return QString("x11:%1").arg(QString::number(window->winId(), 16));
    return {};
}

QString PortalFilePicker::nextToken() const {
    return QString("mailien_fp_%1").arg(++m_seq);
}

void PortalFilePicker::openFiles(QWindow *window, const QString &title, bool multiple,
                                 const QStringList &filters,
                                 std::function<void(const QStringList &paths)> callback) {
    const QString token = nextToken();
    QVariantMap options;
    options.insert("handle_token", token);
    options.insert("multiple", multiple);
    Q_UNUSED(filters);

    QDBusMessage msg = QDBusMessage::createMethodCall(
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.FileChooser", "OpenFile");
    msg << parentWindowId(window) << title << options;

    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, callback](QDBusPendingCallWatcher *) {
        watcher->deleteLater();
        QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (reply.isError()) {
            callback({});
            return;
        }
        const QString path = reply.value().path();
        m_pendingOpen.insert(path, callback);
        QDBusConnection::sessionBus().connect(
            "org.freedesktop.portal.Desktop", path, "org.freedesktop.portal.Request", "Response",
            this, SLOT(onPortalResponse(uint, QVariantMap)));
    });
}

void PortalFilePicker::saveFile(QWindow *window, const QString &title, const QString &suggestedName,
                                std::function<void(const QString &path)> callback) {
    const QString token = nextToken();
    QVariantMap options;
    options.insert("handle_token", token);
    if (!suggestedName.isEmpty())
        options.insert("current_name", suggestedName);

    QDBusMessage msg = QDBusMessage::createMethodCall(
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.FileChooser", "SaveFile");
    msg << parentWindowId(window) << title << options;

    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, callback](QDBusPendingCallWatcher *) {
        watcher->deleteLater();
        QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (reply.isError()) {
            callback({});
            return;
        }
        const QString path = reply.value().path();
        m_pendingSave.insert(path, callback);
        QDBusConnection::sessionBus().connect(
            "org.freedesktop.portal.Desktop", path, "org.freedesktop.portal.Request", "Response",
            this, SLOT(onPortalResponse(uint, QVariantMap)));
    });
}

void PortalFilePicker::onPortalResponse(uint response, const QVariantMap &results) {
    QStringList paths;
    if (response == 0) {
        const QStringList uris = results.value("uris").toStringList();
        for (const QString &u : uris) {
            const QUrl url(u);
            if (url.isLocalFile())
                paths << url.toLocalFile();
            else
                paths << u;
        }
    }

    const QString reqPath = calledFromDBus() ? message().path() : QString();
    QString openKey = (!reqPath.isEmpty() && m_pendingOpen.contains(reqPath)) ? reqPath : QString();
    if (openKey.isEmpty() && !m_pendingOpen.isEmpty() && !m_pendingSave.contains(reqPath))
        openKey = m_pendingOpen.keys().first();
    if (!openKey.isEmpty()) {
        auto cb = m_pendingOpen.take(openKey);
        QDBusConnection::sessionBus().disconnect(
            "org.freedesktop.portal.Desktop", openKey, "org.freedesktop.portal.Request", "Response",
            this, SLOT(onPortalResponse(uint, QVariantMap)));
        cb(paths);
        return;
    }

    QString saveKey = (!reqPath.isEmpty() && m_pendingSave.contains(reqPath)) ? reqPath : QString();
    if (saveKey.isEmpty() && !m_pendingSave.isEmpty())
        saveKey = m_pendingSave.keys().first();
    if (!saveKey.isEmpty()) {
        auto cb = m_pendingSave.take(saveKey);
        QDBusConnection::sessionBus().disconnect(
            "org.freedesktop.portal.Desktop", saveKey, "org.freedesktop.portal.Request", "Response",
            this, SLOT(onPortalResponse(uint, QVariantMap)));
        cb(paths.isEmpty() ? QString() : paths.first());
    }
}
