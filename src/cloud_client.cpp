#include "cloud_client.h"
#include "db_store.h"
#include "secret_store.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QSysInfo>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <algorithm>

namespace {

constexpr const char *kDeviceIdSettingKey = "mailien_cloud_device_id";
constexpr const char *kUserIdSettingKey = "mailien_cloud_user_id";
constexpr const char *kEmailSettingKey = "mailien_cloud_email";

constexpr const char *kSecretAccessToken = "mailien_cloud_access_token";
constexpr const char *kSecretRefreshToken = "mailien_cloud_refresh_token";
constexpr const char *kSecretSyncMasterKey = "mailien_sync_master_key";
constexpr const char *kSecretSyncKdfSalt = "mailien_sync_kdf_salt";

qint64 parseEpochSec(const QJsonValue &v) {
    if (v.isNull() || v.isUndefined())
        return 0;
    if (v.isDouble())
        return v.toInteger(0);
    if (v.isString()) {
        const QString s = v.toString().trimmed();
        if (s.isEmpty())
            return 0;
        bool ok = false;
        const qint64 num = s.toLongLong(&ok);
        if (ok)
            return num;
        const QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
        if (dt.isValid())
            return dt.toSecsSinceEpoch();
        const QDateTime dtNoMs = QDateTime::fromString(s, Qt::ISODate);
        if (dtNoMs.isValid())
            return dtNoMs.toSecsSinceEpoch();
    }
    return 0;
}

qint64 parseEpochMs(const QJsonValue &v) {
    if (v.isNull() || v.isUndefined())
        return 0;
    if (v.isDouble())
        return v.toInteger(0);
    if (v.isString()) {
        const QString s = v.toString().trimmed();
        if (s.isEmpty())
            return 0;
        bool ok = false;
        const qint64 num = s.toLongLong(&ok);
        if (ok)
            return num;
        const QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
        if (dt.isValid())
            return dt.toMSecsSinceEpoch();
        const QDateTime dtNoMs = QDateTime::fromString(s, Qt::ISODate);
        if (dtNoMs.isValid())
            return dtNoMs.toMSecsSinceEpoch();
    }
    return 0;
}

QString extractSubFromJwt(const QString &jwt) {
    const QStringList parts = jwt.split(QLatin1Char('.'));
    if (parts.size() != 3)
        return {};
    const QByteArray payload = QByteArray::fromBase64(parts.at(1).toLatin1(), QByteArray::Base64UrlEncoding);
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject())
        return {};
    return doc.object().value(QStringLiteral("sub")).toString().trimmed();
}

CloudSyncSnapshot parseSnapshotObj(const QJsonObject &obj) {
    CloudSyncSnapshot snap;
    if (obj.isEmpty() || obj.value(QStringLiteral("ciphertext_b64")).toString().isEmpty())
        return snap;
    snap.present = true;
    snap.seq = obj.value(QStringLiteral("seq")).toInteger(0);
    snap.schemaVersion = obj.value(QStringLiteral("schema_version")).toInt(1);
    snap.keyVersion = obj.value(QStringLiteral("key_version")).toInt(1);
    snap.alg = obj.value(QStringLiteral("alg")).toString();
    snap.nonce = QByteArray::fromBase64(obj.value(QStringLiteral("nonce_b64")).toString().toLatin1());
    snap.ciphertext = QByteArray::fromBase64(obj.value(QStringLiteral("ciphertext_b64")).toString().toLatin1());
    snap.updatedAt = parseEpochMs(obj.value(QStringLiteral("updated_at")));
    return snap;
}

QList<CloudSyncDelta> parseDeltasArray(const QJsonArray &arr) {
    QList<CloudSyncDelta> out;
    out.reserve(arr.size());
    for (const auto &v : arr) {
        if (!v.isObject())
            continue;
        const QJsonObject o = v.toObject();
        CloudSyncDelta d;
        d.seq = o.value(QStringLiteral("seq")).toInteger(0);
        d.deviceId = o.value(QStringLiteral("device_id")).toString();
        d.schemaVersion = o.value(QStringLiteral("schema_version")).toInt(1);
        d.keyVersion = o.value(QStringLiteral("key_version")).toInt(1);
        d.alg = o.value(QStringLiteral("alg")).toString();
        d.nonce = QByteArray::fromBase64(o.value(QStringLiteral("nonce_b64")).toString().toLatin1());
        d.ciphertext = QByteArray::fromBase64(o.value(QStringLiteral("ciphertext_b64")).toString().toLatin1());
        d.createdAt = parseEpochMs(o.value(QStringLiteral("created_at")));
        out.append(d);
    }
    return out;
}

QByteArray headerValue(const QList<QPair<QByteArray, QByteArray>> &headers, const QByteArray &nameLower) {
    for (const auto &pair : headers) {
        if (pair.first.toLower() == nameLower)
            return pair.second.trimmed();
    }
    return {};
}

} // namespace

