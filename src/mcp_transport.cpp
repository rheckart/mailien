#include "mcp_transport.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QUrl>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

namespace {

constexpr qint64 kMaxHttpBodyBytes = 10 * 1024 * 1024; // 10 MB

bool writeAllFd(int fd, const QByteArray &data) {
    const char *ptr = data.constData();
    qsizetype remaining = data.size();
    while (remaining > 0) {
        const ssize_t n = ::write(fd, ptr, static_cast<size_t>(remaining));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        ptr += n;
        remaining -= n;
    }
    return true;
}

bool constantTimeEquals(const QByteArray &a, const QByteArray &b) {
    if (a.size() != b.size() || a.isEmpty())
        return false;
    unsigned char diff = 0;
    for (int i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a.at(i) ^ b.at(i));
    return diff == 0;
}

bool jsonMessageExpectsResponse(const QByteArray &line) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError)
        return true; // parse error returns an error response
    if (doc.isObject())
        return doc.object().contains(QStringLiteral("id"));
    if (doc.isArray()) {
        for (const auto &v : doc.array()) {
            if (!v.isObject() || v.toObject().contains(QStringLiteral("id")))
                return true;
        }
        return false;
    }
    return true;
}

} // namespace

// ---------- McpLocalSocketServer ----------

McpLocalSocketServer::McpLocalSocketServer(McpServer *server, QObject *parent)
    : QObject(parent), m_mcp(server) {}

McpLocalSocketServer::~McpLocalSocketServer() {
    stop();
}

QString McpLocalSocketServer::defaultSocketName() {
    return QStringLiteral("mailien-mcp-") + qEnvironmentVariable("USER", QStringLiteral("user"));
}

bool McpLocalSocketServer::start(const QString &socketName) {
    if (!m_mcp)
        return false;
    stop();

    m_socketName = socketName.isEmpty() ? defaultSocketName() : socketName;
    m_server = new QLocalServer(this);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    QLocalServer::removeServer(m_socketName);
    if (!m_server->listen(m_socketName)) {
        delete m_server;
        m_server = nullptr;
        return false;
    }
    connect(m_server, &QLocalServer::newConnection, this, &McpLocalSocketServer::onNewConnection);
    return true;
}

void McpLocalSocketServer::stop() {
    if (m_server) {
        m_server->close();
        delete m_server;
        m_server = nullptr;
    }
}

bool McpLocalSocketServer::isRunning() const {
    return m_server && m_server->isListening();
}

void McpLocalSocketServer::onNewConnection() {
    while (m_server && m_server->hasPendingConnections()) {
        QLocalSocket *sock = m_server->nextPendingConnection();
        auto buf = std::make_shared<QByteArray>();
        connect(sock, &QLocalSocket::readyRead, this, [this, sock, buf] {
            *buf += sock->readAll();
            while (true) {
                const int nl = buf->indexOf('\n');
                if (nl < 0)
                    break;
                const QByteArray line = buf->left(nl).trimmed();
                buf->remove(0, nl + 1);
                if (line.isEmpty())
                    continue;
                QPointer<QLocalSocket> weakSock(sock);
                m_mcp->handlePayload(line, [weakSock](const QByteArray &resp) {
                    if (!weakSock || resp.isEmpty())
                        return;
                    weakSock->write(resp + '\n');
                    weakSock->flush();
                });
            }
        });
        connect(sock, &QLocalSocket::disconnected, sock, &QLocalSocket::deleteLater);
    }
}

// ---------- McpHttpServer ----------

McpHttpServer::McpHttpServer(McpServer *server, QObject *parent)
    : QObject(parent), m_mcp(server) {}

McpHttpServer::~McpHttpServer() {
    stop();
}

