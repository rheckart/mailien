#include "desktop_integration.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>
#include <QUrlQuery>

namespace {

const char *kStartMarker = "-- mailien:start";
const char *kEndMarker = "-- mailien:end";

QString defaultBindingsPath() {
    return QDir::homePath() + "/.config/hypr/bindings.lua";
}

QString defaultSocketName() {
    return "mailien-instance-" + qEnvironmentVariable("USER", "user");
}

QString fencedBlock() {
    return QString(
        "-- mailien:start\n"
        "o.rebind(\"SUPER + SHIFT + E\", \"Email\", { launch = \"mailien\" })\n"
        "o.bind(\"SUPER + SHIFT + ALT + E\", \"New email\", \"mailien mailto:\")\n"
        "-- mailien:end");
}

bool shouldSuppressNotifications() {
    return !qobject_cast<QGuiApplication *>(QCoreApplication::instance())
           || qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT")
           || QGuiApplication::platformName() == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("MAILIEN_DISABLE_NOTIFICATIONS");
}

void sendDesktopNotification(const QString &summary, const QString &body,
                             const QVariantMap &hints, int timeoutMs) {
    if (shouldSuppressNotifications())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("Notify"));
    msg << QStringLiteral("Mailien")
        << static_cast<uint>(0)
        << QStringLiteral("mailien")
        << summary
        << body
        << QStringList()
        << hints
        << timeoutMs;
    bus.asyncCall(msg);
}

} // namespace

DesktopIntegration::DesktopIntegration(QObject *parent) : QObject(parent) {}

DesktopIntegration::~DesktopIntegration() {
    if (m_server) {
        m_server->close();
        delete m_server;
        m_server = nullptr;
    }
}

MailtoData DesktopIntegration::parseMailtoUri(const QString &uri) {
    MailtoData data;
    if (!uri.startsWith("mailto:", Qt::CaseInsensitive))
        return data;

    const QUrl url(uri);
    if (!url.isValid())
        return data;
    data.valid = true;

    const QString toPath = url.path();
    if (!toPath.isEmpty()) {
        for (const QString &addr : toPath.split(',', Qt::SkipEmptyParts)) {
            const QString trimmed = addr.trimmed();
            if (!trimmed.isEmpty())
                data.to << trimmed;
        }
    }

    const QUrlQuery q(url);
    for (const auto &pair : q.queryItems(QUrl::FullyDecoded)) {
        const QString key = pair.first.toLower();
        const QString val = pair.second;
        if (key == "to") {
            for (const QString &a : val.split(',', Qt::SkipEmptyParts))
                if (!a.trimmed().isEmpty())
                    data.to << a.trimmed();
        } else if (key == "cc") {
            for (const QString &a : val.split(',', Qt::SkipEmptyParts))
                if (!a.trimmed().isEmpty())
                    data.cc << a.trimmed();
        } else if (key == "bcc") {
            for (const QString &a : val.split(',', Qt::SkipEmptyParts))
                if (!a.trimmed().isEmpty())
                    data.bcc << a.trimmed();
        } else if (key == "subject") {
            data.subject = val;
        } else if (key == "body") {
            data.body = val;
        }
    }
    return data;
}

bool DesktopIntegration::startInstanceServer(const QString &socketName) {
    const QString name = socketName.isEmpty() ? defaultSocketName() : socketName;
    if (!m_server)
        m_server = new QLocalServer(this);
    QLocalServer::removeServer(name);
    if (!m_server->listen(name))
        return false;
    connect(m_server, &QLocalServer::newConnection, this, [this] {
        while (m_server->hasPendingConnections()) {
            QLocalSocket *sock = m_server->nextPendingConnection();
            connect(sock, &QLocalSocket::readyRead, this, [this, sock] {
                const QString arg = QString::fromUtf8(sock->readAll()).trimmed();
                emit launchRequested(arg);
                sock->disconnectFromServer();
                sock->deleteLater();
            });
            connect(sock, &QLocalSocket::disconnected, sock, &QLocalSocket::deleteLater);
        }
    });
    return true;
}

bool DesktopIntegration::sendToRunningInstance(const QString &argument, const QString &socketName) {
    const QString name = socketName.isEmpty() ? defaultSocketName() : socketName;
    QLocalSocket sock;
    sock.connectToServer(name);
    if (!sock.waitForConnected(250))
        return false;
    sock.write(argument.toUtf8() + '\n');
    sock.flush();
    sock.waitForBytesWritten(250);
    return true;
}

