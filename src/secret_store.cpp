#include "secret_store.h"

#pragma push_macro("signals")
#undef signals
#include <libsecret/secret.h>
#pragma pop_macro("signals")

namespace {

const SecretSchema *mailienSchema() {
    static const SecretSchema schema = {
        "dev.mailien.credentials",
        SECRET_SCHEMA_DONT_MATCH_NAME,
        {
            {"account_id", SECRET_SCHEMA_ATTRIBUTE_STRING},
            {"kind", SECRET_SCHEMA_ATTRIBUTE_STRING},
            {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING},
        },
        0,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
    };
    return &schema;
}

void setGError(GError *err, QString *errorOut) {
    if (err) {
        if (errorOut)
            *errorOut = QString::fromUtf8(err->message);
        g_error_free(err);
    }
}

} // namespace

bool LibsecretStore::storeSecret(const QString &accountId, const QString &kind, const QString &secret,
                                 QString *errorOut) {
    const QByteArray acc = accountId.toUtf8();
    const QByteArray k = kind.toUtf8();
    const QByteArray sec = secret.toUtf8();
    const QByteArray label = QString("Mailien (%1: %2)").arg(accountId, kind).toUtf8();

    GError *err = nullptr;
    const gboolean ok = secret_password_store_sync(
        mailienSchema(), SECRET_COLLECTION_DEFAULT, label.constData(), sec.constData(), nullptr, &err,
        "account_id", acc.constData(), "kind", k.constData(), nullptr);
    if (!ok) {
        setGError(err, errorOut);
        return false;
    }
    if (err)
        g_error_free(err);
    return true;
}

QString LibsecretStore::loadSecret(const QString &accountId, const QString &kind, QString *errorOut) const {
    const QByteArray acc = accountId.toUtf8();
    const QByteArray k = kind.toUtf8();

    GError *err = nullptr;
    gchar *pw = secret_password_lookup_sync(mailienSchema(), nullptr, &err,
                                            "account_id", acc.constData(), "kind", k.constData(), nullptr);
    if (err) {
        setGError(err, errorOut);
        return {};
    }
    if (!pw)
        return {};
    const QString out = QString::fromUtf8(pw);
    secret_password_free(pw);
    return out;
}

bool LibsecretStore::deleteSecret(const QString &accountId, const QString &kind, QString *errorOut) {
    const QByteArray acc = accountId.toUtf8();
    const QByteArray k = kind.toUtf8();

    GError *err = nullptr;
    secret_password_clear_sync(mailienSchema(), nullptr, &err,
                               "account_id", acc.constData(), "kind", k.constData(), nullptr);
    if (err) {
        setGError(err, errorOut);
        return false;
    }
    return true;
}

bool LibsecretStore::deleteAllForAccount(const QString &accountId, QString *errorOut) {
    const QByteArray acc = accountId.toUtf8();

    GError *err = nullptr;
    secret_password_clear_sync(mailienSchema(), nullptr, &err,
                               "account_id", acc.constData(), nullptr);
    if (err) {
        setGError(err, errorOut);
        return false;
    }
    return true;
}

bool InMemorySecretStore::storeSecret(const QString &accountId, const QString &kind, const QString &secret,
                                      QString *) {
    m_secrets.insert(qMakePair(accountId, kind), secret);
    return true;
}

QString InMemorySecretStore::loadSecret(const QString &accountId, const QString &kind, QString *) const {
    return m_secrets.value(qMakePair(accountId, kind));
}

bool InMemorySecretStore::deleteSecret(const QString &accountId, const QString &kind, QString *) {
    m_secrets.remove(qMakePair(accountId, kind));
    return true;
}

bool InMemorySecretStore::deleteAllForAccount(const QString &accountId, QString *) {
    for (auto it = m_secrets.begin(); it != m_secrets.end();) {
        if (it.key().first == accountId)
            it = m_secrets.erase(it);
        else
            ++it;
    }
    return true;
}