QString McpHttpServer::generateBearerToken() {
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), raw.size() / 4);
    return QString::fromLatin1(raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

bool McpHttpServer::start(quint16 port) {
    if (!m_mcp)
        return false;
    stop();
    if (m_bearerToken.isEmpty())
        m_bearerToken = generateBearerToken();

    m_tcp = new QTcpServer(this);
    if (!m_tcp->listen(QHostAddress::LocalHost, port)) {
        delete m_tcp;
        m_tcp = nullptr;
        return false;
    }
    connect(m_tcp, &QTcpServer::newConnection, this, &McpHttpServer::onNewConnection);
    return true;
}

void McpHttpServer::stop() {
    if (m_tcp) {
        m_tcp->close();
        delete m_tcp;
        m_tcp = nullptr;
    }
}

bool McpHttpServer::isRunning() const {
    return m_tcp && m_tcp->isListening();
}

quint16 McpHttpServer::port() const {
    return m_tcp ? m_tcp->serverPort() : 0;
}

QString McpHttpServer::endpointUrl() const {
    if (!isRunning())
        return {};
    return QStringLiteral("http://127.0.0.1:%1/mcp").arg(port());
}

bool McpHttpServer::isAllowedOrigin(const QByteArray &origin) {
    if (origin.trimmed().isEmpty())
        return true;
    const QUrl url(QString::fromUtf8(origin.trimmed()));
    if (!url.isValid())
        return false;
    const QString host = url.host().toLower();
    return host == QLatin1String("127.0.0.1") || host == QLatin1String("localhost") || host == QLatin1String("::1");
}

bool McpHttpServer::verifyBearerAuth(const QByteArray &authHeader) const {
    if (m_bearerToken.isEmpty())
        return false;
    const QByteArray trimmed = authHeader.trimmed();
    if (!trimmed.startsWith("Bearer "))
        return false;
    const QByteArray provided = trimmed.mid(7).trimmed();
    return constantTimeEquals(provided, m_bearerToken.toUtf8());
}

void McpHttpServer::writeHttpResponse(QTcpSocket *sock, int statusCode, const QByteArray &statusText,
                                      const QByteArray &contentType, const QByteArray &body) {
    if (!sock || sock->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray resp;
    resp += "HTTP/1.1 " + QByteArray::number(statusCode) + " " + statusText + "\r\n";
    if (!contentType.isEmpty())
        resp += "Content-Type: " + contentType + "\r\n";
    resp += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    resp += "Cache-Control: no-store\r\n";
    resp += "Connection: close\r\n";
    resp += "\r\n";
    resp += body;
    sock->write(resp);
    sock->flush();
    sock->disconnectFromHost();
}

void McpHttpServer::onNewConnection() {
    while (m_tcp && m_tcp->hasPendingConnections()) {
        QTcpSocket *sock = m_tcp->nextPendingConnection();
        struct ConnState {
            QByteArray buffer;
            bool handled = false;
        };
        auto st = std::make_shared<ConnState>();
        connect(sock, &QTcpSocket::readyRead, this, [this, sock, st] {
            if (st->handled)
                return;
            st->buffer += sock->readAll();
            if (st->buffer.size() > kMaxHttpBodyBytes + 65536) {
                st->handled = true;
                writeHttpResponse(sock, 413, "Payload Too Large", "application/json",
                                  R"({"error":"Payload too large"})");
                return;
            }

            const int headerEnd = st->buffer.indexOf("\r\n\r\n");
            if (headerEnd < 0)
                return;

            const QByteArray headerBlock = st->buffer.left(headerEnd);
            const QList<QByteArray> lines = headerBlock.split('\n');
            if (lines.isEmpty()) {
                st->handled = true;
                writeHttpResponse(sock, 400, "Bad Request", "application/json", R"({"error":"Bad request"})");
                return;
            }

            const QList<QByteArray> reqLine = lines.first().trimmed().split(' ');
            if (reqLine.size() < 2) {
                st->handled = true;
                writeHttpResponse(sock, 400, "Bad Request", "application/json", R"({"error":"Malformed request line"})");
                return;
            }
            const QByteArray method = reqLine.at(0).toUpper();
            const QByteArray rawTarget = reqLine.at(1);
            const int qIdx = rawTarget.indexOf('?');
            const QByteArray path = (qIdx >= 0) ? rawTarget.left(qIdx) : rawTarget;

            QHash<QByteArray, QByteArray> headers;
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines.at(i).trimmed();
                const int colon = line.indexOf(':');
                if (colon > 0)
                    headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
            }

            qint64 contentLength = 0;
            if (headers.contains("content-length")) {
                bool ok = false;
                contentLength = headers.value("content-length").toLongLong(&ok);
                if (!ok || contentLength < 0 || contentLength > kMaxHttpBodyBytes) {
                    st->handled = true;
                    writeHttpResponse(sock, 400, "Bad Request", "application/json",
                                      R"({"error":"Invalid Content-Length"})");
                    return;
                }
            }

            const qint64 bodyStart = headerEnd + 4;
            if (st->buffer.size() - bodyStart < contentLength)
                return; // wait for remaining body bytes

            st->handled = true;
            const QByteArray body = st->buffer.mid(bodyStart, contentLength);
            handleHttpRequest(sock, method, path, headers, body);
        });
        connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
    }
}

void McpHttpServer::handleHttpRequest(QTcpSocket *sock, const QByteArray &method, const QByteArray &path,
                                      const QHash<QByteArray, QByteArray> &headers, const QByteArray &body) {
    if (!isAllowedOrigin(headers.value("origin"))) {
        writeHttpResponse(sock, 403, "Forbidden", "application/json",
                          R"({"error":"Cross-origin requests are forbidden"})");
        return;
    }

    if (method == "GET" && path == "/health") {
        const QJsonObject health{
            {QStringLiteral("status"), QStringLiteral("ok")},
            {QStringLiteral("server"), QStringLiteral("mailien")},
            {QStringLiteral("version"), QStringLiteral(MAILIEN_VERSION)}};
        writeHttpResponse(sock, 200, "OK", "application/json",
                          QJsonDocument(health).toJson(QJsonDocument::Compact));
        return;
    }

    if (path != "/mcp") {
        writeHttpResponse(sock, 404, "Not Found", "application/json", R"({"error":"Not found"})");
        return;
    }

    if (!verifyBearerAuth(headers.value("authorization"))) {
        writeHttpResponse(sock, 401, "Unauthorized", "application/json",
                          R"({"error":"Missing or invalid Bearer token"})");
        return;
    }

    if (method == "DELETE") {
        writeHttpResponse(sock, 204, "No Content", {}, {});
        return;
    }

    if (method != "POST") {
        writeHttpResponse(sock, 405, "Method Not Allowed", "application/json",
                          R"({"error":"Use POST /mcp with JSON-RPC 2.0 body"})");
        return;
    }

    QPointer<QTcpSocket> weakSock(sock);
    m_mcp->handlePayload(body, [weakSock](const QByteArray &resp) {
        if (!weakSock)
            return;
        if (resp.isEmpty())
            writeHttpResponse(weakSock, 202, "Accepted", {}, {});
        else
            writeHttpResponse(weakSock, 200, "OK", "application/json", resp);
    });
}

// ---------- McpStdioTransport ----------

McpStdioTransport::McpStdioTransport(McpServer *server, QObject *parent)
    : QObject(parent), m_mcp(server) {}

McpStdioTransport::~McpStdioTransport() {
    if (m_notifier) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
}

void McpStdioTransport::start() {
    const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0)
        ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    m_notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &McpStdioTransport::onStdinReadable);
}