void DesktopIntegration::notifyNewMail(const QString &summary, const QString &body) {
    sendDesktopNotification(summary, body, QVariantMap(), 5000);
}

void DesktopIntegration::notifyReminder(const QString &title, const QString &body) {
    QVariantMap hints;
    hints.insert(QStringLiteral("urgency"), QVariant::fromValue(static_cast<uchar>(2)));
    hints.insert(QStringLiteral("category"), QStringLiteral("x-kde.event"));
    hints.insert(QStringLiteral("desktop-entry"), QStringLiteral("mailien"));
    const QString summary = title.isEmpty() ? QStringLiteral("Calendar reminder") : title;
    sendDesktopNotification(summary, body, hints, 0);
}

bool DesktopIntegration::isDefaultMailClient(const QString &bindingsPath, bool checkXdg) {
    const QString path = bindingsPath.isEmpty() ? defaultBindingsPath() : bindingsPath;
    bool hasBlock = false;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        const QString content = QString::fromUtf8(f.readAll());
        hasBlock = content.contains(kStartMarker) && content.contains(kEndMarker);
    }
    if (!checkXdg)
        return hasBlock;

    QProcess proc;
    proc.start("xdg-mime", {"query", "default", "x-scheme-handler/mailto"});
    if (proc.waitForFinished(1000) && proc.exitCode() == 0) {
        const QString handler = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
        return hasBlock || handler == "mailien.desktop";
    }
    return hasBlock;
}

bool DesktopIntegration::setDefaultMailClient(bool enabled, const QString &bindingsPath,
                                              bool runXdgMime, QString *errorOut) {
    if (runXdgMime && enabled) {
        QProcess::execute("xdg-mime", {"default", "mailien.desktop", "x-scheme-handler/mailto"});
    }

    const QString path = bindingsPath.isEmpty() ? defaultBindingsPath() : bindingsPath;
    QString existing;
    QFile file(path);
    if (file.exists()) {
        if (!file.open(QIODevice::ReadOnly)) {
            if (errorOut)
                *errorOut = QString("Could not read %1").arg(path);
            return false;
        }
        existing = QString::fromUtf8(file.readAll());
        file.close();
    } else if (!enabled) {
        return true;
    }

    // Remove any existing fenced block cleanly while preserving surrounding text byte-for-byte.
    QString cleaned = existing;
    const int startIdx = cleaned.indexOf(kStartMarker);
    if (startIdx >= 0) {
        const int endIdx = cleaned.indexOf(kEndMarker, startIdx);
        if (endIdx >= 0) {
            int removeStart = startIdx;
            int removeEnd = endIdx + static_cast<int>(strlen(kEndMarker));
            if (removeEnd < cleaned.size() && cleaned[removeEnd] == '\n')
                ++removeEnd;
            while (removeStart > 0 && cleaned[removeStart - 1] == '\n'
                   && (removeStart - 2 >= 0 && cleaned[removeStart - 2] == '\n')) {
                --removeStart;
            }
            cleaned.remove(removeStart, removeEnd - removeStart);
        }
    }

    QString updated = cleaned;
    if (enabled) {
        if (!updated.isEmpty() && !updated.endsWith('\n'))
            updated += '\n';
        if (!updated.isEmpty() && !updated.endsWith("\n\n"))
            updated += '\n';
        updated += fencedBlock() + '\n';
    }

    if (updated == existing && file.exists())
        return true;

    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile save(path);
    save.setDirectWriteFallback(false);
    if (!save.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = save.errorString();
        return false;
    }
    const QByteArray bytes = updated.toUtf8();
    if (save.write(bytes) != bytes.size() || !save.commit()) {
        if (errorOut)
            *errorOut = save.errorString();
        return false;
    }
    return true;
}

QString DesktopIntegration::webEngineChromiumFlags(const QString &existingFlags) {
    static const QRegularExpression wsRe(QStringLiteral("\\s+"));
    QStringList tokens = existingFlags.split(wsRe, Qt::SkipEmptyParts);
    bool hasCompositingOverride = false;
    for (const QString &tok : tokens) {
        if (tok == QLatin1String("--disable-gpu-compositing")
            || tok == QLatin1String("--enable-gpu-compositing")
            || tok == QLatin1String("--disable-gpu")) {
            hasCompositingOverride = true;
            break;
        }
    }
    if (!hasCompositingOverride)
        tokens.append(QStringLiteral("--disable-gpu-compositing"));
    return tokens.join(QLatin1Char(' '));
}
