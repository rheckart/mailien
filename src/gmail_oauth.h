#pragma once

#include <QNetworkAccessManager>
#include <QObject>
#include <QString>
#include <QTcpServer>
#include <functional>

struct GoogleOAuthResult {
    bool ok = false;
    bool authError = false;
    QString email;
    QString name;
    QString accessToken;
    QString refreshToken;
    qint64 expiresInSec = 0;
    QString errorText;
};

class GmailOAuth : public QObject {
    Q_OBJECT
public:
    explicit GmailOAuth(QObject *parent = nullptr);
    ~GmailOAuth() override;

    static bool parseClientJson(const QByteArray &jsonBytes, QString *clientId,
                                QString *clientSecret, QString *errorOut = nullptr);

    void setTokenEndpoint(const QString &url) { m_tokenEndpoint = url; }
    void setAuthEndpoint(const QString &url) { m_authEndpoint = url; }
    void setUserInfoEndpoint(const QString &url) { m_userInfoEndpoint = url; }

    void startAuthFlow(const QString &clientId, const QString &clientSecret,
                       bool includeCalendarContacts,
                       std::function<void(const GoogleOAuthResult &result)> cb,
                       bool openBrowser = true);

    void cancelAuthFlow();
    void resetConnections() { m_nam.clearConnectionCache(); }

    void refreshAccessToken(const QString &clientId, const QString &clientSecret,
                            const QString &refreshToken,
                            std::function<void(const GoogleOAuthResult &result)> cb);

signals:
    void authUrlGenerated(const QString &url);

private:
    void exchangeCode(const QString &code, const QString &redirectUri,
                      const QString &clientId, const QString &clientSecret,
                      const QString &verifier,
                      std::function<void(const GoogleOAuthResult &result)> cb);
    void fetchUserInfo(GoogleOAuthResult partial,
                       std::function<void(const GoogleOAuthResult &result)> cb);

    QNetworkAccessManager m_nam;
    QTcpServer *m_loopback = nullptr;
    QString m_authEndpoint = "https://accounts.google.com/o/oauth2/v2/auth";
    QString m_tokenEndpoint = "https://oauth2.googleapis.com/token";
    QString m_userInfoEndpoint = "https://www.googleapis.com/oauth2/v3/userinfo";
};