void McpStdioTransport::onStdinReadable() {
    char chunk[16384];
    while (true) {
        const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (n > 0) {
            m_buffer.append(chunk, static_cast<qsizetype>(n));
        } else if (n == 0) {
            m_eof = true;
            if (m_notifier)
                m_notifier->setEnabled(false);
            break;
        } else {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            m_eof = true;
            if (m_notifier)
                m_notifier->setEnabled(false);
            break;
        }
    }
    processBuffer();
    maybeFinish();
}

void McpStdioTransport::processBuffer() {
    while (true) {
        const int nl = m_buffer.indexOf('\n');
        if (nl < 0)
            break;
        const QByteArray line = m_buffer.left(nl).trimmed();
        m_buffer.remove(0, nl + 1);
        if (line.isEmpty())
            continue;

        ++m_inFlight;
        QPointer<McpStdioTransport> self(this);
        m_mcp->handlePayload(line, [self](const QByteArray &resp) {
            if (!self)
                return;
            if (!resp.isEmpty())
                self->writeLine(resp);
            --self->m_inFlight;
            self->maybeFinish();
        });
    }

    // Handle trailing JSON without a final newline when stdin hits EOF.
    if (m_eof && !m_buffer.trimmed().isEmpty()) {
        const QByteArray line = m_buffer.trimmed();
        m_buffer.clear();
        ++m_inFlight;
        QPointer<McpStdioTransport> self(this);
        m_mcp->handlePayload(line, [self](const QByteArray &resp) {
            if (!self)
                return;
            if (!resp.isEmpty())
                self->writeLine(resp);
            --self->m_inFlight;
            self->maybeFinish();
        });
    }
}