CloudClient::CloudClient(DbStore *db, SecretStore *secrets, QObject *parent)
    : QObject(parent), m_db(db), m_secrets(secrets) {
    const QString envUrl = qEnvironmentVariable("MAILIEN_CLOUD_API_URL").trimmed();
    if (!envUrl.isEmpty()) {
        m_baseUrlEnvOverridden = true;
        setBaseUrl(envUrl);
    } else {
        m_baseUrlEnvOverridden = false;
        const QString savedUrl = m_db ? m_db->setting(QString::fromLatin1(kApiUrlSettingKey)).trimmed() : QString();
        const QString normalized = normalizeApiUrl(savedUrl);
        m_baseUrl = normalized.isEmpty() ? QString::fromLatin1(kDefaultBaseUrl) : normalized;
    }

    m_checkoutTimer.setSingleShot(true);
    connect(&m_checkoutTimer, &QTimer::timeout, this, &CloudClient::runCheckoutPollTick);

    ensureDeviceId();
    loadPersistedState();
}

QString CloudClient::normalizeApiUrl(const QString &raw, QString *errorOut) {
    if (errorOut)
        errorOut->clear();

    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty())
        return QString::fromLatin1(kDefaultBaseUrl);

    if (trimmed.contains(QLatin1Char(' ')) || trimmed.contains(QLatin1Char('\t'))
        || trimmed.contains(QLatin1Char('\n')) || trimmed.contains(QLatin1Char('\r'))) {
        if (errorOut)
            *errorOut = tr("Enter a valid http:// or https:// server URL.");
        return {};
    }

    QUrl url(trimmed, QUrl::StrictMode);
    if (!url.isValid()) {
        if (errorOut)
            *errorOut = tr("Enter a valid http:// or https:// server URL.");
        return {};
    }

    const QString scheme = url.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) {
        if (errorOut)
            *errorOut = tr("Server URL must use http:// or https://.");
        return {};
    }

    if (!url.userInfo().isEmpty() || !url.userName().isEmpty() || !url.password().isEmpty()
        || url.authority(QUrl::FullyEncoded).contains(QLatin1Char('@'))) {
        if (errorOut)
            *errorOut = tr("Server URL must not include a username or password.");
        return {};
    }

    if (url.host().trimmed().isEmpty() || url.port() == 0) {
        if (errorOut)
            *errorOut = tr("Server URL must include a valid hostname or IP address.");
        return {};
    }

    if (url.hasQuery() || url.hasFragment()) {
        if (errorOut)
            *errorOut = tr("Server URL must not include a query string or fragment.");
        return {};
    }

    QString path = url.path();
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    url.setScheme(scheme);
    url.setPath(path);
    return url.toString(QUrl::FullyEncoded);
}

void CloudClient::setBaseUrl(const QString &url) {
    QString trimmed = url.trimmed();
    while (trimmed.endsWith(QLatin1Char('/')))
        trimmed.chop(1);
    if (trimmed.isEmpty())
        trimmed = QString::fromLatin1(kDefaultBaseUrl);
    if (m_baseUrl == trimmed)
        return;
    m_baseUrl = trimmed;
    emit baseUrlChanged();
}

bool CloudClient::updateBaseUrl(const QString &url, QString *errorOut) {
    if (errorOut)
        errorOut->clear();

    if (m_baseUrlEnvOverridden) {
        if (errorOut)
            *errorOut = tr("Server URL is overridden by the MAILIEN_CLOUD_API_URL environment variable.");
        return false;
    }

    const QString normalized = normalizeApiUrl(url, errorOut);
    if (normalized.isEmpty())
        return false;

    const bool urlChanged = (normalized != m_baseUrl);
    const bool hadCloudState = isSignedIn() || !m_userId.isEmpty() || hasSyncMasterKey()
                               || !m_email.isEmpty() || m_syncLatestSeq > 0;

    m_baseUrl = normalized;

    if (m_db) {
        const QString persisted = (normalized == QLatin1String(kDefaultBaseUrl)) ? QString() : normalized;
        m_db->setSetting(QString::fromLatin1(kApiUrlSettingKey), persisted);
    }

    if (urlChanged)
        emit baseUrlChanged();
    if (urlChanged && hadCloudState)
        clearAllCloudState();
    else
        emit accountStateChanged();
    return true;
}

void CloudClient::ensureDeviceId() {
    if (m_db)
        m_deviceId = m_db->setting(QString::fromLatin1(kDeviceIdSettingKey)).trimmed();
    if (m_deviceId.isEmpty()) {
        m_deviceId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (m_db)
            m_db->setSetting(QString::fromLatin1(kDeviceIdSettingKey), m_deviceId);
    }
}

void CloudClient::loadPersistedState() {
    const QString acct = QString::fromLatin1(kSecretAccountId);
    if (m_secrets) {
        m_accessToken = m_secrets->loadSecret(acct, QString::fromLatin1(kSecretAccessToken)).trimmed();
        m_refreshToken = m_secrets->loadSecret(acct, QString::fromLatin1(kSecretRefreshToken)).trimmed();

        const QString mskB64 = m_secrets->loadSecret(acct, QString::fromLatin1(kSecretSyncMasterKey)).trimmed();
        if (!mskB64.isEmpty())
            m_syncMasterKey = QByteArray::fromBase64(mskB64.toLatin1());

        const QString saltB64 = m_secrets->loadSecret(acct, QString::fromLatin1(kSecretSyncKdfSalt)).trimmed();
        if (!saltB64.isEmpty())
            m_syncKdfSalt = QByteArray::fromBase64(saltB64.toLatin1());
    }
    if (m_db) {
        m_userId = m_db->setting(QString::fromLatin1(kUserIdSettingKey)).trimmed();
        m_email = m_db->setting(QString::fromLatin1(kEmailSettingKey)).trimmed();
    }
    if (m_userId.isEmpty() && !m_accessToken.isEmpty())
        m_userId = extractSubFromJwt(m_accessToken);
}

