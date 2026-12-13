#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>

namespace CloudCrypto {

inline constexpr int kSaltBytes = 16;
inline constexpr int kMasterKeyBytes = 32;
inline constexpr int kEncKeyBytes = 32;
inline constexpr int kNonceBytes = 24;
inline constexpr int kMaxDecompressedBytes = 16 * 1024 * 1024;
inline constexpr const char *kSyncEncInfo = "mailien-sync-enc-v1";
inline constexpr const char *kSyncAlgorithm = "xchacha20-poly1305";

struct KdfParams {
    quint64 opsLimit = 3;
    quint64 memLimit = 64ULL * 1024ULL * 1024ULL; // 64 MiB
    int algorithm = 2;                            // crypto_pwhash_ALG_ARGON2ID13

    static KdfParams defaults();
    static KdfParams fastForTests();
};

// Initializes libsodium (safe to call repeatedly across threads).
bool ensureInitialized();

// Generates a 150-bit CSPRNG Recovery Key formatted as 6 Crockford-Base32 groups of 5 chars.
QString generateRecoveryKey();

// Normalizes a generated Recovery Key (case-insensitive, spaces/hyphens, I/L->1, O->0)
// into canonical XXXXX-XXXXX-XXXXX-XXXXX-XXXXX-XXXXX form, or preserves arbitrary passphrases.
QString normalizeRecoveryKeyOrPassphrase(const QString &input);

// Generates a 16-byte random Argon2id salt.
QByteArray generateSalt();

// Derives a 32-byte Master Sync Key (MSK) using Argon2id.
QByteArray deriveMasterKey(const QString &keyOrPassphrase,
                           const QByteArray &salt,
                           const KdfParams &params = KdfParams::defaults(),
                           QString *errorOut = nullptr);

// Derives a 32-byte encryption key from MSK using HKDF-SHA256.
QByteArray deriveEncryptionKey(const QByteArray &masterKey,
                               const QByteArray &info = QByteArray(kSyncEncInfo),
                               QString *errorOut = nullptr);

// RFC 1952 gzip compression & bounded decompression (16 MiB default cap).
QByteArray gzipCompress(const QByteArray &plaintext, QString *errorOut = nullptr);
QByteArray gzipDecompress(const QByteArray &compressed,
                          int maxBytes = kMaxDecompressedBytes,
                          QString *errorOut = nullptr);

// Canonical AAD format: user_id + "|" + schema_version + "|" + key_version + "|" + kind (UTF-8).
QByteArray buildAad(const QString &userId, int schemaVersion, int keyVersion, const QString &kind);

// XChaCha20-Poly1305 AEAD encrypt/decrypt with a random 24-byte nonce.
QByteArray encryptAead(const QByteArray &encKey,
                       const QByteArray &plaintext,
                       const QByteArray &aad,
                       QByteArray *nonceOut,
                       QString *errorOut = nullptr);

QByteArray decryptAead(const QByteArray &encKey,
                       const QByteArray &nonce,
                       const QByteArray &ciphertext,
                       const QByteArray &aad,
                       QString *errorOut = nullptr);

// Full sync envelope helpers: JSON -> gzip -> XChaCha20-Poly1305 AEAD with canonical AAD.
bool encryptSyncPayload(const QByteArray &masterKey,
                        const QJsonObject &payload,
                        const QString &userId,
                        int schemaVersion,
                        int keyVersion,
                        const QString &kind,
                        QByteArray *nonceOut,
                        QByteArray *ciphertextOut,
                        QString *errorOut = nullptr);

bool decryptSyncPayload(const QByteArray &masterKey,
                        const QByteArray &nonce,
                        const QByteArray &ciphertext,
                        const QString &userId,
                        int schemaVersion,
                        int keyVersion,
                        const QString &kind,
                        QJsonObject *payloadOut,
                        QString *errorOut = nullptr);

} // namespace CloudCrypto
