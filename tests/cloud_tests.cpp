#include "cloud_client.h"
#include "cloud_crypto.h"
#include "cloud_sync_manager.h"
#include "db_store.h"
#include "scam_shield.h"
#include "secret_store.h"
#include "sync_engine.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QUrlQuery>
#include <sqlite3.h>

namespace {

struct HttpRequest {
    QString method;
    QString path;
    QMap<QString, QString> query;
    QMap<QByteArray, QByteArray> headers;
    QByteArray body;
};

struct HttpResponse {
    int status = 200;
    QByteArray body;
    QMap<QByteArray, QByteArray> headers;
};

class MockCloudServer : public QObject {
    Q_OBJECT
public:
    explicit MockCloudServer(QObject *parent = nullptr) : QObject(parent) {
        connect(&m_server, &QTcpServer::newConnection, this, &MockCloudServer::onNewConnection);
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }
    quint16 port() const { return m_server.serverPort(); }
    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1").arg(port()); }

    std::function<HttpResponse(const HttpRequest &)> handler;
    QList<HttpRequest> requests;

private slots:
    void onNewConnection() {
        while (QTcpSocket *sock = m_server.nextPendingConnection()) {
            m_buffers.insert(sock, QByteArray());
            connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
                m_buffers[sock].append(sock->readAll());
                tryProcessSocket(sock);
            });
            connect(sock, &QTcpSocket::disconnected, this, [this, sock]() {
                m_buffers.remove(sock);
                sock->deleteLater();
            });
        }
    }

private:
    void tryProcessSocket(QTcpSocket *sock) {
        QByteArray &buf = m_buffers[sock];
        const int hdrEnd = buf.indexOf("\r\n\r\n");
        if (hdrEnd < 0)
            return;

        const QByteArray hdrBlock = buf.left(hdrEnd);
        const QList<QByteArray> lines = hdrBlock.split('\n');
        if (lines.isEmpty())
            return;

        const QList<QByteArray> reqLine = lines.first().trimmed().split(' ');
        if (reqLine.size() < 2)
            return;

        HttpRequest req;
        req.method = QString::fromLatin1(reqLine.at(0)).trimmed().toUpper();
        const QUrl fullUrl(QString::fromUtf8(reqLine.at(1)));
        req.path = fullUrl.path();
        const QUrlQuery uq(fullUrl);
        for (const auto &item : uq.queryItems())
            req.query.insert(item.first, item.second);

        int contentLen = 0;
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            const int colon = line.indexOf(':');
            if (colon <= 0)
                continue;
            const QByteArray name = line.left(colon).trimmed().toLower();
            const QByteArray val = line.mid(colon + 1).trimmed();
            req.headers.insert(name, val);
            if (name == "content-length")
                contentLen = val.toInt();
        }

        const int totalNeeded = hdrEnd + 4 + contentLen;
        if (buf.size() < totalNeeded)
            return;

        req.body = buf.mid(hdrEnd + 4, contentLen);
        buf.remove(0, totalNeeded);
        requests.append(req);

        HttpResponse resp;
        if (handler)
            resp = handler(req);
        else
            resp = HttpResponse{404, QByteArrayLiteral("{\"error\":{\"code\":\"not_found\",\"message\":\"not found\"}}"), {}};

        QByteArray out = "HTTP/1.1 " + QByteArray::number(resp.status) + " OK\r\n"
                         + "Content-Type: application/json\r\n"
                         + "Content-Length: " + QByteArray::number(resp.body.size()) + "\r\n"
                         + "Connection: close\r\n";
        for (auto it = resp.headers.constBegin(); it != resp.headers.constEnd(); ++it)
            out += it.key() + ": " + it.value() + "\r\n";
        out += "\r\n";
        out += resp.body;

        sock->write(out);
        sock->flush();
        sock->disconnectFromHost();
    }

    QTcpServer m_server;
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

HttpResponse jsonResp(int status, const QJsonObject &obj, const QMap<QByteArray, QByteArray> &headers = {}) {
    return HttpResponse{status, QJsonDocument(obj).toJson(QJsonDocument::Compact), headers};
}

HttpResponse errorResp(int status, const QString &code, const QString &msg, int retryAfterSec = 0,
                       const QMap<QByteArray, QByteArray> &extraHeaders = {}) {
    QJsonObject errObj{
        {QStringLiteral("code"), code},
        {QStringLiteral("message"), msg},
    };
    if (retryAfterSec > 0)
        errObj.insert(QStringLiteral("retry_after_sec"), retryAfterSec);
    QMap<QByteArray, QByteArray> hdrs = extraHeaders;
    if (retryAfterSec > 0)
        hdrs.insert("Retry-After", QByteArray::number(retryAfterSec));
    return jsonResp(status, QJsonObject{{QStringLiteral("error"), errObj}}, hdrs);
}

struct StatefulSyncState {
    qint64 latestSeq = 0;
    int keyVersion = 1;
    QString kdfSaltB64;
    bool hasSnapshot = false;
    QJsonObject snapshotObj;
    QList<QJsonObject> deltas;
    bool forceCompactionNextDelta = false;
    bool requirePro = true;
    QString subStatus = QStringLiteral("active");
    qint64 graceUntil = 0;
    qint64 periodEnd = 0;

    HttpResponse handleSync(const HttpRequest &req) {
        if (requirePro && subStatus != QLatin1String("active") && subStatus != QLatin1String("trialing")) {
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            const bool inGrace = (subStatus == QLatin1String("past_due") && graceUntil > now);
            const bool inReadOnly = (req.method == QLatin1String("GET") && subStatus == QLatin1String("canceled")
                                     && periodEnd > 0 && now < periodEnd + 30LL * 86400LL);
            if (!inGrace && !inReadOnly)
                return errorResp(402, QStringLiteral("subscription_inactive"), QStringLiteral("Subscription inactive."));
        }

        if (req.method == QLatin1String("GET")) {
            const qint64 sinceSeq = req.query.value(QStringLiteral("since_seq"), QStringLiteral("0")).toLongLong();
            const bool includeSnap = (sinceSeq == 0)
                                     || (req.query.value(QStringLiteral("include_snapshot")) == QLatin1String("true"));
            QJsonObject out;
            out.insert(QStringLiteral("latest_seq"), latestSeq);
            out.insert(QStringLiteral("key_version"), keyVersion);
            if (!kdfSaltB64.isEmpty())
                out.insert(QStringLiteral("kdf_salt_b64"), kdfSaltB64);
            if (includeSnap && hasSnapshot)
                out.insert(QStringLiteral("snapshot"), snapshotObj);
            else
                out.insert(QStringLiteral("snapshot"), QJsonValue::Null);

            QJsonArray deltaArr;
            for (const QJsonObject &d : deltas) {
                if (d.value(QStringLiteral("seq")).toInteger(0) > sinceSeq)
                    deltaArr.append(d);
            }
            out.insert(QStringLiteral("deltas"), deltaArr);
            return jsonResp(200, out);
        }

        if (req.method == QLatin1String("POST")) {
            const QJsonObject body = QJsonDocument::fromJson(req.body).object();
            const QString kind = body.value(QStringLiteral("kind")).toString(QStringLiteral("delta"));
            const qint64 baseSeq = body.value(QStringLiteral("base_seq")).toInteger(0);
            const int schemaVer = body.value(QStringLiteral("schema_version")).toInt(1);
            const int keyVer = body.value(QStringLiteral("key_version")).toInt(1);
            const QString saltB64 = body.value(QStringLiteral("kdf_salt_b64")).toString();
            const QString alg = body.value(QStringLiteral("alg")).toString();
            const QString nonceB64 = body.value(QStringLiteral("nonce_b64")).toString();
            const QString ctB64 = body.value(QStringLiteral("ciphertext_b64")).toString();
            const QString devId = QString::fromUtf8(req.headers.value("x-device-id"));

            if (baseSeq < latestSeq) {
                QJsonObject conflictObj;
                conflictObj.insert(QStringLiteral("error"), QJsonObject{
                    {QStringLiteral("code"), QStringLiteral("sync_conflict")},
                    {QStringLiteral("message"), QStringLiteral("Base sequence is behind server.")}
                });
                conflictObj.insert(QStringLiteral("latest_seq"), latestSeq);
                conflictObj.insert(QStringLiteral("key_version"), keyVersion);
                if (!kdfSaltB64.isEmpty())
                    conflictObj.insert(QStringLiteral("kdf_salt_b64"), kdfSaltB64);
                if (hasSnapshot && snapshotObj.value(QStringLiteral("seq")).toInteger(0) > baseSeq)
                    conflictObj.insert(QStringLiteral("snapshot"), snapshotObj);
                QJsonArray missed;
                for (const QJsonObject &d : deltas) {
                    if (d.value(QStringLiteral("seq")).toInteger(0) > baseSeq)
                        missed.append(d);
                }
                conflictObj.insert(QStringLiteral("deltas"), missed);
                return jsonResp(409, conflictObj);
            }

            latestSeq += 1;
            keyVersion = keyVer;
            if (!saltB64.isEmpty())
                kdfSaltB64 = saltB64;

            if (kind == QLatin1String("snapshot")) {
                hasSnapshot = true;
                snapshotObj = QJsonObject{
                    {QStringLiteral("seq"), latestSeq},
                    {QStringLiteral("schema_version"), schemaVer},
                    {QStringLiteral("key_version"), keyVer},
                    {QStringLiteral("alg"), alg},
                    {QStringLiteral("nonce_b64"), nonceB64},
                    {QStringLiteral("ciphertext_b64"), ctB64},
                    {QStringLiteral("updated_at"), QDateTime::currentMSecsSinceEpoch()}
                };
                // Prune deltas covered by snapshot
                QList<QJsonObject> remaining;
                for (const QJsonObject &d : deltas) {
                    if (d.value(QStringLiteral("seq")).toInteger(0) > latestSeq)
                        remaining.append(d);
                }
                deltas = remaining;
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("new_seq"), latestSeq},
                    {QStringLiteral("needs_compaction"), false}
                });
            }

            deltas.append(QJsonObject{
                {QStringLiteral("seq"), latestSeq},
                {QStringLiteral("device_id"), devId},
                {QStringLiteral("schema_version"), schemaVer},
                {QStringLiteral("key_version"), keyVer},
                {QStringLiteral("alg"), alg},
                {QStringLiteral("nonce_b64"), nonceB64},
                {QStringLiteral("ciphertext_b64"), ctB64},
                {QStringLiteral("created_at"), QDateTime::currentMSecsSinceEpoch()}
            });
            const bool compact = forceCompactionNextDelta || (deltas.size() > 50);
            forceCompactionNextDelta = false;
            return jsonResp(200, QJsonObject{
                {QStringLiteral("new_seq"), latestSeq},
                {QStringLiteral("needs_compaction"), compact}
            });
        }

        if (req.method == QLatin1String("DELETE")) {
            latestSeq = 0;
            keyVersion = 1;
            kdfSaltB64.clear();
            hasSnapshot = false;
            snapshotObj = QJsonObject();
            deltas.clear();
            return HttpResponse{204, {}, {}};
        }

        return errorResp(405, QStringLiteral("method_not_allowed"), QStringLiteral("Unsupported method"));
    }
};

