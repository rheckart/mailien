#pragma once

#include <QObject>
#include <QString>

class QDBusServiceWatcher;
class StatusNotifierItemAdaptor;
class DBusMenuAdaptor;

// Native D-Bus StatusNotifierItem (org.kde.StatusNotifierItem at /StatusNotifierItem)
// and lightweight com.canonical.dbusmenu (at /MenuBar) implementation.
class TrayService : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool available READ isAvailable NOTIFY availableChanged)
    Q_PROPERTY(int unreadCount READ unreadCount WRITE setUnreadCount NOTIFY unreadCountChanged)

public:
    explicit TrayService(QObject *parent = nullptr);
    explicit TrayService(bool demoMode, QObject *parent = nullptr);
    ~TrayService() override;

    bool isAvailable() const { return m_available; }
    bool demoMode() const { return m_demoMode; }
    void setDemoMode(bool demoMode);

    int unreadCount() const { return m_unreadCount; }
    QString status() const { return m_status; }
    QString title() const { return m_title; }
    QString tooltipTitle() const { return m_tooltipTitle; }
    QString tooltipSubtitle() const { return m_tooltipSubtitle; }
    QString serviceName() const { return m_serviceName; }

public slots:
    bool start();
    void stop();
    void setUnreadCount(int count);
    void setTooltip(const QString &title, const QString &subtitle);

signals:
    void activateRequested();
    void composeRequested();
    void syncRequested();
    void quitRequested();
    void availableChanged(bool available);
    void unreadCountChanged(int count);

private:
    friend class StatusNotifierItemAdaptor;
    friend class DBusMenuAdaptor;

    void initAdaptors();
    void stopInternal(bool emitSignals);
    void registerWithWatcher();
    void setAvailable(bool available, bool emitSignal = true);
    static bool isOffscreenPlatform();

    bool m_demoMode = false;
    bool m_registered = false;
    bool m_available = false;
    bool m_hasCustomTooltip = false;
    int m_unreadCount = 0;

    QString m_serviceName;
    QString m_watcherOwner;
    QString m_status = QStringLiteral("Active");
    QString m_title = QStringLiteral("Mailien");
    QString m_tooltipTitle = QStringLiteral("Mailien");
    QString m_tooltipSubtitle;

    QObject *m_sniObject = nullptr;
    QObject *m_menuObject = nullptr;
    StatusNotifierItemAdaptor *m_sniAdaptor = nullptr;
    DBusMenuAdaptor *m_menuAdaptor = nullptr;
    QDBusServiceWatcher *m_watcher = nullptr;
};
