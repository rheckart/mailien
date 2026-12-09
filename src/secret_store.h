#pragma once

#include <QHash>
#include <QPair>
#include <QString>

// Abstraction for storing credentials in the OS keyring (libsecret) or memory (tests/demo).
class SecretStore {
public:
    virtual ~SecretStore() = default;

    virtual bool storeSecret(const QString &accountId, const QString &kind, const QString &secret,
                             QString *errorOut = nullptr) = 0;
    virtual QString loadSecret(const QString &accountId, const QString &kind,
                               QString *errorOut = nullptr) const = 0;
    virtual bool deleteSecret(const QString &accountId, const QString &kind,
                              QString *errorOut = nullptr) = 0;
    virtual bool deleteAllForAccount(const QString &accountId, QString *errorOut = nullptr) = 0;
};

class LibsecretStore : public SecretStore {
public:
    bool storeSecret(const QString &accountId, const QString &kind, const QString &secret,
                     QString *errorOut = nullptr) override;
    QString loadSecret(const QString &accountId, const QString &kind,
                       QString *errorOut = nullptr) const override;
    bool deleteSecret(const QString &accountId, const QString &kind,
                      QString *errorOut = nullptr) override;
    bool deleteAllForAccount(const QString &accountId, QString *errorOut = nullptr) override;
};

class InMemorySecretStore : public SecretStore {
public:
    bool storeSecret(const QString &accountId, const QString &kind, const QString &secret,
                     QString *errorOut = nullptr) override;
    QString loadSecret(const QString &accountId, const QString &kind,
                       QString *errorOut = nullptr) const override;
    bool deleteSecret(const QString &accountId, const QString &kind,
                      QString *errorOut = nullptr) override;
    bool deleteAllForAccount(const QString &accountId, QString *errorOut = nullptr) override;

private:
    QHash<QPair<QString, QString>, QString> m_secrets;
};
