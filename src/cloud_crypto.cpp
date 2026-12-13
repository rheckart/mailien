#include "cloud_crypto.h"

#include <QJsonDocument>
#include <QJsonParseError>

#include <sodium.h>
#include <zlib.h>

namespace CloudCrypto {

static_assert(kSaltBytes == crypto_pwhash_SALTBYTES, "Salt size mismatch");
static_assert(kNonceBytes == crypto_aead_xchacha20poly1305_ietf_NPUBBYTES, "Nonce size mismatch");
static_assert(kEncKeyBytes == crypto_aead_xchacha20poly1305_ietf_KEYBYTES, "AEAD key size mismatch");

namespace {

constexpr const char kCrockfordAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr int kRecoveryGroups = 6;
constexpr int kRecoveryGroupLen = 5;
constexpr int kRecoveryTotalChars = kRecoveryGroups * kRecoveryGroupLen;

void setError(QString *errorOut, const QString &msg) {
    if (errorOut)
        *errorOut = msg;
}

} // namespace

KdfParams KdfParams::defaults() {
    return KdfParams{
        3,
        64ULL * 1024ULL * 1024ULL,
        crypto_pwhash_ALG_ARGON2ID13,
    };
}

KdfParams KdfParams::fastForTests() {
    return KdfParams{
        crypto_pwhash_OPSLIMIT_MIN,
        crypto_pwhash_MEMLIMIT_MIN,
        crypto_pwhash_ALG_ARGON2ID13,
    };
}

bool ensureInitialized() {
    return sodium_init() >= 0;
}

QString generateRecoveryKey() {
    if (!ensureInitialized())
        return {};

    QString out;
    out.reserve(kRecoveryTotalChars + kRecoveryGroups - 1);
    for (int g = 0; g < kRecoveryGroups; ++g) {
        if (g > 0)
            out.append(QLatin1Char('-'));
        for (int i = 0; i < kRecoveryGroupLen; ++i) {
            const uint32_t idx = randombytes_uniform(32);
            out.append(QLatin1Char(kCrockfordAlphabet[idx]));
        }
    }
    return out;
}

QString normalizeRecoveryKeyOrPassphrase(const QString &input) {
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty())
        return {};

    // Check if the input represents a 6x5 Crockford-Base32 recovery key
    // (forgiving case, whitespace, hyphens, and I/L->1, O->0 confusion).
    QString cleaned;
    cleaned.reserve(kRecoveryTotalChars);
    bool looksLikeRecoveryKey = true;

    for (QChar ch : trimmed) {
        if (ch == QLatin1Char('-') || ch.isSpace())
            continue;
        if (ch.unicode() > 127) {
            looksLikeRecoveryKey = false;
            break;
        }
        const char upper = static_cast<char>(ch.toUpper().toLatin1());
        if (upper == 'O') {
            cleaned.append(QLatin1Char('0'));
        } else if (upper == 'I' || upper == 'L') {
            cleaned.append(QLatin1Char('1'));
        } else if ((upper >= '0' && upper <= '9')
                   || (upper >= 'A' && upper <= 'Z' && upper != 'U')) {
            cleaned.append(QLatin1Char(upper));
        } else {
            looksLikeRecoveryKey = false;
            break;
        }
    }

    if (looksLikeRecoveryKey && cleaned.size() == kRecoveryTotalChars) {
        QString formatted;
        formatted.reserve(kRecoveryTotalChars + kRecoveryGroups - 1);
        for (int g = 0; g < kRecoveryGroups; ++g) {
            if (g > 0)
                formatted.append(QLatin1Char('-'));
            formatted.append(QStringView(cleaned).mid(g * kRecoveryGroupLen, kRecoveryGroupLen));
        }
        return formatted;
    }

    return trimmed;
}

QByteArray generateSalt() {
    if (!ensureInitialized())
        return {};
    QByteArray salt(kSaltBytes, Qt::Uninitialized);
    randombytes_buf(salt.data(), static_cast<size_t>(salt.size()));
    return salt;
}