QStringList sqliteSettingKeys(const QString &dbPath) {
    QStringList keys;
    sqlite3 *rawDb = nullptr;
    if (sqlite3_open(dbPath.toUtf8().constData(), &rawDb) != SQLITE_OK)
        return keys;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(rawDb, "SELECT key, value FROM settings;", -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *k = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            const char *v = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
            keys << QString::fromUtf8(k ? k : "") + QLatin1Char('=') + QString::fromUtf8(v ? v : "");
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(rawDb);
    return keys;
}

void seedMessage(DbStore &db, const QString &accId, const QString &msgId, const QString &threadId,
                 const QString &rfcMsgId, const QString &fromName, const QString &fromEmail,
                 const QString &subject, const QString &bodyText) {
    AccountRecord acc;
    acc.id = accId;
    acc.provider = QStringLiteral("fastmail_jmap");
    acc.email = QStringLiteral("me@example.com");
    db.upsertAccount(acc);

    MailboxRecord inbox;
    inbox.id = accId + QStringLiteral("::mb::inbox");
    inbox.accountId = accId;
    inbox.remoteId = QStringLiteral("in");
    inbox.name = QStringLiteral("Inbox");
    inbox.fullPath = QStringLiteral("Inbox");
    inbox.role = QStringLiteral("inbox");
    db.upsertMailboxes(accId, {inbox});

    MessageRecord m;
    m.id = accId + QStringLiteral("::m::") + msgId;
    m.accountId = accId;
    m.threadId = accId + QStringLiteral("::t::") + threadId;
    m.remoteId = msgId;
    m.remoteThreadId = threadId;
    m.rfcMessageId = rfcMsgId;
    m.fromName = fromName;
    m.fromEmail = fromEmail;
    m.subject = subject;
    m.bodyText = bodyText;
    m.dateMs = QDateTime::currentMSecsSinceEpoch();
    m.remoteMailboxIds = {QStringLiteral("in")};
    db.upsertMessagesBatch(accId, {m}, true);
}

} // namespace