void McpStdioTransport::writeLine(const QByteArray &line) {
    QByteArray out = line;
    out.append('\n');
    writeAllFd(STDOUT_FILENO, out);
}

void McpStdioTransport::maybeFinish() {
    if (m_eof && m_inFlight <= 0)
        emit finished();
}

// ---------- McpStdioSocketBridge ----------

McpStdioSocketBridge::McpStdioSocketBridge(QObject *parent)
    : QObject(parent) {}

McpStdioSocketBridge::~McpStdioSocketBridge() {
    if (m_notifier) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
    if (m_sock) {
        m_sock->disconnectFromServer();
        delete m_sock;
        m_sock = nullptr;
    }
}

bool McpStdioSocketBridge::connectAndStart(const QString &socketName, int timeoutMs) {
    const QString name = socketName.isEmpty() ? McpLocalSocketServer::defaultSocketName() : socketName;
    m_sock = new QLocalSocket(this);
    m_sock->connectToServer(name);
    if (!m_sock->waitForConnected(timeoutMs)) {
        delete m_sock;
        m_sock = nullptr;
        return false;
    }

    connect(m_sock, &QLocalSocket::readyRead, this, &McpStdioSocketBridge::onSocketReadable);
    connect(m_sock, &QLocalSocket::disconnected, this, &McpStdioSocketBridge::finished);

    const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0)
        ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    m_notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &McpStdioSocketBridge::onStdinReadable);
    return true;
}

void McpStdioSocketBridge::onStdinReadable() {
    char chunk[16384];
    while (true) {
        const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (n > 0) {
            m_stdinBuf.append(chunk, static_cast<qsizetype>(n));
        } else if (n == 0) {
            m_stdinEof = true;
            if (m_notifier)
                m_notifier->setEnabled(false);
            break;
        } else {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            m_stdinEof = true;
            if (m_notifier)
                m_notifier->setEnabled(false);
            break;
        }
    }

    while (true) {
        const int nl = m_stdinBuf.indexOf('\n');
        if (nl < 0)
            break;
        const QByteArray line = m_stdinBuf.left(nl).trimmed();
        m_stdinBuf.remove(0, nl + 1);
        if (line.isEmpty())
            continue;
        if (jsonMessageExpectsResponse(line))
            ++m_pendingRequests;
        m_sock->write(line + '\n');
    }
    if (m_stdinEof && !m_stdinBuf.trimmed().isEmpty()) {
        const QByteArray line = m_stdinBuf.trimmed();
        m_stdinBuf.clear();
        if (jsonMessageExpectsResponse(line))
            ++m_pendingRequests;
        m_sock->write(line + '\n');
    }
    m_sock->flush();
    maybeFinish();
}

void McpStdioSocketBridge::onSocketReadable() {
    m_sockBuf += m_sock->readAll();
    while (true) {
        const int nl = m_sockBuf.indexOf('\n');
        if (nl < 0)
            break;
        const QByteArray line = m_sockBuf.left(nl);
        m_sockBuf.remove(0, nl + 1);
        if (!line.trimmed().isEmpty()) {
            writeAllFd(STDOUT_FILENO, line + '\n');
            if (m_pendingRequests > 0)
                --m_pendingRequests;
        }
    }
    maybeFinish();
}

void McpStdioSocketBridge::maybeFinish() {
    if (m_stdinEof && m_pendingRequests <= 0)
        emit finished();
}
