#include "desktop_integration.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace {

const char *kStartMarker = "-- mailien:start";
const char *kEndMarker = "-- mailien:end";
constexpr int kMaxTrackedNotifications = 64;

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

bool isOffscreenPlatform() {
    return !qobject_cast<QGuiApplication *>(QCoreApplication::instance())
           || qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT")
           || QGuiApplication::platformName() == QLatin1String("offscreen");
}

bool shouldSuppressNotifications() {
    return isOffscreenPlatform() || !qEnvironmentVariableIsEmpty("MAILIEN_DISABLE_NOTIFICATIONS");
}

// Mirrors Omarchy's /usr/share/omarchy/shell/plugins/notifications/Detect.js so we only
// skip our own "copy_code" button when Omarchy's toast is guaranteed to auto-render one.
bool omarchyDetectMatches(const QString &summary, const QString &body, const QString &code) {
    if (code.isEmpty())
        return false;
    static const QRegularExpression codeWordsRe(
        QStringLiteral(R"(\b(code|otp|one[\s-]?time|verification|verify|passcode|pin|2fa|two[\s-]factor|security key|confirm(?:ation)?)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    const QString text = summary + QLatin1Char('\n') + body;
    return codeWordsRe.match(text).hasMatch() && text.contains(code);
}

void sendDesktopNotification(const QString &summary,
                             const QString &body,
                             const QStringList &actions,
                             const QVariantMap &hints,
                             int timeoutMs,
                             const QString &otpCode = {},
                             const QString &threadId = {}) {
    if (shouldSuppressNotifications())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    auto *router = DesktopIntegration::notificationRouter();
    if (!actions.isEmpty())
        router->ensureConnected();

    QVariantMap finalHints = hints;
    if (!finalHints.contains(QStringLiteral("desktop-entry")))
        finalHints.insert(QStringLiteral("desktop-entry"), QStringLiteral("mailien"));
    if (!finalHints.contains(QStringLiteral("sender-pid")))
        finalHints.insert(QStringLiteral("sender-pid"), static_cast<qint64>(QCoreApplication::applicationPid()));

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
        << actions
        << finalHints
        << timeoutMs;

    QDBusPendingCall call = bus.asyncCall(msg);
    if (!actions.isEmpty() && (!otpCode.isEmpty() || !threadId.isEmpty())) {
        auto *watcher = new QDBusPendingCallWatcher(call, router);
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, router,
                         [router, watcher, otpCode, threadId]() {
                             QDBusPendingReply<uint> reply = *watcher;
                             if (!reply.isError()) {
                                 const uint notifId = reply.value();
                                 if (notifId > 0)
                                     router->trackNotification(notifId, otpCode, threadId);
                             }
                             watcher->deleteLater();
                         });
    }
}

} // namespace

DesktopNotificationRouter::DesktopNotificationRouter(QObject *parent) : QObject(parent) {}

void DesktopNotificationRouter::ensureConnected() {
    if (m_connected || shouldSuppressNotifications())
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;

    const bool okAction = bus.connect(
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("ActionInvoked"),
        this,
        SLOT(onNotificationActionInvoked(uint,QString)));
    const bool okClosed = bus.connect(
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("NotificationClosed"),
        this,
        SLOT(onNotificationClosed(uint,uint)));
    m_connected = okAction || okClosed;
}

void DesktopNotificationRouter::trackNotification(uint id, const QString &code, const QString &threadId) {
    if (id == 0)
        return;
    m_pending.insert(id, PendingNotification{code, threadId});
    m_order.removeAll(id);
    m_order.append(id);
    while (m_order.size() > kMaxTrackedNotifications) {
        const uint oldest = m_order.takeFirst();
        m_pending.remove(oldest);
    }
}

void DesktopNotificationRouter::handleAction(uint id, const QString &actionKey) {
    const auto it = m_pending.constFind(id);
    if (it == m_pending.constEnd())
        return;
    const PendingNotification entry = it.value();

    if (actionKey == QLatin1String("copy_code")) {
        if (!entry.code.isEmpty()) {
            DesktopIntegration::copySensitiveToClipboard(entry.code);
            emit otpCodeCopied(entry.code, entry.threadId);
        }
        return;
    }

    if (actionKey == QLatin1String("copy_and_delete")) {
        m_pending.remove(id);
        m_order.removeAll(id);
        if (!entry.code.isEmpty())
            DesktopIntegration::copySensitiveToClipboard(entry.code);
        emit otpCopyAndTrashRequested(entry.code, entry.threadId);
        return;
    }

    if (actionKey == QLatin1String("default")) {
        m_pending.remove(id);
        m_order.removeAll(id);
        emit openThreadRequested(entry.threadId);
    }
}

void DesktopNotificationRouter::handleClosed(uint id, uint reason) {
    Q_UNUSED(reason);
    if (!m_pending.contains(id))
        return;
    // Delay eviction briefly so any concurrent ActionInvoked signal for this id still resolves.
    QTimer::singleShot(5000, this, [this, id]() {
        m_pending.remove(id);
        m_order.removeAll(id);
    });
}

void DesktopNotificationRouter::clearForTest() {
    m_pending.clear();
    m_order.clear();
}

