#include "gmail_oauth.h"

#include <QCryptographicHash>
#include <QDesktopServices>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>

namespace {

QByteArray randomUrlSafeBytes(int len) {
    QByteArray raw(len, '\0');
    for (int i = 0; i < len; ++i)
        raw[i] = static_cast<char>(QRandomGenerator::global()->generate() & 0xFF);
    return raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
}

} // namespace

GmailOAuth::GmailOAuth(QObject *parent) : QObject(parent) {}

GmailOAuth::~GmailOAuth() {
    cancelAuthFlow();
}

bool GmailOAuth::parseClientJson(const QByteArray &jsonBytes, QString *clientId,
                                 QString *clientSecret, QString *errorOut) {
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject()) {
        if (errorOut)
            *errorOut = tr("Invalid Google OAuth JSON file.");
        return false;
    }
    const QJsonObject root = doc.object();
    QJsonObject inner = root.value("installed").toObject();
    if (inner.isEmpty())
        inner = root.value("web").toObject();
    if (inner.isEmpty())
        inner = root;

    const QString id = inner.value("client_id").toString().trimmed();
    const QString secret = inner.value("client_secret").toString().trimmed();
    if (id.isEmpty()) {
        if (errorOut)
            *errorOut = tr("Google OAuth JSON is missing client_id.");
        return false;
    }
    if (clientId)
        *clientId = id;
    if (clientSecret)
        *clientSecret = secret;
    return true;
}

void GmailOAuth::cancelAuthFlow() {
    if (m_loopback) {
        m_loopback->close();
        m_loopback->deleteLater();
        m_loopback = nullptr;
    }
}

void GmailOAuth::startAuthFlow(const QString &clientId, const QString &clientSecret,
                               bool includeCalendarContacts,
                               std::function<void(const GoogleOAuthResult &result)> cb,
                               bool openBrowser) {
    cancelAuthFlow();
    if (clientId.trimmed().isEmpty()) {
        cb({false, true, {}, {}, {}, {}, 0, tr("Google Cloud OAuth client ID is required.")});
        return;
    }

    m_loopback = new QTcpServer(this);
    if (!m_loopback->listen(QHostAddress::LocalHost, 0)) {
        const QString err = m_loopback->errorString();
        cancelAuthFlow();
        cb({false, false, {}, {}, {}, {}, 0, tr("Failed to start OAuth callback listener: %1").arg(err)});
        return;
    }

    const QString redirectUri = QString("http://127.0.0.1:%1/callback").arg(m_loopback->serverPort());
    const QString verifier = QString::fromLatin1(randomUrlSafeBytes(48));
    const QString challenge = QString::fromLatin1(
        QCryptographicHash::hash(verifier.toLatin1(), QCryptographicHash::Sha256)
            .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
    const QString state = QString::fromLatin1(randomUrlSafeBytes(24));

    QStringList scopes{
        "https://www.googleapis.com/auth/gmail.modify",
        "https://www.googleapis.com/auth/gmail.send",
        "https://www.googleapis.com/auth/gmail.settings.basic",
        "openid",
        "email",
        "profile",
    };
    if (includeCalendarContacts) {
        scopes << "https://www.googleapis.com/auth/calendar"
               << "https://www.googleapis.com/auth/contacts";
    }

    QUrl url(m_authEndpoint);
    QUrlQuery query;
    query.addQueryItem("client_id", clientId.trimmed());
    query.addQueryItem("redirect_uri", redirectUri);
    query.addQueryItem("response_type", "code");
    query.addQueryItem("scope", scopes.join(' '));
    query.addQueryItem("access_type", "offline");
    query.addQueryItem("prompt", "consent");
    query.addQueryItem("code_challenge", challenge);
    query.addQueryItem("code_challenge_method", "S256");
    query.addQueryItem("state", state);
    url.setQuery(query);

    auto sharedCb = std::make_shared<std::function<void(const GoogleOAuthResult &)>>(std::move(cb));

    connect(m_loopback, &QTcpServer::newConnection, this, [this, state, redirectUri, clientId, clientSecret, verifier, sharedCb] {
        while (m_loopback && m_loopback->hasPendingConnections()) {
            QTcpSocket *sock = m_loopback->nextPendingConnection();
            connect(sock, &QTcpSocket::readyRead, this, [this, sock, state, redirectUri, clientId, clientSecret, verifier, sharedCb] {
                const QByteArray req = sock->readAll();
                const QByteArray firstLine = req.split('\n').value(0).trimmed();
                const QByteArray pathPart = firstLine.split(' ').value(1);
                const QUrl reqUrl("http://127.0.0.1" + QString::fromLatin1(pathPart));
                const QUrlQuery q(reqUrl);

                if (reqUrl.path() != "/callback") {
                    sock->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
                    sock->disconnectFromHost();
                    return;
                }

                const QString errParam = q.queryItemValue("error");
                const QString code = q.queryItemValue("code");
                const QString gotState = q.queryItemValue("state");

                auto sendHtml = [sock](const QString &msg) {
                    const QByteArray html = QString(
                        "<!doctype html><html><body style='font-family:sans-serif;padding:40px'>"
                        "<h2>Mailien</h2><p>%1</p></body></html>")
                        .arg(msg.toHtmlEscaped())
                        .toUtf8();
                    sock->write("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
                                + QByteArray::number(html.size()) + "\r\nConnection: close\r\n\r\n" + html);
                    sock->flush();
                    sock->disconnectFromHost();
                };

                if (!errParam.isEmpty()) {
                    sendHtml(tr("Authorization cancelled or denied: %1").arg(errParam));
                    cancelAuthFlow();
                    (*sharedCb)({false, true, {}, {}, {}, {}, 0, tr("Google sign-in denied: %1").arg(errParam)});
                    return;
                }
                if (gotState != state || code.isEmpty()) {
                    sendHtml(tr("Invalid OAuth callback state."));
                    cancelAuthFlow();
                    (*sharedCb)({false, true, {}, {}, {}, {}, 0, tr("Google OAuth state mismatch.")});
                    return;
                }

                sendHtml(tr("Signed in to Google. You can close this browser tab and return to Mailien."));
                cancelAuthFlow();
                exchangeCode(code, redirectUri, clientId.trimmed(), clientSecret.trimmed(), verifier, *sharedCb);
            });
            connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
        }
    });

    emit authUrlGenerated(url.toString());
    if (openBrowser)
        QDesktopServices::openUrl(url);
}

void GmailOAuth::exchangeCode(const QString &code, const QString &redirectUri,
                              const QString &clientId, const QString &clientSecret,
                              const QString &verifier,
                              std::function<void(const GoogleOAuthResult &result)> cb) {
    QUrlQuery body;
    body.addQueryItem("code", code);
    body.addQueryItem("client_id", clientId);
    if (!clientSecret.isEmpty())
        body.addQueryItem("client_secret", clientSecret);
    body.addQueryItem("redirect_uri", redirectUri);
    body.addQueryItem("grant_type", "authorization_code");
    body.addQueryItem("code_verifier", verifier);

    QNetworkRequest req{QUrl(m_tokenEndpoint)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    req.setTransferTimeout(15000);

    QNetworkReply *reply = m_nam.post(req, body.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply, cb = std::move(cb)]() mutable {
        reply->deleteLater();
        const QByteArray raw = reply->readAll();
        const QJsonObject obj = QJsonDocument::fromJson(raw).object();
        if (reply->error() != QNetworkReply::NoError || obj.contains("error")) {
            const QString desc = obj.value("error_description").toString(obj.value("error").toString(reply->errorString()));
            cb({false, true, {}, {}, {}, {}, 0, desc});
            return;
        }
        GoogleOAuthResult res;
        res.ok = true;
        res.accessToken = obj.value("access_token").toString();
        res.refreshToken = obj.value("refresh_token").toString();
        res.expiresInSec = obj.value("expires_in").toInteger(3600);
        if (res.accessToken.isEmpty()) {
            cb({false, true, {}, {}, {}, {}, 0, tr("Google did not return an access token.")});
            return;
        }
        fetchUserInfo(std::move(res), std::move(cb));
    });
}

void GmailOAuth::fetchUserInfo(GoogleOAuthResult partial,
                               std::function<void(const GoogleOAuthResult &result)> cb) {
    QNetworkRequest req{QUrl(m_userInfoEndpoint)};
    req.setRawHeader("Authorization", "Bearer " + partial.accessToken.toUtf8());
    req.setTransferTimeout(10000);

    QNetworkReply *reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [reply, partial = std::move(partial), cb = std::move(cb)]() mutable {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonObject obj = QJsonDocument::fromJson(reply->readAll()).object();
            partial.email = obj.value("email").toString();
            partial.name = obj.value("name").toString();
        }
        cb(partial);
    });
}