bool CloudClient::isSignedIn() const {
    return !m_refreshToken.isEmpty() || !m_accessToken.isEmpty();
}

bool CloudClient::isProEntitled() const {
    if (m_subscriptionStatus == QLatin1String("active")
        || m_subscriptionStatus == QLatin1String("trialing")) {
        return true;
    }
    if (m_subscriptionStatus == QLatin1String("past_due") && m_graceUntil > 0) {
        return QDateTime::currentSecsSinceEpoch() < m_graceUntil;
    }
    return false;
}

bool CloudClient::canWriteSync() const {
    return isProEntitled();
}

bool CloudClient::canReadSync() const {
    if (isProEntitled())
        return true;
    if (m_subscriptionStatus == QLatin1String("canceled")
        || m_subscriptionStatus == QLatin1String("unpaid")
        || m_subscriptionStatus == QLatin1String("past_due")) {
        const qint64 windowStart = std::max(m_currentPeriodEnd, m_graceUntil);
        if (windowStart > 0) {
            constexpr qint64 kReadWindowSec = 30LL * 86400LL;
            return QDateTime::currentSecsSinceEpoch() < (windowStart + kReadWindowSec);
        }
    }
    return false;
}

bool CloudClient::saveSyncMasterKey(const QByteArray &msk, const QByteArray &salt) {
    if (msk.size() != 32 || salt.size() != 16 || !m_secrets)
        return false;
    const QString acct = QString::fromLatin1(kSecretAccountId);
    const QString mskB64 = QString::fromLatin1(msk.toBase64());
    const QString saltB64 = QString::fromLatin1(salt.toBase64());
    if (!m_secrets->storeSecret(acct, QString::fromLatin1(kSecretSyncMasterKey), mskB64))
        return false;
    if (!m_secrets->storeSecret(acct, QString::fromLatin1(kSecretSyncKdfSalt), saltB64))
        return false;
    m_syncMasterKey = msk;
    m_syncKdfSalt = salt;
    emit accountStateChanged();
    return true;
}

bool CloudClient::clearSyncMasterKey() {
    m_syncMasterKey.clear();
    m_syncKdfSalt.clear();
    bool ok = true;
    if (m_secrets) {
        const QString acct = QString::fromLatin1(kSecretAccountId);
        ok = m_secrets->deleteSecret(acct, QString::fromLatin1(kSecretSyncMasterKey)) && ok;
        ok = m_secrets->deleteSecret(acct, QString::fromLatin1(kSecretSyncKdfSalt)) && ok;
    }
    emit accountStateChanged();
    return ok;
}

void CloudClient::applyAuthResponse(const QJsonObject &root) {
    const QString prevUserId = m_userId;
    const bool wasSignedIn = isSignedIn();

    const QString newAccess = root.value(QStringLiteral("access_token")).toString().trimmed();
    const QString newRefresh = root.value(QStringLiteral("refresh_token")).toString().trimmed();
    const QJsonObject userObj = root.value(QStringLiteral("user")).toObject();

    if (!newAccess.isEmpty())
        m_accessToken = newAccess;
    if (!newRefresh.isEmpty())
        m_refreshToken = newRefresh;

    if (m_secrets) {
        const QString acct = QString::fromLatin1(kSecretAccountId);
        if (!newAccess.isEmpty())
            m_secrets->storeSecret(acct, QString::fromLatin1(kSecretAccessToken), m_accessToken);
        if (!newRefresh.isEmpty())
            m_secrets->storeSecret(acct, QString::fromLatin1(kSecretRefreshToken), m_refreshToken);
    }

    if (!userObj.isEmpty()) {
        const QString uid = userObj.value(QStringLiteral("id")).toString().trimmed();
        if (!uid.isEmpty())
            m_userId = uid;
        const QString em = userObj.value(QStringLiteral("email")).toString().trimmed();
        if (!em.isEmpty())
            m_email = em;
        if (userObj.contains(QStringLiteral("plan")))
            m_plan = userObj.value(QStringLiteral("plan")).toString(QStringLiteral("free"));
        if (userObj.contains(QStringLiteral("status")))
            m_subscriptionStatus = userObj.value(QStringLiteral("status")).toString(QStringLiteral("inactive"));
        if (userObj.contains(QStringLiteral("current_period_end")))
            m_currentPeriodEnd = parseEpochSec(userObj.value(QStringLiteral("current_period_end")));
        if (userObj.contains(QStringLiteral("grace_until")))
            m_graceUntil = parseEpochSec(userObj.value(QStringLiteral("grace_until")));
    }
    if (m_userId.isEmpty() && !m_accessToken.isEmpty())
        m_userId = extractSubFromJwt(m_accessToken);

    // If a different user signed in on this device, drop any previous user's sync key material.
    if (!prevUserId.isEmpty() && !m_userId.isEmpty() && prevUserId != m_userId) {
        clearSyncMasterKey();
    }

    if (m_db) {
        m_db->setSetting(QString::fromLatin1(kUserIdSettingKey), m_userId);
        m_db->setSetting(QString::fromLatin1(kEmailSettingKey), m_email);
    }

    if (wasSignedIn != isSignedIn() || prevUserId != m_userId)
        emit authChanged();
    emit accountStateChanged();
}

