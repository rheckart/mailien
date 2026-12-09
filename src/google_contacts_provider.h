#pragma once

#include "contacts_provider.h"
#include "gmail_oauth.h"
#include "mail_types.h"
#include "secret_store.h"

#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QSet>
#include <QString>

class GoogleContactsProvider : public ContactsProvider {
    Q_OBJECT
public:
    GoogleContactsProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent = nullptr);
    ~GoogleContactsProvider() override = default;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "google_contacts"; }

    void setApiBase(const QString &url);
    void setTokenEndpoint(const QString &url) { m_oauth.setTokenEndpoint(url); }

    void syncAddressBooks(
        std::function<void(bool ok, const QList<AddressBookRecord> &books,
                           const QString &error, bool authError)> cb) override;
    void syncContacts(
        const AddressBookRecord &book,
        std::function<void(bool ok, const QList<ContactRecord> &contacts,
                           const QString &error, bool authError)> cb) override;
    void upsertContact(
        const AddressBookRecord &book, const ContactRecord &contact,
        std::function<void(bool ok, const ContactRecord &saved,
                           const QString &error, bool authError)> cb) override;
    void deleteContact(
        const AddressBookRecord &book, const ContactRecord &contact,
        std::function<void(bool ok, const QString &error, bool authError)> cb) override;

private:
    using TokenCallback = std::function<void(bool ok, const QString &token,
                                             const QString &error, bool authError)>;
    using ApiCallback = std::function<void(bool ok, int httpStatus, const QJsonObject &json,
                                           const QString &error, bool authError)>;

    QString apiBase() const;
    bool isLoopbackApi() const;
    void withAccessToken(TokenCallback cb);
    void apiRequest(const QString &method, const QString &path, const QByteArray &body, ApiCallback cb);
    void apiRequestAttempt(const QString &method, const QString &path, const QByteArray &body,
                           int attempt, bool retriedAfter401, ApiCallback cb);
    void fetchConnectionsPage(
        const AddressBookRecord &book, const QString &pageToken,
        QList<ContactRecord> accumulated, QSet<QString> seenTokens, int pagesLeft,
        std::function<void(bool ok, const QList<ContactRecord> &contacts,
                           const QString &error, bool authError)> cb);

    ContactRecord personJsonToRecord(const QJsonObject &obj, const QString &bookId) const;
    QJsonObject recordToPersonJson(const ContactRecord &contact, bool isUpdate) const;

    AccountRecord m_account;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    GmailOAuth m_oauth;
    QString m_apiBase = "https://people.googleapis.com/v1";
    QString m_accessToken;
    qint64 m_tokenExpiresAtMs = 0;
    bool m_refreshingToken = false;
    QList<TokenCallback> m_pendingTokenCbs;
};
