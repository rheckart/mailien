#include "web_interceptor.h"

#include <QUrl>

void MailUrlInterceptor::interceptRequest(QWebEngineUrlRequestInfo &info) {
    if (m_allowRemote.load(std::memory_order_relaxed))
        return;

    const QString scheme = info.requestUrl().scheme().toLower();
    if (scheme == "data" || scheme == "qrc" || scheme == "about" || scheme == "blob")
        return;

    // Block all remote http/https/ws/ftp fetches until user explicitly consents.
    info.block(true);
}
