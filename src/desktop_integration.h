#pragma once

#include <QHash>
#include <QLocalServer>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

struct MailtoData {
    QStringList to;
    QStringList cc;
    QStringList bcc;
    QString subject;
    QString body;
    bool valid = false;
};

struct OtpNotificationPayload {
    QString summary;
    QString body;
    QStringList actions;
    QVariantMap hints;
    int timeoutMs = 15000;
};

class DesktopNotificationRouter : public QObject {
    Q_OBJECT
public:
    explicit DesktopNotificationRouter(QObject *parent = nullptr);

    void ensureConnected();
    void trackNotification(uint id, const QString &code, const QString &threadId);
    void handleAction(uint id, const QString &actionKey);
    void handleClosed(uint id, uint reason);
    void clearForTest();

signals:
    void otpCodeCopied(const QString &code, const QString &threadId);
    void otpCopyAndTrashRequested(const QString &code, const QString &threadId);
    void openThreadRequested(const QString &threadId);

private slots:
    void onNotificationActionInvoked(uint id, const QString &actionKey);
    void onNotificationClosed(uint id, uint reason);

private:
    struct PendingNotification {
        QString code;
        QString threadId;
    };

    bool m_connected = false;
    QHash<uint, PendingNotification> m_pending;
    QList<uint> m_order;
};

class DesktopIntegration : public QObject {
    Q_OBJECT
public:
    explicit DesktopIntegration(QObject *parent = nullptr);
    ~DesktopIntegration() override;

    static MailtoData parseMailtoUri(const QString &uri);

    // Single-instance IPC
    bool startInstanceServer(const QString &socketName = {});
    static bool sendToRunningInstance(const QString &argument, const QString &socketName = {});

    // Desktop Notifications (org.freedesktop.Notifications)
    static DesktopNotificationRouter *notificationRouter();
    static bool isOmarchyNotificationServer();
    static OtpNotificationPayload buildOtpNotification(const QString &sender,
                                                       const QString &subject,
                                                       const QString &code,
                                                       bool omarchyAutoCopy);
    static void notifyNewMail(const QString &summary, const QString &body, const QString &threadId = {});
    static void notifyOneTimeCode(const QString &sender,
                                  const QString &subject,
                                  const QString &code,
                                  const QString &threadId = {});
    static void notifyReminder(const QString &title, const QString &body);

    // Clipboard helper that works reliably on Wayland even when Mailien is unfocused/in tray.
    static bool copySensitiveToClipboard(const QString &text);

    // Default mail client + Hyprland bindings.lua management
    static bool isDefaultMailClient(const QString &bindingsPath = {}, bool checkXdg = true);
    static bool setDefaultMailClient(bool enabled, const QString &bindingsPath = {},
                                     bool runXdgMime = true, QString *errorOut = nullptr);

    // QtWebEngine Chromium flags with software compositing default (preserves user overrides)
    static QString webEngineChromiumFlags(const QString &existingFlags);

signals:
    void launchRequested(const QString &argument);

private:
    QLocalServer *m_server = nullptr;
};
