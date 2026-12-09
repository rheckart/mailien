#pragma once

#include "contacts_provider.h"
#include "mail_types.h"
#include "secret_store.h"

#include <QNetworkAccessManager>
#include <QPair>
#include <QStringList>
#include <QUrl>

class CardDavProvider : public ContactsProvider {
    Q_OBJECT
public:
    CardDavProvider(const AccountRecord &account, SecretStore *secrets, QObject *parent = nullptr);
    ~CardDavProvider() override = default;

    QString accountId() const override { return m_account.id; }
    QString providerType() const override { return "carddav"; }

    void setBaseUrl(const QString &url);
    void setAuthUsernames(const QStringList &usernames);
    QString activeAuthUsername() const;

signals:
    void authUsernameResolved(const QString &accountId, const QString &username);

public:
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
    using DavCallback = std::function<void(bool ok, int httpStatus, const QUrl &finalUrl,
                                           const QByteArray &body, const QString &etag,
                                           const QString &location, const QString &error,
                                           bool authError)>;
    using HomeSetCallback = std::function<void(bool ok, const QUrl &homeSetUrl,
                                               const QString &error, bool authError)>;

    QUrl baseUrl() const;
    QByteArray authHeaderValue() const;
    void sendDavRequest(const QUrl &url, const QByteArray &method, const QByteArray &depth,
                        const QByteArray &body, const QByteArray &contentType,
                        const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                        int redirectsLeft, DavCallback cb);
    void sendDavRequestWithAuthRetry(const QUrl &url, const QByteArray &method, const QByteArray &depth,
                                     const QByteArray &body, const QByteArray &contentType,
                                     const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                     int redirectsLeft, int authRetriesLeft, DavCallback cb);
    void ensureHomeSet(HomeSetCallback cb);
    void discoverFromUrl(const QUrl &url, bool allowRootFallback, HomeSetCallback cb);
    void fetchHomeSetFromPrincipal(const QUrl &principalUrl, HomeSetCallback cb);
    void finishHomeSetDiscovery(bool ok, const QUrl &homeSetUrl, const QString &error, bool authError);
    QUrl resolveBookUrl(const AddressBookRecord &book) const;
    QUrl resolveContactUrl(const AddressBookRecord &book, const ContactRecord &contact,
                           const QString &uidForCreate) const;

    AccountRecord m_account;
    SecretStore *m_secrets = nullptr;
    QNetworkAccessManager m_nam;
    QUrl m_homeSetUrl;
    bool m_discoveringHomeSet = false;
    QList<HomeSetCallback> m_pendingDiscoveryCbs;
    QStringList m_authUsernames;
    int m_authUsernameIndex = 0;
    bool m_resolvedUsernameEmitted = false;
};
