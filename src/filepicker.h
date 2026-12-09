#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>

class QWindow;

class FilePicker : public QObject {
    Q_OBJECT
public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    ~FilePicker() override = default;

    virtual void openFiles(QWindow *window, const QString &title, bool multiple,
                           const QStringList &filters,
                           std::function<void(const QStringList &paths)> callback) = 0;

    virtual void saveFile(QWindow *window, const QString &title, const QString &suggestedName,
                          std::function<void(const QString &path)> callback) = 0;
};