void GmailOAuth::refreshAccessToken(const QString &clientId, const QString &clientSecret,
                                    const QString &refreshToken,
                                    std::function<void(const GoogleOAuthResult &result)> cb) {
    if (clientId.trimmed().isEmpty() || refreshToken.trimmed().isEmpty()) {
        cb({false, true, {}, {}, {}, {}, 0, tr("Missing Gmail OAuth credentials or refresh token.")});
        return;
    }
    QUrlQuery body;
    body.addQueryItem("client_id", clientId.trimmed());
    if (!clientSecret.isEmpty())
        body.addQueryItem("client_secret", clientSecret.trimmed());
    body.addQueryItem("refresh_token", refreshToken.trimmed());
    body.addQueryItem("grant_type", "refresh_token");

    QNetworkRequest req{QUrl(m_tokenEndpoint)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    req.setTransferTimeout(15000);

    QNetworkReply *reply = m_nam.post(req, body.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply, cb = std::move(cb)]() mutable {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        const QJsonObject obj = QJsonDocument::fromJson(raw).object();
        const QString errCode = obj.value("error").toString();
        if (status == 400 || status == 401 || errCode == "invalid_grant" || errCode == "unauthorized_client") {
            const QString desc = obj.value("error_description").toString(errCode.isEmpty() ? reply->errorString() : errCode);
            cb({false, true, {}, {}, {}, {}, 0, tr("Google sign-in expired (%1). Please reconnect Gmail.").arg(desc)});
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            m_nam.clearConnectionCache();
            cb({false, false, {}, {}, {}, {}, 0, reply->errorString()});
            return;
        }
        GoogleOAuthResult res;
        res.ok = true;
        res.accessToken = obj.value("access_token").toString();
        res.expiresInSec = obj.value("expires_in").toInteger(3600);
        if (res.accessToken.isEmpty()) {
            cb({false, true, {}, {}, {}, {}, 0, tr("Google token refresh returned no access token.")});
            return;
        }
        cb(res);
    });
}