void CloudClient::clearAuthTokensOnly() {
    const bool wasSignedIn = isSignedIn();
    m_accessToken.clear();
    m_refreshToken.clear();
    if (m_secrets) {
        const QString acct = QString::fromLatin1(kSecretAccountId);
        m_secrets->deleteSecret(acct, QString::fromLatin1(kSecretAccessToken));
        m_secrets->deleteSecret(acct, QString::fromLatin1(kSecretRefreshToken));
    }
    stopCheckoutPolling();
    if (wasSignedIn)
        emit authChanged();
    emit accountStateChanged();
}

void CloudClient::clearAllCloudState() {
    const bool wasSignedIn = isSignedIn();
    stopCheckoutPolling();

    m_accessToken.clear();
    m_refreshToken.clear();
    m_syncMasterKey.clear();
    m_syncKdfSalt.clear();

    m_userId.clear();
    m_email.clear();
    m_plan = QStringLiteral("free");
    m_subscriptionStatus = QStringLiteral("inactive");
    m_cancelAtPeriodEnd = false;
    m_currentPeriodEnd = 0;
    m_graceUntil = 0;
    m_aiUsageUsed = 0;
    m_aiUsageLimit = 0;
    m_aiUsagePeriod.clear();
    m_syncLatestSeq = 0;
    m_syncKeyVersion = 1;
    m_syncSnapshotBytes = 0;

    if (m_secrets)
        m_secrets->deleteAllForAccount(QString::fromLatin1(kSecretAccountId));
    if (m_db) {
        m_db->setSetting(QString::fromLatin1(kUserIdSettingKey), {});
        m_db->setSetting(QString::fromLatin1(kEmailSettingKey), {});
    }

    if (wasSignedIn)
        emit authChanged();
    emit accountStateChanged();
}

CloudApiError CloudClient::parseErrorResponse(int httpStatus,
                                              const QByteArray &rawBody,
                                              const QList<QPair<QByteArray, QByteArray>> &headers,
                                              const QString &networkErrorString) {
    CloudApiError err;
    err.httpStatus = httpStatus;

    const QByteArray retryHdr = headerValue(headers, "retry-after");
    if (!retryHdr.isEmpty()) {
        bool ok = false;
        const int sec = retryHdr.toInt(&ok);
        if (ok && sec > 0)
            err.retryAfterSec = sec;
    }

    if (!rawBody.isEmpty()) {
        QJsonParseError pe{};
        const QJsonDocument doc = QJsonDocument::fromJson(rawBody, &pe);
        if (pe.error == QJsonParseError::NoError && doc.isObject()) {
            const QJsonObject errObj = doc.object().value(QStringLiteral("error")).toObject();
            if (!errObj.isEmpty()) {
                err.code = errObj.value(QStringLiteral("code")).toString().trimmed();
                err.message = errObj.value(QStringLiteral("message")).toString().trimmed();
                const int bodyRetry = errObj.value(QStringLiteral("retry_after_sec")).toInt(0);
                if (bodyRetry > 0)
                    err.retryAfterSec = bodyRetry;
            }
        }
    }

    if (httpStatus == 0) {
        if (err.code.isEmpty())
            err.code = QStringLiteral("network_error");
        if (err.message.isEmpty())
            err.message = networkErrorString;
    } else if (httpStatus >= 400) {
        if (err.code.isEmpty())
            err.code = QStringLiteral("http_%1").arg(httpStatus);
        if (err.message.isEmpty())
            err.message = networkErrorString.isEmpty() ? QStringLiteral("HTTP %1").arg(httpStatus) : networkErrorString;
    }
    return err;
}

void CloudClient::sendRequest(const QByteArray &method,
                              const QString &pathAndQuery,
                              const QByteArray &body,
                              bool authenticated,
                              bool allowRefresh,
                              int timeoutMs,
                              RawReplyCb cb) {
    const QUrl url(m_baseUrl + pathAndQuery);
    QNetworkRequest req(url);
    req.setTransferTimeout(timeoutMs);
    req.setRawHeader("X-Mailien-Version", MAILIEN_VERSION);
    req.setRawHeader("X-Device-Id", m_deviceId.toUtf8());
    if (!body.isEmpty() || method == "POST" || method == "PUT" || method == "PATCH")
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    if (authenticated && !m_accessToken.isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + m_accessToken.toUtf8());

    QNetworkReply *reply = nullptr;
    if (method == "GET")
        reply = m_nam.get(req);
    else if (method == "POST")
        reply = m_nam.post(req, body);
    else
        reply = m_nam.sendCustomRequest(req, method, body);

    QPointer<CloudClient> self(this);
    connect(reply, &QNetworkReply::finished, this, [this, self, reply, method, pathAndQuery, body, authenticated, allowRefresh, timeoutMs, cb = std::move(cb)]() mutable {
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        const auto headers = reply->rawHeaderPairs();
        const QString netErr = reply->error() != QNetworkReply::NoError ? reply->errorString() : QString();
        reply->deleteLater();

        if (!self)
            return;

        if (httpStatus == 401 && authenticated && allowRefresh && !m_refreshToken.isEmpty()) {
            refreshSession([this, self, method, pathAndQuery, body, authenticated, timeoutMs, cb = std::move(cb)](bool refreshed, const CloudApiError &refreshErr) mutable {
                if (!self)
                    return;
                if (!refreshed) {
                    if (cb)
                        cb(refreshErr.httpStatus > 0 ? refreshErr.httpStatus : 401, {}, {}, refreshErr);
                    return;
                }
                sendRequest(method, pathAndQuery, body, authenticated, false, timeoutMs, std::move(cb));
            });
            return;
        }

        const CloudApiError err = parseErrorResponse(httpStatus, raw, headers, netErr);
        if (cb)
            cb(httpStatus, raw, headers, err);
    });
}

