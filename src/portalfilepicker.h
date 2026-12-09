#pragma once

#include "filepicker.h"

#include <QDBusContext>
#include <QDBusObjectPath>
#include <QHash>

// XDG Desktop Portal FileChooser over D-Bus (org.freedesktop.portal.FileChooser).
// Follows Omacut's portal file picker pattern without QFileDialog fallbacks.
class PortalFilePicker : public FilePicker, protected QDBusContext {
    Q_OBJECT
public:
    explicit PortalFilePicker(QObject *parent = nullptr);

    void openFiles(QWindow *window, const QString &title, bool multiple,
                   const QStringList &filters,
                   std::function<void(const QStringList &paths)> callback) override;

    void saveFile(QWindow *window, const QString &title, const QString &suggestedName,
                  std::function<void(const QString &path)> callback) override;

private slots:
    void onPortalResponse(uint response, const QVariantMap &results);

private:
    static QString parentWindowId(QWindow *window);
    QString nextToken() const;

    QHash<QString, std::function<void(const QStringList &)>> m_pendingOpen;
    QHash<QString, std::function<void(const QString &)>> m_pendingSave;
    mutable int m_seq = 0;
};
