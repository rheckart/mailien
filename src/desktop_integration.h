#pragma once

#include <QLocalServer>
#include <QObject>
#include <QString>
#include <QStringList>

struct MailtoData {
    QStringList to;
    QStringList cc;
    QStringList bcc;
    QString subject;
    QString body;
    bool valid = false;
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
    static void notifyNewMail(const QString &summary, const QString &body);
    static void notifyReminder(const QString &title, const QString &body);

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