void CloudClient::startAuth(const QString &email,
                            std::function<void(bool, const QString &, int, const CloudApiError &)> cb) {
    QJsonObject reqObj;
    reqObj.insert(QStringLiteral("email"), email.trimmed());
    const QByteArray payload = QJsonDocument(reqObj).toJson(QJsonDocument::Compact);

    sendRequest("POST", QStringLiteral("/v1/auth/start"), payload, false, false, 20000,
                [cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, {}, 0, err);
                        return;
                    }
                    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                    const QString chId = obj.value(QStringLiteral("challenge_id")).toString();
                    const int expSec = obj.value(QStringLiteral("expires_in_sec")).toInt(600);
                    if (chId.isEmpty()) {
                        CloudApiError parseErr;
                        parseErr.httpStatus = httpStatus;
                        parseErr.code = QStringLiteral("invalid_response");
                        parseErr.message = QStringLiteral("Missing challenge_id in auth start response.");
                        if (cb)
                            cb(false, {}, 0, parseErr);
                        return;
                    }
                    if (cb)
                        cb(true, chId, expSec, {});
                });
}

void CloudClient::verifyAuth(const QString &challengeId,
                             const QString &codeOrToken,
                             const QString &deviceName,
                             std::function<void(bool, const CloudApiError &)> cb,
                             bool isMagicToken) {
    QJsonObject reqObj;
    reqObj.insert(QStringLiteral("challenge_id"), challengeId.trimmed());
    if (isMagicToken)
        reqObj.insert(QStringLiteral("token"), codeOrToken.trimmed());
    else
        reqObj.insert(QStringLiteral("code"), codeOrToken.trimmed());
    reqObj.insert(QStringLiteral("device_id"), m_deviceId);
    const QString devName = deviceName.trimmed().isEmpty() ? QSysInfo::machineHostName() : deviceName.trimmed();
    reqObj.insert(QStringLiteral("device_name"), devName);

    const QByteArray payload = QJsonDocument(reqObj).toJson(QJsonDocument::Compact);
    QPointer<CloudClient> self(this);

    sendRequest("POST", QStringLiteral("/v1/auth/verify"), payload, false, false, 20000,
                [this, self, cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, err);
                        return;
                    }
                    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                    if (obj.value(QStringLiteral("access_token")).toString().isEmpty()
                        || obj.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
                        CloudApiError parseErr;
                        parseErr.httpStatus = httpStatus;
                        parseErr.code = QStringLiteral("invalid_response");
                        parseErr.message = QStringLiteral("Missing tokens in verify response.");
                        if (cb)
                            cb(false, parseErr);
                        return;
                    }
                    applyAuthResponse(obj);
                    if (cb)
                        cb(true, {});
                });
}

void CloudClient::refreshSession(std::function<void(bool, const CloudApiError &)> cb) {
    if (m_refreshToken.isEmpty()) {
        CloudApiError err;
        err.httpStatus = 401;
        err.code = QStringLiteral("missing_refresh_token");
        err.message = QStringLiteral("Not signed in.");
        if (cb)
            cb(false, err);
        return;
    }

    if (cb)
        m_refreshWaiters.append(std::move(cb));
    if (m_refreshInFlight)
        return;

    m_refreshInFlight = true;

    QJsonObject reqObj;
    reqObj.insert(QStringLiteral("refresh_token"), m_refreshToken);
    reqObj.insert(QStringLiteral("device_id"), m_deviceId);
    const QByteArray payload = QJsonDocument(reqObj).toJson(QJsonDocument::Compact);

    QPointer<CloudClient> self(this);
    sendRequest("POST", QStringLiteral("/v1/auth/refresh"), payload, false, false, 20000,
                [this, self](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;

                    const auto waiters = std::move(m_refreshWaiters);
                    m_refreshWaiters.clear();
                    m_refreshInFlight = false;

                    if (httpStatus >= 200 && httpStatus < 300) {
                        const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                        if (obj.value(QStringLiteral("access_token")).toString().isEmpty()) {
                            CloudApiError parseErr;
                            parseErr.httpStatus = httpStatus;
                            parseErr.code = QStringLiteral("invalid_response");
                            parseErr.message = QStringLiteral("Missing access_token in refresh response.");
                            for (const auto &w : waiters)
                                w(false, parseErr);
                            return;
                        }
                        applyAuthResponse(obj);
                        for (const auto &w : waiters)
                            w(true, {});
                        return;
                    }

                    if (httpStatus == 401) {
                        clearAuthTokensOnly();
                        emit sessionExpired();
                    }

                    for (const auto &w : waiters)
                        w(false, err);
                });
}