QByteArray deriveMasterKey(const QString &keyOrPassphrase,
                           const QByteArray &salt,
                           const KdfParams &params,
                           QString *errorOut) {
    if (!ensureInitialized()) {
        setError(errorOut, QStringLiteral("Failed to initialize libsodium."));
        return {};
    }
    const QString normalized = normalizeRecoveryKeyOrPassphrase(keyOrPassphrase);
    if (normalized.isEmpty()) {
        setError(errorOut, QStringLiteral("Recovery key or passphrase cannot be empty."));
        return {};
    }
    if (salt.size() != kSaltBytes) {
        setError(errorOut, QStringLiteral("Invalid Argon2id salt length."));
        return {};
    }

    QByteArray secretUtf8 = normalized.toUtf8();
    QByteArray msk(kMasterKeyBytes, Qt::Uninitialized);

    const int rc = crypto_pwhash(
        reinterpret_cast<unsigned char *>(msk.data()),
        static_cast<unsigned long long>(msk.size()),
        secretUtf8.constData(),
        static_cast<unsigned long long>(secretUtf8.size()),
        reinterpret_cast<const unsigned char *>(salt.constData()),
        static_cast<unsigned long long>(params.opsLimit),
        static_cast<size_t>(params.memLimit),
        params.algorithm);

    if (!secretUtf8.isEmpty())
        sodium_memzero(secretUtf8.data(), static_cast<size_t>(secretUtf8.size()));

    if (rc != 0) {
        if (!msk.isEmpty())
            sodium_memzero(msk.data(), static_cast<size_t>(msk.size()));
        setError(errorOut, QStringLiteral("Argon2id key derivation failed."));
        return {};
    }
    return msk;
}

QByteArray deriveEncryptionKey(const QByteArray &masterKey,
                               const QByteArray &info,
                               QString *errorOut) {
    if (!ensureInitialized()) {
        setError(errorOut, QStringLiteral("Failed to initialize libsodium."));
        return {};
    }
    if (masterKey.size() != kMasterKeyBytes) {
        setError(errorOut, QStringLiteral("Master key must be 32 bytes."));
        return {};
    }

    unsigned char prk[crypto_kdf_hkdf_sha256_KEYBYTES];
    if (crypto_kdf_hkdf_sha256_extract(
            prk,
            nullptr,
            0,
            reinterpret_cast<const unsigned char *>(masterKey.constData()),
            static_cast<size_t>(masterKey.size())) != 0) {
        sodium_memzero(prk, sizeof(prk));
        setError(errorOut, QStringLiteral("HKDF-SHA256 extract failed."));
        return {};
    }

    QByteArray encKey(kEncKeyBytes, Qt::Uninitialized);
    const char *ctx = info.isEmpty() ? "" : info.constData();
    const int rc = crypto_kdf_hkdf_sha256_expand(
        reinterpret_cast<unsigned char *>(encKey.data()),
        static_cast<size_t>(encKey.size()),
        ctx,
        static_cast<size_t>(info.size()),
        prk);
    sodium_memzero(prk, sizeof(prk));

    if (rc != 0) {
        sodium_memzero(encKey.data(), static_cast<size_t>(encKey.size()));
        setError(errorOut, QStringLiteral("HKDF-SHA256 expand failed."));
        return {};
    }
    return encKey;
}

QByteArray gzipCompress(const QByteArray &plaintext, QString *errorOut) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        setError(errorOut, QStringLiteral("zlib deflateInit2 failed."));
        return {};
    }

    zs.next_in = plaintext.isEmpty()
                     ? nullptr
                     : reinterpret_cast<Bytef *>(const_cast<char *>(plaintext.constData()));
    zs.avail_in = static_cast<uInt>(plaintext.size());

    QByteArray out;
    char buf[16384];
    int ret = Z_OK;
    do {
        zs.next_out = reinterpret_cast<Bytef *>(buf);
        zs.avail_out = sizeof(buf);
        ret = deflate(&zs, Z_FINISH);
        if (ret == Z_STREAM_ERROR) {
            deflateEnd(&zs);
            setError(errorOut, QStringLiteral("zlib deflate failed."));
            return {};
        }
        const int produced = static_cast<int>(sizeof(buf) - zs.avail_out);
        if (produced > 0)
            out.append(buf, produced);
    } while (zs.avail_out == 0);

    deflateEnd(&zs);
    if (ret != Z_STREAM_END) {
        setError(errorOut, QStringLiteral("zlib deflate did not finish cleanly."));
        return {};
    }
    return out;
}

