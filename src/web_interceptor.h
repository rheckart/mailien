#pragma once

#include <QWebEngineUrlRequestInterceptor>
#include <atomic>

class MailUrlInterceptor : public QWebEngineUrlRequestInterceptor {
    Q_OBJECT
public:
    explicit MailUrlInterceptor(QObject *parent = nullptr)
        : QWebEngineUrlRequestInterceptor(parent) {}

    void setAllowRemote(bool allow) { m_allowRemote.store(allow, std::memory_order_relaxed); }
    bool allowRemote() const { return m_allowRemote.load(std::memory_order_relaxed); }

    void interceptRequest(QWebEngineUrlRequestInfo &info) override;

private:
    std::atomic<bool> m_allowRemote{false};
};