void DesktopNotificationRouter::onNotificationActionInvoked(uint id, const QString &actionKey) {
    handleAction(id, actionKey);
}

void DesktopNotificationRouter::onNotificationClosed(uint id, uint reason) {
    handleClosed(id, reason);
}

DesktopIntegration::DesktopIntegration(QObject *parent) : QObject(parent) {}

DesktopIntegration::~DesktopIntegration() {
    if (m_server) {
        m_server->close();
        delete m_server;
        m_server = nullptr;
    }
}

DesktopNotificationRouter *DesktopIntegration::notificationRouter() {
    static DesktopNotificationRouter router;
    return &router;
}

bool DesktopIntegration::isOmarchyNotificationServer() {
    if (shouldSuppressNotifications())
        return false;

    static bool checked = false;
    static bool cached = false;
    if (checked)
        return cached;
    checked = true;

    const bool hasOmarchyDetect =
        QFileInfo::exists(QStringLiteral("/usr/share/omarchy/shell/plugins/notifications/Detect.js"))
        || QFileInfo::exists(QDir::homePath() + QStringLiteral("/.local/share/omarchy/shell/plugins/notifications/Detect.js"));
    if (!hasOmarchyDetect)
        return false;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return false;

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"),
        QStringLiteral("GetServerInformation"));
    const QDBusMessage reply = bus.call(msg, QDBus::Block, 300);
    if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
        const QString serverName = reply.arguments().first().toString();
        cached = (serverName.compare(QLatin1String("quickshell"), Qt::CaseInsensitive) == 0);
    }
    return cached;
}

OtpNotificationPayload DesktopIntegration::buildOtpNotification(const QString &sender,
                                                                const QString &subject,
                                                                const QString &code,
                                                                bool omarchyAutoCopy) {
    OtpNotificationPayload payload;
    payload.summary = sender.trimmed().isEmpty()
                          ? tr("One-time code")
                          : sender.trimmed();

    const QString codeLine = tr("One-time code: %1").arg(code);
    const QString cleanSubject = subject.trimmed();
    payload.body = cleanSubject.isEmpty() ? codeLine : (codeLine + QLatin1Char('\n') + cleanSubject);

    payload.actions << QStringLiteral("default")
                    << tr("Open");

    const bool relyOnOmarchyCopy = omarchyAutoCopy && omarchyDetectMatches(payload.summary, payload.body, code);
    if (!relyOnOmarchyCopy) {
        payload.actions << QStringLiteral("copy_code")
                        << tr("Copy code");
    }
    payload.actions << QStringLiteral("copy_and_delete")
                    << tr("Copy & delete email");

    payload.hints.insert(QStringLiteral("category"), QStringLiteral("email.arrived"));
    payload.hints.insert(QStringLiteral("desktop-entry"), QStringLiteral("mailien"));
    payload.timeoutMs = 15000;
    return payload;
}

bool DesktopIntegration::copySensitiveToClipboard(const QString &text) {
    if (text.isEmpty())
        return false;

    if (!isOffscreenPlatform()
        && QGuiApplication::platformName().contains(QLatin1String("wayland"), Qt::CaseInsensitive)) {
        const QString wlCopy = QStandardPaths::findExecutable(QStringLiteral("wl-copy"));
        if (!wlCopy.isEmpty()
            && QProcess::startDetached(wlCopy, {QStringLiteral("--sensitive"), QStringLiteral("--"), text})) {
            return true;
        }
    }

    if (auto *cb = QGuiApplication::clipboard()) {
        cb->setText(text);
        return true;
    }
    return false;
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

void DesktopIntegration::notifyNewMail(const QString &summary, const QString &body, const QString &threadId) {
    QVariantMap hints;
    hints.insert(QStringLiteral("category"), QStringLiteral("email.arrived"));
    QStringList actions;
    if (!threadId.isEmpty()) {
        actions << QStringLiteral("default")
                << tr("Open");
    }
    sendDesktopNotification(summary, body, actions, hints, 5000, {}, threadId);
}

void DesktopIntegration::notifyOneTimeCode(const QString &sender,
                                           const QString &subject,
                                           const QString &code,
                                           const QString &threadId) {
    if (code.trimmed().isEmpty()) {
        notifyNewMail(sender, subject, threadId);
        return;
    }
    const OtpNotificationPayload payload = buildOtpNotification(
        sender, subject, code.trimmed(), isOmarchyNotificationServer());
    sendDesktopNotification(payload.summary, payload.body, payload.actions,
                            payload.hints, payload.timeoutMs, code.trimmed(), threadId);
}

void DesktopIntegration::notifyReminder(const QString &title, const QString &body) {
    QVariantMap hints;
    hints.insert(QStringLiteral("urgency"), QVariant::fromValue(static_cast<uchar>(2)));
    hints.insert(QStringLiteral("category"), QStringLiteral("x-kde.event"));
    hints.insert(QStringLiteral("desktop-entry"), QStringLiteral("mailien"));
    const QString summary = title.isEmpty() ? QStringLiteral("Calendar reminder") : title;
    sendDesktopNotification(summary, body, QStringList(), hints, 0);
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