QByteArray gzipDecompress(const QByteArray &compressed, int maxBytes, QString *errorOut) {
    if (compressed.isEmpty() || maxBytes <= 0) {
        setError(errorOut, QStringLiteral("Compressed input is empty."));
        return {};
    }

    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) {
        setError(errorOut, QStringLiteral("zlib inflateInit2 failed."));
        return {};
    }

    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(compressed.constData()));
    zs.avail_in = static_cast<uInt>(compressed.size());

    QByteArray out;
    char buf[16384];
    int ret = Z_OK;

    do {
        zs.next_out = reinterpret_cast<Bytef *>(buf);
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            setError(errorOut, QStringLiteral("zlib inflate failed (corrupt gzip stream)."));
            return {};
        }
        const int produced = static_cast<int>(sizeof(buf) - zs.avail_out);
        if (produced > 0) {
            if (out.size() + produced > maxBytes) {
                inflateEnd(&zs);
                setError(errorOut, QStringLiteral("Decompressed payload exceeds safety limit."));
                return {};
            }
            out.append(buf, produced);
        }
    } while (ret != Z_STREAM_END && zs.avail_out == 0);

    inflateEnd(&zs);
    if (ret != Z_STREAM_END) {
        setError(errorOut, QStringLiteral("Truncated gzip stream."));
        return {};
    }
    return out;
}

QByteArray buildAad(const QString &userId, int schemaVersion, int keyVersion, const QString &kind) {
    return (userId + QLatin1Char('|') + QString::number(schemaVersion)
            + QLatin1Char('|') + QString::number(keyVersion)
            + QLatin1Char('|') + kind)
        .toUtf8();
}

QByteArray encryptAead(const QByteArray &encKey,
                       const QByteArray &plaintext,
                       const QByteArray &aad,
                       QByteArray *nonceOut,
                       QString *errorOut) {
    if (!ensureInitialized()) {
        setError(errorOut, QStringLiteral("Failed to initialize libsodium."));
        return {};
    }
    if (encKey.size() != kEncKeyBytes) {
        setError(errorOut, QStringLiteral("Encryption key must be 32 bytes."));
        return {};
    }
    if (!nonceOut) {
        setError(errorOut, QStringLiteral("Nonce output pointer is null."));
        return {};
    }

    QByteArray nonce(kNonceBytes, Qt::Uninitialized);
    randombytes_buf(nonce.data(), static_cast<size_t>(nonce.size()));

    QByteArray ciphertext(plaintext.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES, Qt::Uninitialized);
    unsigned long long clen = 0;

    const int rc = crypto_aead_xchacha20poly1305_ietf_encrypt(
        reinterpret_cast<unsigned char *>(ciphertext.data()),
        &clen,
        plaintext.isEmpty() ? nullptr : reinterpret_cast<const unsigned char *>(plaintext.constData()),
        static_cast<unsigned long long>(plaintext.size()),
        aad.isEmpty() ? nullptr : reinterpret_cast<const unsigned char *>(aad.constData()),
        static_cast<unsigned long long>(aad.size()),
        nullptr,
        reinterpret_cast<const unsigned char *>(nonce.constData()),
        reinterpret_cast<const unsigned char *>(encKey.constData()));

    if (rc != 0) {
        setError(errorOut, QStringLiteral("XChaCha20-Poly1305 encryption failed."));
        return {};
    }

    ciphertext.truncate(static_cast<int>(clen));
    *nonceOut = nonce;
    return ciphertext;
}