void CloudClient::logout(bool allDevices, std::function<void(bool, const CloudApiError &)> cb) {
    const QString refreshTok = m_refreshToken;
    const QString accessTok = m_accessToken;

    if (accessTok.isEmpty() && refreshTok.isEmpty()) {
        clearAllCloudState();
        if (cb)
            cb(true, {});
        return;
    }

    QJsonObject reqObj;
    reqObj.insert(QStringLiteral("refresh_token"), refreshTok);
    reqObj.insert(QStringLiteral("all_devices"), allDevices);
    const QByteArray payload = QJsonDocument(reqObj).toJson(QJsonDocument::Compact);

    // Clear local cloud session & sync key immediately so sign-out is deterministic
    // even if offline, while still sending the logout request with the captured bearer token.
    const QUrl url(m_baseUrl + QStringLiteral("/v1/auth/logout"));
    QNetworkRequest req(url);
    req.setTransferTimeout(15000);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("X-Mailien-Version", MAILIEN_VERSION);
    req.setRawHeader("X-Device-Id", m_deviceId.toUtf8());
    if (!accessTok.isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + accessTok.toUtf8());

    clearAllCloudState();

    QNetworkReply *reply = m_nam.post(req, payload);
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() {
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        const auto headers = reply->rawHeaderPairs();
        const QString netErr = reply->error() != QNetworkReply::NoError ? reply->errorString() : QString();
        reply->deleteLater();

        if (!cb)
            return;
        if (httpStatus >= 200 && httpStatus < 300) {
            cb(true, {});
        } else if (httpStatus == 401) {
            // Session already expired/revoked on server; local sign-out succeeded cleanly.
            cb(true, {});
        } else {
            cb(false, parseErrorResponse(httpStatus, raw, headers, netErr));
        }
    });
}

void CloudClient::fetchMe(std::function<void(bool, const CloudApiError &)> cb) {
    QPointer<CloudClient> self(this);
    sendRequest("GET", QStringLiteral("/v1/auth/me"), {}, true, true, 20000,
                [this, self, cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, err);
                        return;
                    }

                    const QJsonObject root = QJsonDocument::fromJson(raw).object();
                    const QJsonObject userObj = root.value(QStringLiteral("user")).toObject();
                    const QJsonObject subObj = root.value(QStringLiteral("subscription")).toObject();
                    const QJsonObject aiObj = root.value(QStringLiteral("ai_usage")).toObject();
                    const QJsonObject syncObj = root.value(QStringLiteral("sync")).toObject();

                    if (!userObj.isEmpty()) {
                        const QString uid = userObj.value(QStringLiteral("id")).toString().trimmed();
                        if (!uid.isEmpty())
                            m_userId = uid;
                        const QString em = userObj.value(QStringLiteral("email")).toString().trimmed();
                        if (!em.isEmpty())
                            m_email = em;
                        if (m_db) {
                            m_db->setSetting(QString::fromLatin1(kUserIdSettingKey), m_userId);
                            m_db->setSetting(QString::fromLatin1(kEmailSettingKey), m_email);
                        }
                    }

                    if (!subObj.isEmpty()) {
                        m_plan = subObj.value(QStringLiteral("plan")).toString(QStringLiteral("free"));
                        m_subscriptionStatus = subObj.value(QStringLiteral("status")).toString(QStringLiteral("inactive"));
                        m_cancelAtPeriodEnd = subObj.value(QStringLiteral("cancel_at_period_end")).toBool(false);
                        m_currentPeriodEnd = parseEpochSec(subObj.value(QStringLiteral("current_period_end")));
                        m_graceUntil = parseEpochSec(subObj.value(QStringLiteral("grace_until")));
                    }

                    if (!aiObj.isEmpty()) {
                        m_aiUsagePeriod = aiObj.value(QStringLiteral("period")).toString();
                        m_aiUsageUsed = aiObj.value(QStringLiteral("used")).toInt(0);
                        m_aiUsageLimit = aiObj.value(QStringLiteral("limit")).toInt(0);
                    }

                    if (!syncObj.isEmpty()) {
                        m_syncLatestSeq = syncObj.value(QStringLiteral("latest_seq")).toInteger(0);
                        m_syncKeyVersion = syncObj.value(QStringLiteral("key_version")).toInt(1);
                        m_syncSnapshotBytes = syncObj.value(QStringLiteral("snapshot_bytes")).toInteger(0);
                    }

                    emit accountStateChanged();
                    if (cb)
                        cb(true, {});
                });
}

void CloudClient::createCheckoutSession(const QString &plan,
                                        std::function<void(bool, const QString &, const CloudApiError &)> cb) {
    QJsonObject reqObj;
    reqObj.insert(QStringLiteral("plan"), plan.trimmed());
    const QByteArray payload = QJsonDocument(reqObj).toJson(QJsonDocument::Compact);

    sendRequest("POST", QStringLiteral("/v1/billing/checkout"), payload, true, true, 20000,
                [cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, {}, err);
                        return;
                    }
                    const QString url = QJsonDocument::fromJson(raw).object().value(QStringLiteral("checkout_url")).toString();
                    if (url.isEmpty()) {
                        CloudApiError parseErr;
                        parseErr.httpStatus = httpStatus;
                        parseErr.code = QStringLiteral("invalid_response");
                        parseErr.message = QStringLiteral("Missing checkout_url in response.");
                        if (cb)
                            cb(false, {}, parseErr);
                        return;
                    }
                    if (cb)
                        cb(true, url, {});
                });
}

