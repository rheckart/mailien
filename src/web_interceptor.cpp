#include "web_interceptor.h"

#include <QUrl>

void MailUrlInterceptor::interceptRequest(QWebEngineUrlRequestInfo &info) {
    const QString scheme = info.requestUrl().scheme().toLower();
    if (scheme == "data" || scheme == "qrc" || scheme == "about" || scheme == "blob")
        return;

    if (m_allowRemote.load(std::memory_order_acquire)
        && (scheme == "http" || scheme == "https")) {
        return;
    }

    // Block all remote http/https fetches until user explicitly consents,
    // and always block non-web schemes such as file://, ws://, or ftp://.
    info.block(true);
}