QByteArray decryptAead(const QByteArray &encKey,
                       const QByteArray &nonce,
                       const QByteArray &ciphertext,
                       const QByteArray &aad,
                       QString *errorOut) {
    if (!ensureInitialized()) {
        setError(errorOut, QStringLiteral("Failed to initialize libsodium."));
        return {};
    }
    if (encKey.size() != kEncKeyBytes) {
        setError(errorOut, QStringLiteral("Encryption key must be 32 bytes."));
        return {};
    }
    if (nonce.size() != kNonceBytes) {
        setError(errorOut, QStringLiteral("Invalid AEAD nonce size."));
        return {};
    }
    if (ciphertext.size() < static_cast<int>(crypto_aead_xchacha20poly1305_ietf_ABYTES)) {
        setError(errorOut, QStringLiteral("Ciphertext too short."));
        return {};
    }

    QByteArray plaintext(ciphertext.size() - static_cast<int>(crypto_aead_xchacha20poly1305_ietf_ABYTES), Qt::Uninitialized);
    unsigned long long plen = 0;

    const int rc = crypto_aead_xchacha20poly1305_ietf_decrypt(
        plaintext.isEmpty() ? nullptr : reinterpret_cast<unsigned char *>(plaintext.data()),
        &plen,
        nullptr,
        reinterpret_cast<const unsigned char *>(ciphertext.constData()),
        static_cast<unsigned long long>(ciphertext.size()),
        aad.isEmpty() ? nullptr : reinterpret_cast<const unsigned char *>(aad.constData()),
        static_cast<unsigned long long>(aad.size()),
        reinterpret_cast<const unsigned char *>(nonce.constData()),
        reinterpret_cast<const unsigned char *>(encKey.constData()));

    if (rc != 0) {
        setError(errorOut, QStringLiteral("AEAD authentication/decryption failed."));
        return {};
    }

    plaintext.truncate(static_cast<int>(plen));
    return plaintext;
}

bool encryptSyncPayload(const QByteArray &masterKey,
                        const QJsonObject &payload,
                        const QString &userId,
                        int schemaVersion,
                        int keyVersion,
                        const QString &kind,
                        QByteArray *nonceOut,
                        QByteArray *ciphertextOut,
                        QString *errorOut) {
    if (!ciphertextOut) {
        setError(errorOut, QStringLiteral("Ciphertext output pointer is null."));
        return false;
    }
    QByteArray encKey = deriveEncryptionKey(masterKey, QByteArray(kSyncEncInfo), errorOut);
    if (encKey.isEmpty())
        return false;

    const QByteArray jsonBytes = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    const QByteArray gz = gzipCompress(jsonBytes, errorOut);
    if (gz.isEmpty()) {
        sodium_memzero(encKey.data(), static_cast<size_t>(encKey.size()));
        return false;
    }

    const QByteArray aad = buildAad(userId, schemaVersion, keyVersion, kind);
    const QByteArray ct = encryptAead(encKey, gz, aad, nonceOut, errorOut);
    sodium_memzero(encKey.data(), static_cast<size_t>(encKey.size()));
    if (ct.isEmpty())
        return false;

    *ciphertextOut = ct;
    return true;
}

bool decryptSyncPayload(const QByteArray &masterKey,
                        const QByteArray &nonce,
                        const QByteArray &ciphertext,
                        const QString &userId,
                        int schemaVersion,
                        int keyVersion,
                        const QString &kind,
                        QJsonObject *payloadOut,
                        QString *errorOut) {
    if (!payloadOut) {
        setError(errorOut, QStringLiteral("Payload output pointer is null."));
        return false;
    }
    QByteArray encKey = deriveEncryptionKey(masterKey, QByteArray(kSyncEncInfo), errorOut);
    if (encKey.isEmpty())
        return false;

    const QByteArray aad = buildAad(userId, schemaVersion, keyVersion, kind);
    const QByteArray gz = decryptAead(encKey, nonce, ciphertext, aad, errorOut);
    sodium_memzero(encKey.data(), static_cast<size_t>(encKey.size()));
    if (gz.isEmpty())
        return false;

    const QByteArray jsonBytes = gzipDecompress(gz, kMaxDecompressedBytes, errorOut);
    if (jsonBytes.isEmpty())
        return false;

    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        setError(errorOut, QStringLiteral("Decrypted sync payload is not a valid JSON object."));
        return false;
    }

    *payloadOut = doc.object();
    return true;
}

} // namespace CloudCrypto