void CloudClient::setCheckoutPollingTimingsForTest(int initialDelayMs, int maxDelayMs, int maxDurationMs) {
    m_checkoutPollInitialMs = std::max(10, initialDelayMs);
    m_checkoutPollMaxDelayMs = std::max(m_checkoutPollInitialMs, maxDelayMs);
    m_checkoutPollMaxDurationMs = std::max(m_checkoutPollInitialMs, maxDurationMs);
}

void CloudClient::startCheckoutPolling() {
    if (!isSignedIn())
        return;
    m_checkoutPolling = true;
    m_checkoutPollDelayMs = m_checkoutPollInitialMs;
    m_checkoutElapsed.restart();
    scheduleNextCheckoutPoll();
}

void CloudClient::stopCheckoutPolling() {
    m_checkoutPolling = false;
    m_checkoutTimer.stop();
}

void CloudClient::scheduleNextCheckoutPoll() {
    if (!m_checkoutPolling)
        return;
    if (m_checkoutElapsed.elapsed() >= m_checkoutPollMaxDurationMs) {
        stopCheckoutPolling();
        return;
    }
    m_checkoutTimer.start(m_checkoutPollDelayMs);
}

void CloudClient::runCheckoutPollTick() {
    if (!m_checkoutPolling || !isSignedIn()) {
        stopCheckoutPolling();
        return;
    }
    QPointer<CloudClient> self(this);
    fetchMe([this, self](bool ok, const CloudApiError &) {
        if (!self || !m_checkoutPolling)
            return;
        if (ok && (m_subscriptionStatus == QLatin1String("active")
                   || m_subscriptionStatus == QLatin1String("trialing"))) {
            stopCheckoutPolling();
            emit checkoutCompleted();
            return;
        }
        // Exponential backoff from initial (3s) up to max (10s)
        m_checkoutPollDelayMs = std::min(m_checkoutPollMaxDelayMs,
                                         std::max(m_checkoutPollInitialMs, (m_checkoutPollDelayMs * 3) / 2 + 500));
        scheduleNextCheckoutPoll();
    });
}

void CloudClient::createPortalSession(std::function<void(bool, const QString &, const CloudApiError &)> cb) {
    sendRequest("POST", QStringLiteral("/v1/billing/portal"), QByteArrayLiteral("{}"), true, true, 20000,
                [cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, {}, err);
                        return;
                    }
                    const QString url = QJsonDocument::fromJson(raw).object().value(QStringLiteral("portal_url")).toString();
                    if (url.isEmpty()) {
                        CloudApiError parseErr;
                        parseErr.httpStatus = httpStatus;
                        parseErr.code = QStringLiteral("invalid_response");
                        parseErr.message = QStringLiteral("Missing portal_url in response.");
                        if (cb)
                            cb(false, {}, parseErr);
                        return;
                    }
                    if (cb)
                        cb(true, url, {});
                });
}

void CloudClient::fetchSync(qint64 sinceSeq,
                            bool includeSnapshot,
                            std::function<void(bool, const CloudSyncFetchResponse &, const CloudApiError &)> cb) {
    const QString path = QStringLiteral("/v1/sync?since_seq=%1&include_snapshot=%2")
                             .arg(sinceSeq)
                             .arg(includeSnapshot ? QStringLiteral("true") : QStringLiteral("false"));

    QPointer<CloudClient> self(this);
    sendRequest("GET", path, {}, true, true, 25000,
                [this, self, cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;
                    CloudSyncFetchResponse resp;
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, resp, err);
                        return;
                    }

                    const QJsonObject root = QJsonDocument::fromJson(raw).object();
                    resp.latestSeq = root.value(QStringLiteral("latest_seq")).toInteger(0);
                    resp.keyVersion = root.value(QStringLiteral("key_version")).toInt(1);
                    const QString saltB64 = root.value(QStringLiteral("kdf_salt_b64")).toString();
                    if (!saltB64.isEmpty())
                        resp.kdfSalt = QByteArray::fromBase64(saltB64.toLatin1());
                    if (root.value(QStringLiteral("snapshot")).isObject())
                        resp.snapshot = parseSnapshotObj(root.value(QStringLiteral("snapshot")).toObject());
                    if (root.value(QStringLiteral("deltas")).isArray())
                        resp.deltas = parseDeltasArray(root.value(QStringLiteral("deltas")).toArray());

                    m_syncLatestSeq = resp.latestSeq;
                    if (resp.keyVersion > 0)
                        m_syncKeyVersion = resp.keyVersion;

                    if (cb)
                        cb(true, resp, {});
                });
}

