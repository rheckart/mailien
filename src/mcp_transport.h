#pragma once

#include "mcp_server.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QSocketNotifier>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>

class McpLocalSocketServer : public QObject {
    Q_OBJECT
public:
    explicit McpLocalSocketServer(McpServer *server, QObject *parent = nullptr);
    ~McpLocalSocketServer() override;

    static QString defaultSocketName();

    bool start(const QString &socketName = {});
    void stop();
    bool isRunning() const;
    QString socketName() const { return m_socketName; }

private:
    void onNewConnection();

    McpServer *m_mcp = nullptr;
    QLocalServer *m_server = nullptr;
    QString m_socketName;
};

class McpHttpServer : public QObject {
    Q_OBJECT
public:
    explicit McpHttpServer(McpServer *server, QObject *parent = nullptr);
    ~McpHttpServer() override;

    static QString generateBearerToken();

    void setBearerToken(const QString &token) { m_bearerToken = token; }
    QString bearerToken() const { return m_bearerToken; }

    bool start(quint16 port = 41937);
    void stop();
    bool isRunning() const;
    quint16 port() const;
    QString endpointUrl() const;

private:
    void onNewConnection();
    void handleHttpRequest(QTcpSocket *sock, const QByteArray &method, const QByteArray &path,
                           const QHash<QByteArray, QByteArray> &headers, const QByteArray &body);
    static void writeHttpResponse(QTcpSocket *sock, int statusCode, const QByteArray &statusText,
                                  const QByteArray &contentType, const QByteArray &body);
    static bool isAllowedOrigin(const QByteArray &origin);
    bool verifyBearerAuth(const QByteArray &authHeader) const;

    McpServer *m_mcp = nullptr;
    QTcpServer *m_tcp = nullptr;
    QString m_bearerToken;
};

class McpStdioTransport : public QObject {
    Q_OBJECT
public:
    explicit McpStdioTransport(McpServer *server, QObject *parent = nullptr);
    ~McpStdioTransport() override;

    void start();

signals:
    void finished();

private:
    void onStdinReadable();
    void processBuffer();
    void writeLine(const QByteArray &line);
    void maybeFinish();

    McpServer *m_mcp = nullptr;
    QSocketNotifier *m_notifier = nullptr;
    QByteArray m_buffer;
    int m_inFlight = 0;
    bool m_eof = false;
};

// Transparently proxies stdin/stdout JSON-RPC lines to a running Mailien instance's McpLocalSocketServer.
class McpStdioSocketBridge : public QObject {
    Q_OBJECT
public:
    explicit McpStdioSocketBridge(QObject *parent = nullptr);
    ~McpStdioSocketBridge() override;

    // Attempts to connect to an already-running Mailien MCP local socket within timeoutMs.
    bool connectAndStart(const QString &socketName = {}, int timeoutMs = 200);

signals:
    void finished();

private:
    void onStdinReadable();
    void onSocketReadable();
    void maybeFinish();

    QLocalSocket *m_sock = nullptr;
    QSocketNotifier *m_notifier = nullptr;
    QByteArray m_stdinBuf;
    QByteArray m_sockBuf;
    int m_pendingRequests = 0;
    bool m_stdinEof = false;
};