class CloudTests : public QObject {
    Q_OBJECT
private slots:
    void cloudCryptoRecoveryKeyArgon2idHkdfGzipAndAead() {
        QVERIFY(CloudCrypto::ensureInitialized());

        // Recovery key format: 6x5 Crockford-Base32 groups (150 bits entropy)
        const QString rk1 = CloudCrypto::generateRecoveryKey();
        const QString rk2 = CloudCrypto::generateRecoveryKey();
        QVERIFY(rk1 != rk2);
        const QRegularExpression rkRe(QStringLiteral("^[0-9A-HJKMNP-TV-Z]{5}(-[0-9A-HJKMNP-TV-Z]{5}){5}$"));
        QVERIFY2(rkRe.match(rk1).hasMatch(), qPrintable(rk1));

        // Normalization accepts lowercase, spaces, I/L->1, O->0, and preserves arbitrary passphrases
        QString noisy = rk1.toLower();
        noisy.replace(QLatin1Char('-'), QLatin1Char(' '));
        noisy = QStringLiteral("  ") + noisy + QStringLiteral("  ");
        QCOMPARE(CloudCrypto::normalizeRecoveryKeyOrPassphrase(noisy), rk1);

        const QString withConfusion = QStringLiteral("aaaaa-bbbbO-ccccI-ddddL-eeeee-fffff");
        QCOMPARE(CloudCrypto::normalizeRecoveryKeyOrPassphrase(withConfusion),
                 QStringLiteral("AAAAA-BBBB0-CCCC1-DDDD1-EEEEE-FFFFF"));

        const QString passphrase = QStringLiteral("  Correct Horse Battery Staple! 2026  ");
        QCOMPARE(CloudCrypto::normalizeRecoveryKeyOrPassphrase(passphrase),
                 QStringLiteral("Correct Horse Battery Staple! 2026"));

        // Verify default 64 MiB Argon2id parameters
        const CloudCrypto::KdfParams defParams = CloudCrypto::KdfParams::defaults();
        QCOMPARE(defParams.opsLimit, quint64(3));
        QCOMPARE(defParams.memLimit, quint64(64ULL * 1024ULL * 1024ULL));

        const QByteArray salt = CloudCrypto::generateSalt();
        QCOMPARE(salt.size(), CloudCrypto::kSaltBytes);

        QString err;
        const QByteArray mskDefault = CloudCrypto::deriveMasterKey(rk1, salt, defParams, &err);
        QVERIFY2(mskDefault.size() == CloudCrypto::kMasterKeyBytes, qPrintable(err));
        const QByteArray mskFromNoisy = CloudCrypto::deriveMasterKey(noisy, salt, defParams, &err);
        QCOMPARE(mskFromNoisy, mskDefault);

        // Fast KDF params derive distinct keys for different salts or passphrases
        const CloudCrypto::KdfParams fast = CloudCrypto::KdfParams::fastForTests();
        const QByteArray mskFast1 = CloudCrypto::deriveMasterKey(passphrase, salt, fast, &err);
        const QByteArray mskFast2 = CloudCrypto::deriveMasterKey(passphrase, CloudCrypto::generateSalt(), fast, &err);
        QCOMPARE(mskFast1.size(), 32);
        QVERIFY(mskFast1 != mskFast2);

        // HKDF-SHA256
        const QByteArray encKey1 = CloudCrypto::deriveEncryptionKey(mskDefault, QByteArrayLiteral("mailien-sync-enc-v1"), &err);
        const QByteArray encKey2 = CloudCrypto::deriveEncryptionKey(mskDefault, QByteArrayLiteral("other-info"), &err);
        QCOMPARE(encKey1.size(), 32);
        QVERIFY(encKey1 != encKey2);

        // Gzip RFC 1952 magic header + round-trip + decompression limit
        const QByteArray sampleJson = "{\"hello\":\"world\",\"items\":[1,2,3,4,5]}";
        const QByteArray gz = CloudCrypto::gzipCompress(sampleJson, &err);
        QVERIFY(gz.size() >= 10);
        QCOMPARE(static_cast<unsigned char>(gz[0]), 0x1f);
        QCOMPARE(static_cast<unsigned char>(gz[1]), 0x8b);
        QCOMPARE(CloudCrypto::gzipDecompress(gz, CloudCrypto::kMaxDecompressedBytes, &err), sampleJson);
        QCOMPARE(CloudCrypto::gzipDecompress(CloudCrypto::gzipCompress(QByteArray(), &err), 1024, &err), QByteArray());

        // Decompression limit guard against zip bombs
        const QByteArray bigZeros(65536, '\0');
        const QByteArray bigGz = CloudCrypto::gzipCompress(bigZeros, &err);
        QVERIFY(!bigGz.isEmpty());
        QVERIFY(CloudCrypto::gzipDecompress(bigGz, 4096, &err).isEmpty());
        QVERIFY(!err.isEmpty());

        // Canonical AAD format
        QCOMPARE(CloudCrypto::buildAad(QStringLiteral("usr_123"), 1, 2, QStringLiteral("delta")),
                 QByteArray("usr_123|1|2|delta"));

        // Full sync payload round-trip + tamper rejection
        QJsonObject payload;
        payload.insert(QStringLiteral("schema_version"), 1);
        payload.insert(QStringLiteral("exported_at"), 1765574948000LL);
        payload.insert(QStringLiteral("scam_trusted_senders"), QJsonArray{QJsonObject{
            {QStringLiteral("sender_email"), QStringLiteral("billing@fastmail.com")},
            {QStringLiteral("created_at"), 1765500000000LL}
        }});

        QByteArray nonce1, ct1, nonce2, ct2;
        QVERIFY(CloudCrypto::encryptSyncPayload(mskDefault, payload, QStringLiteral("usr_1"), 1, 1,
                                                QStringLiteral("snapshot"), &nonce1, &ct1, &err));
        QVERIFY(CloudCrypto::encryptSyncPayload(mskDefault, payload, QStringLiteral("usr_1"), 1, 1,
                                                QStringLiteral("snapshot"), &nonce2, &ct2, &err));
        QCOMPARE(nonce1.size(), CloudCrypto::kNonceBytes);
        QVERIFY(nonce1 != nonce2);

        QJsonObject dec;
        QVERIFY(CloudCrypto::decryptSyncPayload(mskDefault, nonce1, ct1, QStringLiteral("usr_1"), 1, 1,
                                                QStringLiteral("snapshot"), &dec, &err));
        QCOMPARE(dec, payload);

        // AAD tamper checks (userId, schemaVersion, keyVersion, kind)
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskDefault, nonce1, ct1, QStringLiteral("usr_evil"), 1, 1,
                                                 QStringLiteral("snapshot"), &dec, &err));
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskDefault, nonce1, ct1, QStringLiteral("usr_1"), 2, 1,
                                                 QStringLiteral("snapshot"), &dec, &err));
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskDefault, nonce1, ct1, QStringLiteral("usr_1"), 1, 2,
                                                 QStringLiteral("snapshot"), &dec, &err));
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskDefault, nonce1, ct1, QStringLiteral("usr_1"), 1, 1,
                                                 QStringLiteral("delta"), &dec, &err));

        // Ciphertext bit flip & wrong key rejection
        QByteArray flippedCt = ct1;
        flippedCt[flippedCt.size() / 2] = flippedCt[flippedCt.size() / 2] ^ 0x01;
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskDefault, nonce1, flippedCt, QStringLiteral("usr_1"), 1, 1,
                                                 QStringLiteral("snapshot"), &dec, &err));
        QVERIFY(!CloudCrypto::decryptSyncPayload(mskFast1, nonce1, ct1, QStringLiteral("usr_1"), 1, 1,
                                                 QStringLiteral("snapshot"), &dec, &err));
    }

    void cloudClientAuthRefreshTokenReuseBillingAndSecretBoundary() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("client.db"));
        DbStore db(dbPath);
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        // Seed unrelated local secret (BYOK + MCP) that cloud logout MUST NEVER touch
        QVERIFY(secrets.storeSecret(QStringLiteral("_mailien_scam_shield"), QStringLiteral("api_key_gemini"), QStringLiteral("AIza-keep-me")));
        QVERIFY(secrets.storeSecret(QStringLiteral("acc_1"), QStringLiteral("imap_password"), QStringLiteral("pw-keep-me")));

        MockCloudServer server;
        QString currentAccess = QStringLiteral("jwt_access_1");
        QString currentRefresh = QStringLiteral("mlr_refresh_1");
        QString usedRefresh = QStringLiteral("mlr_refresh_0");
        QString subStatus = QStringLiteral("inactive");
        int refreshCount = 0;
        int meCalls = 0;
        bool failMeWith401Once = true;
        bool simulateTokenReuseOnRefresh = false;

        server.handler = [&](const HttpRequest &req) -> HttpResponse {
            // Standard client headers must always be sent
            if (req.headers.value("x-mailien-version") != QByteArray(MAILIEN_VERSION)
                || req.headers.value("x-device-id").isEmpty()) {
                return errorResp(400, QStringLiteral("missing_headers"), QStringLiteral("Missing standard headers"));
            }

            const QJsonObject body = req.body.isEmpty() ? QJsonObject() : QJsonDocument::fromJson(req.body).object();

            if (req.path == QLatin1String("/v1/auth/start")) {
                return jsonResp(202, QJsonObject{
                    {QStringLiteral("challenge_id"), QStringLiteral("chg_test_1")},
                    {QStringLiteral("expires_in_sec"), 600}
                });
            }
            if (req.path == QLatin1String("/v1/auth/verify")) {
                if (body.value(QStringLiteral("challenge_id")) != QLatin1String("chg_test_1")
                    || body.value(QStringLiteral("code")) != QLatin1String("482913")) {
                    return errorResp(401, QStringLiteral("invalid_otp"), QStringLiteral("Invalid code"));
                }
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), currentAccess},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), currentRefresh},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_01ABC")},
                        {QStringLiteral("email"), QStringLiteral("rob@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), subStatus},
                        {QStringLiteral("current_period_end"), 1790000000LL},
                        {QStringLiteral("grace_until"), QJsonValue::Null}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/refresh")) {
                refreshCount++;
                if (simulateTokenReuseOnRefresh || body.value(QStringLiteral("refresh_token")).toString() == usedRefresh) {
                    return errorResp(401, QStringLiteral("token_reused"), QStringLiteral("Refresh token reuse detected."));
                }
                usedRefresh = currentRefresh;
                currentAccess = QStringLiteral("jwt_access_%1").arg(refreshCount + 1);
                currentRefresh = QStringLiteral("mlr_refresh_%1").arg(refreshCount + 1);
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), currentAccess},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), currentRefresh},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_01ABC")},
                        {QStringLiteral("email"), QStringLiteral("rob@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), subStatus},
                        {QStringLiteral("current_period_end"), 1790000000LL},
                        {QStringLiteral("grace_until"), QJsonValue::Null}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/me")) {
                if (req.headers.value("authorization") != QByteArray("Bearer ") + currentAccess.toUtf8())
                    return errorResp(401, QStringLiteral("unauthorized"), QStringLiteral("Invalid JWT"));
                if (failMeWith401Once) {
                    failMeWith401Once = false;
                    return errorResp(401, QStringLiteral("token_expired"), QStringLiteral("Expired JWT"));
                }
                meCalls++;
                if (meCalls >= 3)
                    subStatus = QStringLiteral("active");
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_01ABC")},
                        {QStringLiteral("email"), QStringLiteral("rob@example.com")}
                    }},
                    {QStringLiteral("subscription"), QJsonObject{
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), subStatus},
                        {QStringLiteral("cancel_at_period_end"), false},
                        {QStringLiteral("current_period_end"), 1790000000LL},
                        {QStringLiteral("grace_until"), QJsonValue::Null}
                    }},
                    {QStringLiteral("ai_usage"), QJsonObject{
                        {QStringLiteral("period"), QStringLiteral("2026-12")},
                        {QStringLiteral("used"), 58},
                        {QStringLiteral("limit"), 1500}
                    }},
                    {QStringLiteral("sync"), QJsonObject{
                        {QStringLiteral("latest_seq"), 42},
                        {QStringLiteral("key_version"), 1},
                        {QStringLiteral("snapshot_bytes"), 4820}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/billing/checkout")) {
                return jsonResp(200, QJsonObject{{QStringLiteral("checkout_url"), QStringLiteral("https://checkout.stripe.com/c/pay/cs_test_1")}});
            }
            if (req.path == QLatin1String("/v1/billing/portal")) {
                return jsonResp(200, QJsonObject{{QStringLiteral("portal_url"), QStringLiteral("https://billing.stripe.com/p/session/bps_test_1")}});
            }
            if (req.path == QLatin1String("/v1/ai/scam-check")) {
                if (req.headers.value("authorization") != QByteArray("Bearer ") + currentAccess.toUtf8())
                    return errorResp(401, QStringLiteral("unauthorized"), QStringLiteral("Expired JWT"));
                if (body.value(QStringLiteral("message_fingerprint")).toString().contains(QLatin1String("402")))
                    return errorResp(402, QStringLiteral("subscription_inactive"), QStringLiteral("Pro subscription required."));
                if (body.value(QStringLiteral("message_fingerprint")).toString().contains(QLatin1String("429"))) {
                    return errorResp(429, QStringLiteral("quota_exceeded"), QStringLiteral("Monthly limit reached."), 3600,
                                     {{"X-Quota-Limit", "1500"}, {"X-Quota-Remaining", "0"}, {"X-Quota-Reset", "1790000000"}});
                }
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("verdict"), QStringLiteral("safe")},
                    {QStringLiteral("confidence"), 0.99},
                    {QStringLiteral("red_flags"), QJsonArray{}},
                    {QStringLiteral("summary"), QStringLiteral("Looks fine.")},
                    {QStringLiteral("model"), QStringLiteral("gemini-2.5-flash")},
                    {QStringLiteral("usage"), QJsonObject{{QStringLiteral("used"), 59}, {QStringLiteral("limit"), 1500}}}
                }, {{"X-Quota-Limit", "1500"}, {"X-Quota-Remaining", "1441"}, {"X-Quota-Reset", "1790000000"}});
            }
            if (req.path == QLatin1String("/v1/auth/logout")) {
                return HttpResponse{204, {}, {}};
            }
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Unknown path"));
        };
        QVERIFY(server.start());

        // Test MAILIEN_CLOUD_API_URL env var override
        qputenv("MAILIEN_CLOUD_API_URL", server.baseUrl().toUtf8());
        CloudClient client(&db, &secrets);
        qunsetenv("MAILIEN_CLOUD_API_URL");
        QCOMPARE(client.baseUrl(), server.baseUrl());
        QVERIFY(!client.deviceId().isEmpty());
        QVERIFY(!client.isSignedIn());

        // Start & Verify Auth
        bool startDone = false;
        QString chId;
        client.startAuth(QStringLiteral("rob@example.com"), [&](bool ok, const QString &id, int exp, const CloudApiError &) {
            QVERIFY(ok);
            QCOMPARE(exp, 600);
            chId = id;
            startDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(startDone, 3000);
        QCOMPARE(chId, QStringLiteral("chg_test_1"));

        QSignalSpy authSpy(&client, &CloudClient::authChanged);
        bool verifyDone = false;
        client.verifyAuth(chId, QStringLiteral("482913"), QStringLiteral("omarchy-box"), [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            verifyDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(verifyDone, 3000);
        QVERIFY(client.isSignedIn());
        QCOMPARE(client.userId(), QStringLiteral("usr_01ABC"));
        QCOMPARE(client.email(), QStringLiteral("rob@example.com"));
        QCOMPARE(authSpy.count(), 1);

        // Save MSK + salt and verify ZERO secrets ever reach SQLite settings
        const QByteArray fakeMsk(32, 'M');
        const QByteArray fakeSalt(16, 'S');
        QVERIFY(client.saveSyncMasterKey(fakeMsk, fakeSalt));
        QVERIFY(client.hasSyncMasterKey());

        const QString settingsDump = sqliteSettingKeys(dbPath).join(QLatin1Char('\n'));
        QVERIFY(!settingsDump.contains(QStringLiteral("refresh_token")));
        QVERIFY(!settingsDump.contains(QStringLiteral("access_token")));
        QVERIFY(!settingsDump.contains(QStringLiteral("sync_master_key")));
        QVERIFY(!settingsDump.contains(QStringLiteral("sync_kdf_salt")));
        QVERIFY(!settingsDump.contains(QStringLiteral("jwt_access_1")));
        QVERIFY(!settingsDump.contains(QStringLiteral("mlr_refresh_1")));
        QVERIFY(!settingsDump.contains(QString::fromLatin1(fakeMsk.toBase64())));

        // Verify persistence across CloudClient restart
        {
            CloudClient reloaded(&db, &secrets);
            QCOMPARE(reloaded.deviceId(), client.deviceId());
            QVERIFY(reloaded.isSignedIn());
            QVERIFY(reloaded.hasSyncMasterKey());
            QCOMPARE(reloaded.syncMasterKey(), fakeMsk);
            QCOMPARE(reloaded.syncKdfSalt(), fakeSalt);
        }

        // fetchMe triggers 401 -> single refresh -> retries -> succeeds
        failMeWith401Once = true;
        bool meDone = false;
        client.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(meDone, 3000);
        QCOMPARE(refreshCount, 1);
        QCOMPARE(client.aiUsageUsed(), 58);
        QCOMPARE(client.aiUsageLimit(), 1500);
        QCOMPARE(client.aiUsagePeriod(), QStringLiteral("2026-12"));
        QCOMPARE(client.syncLatestSeq(), qint64(42));
        QCOMPARE(client.syncSnapshotBytes(), qint64(4820));

        // Checkout & polling -> stops when active
        bool coDone = false;
        QString coUrl;
        client.createCheckoutSession(QStringLiteral("pro_monthly"), [&](bool ok, const QString &url, const CloudApiError &) {
            QVERIFY(ok);
            coUrl = url;
            coDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(coDone, 3000);
        QVERIFY(coUrl.startsWith(QStringLiteral("https://checkout.stripe.com/")));

        QSignalSpy coSpy(&client, &CloudClient::checkoutCompleted);
        client.setCheckoutPollingTimingsForTest(20, 40, 5000);
        client.startCheckoutPolling();
        QVERIFY(client.isCheckoutPolling());
        QTRY_COMPARE_WITH_TIMEOUT(coSpy.count(), 1, 3000);
        QVERIFY(!client.isCheckoutPolling());
        QVERIFY(client.isProEntitled());

        // Portal
        bool portalDone = false;
        QString portalUrl;
        client.createPortalSession([&](bool ok, const QString &url, const CloudApiError &) {
            QVERIFY(ok);
            portalUrl = url;
            portalDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(portalDone, 3000);
        QVERIFY(portalUrl.startsWith(QStringLiteral("https://billing.stripe.com/")));

        // scamCheck 200 + quota headers, 402, and 429
        bool scOkDone = false;
        client.scamCheck(QJsonObject{{QStringLiteral("message_fingerprint"), QStringLiteral("sha256:ok")}},
                         [&](bool ok, const QJsonObject &resp, const CloudScamQuota &q, const CloudApiError &) {
                             QVERIFY(ok);
                             QCOMPARE(resp.value(QStringLiteral("verdict")).toString(), QStringLiteral("safe"));
                             QCOMPARE(q.limit, 1500);
                             QCOMPARE(q.remaining, 1441);
                             scOkDone = true;
                         });
        QTRY_VERIFY_WITH_TIMEOUT(scOkDone, 3000);
        QCOMPARE(client.aiUsageUsed(), 59);

        bool sc402Done = false;
        client.scamCheck(QJsonObject{{QStringLiteral("message_fingerprint"), QStringLiteral("sha256:402")}},
                         [&](bool ok, const QJsonObject &, const CloudScamQuota &, const CloudApiError &err) {
                             QVERIFY(!ok);
                             QCOMPARE(err.httpStatus, 402);
                             QCOMPARE(err.code, QStringLiteral("subscription_inactive"));
                             sc402Done = true;
                         });
        QTRY_VERIFY_WITH_TIMEOUT(sc402Done, 3000);

        bool sc429Done = false;
        client.scamCheck(QJsonObject{{QStringLiteral("message_fingerprint"), QStringLiteral("sha256:429")}},
                         [&](bool ok, const QJsonObject &, const CloudScamQuota &q, const CloudApiError &err) {
                             QVERIFY(!ok);
                             QCOMPARE(err.httpStatus, 429);
                             QCOMPARE(err.code, QStringLiteral("quota_exceeded"));
                             QCOMPARE(err.retryAfterSec, 3600);
                             QCOMPARE(q.remaining, 0);
                             sc429Done = true;
                         });
        QTRY_VERIFY_WITH_TIMEOUT(sc429Done, 3000);

        // 401 token_reused clears tokens & emits sessionExpired
        simulateTokenReuseOnRefresh = true;
        QSignalSpy expSpy(&client, &CloudClient::sessionExpired);
        bool reuseDone = false;
        client.refreshSession([&](bool ok, const CloudApiError &err) {
            QVERIFY(!ok);
            QCOMPARE(err.httpStatus, 401);
            QCOMPARE(err.code, QStringLiteral("token_reused"));
            reuseDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(reuseDone, 3000);
        QCOMPARE(expSpy.count(), 1);
        QVERIFY(!client.isSignedIn());
        QVERIFY(secrets.loadSecret(QStringLiteral("_mailien_cloud"), QStringLiteral("mailien_cloud_refresh_token")).isEmpty());

        // Re-verify and test logout preserves unrelated BYOK/MCP/IMAP secrets
        simulateTokenReuseOnRefresh = false;
        bool reVerifyDone = false;
        client.verifyAuth(QStringLiteral("chg_test_1"), QStringLiteral("482913"), {}, [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            reVerifyDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(reVerifyDone, 3000);
        QVERIFY(client.isSignedIn());

        bool logoutDone = false;
        client.logout(true, [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            logoutDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(logoutDone, 3000);
        QVERIFY(!client.isSignedIn());
        QVERIFY(!client.hasSyncMasterKey());
        QCOMPARE(secrets.loadSecret(QStringLiteral("_mailien_scam_shield"), QStringLiteral("api_key_gemini")), QStringLiteral("AIza-keep-me"));
        QCOMPARE(secrets.loadSecret(QStringLiteral("acc_1"), QStringLiteral("imap_password")), QStringLiteral("pw-keep-me"));
    }

    void cloudSyncTwoMachinesConflictCompactionRotateResetAndPause() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        DbStore dbA(dir.filePath(QStringLiteral("machineA.db")));
        DbStore dbB(dir.filePath(QStringLiteral("machineB.db")));
        QVERIFY(dbA.open());
        QVERIFY(dbB.open());
        InMemorySecretStore secretsA, secretsB;

        seedMessage(dbA, QStringLiteral("acc1"), QStringLiteral("m1"), QStringLiteral("t1"),
                    QStringLiteral("<m1@ex>"), QStringLiteral("Alice"), QStringLiteral("alice@example.com"),
                    QStringLiteral("Hello"), QStringLiteral("Hi there"));
        seedMessage(dbB, QStringLiteral("acc1"), QStringLiteral("m1"), QStringLiteral("t1"),
                    QStringLiteral("<m1@ex>"), QStringLiteral("Alice"), QStringLiteral("alice@example.com"),
                    QStringLiteral("Hello"), QStringLiteral("Hi there"));

        StatefulSyncState serverState;
        MockCloudServer server;
        server.handler = [&](const HttpRequest &req) -> HttpResponse {
            if (req.path == QLatin1String("/v1/auth/verify")) {
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), QStringLiteral("tok_a")},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), QStringLiteral("mlr_a")},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_sync_1")},
                        {QStringLiteral("email"), QStringLiteral("sync@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), serverState.subStatus},
                        {QStringLiteral("current_period_end"), serverState.periodEnd},
                        {QStringLiteral("grace_until"), serverState.graceUntil}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/me")) {
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_sync_1")},
                        {QStringLiteral("email"), QStringLiteral("sync@example.com")}
                    }},
                    {QStringLiteral("subscription"), QJsonObject{
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), serverState.subStatus},
                        {QStringLiteral("cancel_at_period_end"), false},
                        {QStringLiteral("current_period_end"), serverState.periodEnd},
                        {QStringLiteral("grace_until"), serverState.graceUntil}
                    }},
                    {QStringLiteral("ai_usage"), QJsonObject{
                        {QStringLiteral("period"), QStringLiteral("2026-12")},
                        {QStringLiteral("used"), 1},
                        {QStringLiteral("limit"), 1500}
                    }},
                    {QStringLiteral("sync"), QJsonObject{
                        {QStringLiteral("latest_seq"), serverState.latestSeq},
                        {QStringLiteral("key_version"), serverState.keyVersion},
                        {QStringLiteral("snapshot_bytes"), 128}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/sync"))
                return serverState.handleSync(req);
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
        };
        QVERIFY(server.start());

        CloudClient clientA(&dbA, &secretsA);
        CloudClient clientB(&dbB, &secretsB);
        clientA.setBaseUrl(server.baseUrl());
        clientB.setBaseUrl(server.baseUrl());

        bool aLogged = false, bLogged = false;
        clientA.verifyAuth(QStringLiteral("c1"), QStringLiteral("111111"), QStringLiteral("laptop-a"), [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            aLogged = true;
        });
        clientB.verifyAuth(QStringLiteral("c2"), QStringLiteral("222222"), QStringLiteral("desktop-b"), [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            bLogged = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(aLogged && bLogged, 3000);

        CloudSyncManager syncA(&dbA, &clientA);
        CloudSyncManager syncB(&dbB, &clientB);
        syncA.setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        syncB.setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        syncA.setPushDebounceMsForTest(25);
        syncB.setPushDebounceMsForTest(25);

        // Populate Machine A syncable state + secrets that MUST NOT sync
        QVERIFY(dbA.trustScamSender(QStringLiteral("trusted-a@example.com")));
        QVERIFY(dbA.allowRemoteImages(QStringLiteral("sender"), QStringLiteral("images@example.com")));
        QVERIFY(dbA.setSetting(QStringLiteral("theme_mode"), QStringLiteral("dark")));
        QVERIFY(dbA.setSetting(QStringLiteral("scam_shield_label_name"), QStringLiteral("Phish Watch")));
        QVERIFY(dbA.setSetting(QStringLiteral("mcp_http_token"), QStringLiteral("SECRET-MCP-TOKEN")));
        QVERIFY(dbA.setSetting(QStringLiteral("scam_shield_api_key_gemini"), QStringLiteral("SECRET-GEMINI-KEY")));
        QVERIFY(dbA.setSetting(QStringLiteral("scam_shield_ai_base_url"), QStringLiteral("http://secret-local-ollama")));
        ScamAssessmentRecord verdictA;
        verdictA.messageId = QStringLiteral("acc1::m::m1");
        verdictA.threadId = QStringLiteral("acc1::t::t1");
        verdictA.accountId = QStringLiteral("acc1");
        verdictA.riskLevel = QStringLiteral("safe");
        verdictA.userVerdict = QStringLiteral("safe");
        verdictA.checkedAt = QDateTime::currentMSecsSinceEpoch();
        QVERIFY(dbA.upsertScamAssessment(verdictA));

        // 1. Machine A sets up vault
        bool setupDone = false;
        QString recoveryKey;
        syncA.setupNewVault([&](bool ok, const QString &rk, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            recoveryKey = rk;
            setupDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(setupDone, 3000);
        QVERIFY(!recoveryKey.isEmpty());
        QCOMPARE(serverState.latestSeq, qint64(1));
        QVERIFY(serverState.hasSnapshot);
        // Server blob must not contain plaintext secrets or emails
        const QByteArray serverSnapshotRaw = QJsonDocument(serverState.snapshotObj).toJson();
        QVERIFY(!serverSnapshotRaw.contains("SECRET-MCP-TOKEN"));
        QVERIFY(!serverSnapshotRaw.contains("trusted-a@example.com"));

        // 2. Machine B rejects wrong recovery key, accepts normalized valid recovery key
        bool wrongDone = false;
        syncB.unlockWithRecoveryKey(QStringLiteral("AAAAA-AAAAA-AAAAA-AAAAA-AAAAA-AAAAA"), [&](bool ok, const QString &) {
            QVERIFY(!ok);
            wrongDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(wrongDone, 3000);
        QVERIFY(!clientB.hasSyncMasterKey());
        QVERIFY(!dbB.isScamSenderTrusted(QStringLiteral("trusted-a@example.com")));

        QSignalSpy mergedSpyB(&syncB, &CloudSyncManager::remoteStateMerged);
        QString normalizedVariant = recoveryKey.toLower();
        normalizedVariant.replace(QLatin1Char('-'), QLatin1Char(' '));
        bool unlockDone = false;
        syncB.unlockWithRecoveryKey(normalizedVariant, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            unlockDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(unlockDone, 3000);
        QCOMPARE(mergedSpyB.count(), 1);
        QVERIFY(dbB.isScamSenderTrusted(QStringLiteral("trusted-a@example.com")));
        QVERIFY(dbB.allowedRemoteImages(QStringLiteral("sender")).contains(QStringLiteral("images@example.com")));
        QCOMPARE(dbB.setting(QStringLiteral("theme_mode")), QStringLiteral("dark"));
        QCOMPARE(dbB.setting(QStringLiteral("scam_shield_label_name")), QStringLiteral("Phish Watch"));
        QCOMPARE(dbB.scamAssessment(QStringLiteral("acc1::m::m1")).userVerdict, QStringLiteral("safe"));
        // Verify ZERO secrets synced to Machine B
        QVERIFY(dbB.setting(QStringLiteral("mcp_http_token")).isEmpty());
        QVERIFY(dbB.setting(QStringLiteral("scam_shield_api_key_gemini")).isEmpty());
        QVERIFY(dbB.setting(QStringLiteral("scam_shield_ai_base_url")).isEmpty());

        // 3. Test 409 Conflict merge + retry:
        // Machine B pushes a delta (seq=2) while Machine A still thinks latestSeq == 1
        QVERIFY(dbB.trustScamSender(QStringLiteral("charlie-b@example.com")));
        QTRY_COMPARE_WITH_TIMEOUT(serverState.latestSeq, qint64(2), 3000);
        QCOMPARE(syncA.lastSeq(), qint64(1));

        // Now Machine A mutates locally; 25ms debounced push sends base_seq=1 -> gets 409 -> merges seq=2 -> retries at base_seq=2 -> seq=3!
        QSignalSpy mergedSpyA(&syncA, &CloudSyncManager::remoteStateMerged);
        QVERIFY(dbA.trustScamSender(QStringLiteral("dave-a@example.com")));
        QTRY_COMPARE_WITH_TIMEOUT(serverState.latestSeq, qint64(3), 3000);
        QVERIFY(mergedSpyA.count() >= 1);
        QVERIFY(dbA.isScamSenderTrusted(QStringLiteral("charlie-b@example.com")));
        QVERIFY(dbA.isScamSenderTrusted(QStringLiteral("dave-a@example.com")));

        // Machine B pulls seq=3 and sees Dave too
        bool bPullDone = false;
        syncB.syncNow([&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            bPullDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(bPullDone, 3000);
        QVERIFY(dbB.isScamSenderTrusted(QStringLiteral("dave-a@example.com")));

        // 4. Test needs_compaction: true -> exports snapshot and server prunes deltas
        serverState.forceCompactionNextDelta = true;
        QVERIFY(dbA.trustScamSender(QStringLiteral("compact@example.com")));
        // Delta becomes seq=4 (needs_compaction: true) -> immediate snapshot becomes seq=5 and prunes deltas!
        QTRY_COMPARE_WITH_TIMEOUT(serverState.latestSeq, qint64(5), 3000);
        QCOMPARE(serverState.snapshotObj.value(QStringLiteral("seq")).toInteger(), qint64(5));
        QVERIFY(serverState.deltas.isEmpty());

        // Machine B has m_lastSeq == 3 (> 0). Initial GET with include_snapshot=false gets
        // latest_seq=5, snapshot=null, deltas=[], so Machine B must re-fetch with include_snapshot=true
        // and merge the compacted snapshot instead of silently skipping seq 4..5!
        QCOMPARE(syncB.lastSeq(), qint64(3));
        bool bCompactPullDone = false;
        syncB.syncNow([&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            bCompactPullDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(bCompactPullDone, 3000);
        QCOMPARE(syncB.lastSeq(), qint64(5));
        QVERIFY(dbB.isScamSenderTrusted(QStringLiteral("compact@example.com")));

        // 5. Key rotation bumps key_version and uploads new snapshot
        bool rotDone = false;
        QString rotatedKey;
        syncA.rotateSyncKey([&](bool ok, const QString &rk, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            rotatedKey = rk;
            rotDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(rotDone, 3000);
        QVERIFY(rotatedKey != recoveryKey);
        QCOMPARE(serverState.keyVersion, 2);
        QCOMPARE(syncA.keyVersion(), 2);

        // 6. Reset Cloud Sync Vault deletes server state & re-uploads under new key
        bool resetDone = false;
        QString resetKey;
        syncA.resetSyncVault([&](bool ok, const QString &rk, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            resetKey = rk;
            resetDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(resetDone, 3000);
        QVERIFY(resetKey != rotatedKey);
        QCOMPARE(serverState.latestSeq, qint64(1));
        QCOMPARE(serverState.keyVersion, 1);

        // Machine B with old key fails unlock, succeeds with resetKey
        bool bOldFail = false;
        syncB.unlockWithRecoveryKey(rotatedKey, [&](bool ok, const QString &) {
            QVERIFY(!ok);
            bOldFail = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(bOldFail, 3000);
        bool bNewOk = false;
        syncB.unlockWithRecoveryKey(resetKey, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            bNewOk = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(bNewOk, 3000);
        QVERIFY(dbB.isScamSenderTrusted(QStringLiteral("compact@example.com")));

        // 7. Subscription 402 / canceled pause preserves local SQLite data
        serverState.subStatus = QStringLiteral("canceled");
        serverState.periodEnd = QDateTime::currentSecsSinceEpoch() - 40LL * 86400LL; // past 30d read-only window
        bool meCancelDone = false;
        clientA.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meCancelDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(meCancelDone, 3000);
        QVERIFY(!clientA.canWriteSync());

        QSignalSpy pauseSpy(&syncA, &CloudSyncManager::syncPaused);
        bool pausedSyncDone = false;
        syncA.syncNow([&](bool ok, const QString &) {
            QVERIFY(!ok);
            pausedSyncDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(pausedSyncDone, 3000);
        QVERIFY(syncA.isPaused());
        QVERIFY(pauseSpy.count() >= 1);
        // Local SQLite data remains untouched!
        QVERIFY(dbA.isScamSenderTrusted(QStringLiteral("trusted-a@example.com")));
        QVERIFY(dbA.isScamSenderTrusted(QStringLiteral("compact@example.com")));
        QCOMPARE(dbA.setting(QStringLiteral("theme_mode")), QStringLiteral("dark"));
    }

    void scamShieldMailienCloudVerdictFingerprintRefreshAndFallback() {
        QCOMPARE(ScamShield::defaultModelForProvider(QStringLiteral("mailien_cloud")), QStringLiteral("gemini-2.5-flash"));
        QCOMPARE(ScamShield::defaultBaseUrlForProvider(QStringLiteral("mailien_cloud")),
                 QStringLiteral("https://mailien-api.caballus.tech"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        DbStore db(dir.filePath(QStringLiteral("scam_cloud.db")));
        QVERIFY(db.open());
        InMemorySecretStore secrets;
        SyncEngine sync(&db, &secrets);

        // Seed suspicious email (score >= 25 locally: gift card + urgency from unknown gmail)
        seedMessage(db, QStringLiteral("acc_sc"), QStringLiteral("m_phish"), QStringLiteral("t_phish"),
                    QStringLiteral("<phish-99@bad.example>"), QStringLiteral("CEO"),
                    QStringLiteral("ceo.urgent.gmail@gmail.com"),
                    QStringLiteral("Quick favor?"),
                    QStringLiteral("Are you free? Need Apple gift card codes right now, keep this confidential."));

        MockCloudServer server;
        QString activeAccess = QStringLiteral("jwt_scam_1");
        bool failFirstScamCheck401 = true;
        QString mode = QStringLiteral("ok");
        QJsonObject lastPayload;
        QMap<QString, QJsonObject> payloadsBySubject;

        server.handler = [&](const HttpRequest &req) -> HttpResponse {
            if (req.path == QLatin1String("/v1/auth/verify")) {
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), activeAccess},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), QStringLiteral("mlr_scam_1")},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_scam_42")},
                        {QStringLiteral("email"), QStringLiteral("u@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), QStringLiteral("active")}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/refresh")) {
                activeAccess = QStringLiteral("jwt_scam_2");
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), activeAccess},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), QStringLiteral("mlr_scam_2")},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_scam_42")},
                        {QStringLiteral("email"), QStringLiteral("u@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                        {QStringLiteral("status"), QStringLiteral("active")}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/ai/scam-check") || req.path == QLatin1String("/test-scam-check")) {
                if (req.path == QLatin1String("/v1/ai/scam-check")
                    && req.headers.value("authorization") != QByteArray("Bearer ") + activeAccess.toUtf8())
                    return errorResp(401, QStringLiteral("unauthorized"), QStringLiteral("Expired JWT"));
                if (failFirstScamCheck401) {
                    failFirstScamCheck401 = false;
                    return errorResp(401, QStringLiteral("token_expired"), QStringLiteral("Expired JWT"));
                }
                lastPayload = QJsonDocument::fromJson(req.body).object();
                const QString subj = lastPayload.value(QStringLiteral("context")).toObject().value(QStringLiteral("subject")).toString();
                payloadsBySubject.insert(subj, lastPayload);
                if (mode == QLatin1String("402"))
                    return errorResp(402, QStringLiteral("subscription_inactive"), QStringLiteral("Subscription inactive."));
                if (mode == QLatin1String("429")) {
                    return errorResp(429, QStringLiteral("quota_exceeded"), QStringLiteral("Monthly limit reached."), 120,
                                     {{"X-Quota-Limit", "1500"}, {"X-Quota-Remaining", "0"}, {"X-Quota-Reset", "1790000000"}});
                }
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("verdict"), QStringLiteral("likely_scam")},
                    {QStringLiteral("confidence"), 0.96},
                    {QStringLiteral("red_flags"), QJsonArray{QStringLiteral("Solicits Apple gift cards under confidentiality.")}},
                    {QStringLiteral("summary"), QStringLiteral("Managed Mailien Cloud AI confirmed gift-card social engineering.")},
                    {QStringLiteral("model"), QStringLiteral("gemini-2.5-flash")},
                    {QStringLiteral("cached"), false},
                    {QStringLiteral("usage"), QJsonObject{{QStringLiteral("used"), 12}, {QStringLiteral("limit"), 1500}}}
                }, {{"X-Quota-Limit", "1500"}, {"X-Quota-Remaining", "1488"}, {"X-Quota-Reset", "1790000000"}});
            }
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
        };
        QVERIFY(server.start());

        CloudClient cloudClient(&db, &secrets);
        cloudClient.setBaseUrl(server.baseUrl());
        bool authDone = false;
        cloudClient.verifyAuth(QStringLiteral("c"), QStringLiteral("123456"), {}, [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            authDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(authDone, 3000);

        ScamShield shield(&db, &secrets, &sync, false, nullptr, &cloudClient);
        ScamShieldConfig cfg = shield.config();
        cfg.enabled = true;
        cfg.aiEnabled = true;
        cfg.aiProvider = QStringLiteral("mailien_cloud");
        cfg.desktopNotifications = false;
        shield.setConfig(cfg);
        QVERIFY(!shield.hasApiKey(QStringLiteral("mailien_cloud"))); // No BYOK key needed

        // 1. scanRecentUnassessed triggers mailien_cloud AI (with 401 refresh + retry)
        shield.scanRecentUnassessed(10);
        QTRY_COMPARE_WITH_TIMEOUT(db.scamAssessment(QStringLiteral("acc_sc::m::m_phish")).aiVerdict,
                                  QStringLiteral("likely_scam"), 3000);

        const ScamAssessmentRecord phishRec = db.scamAssessment(QStringLiteral("acc_sc::m::m_phish"));
        QCOMPARE(phishRec.aiProvider, QStringLiteral("mailien_cloud"));
        QVERIFY(phishRec.aiSummary.contains(QStringLiteral("Mailien Cloud AI")));
        QVERIFY(phishRec.score >= 85);
        QCOMPARE(cloudClient.aiUsageUsed(), 12);

        // Verify exact sha256(userId + ":" + rfcMessageId) fingerprint
        const QJsonObject phishPayload = payloadsBySubject.value(QStringLiteral("Quick favor?"));
        const QString expectedFp = QStringLiteral("sha256:") + QString::fromLatin1(
            QCryptographicHash::hash(QByteArray("usr_scam_42:<phish-99@bad.example>"), QCryptographicHash::Sha256).toHex());
        QCOMPARE(phishPayload.value(QStringLiteral("message_fingerprint")).toString(), expectedFp);
        QCOMPARE(phishPayload.value(QStringLiteral("force_fresh")).toBool(), false);
        QVERIFY(phishPayload.value(QStringLiteral("context")).isObject());

        // 2. 402 fallback preserves local heuristic assessment & surfaces clear error
        seedMessage(db, QStringLiteral("acc_sc"), QStringLiteral("m_402"), QStringLiteral("t_402"),
                    QString(), QStringLiteral("Vendor"),
                    QStringLiteral("vendor.urgent@gmail.com"),
                    QStringLiteral("Urgent vendor favor"),
                    QStringLiteral("Need Apple gift card codes right now, do not call."));
        mode = QStringLiteral("402");
        bool done402 = false;
        ScamAssessmentRecord rec402;
        QString err402;
        shield.checkMessage(QStringLiteral("acc_sc::m::m_402"), true, [&](const ScamAssessmentRecord &r, const QString &err) {
            rec402 = r;
            err402 = err;
            done402 = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done402, 3000);
        QVERIFY(err402.contains(QStringLiteral("402")));
        QVERIFY(rec402.score >= 40);
        QCOMPARE(rec402.aiVerdict, QString());
        QCOMPARE(lastPayload.value(QStringLiteral("force_fresh")).toBool(), true);
        // Empty rfcMessageId falls back to msg.id in fingerprint
        const QString expectedFallbackFp = QStringLiteral("sha256:") + QString::fromLatin1(
            QCryptographicHash::hash(QByteArray("usr_scam_42:acc_sc::m::m_402"), QCryptographicHash::Sha256).toHex());
        QCOMPARE(lastPayload.value(QStringLiteral("message_fingerprint")).toString(), expectedFallbackFp);
        QVERIFY(db.scamAssessment(QStringLiteral("acc_sc::m::m_402")).score >= 40);
        QCOMPARE(db.scamAssessment(QStringLiteral("acc_sc::m::m_402")).aiVerdict, QString());

        // 3. 429 fallback preserves local heuristic assessment & surfaces quota error
        seedMessage(db, QStringLiteral("acc_sc"), QStringLiteral("m_429"), QStringLiteral("t_429"),
                    QStringLiteral("<quota-429@bad.example>"), QStringLiteral("Payroll"),
                    QStringLiteral("payroll.update@gmail.com"),
                    QStringLiteral("Urgent payment"),
                    QStringLiteral("Send wire transfer immediately, keep this confidential."));
        mode = QStringLiteral("429");
        bool done429 = false;
        ScamAssessmentRecord rec429;
        QString err429;
        shield.checkMessage(QStringLiteral("acc_sc::m::m_429"), true, [&](const ScamAssessmentRecord &r, const QString &err) {
            rec429 = r;
            err429 = err;
            done429 = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done429, 3000);
        QVERIFY(err429.contains(QStringLiteral("429")));
        QVERIFY(rec429.score >= 40);
        QCOMPARE(rec429.aiVerdict, QString());
        QVERIFY(db.scamAssessment(QStringLiteral("acc_sc::m::m_429")).score >= 40);
        QCOMPARE(db.scamAssessment(QStringLiteral("acc_sc::m::m_429")).aiVerdict, QString());

        // 4. Test endpoint override without signed-in CloudClient
        mode = QStringLiteral("ok");
        ScamShield overrideShield(&db, &secrets, &sync, false, nullptr, nullptr);
        overrideShield.setConfig(cfg);
        overrideShield.setEndpointOverrideForTest(server.baseUrl() + QStringLiteral("/test-scam-check"));
        bool overrideDone = false;
        ScamAssessmentRecord overrideRec;
        overrideShield.checkMessage(QStringLiteral("acc_sc::m::m_429"), true, [&](const ScamAssessmentRecord &r, const QString &err) {
            QVERIFY2(err.isEmpty(), qPrintable(err));
            overrideRec = r;
            overrideDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(overrideDone, 3000);
        QCOMPARE(overrideRec.aiVerdict, QStringLiteral("likely_scam"));
        QCOMPARE(overrideRec.aiProvider, QStringLiteral("mailien_cloud"));
    }

    void syncableKeysExactBoundaryAndReadOnlyWindowAndConcurrentRefresh() {
        // Verify exact 14 syncable preference keys from Section 3.3 and zero secret keys
        const QSet<QString> expected14 = {
            QStringLiteral("theme_mode"),
            QStringLiteral("remote_images_default"),
            QStringLiteral("notifications_enabled"),
            QStringLiteral("keep_in_tray"),
            QStringLiteral("event_reminders_enabled"),
            QStringLiteral("calendar_dedupe_events"),
            QStringLiteral("scam_shield_enabled"),
            QStringLiteral("scam_shield_auto_label"),
            QStringLiteral("scam_shield_label_name"),
            QStringLiteral("scam_shield_notifications"),
            QStringLiteral("scam_shield_ai_provider"),
            QStringLiteral("scam_shield_ai_model"),
            QStringLiteral("mcp_allow_send"),
            QStringLiteral("mcp_allow_permanent_delete"),
        };
        QCOMPARE(DbStore::syncablePreferenceKeys(), expected14);
        QVERIFY(!DbStore::syncablePreferenceKeys().contains(QStringLiteral("scam_shield_ai_base_url")));
        QVERIFY(!DbStore::syncablePreferenceKeys().contains(QStringLiteral("mcp_http_token")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        DbStore db(dir.filePath(QStringLiteral("edge.db")));
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        MockCloudServer server;
        QString access = QStringLiteral("tok_edge_1");
        QString refresh = QStringLiteral("mlr_edge_1");
        int refreshCount = 0;
        bool requireNewToken = true;
        StatefulSyncState syncState;
        syncState.subStatus = QStringLiteral("canceled");
        syncState.periodEnd = QDateTime::currentSecsSinceEpoch() - 5LL * 86400LL; // within 30d read-only window

        // Pre-populate server with a valid encrypted delta/snapshot for usr_edge
        const QByteArray salt = CloudCrypto::generateSalt();
        const QString pass = QStringLiteral("my custom passphrase 2026!");
        const QByteArray msk = CloudCrypto::deriveMasterKey(pass, salt, CloudCrypto::KdfParams::fastForTests());
        QJsonObject remoteSnapPayload{
            {QStringLiteral("schema_version"), 1},
            {QStringLiteral("exported_at"), 1765574948000LL},
            {QStringLiteral("scam_trusted_senders"), QJsonArray{QJsonObject{
                {QStringLiteral("sender_email"), QStringLiteral("readonly-pull@example.com")},
                {QStringLiteral("created_at"), 1765574948000LL}
            }}},
            {QStringLiteral("remote_image_allowlist"), QJsonArray{}},
            {QStringLiteral("scam_user_verdicts"), QJsonArray{}},
            {QStringLiteral("preferences"), QJsonObject{}}
        };
        QByteArray nonce, ct;
        QVERIFY(CloudCrypto::encryptSyncPayload(msk, remoteSnapPayload, QStringLiteral("usr_edge"), 1, 1,
                                                QStringLiteral("snapshot"), &nonce, &ct));
        syncState.latestSeq = 1;
        syncState.keyVersion = 1;
        syncState.kdfSaltB64 = QString::fromLatin1(salt.toBase64());
        syncState.hasSnapshot = true;
        syncState.snapshotObj = QJsonObject{
            {QStringLiteral("seq"), 1},
            {QStringLiteral("schema_version"), 1},
            {QStringLiteral("key_version"), 1},
            {QStringLiteral("alg"), QStringLiteral("xchacha20-poly1305")},
            {QStringLiteral("nonce_b64"), QString::fromLatin1(nonce.toBase64())},
            {QStringLiteral("ciphertext_b64"), QString::fromLatin1(ct.toBase64())},
            {QStringLiteral("updated_at"), 1765574948000LL}
        };

        server.handler = [&](const HttpRequest &req) -> HttpResponse {
            const QJsonObject body = req.body.isEmpty() ? QJsonObject() : QJsonDocument::fromJson(req.body).object();
            if (req.path == QLatin1String("/v1/auth/verify")) {
                if (!body.contains(QStringLiteral("token")))
                    return errorResp(400, QStringLiteral("missing_token"), QStringLiteral("Expected magic token"));
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), access},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), refresh},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_edge")},
                        {QStringLiteral("email"), QStringLiteral("edge@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_annual")},
                        {QStringLiteral("status"), syncState.subStatus},
                        {QStringLiteral("current_period_end"), syncState.periodEnd},
                        {QStringLiteral("grace_until"), QJsonValue::Null}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/refresh")) {
                refreshCount++;
                access = QStringLiteral("tok_edge_2");
                refresh = QStringLiteral("mlr_edge_2");
                requireNewToken = false;
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), access},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), refresh},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_edge")},
                        {QStringLiteral("email"), QStringLiteral("edge@example.com")},
                        {QStringLiteral("plan"), QStringLiteral("pro_annual")},
                        {QStringLiteral("status"), syncState.subStatus},
                        {QStringLiteral("current_period_end"), syncState.periodEnd}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/me")) {
                if (requireNewToken || req.headers.value("authorization") != QByteArray("Bearer ") + access.toUtf8())
                    return errorResp(401, QStringLiteral("token_expired"), QStringLiteral("Expired"));
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("user"), QJsonObject{{QStringLiteral("id"), QStringLiteral("usr_edge")}, {QStringLiteral("email"), QStringLiteral("edge@example.com")}}},
                    {QStringLiteral("subscription"), QJsonObject{
                        {QStringLiteral("plan"), QStringLiteral("pro_annual")},
                        {QStringLiteral("status"), syncState.subStatus},
                        {QStringLiteral("cancel_at_period_end"), true},
                        {QStringLiteral("current_period_end"), syncState.periodEnd}
                    }},
                    {QStringLiteral("ai_usage"), QJsonObject{{QStringLiteral("period"), QStringLiteral("2026-12")}, {QStringLiteral("used"), 0}, {QStringLiteral("limit"), 1500}}},
                    {QStringLiteral("sync"), QJsonObject{{QStringLiteral("latest_seq"), syncState.latestSeq}, {QStringLiteral("key_version"), 1}, {QStringLiteral("snapshot_bytes"), 64}}}
                });
            }
            if (req.path == QLatin1String("/v1/sync"))
                return syncState.handleSync(req);
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
        };
        QVERIFY(server.start());

        CloudClient client(&db, &secrets);
        client.setBaseUrl(server.baseUrl());

        // Verify magic-link token path (isMagicToken = true)
        bool verifyOk = false;
        client.verifyAuth(QStringLiteral("chg_magic"), QStringLiteral("magic_tok_xyz"), {}, [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            verifyOk = true;
        }, true);
        QTRY_VERIFY_WITH_TIMEOUT(verifyOk, 3000);
        QVERIFY(!client.canWriteSync());
        QVERIFY(client.canReadSync()); // 30-day canceled read-only window

        // Concurrent 401 requests coalesce into ONE /v1/auth/refresh call
        int meDoneCount = 0;
        client.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meDoneCount++;
        });
        client.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meDoneCount++;
        });
        QTRY_COMPARE_WITH_TIMEOUT(meDoneCount, 2, 3000);
        QCOMPARE(refreshCount, 1);
        QVERIFY(client.cancelAtPeriodEnd());

        // Verify 30-day read-only sync window covers unpaid and past_due-past-grace as well as canceled
        {
            const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
            StatefulSyncState roState;
            roState.subStatus = QStringLiteral("past_due");
            roState.periodEnd = nowSec - 20LL * 86400LL;
            roState.graceUntil = nowSec - 5LL * 86400LL; // past 7-day grace, within 30d read window
            MockCloudServer roServer;
            roServer.handler = [&](const HttpRequest &req) -> HttpResponse {
                if (req.path == QLatin1String("/v1/auth/verify")) {
                    return jsonResp(200, QJsonObject{
                        {QStringLiteral("access_token"), QStringLiteral("t_ro")},
                        {QStringLiteral("expires_in_sec"), 900},
                        {QStringLiteral("refresh_token"), QStringLiteral("r_ro")},
                        {QStringLiteral("user"), QJsonObject{
                            {QStringLiteral("id"), QStringLiteral("usr_ro")},
                            {QStringLiteral("email"), QStringLiteral("ro@example.com")},
                            {QStringLiteral("plan"), QStringLiteral("pro_monthly")},
                            {QStringLiteral("status"), roState.subStatus},
                            {QStringLiteral("current_period_end"), roState.periodEnd},
                            {QStringLiteral("grace_until"), roState.graceUntil}
                        }}
                    });
                }
                return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
            };
            QVERIFY(roServer.start());
            DbStore roDb(dir.filePath(QStringLiteral("ro.db")));
            QVERIFY(roDb.open());
            InMemorySecretStore roSec;
            CloudClient roClient(&roDb, &roSec);
            roClient.setBaseUrl(roServer.baseUrl());
            bool roDone1 = false;
            roClient.verifyAuth(QStringLiteral("c"), QStringLiteral("111111"), {}, [&](bool ok, const CloudApiError &) {
                QVERIFY(ok);
                roDone1 = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(roDone1, 3000);
            QVERIFY(!roClient.isProEntitled());
            QVERIFY(!roClient.canWriteSync());
            QVERIFY(roClient.canReadSync());

            roState.subStatus = QStringLiteral("unpaid");
            roState.graceUntil = 0;
            bool roDone2 = false;
            roClient.verifyAuth(QStringLiteral("c"), QStringLiteral("111111"), {}, [&](bool ok, const CloudApiError &) {
                QVERIFY(ok);
                roDone2 = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(roDone2, 3000);
            QVERIFY(!roClient.canWriteSync());
            QVERIFY(roClient.canReadSync());
        }

        // Arbitrary passphrase unlock works in read-only window, pulls snapshot, and pauses writes
        CloudSyncManager syncMgr(&db, &client);
        syncMgr.setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        bool unlockOk = false;
        syncMgr.unlockWithRecoveryKey(pass, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            unlockOk = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(unlockOk, 3000);
        QVERIFY(db.isScamSenderTrusted(QStringLiteral("readonly-pull@example.com")));

        // Calling syncNow in read-only window still pulls cleanly while flagging paused for writes
        bool roSyncDone = false;
        syncMgr.syncNow([&](bool ok, const QString &) {
            QVERIFY(ok);
            roSyncDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(roSyncDone, 3000);
        QVERIFY(syncMgr.isPaused());
    }

    void customServerUrlValidationPersistenceEnvOverrideSwitchAndSelfHostedEntitlement() {
        struct EnvGuard {
            bool had = qEnvironmentVariableIsSet("MAILIEN_CLOUD_API_URL");
            QByteArray prev = qgetenv("MAILIEN_CLOUD_API_URL");
            ~EnvGuard() {
                if (had)
                    qputenv("MAILIEN_CLOUD_API_URL", prev);
                else
                    qunsetenv("MAILIEN_CLOUD_API_URL");
            }
        } envGuard;
        qunsetenv("MAILIEN_CLOUD_API_URL");

        // 1. URL validation & normalization
        QString err;
        QCOMPARE(CloudClient::normalizeApiUrl(QString(), &err), QString::fromLatin1(CloudClient::kDefaultBaseUrl));
        QVERIFY(err.isEmpty());
        QCOMPARE(CloudClient::normalizeApiUrl(QStringLiteral("   \t  "), &err), QString::fromLatin1(CloudClient::kDefaultBaseUrl));
        QVERIFY(err.isEmpty());
        QCOMPARE(CloudClient::normalizeApiUrl(QStringLiteral("http://localhost:8080/"), &err), QStringLiteral("http://localhost:8080"));
        QCOMPARE(CloudClient::normalizeApiUrl(QStringLiteral("HTTP://127.0.0.1:8080///"), &err), QStringLiteral("http://127.0.0.1:8080"));
        QCOMPARE(CloudClient::normalizeApiUrl(QStringLiteral("https://mail.tailnet-abc.ts.net/mailien/"), &err),
                 QStringLiteral("https://mail.tailnet-abc.ts.net/mailien"));
        QCOMPARE(CloudClient::normalizeApiUrl(QStringLiteral("http://[::1]:8080/"), &err), QStringLiteral("http://[::1]:8080"));

        const QStringList invalidUrls = {
            QStringLiteral("localhost:8080"),
            QStringLiteral("ftp://example.com"),
            QStringLiteral("https://"),
            QStringLiteral("http:///path"),
            QStringLiteral("https://user:pass@example.com"),
            QStringLiteral("https://@example.com"),
            QStringLiteral("https://example.com?foo=1"),
            QStringLiteral("https://example.com#frag"),
            QStringLiteral("http://bad host:8080"),
            QStringLiteral("http://example.com:0"),
        };
        for (const QString &bad : invalidUrls) {
            err.clear();
            QCOMPARE(CloudClient::normalizeApiUrl(bad, &err), QString());
            QVERIFY2(!err.isEmpty(), qPrintable(QStringLiteral("Expected error for %1").arg(bad)));
        }

        // Verify mailien_cloud_api_url is strictly local (never in syncablePreferenceKeys)
        QVERIFY(!DbStore::syncablePreferenceKeys().contains(QString::fromLatin1(CloudClient::kApiUrlSettingKey)));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        DbStore db(dir.filePath(QStringLiteral("selfhost.db")));
        QVERIFY(db.open());
        InMemorySecretStore secrets;

        // 2. Persistence across CloudClient instances
        {
            CloudClient c1(&db, &secrets);
            QVERIFY(!c1.isBaseUrlEnvOverridden());
            QVERIFY(!c1.isCustomBaseUrl());
            QCOMPARE(c1.baseUrl(), QString::fromLatin1(CloudClient::kDefaultBaseUrl));

            QVERIFY(c1.updateBaseUrl(QStringLiteral("https://selfhost.example.ts.net:8443/"), &err));
            QVERIFY(err.isEmpty());
            QCOMPARE(c1.baseUrl(), QStringLiteral("https://selfhost.example.ts.net:8443"));
            QVERIFY(c1.isCustomBaseUrl());
            QCOMPARE(db.setting(QString::fromLatin1(CloudClient::kApiUrlSettingKey)),
                     QStringLiteral("https://selfhost.example.ts.net:8443"));
        }
        {
            CloudClient c2(&db, &secrets);
            QVERIFY(!c2.isBaseUrlEnvOverridden());
            QCOMPARE(c2.baseUrl(), QStringLiteral("https://selfhost.example.ts.net:8443"));
            QVERIFY(c2.isCustomBaseUrl());

            QVERIFY(c2.updateBaseUrl(QString(), &err));
            QCOMPARE(c2.baseUrl(), QString::fromLatin1(CloudClient::kDefaultBaseUrl));
            QVERIFY(!c2.isCustomBaseUrl());
            QVERIFY(db.setting(QString::fromLatin1(CloudClient::kApiUrlSettingKey)).isEmpty());
        }
        {
            CloudClient c3(&db, &secrets);
            QCOMPARE(c3.baseUrl(), QString::fromLatin1(CloudClient::kDefaultBaseUrl));
        }

        // 3. MAILIEN_CLOUD_API_URL env override precedence (does not overwrite DB setting)
        QVERIFY(db.setSetting(QString::fromLatin1(CloudClient::kApiUrlSettingKey), QStringLiteral("https://persisted.example.com")));
        qputenv("MAILIEN_CLOUD_API_URL", "http://127.0.0.1:9090/");
        {
            CloudClient envClient(&db, &secrets);
            QVERIFY(envClient.isBaseUrlEnvOverridden());
            QCOMPARE(envClient.baseUrl(), QStringLiteral("http://127.0.0.1:9090"));
            QCOMPARE(db.setting(QString::fromLatin1(CloudClient::kApiUrlSettingKey)), QStringLiteral("https://persisted.example.com"));
            QVERIFY(!envClient.updateBaseUrl(QStringLiteral("https://other.example.com"), &err));
            QVERIFY(!err.isEmpty());
            QCOMPARE(envClient.baseUrl(), QStringLiteral("http://127.0.0.1:9090"));
            QCOMPARE(db.setting(QString::fromLatin1(CloudClient::kApiUrlSettingKey)), QStringLiteral("https://persisted.example.com"));
        }
        qunsetenv("MAILIEN_CLOUD_API_URL");
        QVERIFY(db.setSetting(QString::fromLatin1(CloudClient::kApiUrlSettingKey), QString()));

        // 4. Self-hosted plan entitlement + automatic sign-out + sync cursor reset on URL switch
        StatefulSyncState syncState1;
        syncState1.requirePro = false;
        int srv1AuthHits = 0;
        int srv2AuthHits = 0;
        int meAiLimit = 0;

        MockCloudServer server1;
        server1.handler = [&](const HttpRequest &req) -> HttpResponse {
            if (req.path == QLatin1String("/v1/auth/start")) {
                srv1AuthHits++;
                return jsonResp(202, QJsonObject{{QStringLiteral("challenge_id"), QStringLiteral("chg_s1")}, {QStringLiteral("expires_in_sec"), 600}});
            }
            if (req.path == QLatin1String("/v1/auth/verify")) {
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("access_token"), QStringLiteral("tok_s1")},
                    {QStringLiteral("expires_in_sec"), 900},
                    {QStringLiteral("refresh_token"), QStringLiteral("mlr_s1")},
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_s1")},
                        {QStringLiteral("email"), QStringLiteral("owner@selfhost.local")},
                        {QStringLiteral("plan"), QStringLiteral("self_hosted")},
                        {QStringLiteral("status"), QStringLiteral("active")}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/auth/me")) {
                return jsonResp(200, QJsonObject{
                    {QStringLiteral("user"), QJsonObject{
                        {QStringLiteral("id"), QStringLiteral("usr_s1")},
                        {QStringLiteral("email"), QStringLiteral("owner@selfhost.local")}
                    }},
                    {QStringLiteral("subscription"), QJsonObject{
                        {QStringLiteral("plan"), QStringLiteral("self_hosted")},
                        {QStringLiteral("status"), QStringLiteral("active")},
                        {QStringLiteral("cancel_at_period_end"), false}
                    }},
                    {QStringLiteral("ai_usage"), QJsonObject{
                        {QStringLiteral("period"), QStringLiteral("2026-12")},
                        {QStringLiteral("used"), 0},
                        {QStringLiteral("limit"), meAiLimit}
                    }},
                    {QStringLiteral("sync"), QJsonObject{
                        {QStringLiteral("latest_seq"), syncState1.latestSeq},
                        {QStringLiteral("key_version"), syncState1.keyVersion},
                        {QStringLiteral("snapshot_bytes"), 64}
                    }}
                });
            }
            if (req.path == QLatin1String("/v1/sync"))
                return syncState1.handleSync(req);
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
        };
        QVERIFY(server1.start());

        MockCloudServer server2;
        server2.handler = [&](const HttpRequest &req) -> HttpResponse {
            if (req.path == QLatin1String("/v1/auth/start")) {
                srv2AuthHits++;
                return jsonResp(202, QJsonObject{{QStringLiteral("challenge_id"), QStringLiteral("chg_s2")}, {QStringLiteral("expires_in_sec"), 600}});
            }
            return errorResp(404, QStringLiteral("not_found"), QStringLiteral("Not found"));
        };
        QVERIFY(server2.start());

        CloudClient client(&db, &secrets);
        CloudSyncManager syncMgr(&db, &client);
        syncMgr.setKdfParamsForTest(CloudCrypto::KdfParams::fastForTests());
        QVERIFY(client.updateBaseUrl(server1.baseUrl(), &err));

        bool verified = false;
        client.verifyAuth(QStringLiteral("chg_s1"), QStringLiteral("123456"), QStringLiteral("desktop"), [&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            verified = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(verified, 3000);
        QVERIFY(client.isSignedIn());
        QVERIFY(client.isSelfHosted());
        QVERIFY(client.isProEntitled());
        QVERIFY(client.canWriteSync());
        QVERIFY(client.canReadSync());

        bool meDone = false;
        client.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(meDone, 3000);
        QCOMPARE(client.aiUsageLimit(), 0);

        meAiLimit = 100000;
        meDone = false;
        client.fetchMe([&](bool ok, const CloudApiError &) {
            QVERIFY(ok);
            meDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(meDone, 3000);
        QCOMPARE(client.aiUsageLimit(), 100000);

        bool vaultOk = false;
        syncMgr.setupNewVault([&](bool ok, const QString &, const QString &vErr) {
            QVERIFY2(ok, qPrintable(vErr));
            vaultOk = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(vaultOk, 3000);
        QVERIFY(client.hasSyncMasterKey());
        QCOMPARE(syncMgr.lastSeq(), qint64(1));

        // Updating to the SAME normalized URL preserves auth & sync state
        QVERIFY(client.updateBaseUrl(server1.baseUrl() + QStringLiteral("/"), &err));
        QVERIFY(client.isSignedIn());
        QVERIFY(client.hasSyncMasterKey());
        QCOMPARE(syncMgr.lastSeq(), qint64(1));

        // Switching to server 2 clears all cloud state, resets sync cursors, and routes new calls to server 2
        QSignalSpy urlSpy(&client, &CloudClient::baseUrlChanged);
        QSignalSpy authSpy(&client, &CloudClient::authChanged);
        QVERIFY(client.updateBaseUrl(server2.baseUrl(), &err));
        QCOMPARE(urlSpy.count(), 1);
        QCOMPARE(authSpy.count(), 1);
        QVERIFY(!client.isSignedIn());
        QVERIFY(!client.hasSyncMasterKey());
        QVERIFY(client.userId().isEmpty());
        QVERIFY(client.email().isEmpty());
        QCOMPARE(client.plan(), QStringLiteral("free"));
        QCOMPARE(client.subscriptionStatus(), QStringLiteral("inactive"));
        QVERIFY(!client.isSelfHosted());
        QCOMPARE(syncMgr.lastSeq(), qint64(0));
        QCOMPARE(db.setting(QStringLiteral("mailien_cloud_sync_last_seq")), QStringLiteral("0"));

        bool startS2Done = false;
        client.startAuth(QStringLiteral("owner@selfhost.local"), [&](bool ok, const QString &chg, int, const CloudApiError &) {
            QVERIFY(ok);
            QCOMPARE(chg, QStringLiteral("chg_s2"));
            startS2Done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(startS2Done, 3000);
        QCOMPARE(srv1AuthHits, 0);
        QCOMPARE(srv2AuthHits, 1);
    }
};

QTEST_MAIN(CloudTests)
#include "cloud_tests.moc"