void CloudClient::pushSync(const CloudSyncPushRequest &req,
                           std::function<void(bool, const CloudSyncPushResponse &, const CloudApiError &)> cb) {
    QJsonObject obj;
    obj.insert(QStringLiteral("kind"), req.kind);
    obj.insert(QStringLiteral("base_seq"), req.baseSeq);
    obj.insert(QStringLiteral("schema_version"), req.schemaVersion);
    obj.insert(QStringLiteral("key_version"), req.keyVersion);
    obj.insert(QStringLiteral("kdf_salt_b64"), QString::fromLatin1(req.kdfSalt.toBase64()));
    obj.insert(QStringLiteral("alg"), req.alg);
    obj.insert(QStringLiteral("nonce_b64"), QString::fromLatin1(req.nonce.toBase64()));
    obj.insert(QStringLiteral("ciphertext_b64"), QString::fromLatin1(req.ciphertext.toBase64()));
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);

    QPointer<CloudClient> self(this);
    sendRequest("POST", QStringLiteral("/v1/sync"), payload, true, true, 30000,
                [this, self, reqKeyVersion = req.keyVersion, cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;
                    CloudSyncPushResponse resp;
                    const QJsonObject root = QJsonDocument::fromJson(raw).object();

                    if (httpStatus == 409) {
                        resp.conflict = true;
                        resp.latestSeq = root.value(QStringLiteral("latest_seq")).toInteger(0);
                        resp.keyVersion = root.value(QStringLiteral("key_version")).toInt(1);
                        const QString saltB64 = root.value(QStringLiteral("kdf_salt_b64")).toString();
                        if (!saltB64.isEmpty())
                            resp.kdfSalt = QByteArray::fromBase64(saltB64.toLatin1());
                        if (root.value(QStringLiteral("snapshot")).isObject())
                            resp.snapshot = parseSnapshotObj(root.value(QStringLiteral("snapshot")).toObject());
                        if (root.value(QStringLiteral("deltas")).isArray())
                            resp.missedDeltas = parseDeltasArray(root.value(QStringLiteral("deltas")).toArray());
                        if (cb)
                            cb(false, resp, err);
                        return;
                    }

                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, resp, err);
                        return;
                    }

                    resp.newSeq = root.value(QStringLiteral("new_seq")).toInteger(0);
                    resp.needsCompaction = root.value(QStringLiteral("needs_compaction")).toBool(false);

                    m_syncLatestSeq = resp.newSeq;
                    if (reqKeyVersion > 0)
                        m_syncKeyVersion = reqKeyVersion;
                    emit accountStateChanged();

                    if (cb)
                        cb(true, resp, {});
                });
}

void CloudClient::deleteSyncVault(std::function<void(bool, const CloudApiError &)> cb) {
    QPointer<CloudClient> self(this);
    sendRequest("DELETE", QStringLiteral("/v1/sync"), {}, true, true, 20000,
                [this, self, cb = std::move(cb)](int httpStatus, const QByteArray &, const QList<QPair<QByteArray, QByteArray>> &, const CloudApiError &err) {
                    if (!self)
                        return;
                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (cb)
                            cb(false, err);
                        return;
                    }
                    m_syncLatestSeq = 0;
                    m_syncKeyVersion = 1;
                    m_syncSnapshotBytes = 0;
                    emit accountStateChanged();
                    if (cb)
                        cb(true, {});
                });
}

void CloudClient::scamCheck(const QJsonObject &requestPayload,
                            std::function<void(bool, const QJsonObject &, const CloudScamQuota &, const CloudApiError &)> cb) {
    const QByteArray payload = QJsonDocument(requestPayload).toJson(QJsonDocument::Compact);

    QPointer<CloudClient> self(this);
    sendRequest("POST", QStringLiteral("/v1/ai/scam-check"), payload, true, true, 25000,
                [this, self, cb = std::move(cb)](int httpStatus, const QByteArray &raw, const QList<QPair<QByteArray, QByteArray>> &headers, const CloudApiError &err) {
                    if (!self)
                        return;

                    CloudScamQuota quota;
                    const QByteArray limHdr = headerValue(headers, "x-quota-limit");
                    const QByteArray remHdr = headerValue(headers, "x-quota-remaining");
                    const QByteArray rstHdr = headerValue(headers, "x-quota-reset");
                    if (!limHdr.isEmpty())
                        quota.limit = limHdr.toInt();
                    if (!remHdr.isEmpty())
                        quota.remaining = remHdr.toInt();
                    if (!rstHdr.isEmpty())
                        quota.resetEpochSec = rstHdr.toLongLong();

                    if (httpStatus < 200 || httpStatus >= 300) {
                        if (quota.limit >= 0) {
                            m_aiUsageLimit = quota.limit;
                            if (quota.remaining >= 0)
                                m_aiUsageUsed = std::max(0, quota.limit - quota.remaining);
                            emit accountStateChanged();
                        }
                        if (cb)
                            cb(false, {}, quota, err);
                        return;
                    }

                    const QJsonObject root = QJsonDocument::fromJson(raw).object();
                    const QJsonObject usageObj = root.value(QStringLiteral("usage")).toObject();
                    if (!usageObj.isEmpty()) {
                        m_aiUsageUsed = usageObj.value(QStringLiteral("used")).toInt(m_aiUsageUsed);
                        m_aiUsageLimit = usageObj.value(QStringLiteral("limit")).toInt(m_aiUsageLimit);
                    } else if (quota.limit >= 0) {
                        m_aiUsageLimit = quota.limit;
                        if (quota.remaining >= 0)
                            m_aiUsageUsed = std::max(0, quota.limit - quota.remaining);
                    }
                    emit accountStateChanged();

                    if (cb)
                        cb(true, root, quota, {});
                });
}
